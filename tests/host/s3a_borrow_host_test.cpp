// s3a_borrow_host_test.cpp — S3a MAP_PRIVATE 只读借用罩 / BORROWED 生命周期宿主单测
//
// 覆盖（Docs/SparrowOS_user_call/mmap_premap_cow_draft.md §3.2/§3.3.3/§3.4/§5.4/§8.1）：
//   1) ummu_host_unmap_range_filtered OWNED/BORROWED/ALL：只清对应 PTE、扣
//      alias/owned 各自 map_count、不动源 borrow_count；
//   2) BORROWED 读路径：只读 loader 命中 resident 源建 BORROWED alias（不分配
//      私有帧、源 borrow_count++）；partial/非驻留回退私有复制；写路径
//      chunk_load_or_found 不建 BORROWED（仍分配私有帧）；faultin 对坏源返回
//      错误而不是映射 paddr 0；
//   3) vfs_private_premap_resident：只读提前罩整页 resident、PTE 强制 RO、
//      alias.map_count 记自己、源 map_count 不继承、跳过 partial；
//   4) private_file_release / ummu_proxy_sweep_holes 退休 BORROWED：不调 FPA
//      free、不释放源 tmpfs 帧、源 borrow_count-- 对称；
//   5) vfs_private_invalidate_borrowed_range：撤 BORROWED PTE/删 alias/还
//      borrow_count，保留 OWNED 私有页与 PTE（D4）；
//   6) 源 truncate / punch_hole 接线：撤借用、保留 owned、源释放后未 CoW 页
//      按新 EOF 失败或重新播种洞零页；pin/borrow_count 守卫防源帧提前 free。

#include "fs/tmpfs/tmpfs.h"
#include "fs/tmpfs/tmpfs_inode.h"
#include "fs/tmpfs/tmpfs_dir.h"
#include "fs/tmpfs/tmpfs_pages.h"
#include "vfs/vfs.h"
#include "vfs/private_file.h"
#include "vfs/inode.h"
#include "vfs/namespace.h"
#include "memory/FreePagesAllocator.h"
#include "memory/AddresSpace.h"
#include "memory/main_phyaddr_access_window.h"
#include "ummu/ummu.h"
#include "ummu/ensure.h"
#include "abi/usercall_abi.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

/* ── krwlock / kmutex 宿主桩（与 tmpfs_host_test 同款）── */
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
} // namespace
void krwlock::lock_shared()  { rw_of(this).lock_shared(); }
void krwlock::unlock_shared(){ rw_of(this).unlock_shared(); }
void krwlock::lock()         { rw_of(this).lock(); }
void krwlock::unlock()       { rw_of(this).unlock(); }
uint32_t krwlock::waiter_count() { return 0; }

namespace {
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
void     kmutex::lock()       { mx_of(this).lock(); }
bool     kmutex::try_lock()   { return mx_of(this).try_lock(); }
void     kmutex::unlock()     { mx_of(this).unlock(); }
uint32_t kmutex::waiter_count(){ return 0; }

/* ── tmpfs 页数据面 OS 钩子（宿主桩）── */
static int g_tmpfs_frames = 0;
extern "C" uint64_t tmpfs_frame_alloc()
{
    void* p = nullptr;
    if (posix_memalign(&p, 4096, 4096) != 0) return 0;
    ++g_tmpfs_frames;
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p));
}
extern "C" void tmpfs_frame_free(uint64_t paddr)
{
    if (paddr == 0) return;
    std::free(reinterpret_cast<void*>(static_cast<uintptr_t>(paddr)));
    --g_tmpfs_frames;
}
extern "C" void* tmpfs_frame_map(uint64_t paddr)
{
    return reinterpret_cast<void*>(static_cast<uintptr_t>(paddr));
}
extern "C" uint64_t tmpfs_time_us() { return 1234567; }

/* ── 共用 fake AS / FPA 桩 ── */
extern AddressSpace* host_fake_as_ptr();
extern void host_fake_as_reset();
extern uint64_t host_fake_as_pte_count();
extern bool host_fake_as_get_prot(uint64_t vpn, pgaccess* out);
extern uint64_t g_host_fake_as_enable_pages;
extern int g_host_fpa_frames_outstanding;
extern uint64_t g_host_fpa_free_calls;

static int g_pass = 0;
static int g_fail = 0;

static void check(bool ok, const char* what)
{
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##S3A_HOST_FAIL## %s\n", what);
    }
}

static void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##S3A_HOST_FAIL## %s: got=%llu want=%llu\n", what,
                    static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    }
}

constexpr uint64_t kPage = 4096;
constexpr uint64_t kMask = kPage - 1;

static bool success_kurd(KURD_t k) { return !error_kurd(k); }

static pgaccess rw_prot()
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

static pgaccess ro_prot()
{
    pgaccess p = rw_prot();
    p.is_writeable = 0;
    return p;
}

static chunk* find_chunk_unlocked(content_host_t* h, uint64_t off)
{
    spinlock_interrupt_about_guard g(h->lock);
    return content_host_tree(h)->pages.find(off);
}

static uint64_t tree_count(content_host_t* h)
{
    spinlock_interrupt_about_guard g(h->lock);
    return content_host_tree(h)->pages.nr_entries();
}

static void delete_tree_chunks(content_host_t* h)
{
    chunk* batch[32];
    uint64_t keys[32];
    for (;;) {
        unsigned n = 0;
        {
            spinlock_interrupt_about_guard g(h->lock);
            content_host_tree(h)->pages.for_each([&](uint64_t off, chunk& c) {
                keys[n] = off;
                batch[n++] = &c;
                return n < 32;
            });
            for (unsigned i = 0; i < n; ++i) {
                batch[i] = content_host_tree(h)->pages.erase(keys[i]);
            }
        }
        if (n == 0) break;
        for (unsigned i = 0; i < n; ++i) delete batch[i];
    }
    spinlock_interrupt_about_guard g(h->lock);
    content_host_tree(h)->pages.clear();
}

/* ── 1) filtered unmap OWNED / BORROWED / ALL ── */
static void test_filtered_unmap()
{
    host_fake_as_reset();
    inode_t ino{};
    ino.host.klass    = CONTENT_INODE;
    ino.host.ops      = vfs_inode_host_ops();
    ino.host.refcount = 1;
    ino.tree.klass    = static_cast<uint8_t>(CONTENT_INODE);
    ino.tree.host     = &ino.host;
    ino.i_size        = 2 * kPage;

    chunk* src = new chunk{};
    src->set_state(ummu::chunk_state::resident);
    src->set_order(0);
    src->real_address = 0x100000;
    {
        spinlock_interrupt_about_guard g(ino.host.lock);
        ino.tree.pages.insert(0, src);
    }

    private_file_t pf{};
    pf.host.klass       = CONTENT_PRIVATE_FILE;
    pf.host.ops         = vfs_private_file_host_ops();
    pf.host.refcount    = 1;
    pf.host.window_size = 2 * kPage;
    pf.tree.klass       = static_cast<uint8_t>(CONTENT_PRIVATE_FILE);
    pf.tree.host        = &pf.host;
    pf.source_inode     = &ino;
    pf.source_off       = 0;
    pf.file_bytes       = 2 * kPage;
    pf.mode             = PRIVATE_FILE_USER_MAP;

    chunk* owned = new chunk{};
    owned->set_state(ummu::chunk_state::resident);
    owned->set_order(0);
    owned->real_address = 0x200000;

    chunk* alias = new chunk{};
    alias->set_state(ummu::chunk_state::borrowed);
    alias->set_order(0);
    alias->real_address =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(src));
    {
        spinlock_interrupt_about_guard g(pf.host.lock);
        pf.tree.pages.insert(0, owned);
        pf.tree.pages.insert(kPage, alias);
    }
    src->borrow_count = 1;

    process_vm_table vm{};
    vm.address_space = host_fake_as_ptr();
    KURD_t k{};
    ummu_interval_t* iv =
        ummu_interval_create(0x40000, 2, rw_prot(), k);
    check(iv != nullptr, "fumap: interval create");
    if (!iv) {
        delete_tree_chunks(&pf.host);
        delete_tree_chunks(&ino.host);
        return;
    }
    iv->owner_slot = &vm;
    KURD_t bk{};
    check(success_kurd(ummu_bind(iv, &pf.host, 0x40000, 2 * kPage, 0, bk)),
          "fumap: bind pf host");

    auto map_one = [&](chunk* c, uint64_t va, uint64_t phys, pgaccess prot) {
        {
            spinlock_interrupt_about_guard g(pf.host.lock);
            ++c->pin_count;
        }
        ummu_chunk_map_req req{};
        req.as = host_fake_as_ptr();
        req.host = &pf.host;
        req.c = c;
        req.vbase = va;
        req.phys_base = phys;
        req.npages = 1;
        req.prot = prot;
        ummu_chunk_map_result mr{};
        (void)ummu_chunk_map(&req, &mr);
    };

    map_one(owned, 0x40000, 0x200000, rw_prot());
    map_one(alias, 0x41000, 0x100000, ro_prot());
    check_u64(host_fake_as_pte_count(), 2, "fumap: 2 PTEs mapped");
    check_u64(owned->map_count, 1, "fumap: owned map_count 1");
    check_u64(alias->map_count, 1, "fumap: alias map_count 1");

    /* OWNED filter：只清 owned PTE。 */
    ummu_unmap_result ur{};
    KURD_t uk = ummu_host_unmap_range_filtered(&pf.host, 0, 2 * kPage,
                                               UMMU_UNMAP_OWNED, &ur);
    check(success_kurd(uk), "fumap: OWNED filter success");
    check_u64(ur.pte_cleared, 1, "fumap: OWNED cleared 1 PTE");
    check_u64(host_fake_as_pte_count(), 1, "fumap: alias PTE remains");
    check_u64(owned->map_count, 0, "fumap: owned map_count 0");
    check_u64(alias->map_count, 1, "fumap: alias map_count untouched");
    check_u64(src->borrow_count, 1, "fumap: unmap does not touch borrow_count");

    /* remap owned，然后 BORROWED filter 只清 alias PTE。 */
    map_one(owned, 0x40000, 0x200000, rw_prot());
    check_u64(host_fake_as_pte_count(), 2, "fumap: remapped owned PTE");
    ur = {};
    uk = ummu_host_unmap_range_filtered(&pf.host, 0, 2 * kPage,
                                        UMMU_UNMAP_BORROWED, &ur);
    check(success_kurd(uk), "fumap: BORROWED filter success");
    check_u64(ur.pte_cleared, 1, "fumap: BORROWED cleared 1 PTE");
    check_u64(host_fake_as_pte_count(), 1, "fumap: owned PTE remains");
    check_u64(owned->map_count, 1, "fumap: owned map_count stays 1");
    check_u64(alias->map_count, 0, "fumap: alias map_count 0");
    check_u64(src->borrow_count, 1, "fumap: borrow_count still 1");

    /* ALL：remap alias 后两页全清。 */
    map_one(alias, 0x41000, 0x100000, ro_prot());
    check_u64(host_fake_as_pte_count(), 2, "fumap: remapped alias PTE");
    ur = {};
    uk = ummu_host_unmap_range_filtered(&pf.host, 0, 2 * kPage,
                                        UMMU_UNMAP_ALL, &ur);
    check(success_kurd(uk), "fumap: ALL filter success");
    check_u64(ur.pte_cleared, 2, "fumap: ALL cleared 2 PTEs");
    check_u64(host_fake_as_pte_count(), 0, "fumap: ALL PTE table empty");
    check_u64(owned->map_count, 0, "fumap: ALL owned map_count 0");
    check_u64(alias->map_count, 0, "fumap: ALL alias map_count 0");

    /* 无效 filter 拒绝。 */
    ur = {};
    uk = ummu_host_unmap_range_filtered(&pf.host, 0, 2 * kPage,
                                        static_cast<ummu_unmap_chunk_filter_t>(9),
                                        &ur);
    check(error_kurd(uk), "fumap: invalid filter rejected");

    /* cleanup（测试侧不触发 release；手动清记录与源引用）。 */
    src->borrow_count = 0;
    KURD_t ub{};
    (void)ummu_unbind_all(iv, ub);
    KURD_t dk{};
    (void)ummu_interval_destroy(iv, dk);
    delete_tree_chunks(&pf.host);
    delete_tree_chunks(&ino.host);
}

/* ── 公共：建 tmpfs 文件并写 pages 页 pattern ── */
static long make_tmpfs_file(vfs_view_t* view, const char* path,
                            unsigned pages, unsigned extra_bytes = 0,
                            unsigned seed = 1)
{
    file_t* fd = nullptr;
    if (vfs_open(view, nullptr, path, O_CREAT | O_RDWR | O_TRUNC, 0644,
                 &fd) != 0 || fd == nullptr) {
        return -1;
    }
    static uint8_t buf[4096];
    for (unsigned p = 0; p < pages; ++p) {
        for (unsigned i = 0; i < kPage; ++i) {
            buf[i] = static_cast<uint8_t>(((p * 37u) + (i * 11u) + seed) & 0xffu);
        }
        int64_t w = vfs_write(fd, buf, kPage);
        if (w != (int64_t)kPage) {
            vfs_file_put(fd);
            return -1;
        }
    }
    if (extra_bytes > 0) {
        for (unsigned i = 0; i < extra_bytes; ++i) {
            buf[i] = static_cast<uint8_t>((0xA0u + i + seed) & 0xffu);
        }
        int64_t w = vfs_write(fd, buf, extra_bytes);
        if (w != (int64_t)extra_bytes) {
            vfs_file_put(fd);
            return -1;
        }
    }
    return reinterpret_cast<long>(fd);
}

static private_file_t* make_pf(inode_t* src, uint64_t so, uint64_t fb,
                               uint64_t wb, const char* label)
{
    KURD_t k{};
    content_host_t* h = vfs_private_file_create(src, so, fb, wb,
                                                PRIVATE_FILE_USER_MAP, k);
    check(h != nullptr && success_kurd(k), label);
    return h ? reinterpret_cast<private_file_t*>(h) : nullptr;
}

static void release_pf(private_file_t* pf, const char* label)
{
    if (!pf) return;
    KURD_t k{};
    KURD_t r = ummu_host_put(&pf->host, k);
    check(success_kurd(r), label);
}

static void drop_pin(private_file_t* pf, chunk* c)
{
    if (!pf || !c) return;
    ummu_chunk_put(&pf->host, c, 0);
}

static chunk* load_ro(private_file_t* pf, uint64_t off, KURD_t* out_k = nullptr)
{
    KURD_t k{};
    chunk* c = pf->host.ops->chunk_load_or_found_ro(&pf->host, off, &k);
    if (out_k) *out_k = k;
    return c;
}

static chunk* load_rw(private_file_t* pf, uint64_t off, KURD_t* out_k = nullptr)
{
    KURD_t k{};
    chunk* c = pf->host.ops->chunk_load_or_found(&pf->host, off, &k);
    if (out_k) *out_k = k;
    return c;
}

static uint64_t src_borrow_count(chunk* src_c)
{
    return src_c ? src_c->borrow_count : 0;
}

/* ── 2/3/4/5/6：集成 tmpfs 测试 ── */
static void test_borrow_lifecycle()
{
    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "s3a: view_create");
    if (!view) return;
    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 512, 64 };
    check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "s3a: mount /");
    if (!root) { vfs_view_put(view); return; }
    superblock_t* sb = root->mnt_sb;
    tmpfs_sb_info_t* info = sb->s_fs_info;

    const int fpa0 = g_host_fpa_frames_outstanding;
    const uint64_t fpa_free0 = g_host_fpa_free_calls;

    /* ── A. 只读 loader：resident 源建 BORROWED；不分配私有帧；release 不 free 源帧 ── */
    {
        long fd_l = make_tmpfs_file(view, "/rel", 1, 0, 0x11);
        check(fd_l > 0, "rel: create file");
        file_t* fd = reinterpret_cast<file_t*>(fd_l);
        inode_t* src = fd->f_inode;
        const uint32_t src_ref = src->i_count;
        const int tmpfs0 = g_tmpfs_frames;
        chunk* src_c = find_chunk_unlocked(&src->host, 0);
        check(src_c && src_c->state() == ummu::chunk_state::resident,
              "rel: source page resident");

        private_file_t* pf = make_pf(src, 0, kPage, kPage, "rel: create pf");
        if (pf) {
            KURD_t k{};
            chunk* alt = load_ro(pf, 0, &k);
            check(alt != nullptr && success_kurd(k), "rel: ro load hit");
            check(alt && alt->state() == ummu::chunk_state::borrowed,
                  "rel: alias state BORROWED");
            check(alt && chunk_borrow_source(*alt) == src_c,
                  "rel: alias real_address decodes to source chunk");
            check(alt && chunk_phys_base(*alt) == src_c->real_address,
                  "rel: chunk_phys_base resolves source paddr");
            check(alt && alt->order() == 0, "rel: alias order 0");
            check(alt && alt->map_count == 0 && alt->pin_count == 1,
                  "rel: alias pin handed to caller, map_count 0");
            check_u64(src_borrow_count(src_c), 1, "rel: source borrow_count 1");
            check_u64(src_c->map_count, 0, "rel: source map_count not inherited");
            check_u64((uint64_t)g_tmpfs_frames, (uint64_t)tmpfs0,
                      "rel: no extra tmpfs frame");
            check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
                      "rel: no private FPA frame allocated");
            drop_pin(pf, alt);

            /* fast hit BORROWED pin pairing */
            chunk* hit = load_ro(pf, 0, &k);
            check(hit == alt && success_kurd(k), "rel: fast hit BORROWED");
            check_u64(alt ? alt->pin_count : 99, 1, "rel: fast hit pinned alias");
            drop_pin(pf, hit);
            check_u64(alt ? alt->pin_count : 99, 0, "rel: fast hit pin consumed");

            /* 源临时变非驻留：命中 BORROWED 报错且不把指针当 paddr。 */
            {
                spinlock_interrupt_about_guard sg(src->host.lock);
                src_c->set_state(ummu::chunk_state::faulting);
            }
            KURD_t bk{};
            chunk* bad = load_ro(pf, 0, &bk);
            check(bad == nullptr && error_kurd(bk),
                  "rel: BORROWED hit with nonresident source rejected");
            check_u64(alt ? alt->pin_count : 99, 0,
                      "rel: bad BORROWED hit produces no pin");

            /* ummu_faultin_page 对坏 BORROWED 也报错（不静默映射 paddr 0）。 */
            pgaccess ro = ro_prot();
            process_vm_table vm{};
            vm.address_space = host_fake_as_ptr();
            ummu_interval_t* iv2 =
                ummu_interval_create(0x70000, 1, ro, k);
            if (iv2) {
                iv2->owner_slot = &vm;
                KURD_t ib{};
                (void)ummu_bind(iv2, &pf->host, 0x70000, kPage, 0, ib);
                host_fake_as_reset();
                ummu_faultin_req req{};
                req.as = host_fake_as_ptr();
                req.host = &pf->host;
                req.vbase = 0x70000;
                req.bytes = kPage;
                req.host_off = 0;
                req.vend = 0x71000;
                req.vaddr = 0x70000;
                req.prot = ro;
                KURD_t fk = ummu_faultin_page(&req, nullptr);
                check(error_kurd(fk), "rel: faultin bad borrowed error");
                check_u64(host_fake_as_pte_count(), 0,
                          "rel: faultin bad borrowed maps no PTE");
                KURD_t ub{};
                (void)ummu_unbind_all(iv2, ub);
                KURD_t dk{};
                (void)ummu_interval_destroy(iv2, dk);
            }
            {
                spinlock_interrupt_about_guard sg(src->host.lock);
                src_c->set_state(ummu::chunk_state::resident);
            }

            /* release：BORROWED 不 FPA free、不释放源 tmpfs 帧、borrow_count 归零。 */
            release_pf(pf, "rel: release pf");
            check_u64(src_borrow_count(src_c), 0,
                      "rel: release returned source borrow_count to 0");
            check_u64((uint64_t)g_tmpfs_frames, (uint64_t)tmpfs0,
                      "rel: source tmpfs frame still alive after pf release");
            check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
                      "rel: release borrowed allocates/frees no FPA frame");
            check_u64(g_host_fpa_free_calls, fpa_free0,
                      "rel: release borrowed never calls FPA free");
        }
        vfs_file_put(fd);
        check(vfs_unlink(view, nullptr, "/rel") == 0, "rel: unlink");
        check_u64(src_borrow_count(src_c), 0, "rel: borrow_count stays 0");
        (void)src_ref;
    }

    /* ── B. sweep_holes 退休孤儿 BORROWED：不 free 源帧、borrow_count-- 对称 ── */
    {
        long fd_s = make_tmpfs_file(view, "/sweep", 1, 0, 0x22);
        check(fd_s > 0, "sweep: create file");
        file_t* fd = reinterpret_cast<file_t*>(fd_s);
        inode_t* src = fd->f_inode;
        const int tmpfs0 = g_tmpfs_frames;
        chunk* src_c = find_chunk_unlocked(&src->host, 0);
        private_file_t* pf = make_pf(src, 0, kPage, kPage, "sweep: create pf");
        if (pf) {
            chunk* alt = load_ro(pf, 0);
            check(alt && alt->state() == ummu::chunk_state::borrowed, "sweep: alias");
            drop_pin(pf, alt);
            check_u64(src_borrow_count(src_c), 1, "sweep: borrow_count 1");
            ummu_proxy_sweep_holes(&pf->host);
            check_u64(tree_count(&pf->host), 0, "sweep: orphan borrowed swept");
            check_u64(src_borrow_count(src_c), 0,
                      "sweep: borrow_count returned to 0");
            check_u64((uint64_t)g_tmpfs_frames, (uint64_t)tmpfs0,
                      "sweep: source frame not freed");
            check_u64(g_host_fpa_free_calls, fpa_free0,
                      "sweep: no FPA free for borrowed retire");
            release_pf(pf, "sweep: release pf");
        }
        vfs_file_put(fd);
        check(vfs_unlink(view, nullptr, "/sweep") == 0, "sweep: unlink");
    }

    /* ── C. 只读映射 hybrid：2 整页 BORROWED + partial 回退 + 非驻留回退 + 写路径不借用 ── */
    {
        long fd_b = make_tmpfs_file(view, "/borrow", 2, 100, 0x33);
        check(fd_b > 0, "load: create /borrow");
        file_t* fd = reinterpret_cast<file_t*>(fd_b);
        inode_t* src = fd->f_inode;
        check_u64(src->i_size, 2 * kPage + 100, "load: source size");
        chunk* src0 = find_chunk_unlocked(&src->host, 0);
        chunk* src1 = find_chunk_unlocked(&src->host, kPage);
        chunk* src2 = find_chunk_unlocked(&src->host, 2 * kPage);
        check(src0 && src1 && src2, "load: source pages resident");
        const int tmpfs0 = g_tmpfs_frames;

        private_file_t* pf = make_pf(src, 0, 2 * kPage + 100, 3 * kPage,
                                     "load: create pf hybrid");
        if (pf) {
            KURD_t k{};
            chunk* a0 = load_ro(pf, 0, &k);
            check(a0 && a0->state() == ummu::chunk_state::borrowed && success_kurd(k),
                  "load: full page0 BORROWED");
            drop_pin(pf, a0);
            chunk* a1 = load_ro(pf, kPage, &k);
            check(a1 && a1->state() == ummu::chunk_state::borrowed && success_kurd(k),
                  "load: full page1 BORROWED");
            drop_pin(pf, a1);
            check_u64(src_borrow_count(src0), 1, "load: src0 borrow 1");
            check_u64(src_borrow_count(src1), 1, "load: src1 borrow 1");
            check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
                      "load: borrowed pages allocate no private frame");
            check_u64((uint64_t)g_tmpfs_frames, (uint64_t)tmpfs0,
                      "load: no extra tmpfs frame");

            /* partial tail 页回退私有复制（FPA +1），内容前 100B 一致、尾零。 */
            chunk* t2 = load_ro(pf, 2 * kPage, &k);
            check(t2 && t2->state() == ummu::chunk_state::resident && success_kurd(k),
                  "load: partial tail falls back to RESIDENT copy");
            check_u64((uint64_t)g_host_fpa_frames_outstanding,
                      (uint64_t)(fpa0 + 1),
                      "load: partial tail allocated 1 private frame");
            if (t2) {
                const uint8_t* va = reinterpret_cast<const uint8_t*>(
                    static_cast<uintptr_t>(PHYACC_VA(t2->real_address)));
                bool head_ok = true;
                for (unsigned i = 0; i < 100; ++i) {
                    if (va[i] != static_cast<uint8_t>((0xA0u + i + 0x33u) & 0xffu))
                        head_ok = false;
                }
                bool tail_zero = true;
                for (unsigned i = 100; i < kPage; ++i) {
                    if (va[i] != 0) tail_zero = false;
                }
                check(head_ok, "load: partial tail head matches source");
                check(tail_zero, "load: partial tail tail zero-filled");
            }
            drop_pin(pf, t2);
            check_u64(src_borrow_count(src2), 0,
                      "load: partial page does not borrow source");

            /* 非驻留源页回退私有复制（洞/稀疏页）。 */
            private_file_t* pf_hole = make_pf(src, 0, kPage, kPage,
                                              "load: pf_hole create");
            if (pf_hole) {
                /* 新建一个稀疏文件：1 页 resident + truncate 扩到 2 页无第 2 页。 */
                long fd_h = make_tmpfs_file(view, "/holesrc", 1, 0, 0x44);
                check(fd_h > 0, "load: create /holesrc");
                file_t* fdh = reinterpret_cast<file_t*>(fd_h);
                inode_t* hs = fdh->f_inode;
                check(vfs_truncate(view, nullptr, "/holesrc", 2 * kPage) == 0,
                      "load: grow /holesrc sparse");
                private_file_t* pfh = make_pf(hs, 0, 2 * kPage, 2 * kPage,
                                              "load: pf sparse create");
                if (pfh) {
                    const int fpa_before = g_host_fpa_frames_outstanding;
                    KURD_t hk{};
                    chunk* hc = load_ro(pfh, kPage, &hk);
                    check(hc && hc->state() == ummu::chunk_state::resident &&
                              success_kurd(hk),
                          "load: nonresident source falls back to copy");
                    check_u64((uint64_t)g_host_fpa_frames_outstanding,
                              (uint64_t)(fpa_before + 1),
                              "load: nonresident fallback allocates 1 frame");
                    if (hc) {
                        const uint8_t* va = reinterpret_cast<const uint8_t*>(
                            static_cast<uintptr_t>(PHYACC_VA(hc->real_address)));
                        bool zero = true;
                        for (unsigned i = 0; i < kPage; ++i)
                            if (va[i] != 0) zero = false;
                        check(zero, "load: sparse fallback page zero");
                    }
                    drop_pin(pfh, hc);
                    release_pf(pfh, "load: release pfh");
                }
                vfs_file_put(fdh);
                check(vfs_unlink(view, nullptr, "/holesrc") == 0,
                      "load: unlink /holesrc");
                release_pf(pf_hole, "load: release pf_hole");
            }

            /* 写路径（旧 chunk_load_or_found）：同文件整页仍走私有复制，不建 BORROWED。 */
            private_file_t* pf_w = make_pf(src, 0, 2 * kPage + 100, 3 * kPage,
                                           "load: pf_writable create");
            if (pf_w) {
                const int fpa_before = g_host_fpa_frames_outstanding;
                KURD_t wk{};
                chunk* wc = load_rw(pf_w, 0, &wk);
                check(wc && wc->state() == ummu::chunk_state::resident && success_kurd(wk),
                      "load: writable path stays private RESIDENT copy");
                check_u64((uint64_t)g_host_fpa_frames_outstanding,
                          (uint64_t)(fpa_before + 1),
                          "load: writable path allocates private frame");
                check_u64(src_borrow_count(src0), 1,
                          "load: writable path does not bump source borrow_count");
                drop_pin(pf_w, wc);
                release_pf(pf_w, "load: release pf_w");
            }

            release_pf(pf, "load: release pf hybrid");
            check_u64(src_borrow_count(src0), 0, "load: src0 borrow back 0");
            check_u64(src_borrow_count(src1), 0, "load: src1 borrow back 0");
        }
        vfs_file_put(fd);
        check(vfs_unlink(view, nullptr, "/borrow") == 0, "load: unlink /borrow");
        check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
                  "load: no private frame leak");
    }
    (void)info;

    /* ── D. vfs_private_premap_resident 提前罩 + filtered invalidate 保留 owned ── */
    {
        long fd_p = make_tmpfs_file(view, "/premap", 2, 100, 0x55);
        check(fd_p > 0, "premap: create file");
        file_t* fd = reinterpret_cast<file_t*>(fd_p);
        inode_t* src = fd->f_inode;
        chunk* src0 = find_chunk_unlocked(&src->host, 0);
        chunk* src1 = find_chunk_unlocked(&src->host, kPage);
        private_file_t* pf = make_pf(src, 0, 2 * kPage + 100, 3 * kPage,
                                     "premap: create pf");
        if (pf) {
            process_vm_table vm{};
            vm.address_space = host_fake_as_ptr();
            KURD_t k{};
            pgaccess rwp = rw_prot();
            ummu_interval_t* iv =
                ummu_interval_create(0x50000, 3, rwp, k);
            check(iv != nullptr, "premap: interval create");
            if (iv) {
                iv->owner_slot = &vm;
                KURD_t bk{};
                check(success_kurd(ummu_bind(iv, &pf->host, 0x50000,
                                             3 * kPage, 0, bk)),
                      "premap: bind pf host");
                host_fake_as_reset();
                const int fpa_before = g_host_fpa_frames_outstanding;
                KURD_t pk = vfs_private_premap_resident(
                    pf, host_fake_as_ptr(), 0x50000, 3 * kPage, iv->vend, rwp);
                check(success_kurd(pk), "premap: call success");
                check_u64(host_fake_as_pte_count(), 2,
                          "premap: only 2 full resident pages mapped");
                check_u64(g_host_fake_as_enable_pages, 2,
                          "premap: 2 enable pages");
                check_u64(tree_count(&pf->host), 2,
                          "premap: 2 alias records (partial not created)");
                chunk* a0 = find_chunk_unlocked(&pf->host, 0);
                chunk* a1 = find_chunk_unlocked(&pf->host, kPage);
                check(a0 && a0->state() == ummu::chunk_state::borrowed,
                      "premap: page0 BORROWED");
                check(a1 && a1->state() == ummu::chunk_state::borrowed,
                      "premap: page1 BORROWED");
                check(!find_chunk_unlocked(&pf->host, 2 * kPage),
                      "premap: partial page skipped");
                check_u64(src_borrow_count(src0), 1, "premap: src0 borrow 1");
                check_u64(src_borrow_count(src1), 1, "premap: src1 borrow 1");
                check_u64(src0->map_count, 0,
                          "premap: source map_count not inherited");
                check_u64(src1->map_count, 0,
                          "premap: source map_count not inherited (1)");
                check_u64(a0 ? a0->map_count : 99, 1, "premap: alias0 map_count 1");
                check_u64(a1 ? a1->map_count : 99, 1, "premap: alias1 map_count 1");
                check_u64(a0 ? a0->pin_count : 99, 0, "premap: alias0 pin consumed");
                check_u64(a1 ? a1->pin_count : 99, 0, "premap: alias1 pin consumed");
                check_u64((uint64_t)g_host_fpa_frames_outstanding,
                          (uint64_t)fpa_before, "premap: no private FPA alloc");
                pgaccess got{};
                check(host_fake_as_get_prot(0x50000 >> 12, &got) &&
                          got.is_readable == 1 && got.is_writeable == 0,
                      "premap: PTE0 forced read-only");
                check(host_fake_as_get_prot(0x51000 >> 12, &got) &&
                          got.is_readable == 1 && got.is_writeable == 0,
                      "premap: PTE1 forced read-only");
                check(!host_fake_as_get_prot(0x52000 >> 12, &got),
                      "premap: partial page has no PTE");

                /* 在 pf 里混入一个 owned 私有页（page2 partial 走 rw loader），再映射其 PTE。 */
                KURD_t rk{};
                chunk* owned = load_rw(pf, 2 * kPage, &rk);
                check(owned && owned->state() == ummu::chunk_state::resident &&
                          success_kurd(rk),
                      "premap: owned page loaded for D4 mix");
                if (owned) {
                    {
                        spinlock_interrupt_about_guard g(pf->host.lock);
                        ++owned->pin_count;
                    }
                    ummu_chunk_map_req oreq{};
                    oreq.as = host_fake_as_ptr();
                    oreq.host = &pf->host;
                    oreq.c = owned;
                    oreq.vbase = 0x52000;
                    oreq.phys_base = owned->real_address;
                    oreq.npages = 1;
                    oreq.prot = rwp;
                    ummu_chunk_map_result omr{};
                    (void)ummu_chunk_map(&oreq, &omr);
                }
                check_u64(host_fake_as_pte_count(), 3,
                          "premap: owned page PTE mapped");

                /* invalidate [4096, MAX)：撤 page1 alias PTE/记录；保留 page0 alias
                 * 与 owned page2（D4）。 */
                KURD_t ik = vfs_private_invalidate_borrowed_range(
                    src, kPage, UINT64_MAX);
                check(success_kurd(ik), "premap: invalidate [4096,MAX) success");
                check_u64(host_fake_as_pte_count(), 2,
                          "premap: alias1 PTE cleared, alias0+owned remain");
                check(!find_chunk_unlocked(&pf->host, kPage),
                      "premap: alias1 record removed");
                chunk* a0b = find_chunk_unlocked(&pf->host, 0);
                check(a0b && a0b->state() == ummu::chunk_state::borrowed &&
                          a0b->map_count == 1,
                      "premap: alias0 preserved with PTE map_count 1");
                chunk* o2b = find_chunk_unlocked(&pf->host, 2 * kPage);
                check(o2b && o2b->state() == ummu::chunk_state::resident &&
                          o2b->map_count == 1,
                      "premap: owned page preserved across borrowed invalidate");
                check_u64(src_borrow_count(src1), 0,
                          "premap: alias1 borrow_count decremented");
                check_u64(src_borrow_count(src0), 1,
                          "premap: alias0 borrow_count untouched");

                /* invalidate [0, 4096)：撤 page0；owned 仍保留。 */
                ik = vfs_private_invalidate_borrowed_range(src, 0, kPage);
                check(success_kurd(ik), "premap: invalidate [0,4096) success");
                check_u64(host_fake_as_pte_count(), 1,
                          "premap: owned PTE remains after all borrowed removed");
                check(!find_chunk_unlocked(&pf->host, 0),
                      "premap: alias0 record removed");
                check(find_chunk_unlocked(&pf->host, 2 * kPage) != nullptr,
                      "premap: owned chunk still present");
                check_u64(src_borrow_count(src0), 0,
                          "premap: alias0 borrow_count back 0");

                ummu_unmap_result ur{};
                (void)ummu_interval_unmap_range(host_fake_as_ptr(), iv,
                                                iv->vbase, iv->vend, &ur);
                KURD_t ub{};
                (void)ummu_unbind_all(iv, ub);
                KURD_t dk{};
                (void)ummu_interval_destroy(iv, dk);
            }
            release_pf(pf, "premap: release pf");
        }
        vfs_file_put(fd);
        check(vfs_unlink(view, nullptr, "/premap") == 0, "premap: unlink");
        check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
                  "premap: no private frame leak");
    }

    /* ── E. 源 truncate 接线：撤 BORROWED、保留 owned、未 CoW 页按新 EOF 失败 ── */
    {
        long fd_t = make_tmpfs_file(view, "/truncsrc", 3, 0, 0x66);
        check(fd_t > 0, "trunc: create file");
        file_t* fd = reinterpret_cast<file_t*>(fd_t);
        inode_t* src = fd->f_inode;
        chunk* src0 = find_chunk_unlocked(&src->host, 0);
        chunk* src1 = find_chunk_unlocked(&src->host, kPage);
        chunk* src2 = find_chunk_unlocked(&src->host, 2 * kPage);
        check(src0 && src1 && src2, "trunc: 3 source pages resident");
        const int tmpfs0 = g_tmpfs_frames;

        private_file_t* pf_own = make_pf(src, 0, 3 * kPage, 3 * kPage,
                                         "trunc: create owned pf");
        private_file_t* pf_bor = make_pf(src, 0, 3 * kPage, 3 * kPage,
                                         "trunc: create borrow pf");
        check(pf_own && pf_bor, "trunc: pfs created");
        if (pf_own && pf_bor) {
            /* owned 页1（旧 rw 复制路径），写 marker。 */
            chunk* own1 = load_rw(pf_own, kPage);
            check(own1 && own1->state() == ummu::chunk_state::resident, "trunc: owned page1");
            if (own1) {
                uint8_t* va = reinterpret_cast<uint8_t*>(
                    static_cast<uintptr_t>(PHYACC_VA(own1->real_address)));
                va[0] = 0x5A;
            }
            drop_pin(pf_own, own1);

            process_vm_table vm{};
            vm.address_space = host_fake_as_ptr();
            KURD_t k{};
            pgaccess rop = ro_prot();
            ummu_interval_t* iv =
                ummu_interval_create(0x60000, 3, rop, k);
            check(iv != nullptr, "trunc: interval create");
            if (iv) {
                iv->owner_slot = &vm;
                KURD_t bk{};
                (void)ummu_bind(iv, &pf_bor->host, 0x60000, 3 * kPage, 0, bk);
                host_fake_as_reset();
                for (unsigned p = 0; p < 3; ++p) {
                    chunk* a = load_ro(pf_bor, p * kPage);
                    check(a && a->state() == ummu::chunk_state::borrowed,
                          "trunc: borrowed alias loaded");
                    if (a) {
                        ummu_chunk_map_req req{};
                        req.as = host_fake_as_ptr();
                        req.host = &pf_bor->host;
                        req.c = a;
                        req.vbase = 0x60000 + p * kPage;
                        req.phys_base = chunk_phys_base(*a);
                        req.npages = 1;
                        req.prot = rop;
                        ummu_chunk_map_result mr{};
                        (void)ummu_chunk_map(&req, &mr);
                    }
                }
                check_u64(host_fake_as_pte_count(), 3, "trunc: 3 borrowed PTEs");
                check_u64(src_borrow_count(src1), 1, "trunc: src1 borrowed before");
                check_u64(src_borrow_count(src2), 1, "trunc: src2 borrowed before");
                /* cleanup iv variables captured for after truncate */
            }

            check(vfs_truncate(view, nullptr, "/truncsrc", kPage) == 0,
                  "trunc: truncate 3 pages -> 1 page");
            check_u64(src->i_size, kPage, "trunc: i_size 4096");
            check_u64(src_borrow_count(src0), 1,
                      "trunc: page0 borrow preserved");
            check_u64(src_borrow_count(src1), 0,
                      "trunc: page1 borrow released by truncate");
            check_u64(src_borrow_count(src2), 0,
                      "trunc: page2 borrow released by truncate");
            check(!find_chunk_unlocked(&pf_bor->host, kPage),
                  "trunc: page1 alias removed");
            check(!find_chunk_unlocked(&pf_bor->host, 2 * kPage),
                  "trunc: page2 alias removed");
            check(find_chunk_unlocked(&pf_bor->host, 0) != nullptr,
                  "trunc: page0 alias preserved (partial tail page)");
            check_u64(host_fake_as_pte_count(), 1,
                      "trunc: only page0 borrowed PTE remains");
            check_u64((uint64_t)g_tmpfs_frames, (uint64_t)(tmpfs0 - 2),
                      "trunc: source page1/page2 frames freed");
            chunk* own1b = find_chunk_unlocked(&pf_own->host, kPage);
            check(own1b && own1b->state() == ummu::chunk_state::resident,
                  "trunc: owned page1 preserved (D4)");
            if (own1b) {
                const uint8_t* va = reinterpret_cast<const uint8_t*>(
                    static_cast<uintptr_t>(PHYACC_VA(own1b->real_address)));
                check(va[0] == 0x5A, "trunc: owned page1 marker preserved");
            }
            /* 已撤借用页再次只读访问：按新 EOF 缺页失败，不读旧源帧。 */
            KURD_t ek{};
            chunk* gone = load_ro(pf_bor, kPage, &ek);
            check(gone == nullptr && error_kurd(ek),
                  "trunc: re-access truncated alias fails at new EOF");

            if (iv) {
                ummu_unmap_result ur{};
                (void)ummu_interval_unmap_range(host_fake_as_ptr(), iv,
                                                iv->vbase, iv->vend, &ur);
                KURD_t ub{};
                (void)ummu_unbind_all(iv, ub);
                KURD_t dk{};
                (void)ummu_interval_destroy(iv, dk);
            }
            release_pf(pf_bor, "trunc: release pf_bor");
            release_pf(pf_own, "trunc: release pf_own");
        }
        vfs_file_put(fd);
        check(vfs_unlink(view, nullptr, "/truncsrc") == 0, "trunc: unlink");
        check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
                  "trunc: no private frame leak");
    }

    /* ── F. punch_hole 接线：撤借用、保留 owned；洞页重新播种为零；守卫防提前 free ── */
    {
        long fd_p = make_tmpfs_file(view, "/punchsrc", 3, 0, 0x77);
        check(fd_p > 0, "punch: create file");
        file_t* fd = reinterpret_cast<file_t*>(fd_p);
        inode_t* src = fd->f_inode;
        chunk* p0 = find_chunk_unlocked(&src->host, 0);
        chunk* p1 = find_chunk_unlocked(&src->host, kPage);
        chunk* p2 = find_chunk_unlocked(&src->host, 2 * kPage);
        check(p0 && p1 && p2, "punch: 3 source pages resident");
        const int tmpfs0 = g_tmpfs_frames;
        const uint64_t nr0 = info->nr_pages;

        private_file_t* pf = make_pf(src, 0, 3 * kPage, 3 * kPage,
                                     "punch: create pf");
        private_file_t* pf_o = make_pf(src, 0, 3 * kPage, 3 * kPage,
                                       "punch: create owned pf");
        check(pf && pf_o, "punch: pfs created");
        if (pf && pf_o) {
            chunk* own1 = load_rw(pf_o, kPage);
            check(own1 && own1->state() == ummu::chunk_state::resident,
                  "punch: owned page1");
            if (own1) {
                uint8_t* va = reinterpret_cast<uint8_t*>(
                    static_cast<uintptr_t>(PHYACC_VA(own1->real_address)));
                va[0] = 0xC3;
            }
            drop_pin(pf_o, own1);

            process_vm_table vm{};
            vm.address_space = host_fake_as_ptr();
            KURD_t k{};
            pgaccess rop = ro_prot();
            ummu_interval_t* iv =
                ummu_interval_create(0x68000, 3, rop, k);
            check(iv != nullptr, "punch: interval create");
            if (iv) {
                iv->owner_slot = &vm;
                KURD_t bk{};
                (void)ummu_bind(iv, &pf->host, 0x68000, 3 * kPage, 0, bk);
                host_fake_as_reset();
                for (unsigned p = 0; p < 3; ++p) {
                    chunk* a = load_ro(pf, p * kPage);
                    if (a) {
                        ummu_chunk_map_req req{};
                        req.as = host_fake_as_ptr();
                        req.host = &pf->host;
                        req.c = a;
                        req.vbase = 0x68000 + p * kPage;
                        req.phys_base = chunk_phys_base(*a);
                        req.npages = 1;
                        req.prot = rop;
                        ummu_chunk_map_result mr{};
                        (void)ummu_chunk_map(&req, &mr);
                    }
                }
                check_u64(host_fake_as_pte_count(), 3, "punch: 3 borrowed PTEs");
            }

            check(vfs_fallocate(view, nullptr, "/punchsrc",
                                FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                                kPage, kPage) == 0,
                  "punch: punch page1");
            check_u64(src->i_size, 3 * kPage, "punch: i_size unchanged");
            check_u64(src_borrow_count(p0), 1, "punch: page0 borrow preserved");
            check_u64(src_borrow_count(p1), 0, "punch: page1 borrow released");
            check_u64(src_borrow_count(p2), 1, "punch: page2 borrow preserved");
            check(!find_chunk_unlocked(&pf->host, kPage),
                  "punch: page1 alias removed");
            check(find_chunk_unlocked(&pf->host, 0) && 
                      find_chunk_unlocked(&pf->host, 2 * kPage),
                  "punch: page0/page2 aliases preserved");
            check_u64(host_fake_as_pte_count(), 2,
                      "punch: only page0/page2 borrowed PTEs remain");
            check_u64((uint64_t)g_tmpfs_frames, (uint64_t)(tmpfs0 - 1),
                      "punch: source page1 frame freed");
            check_u64(info->nr_pages, nr0 - 1, "punch: nr_pages -1");
            chunk* own1b = find_chunk_unlocked(&pf_o->host, kPage);
            check(own1b && own1b->state() == ummu::chunk_state::resident,
                  "punch: owned page1 preserved");
            if (own1b) {
                const uint8_t* va = reinterpret_cast<const uint8_t*>(
                    static_cast<uintptr_t>(PHYACC_VA(own1b->real_address)));
                check(va[0] == 0xC3, "punch: owned page1 marker preserved");
            }

            /* 洞页只读缺页：源无 resident 页 → 回退私有播种，读零，不读旧源帧。 */
            const int fpa_before = g_host_fpa_frames_outstanding;
            KURD_t hk{};
            chunk* new1 = load_ro(pf, kPage, &hk);
            check(new1 && new1->state() == ummu::chunk_state::resident &&
                      success_kurd(hk),
                  "punch: hole page reseeded as private RESIDENT copy");
            check_u64((uint64_t)g_host_fpa_frames_outstanding,
                      (uint64_t)(fpa_before + 1),
                      "punch: hole reseed allocated 1 private frame");
            if (new1) {
                const uint8_t* va = reinterpret_cast<const uint8_t*>(
                    static_cast<uintptr_t>(PHYACC_VA(new1->real_address)));
                bool zero = true;
                for (unsigned i = 0; i < kPage; ++i)
                    if (va[i] != 0) zero = false;
                check(zero, "punch: hole reseed content is zero");
            }
            drop_pin(pf, new1);

            if (iv) {
                ummu_unmap_result ur{};
                (void)ummu_interval_unmap_range(host_fake_as_ptr(), iv,
                                                iv->vbase, iv->vend, &ur);
                KURD_t ub{};
                (void)ummu_unbind_all(iv, ub);
                KURD_t dk{};
                (void)ummu_interval_destroy(iv, dk);
            }
            release_pf(pf, "punch: release pf");
            release_pf(pf_o, "punch: release pf_o");
        }
        vfs_file_put(fd);
        check(vfs_unlink(view, nullptr, "/punchsrc") == 0, "punch: unlink");
        check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
                  "punch: no private frame leak");
    }

    /* ── G. pin / borrow_count 守卫：源帧不得提前 free ── */
    {
        long fd_g = make_tmpfs_file(view, "/guardsrc", 2, 0, 0x88);
        check(fd_g > 0, "guard: create /guardsrc");
        file_t* fd = reinterpret_cast<file_t*>(fd_g);
        inode_t* src = fd->f_inode;
        chunk* g1 = find_chunk_unlocked(&src->host, kPage);
        check(g1 && g1->state() == ummu::chunk_state::resident, "guard: source page1");
        const int tmpfs0 = g_tmpfs_frames;
        const uint64_t nr0 = info->nr_pages;

        /* pin_count > 0 → punch 释放跳过。 */
        {
            spinlock_interrupt_about_guard sg(src->host.lock);
            ++g1->pin_count;
        }
        check(vfs_fallocate(view, nullptr, "/guardsrc",
                            FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                            kPage, kPage) == 0,
              "guard: punch with pinned source succeeds safely");
        check(find_chunk_unlocked(&src->host, kPage) == g1,
              "guard: pinned source chunk not erased");
        check_u64((uint64_t)g_tmpfs_frames, (uint64_t)tmpfs0,
                  "guard: pinned source frame not freed");
        check_u64(info->nr_pages, nr0, "guard: nr_pages unchanged while pinned");
        {
            spinlock_interrupt_about_guard sg(src->host.lock);
            if (g1->pin_count > 0) --g1->pin_count;
        }
        /* borrow_count > 0（模拟借用残留）→ punch 仍不 free。 */
        {
            spinlock_interrupt_about_guard sg(src->host.lock);
            ++g1->borrow_count;
        }
        check(vfs_fallocate(view, nullptr, "/guardsrc",
                            FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                            kPage, kPage) == 0,
              "guard: punch with borrowed source succeeds safely");
        check(find_chunk_unlocked(&src->host, kPage) == g1,
              "guard: borrowed source chunk not erased");
        check_u64((uint64_t)g_tmpfs_frames, (uint64_t)tmpfs0,
                  "guard: borrowed source frame not freed");
        {
            spinlock_interrupt_about_guard sg(src->host.lock);
            if (g1->borrow_count > 0) --g1->borrow_count;
        }
        /* 引用归零后再次 punch → 正常释放。 */
        check(vfs_fallocate(view, nullptr, "/guardsrc",
                            FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                            kPage, kPage) == 0,
              "guard: final punch frees source page");
        check(find_chunk_unlocked(&src->host, kPage) == nullptr,
              "guard: source chunk erased after guards clear");
        check_u64((uint64_t)g_tmpfs_frames, (uint64_t)(tmpfs0 - 1),
                  "guard: source frame freed once guards clear");
        check_u64(info->nr_pages, nr0 - 1, "guard: nr_pages -1 after free");

        vfs_file_put(fd);
        check(vfs_unlink(view, nullptr, "/guardsrc") == 0, "guard: unlink");
    }

    /* ── H. truncate release_all_ge 守卫（pin）── */
    {
        long fd_tg = make_tmpfs_file(view, "/tguard", 2, 0, 0x99);
        check(fd_tg > 0, "tguard: create file");
        file_t* fd = reinterpret_cast<file_t*>(fd_tg);
        inode_t* src = fd->f_inode;
        chunk* t1 = find_chunk_unlocked(&src->host, kPage);
        check(t1 && t1->state() == ummu::chunk_state::resident, "tguard: source page1");
        const int tmpfs0 = g_tmpfs_frames;
        {
            spinlock_interrupt_about_guard sg(src->host.lock);
            ++t1->pin_count;
        }
        check(vfs_truncate(view, nullptr, "/tguard", kPage) == 0,
              "tguard: truncate with pinned source");
        check(find_chunk_unlocked(&src->host, kPage) == t1,
              "tguard: release_all_ge skips pinned chunk");
        check_u64((uint64_t)g_tmpfs_frames, (uint64_t)tmpfs0,
                  "tguard: pinned frame not freed");
        {
            spinlock_interrupt_about_guard sg(src->host.lock);
            if (t1->pin_count > 0) --t1->pin_count;
        }
        check(vfs_truncate(view, nullptr, "/tguard", 2 * kPage) == 0,
              "tguard: grow back to 2 pages");
        check(vfs_truncate(view, nullptr, "/tguard", kPage) == 0,
              "tguard: truncate again after unpin");
        check(find_chunk_unlocked(&src->host, kPage) == nullptr,
              "tguard: pinned-era chunk freed on retry");
        check_u64((uint64_t)g_tmpfs_frames, (uint64_t)(tmpfs0 - 1),
                  "tguard: frame freed on retry");
        vfs_file_put(fd);
        check(vfs_unlink(view, nullptr, "/tguard") == 0, "tguard: unlink");
    }

    /* 收尾：无泄漏。 */
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
              "s3a: no FPA frame leak at end");
    check_u64((uint64_t)g_tmpfs_frames, 0, "s3a: no tmpfs frame leak at end");
    (void)fpa_free0;

    sb->s_root->d_inode->i_nlink = 0;
    check(vfs_umount(view, root) == 0, "s3a: umount /");
    vfs_view_put(view);
}

int main()
{
    {
        KURD_t ik{};
        (void)ummu_init(ik);
        (void)ummu_tree_registry_init(64, ik);
    }
    test_filtered_unmap();
    test_borrow_lifecycle();

    std::printf("pass=%d fail=%d\n", g_pass, g_fail);
    if (g_fail == 0) {
        std::printf("##S3A_HOST_PASS##\n");
        return 0;
    }
    return 1;
}
