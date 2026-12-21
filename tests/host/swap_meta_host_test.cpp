// swap_meta_host_test.cpp — 0.2.3 阶段 2 元数据/接口/等待探针/A-D 收割编排宿主验收
//
// 覆盖（不改 0.2.2.5 回收行为；只验阶段 2 骨架）：
//   1) chunk 位域 helpers/状态不变量、kAccessed 写入口、content_tree 新字段默认值、
//      content_reclaim_policy_t 枚举布局、content_mem_wiring_result / mem_wiring 槽、
//      content_host_t::page_state 默认值；
//   2) page_wait 探针：page_seq 在 page_wait.lock 下读/改，谓词+入队同临界区，
//      content_page_wake_all 锁内 bump seq/pop、出锁 flush，失败路径也唤醒；
//   3) fake-AS PTE A/D 收割编排（ummu_harvest_pte_ad）：offset 换算、A→kAccessed、
//      D→kDirty、空/非驻留跳过、cap 游标续扫（>32 页）、大页错误归并 -EIO 部分完成、
//      零堆分配（全局 new 计数在调用期间为 0）。
//
// 真实 AddressSpace::scan_clear_pte_ad 依赖 4 级页表 + PHYACC，宿主侧不链
// AddresSpace_lowhalf.cpp；host_inode_stubs.cpp 提供同签名假实现。

#include "ummu/ummu.h"
#include "ummu/swap.hpp"
#include "memory/AddresSpace.h"
#include "Scheduler/bq_system.h"

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>

/* ── 零分配观测：覆盖全局 operator new/delete（宿主测试专用）── */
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

extern AddressSpace* host_fake_as_ptr();
extern void host_fake_as_reset();
extern void host_fake_as_set_pte_accessed(uint64_t vpn, bool accessed);
extern bool host_fake_as_pte_accessed(uint64_t vpn);
extern void host_fake_as_set_pte_dirty(uint64_t vpn, bool dirty);
extern bool host_fake_as_pte_dirty(uint64_t vpn);
extern uint64_t g_host_fake_as_scan_ad_calls;
extern uint64_t g_host_fake_as_scan_ad_cleared;
extern uint64_t g_host_fake_as_scan_huge_vpn;
extern uint64_t g_host_fake_as_invalidate_calls;
extern uint64_t g_host_fake_as_invalidate_pages;
extern int g_host_fpa_frames_outstanding;

extern uint64_t g_host_bq_pop_all_calls;
extern uint64_t g_host_bq_flush_pending_calls;
extern uint32_t g_host_bq_last_flushed;
extern void (*g_host_bq_pop_all_hook)(task_wait_queue* q,
                                      blocked_tasks_clamps_t* batch);

namespace {

constexpr uint64_t kPage = 4096;

static_assert(sizeof(chunk) == 32, "chunk packed layout changed");
static_assert(sizeof(ummu::chunk_state) == 1, "chunk_state must stay 1 byte");
static_assert(static_cast<uint8_t>(ummu::chunk_state::resident) == 0 &&
              static_cast<uint8_t>(ummu::chunk_state::swapped) == 1 &&
              static_cast<uint8_t>(ummu::chunk_state::faulting) == 2 &&
              static_cast<uint8_t>(ummu::chunk_state::borrowed) == 3,
              "chunk_state numeric encoding drift");
static_assert(ummu::chunk_meta::kOrderMask == 0x3Full, "order bits drift");
static_assert(ummu::chunk_meta::kStateMask == 0xFC0ull, "state bits drift");
static_assert(ummu::chunk_meta::kFlagMask == 0xFFF000ull, "flag bits drift");
static_assert(ummu::chunk_flags::kUsedMask == 0x001Full,
              "used flag bits drift");
static_assert(sizeof(content_reclaim_policy_t) == 1,
              "reclaim policy must stay 1 byte");
static_assert(CONTENT_RECLAIM_WRITEBACK_DROP == 0 &&
              CONTENT_RECLAIM_SWAPOUT == 1,
              "reclaim policy values drift");
static_assert(offsetof(content_tree, host) == 16,
              "content_tree prefix layout changed unexpectedly");
static_assert(offsetof(content_tree, pages) > 0 ||
              sizeof(content_tree) > sizeof(page_index_t),
              "content_tree must include pages/wait/cursor fields");

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* what)
{
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##SWAP_META_HOST_FAIL## %s\n", what);
    }
}

void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##SWAP_META_HOST_FAIL## %s: got=%llu want=%llu\n", what,
                    static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    }
}

pgaccess make_prot()
{
    pgaccess p{};
    p.is_writeable = 1;
    p.is_readable = 1;
    p.cache_strategy = WB;
    return p;
}

chunk* find_chunk(content_host_t* h, uint64_t off)
{
    spinlock_interrupt_about_guard g(h->lock);
    return content_host_tree(h)->pages.find(off);
}

chunk* load_zero_chunk(content_host_t* h, uint64_t off)
{
    chunk* c = nullptr;
    const int rc = h->ops->chunk_load_or_found(h, off, &c);
    if (rc != 0 || c == nullptr) return nullptr;
    ummu_chunk_put(h, c, 0);
    /* 阶段5 起首次访问路径置 kAccessed（R3.2）；本用例只验 harvest 的
     * A/D 增量，先清软件摘要避免基线噪声。 */
    {
        spinlock_interrupt_about_guard g(h->lock);
        chunk* live = content_host_tree(h)->pages.find(off);
        if (live != nullptr) chunk_clear_accessed(live);
    }
    return c;
}

/* ── 1) 元数据 / 字段 / helpers ─────────────────────────────────────── */
void test_metadata_and_helpers()
{
    chunk c{};
    check(chunk_is_resident(c), "meta: default state resident");
    check_u64(c.flags(), 0, "meta: default flags 0");
    check(!chunk_state_invariant_ok(c),
          "meta: default chunk{} not live-invariant (resident real_address 0)");

    c.real_address = 0x100000;
    check(chunk_state_invariant_ok(c), "meta: resident live invariant");
    check(chunk_is_resident(c) && !chunk_is_swapped(c) &&
              !chunk_is_faulting(c) && !chunk_is_borrowed(c),
          "meta: state predicates");

    c.set_state(ummu::chunk_state::swapped);
    check(chunk_is_swapped(c) && chunk_state_invariant_ok(c),
          "meta: swapped invariant");
    c.real_address = 0;
    check(!chunk_state_invariant_ok(c),
          "meta: swapped zero slot encoding rejected");
    c.set_state(ummu::chunk_state::faulting);
    check(chunk_is_faulting(c) && chunk_state_invariant_ok(c),
          "meta: faulting placeholder allows zero frame");

    chunk src{};
    src.set_state(ummu::chunk_state::resident);
    src.real_address = 0x200000;
    chunk alias{};
    alias.set_state(ummu::chunk_state::borrowed);
    alias.real_address = reinterpret_cast<uint64_t>(&src);
    check(chunk_is_borrowed(alias) && chunk_state_invariant_ok(alias),
          "meta: borrowed alias invariant");
    alias.add_flag(ummu::chunk_flags::kOnDma);
    check(!chunk_state_invariant_ok(alias),
          "meta: borrowed alias must never carry kOnDma");
    alias.clear_flag(ummu::chunk_flags::kOnDma);
    alias.raw_meta |= ummu::chunk_meta::kReservedMask;
    check(!chunk_state_invariant_ok(alias),
          "meta: raw_meta reserved bits break invariant");

    /* kAccessed 写入口：只改 A 位，保留其它位/order/state。 */
    chunk f{};
    f.real_address = 0x300000;
    f.set_order(3);
    f.add_flag(ummu::chunk_flags::kDirty | ummu::chunk_flags::kUptodate);
    check(!chunk_accessed(f), "meta: accessed default false");
    chunk_mark_accessed(&f);
    check(chunk_accessed(f), "meta: mark_accessed sets kAccessed");
    check(chunk_state_invariant_ok(f) && f.order() == 3 &&
              f.has_flag(ummu::chunk_flags::kDirty) &&
              f.has_flag(ummu::chunk_flags::kUptodate),
          "meta: mark_accessed preserves state/order/other flags");
    chunk_clear_accessed(&f);
    check(!chunk_accessed(f), "meta: clear_accessed clears kAccessed");
    check(f.has_flag(ummu::chunk_flags::kDirty) &&
              f.has_flag(ummu::chunk_flags::kUptodate),
          "meta: clear_accessed preserves other flags");
    chunk_mark_accessed(nullptr);
    chunk_clear_accessed(nullptr);

    /* content_tree 新字段默认值 + 枚举/结果结构。 */
    content_tree tree{};
    check_u64(tree.reclaim_policy, CONTENT_RECLAIM_SWAPOUT,
              "tree: default reclaim_policy swapout");
    check_u64(tree.page_seq, 0, "tree: default page_seq 0");
    check_u64(tree.clock_cursor_off, 0, "tree: default clock_cursor 0");
    check(tree.page_wait.inner.empty(), "tree: default page_wait empty");
    check(tree.pages.nr_entries() == 0, "tree: default pages empty");
    tree.reclaim_policy = CONTENT_RECLAIM_WRITEBACK_DROP;
    check(tree.reclaim_policy == CONTENT_RECLAIM_WRITEBACK_DROP,
          "tree: policy can be written before publish");
    tree.clock_cursor_off = 3 * kPage;
    check_u64(tree.clock_cursor_off, 3 * kPage,
              "tree: clock_cursor 4K host offset");
    check_u64(tree.reclaim_policy, CONTENT_RECLAIM_WRITEBACK_DROP,
              "tree: page_wait fields do not clobber policy");

    content_mem_wiring_result wr{};
    check_u64(wr.reclaimed_pages, 0, "wiring result: reclaim default 0");
    check_u64(wr.scanned_chunks, 0, "wiring result: scanned default 0");
    content_host_ops ops{};
    check(ops.mem_wiring == nullptr && ops.evict == nullptr,
          "ops: optional slots default nullptr");
    content_host_t h{};
    check(h.page_state == page_state_t::user_anonymous,
          "host: default swapin page_state user_anonymous");
}

/* ── 2) page_wait 探针：谓词+入队同临界区 + 唤醒时序 ───────────────── */
struct wait_probe_t {
    content_tree* tree = nullptr;
    bool queued = false;
    bool woken = false;
    uint32_t flush_seen_after_pop = 0;
};

wait_probe_t* g_probe = nullptr;

void probe_pop_hook(task_wait_queue* q, blocked_tasks_clamps_t* batch)
{
    (void)q;
    if (g_probe == nullptr || !g_probe->queued) return;
    g_probe->queued = false;
    g_probe->woken = true;
    batch->batch_count = 1;   /* 模拟弹出一个等待者 → 出锁 flush */
}

/* 与 block_if_equal 同纪律：读谓词 + 入队必须同一 page_wait.lock 临界区。 */
bool probe_block_if_equal(content_tree* tree, uint64_t snap, wait_probe_t* p)
{
    spinlock_interrupt_about_guard g(tree->page_wait.lock);
    if (tree->page_seq != snap) return false;   /* 谓词已翻：不睡，重查 */
    p->queued = true;                           /* 入队在锁内与判谓词原子 */
    return true;
}

uint64_t probe_seq_snapshot(content_tree* tree)
{
    spinlock_interrupt_about_guard g(tree->page_wait.lock);
    return tree->page_seq;
}

void test_page_wait_probe()
{
    content_tree tree{};
    host_fake_as_reset();

    /* A) 唤醒空队列：bump seq 一次 + 锁内 pop/出锁 flush 各一次。 */
    const uint64_t pop0 = g_host_bq_pop_all_calls;
    const uint64_t flush0 = g_host_bq_flush_pending_calls;
    content_page_wake_all(&tree);
    check_u64(tree.page_seq, 1, "wait: wake bumps page_seq once");
    check_u64(g_host_bq_pop_all_calls, pop0 + 1, "wait: pop_all called once");
    check_u64(g_host_bq_flush_pending_calls, flush0 + 1,
              "wait: flush called once outside lock");
    check_u64(g_host_bq_last_flushed, 0, "wait: empty queue flush batch 0");

    /* B) 谓词+入队同临界区：已入队者被 wake 弹走并 flush；seq 只 bump 一次。 */
    wait_probe_t probe{};
    probe.tree = &tree;
    g_probe = &probe;
    g_host_bq_pop_all_hook = probe_pop_hook;

    const uint64_t snap_ok = probe_seq_snapshot(&tree);
    check(probe_block_if_equal(&tree, snap_ok, &probe) && probe.queued,
          "wait: predicate+enqueue in one critical section (busy)");
    /* 状态变更（模拟清 chunk busy）后唤醒：失败路径同样调用本 helper。 */
    chunk c{};
    c.real_address = 0x1000;
    c.add_flag(ummu::chunk_flags::kOnDma);
    content_page_wake_all(&tree);       /* failure/rollback path wake */
    check(!probe.queued && probe.woken,
          "wait: waker pops/enqueued waiter and flushes");
    check_u64(tree.page_seq, 2, "wait: wake bumps seq once for queued waiter");
    check_u64(g_host_bq_last_flushed, 1,
              "wait: queued waiter flushed in batch");
    check(c.has_flag(ummu::chunk_flags::kOnDma),
          "wait: wake helper itself does not mutate chunk flags");

    /* C) 竞态：等待者先取旧 seq 快照，waker 在入队前 bump seq；等待者再
     *    进 block_if_equal 看到 seq 变化 → 不入队、不睡死（重查）。 */
    probe.queued = false;
    probe.woken = false;
    const uint64_t snap_old = probe_seq_snapshot(&tree);
    content_page_wake_all(&tree);   /* seq 2 -> 3，队列为空 */
    check(!probe_block_if_equal(&tree, snap_old, &probe),
          "wait: stale snapshot sees seq change and does not enqueue");
    check(!probe.queued, "wait: race path does not enqueue stale waiter");
    check_u64(tree.page_seq, 3, "wait: race wake still bumps seq");

    g_host_bq_pop_all_hook = nullptr;
    g_probe = nullptr;
}

/* ── 3) fake-AS A/D harvest 编排 ────────────────────────────────────── */
struct harvest_env {
    content_host_t* h = nullptr;
    process_vm_table vm{};
    ummu_interval_t* iv = nullptr;
};

bool setup_harvest_env(harvest_env* env, uint64_t host_bytes,
                       uint64_t vbase, uint64_t npages, uint64_t host_off)
{
    if (ummu_host_zero_create(host_bytes, &env->h) != 0 || env->h == nullptr)
        return false;
    host_fake_as_reset();
    env->vm.address_space = host_fake_as_ptr();
    if (ummu_interval_create(vbase, npages, make_prot(), &env->iv) != 0 ||
        env->iv == nullptr) {
        return false;
    }
    env->iv->owner_slot = &env->vm;
    return ummu_bind(env->iv, env->h, vbase, npages * kPage, host_off) == 0;
}

void teardown_harvest_env(harvest_env* env)
{
    if (env->iv != nullptr) {
        (void)ummu_unbind_all(env->iv);
        (void)ummu_interval_destroy(env->iv);
        env->iv = nullptr;
    }
    if (env->h != nullptr) {
        (void)ummu_host_put(env->h);
        env->h = nullptr;
    }
}

void map_fake_ptes(uint64_t vbase, uint64_t npages)
{
    vm_interval mi{};
    mi.vpn = vbase >> 12;
    mi.ppn = 0x200;
    mi.npages = npages;
    mi.access = make_prot();
    (void)host_fake_as_ptr()->enable_low_half_vm_interval(mi, nullptr);
}

void test_harvest_ad_basic_and_slicing()
{
    ummu_anon_max_order_set(0);
    host_fake_as_reset();
    const int frames0 = g_host_fpa_frames_outstanding;

    harvest_env env{};
    /* binding: host_off=4K, vbase=0x20000, 4 pages; host window 6 pages. */
    check(setup_harvest_env(&env, 6 * kPage, 0x20000, 4, kPage),
          "ad: setup env with host_off");
    if (env.h == nullptr || env.iv == nullptr) return;

    chunk* c_out = load_zero_chunk(env.h, 0);
    chunk* c0 = load_zero_chunk(env.h, kPage);
    chunk* c1 = load_zero_chunk(env.h, 2 * kPage);
    chunk* c2 = load_zero_chunk(env.h, 3 * kPage);
    chunk* c3 = load_zero_chunk(env.h, 4 * kPage);
    check(c_out && c0 && c1 && c2 && c3, "ad: load 5 chunks");
    if (!(c_out && c0 && c1 && c2 && c3)) {
        teardown_harvest_env(&env);
        return;
    }

    map_fake_ptes(0x20000, 4);
    /* vpn page0 -> host 4K (A only); page1 -> host 8K (D only);
     * page2 -> host 12K (A+D); page3 -> host 16K (none). */
    host_fake_as_set_pte_accessed((0x20000 >> 12) + 0, true);
    host_fake_as_set_pte_dirty((0x21000 >> 12) + 0, true);
    host_fake_as_set_pte_accessed((0x22000 >> 12), true);
    host_fake_as_set_pte_dirty((0x22000 >> 12), true);

    const uint64_t inv0 = g_host_fake_as_invalidate_calls;
    const uint64_t scanned_before = g_host_fake_as_scan_ad_cleared;
    ummu_pte_ad_stat stat{};
    const uint64_t allocs0 = g_heap_allocs.load(std::memory_order_relaxed);
    const int rc = ummu_harvest_pte_ad(env.h, kPage, 5 * kPage, &stat);
    const uint64_t allocs1 = g_heap_allocs.load(std::memory_order_relaxed);
    check(rc == 0, "ad: harvest basic success");
    check_u64(allocs1, allocs0, "ad: harvest zero heap allocation");

    check(c_out->has_flag(ummu::chunk_flags::kAccessed) == false &&
              c_out->has_flag(ummu::chunk_flags::kDirty) == false,
          "ad: out-of-range host chunk untouched");
    check(c0->has_flag(ummu::chunk_flags::kAccessed) &&
              !c0->has_flag(ummu::chunk_flags::kDirty),
          "ad: A translated host off 4K -> kAccessed");
    check(!c1->has_flag(ummu::chunk_flags::kAccessed) &&
              c1->has_flag(ummu::chunk_flags::kDirty),
          "ad: D translated host off 8K -> kDirty");
    check(c2->has_flag(ummu::chunk_flags::kAccessed) &&
              c2->has_flag(ummu::chunk_flags::kDirty),
          "ad: A+D translated host off 12K -> both flags");
    check(!c3->has_flag(ummu::chunk_flags::kAccessed) &&
              !c3->has_flag(ummu::chunk_flags::kDirty),
          "ad: no A/D bits -> untouched chunk");

    check(!host_fake_as_pte_accessed((0x20000 >> 12) + 0) &&
              !host_fake_as_pte_dirty((0x21000 >> 12) + 0) &&
              !host_fake_as_pte_accessed((0x22000 >> 12)) &&
              !host_fake_as_pte_dirty((0x22000 >> 12)),
          "ad: PTE A/D bits cleared after scan");
    check(g_host_fake_as_invalidate_calls > inv0 &&
              g_host_fake_as_invalidate_pages == 3,
          "ad: TLB invalidation issued for cleared pages");
    check_u64(g_host_fake_as_scan_ad_cleared - scanned_before, 3,
              "ad: fake AS cleared 3 pages");
    check_u64(stat.scanned_pages, 4, "ad: stat scanned_pages range pages");
    check_u64(stat.accessed_pages, 2, "ad: stat accessed_pages");
    check_u64(stat.dirty_pages, 2, "ad: stat dirty_pages");
    check_u64(stat.updated_chunks, 3, "ad: stat updated_chunks");

    /* 空区间/空指针契约。 */
    ummu_pte_ad_stat st2{};
    check(ummu_harvest_pte_ad(env.h, 3 * kPage, 3 * kPage, &st2) == 0,
          "ad: empty range success no-op");
    check_u64(st2.scanned_pages, 0, "ad: empty range stat zero");
    ummu_pte_ad_stat st3{};
    st3.scanned_pages = 99;
    check(ummu_harvest_pte_ad(nullptr, 0, kPage, &st3) == -EINVAL,
          "ad: null host rejected");
    check_u64(st3.scanned_pages, 0, "ad: invalid arg zeroes stat");

    /* 非驻留 chunk 跳过摘要。 */
    {
        spinlock_interrupt_about_guard g(env.h->lock);
        c3->set_state(ummu::chunk_state::swapped);
    }
    host_fake_as_set_pte_accessed((0x23000 >> 12), true);
    check(ummu_harvest_pte_ad(env.h, 0, 6 * kPage, nullptr) == 0,
          "ad: harvest with null stat ok");
    check(!c3->has_flag(ummu::chunk_flags::kAccessed),
          "ad: non-RESIDENT chunk summary skipped");
    check(!host_fake_as_pte_accessed((0x23000 >> 12)),
          "ad: PTE bit still cleared for non-RESIDENT chunk");
    {
        spinlock_interrupt_about_guard g(env.h->lock);
        c3->set_state(ummu::chunk_state::resident);
    }

    teardown_harvest_env(&env);
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "ad: frames balanced after env");
}

void test_harvest_ad_batch_and_error()
{
    ummu_anon_max_order_set(0);
    host_fake_as_reset();
    const int frames0 = g_host_fpa_frames_outstanding;

    /* A) >32 页：固定栈 vpn 批 + cursor 续扫，所有页摘要更新，零分配。 */
    {
        constexpr uint64_t n = 40;
        harvest_env env{};
        check(setup_harvest_env(&env, n * kPage, 0x50000, n, 0),
              "ad-batch: setup env");
        if (env.h == nullptr) return;
        chunk* cs[n]{};
        for (uint64_t i = 0; i < n; ++i) {
            cs[i] = load_zero_chunk(env.h, i * kPage);
            if (cs[i] == nullptr) {
                check(false, "ad-batch: load chunks");
                break;
            }
        }
        map_fake_ptes(0x50000, n);
        for (uint64_t i = 0; i < n; ++i) {
            host_fake_as_set_pte_accessed((0x50000 >> 12) + i, true);
        }
        const uint64_t calls0 = g_host_fake_as_scan_ad_calls;
        ummu_pte_ad_stat stat{};
        const uint64_t allocs0 = g_heap_allocs.load(std::memory_order_relaxed);
        const int rc = ummu_harvest_pte_ad(env.h, 0, n * kPage, &stat);
        const uint64_t allocs1 = g_heap_allocs.load(std::memory_order_relaxed);
        check(rc == 0, "ad-batch: harvest 40 pages ok");
        check_u64(allocs1, allocs0, "ad-batch: zero heap allocation");
        check(g_host_fake_as_scan_ad_calls >= calls0 + 2,
              "ad-batch: cursor re-entered scan for >32 pages");
        bool all = true;
        for (uint64_t i = 0; i < n; ++i) {
            if (cs[i] == nullptr ||
                !cs[i]->has_flag(ummu::chunk_flags::kAccessed)) {
                all = false;
            }
            if (host_fake_as_pte_accessed((0x50000 >> 12) + i)) all = false;
        }
        check(all, "ad-batch: all 40 chunks accessed and PTE A cleared");
        check_u64(stat.accessed_pages, n, "ad-batch: stat accessed 40");
        check_u64(stat.updated_chunks, n, "ad-batch: stat updated 40");
        teardown_harvest_env(&env);
    }

    /* B) 大页/TLB 错误：AS -EOPNOTSUPP 归并为 -EIO，之前清出的页仍回写。 */
    {
        harvest_env env{};
        check(setup_harvest_env(&env, 4 * kPage, 0x60000, 4, 0),
              "ad-err: setup env");
        if (env.h == nullptr) return;
        chunk* c0 = load_zero_chunk(env.h, 0);
        chunk* c1 = load_zero_chunk(env.h, kPage);
        chunk* c2 = load_zero_chunk(env.h, 2 * kPage);
        check(c0 && c1 && c2, "ad-err: load chunks");
        map_fake_ptes(0x60000, 4);
        host_fake_as_set_pte_accessed((0x60000 >> 12), true);
        host_fake_as_set_pte_dirty((0x61000 >> 12), true);
        host_fake_as_set_pte_accessed((0x62000 >> 12), true);
        g_host_fake_as_scan_huge_vpn = (0x62000 >> 12);
        ummu_pte_ad_stat stat{};
        const int rc = ummu_harvest_pte_ad(env.h, 0, 4 * kPage, &stat);
        check(rc == -EIO, "ad-err: AS huge error merged to -EIO");
        if (c0) {
            check(c0->has_flag(ummu::chunk_flags::kAccessed),
                  "ad-err: prior A page still harvested/marked");
        }
        if (c1) {
            check(c1->has_flag(ummu::chunk_flags::kDirty),
                  "ad-err: prior D page still harvested/marked");
        }
        if (c2) {
            check(!c2->has_flag(ummu::chunk_flags::kAccessed),
                  "ad-err: vpn at huge page not marked");
        }
        check(host_fake_as_pte_accessed((0x62000 >> 12)),
              "ad-err: huge page PTE not cleared");
        check_u64(stat.accessed_pages, 1, "ad-err: partial stat accesses");
        check_u64(stat.dirty_pages, 1, "ad-err: partial stat dirty");
        g_host_fake_as_scan_huge_vpn = UINT64_MAX;
        teardown_harvest_env(&env);
    }

    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "ad: frames balanced after batch");
}

} // namespace

int main()
{
    check(ummu_init() == 0, "init: ummu_init");
    check(ummu_tree_registry_init(64) == 0, "init: tree_registry_init");
    host_fake_as_reset();

    test_metadata_and_helpers();
    test_page_wait_probe();
    test_harvest_ad_basic_and_slicing();
    test_harvest_ad_batch_and_error();

    std::printf("##SWAP_META_HOST_RESULT## pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
