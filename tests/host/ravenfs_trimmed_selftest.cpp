/**
 * ravenfs_trimmed_selftest.cpp — 裁剪版 RavenFS W1/W2/W3/W4 的宿主自测
 *
 * 干什么：
 *   · fake blk::device（镜像文件 + pread/pwrite，LBS/对齐恒 4K）；
 *   · 环境注入：统一用 `rfs_host_env()`（rfs_host_env.cpp，VA==PA 页框 + malloc
 *     堆 + stderr 日志）。W4 换芯后 mount 要求非空 heap，nullptr 直接
 *     RC_ERR_STATE —— 不再有 operator new 的迁移期后门；
 *   · 默认跑三段：① 公共 API 路径 ravenfs_entity_t 构造（= 挂载）—— 验契约面；
 *             ② 直接 rfs::mount 一遍 —— 打印几何（entity 不暴露内部态）；
 *             ③ W2 段 —— blk_group 块分配（best-fit）+ 常驻位图 +
 *                fr 装载/分配/写回 + 重挂载流式自检（按卷尺寸选 64MiB / 32GiB 套件）。
 *   · 子模式 `w3` / `w4` / `w5` / `w6` / `w75`：fresh 卷上单跑 dentry 套件 /
 *     entity 句柄面套件 / inline+direct 文件数据面套件 / extent 树套件 /
 *     inode 数据面 direct+tree + fr grow 套件（`selftest <fresh64MiB.img> w75`）。
 *   · 子模式 `life`：卷生命周期（挂载/卸载收据 + 掉电判据）——
 *     见 rfs_mount.cpp 的 write_lifecycle。
 *   · 子模式 `space` / `memdump`：空间账打印（碎片化确认）/ 脏碎片卷上的
 *     模拟全量内存转储压测（见 §memdump 块内注释）。
 *
 * 编译（宿主，kernel/ 下）：
 *   g++ -std=c++23 -DUSER_MODE -g -O1 -fsanitize=address,undefined -I src/include \
 *       tests/host/ravenfs_trimmed_selftest.cpp \
 *       tests/host/rfs_host_env.cpp tests/host/rfs_lock_host.cpp \
 *       src/init/ravenfs/rfs_io.cpp src/init/ravenfs/rfs_mount.cpp \
 *       src/init/ravenfs/rfs_alloc.cpp src/init/ravenfs/rfs_alloc_core.cpp \
 *       src/init/ravenfs/rfs_iplane.cpp src/init/ravenfs/rfs_dentry.cpp \
 *       src/init/ravenfs/rfs_nameplane.cpp src/init/ravenfs/rfs_file.cpp \
 *       src/init/ravenfs/rfs_extent.cpp src/init/ravenfs/entity.cpp \
 *       src/utils/crc32.cpp \
 *       -o /tmp/opencode/rfs_selftest
 *
 * 期望：geom 断言全部从 SB 自洽推导（不写死卷尺寸），64MiB 与 32GiB 镜像都应
 *   res=0 geom=PASS w2=PASS。
 *
 * W4 换芯（2026-11-18）对 W2 段的影响：块分配器从「4K 位图窗口 + hint 扫描」
 * 换成 blk_group（best-fit + 邻接融合、位图全量常驻）后：
 *   · hint / 换窗 / dirty 窗回写这些概念随 blk_allocator 删除，对应断言改成
 *     「space_scan 空闲账 delta」「blk_bitmap_flush 后盘面位图对拍」；
 *   · best-fit 的落点由**空闲 run 集合**决定，而 mkfs backup 是随机散布的——
 *     所以 b/d/g 这些要精确落点的用例先「填满 → 释放一段受控竞技场」，
 *     让每次分配只有一个 run 可选，断言精确可复现（见 w2_prepare_arena）。
 *
 * ⚠️ W2/W3/W4 段都会改写镜像（分配器账本 + fr 快照 + dentry/inode），且假设卷是
 *   mkfs 后的初始态；重复运行前必须重新 truncate + mkfs。
 */
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <vector>

#include "init/core_hardwares/block_device.h"
#include "init/trimmed_ravenfs_driver.hpp"
#include "init/ravenfs/rfs_internal.h"
#include "init/ravenfs/rfs_dentry.h"
#include "init/ravenfs/rfs_file.h"
#include "init/ravenfs/rfs_extent.h"
#include "ravenfs/magics.h"
#include "rfs_host_env.h"

namespace {

constexpr uint64_t host_lbs = 4096;

/* ── fake 块设备：镜像文件当裸盘 ── */
class fake_device : public blk::device {
public:
    explicit fake_device(const char* path)
    {
        /* 优先读写打开；只读镜像（例如真机 dump）退回 O_RDONLY。
         * W1 挂载路径只读，任何情况下都不会产生写命令。 */
        fd_ = ::open(path, O_RDWR);
        if (fd_ < 0) fd_ = ::open(path, O_RDONLY);
        if (fd_ < 0) return;
        const off_t end = ::lseek(fd_, 0, SEEK_END);
        if (end < 0) {
            ::close(fd_);
            fd_ = -1;
            return;
        }
        bytes_ = (uint64_t)end;
    }

    ~fake_device() override
    {
        if (fd_ >= 0) ::close(fd_);
    }

    bool valid() const { return fd_ >= 0; }

    /* W5 自测观察口：设备级写调用数 / 字节数，用来证明 pwrite 不做 O(n²) 重拷；
     * fail_writes_after(n) = 从当前计数起再成功 n 次后注入 io_error（0 关闭）。 */
    uint64_t write_calls() const { return write_calls_; }
    uint64_t write_bytes() const { return write_bytes_; }
    uint64_t read_calls()  const { return read_calls_; }
    uint64_t read_bytes()  const { return read_bytes_; }
    void reset_io_counters()
    {
        write_calls_ = write_bytes_ = read_calls_ = read_bytes_ = 0;
    }
    void fail_writes_after(uint64_t n)
    {
        fail_after_ = (n == 0) ? UINT64_MAX : write_calls_ + n;
    }
    /* 清掉两种注入（含“只失败一次”里尚未触发的挂账），恢复干净设备 */
    void fail_clear()
    {
        fail_after_ = UINT64_MAX;
        fail_once_  = UINT64_MAX;
    }
    /* W6：只失败一次（第 n 次之后的那一次写），之后恢复正常 —— 用来验证
     * “注入失败 → 回滚路径本身还能写盘”（持续失败会让回滚也无从落盘）。 */
    void fail_write_once_after(uint64_t n)
    {
        fail_once_ = (n == 0) ? write_calls_ : write_calls_ + n;
    }

    const char* name() const override { return "rfs-selftest-img"; }
    uint32_t logical_block_size() const override { return (uint32_t)host_lbs; }
    uint64_t block_count() const override { return bytes_ / host_lbs; }
    uint32_t dma_alignment() const override { return (uint32_t)host_lbs; }
    uint64_t max_transfer_bytes() const override { return 1ull << 20; }
    bool flush_supported() const override { return true; }
    bool discard_supported() const override { return false; }

    blk::result read(uint64_t lba, uint64_t count, uint64_t pa) override
    {
        if (count == 0) return blk::result{};
        if (lba > block_count() || count > block_count() - lba) {
            return blk::result(blk::status::out_of_range);
        }
        const size_t bytes = (size_t)(count * host_lbs);
        const ssize_t got = ::pread(fd_, reinterpret_cast<void*>((uintptr_t)pa), bytes,
                                    (off_t)(lba * host_lbs));
        if (got != (ssize_t)bytes) return blk::result(blk::status::io_error);
        ++read_calls_;
        read_bytes_ += bytes;
        return blk::result{};
    }

    blk::result write(uint64_t lba, uint64_t count, uint64_t pa) override
    {
        if (count == 0) return blk::result{};
        if (write_calls_ >= fail_after_) return blk::result(blk::status::io_error);
        if (write_calls_ == fail_once_) {
            fail_once_ = UINT64_MAX;
            return blk::result(blk::status::io_error);
        }
        if (lba > block_count() || count > block_count() - lba) {
            return blk::result(blk::status::out_of_range);
        }
        const size_t bytes = (size_t)(count * host_lbs);
        const ssize_t put = ::pwrite(fd_, reinterpret_cast<const void*>((uintptr_t)pa), bytes,
                                     (off_t)(lba * host_lbs));
        if (put != (ssize_t)bytes) return blk::result(blk::status::io_error);
        ++write_calls_;
        write_bytes_ += (uint64_t)bytes;
        return blk::result{};
    }

    blk::result flush() override { return blk::result{}; }
    blk::result discard(uint64_t, uint64_t) override
    {
        return blk::result(blk::status::unsupported);
    }
    blk::result write_zeroes(uint64_t, uint64_t) override
    {
        return blk::result(blk::status::unsupported);
    }

private:
    int      fd_    = -1;
    uint64_t bytes_ = 0;
    uint64_t write_calls_ = 0;
    uint64_t write_bytes_ = 0;
    uint64_t read_calls_  = 0;
    uint64_t read_bytes_  = 0;
    uint64_t fail_after_  = UINT64_MAX;
    uint64_t fail_once_   = UINT64_MAX;
};

} // namespace

/* ── 宿主平台钩子：已整体改用 rfs_host_env.cpp（rfs_host_env.h 头注有口径）。
 *    本文件此前自带一份 platform_time_now/dma/log 的拷贝——W4 换芯要求注入
 *    完整 env 后与共享资产重复定义（链接期冲突），删除，统一走 rfs_host_env。 ── */

/* ════════════════════════════════════════════════════════════════
 * W2 自测：blk_group 块分配（best-fit + 常驻位图）+ inode 数据面 fr + 重挂载流式自检
 * ════════════════════════════════════════════════════════════════ */
namespace {

int g_w2_fail = 0;

void w2_check(bool ok, const char* what)
{
    printf("[W2] %-64s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) ++g_w2_fail;
}

/* 填满数据区直到 alloc 返回 NO_BLOCK：自适应块长（mkfs 的 Backup SB 随机散布
 * 在数据区里、位图恒标 used，会打断大 run——大块起跳、失败减半、1 块仍无 = 满）。 */
bool w2_fill_up(rfs::mount& m)
{
    uint64_t n = 1ull << 20;
    for (int guard = 0; guard < 64; ) {
        uint64_t fb = 0;
        const int rc = m.blk_alloc(n, 0, &fb);
        if (rc == RC_OK) { guard = 0; continue; }
        if (rc != RC_ERR_NO_BLOCK) return false;
        if (n == 1) return true;
        n >>= 1;
        ++guard;
    }
    return false;
}

/* 在 fresh 卷上找一段「当前空闲、长度 ≥ need」的连续区间（起点/全长回报）。
 * 逐块 blk_test 扫描会**自动跳过** mkfs backup 等已占块 —— 竞技场绝不包含
 * 别人的结构（直接对 [data_start, +need) 释放会把 backup SB 一起放出去）。 */
bool w2_find_run(rfs::mount& m, uint64_t need, uint64_t* out_base, uint64_t* out_len)
{
    uint64_t b = m.data_start_;
    while (b < m.data_end_) {
        if (m.blk_test(b)) { ++b; continue; }
        uint64_t e = b;
        while (e < m.data_end_ && !m.blk_test(e)) ++e;
        if (e - b >= need) { *out_base = b; *out_len = e - b; return true; }
        b = e;
    }
    return false;
}

/* W4 换芯后的确定性前置：填满整个数据区 → 归还一段 fresh 时空闲的受控区间。
 * 此后 best-fit 的每次分配都只有这一个 run 可选，落点断言精确可复现
 * （否则 mkfs backup 的随机散布会让 run 集合随镜像漂移，best-fit 落点跟着漂）。 */
bool w2_prepare_arena(rfs::mount& m, uint64_t need, uint64_t* arena_base,
                      uint64_t* arena_len)
{
    if (!w2_find_run(m, need, arena_base, arena_len)) return false;
    if (!w2_fill_up(m)) return false;
    return m.blk_free(*arena_base, *arena_len) == RC_OK;
}

/* 64MiB 套件：a 分配+边界读回 / 竞技场 / b occupy_tail 三态（全有/被占/部分认领） /
 * c fr {1,1023}→{2,1022} / d blk_free 后同区间再分配 / g 重挂载（已有分配卷）流式自检。 */
void w2_small(rfs::mount& m)
{
    printf("== W2 小卷套件（64MiB，位图 1 块常驻）==\n");
    int rc;

    /* a. 分配 512 块连续 + 读回边界检查（fresh 卷：位置随 backup 散布，断言下限） */
    rfs::mount::space_info si{};
    const bool si0 = m.space_scan(&si) == RC_OK;
    const uint64_t free0 = si.free_blocks;
    uint64_t base = 0;
    rc = m.blk_alloc(512, 0, &base);
    /* mkfs 的 Backup SB 由随机 UUID 散布，可能落在数据区前段且恒标 used；
     * 此时首个空闲 run 合法地 > data_start。断言下限而非严格相等（test-only 硬化）。 */
    w2_check(rc == RC_OK && base >= m.data_start_ &&
                 base + 512 <= m.data_end_,
             "a. blk_alloc(512) 落在数据区内（≥ data_start）");
    /* 换芯取代 hint 断言：hint（窗口扫描游标）随 blk_allocator 删除。等价不变量
     * 是「树与位图两份账同步」——分配成功后空闲账必须恰好减 512。 */
    const bool si1 = m.space_scan(&si) == RC_OK;
    w2_check(si0 && si1 && free0 - si.free_blocks == 512,
             "a. 分配后 space_scan 空闲账恰好 -512（树/位图两份账同步）");
    {
        uint8_t wbuf[4096], rbuf[4096];
        __builtin_memset(wbuf, 0xA5, sizeof(wbuf));
        __builtin_memcpy(wbuf, "RFS-W2-HEAD", 12);
        bool io_ok = m.io_.write_block(base, wbuf);
        __builtin_memset(wbuf, 0x5A, sizeof(wbuf));
        __builtin_memcpy(wbuf, "RFS-W2-TAIL", 12);
        io_ok = io_ok && m.io_.write_block(base + 511, wbuf);
        io_ok = io_ok && m.io_.read_block(base, rbuf) &&
                __builtin_memcmp(rbuf, "RFS-W2-HEAD", 12) == 0 && rbuf[4095] == 0xA5;
        io_ok = io_ok && m.io_.read_block(base + 511, rbuf) &&
                __builtin_memcmp(rbuf, "RFS-W2-TAIL", 12) == 0 && rbuf[4095] == 0x5A;
        w2_check(io_ok, "a. 首/尾块写读回逐字节一致");
    }

    /* a2. 竞技场：填满全区 → 归还一段受控区间（见 w2_prepare_arena 注释）。
     *     b/d/g 的落点断言从这里开始才是确定的；a 的 512 块仍归本测试持有。 */
    uint64_t arena_base = 0, arena_len = 0;
    const bool arena_ok = w2_prepare_arena(m, 2048, &arena_base, &arena_len);
    w2_check(arena_ok, "a2. 竞技场就绪（fresh 找 run → 填满 → 归还受控区间）");
    if (arena_ok) {
        rc = m.blk_alloc(512, 0, &base);
        w2_check(rc == RC_OK && base == arena_base,
                 "a2. 竞技场内首分配 base == 竞技场首块（唯一 run）");
    }

    /* b. occupy_tail：原地扩尾成功 / 被占失败两分支（竞技场内确定） */
    uint64_t got = 0;
    rc = m.blk_occupy_tail(base + 511, 1, &got);
    w2_check(rc == RC_OK && got == 1, "b. occupy_tail 紧邻物理尾扩 1 块成功");

    uint64_t xbase = 0;
    rc = m.blk_alloc(10, 0, &xbase);
    w2_check(rc == RC_OK && xbase == base + 513, "b. 邻接 alloc 落在扩尾块之后");
    rc = m.blk_occupy_tail(base + 512, 1, &got);
    w2_check(rc == RC_ERR_NO_BLOCK, "b. occupy_tail 尾被占 → RC_ERR_NO_BLOCK");
    rc = m.blk_free(xbase, 10);
    w2_check(rc == RC_OK, "b. blk_free 释放邻接段");
    rc = m.blk_occupy_tail(base + 512, 10, &got);
    w2_check(rc == RC_OK && got == 10, "b. 释放后同区间扩尾成功");

    /* b2. 回归（主会话审核发现）：验证区间落在整字内、但同字**区间外**有占用位
     *     （区间尾非 64 对齐）——range_all_free 的整字快扫只能看区间内位，
     *     不得把段外占用位当成区间占用（否则 occupy_tail 假失败 → W5 无谓退化拷贝）。 */
    {
        uint64_t s = base + 300;              /* 仍是本 run 占用的中段 */
        uint64_t L = 64;                      /* ≥64：保证区间内含整字起点 */
        if (((s + L) & 63u) == 0) ++L;        /* 区间尾非 64 对齐；s+L 仍被占用 */
        rc = m.blk_free(s, L);
        bool ok = (rc == RC_OK);
        rc = m.blk_occupy_tail(s - 1, L, &got);
        ok = ok && rc == RC_OK && got == L;
        w2_check(ok, "b2. 段外占用位不干扰 occupy_tail（字快扫段边界回归）");
    }

    /* b3. 前缀部分认领（2026-10-28 设计方拍板，对齐真 block_occupy_soft 的
     *     AL_BLK_OCCUPY_PARTIAL）：前缀断时 RC_OK + *got < count，且只占前缀。 */
    {
        const uint64_t u = base + 400;        /* 仍被占用区中段 */
        rc = m.blk_free(u, 5);
        bool ok = (rc == RC_OK);
        rc = m.blk_occupy_tail(u - 1, 10, &got);
        ok = ok && rc == RC_OK && got == 5;
        /* 位图落盘核对：认领的 5 块确实置 used（flush 后读原始位图块）。
         * （原地 hint 不回退断言随窗口分配器删除——best-fit 没有扫描游标。） */
        ok = ok && m.blk_bitmap_flush() == RC_OK;
        {
            uint8_t bmp[4096];
            const uint64_t wblk = m.g.bitmap_start + (u / 32768);
            ok = ok && m.io_.read_block(wblk, bmp);
            for (uint64_t b = 0; b < 5 && ok; ++b) {
                const uint64_t bit = (u + b) % 32768;
                ok = (bmp[bit >> 3] & (uint8_t)(1u << (bit & 7))) != 0;
            }
        }
        w2_check(ok, "b3. occupy_tail 前缀部分认领（RC_OK + *got<count，位图置 used）");
    }

    /* c. inode 数据面 fr：{1,1023} → 分配 1 → {2,1022} → 写回 */
    inode_dataplane_coordinate_free_range_t fr0{};
    const bool fr_init = (m.fr_alloc_.entry_count() == 1 &&
                          m.fr_alloc_.dump(&fr0, 1) == 1 &&
                          fr0.base == 1 && fr0.len == m.inode_count() - 1);
    w2_check(fr_init, "c. fr 装载 = {1, 1023}（首块分配前）");
    uint64_t ino = ~0ull;
    rc = m.fr_alloc_.alloc(1, &ino);
    w2_check(rc == RC_OK && ino == 1, "c. fr 分配 1 个 inode 槽 → ino = 1");
    inode_dataplane_coordinate_free_range_t fr1{};
    w2_check(m.fr_alloc_.entry_count() == 1 && m.fr_alloc_.dump(&fr1, 1) == 1 &&
             fr1.base == 2 && fr1.len == m.inode_count() - 2,
             "c. fr 变 {2, 1022}（best-fit 头部下挖）");
    rc = m.fr_alloc_.sync();
    w2_check(rc == RC_OK, "c. fr 写回快照区");

    /* d. blk_free 后同区间可再分配（竞技场内：填满全区逼出唯一可选 run） */
    w2_check(w2_fill_up(m), "d. 填满数据区（自适应块长至 NO_BLOCK）");
    uint64_t again = 0;
    rc = m.blk_alloc(1, 0, &again);
    w2_check(rc == RC_ERR_NO_BLOCK, "d. 数据区满 → RC_ERR_NO_BLOCK");
    rc = m.blk_free(base, 512);
    w2_check(rc == RC_OK, "d. blk_free(512) 清位（树+位图同步）");
    rc = m.blk_alloc(512, 0, &again);
    w2_check(rc == RC_OK && again == base, "d. 同区间再分配命中（唯一 run）");
    rc = m.blk_bitmap_flush();
    w2_check(rc == RC_OK, "d. 位图整幅回写盘面（blk_bitmap_flush）");

    /* g. 重挂载：流式自检（已有分配卷）+ fr 持久化 + 冷启动不重复发放 */
    rfs::mount m2;
    int r2 = -1;
    const bool ok2 = m2.boot(m.io_.dev(), &r2, rfs_host_env());
    w2_check(ok2 && r2 == RC_OK, "g. 重挂载（已有分配卷）流式自检通过");
    if (ok2) {
        inode_dataplane_coordinate_free_range_t fr2{};
        w2_check(m2.fr_alloc_.entry_count() == 1 &&
                 m2.fr_alloc_.dump(&fr2, 1) == 1 &&
                 fr2.base == 2 && fr2.len == m2.inode_count() - 2,
                 "g. 重挂载 fr 装载仍 {2, 1022}（写回持久化）");
        uint64_t nb = 0;
        rc = m2.blk_alloc(1, 0, &nb);
        w2_check(rc == RC_ERR_NO_BLOCK, "g. 冷启动后全区满 → 已分配块不重复发放");
        rc = m2.blk_free(base, 512);
        w2_check(rc == RC_OK, "g. 重挂载上 blk_free");
        rc = m2.blk_alloc(512, 0, &nb);
        w2_check(rc == RC_OK && nb == base, "g. 重挂载同区间再分配命中");

        /* c2. 主从双红树行为（忠实 god inode 面）：best-fit / 幂等 free / 邻接不合并 */
        {
            const uint64_t free_before = m2.fr_alloc_.free_inodes();
            uint64_t xino = ~0ull;
            int r = m2.fr_alloc_.alloc(1, &xino);
            bool okc = (r == RC_OK && xino == 2);            /* best-fit：唯一区间头部 */
            okc = okc && m2.fr_alloc_.free_inodes() == free_before - 1;
            okc = okc && !m2.fr_alloc_.contains(2) && m2.fr_alloc_.contains(3);
            r = m2.fr_alloc_.free_inode(2);
            okc = okc && r == RC_OK && m2.fr_alloc_.free_inodes() == free_before;
            r = m2.fr_alloc_.free_inode(2);                  /* 幂等：重复释放忽略 */
            okc = okc && r == RC_OK && m2.fr_alloc_.free_inodes() == free_before;
            inode_dataplane_coordinate_free_range_t frs[4]{};
            const uint64_t nn = m2.fr_alloc_.dump(frs, 4);
            okc = okc && nn == 2 && frs[0].base == 2 && frs[0].len == 1 &&
                   frs[1].base == 3 && frs[1].len == m2.inode_count() - 3;  /* 邻接不合并 */
            r = m2.fr_alloc_.alloc(1, &xino);
            okc = okc && r == RC_OK && xino == 2;            /* best-fit 复核：命中 len=1 */
            okc = okc && m2.fr_alloc_.sync() == RC_OK;
            w2_check(okc, "c2. fr 双树：best-fit / free_inode 幂等 / 邻接不合并");
        }
        m2.shutdown();
    }
}

/* 32GiB 套件（位图 256 块全量常驻）：e 竞技场内跨位图块边界的 run /
 * e 竞技场尾段 free→再分配精确命中 / f 位图整幅回写 + 重挂载逐位对拍 /
 * g 冷启动不重复发放 + free→再分配命中。
 *
 * 换芯说明：旧套件验的是「跨 128MiB 窗边界 / 换窗 / dirty 窗淘汰回写」——窗口
 * 概念随 blk_allocator 删除。等价覆盖改成：① 跨**位图块**边界（32768 块 =
 * 128MiB，bitmap_set 跨 4K 位图块 + 回写后两个位图块逐位对拍）；② 256 块
 * 位图整幅回写。落点断言全靠 w2_prepare_arena 受控（best-fit + mkfs backup
 * 随机散布下，不控竞技场就没有可复现的精确断言）。 */
void w2_big(rfs::mount& m)
{
    printf("== W2 大卷套件（>256MiB，位图多块常驻）==\n");
    int rc;

    /* ① 竞技场 ≥40000 块：装下「a_count（跨第一个位图块边界+100）+ 邻接 512」，
     *    fresh 扫描自动跳过 backup 占用块（绝不把别人的结构放进竞技场）。 */
    uint64_t arena_base = 0, arena_len = 0;
    const bool arena_ok = w2_prepare_arena(m, 40000, &arena_base, &arena_len);
    w2_check(arena_ok, "e. 竞技场就绪（fresh 找 run → 填满 → 归还 ≥40000 块）");
    if (!arena_ok) return;

    /* arena 之后的第一个位图块边界：a 一路跨过它（跨界 100 块）。 */
    const uint64_t bnd  = ((arena_base / 32768) + 1) * 32768;
    const uint64_t a_count = bnd - arena_base + 100;
    if (a_count + 512 > arena_len) {
        w2_check(false, "e. 竞技场容不下跨边界 a_count（几何意外）");
        return;
    }

    /* ② 跨边界 run + 邻接 512（竞技场唯一 run → best-fit 落点精确） */
    uint64_t a = 0;
    rc = m.blk_alloc(a_count, 0, &a);
    w2_check(rc == RC_OK && a == arena_base && a + a_count > bnd &&
                 a <= bnd,
             "e. 跨位图块边界 run：base == 竞技场首块且覆盖边界");

    uint64_t b = 0;
    rc = m.blk_alloc(512, 0, &b);
    w2_check(rc == RC_OK && b == a + a_count, "e. 邻接 alloc(512) 落在跨边界 run 之后");

    /* ③ 填满剩余（竞技场尾巴 + 全区）→ 归还竞技场尾段 512 → 再分配精确命中。
     *    （旧「远端换窗」的等价物：受控区间 free → best-fit 命中该区间。） */
    w2_check(w2_fill_up(m), "e. 填满剩余数据区（自适应块长至 NO_BLOCK）");
    const uint64_t tail = arena_base + arena_len - 512;
    rc = m.blk_free(tail, 512);
    w2_check(rc == RC_OK, "e. 归还竞技场尾段 512（我们持有：填满后归还）");
    uint64_t d = 0;
    rc = m.blk_alloc(512, 0, &d);
    w2_check(rc == RC_OK && d == tail, "e. 尾段再分配精确命中（唯一 run）");

    /* ④ 位图整幅回写（256 块 = 1 MiB 一次写） */
    rc = m.blk_bitmap_flush();
    w2_check(rc == RC_OK, "f. 位图整幅回写盘面（blk_bitmap_flush）");

    /* ⑤ 重挂载：流式自检 + 盘面位图逐位对拍（a 跨界 → 两个位图块都被写到）+ 冷启动 */
    rfs::mount m2;
    int r2 = -1;
    const bool ok2 = m2.boot(m.io_.dev(), &r2, rfs_host_env());
    w2_check(ok2 && r2 == RC_OK, "f/g. 重挂载流式自检通过（多块位图卷）");
    if (ok2) {
        /* 位 i（FS 块号）落在位图块 k = i>>15 里，块内位 = i − k×32768。
         * 按需读对应位图块：a 可能跨在 k(bnd−1) 与 k(bnd) 两块上，
         * D 段在竞技场尾（可能 >2 块位图）——不写死块号。 */
        auto bitset = [&m2](uint64_t blkno) {
            uint8_t page[4096];
            const uint64_t wb = m2.g.bitmap_start + blkno / rfs::bitmap_block_bits;
            if (!m2.io_.read_block(wb, page)) return false;
            const uint64_t li = blkno & (rfs::bitmap_block_bits - 1);
            return ((page[li >> 3] >> (li & 7)) & 1u) != 0;
        };
        /* bnd−1 与 bnd 分属两个位图块：跨界 run 的两半都必须回写到位 */
        const bool rb = bitset(a) && bitset(bnd - 1) && bitset(bnd);
        w2_check(rb && bitset(b + 511) && bitset(d) && bitset(d + 511),
                 "f. 整幅回写对拍：跨边界 A/B 与尾段 D 位重挂载后仍占用");

        uint64_t nb = 0;
        rc = m2.blk_alloc(1, 0, &nb);
        w2_check(rc == RC_ERR_NO_BLOCK, "g. 冷启动全区满 → 已分配块不重复发放");
        rc = m2.blk_free(a, a_count);
        w2_check(rc == RC_OK, "g. 近端 free(a_count)（竞技场归还）");
        rc = m2.blk_alloc(a_count, 0, &nb);
        w2_check(rc == RC_OK && nb == a, "g. 近端同区间再分配命中（唯一 run）");
        m2.shutdown();
    }
}

} // namespace

/* ════════════════════════════════════════════════════════════════
 * W3 套件：dentry（XXH64 / lookup / create / 重名 / 名字限制 / 叶满 / 持久化）
 * 要求 fresh 卷（mkfs 后未分配）；用 `selftest <img> w3` 单独跑。
 * ════════════════════════════════════════════════════════════════ */
namespace {

int g_w3_fail = 0;

void w3_check(bool ok, const char* what)
{
    printf("[W3] %-64s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) ++g_w3_fail;
}

void w3_suite(rfs::mount& m)
{
    printf("== W3 套件（dentry / 建 inode）==\n");

    /* a. XXH64(seed=0) 公开向量 */
    {
        struct vec { const char* s; uint64_t h; };
        const vec v[] = {
            {"",    0xEF46DB3751D8E999ULL},
            {"a",   0xD24EC4F1A98C6E5BULL},
            {"abc", 0x44BC2CF5AD770999ULL},
        };
        bool ok = true;
        for (const auto& e : v)
            ok = ok && (rfs::xxh64_seed0(e.s, __builtin_strlen(e.s)) == e.h);
        w3_check(ok, "a. XXH64(seed=0) 公开向量（\"\"/\"a\"/\"abc\"）");
    }

    /* b. fresh 卷 lookup 未命中 */
    uint64_t ino = 0;
    int rc = rfs::dentry_lookup(m, "/init.log", &ino);
    w3_check(rc == RC_ERR_NOT_FOUND, "b. fresh 卷 lookup /init.log → NOT_FOUND");

    /* c. create → ino=1（fr 首槽）、lookup 命中、inode 内容正确、fr 计数 -1 */
    const uint64_t free0 = m.fr_alloc_.free_inodes();
    rc = rfs::dentry_create(m, "/init.log", &ino);
    bool okc = (rc == RC_OK && ino == 1);
    uint64_t ino2 = 0;
    okc = okc && rfs::dentry_lookup(m, "init.log", &ino2) == RC_OK && ino2 == ino;
    {
        raven_Inode_t ni{};
        okc = okc && rfs::inode_read(m, ino, &ni);
        okc = okc && RFS_INO1_GET_TYPE(ni.word1) == INODE_TYPE_REGULAR &&
              ni.size == 0 && ni.data_root == PTR_INVALID;
    }
    okc = okc && m.fr_alloc_.free_inodes() == free0 - 1;
    w3_check(okc, "c. create /init.log → ino=1、lookup 命中、inode=REGULAR/size0、fr-1");

    /* d. 重名 → EXIST，零副作用 */
    rc = rfs::dentry_create(m, "init.log", &ino2);
    w3_check(rc == RC_ERR_EXIST && m.fr_alloc_.free_inodes() == free0 - 1,
             "d. 重名 create → EXIST，fr 计数不变");

    /* e. 名字边界：41B → NAME_LEN；嵌套/空 → NAME_INVALID（均在分配前拒绝） */
    {
        char long_name[42];
        for (int i = 0; i < 41; ++i) long_name[i] = 'x';
        long_name[41] = '\0';
        const bool e1 = rfs::dentry_create(m, long_name, &ino2) == RC_ERR_NAME_LEN;
        const bool e2 = rfs::dentry_create(m, "a/b/c", &ino2) == RC_ERR_NAME_INVALID;
        const bool e3 = rfs::dentry_create(m, "/", &ino2) == RC_ERR_NAME_INVALID;
        /* 一级嵌套现在合法：父目录 "a" 不存在 ⇒ NOT_FOUND（不是 NAME_INVALID） */
        const bool e4 = rfs::dentry_create(m, "a/b", &ino2) == RC_ERR_NOT_FOUND;
        w3_check(e1 && e2 && e3 && e4 && m.fr_alloc_.free_inodes() == free0 - 1,
                 "e. 41B→NAME_LEN / 二级嵌套→NAME_INVALID / 空→NAME_INVALID / 缺父→NOT_FOUND");
    }

    /* f. 填满根叶（上限 126；已用 1）→ 再插触发叶分裂 + 建新根（W3 多级树） */
    {
        char nm[16];
        int made = 0;
        for (uint32_t i = 1; i < rfs::dentry_leaf_entries_max; ++i) {
            __builtin_snprintf(nm, sizeof(nm), "f%u", (unsigned)i);
            uint64_t x = 0;
            if (rfs::dentry_create(m, nm, &x) == RC_OK) ++made;
        }
        const uint64_t free_full = m.fr_alloc_.free_inodes();
        uint64_t x = 0;
        const int rc_full = rfs::dentry_create(m, "overflow", &x);
        uint64_t probe = 0;
        uint32_t depth = 0;
        rfs::dentry_stats st{};
        const bool stats_ok = rfs::dentry_tree_stats(m, &st) == RC_OK;
        bool all_hit = (rfs::dentry_lookup(m, "overflow", &probe) == RC_OK && probe == x);
        for (uint32_t i = 1; i < rfs::dentry_leaf_entries_max && all_hit; ++i) {
            __builtin_snprintf(nm, sizeof(nm), "f%u", (unsigned)i);
            uint64_t y = 0;
            all_hit = rfs::dentry_lookup(m, nm, &y) == RC_OK;
        }
        const bool okf = (made == (int)rfs::dentry_leaf_entries_max - 1) &&
                         (rc_full == RC_OK) &&
                         (m.fr_alloc_.free_inodes() == free_full - 1) &&
                         all_hit && stats_ok &&
                         rfs::dentry_tree_depth(m, &depth) == RC_OK && depth == 2 &&
                         st.depth == 2 && st.inner_nodes == 1 && st.leaves == 2 &&
                         st.entries == 127;
        printf("     f: depth=%u inner=%u leaves=%u entries=%lu\n", st.depth,
               st.inner_nodes, st.leaves, (unsigned long)st.entries);
        w3_check(okf, "f. 叶满 126 → 分裂 + 建新根（depth=2/2 叶/1 内/127 条全命中）");
    }

    /* g. fr.sync + 重挂载：dentry 与 inode 持久化 */
    {
        const bool sync_ok = (m.fr_alloc_.sync() == RC_OK);
        rfs::mount m2;
        int r2 = -1;
        const bool boot_ok = m2.boot(m.io_.dev(), &r2, rfs_host_env()) && r2 == RC_OK;
        bool hit = false;
        if (boot_ok) {
            uint64_t got = 0;
            hit = (rfs::dentry_lookup(m2, "/init.log", &got) == RC_OK && got == 1);
            raven_Inode_t in{};
            hit = hit && rfs::inode_read(m2, got, &in) && in.size == 0;
            m2.shutdown();
        }
        w3_check(sync_ok && boot_ok && hit, "g. sync + 重挂载：dentry/inode 持久化");
    }
}

} // namespace

/* ════════════════════════════════════════════════════════════════
 * W3d 套件：一级子目录（mkdir / 子目录内 create / 子目录树分裂 / 持久化）
 * 要求 fresh 卷；`selftest <img> w3d`。
 *
 * 为什么单独一套：init 日志现在落到卷内 `sparrowOS_logs/`，这条路径上
 * 「目录 inode 的 data_root 会随子目录树分裂被改写」是最容易写错的地方
 * （写错 = 目录内容整体丢失，而根目录的日志看起来一切正常）。
 * ════════════════════════════════════════════════════════════════ */
namespace {

int g_w3d_fail = 0;

void w3d_check(bool ok, const char* what)
{
    printf("[W3d] %-64s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) ++g_w3d_fail;
}

bool inode_is_dir(rfs::mount& m, uint64_t ino, raven_Inode_t* out)
{
    raven_Inode_t in{};
    if (!rfs::inode_read(m, ino, &in)) return false;
    if (out != nullptr) *out = in;
    return RFS_INO1_GET_TYPE(in.word1) == INODE_TYPE_DIR;
}

void w3d_suite(rfs::mount& m)
{
    printf("== W3d 套件（一级子目录 / mkdir）==\n");

    raven_Inode_t root_before{};
    const bool root_read = rfs::inode_read(m, RFS_ROOT_INODE_IDX, &root_before);

    /* a. mkdir 根下 → DIR inode，POSIX 计数正确，父目录 size/link_count 各 +1 */
    uint64_t dino = 0;
    int rc = rfs::dentry_mkdir(m, "/sparrowOS_logs", &dino);
    raven_Inode_t din{};
    const bool dir_ok = (rc == RC_OK) && inode_is_dir(m, dino, &din) &&
                        din.link_count == 2 && din.size == 0 &&
                        din.data_root != PTR_INVALID;
    uint64_t hit = 0;
    const bool hit_ok = rfs::dentry_lookup(m, "/sparrowOS_logs", &hit) == RC_OK && hit == dino;
    raven_Inode_t root_after{};
    const bool cnt_ok = rfs::inode_read(m, RFS_ROOT_INODE_IDX, &root_after) &&
                        root_after.size == root_before.size + 1 &&
                        root_after.link_count == root_before.link_count + 1;
    printf("     a: dino=%lu link=%u size=%lu tree_root=%lu\n",
           (unsigned long)dino, din.link_count, (unsigned long)din.size,
           (unsigned long)din.data_root);
    w3d_check(root_read && dir_ok && hit_ok && cnt_ok,
              "a. mkdir /sparrowOS_logs → DIR/link=2/size=0，父 size+1 link+1");

    /* b. 重名 mkdir → EXIST */
    {
        uint64_t x = 0;
        const uint64_t free0 = m.fr_alloc_.free_inodes();
        const bool ok = rfs::dentry_mkdir(m, "sparrowOS_logs", &x) == RC_ERR_EXIST &&
                        m.fr_alloc_.free_inodes() == free0;
        w3d_check(ok, "b. 重名 mkdir → EXIST（零副作用）");
    }

    /* c. 子目录内 create + lookup；根目录里不该有同名条目（目录隔离） */
    uint64_t fino = 0;
    rc = rfs::dentry_create(m, "/sparrowOS_logs/init_log_deadbeef.log", &fino);
    {
        uint64_t a = 0, b = 0;
        const bool ok = (rc == RC_OK) &&
                        rfs::dentry_lookup(m, "/sparrowOS_logs/init_log_deadbeef.log", &a) == RC_OK &&
                        a == fino &&
                        rfs::dentry_lookup(m, "/init_log_deadbeef.log", &b) == RC_ERR_NOT_FOUND;
        raven_Inode_t fi{};
        const bool reg = rfs::inode_read(m, fino, &fi) &&
                         RFS_INO1_GET_TYPE(fi.word1) == INODE_TYPE_REGULAR;
        w3d_check(ok && reg, "c. 子目录 create/lookup 命中，根目录看不到同一名字");
    }

    /* d. 父目录不存在 → NOT_FOUND 且零副作用 */
    {
        const uint64_t free0 = m.fr_alloc_.free_inodes();
        uint64_t x = 0;
        const bool ok = rfs::dentry_create(m, "/nope/x.log", &x) == RC_ERR_NOT_FOUND &&
                        m.fr_alloc_.free_inodes() == free0;
        w3d_check(ok, "d. 父目录不存在 → NOT_FOUND（零副作用）");
    }

    /* e. 子目录树分裂：126 条 → 再插 1 条触发叶分裂 + 新根，
     *    子目录 inode 的 data_root（ddentry 树根）必须被改写，且全命中 */
    {
        raven_Inode_t d0{};
        (void)rfs::inode_read(m, dino, &d0);
        const uint64_t old_root = d0.data_root;

        char nm[64];
        int made = 0;
        for (uint32_t i = 1; i + 1 <= rfs::dentry_leaf_entries_max; ++i) {
            __builtin_snprintf(nm, sizeof(nm), "/sparrowOS_logs/f%u", (unsigned)i);
            uint64_t x = 0;
            if (rfs::dentry_create(m, nm, &x) == RC_OK) ++made;
        }
        uint64_t ovf = 0;
        const int rc_ovf = rfs::dentry_create(m, "/sparrowOS_logs/overflow", &ovf);

        bool all_hit = true;
        for (uint32_t i = 1; i + 1 <= rfs::dentry_leaf_entries_max && all_hit; ++i) {
            __builtin_snprintf(nm, sizeof(nm), "/sparrowOS_logs/f%u", (unsigned)i);
            uint64_t y = 0;
            all_hit = rfs::dentry_lookup(m, nm, &y) == RC_OK;
        }
        uint64_t probe = 0;
        all_hit = all_hit && rfs::dentry_lookup(m, "/sparrowOS_logs/overflow", &probe) == RC_OK &&
                  probe == ovf;

        raven_Inode_t d1{};
        const bool root_moved = rfs::inode_read(m, dino, &d1) &&
                                d1.data_root != old_root && d1.data_root != PTR_INVALID;
        /* 根目录的树根不该被这次分裂动到（隔离性） */
        raven_Inode_t r2{};
        const bool root_untouched = rfs::inode_read(m, RFS_ROOT_INODE_IDX, &r2) &&
                                    r2.data_root == root_after.data_root;
        printf("     e: 子目录树根 %lu → %lu, made=%d entries=%lu\n",
               (unsigned long)old_root, (unsigned long)d1.data_root, made,
               (unsigned long)d1.size);
        w3d_check(rc_ovf == RC_OK && all_hit && root_moved && root_untouched,
                  "e. 子目录叶满分裂：目录 inode 的树根改写、根目录树根不动、全命中");
    }

    /* f. 再建一个目录并往里写：验证 mkdir 在「已有分裂过的兄弟目录」下也正常 */
    {
        uint64_t d2 = 0;
        uint64_t f2 = 0;
        const bool ok = rfs::dentry_mkdir(m, "/sparrowOS_logs_old", &d2) == RC_OK &&
                        rfs::dentry_create(m, "/sparrowOS_logs_old/init_log_1.log", &f2) == RC_OK;
        uint64_t a = 0;
        w3d_check(ok && rfs::dentry_lookup(m, "/sparrowOS_logs_old/init_log_1.log", &a) == RC_OK &&
                  a == f2, "f. 第二个目录 + 其下 create（兄弟目录互不影响）");
    }

    /* g. sync + 重挂载：目录与文件都还在（持久化） */
    {
        const bool sync_ok = (m.fr_alloc_.sync() == RC_OK);
        rfs::mount m2;
        int r2 = -1;
        const bool boot_ok = m2.boot(m.io_.dev(), &r2, rfs_host_env()) && r2 == RC_OK;
        bool ok = false;
        if (boot_ok) {
            uint64_t d = 0, f = 0;
            raven_Inode_t di{};
            ok = rfs::dentry_lookup(m2, "/sparrowOS_logs", &d) == RC_OK &&
                 inode_is_dir(m2, d, &di) &&
                 rfs::dentry_lookup(m2, "/sparrowOS_logs/overflow", &f) == RC_OK &&
                 rfs::dentry_lookup(m2, "/sparrowOS_logs_old/init_log_1.log", &f) == RC_OK;
            m2.shutdown();
        }
        w3d_check(sync_ok && boot_ok && ok, "g. sync + 重挂载：子目录及其文件持久化");
    }
}

} // namespace

/* ════════════════════════════════════════════════════════════════
 * W3b 套件：dentry 多级 B+tree（400 文件：叶分裂多轮 / 根生长 /
 * 持久化 / 权限固定 / 分裂失败回滚）
 * 要求 fresh 卷；`selftest <img> w3b`。
 * ════════════════════════════════════════════════════════════════ */
namespace {

int g_w3b_fail = 0;

void w3b_check(bool ok, const char* what)
{
    printf("[W3b] %-64s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) ++g_w3b_fail;
}

constexpr uint32_t w3b_files = 400;

void w3b_name(uint32_t i, char* out, size_t cap)
{
    __builtin_snprintf(out, cap, "f%03u", i);
}

bool w3b_lookup_all(rfs::mount& m, uint32_t n)
{
    char nm[16];
    for (uint32_t i = 0; i < n; ++i) {
        w3b_name(i, nm, sizeof(nm));
        uint64_t ino = 0;
        if (rfs::dentry_lookup(m, nm, &ino) != RC_OK) {
            printf("     lookup miss: %s\n", nm);
            return false;
        }
    }
    return true;
}

void w3b_suite(fake_device* dev)
{
    printf("== W3b 套件（dentry 多级树：400 文件 / 分裂 / 根生长 / 权限 / 回滚）==\n");

    rfs::mount m;
    int res = -1;
    if (!m.boot(dev, &res, rfs_host_env()) || res != RC_OK) {
        w3b_check(false, "0. 挂载 fresh 卷");
        return;
    }

    /* 1. 400 个文件（连续创建 → 叶分裂多轮 + 根生长一次） */
    uint32_t created = 0;
    int first_bad = RC_OK;
    {
        char nm[16];
        for (uint32_t i = 0; i < w3b_files; ++i) {
            w3b_name(i, nm, sizeof(nm));
            uint64_t ino = 0;
            const int rc = rfs::dentry_create(m, nm, &ino);
            if (rc != RC_OK) { first_bad = rc; break; }
            ++created;
        }
    }
    rfs::dentry_stats st{};
    const int src = rfs::dentry_tree_stats(m, &st);
    printf("     tree: depth=%u inner=%u leaves=%u entries=%lu (created=%u)\n",
           st.depth, st.inner_nodes, st.leaves, (unsigned long)st.entries, created);
    w3b_check(created == w3b_files && first_bad == RC_OK,
              "1. 创建 400 个 f%03u 文件全部 RC_OK");

    uint32_t depth = 0;
    const int drc = rfs::dentry_tree_depth(m, &depth);
    w3b_check(src == RC_OK && drc == RC_OK && st.entries == w3b_files && st.depth >= 2 &&
                  depth >= 2 && st.depth == depth && st.inner_nodes >= 1 && st.leaves >= 4,
              "2. 树结构自校验（父链/路由/叶链/复合序）+ depth ≥ 2");

    w3b_check(w3b_lookup_all(m, w3b_files), "3. 400 个名字全部 lookup 命中");

    /* 4. 重复名 → EXIST，零副作用 */
    {
        uint64_t ino = 0;
        const uint64_t fr0 = m.fr_alloc_.free_inodes();
        const int rc = rfs::dentry_create(m, "f000", &ino);
        w3b_check(rc == RC_ERR_EXIST && m.fr_alloc_.free_inodes() == fr0,
                  "4. 重复名 create → EXIST（fr 计数不变）");
    }

    /* 5. 权限固定：uid=gid=0 / mode=0744 / REGULAR / nlink=1（400 个全量核） */
    {
        bool ok = true;
        for (uint32_t i = 0; i < w3b_files && ok; ++i) {
            char nm[16];
            w3b_name(i, nm, sizeof(nm));
            uint64_t ino = 0;
            raven_Inode_t in{};
            ok = rfs::dentry_lookup(m, nm, &ino) == RC_OK && rfs::inode_read(m, ino, &in) &&
                 in.uid == 0 && in.gid == 0 && RFS_MODE_GET(in.mode_xattr) == 0744 &&
                 RFS_INO1_GET_TYPE(in.word1) == INODE_TYPE_REGULAR && in.link_count == 1 &&
                 in.size == 0 && in.data_root == PTR_INVALID;
        }
        w3b_check(ok, "5. inode 权限固定 uid=0/gid=0/mode=0744（400 个全量核）");
    }

    /* 6. 分裂失败回滚：在每个写位置注入一次 IO 失败 → 树零改动、名字不残留。
     *    k=0/1 命中 inode/叶写；k≥2 只在“本次插入触发分裂”时命中（后续名字继续
     *    插，分裂一定会发生，故 k≥2 也会被覆盖）——逐个失败都必须原地复原。 */
    {
        bool ok = true;
        uint32_t io_hits = 0;
        uint32_t ok_inserts = 0;
        rfs::dentry_stats base{};
        ok = ok && rfs::dentry_tree_stats(m, &base) == RC_OK && base.entries == w3b_files;
        char nm[16];
        for (uint32_t i = 0; i < 160 && ok; ++i) {
            __builtin_snprintf(nm, sizeof(nm), "g%03u", i);
            rfs::dentry_stats before{};
            ok = ok && rfs::dentry_tree_stats(m, &before) == RC_OK;
            uint64_t ino = 0;
            dev->fail_write_once_after(i % 6u);
            const int rc = rfs::dentry_create(m, nm, &ino);
            dev->fail_clear();                  /* 解除注入（含未命中时残留的挂账） */
            rfs::dentry_stats after{};
            const int s2 = rfs::dentry_tree_stats(m, &after);
            uint64_t probe = 0;
            const int lrc = rfs::dentry_lookup(m, nm, &probe);
            if (rc == 0) {
                ++ok_inserts;
                ok = ok && lrc == RC_OK && s2 == RC_OK && after.entries == before.entries + 1;
                continue;
            }
            if (rc != RC_ERR_IO) {
                printf("     6: unexpected rc=%d at i=%u\n", rc, i);
                ok = false;
                break;
            }
            ++io_hits;
            if (s2 != RC_OK || after.depth != before.depth ||
                after.entries != before.entries || after.leaves != before.leaves ||
                after.inner_nodes != before.inner_nodes || lrc != RC_ERR_NOT_FOUND) {
                printf("     6: rollback mismatch i=%u k=%u (stats %d, depth %u→%u, "
                       "entries %lu→%lu, leaves %u→%u, lookup %d)\n",
                       i, i % 6u, s2, before.depth, after.depth,
                       (unsigned long)before.entries, (unsigned long)after.entries,
                       before.leaves, after.leaves, lrc);
                ok = false;
            }
        }
        printf("     rollback: io_hits=%u ok_inserts=%u\n", io_hits, ok_inserts);
        ok = ok && io_hits >= 6 && w3b_lookup_all(m, w3b_files);
        w3b_check(ok, "6. 分裂/插入 IO 失败注入 → 原地回滚（树/条目/命中全不变）");
    }

    /* 7. sync + 重挂载：400 个名字仍全部命中、树结构不变 */
    {
        const bool sync_ok = (m.fr_alloc_.sync() == RC_OK);
        const bool bsync = (m.blk_bitmap_flush() == RC_OK);
        rfs::dentry_stats st1{};
        const bool st_ok = rfs::dentry_tree_stats(m, &st1) == RC_OK;
        m.shutdown();

        rfs::mount m2;
        int r2 = -1;
        const bool boot_ok = m2.boot(dev, &r2, rfs_host_env()) && r2 == RC_OK;
        rfs::dentry_stats st2{};
        const bool st2_ok = boot_ok && rfs::dentry_tree_stats(m2, &st2) == RC_OK;
        const bool hit = st2_ok && w3b_lookup_all(m2, w3b_files);
        printf("     remount: depth=%u inner=%u leaves=%u entries=%lu\n", st2.depth,
               st2.inner_nodes, st2.leaves, (unsigned long)st2.entries);
        if (boot_ok) m2.shutdown();
        w3b_check(sync_ok && bsync && st_ok && boot_ok && st2_ok && hit &&
                      st2.depth == st1.depth && st2.leaves == st1.leaves &&
                      st2.inner_nodes == st1.inner_nodes,
                  "7. sync + 重挂载：400 个名字全命中、树形与深度不变");
    }
}

} // namespace

/* ════════════════════════════════════════════════════════════════
 * W3c 套件：分裂 / 根生长的确定性覆盖（自造满叶 + 满内节点）
 *
 * 为什么需要：mkfs 卷 1024 inode ⇒ 正常路径最多 1024 条 dentry，而“内节点分裂
 * （127 hints）”需要 ≥ 126 片叶 ≈ 8000 条 —— 宿主上不可达。本套件用测试专用的
 * 造树器直接在盘上摆出「126 片叶 + 1 内节点」的形状（条目指向同一个假 inode，
 * 只验树机械），从而真实走到：
 *   · 叶分裂 + 父 hint 更新（根尚未溢出）；
 *   · 叶分裂 → 父（根内节点）溢出 → 内节点分裂（64 个子节点改父）→ 建新根 → depth 3；
 *   · 上述每一步的 IO 失败回滚（含“改到一半”的子节点父指针撤销）。
 * 造树只改测试镜像，不属于实现路径；`selftest <img> w3c`（fresh 卷）。
 * ════════════════════════════════════════════════════════════════ */
namespace {

int g_w3c_fail = 0;

void w3c_check(bool ok, const char* what)
{
    printf("[W3c] %-64s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) ++g_w3c_fail;
}

struct w3c_kv {
    uint64_t h;
    char     nm[16];
};

struct w3c_tree {
    std::vector<uint64_t> nodes;      ///< 本次构造的全部分配块（释放用）
    std::vector<uint64_t> leaf_max;   ///< 每片叶的最大 hash
    uint64_t root     = 0;
    uint64_t entries  = 0;
};

void w3c_release(rfs::mount& m, w3c_tree* t)
{
    for (uint64_t b : t->nodes) (void)m.blk_free(b, 2);
    t->nodes.clear();
    t->leaf_max.clear();
}

/**
 * 造一棵 dentry 树：leaves-1 片叶各 63 条 + 最后一片 last_cnt 条；
 * leaves == 1 → 单根叶（root=1，ptrs[1] = ".."），否则根内节点 + 各叶。
 * 条目指向假 inode（1），名字 k%05u 按 (hash,name) 全局排序后顺序切片。
 */
bool w3c_build(rfs::mount& m, uint32_t leaves, uint32_t last_cnt, w3c_tree* t)
{
    if (leaves == 0 || last_cnt == 0 || last_cnt > 126) return false;

    const uint32_t per_leaf = 63;
    const uint64_t total = (uint64_t)per_leaf * (leaves - 1) + last_cnt;

    std::vector<w3c_kv> all((size_t)total);
    {
        char nm[16];
        for (uint64_t i = 0; i < total; ++i) {
            __builtin_snprintf(nm, sizeof(nm), "k%05lu", (unsigned long)i);
            all[(size_t)i].h = rfs::dentry_name_hash(nm);
            __builtin_memset(all[(size_t)i].nm, 0, sizeof(all[(size_t)i].nm));
            __builtin_memcpy(all[(size_t)i].nm, nm, __builtin_strlen(nm));
        }
    }
    std::sort(all.begin(), all.end(), [](const w3c_kv& a, const w3c_kv& b) {
        if (a.h != b.h) return a.h < b.h;
        return __builtin_strcmp(a.nm, b.nm) < 0;
    });

    std::vector<uint64_t> leaf_blks;
    leaf_blks.reserve(leaves);
    for (uint32_t i = 0; i < leaves; ++i) {
        uint64_t blk = 0;
        const int brc = m.blk_alloc(2, 1, &blk);
        if (brc != RC_OK) {
            printf("     build 失败 leaf#%u blk_alloc rc=%d floor=%lu ds=%lu de=%lu\n",
                   i, brc, (unsigned long)m.meta_floor_, (unsigned long)m.data_start_,
                   (unsigned long)m.data_end_);
            return false;
        }
        t->nodes.push_back(blk);
        leaf_blks.push_back(blk);
    }
    const bool single = (leaves == 1);
    uint64_t root_blk = leaf_blks[0];
    if (!single) {
        const int brc = m.blk_alloc(2, 1, &root_blk);
        if (brc != RC_OK) {
            printf("     build 失败 inner blk_alloc rc=%d floor=%lu\n",
                   brc, (unsigned long)m.meta_floor_);
            return false;
        }
        t->nodes.push_back(root_blk);
    }

    std::vector<uint8_t> buf(8192);
    uint64_t cursor = 0;

    for (uint32_t i = 0; i < leaves; ++i) {
        const uint32_t cnt = (i + 1 == leaves) ? last_cnt : per_leaf;
        __builtin_memset(buf.data(), 0, buf.size());
        auto* leaf = reinterpret_cast<Bptree_ddentry_leaf_node_t*>(buf.data());
        leaf->meta.magics[0] = DENTRY_MAGIC1;
        leaf->meta.magics[1] = DENTRY_MAGIC2;
        leaf->meta.magics[2] = DENTRY_MAGIC3;
        leaf->meta.magics[3] = DENTRY_MAGIC4;
        RFS_PP_SET_COUNT(leaf->meta.parent_ptr, cnt);
        RFS_PP_SET_IS_INNER(leaf->meta.parent_ptr, 0);
        RFS_PP_SET_IS_ROOT(leaf->meta.parent_ptr, single ? 1 : 0);
        RFS_PP_SET_PTR(leaf->meta.parent_ptr, single ? RFS_ROOT_INODE_IDX : root_blk);
        RFS_PTR_SET_ADDR(leaf->meta.ptrs[0], PTR_INVALID);
        if (single) {
            /* 根叶 ptrs[1] = ".."（= 根 inode 自身），与 mkfs 同形 */
            leaf->meta.ptrs[1].v = RFS_PTR_PACK(0, RFS_ROOT_INODE_IDX);
        } else {
            RFS_PTR_SET_ADDR(leaf->meta.ptrs[1],
                             (i == 0) ? PTR_INVALID : leaf_blks[i - 1]);
        }
        RFS_PTR_SET_ADDR(leaf->meta.ptrs[2],
                         (i + 1 == leaves) ? PTR_INVALID : leaf_blks[i + 1]);

        uint64_t last_hash = 0;
        for (uint32_t j = 0; j < cnt; ++j) {
            const w3c_kv& kv = all[(size_t)cursor++];
            const uint32_t nl = (uint32_t)__builtin_strlen(kv.nm);
            ddentry_t e{};
            e.hash = kv.h;
            RFS_PTR_SET_ADDR(e.inode_ptr, 1);       /* 假 inode：只验树机械 */
            RFS_PTR_SET_FREE(e.inode_ptr, nl);
            __builtin_memcpy(e.name, kv.nm, nl);
            e.full_char_remain_offset = PTR_INVALID;
            __builtin_memcpy(&leaf->entries[j], &e, sizeof(e));
            last_hash = kv.h;
        }
        t->leaf_max.push_back(last_hash);
        if (!m.io_.write_piece(leaf_blks[i], buf.data())) return false;
    }

    if (!single) {
        __builtin_memset(buf.data(), 0, buf.size());
        auto* inner = reinterpret_cast<Bptree_ddentry_inner_node_t*>(buf.data());
        inner->meta.magics[0] = DENTRY_MAGIC1;
        inner->meta.magics[1] = DENTRY_MAGIC2;
        inner->meta.magics[2] = DENTRY_MAGIC3;
        inner->meta.magics[3] = DENTRY_MAGIC4;
        RFS_PP_SET_COUNT(inner->meta.parent_ptr, (uint16_t)leaves);
        RFS_PP_SET_IS_INNER(inner->meta.parent_ptr, 1);
        RFS_PP_SET_IS_ROOT(inner->meta.parent_ptr, 1);
        RFS_PP_SET_PTR(inner->meta.parent_ptr, RFS_ROOT_INODE_IDX);
        inner->meta.ptrs[1].v = RFS_PTR_PACK(0, RFS_ROOT_INODE_IDX);   /* ".." */
        for (uint32_t i = 0; i < leaves; ++i) {
            inner->hints[i].hash_max = t->leaf_max[i];
            RFS_PTR_SET_ADDR(inner->hints[i].sub_ptr, leaf_blks[i]);
        }
        if (!m.io_.write_piece(root_blk, buf.data())) return false;
    }

    raven_Inode_t ri{};
    if (!rfs::inode_read(m, RFS_ROOT_INODE_IDX, &ri)) return false;
    ri.data_root = root_blk;
    if (!rfs::inode_write(m, RFS_ROOT_INODE_IDX, ri)) return false;

    m.g.root_dentry_blk = root_blk;
    t->root    = root_blk;
    t->entries = total;
    return true;
}

/// 盘上位图里 used 的块数（先 sync 把窗口写回；UINT64_MAX = 读失败）。
/// 用来证明分裂不会漏块：成功分裂新增的 used 块必须恰等于新节点块数。
uint64_t w3c_used_blocks(rfs::mount& m)
{
    if (m.blk_bitmap_flush() != RC_OK) return ~0ULL;
    std::vector<uint8_t> bm((size_t)(m.g.bitmap_blocks * rfs::fs_block_bytes));
    if (!m.io_.read_blocks(m.g.bitmap_start, m.g.bitmap_blocks, bm.data())) return ~0ULL;
    uint64_t used = 0;
    for (uint64_t i = 0; i < m.g.total_blocks; ++i) {
        if (bm[(size_t)(i >> 3)] & (uint8_t)(1u << (i & 7))) ++used;
    }
    return used;
}

/// 挑一个路由到「最后一片（满）叶」的新名字：hash ∈ (上一片叶最大, 最后一片叶最大]
bool w3c_pick_in_last_leaf(const w3c_tree& t, char* out, size_t cap)
{
    if (t.leaf_max.size() < 2) {
        __builtin_snprintf(out, cap, "zzz");
        return true;
    }
    const uint64_t lo = t.leaf_max[t.leaf_max.size() - 2];
    const uint64_t hi = t.leaf_max.back();
    char nm[16];
    for (uint32_t i = 0; i < 400000; ++i) {
        __builtin_snprintf(nm, sizeof(nm), "zz%06u", i);
        const uint64_t h = rfs::dentry_name_hash(nm);
        if (h > lo && h <= hi) {
            __builtin_memcpy(out, nm, __builtin_strlen(nm) + 1);
            return true;
        }
    }
    return false;
}

/**
 * 分裂场景的完整验证：
 *   labels/leaves/last_cnt 决定造树形状；k_lo..k_hi 为注入的写位置；
 *   expect_depth 是分裂成功后的树高。
 */
void w3c_run(const char* label, fake_device* dev, uint32_t leaves, uint32_t last_cnt,
             uint32_t expect_depth, uint32_t expect_new_nodes, uint32_t k_lo, uint32_t k_hi)
{
    rfs::mount m;
    int res = -1;
    if (!m.boot(dev, &res, rfs_host_env()) || res != RC_OK) {
        w3c_check(false, label);
        return;
    }

    w3c_tree t;
    bool ok = w3c_build(m, leaves, last_cnt, &t);
    rfs::dentry_stats st0{};
    ok = ok && rfs::dentry_tree_stats(m, &st0) == RC_OK && st0.entries == t.entries;
    printf("     [%s] craft: leaves=%u last=%u entries=%lu depth=%u inner=%u\n", label,
           leaves, last_cnt, (unsigned long)t.entries, st0.depth, st0.inner_nodes);

    char nm[16] = {};
    ok = ok && w3c_pick_in_last_leaf(t, nm, sizeof(nm));

    /* a. 逐写位置注入失败 → 树零改动 */
    uint32_t hits = 0;
    for (uint32_t k = k_lo; ok && k <= k_hi; ++k) {
        w3c_release(m, &t);
        ok = w3c_build(m, leaves, last_cnt, &t) || (ok = false);
        if (!ok) break;
        rfs::dentry_stats before{};
        ok = rfs::dentry_tree_stats(m, &before) == RC_OK;

        uint64_t ino = 0;
        dev->fail_write_once_after(k);
        const int rc = rfs::dentry_create(m, nm, &ino);
        dev->fail_clear();

        rfs::dentry_stats after{};
        const int s2 = rfs::dentry_tree_stats(m, &after);
        uint64_t probe = 0;
        const int lrc = rfs::dentry_lookup(m, nm, &probe);

        if (rc == RC_ERR_IO) {
            ++hits;
            if (s2 != RC_OK || after.depth != before.depth ||
                after.entries != before.entries || after.leaves != before.leaves ||
                after.inner_nodes != before.inner_nodes || lrc != RC_ERR_NOT_FOUND) {
                printf("     [%s] rollback mismatch k=%u (stats %d depth %u→%u "
                       "entries %lu→%lu leaves %u→%u lookup %d)\n",
                       label, k, s2, before.depth, after.depth,
                       (unsigned long)before.entries, (unsigned long)after.entries,
                       before.leaves, after.leaves, lrc);
                ok = false;
            }
        } else if (rc == RC_OK) {
            printf("     [%s] k=%u 未命中（该次插入无此写位置）\n", label, k);
        } else {
            printf("     [%s] k=%u unexpected rc=%d\n", label, k, rc);
            ok = false;
        }
    }

    /* c. 分配失败（NO_BLOCK）：卷满 → 分裂预算池「分配一半后失败」→
     *    已分配的预算块必须归还、树零改动、名字不残留。 */
    if (ok) {
        w3c_release(m, &t);
        ok = w3c_build(m, leaves, last_cnt, &t) || (ok = false);
    }
    if (ok) {
        rfs::dentry_stats before{};
        ok = rfs::dentry_tree_stats(m, &before) == RC_OK;
        const uint64_t used0 = w3c_used_blocks(m);

        struct fill_blk {
            uint64_t base;
            uint64_t got;
        };
        std::vector<fill_blk> filler;
        for (int guard = 0; ok && guard < 200000; ++guard) {
            uint64_t b = 0, got = 0;
            const int frc = m.blk_alloc_soft(1u << 20, &b, &got);
            if (frc == RC_ERR_NO_BLOCK) break;
            if (frc != RC_OK) {
                /* 异常中断（非 NO_BLOCK）：把已交付的 run 一并打出来对账 */
                printf("     [%s] fill 异常中断 rc=%d iter=%d delivered:",
                       label, frc, guard);
                for (auto& f : filler)
                    printf(" [%lu,+%lu)", f.base, f.got);
                printf("\n");
                ok = false;
                break;
            }
            filler.push_back(fill_blk{b, got});
        }

        /* 放开恰好一个 2 块对齐的空闲 run：预算池拿到第一块后第二块必失败 */
        bool opened = false;
        for (auto& f : filler) {
            if ((f.base & 1ULL) == 0 && f.got >= 2) {
                ok = ok && m.blk_free(f.base, 2) == RC_OK;
                f.base += 2;
                f.got  -= 2;
                opened = true;
                break;
            }
        }
        const uint64_t used1 = w3c_used_blocks(m);

        uint64_t ino = 0;
        const int rc = rfs::dentry_create(m, nm, &ino);
        rfs::dentry_stats after{};
        const int s2 = rfs::dentry_tree_stats(m, &after);
        uint64_t probe = 0;
        const int lrc = rfs::dentry_lookup(m, nm, &probe);
        const uint64_t used2 = w3c_used_blocks(m);

        if (rc != RC_ERR_NO_BLOCK) {
            printf("     [%s] alloc-fail rc=%d（want %d）\n", label, rc, RC_ERR_NO_BLOCK);
            uint64_t tf = 0, bf = 0, mm = 0, first = ~0ULL;
            for (uint64_t b = m.data_start_; b < m.data_end_; ++b) {
                const bool tu = m.blk_test(b);
                const bool bu = ((m.bitmap_[b >> 3] >> (b & 7)) & 1u) != 0;
                if (!tu) ++tf;
                if (!bu) ++bf;
                if (tu != bu) { if (!mm) first = b; ++mm; }
            }
            printf("     [%s] 分配失败后对账: tree_free=%lu bitmap_free=%lu "
                   "mismatch=%lu first=%lu\n", label, tf, bf, mm, first);
            ok = false;
        }
        if (s2 != RC_OK || after.depth != before.depth || after.entries != before.entries ||
            after.leaves != before.leaves || lrc != RC_ERR_NOT_FOUND) {
            printf("     [%s] alloc-fail 后树变了（stats %d depth %u→%u entries %lu→%lu "
                   "lookup %d）\n", label, s2, before.depth, after.depth,
                   (unsigned long)before.entries, (unsigned long)after.entries, lrc);
            ok = false;
        }
        if (!opened || used2 != used1) {
            printf("     [%s] 预算块未归还（used %lu → %lu, opened=%d）\n", label,
                   (unsigned long)used1, (unsigned long)used2, (int)opened);
            ok = false;
        }
        for (auto& f : filler) {
            if (f.got != 0) (void)m.blk_free(f.base, f.got);
        }
        (void)m.blk_bitmap_flush();
        printf("     [%s] alloc-fail: rc=%d used=%lu→%lu（filled_runs=%lu）\n", label, rc,
               (unsigned long)used0, (unsigned long)used2, (unsigned long)filler.size());
    }

    /* b. 不注入 → 分裂成功、树高按预期增长、全树自校验、重挂载仍一致 */
    if (ok) {
        w3c_release(m, &t);
        ok = w3c_build(m, leaves, last_cnt, &t) || (ok = false);
    }
    uint64_t new_ino = 0;
    int crc = RC_ERR_STATE;
    rfs::dentry_stats st1{};
    uint64_t used0 = ~0ULL;
    if (ok) {
        used0 = w3c_used_blocks(m);
        ok = used0 != ~0ULL;
    }
    if (ok) {
        crc = rfs::dentry_create(m, nm, &new_ino);
        ok = crc == RC_OK && rfs::dentry_tree_stats(m, &st1) == RC_OK;
        if (ok) {
            uint64_t probe = 0;
            ok = st1.depth == expect_depth && st1.entries == st0.entries + 1 &&
                 st1.leaves == st0.leaves + 1 && rfs::dentry_lookup(m, nm, &probe) == RC_OK &&
                 probe == new_ino;
        }
        /* 块账：成功分裂新增的 used 块 == 新节点块数（预分配的尾部预算已归还，不漏块） */
        const uint64_t used1 = w3c_used_blocks(m);
        if (ok && (used1 == ~0ULL || used1 != used0 + (uint64_t)expect_new_nodes * 2)) {
            printf("     [%s] block delta mismatch: %lu -> %lu (want +%u blocks)\n", label,
                   (unsigned long)used0, (unsigned long)used1, expect_new_nodes * 2u);
            ok = false;
        }
        if (!ok) {
            printf("     [%s] split FAILED rc=%d depth=%u entries=%lu leaves=%u\n", label, crc,
                   st1.depth, (unsigned long)st1.entries, st1.leaves);
        } else {
            printf("     [%s] split ok: depth=%u inner=%u leaves=%u entries=%lu\n", label,
                   st1.depth, st1.inner_nodes, st1.leaves, (unsigned long)st1.entries);
        }
    }

    if (ok) {
        const bool bsync = m.blk_bitmap_flush() == RC_OK;
        m.shutdown();
        rfs::mount m2;
        int r2 = -1;
        rfs::dentry_stats st2{};
        const bool boot_ok = m2.boot(dev, &r2, rfs_host_env()) && r2 == RC_OK;
        const bool st2_ok = boot_ok && rfs::dentry_tree_stats(m2, &st2) == RC_OK;
        uint64_t probe = 0;
        const bool hit = st2_ok && rfs::dentry_lookup(m2, nm, &probe) == RC_OK;
        if (boot_ok) m2.shutdown();
        ok = bsync && boot_ok && st2_ok && hit && st2.depth == st1.depth &&
             st2.entries == st1.entries && st2.inner_nodes == st1.inner_nodes &&
             st2.leaves == st1.leaves;
        if (!ok) printf("     [%s] remount mismatch\n", label);
    } else {
        w3c_release(m, &t);
        m.shutdown();
    }

    printf("     [%s] injected_failures=%u\n", label, hits);
    w3c_check(ok && hits > 0, label);
}

void w3c_suite(fake_device* dev)
{
    printf("== W3c 套件（分裂/根生长确定性覆盖：自造满叶 + 满内节点）==\n");

    /* ① 根叶满（126）→ 叶分裂 + 建新根（depth 1 → 2）；写位置 0..5 */
    w3c_run("root-leaf split", dev, 1, 126, 2, 2, 0, 5);   /* 新叶 + 新根 = 2 节点 */

    /* ② 根内节点 126 hints + 最后一片叶满 → 叶分裂 → 父溢出 → 内节点分裂
     *    （64 个子节点改父）→ 建新根（depth 2 → 3）；写位置 0..10（含改父中途） */
    w3c_run("inner-node split", dev, 126, 126, 3, 3, 0, 10); /* 新叶 + 新内节点 + 新根 = 3 */
}

} // namespace

/* ════════════════════════════════════════════════════════════════
 * W4 套件：entity 句柄面（open(create)/BUSY/close/sync/重挂载 → open 命中 /
 * truncate(0) / 析构兜底）
 * 要求 fresh 卷（mkfs 后未分配）；用 `selftest <img> w4` 单独跑。
 * ════════════════════════════════════════════════════════════════ */
namespace {

int g_w4_fail = 0;

void w4_check(bool ok, const char* what)
{
    printf("[W4] %-64s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) ++g_w4_fail;
}

/* 直读 inode（不经 entity）：临时挂载 → inode_read → 卸载。
 * entity 不暴露句柄内的 inode 映像，观察 close / 析构兜底的落盘结果只能这么读。
 * 只读，不改卷。 */
bool w4_peek_inode(blk::device* dev, uint64_t ino, raven_Inode_t* out)
{
    rfs::mount m;
    int r = -1;
    if (!m.boot(dev, &r, rfs_host_env()) || r != RC_OK) {
        m.shutdown();
        return false;
    }
    const bool ok = rfs::inode_read(m, ino, out);
    m.shutdown();
    return ok;
}

/* 直接改盘上 inode（只给自测造前置态用，不构成实现路径）。 */
bool w4_poke_inode(blk::device* dev, uint64_t ino, const raven_Inode_t& in)
{
    rfs::mount m;
    int r = -1;
    if (!m.boot(dev, &r, rfs_host_env()) || r != RC_OK) {
        m.shutdown();
        return false;
    }
    const bool ok = rfs::inode_write(m, ino, in);
    m.shutdown();
    return ok;
}

/* 造一个「size=160 的 inline 文件」前置态：让 truncate(0) 的元数据重置可观察
 * （不是“刚才本来就是空的”）。data_root 保持 PTR_INVALID（合法 inline 态）。 */
bool w4_make_inline_dirty(blk::device* dev, uint64_t ino)
{
    raven_Inode_t in{};
    if (!w4_peek_inode(dev, ino, &in)) return false;
    if (in.data_root != PTR_INVALID) return false;
    in.size = 160;
    for (int i = 0; i < 160; ++i) in.inline_data[i] = (uint8_t)(i * 7 + 1);
    return w4_poke_inode(dev, ino, in);
}

void w4_suite(blk::device* dev)
{
    printf("== W4 套件（entity open/close/dtor 兜底/sync/truncate）==\n");

    /* 1. open(create)：fresh 卷 fr 首槽 → ino=1；句柄形状合契约；close + sync */
    uint64_t ino = 0;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/init.log");
        bool ok = (res == RC_OK) && f.valid() && f.err == 0 &&
                  f.fs == &fs && f.d_ino == 1;
        ino = f.d_ino;
        ok = ok && fs.close(f) == 0;
        ok = ok && fs.sync() == 0;
        w4_check(ok, "1. open(create) → 有效句柄(err=0, ino=1) + close + sync");
    }
    {
        raven_Inode_t in{};
        const bool ok = w4_peek_inode(dev, ino, &in) &&
                        RFS_INO1_GET_TYPE(in.word1) == INODE_TYPE_REGULAR &&
                        in.size == 0 && in.data_root == PTR_INVALID &&
                        in.link_count == 1;
        w4_check(ok, "1. 落盘 inode = REGULAR / size=0 / INVALID / nlink=1");
    }

    /* 2. 同一 inode 重复 open → BUSY（失败句柄形状：fs=null / d_ino=~0） */
    /* 3. close 后再 open 命中（同 ino）；重复 close → STATE */
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t a = fs.open("/init.log");
        living_file_t b = fs.open("/init.log");
        const bool busy_ok = (res == RC_OK) && a.valid() &&
                             a.d_ino == ino &&
                             b.fs == nullptr &&
                             b.d_ino == living_file_t::invalid_ino &&
                             b.err == -RC_ERR_BUSY;
        w4_check(busy_ok, "2. 同一 inode 再次 open → -RC_ERR_BUSY（fs=null/d_ino=~0）");

        const int close_rc = fs.close(a);
        /* 已关闭的句柄：表里已无该 d_ino → STATE。
         * 注意顺序：必须在**重开同一 inode 之前**验，否则表键（d_ino）与重开
         * 句柄撞车，旧句柄会指向新句柄（契约表 key = d_ino，无代际号）。 */
        const int again_rc = fs.close(a);
        living_file_t c = fs.open("/init.log");
        const bool reopen_ok = (close_rc == 0) && c.valid() &&
                               c.d_ino == ino && c.err == 0;
        w4_check(reopen_ok && again_rc == -RC_ERR_STATE,
                 "3. close 后重开命中（同 ino）；重复 close → -RC_ERR_STATE");
        (void)fs.close(c);
    }

    /* 4. sync 后重挂载（新 entity）→ open 命中、size=0、无 BUSY */
    {
        raven_Inode_t in{};
        const bool size0 = w4_peek_inode(dev, ino, &in) && in.size == 0;
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/init.log");
        const bool ok = size0 && (res == RC_OK) && f.valid() &&
                        f.d_ino == ino && f.err == 0;
        w4_check(ok, "4. sync 后重挂载：open 命中（同 ino / size=0 / 无 BUSY）");
        if (ok) (void)fs.close(f);
    }

    /* 5. truncate：0 → 成功且元数据重置（落盘核对）；
     *    W6 起非 0 尺寸也受支持（此处只验 0 落盘，通用语义归 w6 套件）。 */
    {
        bool ok = w4_make_inline_dirty(dev, ino);
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/init.log");
        ok = ok && (res == RC_OK) && f.valid();
        ok = ok && fs.truncate(f, 0) == 0;
        ok = ok && fs.close(f) == 0;
        w4_check(ok, "5. truncate(0) 成功（W6 起非 0 尺寸归 w6 套件）");
    }
    {
        raven_Inode_t in{};
        bool zeros = true;
        for (int i = 0; i < 160; ++i) zeros = zeros && in.inline_data[i] == 0;
        const bool ok = w4_peek_inode(dev, ino, &in) && in.size == 0 &&
                        in.data_root == PTR_INVALID && zeros;
        w4_check(ok, "5. truncate(0) 落盘 = size=0 / data_root=INVALID / inline 清零");
    }

    /* 6. 析构兜底：open + 改元数据后不 close，直接销毁 entity；
     *    新 entity 重挂载 open 仍命中，且盘上 inode 已被兜底写回（size 归零）。 */
    {
        bool ok = w4_make_inline_dirty(dev, ino);
        {
            int res = -1;
            ravenfs_entity_t fs(dev, &res, rfs_host_env());
            living_file_t f = fs.open("/init.log");
            ok = ok && (res == RC_OK) && f.valid() && f.d_ino == ino;
            ok = ok && fs.truncate(f, 0) == 0;
            /* 不 close：留给 ~ravenfs_entity_t 兜底提交 */
        }
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/init.log");
        ok = ok && (res == RC_OK) && f.valid() && f.d_ino == ino && f.err == 0;
        ok = ok && fs.close(f) == 0;
        raven_Inode_t in{};
        bool zeros = true;
        for (int i = 0; i < 160; ++i) zeros = zeros && in.inline_data[i] == 0;
        ok = ok && w4_peek_inode(dev, ino, &in) && in.size == 0 && zeros &&
             RFS_INO1_GET_TYPE(in.word1) == INODE_TYPE_REGULAR;
        w4_check(ok, "6. 析构兜底：不 close → 重挂载仍命中同 ino 且 inode 已写回(size=0)");
    }

    /* 7. open 名字边界（契约）："." / ".." → NAME_INVALID，且不建文件 */
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t a = fs.open("/.");
        living_file_t b = fs.open("/..");
        const bool ok = (res == RC_OK) &&
                        a.err == -RC_ERR_NAME_INVALID && a.fs == nullptr &&
                        b.err == -RC_ERR_NAME_INVALID && b.fs == nullptr;
        w4_check(ok, "7. open(\"/.\") / open(\"/..\") → -RC_ERR_NAME_INVALID");
    }
}

} // namespace

/* ════════════════════════════════════════════════════════════════
 * W5 套件：inline / direct 数据面（pwrite/pread/lseek/cursor/洞/RMW/
 * 尾锚定/部分认领/truncate(0) 回收/失败原子性）
 * 要求 fresh 卷；`selftest <img> w5`。测试只存在工作区（tests/host/ gitignore）。
 * ════════════════════════════════════════════════════════════════ */
namespace {

int g_w5_fail = 0;

void w5_check(bool ok, const char* what)
{
    printf("[W5] %-64s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) ++g_w5_fail;
}

/* 直接读盘上位图位（调用前该挂载的 dirty 窗必须已 sync；本 helper 自己新挂一次
 * 只读挂载，不参与写者状态）。 */
bool w5_bit_used(blk::device* dev, uint64_t blk)
{
    rfs::mount m;
    int r = -1;
    if (!m.boot(dev, &r, rfs_host_env()) || r != RC_OK) {
        m.shutdown();
        return false;
    }
    uint8_t page[4096];
    const uint64_t win = blk / rfs::bitmap_block_bits;
    const uint64_t off = blk % rfs::bitmap_block_bits;
    const bool ok = m.io_.read_block(m.g.bitmap_start + win, page);
    const bool used = ok && (((page[off >> 3] >> (off & 7)) & 1u) != 0);
    m.shutdown();
    return used;
}

/* 统计盘上位图 used 位数（64MiB 单窗卷专用；w5 不跑大卷）。 */
bool w5_used_bits(blk::device* dev, uint64_t* out)
{
    rfs::mount m;
    int r = -1;
    if (!m.boot(dev, &r, rfs_host_env()) || r != RC_OK) {
        m.shutdown();
        return false;
    }
    uint8_t page[4096];
    uint64_t count = 0;
    for (uint64_t i = 0; i < m.g.bitmap_blocks; ++i) {
        if (!m.io_.read_block(m.g.bitmap_start + i, page)) {
            m.shutdown();
            return false;
        }
        for (uint64_t b = 0; b < rfs::bitmap_block_bits; ++b) {
            const uint64_t blk = i * rfs::bitmap_block_bits + b;
            if (blk >= m.sb.total_blocks) break;
            count += (uint64_t)((page[b >> 3] >> (b & 7)) & 1u);
        }
    }
    m.shutdown();
    *out = count;
    return true;
}

void w5_fill_pattern(std::vector<uint8_t>& v, uint32_t seed)
{
    for (size_t i = 0; i < v.size(); ++i)
        v[i] = (uint8_t)((i * 131u + seed * 17u + (i >> 7)) & 0xffu);
}

bool w5_bytes_eq(const uint8_t* a, const uint8_t* b, uint64_t n)
{
    for (uint64_t i = 0; i < n; ++i)
        if (a[i] != b[i]) return false;
    return true;
}

/* ── 1. 88B inline ── */
void w5_case1_inline(fake_device* dev)
{
    uint8_t data[88];
    for (int i = 0; i < 88; ++i) data[i] = (uint8_t)(i * 13 + 7);
    uint64_t ino = 0;
    bool ok = true;

    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w5_inline");
        ok = ok && res == RC_OK && f.valid();
        ino = f.d_ino;
        ok = ok && fs.pwrite(f, data, 88, 0) == 88;
        ok = ok && fs.close(f) == 0;
        ok = ok && fs.sync() == 0;
    }
    {
        raven_Inode_t in{};
        ok = ok && w4_peek_inode(dev, ino, &in);
        ok = ok && in.size == 88 && in.data_root == PTR_INVALID &&
             RFS_INO1_GET_DIRECT(in.word1) == 0;
        ok = ok && w5_bytes_eq(in.inline_data, data, 88);
    }
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w5_inline");
        uint8_t rb[200] = {};
        ok = ok && res == RC_OK && f.valid();
        ok = ok && fs.pread(f, rb, 200, 0) == 88;
        ok = ok && w5_bytes_eq(rb, data, 88);
        ok = ok && fs.pread(f, rb, 8, 88) == 0;        /* EOF 短读 */
        ok = ok && fs.close(f) == 0;
    }
    w5_check(ok, "1. 88B pwrite → inline(data_root=INVALID)，pread 逐字节一致");
}

/* ── 2. inline → direct（2MiB+）── */
void w5_case2_direct(fake_device* dev)
{
    const uint64_t plen = 2ull * 1024 * 1024 + 777;
    std::vector<uint8_t> payload(plen);
    w5_fill_pattern(payload, 3);
    uint8_t hdr[88];
    for (int i = 0; i < 88; ++i) hdr[i] = (uint8_t)(0xC0 + i);

    uint64_t ino = 0;
    bool ok = true;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w5_big");
        ok = ok && res == RC_OK && f.valid();
        ino = f.d_ino;
        ok = ok && fs.pwrite(f, hdr, 88, 0) == 88;
        ok = ok && fs.pwrite(f, payload.data(), plen, 88) == (int64_t)plen;
        ok = ok && fs.close(f) == 0;
        ok = ok && fs.sync() == 0;
    }
    {
        raven_Inode_t in{};
        ok = ok && w4_peek_inode(dev, ino, &in);
        ok = ok && in.size == 88 + plen;
        ok = ok && in.data_root != PTR_INVALID &&
             RFS_INO1_GET_DIRECT(in.word1) == 1;
    }
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w5_big");
        std::vector<uint8_t> rb((size_t)(88 + plen));
        ok = ok && res == RC_OK && f.valid();
        ok = ok && fs.pread(f, rb.data(), rb.size(), 0) == (int64_t)(88 + plen);
        ok = ok && w5_bytes_eq(rb.data(), hdr, 88);
        ok = ok && w5_bytes_eq(rb.data() + 88, payload.data(), plen);
        uint8_t tail[8] = {};
        ok = ok && fs.pread(f, tail, 8, 88 + plen) == 0;   /* EOF 短读 */
        ok = ok && fs.close(f) == 0;
    }
    w5_check(ok, "2. 88B → 追加 2MiB+ → inline→direct，全量读回一致");
}

/* ── 3. 部分块 RMW：跨块边界覆盖，邻居字节不变 ── */
void w5_case3_rmw(fake_device* dev)
{
    const uint64_t n = 8192;
    std::vector<uint8_t> pat(n);
    w5_fill_pattern(pat, 5);
    std::vector<uint8_t> mid(200);
    w5_fill_pattern(mid, 9);

    bool ok = true;
    uint64_t ino = 0;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w5_rmw");
        ok = ok && res == RC_OK && f.valid();
        ino = f.d_ino;
        ok = ok && fs.pwrite(f, pat.data(), n, 0) == (int64_t)n;
        ok = ok && fs.pwrite(f, mid.data(), mid.size(), 4000) == (int64_t)mid.size();
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    {
        std::vector<uint8_t> want = pat;
        __builtin_memcpy(want.data() + 4000, mid.data(), mid.size());
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w5_rmw");
        std::vector<uint8_t> rb(n);
        ok = ok && res == RC_OK && f.valid();
        ok = ok && fs.pread(f, rb.data(), n, 0) == (int64_t)n;
        ok = ok && w5_bytes_eq(rb.data(), want.data(), n);
        /* 边界两侧逐字节（不依赖整段比较的偶然一致） */
        ok = ok && rb[3999] == pat[3999] && rb[4200] == pat[4200];
        ok = ok && fs.close(f) == 0;
    }
    (void)ino;
    w5_check(ok, "3. 部分块 RMW：跨 4K 边界覆盖，邻居字节不变");
}

/* ── 4. direct 原地覆盖写计数：不随文件大小增长 ── */
uint64_t w5_overwrite_delta(fake_device* dev, const char* path, uint64_t size)
{
    std::vector<uint8_t> pat((size_t)size);
    w5_fill_pattern(pat, 11);
    uint8_t blk[4096];
    for (int i = 0; i < 4096; ++i) blk[i] = (uint8_t)(i * 7 + 1);

    int res = -1;
    ravenfs_entity_t fs(dev, &res, rfs_host_env());
    living_file_t f = fs.open(path);
    if (res != RC_OK || !f.valid()) return UINT64_MAX;
    if (fs.pwrite(f, pat.data(), size, 0) != (int64_t)size) return UINT64_MAX;

    const uint64_t blocks = size / 4096;
    const uint64_t w0 = dev->write_bytes();
    for (uint64_t k = 0; k < 64; ++k) {
        const uint64_t off = ((k * 37) % blocks) * 4096;
        if (fs.pwrite(f, blk, sizeof(blk), off) != 4096) return UINT64_MAX;
    }
    const uint64_t delta = dev->write_bytes() - w0;
    if (fs.close(f) != 0 || fs.sync() != 0) return UINT64_MAX;
    return delta;
}

void w5_case4_overwrite(fake_device* dev)
{
    const uint64_t d1 = w5_overwrite_delta(dev, "/w5_ovr1", 1ull << 20);
    const uint64_t d2 = w5_overwrite_delta(dev, "/w5_ovr2", 2ull << 20);
    const uint64_t expect = 64ull * 4096;
    const bool ok = (d1 == expect) && (d2 == expect) && (d1 == d2) &&
                    (d1 < (1ull << 20));
    printf("     overwrite write-bytes: 1MiB=%lu 2MiB=%lu expect=%lu\n",
           (unsigned long)d1, (unsigned long)d2, (unsigned long)expect);
    w5_check(ok, "4. direct 原地覆盖：64×4K 覆盖写字节数恒定（无整文件重拷）");
}

/* ── 5. 尾锚定扩尾 + occupy_tail 部分认领 ── */
void w5_case5_tail(fake_device* dev)
{
    const uint64_t chunk = 65536;
    const int      napp  = 8;
    std::vector<uint8_t> init(4096);
    w5_fill_pattern(init, 21);
    std::vector<uint8_t> chunks((size_t)(napp * chunk));
    w5_fill_pattern(chunks, 22);

    uint64_t ino = 0;
    bool ok = true;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w5_tail");
        ok = ok && res == RC_OK && f.valid();
        ino = f.d_ino;
        ok = ok && fs.pwrite(f, init.data(), init.size(), 0) == (int64_t)init.size();
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    /* mkfs 的 Backup SB 随机散布 + 前序用例切碎的 run：决定 8×64K 能否全程
     * 尾锚定的是「初始落点后方的连续空闲长度」（短 run 中途 tail-blocked →
     * 零搬移转 extent → data_root 变 → 本用例失效）。W4 换芯后落点由
     * best-fit/hint 决定，短 run 出现率升高（5a 曾随机翻车）：
     *   · 就绪判据从旧的「+1 空闲」加强为「后方连续空闲 ≥ napp×16 块」；
     *   · 未就绪时把当前 run 的剩余空闲**整段吃进本文件**（anchored occupy
     *     就地扩、不会转 extent；soft_occupy 会把 hint 推到 run 尾 = 障碍块），
     *     下一轮 truncate 后 alloc_soft 从障碍之后起扫 —— 每次尝试跨过一整段
     *     run，而不是旧逻辑每次只挪一个块（8 次根本走不出去）。 */
    const uint64_t need_after = (uint64_t)napp * (chunk / 4096);   /* 128 块 */
    uint64_t base0 = 0, blocks0 = 0;
    bool tail_ready = false;
    for (int attempt = 0; attempt < 16 && !tail_ready; ++attempt) {
        if (attempt > 0) {
            int res = -1;
            ravenfs_entity_t fs(dev, &res, rfs_host_env());
            living_file_t f = fs.open("/w5_tail");
            const bool r = (res == RC_OK) && f.valid() &&
                           fs.truncate(f, 0) == 0 &&
                           fs.pwrite(f, init.data(), init.size(), 0) ==
                               (int64_t)init.size() &&
                           fs.close(f) == 0 && fs.sync() == 0;
            if (!r) break;
        }
        raven_Inode_t in{};
        if (!w4_peek_inode(dev, ino, &in)) break;
        if (!rfs::file_direct_run(in, &base0, &blocks0) || blocks0 != 1) break;

        uint64_t tail_free = 0;                 /* 落点后方连续空闲块数 */
        while (tail_free < need_after) {
            const uint64_t p = base0 + 1 + tail_free;
            if (p >= dev->block_count() - 1 || w5_bit_used(dev, p)) break;
            ++tail_free;
        }
        if (tail_free >= need_after) { tail_ready = true; break; }

        /* 短 run：吃掉剩余（≤127 块，chunks 缓冲装得下）→ 下一轮从障碍后起扫。
         * tail_free==0（落点右侧紧贴障碍）时无需吃：hint 已经在障碍上，
         * 下一轮重写自然跳过去。 */
        if (tail_free > 0) {
            int res = -1;
            ravenfs_entity_t fs(dev, &res, rfs_host_env());
            living_file_t f = fs.open("/w5_tail");
            const uint64_t grow_bytes = tail_free * 4096;
            const bool g = (res == RC_OK) && f.valid() &&
                           fs.pwrite(f, chunks.data(), grow_bytes, 4096) ==
                               (int64_t)grow_bytes &&
                           fs.close(f) == 0 && fs.sync() == 0;
            if (!g) break;
        }
    }
    ok = ok && tail_ready;
    uint64_t total_written = 0;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w5_tail");
        ok = ok && res == RC_OK && f.valid();
        for (int i = 0; i < napp; ++i) {
            const uint64_t off = 4096 + (uint64_t)i * chunk;
            const uint64_t w0 = dev->write_bytes();
            const int64_t  n  = fs.pwrite(f, chunks.data() + (size_t)i * chunk, chunk, off);
            const uint64_t d  = dev->write_bytes() - w0;
            total_written += d;
            ok = ok && n == (int64_t)chunk;
            ok = ok && d <= chunk + 2 * 4096;      /* 每轮只写新块，不重拷前缀 */
        }
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    {
        raven_Inode_t in{};
        ok = ok && w4_peek_inode(dev, ino, &in);
        ok = ok && in.size == 4096 + (uint64_t)napp * chunk;
        ok = ok && in.data_root == base0;          /* 原地扩尾：base 不变 */
        ok = ok && RFS_INO1_GET_DIRECT(in.word1) == 1;
    }
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w5_tail");
        std::vector<uint8_t> rb((size_t)(4096 + napp * chunk));
        ok = ok && res == RC_OK && f.valid();
        ok = ok && fs.pread(f, rb.data(), rb.size(), 0) == (int64_t)rb.size();
        ok = ok && w5_bytes_eq(rb.data(), init.data(), 4096);
        ok = ok && w5_bytes_eq(rb.data() + 4096, chunks.data(), chunks.size());
        ok = ok && fs.close(f) == 0;
    }
    ok = ok && total_written <= (uint64_t)(napp * chunk) * 5 / 2;  /* ≤ 2.5×payload */
    printf("     append write-bytes: total=%lu payload=%lu (ratio=%.2f)\n",
           (unsigned long)total_written, (unsigned long)(napp * chunk),
           (double)total_written / (double)(napp * chunk));
    w5_check(ok, "5a. 尾锚定扩尾 8×64K：data_root 不变、写字节 ≤ 2.5×payload");

    /* 5b. occupy_tail 前缀部分认领 → 归还前缀，零搬移转 extent（旧 run 映射进树） */
    {
        bool okb = true;
        rfs::mount m;
        int r = -1;
        if (!m.boot(dev, &r, rfs_host_env()) || r != RC_OK) {
            okb = false;
        } else {
            uint64_t pino = 0;
            raven_Inode_t in{};
            okb = okb && rfs::dentry_create(m, "/w5_part", &pino) == RC_OK;
            okb = okb && rfs::inode_read(m, pino, &in);
            std::vector<uint8_t> first(4096);
            w5_fill_pattern(first, 31);
            rfs::run_ref sup{};
            okb = okb && rfs::file_pwrite(m, in, 0, first.data(), first.size(), &sup) == 4096;
            okb = okb && sup.blocks == 0;
            const uint64_t oldbase = in.data_root;
            const uint64_t oldblocks = 1;

            /* 占住 base+2：append 需要 3 个新块，occupy_tail 只能认领 base+1 */
            uint64_t got = 0;
            okb = okb && m.blk_occupy_tail(oldbase + 1, 1, &got) == RC_OK &&
                   got == 1;

            std::vector<uint8_t> more(3 * 4096);
            w5_fill_pattern(more, 32);
            rfs::run_ref sup2{};
            const int64_t n = rfs::file_pwrite(m, in, 4096, more.data(), more.size(), &sup2);
            okb = okb && n == (int64_t)more.size();
            /* 新契约（2026-10-28）：尾被占 = 零搬移 direct→extent。旧 run 被映射进
             * 树（仍被引用）→ superseded 必须为空、data_root 换成树根。 */
            okb = okb && sup2.blocks == 0;
            (void)oldblocks;
            okb = okb && in.size == 4096 + more.size();
            okb = okb && in.data_root != oldbase;
            const uint64_t newbase = in.data_root;

            /* 旧 run 仍是树的数据块；重认领的 base+1（前缀）也已映射；blocker 仍 used */
            okb = okb && m.blk_bitmap_flush() == RC_OK;
            okb = okb && w5_bit_used(dev, oldbase);
            okb = okb && w5_bit_used(dev, oldbase + 1);
            okb = okb && w5_bit_used(dev, oldbase + 2);

            std::vector<uint8_t> want((size_t)(4096 + more.size()));
            __builtin_memcpy(want.data(), first.data(), first.size());
            __builtin_memcpy(want.data() + 4096, more.data(), more.size());
            std::vector<uint8_t> rb((size_t)(4096 + more.size()));
            okb = okb && rfs::file_pread(m, in, 0, rb.data(), rb.size()) ==
                            (int64_t)rb.size();
            okb = okb && w5_bytes_eq(rb.data(), want.data(), want.size());
            okb = okb && in.data_root == newbase;

            /* 只归还测试自己占的 blocker（base+2）；旧 run / 前缀已归树引用，
             * 直接 free 会造悬垂——孤儿树留盘，本卷一次性使用。 */
            (void)m.blk_free(oldbase + 2, 1);
            okb = okb && m.blk_bitmap_flush() == RC_OK;
            m.shutdown();
        }
        w5_check(okb, "5b. occupy_tail 部分认领：零搬移转 extent，数据一致");
    }
}

/* ── 6. 洞零垫底 ── */
void w5_case6_hole(fake_device* dev)
{
    const uint64_t hole = 1ull << 20;
    std::vector<uint8_t> data(4096);
    w5_fill_pattern(data, 41);
    uint64_t ino = 0;
    bool ok = true;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w5_hole");
        ok = ok && res == RC_OK && f.valid();
        ino = f.d_ino;
        ok = ok && fs.pwrite(f, data.data(), data.size(), hole) == (int64_t)data.size();
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    {
        raven_Inode_t in{};
        ok = ok && w4_peek_inode(dev, ino, &in);
        ok = ok && in.size == hole + 4096 && RFS_INO1_GET_DIRECT(in.word1) == 1;
    }
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w5_hole");
        std::vector<uint8_t> zero(hole, 0xEE);
        ok = ok && res == RC_OK && f.valid();
        ok = ok && fs.pread(f, zero.data(), hole, 0) == (int64_t)hole;
        bool all_zero = true;
        for (uint64_t i = 0; i < hole; ++i) all_zero = all_zero && zero[i] == 0;
        ok = ok && all_zero;
        std::vector<uint8_t> rb(4096);
        ok = ok && fs.pread(f, rb.data(), rb.size(), hole) == 4096;
        ok = ok && w5_bytes_eq(rb.data(), data.data(), data.size());
        ok = ok && fs.close(f) == 0;
    }
    w5_check(ok, "6. 洞：空文件 pwrite@1MiB 4K → size 正确、[0,1MiB) 全零");
}

/* ── 7. EOF 短读 / cursor 语义 ── */
void w5_case7_cursor(fake_device* dev)
{
    std::vector<uint8_t> data(5000);
    w5_fill_pattern(data, 51);
    bool ok = true;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w5_cur");
        ok = ok && res == RC_OK && f.valid();
        ok = ok && fs.write(f, data.data(), data.size()) == (int64_t)data.size();
        ok = ok && fs.lseek(f, 0, ravenfs_entity_t::seek_cur) == 5000;

        uint8_t rb[20000] = {};
        ok = ok && fs.read(f, rb, sizeof(rb)) == 0;        /* 已在 EOF */
        ok = ok && fs.lseek(f, 0, ravenfs_entity_t::seek_end) == 5000;
        ok = ok && fs.lseek(f, 0, ravenfs_entity_t::seek_set) == 0;
        ok = ok && fs.read(f, rb, sizeof(rb)) == 5000;     /* EOF 短读 */
        ok = ok && fs.lseek(f, 0, ravenfs_entity_t::seek_cur) == 5000;

        ok = ok && fs.lseek(f, 100, ravenfs_entity_t::seek_set) == 100;
        uint8_t t[16] = {};
        ok = ok && fs.pread(f, t, sizeof(t), 0) == (int64_t)sizeof(t);  /* 不动 cursor */
        ok = ok && fs.lseek(f, 0, ravenfs_entity_t::seek_cur) == 100;
        ok = ok && fs.pwrite(f, t, sizeof(t), 0) == (int64_t)sizeof(t);
        ok = ok && fs.lseek(f, 0, ravenfs_entity_t::seek_cur) == 100;
        ok = ok && fs.write(f, t, 1) == 1;                 /* 顺序写推进 cursor */
        ok = ok && fs.lseek(f, 0, ravenfs_entity_t::seek_cur) == 101;
        ok = ok && fs.lseek(f, -1, ravenfs_entity_t::seek_set) == -RC_ERR_STATE;
        ok = ok && fs.lseek(f, 0, 99) == -RC_ERR_STATE;
        ok = ok && fs.close(f) == 0;
    }
    w5_check(ok, "7. EOF 短读 / pread·pwrite 不动 cursor / read·write 推进 cursor");
}

/* ── 8. truncate(0)：direct run 归还 + inode 复位 + 重写 ── */
void w5_case8_truncate(fake_device* dev)
{
    const uint64_t n = 8192;
    std::vector<uint8_t> pat(n);
    w5_fill_pattern(pat, 61);
    uint64_t ino = 0;
    bool ok = true;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w5_trunc");
        ok = ok && res == RC_OK && f.valid();
        ino = f.d_ino;
        ok = ok && fs.pwrite(f, pat.data(), n, 0) == (int64_t)n;
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }

    uint64_t base = 0, blocks = 0, free0 = 0;
    {
        raven_Inode_t in{};
        ok = ok && w4_peek_inode(dev, ino, &in);
        ok = ok && rfs::file_direct_run(in, &base, &blocks) && blocks == 2;
        rfs::mount m;
        int r = -1;
        if (m.boot(dev, &r, rfs_host_env()) && r == RC_OK) free0 = m.fr_alloc_.free_inodes();
        else ok = false;
        m.shutdown();
    }
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w5_trunc");
        ok = ok && res == RC_OK && f.valid();
        ok = ok && fs.truncate(f, 0) == 0;
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    {
        raven_Inode_t in{};
        ok = ok && w4_peek_inode(dev, ino, &in);
        ok = ok && in.size == 0 && in.data_root == PTR_INVALID &&
             RFS_INO1_GET_DIRECT(in.word1) == 0;
        bool zeros = true;
        for (int i = 0; i < 160; ++i) zeros = zeros && in.inline_data[i] == 0;
        ok = ok && zeros;
    }
    {
        rfs::mount m;
        int r = -1;
        ok = ok && m.boot(dev, &r, rfs_host_env()) && r == RC_OK;
        if (m.mounted) {
            ok = ok && m.fr_alloc_.free_inodes() == free0;   /* fr 不动 */
            m.shutdown();
        }
    }
    ok = ok && !w5_bit_used(dev, base) && !w5_bit_used(dev, base + 1);

    /* 重写正常（回到 inline） */
    uint8_t d88[88];
    for (int i = 0; i < 88; ++i) d88[i] = (uint8_t)(i * 3 + 1);
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w5_trunc");
        ok = ok && res == RC_OK && f.valid();
        ok = ok && fs.pwrite(f, d88, 88, 0) == 88;
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    {
        raven_Inode_t in{};
        ok = ok && w4_peek_inode(dev, ino, &in);
        ok = ok && in.size == 88 && in.data_root == PTR_INVALID &&
             w5_bytes_eq(in.inline_data, d88, 88);
    }
    w5_check(ok, "8. truncate(0)：run 归位/bitmap 清/inode 复位，重写正常");
}

/* ── 9. 失败原子性（分配失败 + 注入 IO 失败 + direct 换 run 失败）── */
void w5_case9_failure(fake_device* dev)
{
    /* 9a. 分配失败：把数据区填满后再写 → NO_BLOCK，inode 不变。
     *     注：W6 起“巨大 offset 的单块写”是合法稀疏 extent 写（只分配写域），
     *     不再构成分配失败面——真失败面 = 卷满。 */
    {
        bool ok = true;
        uint8_t d88[88];
        for (int i = 0; i < 88; ++i) d88[i] = (uint8_t)(i * 5 + 2);
        uint64_t ino = 0;
        {
            int res = -1;
            ravenfs_entity_t fs(dev, &res, rfs_host_env());
            living_file_t f = fs.open("/w5_fail");
            ok = ok && res == RC_OK && f.valid();
            ino = f.d_ino;
            ok = ok && fs.pwrite(f, d88, 88, 0) == 88;
            ok = ok && fs.close(f) == 0 && fs.sync() == 0;
        }

        /* 用一个独立挂载把剩余数据区吃干（alloc_soft 反复榨取） */
        std::vector<std::pair<uint64_t, uint64_t>> filler;
        {
            rfs::mount m;
            int r = -1;
            ok = ok && m.boot(dev, &r, rfs_host_env()) && r == RC_OK;
            if (m.mounted) {
                for (int guard = 0; guard < 100000; ++guard) {
                    uint64_t b = 0, got = 0;
                    const int rc = m.blk_alloc_soft(1ull << 20, &b, &got);
                    if (rc == RC_ERR_NO_BLOCK) break;
                    if (rc != RC_OK) { ok = false; break; }
                    filler.push_back({b, got});
                }
                ok = ok && m.blk_bitmap_flush() == RC_OK;
                m.shutdown();
            }
        }

        {
            int res = -1;
            ravenfs_entity_t fs(dev, &res, rfs_host_env());
            living_file_t f = fs.open("/w5_fail");
            ok = ok && res == RC_OK && f.valid();
            const uint8_t one = 0x7E;
            const int64_t hw = fs.pwrite(f, &one, 1, 1ull << 40);
            if (hw != -RC_ERR_NO_BLOCK) printf("     9a: full-volume rc=%ld\n", (long)hw);
            ok = ok && hw == -RC_ERR_NO_BLOCK;
            uint8_t rb[88] = {};
            const int64_t rd = fs.pread(f, rb, 88, 0);
            ok = ok && rd == 88 && w5_bytes_eq(rb, d88, 88);
            const int crc = fs.close(f);
            const int src = fs.sync();
            if (crc != 0) printf("     9a: close rc=%d\n", crc);
            if (src != 0) printf("     9a: sync rc=%d\n", src);
            ok = ok && crc == 0 && src == 0;
            raven_Inode_t in{};
            const bool pk = w4_peek_inode(dev, ino, &in);
            if (!pk || !(in.size == 88 && in.data_root == PTR_INVALID))
                printf("     9a: peek=%d size=%lu data_root=%lu\n", (int)pk,
                       (unsigned long)in.size, (unsigned long)in.data_root);
            ok = ok && pk && in.size == 88 && in.data_root == PTR_INVALID;
        }

        /* 归还填充，后续用例仍有空间 */
        {
            rfs::mount m;
            int r = -1;
            ok = ok && m.boot(dev, &r, rfs_host_env()) && r == RC_OK;
            if (m.mounted) {
                for (auto& x : filler) (void)m.blk_free(x.first, x.second);
                ok = ok && m.blk_bitmap_flush() == RC_OK;
                m.shutdown();
            }
        }
        printf("     9a: filler runs=%lu\n", (unsigned long)filler.size());
        w5_check(ok, "9a. 分配失败：卷满 pwrite → NO_BLOCK，inode 旧态");
    }

    /* 9b. 注入设备写错误：inline→direct 中途失败 → 账本无泄漏、旧内容可读 */
    {
        bool ok = true;
        rfs::mount m;
        int r = -1;
        ok = ok && m.boot(dev, &r, rfs_host_env()) && r == RC_OK;
        if (m.mounted) {
            uint64_t ino = 0;
            raven_Inode_t in{};
            uint8_t d88[88];
            for (int i = 0; i < 88; ++i) d88[i] = (uint8_t)(0x40 + i);
            std::vector<uint8_t> more(8192);
            w5_fill_pattern(more, 71);

            const int crc = rfs::dentry_create(m, "/w5_iofail", &ino);
            if (crc != RC_OK) printf("     9b: create rc=%d\n", crc);
            ok = ok && crc == RC_OK;
            const bool ir = rfs::inode_read(m, ino, &in);
            ok = ok && ir;
            const int64_t hw = rfs::file_pwrite(m, in, 0, d88, 88, nullptr);
            ok = ok && hw == 88;

            uint64_t used0 = 0, used1 = 0;
            const int s0 = m.blk_bitmap_flush();
            const bool u0 = w5_used_bits(dev, &used0);
            ok = ok && s0 == RC_OK && u0;

            dev->fail_writes_after(2);      /* 允许 2 次，第 3 次 io_error */
            const int64_t n = rfs::file_pwrite(m, in, 88, more.data(), more.size(), nullptr);
            dev->fail_writes_after(0);
            if (n != -RC_ERR_IO) printf("     9b: injected rc=%ld\n", (long)n);
            ok = ok && n == -RC_ERR_IO;
            if (!(in.size == 88 && in.data_root == PTR_INVALID))
                printf("     9b: in.size=%lu data_root=%lu\n", (unsigned long)in.size,
                       (unsigned long)in.data_root);
            ok = ok && in.size == 88 && in.data_root == PTR_INVALID;
            uint8_t rb[88] = {};
            const int64_t rd = rfs::file_pread(m, in, 0, rb, 88);
            ok = ok && rd == 88 && w5_bytes_eq(rb, d88, 88);

            const int s1 = m.blk_bitmap_flush();
            const bool u1 = w5_used_bits(dev, &used1);
            ok = ok && s1 == RC_OK && u1;
            if (used0 != used1) printf("     9b: used0=%lu used1=%lu\n",
                                       (unsigned long)used0, (unsigned long)used1);
            ok = ok && used0 == used1;

            /* 故障清除后同一操作成功，且内容 = 旧 88B + 零垫底 + 新数据 */
            rfs::run_ref sup{};
            const int64_t rn = rfs::file_pwrite(m, in, 88, more.data(), more.size(), &sup);
            if (rn != (int64_t)more.size()) printf("     9b: retry rc=%ld\n", (long)rn);
            ok = ok && rn == (int64_t)more.size();
            if (!(sup.blocks == 0 && in.size == 88 + more.size()))
                printf("     9b: retry sup=%lu size=%lu\n",
                       (unsigned long)sup.blocks, (unsigned long)in.size);
            ok = ok && sup.blocks == 0 && in.size == 88 + more.size();
            std::vector<uint8_t> want((size_t)(88 + more.size()), 0);
            __builtin_memcpy(want.data(), d88, 88);
            __builtin_memcpy(want.data() + 88, more.data(), more.size());
            std::vector<uint8_t> rball(want.size());
            const int64_t rr = rfs::file_pread(m, in, 0, rball.data(), rball.size());
            ok = ok && rr == (int64_t)rball.size();
            if (!w5_bytes_eq(rball.data(), want.data(), want.size()))
                printf("     9b: retry bytes mismatch\n");
            ok = ok && w5_bytes_eq(rball.data(), want.data(), want.size());
            m.shutdown();
        }
        w5_check(ok, "9b. 注入 IO 失败：inline→direct 回滚干净、旧内容可读");
    }

    /* 9c. direct 尾被占（转 extent）中途 IO 失败：旧 run 不被破坏、账本无泄漏 */
    {
        bool ok = true;
        rfs::mount m;
        int r = -1;
        ok = ok && m.boot(dev, &r, rfs_host_env()) && r == RC_OK;
        if (m.mounted) {
            uint64_t ino = 0;
            raven_Inode_t in{};
            std::vector<uint8_t> first(4096);
            w5_fill_pattern(first, 81);
            std::vector<uint8_t> more(8192);
            w5_fill_pattern(more, 82);

            const int crc = rfs::dentry_create(m, "/w5_realloc", &ino);
            if (crc != RC_OK) printf("     9c: create rc=%d\n", crc);
            ok = ok && crc == RC_OK;
            const bool ir = rfs::inode_read(m, ino, &in);
            ok = ok && ir;
            const int64_t fw = rfs::file_pwrite(m, in, 0, first.data(), first.size(), nullptr);
            ok = ok && fw == 4096;
            const uint64_t base = in.data_root;
            /* 制造“物理尾被占”：若 base+1 本来空闲就由我们认领；已被别人占用
             * （前面的用例留下的数据块）则 occupy_tail 报 NO_BLOCK——两种都
             * 让 append 必须走“新 run + 拷旧数据”，这正是本用例要覆盖的路径。 */
            uint64_t got = 0;
            const int orc = m.blk_occupy_tail(base, 1, &got);
            const bool blocker_ours = (orc == RC_OK && got == 1);
            if (!(blocker_ours || (orc == RC_ERR_NO_BLOCK && got == 0)))
                printf("     9c: occupy rc=%d got=%lu base=%lu\n", orc,
                       (unsigned long)got, (unsigned long)base);
            ok = ok && (blocker_ours || (orc == RC_ERR_NO_BLOCK && got == 0));

            uint64_t used0 = 0, used1 = 0;
            const int s0 = m.blk_bitmap_flush();
            const bool u0 = w5_used_bits(dev, &used0);
            ok = ok && s0 == RC_OK && u0;

            dev->fail_writes_after(1);
            rfs::run_ref sup{};
            const int64_t n = rfs::file_pwrite(m, in, 4096, more.data(), more.size(), &sup);
            dev->fail_writes_after(0);
            if (n != -RC_ERR_IO) printf("     9c: injected rc=%ld\n", (long)n);
            if (sup.blocks != 0) printf("     9c: sup=%lu/%lu\n",
                                        (unsigned long)sup.base,
                                        (unsigned long)sup.blocks);
            if (!(in.size == 4096 && in.data_root == base))
                printf("     9c: in.size=%lu data_root=%lu base=%lu\n",
                       (unsigned long)in.size, (unsigned long)in.data_root,
                       (unsigned long)base);
            ok = ok && n == -RC_ERR_IO;
            ok = ok && sup.blocks == 0;
            ok = ok && in.size == 4096 && in.data_root == base;

            std::vector<uint8_t> rb(4096);
            const int64_t rd = rfs::file_pread(m, in, 0, rb.data(), rb.size());
            ok = ok && rd == 4096 && w5_bytes_eq(rb.data(), first.data(), first.size());

            const int s1 = m.blk_bitmap_flush();
            const bool u1 = w5_used_bits(dev, &used1);
            ok = ok && s1 == RC_OK && u1;
            if (used0 != used1) printf("     9c: used0=%lu used1=%lu\n",
                                       (unsigned long)used0, (unsigned long)used1);
            ok = ok && used0 == used1;

            /* 故障清除后重试：零搬移转 extent（旧 run 映射进树），数据一致 */
            rfs::run_ref sup2{};
            const int64_t rn = rfs::file_pwrite(m, in, 4096, more.data(), more.size(), &sup2);
            if (rn != (int64_t)more.size()) printf("     9c: retry rc=%ld\n", (long)rn);
            if (!(sup2.blocks == 0 && in.data_root != base &&
                  in.size == 4096 + more.size()))
                printf("     9c: retry sup=%lu/%lu base=%lu newbase=%lu size=%lu\n",
                       (unsigned long)sup2.base, (unsigned long)sup2.blocks,
                       (unsigned long)base, (unsigned long)in.data_root,
                       (unsigned long)in.size);
            ok = ok && rn == (int64_t)more.size();
            /* 新契约：旧 run 被树引用 → superseded 空，不得由调用方 free */
            ok = ok && sup2.blocks == 0 && in.data_root != base &&
                 in.size == 4096 + more.size();
            std::vector<uint8_t> want((size_t)(4096 + more.size()));
            __builtin_memcpy(want.data(), first.data(), first.size());
            __builtin_memcpy(want.data() + 4096, more.data(), more.size());
            std::vector<uint8_t> rall(want.size());
            const int64_t rr = rfs::file_pread(m, in, 0, rall.data(), rall.size());
            ok = ok && rr == (int64_t)rall.size();
            if (!w5_bytes_eq(rall.data(), want.data(), want.size()))
                printf("     9c: retry bytes mismatch\n");
            ok = ok && w5_bytes_eq(rall.data(), want.data(), want.size());

            /* 旧 run 已被树引用（不 free）；仅归还测试自己认领的 blocker */
            if (blocker_ours) (void)m.blk_free(base + 1, 1);
            ok = ok && m.blk_bitmap_flush() == RC_OK;
            m.shutdown();
        }
        w5_check(ok, "9c. direct 尾被占转 extent 中途 IO 失败：旧 run 不变、重试成功");
    }
}

void w5_suite(fake_device* dev)
{
    printf("== W5 套件（inline+direct 数据面 / 洞 / RMW / 尾锚定 / 失败原子性）==\n");
    w5_case1_inline(dev);
    w5_case2_direct(dev);
    w5_case3_rmw(dev);
    w5_case4_overwrite(dev);
    w5_case5_tail(dev);
    w5_case6_hole(dev);
    w5_case7_cursor(dev);
    w5_case8_truncate(dev);
    w5_case9_failure(dev);
}

} // namespace

/* ════════════════════════════════════════════════════════════════
 * W6 套件：extent B+tree（map/unmap/分裂/平衡）+ punch + 通用 truncate
 *
 * 要求 fresh 卷；`selftest <img> w6`。测试只存在工作区（tests/host/ gitignore）。
 *
 * 卷碎片化手段（不改分配器代码，用 occupy_tail 精确占位）：
 *   · stride=512：数据区每 512 块占 1 块 → 不存在 512 块（2MiB）连续段；
 *   · stride=2  ：每 2 块占 1 块 → 每段空闲 run 恒为 1 块（造多级树用）。
 * 占位块保留到套件结束（64MiB 一次性镜像，不回收）。
 * ════════════════════════════════════════════════════════════════ */
namespace {

int g_w6_fail = 0;

void w6_check(bool ok, const char* what)
{
    printf("[W6] %-68s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) ++g_w6_fail;
}

/* ── 树 dump（测试侧只读遍历；用魔数 + 根/内/叶角色 + 父链 key 做结构校验）── */
struct w6_dump {
    std::vector<extent_t> ext;      ///< 逻辑升序（跨叶按链序）
    std::vector<uint64_t> nodes;    ///< 全部节点块（含根）
    int  depth   = 0;               ///< 叶层数（1 = 单叶；2 = 根内 + 叶）
    int  leaves  = 0;
    int  inner   = 0;
    bool structural = true;         ///< 魔数/角色/计数/key 上界一致
    bool invariant  = true;         ///< 有序/不重叠/无“可合并相邻条目”
    bool empty_root_leaf = false;

    uint64_t mapped_blocks() const
    {
        uint64_t n = 0;
        for (const auto& e : ext) n += e.length;
        return n;
    }
};

bool w6_dump_node(rfs::mount& m, uint64_t blk, int level, w6_dump* d,
                  uint64_t* subtree_max)
{
    if (d->nodes.size() > 200000) return false;
    uint8_t* buf = new uint8_t[rfs::extent_node_bytes];
    if (buf == nullptr) return false;
    bool ok = m.io_.read_piece(blk, buf);
    const Bptree_meta_t* meta = reinterpret_cast<const Bptree_meta_t*>(buf);
    if (ok) {
        ok = (meta->magics[0] == BPTREE_MAGIC1 && meta->magics[1] == BPTREE_MAGIC2 &&
              meta->magics[2] == BPTREE_MAGIC3 && meta->magics[3] == BPTREE_MAGIC4);
    }
    const bool is_root  = ok && RFS_PP_IS_ROOT(meta->parent_ptr);
    const bool is_inner = ok && RFS_PP_IS_INNER(meta->parent_ptr);
    const uint16_t cnt  = ok ? (uint16_t)RFS_PP_COUNT(meta->parent_ptr) : 0;
    if (ok && ((level == 0) != is_root)) ok = false;
    if (ok && cnt > rfs::extent_order) ok = false;
    if (ok && is_inner && cnt == 0) ok = false;
    if (ok) d->nodes.push_back(blk);

    if (ok && is_inner) {
        d->inner++;
        const Bptree_extent_inner_node_t* node =
            reinterpret_cast<const Bptree_extent_inner_node_t*>(buf);
        uint64_t prev = 0;
        for (uint16_t i = 0; i < cnt && ok; ++i) {
            const extent_hint_t h = node->extents[i];
            uint64_t smax = 0;
            if (!w6_dump_node(m, RFS_PTR_ADDR(h.sub_node_ptr), level + 1, d, &smax)) {
                ok = false;
                break;
            }
            if (h.key != smax) ok = false;              /* 父 hint = 子树最大开边界 */
            if (i > 0 && h.key <= prev) ok = false;      /* 严格升序 */
            prev = h.key;
        }
        if (ok) *subtree_max = prev;
    } else if (ok) {
        d->leaves++;
        const Bptree_extent_leaf_node_t* leaf =
            reinterpret_cast<const Bptree_extent_leaf_node_t*>(buf);
        if (level + 1 > d->depth) d->depth = level + 1;
        if (is_root && cnt == 0) d->empty_root_leaf = true;
        uint64_t last_end = 0, last_phys_end = 0;
        for (uint16_t i = 0; i < cnt && ok; ++i) {
            const extent_t e = leaf->extents[i];
            if (e.length == 0) { ok = false; break; }
            if (!d->ext.empty()) {
                const uint64_t pend = last_end;
                if (e.fblkbase < pend) d->invariant = false;          /* 重叠 */
                else if (e.fblkbase == pend &&
                         last_phys_end == RFS_PTR_ADDR(e.block_base))
                    d->invariant = false;                             /* 可合并 */
            }
            last_end = e.fblkbase + e.length;
            last_phys_end = RFS_PTR_ADDR(e.block_base) + e.length;
            d->ext.push_back(e);
        }
        if (ok) *subtree_max = last_end;
    }
    delete[] buf;
    if (!ok) d->structural = false;
    return ok;
}

bool w6_dump_file(fake_device* dev, uint64_t ino, w6_dump* d)
{
    rfs::mount m;
    int r = -1;
    if (!m.boot(dev, &r, rfs_host_env()) || r != RC_OK) {
        printf("     w75_view boot failed res=%d\n", r);
        m.shutdown();
        return false;
    }
    raven_Inode_t in{};
    bool ok = rfs::inode_read(m, ino, &in);
    if (ok && (rfs::file_shape_of(in) != rfs::file_shape::extent ||
               in.data_root == PTR_INVALID)) {
        ok = false;
    }
    uint64_t smax = 0;
    if (ok) ok = w6_dump_node(m, in.data_root, 0, d, &smax);
    m.shutdown();
    return ok;
}

/* 直接按树根 dump（map 形态单测用：不需要 inode） */
bool w6_dump_root(fake_device* dev, uint64_t root, w6_dump* d)
{
    rfs::mount m;
    int r = -1;
    if (!m.boot(dev, &r, rfs_host_env()) || r != RC_OK) {
        printf("     w75_view boot failed res=%d\n", r);
        m.shutdown();
        return false;
    }
    uint64_t smax = 0;
    const bool ok = w6_dump_node(m, root, 0, d, &smax);
    m.shutdown();
    return ok;
}

/* 盘上位图快照（64MiB 卷单块位图；调用前必须已 sync） */
bool w6_bitmap(fake_device* dev, std::vector<uint8_t>* out)
{
    rfs::mount m;
    int r = -1;
    if (!m.boot(dev, &r, rfs_host_env()) || r != RC_OK) {
        printf("     w75_view boot failed res=%d\n", r);
        m.shutdown();
        return false;
    }
    out->assign((size_t)(m.g.bitmap_blocks * rfs::fs_block_bytes), 0);
    bool ok = true;
    for (uint64_t i = 0; i < m.g.bitmap_blocks; ++i) {
        if (!m.io_.read_block(m.g.bitmap_start + i,
                              out->data() + i * rfs::fs_block_bytes)) {
            ok = false;
            break;
        }
    }
    m.shutdown();
    return ok;
}

uint64_t w6_used_bits(const std::vector<uint8_t>& bm, uint64_t total_blocks)
{
    uint64_t n = 0;
    for (uint64_t blk = 0; blk < total_blocks; ++blk) {
        const uint64_t win = blk / rfs::bitmap_block_bits;
        const uint64_t off = blk % rfs::bitmap_block_bits;
        const uint64_t byte = win * rfs::fs_block_bytes + (off >> 3);
        if (byte >= bm.size()) break;
        n += (uint64_t)((bm[byte] >> (off & 7)) & 1u);
    }
    return n;
}

bool w6_bit_set(const std::vector<uint8_t>& bm, uint64_t blk, bool* used)
{
    const uint64_t win = blk / rfs::bitmap_block_bits;
    const uint64_t off = blk % rfs::bitmap_block_bits;
    const uint64_t byte = win * rfs::fs_block_bytes + (off >> 3);
    if (byte >= bm.size()) return false;
    *used = (((bm[byte] >> (off & 7)) & 1u) != 0);
    return true;
}

/* 按 stride 在数据区精确占位（每 stride 块占 1 块），返回实际占位数 */
bool w6_fragment(fake_device* dev, uint64_t stride, uint32_t* marked)
{
    rfs::mount m;
    int r = -1;
    if (!m.boot(dev, &r, rfs_host_env()) || r != RC_OK) {
        printf("     w75_view boot failed res=%d\n", r);
        m.shutdown();
        return false;
    }
    const uint64_t ds = m.data_start_;
    const uint64_t de = m.data_end_;
    uint32_t n = 0;
    for (uint64_t b = ds + stride - 1; b < de; b += stride) {
        uint64_t got = 0;
        const int rc = m.blk_occupy_tail(b - 1, 1, &got);
        if (rc == RC_OK && got == 1) ++n;
        else if (rc == RC_ERR_IO || rc == RC_ERR_STATE) { m.shutdown(); return false; }
    }
    const bool ok = (m.blk_bitmap_flush() == RC_OK);
    m.shutdown();
    *marked = n;
    return ok;
}

/* 读回抽样：整段读 + 与期望逐字节比较 */
bool w6_read_match(fake_device* dev, const char* path, uint64_t off,
                   const std::vector<uint8_t>& want)
{
    int res = -1;
    ravenfs_entity_t fs(dev, &res, rfs_host_env());
    living_file_t f = fs.open(path);
    if (res != RC_OK || !f.valid()) return false;
    std::vector<uint8_t> got(want.size(), 0xAA);
    const int64_t n = fs.pread(f, got.data(), got.size(), off);
    const bool ok = (n == (int64_t)want.size()) &&
                    w5_bytes_eq(got.data(), want.data(), want.size());
    const int crc = fs.close(f);
    return ok && crc == 0;
}

/* ── 相位 A：造好 direct 文件与 inline 文件（碎片化之前）── */
bool w6_prepare(fake_device* dev, uint64_t* direct_ino, uint64_t* inline_ino,
                std::vector<uint8_t>* direct_pat)
{
    direct_pat->assign(8192, 0);
    w5_fill_pattern(*direct_pat, 201);
    uint8_t inl[88];
    for (int i = 0; i < 88; ++i) inl[i] = (uint8_t)(0x30 + (i * 7) % 200);

    int res = -1;
    ravenfs_entity_t fs(dev, &res, rfs_host_env());
    if (res != RC_OK) return false;
    living_file_t a = fs.open("/w6_direct");
    living_file_t b = fs.open("/w6_inline");
    if (!a.valid() || !b.valid()) return false;
    *direct_ino = a.d_ino;
    *inline_ino = b.d_ino;
    const int t1 = fs.truncate(a, 0);
    const int64_t w1 = fs.pwrite(a, direct_pat->data(), direct_pat->size(), 0);
    const int t2 = fs.truncate(b, 0);
    const int64_t w2 = fs.pwrite(b, inl, 88, 0);
    const int c1 = fs.close(a);
    const int c2 = fs.close(b);
    const int sy = fs.sync();
    if (!(t1 == 0 && w1 == (int64_t)direct_pat->size() && t2 == 0 && w2 == 88 &&
          c1 == 0 && c2 == 0 && sy == 0))
        printf("     prepare: t1=%d w1=%ld t2=%d w2=%ld c1=%d c2=%d sy=%d\n",
               t1, (long)w1, t2, (long)w2, c1, c2, sy);
    return t1 == 0 && w1 == (int64_t)direct_pat->size() && t2 == 0 && w2 == 88 &&
           c1 == 0 && c2 == 0 && sy == 0;
}

/* ── 1. 碎片卷（无 2MiB 连续段）pwrite 2MiB → extent，全量读回 ── */
void w6_case1_fragmented(fake_device* dev)
{
    const uint64_t bytes = 2ull << 20;
    std::vector<uint8_t> pat((size_t)bytes);
    w5_fill_pattern(pat, 101);
    uint64_t ino = 0;
    bool ok = true;
    uint64_t wdelta = 0;

    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_big");
        ok = ok && res == RC_OK && f.valid();
        ino = f.d_ino;
        ok = ok && fs.truncate(f, 0) == 0;
        const uint64_t w0 = dev->write_bytes();
        const int64_t pn = fs.pwrite(f, pat.data(), pat.size(), 0);
        if (pn != (int64_t)bytes) printf("     case1: pwrite rc=%ld\n", (long)pn);
        ok = ok && pn == (int64_t)bytes;
        wdelta = dev->write_bytes() - w0;
        const int cc = fs.close(f);
        const int ss = fs.sync();
        if (cc != 0 || ss != 0) printf("     case1: close=%d sync=%d\n", cc, ss);
        ok = ok && cc == 0 && ss == 0;
    }
    raven_Inode_t in{};
    const bool pk = w4_peek_inode(dev, ino, &in);
    if (!(pk && in.size == bytes && RFS_INO1_GET_DIRECT(in.word1) == 0 &&
          in.data_root != PTR_INVALID))
        printf("     case1: peek=%d ino=%lu size=%lu root=%lu direct=%u\n", (int)pk,
               (unsigned long)ino, (unsigned long)in.size,
               (unsigned long)in.data_root,
               (unsigned)RFS_INO1_GET_DIRECT(in.word1));
    ok = ok && pk;
    ok = ok && in.size == bytes && RFS_INO1_GET_DIRECT(in.word1) == 0 &&
         in.data_root != PTR_INVALID;
    w6_dump d;
    const bool dk = w6_dump_file(dev, ino, &d);
    if (!dk) printf("     case1: dump failed structural=%d ext=%lu\n",
                    (int)d.structural, (unsigned long)d.ext.size());
    ok = ok && dk;
    ok = ok && d.structural && d.invariant && d.mapped_blocks() == bytes / 4096 &&
         d.ext.size() >= 2;
    ok = ok && w6_read_match(dev, "/w6_big", 0, pat);
    printf("     case1: records=%lu write-bytes=%lu payload=%lu ratio=%.2f\n",
           (unsigned long)d.ext.size(), (unsigned long)wdelta,
           (unsigned long)bytes, (double)wdelta / (double)bytes);
    w6_check(ok, "1. 碎片卷 pwrite 2MiB → extent 回退，读回逐字节一致");
}

/* ── 2. 映射不变量：相邻条目已融合（dump 验证）─��� */
void w6_case2_invariant(fake_device* dev)
{
    uint64_t ino = 0;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_big");
        if (res != RC_OK || !f.valid()) { w6_check(false, "2. 映射不变量"); return; }
        ino = f.d_ino;
        (void)fs.close(f);
    }
    w6_dump d;
    const bool ok = w6_dump_file(dev, ino, &d) && d.structural && d.invariant &&
                    d.mapped_blocks() == (2ull << 20) / 4096;
    bool printed = false;
    for (size_t i = 1; i < d.ext.size(); ++i) {
        const extent_t& p = d.ext[i - 1];
        const extent_t& c = d.ext[i];
        if (p.fblkbase + p.length == c.fblkbase &&
            RFS_PTR_ADDR(p.block_base) + p.length == RFS_PTR_ADDR(c.block_base)) {
            if (!printed) printf("     case2: mergeable pair at %lu\n",
                                 (unsigned long)p.fblkbase);
            printed = true;
        }
    }
    printf("     case2: records=%lu depth=%d leaves=%d inner=%d\n",
           (unsigned long)d.ext.size(), d.depth, d.leaves, d.inner);
    w6_check(ok && !printed,
             "2. 映射不变量：逻辑紧贴 + 物理连续的相邻条目已在 map 中融合");
}

/* ── 2b. map 四形态（纯插 / 左融合 / 右融合 / 双融合）单测 ──
 * 不走文件写路径，直接用 blk_alloc + extent_map 构造可判定的物理连续关系，
 * 验证「逻辑紧贴 + 物理连续」一定融合、且融合后不变量成立。 */
void w6_case2b_map_forms(fake_device* dev)
{
    bool ok = true;
    uint64_t root = 0;
    uint64_t R = 0, S = 0;
    {
        rfs::mount m;
        int r = -1;
        ok = ok && m.boot(dev, &r, rfs_host_env()) && r == RC_OK;
        if (!ok) { m.shutdown(); w6_check(false, "2b. map 四形态"); return; }

        ok = ok && rfs::extent_new_root_leaf(m, 0, &root) == RC_OK;
        ok = ok && m.blk_alloc(6, 0, &R) == RC_OK;
        ok = ok && m.blk_alloc(6, 0, &S) == RC_OK;

        auto ext = [](uint64_t l, uint64_t n, uint64_t p) {
            extent_t e{};
            e.fblkbase = l;
            e.length = n;
            RFS_PTR_SET_ADDR(e.block_base, p);
            RFS_PTR_SET_FREE(e.block_base, 0);
            return e;
        };

        /* 左融合：先 [100,102)，再 [102,104) 物理贴 R+2 → 一条 [100,104) */
        ok = ok && rfs::extent_map(m, &root, 0, ext(100, 2, R + 2)) == RC_OK;
        ok = ok && rfs::extent_map(m, &root, 0, ext(102, 2, R + 4)) == RC_OK;
        /* 右融合：再 [98,100) 物理贴 R（在 [100,..) 前面）→ 一条 [98,104) */
        ok = ok && rfs::extent_map(m, &root, 0, ext(98, 2, R)) == RC_OK;
        /* 双融合：A=[300,302)，B=[304,306)，中间 [302,304) 物理贴两侧 → 三合一 */
        ok = ok && rfs::extent_map(m, &root, 0, ext(300, 2, S)) == RC_OK;
        ok = ok && rfs::extent_map(m, &root, 0, ext(304, 2, S + 4)) == RC_OK;
        ok = ok && rfs::extent_map(m, &root, 0, ext(302, 2, S + 2)) == RC_OK;
        /* 重叠防御：起点落在既有记录内 → OVERLAP */
        ok = ok && rfs::extent_map(m, &root, 0, ext(99, 1, R + 1)) == RC_ERR_OVERLAP;

        ok = ok && m.blk_bitmap_flush() == RC_OK;
        m.shutdown();
    }

    w6_dump d;
    ok = ok && w6_dump_root(dev, root, &d);
    ok = ok && d.structural && d.invariant && d.ext.size() == 2;
    if (d.ext.size() == 2) {
        ok = ok && d.ext[0].fblkbase == 98 && d.ext[0].length == 6 &&
             RFS_PTR_ADDR(d.ext[0].block_base) == R;
        ok = ok && d.ext[1].fblkbase == 300 && d.ext[1].length == 6 &&
             RFS_PTR_ADDR(d.ext[1].block_base) == S;
    }
    printf("     case2b: records=%lu [0]=%lu/%lu@%lu [1]=%lu/%lu@%lu\n",
           (unsigned long)d.ext.size(),
           d.ext.size() > 0 ? (unsigned long)d.ext[0].fblkbase : 0,
           d.ext.size() > 0 ? (unsigned long)d.ext[0].length : 0,
           d.ext.size() > 0 ? (unsigned long)RFS_PTR_ADDR(d.ext[0].block_base) : 0,
           d.ext.size() > 1 ? (unsigned long)d.ext[1].fblkbase : 0,
           d.ext.size() > 1 ? (unsigned long)d.ext[1].length : 0,
           d.ext.size() > 1 ? (unsigned long)RFS_PTR_ADDR(d.ext[1].block_base) : 0);
    w6_check(ok, "2b. map 四形态：左融合/右融合/双融合三合一 + 重叠防御");
}

/* ── 3. punch 三分支（head / tail / mid）+ 读零 ──
 * 前置：16 块 direct 文件（碎片卷上仍能一次拿 16 连块）→ punch 1 块触发
 * direct→extent 物化（旧 run 零搬移映射，记录一拆二），再分别在记录头/尾/中间
 * 各挖 1 块，覆盖 unmap 的 head / tail / mid 三条分支。 */
void w6_case3_punch(fake_device* dev)
{
    const uint64_t BLOCKS = 16;
    std::vector<uint8_t> pat((size_t)(BLOCKS * 4096));
    w5_fill_pattern(pat, 211);

    uint64_t ino = 0;
    bool ok = true;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_punch");
        ok = ok && res == RC_OK && f.valid();
        ino = f.d_ino;
        ok = ok && fs.truncate(f, 0) == 0;
        ok = ok && fs.pwrite(f, pat.data(), pat.size(), 0) == (int64_t)pat.size();
        /* punch 第 5 块：direct→extent 物化（§5.3 路径） */
        ok = ok && fs.punch_hole(f, 5 * 4096, 4096) == 0;
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    raven_Inode_t in{};
    ok = ok && w4_peek_inode(dev, ino, &in) && in.size == BLOCKS * 4096 &&
         RFS_INO1_GET_DIRECT(in.word1) == 0;
    w6_dump d0;
    ok = ok && w6_dump_file(dev, ino, &d0);
    ok = ok && d0.structural && d0.invariant && d0.ext.size() == 2 &&
         d0.mapped_blocks() == BLOCKS - 1;
    if (!ok) {
        printf("     case3: materialize records=%lu mapped=%lu\n",
               (unsigned long)d0.ext.size(), (unsigned long)d0.mapped_blocks());
        w6_check(false, "3. punch 三分支");
        return;
    }

    /* head：挖记录 0 首块；tail：挖记录 1 末块；mid：挖记录 1 中间块 */
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_punch");
        ok = ok && res == RC_OK && f.valid();
        ok = ok && fs.punch_hole(f, 0, 4096) == 0;         /* head [0,5) */
        ok = ok && fs.punch_hole(f, 15 * 4096, 4096) == 0; /* tail [6,16) */
        ok = ok && fs.punch_hole(f, 10 * 4096, 4096) == 0; /* mid  [6,15) → 拆二 */
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    w6_dump d1;
    ok = ok && w6_dump_file(dev, ino, &d1);
    ok = ok && d1.structural && d1.invariant && d1.ext.size() == 3 &&
         d1.mapped_blocks() == BLOCKS - 4;
    printf("     case3: records=%lu mapped=%lu (expect 3 / 12)\n",
           (unsigned long)d1.ext.size(), (unsigned long)d1.mapped_blocks());

    /* 洞读零 + 邻块不变 */
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_punch");
        ok = ok && res == RC_OK && f.valid();
        uint8_t z[4096];
        const uint64_t holes[4] = {0, 5, 10, 15};
        for (uint64_t h : holes) {
            __builtin_memset(z, 0xEE, sizeof(z));
            ok = ok && fs.pread(f, z, sizeof(z), h * 4096) == 4096;
            for (size_t i = 0; i < sizeof(z); ++i)
                if (z[i] != 0) { ok = false; break; }
        }
        uint8_t t[4096];
        const uint64_t keep[4] = {1, 4, 6, 14};
        for (uint64_t k : keep) {
            ok = ok && fs.pread(f, t, 4096, k * 4096) == 4096 &&
                 w5_bytes_eq(t, pat.data() + k * 4096, 4096);
        }
        ok = ok && fs.close(f) == 0;
    }
    /* KEEP_SIZE：size 不变 */
    ok = ok && w4_peek_inode(dev, ino, &in) && in.size == BLOCKS * 4096;

    /* 第四形态（整条记录删除）：punch 覆盖记录 [6,10) 全部 4 块 → 记录 3 → 2 */
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_punch");
        ok = ok && res == RC_OK && f.valid();
        ok = ok && fs.punch_hole(f, 6 * 4096, 4 * 4096) == 0;
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    w6_dump d2;
    ok = ok && w6_dump_file(dev, ino, &d2);
    ok = ok && d2.structural && d2.invariant && d2.ext.size() == 2 &&
         d2.mapped_blocks() == BLOCKS - 8;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_punch");
        ok = ok && res == RC_OK && f.valid();
        uint8_t z[4 * 4096];
        __builtin_memset(z, 0xEE, sizeof(z));
        ok = ok && fs.pread(f, z, sizeof(z), 6 * 4096) == (int64_t)sizeof(z);
        for (size_t i = 0; i < sizeof(z); ++i) if (z[i] != 0) { ok = false; break; }
        uint8_t t[4096];
        ok = ok && fs.pread(f, t, 4096, 11 * 4096) == 4096 &&
             w5_bytes_eq(t, pat.data() + 11 * 4096, 4096);
        ok = ok && fs.close(f) == 0;
    }
    /* 洞回填：把 [6,10) 重新写入（extent 态新分配 + 可能融合）→ 数据可读、
     * 不变量仍成立（这条覆盖「punch 挖出的洞再写」的分配/融合路径）。 */
    {
        std::vector<uint8_t> fill(4 * 4096);
        w5_fill_pattern(fill, 219);
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_punch");
        ok = ok && res == RC_OK && f.valid();
        ok = ok && fs.pwrite(f, fill.data(), fill.size(), 6 * 4096) ==
                       (int64_t)fill.size();
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
        w6_dump d3;
        ok = ok && w6_dump_file(dev, ino, &d3);
        ok = ok && d3.structural && d3.invariant &&
             d3.mapped_blocks() == BLOCKS - 4;
        uint8_t t[4096];
        int res2 = -1;
        ravenfs_entity_t fs2(dev, &res2, rfs_host_env());
        living_file_t g = fs2.open("/w6_punch");
        ok = ok && res2 == RC_OK && g.valid();
        ok = ok && fs2.pread(g, t, 4096, 7 * 4096) == 4096 &&
             w5_bytes_eq(t, fill.data() + 4096, 4096);
        ok = ok && fs2.close(g) == 0;
    }
    w6_check(ok, "3. punch 三分支（head/tail/mid）+ 整条删除 + 洞回填");
}

/* ── 4. truncate 缩容（块归还 / 树收缩）/ 稀疏扩容 ──
 * 用 punch 造出「2 条记录 + 1 个 1 块洞」的 extent 文件，缩容后仍是 2 条记录
 * （不触发 direct 坍缩），从而能验证 extent 态的稀疏扩容。 */
void w6_case4_truncate(fake_device* dev)
{
    const uint64_t BLOCKS = 16;
    std::vector<uint8_t> pat((size_t)(BLOCKS * 4096));
    w5_fill_pattern(pat, 301);

    uint64_t ino = 0;
    bool ok = true;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_sparse");
        ok = ok && res == RC_OK && f.valid();
        ino = f.d_ino;
        ok = ok && fs.truncate(f, 0) == 0;
        ok = ok && fs.pwrite(f, pat.data(), pat.size(), 0) == (int64_t)pat.size();
        ok = ok && fs.punch_hole(f, 5 * 4096, 4096) == 0;
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    std::vector<uint8_t> bm0;
    ok = ok && w6_bitmap(dev, &bm0);
    const uint64_t used0 = w6_used_bits(bm0, 16384);
    w6_dump d0;
    ok = ok && w6_dump_file(dev, ino, &d0);
    ok = ok && d0.structural && d0.invariant && d0.ext.size() == 2 &&
         d0.mapped_blocks() == BLOCKS - 1;
    if (!ok) {
        printf("     case4: prepare records=%lu\n", (unsigned long)d0.ext.size());
        w6_check(false, "4. truncate 缩容/稀疏扩容");
        return;
    }

    /* 缩到 10 块：整块域 [10,16) 释放（6 块），记录 [6,16) 缩成 [6,10) */
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_sparse");
        ok = ok && res == RC_OK && f.valid();
        ok = ok && fs.truncate(f, 10 * 4096) == 0;
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    std::vector<uint8_t> bm1;
    ok = ok && w6_bitmap(dev, &bm1);
    const uint64_t used1 = w6_used_bits(bm1, 16384);
    ok = ok && used0 - used1 == 6;
    w6_dump d1;
    ok = ok && w6_dump_file(dev, ino, &d1);
    ok = ok && d1.structural && d1.invariant && d1.ext.size() == 2 &&
         d1.mapped_blocks() == 9;
    for (const auto& e : d1.ext) ok = ok && e.fblkbase + e.length <= 10;
    printf("     case4: used %lu → %lu (Δ=%ld), records %lu → %lu\n",
           (unsigned long)used0, (unsigned long)used1, (long)(used0 - used1),
           (unsigned long)d0.ext.size(), (unsigned long)d1.ext.size());

    /* 被释放的 6 块位必须清零（只核对逻辑块 ≥10 的那部分） */
    {
        uint64_t freed = 0;
        for (const auto& e : d0.ext) {
            for (uint64_t b = 0; b < e.length; ++b) {
                const uint64_t lblk = e.fblkbase + b;
                if (lblk < 10) continue;
                bool used = true;
                if (!w6_bit_set(bm1, RFS_PTR_ADDR(e.block_base) + b, &used) || used)
                    ok = false;
                ++freed;
            }
        }
        ok = ok && freed == 6;
    }

    /* 读回：保留段一致（块 5 = 洞读零），EOF 短读 */
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_sparse");
        ok = ok && res == RC_OK && f.valid();
        uint8_t t[4096];
        ok = ok && fs.pread(f, t, 4096, 6 * 4096) == 4096 &&
             w5_bytes_eq(t, pat.data() + 6 * 4096, 4096);
        __builtin_memset(t, 0xEE, sizeof(t));
        ok = ok && fs.pread(f, t, 4096, 5 * 4096) == 4096;
        for (size_t i = 0; i < sizeof(t); ++i) if (t[i] != 0) { ok = false; break; }
        ok = ok && fs.pread(f, t, 16, 10 * 4096) == 0;
        ok = ok && fs.close(f) == 0;
    }

    /* extent 稀疏扩容：只推进 size，零分配、读零 */
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_sparse");
        ok = ok && res == RC_OK && f.valid();
        ok = ok && fs.truncate(f, 13 * 4096) == 0;
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    std::vector<uint8_t> bm2;
    ok = ok && w6_bitmap(dev, &bm2);
    const uint64_t used2 = w6_used_bits(bm2, 16384);
    ok = ok && used2 == used1;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_sparse");
        ok = ok && res == RC_OK && f.valid();
        uint8_t z[3 * 4096];
        __builtin_memset(z, 0xEE, sizeof(z));
        ok = ok && fs.pread(f, z, sizeof(z), 10 * 4096) == (int64_t)sizeof(z);
        for (size_t i = 0; i < sizeof(z); ++i) if (z[i] != 0) { ok = false; break; }
        ok = ok && fs.close(f) == 0;
    }

    /* 缩到 0：数据块 + 树节点块全部归还 */
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_sparse");
        ok = ok && res == RC_OK && f.valid();
        ok = ok && fs.truncate(f, 0) == 0;
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    std::vector<uint8_t> bm3;
    ok = ok && w6_bitmap(dev, &bm3);
    {
        for (const auto& e : d1.ext) {
            for (uint64_t b = 0; b < e.length; ++b) {
                bool used = true;
                if (!w6_bit_set(bm3, RFS_PTR_ADDR(e.block_base) + b, &used) || used)
                    ok = false;
            }
        }
        for (uint64_t nb : d1.nodes) {
            bool u0 = false, u1 = false;
            if (!w6_bit_set(bm1, nb, &u0) || !w6_bit_set(bm3, nb, &u1) || !u0 || u1)
                ok = false;
        }
    }
    raven_Inode_t in{};
    ok = ok && w4_peek_inode(dev, ino, &in) && in.size == 0 &&
         in.data_root == PTR_INVALID && RFS_INO1_GET_DIRECT(in.word1) == 0;
    printf("     case4: nodes=%lu used2=%lu\n", (unsigned long)d1.nodes.size(),
           (unsigned long)used2);
    w6_check(ok, "4. truncate 缩容：块归还/树条目收缩；稀疏扩容零分配；归零全释放");
}

/* ── 4b. extent → inline 回迁：truncate 到 ≤160B，树 + 数据块全释放 ── */
void w6_case4b_toinline(fake_device* dev)
{
    const uint64_t BLOCKS = 16;
    std::vector<uint8_t> pat((size_t)(BLOCKS * 4096));
    w5_fill_pattern(pat, 351);
    uint64_t ino = 0;
    bool ok = true;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_toinline");
        ok = ok && res == RC_OK && f.valid();
        ino = f.d_ino;
        ok = ok && fs.truncate(f, 0) == 0;
        ok = ok && fs.pwrite(f, pat.data(), pat.size(), 0) == (int64_t)pat.size();
        ok = ok && fs.punch_hole(f, 8 * 4096, 4096) == 0;   /* 物化成树 */
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    w6_dump d0;
    ok = ok && w6_dump_file(dev, ino, &d0);
    ok = ok && d0.structural && d0.invariant && d0.ext.size() == 2 &&
         d0.mapped_blocks() == BLOCKS - 1;

    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_toinline");
        ok = ok && res == RC_OK && f.valid();
        ok = ok && fs.truncate(f, 100) == 0;
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    raven_Inode_t in{};
    ok = ok && w4_peek_inode(dev, ino, &in);
    ok = ok && in.size == 100 && in.data_root == PTR_INVALID &&
         RFS_INO1_GET_DIRECT(in.word1) == 0 &&
         w5_bytes_eq(in.inline_data, pat.data(), 100);
    std::vector<uint8_t> bm;
    ok = ok && w6_bitmap(dev, &bm);
    for (const auto& e : d0.ext) {
        for (uint64_t b = 0; b < e.length; ++b) {
            bool used = true;
            if (!w6_bit_set(bm, RFS_PTR_ADDR(e.block_base) + b, &used) || used)
                ok = false;
        }
    }
    for (uint64_t nb : d0.nodes) {
        bool used = true;
        if (!w6_bit_set(bm, nb, &used) || used) ok = false;
    }
    printf("     case4b: data=%lu nodes=%lu all freed\n",
           (unsigned long)d0.mapped_blocks(), (unsigned long)d0.nodes.size());
    w6_check(ok, "4b. extent→inline 回迁：前置内容保留，数据块+树节点全归还");
}

/* ── 5. 多级树：2 块片段 × 800 → 叶分裂 + 内节点 ── */
void w6_case5_multilevel(fake_device* dev)
{
    const uint64_t blocks = 800;
    std::vector<uint8_t> pat((size_t)(blocks * 4096));
    w5_fill_pattern(pat, 401);
    uint64_t ino = 0;
    bool ok = true;
    uint64_t wdelta = 0, rdelta = 0;

    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_multi");
        if (res != RC_OK || !f.valid())
            printf("     case5: open res=%d err=%d\n", res, f.err);
        ok = ok && res == RC_OK && f.valid();
        ino = f.d_ino;
        const int trc = fs.truncate(f, 0);
        if (trc != 0) printf("     case5: truncate rc=%d\n", trc);
        ok = ok && trc == 0;
        const uint64_t w0 = dev->write_bytes();
        ok = ok && fs.pwrite(f, pat.data(), pat.size(), 0) == (int64_t)pat.size();
        wdelta = dev->write_bytes() - w0;
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    raven_Inode_t in{};
    ok = ok && w4_peek_inode(dev, ino, &in) && in.size == blocks * 4096 &&
         RFS_INO1_GET_DIRECT(in.word1) == 0;
    w6_dump d;
    ok = ok && w6_dump_file(dev, ino, &d);
    ok = ok && d.structural && d.invariant;
    ok = ok && d.depth >= 2 && d.inner >= 1 && d.leaves >= 2;
    ok = ok && d.mapped_blocks() == blocks;
    printf("     case5: records=%lu depth=%d leaves=%d inner=%d nodes=%lu\n",
           (unsigned long)d.ext.size(), d.depth, d.leaves, d.inner,
           (unsigned long)d.nodes.size());

    const uint64_t r0 = dev->read_bytes();
    ok = ok && w6_read_match(dev, "/w6_multi", 0, pat);
    rdelta = dev->read_bytes() - r0;
    printf("     case5: write-bytes=%lu payload=%lu ratio=%.2f read-bytes=%lu\n",
           (unsigned long)wdelta, (unsigned long)pat.size(),
           (double)wdelta / (double)pat.size(), (unsigned long)rdelta);

    /* 重挂载后读回（inode.data_root / 树节点全在盘上） */
    ok = ok && w6_read_match(dev, "/w6_multi", 0, pat);

    const bool pass = ok;
    if (!pass) printf("     case5: depth=%d leaves=%d inner=%d records=%lu\n",
                      d.depth, d.leaves, d.inner, (unsigned long)d.ext.size());
    w6_check(pass, "5. 多级树（叶分裂+内节点）：800 块碎片 extent，重挂载读回一致");
}

/* ── 5b. 跨叶融合（确定性构造）：叶边界上「逻辑紧贴 + 物理连续」的新段必须
 *        并进前驱叶末项，绝不留下可合并的相邻条目（god 的显式空白）。
 *
 * 构造：338 条 1 块记录（逻辑 0..337，物理两两不相邻）→ 第 338 条触发叶分裂
 * （叶 1 = 0..167 / 叶 2 = 168..337）；删掉逻辑 168 的记录，再把它补回去，
 * 但物理块落在记录 167 的紧邻块上 → 插入点 = 叶 2 首位 → 跨叶左融合。 */
void w6_case5b_cross_leaf(fake_device* dev)
{
    const uint32_t N = 338;
    bool ok = true;
    uint64_t root = 0;
    std::vector<uint64_t> phys(N, 0);

    {
        rfs::mount m;
        int r = -1;
        ok = ok && m.boot(dev, &r, rfs_host_env()) && r == RC_OK;
        if (!ok) { m.shutdown(); w6_check(false, "5b. 跨叶融合"); return; }
        ok = ok && rfs::extent_new_root_leaf(m, 0, &root) == RC_OK;

        /* 预留三连块 G / G+1 / G+2：G 给记录 167、G+2 给记录 169（叶 2 首项），
         * 中间的 G+1 留空当“桥” → 回填后前驱末项会同时与叶 2 首项紧贴，
         * 一口覆盖 merge_prev_leaf_last + merge_next_leaf_first 的三连跨叶情形。 */
        uint64_t G = 0;
        ok = ok && m.blk_alloc(3, 0, &G) == RC_OK;
        ok = ok && m.blk_free(G + 1, 1) == RC_OK;   /* 桥块保持空闲 */

        auto ext = [](uint64_t l, uint64_t p) {
            extent_t e{};
            e.fblkbase = l;
            e.length = 1;
            RFS_PTR_SET_ADDR(e.block_base, p);
            RFS_PTR_SET_FREE(e.block_base, 0);
            return e;
        };

        for (uint32_t i = 0; i < N && ok; ++i) {
            uint64_t p = 0;
            if (i == 167) {
                p = G;
            } else if (i == 169) {
                p = G + 2;
            } else {
                uint64_t pair = 0;
                if (m.blk_alloc(2, 0, &pair) != RC_OK) {
                    printf("     case5b: alloc fail at %u\n", i);
                    ok = false; break;
                }
                p = pair;
                /* gap = pair+1 **捏住不放**（W4 换芯后的新做法）。
                 * 旧手法是 free(pair+1) 留洞——那只对窗口分配器的 hint/next-fit
                 * 成立：best-fit 会立刻把 1 块的洞并回 run 尾（洞与右邻段相邻），
                 * 下一对 alloc 就从洞起步 → 相邻 → 记录提前融合（实测 338 条被
                 * 吞成 5 条）。现在 gap 保持占用：它既不是任何记录的物理块，
                 * 也不可能被回收去填缝——「隔一块别人的块」比「隔一块空闲」
                 * 对构造更强。 */
            }
            phys[i] = p;
            const int mrc = rfs::extent_map(m, &root, 0, ext(i, p));
            if (mrc != RC_OK) {
                printf("     case5b: map fail at %u rc=%d\n", i, mrc);
                ok = false; break;
            }
        }

        /* 删除逻辑 168（叶 2 首记录）→ 叶 2 count 170→169 */
        if (ok) {
            extent_t del = ext(168, phys[168]);
            const int urc = rfs::extent_unmap(m, &root, 0, del);
            if (urc != RC_OK) printf("     case5b: unmap rc=%d\n", urc);
            ok = urc == RC_OK;
        }
        /* 桥块占回（物理紧贴记录 167 的尾）→ 以逻辑 168 映射 → 跨叶左融合 */
        uint64_t got = 0;
        const int orc = m.blk_occupy_tail(phys[167], 1, &got);
        if (orc != RC_OK || got != 1)
            printf("     case5b: occupy rc=%d got=%lu\n", orc, (unsigned long)got);
        ok = ok && orc == RC_OK && got == 1;
        if (ok) {
            const int mrc = rfs::extent_map(m, &root, 0, ext(168, phys[167] + 1));
            if (mrc != RC_OK) printf("     case5b: bridge map rc=%d\n", mrc);
            ok = mrc == RC_OK;
        }
        if (!ok) printf("     case5b: root=%lu G=%lu\n", (unsigned long)root,
                        (unsigned long)G);

        ok = ok && m.blk_bitmap_flush() == RC_OK;
        m.shutdown();
    }

    w6_dump d;
    ok = ok && w6_dump_root(dev, root, &d);
    ok = ok && d.structural && d.invariant;
    ok = ok && d.depth == 2 && d.leaves == 2 && d.inner == 1;
    ok = ok && d.ext.size() == N - 2;   /* 删 1 条 + 叶 2 首项被三连融合吞掉 */
    ok = ok && d.mapped_blocks() == N;
    if (d.ext.size() > 167) {
        const extent_t& e = d.ext[167];
        ok = ok && e.fblkbase == 167 && e.length == 3 &&
             RFS_PTR_ADDR(e.block_base) == phys[167];
    } else {
        ok = false;
    }
    printf("     case5b: records=%lu depth=%d leaves=%d [167]=%lu/%lu@%lu\n",
           (unsigned long)d.ext.size(), d.depth, d.leaves,
           d.ext.size() > 167 ? (unsigned long)d.ext[167].fblkbase : 0,
           d.ext.size() > 167 ? (unsigned long)d.ext[167].length : 0,
           d.ext.size() > 167 ? (unsigned long)RFS_PTR_ADDR(d.ext[167].block_base) : 0);
    w6_check(ok, "5b. 跨叶融合（左并 + 后继叶首项三连）：无残留可合并条目");
}

/* ── 6. direct → extent 迁移：旧数据零搬移映射 ── */
void w6_case6_direct_migrate(fake_device* dev, uint64_t ino,
                             const std::vector<uint8_t>& old_pat)
{
    std::vector<uint8_t> more(3 * 4096);
    w5_fill_pattern(more, 501);
    bool ok = true;
    uint64_t wdelta = 0;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_direct");
        ok = ok && res == RC_OK && f.valid();
        const uint64_t w0 = dev->write_bytes();
        ok = ok && fs.pwrite(f, more.data(), more.size(), 8192) == (int64_t)more.size();
        wdelta = dev->write_bytes() - w0;
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    raven_Inode_t in{};
    ok = ok && w4_peek_inode(dev, ino, &in);
    ok = ok && in.size == 8192 + more.size() && RFS_INO1_GET_DIRECT(in.word1) == 0 &&
         in.data_root != PTR_INVALID;
    w6_dump d;
    ok = ok && w6_dump_file(dev, ino, &d);
    ok = ok && d.structural && d.invariant && d.mapped_blocks() == 5;
    std::vector<uint8_t> want = old_pat;
    want.insert(want.end(), more.begin(), more.end());
    ok = ok && w6_read_match(dev, "/w6_direct", 0, want);
    printf("     case6: records=%lu write-bytes=%lu (含树节点)\n",
           (unsigned long)d.ext.size(), (unsigned long)wdelta);
    w6_check(ok, "6. direct→extent 迁移：旧 run 零搬移映射，旧数据逐字节保持");
}

/* ── 7. inline → extent 直转（大文件首次写）── */
void w6_case7_inline_migrate(fake_device* dev, uint64_t ino)
{
    const uint64_t blocks = 600;
    std::vector<uint8_t> more((size_t)(blocks * 4096));
    w5_fill_pattern(more, 601);
    std::vector<uint8_t> head(88);
    for (int i = 0; i < 88; ++i) head[i] = (uint8_t)(0x30 + (i * 7) % 200);

    bool ok = true;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_inline");
        ok = ok && res == RC_OK && f.valid();
        ok = ok && fs.pwrite(f, more.data(), more.size(), 88) == (int64_t)more.size();
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    raven_Inode_t in{};
    ok = ok && w4_peek_inode(dev, ino, &in);
    ok = ok && in.size == 88 + more.size() && RFS_INO1_GET_DIRECT(in.word1) == 0 &&
         in.data_root != PTR_INVALID;
    w6_dump d;
    ok = ok && w6_dump_file(dev, ino, &d);
    ok = ok && d.structural && d.invariant && d.mapped_blocks() == blocks + 1;
    std::vector<uint8_t> want = head;
    want.insert(want.end(), more.begin(), more.end());
    ok = ok && w6_read_match(dev, "/w6_inline", 0, want);
    printf("     case7: records=%lu depth=%d leaves=%d\n",
           (unsigned long)d.ext.size(), d.depth, d.leaves);
    w6_check(ok, "7. inline→extent 直转：88B inline 内容迁出 + 600 段");
}

/* ── 8. 失败原子性（分配失败 / IO 注入）── */
void w6_case8_failure(fake_device* dev)
{
    bool ok = true;
    uint64_t ino = 0;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_multi");
        ok = ok && res == RC_OK && f.valid();
        ino = f.d_ino;
        (void)fs.close(f);
    }
    w6_dump before;
    ok = ok && w6_dump_file(dev, ino, &before);
    std::vector<uint8_t> bm_before;
    ok = ok && w6_bitmap(dev, &bm_before);

    /* 8a. 卷满 → 追加新块 → NO_BLOCK，树与账本零改动 */
    {
        std::vector<std::pair<uint64_t, uint64_t>> filler;
        rfs::mount m;
        int r = -1;
        ok = ok && m.boot(dev, &r, rfs_host_env()) && r == RC_OK;
        if (m.mounted) {
            for (int guard = 0; guard < 100000; ++guard) {
                uint64_t b = 0, got = 0;
                const int rc = m.blk_alloc_soft(1ull << 20, &b, &got);
                if (rc == RC_ERR_NO_BLOCK) break;
                if (rc != RC_OK) { ok = false; break; }
                filler.push_back({b, got});
            }
            ok = ok && m.blk_bitmap_flush() == RC_OK;
            m.shutdown();
        }

        /* 卷满态下的 NO_BLOCK 写。⚠ entity 必须有自己的作用域：它持有的常驻
         * 位图是「卷满」时刻的快照，W4 换芯后 umount/任意 sync 都整幅写回——
         * 若让它活过下面 m2 的释放，析构时会把全 1 位图盖回去（旧窗口分配器
         * 有 dirty 位、stale sync 是 no-op，所以这个生命周期越界以前无害）。 */
        {
            int res = -1;
            ravenfs_entity_t fs(dev, &res, rfs_host_env());
            living_file_t f = fs.open("/w6_multi");
            ok = ok && res == RC_OK && f.valid();
            uint8_t one[4096];
            __builtin_memset(one, 0x5A, sizeof(one));
            const int64_t n = fs.pwrite(f, one, sizeof(one), 800 * 4096);
            if (n != -RC_ERR_NO_BLOCK) printf("     8a: full-volume rc=%ld\n", (long)n);
            ok = ok && n == -RC_ERR_NO_BLOCK;
            ok = ok && fs.close(f) == 0;
        }                          /* ← fs 析构（sync+umount）在 m2 释放之前完成 */

        rfs::mount m2;
        int r2 = -1;
        ok = ok && m2.boot(dev, &r2, rfs_host_env()) && r2 == RC_OK;
        if (m2.mounted) {
            for (auto& x : filler) (void)m2.blk_free(x.first, x.second);
            ok = ok && m2.blk_bitmap_flush() == RC_OK;
            m2.shutdown();
        }
        printf("     8a: filler=%lu\n", (unsigned long)filler.size());
    }

    w6_dump after_alloc;
    ok = ok && w6_dump_file(dev, ino, &after_alloc);

    printf("     8a: entries before=%lu after=%lu mapped %lu→%lu\n",
           (unsigned long)before.ext.size(), (unsigned long)after_alloc.ext.size(),
           (unsigned long)before.mapped_blocks(),
           (unsigned long)after_alloc.mapped_blocks());
    std::vector<uint8_t> bm_alloc;
    ok = ok && w6_bitmap(dev, &bm_alloc);
    bool same_bits = true;
    for (uint64_t blk = 0; blk < 16384 && same_bits; ++blk) {
        bool a = false, b = false;
        if (!w6_bit_set(bm_before, blk, &a) || !w6_bit_set(bm_alloc, blk, &b)) break;
        if (a != b) same_bits = false;
    }
    ok = ok && same_bits && after_alloc.ext.size() == before.ext.size();

    /* 8b. 注入一次写失败（数据阶段）→ IO 错误 + 树/账本/内容复原 */
    {
        std::vector<uint8_t> two(2 * 4096);
        w5_fill_pattern(two, 701);
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_multi");
        ok = ok && res == RC_OK && f.valid();
        const int64_t sz0 = fs.lseek(f, 0, ravenfs_entity_t::seek_end);
        const uint64_t wc0 = dev->write_calls();
        dev->fail_write_once_after(1);
        const int64_t n = fs.pwrite(f, two.data(), two.size(), 800 * 4096);
        dev->fail_writes_after(0);
        printf("     8b: size=%ld calls %lu→%lu\n", (long)sz0,
               (unsigned long)wc0, (unsigned long)dev->write_calls());
        if (n != -RC_ERR_IO) printf("     8b: injected rc=%ld\n", (long)n);
        ok = ok && n == -RC_ERR_IO;
        ok = ok && fs.close(f) == 0;
    }
    w6_dump after_io;
    ok = ok && w6_dump_file(dev, ino, &after_io);
    std::vector<uint8_t> bm_io;
    ok = ok && w6_bitmap(dev, &bm_io);
    bool same_entries = (after_io.ext.size() == before.ext.size());
    for (size_t i = 0; same_entries && i < before.ext.size(); ++i) {
        const extent_t& a = before.ext[i];
        const extent_t& b = after_io.ext[i];
        if (a.fblkbase != b.fblkbase || a.length != b.length ||
            RFS_PTR_ADDR(a.block_base) != RFS_PTR_ADDR(b.block_base))
            same_entries = false;
    }
    bool same_bits2 = true;
    for (uint64_t blk = 0; blk < 16384 && same_bits2; ++blk) {
        bool a = false, b = false;
        if (!w6_bit_set(bm_before, blk, &a) || !w6_bit_set(bm_io, blk, &b)) break;
        if (a != b) same_bits2 = false;
    }
    ok = ok && same_entries && same_bits2 && after_io.structural;
    printf("     8b: entries before=%lu after=%lu mapped %lu→%lu bits_same=%d\n",
           (unsigned long)before.ext.size(), (unsigned long)after_io.ext.size(),
           (unsigned long)before.mapped_blocks(),
           (unsigned long)after_io.mapped_blocks(), (int)same_bits2);

    /* 故障清除后重试成功（映射/写入恢复正常） */
    {
        std::vector<uint8_t> two(2 * 4096);
        w5_fill_pattern(two, 702);
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_multi");
        ok = ok && res == RC_OK && f.valid();
        ok = ok && fs.pwrite(f, two.data(), two.size(), 800 * 4096) ==
                       (int64_t)two.size();
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
        w6_dump retry;
        ok = ok && w6_dump_file(dev, ino, &retry);
        ok = ok && retry.structural && retry.invariant &&
             retry.mapped_blocks() == 802;
    }
    w6_check(ok, "8. 失败原子性：卷满 NO_BLOCK / IO 注入 → 树与账本零改动");
}

/* ── 9. 写/读字节计数（无整文件重拷）── */
void w6_case9_bytes(fake_device* dev)
{
    uint64_t ino = 0;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_multi");
        if (res != RC_OK || !f.valid()) { w6_check(false, "9. 字节计数"); return; }
        ino = f.d_ino;
        (void)fs.close(f);
    }
    std::vector<uint8_t> blk(4096);
    w5_fill_pattern(blk, 801);

    bool ok = true;
    uint64_t ov_write = 0;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_multi");
        ok = ok && res == RC_OK && f.valid();
        const uint64_t w0 = dev->write_bytes();
        ok = ok && fs.pwrite(f, blk.data(), blk.size(), 4 * 4096) == 4096;
        ov_write = dev->write_bytes() - w0;
        ok = ok && fs.close(f) == 0;
    }
    w6_dump d;
    ok = ok && w6_dump_file(dev, ino, &d);
    const uint64_t mapped = d.mapped_blocks();

    uint64_t full_read = 0;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_multi");
        ok = ok && res == RC_OK && f.valid();
        std::vector<uint8_t> rb((size_t)(mapped * 4096));
        const uint64_t r0 = dev->read_bytes();
        const int64_t sz = fs.lseek(f, 0, ravenfs_entity_t::seek_end);
        const int64_t got = fs.pread(f, rb.data(), rb.size(), 0);
        if (got != (int64_t)rb.size())
            printf("     9: size=%ld pread=%ld want=%lu\n", (long)sz, (long)got,
                   (unsigned long)rb.size());
        ok = ok && got == (int64_t)rb.size();
        full_read = dev->read_bytes() - r0;
        ok = ok && fs.close(f) == 0;
    }
    printf("     9: overwrite4K write=%lu ; full-read bytes=%lu / payload=%lu\n",
           (unsigned long)ov_write, (unsigned long)full_read,
           (unsigned long)(mapped * 4096));
    /* 4K 覆盖写恒等于 4K（不重拷）；整读只读数据 + 少量树节点（< 2×payload） */
    ok = ok && ov_write == 4096 &&
         full_read < (mapped * 4096) * 2 + 65536;
    w6_check(ok, "9. 写/读字节计数：覆盖写 4K、整读 ≈ payload（无整文件重拷）");
}

/* ── 11. truncate 扩容（inline→direct 零垫底 / direct 扩尾 / 回迁 inline）── */
void w6_case11_grow(fake_device* dev)
{
    uint64_t ino = 0;
    bool ok = true;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_grow");
        ok = ok && res == RC_OK && f.valid();
        ino = f.d_ino;
        ok = ok && fs.truncate(f, 0) == 0;
        ok = ok && fs.truncate(f, 200) == 0;      /* 0→200：inline 溢出 → 零垫底 */
        ok = ok && fs.truncate(f, 5000) == 0;     /* direct 扩尾 */
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    raven_Inode_t in{};
    ok = ok && w4_peek_inode(dev, ino, &in) && in.size == 5000;
    /* 0→200 是 inline→direct；200→5000 若物理尾被前面用例占住，按新契约
     * 零搬移转 extent（不再整文件重分配）——两种形态都合法，零垫底/缩容语义不变。 */
    printf("     case11: after grow form=%s\n",
           RFS_INO1_GET_DIRECT(in.word1) ? "direct" : "extent");
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_grow");
        ok = ok && res == RC_OK && f.valid();
        std::vector<uint8_t> z(5000, 0xEE);
        ok = ok && fs.pread(f, z.data(), z.size(), 0) == 5000;
        for (size_t i = 0; i < z.size(); ++i) if (z[i] != 0) { ok = false; break; }
        ok = ok && fs.truncate(f, 100) == 0;      /* 5000→100：回迁 inline */
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    ok = ok && w4_peek_inode(dev, ino, &in) && in.size == 100 &&
         in.data_root == PTR_INVALID && RFS_INO1_GET_DIRECT(in.word1) == 0;
    printf("     case11: grow 0→200→5000 (zero-filled) → shrink 100 (inline)\n");
    w6_check(ok, "11. truncate 扩容零垫底 / direct 扩尾 / 缩回 inline");
}

/* ── 10. 欠载平衡 + 根收缩：2 叶树缩容到 400 块 → 合并成单叶、根内节点释放 ── */
void w6_case10_balance(fake_device* dev)
{
    uint64_t ino = 0;
    bool ok = true;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_multi");
        ok = ok && res == RC_OK && f.valid();
        ino = f.d_ino;
        (void)fs.close(f);
    }
    w6_dump d0;
    ok = ok && w6_dump_file(dev, ino, &d0);
    ok = ok && d0.structural && d0.invariant && d0.depth >= 2 && d0.nodes.size() >= 3;

    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_multi");
        ok = ok && res == RC_OK && f.valid();
        ok = ok && fs.truncate(f, 400 * 4096) == 0;
        ok = ok && fs.close(f) == 0 && fs.sync() == 0;
    }
    w6_dump d1;
    ok = ok && w6_dump_file(dev, ino, &d1);
    ok = ok && d1.structural && d1.invariant;
    ok = ok && d1.depth == 1 && d1.leaves == 1 && d1.inner == 0;
    ok = ok && d1.mapped_blocks() == 400;
    /* 合并掉的叶子 + 收缩掉的根都必须归还；留下的单叶块仍 used */
    std::vector<uint8_t> bm;
    ok = ok && w6_bitmap(dev, &bm);
    uint32_t still_used = 0;
    for (uint64_t nb : d0.nodes) {
        bool used = true;
        if (!w6_bit_set(bm, nb, &used)) { ok = false; continue; }
        if (used) ++still_used;
    }
    ok = ok && still_used == 1;
    /* 前 400 块数据保持原样 */
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open("/w6_multi");
        ok = ok && res == RC_OK && f.valid();
        std::vector<uint8_t> rb(4096);
        ok = ok && fs.pread(f, rb.data(), rb.size(), 399 * 4096) == 4096;
        ok = ok && fs.close(f) == 0;
    }
    printf("     case10: depth %d→%d nodes %lu→%lu, node blocks still used=%u\n",
           d0.depth, d1.depth, (unsigned long)d0.nodes.size(),
           (unsigned long)d1.nodes.size(), still_used);
    w6_check(ok, "10. 欠载平衡 + 根收缩：2 叶合并为单叶，旧节点块归还");
}

void w6_suite(fake_device* dev)
{
    printf("== W6 套件（extent B+tree map/unmap + punch + truncate + 多级树）==\n");
    uint64_t direct_ino = 0, inline_ino = 0;
    std::vector<uint8_t> direct_pat;
    if (!w6_prepare(dev, &direct_ino, &inline_ino, &direct_pat)) {
        w6_check(false, "0. 前置：direct / inline 文件");
        return;
    }
    {
        raven_Inode_t a{}, b{};
        const bool ok = w4_peek_inode(dev, direct_ino, &a) &&
                        w4_peek_inode(dev, inline_ino, &b) &&
                        a.size == 8192 && RFS_INO1_GET_DIRECT(a.word1) == 1 &&
                        b.size == 88 && b.data_root == PTR_INVALID;
        w6_check(ok, "0. 前置：direct(8K) / inline(88B) 基线形态");
    }

    uint32_t marked = 0;
    const bool fr1 = w6_fragment(dev, 512, &marked);
    printf("     frag512: marked=%u\n", marked);
    w6_check(fr1, "0. 碎片化（stride=512，无 2MiB 连续段）");

    w6_case1_fragmented(dev);
    w6_case2_invariant(dev);
    w6_case2b_map_forms(dev);
    w6_case3_punch(dev);
    w6_case4_truncate(dev);
    w6_case4b_toinline(dev);

    /* 跨叶融合需要 3 块连续（记录 167 / 桥 / 记录 169），必须在 stride=3 之前 */
    w6_case5b_cross_leaf(dev);

    const bool fr2 = w6_fragment(dev, 3, &marked);
    printf("     frag2: marked=%u\n", marked);
    w6_check(fr2, "0. 碎片化（stride=3，2 块 run：节点可分配、数据必裂段）");

    w6_case5_multilevel(dev);
    w6_case6_direct_migrate(dev, direct_ino, direct_pat);
    w6_case7_inline_migrate(dev, inline_ino);
    w6_case8_failure(dev);
    w6_case9_bytes(dev);
    w6_case10_balance(dev);
    w6_case11_grow(dev);
}

/* ════════════════════════════════════════════════════════════════
 * W7.5 套件：inode 数据面 direct+tree 兼容 + fr 用尽动态扩容
 *
 * 单卷顺序执行（与 w6 同口径：一个 fresh 64MiB 镜像跑完整条链）：
 *   0  基线（pieces 32 / direct / 单 extent / fr {1,1023}）
 *   1  1023 → grow（pieces 33、fr 扩展、新 inode 可读写、dentry 自校验）
 *   2  邻接 grow → sync 后 ctl.direct=1
 *   3  碎片 grow → tree 态 → sync ctl.direct=0 → 重挂载读写/继续分配
 *   5b 树重建 IO 注入 → 旧 SB/旧树不变；重试成功
 *   4  fr 区扩容（条目 > capacity → 换新块 + capacity=cnt → 重挂载一致）
 *   5a 卷满 grow 失败 → NO_BLOCK、映射/pieces/fr 零改动
 * 用例 1/2 共用同一次「fresh 卷 + 邻接空间」grow：mkfs 的 fr 区紧贴 inode
 * 平面尾（块 66），测试先用 spacer + 一次真实 sync 把 fr 区搬走并归还占位块，
 * 否则「物理尾邻接」在该布局上永远不可达（不是实现路径，只是布置）。
 * ════════════════════════════════════════════════════════════════ */
int g_w75_fail = 0;

void w75_check(bool ok, const char* what)
{
    printf("[W7.5] %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) ++g_w75_fail;
}

/* 一次 fresh 挂载能看到/校验的全部关键量（读盘面真值，不靠内存残留） */
struct w75_view {
    bool     ok      = false;
    uint64_t pieces  = 0;
    uint64_t inodes  = 0;
    uint32_t extents = 0;
    bool     direct  = false;
    uint64_t ctl_ptr = 0;
    uint64_t fr_base = 0;
    uint64_t fr_blocks = 0;
    uint64_t fr_cap  = 0;
    uint64_t fr_entry = 0;
    uint64_t fr_free = 0;
    uint64_t data_start = 0;
};

bool w75_view_read(fake_device* dev, w75_view* v)
{
    rfs::mount m;
    int r = -1;
    if (!m.boot(dev, &r, rfs_host_env()) || r != RC_OK) {
        printf("     w75_view boot failed res=%d\n", r);
        m.shutdown();
        return false;
    }
    v->ok         = true;
    v->pieces     = m.g.inode_pieces;
    v->inodes     = m.inode_count();
    v->extents    = m.inode_plane_.extent_count();
    v->direct     = m.inode_plane_.disk_is_direct();
    v->ctl_ptr    = RFS_IDP_CTL_PTR(m.sb.inode_data_ctl);
    v->fr_base    = m.fr_alloc_.region_base();
    v->fr_blocks  = m.fr_alloc_.region_blocks();
    v->fr_cap     = m.fr_alloc_.capacity();
    v->fr_entry   = m.fr_alloc_.entry_count();
    v->fr_free    = m.fr_alloc_.free_inodes();
    v->data_start = m.data_start_;
    m.shutdown();
    return true;
}

/* 真·卷满：先填 [meta_floor, data_start) 的空洞（地址定向，逐块跳过已用），
 * 再按扫描器填 [data_start, data_end)。W7.5 的 grow 允许复用 inode 平面尾后
 * 的空洞（物理尾邻接），所以「卷满」必须把这些洞也吃掉，否则 grow 仍能成功。 */
bool w75_fill_all(rfs::mount& m)
{
    uint64_t b = m.meta_floor_;
    const uint64_t ds = m.data_start_;
    while (b < ds) {
        uint64_t got = 0;
        const int rc = m.blk_occupy_tail(b - 1, ds - b, &got);
        if (rc == RC_ERR_IO || rc == RC_ERR_STATE) return false;
        if (rc == RC_OK && got > 0) { b += got; continue; }
        ++b;                                  /* 该块已用：跳过 */
    }
    return w2_fill_up(m);
}

/* 建 n 个 /g%04u 文件（走真实 entity create 路径），返回最后一个 inode */
bool w75_create_range(fake_device* dev, uint32_t from, uint32_t n, uint64_t* out_last,
                      int* out_err)
{
    int res = -1;
    ravenfs_entity_t fs(dev, &res, rfs_host_env());
    if (res != RC_OK) { if (out_err) *out_err = res; return false; }
    for (uint32_t i = 0; i < n; ++i) {
        char name[16];
        snprintf(name, sizeof(name), "g%04u", (unsigned)(from + i));
        living_file_t f = fs.open(name);
        if (!f.valid()) {
            printf("     w75_create: name=%s (i=%u) err=%d\n", name, (unsigned)i, f.err);
            if (out_err) *out_err = f.err;
            return false;
        }
        if (fs.close(f) != 0) { if (out_err) *out_err = -RC_ERR_IO; return false; }
        if (out_last) *out_last = f.d_ino;
    }
    return true;
}

/* 写一个 4KiB pattern 到 path → close → sync，再新挂载读回逐字节比对 */
bool w75_write_read(fake_device* dev, const char* path, uint8_t seed)
{
    std::vector<uint8_t> pat(4096);
    w5_fill_pattern(pat, seed);

    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open(path);
        if (res != RC_OK || !f.valid()) return false;
        const bool w = fs.pwrite(f, pat.data(), pat.size(), 0) == (int64_t)pat.size();
        const bool c = fs.close(f) == 0;
        const bool s = fs.sync() == 0;
        if (!(w && c && s)) return false;
    }
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t f = fs.open(path);
        if (res != RC_OK || !f.valid()) return false;
        std::vector<uint8_t> got(pat.size(), 0xEE);
        const int64_t n = fs.pread(f, got.data(), got.size(), 0);
        const bool ok = (n == (int64_t)pat.size()) &&
                        w5_bytes_eq(got.data(), pat.data(), pat.size());
        const bool c = fs.close(f) == 0;
        return ok && c;
    }
}

void w75_suite(fake_device* dev)
{
    printf("== W7.5 套件（inode 数据面 direct/tree + fr grow）==\n");
    bool ok = true;

    /* ── 0. 基线 ── */
    {
        w75_view v{};
        const bool vok = w75_view_read(dev, &v);
        printf("     base: pieces=%lu inodes=%lu ext=%u direct=%d fr_entries=%lu free=%lu\n",
               (unsigned long)v.pieces, (unsigned long)v.inodes, v.extents,
               (int)v.direct, (unsigned long)v.fr_entry, (unsigned long)v.fr_free);
        ok = ok && vok && v.pieces == 32 && v.inodes == 1024 && v.direct &&
             v.extents == 1 && v.fr_entry == 1 && v.fr_free == 1023;
        w75_check(ok, "0. fresh：pieces=32 / direct / 单 extent / fr {1,1023}");
    }

    /* ── 1. 1023 → grow（先布置出真正邻接的物理尾）──
     * ① spacer 4 块（占 67..70，hint 推到 71）
     * ② 建 1022 个文件（spacer 已占 inode 1 → 1..1023 用满、fr 抽干 = 0 条）
     *    该 entity 析构的 sync 会因 0 != capacity 把 fr 区搬到 71，旧 66 释放
     * ③ truncate spacer 归还 67..70 → 66..70 连续空闲、71 是 fr 区
     * ④ 第 1024 个 inode（g1022）触发 grow：occupy_tail 拿 66/67 → 邻接合并 */
    {
        std::vector<uint8_t> sp_pat(4 * 4096, 0x5A);
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t sp = fs.open("/w75_spacer");
        ok = ok && res == RC_OK && sp.valid();
        ok = ok && fs.pwrite(sp, sp_pat.data(), sp_pat.size(), 0) == (int64_t)sp_pat.size();
        ok = ok && fs.close(sp) == 0;
        w75_check(ok, "1a. 布置：spacer 4 块（把 hint 推到 71）");
    }
    {
        int err = 0;
        const bool c = w75_create_range(dev, 0, 1022, nullptr, &err);
        if (!c) printf("     create 1022 err=%d\n", err);
        ok = ok && c;
        w75_view v{};
        ok = ok && w75_view_read(dev, &v) && v.fr_entry == 0 && v.fr_free == 0 &&
             v.fr_base != 66;   /* fr 区已搬离 inode 平面尾（旧 66 释放） */
        printf("     after1023: fr_base=%lu entries=%lu free=%lu pieces=%lu\n",
               (unsigned long)v.fr_base, (unsigned long)v.fr_entry,
               (unsigned long)v.fr_free, (unsigned long)v.pieces);
        w75_check(ok, "1b. 1023 个 inode 用尽（spacer+1022 文件，fr 区已换到 71）");
    }
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        living_file_t sp = fs.open("/w75_spacer");
        ok = ok && res == RC_OK && sp.valid();
        ok = ok && fs.truncate(sp, 0) == 0;
        ok = ok && fs.close(sp) == 0;
        w75_check(ok, "1c. 布置：spacer truncate(0) 归还 67..70（物理尾连续）");
    }
    uint64_t ino_grow = 0;
    {
        int err = 0;
        const uint64_t pieces_before = 33 - 33 + 32;   /* 32 */
        const bool c = w75_create_range(dev, 1022, 1, &ino_grow, &err);
        if (!c) printf("     create 1024th err=%d\n", err);
        ok = ok && c;
        w75_view v{};
        ok = ok && w75_view_read(dev, &v);
        printf("     grow#1: pieces=%lu (was %lu) inodes=%lu ext=%u direct=%d ino=%lu\n",
               (unsigned long)v.pieces, (unsigned long)pieces_before,
               (unsigned long)v.inodes, v.extents, (int)v.direct,
               (unsigned long)ino_grow);
        ok = ok && v.pieces == 33 && v.inodes == 1056 && v.extents == 1 &&
             ino_grow >= 1024;
        w75_check(ok, "1d. 第 1024 个 → grow 成功（pieces 33 / 新 inode 可分配）");
    }
    /* 新 inode 可读写 + dentry 树自校验 */
    {
        char name[16];
        snprintf(name, sizeof(name), "g%04u", 1022u);
        ok = ok && w75_write_read(dev, name, 77);
        rfs::mount m;
        int r = -1;
        rfs::dentry_stats st{};
        const bool bok = m.boot(dev, &r, rfs_host_env()) && r == RC_OK &&
                         rfs::dentry_tree_stats(m, &st) == RC_OK &&
                         st.entries == 1024 && st.depth >= 2;
        printf("     dentry: entries=%lu depth=%u leaves=%u inner=%u\n",
               (unsigned long)st.entries, st.depth, st.leaves, st.inner_nodes);
        m.shutdown();
        ok = ok && bok;
        w75_check(ok, "1e. grow 出的 inode 读写一致 + dentry 树自校验（1024 条）");
    }

    /* ── 2. 邻接 grow → sync 后 ctl.direct=1 ── */
    {
        w75_view v{};
        const bool vok = w75_view_read(dev, &v);
        printf("     direct? pieces=%lu ext=%u direct=%d ctl_ptr=%lu\n",
               (unsigned long)v.pieces, v.extents, (int)v.direct,
               (unsigned long)v.ctl_ptr);
        ok = ok && vok && v.pieces == 33 && v.extents == 1 && v.direct;
        w75_check(ok, "2. 邻接 grow → sync 后 ctl.direct=1（单段 [0,66)）");
    }

    /* ── 3. 碎片 grow → tree 态 → 重挂载 ── */
    uint64_t tree_root0 = 0;
    {
        /* 占住当前物理尾块（plane 上界 = 68）→ 邻接分支不可用 */
        rfs::mount m;
        int r = -1;
        ok = ok && m.boot(dev, &r, rfs_host_env()) && r == RC_OK;
        const uint64_t tail = m.g.inode_plane_end;
        uint64_t got = 0;
        const int rc = m.blk_occupy_tail(tail - 1, 1, &got);
        /* 尾块本来就可能被 mkfs 的 Backup SB 占用（随机散布在 [68,bitmap_start)）
         * —— "已被占" 同样是我们要的前置态，不算失败。 */
        const bool tail_blocked = (rc == RC_OK && got == 1) || (rc == RC_ERR_NO_BLOCK);
        ok = ok && tail_blocked && m.blk_bitmap_flush() == RC_OK;
        printf("     占住物理尾块 %lu（grow 只能拿到不邻接的 8K run）\n",
               (unsigned long)tail);
        m.shutdown();
    }
    uint64_t ino_tree = 0;
    {
        int err = 0;
        const bool c = w75_create_range(dev, 1023, 32, &ino_tree, &err);
        if (!c) printf("     create 32 (grow#2) err=%d\n", err);
        ok = ok && c;
        w75_view v{};
        ok = ok && w75_view_read(dev, &v);
        const uint32_t ext = v.extents;
        printf("     grow#2: pieces=%lu extents=%u ino=%lu\n",
               (unsigned long)v.pieces, ext, (unsigned long)ino_tree);
        ok = ok && v.pieces == 34 && v.inodes == 1088 && ext == 2;
        w75_check(ok, "3a. 碎片 grow → 两条 extent（pieces 34）");
    }
    {
        char name[16];
        snprintf(name, sizeof(name), "g%04u", 1023u + 31u);
        ok = ok && w75_write_read(dev, name, 91);
        w75_view v{};
        const bool vok = w75_view_read(dev, &v);
        tree_root0 = v.ctl_ptr;
        printf("     tree: pieces=%lu ext=%u direct=%d root=%lu\n",
               (unsigned long)v.pieces, v.extents, (int)v.direct,
               (unsigned long)v.ctl_ptr);
        ok = ok && vok && v.pieces == 34 && v.extents == 2 && !v.direct &&
             v.ctl_ptr != 0 && (v.ctl_ptr & 1u) == 0;
        w75_check(ok, "3b. sync 后 ctl.direct=0（新树根，旧 direct 段不再引用）");
    }
    {
        /* 重挂载（新 mount 读 tree 态）→ 读回已写 inode + 继续分配/写文件 */
        w75_view v{};
        const bool vok = w75_view_read(dev, &v);
        ok = ok && vok && v.pieces == 34 && v.extents == 2 && !v.direct &&
             v.ctl_ptr == tree_root0;
        ok = ok && w75_write_read(dev, "g1054", 91);          /* 2nd extent 的 inode */

        /* 跨 extent 直读/直写校验：ino 1056 = 第二条 extent 的首个 inode */
        raven_Inode_t in{};
        const bool r1 = w4_peek_inode(dev, 1056, &in);
        const bool r2 = r1 && w4_poke_inode(dev, 1056, in);
        raven_Inode_t in2{};
        const bool r3 = r2 && w4_peek_inode(dev, 1056, &in2) &&
                        in2.word1 == in.word1 && in2.size == in.size &&
                        in2.data_root == in.data_root;
        ok = ok && r1 && r2 && r3;
        w75_check(ok, "3c. tree 态重挂载：读回内容 + 跨 extent inode 读写");
    }
    {
        int err = 0;
        w75_view v0{}, v1{};
        ok = ok && w75_view_read(dev, &v0);
        const bool c = w75_create_range(dev, 1055, 5, nullptr, &err);
        if (!c) printf("     post-remount create err=%d\n", err);
        ok = ok && c;
        ok = ok && w75_write_read(dev, "g1059", 33);
        ok = ok && w75_view_read(dev, &v1) && v1.pieces == v0.pieces &&
             v1.fr_free == v0.fr_free - 5;      /* 5 个新文件（写的是已存在的那一个） */
        w75_check(ok, "3d. tree 态继续分配/写文件（片数不变，fr 正常扣减）");
    }

    /* ── 5b. sync 树重建 IO 注入 → 旧结构不变（SB 不换）── */
    {
        rfs::mount m;
        int r = -1;
        ok = ok && m.boot(dev, &r, rfs_host_env()) && r == RC_OK;
        const uint64_t pieces0 = m.g.inode_pieces;
        const uint64_t root0   = m.inode_plane_.disk_ptr();
        uint64_t ino = 0;
        int rc = RC_OK;
        while ((rc = m.fr_alloc_.alloc(1, &ino)) == RC_OK) { /* 抽干 fr */ }
        ok = ok && rc == RC_ERR_NO_INODE;
        const int grc = m.inode_plane_.grow(m, 1);
        ok = ok && grc == RC_OK && m.g.inode_pieces == pieces0 + 1;

        /* 允许 1 次写后失败：新根叶已落盘、后续节点写失败 → 走 discard 清理，
         * 覆盖「树建到一半」而非「第一个 IO 就失败」的更强回滚路径。 */
        dev->fail_writes_after(1);
        const int src = m.fr_alloc_.sync();
        dev->fail_clear();

        /* 盘面真值：另起一个 mount 读 SB（不动盘） */
        w75_view v{};
        const bool vok = w75_view_read(dev, &v);
        printf("     inject: sync=%d disk_pieces=%lu (mem=%lu) disk_root=%lu (old %lu)\n",
               src, (unsigned long)v.pieces, (unsigned long)m.g.inode_pieces,
               (unsigned long)v.ctl_ptr, (unsigned long)root0);
        ok = ok && src == RC_ERR_IO && vok && v.pieces == pieces0 &&
             v.ctl_ptr == root0 && m.g.inode_pieces == pieces0 + 1;

        /* 失败清除后重试：同一 mount 的 dirty 态仍在，必须能补提交 */
        const int src2 = m.fr_alloc_.sync();
        ok = ok && src2 == RC_OK;
        w75_view v2{};
        ok = ok && w75_view_read(dev, &v2) && v2.pieces == pieces0 + 1;
        w75_check(ok, "5b. 树重建 IO 注入：旧 SB/旧树不变；清障后重试提交成功");
        m.shutdown();
    }

    /* ── 4. fr 区扩容（条目 > capacity → 换新块 + capacity=cnt）── */
    {
        rfs::mount m;
        int r = -1;
        ok = ok && m.boot(dev, &r, rfs_host_env()) && r == RC_OK;
        const uint64_t n = m.inode_count();
        for (uint64_t i = 1; i < n; i += 2) {
            if (m.fr_alloc_.contains(i)) continue;
            (void)m.fr_alloc_.free_inode(i);             /* 造不邻接空闲段（测试口） */
        }
        const uint64_t entries = m.fr_alloc_.entry_count();
        const uint64_t cap_before = m.fr_alloc_.capacity();
        const uint64_t blocks_before = m.fr_alloc_.region_blocks();
        const int src = m.fr_alloc_.sync();
        const uint64_t cap_after = m.fr_alloc_.capacity();
        const uint64_t blocks_after = m.fr_alloc_.region_blocks();
        printf("     fr grow: entries=%lu cap %lu→%lu blocks %lu→%lu\n",
               (unsigned long)entries, (unsigned long)cap_before,
               (unsigned long)cap_after, (unsigned long)blocks_before,
               (unsigned long)blocks_after);
        ok = ok && src == RC_OK && entries > cap_before && cap_after == entries &&
             blocks_after == (64 + entries * 16 + 4095) / 4096 && blocks_after > 1;

        /* 重挂载：fr 装载一致、capacity ≥ count、空闲集合可查 */
        w75_view v{};
        const bool vok = w75_view_read(dev, &v);
        ok = ok && vok && v.fr_entry == entries && v.fr_cap == entries &&
             v.fr_blocks == blocks_after;
        rfs::mount m2;
        int r2 = -1;
        if (m2.boot(dev, &r2, rfs_host_env()) && r2 == RC_OK) {
            ok = ok && m2.fr_alloc_.contains(1) && !m2.fr_alloc_.contains(2) &&
                 m2.fr_alloc_.entry_count() == entries;
            m2.shutdown();
        } else {
            ok = false;
        }
        w75_check(ok, "4. fr 条目超容量 → 换区（capacity=cnt、多块）→ 重挂载一致");
        m.shutdown();
    }

    /* ── 5a. 卷满 grow 失败 → NO_BLOCK、映射/pieces/fr 零改动 ── */
    {
        rfs::mount m;
        int r = -1;
        ok = ok && m.boot(dev, &r, rfs_host_env()) && r == RC_OK;
        uint64_t ino = 0;
        int rc = RC_OK;
        while ((rc = m.fr_alloc_.alloc(1, &ino)) == RC_OK) { /* 抽干 fr */ }
        ok = ok && rc == RC_ERR_NO_INODE;

        const uint64_t pieces0 = m.g.inode_pieces;
        const uint32_t ext0    = m.inode_plane_.extent_count();
        const uint64_t free0   = m.fr_alloc_.free_inodes();
        const uint64_t entries0 = m.fr_alloc_.entry_count();

        ok = ok && w75_fill_all(m);                      /* 真·卷满（含低区空洞） */
        const int grc = m.alloc_inode(&ino);
        printf("     full-grow: rc=%d pieces=%lu (was %lu) ext=%u (was %u) fr_entries=%lu\n",
               grc, (unsigned long)m.g.inode_pieces, (unsigned long)pieces0,
               m.inode_plane_.extent_count(), ext0,
               (unsigned long)m.fr_alloc_.entry_count());
        ok = ok && grc == RC_ERR_NO_BLOCK &&
             m.g.inode_pieces == pieces0 &&
             m.inode_plane_.extent_count() == ext0 &&
             m.fr_alloc_.free_inodes() == free0 &&
             m.fr_alloc_.entry_count() == entries0;
        w75_check(ok, "5a. 卷满 grow → RC_ERR_NO_BLOCK，映射/pieces/fr 零改动");
        m.shutdown();
    }

    /* ── 6. 负例：tree 态不变量破坏 → 挂载 RC_ERR_STATE（不猜、不静默修盘）── */
    {
        w75_view v{};
        ok = ok && w75_view_read(dev, &v) && !v.direct;      /* 5a 结束时是 tree 态 */
        const uint64_t root = v.ctl_ptr;
        const uint64_t lba  = 1 + root;                      /* FS_block → 设备 LBA */

        uint8_t node[4096];
        ok = ok && dev->read(lba, 1, (uint64_t)(uintptr_t)node).ok();
        uint8_t saved_magic[8];
        __builtin_memcpy(saved_magic, node, 8);

        /* (a) 根节点魔数破坏 */
        __builtin_memset(node, 0, 8);
        ok = ok && dev->write(lba, 1, (uint64_t)(uintptr_t)node).ok();
        int r = -1;
        rfs::mount m;
        const bool bad_magic = !m.boot(dev, &r, rfs_host_env()) && r == RC_ERR_STATE;
        m.shutdown();
        ok = ok && bad_magic;

        /* 还原魔数 */
        __builtin_memcpy(node, saved_magic, 8);
        ok = ok && dev->write(lba, 1, (uint64_t)(uintptr_t)node).ok();
        {
            rfs::mount m2;
            int r2 = -1;
            ok = ok && m2.boot(dev, &r2, rfs_host_env()) && r2 == RC_OK;
            m2.shutdown();
        }

        /* (b) SB.pieces +1 → Σlength != pieces×2 */
        RavenSuperblock sb{};
        ok = ok && dev->read(0, 1, (uint64_t)(uintptr_t)&sb).ok();
        RFS_IDP_PIECE_SET_COUNT(sb.inode_data_plane_pieces_count,
                                RFS_IDP_PIECE_COUNT(sb.inode_data_plane_pieces_count) + 1);
        sb.crc32 = 0;
        sb.crc32 = rfs::crc32_compute(&sb, sizeof(sb));
        ok = ok && dev->write(0, 1, (uint64_t)(uintptr_t)&sb).ok();
        int r3 = -1;
        rfs::mount m3;
        const bool bad_sum = !m3.boot(dev, &r3, rfs_host_env()) && r3 == RC_ERR_STATE;
        m3.shutdown();
        ok = ok && bad_sum;
        printf("     负例: bad magic→%d, pieces+1→%d (RC_ERR_STATE=%d)\n",
               (int)bad_magic, (int)bad_sum, RC_ERR_STATE);
        w75_check(ok, "6. 树魔数 / Σ==pieces×2 不变量破坏 → 挂载 RC_ERR_STATE");
    }
}


/* ════════════════════════════════════════════════════════════════
 * W7.6：god 长名卷（名字数据面只读）
 *
 * 前置卷：fresh 64MiB 由 god 的 `mkfs.ravenfs` + `build/tests/ravenfs_juv_insert`
 * 写入 300 条 41..552B 长名（名字数据面 = god 自己分配的映射树/fr）。
 * 本套件只读长名、只写 ≤40B 内联名，验证：
 *   0  挂载 + 名字数据面非空（direct/tree 两态都接受）
 *   1  300 条长名逐条 lookup 命中（外置尾部比较真的读了名字数据面）
 *   2  不存在长名 → NOT_FOUND（不误判命中）；41B..552B 都能查
 *   3  写路径限制：>40B create → NAME_LEN（trimmed 不分配名字面）
 *   4  在长名卷上插入短名 → 与长名混排后树自校验（stats 走完整名字序）
 *   5  重挂载：长名 + 短名都还在，entity 面能按长名打开已存在条目
 *   6  长名尾部读失败必须显式暴露：破坏 name_data_ctl → 挂载 RC_ERR_STATE
 * ════════════════════════════════════════════════════════════════ */
int g_w76_fail = 0;

void w76_check(bool ok, const char* what)
{
    printf("[W7.6] %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) ++g_w76_fail;
}

/* god tests/dir_tree_check.hpp::dir_make_long_name 逐位同款生成器：
 * 长度 41 + (idx*7)%512，字符 seed[(idx + j*3) % 62]（与 god 插入的名字一致） */
void w76_long_name(char* out, int idx)
{
    static const char seed[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    const int len = 41 + (idx * 7) % 512;
    for (int j = 0; j < len; ++j) out[j] = seed[(idx + j * 3) % 62];
    out[len] = '\0';
}

/* 长名卷是否已就位：名字面非空 + 至少一条长名能查到 */
bool w76_probe_long(fake_device* dev)
{
    rfs::mount m;
    int r = -1;
    if (!m.boot(dev, &r, rfs_host_env()) || r != RC_OK) { m.shutdown(); return false; }
    char nm[RAVENFS_MAX_NAME_LEN + 1];
    w76_long_name(nm, 0);
    uint64_t ino = 0;
    const bool ok = !m.name_plane_.empty() && rfs::dentry_lookup(m, nm, &ino) == RC_OK;
    m.shutdown();
    return ok;
}

void w76_suite(fake_device* dev, const char* img_path)
{
    printf("== W7.6 套件（god 长名卷：名字数据面只读）==\n");

    rfs::mount m;
    int res = -1;
    const bool mb = m.boot(dev, &res, rfs_host_env());
    w76_check(mb && res == RC_OK, "0. 挂载 god 长名卷（名字面初始化跟在 root inode 后）");
    if (!mb || res != RC_OK) { m.shutdown(); return; }

    printf("     name plane: empty=%d mode=%s pieces=%lu extents=%u bytes=%lu\n",
           (int)m.name_plane_.empty(),
           m.name_plane_.disk_direct() ? "direct" : "tree",
           (unsigned long)m.name_plane_.pieces(),
           (unsigned)m.name_plane_.extent_count(),
           (unsigned long)m.name_plane_.bytes());
    const bool plane_ok = !m.name_plane_.empty() || w76_probe_long(dev);
    w76_check(plane_ok, "0b. 名字数据面非空（卷上确有 >40B 长名）");

    /* ── 1. 逐条长名 lookup ── */
    {
        int hit = 0;
        uint64_t first_ino = 0;
        char nm[RAVENFS_MAX_NAME_LEN + 1];
        for (int i = 0; i < 300; ++i) {
            w76_long_name(nm, i);
            uint64_t ino = 0;
            if (rfs::dentry_lookup(m, nm, &ino) == RC_OK && ino < m.inode_count()) {
                ++hit;
                if (i == 0) first_ino = ino;
            }
        }
        printf("     long-name lookup: %d/300 hit, name#0 ino=%lu\n",
               hit, (unsigned long)first_ino);
        w76_check(hit == 300, "1. 300 条 god 长名全部命中（外置尾部参与比较）");
    }

    /* ── 2. 负例：不存在的长名 → NOT_FOUND ── */
    {
        char nm[RAVENFS_MAX_NAME_LEN + 1];
        w76_long_name(nm, 5000);
        uint64_t ino = 0;
        const int r = rfs::dentry_lookup(m, nm, &ino);
        const bool ok = (r == RC_ERR_NOT_FOUND);
        printf("     负例: 不存在长名 → rc=%d (NOT_FOUND=%d)\n", r, RC_ERR_NOT_FOUND);
        w76_check(ok, "2. 不存在长名 → NOT_FOUND（保守比较不误判命中）");
    }

    /* ── 3. 写路径限制：>40B create → NAME_LEN ── */
    {
        char nm[RAVENFS_MAX_NAME_LEN + 1];
        w76_long_name(nm, 7);
        uint64_t ino = 0;
        const int r = rfs::dentry_create(m, nm, &ino);
        printf("     create(长名) → rc=%d (NAME_LEN=%d)\n", r, RC_ERR_NAME_LEN);
        w76_check(r == RC_ERR_NAME_LEN, "3. >40B create → NAME_LEN（不写坏名字面）");
    }

    /* ── 4. 长名卷上插入短名：树仍自洽（stats 走完整名字序）── */
    {
        const char* nm = "/w76_short.txt";
        uint64_t ino = 0;
        int r = rfs::dentry_lookup(m, nm, &ino);
        const bool existed = (r == RC_OK);
        if (r == RC_ERR_NOT_FOUND) r = rfs::dentry_create(m, nm, &ino);
        uint64_t back = 0;
        const bool lok = (r == RC_OK) && rfs::dentry_lookup(m, nm, &back) == RC_OK && back == ino;
        printf("     short insert: existed=%d rc=%d ino=%lu\n", (int)existed, r,
               (unsigned long)ino);
        w76_check(lok, "4. 长名卷上创建/查找短名（混排后复合序仍正确）");

        rfs::dentry_stats st{};
        const int src = rfs::dentry_tree_stats(m, &st);
        printf("     stats: rc=%d depth=%u inner=%u leaves=%u entries=%lu\n", src,
               (unsigned)st.depth, (unsigned)st.inner_nodes, (unsigned)st.leaves,
               (unsigned long)st.entries);
        w76_check(src == RC_OK && st.entries >= 301, "4b. 全树自校验（含长名复合序）");
    }

    /* ── 5. 重挂载：长名 + 短名都在；entity 面按长名打开已存在条目 ── */
    {
        m.shutdown();
        rfs::mount m2;
        int r2 = -1;
        const bool rb = m2.boot(dev, &r2, rfs_host_env()) && r2 == RC_OK;
        char nm[RAVENFS_MAX_NAME_LEN + 1];
        w76_long_name(nm, 42);
        uint64_t ino = 0;
        const bool lk = rb && rfs::dentry_lookup(m2, nm, &ino) == RC_OK;
        uint64_t s_ino = 0;
        const bool sk = rb && rfs::dentry_lookup(m2, "/w76_short.txt", &s_ino) == RC_OK;
        w76_check(rb && lk && sk, "5. 重挂载：长名与短名都命中");
        m2.shutdown();
    }

    /* ── 6. 名字面坏掉必须显式拒绝（在副本上做，绝不毁 god 长名卷）── */
    {
        char bad_path[] = "/tmp/opencode/w76_bad.img";
        char cmd[1024];
        const int n = snprintf(cmd, sizeof(cmd), "cp --reflink=auto '%s' '%s'", img_path,
                               bad_path);
        bool ok = (n > 0) && (system(cmd) == 0);
        if (ok) {
            fake_device bad(bad_path);
            ok = bad.valid();
            if (ok) {
                rfs::mount mb;
                int rb = -1;
                ok = mb.boot(&bad, &rb, rfs_host_env()) && rb == RC_OK;
                if (ok) {
                    raven_Inode_t raw{};
                    ok = rfs::inode_read(mb, RFS_ROOT_INODE_IDX, &raw);
                    if (ok) {
                        auto* d = reinterpret_cast<raven_dir_Inode_t*>(&raw);
                        const uint64_t pieces = RFS_ND_PIECE_COUNT(d->name_data_piece_count);
                        RFS_ND_PIECE_SET_COUNT(d->name_data_piece_count, pieces + 1);
                        ok = rfs::inode_write(mb, RFS_ROOT_INODE_IDX, raw);
                    }
                }
                mb.shutdown();

                rfs::mount mb2;
                int rb2 = -1;
                const bool b2 = ok && mb2.boot(&bad, &rb2, rfs_host_env());
                mb2.shutdown();
                printf("     负例(副本): pieces+1 → boot=%d res=%d (STATE=%d)\n",
                       (int)b2, rb2, RC_ERR_STATE);
                ok = ok && !b2 && rb2 == RC_ERR_STATE;
            }
        }
        (void)::unlink(bad_path);
        w76_check(ok, "6. 名字面 Σlength 不变量破坏 → 挂载 RC_ERR_STATE（副本）");
    }
}

} // namespace

namespace {

/* ════════════════════════════════════════════════════════════════
 * 卷生命周期（W0）：挂载收据 / 干净卸载收据 / 异常关机计数
 *
 * 直接读写设备字节 0 的 Primary SB（不经 mount），对账 rfs_mount.cpp 的
 * write_lifecycle 三条规则：
 *   · 挂载  → system_mount_counter++、latest_mount_time = now；
 *   · 卸载  → latest_umount_time = now、latest_syn_time 对齐同刻、累计挂载时长；
 *   · 上次会话缺收据（max(mount, syn) > umount）→ 下次挂载 abnormal++。
 * ════════════════════════════════════════════════════════════════ */
int g_w0_fail = 0;

void w0_check(bool ok, const char* what)
{
    printf("[W0] %-64s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) ++g_w0_fail;
}

inline uint64_t w0_max(uint64_t a, uint64_t b) { return (a > b) ? a : b; }

bool w0_read_sb(fake_device& dev, RavenSuperblock* out)
{
    __builtin_memset(out, 0, sizeof(*out));
    return dev.read(0, 1, (uint64_t)(uintptr_t)out).ok();
}

bool w0_write_sb(fake_device& dev, const RavenSuperblock* in)
{
    RavenSuperblock tmp = *in;
    tmp.crc32 = 0;
    tmp.crc32 = rfs::crc32_compute(&tmp, sizeof(tmp));
    return dev.write(0, 1, (uint64_t)(uintptr_t)&tmp).ok();
}

void w0_lifecycle(fake_device& dev)
{
    printf("== W0 卷生命周期套件 ==\n");

    RavenSuperblock sb0{};
    if (!w0_read_sb(dev, &sb0)) {
        w0_check(false, "读初始 Primary SB");
        return;
    }
    const uint64_t base_counter = sb0.system_mount_counter;
    const uint64_t base_accum   = sb0.system_mount_time_accumulate;
    const uint64_t base_abnorm  = sb0.abnormal_shutdown_counts;

    /* A. 干净挂载：计数器 +1、latest_mount = now、累计时长未动 */
    {
        rfs::mount m;
        int rc = -1;
        const bool ok = m.boot(&dev, &rc, rfs_host_env());
        w0_check(ok && rc == RC_OK, "A. 干净卷挂载成功");

        RavenSuperblock s{};
        w0_check(w0_read_sb(dev, &s), "A. 挂载后读回 Primary SB");
        w0_check(s.system_mount_counter == base_counter + 1,
                 "A. system_mount_counter += 1");
        w0_check(s.latest_mount_time != 0, "A. latest_mount_time 已写");
        w0_check(s.system_mount_time_accumulate == base_accum,
                 "A. 挂载阶段不累计挂载时长");
        w0_check(s.abnormal_shutdown_counts == base_abnorm,
                 "A. 干净卷不误记异常关机");
        w0_check(s.born_time == sb0.born_time, "A. born 恒为 mkfs 值");

        /* B. 干净卸载：latest_umount 落盘、latest_syn 对齐、累计时长不倒退 */
        m.shutdown();
        RavenSuperblock u{};
        w0_check(w0_read_sb(dev, &u), "B. 卸载后读回 Primary SB");
        w0_check(u.latest_umount_time != 0 &&
                     u.latest_umount_time >= u.latest_mount_time,
                 "B. latest_umount_time ≥ latest_mount_time");
        w0_check(u.latest_syn_time == u.latest_umount_time,
                 "B. latest_syn_time 对齐 last_umount（设计方口径）");
        w0_check(u.system_mount_time_accumulate >= base_accum,
                 "B. system_mount_time_accumulate 单调");
        w0_check(w0_max(u.latest_mount_time, u.latest_syn_time) <=
                     u.latest_umount_time,
                 "B. 干净会话无 latest > umount（sbinfo 不报 WARN）");
    }

    /* C. 模拟掉电：上次会话只有挂载戳、没有卸载戳 → 下次挂载 abnormal++ */
    {
        RavenSuperblock c{};
        w0_check(w0_read_sb(dev, &c), "C. 读回 SB 以伪造掉电会话");
        c.latest_mount_time = c.latest_umount_time + 100;   /* 缺收据的会话 */
        c.latest_syn_time   = c.latest_umount_time;
        w0_check(w0_write_sb(dev, &c), "C. 伪造掉电会话写回");

        rfs::mount m;
        int rc = -1;
        w0_check(m.boot(&dev, &rc, rfs_host_env()) && rc == RC_OK, "C. 掉电后重新挂载成功");

        RavenSuperblock s{};
        w0_check(w0_read_sb(dev, &s), "C. 挂载后读回 SB");
        w0_check(s.abnormal_shutdown_counts == c.abnormal_shutdown_counts + 1,
                 "C. abnormal_shutdown_counts += 1");
        m.shutdown();
    }
}

} // namespace

/* ════════════════════════════════════════════════════════════════
 * memdump 子模式：在「脏且碎片化」的卷上模拟一次全量内存转储
 *
 * 用法：selftest <image> memdump [MiB]
 *
 * 形态对齐真实 panic/fullmemdump 路径：
 *   · 根目录创建一个巨大的连续顺序写文件（默认 8192 MiB）；
 *   · 内容按 4 KiB 块、以「全局块号」为种子的 xorshift64 生成，不可压缩、
 *     与块号一一对应，便于任意偏移抽查；
 *   · 写完全程流式算 XXH64(seed=0)，close + sync 后换一次挂载；
 *   · 重新打开：整份顺序回读算 XXH64 对拍，再随机抽 pread 若干 4K 对拍。
 *
 * 卷必须先被别人弄脏：推荐 rfs_admin cpin 一棵小文件很多的目录树，然后随机
 * rm 掉一批文件（见 Docs / 测试记录），确认 space_info 的 largest_run 远小于
 * 转储体积后再跑本模式。本模式不负责造碎片，只测「碎片上写大文件」。
 * ════════════════════════════════════════════════════════════════ */
namespace {

inline uint64_t memdump_xs64(uint64_t* s)
{
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *s = x;
    return x;
}

/* 4096B 块内容只由“全局块号”决定，因此任意偏移都能独立重算对拍。 */
void memdump_fill_block(uint8_t* p, uint64_t global_block)
{
    uint64_t s = global_block * 0x9E3779B97F4A7C15ull + 0xD1B54A32D192ED03ull;
    for (uint64_t i = 0; i < 4096; i += 8) {
        const uint64_t v = memdump_xs64(&s);
        __builtin_memcpy(p + i, &v, 8);
    }
}

double memdump_now()
{
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

constexpr const char* memdump_path = "/sparrowOS_full_mem_sim.vmcore";

int memdump_suite(fake_device* dev, uint64_t mib)
{
    const uint64_t total = mib * 1024ull * 1024ull;
    const uint64_t chunk = 4ull * 1024 * 1024;   /* 4 MiB，4K 对齐 */
    if (total == 0 || total % 4096 != 0) {
        fprintf(stderr, "[memdump] 体积必须是 4K 的整数倍\n");
        return 2;
    }

    printf("== memdump 套件：模拟全量内存转储 %llu MiB → %s ==\n",
           (unsigned long long)mib, memdump_path);

    /* 0) 写前空间账：碎片化程度由 largest_run 直接给出（截断器同口径）。 */
    bool ok = true;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        ravenfs_entity_t::space_info_t si {};
        const int src = (res == RC_OK) ? fs.space_info(&si) : -1;
        {
            rfs::mount gm;
            int gr = -1;
            if (gm.boot(dev, &gr, rfs_host_env()) && gr == RC_OK) {
                printf("[memdump] geom total=%llu bm=[%llu,%llu) data_start=%llu data_end=%llu\n",
                       (unsigned long long)gm.g.total_blocks,
                       (unsigned long long)gm.g.bitmap_start,
                       (unsigned long long)(gm.g.bitmap_start + gm.g.bitmap_blocks),
                       (unsigned long long)gm.data_start_,
                       (unsigned long long)gm.data_end_);
                gm.shutdown();
            }
        }
        printf("[memdump] 写前 data=[%llu,%llu) free=%llu blocks (%.1f MiB) largest_run=%llu blocks (%.1f MiB)\n",
               (unsigned long long)si.data_start,
               (unsigned long long)si.data_end,
               (unsigned long long)si.free_blocks,
               (double)si.free_blocks * 4096.0 / (1024 * 1024),
               (unsigned long long)si.largest_run,
               (double)si.largest_run * 4096.0 / (1024 * 1024));
        if (res != RC_OK || src != 0) {
            printf("[memdump] 空间账读取失败 res=%d rc=%d\n", res, src);
            return 1;
        }
        ok = ok && si.free_blocks * 4096ull >= total;
        if (!ok)
            printf("[memdump] 空闲不足：需要 %llu MiB\n",
                   (unsigned long long)(total / (1024 * 1024)));
    }

    /* 1) 顺序写 + 流式 hash */
    uint64_t write_hash = 0;
    uint64_t ino = 0;
    double tw0 = memdump_now(), tw1 = 0;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        ok = ok && res == RC_OK;
        if (!ok) { printf("[memdump] 挂载失败 res=%d\n", res); return 1; }

        living_file_t f = fs.open(memdump_path);
        ok = ok && f.valid();
        if (ok) {
            ino = f.d_ino;
            ok = ok && fs.truncate(f, 0) == 0;
            std::vector<uint8_t> buf((size_t)chunk);
            rfs::xxh64_state st;
            rfs::xxh64_reset(&st);

            uint64_t off = 0;
            while (ok && off < total) {
                const uint64_t n = (total - off < chunk) ? (total - off) : chunk;
                const uint64_t blk0 = off / 4096;
                for (uint64_t b = 0; b < n / 4096; ++b)
                    memdump_fill_block(buf.data() + b * 4096, blk0 + b);
                const int64_t w = fs.pwrite(f, buf.data(), n, off);
                if (w != (int64_t)n) {
                    printf("[memdump] pwrite 失败 off=%llu want=%llu got=%lld\n",
                           (unsigned long long)off, (unsigned long long)n,
                           (long long)w);
                    ok = false;
                    break;
                }
                rfs::xxh64_update(&st, buf.data(), n);
                off += n;
            }
            write_hash = rfs::xxh64_digest(&st);
            ok = ok && fs.close(f) == 0;
            ok = ok && fs.sync() == 0;
            tw1 = memdump_now();
            printf("[memdump] 写完成 size=%llu xxh64=%016llx %.1f MiB/s (%.1f s)\n",
                   (unsigned long long)off, (unsigned long long)write_hash,
                   off / (1024.0 * 1024.0) / (tw1 - tw0), tw1 - tw0);
        }
    }

    /* 2) 形态核验：大文件应落到 extent 态；统计区段数与树高。 */
    {
        raven_Inode_t in {};
        if (w4_peek_inode(dev, ino, &in)) {
            printf("[memdump] inode size=%llu direct=%u data_root=%llu\n",
                   (unsigned long long)in.size,
                   (unsigned)RFS_INO1_GET_DIRECT(in.word1),
                   (unsigned long long)in.data_root);
            ok = ok && in.size == total;
            if (RFS_INO1_GET_DIRECT(in.word1) == 0) {
                w6_dump d;
                if (w6_dump_file(dev, ino, &d)) {
                    printf("[memdump] extents=%zu depth=%d leaves=%d inner=%d "
                           "invariant=%s\n",
                           d.ext.size(), d.depth, d.leaves, d.inner,
                           d.invariant ? "yes" : "NO");
                    ok = ok && d.invariant;
                } else {
                    printf("[memdump] extent 树遍历失败\n");
                    ok = false;
                }
            } else {
                printf("[memdump] 警告：转储仍是 direct 态（largest_run 覆盖全文件）\n");
            }
        } else {
            printf("[memdump] inode 读取失败\n");
            ok = false;
        }
    }

    /* 3) 换一次挂载，整份回读 + 流式 hash 对拍 */
    uint64_t read_hash = 0;
    double tr0 = memdump_now(), tr1 = 0;
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        ok = ok && res == RC_OK;
        living_file_t f = fs.open(memdump_path);
        ok = ok && f.valid();
        if (ok) {
            std::vector<uint8_t> buf((size_t)chunk);
            std::vector<uint8_t> pat((size_t)chunk);
            rfs::xxh64_state st;
            rfs::xxh64_reset(&st);
            uint64_t off = 0;
            while (ok && off < total) {
                const uint64_t n = (total - off < chunk) ? (total - off) : chunk;
                const int64_t r = fs.pread(f, buf.data(), n, off);
                if (r != (int64_t)n) {
                    printf("[memdump] pread 失败 off=%llu want=%llu got=%lld\n",
                           (unsigned long long)off, (unsigned long long)n,
                           (long long)r);
                    ok = false;
                    break;
                }
                const uint64_t blk0 = off / 4096;
                for (uint64_t b = 0; b < n / 4096; ++b)
                    memdump_fill_block(pat.data() + b * 4096, blk0 + b);
                if (__builtin_memcmp(buf.data(), pat.data(), n) != 0) {
                    printf("[memdump] 内容不符 off=%llu\n",
                           (unsigned long long)off);
                    ok = false;
                    break;
                }
                rfs::xxh64_update(&st, buf.data(), n);
                off += n;
            }
            read_hash = rfs::xxh64_digest(&st);
            tr1 = memdump_now();
            printf("[memdump] 回读完成 xxh64=%016llx %.1f MiB/s (%.1f s)\n",
                   (unsigned long long)read_hash,
                   total / (1024.0 * 1024.0) / (tr1 - tr0), tr1 - tr0);
            ok = ok && read_hash == write_hash;

            /* 随机偏移抽查（独立于顺序读的寻址路径；必须在 close 之前） */
            uint64_t seed = 0x5EED5EEDull;
            int spot_bad = 0;
            for (int i = 0; i < 64; ++i) {
                const uint64_t blk = memdump_xs64(&seed) % (total / 4096);
                uint8_t got[4096], want[4096];
                memdump_fill_block(want, blk);
                if (fs.pread(f, got, 4096, blk * 4096) != 4096 ||
                    __builtin_memcmp(got, want, 4096) != 0)
                    ++spot_bad;
            }
            printf("[memdump] 随机 4K 抽查 64 处：%s\n",
                   spot_bad ? "有错" : "全对");
            ok = ok && spot_bad == 0;
            ok = ok && fs.close(f) == 0;
        }
    }

    /* 4) 写后空间账（不变量：free 减少 ≈ 文件块数 + 元数据块） */
    {
        int res = -1;
        ravenfs_entity_t fs(dev, &res, rfs_host_env());
        ravenfs_entity_t::space_info_t si {};
        if (res == RC_OK && fs.space_info(&si) == 0)
            printf("[memdump] 写后 free=%llu blocks largest_run=%llu blocks\n",
                   (unsigned long long)si.free_blocks,
                   (unsigned long long)si.largest_run);
    }

    printf("== 结果: memdump=%s size=%llu xxh64=%016llx ==\n",
           ok ? "PASS" : "FAIL", (unsigned long long)total,
           (unsigned long long)write_hash);
    return ok ? 0 : 1;
}

} // namespace

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);   /* 崩溃/注入场景下日志不丢 */
    if (argc < 2) {
        fprintf(stderr, "用法: %s <ravenfs 镜像>\n", argv[0]);
        return 2;
    }

    fake_device dev(argv[1]);
    if (!dev.valid()) {
        fprintf(stderr, "打开镜像失败: %s\n", argv[1]);
        return 2;
    }

    printf("== 镜像 %s: lbs=%u blocks=%lu (%lu MiB) ==\n", argv[1],
           (unsigned)dev.logical_block_size(),
           (unsigned long)dev.block_count(),
           (unsigned long)(dev.block_count() * host_lbs / (1024 * 1024)));

    /* ── W0 子模式：卷生命周期（挂载/卸载收据 + 掉电判据），不碰其他套件 ── */
    if (argc > 2 && __builtin_strcmp(argv[2], "life") == 0) {
        w0_lifecycle(dev);
        printf("== 结果: w0=%s ==\n", (g_w0_fail == 0) ? "PASS" : "FAIL");
        return (g_w0_fail == 0) ? 0 : 1;
    }

    /* ── space 子模式：只读打印几何 + 可分配区空间账（碎片化确认）── */
    if (argc > 2 && __builtin_strcmp(argv[2], "space") == 0) {
        int res = -1;
        ravenfs_entity_t fs(&dev, &res, rfs_host_env());
        ravenfs_entity_t::space_info_t si {};
        if (res != RC_OK || fs.space_info(&si) != 0) {
            printf("space: 失败 res=%d\n", res);
            return 1;
        }
        printf("space: total_blocks=%llu data=[%llu,%llu) free=%llu blocks "
               "(%.1f MiB) largest_run=%llu blocks (%.1f MiB)\n",
               (unsigned long long)dev.block_count() - 1,
               (unsigned long long)si.data_start,
               (unsigned long long)si.data_end,
               (unsigned long long)si.free_blocks,
               (double)si.free_blocks * 4096.0 / (1024 * 1024),
               (unsigned long long)si.largest_run,
               (double)si.largest_run * 4096.0 / (1024 * 1024));
        return 0;
    }

    /* ── memdump 子模式：脏且碎片化的卷上模拟全量内存转储 ── */
    if (argc > 2 && __builtin_strcmp(argv[2], "memdump") == 0) {
        uint64_t mib = 8192;
        if (argc > 3) mib = (uint64_t)strtoull(argv[3], nullptr, 10);
        return memdump_suite(&dev, mib);
    }

    /* ① 公共 API 路径：构造 = 挂载 */
    int res = -1;
    ravenfs_entity_t fs(&dev, &res, rfs_host_env());
    printf("res=%d%s\n", res, (res == RC_OK) ? " (RC_OK)" : " (失败)");

    /* ② 直接 mount 一份，把几何打出来（entity 不暴露内部态） */
    rfs::mount m;
    int mres = -1;
    if (!m.boot(&dev, &mres, rfs_host_env())) {
        printf("mount 失败: res=%d\n", mres);
        return 1;
    }
    printf("geom.total_blocks=%lu\n", (unsigned long)m.g.total_blocks);
    printf("geom.bitmap_start=%lu\n", (unsigned long)m.g.bitmap_start);
    printf("geom.bitmap_blocks=%lu\n", (unsigned long)m.g.bitmap_blocks);
    printf("geom.inode_plane_base=%lu\n", (unsigned long)m.g.inode_plane_base);
    printf("geom.inode_pieces=%lu\n", (unsigned long)m.g.inode_pieces);
    printf("geom.root_dentry=%lu\n", (unsigned long)m.g.root_dentry_blk);
    printf("geom.inode_count=%lu\n", (unsigned long)m.inode_count());
    printf("blk_alloc: bitmap_block_bits=%lu data_start=%lu data_end=%lu meta_floor=%lu\n",
           (unsigned long)rfs::bitmap_block_bits,
           (unsigned long)m.data_start_,
           (unsigned long)m.data_end_,
           (unsigned long)m.meta_floor_);
    printf("fr_alloc: region_base=%lu region_blocks=%lu entry_count=%lu\n",
           (unsigned long)m.fr_alloc_.region_base(),
           (unsigned long)m.fr_alloc_.region_blocks(),
           (unsigned long)m.fr_alloc_.entry_count());
    printf("sb.world_base_lba=%lu sb.total_blocks=%lu sb.version=%u\n",
           (unsigned long)m.sb.world_base_lba,
           (unsigned long)m.sb.total_blocks,
           (unsigned)m.sb.version);

    /* root inode 细节（顺带验 inode_read 的 direct 定位） */
    raven_Inode_t root{};
    if (!rfs::inode_read(m, RFS_ROOT_INODE_IDX, &root)) {
        printf("root inode 读取失败\n");
        return 1;
    }
    printf("root.type=%u root.link_count=%u root.size=%lu root.data_root=%lu\n",
           (unsigned)RFS_INO1_GET_TYPE(root.word1),
           (unsigned)root.link_count,
           (unsigned long)root.size,
           (unsigned long)root.data_root);

    /* 几何断言一律从 SB 自洽推导：64MiB / 32GiB 都应 PASS（不写死卷尺寸） */
    const uint64_t exp_bitmap_blocks = (m.sb.total_blocks + 32767) / 32768;
    const uint64_t exp_bitmap_start  = m.sb.total_blocks - exp_bitmap_blocks;
    const uint64_t exp_inode_pieces  = RFS_IDP_PIECE_COUNT(m.sb.inode_data_plane_pieces_count);

    const bool geom_ok = (res == RC_OK) &&
                         (m.g.total_blocks == m.sb.total_blocks) &&
                         (m.g.bitmap_blocks == exp_bitmap_blocks) &&
                         (m.g.bitmap_start == exp_bitmap_start) &&
                         (m.g.inode_pieces == exp_inode_pieces) &&
                         (m.g.root_dentry_blk == root.data_root);

    /* ── W3 子模式：fresh 卷上单跑 dentry 套件 ── */
    if (argc > 2 && __builtin_strcmp(argv[2], "w3") == 0) {
        if (geom_ok) w3_suite(m); else ++g_w3_fail;
        m.shutdown();
        printf("== 结果: res=%d geom=%s w3=%s ==\n", res,
               geom_ok ? "PASS" : "FAIL",
               (g_w3_fail == 0) ? "PASS" : "FAIL");
        return (res == RC_OK && geom_ok && g_w3_fail == 0) ? 0 : 1;
    }

    /* ── W3b 子模式：fresh 卷上 400 文件多级树套件 ── */
    if (argc > 2 && __builtin_strcmp(argv[2], "w3b") == 0) {
        if (geom_ok) w3b_suite(&dev); else ++g_w3b_fail;
        m.shutdown();
        printf("== 结果: res=%d geom=%s w3b=%s ==\n", res,
               geom_ok ? "PASS" : "FAIL",
               (g_w3b_fail == 0) ? "PASS" : "FAIL");
        return (res == RC_OK && geom_ok && g_w3b_fail == 0) ? 0 : 1;
    }

    /* ── W3d 子模式：fresh 卷上一级子目录（mkdir / 子目录内 create / 分裂）── */
    if (argc > 2 && __builtin_strcmp(argv[2], "w3d") == 0) {
        if (geom_ok) w3d_suite(m); else ++g_w3d_fail;
        m.shutdown();
        printf("== 结果: res=%d geom=%s w3d=%s ==\n", res,
               geom_ok ? "PASS" : "FAIL",
               (g_w3d_fail == 0) ? "PASS" : "FAIL");
        return (res == RC_OK && geom_ok && g_w3d_fail == 0) ? 0 : 1;
    }

    /* ── W3c 子模式：fresh 卷上分裂/根生长确定性覆盖（自造满叶/满内节点）── */
    if (argc > 2 && __builtin_strcmp(argv[2], "w3c") == 0) {
        if (geom_ok) w3c_suite(&dev); else ++g_w3c_fail;
        m.shutdown();
        printf("== 结果: res=%d geom=%s w3c=%s ==\n", res,
               geom_ok ? "PASS" : "FAIL",
               (g_w3c_fail == 0) ? "PASS" : "FAIL");
        return (res == RC_OK && geom_ok && g_w3c_fail == 0) ? 0 : 1;
    }

    /* ── W4 子模式：fresh 卷上单跑 entity 句柄面套件 ── */
    if (argc > 2 && __builtin_strcmp(argv[2], "w4") == 0) {
        if (geom_ok) w4_suite(&dev); else ++g_w4_fail;
        m.shutdown();
        printf("== 结果: res=%d geom=%s w4=%s ==\n", res,
               geom_ok ? "PASS" : "FAIL",
               (g_w4_fail == 0) ? "PASS" : "FAIL");
        return (res == RC_OK && geom_ok && g_w4_fail == 0) ? 0 : 1;
    }

    /* ── W5 子模式：fresh 卷上单跑 inline/direct 数据面套件 ── */
    if (argc > 2 && __builtin_strcmp(argv[2], "w5") == 0) {
        if (geom_ok) w5_suite(&dev); else ++g_w5_fail;
        m.shutdown();
        printf("== 结果: res=%d geom=%s w5=%s ==\n", res,
               geom_ok ? "PASS" : "FAIL",
               (g_w5_fail == 0) ? "PASS" : "FAIL");
        return (res == RC_OK && geom_ok && g_w5_fail == 0) ? 0 : 1;
    }

    /* ── W6 子模式：extent B+tree / punch / truncate（fresh 64MiB 卷）── */
    if (argc > 2 && __builtin_strcmp(argv[2], "w6") == 0) {
        if (geom_ok) w6_suite(&dev); else ++g_w6_fail;
        m.shutdown();
        printf("== 结果: res=%d geom=%s w6=%s ==\n", res,
               geom_ok ? "PASS" : "FAIL",
               (g_w6_fail == 0) ? "PASS" : "FAIL");
        return (res == RC_OK && geom_ok && g_w6_fail == 0) ? 0 : 1;
    }

    /* ── W7.5 子模式：fresh 64MiB 卷（inode direct/tree + fr grow）── */
    if (argc > 2 && __builtin_strcmp(argv[2], "w75") == 0) {
        if (geom_ok) w75_suite(&dev); else ++g_w75_fail;
        m.shutdown();
        printf("== 结果: res=%d geom=%s w75=%s ==\n", res,
               geom_ok ? "PASS" : "FAIL",
               (g_w75_fail == 0) ? "PASS" : "FAIL");
        return (res == RC_OK && geom_ok && g_w75_fail == 0) ? 0 : 1;
    }

    /* ── W7.6 子模式：god 长名卷（不得重新 mkfs；卷由 god 插入器预置）── */
    if (argc > 2 && __builtin_strcmp(argv[2], "w76") == 0) {
        if (geom_ok) w76_suite(&dev, argv[1]); else ++g_w76_fail;
        m.shutdown();
        printf("== 结果: res=%d geom=%s w76=%s ==\n", res,
               geom_ok ? "PASS" : "FAIL",
               (g_w76_fail == 0) ? "PASS" : "FAIL");
        return (res == RC_OK && geom_ok && g_w76_fail == 0) ? 0 : 1;
    }

    /* ── W2 段：按卷尺寸选套件（64MiB 单窗 / 32GiB 多窗）── */
    if (geom_ok) {
        if (m.g.total_blocks <= 2 * 32768) w2_small(m);
        else                               w2_big(m);
    } else {
        ++g_w2_fail;
    }

    m.shutdown();

    printf("== 结果: res=%d geom=%s w2=%s ==\n", res,
           geom_ok ? "PASS" : "FAIL",
           (g_w2_fail == 0) ? "PASS" : "FAIL");
    return (res == RC_OK && geom_ok && g_w2_fail == 0) ? 0 : 1;
}
