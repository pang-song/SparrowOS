// phase4_release_host_test.cpp — 0.2.3 阶段 4：统一按 state 的释放分派宿主验收
//
// 覆盖：
//   · SWAPPED chunk 释放经 swap.hpp 解码 + storage.lock 还槽（free_slots 回增、
//     in_storage_chunks 回减），绝不把槽编码当 paddr 交给 FPA；
//   · 坏 area / 无 storage 的 SWAPPED 记录安全删除，不误 free paddr；
//   · kOnDma / FAULTING in-flight：release 返回 deferred_busy 且记录/帧保持；
//     IF=1 下 ummu_chunk_release_wait 走 page_wait 序数法等待唤醒后重试成功；
//   · BORROWED：仅经 retire_borrowed（ops 或 host 回调）归还 borrow_count +
//     delete，绝不释放源帧/槽；
//   · ummu_proxy_sweep_holes 通路：SWAPPED 还槽、busy 延迟、二次 sweep 回收。

#include "ummu/ummu.h"
#include "ummu/swap.hpp"
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"
#include "block_device.hpp"
#include "Scheduler/kthread_abi.h"
#include "swap_fake_disk.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern uint64_t main_window_vbase;
extern int g_host_fpa_frames_outstanding;
extern uint64_t g_host_fpa_free_calls;
extern uint64_t g_host_fpa_outstanding_bytes;
extern int g_host_fpa_fail_at;
extern uint64_t g_host_bq_pop_all_calls;
extern uint64_t g_host_block_if_equal_calls;
extern void (*g_host_block_if_equal_hook)(task_wait_queue* q, uint64_t* checker,
                                          uint64_t token);

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* what)
{
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##PHASE4_RELEASE_FAIL## %s\n", what);
    }
}

void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##PHASE4_RELEASE_FAIL## %s: got=%llu want=%llu\n", what,
                    static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    }
}

constexpr uint64_t kPage = 4096;
alignas(4096) uint8_t g_disk_backing[1u << 20];

/* 等待 hook 上下文（文件级静态；宿主测试单线程）。 */
chunk* g_p4_wait_chunk = nullptr;
uint32_t g_p4_wait_gen = 0;
int g_p4_wait_hook_calls = 0;
content_host_t* g_p4_wait_ctx_host = nullptr;

struct env_t {
    kblk_test::gated_fake_disk disk;
    kblk::block_device dev;
    pure_mem_t host;
    swap_storage_t* st = nullptr;
};

bool setup_env(env_t& e, uint64_t pages = 16)
{
    std::memset(g_disk_backing, 0, sizeof(g_disk_backing));
    e.host.host.refcount = &e.host.own_refcount;
    e.host.own_refcount = 1;
    e.host.tree.host = &e.host.host;
    e.host.host.klass = CONTENT_ANON;
    e.host.host.ops = nullptr;
    e.disk.cap = 2048;
    e.disk.lim = kblk::limits{};
    e.disk.lim.logical_block_size = 512;
    e.disk.lim.max_hw_bytes = 8192;
    e.disk.lim.dma_alignment = 4096;
    e.disk.backing = g_disk_backing;
    e.disk.backing_bytes = sizeof(g_disk_backing);
    e.disk.open_gate();
    e.disk.reset_stats();
    if (e.disk.open_window(e.dev, 0, 2048, "w") != kblk::status::ok)
        return false;
    e.st = new swap_storage_t();
    if (e.st == nullptr) return false;
    Ktemplats::list_doubly<swap_interval_t> l;
    swap_interval_t iv{};
    iv.blk = &e.dev;
    iv.pages_count = pages;
    iv.in_blk_base_lba = 0;
    if (!l.push_back(iv)) return false;
    return e.st->swapon(l, 16) == 0;
}

void cleanup_env(env_t& e)
{
    if (e.st != nullptr) {
        (void)e.st->swapoff();
        delete e.st;
        e.st = nullptr;
    }
}

void wait_hook(task_wait_queue*, uint64_t*, uint64_t)
{
    ++g_p4_wait_hook_calls;
    if (g_p4_wait_chunk != nullptr && g_p4_wait_ctx_host != nullptr) {
        spinlock_interrupt_about_guard g(g_p4_wait_ctx_host->lock);
        (void)chunk_dma_end(g_p4_wait_chunk, g_p4_wait_gen);
        g_p4_wait_chunk = nullptr;
    }
}

chunk* new_resident(uint64_t pa, uint8_t order = 0)
{
    chunk* c = new chunk{};
    c->real_address = pa;
    c->set_order(order);
    c->set_state(ummu::chunk_state::resident);
    return c;
}

bool alloc_frame(phyaddr_t* out, uint64_t bytes = kPage)
{
    return FreePagesAllocator::alloc(bytes, BUDDY_ALLOC_EXACT,
                                     page_state_t::user_anonymous,
                                     out) == 0 && out != nullptr && *out != 0;
}

/* 把 host fixture 的某个 chunk 做成 SWAPPED（走真实 swapout async/wait）。 */
chunk* make_swapped_chunk(env_t& e, uint64_t* old_paddr_out = nullptr)
{
    phyaddr_t pa = 0;
    if (!alloc_frame(&pa)) return nullptr;
    chunk* c = new_resident(pa);
    swap_bio b{};
    b.c = c;
    b.host = &e.host.host;
    b.dir = swap_bio_dir::out;
    b.order = 0;
    b.page_state = page_state_t::user_anonymous;
    if (e.st->swapout_async(&b) != 0) {
        delete c;
        (void)FreePagesAllocator::free(pa, kPage, true);
        return nullptr;
    }
    if (e.st->swapout_wait(&b) != 0) {
        delete c;
        return nullptr;
    }
    if (old_paddr_out != nullptr) *old_paddr_out = pa;
    return c;
}

void test_swapped_release_returns_slot_not_frame()
{
    env_t e;
    check(setup_env(e, 16), "env: setup");
    check(e.st->free_slots() == 15, "env: initial free_slots 15");

    chunk* c = make_swapped_chunk(e);
    check(c != nullptr, "sw: make swapped chunk");
    if (c == nullptr) { cleanup_env(e); return; }
    check(c->state() == ummu::chunk_state::swapped, "sw: state swapped");
    check(e.st->swapped_chunks() == 1, "sw: swapped_chunks 1");
    check(e.st->free_slots() == 14, "sw: slot reserved -> free_slots 14");

    const uint64_t free_before = g_host_fpa_free_calls;
    ummu_chunk_release_info info{};
    check(ummu_chunk_release(&e.host.host, c, nullptr, &info) == 0,
          "sw: release returns 0");
    check(info.status == ummu_chunk_release_status::released,
          "sw: status released");
    check_u64(info.released_pages, 0, "sw: no frame pages reported");
    check_u64(g_host_fpa_free_calls, free_before,
              "sw: slot encoding never passed to FPA free");
    check(e.st->swapped_chunks() == 0, "sw: swapped_chunks decremented");
    check(e.st->free_slots() == 15, "sw: slot returned to allocator");

    /* 坏 area/无 storage：fail-closed —— 返回负 errno、保留记录、不误 free 槽编码。 */
    check_u64(g_host_fpa_free_calls, free_before, "sw: baseline free calls");
    chunk* bad = new chunk{};
    bad->set_order(0);
    bad->set_state(ummu::chunk_state::swapped);
    bad->real_address = swap_encode_slot(63, 1);
    ummu_chunk_release_info bi{};
    check(ummu_chunk_release(&e.host.host, bad, nullptr, &bi) == -ENODEV,
          "sw: no storage returns -ENODEV");
    check(bi.status == ummu_chunk_release_status::failed,
          "sw: no storage status failed");
    check(bad->state() == ummu::chunk_state::swapped &&
              bad->real_address == swap_encode_slot(63, 1),
          "sw: fail-closed retains record unchanged");
    check_u64(g_host_fpa_free_calls, free_before,
              "sw: bad area still never FPA-frees slot value");
    delete bad;

    /* 引擎归还失败（空闲槽/护栏拒绝）：同样返回负 errno、保留记录、计数不变。 */
    chunk* unalloc = new chunk{};
    unalloc->set_order(0);
    unalloc->set_state(ummu::chunk_state::swapped);
    unalloc->real_address = swap_encode_slot(0, 2);
    ummu_chunk_release_info ui{};
    const int urc = ummu_chunk_release(&e.host.host, unalloc, nullptr, &ui);
    check(urc < 0, "sw: unallocated slot release returns negative errno");
    check(ui.status == ummu_chunk_release_status::failed,
          "sw: unallocated slot status failed");
    check(unalloc->state() == ummu::chunk_state::swapped &&
              unalloc->real_address == swap_encode_slot(0, 2),
          "sw: unallocated slot retains record unchanged");
    check(e.st->free_slots() == 15 && e.st->swapped_chunks() == 0,
          "sw: failed return leaves storage counters unchanged");
    check_u64(g_host_fpa_free_calls, free_before,
              "sw: failed return never FPA-frees slot value");
    delete unalloc;

    cleanup_env(e);
    check(e.st == nullptr, "sw: env cleaned");
}

void test_chunk_diag_helper()
{
    pure_mem_t h{};
    h.host.klass = CONTENT_ANON;
    h.host.ops = nullptr;
    h.tree.host = &h.host;

    chunk* res = new chunk{};
    res->set_order(0);
    res->set_state(ummu::chunk_state::resident);
    res->real_address = 0x1000;
    res->pin_count = 1;
    res->map_count = 2;
    res->borrow_count = 3;

    chunk* sw = new chunk{};
    sw->set_order(0);
    sw->set_state(ummu::chunk_state::swapped);
    sw->real_address = swap_encode_slot(1, 1);
    sw->pin_count = 1;
    sw->add_flag(ummu::chunk_flags::kOnDma);

    chunk* flt = new chunk{};
    flt->set_order(0);
    flt->set_state(ummu::chunk_state::faulting);

    chunk* bor = new chunk{};
    bor->set_order(0);
    bor->set_state(ummu::chunk_state::borrowed);
    bor->real_address = reinterpret_cast<uint64_t>(res);

    check(h.tree.pages.insert(0, res), "diag: insert resident");
    check(h.tree.pages.insert(4096, sw), "diag: insert swapped");
    check(h.tree.pages.insert(8192, flt), "diag: insert faulting");
    check(h.tree.pages.insert(12288, bor), "diag: insert borrowed");

    ummu_chunk_diag d{};
    {
        spinlock_interrupt_about_guard g(h.host.lock);
        ummu_host_chunk_diag_locked(&h.host, &d);
    }
    check_u64(d.chunks, 4, "diag: total chunks 4");
    check_u64(d.resident, 1, "diag: resident 1");
    check_u64(d.swapped, 1, "diag: swapped 1");
    check_u64(d.faulting, 1, "diag: faulting 1");
    check_u64(d.borrowed, 1, "diag: borrowed 1");
    check_u64(d.pin_sum, 2, "diag: pin sum 2");
    check_u64(d.borrow_sum, 3, "diag: borrow sum 3");
    check_u64(d.map_sum, 2, "diag: map sum 2");
    check_u64(d.on_dma, 1, "diag: on_dma 1");
    check_u64(d.busy, 2, "diag: busy 2 (on_dma + faulting)");

    h.tree.pages.clear();
    delete res;
    delete sw;
    delete flt;
    delete bor;
}

void test_inflight_defer_and_wait()
{
    env_t e;
    check(setup_env(e, 16), "inflight: setup");
    phyaddr_t pa = 0;
    check(alloc_frame(&pa), "inflight: alloc frame");
    chunk* c = new_resident(pa);
    check(e.host.tree.pages.insert(0, c), "inflight: insert in tree");

    uint32_t gen = 0;
    {
        spinlock_interrupt_about_guard g(e.host.host.lock);
        check(chunk_dma_begin(c, ummu::chunk_state::resident, &gen),
              "inflight: dma begin");
    }
    check(c->has_flag(ummu::chunk_flags::kOnDma), "inflight: kOnDma set");

    const uint64_t free_before = g_host_fpa_free_calls;
    ummu_chunk_release_info info{};
    check(ummu_chunk_release(&e.host.host, c, nullptr, &info) == 0,
          "inflight: release call ok");
    check(info.status == ummu_chunk_release_status::deferred_busy,
          "inflight: release deferred_busy");
    check(c->state() == ummu::chunk_state::resident &&
              c->real_address == pa,
          "inflight: chunk/frame untouched while deferred");
    check_u64(g_host_fpa_free_calls, free_before,
              "inflight: no FPA free while deferred");

    /* 等待路径：hook 在 block_if_equal 内清 latch（模拟完成方）。 */
    g_host_block_if_equal_calls = 0;
    g_p4_wait_chunk = c;
    g_p4_wait_gen = gen;
    g_p4_wait_hook_calls = 0;
    g_p4_wait_ctx_host = &e.host.host;
    g_host_block_if_equal_hook = wait_hook;
    check(ummu_chunk_release_wait(&e.host.host, 0) == 0,
          "inflight: wait returns 0 after wake");
    check(g_p4_wait_hook_calls == 1, "inflight: block_if_equal called once");
    check(!c->has_flag(ummu::chunk_flags::kOnDma), "inflight: latch cleared");
    check(e.host.tree.pages.erase(0) == c, "inflight: detach before release");

    check(ummu_chunk_release(&e.host.host, c, nullptr, &info) == 0,
          "inflight: release after wait ok");
    check(info.status == ummu_chunk_release_status::released,
          "inflight: released after wait");
    check(info.released_pages == 1, "inflight: one page freed");
    check_u64(g_host_fpa_free_calls, free_before + 1,
              "inflight: resident frame freed once");
    {
        spinlock_interrupt_about_guard g(e.host.host.lock);
        check(e.host.tree.pages.nr_entries() == 0, "inflight: tree empty");
    }

    /* FAULTING defer：不删除不释放。 */
    chunk* cf = new chunk{};
    cf->set_order(0);
    cf->set_state(ummu::chunk_state::faulting);
    cf->real_address = 0;
    check(e.host.tree.pages.insert(kPage, cf), "fault: insert faulting");
    ummu_chunk_release_info fi{};
    check(ummu_chunk_release(&e.host.host, cf, nullptr, &fi) == 0,
          "fault: release call ok");
    check(fi.status == ummu_chunk_release_status::deferred_busy,
          "fault: deferred_busy");
    check(e.host.tree.pages.find(kPage) == cf, "fault: chunk still in tree");
    {
        spinlock_interrupt_about_guard g(e.host.host.lock);
        (void)e.host.tree.pages.erase(kPage);
    }
    cf->set_state(ummu::chunk_state::resident);
    cf->real_address = 0;
    check(ummu_chunk_release(&e.host.host, cf, nullptr, &fi) == 0 &&
              fi.status == ummu_chunk_release_status::released,
          "fault: cleanup release deletes record");

    g_host_block_if_equal_hook = nullptr;
    cleanup_env(e);
}

struct borrow_ctx_t {
    chunk* src = nullptr;
    int calls = 0;
};

void test_borrowed_release_only_returns_borrow()
{
    env_t e;
    check(setup_env(e, 16), "borrow: setup");
    phyaddr_t pa = 0;
    check(alloc_frame(&pa), "borrow: alloc source frame");
    chunk src{};
    src.set_order(0);
    src.set_state(ummu::chunk_state::resident);
    src.real_address = pa;
    src.borrow_count = 1;

    const uint64_t free_before = g_host_fpa_free_calls;
    chunk* alias = new chunk{};
    alias->set_order(0);
    alias->set_state(ummu::chunk_state::borrowed);
    alias->real_address = reinterpret_cast<uint64_t>(&src);

    borrow_ctx_t bctx{&src, 0};
    ummu_chunk_release_ops ops{};
    ops.ctx = &bctx;
    ops.retire_borrowed = [](void* vctx, chunk* c) {
        borrow_ctx_t* bc = static_cast<borrow_ctx_t*>(vctx);
        ++bc->calls;
        if (bc->src != nullptr && bc->src->borrow_count > 0)
            --bc->src->borrow_count;
        delete c;
    };
    ummu_chunk_release_info info{};
    check(ummu_chunk_release(nullptr, alias, &ops, &info) == 0,
          "borrow: release with ops callback ok");
    check(info.status == ummu_chunk_release_status::released,
          "borrow: released status");
    check(bctx.calls == 1 && src.borrow_count == 0,
          "borrow: callback returned borrow_count only");
    check_u64(g_host_fpa_free_calls, free_before,
              "borrow: source frame never freed");
    check(src.real_address == pa && src.state() == ummu::chunk_state::resident,
          "borrow: source frame/chunk untouched");

    /* host->ops->retire_borrowed 缺省路径。 */
    static int host_cb_calls = 0;
    content_host_ops h_ops{};
    h_ops.retire_borrowed = [](content_host_t*, chunk* c) {
        ++host_cb_calls;
        delete c;
    };
    src.borrow_count = 1;
    e.host.host.ops = &h_ops;
    chunk* alias2 = new chunk{};
    alias2->set_order(0);
    alias2->set_state(ummu::chunk_state::borrowed);
    alias2->real_address = reinterpret_cast<uint64_t>(&src);
    ummu_chunk_release_info hi{};
    check(ummu_chunk_release(&e.host.host, alias2, nullptr, &hi) == 0,
          "borrow: host ops fallback ok");
    check(host_cb_calls == 1, "borrow: host retire_borrowed called");
    check_u64(g_host_fpa_free_calls, free_before,
              "borrow: host fallback never freed source frame");

    src.borrow_count = 0;
    (void)FreePagesAllocator::free(pa, kPage, true);
    cleanup_env(e);
}

void test_sweep_holes_uses_unified_release()
{
    env_t e;
    check(setup_env(e, 16), "sweep: setup");
    chunk* sw = make_swapped_chunk(e);
    check(sw != nullptr, "sweep: swapped chunk created for storage");
    check(e.st->swapped_chunks() == 1, "sweep: storage sees one swapped chunk");

    pure_mem_t orphan{};
    orphan.host.klass = CONTENT_ANON;
    orphan.host.ops = nullptr;
    orphan.tree.host = &orphan.host;
    check(orphan.tree.pages.insert(0, sw), "sweep: insert swapped orphan");

    const uint64_t free_before = g_host_fpa_free_calls;
    ummu_proxy_sweep_holes(&orphan.host);
    check(orphan.tree.pages.nr_entries() == 0, "sweep: swapped orphan removed");
    check(e.st->swapped_chunks() == 0 && e.st->free_slots() == 15,
          "sweep: slot returned to storage");
    check_u64(g_host_fpa_free_calls, free_before,
              "sweep: swapped slot never freed as paddr");

    /* busy chunk 被 sweep 延迟：保留在树、帧不释放；解锁后二次 sweep 回收。 */
    phyaddr_t pa = 0;
    check(alloc_frame(&pa), "sweep: alloc resident frame");
    chunk* busy = new_resident(pa);
    check(orphan.tree.pages.insert(kPage, busy), "sweep: insert resident orphan");
    uint32_t gen = 0;
    {
        spinlock_interrupt_about_guard g(orphan.host.lock);
        check(chunk_dma_begin(busy, ummu::chunk_state::resident, &gen),
              "sweep: latch busy chunk");
    }
    ummu_proxy_sweep_holes(&orphan.host);
    check(orphan.tree.pages.find(kPage) == busy,
          "sweep: busy chunk deferred (still in tree)");
    check_u64(g_host_fpa_free_calls, free_before,
              "sweep: busy chunk frame not freed");
    {
        spinlock_interrupt_about_guard g(orphan.host.lock);
        (void)chunk_dma_end(busy, gen);
    }
    ummu_proxy_sweep_holes(&orphan.host);
    check(orphan.tree.pages.nr_entries() == 0, "sweep: second sweep reclaims");
    check_u64(g_host_fpa_free_calls, free_before + 1,
              "sweep: resident frame freed once");

    cleanup_env(e);
}

void test_sweep_holes_linear_many_chunks()
{
    content_host_t* h = nullptr;
    check(ummu_host_zero_create(1024 * kPage, &h) == 0 && h != nullptr,
          "sweepN: host create");
    if (h == nullptr) return;
    content_tree* tree = content_host_tree(h);
    const int frames0 = g_host_fpa_frames_outstanding;
    {
        spinlock_interrupt_about_guard g(h->lock);
        for (uint32_t i = 0; i < 1024; ++i) {
            phyaddr_t pa = 0;
            if (!alloc_frame(&pa)) {
                check(false, "sweepN: alloc frame");
                continue;
            }
            chunk* c = new_resident(pa);
            if (!tree->pages.insert(static_cast<uint64_t>(i) * kPage, c)) {
                check(false, "sweepN: insert chunk");
                (void)FreePagesAllocator::free(pa, kPage, true);
                delete c;
            }
        }
    }
    {
        spinlock_interrupt_about_guard g(h->lock);
        check_u64(tree->pages.nr_entries(), 1024, "sweepN: 1024 chunks indexed");
    }
    const uint64_t free_before = g_host_fpa_free_calls;
    ummu_proxy_sweep_holes(h);
    {
        spinlock_interrupt_about_guard g(h->lock);
        check_u64(tree->pages.nr_entries(), 0,
                  "sweepN: all >32 batches reclaimed in one sweep");
    }
    check_u64(g_host_fpa_free_calls, free_before + 1024,
              "sweepN: 1024 frames freed");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "sweepN: FPA balanced");
    check(ummu_host_put(h) == 0, "sweepN: host put destroys empty host");
}

void test_sweep_holes_rmap_coverage_and_overflow()
{
    content_host_t* h = nullptr;
    const uint64_t kPages = 80;
    check(ummu_host_zero_create(kPages * kPage, &h) == 0 && h != nullptr,
          "sweepC: host create");
    if (h == nullptr) return;
    content_tree* tree = content_host_tree(h);
    {
        spinlock_interrupt_about_guard g(h->lock);
        for (uint64_t i = 0; i < kPages; ++i) {
            phyaddr_t pa = 0;
            if (!alloc_frame(&pa)) {
                check(false, "sweepC: alloc frame");
                continue;
            }
            chunk* c = new_resident(pa);
            if (!tree->pages.insert(i * kPage, c)) {
                check(false, "sweepC: insert chunk");
                (void)FreePagesAllocator::free(pa, kPage, true);
                delete c;
            }
        }
    }

    /* 40 个互不相邻的 rmap 窗口（> kMaxSweepCover=32）覆盖偶数页；
     * 奇数页是孤儿。显式构造以覆盖合并表溢出回退路径。 */
    ummu_interval_t* iv = nullptr;
    check(ummu_interval_create(0x100000, kPages, pgaccess{}, &iv) == 0 &&
              iv != nullptr,
          "sweepC: interval create");
    if (iv == nullptr) {
        (void)ummu_host_put(h);
        return;
    }
    for (uint64_t i = 0; i < kPages; i += 2) {
        check(ummu_bind(iv, h, 0x100000 + i * kPage, kPage, i * kPage) == 0,
              "sweepC: bind even window");
    }
    const uint64_t free_before = g_host_fpa_free_calls;
    ummu_proxy_sweep_holes(h);
    {
        spinlock_interrupt_about_guard g(h->lock);
        check_u64(tree->pages.nr_entries(), kPages / 2,
                  "sweepC: only even covered chunks kept");
        bool ok = true;
        for (uint64_t i = 0; i < kPages; ++i) {
            const bool expect = (i % 2) == 0;
            const bool present = tree->pages.find(i * kPage) != nullptr;
            if (present != expect) ok = false;
        }
        check(ok, "sweepC: covered/odd page placement exact");
    }
    check_u64(g_host_fpa_free_calls, free_before + kPages / 2,
              "sweepC: 40 odd orphan frames freed");
    check(ummu_unbind_all(iv) == 0, "sweepC: unbind all");
    check(ummu_interval_destroy(iv) == 0, "sweepC: destroy interval");
    check(ummu_host_put(h) == 0, "sweepC: host release frees covered chunks");
}

void test_teardown_sweep_keepalive_and_hole()
{
    content_host_t* h = nullptr;
    check(ummu_host_zero_create(4 * kPage, &h) == 0 && h != nullptr,
          "teardownS: host create");
    if (h == nullptr) return;
    content_tree* tree = content_host_tree(h);
    {
        spinlock_interrupt_about_guard g(h->lock);
        for (uint64_t i = 0; i < 4; ++i) {
            phyaddr_t pa = 0;
            if (!alloc_frame(&pa)) {
                check(false, "teardownS: alloc frame");
                continue;
            }
            chunk* c = new_resident(pa);
            if (!tree->pages.insert(i * kPage, c)) {
                check(false, "teardownS: insert chunk");
                (void)FreePagesAllocator::free(pa, kPage, true);
                delete c;
            }
        }
    }

    ummu_interval_t* ivA = nullptr;
    ummu_interval_t* ivB = nullptr;
    ummu_interval_t* ivC = nullptr;
    check(ummu_interval_create(0x200000, 1, pgaccess{}, &ivA) == 0,
          "teardownS: ivA create");
    check(ummu_interval_create(0x300000, 2, pgaccess{}, &ivB) == 0,
          "teardownS: ivB create");
    check(ummu_interval_create(0x400000, 1, pgaccess{}, &ivC) == 0,
          "teardownS: ivC create");
    if (ivA == nullptr || ivB == nullptr || ivC == nullptr) return;

    check(ummu_bind(ivA, h, 0x200000, kPage, 0) == 0,
          "teardownS: bind A offset 0");
    /* ivB 同一宿主两条 binding：验证去重只取一次临时引用。 */
    check(ummu_bind(ivB, h, 0x300000, kPage, kPage) == 0,
          "teardownS: bind B offset 1");
    check(ummu_bind(ivB, h, 0x301000, kPage, 2 * kPage) == 0,
          "teardownS: bind B offset 2");
    check(ummu_bind(ivC, h, 0x400000, kPage, 3 * kPage) == 0,
          "teardownS: bind C offset 3");
    check_u64(host_refcount_load(h), 5,
              "teardownS: create + A + 2xB + C refs");

    const uint64_t free_before = g_host_fpa_free_calls;
    check(ummu_interval_teardown_sweep(ivB) == 0,
          "teardownS: teardown_sweep B");
    check_u64(host_refcount_load(h), 3,
              "teardownS: refs after unbind (create + A + C)");
    {
        spinlock_interrupt_about_guard g(h->lock);
        check_u64(tree->pages.nr_entries(), 2,
                  "teardownS: B hole chunks swept");
        check(tree->pages.find(0) != nullptr &&
                  tree->pages.find(3 * kPage) != nullptr,
              "teardownS: A/C covered chunks kept");
        check(tree->pages.find(kPage) == nullptr &&
                  tree->pages.find(2 * kPage) == nullptr,
              "teardownS: B hole chunks removed");
    }
    check_u64(g_host_fpa_free_calls, free_before + 2,
              "teardownS: 2 orphan frames reclaimed");

    check(ummu_interval_teardown(ivA) == 0, "teardownS: teardown A");
    check_u64(host_refcount_load(h), 2, "teardownS: A gone (create + C)");
    check(ummu_interval_teardown_sweep(ivC) == 0,
          "teardownS: teardown_sweep C");
    check_u64(host_refcount_load(h), 1, "teardownS: only create ref left");
    check(ummu_host_put(h) == 0, "teardownS: host release");
    check_u64(g_host_fpa_free_calls, free_before + 4,
              "teardownS: all 4 frames reclaimed");
}

} // namespace

int main()
{
    g_host_fpa_fail_at = 0;
    g_host_block_if_equal_hook = nullptr;
    g_host_block_if_equal_calls = 0;

    check(ummu_init() == 0, "init: ummu_init");
    check(ummu_tree_registry_init(64) == 0, "init: tree registry");

    test_swapped_release_returns_slot_not_frame();
    test_chunk_diag_helper();
    test_inflight_defer_and_wait();
    test_borrowed_release_only_returns_borrow();
    test_sweep_holes_uses_unified_release();
    test_sweep_holes_linear_many_chunks();
    test_sweep_holes_rmap_coverage_and_overflow();
    test_teardown_sweep_keepalive_and_hole();

    std::printf("##PHASE4_RELEASE_HOST_RESULT## pass=%d fail=%d\n", g_pass,
                g_fail);
    return g_fail == 0 ? 0 : 1;
}
