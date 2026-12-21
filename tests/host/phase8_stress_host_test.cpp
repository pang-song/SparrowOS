// phase8_stress_host_test.cpp — 0.2.3 阶段 8 硬化/压力验收（宿主）
//
// 覆盖：
//   · 混合压力多轮：anon(pure_mem) + tmpfs + bdev(clean/dirty) 同存，
//     默认碎片化多 interval swap 夹具；三类页各走 reclaim_policy（swapout /
//     writeback_drop），换出/丢弃→重读/换入校验和一致，Dirty/Writeback
//     回落，回收/换入路径零堆分配，每轮 swap_global_reconcile 对账；
//   · swap 槽耗尽边界：槽满后剩余页保持 RESIDENT、无半换出状态（无残留
//     latch/pin）、不丢帧/不杀进程语义、计数器零漂移；换入归还槽后回收
//     自动恢复；
//   · 被借用源页最后回收：普通页先换出，被借用源页在 budget 有余时才撤
//     alias PTE/TLB、归还 borrow_count 并换出；private 读回退播种校验和一致；
//   · 共享 tmpfs 多 AS + teardown 并发（确定性屏障）：回收持 AS 回收引用
//     暂停在 disable 钩子 → 另一岛置 dying/解绑/drain → 放行后安全完成，
//     alias/PTE 无悬空、swapout→重新 fault 校验和一致；
//   · kswapd 收缩周期接真实宿主 mem_wiring/swapin 的零堆分配 + 对账。

#include "fs/bdev/bdev.h"
#include "fs/tmpfs/tmpfs.h"
#include "fs/tmpfs/tmpfs_inode.h"
#include "fs/tmpfs/tmpfs_pages.h"
#include "vfs/vfs.h"
#include "vfs/open.h"
#include "vfs/private_file.h"
#include "vfs/inode.h"
#include "block_device.hpp"
#include "ummu/ummu.h"
#include "ummu/ensure.h"
#include "ummu/swap.hpp"
#include "ummu/kswapd.h"
#include "memory/FreePagesAllocator.h"
#include "memory/vm_pressure.h"
#include "memory/vm_stat.h"
#include "memory/main_phyaddr_access_window.h"
#include "memory/AddresSpace.h"
#include "abi/usercall_abi.h"
#include "Scheduler/process.h"
#include "Scheduler/kthread_abi.h"
#include "swap_fake_disk.h"
#include "swap_fragmented_fixture.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>

/* ── 零堆分配观测：覆盖全局 operator new/delete（宿主测试专用）── */
static std::atomic<uint64_t> g_heap_allocs{0};
void* operator new(size_t n)
{
    g_heap_allocs.fetch_add(1, std::memory_order_relaxed);
    void* p = std::malloc(n ? n : 1);
    if (p == nullptr) std::abort();
    return p;
}
void* operator new[](size_t n) { return ::operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }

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

extern "C" uint64_t tmpfs_frame_alloc()
{
    phyaddr_t pa = 0;
    if (FreePagesAllocator::alloc(4096, BUDDY_ALLOC_EXACT,
                                  page_state_t::user_file, &pa) < 0) {
        return 0;
    }
    return static_cast<uint64_t>(pa);
}
extern "C" void tmpfs_frame_free(uint64_t paddr)
{
    if (paddr != 0) {
        (void)FreePagesAllocator::free(static_cast<phyaddr_t>(paddr), 4096,
                                       /*exact=*/true);
    }
}
extern "C" void* tmpfs_frame_map(uint64_t paddr)
{
    return reinterpret_cast<void*>(static_cast<uintptr_t>(paddr));
}
extern "C" uint64_t tmpfs_time_us() { return 1234567; }

extern uint64_t main_window_vbase;
extern int g_host_fpa_frames_outstanding;
extern uint64_t g_host_fpa_free_calls;
extern uint64_t g_host_fpa_outstanding_bytes;
extern uint64_t g_host_fpa_bad_frees;
extern int g_host_fpa_fail_at;
extern int g_host_fpa_fail_rc;
extern uint64_t g_host_fpa_alloc_calls;
extern uint64_t g_host_fpa_free_pages;
extern uint64_t g_host_fpa_total_pages;
extern AddressSpace* host_fake_as_ptr();
extern AddressSpace* host_fake_as_new();
extern void host_fake_as_reset();
extern void host_fake_as_reset_state(AddressSpace* as);
extern uint64_t host_fake_as_pte_count();
extern uint64_t host_fake_as_pte_count_for(AddressSpace* as);
extern uint64_t g_host_fake_as_disable_calls;
extern uint64_t g_host_fake_as_invalidate_calls;
extern uint64_t g_host_fake_as_invalidate_pages;
extern void (*g_host_fake_as_disable_hook_as)(AddressSpace* as, uint64_t vpn,
                                              uint64_t npages);
extern void (*g_host_fake_as_invalidate_hook_as)(AddressSpace* as, uint64_t vpn,
                                                 uint64_t npages);

namespace {

constexpr uint64_t kPage = 4096;
alignas(4096) uint8_t g_disk_backing[1u << 20];

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* what)
{
    if (ok) ++g_pass;
    else {
        ++g_fail;
        std::printf("##PHASE8_STRESS_FAIL## %s\n", what);
    }
}

void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) ++g_pass;
    else {
        ++g_fail;
        std::printf("##PHASE8_STRESS_FAIL## %s: got=%llu want=%llu\n", what,
                    (unsigned long long)got, (unsigned long long)want);
    }
}

void check_i64(int64_t got, int64_t want, const char* what)
{
    if (got == want) ++g_pass;
    else {
        ++g_fail;
        std::printf("##PHASE8_STRESS_FAIL## %s: got=%lld want=%lld\n", what,
                    (long long)got, (long long)want);
    }
}

pgaccess make_prot(bool write = true)
{
    pgaccess p{};
    p.is_readable = 1;
    p.is_writeable = write ? 1 : 0;
    p.cache_strategy = WB;
    return p;
}

void fill_pattern(phyaddr_t pa, uint64_t bytes, uint8_t seed)
{
    uint8_t* p = reinterpret_cast<uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(pa)));
    for (uint64_t i = 0; i < bytes; ++i)
        p[i] = static_cast<uint8_t>(seed ^ (i & 0xFFu) ^
                                    static_cast<uint8_t>(i >> 8));
}

bool verify_pattern(phyaddr_t pa, uint64_t bytes, uint8_t seed)
{
    const uint8_t* p = reinterpret_cast<const uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(pa)));
    for (uint64_t i = 0; i < bytes; ++i) {
        const uint8_t want = static_cast<uint8_t>(
            seed ^ (i & 0xFFu) ^ static_cast<uint8_t>(i >> 8));
        if (p[i] != want) return false;
    }
    return true;
}

void fill_buf(uint8_t* b, uint64_t n, uint8_t seed)
{
    for (uint64_t i = 0; i < n; ++i)
        b[i] = static_cast<uint8_t>(seed ^ (i & 0xFFu) ^
                                    static_cast<uint8_t>(i >> 8));
}

bool verify_buf(const uint8_t* b, uint64_t n, uint8_t seed)
{
    for (uint64_t i = 0; i < n; ++i) {
        const uint8_t want = static_cast<uint8_t>(
            seed ^ (i & 0xFFu) ^ static_cast<uint8_t>(i >> 8));
        if (b[i] != want) return false;
    }
    return true;
}

struct swap_env {
    kblk_test::gated_fake_disk disk;
    kblk::block_device dev;
    swap_storage_t* st = nullptr;
    bool ok = false;
};

bool swap_env_init(swap_env& e, uint32_t pool = 32)
{
    std::memset(g_disk_backing, 0, sizeof(g_disk_backing));
    e.disk.cap = 2048;
    e.disk.lim = kblk::limits{};
    e.disk.lim.logical_block_size = 512;
    e.disk.lim.max_hw_bytes = 8192;
    e.disk.lim.dma_alignment = 4096;
    e.disk.lim.max_inflight = 16;
    e.disk.backing = g_disk_backing;
    e.disk.backing_bytes = sizeof(g_disk_backing);
    e.disk.open_gate();
    e.disk.reset_stats();
    if (e.disk.open_window(e.dev, 0, 2048, "swapfrag8") != kblk::status::ok)
        return false;
    Ktemplats::list_doubly<swap_interval_t> l;
    if (!swap_frag_fixture::build_intervals(e.dev, l)) return false;
    e.st = new swap_storage_t();
    if (e.st == nullptr) return false;
    e.ok = (e.st->swapon(l, pool) == 0);
    return e.ok;
}

void swap_env_cleanup(swap_env& e)
{
    if (e.st != nullptr) {
        if (e.st->is_active()) (void)e.st->swapoff();
        delete e.st;
        e.st = nullptr;
    }
    e.ok = false;
}

chunk* find_chunk(content_host_t* h, uint64_t off)
{
    spinlock_interrupt_about_guard g(h->lock);
    return content_host_tree(h)->pages.find(off);
}

void clear_accessed(content_host_t* h, uint64_t off)
{
    spinlock_interrupt_about_guard g(h->lock);
    chunk* c = content_host_tree(h)->pages.find(off);
    if (c) chunk_clear_accessed(c);
}

bool load_pinned(content_host_t* h, uint64_t off, chunk** out)
{
    if (out == nullptr) return false;
    *out = nullptr;
    return h->ops->chunk_load_or_found(h, off, out) == 0 && *out != nullptr;
}

bool check_reconcile(const char* tag)
{
    swap_reconcile_result rr{};
    const int rc = swap_global_reconcile(&rr);
    if (rc != 0 || !rr.ok) {
        std::printf("##PHASE8_STRESS_FAIL## %s reconcile rc=%d ok=%u "
                    "bcb=%u slots=%u counters=%u free=%llu bcb_free=%llu "
                    "swapped=%llu active=%u total=%llu vm_total=%llu "
                    "vm_free=%llu\n",
                    tag, rc, (unsigned)rr.ok, (unsigned)rr.bcb_valid,
                    (unsigned)rr.slots_ok, (unsigned)rr.counters_ok,
                    (unsigned long long)rr.free_slots_sum,
                    (unsigned long long)rr.bcb_free_slots_sum,
                    (unsigned long long)rr.swapped_chunks_sum,
                    (unsigned)rr.active_storages,
                    (unsigned long long)rr.total_slots,
                    (unsigned long long)rr.vm_swap_total_pages,
                    (unsigned long long)rr.vm_swap_free_pages);
        return false;
    }
    return true;
}

/* ── 1) 混合压力多轮：anon + tmpfs + bdev(clean/dirty) ── */
void test_mixed_pressure_rounds()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    vm_stat_reset_for_test();
    g_host_fpa_total_pages = 4096;
    g_host_fpa_free_pages = 2048;
    host_fake_as_reset();
    ummu_anon_max_order_set(0);

    swap_env se;
    check(swap_env_init(se), "mix: swapped fragmented env init");
    if (!se.ok) return;

    vfs_view_t* view = vfs_view_create();
    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 256, 64 };
    check(view != nullptr && vfs_mount_tmpfs(view, "/", &opts, &root) == 0,
          "mix: mount tmpfs");
    if (view == nullptr || root == nullptr) { swap_env_cleanup(se); return; }
    inode_t* root_ino = root->mnt_sb->s_root->d_inode;

    file_t* f = nullptr;
    check(vfs_open(view, {nullptr, "/mix"}, {O_CREAT | O_RDWR, 0644}, &f) == 0 &&
              f != nullptr,
          "mix: create tmpfs /mix");
    if (f == nullptr) { vfs_view_put(view); swap_env_cleanup(se); return; }
    inode_t* tino = f->f_inode;

    /* bdev 窗口在 gendisk 页 128..143（与碎片区间 0..84 不重叠）。 */
    const uint64_t bdev_start_lba = 128 * 8;
    const uint64_t bdev_pages = 8;
    uint32_t rdev = 0;
    check(bdev_register_window(&se.disk, bdev_start_lba, bdev_pages * 8,
                               "p8bdev", &rdev) == 0 && rdev != 0,
          "mix: bdev register window");
    inode_t* bino = nullptr;
    if (rdev != 0)
        check(bdev_lookup_inode(rdev, &bino) == 0 && bino != nullptr,
              "mix: bdev lookup inode");
    if (rdev == 0 || bino == nullptr) {
        vfs_file_put(f);
        root_ino->i_nlink = 0;
        (void)vfs_umount(view, root);
        vfs_view_put(view);
        swap_env_cleanup(se);
        return;
    }

    content_host_t* ah = nullptr;
    check(ummu_host_zero_create(4 * kPage, &ah) == 0 && ah != nullptr,
          "mix: anon host create");
    if (ah == nullptr) {
        vfs_inode_put(bino);
        (void)bdev_unregister(rdev);
        vfs_file_put(f);
        root_ino->i_nlink = 0;
        (void)vfs_umount(view, root);
        vfs_view_put(view);
        swap_env_cleanup(se);
        return;
    }

    static uint8_t wbuf[kPage];
    static uint8_t disk_sums[8];
    (void)disk_sums;
    constexpr uint32_t kRounds = 3;
    bool all_ok = true;

    for (uint32_t round = 0; round < kRounds && all_ok; ++round) {
        /* ── anon 4 页：重新写入模式并清访问位 ── */
        for (uint32_t i = 0; i < 4; ++i) {
            chunk* c = nullptr;
            if (!load_pinned(ah, i * kPage, &c)) { all_ok = false; break; }
            fill_pattern(c->real_address, kPage,
                         static_cast<uint8_t>(0x10 + round * 13 + i));
            ummu_chunk_put(ah, c, 0);
            clear_accessed(ah, i * kPage);
        }
        if (!all_ok) break;

        /* ── tmpfs 4 页：写入模式并清访问位 ── */
        for (uint32_t i = 0; i < 4; ++i) {
            fill_buf(wbuf, kPage,
                     static_cast<uint8_t>(0x50 + round * 11 + i));
            if (tmpfs_pages_write(tino, i * kPage, wbuf, kPage) !=
                static_cast<int64_t>(kPage)) {
                all_ok = false;
                break;
            }
            clear_accessed(&tino->host, i * kPage);
        }
        if (!all_ok) break;

        /* ── bdev 8 页：0..3 clean（盘背衬预置），4..7 dirty（页缓存写脏） ── */
        for (uint32_t i = 0; i < 4; ++i) {
            uint8_t* dp = g_disk_backing + bdev_start_lba * 512ull +
                          i * kPage;
            fill_buf(dp, kPage, static_cast<uint8_t>(0x80 + round * 7 + i));
        }
        for (uint32_t i = 0; i < 8; ++i) {
            chunk* c = nullptr;
            if (!load_pinned(&bino->host, i * kPage, &c)) {
                all_ok = false;
                break;
            }
            ummu_chunk_put(&bino->host, c, 0);
        }
        if (!all_ok) break;
        for (uint32_t i = 4; i < 8; ++i) {
            fill_buf(wbuf, kPage,
                     static_cast<uint8_t>(0xC0 + round * 5 + i));
            if (bdev_write(bino, i * kPage, wbuf, kPage) !=
                static_cast<int64_t>(kPage)) {
                all_ok = false;
                break;
            }
        }
        if (!all_ok) break;
        for (uint32_t i = 0; i < 8; ++i) clear_accessed(&bino->host, i * kPage);

        /* 混合同存：三类页都 RESIDENT（12 页 + bdev）。 */
        check(content_host_tree(ah)->pages.nr_entries() == 4,
              "mix: anon 4 resident before reclaim");
        check(content_host_tree(&tino->host)->pages.nr_entries() == 4,
              "mix: tmpfs 4 resident before reclaim");
        check(content_host_tree(&bino->host)->pages.nr_entries() == 8,
              "mix: bdev 8 resident before reclaim");

        vm_stat_snapshot v0{};
        vm_stat_snapshot_read(&v0);

        /* 三类宿主在同一轮内依次回收；全程零堆分配。 */
        const uint64_t heap0 = g_heap_allocs.load(std::memory_order_relaxed);
        content_mem_wiring_result ares{};
        content_mem_wiring_result tres{};
        content_mem_wiring_result bres{};
        const int arc = ah->ops->mem_wiring(ah, 4, &ares);
        const int trc = tino->host.ops->mem_wiring(&tino->host, 4, &tres);
        const int brc = bino->host.ops->mem_wiring(&bino->host, 8, &bres);
        const uint64_t heap1 = g_heap_allocs.load(std::memory_order_relaxed);

        check(arc == 0 && ares.reclaimed_pages == 4,
              "mix: anon swapout 4 pages");
        check(trc == 0 && tres.reclaimed_pages == 4,
              "mix: tmpfs swapout 4 pages");
        check(brc == 0 && bres.reclaimed_pages == 8,
              "mix: bdev clean/dirty drop 8 pages");
        check_u64(heap1, heap0, "mix: reclaim path zero heap alloc");

        check(content_host_tree(ah)->pages.nr_entries() == 4 &&
                  find_chunk(ah, 0) != nullptr &&
                  find_chunk(ah, 0)->state() == ummu::chunk_state::swapped,
              "mix: anon chunk SWAPPED kept in tree");
        check(content_host_tree(&tino->host)->pages.nr_entries() == 4 &&
                  find_chunk(&tino->host, 0) != nullptr &&
                  find_chunk(&tino->host, 0)->state() ==
                      ummu::chunk_state::swapped,
              "mix: tmpfs chunk SWAPPED kept in tree");
        check(content_host_tree(&bino->host)->pages.nr_entries() == 0,
              "mix: bdev pages dropped (not swapped)");
        check_u64(se.st->swapped_chunks(), 8,
                  "mix: storage swapped_chunks=8");
        check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
                  static_cast<uint64_t>(frames0),
                  "mix: all reclaim freed resident frames");

        vm_stat_snapshot v1{};
        vm_stat_snapshot_read(&v1);
        check_u64(v1.pswpout_pages - v0.pswpout_pages, 8,
                  "mix: pswpout delta 8");
        check_u64(v1.kswapd_steal_pages - v0.kswapd_steal_pages, 16,
                  "mix: kswapd_steal delta 16 (8 swap + 8 drop)");
        check_u64(v1.swap_free_pages, swap_frag_fixture::total_pages() - 1 - 8,
                  "mix: SwapFree reduced by 8 slots");
        check_u64(v1.dirty_pages, 0, "mix: Dirty returned 0 after drop");
        check_u64(v1.writeback_pages, 0, "mix: Writeback 0");
        check(check_reconcile("mix/after-reclaim"),
              "mix: reconcile ok after reclaim");

        /* bdev 盘背衬：clean 0..3 未改；dirty 4..7 已写回。 */
        bool disk_ok = true;
        for (uint32_t i = 0; i < 4; ++i) {
            const uint8_t* dp = g_disk_backing + bdev_start_lba * 512ull +
                                i * kPage;
            if (!verify_buf(dp, kPage,
                            static_cast<uint8_t>(0x80 + round * 7 + i)))
                disk_ok = false;
        }
        for (uint32_t i = 4; i < 8; ++i) {
            const uint8_t* dp = g_disk_backing + bdev_start_lba * 512ull +
                                i * kPage;
            if (!verify_buf(dp, kPage,
                            static_cast<uint8_t>(0xC0 + round * 5 + i)))
                disk_ok = false;
        }
        check(disk_ok, "mix: dirty sync wrote back to block backing");

        /* 换入/重读：anon/tmpfs 走被动换入（零分配）；bdev 从 kblk 重读。 */
        for (uint32_t i = 0; i < 4 && all_ok; ++i) {
            const uint8_t seed = static_cast<uint8_t>(0x10 + round * 13 + i);
            const uint64_t h0 = g_heap_allocs.load(std::memory_order_relaxed);
            chunk* c = nullptr;
            if (!load_pinned(ah, i * kPage, &c)) { all_ok = false; break; }
            ummu_chunk_put(ah, c, 0);
            const uint64_t h1 = g_heap_allocs.load(std::memory_order_relaxed);
            if (!c || !verify_pattern(c->real_address, kPage, seed)) {
                all_ok = false;
                break;
            }
            check_u64(h1, h0, "mix: anon passive swapin zero heap alloc");
        }
        for (uint32_t i = 0; i < 4 && all_ok; ++i) {
            const uint8_t seed = static_cast<uint8_t>(0x50 + round * 11 + i);
            const uint64_t h0 = g_heap_allocs.load(std::memory_order_relaxed);
            chunk* c = nullptr;
            if (!load_pinned(&tino->host, i * kPage, &c)) {
                all_ok = false;
                break;
            }
            ummu_chunk_put(&tino->host, c, 0);
            const uint64_t h1 = g_heap_allocs.load(std::memory_order_relaxed);
            if (!c || !verify_pattern(c->real_address, kPage, seed)) {
                all_ok = false;
                break;
            }
            check_u64(h1, h0, "mix: tmpfs passive swapin zero heap alloc");
        }
        for (uint32_t i = 0; i < 8 && all_ok; ++i) {
            const uint8_t seed = (i < 4)
                ? static_cast<uint8_t>(0x80 + round * 7 + i)
                : static_cast<uint8_t>(0xC0 + round * 5 + i);
            chunk* c = nullptr;
            if (!load_pinned(&bino->host, i * kPage, &c)) {
                all_ok = false;
                break;
            }
            ummu_chunk_put(&bino->host, c, 0);
            if (!c || !verify_pattern(c->real_address, kPage, seed)) {
                all_ok = false;
                break;
            }
        }
        if (!all_ok) break;

        vm_stat_snapshot v2{};
        vm_stat_snapshot_read(&v2);
        check_u64(v2.pswpin_pages - v1.pswpin_pages, 8,
                  "mix: pswpin delta 8");
        check_u64(v2.swap_free_pages, swap_frag_fixture::total_pages() - 1,
                  "mix: SwapFree restored after swapin");
        check_u64(v2.cached_pages, 12,
                  "mix: Cached = tmpfs4 + bdev8 after reload");
        check_u64(v2.dirty_pages, 0, "mix: Dirty stays 0 after reload");
        check(check_reconcile("mix/after-round"),
              "mix: reconcile ok after round");
        check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
                  static_cast<uint64_t>(frames0 + 4 + 4 + 8),
                  "mix: 12 resident frames restored");
    }

    check(all_ok, "mix: all rounds completed cleanly");

    /* 清理 */
    ummu_host_put(ah);
    vfs_inode_put(bino);
    (void)bdev_unregister(rdev);
    vfs_file_put(f);
    (void)vfs_truncate(view, nullptr, "/mix", 0);
    (void)vfs_unlink(view, nullptr, "/mix");
    root_ino->i_nlink = 0;
    (void)vfs_umount(view, root);
    vfs_view_put(view);
    swap_env_cleanup(se);
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "mix: FPA balanced at teardown");
}

/* ── 2) swap 槽耗尽边界：保持 RESIDENT、无半换出、计数器零漂移、恢复 ── */
void test_slot_exhaustion_boundary()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    vm_stat_reset_for_test();
    g_host_fpa_total_pages = 4096;
    g_host_fpa_free_pages = 2048;
    host_fake_as_reset();
    ummu_anon_max_order_set(0);

    swap_env se;
    check(swap_env_init(se), "slot: fragmented env init");
    if (!se.ok) return;
    const uint64_t usable = swap_frag_fixture::total_pages() - 1; /* 49 */
    check_u64(se.st->free_slots(), usable, "slot: initial free slots 49");

    constexpr uint32_t kPages = 56;
    content_host_t* h = nullptr;
    check(ummu_host_zero_create(kPages * kPage, &h) == 0 && h != nullptr,
          "slot: create anon host 56 pages");
    if (h == nullptr) { swap_env_cleanup(se); return; }

    for (uint32_t i = 0; i < kPages; ++i) {
        chunk* c = nullptr;
        if (!load_pinned(h, i * kPage, &c)) { check(false, "slot: load"); break; }
        fill_pattern(c->real_address, kPage, static_cast<uint8_t>(0x31 + i));
        ummu_chunk_put(h, c, 0);
        clear_accessed(h, i * kPage);
    }

    vm_stat_snapshot v0{};
    vm_stat_snapshot_read(&v0);
    const uint64_t heap0 = g_heap_allocs.load(std::memory_order_relaxed);
    content_mem_wiring_result res1{};
    const int rc1 = h->ops->mem_wiring(h, 64, &res1);
    const uint64_t heap1 = g_heap_allocs.load(std::memory_order_relaxed);
    check(rc1 == -ENOMEM, "slot: exhaustion returns -ENOMEM");
    check_u64(res1.reclaimed_pages, usable,
              "slot: exactly usable slots swapped out");
    check_u64(heap1, heap0, "slot: exhaustion path zero heap alloc");
    check_u64(se.st->free_slots(), 0, "slot: free_slots exhausted 0");
    check_u64(se.st->swapped_chunks(), usable,
              "slot: swapped_chunks == usable slots");

    uint32_t swapped = 0, resident = 0;
    bool no_half = true;
    for (uint32_t i = 0; i < kPages; ++i) {
        chunk* c = find_chunk(h, i * kPage);
        if (c == nullptr) { no_half = false; continue; }
        if (c->state() == ummu::chunk_state::swapped) {
            ++swapped;
        } else if (c->state() == ummu::chunk_state::resident) {
            ++resident;
            if (c->real_address == 0 || c->pin_count != 0 ||
                c->map_count != 0 || c->has_flag(ummu::chunk_flags::kOnDma))
                no_half = false;
        } else {
            no_half = false;
        }
    }
    check_u64(swapped, usable, "slot: all usable pages SWAPPED");
    check_u64(resident, kPages - usable,
              "slot: remainder pages stay RESIDENT");
    check(no_half, "slot: no half-swapout/latch/pin on boundary pages");

    vm_stat_snapshot v1{};
    vm_stat_snapshot_read(&v1);
    check_u64(v1.pswpout_pages - v0.pswpout_pages, usable,
              "slot: pswpout delta == usable");
    check_u64(v1.kswapd_steal_pages - v0.kswapd_steal_pages, usable,
              "slot: kswapd_steal delta == usable");
    check_u64(v1.swap_free_pages, 0, "slot: SwapFree 0 at exhaustion");
    check_u64(v1.dirty_pages, v0.dirty_pages,
              "slot: Dirty no drift at exhaustion");
    check(check_reconcile("slot/exhausted"), "slot: reconcile ok exhausted");

    /* 剩余 resident 页数据仍完好。 */
    bool resident_data_ok = true;
    for (uint32_t i = 0; i < kPages; ++i) {
        chunk* c = find_chunk(h, i * kPage);
        if (c == nullptr || c->state() != ummu::chunk_state::resident)
            continue;
        if (!verify_pattern(c->real_address, kPage,
                            static_cast<uint8_t>(0x31 + i)))
            resident_data_ok = false;
    }
    check(resident_data_ok, "slot: resident boundary pages data intact");

    /* 再次回收：无槽可分配 → 0 回收、计数零变化、无半状态。 */
    content_mem_wiring_result res2{};
    const int rc2 = h->ops->mem_wiring(h, 8, &res2);
    check(rc2 == -ENOMEM && res2.reclaimed_pages == 0,
          "slot: second attempt reclaims 0 with -ENOMEM");
    vm_stat_snapshot v2{};
    vm_stat_snapshot_read(&v2);
    check_u64(v2.pswpout_pages, v1.pswpout_pages,
              "slot: no pswpout drift on failed retry");
    check_u64(v2.kswapd_steal_pages, v1.kswapd_steal_pages,
              "slot: no steal drift on failed retry");
    check_u64(se.st->swapped_chunks(), usable,
              "slot: swapped_chunks unchanged on failed retry");
    check_u64(se.st->free_slots(), 0,
              "slot: free_slots unchanged on failed retry");
    check(check_reconcile("slot/retry"), "slot: reconcile ok after retry");

    /* 换入 3 页归还槽 → 剩余 RESIDENT 页重新可回收。 */
    for (uint32_t i = 0; i < 3; ++i) {
        chunk* c = nullptr;
        if (!load_pinned(h, i * kPage, &c)) {
            check(false, "slot: swapin to free slots");
            break;
        }
        ummu_chunk_put(h, c, 0);
    }
    check_u64(se.st->free_slots(), 3, "slot: 3 slots returned after swapin");
    for (uint32_t i = 0; i < kPages; ++i) clear_accessed(h, i * kPage);

    content_mem_wiring_result res3{};
    const int rc3 = h->ops->mem_wiring(h, 4, &res3);
    check(rc3 == -ENOMEM, "slot: resumed reclaim stops at -ENOMEM");
    check_u64(res3.reclaimed_pages, 3,
              "slot: resumed reclaim uses exactly freed slots");
    check_u64(se.st->free_slots(), 0, "slot: slots exhausted again");
    check_u64(se.st->swapped_chunks(), usable,
              "slot: swapped_chunks back to usable slots");
    uint32_t resident2 = 0;
    bool no_half2 = true;
    for (uint32_t i = 0; i < kPages; ++i) {
        chunk* c = find_chunk(h, i * kPage);
        if (c == nullptr) { no_half2 = false; continue; }
        if (c->state() == ummu::chunk_state::resident) {
            ++resident2;
            if (c->real_address == 0 || c->has_flag(ummu::chunk_flags::kOnDma) ||
                c->pin_count != 0)
                no_half2 = false;
        }
    }
    check_u64(resident2, kPages - usable, "slot: resident count still 7");
    check(no_half2, "slot: resumed boundary no half-state");
    check(check_reconcile("slot/resumed"), "slot: reconcile ok after resume");

    /* 全部换入、校验和一致，再彻底清理。 */
    bool all_data_ok = true;
    for (uint32_t i = 0; i < kPages; ++i) {
        chunk* c = nullptr;
        if (!load_pinned(h, i * kPage, &c)) { all_data_ok = false; break; }
        if (!verify_pattern(c->real_address, kPage,
                            static_cast<uint8_t>(0x31 + i)))
            all_data_ok = false;
        ummu_chunk_put(h, c, 0);
    }
    check(all_data_ok, "slot: all 56 pages data consistent after swapin");
    check_u64(se.st->swapped_chunks(), 0, "slot: swapped_chunks drained 0");

    ummu_host_put(h);
    swap_env_cleanup(se);
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "slot: FPA balanced");
}

/* ── 3) 被借用源页最后回收（多 alias 撤除 + checksum 一致） ── */
void test_borrowed_source_last_reclaim()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    vm_stat_reset_for_test();
    g_host_fpa_total_pages = 4096;
    g_host_fpa_free_pages = 2048;
    host_fake_as_reset();
    ummu_anon_max_order_set(0);

    swap_env se;
    check(swap_env_init(se), "borrow8: fragmented env init");
    if (!se.ok) return;

    vfs_view_t* view = vfs_view_create();
    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 256, 64 };
    check(view != nullptr && vfs_mount_tmpfs(view, "/", &opts, &root) == 0,
          "borrow8: mount tmpfs");
    if (view == nullptr || root == nullptr) { swap_env_cleanup(se); return; }
    inode_t* root_ino = root->mnt_sb->s_root->d_inode;
    file_t* f = nullptr;
    check(vfs_open(view, {nullptr, "/bsrc8"}, {O_CREAT | O_RDWR, 0644}, &f) == 0 &&
              f != nullptr,
          "borrow8: create /bsrc8");
    if (f == nullptr) { vfs_view_put(view); swap_env_cleanup(se); return; }
    inode_t* src = f->f_inode;

    static uint8_t pat[4][kPage];
    for (uint32_t i = 0; i < 4; ++i) {
        fill_buf(pat[i], kPage, static_cast<uint8_t>(0x17 + i * 9));
        check(tmpfs_pages_write(src, i * kPage, pat[i], kPage) ==
                  static_cast<int64_t>(kPage),
              "borrow8: write source page");
    }
    for (uint32_t i = 0; i < 4; ++i) clear_accessed(&src->host, i * kPage);

    content_host_t* ph = nullptr;
    check(vfs_private_file_create(src, {0, 4 * kPage, 4 * kPage},
                                  PRIVATE_FILE_USER_MAP, &ph) == 0 &&
              ph != nullptr,
          "borrow8: create private host");
    if (ph == nullptr) {
        vfs_file_put(f);
        vfs_view_put(view);
        swap_env_cleanup(se);
        return;
    }
    AddressSpace* as = host_fake_as_new();
    process_vm_table vm{};
    ummu_interval_t* piv = nullptr;
    const uint64_t vbase = 0x60000;
    vm.address_space = as;
    check(ummu_interval_create(vbase, 1, make_prot(false), &piv) == 0 &&
              piv != nullptr,
          "borrow8: create ro interval");
    if (piv != nullptr) {
        piv->owner_slot = &vm;
        check(ummu_bind(piv, ph, vbase, kPage, 0) == 0,
              "borrow8: bind private ro");
        ummu_faultin_req req{};
        req.as = as;
        req.host = ph;
        req.vbase = vbase;
        req.bytes = kPage;
        req.host_off = 0;
        req.vend = vbase + kPage;
        req.vaddr = vbase;
        req.prot = make_prot(false);
        req.write_fault = false;
        check(ummu_faultin_page(&req, nullptr) == 0,
              "borrow8: RO fault creates alias");
    }
    chunk* alias = find_chunk(ph, 0);
    chunk* src0 = find_chunk(&src->host, 0);
    check(alias != nullptr && alias->state() == ummu::chunk_state::borrowed &&
              alias->map_count == 1 && alias->real_address ==
                  static_cast<uint64_t>(reinterpret_cast<uintptr_t>(src0)),
          "borrow8: alias BORROWED + mapped");
    check(src0 != nullptr && src0->borrow_count == 1,
          "borrow8: source borrow_count 1");
    check_u64(host_fake_as_pte_count_for(as), 1,
              "borrow8: alias PTE present");

    for (uint32_t i = 0; i < 4; ++i) clear_accessed(&src->host, i * kPage);

    /* budget=2：两个普通页先换出，被借用源页 page0 保持 RESIDENT。 */
    content_mem_wiring_result r1{};
    check(src->host.ops->mem_wiring(&src->host, 2, &r1) == 0 &&
              r1.reclaimed_pages == 2,
          "borrow8: normal pages reclaimed first (budget 2)");
    check(src0 != nullptr && src0->state() == ummu::chunk_state::resident &&
              src0->borrow_count == 1 && alias->state() ==
                  ummu::chunk_state::borrowed && alias->map_count == 1,
          "borrow8: borrowed source deferred while normal pages exist");
    check_u64(host_fake_as_pte_count_for(as), 1,
              "borrow8: alias PTE intact before borrow phase");
    check_u64(se.st->swapped_chunks(), 2,
              "borrow8: two normal pages in swap");

    /* budget=1：剩余普通页先走；再 budget=1 才轮到被借用源页（最后）。 */
    content_mem_wiring_result r2{};
    check(src->host.ops->mem_wiring(&src->host, 1, &r2) == 0 &&
              r2.reclaimed_pages == 1,
          "borrow8: third normal page reclaimed");
    check(src0 != nullptr && src0->state() == ummu::chunk_state::resident &&
              src0->borrow_count == 1,
          "borrow8: borrowed source still deferred");
    check_u64(se.st->swapped_chunks(), 3,
              "borrow8: 3 normal pages in swap");

    const uint64_t inv0 = g_host_fake_as_invalidate_calls;
    content_mem_wiring_result r3{};
    const uint64_t h0 = g_heap_allocs.load(std::memory_order_relaxed);
    const int brc = src->host.ops->mem_wiring(&src->host, 1, &r3);
    const uint64_t h1 = g_heap_allocs.load(std::memory_order_relaxed);
    check(brc == 0 && r3.reclaimed_pages == 1,
          "borrow8: borrowed source reclaimed last");
    check_u64(h1, h0, "borrow8: borrow reclaim zero heap alloc");
    check(src0 != nullptr &&
              src0->state() == ummu::chunk_state::swapped &&
              src0->borrow_count == 0 &&
              !src0->has_flag(ummu::chunk_flags::kOnDma),
          "borrow8: source SWAPPED after alias invalidation");
    check(find_chunk(ph, 0) == nullptr,
          "borrow8: alias record removed from private tree");
    check_u64(host_fake_as_pte_count_for(as), 0,
              "borrow8: no dangling alias PTE");
    check(g_host_fake_as_invalidate_calls > inv0,
          "borrow8: synchronous TLB invalidate issued for alias");
    check(check_reconcile("borrow8/after-swapout"),
          "borrow8: reconcile ok after source swapout");

    /* private 读回退播种（源 SWAPPED → owned + read_kernel 换入源页）。 */
    chunk* pc = nullptr;
    check(ph->ops->chunk_load_or_found_ro(ph, 0, &pc) == 0 && pc != nullptr,
          "borrow8: private read after source swapped");
    if (pc != nullptr) {
        check(pc->state() == ummu::chunk_state::resident &&
                  chunk_borrow_source(*pc) == nullptr,
              "borrow8: fallback is owned page, not alias");
        const uint8_t* got = reinterpret_cast<const uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(pc->real_address)));
        check(std::memcmp(got, pat[0], kPage) == 0,
              "borrow8: fallback data checksum/content matches");
        ummu_chunk_put(ph, pc, 0);
    }
    check(src0 != nullptr && src0->state() == ummu::chunk_state::resident,
          "borrow8: source page0 swapped in by read_kernel");

    /* 源 4 页全部数据一致（含被换出的普通页触发被动换入）。 */
    bool data_ok = true;
    for (uint32_t i = 0; i < 4; ++i) {
        chunk* c = nullptr;
        if (!load_pinned(&src->host, i * kPage, &c)) {
            data_ok = false;
            break;
        }
        const uint8_t* got = reinterpret_cast<const uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
        if (std::memcmp(got, pat[i], kPage) != 0) data_ok = false;
        ummu_chunk_put(&src->host, c, 0);
    }
    check(data_ok, "borrow8: all source pages data consistent after swapin");

    (void)ummu_unbind_all(piv);
    (void)ummu_interval_destroy(piv);
    ummu_host_put(ph);
    (void)vfs_truncate(view, nullptr, "/bsrc8", 0);
    vfs_file_put(f);
    (void)vfs_unlink(view, nullptr, "/bsrc8");
    root_ino->i_nlink = 0;
    (void)vfs_umount(view, root);
    vfs_view_put(view);
    swap_env_cleanup(se);
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "borrow8: FPA balanced");
}

/* ── 4) 共享 tmpfs 多 AS + teardown 并发（确定性屏障，多轮） ── */
struct pause_hook {
    std::mutex mu;
    std::condition_variable cv;
    bool reached = false;
    bool release = false;
    AddressSpace* watch_as = nullptr;
};

pause_hook* g_pause_hook = nullptr;
chunk* g_observe_chunk = nullptr;
bool g_observe_resident = true;

void pause_disable_hook_as(AddressSpace* as, uint64_t, uint64_t)
{
    pause_hook* ph = g_pause_hook;
    if (ph == nullptr || as != ph->watch_as) return;
    if (g_observe_chunk != nullptr &&
        g_observe_chunk->state() != ummu::chunk_state::resident)
        g_observe_resident = false;
    std::unique_lock<std::mutex> lk(ph->mu);
    ph->reached = true;
    ph->cv.notify_all();
    ph->cv.wait(lk, [&] { return ph->release; });
}

void test_shared_tmpfs_teardown_rounds()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    vm_stat_reset_for_test();
    g_host_fpa_total_pages = 4096;
    g_host_fpa_free_pages = 2048;
    host_fake_as_reset();
    ummu_anon_max_order_set(0);

    swap_env se;
    check(swap_env_init(se), "sh8: fragmented env init");
    if (!se.ok) return;

    vfs_view_t* view = vfs_view_create();
    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 256, 64 };
    check(view != nullptr && vfs_mount_tmpfs(view, "/", &opts, &root) == 0,
          "sh8: mount tmpfs");
    if (view == nullptr || root == nullptr) { swap_env_cleanup(se); return; }
    inode_t* root_ino = root->mnt_sb->s_root->d_inode;
    file_t* f = nullptr;
    check(vfs_open(view, {nullptr, "/sh8"}, {O_CREAT | O_RDWR, 0644}, &f) == 0 &&
              f != nullptr,
          "sh8: create /sh8");
    if (f == nullptr) { vfs_view_put(view); swap_env_cleanup(se); return; }
    inode_t* ino = f->f_inode;

    AddressSpace* as1 = host_fake_as_new();
    process_vm_table vm1{};
    ummu_interval_t* iv1 = nullptr;
    const uint64_t vbase1 = 0x80000;
    vm1.address_space = as1;
    check(ummu_interval_create(vbase1, 1, make_prot(false), &iv1) == 0 &&
              iv1 != nullptr,
          "sh8: stable island interval");
    if (iv1 != nullptr) {
        iv1->owner_slot = &vm1;
        check(ummu_bind(iv1, &ino->host, vbase1, kPage, 0) == 0,
              "sh8: bind stable island");
    }

    static uint8_t wbuf[kPage];
    constexpr uint32_t kRounds = 2;
    bool all_ok = true;
    for (uint32_t round = 0; round < kRounds && all_ok; ++round) {
        fill_buf(wbuf, kPage, static_cast<uint8_t>(0x29 + round * 17));
        if (tmpfs_pages_write(ino, 0, wbuf, kPage) !=
            static_cast<int64_t>(kPage)) {
            all_ok = false;
            break;
        }

        AddressSpace* as2 = host_fake_as_new();
        process_vm_table vm2{};
        ummu_interval_t* iv2 = nullptr;
        const uint64_t vbase2 = 0x90000;
        vm2.address_space = as2;
        if (ummu_interval_create(vbase2, 1, make_prot(false), &iv2) != 0 ||
            iv2 == nullptr) {
            all_ok = false;
            break;
        }
        iv2->owner_slot = &vm2;
        if (ummu_bind(iv2, &ino->host, vbase2, kPage, 0) != 0) {
            all_ok = false;
            break;
        }
        for (int i = 0; i < 2; ++i) {
            AddressSpace* a = (i == 0) ? as1 : as2;
            uint64_t vb = (i == 0) ? vbase1 : vbase2;
            ummu_faultin_req req{};
            req.as = a;
            req.host = &ino->host;
            req.vbase = vb;
            req.bytes = kPage;
            req.host_off = 0;
            req.vend = vb + kPage;
            req.vaddr = vb;
            req.prot = make_prot(false);
            req.write_fault = false;
            if (ummu_faultin_page(&req, nullptr) != 0) {
                all_ok = false;
                break;
            }
        }
        if (!all_ok) break;

        chunk* c = find_chunk(&ino->host, 0);
        check(c != nullptr && c->map_count == 2 &&
                  c->state() == ummu::chunk_state::resident,
              "sh8: shared page mapped by two islands");
        clear_accessed(&ino->host, 0);

        pause_hook ph{};
        ph.watch_as = as2;
        g_pause_hook = &ph;
        g_observe_chunk = c;
        g_observe_resident = true;
        g_host_fake_as_disable_hook_as = pause_disable_hook_as;

        content_mem_wiring_result res{};
        std::atomic<int> wrc{-99};
        std::thread worker([&] {
            wrc.store(ino->host.ops->mem_wiring(&ino->host, 1, &res),
                      std::memory_order_release);
        });
        {
            std::unique_lock<std::mutex> lk(ph.mu);
            check(ph.cv.wait_for(lk, std::chrono::seconds(5),
                                 [&] { return ph.reached; }),
                  "sh8: reclaim paused at as2 disable hook");
            if (c != nullptr && c->state() != ummu::chunk_state::resident)
                g_observe_resident = false;
            as2->as_begin_destroy();
            check(as2->as_reclaim_dying(), "sh8: dying island marked dying");
            check(!as2->as_try_get_reclaim(),
                  "sh8: dying island rejects new reclaim refs");
            check_u64(as2->as_reclaim_refs(), 1,
                      "sh8: in-flight reclaim ref visible");
        }
        {
            spinrwlock_interrupt_about_write_guard g(vm2.lock);
            check(ummu_unbind_all(iv2) == 0, "sh8: concurrent unbind as2");
        }
        check(ummu_interval_destroy(iv2) == 0, "sh8: destroy as2 interval");
        iv2 = nullptr;

        std::atomic<bool> drained{false};
        std::thread drain([&] {
            while (as2->as_reclaim_refs() != 0) std::this_thread::yield();
            drained.store(true, std::memory_order_release);
        });
        for (int spin = 0; spin < 64 && !drained.load(std::memory_order_acquire);
             ++spin)
            std::this_thread::yield();
        check(!drained.load(std::memory_order_acquire),
              "sh8: drain blocks while reclaim ref held");
        {
            std::lock_guard<std::mutex> lk(ph.mu);
            ph.release = true;
            ph.cv.notify_all();
        }
        worker.join();
        drain.join();
        g_host_fake_as_disable_hook_as = nullptr;
        g_pause_hook = nullptr;
        g_observe_chunk = nullptr;

        check(wrc.load(std::memory_order_acquire) == 0 &&
                  res.reclaimed_pages == 1,
              "sh8: shared tmpfs page reclaimed across teardown");
        check(drained.load(std::memory_order_acquire),
              "sh8: drain completed after reclaim ref release");
        check(g_observe_resident,
              "sh8: chunk stayed RESIDENT during disable/invalidate");
        check(c != nullptr && c->state() == ummu::chunk_state::swapped &&
                  c->map_count == 0,
              "sh8: shared chunk SWAPPED with map_count 0");
        check_u64(as1->as_reclaim_refs(), 0, "sh8: stable AS refs 0");
        check_u64(as2->as_reclaim_refs(), 0, "sh8: dying AS refs 0");
        check_u64(host_fake_as_pte_count_for(as1), 0,
                  "sh8: stable island PTE cleared");
        check_u64(host_fake_as_pte_count_for(as2), 0,
                  "sh8: dying island PTE cleared");
        check(check_reconcile("sh8/after-reclaim"),
              "sh8: reconcile ok after shared reclaim");

        /* 稳定岛重新 fault：换入 + 重装 PTE，数据一致。 */
        ummu_faultin_req req{};
        req.as = as1;
        req.host = &ino->host;
        req.vbase = vbase1;
        req.bytes = kPage;
        req.host_off = 0;
        req.vend = vbase1 + kPage;
        req.vaddr = vbase1;
        req.prot = make_prot(false);
        req.write_fault = false;
        check(ummu_faultin_page(&req, nullptr) == 0,
              "sh8: stable island refault swaps in");
        check_u64(host_fake_as_pte_count_for(as1), 1,
                  "sh8: stable island PTE restored");
        chunk* c2 = find_chunk(&ino->host, 0);
        bool data_ok = false;
        if (c2 != nullptr && c2->state() == ummu::chunk_state::resident) {
            const uint8_t* got = reinterpret_cast<const uint8_t*>(
                static_cast<uintptr_t>(PHYACC_VA(c2->real_address)));
            data_ok = (std::memcmp(got, wbuf, kPage) == 0);
        }
        check(data_ok, "sh8: shared page checksum/content consistent");
        check(check_reconcile("sh8/after-refault"),
              "sh8: reconcile ok after refault");

        /* 清理下一轮前复位 as2 引用/状态；as1 继续保持绑定。 */
        host_fake_as_reset_state(as2);
    }

    check(all_ok, "sh8: all rounds completed");
    if (iv1 != nullptr) {
        (void)ummu_unbind_all(iv1);
        (void)ummu_interval_destroy(iv1);
    }
    (void)vfs_truncate(view, nullptr, "/sh8", 0);
    vfs_file_put(f);
    (void)vfs_unlink(view, nullptr, "/sh8");
    root_ino->i_nlink = 0;
    (void)vfs_umount(view, root);
    vfs_view_put(view);
    swap_env_cleanup(se);
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "sh8: FPA balanced");
}

/* ── 5) kswapd 收缩周期 + 真实宿主换出/换入零堆分配 + 对账 ── */
void test_kswapd_zero_alloc_with_real_host()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    vm_stat_reset_for_test();
    g_host_fpa_total_pages = 4096;
    g_host_fpa_free_pages = 5;
    host_fake_as_reset();
    ummu_anon_max_order_set(0);

    swap_env se;
    check(swap_env_init(se), "k8: fragmented env init");
    if (!se.ok) return;

    constexpr uint32_t kPages = 8;
    content_host_t* h = nullptr;
    check(ummu_host_zero_create(kPages * kPage, &h) == 0 && h != nullptr,
          "k8: create anon host 8 pages");
    if (h == nullptr) { swap_env_cleanup(se); return; }
    for (uint32_t i = 0; i < kPages; ++i) {
        chunk* c = nullptr;
        if (!load_pinned(h, i * kPage, &c)) { check(false, "k8: load"); break; }
        fill_pattern(c->real_address, kPage, static_cast<uint8_t>(0x74 + i));
        ummu_chunk_put(h, c, 0);
        clear_accessed(h, i * kPage);
    }

    vm_pressure_test_set_watermarks(10, 20);
    kswapd_test_reset();
    const uint64_t heap0 = g_heap_allocs.load(std::memory_order_relaxed);
    const int skrc = kswapd_shrink_cycle();
    const uint64_t heap1 = g_heap_allocs.load(std::memory_order_relaxed);
    check(skrc == 0, "k8: kswapd shrink cycle rc0");
    check_u64(heap1, heap0, "k8: kswapd+real reclaim zero heap alloc");
    kswapd_stats st{};
    kswapd_stats_read(&st);
    check(st.host_calls >= 1, "k8: real host mem_wiring called");
    check_u64(st.reclaimed_pages, kPages, "k8: kswapd reclaimed 8 pages");
    check_u64(se.st->swapped_chunks(), kPages,
              "k8: all 8 chunks swapped by kswapd cycle");
    vm_stat_snapshot v0{};
    vm_stat_snapshot_read(&v0);
    check_u64(v0.pswpout_pages, kPages, "k8: pswpout 8");
    check_u64(v0.kswapd_steal_pages, kPages, "k8: kswapd_steal 8");
    check(check_reconcile("k8/after-cycle"), "k8: reconcile ok after cycle");

    for (uint32_t i = 0; i < kPages; ++i) {
        const uint64_t h0 = g_heap_allocs.load(std::memory_order_relaxed);
        chunk* c = nullptr;
        if (!load_pinned(h, i * kPage, &c)) { check(false, "k8: swapin"); break; }
        ummu_chunk_put(h, c, 0);
        const uint64_t h1 = g_heap_allocs.load(std::memory_order_relaxed);
        check_u64(h1, h0, "k8: passive swapin zero heap alloc");
        if (!c || !verify_pattern(c->real_address, kPage,
                                  static_cast<uint8_t>(0x74 + i)))
            check(false, "k8: swapin data consistent");
    }
    vm_stat_snapshot v1{};
    vm_stat_snapshot_read(&v1);
    check_u64(v1.pswpin_pages, kPages, "k8: pswpin 8");
    check_u64(se.st->swapped_chunks(), 0, "k8: swapped_chunks drained");
    check(check_reconcile("k8/after-swapin"), "k8: reconcile ok after swapin");

    ummu_host_put(h);
    swap_env_cleanup(se);
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "k8: FPA balanced");
}

} // namespace

int main()
{
    g_heap_allocs.store(0, std::memory_order_relaxed);
    check(ummu_init() == 0, "init: ummu_init");
    check(ummu_tree_registry_init(64) == 0, "init: tree registry");
    inode_hash_init(64);
    ummu_anon_max_order_set(0);
    host_fake_as_reset();
    g_host_fpa_fail_at = 0;
    g_host_fpa_fail_rc = -ENOMEM;
    g_host_fpa_total_pages = 4096;
    g_host_fpa_free_pages = 2048;
    vm_pressure_init();

    test_mixed_pressure_rounds();
    test_slot_exhaustion_boundary();
    test_borrowed_source_last_reclaim();
    test_shared_tmpfs_teardown_rounds();
    test_kswapd_zero_alloc_with_real_host();

    std::printf("##PHASE8_STRESS_HOST_RESULT## pass=%d fail=%d\n",
                g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
