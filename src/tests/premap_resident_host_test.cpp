// premap_resident_host_test.cpp — S1 MAP_SHARED 提前映射宿主单测
//
// 覆盖（Docs/SparrowOS_user_call/mmap_premap_cow_draft.md §3.3.1/§3.3.2/§4.1）：
//   1) inode host chunk_lookup_resident：仅 RESIDENT && real_address!=0 返回并 pin；
//      洞 / SWAPPED / FAULTING / BORROWED 返回 nullptr + PAGE_NOT_BACKED，不分配
//      新页、不读盘、不产生 pin；pin 由 ummu_chunk_put 配对归还；
//   2) private_file host lookup_resident 保守查询（仅 RESIDENT，不建借用）；
//   3) ummu_host_scan_resident：分批 cursor 前进、cap 截断、跳过非 RESIDENT /
//      BORROWED，pin 与 put 配对；不改树/不分配帧；
//   4) vfs_inode_premap_resident + 假 AddressSpace：按 binding 窗口与 i_size
//      （含部分尾页）裁剪；只映射 RESIDENT 页；map_count 对称；pin 归零；
//      单块 enable 失败只跳过该块，不泄漏 pin / 不半更新 map_count。

#include "vfs/vfs.h"
#include "vfs/private_file.h"
#include "vfs/inode.h"
#include "ummu/ummu.h"
#include "memory/AddresSpace.h"

#include <cstdio>
#include <cstring>

extern AddressSpace* host_fake_as_ptr();
extern void host_fake_as_reset();
extern uint64_t host_fake_as_pte_count();
extern uint64_t g_host_fake_as_enable_pages;
extern bool host_fake_as_get_prot(uint64_t vpn, pgaccess* out);
extern uint64_t g_host_fake_as_fail_vpn;
extern int g_host_fpa_frames_outstanding;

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
        std::printf("##PREMARK_HOST_FAIL## %s\n", what);
    }
}

void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##PREMARK_HOST_FAIL## %s: got=%llu want=%llu\n", what,
                    static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    }
}

void init_inode(inode_t* ino, uint64_t size)
{
    ino->host.klass    = CONTENT_INODE;
    ino->host.ops      = vfs_inode_host_ops();
    ino->host.refcount = 1;   /* 测试侧创建引用，避免 unbind 归零触发销毁 */
    ino->tree.klass    = static_cast<uint8_t>(CONTENT_INODE);
    ino->tree.host     = &ino->host;
    ino->i_size        = size;
    ino->i_op          = nullptr;   /* 若误走 readpage/alloc 会失败暴露 */
}

chunk* insert_chunk(inode_t* ino, uint64_t off, ummu::chunk_state st,
                    uint64_t real)
{
    chunk* c = new chunk{};
    c->set_state(st);
    c->set_order(0);
    c->real_address = real;
    bool ok = false;
    {
        spinlock_interrupt_about_guard g(ino->host.lock);
        ok = ino->tree.pages.insert(off, c);
    }
    if (!ok) {
        delete c;
        return nullptr;
    }
    return c;
}

chunk* find_chunk(inode_t* ino, uint64_t off)
{
    spinlock_interrupt_about_guard g(ino->host.lock);
    return ino->tree.pages.find(off);
}

uint64_t tree_count(inode_t* ino)
{
    spinlock_interrupt_about_guard g(ino->host.lock);
    return ino->tree.pages.nr_entries();
}

void clear_tree(inode_t* ino)
{
    chunk* batch[32];
    uint64_t keys[32];
    unsigned n = 0;
    for (;;) {
        n = 0;
        {
            spinlock_interrupt_about_guard g(ino->host.lock);
            ino->tree.pages.for_each([&](uint64_t off, chunk& c) {
                keys[n] = off;
                batch[n++] = &c;
                return n < 32;
            });
            for (unsigned i = 0; i < n; ++i)
                batch[i] = ino->tree.pages.erase(keys[i]);
        }
        if (n == 0) break;
        for (unsigned i = 0; i < n; ++i) delete batch[i];
    }
    spinlock_interrupt_about_guard g(ino->host.lock);
    ino->tree.pages.clear();
}

void test_inode_lookup_resident()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    inode_t ino{};
    init_inode(&ino, 5 * kPage);

    chunk* c0 = insert_chunk(&ino, 0,         ummu::chunk_state::resident, 0x100000);
    chunk* c1 = insert_chunk(&ino, 1 * kPage, ummu::chunk_state::swapped,  0x200000);
    chunk* c2 = insert_chunk(&ino, 2 * kPage, ummu::chunk_state::borrowed, 0x300000);
    chunk* c3 = insert_chunk(&ino, 4 * kPage, ummu::chunk_state::faulting, 0x400000);
    (void)c1; (void)c2; (void)c3;
    check(c0 != nullptr, "lk: insert resident chunk");
    const uint64_t cnt0 = tree_count(&ino);
    check_u64(cnt0, 4, "lk: tree has 4 chunks");

    const content_host_ops* ops = ino.host.ops;
    check(ops != nullptr && ops->chunk_lookup_resident != nullptr,
          "lk: inode ops has chunk_lookup_resident");

    KURD_t k{};
    chunk* hit = ops->chunk_lookup_resident(&ino.host, 0, &k);
    check(hit == c0, "lk: resident chunk returned");
    check(k.result == result_code::SUCCESS, "lk: resident lookup success kurd");
    check_u64(c0 ? c0->pin_count : 99, 1, "lk: resident hit pinned once");
    check_u64(tree_count(&ino), cnt0, "lk: lookup does not insert/allocate");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)frames0,
              "lk: lookup does not allocate frames");

    ummu_chunk_put(&ino.host, hit, 0);
    check_u64(c0 ? c0->pin_count : 99, 0, "lk: pin paired by ummu_chunk_put");
    check_u64(c0 ? c0->map_count : 99, 0, "lk: put(0) does not bump map_count");

    const uint64_t miss_offs[] = { 1 * kPage, 2 * kPage, 3 * kPage, 4 * kPage };
    for (uint64_t off : miss_offs) {
        KURD_t mk{};
        chunk* m = ops->chunk_lookup_resident(&ino.host, off, &mk);
        check(m == nullptr, "lk: nonresident/hole returns nullptr");
        check(error_kurd(mk) && mk.reason == UMMU_FETCH_PAGE_NOT_BACKED,
              "lk: nonresident/hole -> PAGE_NOT_BACKED");
    }
    check_u64(c1 ? c1->pin_count : 99, 0, "lk: SWAPPED not pinned");
    check_u64(c2 ? c2->pin_count : 99, 0, "lk: BORROWED not treated as resident");
    check_u64(c3 ? c3->pin_count : 99, 0, "lk: FAULTING not pinned");
    check_u64(tree_count(&ino), cnt0, "lk: misses do not allocate/insert");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)frames0,
              "lk: misses do not allocate frames");

    /* 越 i_size / 非页对齐 / 非法宿主错误面。 */
    KURD_t ek{};
    check(ops->chunk_lookup_resident(&ino.host, 5 * kPage, &ek) == nullptr &&
              error_kurd(ek),
          "lk: off >= i_size rejects");
    KURD_t ak{};
    check(ops->chunk_lookup_resident(&ino.host, 1, &ak) == nullptr &&
              error_kurd(ak),
          "lk: unaligned off rejects");

    /* i_size 缩小后原先 resident 页也必须拒绝（不 pin）。 */
    ino.i_size = 0;
    KURD_t sk{};
    check(ops->chunk_lookup_resident(&ino.host, 0, &sk) == nullptr &&
              error_kurd(sk),
          "lk: truncated i_size rejects resident off");
    check_u64(c0 ? c0->pin_count : 99, 0,
              "lk: truncated reject produces no pin");

    clear_tree(&ino);
}

void test_private_lookup_resident()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    private_file_t pf{};
    pf.host.klass       = CONTENT_PRIVATE_FILE;
    pf.host.ops         = vfs_private_file_host_ops();
    pf.host.window_size = 2 * kPage;
    pf.tree.klass       = static_cast<uint8_t>(CONTENT_PRIVATE_FILE);
    pf.tree.host        = &pf.host;

    chunk* r = new chunk{};
    r->set_state(ummu::chunk_state::resident);
    r->real_address = 0x110000;
    chunk* n = new chunk{};
    n->set_state(ummu::chunk_state::faulting);
    n->real_address = 0x120000;
    pf.tree.pages.insert(0, r);
    pf.tree.pages.insert(kPage, n);
    check(pf.host.ops->chunk_lookup_resident != nullptr,
          "pf lk: private ops has lookup_resident");

    KURD_t k{};
    chunk* hit = pf.host.ops->chunk_lookup_resident(&pf.host, 0, &k);
    check(hit == r && k.result == result_code::SUCCESS,
          "pf lk: resident hit success");
    check_u64(r->pin_count, 1, "pf lk: resident pinned");
    ummu_chunk_put(&pf.host, hit, 0);
    check_u64(r->pin_count, 0, "pf lk: pin paired");

    KURD_t mk{};
    check(pf.host.ops->chunk_lookup_resident(&pf.host, kPage, &mk) == nullptr &&
              error_kurd(mk) && mk.reason == UMMU_FETCH_PAGE_NOT_BACKED,
          "pf lk: nonresident -> null + NOT_BACKED");
    check_u64(n->pin_count, 0, "pf lk: nonresident not pinned");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)frames0,
              "pf lk: no frame allocation");
    delete pf.tree.pages.erase(0);
    delete pf.tree.pages.erase(kPage);
    pf.tree.pages.clear();
}

void test_scan_resident_cursor_cap()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    inode_t ino{};
    init_inode(&ino, 8 * kPage);

    chunk* c0 = insert_chunk(&ino, 0 * kPage, ummu::chunk_state::resident, 0x200000);
    chunk* c1 = insert_chunk(&ino, 1 * kPage, ummu::chunk_state::resident, 0x201000);
    chunk* c2 = insert_chunk(&ino, 2 * kPage, ummu::chunk_state::resident, 0x202000);
    chunk* n0 = insert_chunk(&ino, 3 * kPage, ummu::chunk_state::faulting, 0x203000);
    chunk* c3 = insert_chunk(&ino, 4 * kPage, ummu::chunk_state::resident, 0x204000);
    chunk* b0 = insert_chunk(&ino, 5 * kPage, ummu::chunk_state::borrowed, 0x205000);
    chunk* c4 = insert_chunk(&ino, 7 * kPage, ummu::chunk_state::resident, 0x207000);
    check(c0 && c1 && c2 && c3 && c4 && n0 && b0, "scan: insert chunks");
    const uint64_t cnt0 = tree_count(&ino);

    ummu_resident_snap out[2]{};
    uint64_t cursor = 0;
    KURD_t k{};

    uint32_t n = ummu_host_scan_resident(&ino.host, 0, 8 * kPage, &cursor,
                                         out, 2, &k);
    check_u64(n, 2, "scan: batch1 returns cap=2");
    check(k.result == result_code::SUCCESS, "scan: batch1 success kurd");
    check(out[0].c == c0 && out[1].c == c1, "scan: batch1 offsets ascending");
    check_u64(out[0].off, 0, "scan: batch1 snap0 off");
    check_u64(out[1].off, kPage, "scan: batch1 snap1 off");
    check_u64(out[0].bytes, kPage, "scan: snap bytes=4K");
    check_u64(cursor, 2 * kPage, "scan: batch1 cursor advances to 2 pages");
    check_u64(c0->pin_count, 1, "scan: c0 pinned");
    check_u64(c1->pin_count, 1, "scan: c1 pinned");

    uint32_t n2 = ummu_host_scan_resident(&ino.host, 0, 8 * kPage, &cursor,
                                          out, 2, &k);
    check_u64(n2, 2, "scan: batch2 returns 2 (skip FAULTING/BORROWED)");
    check(out[0].c == c2 && out[1].c == c3,
          "scan: batch2 returns RESIDENT c2/c3 only");
    check_u64(cursor, 7 * kPage,
              "scan: batch2 cursor stops at next RESIDENT chunk");
    check_u64(n0->pin_count, 0, "scan: FAULTING skipped not pinned");
    check_u64(b0->pin_count, 0, "scan: BORROWED skipped not pinned");

    uint32_t n3 = ummu_host_scan_resident(&ino.host, 0, 8 * kPage, &cursor,
                                          out, 2, &k);
    check_u64(n3, 1, "scan: batch3 returns last chunk");
    check(out[0].c == c4, "scan: batch3 returns c4");
    check_u64(cursor, 8 * kPage, "scan: batch3 cursor reaches off_hi");

    uint32_t n4 = ummu_host_scan_resident(&ino.host, 0, 8 * kPage, &cursor,
                                          out, 2, &k);
    check_u64(n4, 0, "scan: done cursor returns 0");
    check_u64(tree_count(&ino), cnt0, "scan: does not allocate/insert");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)frames0,
              "scan: does not allocate frames");

    const chunk* pinned[] = { c0, c1, c2, c3, c4 };
    for (const chunk* c : pinned) {
        check_u64(c->pin_count, 1, "scan: returned chunk pin=1");
        ummu_chunk_put(&ino.host, const_cast<chunk*>(c), 0);
        check_u64(c->pin_count, 0, "scan: pin paired by put");
        check_u64(c->map_count, 0, "scan: put(0) leaves map_count=0");
    }
    clear_tree(&ino);
}

pgaccess rw_prot()
{
    pgaccess p{};
    p.is_kernel = 0;
    p.is_writeable = 1;
    p.is_readable = 1;
    p.is_executable = 0;
    p.is_global = 0;
    p.cache_strategy = WB;
    return p;
}

void test_premap()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    inode_t ino{};
    /* 2 full pages + 100B partial third: pages 0,1,2 valid; page 3 beyond i_size. */
    init_inode(&ino, 2 * kPage + 100);

    chunk* c0 = insert_chunk(&ino, 0 * kPage, ummu::chunk_state::resident, 0x300000);
    chunk* c1 = insert_chunk(&ino, 1 * kPage, ummu::chunk_state::faulting, 0x301000);
    chunk* c2 = insert_chunk(&ino, 2 * kPage, ummu::chunk_state::resident, 0x302000);
    chunk* c3 = insert_chunk(&ino, 3 * kPage, ummu::chunk_state::resident, 0x303000);
    check(c0 && c1 && c2 && c3, "premap: insert chunks");
    const uint64_t cnt0 = tree_count(&ino);

    process_vm_table vm{};
    vm.address_space = host_fake_as_ptr();
    pgaccess prot = rw_prot();
    KURD_t k{};
    ummu_interval_t* iv = ummu_interval_create(0x40000, 4, prot, k);
    check(iv != nullptr, "premap: interval create");
    if (!iv) { clear_tree(&ino); return; }
    iv->owner_slot = &vm;

    KURD_t bk{};
    check(ummu_bind(iv, &ino.host, 0x40000, 4 * kPage, 0, bk).result ==
              result_code::SUCCESS,
          "premap: bind shared host");
    check_u64(ino.host.refcount, 2, "premap: bind took host ref");

    host_fake_as_reset();
    KURD_t pk = vfs_inode_premap_resident(host_fake_as_ptr(), iv, &ino.host,
                                          0, 4 * kPage, iv->vend, prot);
    check(pk.result == result_code::SUCCESS, "premap: call success kurd");

    check_u64(host_fake_as_pte_count(), 2,
              "premap: only resident pages within i_size mapped");
    check_u64(g_host_fake_as_enable_pages, 2, "premap: 2 enable pages");
    check_u64(c0->map_count, 1, "premap: page0 map_count=1");
    check_u64(c1->map_count, 0, "premap: nonresident page1 not mapped");
    check_u64(c2->map_count, 1, "premap: partial-tail page2 mapped");
    check_u64(c3->map_count, 0, "premap: beyond i_size page3 not mapped");
    check_u64(c0->pin_count, 0, "premap: page0 pin consumed");
    check_u64(c2->pin_count, 0, "premap: page2 pin consumed");
    check_u64(c3->pin_count, 0, "premap: skipped page3 pin released");
    check_u64(tree_count(&ino), cnt0, "premap: no new chunks allocated");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)frames0,
              "premap: no FPA allocation");

    pgaccess got{};
    check(host_fake_as_get_prot(0x40000 >> 12, &got) &&
              got.is_writeable == 1 && got.is_readable == 1,
          "premap: RW prot applied from interval/prot");
    check(!host_fake_as_get_prot(0x41000 >> 12, &got),
          "premap: nonresident page1 has no PTE");
    check(!host_fake_as_get_prot(0x43000 >> 12, &got),
          "premap: beyond-EOF page3 has no PTE");

    /* 失败跳过：让 page2 的 enable 失败，只跳过该块，不泄漏 pin/账目。 */
    ummu_unmap_result ur{};
    check(ummu_interval_unmap_range(host_fake_as_ptr(), iv,
                                    iv->vbase, iv->vend, &ur).result ==
              result_code::SUCCESS,
          "premap: unmap after first pass");
    check_u64(c0->map_count, 0, "premap: page0 map_count cleared");
    check_u64(c2->map_count, 0, "premap: page2 map_count cleared");

    host_fake_as_reset();
    g_host_fake_as_fail_vpn = 0x42000 >> 12;   /* page2 (chunk off 8192) */
    pk = vfs_inode_premap_resident(host_fake_as_ptr(), iv, &ino.host,
                                   0, 4 * kPage, iv->vend, prot);
    check(pk.result == result_code::SUCCESS,
          "premap fail: overall call still best-effort success");
    check_u64(host_fake_as_pte_count(), 1,
              "premap fail: only page0 mapped, page2 skipped");
    check_u64(c0->map_count, 1, "premap fail: page0 map_count=1");
    check_u64(c1->map_count, 0, "premap fail: nonresident page1 map_count=0");
    check_u64(c2->map_count, 0, "premap fail: failed page2 map_count stays 0");
    check_u64(c0->pin_count, 0, "premap fail: page0 pin consumed");
    check_u64(c2->pin_count, 0, "premap fail: failed page2 pin consumed");
    g_host_fake_as_fail_vpn = UINT64_MAX;

    /* 清掉失败轮留下的 page0 PTE，再测 binding 窗口裁剪。 */
    ummu_unmap_result ur_fail{};
    (void)ummu_interval_unmap_range(host_fake_as_ptr(), iv,
                                    iv->vbase, iv->vend, &ur_fail);
    check_u64(c0->map_count, 0, "premap fail: page0 map_count decremented");
    check_u64(host_fake_as_pte_count(), 0,
              "premap fail: page0 PTE cleared before clip test");

    /* binding 窗口裁剪：单独 interval 只绑 1 页宽（host_off 0 bytes 4K）→
     * 即便 inode 的 page2 也 resident，只应映射 page0。 */
    ummu_interval_t* iv_b = ummu_interval_create(0x50000, 1, prot, k);
    check(iv_b != nullptr, "premap clip: interval create");
    if (iv_b) {
        iv_b->owner_slot = &vm;
        KURD_t b2{};
        check(ummu_bind(iv_b, &ino.host, 0x50000, 1 * kPage, 0, b2).result ==
                  result_code::SUCCESS,
              "premap clip: bind 1-page window");
        host_fake_as_reset();
        pk = vfs_inode_premap_resident(host_fake_as_ptr(), iv_b, &ino.host,
                                       0, 1 * kPage, iv_b->vend, prot);
        check(pk.result == result_code::SUCCESS, "premap clip: call success");
        check_u64(host_fake_as_pte_count(), 1,
                  "premap clip: only page0 inside 1-page binding window");
        check_u64(c2->map_count, 0,
                  "premap clip: page2 stays unmapped outside binding window");
        check_u64(c0->map_count, 1,
                  "premap clip: page0 mapped once at clip VA");
        ummu_unmap_result ur_b{};
        (void)ummu_interval_unmap_range(host_fake_as_ptr(), iv_b,
                                        iv_b->vbase, iv_b->vend, &ur_b);
        KURD_t ub{};
        check(ummu_unbind_all(iv_b, ub).result == result_code::SUCCESS,
              "premap clip: unbind");
        KURD_t dk{};
        check(ummu_interval_destroy(iv_b, dk).result == result_code::SUCCESS,
              "premap clip: destroy");
    }

    /* 清理 iv 的 PTE 与绑定（只保留测试创建引用，避免触发 release）。 */
    ummu_unmap_result ur2{};
    (void)ummu_interval_unmap_range(host_fake_as_ptr(), iv,
                                    iv->vbase, iv->vend, &ur2);
    check_u64(c0->map_count, 0, "premap: page0 map_count cleared at cleanup");
    check_u64(c2->map_count, 0, "premap: page2 map_count cleared at cleanup");
    KURD_t ub{};
    check(ummu_unbind_all(iv, ub).result == result_code::SUCCESS,
          "premap: unbind");
    KURD_t dk{};
    check(ummu_interval_destroy(iv, dk).result == result_code::SUCCESS,
          "premap: destroy");
    check_u64(ino.host.refcount, 1, "premap: test creation ref remains");
    clear_tree(&ino);
}

void test_chunk_meta_layout()
{
    chunk c{};
    check_u64(c.order(), 0, "meta: default order 0");
    check(c.state() == ummu::chunk_state::resident, "meta: default state resident");
    check_u64(c.flags(), 0, "meta: default flags 0");
    check_u64(c.raw_meta, 0, "meta: default raw_meta 0");

    c.set_order(0x3F);
    check_u64(c.order(), 0x3F, "meta: order 0x3F roundtrip");
    check(c.state() == ummu::chunk_state::resident, "meta: order set keeps state");
    check_u64(c.flags(), 0, "meta: order set keeps flags");
    check_u64(c.raw_meta >> 24, 0, "meta: reserved bits stay zero (order)");
    c.set_order(0);

    const ummu::chunk_state states[] = {
        ummu::chunk_state::resident,
        ummu::chunk_state::swapped,
        ummu::chunk_state::faulting,
        ummu::chunk_state::borrowed,
    };
    for (ummu::chunk_state st : states) {
        c.set_state(st);
        check(c.state() == st, "meta: state roundtrip");
        check_u64(c.order(), 0, "meta: state set keeps order");
        check_u64(c.flags(), 0, "meta: state set keeps flags");
        check_u64(c.raw_meta >> 24, 0, "meta: reserved bits stay zero (state)");
    }
    c.set_state(ummu::chunk_state::resident);

    const uint16_t flags[] = {
        ummu::chunk_flags::kDirty,
        ummu::chunk_flags::kWriteback,
        ummu::chunk_flags::kLocked,
        ummu::chunk_flags::kUptodate,
        ummu::chunk_flags::kAccessed,
        ummu::chunk_flags::kDetached,
    };
    uint16_t expected = 0;
    for (uint16_t flag : flags) {
        c.add_flag(flag);
        expected = static_cast<uint16_t>(expected | flag);
        check(c.has_flag(flag), "meta: add_flag sets bit");
        check_u64(c.flags(), expected, "meta: flags accumulate without clobber");
        check_u64(c.order(), 0, "meta: flags do not leak into order");
        check(c.state() == ummu::chunk_state::resident,
              "meta: flags do not leak into state");
        check_u64(c.raw_meta >> 24, 0, "meta: reserved bits stay zero (flag)");
    }
    for (uint16_t flag : flags) {
        c.set_flag(flag, false);
        expected = static_cast<uint16_t>(expected & ~flag);
        check(!c.has_flag(flag), "meta: set_flag(false) clears bit");
        check_u64(c.flags(), expected, "meta: clear keeps other flag bits");
    }
    c.add_flag(ummu::chunk_flags::kDirty);
    c.clear_flag(ummu::chunk_flags::kDirty);
    check(!c.has_flag(ummu::chunk_flags::kDirty), "meta: clear_flag clears bit");

    check(ummu::chunk_flags::kReservedMask != 0, "meta: reserved mask nonzero");
    check_u64(static_cast<uint64_t>(ummu::chunk_flags::kUsedMask |
                                    ummu::chunk_flags::kReservedMask),
              0x0FFF, "meta: used | reserved == 12-bit full mask");
    check_u64(sizeof(chunk), 32, "meta: sizeof chunk 32");
}

}  // namespace

int main()
{
    {
        KURD_t ik{};
        (void)ummu_init(ik);
        (void)ummu_tree_registry_init(64, ik);
    }
    test_inode_lookup_resident();
    test_private_lookup_resident();
    test_scan_resident_cursor_cap();
    test_premap();
    test_chunk_meta_layout();

    std::printf("pass=%d fail=%d\n", g_pass, g_fail);
    if (g_fail == 0) {
        std::printf("##PREMARK_HOST_PASS##\n");
        return 0;
    }
    return 1;
}
