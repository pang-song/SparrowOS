// phase6_concurrency_host_test.cpp — 0.2.3 阶段6 多 AS/多岛并发与 teardown 竞态宿主验收
//
// 覆盖：
//   · R1 rmap 快照：跨多 AS 保活引用（as_try_get_reclaim）、bind_id 升序
//     分批游标、零分配、AS dying 跳过、binding 几何变更后版本重采；
//   · 多 AS unmap-first 顺序：先 disable 全部 AS + 同步 invalidate ACK，期间
//     chunk 仍 RESIDENT，全部 PTE/map_count 归零后由 latched swapout 翻转；
//     回收路径零堆分配（碎片化多 interval swap 夹具贯穿）；
//   · 确定性屏障（mutex/cv，无 sleep）编排并发 munmap/teardown 交错：
//     回收线程持 AS 回收引用进入 disable 时暂停；另一线程置 dying、drain
//     refs、unbind interval/rmap；释放后回收安全完成、不改写新对象；
//   · 借闸/借用 alias 在源页换出前失效：alias 被 pin 时源页延迟不换出，
//     归还 pin 后 retire 归还 borrow_count，源页下一轮成功换出；随后私有读
//     回退 read_kernel 触发源页换入数据一致；
//   · 共享 tmpfs 页被多 AS 映射后并发换入：真实申请 kOnDma latch 单赢家
//     （其它线程真阻塞在 page_wait 条件变量上，不重复分配帧），完成后唤醒
//     全部；换入失败时清 latch + wake_all 唤醒全部等待者，可重试成功。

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
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"
#include "memory/AddresSpace.h"
#include "abi/usercall_abi.h"
#include "Scheduler/process.h"
#include "Scheduler/sleep_sync.h"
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
#include <vector>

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

/* tmpfs 页数据面 OS 钩子：共享 FPA 宿主桩，保证与 swap 引擎帧对账一致。 */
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
extern AddressSpace* host_fake_as_ptr();
extern AddressSpace* host_fake_as_new();
extern void host_fake_as_reset();
extern void host_fake_as_reset_state(AddressSpace* as);
extern uint64_t host_fake_as_pte_count();
extern uint64_t host_fake_as_pte_count_for(AddressSpace* as);
extern void host_fake_as_set_pte_accessed_for(AddressSpace* as, uint64_t vpn,
                                              bool accessed);
extern bool host_fake_as_pte_accessed_for(AddressSpace* as, uint64_t vpn);
extern uint64_t g_host_fake_as_disable_calls;
extern uint64_t g_host_fake_as_invalidate_calls;
extern uint64_t g_host_fake_as_invalidate_pages;
extern uint64_t g_host_fake_as_scan_ad_calls;
extern void (*g_host_fake_as_disable_hook)(uint64_t vpn, uint64_t npages);
extern void (*g_host_fake_as_disable_hook_as)(AddressSpace* as, uint64_t vpn,
                                              uint64_t npages);
extern void (*g_host_fake_as_invalidate_hook_as)(AddressSpace* as, uint64_t vpn,
                                                 uint64_t npages);
extern uint64_t g_host_bq_pop_all_calls;
extern uint64_t g_host_bq_flush_pending_calls;
extern uint64_t g_host_block_if_equal_calls;
extern void (*g_host_block_if_equal_hook)(task_wait_queue* q,
                                          uint64_t* checker, uint64_t token);
extern bool g_host_block_if_equal_blocking;
extern uint64_t g_host_block_if_equal_sleep_entries;
extern uint64_t g_host_block_if_equal_timeouts;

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
        std::printf("##PHASE6_CONCURRENCY_FAIL## %s\n", what);
    }
}

void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) ++g_pass;
    else {
        ++g_fail;
        std::printf("##PHASE6_CONCURRENCY_FAIL## %s: got=%llu want=%llu\n",
                    what, (unsigned long long)got, (unsigned long long)want);
    }
}

void check_i64(int64_t got, int64_t want, const char* what)
{
    if (got == want) ++g_pass;
    else {
        ++g_fail;
        std::printf("##PHASE6_CONCURRENCY_FAIL## %s: got=%lld want=%lld\n",
                    what, (long long)got, (long long)want);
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
    for (uint64_t i = 0; i < bytes; ++i) {
        p[i] = static_cast<uint8_t>(seed ^ (i & 0xFFu) ^
                                    static_cast<uint8_t>(i >> 8));
    }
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

/* 碎片化多 interval swap 环境（与 phase5 共用夹具形式）。 */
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
    if (e.disk.open_window(e.dev, 0, 2048, "swapfrag6") != kblk::status::ok)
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
    return h->ops->chunk_load_or_found(h, off, out) == 0 && out != nullptr &&
           *out != nullptr;
}

struct binding_env {
    process_vm_table vm{};
    ummu_interval_t* iv = nullptr;
};

/* 在指定 AS 上建 binding（host 不映射 PTE，除非随后 faultin）。 */
bool bind_host_as(binding_env* be, AddressSpace* as, content_host_t* h,
                  uint64_t vbase, uint64_t npages, uint64_t host_off,
                  bool write = true)
{
    be->vm.address_space = as;
    if (ummu_interval_create(vbase, npages, make_prot(write), &be->iv) != 0 ||
        be->iv == nullptr) {
        return false;
    }
    be->iv->owner_slot = &be->vm;
    return ummu_bind(be->iv, h, vbase, npages * kPage, host_off) == 0;
}

void unbind_env(binding_env* be)
{
    if (be->iv != nullptr) {
        (void)ummu_unbind_all(be->iv);
        (void)ummu_interval_destroy(be->iv);
        be->iv = nullptr;
    }
}

bool faultin_bind(AddressSpace* as, content_host_t* h,
                  ummu_interval_t* iv, uint64_t va, bool write)
{
    ummu_faultin_req req{};
    req.as = as;
    req.host = h;
    req.vbase = iv->vbase;
    req.bytes = iv->vend - iv->vbase;
    req.host_off = 0;
    req.vend = iv->vend;
    req.vaddr = va;
    req.prot = iv->prot;
    req.write_fault = write;
    return ummu_faultin_page(&req, nullptr) == 0;
}

/* 确定性屏障：回收线程在假 AS disable 钩子暂停，主线程检查/推进。 */
struct pause_hook {
    std::mutex mu;
    std::condition_variable cv;
    bool reached = false;
    bool release = false;
    AddressSpace* watch_as = nullptr;
    binding_t* mutate_binding = nullptr;
    bool mutate_once = false;
    bool mutated = false;
    uint64_t mutate_bytes = 0;
    int pause_calls = 0;
    struct event_t { AddressSpace* as; int kind; }; /* 0=disable 1=inval */
    event_t events[64];
    int event_count = 0;
    void record(AddressSpace* as, int kind)
    {
        if (event_count < 64) {
            events[event_count].as = as;
            events[event_count].kind = kind;
            ++event_count;
        }
    }
};

pause_hook* g_pause_hook = nullptr;
chunk* g_observe_chunk = nullptr;
bool g_observe_chunk_resident = true;

void pause_disable_hook_as(AddressSpace* as, uint64_t vpn, uint64_t npages)
{
    pause_hook* ph = g_pause_hook;
    if (ph == nullptr) return;
    if (g_observe_chunk != nullptr) {
        if (g_observe_chunk->state() != ummu::chunk_state::resident)
            g_observe_chunk_resident = false;
    }
    if (ph->mutate_binding != nullptr && !ph->mutated &&
        as == ph->watch_as) {
        ph->mutated = true;
        (void)ummu_binding_resize(ph->mutate_binding, ph->mutate_bytes);
    }
    if (as != ph->watch_as) {
        std::lock_guard<std::mutex> lk(ph->mu);
        ph->record(as, 0);
        return;
    }
    std::unique_lock<std::mutex> lk(ph->mu);
    ph->record(as, 0);
    ph->reached = true;
    ++ph->pause_calls;
    ph->cv.notify_all();
    ph->cv.wait(lk, [&] { return ph->release; });
    (void)vpn;
    (void)npages;
}

void pause_invalidate_hook_as(AddressSpace* as, uint64_t vpn, uint64_t npages)
{
    pause_hook* ph = g_pause_hook;
    if (ph == nullptr) return;
    if (g_observe_chunk != nullptr) {
        if (g_observe_chunk->state() != ummu::chunk_state::resident)
            g_observe_chunk_resident = false;
    }
    std::lock_guard<std::mutex> lk(ph->mu);
    ph->record(as, 1);
    (void)vpn;
    (void)npages;
}

/* ── 1) R1 rmap 快照保活/游标/版本 ── */
void test_rmap_snapshot_keepalive_version()
{
    host_fake_as_reset();
    content_host_t* h = nullptr;
    check(ummu_host_zero_create(2 * kPage, &h) == 0 && h != nullptr,
          "snap: create host");
    if (h == nullptr) return;
    chunk* c = nullptr;
    check(load_pinned(h, 0, &c), "snap: load page0");
    if (c != nullptr) {
        fill_pattern(c->real_address, kPage, 0x2A);
        ummu_chunk_put(h, c, 0);
    }

    AddressSpace* as1 = host_fake_as_new();
    AddressSpace* as2 = host_fake_as_new();
    binding_env b1{}, b2{};
    check(bind_host_as(&b1, as1, h, 0x40000, 2, 0, true),
          "snap: bind as1");
    check(bind_host_as(&b2, as2, h, 0x50000, 2, 0, true),
          "snap: bind as2");

    ummu_rmap_snap snaps[8];
    uint64_t cur = 0;
    const uint64_t heap0 = g_heap_allocs.load(std::memory_order_relaxed);
    int n = ummu_host_rmap_snapshot(h, 0, kPage, UMMU_UNMAP_OWNED, &cur,
                                    snaps, 8);
    const uint64_t heap1 = g_heap_allocs.load(std::memory_order_relaxed);
    check(n == 2, "snap: two AS bindings for page0");
    check_u64(heap1, heap0, "snap: zero heap alloc");
    if (n == 2) {
        check(snaps[0].bind_id != 0 && snaps[1].bind_id != 0 &&
                  snaps[0].bind_id != snaps[1].bind_id,
              "snap: distinct monotonic bind ids");
        check(snaps[0].as == as1 || snaps[0].as == as2,
              "snap: as pointer copied");
        check(snaps[0].vpn == (snaps[0].vbase >> 12),
              "snap: vpn geometry");
        check_u64(snaps[0].npages, 1, "snap: target page intersection pages");
        /* bind_id 升序（游标可单调推进） */
        check(snaps[0].bind_id < snaps[1].bind_id,
              "snap: bind_id ascending batch order");
        for (int i = 0; i < n; ++i) {
            check_u64(snaps[i].as->as_reclaim_refs(), 1,
                      "snap: AS reclaim ref held");
            snaps[i].as->as_put_reclaim();
            check_u64(snaps[i].as->as_reclaim_refs(), 0,
                      "snap: AS reclaim ref released");
        }
    }

    /* cap=1 分批游标：两批拿到两个不同 id，然后归零。 */
    cur = 0;
    uint64_t got_ids[2] = {};
    int got_n = 0;
    for (int i = 0; i < 3; ++i) {
        ummu_rmap_snap one{};
        const int r = ummu_host_rmap_snapshot(h, 0, kPage, UMMU_UNMAP_OWNED,
                                              &cur, &one, 1);
        if (r < 0) { check(false, "snap: batch rc"); break; }
        if (r == 1) {
            check(one.as != nullptr, "snap: batch as");
            if (got_n < 2) got_ids[got_n] = one.bind_id;
            ++got_n;
            one.as->as_put_reclaim();
        }
    }
    check(got_n == 2, "snap: cap=1 two batches");
    check(got_ids[0] != 0 && got_ids[0] < got_ids[1],
          "snap: batched ids strictly increase");

    /* as1 置 dying：快照跳过其 binding，不产生引用。 */
    as1->as_begin_destroy();
    cur = 0;
    n = ummu_host_rmap_snapshot(h, 0, kPage, UMMU_UNMAP_OWNED, &cur, snaps, 8);
    check(n == 1 && snaps[0].as == as2, "snap: dying AS skipped");
    if (n == 1) snaps[0].as->as_put_reclaim();

    /* 版本复核：resize 改几何/递增 bind_id 后，旧项失效、新 id 被重新采到。 */
    uint64_t old_cur = 0;
    ummu_rmap_snap old_snap{};
    const int on = ummu_host_rmap_snapshot(h, 0, kPage, UMMU_UNMAP_OWNED,
                                           &old_cur, &old_snap, 1);
    check(on == 1 && old_snap.as == as2, "snap: snapshot as2 before resize");
    const uint64_t old_id = old_snap.bind_id;
    if (on == 1) old_snap.as->as_put_reclaim();

    binding_t* b2node = b2.iv->bindings.front();
    check(ummu_binding_resize(b2node, kPage) == 0, "snap: resize binding");
    check(b2node->bind_id != old_id, "snap: resize bumps bind_id");

    uint64_t new_cur = 0;
    ummu_rmap_snap new_snap{};
    const int nn = ummu_host_rmap_snapshot(h, 0, kPage, UMMU_UNMAP_OWNED,
                                           &new_cur, &new_snap, 1);
    check(nn == 1 && new_snap.as == as2, "snap: resized binding resampled");
    check(nn == 1 && new_snap.bind_id != old_id &&
              new_snap.bytes == kPage,
          "snap: new version/geometry observed");
    if (nn == 1) new_snap.as->as_put_reclaim();

    /* 缩到 page0 后 page1 不再有 binding 覆盖。 */
    cur = 0;
    n = ummu_host_rmap_snapshot(h, kPage, kPage, UMMU_UNMAP_OWNED, &cur,
                                snaps, 8);
    check(n == 0, "snap: shortened binding no longer covers page1");

    unbind_env(&b1);
    unbind_env(&b2);
    ummu_host_put(h);
}

/* 观察 chunk 在禁用/失效期间尚未翻转的钩子上下文（复用 pause_hook 的
 * g_observe_chunk）。 */
void test_multi_as_unmap_first_ordering()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    host_fake_as_reset();
    swap_env se;
    check(swap_env_init(se), "order: swap env init");
    if (!se.ok) return;

    content_host_t* h = nullptr;
    check(ummu_host_zero_create(kPage, &h) == 0 && h != nullptr,
          "order: host create");
    if (h == nullptr) { swap_env_cleanup(se); return; }
    AddressSpace* as1 = host_fake_as_new();
    AddressSpace* as2 = host_fake_as_new();
    binding_env b1{}, b2{};
    check(bind_host_as(&b1, as1, h, 0x40000, 1, 0, true), "order: bind as1");
    check(bind_host_as(&b2, as2, h, 0x50000, 1, 0, true), "order: bind as2");
    check(faultin_bind(as1, h, b1.iv, 0x40000, true), "order: fault as1");
    check(faultin_bind(as2, h, b2.iv, 0x50000, true), "order: fault as2");
    chunk* c = find_chunk(h, 0);
    check(c != nullptr && c->map_count == 2, "order: map_count 2");
    if (c != nullptr) fill_pattern(c->real_address, kPage, 0x66);
    check_u64(host_fake_as_pte_count_for(as1), 1, "order: as1 PTE");
    check_u64(host_fake_as_pte_count_for(as2), 1, "order: as2 PTE");
    clear_accessed(h, 0);

    /* 首次 disable（as1）时改 binding bytes 同值但 bump bind_id → 版本复核
     * 必须重采并重新清一次，最终仍收敛。 */
    pause_hook ph{};
    ph.watch_as = as1;
    ph.release = true;      /* 不暂停，只记事件/变更版本 */
    ph.mutate_binding = b1.iv->bindings.front();
    ph.mutate_bytes = kPage;
    g_pause_hook = &ph;
    g_observe_chunk = c;
    g_observe_chunk_resident = true;
    g_host_fake_as_disable_hook_as = pause_disable_hook_as;
    g_host_fake_as_invalidate_hook_as = pause_invalidate_hook_as;

    const uint64_t heap0 = g_heap_allocs.load(std::memory_order_relaxed);
    content_mem_wiring_result res{};
    const int wrc = h->ops->mem_wiring(h, 1, &res);
    const uint64_t heap1 = g_heap_allocs.load(std::memory_order_relaxed);

    g_host_fake_as_disable_hook_as = nullptr;
    g_host_fake_as_invalidate_hook_as = nullptr;
    g_observe_chunk = nullptr;

    check(wrc == 0, "order: mem_wiring rc0");
    check_u64(heap1, heap0, "order: reclaim zero heap alloc");
    check_u64(res.reclaimed_pages, 1, "order: reclaimed 1 page");
    check(g_observe_chunk_resident,
          "order: chunk stayed RESIDENT during disable/invalidate");
    check(c != nullptr && c->state() == ummu::chunk_state::swapped,
          "order: chunk SWAPPED after all ACKs");
    check_u64(c ? c->map_count : 9, 0, "order: map_count 0");
    check_u64(c ? c->pin_count : 9, 0, "order: pin_count 0");
    check_u64(host_fake_as_pte_count_for(as1), 0, "order: as1 PTE cleared");
    check_u64(host_fake_as_pte_count_for(as2), 0, "order: as2 PTE cleared");
    check_u64(as1->as_reclaim_refs(), 0, "order: as1 refs released");
    check_u64(as2->as_reclaim_refs(), 0, "order: as2 refs released");
    check(ph.mutated, "order: version mutation invoked during unmap");
    bool saw_inv1 = false, saw_inv2 = false;
    bool saw_dis1 = false, saw_dis2 = false;
    for (int i = 0; i < ph.event_count; ++i) {
        const auto& e = ph.events[i];
        if (e.as == as1 && e.kind == 0) saw_dis1 = true;
        if (e.as == as1 && e.kind == 1) saw_inv1 = true;
        if (e.as == as2 && e.kind == 0) saw_dis2 = true;
        if (e.as == as2 && e.kind == 1) saw_inv2 = true;
    }
    check(saw_dis1 && saw_dis2, "order: both AS disabled");
    check(saw_inv1 && saw_inv2, "order: both AS TLB invalidated sync");
    check(ph.pause_calls >= 2,
          "order: version change forced resnapshot/recheck");

    unbind_env(&b1);
    unbind_env(&b2);
    ummu_host_put(h);
    swap_env_cleanup(se);
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "order: FPA balanced");
}

/* ── 3) 确定性屏障并发 munmap/teardown 与回收交错 + drain ── */
void test_concurrent_munmap_teardown_drain()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    host_fake_as_reset();
    content_host_t* h = nullptr;
    check(ummu_host_zero_create(kPage, &h) == 0 && h != nullptr,
          "race: host create");
    if (h == nullptr) return;
    chunk* c = nullptr;
    check(load_pinned(h, 0, &c), "race: load chunk");
    if (c != nullptr) {
        fill_pattern(c->real_address, kPage, 0x71);
        ummu_chunk_put(h, c, 0);
    }
    AddressSpace* as1 = host_fake_as_new();
    binding_env b1{};
    check(bind_host_as(&b1, as1, h, 0x60000, 1, 0, true),
          "race: bind host");
    check(faultin_bind(as1, h, b1.iv, 0x60000, true),
          "race: faultin PTE");
    check_u64(host_fake_as_pte_count_for(as1), 1, "race: PTE present");
    check_u64(c ? c->map_count : 0, 1, "race: map_count 1");
    clear_accessed(h, 0);

    pause_hook ph{};
    ph.watch_as = as1;
    g_pause_hook = &ph;
    g_observe_chunk = c;
    g_observe_chunk_resident = true;
    g_host_fake_as_disable_hook_as = pause_disable_hook_as;
    g_host_fake_as_invalidate_hook_as = pause_invalidate_hook_as;

    ummu_unmap_result ur{};
    std::atomic<int> unmap_rc{-99};
    std::thread worker([&] {
        unmap_rc.store(ummu_host_unmap_range_filtered(
                           h, 0, kPage, UMMU_UNMAP_OWNED, &ur),
                       std::memory_order_release);
    });

    /* 等回收线程进入 disable 钩子（已持 AS 回收引用、尚未清 PTE）。 */
    {
        std::unique_lock<std::mutex> lk(ph.mu);
        check(ph.cv.wait_for(lk, std::chrono::seconds(5),
                             [&] { return ph.reached; }),
              "race: unmap reached disable hook");
        /* 在屏障内模拟 teardown 开始 + drain 观察线程。 */
        as1->as_begin_destroy();
        check(as1->as_reclaim_dying(), "race: AS marked dying");
        check(!as1->as_try_get_reclaim(), "race: dying rejects new refs");
        check_u64(as1->as_reclaim_refs(), 1,
                  "race: in-flight reclaim ref visible while paused");
    }

    /* 新快照因 dying 直接跳过（不向已开始 teardown 的 AS 再发操作）。 */
    {
        uint64_t cur = 0;
        ummu_rmap_snap s{};
        const int n = ummu_host_rmap_snapshot(h, 0, kPage, UMMU_UNMAP_OWNED,
                                              &cur, &s, 1);
        check(n == 0, "race: dying AS produces no new snapshot/ref");
    }

    /* 并发 munmap 风格解绑：持 vm 写锁删 interval/rmap（回收线程仍持快照值
     * 与 AS 引用，稍后回 host.lock 复核版本不存在并只扣自身 map_count）。 */
    {
        spinrwlock_interrupt_about_write_guard g(b1.vm.lock);
        check(ummu_unbind_all(b1.iv) == 0, "race: concurrent unbind");
    }
    check(ummu_interval_destroy(b1.iv) == 0, "race: concurrent destroy iv");
    b1.iv = nullptr;
    check_u64(as1->as_reclaim_refs(), 1,
              "race: unbind does not steal in-flight AS ref");

    /* 独立 drain 线程：等价 process_release_resources 的有界让出等待。 */
    std::atomic<bool> drain_started{false};
    std::atomic<bool> drained{false};
    std::thread drain([&] {
        drain_started.store(true, std::memory_order_release);
        while (as1->as_reclaim_refs() != 0) {
            std::this_thread::yield();
        }
        drained.store(true, std::memory_order_release);
    });
    while (!drain_started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    for (int i = 0; i < 64 && !drained.load(std::memory_order_acquire); ++i)
        std::this_thread::yield();
    check(!drained.load(std::memory_order_acquire),
          "race: drain blocks while reclaim ref in flight");

    /* 放行回收线程：清 PTE + 同步 invalidate，回锁只扣仍 live 的同一 chunk
     * map_count（指标身份已不存在于 rmap → 版本复核 false 但不再有新快照）。 */
    {
        std::lock_guard<std::mutex> lk(ph.mu);
        ph.release = true;
        ph.cv.notify_all();
    }
    worker.join();
    drain.join();
    check(drained.load(std::memory_order_acquire),
          "race: drain completes after reclaim ref released");
    check(unmap_rc.load(std::memory_order_acquire) == 0,
          "race: paused unmap completes rc0 after concurrent unbind");
    check_u64(ur.pte_cleared, 1, "race: PTE cleared with held AS ref");
    check_u64(host_fake_as_pte_count_for(as1), 0,
              "race: dying AS PTE cleared safely");
    check_u64(as1->as_reclaim_refs(), 0, "race: AS refs zero after drain");
    check_u64(c ? c->map_count : 9, 0, "race: chunk map_count decremented");
    check(g_observe_chunk_resident,
          "race: chunk not state-flipped by unmap only");

    g_host_fake_as_disable_hook_as = nullptr;
    g_host_fake_as_invalidate_hook_as = nullptr;
    g_observe_chunk = nullptr;
    g_pause_hook = nullptr;

    ummu_host_put(h);
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "race: FPA balanced");
}

/* ── 4) 借用 alias 退休 vs 源页换出/换入 ── */
void test_borrowed_alias_retire_vs_source_swap()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    host_fake_as_reset();
    swap_env se;
    check(swap_env_init(se), "borrow6: swap env init");
    if (!se.ok) return;

    vfs_view_t* view = vfs_view_create();
    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 256, 64 };
    check(view != nullptr && vfs_mount_tmpfs(view, "/", &opts, &root) == 0,
          "borrow6: mount tmpfs");
    if (view == nullptr || root == nullptr) { swap_env_cleanup(se); return; }
    inode_t* root_ino = root->mnt_sb->s_root->d_inode;
    file_t* f = nullptr;
    check(vfs_open(view, {nullptr, "/src6"}, {O_CREAT | O_RDWR, 0644}, &f) == 0 &&
              f != nullptr,
          "borrow6: create /src6");
    if (f == nullptr) { vfs_view_put(view); swap_env_cleanup(se); return; }
    inode_t* src = f->f_inode;
    uint8_t p0[4096];
    for (uint64_t i = 0; i < sizeof p0; ++i)
        p0[i] = static_cast<uint8_t>(0x33 ^ (i & 0xFF) ^
                                     static_cast<uint8_t>(i >> 8));
    check(tmpfs_pages_write(src, 0, p0, sizeof p0) == 4096,
          "borrow6: source write page");
    clear_accessed(&src->host, 0);

    content_host_t* ph = nullptr;
    check(vfs_private_file_create(src, {0, 4096, 4096},
                                  PRIVATE_FILE_USER_MAP, &ph) == 0 &&
              ph != nullptr,
          "borrow6: create private host");
    if (ph == nullptr) {
        vfs_file_put(f); vfs_view_put(view); swap_env_cleanup(se); return;
    }
    AddressSpace* as = host_fake_as_new();
    binding_env be{};
    const uint64_t vbase = 0x70000;
    check(bind_host_as(&be, as, ph, vbase, 1, 0, false),
          "borrow6: bind private ro");
    check(faultin_bind(as, ph, be.iv, vbase, false),
          "borrow6: ro faultin creates alias PTE");
    chunk* alias = find_chunk(ph, 0);
    chunk* src0 = find_chunk(&src->host, 0);
    check(alias != nullptr && alias->state() == ummu::chunk_state::borrowed &&
              alias->map_count == 1 && src0 != nullptr &&
              src0->borrow_count == 1,
          "borrow6: alias mapped + borrow_count1");
    /* 额外 pin 住 alias（模拟 in-flight alias fault），使其一直未退休。 */
    chunk* apin = nullptr;
    check(ph->ops->chunk_load_or_found_ro(ph, 0, &apin) == 0 &&
              apin == alias && alias->pin_count == 1,
          "borrow6: in-flight alias pin held");

    /* 源页换出尝试：借闸撤 alias PTE/TLB，但 alias pin>0 → orphan 保留
     * borrow_count → 源页延迟不换出（不置 latch）。 */
    content_mem_wiring_result res{};
    const int urc = src->host.ops->mem_wiring(&src->host, 1, &res);
    check(urc < 0, "borrow6: source reclaim deferred (orphan alias pin)");
    check_u64(res.reclaimed_pages, 0, "borrow6: no source swapped while alias orphan");
    check(src0 != nullptr && src0->state() == ummu::chunk_state::resident &&
              src0->borrow_count == 1 &&
              !src0->has_flag(ummu::chunk_flags::kOnDma),
          "borrow6: source kept RESIDENT, borrow retained, no stale latch");
    check(find_chunk(ph, 0) == nullptr, "borrow6: alias detached from private tree");
    check(alias->has_flag(ummu::chunk_flags::kDetached) && alias->pin_count == 1,
          "borrow6: alias marked detached holding orphan pin");
    check_u64(host_fake_as_pte_count_for(as), 0,
              "borrow6: alias PTE cleared before retire");
    check_u64(src0 ? src0->map_count : 9, 0, "borrow6: source map_count 0");
    check_u64(as->as_reclaim_refs(), 0, "borrow6: AS refs balanced");

    /* 归还 in-flight pin → retire_borrowed 归还 borrow_count 并删除 alias。 */
    ummu_chunk_put(ph, apin, 0);
    check(src0 != nullptr && src0->borrow_count == 0,
          "borrow6: borrow_count returned on pin zero retire");

    /* 下一轮源页成功换出；随后 private 读走 read_kernel 被动换入源页。 */
    clear_accessed(&src->host, 0);
    content_mem_wiring_result res2{};
    check(src->host.ops->mem_wiring(&src->host, 1, &res2) == 0 &&
              res2.reclaimed_pages == 1,
          "borrow6: source swapout succeeds after alias retire");
    check(src0 != nullptr && src0->state() == ummu::chunk_state::swapped &&
              src0->borrow_count == 0,
          "borrow6: source SWAPPED cleanly");
    check_u64(se.st->swapped_chunks(), 1, "borrow6: storage swapped_chunks 1");

    chunk* pc = nullptr;
    check(ph->ops->chunk_load_or_found_ro(ph, 0, &pc) == 0 && pc != nullptr,
          "borrow6: private read seeds fallback");
    if (pc != nullptr) {
        check(pc->state() == ummu::chunk_state::resident &&
                  chunk_borrow_source(*pc) == nullptr,
              "borrow6: fallback owned page, not alias");
        check(verify_pattern(pc->real_address, kPage, 0x33),
              "borrow6: fallback data matches source");
        ummu_chunk_put(ph, pc, 0);
    }
    check(src0 != nullptr && src0->state() == ummu::chunk_state::resident,
          "borrow6: source swapped in by read_kernel");

    /* 清理：截断并核对帧。 */
    uint8_t tmpb[16];
    check(tmpfs_pages_read(src, 0, tmpb, sizeof tmpb) ==
              static_cast<int64_t>(sizeof tmpb),
          "borrow6: source read after swapin");
    unbind_env(&be);
    ummu_host_put(ph);
    check(vfs_truncate(view, nullptr, "/src6", 0) == 0, "borrow6: truncate");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "borrow6: FPA balanced");
    vfs_file_put(f);
    check(vfs_unlink(view, nullptr, "/src6") == 0, "borrow6: unlink");
    root_ino->i_nlink = 0;
    check(vfs_umount(view, root) == 0, "borrow6: umount");
    vfs_view_put(view);
    swap_env_cleanup(se);
}

/* ── 5) 共享 tmpfs 多 AS 并发换入：单 latch + 真阻塞 page_wait + 失败唤醒 ── */
struct shared_reader_ctx {
    inode_t* ino = nullptr;
    int nthreads = 4;
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<int> ok_count{0};
    std::atomic<int> err_count{0};
    std::atomic<int> bad_data{0};
    std::atomic<int> last_rc{0};
};

void shared_reader_thread(shared_reader_ctx* ctx, int idx)
{
    (void)idx;
    ctx->ready.fetch_add(1, std::memory_order_release);
    while (!ctx->go.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    uint8_t buf[4096];
    const int64_t r = tmpfs_pages_read(ctx->ino, 0, buf, sizeof buf);
    ctx->last_rc.store(static_cast<int>(r), std::memory_order_release);
    if (r != 4096) {
        ctx->err_count.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    for (uint64_t i = 0; i < sizeof buf; ++i) {
        const uint8_t want = static_cast<uint8_t>(
            0x55 ^ (i & 0xFF) ^ static_cast<uint8_t>(i >> 8));
        if (buf[i] != want) {
            ctx->bad_data.fetch_add(1, std::memory_order_relaxed);
            break;
        }
    }
    ctx->ok_count.fetch_add(1, std::memory_order_release);
}

void test_shared_tmpfs_concurrent_swapin()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    host_fake_as_reset();
    swap_env se;
    check(swap_env_init(se), "shared6: swap env init");
    if (!se.ok) return;

    vfs_view_t* view = vfs_view_create();
    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 256, 64 };
    check(view != nullptr && vfs_mount_tmpfs(view, "/", &opts, &root) == 0,
          "shared6: mount tmpfs");
    if (view == nullptr || root == nullptr) { swap_env_cleanup(se); return; }
    inode_t* root_ino = root->mnt_sb->s_root->d_inode;
    file_t* f = nullptr;
    check(vfs_open(view, {nullptr, "/sh6"}, {O_CREAT | O_RDWR, 0644}, &f) == 0 &&
              f != nullptr,
          "shared6: create /sh6");
    if (f == nullptr) { vfs_view_put(view); swap_env_cleanup(se); return; }
    inode_t* ino = f->f_inode;

    uint8_t wbuf[4096];
    for (uint64_t i = 0; i < sizeof wbuf; ++i)
        wbuf[i] = static_cast<uint8_t>(0x55 ^ (i & 0xFF) ^
                                       static_cast<uint8_t>(i >> 8));
    check(tmpfs_pages_write(ino, 0, wbuf, sizeof wbuf) == 4096,
          "shared6: write tmpfs page");

    /* 同一 tmpfs inode 绑定到两个 AS（多岛共享页）并建立 PTE → 回收 unmap
     * 全部 AS。 */
    AddressSpace* as1 = host_fake_as_new();
    AddressSpace* as2 = host_fake_as_new();
    binding_env b1{}, b2{};
    check(bind_host_as(&b1, as1, &ino->host, 0x80000, 1, 0, false),
          "shared6: bind as1");
    check(bind_host_as(&b2, as2, &ino->host, 0x90000, 1, 0, false),
          "shared6: bind as2");
    check(faultin_bind(as1, &ino->host, b1.iv, 0x80000, false),
          "shared6: fault as1");
    check(faultin_bind(as2, &ino->host, b2.iv, 0x90000, false),
          "shared6: fault as2");
    chunk* c = find_chunk(&ino->host, 0);
    check(c != nullptr && c->map_count == 2, "shared6: map_count 2");
    clear_accessed(&ino->host, 0);
    content_mem_wiring_result wres{};
    check(ino->host.ops->mem_wiring(&ino->host, 1, &wres) == 0 &&
              wres.reclaimed_pages == 1,
          "shared6: swapout of shared tmpfs page");
    check(c != nullptr && c->state() == ummu::chunk_state::swapped,
          "shared6: tmpfs chunk SWAPPED");
    check_u64(host_fake_as_pte_count_for(as1), 0, "shared6: as1 PTE unmap-first");
    check_u64(host_fake_as_pte_count_for(as2), 0, "shared6: as2 PTE unmap-first");
    check_u64(se.st->swapped_chunks(), 1, "shared6: storage sees 1 swapped chunk");

    /* ── A) 并发换入成功：单赢家拿 latch/分配帧/读盘；其余阻塞 page_wait ── */
    g_host_block_if_equal_blocking = true;
    g_host_block_if_equal_sleep_entries = 0;
    g_host_block_if_equal_timeouts = 0;
    se.disk.close_gate();
    se.disk.reset_stats();

    shared_reader_ctx ctx{};
    ctx.ino = ino;
    const int N = 4;
    ctx.nthreads = N;
    std::vector<std::thread> readers;
    readers.reserve(N);
    for (int i = 0; i < N; ++i)
        readers.emplace_back(shared_reader_thread, &ctx, i);
    while (ctx.ready.load(std::memory_order_acquire) < N) {
        std::this_thread::yield();
    }
    const uint64_t alloc_calls0 = __atomic_load_n(&g_host_fpa_alloc_calls,
                                                  __ATOMIC_RELAXED);
    ctx.go.store(true, std::memory_order_release);

    /* 等赢家进入 I/O 等待 + 其余全部睡进 page_wait（真阻塞）。 */
    bool all_sleeping = false;
    for (int spin = 0; spin < 5000000; ++spin) {
        if (__atomic_load_n(&g_host_block_if_equal_sleep_entries,
                            __ATOMIC_RELAXED) >= static_cast<uint64_t>(N - 1) &&
            se.disk.wait_enter_count() >= 1) {
            all_sleeping = true;
            break;
        }
        std::this_thread::yield();
    }
    check(all_sleeping, "shared6: winner in I/O + waiters sleeping on page_wait");
    const uint64_t alloc_calls1 = __atomic_load_n(&g_host_fpa_alloc_calls,
                                                  __ATOMIC_RELAXED);
    check_u64(alloc_calls1 - alloc_calls0, 1,
              "shared6: exactly one swapin frame allocation before wake");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0 + 1),
              "shared6: exactly one swapin frame outstanding");
    check_u64(c ? (c->has_flag(ummu::chunk_flags::kOnDma) ? 1 : 0) : 0, 1,
              "shared6: kOnDma latch held by single winner");
    check_u64(se.st->swap_in_pages(), 0,
              "shared6: no commit before gate opens");

    se.disk.open_gate();
    for (auto& t : readers) t.join();
    check_u64(ctx.ok_count.load(), N, "shared6: all readers succeeded");
    check_u64(ctx.err_count.load(), 0, "shared6: no reader errors");
    check_u64(ctx.bad_data.load(), 0, "shared6: all data checksums match");
    check_u64(g_host_block_if_equal_timeouts, 0,
              "shared6: no page_wait timeout/lost wake");
    check(g_host_block_if_equal_sleep_entries >= static_cast<uint64_t>(N - 1),
          "shared6: waiters really slept until wake_all");
    check_u64(se.st->swap_in_pages(), 1,
              "shared6: single swapin commit for shared page");
    check_u64(se.st->swapped_chunks(), 0, "shared6: swapped_chunks returned 0");
    check(c != nullptr && c->state() == ummu::chunk_state::resident &&
              !c->has_flag(ummu::chunk_flags::kOnDma),
          "shared6: chunk RESIDENT latch clear");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0 + 1),
              "shared6: one resident frame after swapin");
    check_u64(se.st->free_slots(), swap_frag_fixture::total_pages() - 1,
              "shared6: swap slot returned");

    /* ── B) 并发换入失败：清 latch + wake_all 唤醒全部等待者，无泄漏 ── */
    clear_accessed(&ino->host, 0);
    content_mem_wiring_result wres2{};
    check(ino->host.ops->mem_wiring(&ino->host, 1, &wres2) == 0 &&
              wres2.reclaimed_pages == 1,
          "shared6: second swapout for failure injection");
    check(se.st->swapped_chunks() == 1, "shared6: swapped again");
    const uint64_t slot_before = c ? c->real_address : 0;
    const uint64_t free_before = se.st->free_slots();
    const uint64_t in_pages_before = se.st->swap_in_pages();

    se.disk.reset_stats();
    for (int i = 0; i < 32; ++i)
        se.disk.set_fail(i, kblk::status::io_error, 0x66);
    se.disk.close_gate();
    g_host_block_if_equal_sleep_entries = 0;
    g_host_block_if_equal_timeouts = 0;
    shared_reader_ctx fctx{};
    fctx.ino = ino;
    fctx.nthreads = N;
    std::vector<std::thread> freaders;
    freaders.reserve(N);
    for (int i = 0; i < N; ++i)
        freaders.emplace_back(shared_reader_thread, &fctx, i);
    while (fctx.ready.load(std::memory_order_acquire) < N) {
        std::this_thread::yield();
    }
    fctx.go.store(true, std::memory_order_release);
    bool fail_all_sleeping = false;
    for (int spin = 0; spin < 5000000; ++spin) {
        if (__atomic_load_n(&g_host_block_if_equal_sleep_entries,
                            __ATOMIC_RELAXED) >= static_cast<uint64_t>(N - 1) &&
            se.disk.wait_enter_count() >= 1) {
            fail_all_sleeping = true;
            break;
        }
        std::this_thread::yield();
    }
    check(fail_all_sleeping,
          "shared6/fail: winner in I/O + waiters sleeping before failure");
    se.disk.open_gate();
    for (auto& t : freaders) t.join();

    check_u64(fctx.ok_count.load(), 0, "shared6/fail: no reader succeeded");
    check_u64(fctx.err_count.load(), N, "shared6/fail: all readers saw error");
    check_u64(g_host_block_if_equal_timeouts, 0,
              "shared6/fail: waiters woken, no timeout");
    check(g_host_block_if_equal_sleep_entries >= static_cast<uint64_t>(N - 1),
          "shared6/fail: waiters slept before failure wake");
    check(c != nullptr && c->state() == ummu::chunk_state::swapped &&
              !c->has_flag(ummu::chunk_flags::kOnDma) &&
              c->real_address == slot_before,
          "shared6/fail: chunk stays SWAPPED with slot, latch cleared");
    check_u64(se.st->swap_in_pages(), in_pages_before,
              "shared6/fail: no swapin commit");
    check_u64(se.st->free_slots(), free_before,
              "shared6/fail: slot retained");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0),
              "shared6/fail: failed swapin frames all returned");

    /* 清除注入重试成功（阻塞开关关闭走普通重试）。 */
    se.disk.reset_stats();
    g_host_block_if_equal_blocking = false;
    uint8_t rbuf[4096] = {};
    check(tmpfs_pages_read(ino, 0, rbuf, sizeof rbuf) == 4096,
          "shared6/fail: retry read succeeds");
    check(std::memcmp(rbuf, wbuf, sizeof wbuf) == 0,
          "shared6/fail: retry data matches");
    check(c != nullptr && c->state() == ummu::chunk_state::resident,
          "shared6/fail: retry chunk RESIDENT");
    check_u64(se.st->swapped_chunks(), 0, "shared6/fail: retry slot returned");

    unbind_env(&b1);
    unbind_env(&b2);
    check(vfs_truncate(view, nullptr, "/sh6", 0) == 0, "shared6: truncate");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "shared6: FPA balanced");
    vfs_file_put(f);
    check(vfs_unlink(view, nullptr, "/sh6") == 0, "shared6: unlink");
    root_ino->i_nlink = 0;
    check(vfs_umount(view, root) == 0, "shared6: umount");
    vfs_view_put(view);
    swap_env_cleanup(se);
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

    test_rmap_snapshot_keepalive_version();
    test_multi_as_unmap_first_ordering();
    test_concurrent_munmap_teardown_drain();
    test_borrowed_alias_retire_vs_source_swap();
    test_shared_tmpfs_concurrent_swapin();

    std::printf("##PHASE6_CONCURRENCY_HOST_RESULT## pass=%d fail=%d\n",
                g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
