// bdev_nvme_fixture_host_test.cpp — 0.2.2.5 S4 分区窗口注册 + /dev 命名 helper 宿主验收
//
// 覆盖（不依赖真实 NVMe；fake_gendisk 模拟同一控制器多 NS/分区）：
//   · bdev_nodes helper：/dev/<name>、<name>p<z>、GPT 闭区间→窗口换算边界；
//   · bdev_register_window：同一 gendisk 整盘 + 多分区独立 entry/rdev/minor，
//     整盘与窗口重复登记冲突、越界窗口拒绝；LBS=8K 拒绝；
//   · 同一控制器多 NS（多父 gendisk）rdev/minor 唯一且注册顺序变化后稳定；
//   · pin/unpin 配对（每个 entry 一次），busy unregister 保持 link/pin，
//     全部注销后导出 gendisk 链摘除、pin 归零、FPA 帧平衡；
//   · bdev_unregister_disk 一次摘除整盘+全部分区；busy 时保留并返回错误；
//   · bdev_get_stats 计数变化（readpage/load/cache hit/miss/writeback/fsync/
//     dirty chunk/registered_devices/reset 保留设备表）。

#include "fs/bdev/bdev.h"
#include "fs/bdev/bdev_nodes.h"
#include "block_device.hpp"
#include "kblk_fake_disk.h"

#include "ummu/ummu.h"
#include "ummu/chunk.h"
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"
#include "vfs/vfs.h"
#include "abi/usercall_abi.h"
#include "Scheduler/sleep_sync.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

namespace {
std::mutex g_rw_registry_lock;
std::unordered_map<const krwlock*, std::shared_mutex*> g_rw_registry;
std::shared_mutex& rw_of(const krwlock* k) {
    std::lock_guard<std::mutex> g(g_rw_registry_lock);
    auto it = g_rw_registry.find(k);
    if (it != g_rw_registry.end()) return *it->second;
    auto* m = new std::shared_mutex();
    g_rw_registry.emplace(k, m);
    return *m;
}
std::mutex g_mx_registry_lock;
std::unordered_map<const kmutex*, std::mutex*> g_mx_registry;
std::mutex& mx_of(const kmutex* k) {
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
extern void host_fake_as_reset();

namespace {

constexpr uint64_t kPage = 4096;
int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* what)
{
    if (ok) ++g_pass;
    else { ++g_fail; std::printf("##BDEV_NVME_FIXTURE_FAIL## %s\n", what); }
}
void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) ++g_pass;
    else {
        ++g_fail;
        std::printf("##BDEV_NVME_FIXTURE_FAIL## %s: got=%llu want=%llu\n", what,
                    (unsigned long long)got, (unsigned long long)want);
    }
}
void check_i64(int64_t got, int64_t want, const char* what)
{
    if (got == want) ++g_pass;
    else {
        ++g_fail;
        std::printf("##BDEV_NVME_FIXTURE_FAIL## %s: got=%lld want=%lld\n", what,
                    (long long)got, (long long)want);
    }
}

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
        d.lim.max_hw_bytes = 1u << 20;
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
    if (p == nullptr || !p->allow) return false;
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

/* ── 1. 纯 helper：命名 / GPT 窗口范围 ── */
void test_nodes_helpers()
{
    char path[64];
    check(bdev_devnode_path("nvme0n1", path, sizeof(path)) == 0,
          "helper: devnode path ok");
    check(std::strcmp(path, "/dev/nvme0n1") == 0,
          "helper: devnode path text");
    check(bdev_devnode_path("", path, sizeof(path)) == -1,
          "helper: empty dev name rejected");
    check(bdev_devnode_path("a/b", path, sizeof(path)) == -1,
          "helper: slash dev name rejected");
    check(bdev_devnode_path("nvme0n1", path, 8) == -1,
          "helper: devnode truncation rejected");

    char pn[64];
    check(bdev_partition_name("nvme0n1", 1, pn, sizeof(pn)) == 0 &&
              std::strcmp(pn, "nvme0n1p1") == 0,
          "helper: partition name p1");
    check(bdev_partition_name("nvme0n1", 16, pn, sizeof(pn)) == 0 &&
              std::strcmp(pn, "nvme0n1p16") == 0,
          "helper: partition name p16");
    check(bdev_partition_name("nvme0n1", 0, pn, sizeof(pn)) == -1,
          "helper: partition index 0 rejected");
    check(bdev_partition_name("nvme0n1", 1, pn, 4) == -1,
          "helper: partition name truncation rejected");

    bdev_part_span_t sp{};
    check(bdev_gpt_partition_span(100, 34, 66, 1, &sp) &&
              sp.index == 1 && sp.start_lba == 34 && sp.nr_lbas == 33,
          "helper: GPT span inclusive [34,66] -> start34 nr33");
    check(bdev_gpt_partition_span(100, 0, 99, 2, &sp) &&
              sp.nr_lbas == 100,
          "helper: GPT span full disk");
    check(!bdev_gpt_partition_span(100, 50, 49, 1, &sp),
          "helper: GPT span reversed rejected");
    check(!bdev_gpt_partition_span(100, 34, 100, 1, &sp),
          "helper: GPT span last==capacity rejected");
    check(!bdev_gpt_partition_span(0, 0, 0, 1, &sp),
          "helper: GPT span zero capacity rejected");
    check(!bdev_gpt_partition_span(100, 0, 10, 0, &sp),
          "helper: GPT span index 0 rejected");
    check(!bdev_gpt_partition_span(100, 0, 10, 1, nullptr),
          "helper: GPT span null out rejected");
}

/* ── 2. 同一 gendisk 整盘 + 分区窗口注册 / 链 / pin 配对 ── */
void test_window_registration_lifecycle()
{
    const int frames0 = g_host_fpa_frames_outstanding;

    fake_disk_ctx fd{};
    fd.setup(512, 256, true, 0x31); /* 128 KiB, 256 x 512B */
    pin_ctx pc{};
    bdev_pin_ops pops = make_pin_ops(&pc);

    uint32_t rdev_whole = 0, rdev_p1 = 0, rdev_p2 = 0;
    check(!error_kurd(bdev_register(&fd.d, "nvme0n1", &pops, &rdev_whole)),
          "win: register whole ok");
    check_u64(pc.pins, 1, "win: whole pin 1");
    check(fd.d.disk_link.linked, "win: whole links gendisk");
    check_u64(bdev_exported_disk_count(), 1, "win: exported count 1");

    check(!error_kurd(bdev_register_window(&fd.d, 34, 33, "nvme0n1p1",
                                           &pops, &rdev_p1)),
          "win: register p1 ok");
    check(!error_kurd(bdev_register_window(&fd.d, 100, 50, "nvme0n1p2",
                                           &pops, &rdev_p2)),
          "win: register p2 ok");
    check_u64(pc.pins, 3, "win: each entry pins once");
    check(rdev_whole != rdev_p1 && rdev_p1 != rdev_p2 &&
              rdev_whole != rdev_p2,
          "win: rdevs unique");
    check(bdev_decode_major(rdev_whole) == BDEV_MAJOR &&
              bdev_decode_major(rdev_p1) == BDEV_MAJOR &&
              bdev_decode_major(rdev_p2) == BDEV_MAJOR,
          "win: major frozen BDEV_MAJOR");
    const uint32_t m_whole = bdev_decode_minor(rdev_whole);
    const uint32_t m_p1 = bdev_decode_minor(rdev_p1);
    const uint32_t m_p2 = bdev_decode_minor(rdev_p2);
    check(m_whole != m_p1 && m_p1 != m_p2 && m_whole != m_p2,
          "win: minors unique");
    check_u64(bdev_exported_disk_count(), 1,
              "win: multiple entries same gendisk link disk once");

    /* 每个 entry 解析到独立 bdev inode；窗口容量/LBS 正确；重复 lookup 同 inode。 */
    inode_t* iw1 = nullptr;
    inode_t* iw2 = nullptr;
    inode_t* i1 = nullptr;
    inode_t* i1b = nullptr;
    inode_t* i2 = nullptr;
    check_i64(bdev_lookup_inode(rdev_whole, &iw1), 0, "win: lookup whole");
    check_i64(bdev_lookup_inode(rdev_whole, &iw2), 0, "win: lookup whole 2");
    check_i64(bdev_lookup_inode(rdev_p1, &i1), 0, "win: lookup p1");
    check_i64(bdev_lookup_inode(rdev_p1, &i1b), 0, "win: lookup p1 again");
    check_i64(bdev_lookup_inode(rdev_p2, &i2), 0, "win: lookup p2");
    check(iw1 != nullptr && iw1 == iw2, "win: whole shared inode stable");
    check(i1 != nullptr && i1 == i1b, "win: p1 shared inode stable");
    check(iw1 != i1 && i1 != i2 && iw1 != i2,
          "win: whole/p1/p2 distinct bdev inodes");
    if (iw1) {
        check_u64(iw1->i_size, fd.bytes, "win: whole size = full capacity bytes");
        check_u64(iw1->i_blksize, 512, "win: whole blksize = lbs");
        check_u64(iw1->i_rdev, rdev_whole, "win: whole i_rdev frozen");
        check_u64(iw1->i_mode & S_IFMT, S_IFBLK, "win: whole S_IFBLK");
    }
    if (i1) {
        check_u64(i1->i_size, 33ull * 512ull, "win: p1 size = 33*512");
        check_u64(i1->i_blksize, 512, "win: p1 blksize = lbs");
        check_u64(i1->i_rdev, rdev_p1, "win: p1 i_rdev frozen");
    }
    if (i2) {
        check_u64(i2->i_size, 50ull * 512ull, "win: p2 size = 50*512");
        check_u64(i2->i_rdev, rdev_p2, "win: p2 i_rdev frozen");
    }

    /* 重复窗口 / 越界窗口 / 非法 LBS 拒绝且不增 pin。 */
    const int pins_before = pc.pins;
    uint32_t bad = 0;
    check(error_kurd(bdev_register_window(&fd.d, 34, 33, "dup",
                                          &pops, &bad)),
          "win: duplicate window rejected");
    check(error_kurd(bdev_register_window(&fd.d, 250, 10, "oob",
                                          &pops, &bad)),
          "win: out-of-range window rejected");
    check(error_kurd(bdev_register_window(&fd.d, 0, 0, "zero",
                                          &pops, &bad)),
          "win: zero-length window rejected");
    check(pc.pins == pins_before, "win: rejected registrations no pin");
    check_u64(bad, 0, "win: rejected registration out_rdev 0");

    fake_disk_ctx fd8{};
    fd8.setup(8192, 8, false, 0x44);
    check(error_kurd(bdev_register_window(&fd8.d, 1, 2, "bad8k",
                                          &pops, &bad)),
          "win: LBS 8K window rejected");
    check(pc.pins == pins_before, "win: LBS reject no pin");
    check(!fd8.d.disk_link.linked, "win: LBS reject not linked");

    /* busy unregister：额外 inode 引用阻止注销，link/pin/entry 保留。 */
    check_i64(bdev_unregister(rdev_p1), -static_cast<int>(EBUSY_V),
              "win: p1 busy while lookup ref held");
    check(fd.d.disk_link.linked, "win: busy keeps gendisk link");
    check_u64(bdev_exported_disk_count(), 1, "win: busy keeps export count");
    check_u64(pc.unpins, 0, "win: busy no unpin");

    /* 释放查询引用后逐个注销：pin/unpin 配对，父其余 entry 仍在时链不摘。 */
    if (iw1) vfs_inode_put(iw1);
    if (iw2) vfs_inode_put(iw2);
    if (i1b) vfs_inode_put(i1b);
    if (i1) vfs_inode_put(i1);

    check_i64(bdev_unregister(rdev_p1), 0, "win: unregister p1 clean");
    check_u64(pc.unpins, 1, "win: p1 unpin once");
    check(fd.d.disk_link.linked, "win: disk link kept (other entries)");
    check_u64(bdev_exported_disk_count(), 1, "win: exported still 1");

    if (i2) vfs_inode_put(i2);

    /* bdev_unregister_disk 一次摘除剩余 whole + p2，链摘除、pin 归零。 */
    check_i64(bdev_unregister_disk(&fd.d), 0,
              "win: unregister_disk removes whole+p2");
    check_u64(pc.unpins, 3, "win: all entries unpinned");
    check(pc.pins == pc.unpins, "win: pin/unpin balanced");
    check(!fd.d.disk_link.linked, "win: gendisk unlinked after last entry");
    check_u64(bdev_exported_disk_count(), 0, "win: exported count 0");
    check_i64(bdev_unregister_disk(&fd.d), 0,
              "win: unregister_disk idempotent empty");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "win: frame balance");
}

/* ── 3. 同一控制器多 NS：rdev/minor 唯一且后注册不改变已发号 ── */
void test_multi_ns_unique_stable()
{
    fake_disk_ctx ns0{}, ns1{};
    ns0.setup(4096, 32, true, 0x11);
    ns1.setup(4096, 64, true, 0x22);
    pin_ctx pc{};
    bdev_pin_ops pops = make_pin_ops(&pc);

    uint32_t r0 = 0, r0p = 0, r1 = 0, r1p = 0;
    check(!error_kurd(bdev_register(&ns0.d, "nvme0n1", &pops, &r0)),
          "multi: ns0 whole");
    check(!error_kurd(bdev_register_window(&ns0.d, 2, 10, "nvme0n1p1",
                                           &pops, &r0p)),
          "multi: ns0 p1");
    const uint32_t r0_snapshot = r0;
    const uint32_t r0p_snapshot = r0p;
    const uint32_t m0 = bdev_decode_minor(r0), m0p = bdev_decode_minor(r0p);

    check(!error_kurd(bdev_register(&ns1.d, "nvme0n2", &pops, &r1)),
          "multi: ns1 whole");
    check(!error_kurd(bdev_register_window(&ns1.d, 4, 20, "nvme0n2p1",
                                           &pops, &r1p)),
          "multi: ns1 p1");
    check_u64(r0, r0_snapshot, "multi: ns0 rdev stable after ns1 reg");
    check_u64(r0p, r0p_snapshot, "multi: ns0 p1 rdev stable after ns1 reg");
    const uint32_t minors[4] = {
        bdev_decode_minor(r0), bdev_decode_minor(r0p),
        bdev_decode_minor(r1), bdev_decode_minor(r1p)};
    check(minors[0] == m0 && minors[1] == m0p, "multi: ns0 minors stable");
    bool uniq = true;
    for (int i = 0; i < 4; ++i)
        for (int j = i + 1; j < 4; ++j)
            if (minors[i] == minors[j]) uniq = false;
    check(uniq, "multi: all 4 rdevs/minors unique");
    check(r0 != r0p && r0 != r1 && r0 != r1p && r0p != r1 && r0p != r1p &&
              r1 != r1p, "multi: all rdevs unique");
    check_u64(bdev_exported_disk_count(), 2,
              "multi: two parent gendisks exported");
    check_u64(pc.pins, 4, "multi: pin per entry");

    check_i64(bdev_unregister_disk(&ns0.d), 0, "multi: unregister ns0");
    check_u64(bdev_exported_disk_count(), 1,
              "multi: ns0 unlink leaves ns1 exported");
    check(ns1.d.disk_link.linked && !ns0.d.disk_link.linked,
          "multi: link state per gendisk");
    check_i64(bdev_unregister_disk(&ns1.d), 0, "multi: unregister ns1");
    check(pc.pins == pc.unpins, "multi: pins balanced");
    check_u64(bdev_exported_disk_count(), 0, "multi: export chain empty");
}

/* ── 4. 观测计数器随窗口 entry 读写/回写变化 ── */
void test_stats_changes()
{
    fake_disk_ctx fd{};
    fd.setup(4096, 16, true, 0x77);
    pin_ctx pc{};
    bdev_pin_ops pops = make_pin_ops(&pc);
    uint32_t rdev = 0, rpart = 0;
    check(!error_kurd(bdev_register(&fd.d, "nvme0n1", &pops, &rdev)),
          "stats: register whole");
    check(!error_kurd(bdev_register_window(&fd.d, 2, 6, "nvme0n1p1",
                                           &pops, &rpart)),
          "stats: register p1");
    bdev_stats_reset();

    inode_t* ino = nullptr;
    check_i64(bdev_lookup_inode(rpart, &ino), 0, "stats: lookup p1");
    if (ino == nullptr) return;

    uint8_t buf[kPage];
    check_i64(bdev_read(ino, 0, buf, kPage), kPage, "stats: read p1 page0");
    bdev_stats_t st{};
    bdev_get_stats(&st);
    check_u64(st.registered_devices, 2, "stats: registered_devices 2");
    check_u64(st.load_requests, 1, "stats: load_requests 1");
    check_u64(st.cache_misses, 1, "stats: cache_misses 1");
    check_u64(st.readpage_requests, 1, "stats: readpage_requests 1");
    check_u64(st.cache_hits, 0, "stats: cache_hits 0");

    check_i64(bdev_read(ino, 0, buf, kPage), kPage, "stats: read p1 page0 hit");
    bdev_get_stats(&st);
    check_u64(st.load_requests, 2, "stats: load_requests 2");
    check_u64(st.cache_hits, 1, "stats: cache_hits 1");
    check_u64(st.cache_misses, 1, "stats: cache_misses still 1");
    check_u64(st.readpage_requests, 1, "stats: readpage_requests still 1");

    uint8_t wb[16];
    for (int i = 0; i < 16; ++i) wb[i] = static_cast<uint8_t>(i + 5);
    check_i64(bdev_write(ino, 32, wb, 16), 16, "stats: write p1 dirty");
    bdev_get_stats(&st);
    check_u64(st.dirty_chunks, 1, "stats: dirty_chunks 1");

    inode_t node{};
    node.i_mode = static_cast<uint32_t>(S_IFBLK) | 0660u;
    node.i_rdev = rpart;
    node.i_nlink = 1;
    file_t* f = nullptr;
    check_i64(bdev_open_node(&node, O_RDWR, &f), 0, "stats: open p1");
    if (f != nullptr) {
        check_i64(vfs_fsync(f), 0, "stats: fsync p1");
        bdev_get_stats(&st);
        check_u64(st.fsync_calls, 1, "stats: fsync_calls 1");
        check_u64(st.writeback_attempts, 1, "stats: writeback_attempts 1");
        check_u64(st.writeback_pages, 1, "stats: writeback_pages 1");
        check_u64(st.writeback_bytes, kPage, "stats: writeback_bytes 4096");
        check_u64(st.writeback_failures, 0, "stats: writeback_failures 0");
        check_u64(st.dirty_chunks, 0, "stats: dirty_chunks 0 after fsync");
        check_i64(f->f_op->release(f), 0, "stats: release p1");
        bdev_get_stats(&st);
        check_u64(st.release_calls, 1, "stats: release_calls 1");
        vfs_file_put(f);
    }

    bdev_stats_reset();
    bdev_get_stats(&st);
    check_u64(st.load_requests, 0, "stats: reset clear load");
    check_u64(st.writeback_pages, 0, "stats: reset clear writeback pages");
    check_u64(st.dirty_chunks, 0, "stats: dirty computed live after reset");
    check_u64(st.registered_devices, 2, "stats: reset keeps devices");

    vfs_inode_put(ino);
    check_i64(bdev_unregister_disk(&fd.d), 0, "stats: cleanup unregister_disk");
    check(pc.pins == pc.unpins, "stats: pins balanced");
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

    test_nodes_helpers();
    test_window_registration_lifecycle();
    test_multi_ns_unique_stable();
    test_stats_changes();

    std::printf("##BDEV_NVME_FIXTURE_HOST## pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
