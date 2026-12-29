// swapoff_host_test.cpp — VFS 0.2.3 swapoff 路径宿主验收（L1）
//
// 覆盖（对齐 /tmp/opencode/swapoff-design-test.md §4）：
//   · OFF-01 空 storage swapoff、area 复用、8B 头/Linux 头保留、无 TRIM；
//   · OFF-02 单 interval 多 host 树全量换入：数据/槽/计数/vm_stat/reconcile；
//   · OFF-03 多 order（order0/1/3）降序 FPA exact 预分配/逆序释放；
//   · OFF-04 碎片化 12 interval（swap_fragmented_fixture.h）换入与窗口注销；
//   · OFF-05 混合树状态（RESIDENT/pin/FAULTING/BORROWED）只处理目标 SWAPPED，
//     以及双 area 隔离（只影响本 storage/area）；
//   · OFF-06/07/08 deferred commit 窗口观察、停用后对象/area 复用、无 TRIM；
//   · OFF-10 early reject、OFF-11/12 FPA exact 首/中/末 -ENOMEM 与 -EBUSY
//     重试耗尽/先忙后恢复、OFF-13 分批 I/O wait/submit 失败、OFF-14 失败后
//     直接 swapin/重试、OFF-15 Phase1 元数据分配失败、OFF-18 失败唤醒；
//   · C-OFF-01..08 确定性 gate/barrier 并发：在途 swapout/swapin、并发
//     swapoff、冻结期 swapin/swapout/fault/page_wait、lookup 快照并发；
//   · OFF-ZA-01 O(1) 堆分配窗口、OFF-ZA-03 reconcile。
//
// 所有并发等待均有界（spin+yield / CV 超时），不靠固定 sleep 赌时序。

#include "ummu/ummu.h"
#include "ummu/swap.hpp"
#include "ummu/host.h"
#include "ummu/chunk.h"
#include "ummu/content_tree.h"
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"
#include "memory/vm_stat.h"
#include "block_device.hpp"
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
#include <functional>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

/* ── 堆分配观测/注入（swapoff Phase1 元数据分配失败用例）── */
static std::atomic<uint64_t> g_heap_allocs{0};
static std::atomic<int> g_heap_fail_after{-1}; /* -1 关闭；N=再过 N 次后失败 */

void* operator new(size_t n)
{
    int v = g_heap_fail_after.load(std::memory_order_relaxed);
    if (v >= 0) {
        if (v == 0) {
            g_heap_fail_after.store(-1, std::memory_order_relaxed);
            return nullptr;
        }
        g_heap_fail_after.store(v - 1, std::memory_order_relaxed);
    }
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

/* host_inode_stubs.cpp 提供 */
extern uint64_t g_host_fpa_free_pages;
extern uint64_t g_host_fpa_total_pages;
extern int g_host_fpa_frames_outstanding;
extern uint64_t g_host_fpa_free_calls;
extern uint64_t g_host_fpa_outstanding_bytes;
extern uint64_t g_host_fpa_bad_frees;
extern int g_host_fpa_fail_at;
extern int g_host_fpa_fail_rc;
extern int g_host_fpa_fail_repeat;
extern uint64_t g_host_fpa_fail_size;
extern uint64_t g_host_fpa_alloc_calls;
extern uint64_t g_host_bq_pop_all_calls;
extern uint64_t g_host_bq_flush_pending_calls;
extern uint64_t g_host_block_if_equal_calls;
extern bool g_host_block_if_equal_blocking;
extern uint64_t g_host_block_if_equal_sleep_entries;
extern uint64_t g_host_block_if_equal_timeouts;
extern void host_fake_as_reset();

struct host_fpa_alloc_log_entry {
    uint64_t size;
    uint64_t bytes;
    page_state_t page_state;
    uint8_t exact;
};
struct host_fpa_free_log_entry {
    uint64_t size;
    uint8_t exact;
};
extern host_fpa_alloc_log_entry g_host_fpa_alloc_log[512];
extern uint32_t g_host_fpa_alloc_log_count;
extern host_fpa_free_log_entry g_host_fpa_free_log[512];
extern uint32_t g_host_fpa_free_log_count;
extern void host_fpa_test_reset_logs();

namespace {

constexpr uint64_t kPage = 4096;
alignas(4096) uint8_t g_backing[1u << 20];

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* what)
{
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##SWAPOFF_HOST_FAIL## %s\n", what);
    }
}

void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##SWAPOFF_HOST_FAIL## %s: got=%llu want=%llu\n", what,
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
        std::printf("##SWAPOFF_HOST_FAIL## %s: got=%lld want=%lld\n", what,
                    static_cast<long long>(got),
                    static_cast<long long>(want));
    }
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

bool global_table_empty()
{
    spinlock_interrupt_about_guard g(global_swap_storages_lock);
    for (uint32_t i = 0; i < SWAP_MAX_STORAGES; ++i)
        if (global_swap_storages[i] != nullptr) return false;
    return true;
}

uint32_t active_storage_count()
{
    spinlock_interrupt_about_guard g(global_swap_storages_lock);
    uint32_t n = 0;
    for (uint32_t i = 0; i < SWAP_MAX_STORAGES; ++i)
        if (global_swap_storages[i] != nullptr) ++n;
    return n;
}

struct tracked_chunk {
    content_host_t* h = nullptr;
    chunk* c = nullptr;
    uint8_t order = 0;
    uint8_t seed = 0;
    uint64_t slot = 0; /* 换出后的槽编码 */
};

struct env_t {
    kblk_test::gated_fake_disk disk;
    kblk::block_device dev;
    swap_storage_t* st = nullptr;
    bool fragmented = false;
    std::vector<content_host_t*> hosts;
    std::vector<tracked_chunk> chunks;

    ~env_t() { /* 显式 cleanup，析构不越权 */ }
};

void reset_runtime_controls()
{
    vm_stat_reset_for_test();
    host_fake_as_reset();
    ummu_anon_max_order_set(0);
    g_host_fpa_total_pages = 4096;
    g_host_fpa_free_pages = 1024; /* 4 MiB > 1 MiB early-reject margin */
    g_host_fpa_fail_at = 0;
    g_host_fpa_fail_rc = -static_cast<int>(ENOMEM);
    g_host_fpa_fail_repeat = 0;
    g_host_fpa_fail_size = 0;
    host_fpa_test_reset_logs();
    g_host_block_if_equal_blocking = false;
    g_host_block_if_equal_sleep_entries = 0;
    g_host_block_if_equal_timeouts = 0;
}

bool env_init(env_t& e, bool fragmented, uint64_t pages, uint32_t pool = 32,
              uint64_t max_hw = 8192)
{
    std::memset(g_backing, 0, sizeof g_backing);
    /* Linux 头哨兵：swapoff 不得改写/清零（不做 TRIM/格式化）。 */
    g_backing[1024] = 0x5A;
    g_backing[4085] = 0xA5;
    g_backing[4086] = 0x5A;
    g_backing[4087] = 0xA5;

    e.disk.cap = 2048;
    e.disk.lim = kblk::limits{};
    e.disk.lim.logical_block_size = 512;
    e.disk.lim.max_hw_bytes = max_hw;
    e.disk.lim.dma_alignment = 4096;
    e.disk.lim.max_inflight = 16;
    e.disk.backing = g_backing;
    e.disk.backing_bytes = sizeof g_backing;
    e.disk.open_gate();
    e.disk.reset_stats();
    if (e.disk.open_window(e.dev, 0, 2048, "swapoff") != kblk::status::ok)
        return false;

    Ktemplats::list_doubly<swap_interval_t> l;
    if (fragmented) {
        if (!swap_frag_fixture::build_intervals(e.dev, l)) return false;
        e.fragmented = true;
    } else {
        swap_interval_t iv{};
        iv.blk = &e.dev;
        iv.pages_count = pages;
        iv.in_blk_base_lba = 0;
        if (!l.push_back(iv)) return false;
        e.fragmented = false;
    }
    e.st = new swap_storage_t();
    if (e.st == nullptr) return false;
    return e.st->swapon(l, pool) == 0;
}

content_host_t* make_host(env_t& e, uint64_t bytes)
{
    content_host_t* h = nullptr;
    if (ummu_host_zero_create(bytes, &h) != 0 || h == nullptr) return nullptr;
    e.hosts.push_back(h);
    return h;
}

chunk* find_chunk(content_host_t* h, uint64_t off)
{
    spinlock_interrupt_about_guard g(h->lock);
    return content_host_tree(h)->pages.find(off);
}

chunk* create_resident(env_t& e, content_host_t* h, uint64_t off,
                       uint8_t order, uint8_t seed)
{
    ummu_anon_max_order_set(order);
    chunk* c = nullptr;
    if (h->ops->chunk_load_or_found(h, off, &c) != 0 || c == nullptr)
        return nullptr;
    if (c->order() != order) {
        ummu_chunk_put(h, c, 0);
        return nullptr;
    }
    fill_pattern(c->real_address, kPage << order, seed);
    ummu_chunk_put(h, c, 0);
    return c;
}

bool track_swapout(env_t& e, content_host_t* h, chunk* c, uint8_t seed)
{
    swap_bio b{};
    b.c = c;
    b.host = h;
    b.dir = swap_bio_dir::out;
    b.order = c->order();
    b.page_state = h->page_state;
    if (e.st->swapout_async(&b) != 0) return false;
    if (e.st->swapout_wait(&b) != 0) return false;
    if (c->state() != ummu::chunk_state::swapped) return false;
    tracked_chunk t{};
    t.h = h;
    t.c = c;
    t.order = c->order();
    t.seed = seed;
    t.slot = c->real_address;
    e.chunks.push_back(t);
    return true;
}

void cleanup_env(env_t& e)
{
    if (e.st != nullptr) {
        if (e.st->is_active()) {
            const int rc = e.st->swapoff();
            if (rc != 0) {
                ++g_fail;
                std::printf("##SWAPOFF_HOST_FAIL## cleanup: swapoff rc=%d\n",
                            rc);
            }
        }
        delete e.st;
        e.st = nullptr;
    }
    for (content_host_t* h : e.hosts) {
        if (h != nullptr) (void)ummu_host_put(h);
    }
    e.hosts.clear();
    e.chunks.clear();
}

bool verify_tracked_resident(const env_t& e, const char* tag)
{
    bool ok = true;
    for (const tracked_chunk& t : e.chunks) {
        if (t.c->state() != ummu::chunk_state::resident) ok = false;
        if (t.c->has_flag(ummu::chunk_flags::kOnDma)) ok = false;
        if (t.c->pin_count != 0) ok = false;
        if (t.c->real_address == 0 || t.c->real_address == t.slot) ok = false;
        if (!verify_pattern(t.c->real_address, kPage << t.order, t.seed))
            ok = false;
    }
    if (!ok) {
        ++g_fail;
        std::printf("##SWAPOFF_HOST_FAIL## %s: tracked resident/data mismatch\n",
                    tag);
    } else {
        ++g_pass;
    }
    return ok;
}

/* ── 统一回滚快照/oracle ─────────────────────────────────────────────── */
struct chunk_snap {
    chunk* c = nullptr;
    uint64_t real_address = 0;
    ummu::chunk_state state = ummu::chunk_state::resident;
    uint16_t flags = 0;
    uint32_t pin = 0;
    uint32_t map = 0;
    uint32_t borrow = 0;
};

struct rollback_snap {
    bool active = false;
    uint8_t area = 0xFF;
    swap_storage_t* global_ptr = nullptr;
    uint32_t active_storages = 0;
    uint32_t window_count = 0;
    swap_storage_reconcile sr{};
    vm_stat_snapshot vm{};
    int frames_outstanding = 0;
    uint64_t outstanding_bytes = 0;
    uint64_t bad_frees = 0;
    std::vector<chunk_snap> chunks;
};

rollback_snap take_snapshot(env_t& e)
{
    rollback_snap s{};
    s.active = e.st->is_active();
    s.area = e.st->area_id();
    if (s.area < SWAP_MAX_STORAGES) {
        spinlock_interrupt_about_guard g(global_swap_storages_lock);
        s.global_ptr = global_swap_storages[s.area];
    }
    s.active_storages = active_storage_count();
    s.window_count = static_cast<uint32_t>(e.disk.window_count());
    (void)e.st->reconcile(&s.sr);
    vm_stat_snapshot_read(&s.vm);
    s.frames_outstanding = g_host_fpa_frames_outstanding;
    s.outstanding_bytes = g_host_fpa_outstanding_bytes;
    s.bad_frees = g_host_fpa_bad_frees;
    for (const tracked_chunk& t : e.chunks) {
        chunk_snap cs{};
        cs.c = t.c;
        cs.real_address = t.c->real_address;
        cs.state = t.c->state();
        cs.flags = t.c->flags();
        cs.pin = t.c->pin_count;
        cs.map = t.c->map_count;
        cs.borrow = t.c->borrow_count;
        s.chunks.push_back(cs);
    }
    return s;
}

void check_rollback_oracle(env_t& e, const rollback_snap& s, const char* tag)
{
    bool chunks_ok = true;
    for (const chunk_snap& cs : s.chunks) {
        const chunk* c = cs.c;
        if (c->state() != cs.state || c->real_address != cs.real_address ||
            c->has_flag(ummu::chunk_flags::kOnDma) ||
            c->pin_count != cs.pin || c->map_count != cs.map ||
            c->borrow_count != cs.borrow) {
            chunks_ok = false;
        }
    }
    check(chunks_ok, tag);

    swap_storage_reconcile sr{};
    const int rrc = e.st->reconcile(&sr);
    check(rrc == 0 && e.st->is_active() && e.st->area_id() == s.area &&
              sr.free_slots == s.sr.free_slots &&
              sr.swapped_chunks == s.sr.swapped_chunks &&
              sr.swap_in_pages == s.sr.swap_in_pages &&
              sr.swap_out_pages == s.sr.swap_out_pages &&
              sr.inflight == s.sr.inflight &&
              sr.io_pool_used == s.sr.io_pool_used && sr.bcb_valid &&
              sr.slot_ok,
          tag);

    swap_reconcile_result gr{};
    check(swap_global_reconcile(&gr) == 0 && gr.ok &&
              gr.active_storages == s.active_storages &&
              gr.swapped_chunks_sum == s.sr.swapped_chunks,
          tag);

    bool glob_ok = false;
    {
        spinlock_interrupt_about_guard g(global_swap_storages_lock);
        uint32_t n = 0;
        for (uint32_t i = 0; i < SWAP_MAX_STORAGES; ++i)
            if (global_swap_storages[i] != nullptr) ++n;
        glob_ok = (s.area < SWAP_MAX_STORAGES &&
                   global_swap_storages[s.area] == s.global_ptr &&
                   n == s.active_storages);
    }
    check(glob_ok, tag);
    check(e.disk.window_count() == static_cast<int>(s.window_count), tag);

    vm_stat_snapshot vm{};
    vm_stat_snapshot_read(&vm);
    check(vm.swap_total_pages == s.vm.swap_total_pages &&
              vm.swap_free_pages == s.vm.swap_free_pages &&
              vm.pswpin_pages == s.vm.pswpin_pages &&
              vm.pswpout_pages == s.vm.pswpout_pages &&
              vm.kswapd_steal_pages == s.vm.kswapd_steal_pages &&
              vm.cached_pages == s.vm.cached_pages &&
              vm.dirty_pages == s.vm.dirty_pages &&
              vm.writeback_pages == s.vm.writeback_pages,
          tag);
    check(g_host_fpa_frames_outstanding == s.frames_outstanding &&
              g_host_fpa_outstanding_bytes == s.outstanding_bytes &&
              g_host_fpa_bad_frees == s.bad_frees,
          tag);
}

chunk* create_resident_counted(content_host_t* h, uint64_t off, uint8_t order,
                               uint8_t seed);
void reset_blocking_state();

bool wait_until(const std::function<bool()>& pred, int timeout_ms = 5000)
{
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (!pred()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::yield();
    }
    return true;
}

/* ── OFF-01 空 storage + 头保留 + area 复用 ───────────────────────────── */
void test_empty_swapoff_and_reuse()
{
    env_t e;
    check(env_init(e, false, 16, 16), "empty: init 16 pages");
    if (e.st == nullptr) return;
    check(e.st->is_active() && e.st->area_id() == 0 && e.st->free_slots() == 15,
          "empty: active area0 free15");
    check(global_swap_storages[0] == e.st && e.disk.window_count() == 1,
          "empty: published + window");
    check(ummu::swap_detail::header_valid(g_backing),
          "empty: 8B header present");

    e.disk.reset_stats();
    vm_stat_snapshot before{};
    vm_stat_snapshot_read(&before);
    check_u64(before.swap_total_pages, 15, "empty: SwapTotal 15");
    check_u64(before.swap_free_pages, 15, "empty: SwapFree 15");

    check_i64(e.st->swapoff(), 0, "empty: swapoff success");
    check(!e.st->is_active() && e.st->area_id() == 0xFF,
          "empty: inactive area 0xFF");
    check(global_table_empty() && e.disk.window_count() == 0,
          "empty: global empty + window removed");
    check_i64(e.st->swapoff(), -static_cast<int>(EINVAL),
              "empty: repeat swapoff -EINVAL");
    check(e.disk.issued_count() == 0 && e.disk.discard_issues() == 0 &&
              e.disk.write_issues() == 0,
          "empty: swapoff issued no I/O");
    check(ummu::swap_detail::header_valid(g_backing) &&
              g_backing[1024] == 0x5A && g_backing[4086] == 0x5A &&
              g_backing[4087] == 0xA5,
          "empty: header/Linux sentinels preserved");

    vm_stat_snapshot after{};
    vm_stat_snapshot_read(&after);
    check_u64(after.swap_total_pages, 0, "empty: SwapTotal zero after off");
    check_u64(after.swap_free_pages, 0, "empty: SwapFree zero after off");

    /* area 0 + 同窗口复用：重新 swapon 成功，再 swapoff。 */
    swap_storage_t* st2 = new swap_storage_t();
    Ktemplats::list_doubly<swap_interval_t> l2;
    swap_interval_t iv{};
    iv.blk = &e.dev;
    iv.pages_count = 16;
    iv.in_blk_base_lba = 0;
    check(st2 != nullptr && l2.push_back(iv), "empty: reuse list");
    check_i64(st2->swapon(l2, 16), 0, "empty: re-swapon same window");
    check(st2->is_active() && st2->area_id() == 0 &&
              global_swap_storages[0] == st2 && e.disk.window_count() == 1,
          "empty: area0 reused");
    check_i64(st2->swapoff(), 0, "empty: reuse swapoff");
    delete st2;
    cleanup_env(e);
    check(global_table_empty() && e.disk.window_count() == 0,
          "empty: final clean");
    check_u64(g_host_fpa_outstanding_bytes, 0, "empty: FPA balanced");
    check_u64(g_host_fpa_bad_frees, 0, "empty: no bad frees");
}

/* ── OFF-02 多 host / 多 chunk 全量换入 + 计数/唤醒 ──────────────────── */
void test_multi_host_drain_and_counters()
{
    env_t e;
    check(env_init(e, false, 16, 16), "drain: init");
    if (e.st == nullptr) return;
    content_host_t* h1 = make_host(e, 8 * kPage);
    content_host_t* h2 = make_host(e, 4 * kPage);
    check(h1 != nullptr && h2 != nullptr, "drain: hosts created");

    chunk* c1 = create_resident(e, h1, 0, 0, 0x11);
    chunk* c2 = create_resident(e, h1, 4 * kPage, 0, 0x22);
    chunk* c3 = create_resident(e, h2, 0, 0, 0x33);
    check(c1 != nullptr && c2 != nullptr && c3 != nullptr,
          "drain: chunks created");
    if (!c1 || !c2 || !c3) { cleanup_env(e); return; }
    check(track_swapout(e, h1, c1, 0x11) &&
              track_swapout(e, h1, c2, 0x22) &&
              track_swapout(e, h2, c3, 0x33),
          "drain: 3 chunks swapped out");
    check_u64(e.st->free_slots(), 12, "drain: 3 slots used");
    check_u64(e.st->swapped_chunks(), 3, "drain: swapped_chunks 3");

    vm_stat_snapshot pre{};
    vm_stat_snapshot_read(&pre);
    check_u64(pre.swap_total_pages, 15, "drain: pre SwapTotal");
    check_u64(pre.swap_free_pages, 12, "drain: pre SwapFree");
    check_u64(pre.pswpout_pages, 3, "drain: pre pswpout 3");
    check_u64(pre.pswpin_pages, 0, "drain: pre pswpin 0");

    swap_storage_reconcile sr{};
    check(e.st->reconcile(&sr) == 0 && sr.bcb_valid && sr.slot_ok &&
              sr.free_slots == 12 && sr.swapped_chunks == 3,
          "drain: pre reconcile ok");

    e.disk.reset_stats();
    const uint64_t bq0 = g_host_bq_pop_all_calls;
    const uint64_t fl0 = g_host_bq_flush_pending_calls;
    check_i64(e.st->swapoff(), 0, "drain: swapoff success");
    check(global_table_empty() && e.disk.window_count() == 0,
          "drain: global empty + window removed");
    check(!e.st->is_active() && e.st->area_id() == 0xFF,
          "drain: inactive after drain");
    check(verify_tracked_resident(e, "drain: data/state resident"),
          "drain: resident verification");
    check(e.disk.write_issues() == 0 && e.disk.discard_issues() == 0 &&
              e.disk.flush_issues() == 0,
          "drain: swapoff only read, no TRIM/write");
    check(e.disk.read_issues() >= 3, "drain: issued reads");
    check(g_host_bq_pop_all_calls > bq0,
          "drain: commit wakes page_wait (post-state)");
    check(g_host_bq_flush_pending_calls > fl0,
          "drain: wake flush pending called");
    check(ummu::swap_detail::header_valid(g_backing) &&
              g_backing[1024] == 0x5A && g_backing[4086] == 0x5A,
          "drain: header/Linux sentinels preserved");

    vm_stat_snapshot post{};
    vm_stat_snapshot_read(&post);
    check_u64(post.swap_total_pages, 0, "drain: post SwapTotal 0");
    check_u64(post.swap_free_pages, 0, "drain: post SwapFree 0");
    check_u64(post.pswpin_pages, 3, "drain: pswpin += 3");
    check_u64(post.pswpout_pages, 3, "drain: pswpout unchanged");
    check_u64(post.kswapd_steal_pages, 0, "drain: kswapd_steal unchanged");

    swap_reconcile_result gr{};
    check(swap_global_reconcile(&gr) == 0 && gr.ok &&
              gr.active_storages == 0 && gr.total_slots == 0 &&
              gr.swapped_chunks_sum == 0 && gr.vm_swap_total_pages == 0 &&
              gr.vm_swap_free_pages == 0,
          "drain: global reconcile on empty");
    check_i64(e.st->swapin_async(nullptr), -static_cast<int>(EINVAL),
              "drain: inactive rejects swapin");

    /* 清理 host 释放换入帧；FPA 回到 0。 */
    cleanup_env(e);
    check(global_table_empty() && e.disk.window_count() == 0,
          "drain: final clean");
    check_u64(g_host_fpa_outstanding_bytes, 0, "drain: FPA balanced");
    check_u64(g_host_fpa_bad_frees, 0, "drain: no bad frees");
}

/* ── OFF-03 多 order 降序分配/精确释放 ───────────────────────────────── */
void test_multi_order_descending_alloc()
{
    env_t e;
    check(env_init(e, false, 64, 16, 8192), "order: init 64 pages");
    if (e.st == nullptr) return;
    content_host_t* h = make_host(e, 64 * kPage);
    check(h != nullptr, "order: host");
    if (h == nullptr) { cleanup_env(e); return; }

    chunk* c3 = create_resident(e, h, 0, 3, 0x31);
    chunk* c1 = create_resident(e, h, 8 * kPage, 1, 0x42);
    chunk* c0 = create_resident(e, h, 10 * kPage, 0, 0x53);
    check(c3 != nullptr && c1 != nullptr && c0 != nullptr,
          "order: create order3/order1/order0");
    if (!c3 || !c1 || !c0) { cleanup_env(e); return; }
    check(track_swapout(e, h, c3, 0x31) &&
              track_swapout(e, h, c1, 0x42) &&
              track_swapout(e, h, c0, 0x53),
          "order: swapout all");
    /* order3 跨 max_hw=8K 分 4 段：I/O 验证走真实拆分。 */
    check_u64(e.st->free_slots(), 64 - 1 - 11, "order: 11 slots used");

    host_fpa_test_reset_logs();
    e.disk.reset_stats();
    check_i64(e.st->swapoff(), 0, "order: swapoff success");
    check(verify_tracked_resident(e, "order: resident/data"), "order: verify");

    /* FPA alloc 日志：严格按 order 降序（32768 -> 8192 -> 4096），exact=1。 */
    check_u64(g_host_fpa_alloc_log_count, 3, "order: 3 FPA allocations");
    if (g_host_fpa_alloc_log_count == 3) {
        check_u64(g_host_fpa_alloc_log[0].size, 32768, "order: alloc[0] o3");
        check_u64(g_host_fpa_alloc_log[1].size, 8192, "order: alloc[1] o1");
        check_u64(g_host_fpa_alloc_log[2].size, 4096, "order: alloc[2] o0");
        for (uint32_t i = 0; i < 3; ++i)
            check(g_host_fpa_alloc_log[i].exact == 1,
                  "order: exact=1 alloc");
    }
    check(e.disk.write_issues() == 0 && e.disk.discard_issues() == 0 &&
              e.disk.flush_issues() == 0,
          "order: no writes/discard");
    check(!e.st->is_active(), "order: inactive");

    vm_stat_snapshot vm{};
    vm_stat_snapshot_read(&vm);
    check_u64(vm.pswpin_pages, 11, "order: pswpin += 11 pages");
    check_u64(vm.swap_total_pages, 0, "order: SwapTotal 0");
    check_u64(vm.swap_free_pages, 0, "order: SwapFree 0");

    cleanup_env(e);
    check(global_table_empty(), "order: final global empty");
    check_u64(g_host_fpa_outstanding_bytes, 0, "order: FPA balanced");
    check_u64(g_host_fpa_bad_frees, 0, "order: no bad frees");
}

/* ── OFF-04 碎片化 12 interval 夹具 ──────────────────────────────────── */
void test_fragmented_swapoff()
{
    env_t e;
    check(env_init(e, true, 0, 32, 8192), "frag: init fragmented");
    if (e.st == nullptr) return;
    check_u64(e.st->total_slots(), swap_frag_fixture::kTotalPages,
              "frag: total slots 50");
    check_u64(e.st->free_slots(), 49, "frag: usable 49");
    check(e.disk.window_count() ==
              static_cast<int>(swap_frag_fixture::kSpecCount),
          "frag: 12 window claims");

    content_host_t* h = make_host(e, 16 * kPage);
    check(h != nullptr, "frag: host");
    if (h == nullptr) { cleanup_env(e); return; }
    chunk* c3 = create_resident(e, h, 0, 3, 0x61);
    chunk* c1 = create_resident(e, h, 8 * kPage, 1, 0x72);
    chunk* c0 = create_resident(e, h, 10 * kPage, 0, 0x83);
    check(c3 && c1 && c0, "frag: chunks order3/1/0");
    if (!c3 || !c1 || !c0) { cleanup_env(e); return; }
    check(track_swapout(e, h, c3, 0x61) &&
              track_swapout(e, h, c1, 0x72) &&
              track_swapout(e, h, c0, 0x83),
          "frag: swapout across scattered intervals");

    /* 槽→盘页映射：order3 8 页落在 scatter 区间，背衬内容与数据一致。 */
    uint64_t base3 = swap_decode_base_slot(c3->real_address);
    bool map_ok = true;
    for (uint64_t p = 0; p < 8; ++p) {
        uint64_t disk_page = 0;
        if (!swap_frag_fixture::slot_to_disk_page(base3 + p, &disk_page)) {
            map_ok = false;
            break;
        }
        const uint8_t* got = g_backing + disk_page * kPage;
        for (uint64_t i = 0; i < kPage; ++i) {
            const uint64_t idx = p * kPage + i;
            const uint8_t want = static_cast<uint8_t>(
                0x61 ^ (idx & 0xFFu) ^ static_cast<uint8_t>(idx >> 8));
            if (got[i] != want) { map_ok = false; break; }
        }
        if (!map_ok) break;
    }
    check(map_ok, "frag: slot_to_disk_page matches scattered backing");

    check_u64(e.st->free_slots(), 49 - 11, "frag: 11 slots used");

    e.disk.reset_stats();
    check_i64(e.st->swapoff(), 0, "frag: swapoff success");
    check(verify_tracked_resident(e, "frag: resident/data"), "frag: verify");
    check(global_table_empty() && e.disk.window_count() == 0,
          "frag: all 12 windows unregistered + global empty");
    check(e.disk.write_issues() == 0 && e.disk.discard_issues() == 0,
          "frag: no writes/TRIM");
    check(ummu::swap_detail::header_valid(g_backing) &&
              g_backing[1024] == 0x5A && g_backing[4086] == 0x5A,
          "frag: header/Linux sentinels preserved");

    /* 同窗口/同碎片区间再次 swapon（保留头可复用），再空 swapoff。 */
    swap_storage_t* st2 = new swap_storage_t();
    Ktemplats::list_doubly<swap_interval_t> l2;
    check(st2 != nullptr &&
              swap_frag_fixture::build_intervals(e.dev, l2),
          "frag: reuse fixture list");
    check_i64(st2->swapon(l2, 32), 0, "frag: re-swapon same windows");
    check(st2->is_active() && st2->area_id() == 0 &&
              e.disk.window_count() ==
                  static_cast<int>(swap_frag_fixture::kSpecCount),
          "frag: reuse registers 12 claims");
    check_i64(st2->swapoff(), 0, "frag: reuse empty swapoff");
    delete st2;

    cleanup_env(e);
    check(global_table_empty() && e.disk.window_count() == 0,
          "frag: final clean");
    check_u64(g_host_fpa_outstanding_bytes, 0, "frag: FPA balanced");
    check_u64(g_host_fpa_bad_frees, 0, "frag: no bad frees");
}

/* ── OFF-05 混合状态 + 双 area 隔离 ──────────────────────────────────── */
void test_mixed_states_and_two_area_isolation()
{
    env_t e;
    check(env_init(e, false, 32, 16, 8192), "mixed: init");
    if (e.st == nullptr) return;
    content_host_t* h = make_host(e, 32 * kPage);
    check(h != nullptr, "mixed: host");
    if (h == nullptr) { cleanup_env(e); return; }

    chunk* target = create_resident(e, h, 0, 0, 0x19);
    chunk* pinned = create_resident(e, h, 4 * kPage, 0, 0x2A);
    chunk* faulting = create_resident(e, h, 8 * kPage, 0, 0x3B);
    chunk* borrow_src = create_resident(e, h, 12 * kPage, 0, 0x4C);
    check(target && pinned && faulting && borrow_src, "mixed: create chunks");
    if (!target || !pinned || !faulting || !borrow_src) {
        cleanup_env(e);
        return;
    }
    check(track_swapout(e, h, target, 0x19), "mixed: swapout target");

    /* 给 pinned 重新 pin（load 返回 pin=1 且 map=0），保持不动。 */
    chunk* pinned_load = nullptr;
    check(h->ops->chunk_load_or_found(h, 4 * kPage, &pinned_load) == 0 &&
              pinned_load == pinned && pinned->pin_count == 1,
          "mixed: pin resident chunk");

    /* 手动准备 FAULTING chunk（不被 swapoff 误收）。 */
    const uint64_t faulting_pa = faulting->real_address;
    {
        spinlock_interrupt_about_guard g(h->lock);
        faulting->set_state(ummu::chunk_state::faulting);
    }
    /* 手动准备 BORROWED alias（源 resident；borrow_count=1）。 */
    chunk* alias = new chunk{};
    alias->set_state(ummu::chunk_state::borrowed);
    alias->real_address = static_cast<uint64_t>(
        reinterpret_cast<uintptr_t>(borrow_src));
    alias->set_order(0);
    {
        spinlock_interrupt_about_guard g(h->lock);
        borrow_src->borrow_count = 1;
        check(content_host_tree(h)->pages.insert(16 * kPage, alias),
              "mixed: insert borrowed alias");
    }
    const uint64_t alias_real = alias->real_address;

    e.disk.reset_stats();
    check_i64(e.st->swapoff(), 0, "mixed: swapoff success");
    check(target->state() == ummu::chunk_state::resident &&
              verify_pattern(target->real_address, kPage, 0x19) &&
              !target->has_flag(ummu::chunk_flags::kOnDma) &&
              target->pin_count == 0,
          "mixed: target swapped-in resident");
    check(pinned->state() == ummu::chunk_state::resident &&
              pinned->pin_count == 1 &&
              verify_pattern(pinned->real_address, kPage, 0x2A),
          "mixed: pinned resident untouched");
    check(faulting->state() == ummu::chunk_state::faulting &&
              faulting->real_address == faulting_pa &&
              !faulting->has_flag(ummu::chunk_flags::kOnDma),
          "mixed: FAULTING untouched");
    check(alias->state() == ummu::chunk_state::borrowed &&
              alias->real_address == alias_real && alias->borrow_count == 0 &&
              borrow_src->state() == ummu::chunk_state::resident &&
              borrow_src->borrow_count == 1,
          "mixed: BORROWED alias/source untouched");
    check(global_table_empty() && e.disk.window_count() == 0,
          "mixed: global/window cleared");

    /* 清理手动状态并把 pin 归还，避免 host release 卡 busy。 */
    ummu_chunk_put(h, pinned, 0);
    {
        spinlock_interrupt_about_guard g(h->lock);
        faulting->set_state(ummu::chunk_state::resident);
        borrow_src->borrow_count = 0;
    }
    cleanup_env(e);
    check(global_table_empty(), "mixed: final clean");
    check_u64(g_host_fpa_outstanding_bytes, 0, "mixed: FPA balanced");
    check_u64(g_host_fpa_bad_frees, 0, "mixed: no bad frees");

    /* ── 双 area 隔离：st2 的 SWAPPED chunk 不被 st1 swapoff 触碰 ── */
    std::memset(g_backing, 0, sizeof g_backing);
    vm_stat_reset_for_test();
    g_host_fpa_free_pages = 1024;
    kblk_test::gated_fake_disk disk;
    disk.cap = 2048;
    disk.lim = kblk::limits{};
    disk.lim.logical_block_size = 512;
    disk.lim.max_hw_bytes = 8192;
    disk.lim.dma_alignment = 4096;
    disk.lim.max_inflight = 16;
    disk.backing = g_backing;
    disk.backing_bytes = sizeof g_backing;
    disk.open_gate();
    disk.reset_stats();

    kblk::block_device dev1, dev2;
    check(disk.open_window(dev1, 0, 512, "a0") == kblk::status::ok &&
              disk.open_window(dev2, 512, 512, "a1") == kblk::status::ok,
          "iso: open two windows");
    swap_storage_t* st1 = new swap_storage_t();
    swap_storage_t* st2 = new swap_storage_t();
    Ktemplats::list_doubly<swap_interval_t> l1, l2;
    swap_interval_t iv1{}, iv2{};
    iv1.blk = &dev1; iv1.pages_count = 16; iv1.in_blk_base_lba = 0;
    iv2.blk = &dev2; iv2.pages_count = 16; iv2.in_blk_base_lba = 0;
    check(l1.push_back(iv1) && l2.push_back(iv2), "iso: lists");
    check(st1 != nullptr && st2 != nullptr &&
              st1->swapon(l1, 16) == 0 && st2->swapon(l2, 16) == 0,
          "iso: swapon two areas");
    check(st1->area_id() == 0 && st2->area_id() == 1 &&
              global_swap_storages[0] == st1 &&
              global_swap_storages[1] == st2,
          "iso: two areas published");

    content_host_t* h1 = nullptr;
    content_host_t* h2 = nullptr;
    check(ummu_host_zero_create(4 * kPage, &h1) == 0 && h1 != nullptr &&
              ummu_host_zero_create(4 * kPage, &h2) == 0 && h2 != nullptr,
          "iso: hosts");
    if (h1 && h2) {
        chunk* c1 = create_resident_counted(h1, 0, 0, 0x5D);
        chunk* c2 = create_resident_counted(h2, 0, 0, 0x6E);
        check(c1 && c2, "iso: chunks");
        if (c1 && c2) {
            swap_bio b1{}, b2{};
            b1.c = c1; b1.host = h1; b1.dir = swap_bio_dir::out; b1.order = 0;
            b1.page_state = h1->page_state;
            b2.c = c2; b2.host = h2; b2.dir = swap_bio_dir::out; b2.order = 0;
            b2.page_state = h2->page_state;
            check(st1->swapout_async(&b1) == 0 && st1->swapout_wait(&b1) == 0,
                  "iso: swapout area0 chunk");
            check(st2->swapout_async(&b2) == 0 && st2->swapout_wait(&b2) == 0,
                  "iso: swapout area1 chunk");
            const uint64_t slot2 = c2->real_address;
            const uint64_t free2 = st2->free_slots();
            check(swap_decode_area(slot2) == 1, "iso: chunk2 encoded area1");

            check_i64(st1->swapoff(), 0, "iso: swapoff area0 success");
            check(c1->state() == ummu::chunk_state::resident &&
                      verify_pattern(c1->real_address, kPage, 0x5D),
                  "iso: area0 chunk resident/data");
            check(c2->state() == ummu::chunk_state::swapped &&
                      c2->real_address == slot2 && st2->is_active() &&
                      st2->area_id() == 1 &&
                      st2->free_slots() == free2 &&
                      st2->swapped_chunks() == 1,
                  "iso: area1 chunk/storage untouched");
            check(global_swap_storages[0] == nullptr &&
                      global_swap_storages[1] == st2 &&
                      disk.window_count() == 1,
                  "iso: only area1 remains");
            vm_stat_snapshot vm{};
            vm_stat_snapshot_read(&vm);
            check_u64(vm.swap_total_pages, 15, "iso: SwapTotal area1 only");
            check_u64(vm.swap_free_pages, 14, "iso: SwapFree area1 only");
            check_u64(vm.pswpin_pages, 1, "iso: pswpin only area0 page");

            check_i64(st2->swapoff(), 0, "iso: swapoff area1 success");
            check(c2->state() == ummu::chunk_state::resident &&
                      verify_pattern(c2->real_address, kPage, 0x6E),
                  "iso: area1 chunk resident/data");
            check(global_table_empty() && disk.window_count() == 0,
                  "iso: all cleared");
            vm_stat_snapshot_read(&vm);
            check_u64(vm.swap_total_pages, 0, "iso: final SwapTotal 0");
            check_u64(vm.pswpin_pages, 2, "iso: final pswpin 2");
        }
        (void)ummu_host_put(h1);
        (void)ummu_host_put(h2);
    }
    delete st1;
    delete st2;
    check_u64(g_host_fpa_outstanding_bytes, 0, "iso: FPA balanced");
    check_u64(g_host_fpa_bad_frees, 0, "iso: no bad frees");
}

/* 无 env 版本的 resident 创建（双 area 测试直接管理 host）。 */
chunk* create_resident_counted(content_host_t* h, uint64_t off, uint8_t order,
                               uint8_t seed)
{
    ummu_anon_max_order_set(order);
    chunk* c = nullptr;
    if (h->ops->chunk_load_or_found(h, off, &c) != 0 || c == nullptr)
        return nullptr;
    if (c->order() != order) {
        ummu_chunk_put(h, c, 0);
        return nullptr;
    }
    fill_pattern(c->real_address, kPage << order, seed);
    ummu_chunk_put(h, c, 0);
    return c;
}

/* ── OFF-10 / 11 / 12 / 17：FPA early reject / exact 分配失败/-EBUSY 重试 ── */
void test_fpa_failure_matrix()
{
    /* early reject：free_bytes 低于 plan+margin → -ENOMEM，零 I/O/FPA */
    {
        env_t e;
        check(env_init(e, false, 16, 16), "early: init");
        if (e.st == nullptr) return;
        content_host_t* h = make_host(e, 4 * kPage);
        check(h != nullptr, "early: host");
        if (h == nullptr) { cleanup_env(e); return; }
        chunk* c1 = create_resident(e, h, 0, 0, 0x1A);
        chunk* c2 = create_resident(e, h, kPage, 0, 0x2B);
        check(c1 && c2 && track_swapout(e, h, c1, 0x1A) &&
                  track_swapout(e, h, c2, 0x2B),
              "early: swapped chunks");
        rollback_snap snap = take_snapshot(e);
        e.disk.reset_stats();
        host_fpa_test_reset_logs();
        const uint64_t calls0 = g_host_fpa_alloc_calls;
        g_host_fpa_free_pages = 100; /* 400K < 1MiB margin */
        const int rc = e.st->swapoff();
        g_host_fpa_free_pages = 1024;
        check_i64(rc, -static_cast<int>(ENOMEM), "early: rejects -ENOMEM");
        check(e.disk.issued_count() == 0 && e.disk.wait_enter_count() == 0 &&
                  g_host_fpa_alloc_log_count == 0 &&
                  g_host_fpa_alloc_calls == calls0,
              "early: zero I/O and zero FPA alloc");
        check_rollback_oracle(e, snap, "early: rollback zero");
        check_i64(e.st->swapoff(), 0, "early: retry succeeds");
        check(verify_tracked_resident(e, "early: retry data"), "early: verify");
        cleanup_env(e);
        check(global_table_empty(), "early: final clean");
    }

    /* FPA exact 分配第 k 项失败 -ENOMEM（首/中/末），降序/回滚/可重试 */
    for (int k = 1; k <= 3; ++k) {
        env_t e;
        check(env_init(e, false, 64, 16, 8192), "fpa: init");
        if (e.st == nullptr) continue;
        content_host_t* h = make_host(e, 64 * kPage);
        check(h != nullptr, "fpa: host");
        if (h == nullptr) { cleanup_env(e); continue; }
        chunk* c3 = create_resident(e, h, 0, 3, 0x71);
        chunk* c1 = create_resident(e, h, 8 * kPage, 1, 0x82);
        chunk* c0 = create_resident(e, h, 10 * kPage, 0, 0x93);
        check(c3 && c1 && c0 &&
                  track_swapout(e, h, c3, 0x71) &&
                  track_swapout(e, h, c1, 0x82) &&
                  track_swapout(e, h, c0, 0x93),
              "fpa: swapped all");
        rollback_snap snap = take_snapshot(e);
        e.disk.reset_stats();
        host_fpa_test_reset_logs();
        const uint64_t calls0 = g_host_fpa_alloc_calls;
        g_host_fpa_fail_at = static_cast<int>(calls0 + static_cast<uint64_t>(k));
        g_host_fpa_fail_rc = -static_cast<int>(ENOMEM);
        g_host_fpa_fail_repeat = 0;
        const int rc = e.st->swapoff();
        g_host_fpa_fail_at = 0;
        g_host_fpa_fail_rc = -static_cast<int>(ENOMEM);
        check_i64(rc, -static_cast<int>(ENOMEM), "fpa: returns -ENOMEM");
        check_u64(g_host_fpa_alloc_log_count,
                  static_cast<uint64_t>(k - 1),
                  "fpa: no allocations after failure point");
        check_u64(g_host_fpa_free_log_count,
                  g_host_fpa_alloc_log_count,
                  "fpa: all allocated frames freed exact");
        bool free_exact = true;
        for (uint32_t i = 0; i < g_host_fpa_free_log_count; ++i)
            if (g_host_fpa_free_log[i].exact != 1) free_exact = false;
        check(free_exact, "fpa: free log exact=true");
        check(e.disk.issued_count() == 0 && e.disk.wait_enter_count() == 0,
              "fpa: Phase3 failure means zero I/O");
        check_rollback_oracle(e, snap, "fpa: rollback zero");
        check_i64(e.st->swapoff(), 0, "fpa: retry succeeds");
        check(verify_tracked_resident(e, "fpa: retry data"), "fpa: verify");
        cleanup_env(e);
        check(global_table_empty() && e.disk.window_count() == 0,
              "fpa: final clean");
        check_u64(g_host_fpa_outstanding_bytes, 0, "fpa: FPA balanced");
    }

    /* -EBUSY 连续失败耗尽（有限重试，不黑洞）→ -EBUSY，零变化可重试 */
    {
        env_t e;
        check(env_init(e, false, 16, 16), "busy: init");
        if (e.st == nullptr) return;
        content_host_t* h = make_host(e, 4 * kPage);
        check(h != nullptr, "busy: host");
        if (h == nullptr) { cleanup_env(e); return; }
        chunk* c = create_resident(e, h, 0, 0, 0x14);
        check(c && track_swapout(e, h, c, 0x14), "busy: swapped");
        rollback_snap snap = take_snapshot(e);
        e.disk.reset_stats();
        host_fpa_test_reset_logs();
        const uint64_t calls0 = g_host_fpa_alloc_calls;
        g_host_fpa_fail_at = static_cast<int>(calls0 + 1);
        g_host_fpa_fail_rc = -static_cast<int>(EBUSY);
        g_host_fpa_fail_repeat = 100;
        const int rc = e.st->swapoff();
        g_host_fpa_fail_at = 0;
        g_host_fpa_fail_rc = -static_cast<int>(EBUSY);
        g_host_fpa_fail_repeat = 0;
        check_i64(rc, -static_cast<int>(EBUSY),
                  "busy: retries exhausted -> -EBUSY");
        check(g_host_fpa_alloc_calls - calls0 >= 2 &&
                  g_host_fpa_alloc_calls - calls0 <= 32,
              "busy: retries bounded");
        check_u64(g_host_fpa_alloc_log_count, 0, "busy: no successful alloc");
        check(e.disk.issued_count() == 0, "busy: zero I/O");
        check_rollback_oracle(e, snap, "busy: rollback zero");
        check_i64(e.st->swapoff(), 0, "busy: retry succeeds");
        check(verify_tracked_resident(e, "busy: retry data"), "busy: verify");
        cleanup_env(e);
        check(global_table_empty(), "busy: final clean");
        check_u64(g_host_fpa_outstanding_bytes, 0, "busy: FPA balanced");
    }

    /* “先忙后恢复”：前 2 次 -EBUSY 后成功，不产生额外槽/帧变化 */
    {
        env_t e;
        check(env_init(e, false, 16, 16), "busy2: init");
        if (e.st == nullptr) return;
        content_host_t* h = make_host(e, 4 * kPage);
        check(h != nullptr, "busy2: host");
        if (h == nullptr) { cleanup_env(e); return; }
        chunk* c = create_resident(e, h, 0, 0, 0x25);
        check(c && track_swapout(e, h, c, 0x25), "busy2: swapped");
        host_fpa_test_reset_logs();
        const uint64_t calls0 = g_host_fpa_alloc_calls;
        g_host_fpa_fail_at = static_cast<int>(calls0 + 1);
        g_host_fpa_fail_rc = -static_cast<int>(EBUSY);
        g_host_fpa_fail_repeat = 2;
        const int rc = e.st->swapoff();
        g_host_fpa_fail_at = 0;
        g_host_fpa_fail_rc = -static_cast<int>(ENOMEM);
        g_host_fpa_fail_repeat = 0;
        check_i64(rc, 0, "busy2: recovers after transient -EBUSY");
        check(verify_tracked_resident(e, "busy2: resident/data"),
              "busy2: verify");
        check_u64(g_host_fpa_alloc_log_count, 1,
                  "busy2: only one successful frame alloc");
        check_u64(g_host_fpa_free_log_count, 0,
                  "busy2: no rollback free on success");
        check(global_table_empty() && e.disk.window_count() == 0,
              "busy2: clean deactivation");
        cleanup_env(e);
        check_u64(g_host_fpa_outstanding_bytes, 0, "busy2: FPA balanced");
    }
}

/* ── OFF-13 / 14：Phase4 分批 I/O 失败（wait/submit）与回滚重试 ─────── */
void test_io_failure_multibatch()
{
    /* 70 个 order0 chunk > batch_cap 64 → 2 批。分别失败首/中/末批位置。 */
    const int kFailIdx[] = {0, 32, 63, 69};
    for (int fi = 0; fi < 4; ++fi) {
        const int fail_idx = kFailIdx[fi];
        env_t e;
        check(env_init(e, false, 96, 16, 8192), "io: init 96 pages");
        if (e.st == nullptr) continue;
        const int N = 70;
        content_host_t* h = make_host(e, static_cast<uint64_t>(N) * kPage);
        check(h != nullptr, "io: host");
        if (h == nullptr) { cleanup_env(e); continue; }
        bool all_ok = true;
        for (int i = 0; i < N; ++i) {
            chunk* c = create_resident(e, h, static_cast<uint64_t>(i) * kPage,
                                       0, static_cast<uint8_t>(0x20 + (i & 0x3F)));
            if (c == nullptr ||
                !track_swapout(e, h, c,
                               static_cast<uint8_t>(0x20 + (i & 0x3F)))) {
                all_ok = false;
                break;
            }
        }
        check(all_ok, "io: 70 chunks swapped (2 batches)");
        if (!all_ok) { cleanup_env(e); continue; }
        check_u64(e.st->swapped_chunks(), N, "io: swapped_chunks 70");
        check_u64(e.st->free_slots(), 95 - N, "io: free slots");

        rollback_snap snap = take_snapshot(e);
        e.disk.reset_stats();
        host_fpa_test_reset_logs();
        e.disk.set_fail(fail_idx, kblk::status::io_error, 0x77);
        const int rc = e.st->swapoff();
        check_i64(rc, -static_cast<int>(EIO), "io: wait failure -EIO");
        check(e.disk.unissued_piece_count() == 0,
              "io: all issued pieces drained");
        check(e.disk.settled_count() == e.disk.issued_count(),
              "io: settled == issued (no dangling bio)");
        check(g_host_fpa_alloc_log_count ==
                  static_cast<uint32_t>(N),
              "io: all plan frames preallocated before I/O");
        check_u64(g_host_fpa_free_log_count, N,
                  "io: all frames freed after rollback");
        bool exact_ok = true;
        for (uint32_t i = 0; i < g_host_fpa_free_log_count; ++i)
            if (g_host_fpa_free_log[i].exact != 1) exact_ok = false;
        check(exact_ok, "io: rollback frees exact");
        check_rollback_oracle(e, snap, "io: rollback zero");

        e.disk.reset_stats();
        check_i64(e.st->swapoff(), 0, "io: retry after clear succeeds");
        check(verify_tracked_resident(e, "io: retry data"), "io: verify");
        cleanup_env(e);
        check(global_table_empty() && e.disk.window_count() == 0,
              "io: final clean");
        check_u64(g_host_fpa_outstanding_bytes, 0, "io: FPA balanced");
    }

    /* submit 失败（reject 第 2 个队列调用）→ -EIO，整批回滚可重试 */
    {
        env_t e;
        check(env_init(e, false, 64, 16, 8192), "ios: init");
        if (e.st == nullptr) return;
        content_host_t* h = make_host(e, 64 * kPage);
        check(h != nullptr, "ios: host");
        if (h == nullptr) { cleanup_env(e); return; }
        chunk* c3 = create_resident(e, h, 0, 3, 0x45);
        chunk* c1 = create_resident(e, h, 8 * kPage, 1, 0x56);
        chunk* c0 = create_resident(e, h, 10 * kPage, 0, 0x67);
        check(c3 && c1 && c0 &&
                  track_swapout(e, h, c3, 0x45) &&
                  track_swapout(e, h, c1, 0x56) &&
                  track_swapout(e, h, c0, 0x67),
              "ios: swapped");
        rollback_snap snap = take_snapshot(e);
        e.disk.reset_stats();
        host_fpa_test_reset_logs();
        e.disk.reject_queue_call(2);
        const int rc = e.st->swapoff();
        check_i64(rc, -static_cast<int>(EIO), "ios: submit reject -EIO");
        check(e.disk.unissued_piece_count() == 0,
              "ios: partial submit drained");
        check_u64(g_host_fpa_free_log_count,
                  g_host_fpa_alloc_log_count,
                  "ios: all preallocated frames freed");
        check_rollback_oracle(e, snap, "ios: rollback zero");
        e.disk.reset_stats();
        check_i64(e.st->swapoff(), 0, "ios: retry succeeds");
        check(verify_tracked_resident(e, "ios: retry data"), "ios: verify");
        cleanup_env(e);
        check(global_table_empty(), "ios: final clean");
        check_u64(g_host_fpa_outstanding_bytes, 0, "ios: FPA balanced");
    }

    /* OFF-14：I/O 失败回滚后原槽仍有效，可先正常 swapin 一个 chunk */
    {
        env_t e;
        check(env_init(e, false, 16, 16), "off14: init");
        if (e.st == nullptr) return;
        content_host_t* h = make_host(e, 8 * kPage);
        check(h != nullptr, "off14: host");
        if (h == nullptr) { cleanup_env(e); return; }
        chunk* c1 = create_resident(e, h, 0, 0, 0x78);
        chunk* c2 = create_resident(e, h, kPage, 0, 0x89);
        check(c1 && c2 && track_swapout(e, h, c1, 0x78) &&
                  track_swapout(e, h, c2, 0x89),
              "off14: swapped two");
        const uint64_t slot1 = c1->real_address;
        e.disk.reset_stats();
        e.disk.set_fail(0, kblk::status::io_error, 0x11);
        check_i64(e.st->swapoff(), -static_cast<int>(EIO),
                  "off14: injected failure -EIO");
        check(c1->state() == ummu::chunk_state::swapped &&
                  c1->real_address == slot1 &&
                  !c1->has_flag(ummu::chunk_flags::kOnDma),
              "off14: rollback leaves slot usable");

        /* 清除注入后直接 swapin 一个 chunk（不经 swapoff）成功。 */
        e.disk.reset_stats();
        swap_bio bi{};
        bi.c = c1; bi.host = h; bi.dir = swap_bio_dir::in; bi.order = 0;
        bi.page_state = h->page_state;
        check(e.st->swapin_async(&bi) == 0 && e.st->swapin_wait(&bi) == 0,
              "off14: direct swapin after rollback succeeds");
        check(c1->state() == ummu::chunk_state::resident &&
                  verify_pattern(c1->real_address, kPage, 0x78),
              "off14: direct swapin data matches");
        /* 再从 swapoff 重试：只余 c2 被排干。 */
        // 更新 tracked c1 为 resident 以免 verify_tracked 误判 slot; 或只校验 c2.
        check_i64(e.st->swapoff(), 0, "off14: swapoff retry drains rest");
        check(c2->state() == ummu::chunk_state::resident &&
                  verify_pattern(c2->real_address, kPage, 0x89),
              "off14: remaining chunk drained");
        check(global_table_empty() && e.disk.window_count() == 0,
              "off14: clean deactivation");
        cleanup_env(e);
        check_u64(g_host_fpa_outstanding_bytes, 0, "off14: FPA balanced");
    }
}

/* ── OFF-15：Phase1 元数据堆分配失败（plan/held/raw_words）─────── */
void test_phase1_metadata_alloc_failure()
{
    for (int skip = 0; skip < 4; ++skip) { /* 0=plan,1=held,2=raw_words,3=bio_ptrs */
        env_t e;
        check(env_init(e, false, 16, 16), "meta: init");
        if (e.st == nullptr) continue;
        content_host_t* h = make_host(e, 4 * kPage);
        check(h != nullptr, "meta: host");
        if (h == nullptr) { cleanup_env(e); continue; }
        chunk* c1 = create_resident(e, h, 0, 0, 0x4A);
        chunk* c2 = create_resident(e, h, kPage, 0, 0x5B);
        check(c1 && c2 && track_swapout(e, h, c1, 0x4A) &&
                  track_swapout(e, h, c2, 0x5B),
              "meta: swapped two");
        rollback_snap snap = take_snapshot(e);
        e.disk.reset_stats();
        host_fpa_test_reset_logs();
        g_heap_fail_after.store(skip, std::memory_order_relaxed);
        const int rc = e.st->swapoff();
        g_heap_fail_after.store(-1, std::memory_order_relaxed);
        check_i64(rc, -static_cast<int>(ENOMEM),
                  "meta: metadata alloc failure -ENOMEM");
        check(e.disk.issued_count() == 0 && g_host_fpa_alloc_log_count == 0,
              "meta: failure before I/O/FPA");
        bool frozen = true;
        check(swap_engine_area_swapping_off(0, &frozen) == 0 && !frozen,
              "meta: swapoff_in_progress cleared");
        check_rollback_oracle(e, snap, "meta: rollback zero");

        /* 冻结解除后正常 swapout_async 可提交（额外 resident chunk）。 */
        chunk* c3 = create_resident(e, h, 2 * kPage, 0, 0x6C);
        check(c3 != nullptr, "meta: extra resident");
        if (c3 != nullptr) {
            swap_bio b{};
            b.c = c3; b.host = h; b.dir = swap_bio_dir::out; b.order = 0;
            b.page_state = h->page_state;
            check(e.st->swapout_async(&b) == 0 &&
                      e.st->swapout_wait(&b) == 0,
                  "meta: thawed swapout_async succeeds");
            tracked_chunk t{h, c3, 0, 0x6C, c3->real_address};
            e.chunks.push_back(t);
        }
        check_i64(e.st->swapoff(), 0, "meta: retry swapoff succeeds");
        check(verify_tracked_resident(e, "meta: retry data"), "meta: verify");
        cleanup_env(e);
        check(global_table_empty(), "meta: final clean");
        check_u64(g_host_fpa_outstanding_bytes, 0, "meta: FPA balanced");
    }
}

/* ── 并发/生命周期 ───────────────────────────────────────────────────── */

/* C-OFF-03/05/06/07 + 冻结门闩：并发 swapoff、冻结期 swapin/swapout、
 * lookup 快照、ummu_chunk_release 延迟退休（重复 rounds 次防 flaky）。 */
void test_concurrent_swapoff_rounds(int rounds)
{
    for (int r = 0; r < rounds; ++r) {
        env_t e;
        check(env_init(e, false, 16, 16), "conc: init");
        if (e.st == nullptr) return;
        content_host_t* h = make_host(e, 8 * kPage);
        check(h != nullptr, "conc: host");
        if (h == nullptr) { cleanup_env(e); return; }
        chunk* swapped = create_resident(e, h, 0, 0, 0x9A);
        chunk* resident = create_resident(e, h, kPage, 0, 0xAB);
        check(swapped && resident && track_swapout(e, h, swapped, 0x9A),
              "conc: prepare swapped/resident");
        const uint64_t slot = swapped->real_address;
        const uint64_t free_before = e.st->free_slots();

        e.disk.reset_stats();
        e.disk.close_gate();
        int rc_a = -999;
        int rc_b = -999;
        std::thread ta([&] { rc_a = e.st->swapoff(); });
        check(e.disk.wait_for_issued_at_least(1, 5000),
              "conc: swapoff reached Phase4 gated I/O");
        check(e.disk.wait_enter_count() >= 1,
              "conc: swapoff wait blocked at gate");
        bool frozen = false;
        check(swap_engine_area_swapping_off(0, &frozen) == 0 && frozen,
              "conc: bridge reports frozen");
        check(swap_engine_area_swapping_off(0, nullptr) ==
                  -static_cast<int>(EINVAL),
              "conc: bridge null out -EINVAL");
        check(swap_engine_area_swapping_off(SWAP_MAX_STORAGES, &frozen) ==
                  -static_cast<int>(EINVAL),
              "conc: bridge bad area -EINVAL");

        /* deferred commit 窗口：chunk 仍 SWAPPED、latch 置位、槽未归还。 */
        check(swapped->state() == ummu::chunk_state::swapped &&
                  swapped->real_address == slot &&
                  swapped->has_flag(ummu::chunk_flags::kOnDma) &&
                  swapped->pin_count == 1 &&
                  e.st->swapped_chunks() == 1 &&
                  e.st->free_slots() == free_before,
              "conc: deferred commit before gate open");
        check(global_swap_storages[0] == e.st &&
                  e.disk.window_count() == 1,
              "conc: still active/global/window in flight");

        /* 并发第二个 swapoff → -EBUSY（确定性：首个已冻结且在 I/O）。 */
        std::thread tb([&] { rc_b = e.st->swapoff(); });
        tb.join();
        check_i64(rc_b, -static_cast<int>(EBUSY),
                  "conc: concurrent swapoff -EBUSY");

        /* 冻结期间新 swapin/swapout 请求 -EBUSY，零副作用。 */
        swap_bio bin{};
        bin.c = swapped; bin.host = h; bin.dir = swap_bio_dir::in; bin.order = 0;
        bin.page_state = h->page_state;
        check_i64(e.st->swapin_async(&bin), -static_cast<int>(EBUSY),
                  "conc: frozen swapin_async -EBUSY");
        swap_bio bout{};
        bout.c = resident; bout.host = h; bout.dir = swap_bio_dir::out;
        bout.order = 0; bout.page_state = h->page_state;
        check_i64(e.st->swapout_async(&bout), -static_cast<int>(EBUSY),
                  "conc: frozen swapout_async -EBUSY");
        check(resident->state() == ummu::chunk_state::resident &&
                  !resident->has_flag(ummu::chunk_flags::kOnDma) &&
                  resident->pin_count == 0,
              "conc: rejected swapout leaves chunk untouched");

        /* 释放路径遇 swapoff latch：deferred_busy 不删记录/不还槽。 */
        ummu_chunk_release_info rel{};
        check(ummu_chunk_release(h, swapped, nullptr, &rel) == 0 &&
                  rel.status == ummu_chunk_release_status::deferred_busy,
              "conc: release sees deferred_busy during swapoff latch");
        check(swapped->state() == ummu::chunk_state::swapped &&
                  swapped->real_address == slot,
              "conc: deferred release keeps record intact");

        /* lookup 快照/reconcile 在冻结期与摘表期间并发调用不崩溃不 UAF。 */
        std::atomic<bool> stop_snap{false};
        std::atomic<int> snap_bad{0};
        std::thread th([&] {
            while (!stop_snap.load(std::memory_order_acquire)) {
                swap_storage_status_t sts[SWAP_MAX_STORAGES];
                uint32_t n = 0;
                int rc = swap_global_status_snapshot(sts, SWAP_MAX_STORAGES, &n);
                if (rc != 0) snap_bad.fetch_add(1);
                swap_reconcile_result gr{};
                int grc = swap_global_reconcile(&gr);
                if (grc != 0 && grc != -static_cast<int>(EIO))
                    snap_bad.fetch_add(1);
                bool f = false;
                if (swap_engine_area_swapping_off(0, &f) != 0)
                    snap_bad.fetch_add(1);
            }
        });

        e.disk.open_gate();
        ta.join();
        stop_snap.store(true, std::memory_order_release);
        th.join();
        check_i64(rc_a, 0, "conc: first swapoff succeeds");
        check_u64(static_cast<uint64_t>(snap_bad.load()), 0,
                  "conc: lookup hammer clean");
        check(swapped->state() == ummu::chunk_state::resident &&
                  verify_pattern(swapped->real_address, kPage, 0x9A) &&
                  !swapped->has_flag(ummu::chunk_flags::kOnDma) &&
                  swapped->pin_count == 0,
              "conc: swapped chunk committed resident/data");
        check(resident->state() == ummu::chunk_state::resident &&
                  verify_pattern(resident->real_address, kPage, 0xAB),
              "conc: resident chunk untouched");
        check(global_table_empty() && e.disk.window_count() == 0 &&
                  !e.st->is_active(),
              "conc: deactivated clean");

        cleanup_env(e);
        check(global_table_empty(), "conc: final clean");
        check_u64(g_host_fpa_outstanding_bytes, 0, "conc: FPA balanced");
        check_u64(g_host_fpa_bad_frees, 0, "conc: no bad frees");
        if (g_fail != 0) break; /* 避免错误雪崩 */
    }
}

/* C-OFF-01/02：在途 swapout/swapin 与 swapoff（host kthread_yield 为空，
 * gate 关闭时 Phase0 排干有界重试耗尽 → -EBUSY 零变化；放闸后请求落地，
 * 再 swapoff 正确纳入/空 storage 注销）。 */
void test_inflight_swapout_inflight_swapin()
{
    /* in-flight swapout vs swapoff */
    {
        env_t e;
        check(env_init(e, false, 16, 16), "inflight-out: init");
        if (e.st == nullptr) return;
        content_host_t* h = make_host(e, 4 * kPage);
        check(h != nullptr, "inflight-out: host");
        if (h == nullptr) { cleanup_env(e); return; }
        chunk* c = create_resident(e, h, 0, 0, 0x2C);
        check(c != nullptr && track_swapout(e, h, c, 0x2C),
              "inflight-out: first swapped");
        chunk* c2 = create_resident(e, h, kPage, 0, 0x3D);
        check(c2 != nullptr, "inflight-out: resident for write");

        e.disk.reset_stats();
        e.disk.close_gate();
        swap_bio bw{};
        bw.c = c2; bw.host = h; bw.dir = swap_bio_dir::out; bw.order = 0;
        bw.page_state = h->page_state;
        check(e.st->swapout_async(&bw) == 0,
              "inflight-out: swapout_async issued");
        check(c2->state() == ummu::chunk_state::resident &&
                  c2->has_flag(ummu::chunk_flags::kOnDma),
              "inflight-out: swapout latched");

        rollback_snap snap = take_snapshot(e);
        const int rc = e.st->swapoff();
        check_i64(rc, -static_cast<int>(EBUSY),
                  "inflight-out: drain window exhausted -EBUSY");
        check(c2->state() == ummu::chunk_state::resident &&
                  c2->has_flag(ummu::chunk_flags::kOnDma) &&
                  e.st->reconcile(&snap.sr) == 0 && e.st->is_active(),
              "inflight-out: rejected swapoff does not disturb latch");
        check(global_swap_storages[0] == e.st && e.disk.window_count() == 1,
              "inflight-out: active/global/window retained");

        e.disk.open_gate();
        check(e.st->swapout_wait(&bw) == 0 &&
                  c2->state() == ummu::chunk_state::swapped,
              "inflight-out: in-flight swapout commits");
        tracked_chunk t2{h, c2, 0, 0x3D, c2->real_address};
        e.chunks.push_back(t2);
        e.disk.reset_stats();
        /* 放闸后的 swapoff 纳入 c 与被完成的 c2 一起换入。 */
        check_i64(e.st->swapoff(), 0,
                  "inflight-out: subsequent swapoff drains both");
        check(verify_tracked_resident(e, "inflight-out: data"), "inflight-out: verify");
        check(global_table_empty() && e.disk.window_count() == 0,
              "inflight-out: clean");
        cleanup_env(e);
        check_u64(g_host_fpa_outstanding_bytes, 0, "inflight-out: FPA balanced");
    }

    /* in-flight swapin vs swapoff */
    {
        env_t e;
        check(env_init(e, false, 16, 16), "inflight-in: init");
        if (e.st == nullptr) return;
        content_host_t* h = make_host(e, 4 * kPage);
        check(h != nullptr, "inflight-in: host");
        if (h == nullptr) { cleanup_env(e); return; }
        chunk* c = create_resident(e, h, 0, 0, 0x4E);
        check(c != nullptr && track_swapout(e, h, c, 0x4E),
              "inflight-in: swapped");
        const uint64_t slot = c->real_address;

        e.disk.reset_stats();
        e.disk.close_gate();
        swap_bio bi{};
        bi.c = c; bi.host = h; bi.dir = swap_bio_dir::in; bi.order = 0;
        bi.page_state = h->page_state;
        check(e.st->swapin_async(&bi) == 0,
              "inflight-in: swapin_async issued");
        check(c->state() == ummu::chunk_state::swapped &&
                  c->real_address == slot &&
                  c->has_flag(ummu::chunk_flags::kOnDma) &&
                  c->pin_count == 1,
              "inflight-in: latch held, no double commit");
        const uint64_t target_pa = bi.paddr;

        const int rc = e.st->swapoff();
        check_i64(rc, -static_cast<int>(EBUSY),
                  "inflight-in: swapoff drain -EBUSY");
        check(c->state() == ummu::chunk_state::swapped &&
                  c->real_address == slot &&
                  c->has_flag(ummu::chunk_flags::kOnDma) &&
                  c->pin_count == 1,
              "inflight-in: rejected swapoff leaves swapin latch");

        e.disk.open_gate();
        check(e.st->swapin_wait(&bi) == 0,
              "inflight-in: swapin_wait commits");
        check(c->state() == ummu::chunk_state::resident &&
                  c->real_address == target_pa &&
                  verify_pattern(target_pa, kPage, 0x4E),
              "inflight-in: resident/data single frame");
        check(global_swap_storages[0] == e.st && e.st->is_active() &&
              e.st->swapped_chunks() == 0,
              "inflight-in: storage still active after swapin");
        check_i64(e.st->swapoff(), 0, "inflight-in: then swapoff empty success");
        check(global_table_empty() && e.disk.window_count() == 0,
              "inflight-in: clean");
        cleanup_env(e);
        check_u64(g_host_fpa_outstanding_bytes, 0, "inflight-in: FPA balanced");
    }
}

/* C-OFF-05/07/18：冻结期 fault 等待者在 page_wait 真阻塞；swapoff 成功
 * 与失败回滚都必须清 latch + wake，等待者不超时、不重复分配帧。 */
void test_fault_waiters_success_and_failure()
{
    /* 成功唤醒：fault 等待者返回成功，仅 swapoff 换入一份帧。 */
    for (int r = 0; r < 20; ++r) {
        env_t e;
        check(env_init(e, false, 16, 16), "fault-ok: init");
        if (e.st == nullptr) return;
        content_host_t* h = make_host(e, 4 * kPage);
        check(h != nullptr, "fault-ok: host");
        if (h == nullptr) { cleanup_env(e); return; }
        chunk* c = create_resident(e, h, 0, 0, 0x7F);
        check(c != nullptr && track_swapout(e, h, c, 0x7F),
              "fault-ok: swapped");
        const uint64_t slot = c->real_address;
        const uint64_t alloc0 = g_host_fpa_alloc_calls;

        reset_blocking_state();
        g_host_block_if_equal_blocking = true;
        e.disk.reset_stats();
        e.disk.close_gate();
        int rc_a = -999;
        std::thread ta([&] { rc_a = e.st->swapoff(); });
        check(e.disk.wait_for_issued_at_least(1, 5000),
              "fault-ok: swapoff in gated I/O");

        int rc_b = -999;
        std::thread tb([&] {
            rc_b = ummu_host_wait_page_ready(h, 0);
        });
        check(wait_until([] {
                  return g_host_block_if_equal_sleep_entries >= 1;
              }, 5000),
              "fault-ok: waiter sleeping on page_wait");
        check(c->state() == ummu::chunk_state::swapped &&
                  c->real_address == slot &&
                  c->has_flag(ummu::chunk_flags::kOnDma) &&
                  c->pin_count == 1 &&
                  e.st->swapped_chunks() == 1,
              "fault-ok: waiter cannot steal latch/second frame");
        check_u64(g_host_fpa_alloc_calls - alloc0, 1,
                  "fault-ok: only swapoff allocated one frame");
        const uint64_t pop0 = g_host_bq_pop_all_calls;
        e.disk.open_gate();
        ta.join();
        tb.join();
        check_i64(rc_a, 0, "fault-ok: swapoff succeeds");
        check_i64(rc_b, 0, "fault-ok: fault waiter wakes and returns 0");
        check(c->state() == ummu::chunk_state::resident &&
                  verify_pattern(c->real_address, kPage, 0x7F) &&
                  !c->has_flag(ummu::chunk_flags::kOnDma) &&
                  c->pin_count == 0,
              "fault-ok: chunk resident/data");
        check_u64(g_host_block_if_equal_timeouts, 0,
                  "fault-ok: no page_wait timeout");
        check(g_host_block_if_equal_sleep_entries >= 1,
              "fault-ok: waiter really slept");
        check(g_host_bq_pop_all_calls > pop0,
              "fault-ok: commit wake notified waiters");
        check_u64(g_host_fpa_alloc_calls - alloc0, 1,
                  "fault-ok: no duplicate swapin frame");
        check(global_table_empty() && e.disk.window_count() == 0,
              "fault-ok: clean deactivation");

        g_host_block_if_equal_blocking = false;
        cleanup_env(e);
        check_u64(g_host_fpa_outstanding_bytes, 0, "fault-ok: FPA balanced");
    }

    /* 失败回滚唤醒：swapoff 第 1 个读失败 → 清 latch + wake；等待者被唤醒
     * 后重查并自行 swapin 成功（第 2 个读成功）。 */
    for (int r = 0; r < 20; ++r) {
        env_t e;
        check(env_init(e, false, 16, 16), "fault-fail: init");
        if (e.st == nullptr) return;
        content_host_t* h = make_host(e, 4 * kPage);
        check(h != nullptr, "fault-fail: host");
        if (h == nullptr) { cleanup_env(e); return; }
        chunk* c = create_resident(e, h, 0, 0, 0x8A);
        check(c != nullptr && track_swapout(e, h, c, 0x8A),
              "fault-fail: swapped");
        const uint64_t slot = c->real_address;
        const uint64_t free_slots = e.st->free_slots();
        vm_stat_snapshot vm_before{};
        vm_stat_snapshot_read(&vm_before);

        reset_blocking_state();
        g_host_block_if_equal_blocking = true;
        e.disk.reset_stats();
        e.disk.close_gate();
        e.disk.set_fail(0, kblk::status::io_error, 0x42);
        int rc_a = -999;
        std::thread ta([&] { rc_a = e.st->swapoff(); });
        check(e.disk.wait_for_issued_at_least(1, 5000),
              "fault-fail: swapoff in gated I/O");
        int rc_b = -999;
        std::thread tb([&] {
            rc_b = ummu_host_wait_page_ready(h, 0);
        });
        check(wait_until([] {
                  return g_host_block_if_equal_sleep_entries >= 1;
              }, 5000),
              "fault-fail: waiter sleeping on page_wait");
        check(c->state() == ummu::chunk_state::swapped &&
                  c->real_address == slot &&
                  c->has_flag(ummu::chunk_flags::kOnDma),
              "fault-fail: latched while gated");
        const uint64_t pop0 = g_host_bq_pop_all_calls;
        e.disk.open_gate();
        ta.join();
        tb.join();
        check_i64(rc_a, -static_cast<int>(EIO),
                  "fault-fail: swapoff rollback -EIO");
        check_i64(rc_b, 0,
                  "fault-fail: waiter woken then swapin succeeds");
        check(c->state() == ummu::chunk_state::resident &&
                  verify_pattern(c->real_address, kPage, 0x8A) &&
                  !c->has_flag(ummu::chunk_flags::kOnDma) &&
                  c->pin_count == 0,
              "fault-fail: resident/data after retry");
        check_u64(g_host_block_if_equal_timeouts, 0,
                  "fault-fail: no timeout/lost wake");
        check(g_host_bq_pop_all_calls > pop0,
              "fault-fail: failure rollback wakes waiters");
        check(e.st->is_active() && e.st->swapped_chunks() == 0 &&
                  e.st->free_slots() == free_slots + 1 &&
                  global_swap_storages[0] == e.st &&
                  e.disk.window_count() == 1,
              "fault-fail: storage active, slot freed by waiter swapin");
        vm_stat_snapshot vm{};
        vm_stat_snapshot_read(&vm);
        check_u64(vm.swap_total_pages, 15,
                  "fault-fail: SwapTotal still active storage");
        check_u64(vm.swap_free_pages, 15,
                  "fault-fail: SwapFree restored after waiter swapin");
        check_u64(vm.pswpin_pages - vm_before.pswpin_pages, 1,
                  "fault-fail: only waiter swapin counted pswpin");

        g_host_block_if_equal_blocking = false;
        e.disk.reset_stats();
        check_i64(e.st->swapoff(), 0, "fault-fail: cleanup empty swapoff");
        cleanup_env(e);
        check(global_table_empty(), "fault-fail: final clean");
        check_u64(g_host_fpa_outstanding_bytes, 0,
                  "fault-fail: FPA balanced");
    }
}

/* OFF-ZA-01：swapoff 堆分配 O(1)（1 chunk vs 8 chunks 增量相等且很小）。 */
uint64_t measure_swapoff_heap_allocs(int nchunks)
{
    env_t e;
    if (!env_init(e, false, 16, 16)) return UINT64_MAX;
    content_host_t* h = make_host(e, static_cast<uint64_t>(nchunks) * kPage);
    if (h == nullptr) { cleanup_env(e); return UINT64_MAX; }
    bool ok = true;
    for (int i = 0; i < nchunks; ++i) {
        const uint8_t seed = static_cast<uint8_t>(0x10 + i);
        chunk* c = create_resident(e, h, static_cast<uint64_t>(i) * kPage, 0,
                                   seed);
        if (c == nullptr || !track_swapout(e, h, c, seed)) {
            ok = false;
            break;
        }
    }
    if (!ok) { cleanup_env(e); return UINT64_MAX; }
    const uint64_t h0 = g_heap_allocs.load(std::memory_order_acquire);
    const int rc = e.st->swapoff();
    const uint64_t h1 = g_heap_allocs.load(std::memory_order_acquire);
    check_i64(rc, 0, "za01: measured swapoff success");
    check(verify_tracked_resident(e, "za01: data"), "za01: verify");
    cleanup_env(e);
    return h1 - h0;
}

void test_zero_alloc_window()
{
    const uint64_t d1 = measure_swapoff_heap_allocs(1);
    const uint64_t d8 = measure_swapoff_heap_allocs(8);
    check(d1 != UINT64_MAX && d8 != UINT64_MAX, "za01: measurements valid");
    check(d1 == d8, "za01: heap alloc count O(1) independent of chunk count");
    check(d1 > 0 && d1 <= 8, "za01: fixed small metadata allocation count");
    check(global_table_empty(), "za01: final global empty");
    check_u64(g_host_fpa_outstanding_bytes, 0, "za01: FPA balanced");
    check_u64(g_host_fpa_bad_frees, 0, "za01: no bad frees");
}

void reset_blocking_state()
{
    /* 清 stub 计数但保留 hook 为空；bq 计数本身就是观测面。 */
    g_host_block_if_equal_sleep_entries = 0;
    g_host_block_if_equal_timeouts = 0;
}

} // namespace

int main()
{
    check(ummu_init() == 0, "init: ummu_init");
    check(ummu_tree_registry_init(64) == 0, "init: tree registry");
    reset_runtime_controls();

    test_empty_swapoff_and_reuse();
    reset_runtime_controls();
    test_multi_host_drain_and_counters();
    reset_runtime_controls();
    test_multi_order_descending_alloc();
    reset_runtime_controls();
    test_fragmented_swapoff();
    reset_runtime_controls();
    test_mixed_states_and_two_area_isolation();
    reset_runtime_controls();
    test_fpa_failure_matrix();
    reset_runtime_controls();
    test_io_failure_multibatch();
    reset_runtime_controls();
    test_phase1_metadata_alloc_failure();
    reset_runtime_controls();
    test_concurrent_swapoff_rounds(20);
    reset_runtime_controls();
    test_inflight_swapout_inflight_swapin();
    reset_runtime_controls();
    test_fault_waiters_success_and_failure();
    reset_runtime_controls();
    test_zero_alloc_window();

    std::printf("##SWAPOFF_HOST_RESULT## pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
