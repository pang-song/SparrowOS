// s4_closeout_host_test.cpp — S4 mprotect / 延迟退休 / 失效守卫 / 边界 / 并发宿主验收
//
// 覆盖（Docs/SparrowOS_user_call/mmap_premap_cow_draft.md §2.4/§2.5/§4.4/§4.5/§5/§8.1）：
//   1) mprotect 私有可写收口：snapshot private bindings → filtered unmap
//      BORROWED（清借用 PTE，保留 owned PTE）→ protect_low_half_range 只刷新
//      owned；借用 alias 记录保留（后续写 fault CoW），源不变；只读 mprotect
//      保留借用 PTE；
//   2) 延迟退休：BORROWED alias pin_count>0 时 chunk_cow_break 替换不立即
//      delete/归还 borrow_count；pin 归零经 ummu_chunk_put 回调退休；release
//      遇到 pinned orphan 延迟最终销毁（source inode/host 保活到回调）；
//   3) 多绑定 alias：一次 present 写 fault 先清全部 alias PTE（multi-PTE），
//      再 map 新 owned 可写 PTE；map_count 不双计不漏计；TLB 失效；
//   4) 多线程并发写同一借用页：只生成一个 owned/私有帧，pin/map_count/borrow
//      对称；
//   5) punch/truncate 闸门 i_borrow_hold：禁止新 alias，旧 alias pinned 时
//      保留 borrow_count、源页零化不泄漏旧数据，pin 归零后再次 punch 释放；
//      owned 页 D4 保留；
//   6) partial/ELF_TAIL 边界：仅整页 page_off+4096<=file_bytes 借用；100B
//      尾页与 BSS/ELF 尾零回退私有复制，不暴露源 file_bytes 之后字节；
//   7) refcount 0→get 拒绝与无泄漏收尾。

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
#include "ummu/fault.h"
#include "abi/usercall_abi.h"
#include "Scheduler/process.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>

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

extern AddressSpace* host_fake_as_ptr();
extern void host_fake_as_reset();
extern uint64_t host_fake_as_pte_count();
extern bool host_fake_as_get_prot(uint64_t vpn, pgaccess* out);
extern bool host_fake_as_get_ppn(uint64_t vpn, uint64_t* out);
extern uint64_t g_host_fake_as_disable_calls;
extern uint64_t g_host_fake_as_invalidate_calls;
extern uint64_t g_host_fake_as_invalidate_pages;
extern uint64_t g_host_fake_as_protect_calls;
extern uint64_t g_host_fake_as_protect_pages;
extern uint64_t g_host_fake_as_fail_vpn;
extern int g_host_fpa_frames_outstanding;
extern uint64_t g_host_fpa_free_calls;
extern void (*g_host_fake_as_disable_hook_as)(AddressSpace* as,
                                               uint64_t vpn, uint64_t npages);

static int g_pass = 0;
static int g_fail = 0;

static void check(bool ok, const char* what)
{
    if (ok) ++g_pass;
    else { ++g_fail; std::printf("##S4_HOST_FAIL## %s\n", what); }
}

static void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) ++g_pass;
    else {
        ++g_fail;
        std::printf("##S4_HOST_FAIL## %s: got=%llu want=%llu\n", what,
                    static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    }
}

constexpr uint64_t kPage = 4096;
constexpr uint64_t kMask = kPage - 1;

static ummu_interval_t* create_interval(uint64_t vbase, uint64_t npages,
                                        pgaccess prot)
{
    ummu_interval_t* iv = nullptr;
    if (ummu_interval_create(vbase, npages, prot, &iv) != 0) return nullptr;
    return iv;
}

static chunk* cow_break(content_host_t* h, uint64_t off, int* out_rc)
{
    chunk* c = nullptr;
    const int rc = h->ops->chunk_cow_break(h, off, &c);
    if (out_rc) *out_rc = rc;
    return c;
}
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
static pgaccess ro_prot() { pgaccess p = rw_prot(); p.is_writeable = 0; return p; }

static chunk* find_chunk(content_host_t* h, uint64_t off)
{
    spinlock_interrupt_about_guard g(h->lock);
    return content_host_tree(h)->pages.find(off);
}
static uint64_t tree_count(content_host_t* h)
{
    spinlock_interrupt_about_guard g(h->lock);
    return content_host_tree(h)->pages.nr_entries();
}
static const uint8_t* frame_va(uint64_t pa)
{
    return reinterpret_cast<const uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(pa)));
}
static uint8_t* frame_va_mut(uint64_t pa)
{
    return reinterpret_cast<uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(pa)));
}

static long make_file(vfs_view_t* view, const char* path, unsigned pages,
                      unsigned seed)
{
    file_t* fd = nullptr;
    if (vfs_open(view, {nullptr, path}, {O_CREAT | O_RDWR | O_TRUNC, 0644}, &fd) != 0 || fd == nullptr) return -1;
    static uint8_t buf[4096];
    for (unsigned p = 0; p < pages; ++p) {
        for (unsigned i = 0; i < kPage; ++i)
            buf[i] = static_cast<uint8_t>(((p * 37u) + (i * 11u) + seed) & 0xffu);
        if (vfs_write(fd, buf, kPage) != (int64_t)kPage) {
            vfs_file_put(fd);
            return -1;
        }
    }
    return reinterpret_cast<long>(fd);
}

static bool pattern_ok(const uint8_t* p, unsigned page, unsigned seed,
                       unsigned n = kPage)
{
    for (unsigned i = 0; i < n; ++i) {
        if (p[i] != static_cast<uint8_t>(((page * 37u) + (i * 11u) + seed) & 0xffu))
            return false;
    }
    return true;
}

static private_file_t* make_pf(inode_t* src, uint64_t so, uint64_t fb,
                               uint64_t wb, const char* label,
                               private_file_mode_t mode = PRIVATE_FILE_USER_MAP)
{
    content_host_t* h = nullptr;
    const int rc = vfs_private_file_create(src, {so, fb, wb}, mode, &h);
    check(h != nullptr && rc == 0, label);
    return h ? reinterpret_cast<private_file_t*>(h) : nullptr;
}

static void release_pf(private_file_t* pf, const char* label)
{
    if (!pf) return;
    int k{};
    int r = ummu_host_put(&pf->host);
    check(((r) == 0), label);
}

static chunk* load_ro(private_file_t* pf, uint64_t off, int* out_rc = nullptr)
{
    chunk* c = nullptr;
    const int rc = pf->host.ops->chunk_load_or_found_ro(&pf->host, off, &c);
    if (out_rc) *out_rc = rc;
    return c;
}

struct fault_env {
    ummu_interval_t* iv = nullptr;
    content_host_t* host = nullptr;
    uint64_t vbase = 0;
    uint64_t bytes = 0;
    uint64_t host_off = 0;
    uint64_t vend = 0;
};

static int fault_page(const fault_env& e, uint64_t vaddr, pgaccess prot,
                      bool write)
{
    ummu_faultin_req req{};
    req.as = host_fake_as_ptr();
    req.host = e.host;
    req.vbase = e.vbase;
    req.bytes = e.bytes;
    req.host_off = e.host_off;
    req.vend = e.vend;
    req.vaddr = vaddr;
    req.prot = prot;
    req.write_fault = write;
    return ummu_faultin_page(&req, nullptr);
}

static ummu_interval_t* make_iv(process_vm_table* vm, uint64_t va,
                                uint64_t pages, pgaccess prot)
{
    int k{};
    ummu_interval_t* iv = create_interval(va, pages, prot);
    if (iv) iv->owner_slot = vm;
    return iv;
}

static void destroy_binding_iv(ummu_interval_t* iv)
{
    if (!iv) return;
    int k{};
    (void)ummu_unbind_all(iv);
    (void)ummu_interval_destroy(iv);
}

/* ── 1) mprotect 私有可写：先撤 BORROWED，保留 owned，再 protect ── */
static void test_mprotect_private_write(vfs_view_t* view)
{
    const int fpa0 = g_host_fpa_frames_outstanding;
    long fd_l = make_file(view, "/s4_prot", 2, 0x11);
    check(fd_l > 0, "prot: create file");
    if (fd_l <= 0) return;
    file_t* fd = reinterpret_cast<file_t*>(fd_l);
    inode_t* src = fd->f_inode;
    chunk* src0 = find_chunk(&src->host, 0);
    chunk* src1 = find_chunk(&src->host, kPage);
    check(src0 && src1, "prot: source pages resident");
    check_u64((uint64_t)g_tmpfs_frames, 2, "prot: source frames 2");

    private_file_t* pf = make_pf(src, 0, 2 * kPage, 2 * kPage,
                                 "prot: create pf");
    if (pf) {
        process_vm_table vm{};
        vm.address_space = host_fake_as_ptr();
        const uint64_t va = 0x70000;
        ummu_interval_t* iv = make_iv(&vm, va, 2, rw_prot());
        check(iv != nullptr, "prot: iv create");
        if (iv) {
            int bk{};
            check(((ummu_bind(iv, &pf->host, va, 2 * kPage, 0)) == 0),
                  "prot: bind");
            host_fake_as_reset();
            fault_env e{iv, &pf->host, va, 2 * kPage, 0, va + 2 * kPage};

            /* 两页读故障 → BORROWED RO PTE */
            check(((fault_page(e, va, ro_prot(), false)) == 0),
                  "prot: read borrow p0");
            check(((fault_page(e, va + kPage, ro_prot(), false)) == 0),
                  "prot: read borrow p1");
            check_u64(host_fake_as_pte_count(), 2, "prot: 2 borrowed PTEs");
            check_u64(src0->borrow_count, 1, "prot: src0 borrow 1");
            check_u64(src1->borrow_count, 1, "prot: src1 borrow 1");

            /* p1 写成 owned（模拟已 CoW 页），再把 VMA/PTE 降回只读 */
            check(((fault_page(e, va + kPage, rw_prot(), true)) == 0),
                  "prot: cow p1");
            check(((
                      host_fake_as_ptr()->protect_low_half_range(va >> 12, 2,
                                                                 ro_prot())) == 0),
                  "prot: initial RO protect");
            chunk* owned1 = find_chunk(&pf->host, kPage);
            chunk* alias0 = find_chunk(&pf->host, 0);
            check(owned1 && owned1->state() == ummu::chunk_state::resident &&
                      owned1->map_count == 1,
                  "prot: p1 owned map_count 1");
            check(alias0 && alias0->state() == ummu::chunk_state::borrowed &&
                      alias0->map_count == 1,
                  "prot: p0 alias map_count 1");
            check_u64(src1->borrow_count, 0, "prot: p1 borrow released by CoW");
            check_u64(src0->borrow_count, 1, "prot: p0 borrow still 1");

            /* 模拟 do_mprotect 转可写：snapshot → filtered BORROWED → protect */
            ummu_private_bind_desc desc[4]{};
            const int nd = ummu_interval_snapshot_private_bindings(
                iv, va, va + 2 * kPage, desc, 4);
            check(nd == 1, "prot: snapshot 1 desc");
            check(nd == 1 && desc[0].host == &pf->host &&
                      desc[0].host_off_lo == 0 &&
                      desc[0].host_off_hi == 2 * kPage,
                  "prot: snapshot geometry");
            ummu_unmap_result ur{};
            int uk = ummu_host_unmap_range_filtered(
                desc[0].host, desc[0].host_off_lo, desc[0].host_off_hi,
                UMMU_UNMAP_BORROWED, &ur);
            check(((uk) == 0), "prot: filtered unmap borrowed");
            int pk{};
            (void)ummu_host_put(desc[0].host);
            check_u64(ur.pte_cleared, 1, "prot: cleared 1 borrowed PTE");
            check_u64(host_fake_as_pte_count(), 1,
                      "prot: owned PTE preserved, borrowed removed");
            check(alias0 && alias0->state() == ummu::chunk_state::borrowed &&
                      alias0->map_count == 0,
                  "prot: alias record kept map_count 0");
            check(owned1 && owned1->map_count == 1,
                  "prot: owned map_count still 1");
            check_u64(src0->borrow_count, 1,
                      "prot: alias record still holds borrow 1");

            const uint64_t prot0 = g_host_fake_as_protect_calls;
            iv->prot = rw_prot();
            check(((
                      host_fake_as_ptr()->protect_low_half_range(
                          va >> 12, 2, rw_prot())) == 0),
                  "prot: protect owned RW");
            check_u64(g_host_fake_as_protect_calls, prot0 + 1,
                      "prot: protect called once");
            pgaccess got{};
            check(!host_fake_as_get_prot(va >> 12, &got),
                  "prot: borrowed p0 PTE stays absent (not made writable)");
            check(host_fake_as_get_prot((va + kPage) >> 12, &got) &&
                      got.is_writeable == 1,
                  "prot: owned p1 PTE now writable");
            check(owned1 && owned1->map_count == 1,
                  "prot: owned map_count unchanged by protect");
            check(pattern_ok(frame_va(src0->real_address), 0, 0x11),
                  "prot: source p0 frame content untouched");
            check(pattern_ok(frame_va(src1->real_address), 1, 0x11),
                  "prot: source p1 frame content untouched");

            /* 之后写 p0：alias 记录仍在但 PTE 已撤 → 写 fault 走 CoW，
             * 源保持不变；owned 页已有可写 PTE 不重复计数。 */
            const uint64_t inv0 = g_host_fake_as_invalidate_calls;
            check(((fault_page(e, va, rw_prot(), true)) == 0),
                  "prot: post-mprotect write fault CoW p0");
            chunk* owned0 = find_chunk(&pf->host, 0);
            check(owned0 && owned0->state() == ummu::chunk_state::resident &&
                      owned0->pin_count == 0,
                  "prot: p0 became owned after write fault");
            check_u64(src0->borrow_count, 0,
                      "prot: p0 borrow released after CoW");
            check_u64(host_fake_as_pte_count(), 2,
                      "prot: p0+p1 PTEs present after CoW");
            check(host_fake_as_get_prot(va >> 12, &got) &&
                      got.is_writeable == 1,
                  "prot: p0 CoW PTE writable");
            check(g_host_fake_as_invalidate_calls > inv0,
                  "prot: post-mprotect CoW invalidated TLB");
            check_u64(owned1->map_count, 1, "prot: p1 map_count not double");
            check(pattern_ok(frame_va(src0->real_address), 0, 0x11),
                  "prot: source p0 still untouched");

            /* 并发 CoW 已变 owned 但 PTE/TLB 仍只读：present 写 fault 走
             * owned 快路径重映射可写 PTE + TLB 失效，map_count 不双计。 */
            check(((
                      host_fake_as_ptr()->protect_low_half_range(
                          (va + kPage) >> 12, 1, ro_prot())) == 0),
                  "prot: make owned p1 PTE RO");
            const uint64_t inv_ro = g_host_fake_as_invalidate_calls;
            const uint64_t dis_ro = g_host_fake_as_disable_calls;
            const int fpa_ro = g_host_fpa_frames_outstanding;
            check(((fault_page(e, va + kPage, rw_prot(), true)) == 0),
                  "prot: present write fault on RO owned winner");
            check(g_host_fake_as_invalidate_calls > inv_ro,
                  "prot: RO owned remap invalidates TLB");
            check_u64(g_host_fake_as_disable_calls, dis_ro,
                      "prot: RO owned remap does not disable old alias");
            check(host_fake_as_get_prot((va + kPage) >> 12, &got) &&
                      got.is_writeable == 1,
                  "prot: owned p1 remapped writable");
            check(owned1 && owned1->map_count == 1,
                  "prot: owned RO->RW map_count not double");
            check_u64((uint64_t)g_host_fpa_frames_outstanding,
                      (uint64_t)fpa_ro,
                      "prot: owned RO->RW allocates no frame");

            ummu_unmap_result ur2{};
            (void)ummu_interval_unmap_range(host_fake_as_ptr(), iv, va,
                                            va + 2 * kPage, &ur2);
            destroy_binding_iv(iv);
        }
        release_pf(pf, "prot: release pf");
    }
    vfs_file_put(fd);
    check(vfs_unlink(view, nullptr, "/s4_prot") == 0, "prot: unlink");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
              "prot: no FPA leak");
    check_u64((uint64_t)g_tmpfs_frames, 0, "prot: source frames freed");
}

/* ── 2) 延迟退休：pinned alias 被 CoW 替换、release 等待 pin 归零 ── */
static void test_delayed_retire(vfs_view_t* view)
{
    const int fpa0 = g_host_fpa_frames_outstanding;
    long fd_l = make_file(view, "/s4_ret", 1, 0x22);
    check(fd_l > 0, "ret: create file");
    if (fd_l <= 0) return;
    file_t* fd = reinterpret_cast<file_t*>(fd_l);
    inode_t* src = fd->f_inode;
    chunk* src0 = find_chunk(&src->host, 0);
    check(src0 != nullptr, "ret: source resident");
    const int tmpfs0 = g_tmpfs_frames;

    private_file_t* pf = make_pf(src, 0, kPage, kPage, "ret: create pf");
    if (pf && src0) {
        /* 模拟在途 reader：alias pin_count=1 未释放 */
        chunk* alias = load_ro(pf, 0);
        check(alias && alias->state() == ummu::chunk_state::borrowed &&
                  alias->pin_count == 1,
              "ret: alias pinned by in-flight reader");
        check_u64(src0->borrow_count, 1, "ret: borrow 1");

        int ck{};
        chunk* owned = cow_break(&pf->host, 0, &ck);
        check(owned && ((ck) == 0) &&
                  owned->state() == ummu::chunk_state::resident &&
                  owned->pin_count == 1,
              "ret: CoW replaced alias with owned");
        check(alias->state() == ummu::chunk_state::borrowed &&
                  alias->pin_count == 1,
              "ret: in-flight alias record kept alive");
        check_u64(src0->borrow_count, 1,
                  "ret: source borrow retained while alias pinned");
        check_u64(pf->orphan_borrowed, 1, "ret: orphan count 1");
        check_u64(tree_count(&pf->host), 1, "ret: tree holds owned only");
        check_u64((uint64_t)g_tmpfs_frames, (uint64_t)tmpfs0,
                  "ret: source frame not freed");
        if (owned) {
            ummu_chunk_put(&pf->host, owned, 0);
        }
        /* 最后一个 pin 归零：ummu_chunk_put 触发 orphan retire */
        ummu_chunk_put(&pf->host, alias, 0);
        check_u64(src0->borrow_count, 0,
                  "ret: source borrow released when pin drops");
        check_u64(pf->orphan_borrowed, 0, "ret: orphan drained");
        check_u64((uint64_t)g_tmpfs_frames, (uint64_t)tmpfs0,
                  "ret: source frame still alive until source release");
        release_pf(pf, "ret: release pf");
        check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
                  "ret: private frame freed on release");
    }

    /* release 遇到 pinned orphan：延迟销毁，pin 归零回调完成 finalize */
    {
        long fd2_l = make_file(view, "/s4_ret2", 1, 0x23);
        check(fd2_l > 0, "ret2: create file");
        if (fd2_l > 0) {
            file_t* fd2 = reinterpret_cast<file_t*>(fd2_l);
            inode_t* src2 = fd2->f_inode;
            chunk* s0 = find_chunk(&src2->host, 0);
            const int fpa_before = g_host_fpa_frames_outstanding;
            const uint64_t src2_cnt_base = src2->i_count;
            const uint64_t src2_chain_base =
                src2->i_private_files.size();
            private_file_t* pf2 =
                make_pf(src2, 0, kPage, kPage, "ret2: create pf");
            if (pf2 && s0) {
                check_u64(src2->i_count, src2_cnt_base + 1,
                          "ret2: src ref +1 after create");
                check_u64(src2->i_private_files.size(),
                          src2_chain_base + 1,
                          "ret2: source chain visible after create");
                chunk* alias = load_ro(pf2, 0);
                check(alias && alias->pin_count == 1, "ret2: alias pinned");
                int ck{};
                chunk* owned =
                    cow_break(&pf2->host, 0, &ck);
                check(owned != nullptr, "ret2: cow_break");
                if (owned) ummu_chunk_put(&pf2->host, owned, 0);
                check_u64(pf2->orphan_borrowed, 1, "ret2: orphan 1");
                /* 释放创建引用：host.refcount 0 → release；因 orphan pinned
                 * 不立即 delete pf/source inode。 */
                int rk{};
                check(((ummu_host_put(&pf2->host)) == 0),
                      "ret2: host_put release deferred ok");
                check(pf2->release_pending && !pf2->release_active,
                      "ret2: release pending on pinned orphan");
                check_u64(pf2->pending_borrowed.nr_entries(), 1,
                          "ret2: pending table holds orphan");
                check_u64(src2->i_count, src2_cnt_base + 1,
                          "ret2: src ref retained across pending release");
                check_u64(src2->i_private_files.size(),
                          src2_chain_base + 1,
                          "ret2: source chain visible during pending");
                check_u64(s0->borrow_count, 1,
                          "ret2: borrow retained across deferred release");
                /* 归还最后一个 pin：回调归还 borrow_count 并 finalize
                 * （unpublish/put source/delete pf）。 */
                ummu_chunk_put(&pf2->host, alias, 0);
                check_u64(s0->borrow_count, 0,
                          "ret2: borrow released in final callback");
                check_u64(src2->i_count, src2_cnt_base,
                          "ret2: src ref released after finalize");
                check_u64(src2->i_private_files.size(), src2_chain_base,
                          "ret2: source chain unlinked at finalize");
                check_u64((uint64_t)g_host_fpa_frames_outstanding,
                          (uint64_t)fpa_before,
                          "ret2: no private frame leak after finalize");
            }
            vfs_file_put(fd2);
            check(vfs_unlink(view, nullptr, "/s4_ret2") == 0, "ret2: unlink");
        }
    }

    vfs_file_put(fd);
    check(vfs_unlink(view, nullptr, "/s4_ret") == 0, "ret: unlink");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
              "ret: no FPA leak");
    check_u64((uint64_t)g_tmpfs_frames, 0, "ret: tmpfs frames freed");
}

/* ── 3) 多绑定 alias：present 写 fault 清全部 alias PTE 后 map owned ── */
static void test_multi_binding_present_cow(vfs_view_t* view)
{
    const int fpa0 = g_host_fpa_frames_outstanding;
    long fd_l = make_file(view, "/s4_mb", 1, 0x33);
    check(fd_l > 0, "mb: create file");
    if (fd_l <= 0) return;
    file_t* fd = reinterpret_cast<file_t*>(fd_l);
    inode_t* src = fd->f_inode;
    chunk* src0 = find_chunk(&src->host, 0);
    private_file_t* pf = make_pf(src, 0, kPage, kPage, "mb: create pf");
    if (pf && src0) {
        process_vm_table vm1{}, vm2{};
        vm1.address_space = host_fake_as_ptr();
        vm2.address_space = host_fake_as_ptr();
        const uint64_t va1 = 0x80000, va2 = 0x90000;
        ummu_interval_t* iv1 = make_iv(&vm1, va1, 1, rw_prot());
        ummu_interval_t* iv2 = make_iv(&vm2, va2, 1, rw_prot());
        check(iv1 && iv2, "mb: two intervals");
        if (iv1 && iv2) {
            int bk{};
            check(((ummu_bind(iv1, &pf->host, va1, kPage, 0)) == 0),
                  "mb: bind iv1");
            check(((ummu_bind(iv2, &pf->host, va2, kPage, 0)) == 0),
                  "mb: bind iv2");
            host_fake_as_reset();
            fault_env e1{iv1, &pf->host, va1, kPage, 0, va1 + kPage};
            fault_env e2{iv2, &pf->host, va2, kPage, 0, va2 + kPage};
            check(((fault_page(e1, va1, rw_prot(), false)) == 0),
                  "mb: read borrow via iv1");
            check(((fault_page(e2, va2, rw_prot(), false)) == 0),
                  "mb: read borrow via iv2 same alias");
            chunk* alias = find_chunk(&pf->host, 0);
            check(alias && alias->state() == ummu::chunk_state::borrowed &&
                      alias->map_count == 2,
                  "mb: alias map_count 2 across bindings");
            check_u64(host_fake_as_pte_count(), 2, "mb: 2 alias PTEs");
            check_u64(src0->borrow_count, 1, "mb: source borrow 1 (one alias)");

            /* 在 iv1 present 写 fault：map_count>1 → filtered unmap 清全部
             * alias PTE（两个 VA），再 map owned 可写 PTE。 */
            const uint64_t inv0 = g_host_fake_as_invalidate_calls;
            check(((fault_page(e1, va1, rw_prot(), true)) == 0),
                  "mb: present write CoW with multi-PTE alias");
            pgaccess got{};
            check(host_fake_as_get_prot(va1 >> 12, &got) &&
                      got.is_writeable == 1,
                  "mb: iv1 PTE replaced writable");
            check(!host_fake_as_get_prot(va2 >> 12, &got),
                  "mb: iv2 old alias PTE cleared");
            check_u64(host_fake_as_pte_count(), 1,
                      "mb: only new owned PTE remains");
            chunk* owned = find_chunk(&pf->host, 0);
            check(owned && owned->state() == ummu::chunk_state::resident &&
                      owned != alias && owned->map_count == 1 &&
                      owned->pin_count == 0,
                  "mb: owned map_count 1 pin consumed");
            check_u64(src0->borrow_count, 0, "mb: borrow released");
            check(g_host_fake_as_invalidate_calls > inv0,
                  "mb: TLB invalidated during multi-PTE CoW");
            check(pattern_ok(frame_va(src0->real_address), 0, 0x33),
                  "mb: source unchanged");

            /* 另一次读 fault 走 owned 复用，map_count 增到 2 且不分配新帧 */
            check(((fault_page(e2, va2, rw_prot(), false)) == 0),
                  "mb: remap iv2 from owned");
            check_u64(owned->map_count, 2, "mb: owned map_count 2");
            ummu_unmap_result ur{};
            (void)ummu_interval_unmap_range(host_fake_as_ptr(), iv1, va1,
                                            va1 + kPage, &ur);
            (void)ummu_interval_unmap_range(host_fake_as_ptr(), iv2, va2,
                                            va2 + kPage, &ur);
        }
        destroy_binding_iv(iv1);
        destroy_binding_iv(iv2);
        release_pf(pf, "mb: release pf");
    }
    vfs_file_put(fd);
    check(vfs_unlink(view, nullptr, "/s4_mb") == 0, "mb: unlink");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
              "mb: no FPA leak");
}

/* ── 4) 多线程同时写同一借用页（chunk_cow_break + 最终 PTE 写）── */
static void test_mt_same_borrow(vfs_view_t* view)
{
    const int fpa0 = g_host_fpa_frames_outstanding;
    for (int iter = 0; iter < 20; ++iter) {
        long fd_l = make_file(view, "/s4_mt", 1, 0x44);
        if (fd_l <= 0) { check(false, "mt: create file"); break; }
        file_t* fd = reinterpret_cast<file_t*>(fd_l);
        inode_t* src = fd->f_inode;
        chunk* src0 = find_chunk(&src->host, 0);
        private_file_t* pf = make_pf(src, 0, kPage, kPage, "mt: create pf");
        if (!pf || !src0) { check(false, "mt: setup"); break; }
        process_vm_table vm{};
        vm.address_space = host_fake_as_ptr();
        const uint64_t va = 0xA0000;
        ummu_interval_t* iv = make_iv(&vm, va, 1, rw_prot());
        check(iv != nullptr, "mt: iv");
        if (iv) {
            int bk{};
            (void)ummu_bind(iv, &pf->host, va, kPage, 0);
            fault_env e{iv, &pf->host, va, kPage, 0, va + kPage};
            host_fake_as_reset();
            check(((fault_page(e, va, rw_prot(), false)) == 0),
                  "mt: initial borrow PTE");
            chunk* alias = find_chunk(&pf->host, 0);
            check(alias && alias->state() == ummu::chunk_state::borrowed,
                  "mt: alias present");
            /* 生产路径中 ummu_faultin_page 在调用 chunk_cow_break 前已经
             * 撤掉旧 alias PTE 并扣 map_count；本用例直接调 cow_break，
             * 显式模拟这一步，否则 map_count>0 的旧 alias 必须走 orphan
             * 延迟退休（新契约：pin/map 同时为 0 才可立即归还 borrow）。 */
            ummu_unmap_result ur_alias{};
            check(ummu_host_unmap_range_filtered(
                      &pf->host, 0, kPage, UMMU_UNMAP_BORROWED,
                      &ur_alias) == 0 &&
                      ur_alias.pte_cleared == 1 &&
                      alias->map_count == 0,
                  "mt: old alias PTE cleared before cow_break");
            /* 多线程竞争 chunk_cow_break：只允许一个私有帧落树，其余复用胜者 */
            constexpr int kThreads = 4;
            chunk* results[kThreads] = {};
            int errs[kThreads]{};
            std::atomic<int> ready{0};
            std::thread th[kThreads];
            for (int i = 0; i < kThreads; ++i) {
                th[i] = std::thread([&, i]() {
                    ready.fetch_add(1, std::memory_order_acq_rel);
                    while (ready.load(std::memory_order_acquire) < kThreads) {}
                    results[i] =
                        cow_break(&pf->host, 0, &errs[i]);
                });
            }
            for (int i = 0; i < kThreads; ++i) th[i].join();
            chunk* owned = find_chunk(&pf->host, 0);
            check(owned && owned->state() == ummu::chunk_state::resident,
                  "mt: tree holds owned");
            bool all_ok = true;
            for (int i = 0; i < kThreads; ++i) {
                if (!results[i] || results[i] != owned ||
                    !((errs[i]) == 0)) all_ok = false;
            }
            check(all_ok, "mt: all threads reuse winner owned");
            check(owned && owned->pin_count == (uint32_t)kThreads,
                  "mt: each winner retourn pin counted");
            check_u64(src0->borrow_count, 0, "mt: borrow released once");
            check_u64(tree_count(&pf->host), 1, "mt: single tree entry");
            check_u64((uint64_t)g_host_fpa_frames_outstanding,
                      (uint64_t)(fpa0 + 1),
                      "mt: only one private frame allocated");
            for (int i = 0; i < kThreads; ++i) {
                if (results[i]) ummu_chunk_put(&pf->host, results[i], 0);
            }
            check(owned && owned->pin_count == 0, "mt: pins consumed");
            /* 写 fault 映射胜者：PTE 指向 owned 且可写，map_count=1 */
            check(((fault_page(e, va, rw_prot(), true)) == 0),
                  "mt: write fault maps owned winner");
            pgaccess got{};
            check(host_fake_as_get_prot(va >> 12, &got) &&
                      got.is_writeable == 1,
                  "mt: final PTE writable");
            check(owned && owned->map_count == 1 && owned->pin_count == 0,
                  "mt: map_count 1 after winner map");
            ummu_unmap_result ur{};
            (void)ummu_interval_unmap_range(host_fake_as_ptr(), iv, va,
                                            va + kPage, &ur);
        }
        destroy_binding_iv(iv);
        release_pf(pf, "mt: release pf");
        vfs_file_put(fd);
        check(vfs_unlink(view, nullptr, "/s4_mt") == 0, "mt: unlink");
    }
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
              "mt: no FPA leak");
    check_u64((uint64_t)g_tmpfs_frames, 0, "mt: no tmpfs leak");
}

/* ── 5) punch 闸门 + pinned orphan + owned 保留 + 源零化 ── */
static void test_punch_gate_and_deferred(vfs_view_t* view)
{
    const int fpa0 = g_host_fpa_frames_outstanding;
    long fd_l = make_file(view, "/s4_punch", 2, 0x55);
    check(fd_l > 0, "punch: create file");
    if (fd_l <= 0) return;
    file_t* fd = reinterpret_cast<file_t*>(fd_l);
    inode_t* src = fd->f_inode;
    chunk* src0 = find_chunk(&src->host, 0);
    chunk* src1 = find_chunk(&src->host, kPage);
    private_file_t* pf = make_pf(src, 0, 2 * kPage, 2 * kPage,
                                 "punch: create pf");
    if (pf && src0 && src1) {
        /* p1 先 CoW owned 并写私改 marker；p0 保留 pin 态 alias */
        chunk* a0 = load_ro(pf, 0);
        chunk* a1 = load_ro(pf, kPage);
        check(a0 && a1, "punch: aliases created");
        if (a1) ummu_chunk_put(&pf->host, a1, 0);
        int ck{};
        chunk* owned1 = cow_break(&pf->host, kPage, &ck);
        check(owned1 && ((ck) == 0), "punch: p1 cow owned");
        if (owned1) {
            frame_va_mut(owned1->real_address)[0] = 0xC3;
            ummu_chunk_put(&pf->host, owned1, 0);
        }
        check(a0 && a0->pin_count == 1, "punch: p0 alias pinned in-flight");
        check_u64(src0->borrow_count, 1, "punch: p0 borrow 1");
        check_u64(src1->borrow_count, 0, "punch: p1 borrow 0");

        /* 闸门测试：持 i_borrow_hold 期间 load_ro 不得新建借用 alias */
        {
            spinlock_interrupt_about_guard ig(src->i_lock);
            ++src->i_borrow_hold;
        }
        /* 新建第二个 pf 验证回退私有复制 */
        private_file_t* pf2 = make_pf(src, kPage, kPage, kPage,
                                      "punch: create pf2");
        if (pf2) {
            int lk{};
            chunk* c = load_ro(pf2, 0, &lk);
            check(c && ((lk) == 0) &&
                      c->state() == ummu::chunk_state::resident,
                  "punch: gate forces private copy fallback");
            check_u64(src1->borrow_count, 0,
                      "punch: gate creates no borrow alias");
            if (c) ummu_chunk_put(&pf2->host, c, 0);
            release_pf(pf2, "punch: release pf2");
        }
        {
            spinlock_interrupt_about_guard ig(src->i_lock);
            if (src->i_borrow_hold > 0) --src->i_borrow_hold;
        }

        /* punch page0：invalidate 摘掉 pinned a0 但延迟归还 borrow；源页
         * 因 borrow_count>0 不被 release_range 释放（守卫），但被零化；
         * p1 owned 页保留不撤。 */
        check(vfs_fallocate(view, {nullptr, "/s4_punch"}, {FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, kPage}) == 0,
              "punch: punch page0 with pinned alias");
        check_u64(src0->borrow_count, 1,
                  "punch: pinned alias keeps source borrow 1");
        check_u64(pf->orphan_borrowed, 1, "punch: orphan tracked");
        check_u64(pf->pending_borrowed.nr_entries(), 1,
                  "punch: orphan registered in pending table");
        check(find_chunk(&pf->host, 0) == nullptr,
              "punch: p0 alias removed from tree");
        chunk* still0 = find_chunk(&src->host, 0);
        check(still0 != nullptr,
              "punch: source page kept (guard skips free while borrow>0)");
        if (still0) {
            bool zero = true;
            const uint8_t* va = frame_va(still0->real_address);
            for (unsigned i = 0; i < kPage; ++i)
                if (va[i] != 0) { zero = false; break; }
            check(zero, "punch: skipped pinned source page zeroed");
        }
        chunk* owned1_now = find_chunk(&pf->host, kPage);
        check(owned1_now == owned1 &&
                  frame_va(owned1_now->real_address)[0] == 0xC3,
              "punch: owned CoW page preserved with private marker");

        /* 归还 a0 最后一个 pin → 归还 borrow_count；再次 punch 释放源页 */
        if (a0) ummu_chunk_put(&pf->host, a0, 0);
        check_u64(src0->borrow_count, 0, "punch: borrow released after unpin");
        check_u64(pf->orphan_borrowed, 0, "punch: orphan drained");
        check_u64(pf->pending_borrowed.nr_entries(), 0,
                  "punch: pending table drained");
        check(vfs_fallocate(view, {nullptr, "/s4_punch"}, {FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, kPage}) == 0,
              "punch: retry punch releases source page");
        check(find_chunk(&src->host, 0) == nullptr,
              "punch: source page0 freed after borrow cleared");
        check(find_chunk(&pf->host, kPage) == owned1,
              "punch: owned page still preserved after retry");
    }
    release_pf(pf, "punch: release pf");
    vfs_file_put(fd);
    check(vfs_unlink(view, nullptr, "/s4_punch") == 0, "punch: unlink");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
              "punch: no FPA leak after release");
}

/* ── 6) partial / ELF_TAIL 边界 ── */
static void test_partial_elf_boundaries(vfs_view_t* view)
{
    const int fpa0 = g_host_fpa_frames_outstanding;
    long fd_l = make_file(view, "/s4_elf", 2, 0x66);
    check(fd_l > 0, "elf: create file");
    if (fd_l <= 0) return;
    file_t* fd = reinterpret_cast<file_t*>(fd_l);
    inode_t* src = fd->f_inode;
    chunk* src0 = find_chunk(&src->host, 0);
    chunk* src1 = find_chunk(&src->host, kPage);
    check(src0 && src1, "elf: two source pages resident");

    /* ELF_TAIL：file_bytes=4096+100，window=3 页；page0 整页可借，
     * page1 partial 回退，page2 BSS 回退；不暴露 [file_bytes, i_size)。 */
    private_file_t* pf =
        make_pf(src, 0, kPage + 100, 3 * kPage, "elf: create pf",
                PRIVATE_FILE_ELF_TAIL);
    if (pf) {
        int k0{}, k1{}, k2{};
        chunk* c0 = load_ro(pf, 0, &k0);
        chunk* c1 = load_ro(pf, kPage, &k1);
        chunk* c2 = load_ro(pf, 2 * kPage, &k2);
        check(c0 && ((k0) == 0) &&
                  c0->state() == ummu::chunk_state::borrowed,
              "elf: full file page borrowed");
        check(c1 && ((k1) == 0) &&
                  c1->state() == ummu::chunk_state::resident,
              "elf: partial tail page falls back to private copy");
        check(c2 && ((k2) == 0) &&
                  c2->state() == ummu::chunk_state::resident,
              "elf: BSS tail page falls back to private copy");
        if (c0) {
            check(pattern_ok(frame_va(chunk_phys_base(*c0)), 0, 0x66),
                  "elf: borrowed full page content");
        }
        if (c1) {
            check(pattern_ok(frame_va(c1->real_address), 1, 0x66, 100),
                  "elf: partial head copied");
            bool tail_zero = true;
            const uint8_t* va = frame_va(c1->real_address);
            for (unsigned i = 100; i < kPage; ++i)
                if (va[i] != 0) { tail_zero = false; break; }
            check(tail_zero,
                  "elf: partial tail zero, no source-file bytes leaked");
        }
        if (c2) {
            bool all_zero = true;
            const uint8_t* va = frame_va(c2->real_address);
            for (unsigned i = 0; i < kPage; ++i)
                if (va[i] != 0) { all_zero = false; break; }
            check(all_zero, "elf: BSS page all zero");
        }
        check(c0 && c1 && c2 && c1->real_address != c0->real_address &&
                  c2->real_address != c0->real_address,
              "elf: fallback pages own distinct private frames");
        check_u64(src0->borrow_count, 1, "elf: only full page borrows source");
        check_u64(src1->borrow_count, 0, "elf: partial page borrows nothing");
        if (c0) ummu_chunk_put(&pf->host, c0, 0);
        if (c1) ummu_chunk_put(&pf->host, c1, 0);
        if (c2) ummu_chunk_put(&pf->host, c2, 0);

        /* premap ELF_TAIL：page0 装 RO PTE，partial/BSS 页不装 PTE */
        process_vm_table vm{};
        vm.address_space = host_fake_as_ptr();
        const uint64_t va = 0xB0000;
        ummu_interval_t* iv = make_iv(&vm, va, 3, rw_prot());
        if (iv) {
            int bk{};
            (void)ummu_bind(iv, &pf->host, va, 3 * kPage, 0);
            host_fake_as_reset();
            int pk = vfs_private_premap_resident(
                pf, {host_fake_as_ptr(), va, 3 * kPage, va + 3 * kPage},
                rw_prot());
            check(((pk) == 0), "elf: premap ok");
            pgaccess got{};
            check(host_fake_as_get_prot(va >> 12, &got) &&
                      got.is_writeable == 0,
                  "elf: premap only full page PTE RO");
            check(!host_fake_as_get_prot((va + kPage) >> 12, &got),
                  "elf: partial page not premapped");
            check(!host_fake_as_get_prot((va + 2 * kPage) >> 12, &got),
                  "elf: BSS page not premapped");
            ummu_unmap_result ur{};
            (void)ummu_interval_unmap_range(host_fake_as_ptr(), iv, va,
                                            va + 3 * kPage, &ur);
            destroy_binding_iv(iv);
        }
        release_pf(pf, "elf: release pf");
    }
    vfs_file_put(fd);
    check(vfs_unlink(view, nullptr, "/s4_elf") == 0, "elf: unlink");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
              "elf: no FPA leak");
    check_u64((uint64_t)g_tmpfs_frames, 0, "elf: source frames freed");

    /* 100B USER_MAP 读路径：page0 partial 回退，头内容+尾零 */
    {
        long fd2_l = make_file(view, "/s4_100", 0, 0x67);
        if (fd2_l > 0) {
            file_t* fd2 = reinterpret_cast<file_t*>(fd2_l);
            inode_t* s = fd2->f_inode;
            /* 写 100 字节到新文件 */
            static uint8_t buf[100];
            for (unsigned i = 0; i < 100; ++i)
                buf[i] = static_cast<uint8_t>((0x90u + i) & 0xffu);
            check(vfs_write(fd2, buf, 100) == 100, "100: write");
            private_file_t* pf2 =
                make_pf(s, 0, 100, kPage, "100: create pf");
            if (pf2) {
                int k{};
                chunk* c = load_ro(pf2, 0, &k);
                check(c && ((k) == 0) &&
                          c->state() == ummu::chunk_state::resident,
                      "100: partial page private copy (no borrow)");
                if (c) {
                    bool head = true, tail = true;
                    const uint8_t* va = frame_va(c->real_address);
                    for (unsigned i = 0; i < 100; ++i)
                        if (va[i] != buf[i]) head = false;
                    for (unsigned i = 100; i < kPage; ++i)
                        if (va[i] != 0) tail = false;
                    check(head, "100: head matches");
                    check(tail, "100: tail zero");
                    ummu_chunk_put(&pf2->host, c, 0);
                }
                release_pf(pf2, "100: release pf");
            }
            vfs_file_put(fd2);
            check(vfs_unlink(view, nullptr, "/s4_100") == 0, "100: unlink");
        }
    }
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
              "100: no FPA leak");
    check_u64((uint64_t)g_tmpfs_frames, 0, "100: tmpfs frames freed");
}

/* ── 8) P0：detached alias pending 表 / stale 快照不 deref / 单次 retire ── */
static std::mutex g_p0_mu;
static std::condition_variable g_p0_cv;
static bool g_p0_reached = false;
static bool g_p0_release = false;

static void p0_disable_hook(AddressSpace*, uint64_t, uint64_t)
{
    std::unique_lock<std::mutex> lk(g_p0_mu);
    g_p0_reached = true;
    g_p0_cv.notify_all();
    g_p0_cv.wait(lk, [] { return g_p0_release; });
}

static void test_pending_alias_once(vfs_view_t* view)
{
    const int fpa0 = g_host_fpa_frames_outstanding;
    long fd_l = make_file(view, "/s4_p0", 1, 0x77);
    check(fd_l > 0, "p0: create file");
    if (fd_l <= 0) return;
    file_t* fd = reinterpret_cast<file_t*>(fd_l);
    inode_t* src = fd->f_inode;
    chunk* src0 = find_chunk(&src->host, 0);
    check(src0 != nullptr, "p0: source resident");
    if (src0 == nullptr) { vfs_file_put(fd); return; }
    private_file_t* pf = make_pf(src, 0, kPage, kPage, "p0: create pf");
    if (pf == nullptr) { vfs_file_put(fd); return; }

    process_vm_table vm{};
    vm.address_space = host_fake_as_ptr();
    const uint64_t va = 0xB0000;
    ummu_interval_t* iv = make_iv(&vm, va, 1, rw_prot());
    check(iv != nullptr, "p0: iv");
    if (iv != nullptr) {
        check(ummu_bind(iv, &pf->host, va, kPage, 0) == 0, "p0: bind");
        fault_env e{iv, &pf->host, va, kPage, 0, va + kPage};
        host_fake_as_reset();
        check(fault_page(e, va, ro_prot(), false) == 0, "p0: borrow PTE");
        chunk* alias = find_chunk(&pf->host, 0);
        check(alias && alias->state() == ummu::chunk_state::borrowed &&
                  alias->map_count == 1 && alias->pin_count == 0,
              "p0: alias mapped pin0/map1");
        check_u64(src0->borrow_count, 1, "p0: source borrow 1");

        /* 暂停 unmap 线程在 AS disable 钩子内（已拍 alias 快照、尚未扣
         * map_count）；主线程并发 CoW 替换 alias → 进入 pending 表。 */
        g_p0_reached = false;
        g_p0_release = false;
        g_host_fake_as_disable_hook_as = p0_disable_hook;
        int unm_rc = -999;
        ummu_unmap_result unm_ur{};
        std::thread unm([&] {
            unm_rc = ummu_interval_unmap_range(host_fake_as_ptr(), iv, va,
                                               va + kPage, &unm_ur);
        });
        {
            std::unique_lock<std::mutex> lk(g_p0_mu);
            check(g_p0_cv.wait_for(lk, std::chrono::seconds(5),
                                   [] { return g_p0_reached; }),
                  "p0: unmap paused in disable hook");
        }
        int ck = -999;
        chunk* owned = cow_break(&pf->host, 0, &ck);
        check(owned && ck == 0 &&
                  owned->state() == ummu::chunk_state::resident,
              "p0: concurrent cow replaced alias");
        check_u64(pf->orphan_borrowed, 1, "p0: alias pending orphan 1");
        check_u64(src0->borrow_count, 1, "p0: borrow retained in pending");
        chunk* pending = nullptr;
        {
            spinlock_interrupt_about_guard g(pf->host.lock);
            pending = pf->host.ops->borrowed_pending_find_locked(
                &pf->host, alias);
        }
        check(pending == alias, "p0: pending table holds alias identity");
        {
            std::unique_lock<std::mutex> lk(g_p0_mu);
            g_p0_release = true;
            g_p0_cv.notify_all();
        }
        unm.join();
        g_host_fake_as_disable_hook_as = nullptr;
        check(unm_rc == 0, "p0: paused unmap success");
        check_u64(unm_ur.pte_cleared, 1, "p0: unmapped 1 alias PTE");
        check_u64(src0->borrow_count, 0, "p0: borrow released once");
        check_u64(pf->orphan_borrowed, 0, "p0: orphan drained once");
        /* stale alias 指针已 delete：只做指针值身份查询，不得再解引用。 */
        chunk* stale_hit = nullptr;
        chunk* stale_claim = nullptr;
        {
            spinlock_interrupt_about_guard g(pf->host.lock);
            stale_hit = pf->host.ops->borrowed_pending_find_locked(
                &pf->host, alias);
            stale_claim = pf->host.ops->borrowed_pending_claim_locked(
                &pf->host, alias);
        }
        check(stale_hit == nullptr && stale_claim == nullptr,
              "p0: stale pointer absent from pending (no double retire)");
        if (owned) ummu_chunk_put(&pf->host, owned, 0);
        check_u64(host_fake_as_pte_count(), 0, "p0: no PTE remains");
    }
    destroy_binding_iv(iv);
    release_pf(pf, "p0: release pf");
    vfs_file_put(fd);
    check(vfs_unlink(view, nullptr, "/s4_p0") == 0, "p0: unlink");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
              "p0: no FPA leak");
    check_u64((uint64_t)g_tmpfs_frames, 0, "p0: no tmpfs leak");
}

/* ── 8b) P2：direct sweep 退休 borrowed alias 不误扣 orphan_borrowed ── */
static void test_direct_retire_keeps_orphan_count(vfs_view_t* view)
{
    const int fpa0 = g_host_fpa_frames_outstanding;
    long fd_l = make_file(view, "/s4_directret", 2, 0x79);
    check(fd_l > 0, "direct: create file");
    if (fd_l <= 0) return;
    file_t* fd = reinterpret_cast<file_t*>(fd_l);
    inode_t* src = fd->f_inode;
    chunk* src0 = find_chunk(&src->host, 0);
    chunk* src1 = find_chunk(&src->host, kPage);
    private_file_t* pf =
        (src0 && src1) ? make_pf(src, 0, 2 * kPage, 2 * kPage,
                                 "direct: create pf")
                       : nullptr;
    if (pf && src0 && src1) {
        /* page0：制造一个 pinned orphan（进 pending 表 + orphan_borrowed=1） */
        chunk* a0 = load_ro(pf, 0);
        check(a0 && a0->pin_count == 1, "direct: a0 pinned");
        int ck = -999;
        chunk* owned0 = cow_break(&pf->host, 0, &ck);
        check(owned0 && ck == 0, "direct: p0 cow owned");
        if (owned0) ummu_chunk_put(&pf->host, owned0, 0);
        check_u64(pf->orphan_borrowed, 1, "direct: orphan 1");
        check_u64(pf->pending_borrowed.nr_entries(), 1,
                  "direct: pending 1");

        /* page1：树内 live borrowed alias（pin 归零、未被 rmap 覆盖） */
        chunk* a1 = load_ro(pf, kPage);
        check(a1 && src1->borrow_count == 1, "direct: a1 borrow 1");
        ummu_chunk_put(&pf->host, a1, 0);
        a1 = find_chunk(&pf->host, kPage);
        check(a1 && a1->pin_count == 0, "direct: a1 live pin0");

        /* sweep holes 直接摘除 a1 并经 host retire 退休：不属于 pending
         * orphan，不得递减 orphan_borrowed 或破坏 pending 表。 */
        ummu_proxy_sweep_holes(&pf->host);
        check(find_chunk(&pf->host, kPage) == nullptr,
              "direct: p1 swept from tree");
        check_u64(src1->borrow_count, 0, "direct: a1 borrow released");
        check_u64(src0->borrow_count, 1, "direct: a0 borrow still 1");
        check_u64(pf->orphan_borrowed, 1,
                  "direct: sweep did not decrement orphan");
        check_u64(pf->pending_borrowed.nr_entries(), 1,
                  "direct: pending table still holds a0");

        ummu_chunk_put(&pf->host, a0, 0);
        check_u64(pf->orphan_borrowed, 0, "direct: a0 orphan drained");
        check_u64(pf->pending_borrowed.nr_entries(), 0,
                  "direct: pending drained");
        check_u64(src0->borrow_count, 0, "direct: a0 borrow released");
    }
    release_pf(pf, "direct: release pf");
    vfs_file_put(fd);
    check(vfs_unlink(view, nullptr, "/s4_directret") == 0,
          "direct: unlink");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
              "direct: no FPA leak");
    check_u64((uint64_t)g_tmpfs_frames, 0, "direct: no tmpfs leak");
}

/* ── 9) P0(b)：双线程并发同页 write fault / CoW 替换 ── */
static void test_mt_write_fault_same_page(vfs_view_t* view)
{
    const int fpa0 = g_host_fpa_frames_outstanding;
    long fd_l = make_file(view, "/s4_mtwf", 1, 0x78);
    check(fd_l > 0, "mtwf: create file");
    if (fd_l <= 0) return;
    file_t* fd = reinterpret_cast<file_t*>(fd_l);
    inode_t* src = fd->f_inode;
    chunk* src0 = find_chunk(&src->host, 0);
    private_file_t* pf =
        src0 ? make_pf(src, 0, kPage, kPage, "mtwf: create pf") : nullptr;
    if (src0 && pf) {
        process_vm_table vm{};
        vm.address_space = host_fake_as_ptr();
        const uint64_t va = 0xC0000;
        ummu_interval_t* iv = make_iv(&vm, va, 1, rw_prot());
        check(iv != nullptr, "mtwf: iv");
        if (iv) {
            check(ummu_bind(iv, &pf->host, va, kPage, 0) == 0,
                  "mtwf: bind");
            fault_env e{iv, &pf->host, va, kPage, 0, va + kPage};
            host_fake_as_reset();
            check(fault_page(e, va, ro_prot(), false) == 0,
                  "mtwf: initial borrow");
            constexpr int kThreads = 2;
            int rcs[kThreads] = {-99, -99};
            std::atomic<int> ready{0};
            std::thread th[kThreads];
            for (int i = 0; i < kThreads; ++i) {
                th[i] = std::thread([&, i] {
                    ready.fetch_add(1, std::memory_order_acq_rel);
                    while (ready.load(std::memory_order_acquire) < kThreads) {}
                    rcs[i] = fault_page(e, va, rw_prot(), true);
                });
            }
            for (int i = 0; i < kThreads; ++i) th[i].join();
            check(rcs[0] == 0 && rcs[1] == 0, "mtwf: both write faults ok");
            chunk* owned = find_chunk(&pf->host, 0);
            check(owned && owned->state() == ummu::chunk_state::resident &&
                      owned->pin_count == 0 && owned->map_count == 1,
                  "mtwf: single owned winner map1/pin0");
            check_u64(src0->borrow_count, 0, "mtwf: borrow released once");
            check_u64(pf->orphan_borrowed, 0, "mtwf: no orphan left");
            check_u64(host_fake_as_pte_count(), 1, "mtwf: 1 writable PTE");
        }
        destroy_binding_iv(iv);
        release_pf(pf, "mtwf: release pf");
    }
    vfs_file_put(fd);
    check(vfs_unlink(view, nullptr, "/s4_mtwf") == 0, "mtwf: unlink");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
              "mtwf: no FPA leak");
    check_u64((uint64_t)g_tmpfs_frames, 0, "mtwf: no tmpfs leak");
}

int main()
{
    (void)ummu_init();
    (void)ummu_tree_registry_init(64);
    vfs_view_t* view = vfs_view_create();
    if (view) {
        vfsmount_t* root = nullptr;
        tmpfs_mount_opts_t opts{ 512, 64 };
        if (vfs_mount_tmpfs(view, "/", &opts, &root) == 0 && root) {
            const int fpa0 = g_host_fpa_frames_outstanding;
            superblock_t* sb = root->mnt_sb;

            test_mprotect_private_write(view);
            test_delayed_retire(view);
            test_multi_binding_present_cow(view);
            test_mt_same_borrow(view);
            test_punch_gate_and_deferred(view);
            test_partial_elf_boundaries(view);
            test_pending_alias_once(view);
            test_direct_retire_keeps_orphan_count(view);
            test_mt_write_fault_same_page(view);

            check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
                      "s4: no FPA frame leak at end");
            check_u64((uint64_t)g_tmpfs_frames, 0,
                      "s4: no tmpfs frame leak at end");
            sb->s_root->d_inode->i_nlink = 0;
            check(vfs_umount(view, root) == 0, "s4: umount /");
        }
        vfs_view_put(view);
    }
    std::printf("pass=%d fail=%d\n", g_pass, g_fail);
    if (g_fail == 0) {
        std::printf("##S4_CLOSEOUT_HOST_PASS##\n");
        return 0;
    }
    return 1;
}
