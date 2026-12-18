// bdev_host_test.cpp — 0.2.2.5 S2 bdev 宿主 / 注册表 / fops 宿主验收
//
// 覆盖 draft §6.1 中 S2 负责的用例：
//   B-H01 注册/查找/dev_t minor 冻结/共享 bdev inode/多节点共享页缓存/收尾注销
//   B-H02 fault/命中/readpage 失败不插 chunk 不置 Uptodate 不泄漏帧
//   B-H03 部分页 RMW/跨容量短读短写/起点越界 -ENOSPC/LBS 512/4K 换算/LBS 8K 拒绝
//   B-H04 note_writable_map 接口层标脏（只读不标、未触页不建 chunk）
//   B-H06 回写状态机（bdev sync 经通用驱动：成功/失败恢复/flag 协议）
//   B-H07 evict（干净丢弃/脏页先 sync 再丢/失败不丢/busy 跳过/ops->evict）
//   B-H08 msync 区间/标志层（writeback_range 区间隔离、非 bdev no-op、非法参数）
//   B-H09 fsync/release 回写 + flush（支持/不支持不报错、无设备 no-op）
//   B-H10 ioctl 白名单（BLKSSZGET/BLKGETSIZE64/未知 -ENOTTY）+ fstat 字段
//   B-H11 chunk flags/raw_meta 不变量（保留位恒 0、无 kLocked）
//   B-H12 只读观测计数器（递增正确、失败路径不误增、dirty 当前数）
//
// 依赖：../fs/bdev/*.cpp + VFS core + ../block/kblk_*.cpp（全部真实源，与
// kernel.elf 同源）；fake_gendisk 用 kblk_fake_disk.h 的可选内存背衬模拟盘。
// 真实 msync syscall / vfs_open 接线属 S3；本测试在 bdev 内部 API 层验证，
// 后续由 TCG/KVM SCRIPT 覆盖（见 draft §6.2）。

#include "fs/bdev/bdev.h"
#include "block_device.hpp"
#include "kblk_fake_disk.h"

#include "ummu/ummu.h"
#include "ummu/ensure.h"
#include "ummu/chunk.h"
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"
#include "vfs/vfs.h"
#include "vfs/writeback.h"
#include "abi/usercall_abi.h"
#include "Scheduler/sleep_sync.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

/* ── 宿主 krwlock / kmutex 桩（与 vfs_host_test.cpp 同款）──
 * open.cpp / mount.cpp 的睡眠锁符号在宿主编译时用 std 锁旁表提供。 */
namespace {

std::mutex g_rw_registry_lock;
std::unordered_map<const krwlock*, std::shared_mutex*> g_rw_registry;

std::shared_mutex& rw_of(const krwlock* k)
{
    std::lock_guard<std::mutex> g(g_rw_registry_lock);
    auto it = g_rw_registry.find(k);
    if (it != g_rw_registry.end()) return *it->second;
    auto* m = new std::shared_mutex();
    g_rw_registry.emplace(k, m);
    return *m;
}

std::mutex g_mx_registry_lock;
std::unordered_map<const kmutex*, std::mutex*> g_mx_registry;

std::mutex& mx_of(const kmutex* k)
{
    std::lock_guard<std::mutex> g(g_mx_registry_lock);
    auto it = g_mx_registry.find(k);
    if (it != g_mx_registry.end()) return *it->second;
    auto* m = new std::mutex();
    g_mx_registry.emplace(k, m);
    return *m;
}

} // namespace

void krwlock::lock_shared()  { rw_of(this).lock_shared(); }
void krwlock::unlock_shared(){ rw_of(this).unlock_shared(); }
void krwlock::lock()         { rw_of(this).lock(); }
void krwlock::unlock()       { rw_of(this).unlock(); }
uint32_t krwlock::waiter_count() { return 0; }

void     kmutex::lock()       { mx_of(this).lock(); }
bool     kmutex::try_lock()   { return mx_of(this).try_lock(); }
void     kmutex::unlock()     { mx_of(this).unlock(); }
uint32_t kmutex::waiter_count(){ return 0; }

extern int g_host_fpa_frames_outstanding;
extern uint64_t g_host_fpa_free_calls;
extern void host_fake_as_reset();

namespace {

constexpr uint64_t kPage = 4096;

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* what)
{
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##BDEV_HOST_FAIL## %s\n", what);
    }
}

void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##BDEV_HOST_FAIL## %s: got=%llu want=%llu\n", what,
                    static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    }
}

void check_i64(int64_t got, int64_t want, const char* what)
{
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##BDEV_HOST_FAIL## %s: got=%lld want=%lld\n", what,
                    static_cast<long long>(got),
                    static_cast<long long>(want));
    }
}

/* ── 假盘上下文：fake_gendisk + 可选内存背衬 ── */
struct fake_disk_ctx {
    kblk_test::fake_gendisk d;
    std::vector<uint8_t> data;
    uint32_t lbs = 4096;
    uint64_t cap_lbas = 0;
    uint64_t bytes = 0;

    void setup(uint32_t lbs_, uint64_t cap_, bool flush_supported = true,
               uint8_t seed = 0x5a)
    {
        lbs = lbs_;
        cap_lbas = cap_;
        bytes = cap_ * lbs_;
        data.assign(static_cast<size_t>(bytes > 0 ? bytes : 1), 0);
        for (uint64_t i = 0; i < bytes; ++i) {
            data[static_cast<size_t>(i)] =
                static_cast<uint8_t>((i * 13u + seed) & 0xffu);
        }
        d.lim.logical_block_size = lbs;
        d.lim.max_hw_bytes = 1u << 20;   /* 单 IO 足够整页/多页 */
        d.lim.dma_alignment = 0;
        d.lim.flush_supported = flush_supported;
        d.lim.max_inflight = 16;
        d.cap = cap_;
        d.backing = data.data();
        d.backing_bytes = bytes;
    }
};

struct pin_ctx {
    int pins = 0;
    int unpins = 0;
    bool allow = true;
};

bool test_pin(void* ctx)
{
    pin_ctx* p = static_cast<pin_ctx*>(ctx);
    if (p == nullptr) return false;
    if (!p->allow) return false;
    ++p->pins;
    return true;
}

void test_unpin(void* ctx)
{
    pin_ctx* p = static_cast<pin_ctx*>(ctx);
    if (p != nullptr) ++p->unpins;
}

bdev_pin_ops make_pin_ops(pin_ctx* p)
{
    bdev_pin_ops ops{};
    ops.pin = test_pin;
    ops.unpin = test_unpin;
    ops.ctx = p;
    return ops;
}

uint64_t tree_count(content_host_t* h)
{
    spinlock_interrupt_about_guard g(h->lock);
    return content_host_tree(h)->pages.nr_entries();
}

chunk* find_chunk(content_host_t* h, uint64_t off)
{
    spinlock_interrupt_about_guard g(h->lock);
    return content_host_tree(h)->pages.find(off);
}

uint8_t* frame_va(chunk* c)
{
    return reinterpret_cast<uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
}

void init_node_inode(inode_t* node, uint32_t rdev)
{
    /* 只构造 S_IFBLK mknod 节点的最小字段（bdev_open_node 只读 i_rdev）。 */
    node->i_mode = static_cast<uint32_t>(S_IFBLK) | 0660u;
    node->i_rdev = rdev;
    node->i_nlink = 1;
}

bool register_ok(fake_disk_ctx& fd, const char* name, const bdev_pin_ops* ops,
                 uint32_t* out_rdev)
{
    const KURD_t k = bdev_register(&fd.d, name, ops, out_rdev);
    return !error_kurd(k);
}

/* ══════════════════════════════════════════════════════════════════════
 * B-H01：注册/查找/dev_t minor 冻结/共享 inode/多节点共享页缓存/注销
 * ══════════════════════════════════════════════════════════════════════ */
void test_bh01_register_lookup_lifecycle()
{
    const int frames0 = g_host_fpa_frames_outstanding;

    fake_disk_ctx fd{};
    fd.setup(4096, 64, /*flush_supported=*/true, 0x21);

    pin_ctx pc{};
    bdev_pin_ops pops = make_pin_ops(&pc);
    uint32_t rdev = 0;
    check(register_ok(fd, "bdev0", &pops, &rdev),
          "BH01: register ok");
    check(rdev != 0, "BH01: out_rdev set");
    check_u64(bdev_decode_major(rdev), BDEV_MAJOR,
              "BH01: major frozen BDEV_MAJOR");
    const uint32_t minor1 = bdev_decode_minor(rdev);
    check(pc.pins == 1 && pc.unpins == 0, "BH01: pin callback on create");
    check(fd.d.disk_link.linked, "BH01: gendisk linked into export chain");
    check_u64(bdev_exported_disk_count(), 1, "BH01: exported count 1");
    kblk::gendisk* snap[2] = {};
    check_u64(bdev_snapshot_exported_disks(snap, 2), 1,
              "BH01: snapshot exported 1");
    check(snap[0] == &fd.d, "BH01: snapshot is registered gendisk");

    /* 同一设备多次 lookup 返回同一 bdev inode。 */
    inode_t* ino1 = nullptr;
    inode_t* ino2 = nullptr;
    check_i64(bdev_lookup_inode(rdev, &ino1), 0, "BH01: lookup 1");
    /* S5 回归：bdev 共享 inode host.refcount 初始 0，MAP_SHARED binding 走
     * host_ref 0→1 必须被接受（ummu.cpp host_ref 对 CONTENT_BLOCK 同 INODE）。 */
    {
        KURD_t hk{};
        check(!error_kurd(ummu_host_get(&ino1->host, hk)),
              "BH01: bdev host_ref 0->1 accepted for MAP_SHARED");
        KURD_t pk{};
        check(!error_kurd(ummu_host_put(&ino1->host, pk)),
              "BH01: bdev host_put 1->0 ok");
    }
    check_i64(bdev_lookup_inode(rdev, &ino2), 0, "BH01: lookup 2");
    check(ino1 != nullptr && ino1 == ino2,
          "BH01: same device returns same bdev inode");
    check_u64(ino1 ? ino1->i_count : 0, 3,
              "BH01: table ref 1 + two lookup refs");
    check((ino1->i_mode & S_IFMT) == S_IFBLK,
          "BH01: bdev inode mode type S_IFBLK");
    check_u64(ino1->i_rdev, rdev, "BH01: inode i_rdev == rdev");
    check_u64(ino1->i_size, fd.bytes, "BH01: i_size == capacity bytes");
    check_u64(ino1->i_blksize, 4096, "BH01: i_blksize == lbs");
    check_u64(ino1->i_nlink, 1, "BH01: i_nlink == 1");
    check(ino1->host.klass == CONTENT_BLOCK, "BH01: host klass CONTENT_BLOCK");
    check(ino1->host.ops == bdev_host_ops(), "BH01: host ops bdev");
    check(ino1->i_fop == bdev_file_ops(), "BH01: i_fop bdev");
    check(ino1->i_op == bdev_inode_ops(), "BH01: i_op bdev");
    check(ino1->i_sb != nullptr && ino1->i_sb->s_dev != 0,
          "BH01: pseudo bdevfs sb stable s_dev");

    /* minor 单调冻结：第二台设备分配下一个 minor，注销第二台不影响第一台。 */
    fake_disk_ctx fd2{};
    fd2.setup(4096, 16, true, 0x33);
    uint32_t rdev2 = 0;
    check(register_ok(fd2, "bdev1", nullptr, &rdev2),
          "BH01: register second ok");
    check_u64(bdev_decode_minor(rdev2), minor1 + 1,
              "BH01: minor monotonic allocate");
    check(bdev_decode_major(rdev2) == BDEV_MAJOR, "BH01: second major same");
    inode_t* ino_tmp = nullptr;
    check_i64(bdev_lookup_inode(rdev2, &ino_tmp), 0, "BH01: lookup second");
    if (ino_tmp != nullptr) vfs_inode_put(ino_tmp);
    check_i64(bdev_unregister(rdev2), 0, "BH01: unregister second clean");
    check_u64(rdev2 == rdev ? 1 : 0, 0, "BH01: distinct rdev");
    inode_t* ino3 = nullptr;
    check_i64(bdev_lookup_inode(rdev, &ino3), 0,
              "BH01: first unaffected after second unregister");
    check(ino3 == ino1, "BH01: first bdev inode pointer stable");
    if (ino3 != nullptr) vfs_inode_put(ino3);
    check(ino1->i_rdev == rdev, "BH01: frozen rdev unchanged");
    check_u64(bdev_decode_minor(rdev), minor1, "BH01: frozen minor unchanged");

    /* 释放两个 lookup 引用，只留表引用。 */
    vfs_inode_put(ino1);
    vfs_inode_put(ino2);

    /* 两个 mknod 节点指向同一设备：共享 bdev inode 与页缓存。 */
    inode_t node_a{};
    inode_t node_b{};
    init_node_inode(&node_a, rdev);
    init_node_inode(&node_b, rdev);
    file_t* fa = nullptr;
    file_t* fb = nullptr;
    check_i64(bdev_open_node(&node_a, O_RDONLY, &fa), 0, "BH01: open node a");
    check_i64(bdev_open_node(&node_b, O_RDONLY, &fb), 0, "BH01: open node b");
    check(fa != nullptr && fb != nullptr && fa->f_inode == fb->f_inode,
          "BH01: two nodes share same bdev inode");
    check(fa != nullptr && fa->f_inode == ino1, "BH01: file inode is table inode");

    uint8_t buf[kPage];
    __builtin_memset(buf, 0, sizeof buf);
    check_i64(fa->f_op->read(fa, buf, kPage), kPage, "BH01: read page via a");
    check(fd.d.issued_cnt == 1, "BH01: node a read triggers one disk read");
    for (uint64_t i = 0; i < 64; ++i) {
        if (buf[i] != fd.data[static_cast<size_t>(i)]) {
            check(false, "BH01: page content matches backing");
            break;
        }
    }
    __builtin_memset(buf, 0, sizeof buf);
    check_i64(fb->f_op->read(fb, buf, kPage), kPage, "BH01: read page via b");
    check(fd.d.issued_cnt == 1, "BH01: node b shares cache (no disk read)");
    check_u64(tree_count(&ino1->host), 1, "BH01: one shared cached chunk");

    /* 仍持有 open file 引用 → 注销必须拒绝且不改状态。 */
    check_i64(bdev_unregister(rdev), -static_cast<int>(EBUSY_V),
              "BH01: unregister busy with open file ref");
    check(fd.d.disk_link.linked, "BH01: busy unregister keeps export link");
    check_u64(bdev_exported_disk_count(), 1, "BH01: busy keeps table entry");

    /* 关闭两个 file，仅剩表引用；页仍 clean → 允许注销并回收 cached chunk。 */
    vfs_file_put(fa);
    vfs_file_put(fb);
    check_u64(__atomic_load_n(&ino1->i_count, __ATOMIC_ACQUIRE), 1,
              "BH01: only table ref remains");
    check_i64(bdev_unregister(rdev), 0, "BH01: unregister clean succeeds");
    inode_t* gone = nullptr;
    check_i64(bdev_lookup_inode(rdev, &gone), -static_cast<int>(ENODEV_V),
              "BH01: lookup after unregister ENODEV");
    check(gone == nullptr, "BH01: failed lookup out null");
    check(!fd.d.disk_link.linked, "BH01: gendisk unlinked on unregister");
    check_u64(bdev_exported_disk_count(), 0, "BH01: exported count 0");
    check(pc.pins == 1 && pc.unpins == 1, "BH01: unpin once on destroy");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0),
              "BH01: cached chunk frame reclaimed on unregister");

    /* 注销条件：dirty 页 → -EBUSY；写回干净后才允许注销。 */
    fake_disk_ctx fd3{};
    fd3.setup(4096, 16, true, 0x44);
    uint32_t rdev3 = 0;
    check(register_ok(fd3, "bdev2", nullptr, &rdev3), "BH01: register third");
    inode_t* ino_d = nullptr;
    check_i64(bdev_lookup_inode(rdev3, &ino_d), 0, "BH01: lookup third");
    if (ino_d != nullptr) vfs_inode_put(ino_d);   /* 只留表引用 */
    uint8_t wbuf[kPage];
    __builtin_memset(wbuf, 0x77, sizeof wbuf);
    check_i64(bdev_write(ino_d, 0, wbuf, kPage), kPage, "BH01: dirty third");
    check_i64(bdev_unregister(rdev3), -static_cast<int>(EBUSY_V),
              "BH01: unregister busy with dirty chunk");
    check(!error_kurd(vfs_host_writeback_range(&ino_d->host, 0, fd3.bytes)),
          "BH01: writeback third");
    check_i64(bdev_unregister(rdev3), 0,
              "BH01: unregister succeeds after writeback");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0),
              "BH01: dirty cleanup returns frames");

    /* pin 失败：注册失败且无残留（表/导出链/out_rdev 均不动）。 */
    fake_disk_ctx fd4{};
    fd4.setup(4096, 16, true, 0x55);
    pin_ctx pc_bad{};
    pc_bad.allow = false;
    bdev_pin_ops bad_ops = make_pin_ops(&pc_bad);
    uint32_t rdev_bad = 0xdeadbeefu;
    check(error_kurd(bdev_register(&fd4.d, "badpin", &bad_ops, &rdev_bad)),
          "BH01: pin failure rejects register");
    check_u64(rdev_bad, 0, "BH01: failed register resets out_rdev");
    check(!fd4.d.disk_link.linked, "BH01: failed register not linked");
    check_u64(bdev_exported_disk_count(), 0, "BH01: failed register no entry");
    inode_t* nope = nullptr;
    check_i64(bdev_lookup_inode(bdev_make_rdev(minor1),
                                &nope), -static_cast<int>(ENODEV_V),
              "BH01: failed register not lookup-able");
    check(pc_bad.pins == 0 && pc_bad.unpins == 0,
          "BH01: rejected pin does not unpin");

    /* 重复登记同一 gendisk 被拒；注销后可重新登记（新 minor，不回收）。 */
    fake_disk_ctx fd5{};
    fd5.setup(4096, 16, true, 0x66);
    uint32_t r5a = 0;
    check(register_ok(fd5, "dup", nullptr, &r5a), "BH01: register for dup test");
    uint32_t r5b = 0;
    check(error_kurd(bdev_register(&fd5.d, "dup2", nullptr, &r5b)),
          "BH01: duplicate gendisk rejected");
    check_u64(r5b, 0, "BH01: duplicate failure no out_rdev");
    check_i64(bdev_unregister(r5a), 0, "BH01: unregister dup original");
    uint32_t r5c = 0;
    check(register_ok(fd5, "dup3", nullptr, &r5c),
          "BH01: re-register after unregister");
    check(bdev_decode_minor(r5c) > bdev_decode_minor(r5a),
          "BH01: minor not recycled");
    check_i64(bdev_unregister(r5c), 0, "BH01: final cleanup");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0),
              "BH01: no frame leak at end");
}

/* ══════════════════════════════════════════════════════════════════════
 * B-H02：fault/命中/readpage 失败不插 chunk/不置 Uptodate/不泄漏帧
 * ══════════════════════════════════════════════════════════════════════ */
void test_bh02_fault_hit_readpage_fail()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    bdev_stats_reset();

    fake_disk_ctx fd{};
    fd.setup(4096, 16, true, 0x71);
    uint32_t rdev = 0;
    check(register_ok(fd, "fault0", nullptr, &rdev), "BH02: register");
    inode_t* ino = nullptr;
    check_i64(bdev_lookup_inode(rdev, &ino), 0, "BH02: lookup");

    uint8_t buf[kPage];
    __builtin_memset(buf, 0, sizeof buf);
    check_i64(bdev_read(ino, 0, buf, kPage), kPage, "BH02: cold read");
    check(fd.d.issued_cnt == 1, "BH02: cold read issues one disk read");
    chunk* c0 = find_chunk(&ino->host, 0);
    check(c0 != nullptr, "BH02: chunk inserted");
    check(c0 && c0->has_flag(ummu::chunk_flags::kUptodate),
          "BH02: inserted chunk kUptodate");
    check(c0 && !c0->has_flag(ummu::chunk_flags::kDirty),
          "BH02: read chunk clean");
    check(c0 && c0->state() == ummu::chunk_state::resident,
          "BH02: chunk resident");

    bdev_stats_t st{};
    bdev_get_stats(&st);
    check_u64(st.load_requests, 1, "BH02: load request 1");
    check_u64(st.cache_misses, 1, "BH02: miss 1");
    check_u64(st.cache_hits, 0, "BH02: hits 0 before second read");
    check_u64(st.readpage_requests, 1, "BH02: readpage request 1");

    __builtin_memset(buf, 0, sizeof buf);
    check_i64(bdev_read(ino, 0, buf, kPage), kPage, "BH02: hot read");
    check(fd.d.issued_cnt == 1, "BH02: hot read issues no disk read");
    bdev_get_stats(&st);
    check_u64(st.load_requests, 2, "BH02: load request 2");
    check_u64(st.cache_hits, 1, "BH02: hit 1");
    check_u64(st.cache_misses, 1, "BH02: miss unchanged on hit");
    check_u64(st.readpage_requests, 1, "BH02: readpage unchanged on hit");

    /* readpage_paddr 参数校验：未对齐 / 越容量都拒绝且不发盘 IO。 */
    const int issued_before = fd.d.issued_cnt;
    const int64_t rp_bad_align = ino->i_op->readpage_paddr(
        ino, 1, 12345, reinterpret_cast<void*>(0x1000));
    const int64_t rp_bad_off = ino->i_op->readpage_paddr(
        ino, fd.bytes, 12345, reinterpret_cast<void*>(0x1000));
    check(rp_bad_align < 0 && rp_bad_off < 0,
          "BH02: readpage_paddr rejects unaligned/out-of-range");
    check(fd.d.issued_cnt == issued_before,
          "BH02: invalid readpage_paddr issues no IO");

    vfs_inode_put(ino);
    check_i64(bdev_unregister(rdev), 0, "BH02: unregister clean");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "BH02: frame reclaimed");

    /* readpage 失败：不插 chunk、无 Uptodate、帧成对释放、计数不误增。 */
    fake_disk_ctx fd_fail{};
    fd_fail.setup(4096, 16, true, 0x72);
    fd_fail.d.set_fail(0, kblk::status::io_error, 0x1234);
    uint32_t rdev_f = 0;
    check(register_ok(fd_fail, "fail0", nullptr, &rdev_f),
          "BH02: register fail disk");
    inode_t* ino_f = nullptr;
    check_i64(bdev_lookup_inode(rdev_f, &ino_f), 0, "BH02: lookup fail disk");

    bdev_stats_reset();
    const int frames_before_fail = g_host_fpa_frames_outstanding;
    uint8_t buf2[kPage];
    check_i64(bdev_read(ino_f, 0, buf2, kPage), -static_cast<int>(EIO_V),
              "BH02: failed readpage returns -EIO");
    check_u64(tree_count(&ino_f->host), 0,
              "BH02: failed readpage inserts no chunk");
    check(find_chunk(&ino_f->host, 0) == nullptr,
              "BH02: no chunk/uPtodate on failure");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames_before_fail),
              "BH02: failed readpage does not leak frame");
    bdev_get_stats(&st);
    check_u64(st.load_requests, 1, "BH02: failed load counted request");
    check_u64(st.cache_hits, 0, "BH02: failure no hit");
    check_u64(st.cache_misses, 0, "BH02: failure no successful miss");
    check_u64(st.readpage_requests, 1, "BH02: readpage attempted once");
    check_u64(st.readpage_failures, 1, "BH02: readpage failure counted");
    check_u64(st.writeback_pages, 0, "BH02: failure no writeback");
    check_u64(st.writeback_bytes, 0, "BH02: failure no writeback bytes");

    /* 失败后重试（fake 第 2 片成功）：正常插树并置 kUptodate。 */
    check_i64(bdev_read(ino_f, 0, buf2, kPage), kPage,
              "BH02: retry read succeeds");
    chunk* cf = find_chunk(&ino_f->host, 0);
    check(cf != nullptr && cf->has_flag(ummu::chunk_flags::kUptodate),
          "BH02: retry chunk kUptodate");
    bdev_get_stats(&st);
    check_u64(st.cache_misses, 1, "BH02: retry miss 1");
    check_u64(st.readpage_requests, 2, "BH02: retry readpage 2");
    check_u64(st.readpage_failures, 1, "BH02: failures still 1");

    vfs_inode_put(ino_f);
    check_i64(bdev_unregister(rdev_f), 0, "BH02: unregister fail disk");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0),
              "BH02: final frame balance");
}

/* ══════════════════════════════════════════════════════════════════════
 * B-H03：部分页 RMW / 边界 / LBS 换算 / LBS=8K 拒绝
 * ══════════════════════════════════════════════════════════════════════ */
void test_bh03_rmw_bounds_lbs()
{
    const int frames0 = g_host_fpa_frames_outstanding;

    /* LBS=512：页 0 = 8 LBA；页 1 = LBA 8 起。 */
    fake_disk_ctx fd{};
    fd.setup(512, 64, true, 0x31);   /* 32768 bytes = 8 pages */
    uint32_t rdev = 0;
    check(register_ok(fd, "lbs512", nullptr, &rdev), "BH03: register 512");
    inode_t* ino = nullptr;
    check_i64(bdev_lookup_inode(rdev, &ino), 0, "BH03: lookup 512");

    check_i64(bdev_read(ino, 0, nullptr, 0), 0, "BH03: zero len read ok");
    uint8_t buf[kPage];
    __builtin_memset(buf, 0, sizeof buf);
    check_i64(bdev_read(ino, 0, buf, kPage), kPage, "BH03: read page0 lbs512");
    check(fd.d.issued_cnt == 1 && fd.d.snap[0].lba == 0 &&
              fd.d.snap[0].count == 8,
          "BH03: lbs512 page0 -> lba0 count8");
    check(std::memcmp(buf, fd.data.data(), kPage) == 0,
          "BH03: page0 bytes match backing");
    check_i64(bdev_read(ino, kPage, buf, 16), 16, "BH03: read page1 head");
    check(fd.d.issued_cnt == 2 && fd.d.snap[1].lba == 8 &&
              fd.d.snap[1].count == 8,
          "BH03: lbs512 page1 -> lba8 count8");

    /* 部分页写 RMW（页 0 已在缓存）：先改缓存，fsync 后才落盘。 */
    uint8_t pat[10];
    for (int i = 0; i < 10; ++i) pat[i] = static_cast<uint8_t>(0xA0 + i);
    const std::vector<uint8_t> old = fd.data;
    check_i64(bdev_write(ino, 100, pat, 10), 10, "BH03: partial write");
    check(fd.d.issued_cnt == 2, "BH03: resident partial write no read");
    uint8_t check_buf[16];
    check_i64(bdev_read(ino, 100, check_buf, 10), 10,
              "BH03: cache reflects new bytes before writeback");
    check(std::memcmp(check_buf, pat, 10) == 0,
          "BH03: cache read sees written bytes");
    check(std::memcmp(fd.data.data() + 100, old.data() + 100, 10) == 0,
          "BH03: backing unchanged before writeback");
    check(!error_kurd(vfs_host_writeback_range(&ino->host, 0, fd.bytes)),
          "BH03: writeback partial page");
    check(std::memcmp(fd.data.data(), old.data(), 100) == 0,
          "BH03: RMW preserves prefix bytes");
    check(std::memcmp(fd.data.data() + 100, pat, 10) == 0,
          "BH03: RMW writes modified bytes");
    check(std::memcmp(fd.data.data() + 110, old.data() + 110, kPage - 110) == 0,
          "BH03: RMW preserves suffix bytes");

    /* 缺失页上的部分写：miss 必须先读盘（RMW）再改，不能清零新建。 */
    const uint64_t off_p2 = 2 * kPage + 50;   /* 页 2 尚未驻留 */
    const int issued_pre = fd.d.issued_cnt;
    uint8_t pat2[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    const std::vector<uint8_t> old2 = fd.data;
    check_i64(bdev_write(ino, off_p2, pat2, 4), 4,
              "BH03: partial write on missing page");
    check(fd.d.issued_cnt == issued_pre + 1,
          "BH03: missing-page RMW issues one disk read");
    check_u64(tree_count(&ino->host), 3,
              "BH03: missing-page write inserts page2");
    check(!error_kurd(vfs_host_writeback_range(&ino->host, 0, fd.bytes)),
          "BH03: writeback page2");
    check(std::memcmp(fd.data.data() + 2 * kPage, old2.data() + 2 * kPage, 50) == 0,
          "BH03: missing-page RMW prefix preserved");
    check(std::memcmp(fd.data.data() + off_p2, pat2, 4) == 0,
          "BH03: missing-page RMW written bytes");
    check(std::memcmp(fd.data.data() + off_p2 + 4,
                      old2.data() + off_p2 + 4, kPage - 54) == 0,
          "BH03: missing-page RMW suffix preserved");

    vfs_inode_put(ino);
    check_i64(bdev_unregister(rdev), 0, "BH03: unregister lbs512");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "BH03: lbs512 frames reclaimed");

    /* 跨容量：lbs=512 * 10 LBA = 5120 bytes (=1 full page + 1024 bytes)。 */
    fake_disk_ctx fc{};
    fc.setup(512, 10, true, 0x41);
    uint32_t rdev_c = 0;
    check(register_ok(fc, "short", nullptr, &rdev_c), "BH03: register short cap");
    inode_t* ino_c = nullptr;
    check_i64(bdev_lookup_inode(rdev_c, &ino_c), 0, "BH03: lookup short cap");
    check_u64(ino_c->i_size, 5120, "BH03: short cap i_size 5120");

    uint8_t rbuf[4096];
    __builtin_memset(rbuf, 0, sizeof rbuf);
    check_i64(bdev_read(ino_c, 4096, rbuf, 4096), 1024,
              "BH03: read across capacity short-read");
    check_i64(bdev_read(ino_c, 5120, rbuf, 16), 0,
              "BH03: read at capacity EOF 0");

    uint8_t wfull[kPage];
    for (int i = 0; i < static_cast<int>(sizeof wfull); ++i) {
        wfull[i] = static_cast<uint8_t>(i ^ 0x5a);
    }
    check_i64(bdev_write(ino_c, 4096, wfull, 4096), 1024,
              "BH03: write across capacity short-write");
    check_i64(bdev_write(ino_c, 5120, wfull, 16),
              -static_cast<int>(ENOSPC_V),
              "BH03: write at capacity -ENOSPC");
    check(!error_kurd(vfs_host_writeback_range(&ino_c->host, 0, fc.bytes)),
          "BH03: writeback short cap");
    check(std::memcmp(fc.data.data() + 4096, wfull, 1024) == 0,
          "BH03: short write data landed in backing");
    /* 最后写回页 1 的 LBA 数应为 1024/512 = 2。 */
    bool saw_last_write = false;
    for (int i = fc.d.issued_cnt - 1; i >= 0; --i) {
        if (fc.d.snap[i].lba == 8 && fc.d.snap[i].count == 2) {
            saw_last_write = true;
            break;
        }
    }
    check(saw_last_write, "BH03: last partial page writeback count=2 LBA");

    /* 从容量内部跨界写：首字节合法 → 短写到容量末尾（10 字节）。 */
    uint8_t tail[16];
    __builtin_memset(tail, 0, sizeof tail);
    check_i64(bdev_write(ino_c, 5110, tail, 16), 10,
              "BH03: write crossing boundary from inside short-writes");
    check(!error_kurd(vfs_host_writeback_range(&ino_c->host, 0, fc.bytes)),
          "BH03: writeback tail short write");
    check(fc.data[5119] == 0 && fc.data[5110] == 0,
          "BH03: tail short write landed in backing");

    vfs_inode_put(ino_c);
    check_i64(bdev_unregister(rdev_c), 0, "BH03: unregister short cap");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "BH03: short cap frames reclaimed");

    /* LBS=4096：页 2 → LBA 2，count 1。 */
    fake_disk_ctx f4{};
    f4.setup(4096, 32, true, 0x51);
    uint32_t rdev4 = 0;
    check(register_ok(f4, "lbs4096", nullptr, &rdev4), "BH03: register 4096");
    inode_t* ino4 = nullptr;
    check_i64(bdev_lookup_inode(rdev4, &ino4), 0, "BH03: lookup 4096");
    check_i64(bdev_read(ino4, 2 * kPage, buf, 16), 16, "BH03: read page2 4096");
    check(f4.d.issued_cnt == 1 && f4.d.snap[0].lba == 2 &&
              f4.d.snap[0].count == 1,
          "BH03: lbs4096 page2 -> lba2 count1");
    vfs_inode_put(ino4);
    check_i64(bdev_unregister(rdev4), 0, "BH03: unregister 4096");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "BH03: 4096 frames reclaimed");

    /* LBS 不支持：8K / 非整除 / 0 一律注册失败且无残留。 */
    fake_disk_ctx f8k{};
    f8k.setup(8192, 8, true, 0x61);
    uint32_t bad = 0x12345678u;
    check(error_kurd(bdev_register(&f8k.d, "lbs8k", nullptr, &bad)),
          "BH03: LBS 8192 register rejected");
    check_u64(bad, 0, "BH03: LBS 8192 out_rdev zero");
    check(!f8k.d.disk_link.linked, "BH03: LBS 8192 not linked");
    check_u64(bdev_exported_disk_count(), 0, "BH03: LBS 8192 no entry");

    fake_disk_ctx fzero{};
    fzero.setup(0, 8, true, 0x62);
    bad = 0x12345678u;
    check(error_kurd(bdev_register(&fzero.d, "lbs0", nullptr, &bad)),
          "BH03: LBS 0 register rejected");
    check_u64(bad, 0, "BH03: LBS 0 out_rdev zero");

    fake_disk_ctx f3k{};
    f3k.setup(3072, 8, true, 0x63);
    bad = 0x12345678u;
    check(error_kurd(bdev_register(&f3k.d, "lbs3k", nullptr, &bad)),
          "BH03: LBS 3072 (not divisor of 4K) rejected");
    check_u64(bad, 0, "BH03: LBS 3072 out_rdev zero");

    /* fstat st_blksize = lbs（用 512 设备验证非默认值）。 */
    fake_disk_ctx f512{};
    f512.setup(512, 32, true, 0x64);
    uint32_t r512 = 0;
    check(register_ok(f512, "stat512", nullptr, &r512), "BH03: register stat512");
    inode_t node{};
    init_node_inode(&node, r512);
    file_t* f = nullptr;
    check_i64(bdev_open_node(&node, O_RDONLY, &f), 0, "BH03: open stat512");
    sparrow_stat st{};
    check_i64(vfs_fstat(f, &st), 0, "BH03: fstat stat512");
    check_i64(st.st_blksize, 512, "BH03: st_blksize == lbs 512");
    check_i64(st.st_size, static_cast<int64_t>(f512.bytes),
              "BH03: st_size == capacity bytes");
    check_u64(st.st_rdev, r512, "BH03: st_rdev == rdev");
    vfs_file_put(f);
    check_i64(bdev_unregister(r512), 0, "BH03: unregister stat512");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "BH03: final frame balance");
}

/* ══════════════════════════════════════════════════════════════════════
 * B-H04 / B-H08：note_writable_map 标脏 + writeback_range 区间隔离/no-op
 * ══════════════════════════════════════════════════════════════════════ */
struct no_sync_ops_holder {
    content_host_ops ops{};
};
void noop_load(content_host_t*, uint64_t, KURD_t*) {}
void noop_release(content_host_t*) {}
bool noop_range(content_host_t*, uint64_t, uint64_t) { return false; }
const content_host_ops* make_no_sync_ops()
{
    static content_host_ops ops{};
    static bool init = false;
    if (!init) {
        ops.chunk_load_or_found = nullptr;
        ops.release = noop_release;
        ops.range_ok = noop_range;
        ops.range_page_ok = nullptr;
        ops.chunk_lookup_resident = nullptr;
        ops.note_writable_map = nullptr;
        ops.sync = nullptr;
        ops.evict = nullptr;
        init = true;
    }
    (void)noop_load;
    return &ops;
}

void test_bh04_bh08_mark_and_writeback_range()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    bdev_stats_reset();

    fake_disk_ctx fd{};
    fd.setup(4096, 16, true, 0x81);
    uint32_t rdev = 0;
    check(register_ok(fd, "wb0", nullptr, &rdev), "BH08: register");
    inode_t* ino = nullptr;
    check_i64(bdev_lookup_inode(rdev, &ino), 0, "BH08: lookup");

    uint8_t buf[kPage];
    check_i64(bdev_read(ino, 0, buf, kPage), kPage, "BH08: load page0");
    check_i64(bdev_read(ino, kPage, buf, kPage), kPage, "BH08: load page1");
    chunk* c0 = find_chunk(&ino->host, 0);
    chunk* c1 = find_chunk(&ino->host, kPage);
    check(c0 != nullptr && c1 != nullptr, "BH08: both chunks resident");
    check(!c0->has_flag(ummu::chunk_flags::kDirty) &&
              !c1->has_flag(ummu::chunk_flags::kDirty),
          "BH08: fresh loaded pages clean");

    /* note_writable_map 只标被映射的那一页（B-H04 接口层）。 */
    ino->host.ops->note_writable_map(&ino->host, 0, c0, 1);
    check(c0->has_flag(ummu::chunk_flags::kDirty),
          "BH08: note_writable_map marks dirty");
    check(c0->has_flag(ummu::chunk_flags::kAccessed),
          "BH08: note_writable_map marks accessed");
    check(!c1->has_flag(ummu::chunk_flags::kDirty),
          "BH08: untouched page stays clean");

    /* 修改缓存帧内容，但还没有写回。 */
    __builtin_memset(frame_va(c0), 0xC3, 16);
    ino->host.ops->note_writable_map(&ino->host, kPage, c1, 1);
    __builtin_memset(frame_va(c1), 0xD4, 16);

    const int issued0 = fd.d.issued_cnt;
    bdev_stats_t st{};
    bdev_get_stats(&st);
    check_u64(st.dirty_chunks, 2, "BH08: dirty_chunks counts 2");

    /* 区间 [0, 4096) 只回写页 0。 */
    check(!error_kurd(vfs_host_writeback_range(&ino->host, 0, kPage)),
          "BH08: writeback range page0 ok");
    check(fd.d.issued_cnt == issued0 + 1, "BH08: only one write issued");
    check(!c0->has_flag(ummu::chunk_flags::kDirty),
          "BH08: page0 dirty cleared");
    check(c1->has_flag(ummu::chunk_flags::kDirty),
          "BH08: page1 outside range stays dirty");
    check(fd.data[0] == 0xC3 && fd.data[16] == 0x51,
          "BH08: page0 written, tail untouched");
    check(fd.data[kPage] == 0x81, "BH08: page1 not written by range0");
    bdev_get_stats(&st);
    check_u64(st.dirty_chunks, 1, "BH08: dirty_chunks 1 after range0");
    check_u64(st.writeback_pages, 1, "BH08: writeback_pages 1");
    check_u64(st.writeback_bytes, 4096, "BH08: writeback_bytes 4096");

    /* 区间 [4096, 8192) 再回写页 1。 */
    check(!error_kurd(vfs_host_writeback_range(&ino->host, kPage, 2 * kPage)),
          "BH08: writeback range page1 ok");
    check(fd.data[kPage] == 0xD4, "BH08: page1 written");
    check(!c1->has_flag(ummu::chunk_flags::kDirty),
          "BH08: page1 dirty cleared");
    bdev_get_stats(&st);
    check_u64(st.dirty_chunks, 0, "BH08: dirty_chunks 0");
    check_u64(st.writeback_pages, 2, "BH08: writeback_pages 2");
    check_u64(st.writeback_bytes, 8192, "BH08: writeback_bytes 8192");

    /* 非法参数 helper 层。 */
    check(error_kurd(vfs_host_writeback_range(nullptr, 0, kPage)),
          "BH08: null host writeback invalid");
    check(error_kurd(vfs_host_evict_chunk(&ino->host, 1)),
          "BH08: unaligned evict invalid");
    check(error_kurd(vfs_host_evict_chunk(nullptr, 0)),
          "BH08: null host evict invalid");

    /* 非 bdev / 无 sync ops：no-op 成功，不发 IO。 */
    const int issued_ns = fd.d.issued_cnt;
    content_host_t dummy{};
    dummy.ops = make_no_sync_ops();
    check(!error_kurd(vfs_host_writeback_range(&dummy, 0, kPage)),
          "BH08: non-bdev no-sync writeback no-op success");
    check(fd.d.issued_cnt == issued_ns, "BH08: no-sync no IO issued");
    bdev_stats_note_msync();
    bdev_get_stats(&st);
    check_u64(st.msync_calls, 1, "BH08: msync note increments counter");

    vfs_inode_put(ino);
    check_i64(bdev_unregister(rdev), 0, "BH08: unregister clean");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "BH08: frame balance");
}

/* ══════════════════════════════════════════════════════════════════════
 * B-H06 / B-H07：回写状态机 + evict
 * ══════════════════════════════════════════════════════════════════════ */
void test_bh06_bh07_writeback_evict()
{
    const int frames0 = g_host_fpa_frames_outstanding;

    fake_disk_ctx fd{};
    fd.setup(4096, 16, true, 0x91);
    uint32_t rdev = 0;
    check(register_ok(fd, "wb1", nullptr, &rdev), "BH06: register");
    inode_t* ino = nullptr;
    check_i64(bdev_lookup_inode(rdev, &ino), 0, "BH06: lookup");

    /* 写脏一页（RMW 读入 + 写缓存），再由通用驱动回写。 */
    uint8_t page[kPage];
    for (int i = 0; i < static_cast<int>(kPage); ++i) {
        page[i] = static_cast<uint8_t>((i * 3 + 1) & 0xff);
    }
    bdev_stats_reset();
    check_i64(bdev_write(ino, 0, page, kPage), kPage, "BH06: dirty page0");
    chunk* c0 = find_chunk(&ino->host, 0);
    check(c0 != nullptr && c0->has_flag(ummu::chunk_flags::kDirty),
          "BH06: chunk dirty before writeback");
    check(c0 != nullptr && c0->pin_count == 0,
          "BH06: write releases pin");
    check(!error_kurd(vfs_host_writeback_range(&ino->host, 0, fd.bytes)),
          "BH06: writeback ok");
    check(std::memcmp(fd.data.data(), page, kPage) == 0,
          "BH06: backing content matches written page");
    check(!c0->has_flag(ummu::chunk_flags::kDirty) &&
              !c0->has_flag(ummu::chunk_flags::kWriteback) &&
              c0->pin_count == 0,
          "BH06: success clears dirty/writeback/pin");
    bdev_stats_t st{};
    bdev_get_stats(&st);
    check_u64(st.writeback_attempts, 1, "BH06: attempt 1");
    check_u64(st.writeback_pages, 1, "BH06: pages 1");
    check_u64(st.writeback_bytes, 4096, "BH06: bytes 4096");
    check_u64(st.writeback_failures, 0, "BH06: failures 0");

    /* 回写失败：保留 chunk/恢复 kDirty/清 kWriteback/还 pin，返回错误。 */
    uint8_t pat[8];
    for (int i = 0; i < 8; ++i) pat[i] = static_cast<uint8_t>(0xE0 + i);
    check_i64(bdev_write(ino, 16, pat, 8), 8, "BH06: dirty again");
    const int fail_idx = fd.d.issued_cnt;   /* 下一次投出的片序号（0 基） */
    fd.d.set_fail(fail_idx, kblk::status::io_error, 0x2222);
    const uint64_t bytes_before = st.writeback_bytes;
    const int issued_before = fd.d.issued_cnt;
    const uint8_t old_backing_16 = fd.data[16];
    check(error_kurd(vfs_host_writeback_range(&ino->host, 0, fd.bytes)),
          "BH06: writeback failure propagates");
    check(fd.d.issued_cnt == issued_before + 1,
          "BH06: failed write attempted once");
    chunk* c0b = find_chunk(&ino->host, 0);
    check(c0b == c0, "BH06: failure keeps chunk in tree");
    check(c0b->has_flag(ummu::chunk_flags::kDirty),
          "BH06: failure restores kDirty");
    check(!c0b->has_flag(ummu::chunk_flags::kWriteback),
          "BH06: failure clears kWriteback");
    check_u64(c0b->pin_count, 0, "BH06: failure returns pin");
    bdev_get_stats(&st);
    check_u64(st.writeback_attempts, 2, "BH06: attempt 2");
    check_u64(st.writeback_failures, 1, "BH06: failure count 1");
    check_u64(st.writeback_pages, 1, "BH06: failure no page increment");
    check_u64(st.writeback_bytes, bytes_before,
              "BH06: failure no byte increment");
    check(fd.data[16] == old_backing_16,
          "BH06: failed write did not alter backing");

    /* 重试成功。 */
    check(!error_kurd(vfs_host_writeback_range(&ino->host, 0, fd.bytes)),
          "BH06: retry writeback ok");
    check(std::memcmp(fd.data.data() + 16, pat, 8) == 0,
          "BH06: retry writes new bytes");
    bdev_get_stats(&st);
    check_u64(st.writeback_pages, 2, "BH06: retry pages 2");
    check_u64(st.writeback_bytes, bytes_before + 4096,
              "BH06: retry bytes +4096");
    check_u64(st.writeback_failures, 1, "BH06: failures still 1");

    /* 回写期间并发新写：I/O 期间重脏不被成功收尾清掉（B-H06/R-B4）。 */
    struct redirty_ctx {
        content_host_t* host;
        chunk* c;
    };
    auto redirty_hook = [](void* ctx, int) {
        redirty_ctx* r = static_cast<redirty_ctx*>(ctx);
        spinlock_interrupt_about_guard g(r->host->lock);
        r->c->add_flag(ummu::chunk_flags::kDirty);
    };
    uint8_t cpat[4] = {0xaa, 0xbb, 0xcc, 0xdd};
    check_i64(bdev_write(ino, 8, cpat, 4), 4, "BH06: dirty for concurrent");
    chunk* cc = find_chunk(&ino->host, 0);
    check(cc != nullptr && cc->has_flag(ummu::chunk_flags::kDirty),
          "BH06: concurrent chunk dirty");
    redirty_ctx rc{&ino->host, cc};
    fd.d.settle_hook = redirty_hook;
    fd.d.settle_hook_ctx = &rc;
    check(!error_kurd(vfs_host_writeback_range(&ino->host, 0, fd.bytes)),
          "BH06: writeback with concurrent redirty succeeds");
    fd.d.settle_hook = nullptr;
    fd.d.settle_hook_ctx = nullptr;
    check(cc->has_flag(ummu::chunk_flags::kDirty),
          "BH06: I/O-time new dirty preserved");
    check(!cc->has_flag(ummu::chunk_flags::kWriteback) &&
              cc->pin_count == 0,
          "BH06: concurrent redirty still clears writeback/pin");
    check(!error_kurd(vfs_host_writeback_range(&ino->host, 0, fd.bytes)),
          "BH06: follow-up writeback clears new dirty");
    check(!cc->has_flag(ummu::chunk_flags::kDirty),
          "BH06: follow-up leaves chunk clean");

    /* ── B-H07 evict：干净页丢弃 / 重读一致 ── */
    check_i64(bdev_read(ino, 2 * kPage, page, kPage), kPage,
              "BH07: load clean page2");
    check(find_chunk(&ino->host, 2 * kPage) != nullptr,
          "BH07: page2 resident before evict");
    const int frames_before_evict = g_host_fpa_frames_outstanding;
    check(!error_kurd(vfs_host_evict_chunk(&ino->host, 2 * kPage)),
          "BH07: clean evict ok");
    check(find_chunk(&ino->host, 2 * kPage) == nullptr,
          "BH07: clean evict removes chunk");
    check(g_host_fpa_frames_outstanding == frames_before_evict - 1,
          "BH07: clean evict frees frame");
    check_i64(bdev_read(ino, 2 * kPage, page, kPage), kPage,
              "BH07: refault after evict ok");
    check(std::memcmp(page, fd.data.data() + 2 * kPage, kPage) == 0,
          "BH07: refault content matches backing");

    /* 脏页 evict：先 sync 成功再丢弃。 */
    uint8_t dpat[4] = {1, 2, 3, 4};
    check_i64(bdev_write(ino, 2 * kPage + 32, dpat, 4), 4,
              "BH07: dirty page2");
    const int frames_before_dirty_evict = g_host_fpa_frames_outstanding;
    check(!error_kurd(vfs_host_evict_chunk(&ino->host, 2 * kPage)),
          "BH07: dirty evict ok");
    check(find_chunk(&ino->host, 2 * kPage) == nullptr,
          "BH07: dirty evict removes chunk after sync");
    check(std::memcmp(fd.data.data() + 2 * kPage + 32, dpat, 4) == 0,
          "BH07: dirty evict wrote data");
    check(g_host_fpa_frames_outstanding == frames_before_dirty_evict - 1,
          "BH07: dirty evict frees frame");

    /* ops->evict 直接调用（干净页；先 load 后 unpin）。 */
    KURD_t lk{};
    chunk* c3 = ino->host.ops->chunk_load_or_found(&ino->host, 3 * kPage, &lk);
    check(c3 != nullptr && !error_kurd(lk), "BH07: load page3 for ops evict");
    ummu_chunk_put(&ino->host, c3, 0);
    const int frames_before_direct = g_host_fpa_frames_outstanding;
    bdev_get_stats(&st);
    const uint64_t ev0 = st.evict_attempts;
    const uint64_t evfail0 = st.evict_failures;
    check(!error_kurd(ino->host.ops->evict(&ino->host, 3 * kPage, c3)),
          "BH07: host.ops->evict clean ok");
    check(find_chunk(&ino->host, 3 * kPage) == nullptr,
          "BH07: ops evict removes chunk");
    check(g_host_fpa_frames_outstanding == frames_before_direct - 1,
          "BH07: ops evict frees frame");
    bdev_get_stats(&st);
    check_u64(st.evict_attempts, ev0 + 1, "BH07: evict attempt counted");
    check_u64(st.evict_failures, evfail0, "BH07: clean evict no failure");

    /* busy（pin_count>0）拒绝且不改树/帧；direct ops evict 计失败。 */
    KURD_t lk2{};
    chunk* c4 = ino->host.ops->chunk_load_or_found(&ino->host, 4 * kPage, &lk2);
    check(c4 != nullptr && !error_kurd(lk2), "BH07: pin page4");
    check(c4 && c4->pin_count == 1, "BH07: page4 pinned");
    check(error_kurd(vfs_host_evict_chunk(&ino->host, 4 * kPage)),
          "BH07: pinned evict rejected");
    check(find_chunk(&ino->host, 4 * kPage) == c4,
          "BH07: busy reject keeps chunk");
    check(error_kurd(ino->host.ops->evict(&ino->host, 4 * kPage, c4)),
          "BH07: direct ops evict busy rejected");
    bdev_get_stats(&st);
    check_u64(st.evict_failures, evfail0 + 1,
              "BH07: evict failure counted on busy reject");
    ummu_chunk_put(&ino->host, c4, 0);
    check(!error_kurd(vfs_host_evict_chunk(&ino->host, 4 * kPage)),
          "BH07: evict after unpin ok");
    check(find_chunk(&ino->host, 4 * kPage) == nullptr,
          "BH07: unpinned chunk evicted");

    /* 脏页 evict 失败：不丢帧、dirty 恢复；重试成功才丢。 */
    check_i64(bdev_read(ino, 5 * kPage, page, kPage), kPage,
              "BH07: load page5");
    uint8_t p5[8] = {9, 8, 7, 6, 5, 4, 3, 2};
    check_i64(bdev_write(ino, 5 * kPage, p5, 8), 8, "BH07: dirty page5");
    const int fail_ev = fd.d.issued_cnt;
    fd.d.set_fail(fail_ev, kblk::status::io_error, 0x3333);
    const int frames_p5 = g_host_fpa_frames_outstanding;
    check(error_kurd(vfs_host_evict_chunk(&ino->host, 5 * kPage)),
          "BH07: dirty evict failure returns error");
    chunk* c5 = find_chunk(&ino->host, 5 * kPage);
    check(c5 != nullptr, "BH07: failure keeps chunk in tree");
    check(c5 != nullptr && c5->has_flag(ummu::chunk_flags::kDirty),
          "BH07: failure restores kDirty");
    check(c5 != nullptr && !c5->has_flag(ummu::chunk_flags::kWriteback) &&
              c5->pin_count == 0,
          "BH07: failure clears writeback/pin");
    check(g_host_fpa_frames_outstanding == frames_p5,
          "BH07: failure does not free frame");
    check(!error_kurd(vfs_host_evict_chunk(&ino->host, 5 * kPage)),
          "BH07: dirty evict retry ok");
    check(find_chunk(&ino->host, 5 * kPage) == nullptr,
          "BH07: retry evicts chunk");
    check(std::memcmp(fd.data.data() + 5 * kPage, p5, 8) == 0,
          "BH07: retry evict writes data");
    check(g_host_fpa_frames_outstanding == frames_p5 - 1,
          "BH07: retry frees frame");

    vfs_inode_put(ino);
    check_i64(bdev_unregister(rdev), 0, "BH06/07: unregister clean");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "BH06/07: frame balance");
}

/* ══════════════════════════════════════════════════════════════════════
 * B-H09 / B-H10：fsync/release/ioctl/fstat
 * ══════════════════════════════════════════════════════════════════════ */
void test_bh09_bh10_fsync_ioctl_fstat()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    bdev_stats_reset();

    fake_disk_ctx fd{};
    fd.setup(4096, 32, /*flush_supported=*/true, 0xa1);
    uint32_t rdev = 0;
    check(register_ok(fd, "ops0", nullptr, &rdev), "BH09: register");
    inode_t* ino = nullptr;
    check_i64(bdev_lookup_inode(rdev, &ino), 0, "BH09: lookup");

    inode_t node{};
    init_node_inode(&node, rdev);
    file_t* f = nullptr;
    check_i64(bdev_open_node(&node, O_RDWR, &f), 0, "BH09: open node");
    check(f != nullptr && f->f_inode == ino && f->f_op == bdev_file_ops(),
          "BH09: open uses bdev inode/fops");
    check(f != nullptr && f->f_flags == O_RDWR, "BH09: flags preserved");

    file_t* f_trunc = nullptr;
    check_i64(bdev_open_node(&node, O_RDWR | O_TRUNC, &f_trunc),
              -static_cast<int>(EINVAL_V), "BH09: O_TRUNC rejected -EINVAL");
    check(f_trunc == nullptr, "BH09: O_TRUNC out null");

    inode_t bad_node{};
    init_node_inode(&bad_node, bdev_make_rdev(0xFFFFEu));
    file_t* f_bad = nullptr;
    check_i64(bdev_open_node(&bad_node, O_RDONLY, &f_bad),
              -static_cast<int>(ENODEV_V), "BH09: unregistered node -ENODEV");
    check(f_bad == nullptr, "BH09: failed open out null");

    /* fstat 字段。 */
    sparrow_stat st{};
    check_i64(vfs_fstat(f, &st), 0, "BH10: vfs_fstat bdev");
    check((st.st_mode & S_IFMT) == S_IFBLK, "BH10: st_mode S_IFBLK");
    check_u64(st.st_rdev, rdev, "BH10: st_rdev == rdev");
    check_i64(st.st_size, static_cast<int64_t>(fd.bytes), "BH10: st_size cap");
    check_i64(st.st_blksize, 4096, "BH10: st_blksize lbs");
    check(st.st_dev != 0 && st.st_dev == ino->i_sb->s_dev,
          "BH10: st_dev from bdevfs sb");

    /* ioctl 白名单。 */
    int32_t out_lbs = 0;
    uint32_t out_len = 0;
    check_i64(f->f_op->ioctl(f, BDEV_IOCTL_BLKSSZGET, &out_lbs,
                             sizeof out_lbs, &out_len),
              0, "BH10: BLKSSZGET ok");
    check_i64(out_lbs, 4096, "BH10: BLKSSZGET lbs=4096");
    check_u64(out_len, 4, "BH10: BLKSSZGET out_len=4");

    uint64_t out_size = 0;
    out_len = 0;
    check_i64(f->f_op->ioctl(f, BDEV_IOCTL_BLKGETSIZE64, &out_size,
                             sizeof out_size, &out_len),
              0, "BH10: BLKGETSIZE64 ok");
    check_u64(out_size, fd.bytes, "BH10: BLKGETSIZE64 capacity bytes");
    check_u64(out_len, 8, "BH10: BLKGETSIZE64 out_len=8");

    out_len = 123;
    check_i64(f->f_op->ioctl(f, BDEV_IOCTL_BLKSSZGET, &out_lbs, 3, &out_len),
              -static_cast<int>(EINVAL_V), "BH10: BLKSSZGET short buf EINVAL");
    check_i64(f->f_op->ioctl(f, BDEV_IOCTL_BLKGETSIZE64, &out_size, 7,
                             &out_len),
              -static_cast<int>(EINVAL_V),
              "BH10: BLKGETSIZE64 short buf EINVAL");
    check_i64(f->f_op->ioctl(f, BDEV_IOCTL_BLKSSZGET, nullptr, 4, &out_len),
              -static_cast<int>(EINVAL_V), "BH10: null kbuf EINVAL");

    /* 未知 cmd（含旧 BLKGETSIZE / BLKPBSZGET / BLKRRPART）一律 -ENOTTY。 */
    const uint32_t old_blkgetsize = (0x12u << 8) | 96u;   /* _IO(0x12,96) */
    const uint32_t blkpbszget = 0x80081270u;               /* _IOR(0x12,112,int) */
    const uint32_t blkrrpart = (0x12u << 8) | 95u;
    check_i64(f->f_op->ioctl(f, old_blkgetsize, &out_lbs, 4, &out_len),
              -static_cast<int>(ENOTTY_V), "BH10: old BLKGETSIZE -ENOTTY");
    check_i64(f->f_op->ioctl(f, blkpbszget, &out_lbs, 4, &out_len),
              -static_cast<int>(ENOTTY_V), "BH10: BLKPBSZGET -ENOTTY");
    check_i64(f->f_op->ioctl(f, blkrrpart, &out_lbs, 4, &out_len),
              -static_cast<int>(ENOTTY_V), "BH10: BLKRRPART -ENOTTY");
    check_i64(f->f_op->ioctl(f, 0xdeadbeefu, nullptr, 0, nullptr),
              -static_cast<int>(ENOTTY_V), "BH10: unknown cmd -ENOTTY");

    /* fsync：脏页回写 + flush（支持时）。 */
    uint8_t page[kPage];
    for (int i = 0; i < static_cast<int>(kPage); ++i) {
        page[i] = static_cast<uint8_t>((i + 0x40) & 0xff);
    }
    check_i64(vfs_write(f, page, kPage), kPage, "BH09: write via VFS");
    check_u64(f->f_pos, kPage, "BH09: VFS advances f_pos");
    const int flush_before = fd.d.flush_seen;
    bdev_stats_t sbt{};
    check_i64(vfs_fsync(f), 0, "BH09: vfs_fsync ok");
    check(std::memcmp(fd.data.data(), page, kPage) == 0,
          "BH09: fsync writes dirty page");
    check_u64(fd.d.flush_seen, static_cast<uint64_t>(flush_before + 1),
              "BH09: fsync calls flush when supported");
    bdev_get_stats(&sbt);
    check_u64(sbt.fsync_calls, 1, "BH09: fsync_calls 1");

    /* LBS=512 设备的 st_blksize=512 已在 BH03 覆盖；这里再测 BLKSSZGET 512。 */
    /* fsync 无 flush 支持不报错，且不投 flush 片。 */
    fake_disk_ctx fno{};
    fno.setup(4096, 16, /*flush_supported=*/false, 0xa2);
    uint32_t rdev_no = 0;
    check(register_ok(fno, "ops_noflush", nullptr, &rdev_no),
          "BH09: register no-flush");
    inode_t node_no{};
    init_node_inode(&node_no, rdev_no);
    file_t* fno_file = nullptr;
    check_i64(bdev_open_node(&node_no, O_RDWR, &fno_file), 0,
              "BH09: open no-flush");
    uint8_t nbuf[kPage];
    for (int i = 0; i < static_cast<int>(kPage); ++i) {
        nbuf[i] = static_cast<uint8_t>(0x20 + (i & 0x1f));
    }
    check_i64(vfs_write(fno_file, nbuf, kPage), kPage,
              "BH09: write no-flush");
    const int issued_before_no = fno.d.issued_cnt;
    check_i64(vfs_fsync(fno_file), 0, "BH09: fsync no-flush succeeds");
    check_u64(fno.d.flush_seen, 0, "BH09: no flush issued when unsupported");
    check(fno.d.issued_cnt == issued_before_no + 1,
          "BH09: only page writeback issued (no flush piece)");
    check(std::memcmp(fno.data.data(), nbuf, kPage) == 0,
          "BH09: no-flush fsync still writes page");

    /* release：最后引用关闭回调（直接验证 callback；dup/close 归 S3 接线）。 */
    uint8_t rpat[4] = {0x11, 0x22, 0x33, 0x44};
    check_i64(bdev_write(ino, 16, rpat, 4), 4, "BH09: dirty before release");
    const int flush_before_rel = fd.d.flush_seen;
    bdev_get_stats(&sbt);
    const uint64_t rel0 = sbt.release_calls;
    check_i64(f->f_op->release(f), 0, "BH09: release callback ok");
    check(std::memcmp(fd.data.data() + 16, rpat, 4) == 0,
          "BH09: release writes dirty page");
    check_u64(fd.d.flush_seen, static_cast<uint64_t>(flush_before_rel + 1),
              "BH09: release flushes when supported");
    bdev_get_stats(&sbt);
    check_u64(sbt.release_calls, rel0 + 1, "BH09: release_calls increments");

    /* release/fsync 无设备安全 no-op（非 bdev inode）。 */
    inode_t plain_ino{};
    file_t plain_file{};
    plain_file.f_inode = &plain_ino;
    check_i64(bdev_file_ops()->release(&plain_file), 0,
              "BH09: release non-bdev no-op success");
    check_i64(bdev_file_ops()->fsync(&plain_file),
              -static_cast<int>(EINVAL_V),
              "BH09: fsync non-bdev rejected cleanly");

    vfs_file_put(fno_file);
    check_i64(bdev_unregister(rdev_no), 0, "BH09: unregister no-flush");
    vfs_file_put(f);
    vfs_inode_put(ino);
    check_i64(bdev_unregister(rdev), 0, "BH09: unregister ops0");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "BH09/10: frame balance");
}

/* ══════════════════════════════════════════════════════════════════════
 * B-H11 / B-H12：flags 不变量 + 观测计数器（失败不误增、dirty 当前数）
 * ══════════════════════════════════════════════════════════════════════ */
void test_bh11_bh12_flags_stats()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    bdev_stats_reset();

    fake_disk_ctx fd{};
    fd.setup(4096, 16, true, 0xb1);
    uint32_t rdev = 0;
    check(register_ok(fd, "stats0", nullptr, &rdev), "BH12: register");
    inode_t* ino = nullptr;
    check_i64(bdev_lookup_inode(rdev, &ino), 0, "BH12: lookup");

    uint8_t buf[kPage];
    bdev_stats_t st{};
    check_i64(bdev_read(ino, 0, buf, kPage), kPage, "BH12: read page0");
    bdev_get_stats(&st);
    check_u64(st.load_requests, 1, "BH12: load_requests 1");
    check_u64(st.cache_hits, 0, "BH12: cache_hits 0");
    check_u64(st.cache_misses, 1, "BH12: cache_misses 1");
    check_u64(st.readpage_requests, 1, "BH12: readpage_requests 1");
    check_u64(st.readpage_failures, 0, "BH12: readpage_failures 0");
    check_u64(st.dirty_chunks, 0, "BH12: dirty_chunks 0");
    check_u64(st.registered_devices, 1, "BH12: registered_devices 1");

    check_i64(bdev_read(ino, 0, buf, kPage), kPage, "BH12: hit page0");
    bdev_get_stats(&st);
    check_u64(st.load_requests, 2, "BH12: load_requests 2");
    check_u64(st.cache_hits, 1, "BH12: cache_hits 1");
    check_u64(st.cache_misses, 1, "BH12: cache_misses still 1");

    /* 写脏 → dirty_chunks 当前数 + chunk flags 不变量（B-H11）。 */
    uint8_t wb[16];
    for (int i = 0; i < 16; ++i) wb[i] = static_cast<uint8_t>(i + 1);
    check_i64(bdev_write(ino, 32, wb, 16), 16, "BH12: write dirty");
    bdev_get_stats(&st);
    check_u64(st.dirty_chunks, 1, "BH12: dirty_chunks 1");
    chunk* c = find_chunk(&ino->host, 0);
    check(c != nullptr, "BH11: chunk exists");
    check(c != nullptr &&
              (c->flags() & ummu::chunk_flags::kReservedMask) == 0,
          "BH11: flags reserved bits 5..11 zero (no kLocked)");
    check(c != nullptr && (c->raw_meta >> 24) == 0,
          "BH11: raw_meta reserved [24:63] zero");
    check(c != nullptr && c->order() == 0, "BH11: order 0 intact");
    check(c != nullptr && c->state() == ummu::chunk_state::resident,
          "BH11: state resident intact");
    check(c != nullptr && c->has_flag(ummu::chunk_flags::kDirty) &&
              c->has_flag(ummu::chunk_flags::kUptodate) &&
              c->has_flag(ummu::chunk_flags::kAccessed),
          "BH11: expected flags set (dirty/uptodate/accessed)");
    check(c != nullptr && !c->has_flag(ummu::chunk_flags::kWriteback) &&
              !c->has_flag(ummu::chunk_flags::kDetached),
          "BH11: writeback/detached not set");

    /* fsync 成功计数。 */
    inode_t node{};
    init_node_inode(&node, rdev);
    file_t* f = nullptr;
    check_i64(bdev_open_node(&node, O_RDWR, &f), 0, "BH12: open");
    check_i64(vfs_fsync(f), 0, "BH12: fsync ok");
    bdev_get_stats(&st);
    check_u64(st.fsync_calls, 1, "BH12: fsync_calls 1");
    check_u64(st.writeback_attempts, 1, "BH12: writeback_attempts 1");
    check_u64(st.writeback_pages, 1, "BH12: writeback_pages 1");
    check_u64(st.writeback_bytes, 4096, "BH12: writeback_bytes 4096");
    check_u64(st.writeback_failures, 0, "BH12: writeback_failures 0");
    check_u64(st.dirty_chunks, 0, "BH12: dirty_chunks 0 after fsync");

    /* 回写失败计数，成功后失败数保留、成功计数不误增。 */
    uint8_t wb2[8] = {0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98};
    check_i64(bdev_write(ino, 64, wb2, 8), 8, "BH12: dirty again");
    fd.d.set_fail(fd.d.issued_cnt, kblk::status::io_error, 0x4444);
    check_i64(vfs_fsync(f), -static_cast<int>(EIO_V),
              "BH12: fsync failure returns -EIO");
    bdev_get_stats(&st);
    check_u64(st.fsync_calls, 2, "BH12: fsync_calls 2");
    check_u64(st.writeback_attempts, 2, "BH12: writeback_attempts 2");
    check_u64(st.writeback_pages, 1, "BH12: failure no page increment");
    check_u64(st.writeback_bytes, 4096, "BH12: failure no bytes increment");
    check_u64(st.writeback_failures, 1, "BH12: writeback_failures 1");
    check_u64(st.dirty_chunks, 1, "BH12: dirty restored after failure");
    check_i64(vfs_fsync(f), 0, "BH12: fsync retry ok");
    bdev_get_stats(&st);
    check_u64(st.fsync_calls, 3, "BH12: fsync_calls 3");
    check_u64(st.writeback_pages, 2, "BH12: retry pages 2");
    check_u64(st.writeback_bytes, 8192, "BH12: retry bytes 8192");
    check_u64(st.writeback_failures, 1, "BH12: failures still 1");
    check_u64(st.dirty_chunks, 0, "BH12: dirty 0 after retry");

    /* release 计数；msync note 计数；evict 失败/成功计数已由 BH07 覆盖。 */
    check_i64(f->f_op->release(f), 0, "BH12: release ok");
    bdev_stats_note_msync();
    bdev_get_stats(&st);
    check_u64(st.release_calls, 1, "BH12: release_calls 1");
    check_u64(st.msync_calls, 1, "BH12: msync_calls 1");

    /* reset 清零操作计数，但设备表仍在。 */
    bdev_stats_reset();
    bdev_get_stats(&st);
    check_u64(st.load_requests, 0, "BH12: reset load_requests");
    check_u64(st.writeback_pages, 0, "BH12: reset writeback_pages");
    check_u64(st.writeback_failures, 0, "BH12: reset writeback_failures");
    check_u64(st.fsync_calls, 0, "BH12: reset fsync_calls");
    check_u64(st.release_calls, 0, "BH12: reset release_calls");
    check_u64(st.msync_calls, 0, "BH12: reset msync_calls");
    check_u64(st.registered_devices, 1, "BH12: reset keeps device table");

    vfs_file_put(f);
    vfs_inode_put(ino);
    check_i64(bdev_unregister(rdev), 0, "BH12: unregister");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "BH11/12: frame balance");
}

} // namespace

int main()
{
    KURD_t ik{};
    check(!error_kurd(ummu_init(ik)), "init: ummu_init");
    check(!error_kurd(ummu_tree_registry_init(64, ik)),
          "init: tree registry");
    inode_hash_init(64);
    ummu_anon_max_order_set(0);
    host_fake_as_reset();

    /* 编译期布局约定（同 inode.h / bdev.h static_assert 的运行时复核）。 */
    check(offsetof(inode_t, host) == 0, "layout: inode.host offset 0");
    check(offsetof(inode_t, tree) == sizeof(content_host_t),
          "layout: inode.tree follows host");
    check(offsetof(bdev_inode_t, inode) == 0,
          "layout: bdev_inode.inode offset 0");

    test_bh01_register_lookup_lifecycle();
    test_bh02_fault_hit_readpage_fail();
    test_bh03_rmw_bounds_lbs();
    test_bh04_bh08_mark_and_writeback_range();
    test_bh06_bh07_writeback_evict();
    test_bh09_bh10_fsync_ioctl_fstat();
    test_bh11_bh12_flags_stats();

    std::printf("##BDEV_HOST_RESULT## pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
