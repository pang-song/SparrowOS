/**
 * rfs_block_bitmap_test.cpp — 常驻位图 + blk_group + meta_sync 的宿主靶场
 *
 * 目标（W4 块分配器换芯，2026-11-18）：
 *   ① mount 后单分片片数 / CPU 槽位与设计一致；
 *   ② 常驻位图 == 盘面位图，space_scan 的 free/largest 与位图模型一致；
 *   ③ 随机 5k 轮 alloc/soft/occupy_tail/free，用位图 oracle 证明**绝不双发**；
 *   ④ meta_sync 后盘面位图与内存位图逐位一致（尾垫恒 1）；
 *   ⑤ 卸载并重挂载，space_scan 完全一致（盘面位图是权威账）。
 *
 * 编译（在 kernel/ 下）：
 *   g++ -std=c++23 -O1 -g -fsanitize=address,undefined \
 *       -I src/include -I ../ravenfs/include \
 *       tests/host/rfs_block_bitmap_test.cpp tests/host/rfs_host_env.cpp \
 *       src/init/ravenfs/rfs_alloc_core.cpp src/init/ravenfs/rfs_alloc.cpp \
 *       src/init/ravenfs/rfs_iplane.cpp src/init/ravenfs/rfs_mount.cpp \
 *       src/init/ravenfs/rfs_io.cpp src/init/ravenfs/rfs_extent.cpp \
 *       src/init/ravenfs/rfs_dentry.cpp src/init/ravenfs/rfs_file.cpp \
 *       src/init/ravenfs/rfs_nameplane.cpp src/init/ravenfs/entity.cpp \
 *       tests/host/rfs_lock_host.cpp src/utils/crc32.cpp \
 *       -o /tmp/opencode/rfs_block_bitmap_test
 *
 * 运行：
 *   /tmp/opencode/rfs_block_bitmap_test /tmp/opencode/c2.img
 *   （镜像必须是 mkfs v2.0 产物；测试会写盘，只在 /tmp 副本上跑。）
 *
 * 通过标志：##BLK_BITMAP_ALL_PASS##
 */
#include <stdint.h>
#include <stdio.h>
#include <cstdio>
#include <stdlib.h>
#include <string.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <utility>
#include <vector>

#include "init/core_hardwares/block_device.h"
#include "init/ravenfs/rfs_internal.h"
#include "rfs_host_env.h"

namespace {

constexpr uint64_t host_lbs = 4096;

/* ── 可写 fake 设备：镜像文件当裸盘；pa 当普通指针（宿主 VA==PA）── */
class fake_device : public blk::device {
public:
    explicit fake_device(const char* path)
    {
        fd_ = ::open(path, O_RDWR);
        if (fd_ < 0) return;
        const off_t end = ::lseek(fd_, 0, SEEK_END);
        if (end < 0) { ::close(fd_); fd_ = -1; return; }
        bytes_ = (uint64_t)end;
    }
    ~fake_device() override { if (fd_ >= 0) ::close(fd_); }
    bool valid() const { return fd_ >= 0; }

    const char* name() const override { return "rfs-block-bitmap-test"; }
    uint32_t logical_block_size() const override { return (uint32_t)host_lbs; }
    uint64_t block_count() const override { return bytes_ / host_lbs; }
    uint32_t dma_alignment() const override { return (uint32_t)host_lbs; }
    uint64_t max_transfer_bytes() const override { return 1ull << 20; }
    bool flush_supported() const override { return true; }
    bool discard_supported() const override { return false; }

    blk::result read(uint64_t lba, uint64_t count, uint64_t pa) override
    {
        if (count == 0) return blk::result{};
        if (lba > block_count() || count > block_count() - lba)
            return blk::result(blk::status::out_of_range);
        const size_t bytes = (size_t)(count * host_lbs);
        const ssize_t got = ::pread(fd_, reinterpret_cast<void*>((uintptr_t)pa), bytes,
                                    (off_t)(lba * host_lbs));
        if (got != (ssize_t)bytes) return blk::result(blk::status::io_error);
        return blk::result{};
    }
    blk::result write(uint64_t lba, uint64_t count, uint64_t pa) override
    {
        if (count == 0) return blk::result{};
        if (lba > block_count() || count > block_count() - lba)
            return blk::result(blk::status::out_of_range);
        const size_t bytes = (size_t)(count * host_lbs);
        const ssize_t put = ::pwrite(fd_, reinterpret_cast<const void*>((uintptr_t)pa),
                                     bytes, (off_t)(lba * host_lbs));
        if (put != (ssize_t)bytes) return blk::result(blk::status::io_error);
        return blk::result{};
    }
    blk::result flush() override
    {
        if (fd_ >= 0 && ::fsync(fd_) != 0) return blk::result(blk::status::io_error);
        return blk::result{};
    }
    blk::result discard(uint64_t, uint64_t) override
    { return blk::result(blk::status::unsupported); }
    blk::result write_zeroes(uint64_t, uint64_t) override
    { return blk::result(blk::status::unsupported); }

private:
    int      fd_ = -1;
    uint64_t bytes_ = 0;
};

[[noreturn]] void die(const char* what, uint64_t a = 0, uint64_t b = 0)
{
    std::printf("##BLK_BITMAP_FAIL## %s (a=%llu b=%llu)\n", what,
                (unsigned long long)a, (unsigned long long)b);
    std::fflush(stdout);
    std::exit(1);
}

void check(bool cond, const char* what, uint64_t a = 0, uint64_t b = 0)
{
    if (!cond) die(what, a, b);
}

uint64_t g_rng = 0x5EED2026ULL;
uint64_t rng_next()
{
    g_rng ^= g_rng >> 12;
    g_rng ^= g_rng << 25;
    g_rng ^= g_rng >> 27;
    return g_rng * 0x2545F4914F6CDD1DULL;
}
uint64_t rng_below(uint64_t b) { return b ? (rng_next() % b) : 0; }

struct model {
    std::vector<uint8_t> bits;   /* 1 = 占用 */

    void init(const uint8_t* src, uint64_t bytes) { bits.assign(src, src + bytes); }
    bool used(uint64_t i) const { return ((bits[i >> 3] >> (i & 7)) & 1u) != 0; }
    void set(uint64_t base, uint64_t len, bool v)
    {
        for (uint64_t i = base; i < base + len; ++i) {
            if (v) bits[i >> 3] |= (uint8_t)(1u << (i & 7));
            else   bits[i >> 3] &= (uint8_t)~(1u << (i & 7));
        }
    }
    bool range_free(uint64_t base, uint64_t len) const
    {
        for (uint64_t i = base; i < base + len; ++i)
            if (used(i)) return false;
        return true;
    }
    void stats(uint64_t nbits, uint64_t* free_blocks, uint64_t* largest) const
    {
        uint64_t f = 0, run = 0, maxrun = 0;
        for (uint64_t i = 0; i < nbits; ++i) {
            if (used(i)) { run = 0; continue; }
            ++f; ++run;
            if (run > maxrun) maxrun = run;
        }
        *free_blocks = f;
        *largest = maxrun;
    }
};

struct rec {
    uint64_t base;
    uint64_t len;
};

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::printf("用法: %s <ravenfs-v2.img>\n", argv[0]);
        return 2;
    }
    const char* img = argv[1];

    fake_device dev(img);
    if (!dev.valid()) { std::printf("打开镜像失败: %s\n", img); return 2; }

    rfs::mount m;
    int res = -1;
    if (!m.boot(&dev, &res, rfs_host_env()) || res != RC_OK) {
        std::printf("挂载失败 res=%d\n", res);
        return 2;
    }

    /* ── ① 单分片几何 ── */
    check(m.blocks_.slice_count() == 1, "slice_count == 1", m.blocks_.slice_count());
    check(m.blocks_.cpu_slots() == 1, "cpu_slots == 1", m.blocks_.cpu_slots());
    check(m.blocks_.slice(0) != nullptr, "slice(0) 存在");

    const uint64_t nbits = m.g.bitmap_blocks * rfs::bitmap_block_bits;
    const uint64_t bm_bytes = m.g.bitmap_blocks * rfs::bitmap_block_bytes;
    check(m.bitmap_ != nullptr && m.bitmap_bytes_ == bm_bytes,
          "常驻位图已装载", m.bitmap_bytes_, bm_bytes);

    /* ── ② 常驻位图 == 盘面位图；space_scan 与模型一致 ── */
    model mb;
    {
        std::vector<uint8_t> disk(bm_bytes);
        check(m.io_.read_blocks(m.g.bitmap_start, m.g.bitmap_blocks, disk.data()),
              "读盘面位图");
        mb.init(disk.data(), bm_bytes);
        check(memcmp(disk.data(), m.bitmap_, bm_bytes) == 0,
              "mount 后常驻位图 == 盘面位图");
    }

    uint64_t m_free = 0, m_largest = 0;
    mb.stats(nbits, &m_free, &m_largest);

    rfs::mount::space_info sp{};
    check(m.space_scan(&sp) == RC_OK, "space_scan");
    /* D4/W5 回归钉（设计方拍板 2026-11-18）：floor 只保块 0 SB 区（=1），
     * 绝不再按地址钉任何区间——inode_plane_end（D4）与 root_dentry+2（根会
     * 搬家，w3/w75 实测：钉上去 best-fit 落到 floor 下 → STATE 瘫痪）都不行。 */
    check(m.meta_floor_ == 1, "meta_floor == 1（只保块 0 SB 区）",
          m.meta_floor_, 1);
    check(sp.data_start == m.meta_floor_ && sp.data_end == m.g.bitmap_start,
          "space_scan 区间 = [meta_floor, bitmap_start)", sp.data_start, sp.data_end);
    check(sp.free_blocks == m_free, "space_scan free_blocks == 位图模型",
          sp.free_blocks, m_free);
    check(sp.largest_run == m_largest, "space_scan largest_run == 位图模型",
          sp.largest_run, m_largest);

    /* 防呆：不可搬迁结构区 [0, meta_floor) 在位图中必须全 used。 */
    for (uint64_t i = 0; i < m.meta_floor_; ++i)
        check(mb.used(i), "meta_floor 以下的位必须 used", i);

    /* ── ③ 随机 5k 轮：绝不双发 / 区间全空 / 释放可复用 ── */
    std::vector<rec> live;
    uint64_t alloc_ok = 0, soft_ok = 0, tail_ok = 0, freed = 0;

    for (uint32_t round = 0; round < 5000; ++round) {
        const uint64_t op = rng_below(100);

        if (op < 35) {
            const uint64_t count = 1 + rng_below(8);
            const uint8_t align = (uint8_t)(rng_below(2));   /* 0 或 1（2 块） */
            uint64_t b = 0;
            const int rc = m.blk_alloc(count, align, &b);
            if (rc == RC_OK) {
                check(b >= m.data_start_ && b + count <= m.data_end_,
                      "blk_alloc 落点越界", b, count);
                check(mb.range_free(b, count), "blk_alloc 双发", b, count);
                if (align == 1) check((b & 1u) == 0, "align_log2=1 未对齐", b);
                mb.set(b, count, true);
                live.push_back(rec{b, count});
                ++alloc_ok;
            } else {
                check(rc == RC_ERR_NO_BLOCK || rc == RC_ERR_STATE,
                      "blk_alloc 非法错误码", (uint64_t)rc);
            }
        } else if (op < 55) {
            const uint64_t want = 1 + rng_below(16);
            uint64_t b = 0, got = 0;
            const int rc = m.blk_alloc_soft(want, &b, &got);
            if (rc == RC_OK) {
                check(got >= 1 && got <= want, "blk_alloc_soft got 越界", b, got);
                check(b >= m.data_start_ && b + got <= m.data_end_,
                      "blk_alloc_soft 落点越界", b, got);
                check(mb.range_free(b, got), "blk_alloc_soft 双发", b, got);
                mb.set(b, got, true);
                live.push_back(rec{b, got});
                ++soft_ok;
            } else {
                check(rc == RC_ERR_NO_BLOCK || rc == RC_ERR_STATE,
                      "blk_alloc_soft 非法错误码", (uint64_t)rc);
            }
        } else if (op < 70 && !live.empty()) {
            /* 锚定认领：贴住某个已持有区间的物理尾。 */
            const rec r = live[rng_below(live.size())];
            const uint64_t after = r.base + r.len - 1;
            const uint64_t want = 1 + rng_below(4);
            uint64_t got = 0;
            const int rc = m.blk_occupy_tail(after, want, &got);
            if (rc == RC_OK) {
                check(got >= 1 && got <= want, "blk_occupy_tail got 越界", got, want);
                const uint64_t b = after + 1;
                check(b >= m.data_start_ && b + got <= m.data_end_,
                      "blk_occupy_tail 落点越界", b, got);
                check(mb.range_free(b, got), "blk_occupy_tail 双发", b, got);
                mb.set(b, got, true);
                live.push_back(rec{b, got});
                ++tail_ok;
            } else {
                check(rc == RC_ERR_NO_BLOCK || rc == RC_ERR_STATE,
                      "blk_occupy_tail 非法错误码", (uint64_t)rc);
            }
        } else if (!live.empty()) {
            const uint64_t idx = rng_below(live.size());
            const rec r = live[idx];
            check(m.blk_free(r.base, r.len) == RC_OK, "blk_free", r.base, r.len);
            mb.set(r.base, r.len, false);
            live[idx] = live.back();
            live.pop_back();
            ++freed;
        }
    }
    std::printf("##BLK_BITMAP_OPS## alloc=%llu soft=%llu tail=%llu free=%llu live=%llu\n",
                (unsigned long long)alloc_ok, (unsigned long long)soft_ok,
                (unsigned long long)tail_ok, (unsigned long long)freed,
                (unsigned long long)live.size());

    /* 释放后可复用：取一个已释放区间再分配，至少能拿到 1 块。 */
    {
        uint64_t a = 0;
        check(m.blk_alloc(4, 0, &a) == RC_OK, "复用测试分配");
        check(m.blk_free(a, 4) == RC_OK, "复用测试释放");
        uint64_t b = 0;
        check(m.blk_alloc(4, 0, &b) == RC_OK, "释放后可再分配");
        check(m.blk_free(b, 4) == RC_OK, "复用测试二次释放");
    }

    /* 幂等释放：同一区间重复 free → RC_OK，且 overlap 计数递增。 */
    {
        uint64_t b = 0;
        check(m.blk_alloc(3, 0, &b) == RC_OK, "幂等释放分配");
        const uint64_t before = m.blk_free_overlap_;
        check(m.blk_free(b, 3) == RC_OK, "幂等释放第一次");
        check(m.blk_free(b, 3) == RC_OK, "幂等释放第二次必须 RC_OK");
        check(m.blk_free_overlap_ == before + 1, "overlap 计数递增",
              m.blk_free_overlap_, before + 1);
    }

    /* 模型必须与内存位图完全一致（随机段没有漏改） */
    check(memcmp(mb.bits.data(), m.bitmap_, bm_bytes) == 0,
          "随机段后模型 == 内存位图");

    /* ── ④ meta_sync：盘面位图逐位 == 内存位图，尾垫恒 1 ── */
    check(m.meta_sync() == RC_OK, "meta_sync");
    {
        std::vector<uint8_t> disk(bm_bytes);
        check(m.io_.read_blocks(m.g.bitmap_start, m.g.bitmap_blocks, disk.data()),
              "meta_sync 后读盘面位图");
        check(memcmp(disk.data(), m.bitmap_, bm_bytes) == 0,
              "meta_sync 后盘面位图 == 内存位图");
        for (uint64_t i = m.g.total_blocks; i < nbits; ++i) {
            const bool used = ((disk[i >> 3] >> (i & 7)) & 1u) != 0;
            check(used, "尾垫位必须恒 1", i);
        }
        for (uint64_t i = 0; i < m.g.total_blocks; ++i) {
            const bool du = ((disk[i >> 3] >> (i & 7)) & 1u) != 0;
            const bool mu = ((m.bitmap_[i >> 3] >> (i & 7)) & 1u) != 0;
            check(du == mu, "盘面/内存位图逐位不一致", i);
        }
    }

    rfs::mount::space_info sp_now{};
    check(m.space_scan(&sp_now) == RC_OK, "卸载前 space_scan");
    const uint64_t overlap_total = m.blk_free_overlap_;

    /* ── ⑤ 卸载 → 重挂载：space_scan 完全一致 ── */
    m.shutdown();
    {
        rfs::mount m2;
        int res2 = -1;
        if (!m2.boot(&dev, &res2, rfs_host_env()) || res2 != RC_OK) {
            std::printf("重挂载失败 res=%d\n", res2);
            return 2;
        }
        rfs::mount::space_info sp2{};
        check(m2.space_scan(&sp2) == RC_OK, "重挂载 space_scan");
        check(sp2.data_start == sp_now.data_start && sp2.data_end == sp_now.data_end,
              "重挂载 data 区间一致", sp2.data_start, sp_now.data_start);
        check(sp2.free_blocks == sp_now.free_blocks, "重挂载 free_blocks 一致",
              sp2.free_blocks, sp_now.free_blocks);
        check(sp2.largest_run == sp_now.largest_run, "重挂载 largest_run 一致",
              sp2.largest_run, sp_now.largest_run);
        m2.shutdown();
    }

    struct stat st {};
    check(::stat(img, &st) == 0, "stat 镜像");

    std::printf("##BLK_BITMAP_ALL_PASS## free=%llu largest=%llu overlap=%llu\n",
                (unsigned long long)sp_now.free_blocks,
                (unsigned long long)sp_now.largest_run,
                (unsigned long long)overlap_total);
    return 0;
}
