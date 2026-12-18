// s1_host_state_test.cpp — 0.2.2.5 S1 状态位 / 回写驱动 / PTE D 扫描宿主验收
//
// 覆盖 draft §6.1：
//   B-H04 可写 PTE 首次标脏接口层：可写映射回调置 kDirty、只读不脏、
//         未触页绑定不产生 chunk/dirty；
//   B-H05 PTE D 扫描补抓（宿主可编译替身 AS 验证编排）：D vpn 记录/清 D/
//         TLB 失效被调、host offset 换算置 kDirty、无 D 不误标、批量 cursor、
//         未映射跳过、大页错误停止并透传；
//   B-H06 回写状态机：sync 前 kDirty 清/kWriteback/pin、成功清 writeback/pin
//         不清 I/O 期间新 dirty、失败恢复 dirty/清 writeback/pin、跳过非 dirty、
//         多批（>16）循环；
//   B-H07(evict 部分) 干净丢弃/脏页先 sync 再丢/写回失败不丢/busy(pin,
//         writeback)/BORROWED 拒绝；
//   B-H11 chunk flags 保留位 / raw_meta 保留区不变 / 无 kLocked（保留 bit5..11）；
//   附加：inode_host 通用慢路径 readpage_paddr 优先 + 成功插入置 kUptodate。
//
// 真实 AddressSpace::scan_clear_pte_dirty 依赖 4 级页表 + PHYACC，宿主侧不
// 链接 AddresSpace_lowhalf.cpp；host_inode_stubs.cpp 提供同签名假实现验证
// mark_dirty_from_ptes 的编排逻辑（真实页表/TLB 路径待后续 TCG/KVM 验证）。

#include "ummu/ummu.h"
#include "memory/AddresSpace.h"
#include "memory/FreePagesAllocator.h"
#include "vfs/writeback.h"
#include "vfs/inode.h"
#include "vfs/vfs_types.h"

#include <cstdio>
#include <cstring>
#include <vector>

extern AddressSpace* host_fake_as_ptr();
extern void host_fake_as_reset();
extern uint64_t host_fake_as_pte_count();
extern bool host_fake_as_get_prot(uint64_t vpn, pgaccess* out);
extern void host_fake_as_set_pte_dirty(uint64_t vpn, bool dirty);
extern bool host_fake_as_pte_dirty(uint64_t vpn);
extern uint64_t g_host_fake_as_invalidate_calls;
extern uint64_t g_host_fake_as_invalidate_pages;
extern uint64_t g_host_fake_as_scan_calls;
extern uint64_t g_host_fake_as_scan_cleared;
extern uint64_t g_host_fake_as_scan_huge_vpn;
extern int g_host_fpa_frames_outstanding;
extern uint64_t g_host_fpa_free_calls;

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
        std::printf("##S1_HOST_STATE_FAIL## %s\n", what);
    }
}

void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##S1_HOST_STATE_FAIL## %s: got=%llu want=%llu\n", what,
                    static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    }
}

pgaccess make_prot(bool writable)
{
    pgaccess p{};
    p.is_kernel = 0;
    p.is_writeable = static_cast<uint8_t>(writable ? 1 : 0);
    p.is_readable = 1;
    p.is_executable = 0;
    p.is_global = 0;
    p.cache_strategy = WB;
    return p;
}

chunk* find_chunk(content_host_t* h, uint64_t off)
{
    spinlock_interrupt_about_guard g(h->lock);
    return content_host_tree(h)->pages.find(off);
}

uint64_t tree_count(content_host_t* h)
{
    spinlock_interrupt_about_guard g(h->lock);
    return content_host_tree(h)->pages.nr_entries();
}

void mark_dirty_under_lock(content_host_t* h, chunk* c)
{
    spinlock_interrupt_about_guard g(h->lock);
    c->add_flag(ummu::chunk_flags::kDirty);
}

void set_flag_under_lock(content_host_t* h, chunk* c, uint16_t f, bool on)
{
    spinlock_interrupt_about_guard g(h->lock);
    c->set_flag(f, on);
}

chunk* load_zero_chunk(content_host_t* h, uint64_t off)
{
    KURD_t k{};
    chunk* c = h->ops->chunk_load_or_found(h, off, &k);
    check(c != nullptr && !error_kurd(k), "load zero host chunk");
    if (c != nullptr) {
        /* zero host loader returns pinned chunk; release test pin after setup */
        ummu_chunk_put(h, c, 0);
    }
    return c;
}

/* ── B-H04 用：模拟 bdev host 的 note_writable_map 短锁置 kDirty ── */
void test_note_writable_map(content_host_t* h, uint64_t off, chunk* c,
                            uint64_t pages)
{
    (void)off;
    (void)pages;
    if (h == nullptr || c == nullptr) return;
    spinlock_interrupt_about_guard g(h->lock);
    c->add_flag(ummu::chunk_flags::kDirty);
}

/* ── B-H06/evict 用：可注入同步回调（假背衬） ── */
struct sync_ctx {
    int calls = 0;
    bool fail = false;
    bool redirty_on_sync = false;
    bool pin_seen = false;
    bool writeback_seen = false;
    bool dirty_cleared_seen = false;
    uint64_t last_off = 0;
    std::vector<uint64_t> offs;
    std::vector<uint64_t> first_word;
};
sync_ctx* g_sync = nullptr;

KURD_t fake_sync(content_host_t* h, uint64_t off, chunk* c)
{
    if (g_sync == nullptr || c == nullptr) {
        return ummu_fetch_page_error(UMMU_FETCH_INVALID_PARAM);
    }
    ++g_sync->calls;
    g_sync->last_off = off;
    g_sync->offs.push_back(off);
    g_sync->pin_seen = g_sync->pin_seen || (c->pin_count > 0);
    g_sync->writeback_seen =
        g_sync->writeback_seen ||
        c->has_flag(ummu::chunk_flags::kWriteback);
    g_sync->dirty_cleared_seen =
        g_sync->dirty_cleared_seen ||
        !c->has_flag(ummu::chunk_flags::kDirty);
    uint64_t word = 0;
    if (c->real_address != 0) {
        std::memcpy(&word,
                    reinterpret_cast<const void*>(
                        static_cast<uintptr_t>(c->real_address)),
                    sizeof word);
    }
    g_sync->first_word.push_back(word);
    if (g_sync->fail) {
        return ummu_fetch_page_error(UMMU_FETCH_PAGE_NOT_BACKED);
    }
    if (g_sync->redirty_on_sync) {
        spinlock_interrupt_about_guard g(h->lock);
        c->add_flag(ummu::chunk_flags::kDirty);
    }
    return ummu_fetch_page_success();
}

const content_host_ops* make_ops_with(content_host_ops* storage,
                                      content_host_t* h,
                                      void (*note)(content_host_t*, uint64_t,
                                                   chunk*, uint64_t),
                                      KURD_t (*sync)(content_host_t*, uint64_t,
                                                     chunk*))
{
    *storage = *h->ops;
    storage->note_writable_map = note;
    storage->sync = sync;
    return storage;
}

/* ══════════════════════════════════════════════════════════════════════
 * B-H04：首次 writable 映射标脏（接口层）
 * ══════════════════════════════════════════════════════════════════════ */
void test_bh04_writable_map_dirty()
{
    KURD_t ik{};
    ummu_anon_max_order_set(0);
    host_fake_as_reset();

    content_host_t* h = ummu_host_zero_create(4 * kPage, ik);
    check(h != nullptr, "BH04: host create");
    if (h == nullptr) return;
    content_host_ops ops{};
    (void)make_ops_with(&ops, h, test_note_writable_map, nullptr);
    h->ops = &ops;

    process_vm_table vm{};
    vm.address_space = host_fake_as_ptr();
    ummu_interval_t* iv = ummu_interval_create(0x10000, 4, make_prot(true), ik);
    check(iv != nullptr, "BH04: interval create");
    if (iv == nullptr) { (void)ummu_host_put(h, ik); return; }
    iv->owner_slot = &vm;
    KURD_t bk{};
    check(!error_kurd(ummu_bind(iv, h, 0x10000, 4 * kPage, 0, bk)),
          "BH04: bind 4 pages");
    /* 未触页 mmap 绑定：不产生 chunk，也不存在 dirty 页。 */
    check_u64(tree_count(h), 0, "BH04: bind allocates no chunk");
    check_u64(h->rmap.empty() ? 0 : 1, 1, "BH04: binding registered in rmap");

    /* 触页并首次以可写 PTE 映射 → 回调短锁置 kDirty。 */
    KURD_t lk{};
    chunk* c0 = h->ops->chunk_load_or_found(h, 0, &lk);
    check(c0 != nullptr && !error_kurd(lk), "BH04: load page0");
    check(!c0->has_flag(ummu::chunk_flags::kDirty),
          "BH04: fresh chunk not dirty before writable map");
    ummu_chunk_map_req req{};
    req.as = host_fake_as_ptr();
    req.host = h;
    req.c = c0;
    req.vbase = 0x10000;
    req.phys_base = chunk_phys_base(*c0);
    req.npages = 1;
    req.prot = make_prot(true);
    req.host_off = 0;
    KURD_t mk = ummu_chunk_map(&req, nullptr);
    check(!error_kurd(mk), "BH04: writable map succeeds");
    check(c0->has_flag(ummu::chunk_flags::kDirty),
          "BH04: writable map marks chunk dirty");
    check_u64(c0->pin_count, 0, "BH04: writable map consumes pin");
    check_u64(tree_count(h), 1, "BH04: only touched page loaded");

    /* 另一页只读映射：不标脏。 */
    chunk* c1 = h->ops->chunk_load_or_found(h, kPage, &lk);
    check(c1 != nullptr && !error_kurd(lk), "BH04: load page1");
    ummu_chunk_map_req req_ro{};
    req_ro.as = host_fake_as_ptr();
    req_ro.host = h;
    req_ro.c = c1;
    req_ro.vbase = 0x11000;
    req_ro.phys_base = chunk_phys_base(*c1);
    req_ro.npages = 1;
    req_ro.prot = make_prot(false);
    req_ro.host_off = kPage;
    check(!error_kurd(ummu_chunk_map(&req_ro, nullptr)),
          "BH04: read-only map succeeds");
    check(!c1->has_flag(ummu::chunk_flags::kDirty),
          "BH04: read-only map leaves chunk clean");
    check_u64(tree_count(h), 2,
              "BH04: untouched bound pages still have no chunk");

    KURD_t ub{};
    (void)ummu_unbind_all(iv, ub);
    KURD_t dk{};
    (void)ummu_interval_destroy(iv, dk);
    (void)ummu_host_put(h, ik);
}

/* ══════════════════════════════════════════════════════════════════════
 * B-H05：PTE D 扫描补抓（fake AS 验证编排）
 * ══════════════════════════════════════════════════════════════════════ */
struct dirty_binding_env {
    content_host_t* h = nullptr;
    process_vm_table vm{};
    ummu_interval_t* iv = nullptr;
};

bool setup_dirty_env(dirty_binding_env* env, uint64_t host_bytes,
                     uint64_t vbase, uint64_t npages, uint64_t host_off)
{
    KURD_t ik{};
    env->h = ummu_host_zero_create(host_bytes, ik);
    if (env->h == nullptr) return false;
    host_fake_as_reset();
    env->vm.address_space = host_fake_as_ptr();
    env->iv = ummu_interval_create(vbase, npages, make_prot(true), ik);
    if (env->iv == nullptr) return false;
    env->iv->owner_slot = &env->vm;
    KURD_t bk{};
    return !error_kurd(ummu_bind(env->iv, env->h, vbase, npages * kPage,
                                 host_off, bk));
}

void teardown_dirty_env(dirty_binding_env* env)
{
    if (env->iv != nullptr) {
        KURD_t ub{};
        (void)ummu_unbind_all(env->iv, ub);
        KURD_t dk{};
        (void)ummu_interval_destroy(env->iv, dk);
        env->iv = nullptr;
    }
    if (env->h != nullptr) {
        KURD_t ik{};
        (void)ummu_host_put(env->h, ik);
        env->h = nullptr;
    }
}

void map_fake_ptes(uint64_t vbase, uint64_t npages)
{
    vm_interval mi{};
    mi.vpn = vbase >> 12;
    mi.ppn = 0x100;
    mi.npages = npages;
    mi.access = make_prot(true);
    (void)host_fake_as_ptr()->enable_low_half_vm_interval(mi, nullptr);
}

void test_bh05_mark_dirty_from_ptes()
{
    KURD_t ik{};
    ummu_anon_max_order_set(0);

    /* 1) offset 换算 + 只标 RESIDENT/非 BORROWED + 无 D 不误标 + 未映射跳过。 */
    {
        dirty_binding_env env{};
        /* binding host_off=4K, vbase=0x20000, 4 pages；host 6 pages。 */
        check(setup_dirty_env(&env, 6 * kPage, 0x20000, 4, kPage),
              "BH05a: setup env");
        chunk* c_out = load_zero_chunk(env.h, 0);
        chunk* c_boff = load_zero_chunk(env.h, kPage);
        chunk* c_p2 = load_zero_chunk(env.h, 2 * kPage);
        chunk* c_p3 = load_zero_chunk(env.h, 3 * kPage);
        chunk* c_p4 = load_zero_chunk(env.h, 4 * kPage);
        chunk* c_p5 = load_zero_chunk(env.h, 5 * kPage);
        (void)c_out; (void)c_p3; (void)c_p5;
        check(c_boff && c_p2 && c_p4, "BH05a: chunks loaded");
        /* 把 p3 置为 BORROWED（临时），验证映射到它的脏 PTE 不误标。 */
        if (c_p3) {
            spinlock_interrupt_about_guard g(env.h->lock);
            c_p3->set_state(ummu::chunk_state::borrowed);
        }
        map_fake_ptes(0x20000, 4);
        host_fake_as_set_pte_dirty((0x21000) >> 12, true);  /* host 8192 */
        host_fake_as_set_pte_dirty((0x22000) >> 12, true);  /* host 12288(p3 borrowed) */
        host_fake_as_set_pte_dirty((0x23000) >> 12, true);  /* host 16384 */
        host_fake_as_set_pte_dirty((0x24000) >> 12, true);  /* 未映射 PTE（无 present） */
        uint64_t inv0 = g_host_fake_as_invalidate_calls;
        uint64_t scan0 = g_host_fake_as_scan_calls;
        KURD_t k = ummu_mark_dirty_from_ptes(env.h, 0, 6 * kPage);
        check(!error_kurd(k), "BH05a: mark_dirty success");
        check(g_host_fake_as_scan_calls > scan0, "BH05a: scan called");
        check(g_host_fake_as_invalidate_calls > inv0,
              "BH05a: TLB invalidation called for cleared D");
        check_u64(g_host_fake_as_invalidate_pages, 3,
                  "BH05a: 3 present dirty PTEs invalidated");
        check(c_p2->has_flag(ummu::chunk_flags::kDirty),
              "BH05a: D vpn translated to host off 8192 dirty");
        check(c_p4->has_flag(ummu::chunk_flags::kDirty),
              "BH05a: D vpn translated to host off 16384 dirty");
        check(!c_p3->has_flag(ummu::chunk_flags::kDirty),
              "BH05a: BORROWED chunk not marked dirty");
        check(!c_out->has_flag(ummu::chunk_flags::kDirty) &&
                  !c_boff->has_flag(ummu::chunk_flags::kDirty) &&
                  !c_p5->has_flag(ummu::chunk_flags::kDirty),
              "BH05a: unrelated chunks stay clean");
        check(!host_fake_as_pte_dirty((0x21000) >> 12) &&
                  !host_fake_as_pte_dirty((0x23000) >> 12),
              "BH05a: D bits cleared after scan");
        check(host_fake_as_pte_dirty((0x24000) >> 12),
              "BH05a: unpresent vpn skipped by scan");
        if (c_p3) {
            spinlock_interrupt_about_guard g(env.h->lock);
            c_p3->set_state(ummu::chunk_state::resident);
        }

        /* 无 D 扫描不误标：新加载另一宿主 chunk 未有脏 PTE。 */
        dirty_binding_env env2{};
        check(setup_dirty_env(&env2, 2 * kPage, 0x30000, 2, 0),
              "BH05a2: setup env2");
        chunk* c20 = load_zero_chunk(env2.h, 0);
        chunk* c21 = load_zero_chunk(env2.h, kPage);
        map_fake_ptes(0x30000, 2);
        uint64_t inv1 = g_host_fake_as_invalidate_calls;
        KURD_t k2 = ummu_mark_dirty_from_ptes(env2.h, 0, 2 * kPage);
        check(!error_kurd(k2), "BH05a2: no-D mark success");
        check(!c20->has_flag(ummu::chunk_flags::kDirty) &&
                  !c21->has_flag(ummu::chunk_flags::kDirty),
              "BH05a2: no D bits -> no dirty chunks");
        check_u64(g_host_fake_as_invalidate_calls, inv1,
                  "BH05a2: no D -> no TLB invalidation");
        teardown_dirty_env(&env2);
        teardown_dirty_env(&env);
    }

    /* 2) 批量 cursor：40 个连续脏 PTE > 单批 32，应多次 scan 并全部标脏。 */
    {
        constexpr uint64_t n = 40;
        dirty_binding_env env{};
        check(setup_dirty_env(&env, n * kPage, 0x50000, n, 0),
              "BH05b: setup 40-page env");
        chunk* chunks[n]{};
        for (uint64_t i = 0; i < n; ++i) {
            chunks[i] = load_zero_chunk(env.h, i * kPage);
        }
        map_fake_ptes(0x50000, n);
        for (uint64_t i = 0; i < n; ++i) {
            host_fake_as_set_pte_dirty((0x50000 >> 12) + i, true);
        }
        uint64_t scan0 = g_host_fake_as_scan_calls;
        KURD_t k = ummu_mark_dirty_from_ptes(env.h, 0, n * kPage);
        check(!error_kurd(k), "BH05b: mark 40 dirty success");
        check(g_host_fake_as_scan_calls >= scan0 + 2,
              "BH05b: batch cursor re-enters scan (>32 dirty)");
        check_u64(g_host_fake_as_scan_cleared, n,
                  "BH05b: all 40 D vpns cleared");
        bool all_dirty = true;
        bool all_clean_pte = true;
        for (uint64_t i = 0; i < n; ++i) {
            if (chunks[i] == nullptr ||
                !chunks[i]->has_flag(ummu::chunk_flags::kDirty)) {
                all_dirty = false;
            }
            if (host_fake_as_pte_dirty((0x50000 >> 12) + i)) {
                all_clean_pte = false;
            }
        }
        check(all_dirty, "BH05b: all 40 chunks marked dirty");
        check(all_clean_pte, "BH05b: all 40 D bits cleared");
        teardown_dirty_env(&env);
    }

    /* 3) 大页错误：已返回的脏 vpn 仍先标脏，错误透传并停止。 */
    {
        dirty_binding_env env{};
        check(setup_dirty_env(&env, 4 * kPage, 0x60000, 4, 0),
              "BH05c: setup huge env");
        chunk* c0 = load_zero_chunk(env.h, 0);
        chunk* c1 = load_zero_chunk(env.h, kPage);
        map_fake_ptes(0x60000, 4);
        host_fake_as_set_pte_dirty((0x60000 >> 12), true);
        host_fake_as_set_pte_dirty((0x61000 >> 12), true);
        g_host_fake_as_scan_huge_vpn = (0x61000 >> 12);
        KURD_t k = ummu_mark_dirty_from_ptes(env.h, 0, 4 * kPage);
        check(error_kurd(k), "BH05c: huge page error propagated");
        check(c0->has_flag(ummu::chunk_flags::kDirty),
              "BH05c: dirty vpn before huge still marked");
        check(!c1->has_flag(ummu::chunk_flags::kDirty),
              "BH05c: vpn at/after huge not marked");
        g_host_fake_as_scan_huge_vpn = UINT64_MAX;
        teardown_dirty_env(&env);
    }

    /* 4) 非法范围/空操作。 */
    KURD_t bad = ummu_mark_dirty_from_ptes(nullptr, 0, kPage);
    check(error_kurd(bad), "BH05d: null host rejected");
    dirty_binding_env env{};
    check(setup_dirty_env(&env, kPage, 0x70000, 1, 0), "BH05d: setup empty");
    check(!error_kurd(ummu_mark_dirty_from_ptes(env.h, kPage, kPage)),
          "BH05d: empty range success no-op");
    teardown_dirty_env(&env);
}

/* ══════════════════════════════════════════════════════════════════════
 * B-H06：回写状态机
 * ══════════════════════════════════════════════════════════════════════ */
void test_bh06_writeback_state_machine()
{
    KURD_t ik{};
    ummu_anon_max_order_set(0);
    host_fake_as_reset();

    content_host_t* h = ummu_host_zero_create(40 * kPage, ik);
    check(h != nullptr, "BH06: host create");
    if (h == nullptr) return;
    content_host_ops ops{};
    (void)make_ops_with(&ops, h, nullptr, fake_sync);
    h->ops = &ops;

    sync_ctx ctx{};
    g_sync = &ctx;

    chunk* c0 = load_zero_chunk(h, 0);
    check(c0 != nullptr, "BH06: load chunk off0");
    if (c0 == nullptr) { (void)ummu_host_put(h, ik); return; }
    /* 写入已知内容（帧由 FPA 桩 malloc 背衬，PHYACC_VA(pa)==pa）。 */
    uint64_t magic = 0x1122334455667788ull;
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(c0->real_address)),
                &magic, sizeof magic);

    /* 1) 成功路径：sync 前清 dirty/置 writeback/pin；成功后清 writeback/pin。 */
    mark_dirty_under_lock(h, c0);
    check(!error_kurd(vfs_host_writeback_range(h, 0, kPage)),
          "BH06: success writeback returns ok");
    check_u64(ctx.calls, 1, "BH06: sync called once");
    check(ctx.pin_seen && ctx.writeback_seen && ctx.dirty_cleared_seen,
          "BH06: sync context pin+kWriteback set, kDirty cleared");
    check(!ctx.first_word.empty() && ctx.first_word[0] == magic,
          "BH06: sync sees frame data");
    check(!c0->has_flag(ummu::chunk_flags::kDirty) &&
              !c0->has_flag(ummu::chunk_flags::kWriteback),
          "BH06: success clears dirty/writeback");
    check_u64(c0->pin_count, 0, "BH06: success returns pin to 0");

    /* 2) 无脏页跳过。 */
    check(!error_kurd(vfs_host_writeback_range(h, 0, kPage)),
          "BH06: clean range ok");
    check_u64(ctx.calls, 1, "BH06: clean chunk not synced again");

    /* 3) I/O 期间新写置 dirty 不被清掉。 */
    mark_dirty_under_lock(h, c0);
    ctx.redirty_on_sync = true;
    check(!error_kurd(vfs_host_writeback_range(h, 0, kPage)),
          "BH06: writeback with concurrent dirty succeeds");
    check_u64(ctx.calls, 2, "BH06: sync called for concurrent dirty");
    check(c0->has_flag(ummu::chunk_flags::kDirty),
          "BH06: new dirty during I/O preserved");
    check(!c0->has_flag(ummu::chunk_flags::kWriteback),
          "BH06: writeback cleared after concurrent dirty");
    check_u64(c0->pin_count, 0, "BH06: pin returned after concurrent dirty");
    /* 下一次回写应写回这份新脏。 */
    ctx.redirty_on_sync = false;
    check(!error_kurd(vfs_host_writeback_range(h, 0, kPage)),
          "BH06: second writeback succeeds");
    check_u64(ctx.calls, 3, "BH06: second writeback syncs new dirty");
    check(!c0->has_flag(ummu::chunk_flags::kDirty),
          "BH06: new dirty cleared on next writeback");

    /* 4) 失败路径：恢复 dirty、清 writeback、pin 归 0、返回错误。 */
    mark_dirty_under_lock(h, c0);
    ctx.fail = true;
    KURD_t fk = vfs_host_writeback_range(h, 0, kPage);
    check(error_kurd(fk), "BH06: sync failure propagates error");
    check_u64(ctx.calls, 4, "BH06: sync called on failure path");
    check(c0->has_flag(ummu::chunk_flags::kDirty),
          "BH06: failure restores kDirty");
    check(!c0->has_flag(ummu::chunk_flags::kWriteback),
          "BH06: failure clears kWriteback");
    check_u64(c0->pin_count, 0, "BH06: failure returns pin to 0");
    ctx.fail = false;
    check(!error_kurd(vfs_host_writeback_range(h, 0, kPage)),
          "BH06: retry after failure succeeds");
    check(!c0->has_flag(ummu::chunk_flags::kDirty),
          "BH06: retry clears dirty");

    /* 5) 多批（20 dirty > batch 16）与区间裁剪。 */
    ctx = sync_ctx{};
    constexpr uint64_t n = 20;
    std::vector<chunk*> cs;
    for (uint64_t i = 0; i < n; ++i) {
        chunk* c = load_zero_chunk(h, i * kPage);
        cs.push_back(c);
        if (c != nullptr) mark_dirty_under_lock(h, c);
    }
    KURD_t bk = vfs_host_writeback_range(h, 0, n * kPage);
    check(!error_kurd(bk), "BH06: 20-chunk batch writeback ok");
    check_u64(static_cast<uint64_t>(ctx.calls), n,
              "BH06: all 20 chunks synced across batches");
    bool all_clean = true;
    for (chunk* c : cs) {
        if (c == nullptr || c->has_flag(ummu::chunk_flags::kDirty) ||
            c->has_flag(ummu::chunk_flags::kWriteback) ||
            c->pin_count != 0) {
            all_clean = false;
        }
    }
    check(all_clean, "BH06: batch all clean and unpinned");

    /* 区间只覆盖第 0 页时，其他页即使 dirty 也不在此次回写范围。 */
    for (chunk* c : cs) {
        if (c != nullptr) mark_dirty_under_lock(h, c);
    }
    ctx = sync_ctx{};
    check(!error_kurd(vfs_host_writeback_range(h, 0, kPage)),
          "BH06: interval-scoped writeback ok");
    check_u64(ctx.calls, 1, "BH06: only in-range dirty chunk synced");
    check(cs[0] && !cs[0]->has_flag(ummu::chunk_flags::kDirty),
          "BH06: in-range chunk cleared");
    check(cs[1] && cs[1]->has_flag(ummu::chunk_flags::kDirty),
          "BH06: out-of-range chunk stays dirty");

    g_sync = nullptr;
    (void)ummu_host_put(h, ik);
}

/* ══════════════════════════════════════════════════════════════════════
 * evict：干净/脏/跳过/失败不丢
 * ══════════════════════════════════════════════════════════════════════ */
void test_evict()
{
    KURD_t ik{};
    ummu_anon_max_order_set(0);
    host_fake_as_reset();

    const int frames0 = g_host_fpa_frames_outstanding;
    content_host_t* h = ummu_host_zero_create(4 * kPage, ik);
    check(h != nullptr, "evict: host create");
    if (h == nullptr) return;
    content_host_ops ops{};
    (void)make_ops_with(&ops, h, nullptr, fake_sync);
    h->ops = &ops;
    sync_ctx ctx{};
    g_sync = &ctx;

    /* 1) 干净页：摘树 + 锁外释放帧。 */
    chunk* c0 = load_zero_chunk(h, 0);
    check(c0 != nullptr && tree_count(h) == 1, "evict: clean chunk loaded");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)frames0 + 1,
              "evict: frame allocated");
    uint64_t free0 = g_host_fpa_free_calls;
    check(!error_kurd(vfs_host_evict_chunk(h, 0)), "evict: clean evict ok");
    check_u64(tree_count(h), 0, "evict: clean removed from tree");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)frames0,
              "evict: clean frame freed");
    check(g_host_fpa_free_calls > free0, "evict: FPA free called");
    check_u64(ctx.calls, 0, "evict: clean does not call sync");
    /* 再次 evict 不存在 → 成功空操作。 */
    check(!error_kurd(vfs_host_evict_chunk(h, 0)),
          "evict: absent is no-op success");

    /* 2) 脏页：先 sync 成功再丢弃。 */
    chunk* c1 = load_zero_chunk(h, 0);
    check(c1 != nullptr, "evict: dirty chunk loaded");
    uint64_t magic = 0xfeedfacecafebeefull;
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(c1->real_address)),
                &magic, sizeof magic);
    mark_dirty_under_lock(h, c1);
    ctx = sync_ctx{};
    check(!error_kurd(vfs_host_evict_chunk(h, 0)),
          "evict: dirty evict ok");
    check_u64(ctx.calls, 1, "evict: dirty evict syncs once");
    check(ctx.pin_seen && ctx.writeback_seen && ctx.dirty_cleared_seen,
          "evict: dirty evict uses sync protocol");
    check(!ctx.first_word.empty() && ctx.first_word[0] == magic,
          "evict: sync sees dirty frame data");
    check_u64(tree_count(h), 0, "evict: dirty removed after sync");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)frames0,
              "evict: dirty frame freed after sync");

    /* 3) 写回失败：不丢帧/不摘树，dirty 恢复。 */
    chunk* c2 = load_zero_chunk(h, kPage);
    check(c2 != nullptr, "evict: failure chunk loaded");
    mark_dirty_under_lock(h, c2);
    ctx = sync_ctx{};
    ctx.fail = true;
    KURD_t ek = vfs_host_evict_chunk(h, kPage);
    check(error_kurd(ek), "evict: sync failure returns error");
    check(tree_count(h) == 1, "evict: failure keeps chunk in tree");
    check(find_chunk(h, kPage) == c2, "evict: failure keeps same chunk");
    check(c2->has_flag(ummu::chunk_flags::kDirty),
          "evict: failure restores dirty");
    check(!c2->has_flag(ummu::chunk_flags::kWriteback),
          "evict: failure clears writeback");
    check_u64(c2->pin_count, 0, "evict: failure returns pin");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)frames0 + 1,
              "evict: failure does not free frame");
    ctx.fail = false;
    check(!error_kurd(vfs_host_evict_chunk(h, kPage)),
          "evict: retry after failure succeeds");
    check_u64(tree_count(h), 0, "evict: retry removes chunk");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)frames0,
              "evict: retry frees frame");

    /* 4) busy 跳过：kWriteback / pin_count!=0 拒绝且不改状态。 */
    chunk* c3 = load_zero_chunk(h, 0);
    check(c3 != nullptr, "evict: busy chunk loaded");
    set_flag_under_lock(h, c3, ummu::chunk_flags::kWriteback, true);
    check(error_kurd(vfs_host_evict_chunk(h, 0)),
          "evict: kWriteback busy rejected");
    check(tree_count(h) == 1 && find_chunk(h, 0) == c3,
          "evict: kWriteback busy keeps chunk");
    check(c3->has_flag(ummu::chunk_flags::kWriteback),
          "evict: kWriteback flag untouched on reject");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)frames0 + 1,
              "evict: kWriteback reject keeps frame");
    set_flag_under_lock(h, c3, ummu::chunk_flags::kWriteback, false);
    {
        spinlock_interrupt_about_guard g(h->lock);
        ++c3->pin_count;
    }
    check(error_kurd(vfs_host_evict_chunk(h, 0)),
          "evict: pinned chunk rejected");
    check(tree_count(h) == 1 && c3->pin_count == 1,
          "evict: pinned reject keeps chunk/pin");
    {
        spinlock_interrupt_about_guard g(h->lock);
        --c3->pin_count;
    }
    check(!error_kurd(vfs_host_evict_chunk(h, 0)),
          "evict: clean unpinned evict after busy clears");
    check_u64(tree_count(h), 0, "evict: busy test cleanup tree empty");

    /* 5) BORROWED 拒绝（不 free 其 real_address 指针）。 */
    chunk* b = new chunk{};
    b->set_state(ummu::chunk_state::borrowed);
    b->real_address = 0x12345678;
    {
        spinlock_interrupt_about_guard g(h->lock);
        check(content_host_tree(h)->pages.insert(0, b),
              "evict: borrowed chunk inserted");
    }
    check(error_kurd(vfs_host_evict_chunk(h, 0)),
          "evict: BORROWED rejected");
    check(find_chunk(h, 0) == b &&
              b->state() == ummu::chunk_state::borrowed,
          "evict: BORROWED stays in tree/state");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)frames0,
              "evict: BORROWED reject does not free frame");
    {
        spinlock_interrupt_about_guard g(h->lock);
        (void)content_host_tree(h)->pages.erase(0);
    }
    delete b;

    g_sync = nullptr;
    (void)ummu_host_put(h, ik);
}

/* ══════════════════════════════════════════════════════════════════════
 * B-H11：chunk flags 保留位 / raw_meta 保留区不变 / 无 kLocked
 * ══════════════════════════════════════════════════════════════════════ */
void test_bh11_meta_invariants()
{
    chunk c{};
    c.set_order(3);
    c.set_state(ummu::chunk_state::resident);
    c.add_flag(ummu::chunk_flags::kUptodate);
    c.add_flag(ummu::chunk_flags::kAccessed);
    c.add_flag(ummu::chunk_flags::kDetached);
    check(!c.has_flag(ummu::chunk_flags::kDirty) &&
              !c.has_flag(ummu::chunk_flags::kWriteback),
          "BH11: dirty/writeback initially clear");

    /* 回写状态机使用到的位转换不得破坏 order/state/保留区。 */
    c.add_flag(ummu::chunk_flags::kDirty);
    c.clear_flag(ummu::chunk_flags::kDirty);
    c.add_flag(ummu::chunk_flags::kWriteback);
    c.clear_flag(ummu::chunk_flags::kWriteback);
    c.add_flag(ummu::chunk_flags::kDirty);
    check_u64(c.order(), 3, "BH11: order preserved across flag ops");
    check(c.state() == ummu::chunk_state::resident,
          "BH11: state preserved across flag ops");
    check(c.has_flag(ummu::chunk_flags::kUptodate) &&
              c.has_flag(ummu::chunk_flags::kAccessed) &&
              c.has_flag(ummu::chunk_flags::kDetached),
          "BH11: existing kDetached/other flags preserved");
    check_u64(c.raw_meta >> 24, 0, "BH11: raw_meta reserved [24:63] zero");
    check_u64(c.flags() & ummu::chunk_flags::kReservedMask, 0,
              "BH11: flag reserved bit5..11 zero");

    /* 已删除 kLocked：使用的 flag 恰为 5 位（bit0..4），其余保留。 */
    check_u64(ummu::chunk_flags::kUsedMask, 0x001F,
              "BH11: used flags exactly 5 bits (no kLocked)");
    check_u64(ummu::chunk_flags::kReservedMask, 0x0FE0,
              "BH11: reserved flags bit5..11");

    /* 极端位组合也不越界触碰 raw_meta 保留区。 */
    chunk c2{};
    c2.set_order(7);
    c2.set_state(ummu::chunk_state::swapped);
    c2.add_flag(ummu::chunk_flags::kDirty |
                ummu::chunk_flags::kWriteback |
                ummu::chunk_flags::kUptodate |
                ummu::chunk_flags::kAccessed |
                ummu::chunk_flags::kDetached);
    check_u64(c2.raw_meta >> 24, 0,
              "BH11: all flags set leaves raw_meta reserved zero");
    check_u64(c2.order(), 7, "BH11: order intact with all flags");
    check(c2.state() == ummu::chunk_state::swapped,
          "BH11: state intact with all flags");
}

/* ══════════════════════════════════════════════════════════════════════
 * inode_host 通用慢路径：readpage_paddr 优先 + kUptodate
 * ══════════════════════════════════════════════════════════════════════ */
struct rp_ctx {
    int readpage_calls = 0;
    int readpage_paddr_calls = 0;
    phyaddr_t got_pa = 0;
    void* got_kva = nullptr;
    uint64_t got_off = 0;
    int ret = 0;
};
rp_ctx* g_rp = nullptr;

int fake_readpage(inode_t* ino, uint64_t off, void* kva)
{
    (void)ino; (void)off; (void)kva;
    if (g_rp) ++g_rp->readpage_calls;
    return g_rp ? g_rp->ret : 0;
}

int fake_readpage_paddr(inode_t* ino, uint64_t off, phyaddr_t pa, void* kva)
{
    (void)ino;
    if (g_rp) {
        ++g_rp->readpage_paddr_calls;
        g_rp->got_off = off;
        g_rp->got_pa = pa;
        g_rp->got_kva = kva;
    }
    if (g_rp && g_rp->ret < 0) return g_rp->ret;
    /* 写一个可识别字节确认 kva 可用。 */
    if (kva != nullptr) static_cast<uint8_t*>(kva)[0] = 0x5A;
    return 0;
}

void init_test_inode(inode_t* ino, const inode_ops* op, uint64_t size)
{
    ino->host.klass = CONTENT_INODE;
    ino->host.ops = vfs_inode_host_ops();
    ino->host.refcount = 1;
    ino->tree.klass = static_cast<uint8_t>(CONTENT_INODE);
    ino->tree.host = &ino->host;
    ino->i_size = size;
    ino->i_op = op;
}

void cleanup_inode_chunk(inode_t* ino, uint64_t off)
{
    chunk* c = nullptr;
    {
        spinlock_interrupt_about_guard g(ino->host.lock);
        c = ino->tree.pages.erase(off);
    }
    if (c != nullptr) {
        if (c->real_address != 0 &&
            c->state() == ummu::chunk_state::resident) {
            (void)FreePagesAllocator::free(c->real_address, kPage, true);
        }
        delete c;
    }
}

void test_readpage_paddr_and_uptodate()
{
    const int frames0 = g_host_fpa_frames_outstanding;

    /* 1) 两个槽都存在：优先 readpage_paddr，成功插入置 kUptodate。 */
    {
        inode_t ino{};
        inode_ops op{};
        op.readpage = fake_readpage;
        op.readpage_paddr = fake_readpage_paddr;
        init_test_inode(&ino, &op, 2 * kPage);
        rp_ctx ctx{};
        g_rp = &ctx;
        KURD_t k{};
        chunk* c = ino.host.ops->chunk_load_or_found(&ino.host, 0, &k);
        check(c != nullptr && !error_kurd(k), "inode: paddr load ok");
        check_u64(static_cast<uint64_t>(ctx.readpage_paddr_calls), 1,
                  "inode: readpage_paddr preferred");
        check_u64(static_cast<uint64_t>(ctx.readpage_calls), 0,
                  "inode: readpage not called when paddr present");
        if (c != nullptr) {
            check(ctx.got_pa == c->real_address,
                  "inode: readpage_paddr got chunk paddr");
            check(ctx.got_kva == reinterpret_cast<void*>(
                                     static_cast<uintptr_t>(ctx.got_pa)),
                  "inode: readpage_paddr got matching PHYACC kva");
            check_u64(ctx.got_off, 0, "inode: readpage_paddr page_off");
            check(c->has_flag(ummu::chunk_flags::kUptodate),
                  "inode: inserted chunk marked kUptodate");
            check_u64(c->raw_meta >> 24, 0,
                      "inode: kUptodate leaves raw_meta reserved zero");
            check(c->state() == ummu::chunk_state::resident,
                  "inode: inserted chunk resident");
            ummu_chunk_put(&ino.host, c, 0);
        }
        g_rp = nullptr;
        cleanup_inode_chunk(&ino, 0);
        ino.tree.pages.clear();
    }
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)frames0,
              "inode: paddr path frame reclaimed");

    /* 2) 仅 readpage：回退旧槽并同样置 kUptodate。 */
    {
        inode_t ino{};
        inode_ops op{};
        op.readpage = fake_readpage;
        init_test_inode(&ino, &op, kPage);
        rp_ctx ctx{};
        g_rp = &ctx;
        KURD_t k{};
        chunk* c = ino.host.ops->chunk_load_or_found(&ino.host, 0, &k);
        check(c != nullptr && !error_kurd(k), "inode: readpage fallback ok");
        check_u64(static_cast<uint64_t>(ctx.readpage_calls), 1,
                  "inode: readpage called when paddr absent");
        check(c != nullptr && c->has_flag(ummu::chunk_flags::kUptodate),
              "inode: readpage fallback chunk kUptodate");
        if (c != nullptr) ummu_chunk_put(&ino.host, c, 0);
        g_rp = nullptr;
        cleanup_inode_chunk(&ino, 0);
        ino.tree.pages.clear();
    }
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)frames0,
              "inode: readpage fallback frame reclaimed");

    /* 3) readpage_paddr 失败：不插树、不泄漏帧、不置 Uptodate。 */
    {
        inode_t ino{};
        inode_ops op{};
        op.readpage = fake_readpage;
        op.readpage_paddr = fake_readpage_paddr;
        init_test_inode(&ino, &op, kPage);
        rp_ctx ctx{};
        ctx.ret = -5;   /* -EIO */
        g_rp = &ctx;
        KURD_t k{};
        chunk* c = ino.host.ops->chunk_load_or_found(&ino.host, 0, &k);
        check(c == nullptr && error_kurd(k),
              "inode: readpage_paddr failure rejects");
        check_u64(tree_count(&ino.host), 0,
                  "inode: failure inserts no chunk");
        g_rp = nullptr;
        ino.tree.pages.clear();
    }
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)frames0,
              "inode: failure path frame reclaimed");
}

} // namespace

int main()
{
    KURD_t ik{};
    check(!error_kurd(ummu_init(ik)), "ummu_init");
    check(!error_kurd(ummu_tree_registry_init(64, ik)), "tree_registry_init");
    host_fake_as_reset();
    ummu_anon_max_order_set(0);

    test_bh04_writable_map_dirty();
    test_bh05_mark_dirty_from_ptes();
    test_bh06_writeback_state_machine();
    test_evict();
    test_bh11_meta_invariants();
    test_readpage_paddr_and_uptodate();

    std::printf("##S1_HOST_STATE_RESULT## pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
