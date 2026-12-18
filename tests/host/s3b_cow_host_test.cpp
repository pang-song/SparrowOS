// s3b_cow_host_test.cpp — S3b MAP_PRIVATE 写时 CoW 宿主单测
//
// 覆盖（Docs/SparrowOS_user_call/mmap_premap_cow_draft.md §4.3/§5.3/§8.1/§8.2）：
//   1) chunk_cow_break 从 BORROWED alias 生成 owned：内容/页尾零、源 borrow_count--、
//      alias 移除、源帧不 free、FPA 只多私有帧；owned 命中直接 pin 不重复分配；
//   2) 直接写 fault（P=0,W=1，无 alias）生成 owned、源不变、不建 alias；
//   3) 可写 VMA 读借（RO PTE）→ present 写 fault PTE 替换：disable 记 pte_cleared
//      → invalidate TLB → enable 新 PTE；alias map_count 扣减、新 chunk map_count
//      对称（=1，不双计）；PTE ppn 指向新私有帧且 RW；
//   4) partial 尾页零填充、非驻留源回退私有播种且不回填源页；
//   5) 失败回滚：坏源 alias 返回错误不产生 pin、不泄漏 FPA、alias 保留；越 EOF
//      写 fault 失败不分配；
//   6) ummu_ensure_page(... for_write=true) 对缺 PTE/只读 present 借用页走同一
//      CoW 核心（user_mem 写路径分派）；
//   7) release / munmap 后 FPA / tmpfs 源帧无泄漏。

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
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>

/* ── krwlock / kmutex 宿主桩（与 s3a/tmpfs host test 同款）── */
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
extern bool host_fake_as_get_ppn(uint64_t vpn, uint64_t* out);
extern uint64_t g_host_fake_as_disable_calls;
extern uint64_t g_host_fake_as_invalidate_calls;
extern uint64_t g_host_fake_as_invalidate_pages;
extern uint64_t g_host_fake_as_enable_pages;
extern uint64_t g_host_fake_as_fail_vpn;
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
        std::printf("##S3B_HOST_FAIL## %s\n", what);
    }
}

static void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##S3B_HOST_FAIL## %s: got=%llu want=%llu\n", what,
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

static bool verify_pattern(const uint8_t* p, unsigned page, unsigned seed,
                           unsigned n = kPage)
{
    for (unsigned i = 0; i < n; ++i) {
        if (p[i] != static_cast<uint8_t>(((page * 37u) + (i * 11u) + seed) & 0xffu))
            return false;
    }
    return true;
}

static int g_dummy_fault = 0;
static void dummy_fault(const ummu_fault_ctx_t*) {}

/* ── A. chunk_cow_break 基本转换 + owned 命中 + 源隔离/不 free ── */
static void test_cow_break_basic(vfs_view_t* view)
{
    const int fpa0 = g_host_fpa_frames_outstanding;
    long fd_l = make_tmpfs_file(view, "/cow_a", 2, 0, 0x11);
    check(fd_l > 0, "cowA: create file");
    if (fd_l <= 0) return;
    const int tmpfs0 = g_tmpfs_frames;
    file_t* fd = reinterpret_cast<file_t*>(fd_l);
    inode_t* src = fd->f_inode;
    chunk* src0 = find_chunk_unlocked(&src->host, 0);
    chunk* src1 = find_chunk_unlocked(&src->host, kPage);
    check(src0 && src1 && src0->state() == ummu::chunk_state::resident,
          "cowA: source pages resident");
    chunk* alias = nullptr;
    private_file_t* pf = make_pf(src, 0, 2 * kPage, 2 * kPage,
                                 "cowA: create pf");
    if (pf) {
        KURD_t k{};
        alias = load_ro(pf, 0, &k);
        check(alias && alias->state() == ummu::chunk_state::borrowed && success_kurd(k),
              "cowA: borrowed alias created");
        if (alias) drop_pin(pf, alias);
        check_u64(src0 ? src0->borrow_count : 99, 1, "cowA: src borrow_count 1");

        const uint64_t src_pa = src0 ? src0->real_address : 0;
        const uint64_t wait_free0 = g_host_fpa_free_calls;
        KURD_t ck{};
        chunk* owned = pf->host.ops->chunk_cow_break(&pf->host, 0, &ck);
        check(owned != nullptr && success_kurd(ck), "cowA: cow_break success");
        if (owned) {
            check(owned->state() == ummu::chunk_state::resident && owned->order() == 0,
                  "cowA: owned RESIDENT order 0");
            check(owned->real_address != 0 && owned->real_address != src_pa,
                  "cowA: owned has new private frame");
            check(owned->pin_count == 1, "cowA: owned returned pinned=1");
            check(verify_pattern(frame_va(owned->real_address), 0, 0x11),
                  "cowA: owned content copied from source");
            check(find_chunk_unlocked(&pf->host, 0) == owned,
                  "cowA: tree replaced alias with owned");
            check(tree_count(&pf->host) == 1, "cowA: tree count stays 1");
        }
        check_u64(src0 ? src0->borrow_count : 99, 0,
                  "cowA: source borrow_count released");
        check_u64(src1 ? src1->borrow_count : 99, 0,
                  "cowA: other source borrow untouched");
        check_u64((uint64_t)g_tmpfs_frames, (uint64_t)tmpfs0,
                  "cowA: source tmpfs frame not freed/replaced");
        check_u64(g_host_fpa_free_calls, wait_free0,
                  "cowA: cow_break frees no frame");
        check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)(fpa0 + 1),
                  "cowA: exactly 1 private frame allocated");
        if (src0) {
            check(verify_pattern(frame_va(src0->real_address), 0, 0x11),
                  "cowA: source content unchanged");
        }
        if (owned) {
            /* isolate: mutate private frame, source unchanged */
            frame_va_mut(owned->real_address)[0] = 0xEE;
            check(src0 && frame_va(src0->real_address)[0] != 0xEE,
                  "cowA: private write does not touch source frame");
            drop_pin(pf, owned);
            check(owned->pin_count == 0, "cowA: pin consumed");

            /* owned fast hit: same chunk, pin=1, no new allocation */
            const int fpa_before_hit = g_host_fpa_frames_outstanding;
            KURD_t hk{};
            chunk* hit = pf->host.ops->chunk_cow_break(&pf->host, 0, &hk);
            check(hit == owned && success_kurd(hk), "cowA: owned hit returns same chunk");
            check(hit && hit->pin_count == 1, "cowA: owned hit pinned once");
            check_u64((uint64_t)g_host_fpa_frames_outstanding,
                      (uint64_t)fpa_before_hit, "cowA: owned hit allocates nothing");
            drop_pin(pf, hit);
        }
        release_pf(pf, "cowA: release pf frees owned frame");
        check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
                  "cowA: private frame freed on release");
    }
    vfs_file_put(fd);
    check(vfs_unlink(view, nullptr, "/cow_a") == 0, "cowA: unlink");
    check_u64((uint64_t)g_tmpfs_frames, 0,
              "cowA: source frames freed after unlink/close");
    (void)tmpfs0;
}

/* ── B. 直接写 fault（无 alias）+ 读借→写 CoW PTE 替换 ── */
static void test_write_fault_pte_replace(vfs_view_t* view)
{
    const int fpa0 = g_host_fpa_frames_outstanding;

    /* B1: P=0 W=1 直接写未映射页（无 alias） */
    {
        long fd_l = make_tmpfs_file(view, "/cow_b", 1, 0, 0x22);
        check(fd_l > 0, "cowB: create file");
        if (fd_l > 0) {
            file_t* fd = reinterpret_cast<file_t*>(fd_l);
            inode_t* src = fd->f_inode;
            const int tmpfs0 = g_tmpfs_frames;
            chunk* src0 = find_chunk_unlocked(&src->host, 0);
            private_file_t* pf = make_pf(src, 0, kPage, kPage, "cowB: create pf");
            if (pf && src0) {
                process_vm_table vm{};
                vm.address_space = host_fake_as_ptr();
                KURD_t k{};
                pgaccess rwp = rw_prot();
                ummu_interval_t* iv = ummu_interval_create(0x40000, 1, rwp, k);
                check(iv != nullptr, "cowB: interval create");
                if (iv) {
                    iv->owner_slot = &vm;
                    KURD_t bk{};
                    check(success_kurd(ummu_bind(iv, &pf->host, 0x40000,
                                                 kPage, 0, bk)),
                          "cowB: bind");
                    host_fake_as_reset();

                    ummu_faultin_req req{};
                    req.as = host_fake_as_ptr();
                    req.host = &pf->host;
                    req.vbase = 0x40000;
                    req.bytes = kPage;
                    req.host_off = 0;
                    req.vend = 0x41000;
                    req.vaddr = 0x40000;
                    req.prot = rwp;
                    req.write_fault = true;
                    KURD_t fk = ummu_faultin_page(&req, nullptr);
                    check(success_kurd(fk), "cowB: direct write fault success");
                    check_u64(host_fake_as_pte_count(), 1, "cowB: 1 writable PTE");
                    pgaccess got{};
                    check(host_fake_as_get_prot(0x40000 >> 12, &got) &&
                              got.is_writeable == 1 && got.is_readable == 1,
                          "cowB: direct write PTE RW");
                    chunk* owned = find_chunk_unlocked(&pf->host, 0);
                    check(owned && owned->state() == ummu::chunk_state::resident,
                          "cowB: direct write creates owned (no alias)");
                    check(owned && owned->map_count == 1 && owned->pin_count == 0,
                          "cowB: owned map_count 1 pin consumed");
                    uint64_t ppn = 0;
                    check(host_fake_as_get_ppn(0x40000 >> 12, &ppn) && owned &&
                              ppn == (owned->real_address >> 12),
                          "cowB: PTE ppn matches owned frame");
                    check(owned && verify_pattern(frame_va(owned->real_address), 0, 0x22),
                          "cowB: direct write content copied");
                    check_u64(src0->borrow_count, 0,
                              "cowB: direct write does not borrow source");
                    check_u64((uint64_t)g_host_fpa_frames_outstanding,
                              (uint64_t)(fpa0 + 1),
                              "cowB: direct write allocates 1 private frame");
                    check_u64((uint64_t)g_tmpfs_frames, (uint64_t)tmpfs0,
                              "cowB: direct write allocates no source frame");
                    if (owned) frame_va_mut(owned->real_address)[0] = 0x7F;
                    check(verify_pattern(frame_va(src0->real_address), 0, 0x22),
                          "cowB: source unchanged after private write");

                    ummu_unmap_result ur{};
                    (void)ummu_interval_unmap_range(host_fake_as_ptr(), iv,
                                                    iv->vbase, iv->vend, &ur);
                    KURD_t ub{};
                    (void)ummu_unbind_all(iv, ub);
                    KURD_t dk{};
                    (void)ummu_interval_destroy(iv, dk);
                }
            }
            release_pf(pf, "cowB: release pf");
            vfs_file_put(fd);
            check(vfs_unlink(view, nullptr, "/cow_b") == 0, "cowB: unlink");
            check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
                      "cowB: frame freed");
        }
    }

    /* B2: 可写 VMA 读借 RO PTE → present 写 fault 替换 PTE */
    {
        long fd_l = make_tmpfs_file(view, "/cow_c", 1, 0, 0x33);
        check(fd_l > 0, "cowC: create file");
        if (fd_l > 0) {
            file_t* fd = reinterpret_cast<file_t*>(fd_l);
            inode_t* src = fd->f_inode;
            const int tmpfs0 = g_tmpfs_frames;
            chunk* src0 = find_chunk_unlocked(&src->host, 0);
            private_file_t* pf = make_pf(src, 0, kPage, kPage, "cowC: create pf");
            if (pf && src0) {
                process_vm_table vm{};
                vm.address_space = host_fake_as_ptr();
                KURD_t k{};
                pgaccess rwp = rw_prot();
                ummu_interval_t* iv = ummu_interval_create(0x50000, 1, rwp, k);
                check(iv != nullptr, "cowC: interval create");
                if (iv) {
                    iv->owner_slot = &vm;
                    KURD_t bk{};
                    check(success_kurd(ummu_bind(iv, &pf->host, 0x50000,
                                                 kPage, 0, bk)),
                          "cowC: bind");
                    host_fake_as_reset();
                    ummu_faultin_req req{};
                    req.as = host_fake_as_ptr();
                    req.host = &pf->host;
                    req.vbase = 0x50000;
                    req.bytes = kPage;
                    req.host_off = 0;
                    req.vend = 0x51000;
                    req.vaddr = 0x50000;
                    req.prot = rwp;
                    req.write_fault = false;
                    KURD_t rk = ummu_faultin_page(&req, nullptr);
                    check(success_kurd(rk), "cowC: read borrow on writable VMA success");
                    check_u64(host_fake_as_pte_count(), 1, "cowC: borrowed PTE mapped");
                    pgaccess got{};
                    check(host_fake_as_get_prot(0x50000 >> 12, &got) &&
                              got.is_readable == 1 && got.is_writeable == 0,
                          "cowC: borrowed PTE forced read-only");
                    chunk* alias = find_chunk_unlocked(&pf->host, 0);
                    check(alias && alias->state() == ummu::chunk_state::borrowed &&
                              alias->map_count == 1 && alias->pin_count == 0,
                          "cowC: alias mapped map_count=1");
                    check_u64(src0->borrow_count, 1, "cowC: source borrow 1");
                    check_u64((uint64_t)g_host_fpa_frames_outstanding,
                              (uint64_t)fpa0,
                              "cowC: borrow allocates no private frame");
                    uint64_t old_ppn = 0;
                    check(host_fake_as_get_ppn(0x50000 >> 12, &old_ppn) &&
                              old_ppn == (src0->real_address >> 12),
                          "cowC: borrowed PTE points to source frame");

                    const uint64_t dis0 = g_host_fake_as_disable_calls;
                    const uint64_t inv0 = g_host_fake_as_invalidate_calls;
                    const uint64_t en0 = g_host_fake_as_enable_pages;
                    req.write_fault = true;
                    KURD_t wk = ummu_faultin_page(&req, nullptr);
                    check(success_kurd(wk), "cowC: present write CoW success");
                    check_u64(g_host_fake_as_disable_calls, dis0 + 1,
                              "cowC: old PTE disabled once");
                    check_u64(g_host_fake_as_invalidate_calls, inv0 + 1,
                              "cowC: TLB invalidated once");
                    check_u64(g_host_fake_as_invalidate_pages, 1,
                              "cowC: invalidated 1 page");
                    check_u64(host_fake_as_pte_count(), 1,
                              "cowC: still 1 PTE after replacement");
                    check(host_fake_as_get_prot(0x50000 >> 12, &got) &&
                              got.is_readable == 1 && got.is_writeable == 1,
                          "cowC: new PTE is writable");
                    chunk* owned = find_chunk_unlocked(&pf->host, 0);
                    check(owned && owned != alias &&
                              owned->state() == ummu::chunk_state::resident &&
                              owned->map_count == 1 && owned->pin_count == 0,
                          "cowC: owned chunk map_count=1 (no double count)");
                    uint64_t new_ppn = 0;
                    check(host_fake_as_get_ppn(0x50000 >> 12, &new_ppn) &&
                              owned && new_ppn == (owned->real_address >> 12) &&
                              new_ppn != old_ppn,
                          "cowC: PTE replaced to private frame");
                    check(owned && verify_pattern(frame_va(owned->real_address), 0, 0x33),
                          "cowC: owned content copied");
                    check_u64(src0->borrow_count, 0,
                              "cowC: source borrow_count released");
                    check_u64(src0->map_count, 0,
                              "cowC: source map_count untouched");
                    check_u64((uint64_t)g_tmpfs_frames, (uint64_t)tmpfs0,
                              "cowC: source frame kept alive");
                    check_u64((uint64_t)g_host_fpa_frames_outstanding,
                              (uint64_t)(fpa0 + 1),
                              "cowC: exactly 1 private frame");
                    check(verify_pattern(frame_va(src0->real_address), 0, 0x33),
                          "cowC: source content unchanged");
                    /* 再次写不再 CoW：不产生新 FPA/不重复 disable */
                    frame_va_mut(owned->real_address)[1] = 0x55;
                    KURD_t wk2 = ummu_faultin_page(&req, nullptr);
                    check(success_kurd(wk2), "cowC: second write fault reuses owned");
                    check_u64(g_host_fake_as_disable_calls, dis0 + 1,
                              "cowC: second write does not disable again");
                    check_u64((uint64_t)g_host_fpa_frames_outstanding,
                              (uint64_t)(fpa0 + 1),
                              "cowC: second write allocates no new frame");
                    check_u64(g_host_fake_as_enable_pages, en0 + 1,
                              "cowC: only one enable page change total");
                    (void)got;

                    ummu_unmap_result ur{};
                    (void)ummu_interval_unmap_range(host_fake_as_ptr(), iv,
                                                    iv->vbase, iv->vend, &ur);
                    KURD_t ub{};
                    (void)ummu_unbind_all(iv, ub);
                    KURD_t dk{};
                    (void)ummu_interval_destroy(iv, dk);
                }
            }
            release_pf(pf, "cowC: release pf");
            vfs_file_put(fd);
            check(vfs_unlink(view, nullptr, "/cow_c") == 0, "cowC: unlink");
            check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
                      "cowC: frame freed");
        }
    }
}

/* ── C. partial 尾页 / 非驻留源 / 越 EOF / 坏源回滚 ── */
static void test_boundaries_and_rollback(vfs_view_t* view)
{
    const int fpa0 = g_host_fpa_frames_outstanding;

    /* C1: partial 尾页直接写 fault：头 100B 复制、尾零、源不变 */
    {
        long fd_l = make_tmpfs_file(view, "/cow_part", 0, 100, 0x44);
        check(fd_l > 0, "cowP: create 100B file");
        if (fd_l > 0) {
            file_t* fd = reinterpret_cast<file_t*>(fd_l);
            inode_t* src = fd->f_inode;
            chunk* src0 = find_chunk_unlocked(&src->host, 0);
            const int tmpfs0 = g_tmpfs_frames;
            private_file_t* pf = make_pf(src, 0, 100, kPage, "cowP: create pf");
            if (pf) {
                KURD_t k{};
                process_vm_table vm{};
                vm.address_space = host_fake_as_ptr();
                pgaccess rwp = rw_prot();
                ummu_interval_t* iv = ummu_interval_create(0x60000, 1, rwp, k);
                if (iv) {
                    iv->owner_slot = &vm;
                    KURD_t bk{};
                    (void)ummu_bind(iv, &pf->host, 0x60000, kPage, 0, bk);
                    host_fake_as_reset();
                    ummu_faultin_req req{};
                    req.as = host_fake_as_ptr();
                    req.host = &pf->host;
                    req.vbase = 0x60000;
                    req.bytes = kPage;
                    req.host_off = 0;
                    req.vend = 0x61000;
                    req.vaddr = 0x60000;
                    req.prot = rwp;
                    req.write_fault = true;
                    KURD_t fk = ummu_faultin_page(&req, nullptr);
                    check(success_kurd(fk), "cowP: partial write fault success");
                    chunk* owned = find_chunk_unlocked(&pf->host, 0);
                    check(owned && owned->state() == ummu::chunk_state::resident,
                          "cowP: partial page owned RESIDENT");
                    if (owned) {
                        const uint8_t* va = frame_va(owned->real_address);
                        bool head = true;
                        for (unsigned i = 0; i < 100; ++i) {
                            if (va[i] != static_cast<uint8_t>((0xA0u + i + 0x44u) & 0xffu))
                                head = false;
                        }
                        bool tail = true;
                        for (unsigned i = 100; i < kPage; ++i)
                            if (va[i] != 0) tail = false;
                        check(head, "cowP: partial head matches source");
                        check(tail, "cowP: partial tail zero-filled");
                    }
                    check_u64((uint64_t)g_tmpfs_frames, (uint64_t)tmpfs0,
                              "cowP: source frame count unchanged");
                    check(src0 != nullptr, "cowP: source still present");
                    if (src0) {
                        const uint8_t* sv = frame_va(src0->real_address);
                        bool src_head = true;
                        for (unsigned i = 0; i < 100; ++i) {
                            if (sv[i] != static_cast<uint8_t>((0xA0u + i + 0x44u) & 0xffu))
                                src_head = false;
                        }
                        check(src_head, "cowP: source head unchanged");
                    }
                    ummu_unmap_result ur{};
                    (void)ummu_interval_unmap_range(host_fake_as_ptr(), iv,
                                                    iv->vbase, iv->vend, &ur);
                    KURD_t ub{};
                    (void)ummu_unbind_all(iv, ub);
                    KURD_t dk{};
                    (void)ummu_interval_destroy(iv, dk);
                }
            }
            release_pf(pf, "cowP: release pf");
            vfs_file_put(fd);
            check(vfs_unlink(view, nullptr, "/cow_part") == 0, "cowP: unlink");
            check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
                      "cowP: frame freed");
        }
    }

    /* C2: 非驻留源页：写 fault 私有播种零页，不回填源页 */
    {
        long fd_l = make_tmpfs_file(view, "/cow_sparse", 1, 0, 0x55);
        check(fd_l > 0, "cowS: create file");
        if (fd_l > 0) {
            file_t* fd = reinterpret_cast<file_t*>(fd_l);
            inode_t* src = fd->f_inode;
            chunk* src0 = find_chunk_unlocked(&src->host, 0);
            check(vfs_truncate(view, nullptr, "/cow_sparse", 2 * kPage) == 0,
                  "cowS: grow sparse to 2 pages");
            check(find_chunk_unlocked(&src->host, kPage) == nullptr,
                  "cowS: page1 source nonresident");
            private_file_t* pf = make_pf(src, 0, 2 * kPage, 2 * kPage,
                                         "cowS: create pf");
            if (pf) {
                process_vm_table vm{};
                vm.address_space = host_fake_as_ptr();
                KURD_t k{};
                pgaccess rwp = rw_prot();
                ummu_interval_t* iv = ummu_interval_create(0x68000, 2, rwp, k);
                if (iv) {
                    iv->owner_slot = &vm;
                    KURD_t bk{};
                    (void)ummu_bind(iv, &pf->host, 0x68000, 2 * kPage, 0, bk);
                    host_fake_as_reset();
                    ummu_faultin_req req{};
                    req.as = host_fake_as_ptr();
                    req.host = &pf->host;
                    req.vbase = 0x68000;
                    req.bytes = 2 * kPage;
                    req.host_off = 0;
                    req.vend = 0x6a000;
                    req.vaddr = 0x69000;
                    req.prot = rwp;
                    req.write_fault = true;
                    KURD_t fk = ummu_faultin_page(&req, nullptr);
                    check(success_kurd(fk), "cowS: sparse write fault success");
                    chunk* owned = find_chunk_unlocked(&pf->host, kPage);
                    check(owned && owned->state() == ummu::chunk_state::resident,
                          "cowS: sparse page seeded private RESIDENT");
                    if (owned) {
                        bool zero = true;
                        const uint8_t* va = frame_va(owned->real_address);
                        for (unsigned i = 0; i < kPage; ++i)
                            if (va[i] != 0) zero = false;
                        check(zero, "cowS: sparse page zero-filled");
                    }
                    check(find_chunk_unlocked(&src->host, kPage) == nullptr,
                          "cowS: does not backfill source page cache");
                    check(src0 && verify_pattern(frame_va(src0->real_address), 0, 0x55),
                          "cowS: source page0 unchanged");
                    ummu_unmap_result ur{};
                    (void)ummu_interval_unmap_range(host_fake_as_ptr(), iv,
                                                    iv->vbase, iv->vend, &ur);
                    KURD_t ub{};
                    (void)ummu_unbind_all(iv, ub);
                    KURD_t dk{};
                    (void)ummu_interval_destroy(iv, dk);
                }
            }
            release_pf(pf, "cowS: release pf");
            vfs_file_put(fd);
            check(vfs_unlink(view, nullptr, "/cow_sparse") == 0, "cowS: unlink");
            check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
                      "cowS: frame freed");
        }
    }

    /* C3: 越 EOF / 空文件写 fault 失败不分配；坏源 alias 失败回滚保留 alias */
    {
        long fd_l = make_tmpfs_file(view, "/cow_eof", 0, 0, 0x66);
        check(fd_l > 0, "cowE: create empty file");
        if (fd_l > 0) {
            file_t* fd = reinterpret_cast<file_t*>(fd_l);
            inode_t* src = fd->f_inode;
            private_file_t* pf = make_pf(src, 0, 0, kPage, "cowE: create empty pf");
            if (pf) {
                const int fpa_before = g_host_fpa_frames_outstanding;
                KURD_t ek{};
                chunk* bad = pf->host.ops->chunk_cow_break(&pf->host, 0, &ek);
                check(bad == nullptr && error_kurd(ek),
                      "cowE: write beyond EOF rejected");
                check_u64((uint64_t)g_host_fpa_frames_outstanding,
                          (uint64_t)fpa_before,
                          "cowE: rejected write allocates no frame");
                release_pf(pf, "cowE: release empty pf");
            }
            vfs_file_put(fd);
            check(vfs_unlink(view, nullptr, "/cow_eof") == 0, "cowE: unlink");
        }
    }
    {
        long fd_l = make_tmpfs_file(view, "/cow_bad", 1, 0, 0x77);
        check(fd_l > 0, "cowBad: create file");
        if (fd_l > 0) {
            file_t* fd = reinterpret_cast<file_t*>(fd_l);
            inode_t* src = fd->f_inode;
            chunk* src0 = find_chunk_unlocked(&src->host, 0);
            private_file_t* pf = make_pf(src, 0, kPage, kPage, "cowBad: create pf");
            if (pf && src0) {
                chunk* alias = load_ro(pf, 0);
                check(alias && alias->state() == ummu::chunk_state::borrowed,
                      "cowBad: alias created");
                if (alias) drop_pin(pf, alias);
                {
                    spinlock_interrupt_about_guard sg(src->host.lock);
                    src0->set_state(ummu::chunk_state::faulting);
                }
                const int fpa_before = g_host_fpa_frames_outstanding;
                const uint64_t free_before = g_host_fpa_free_calls;
                KURD_t bk{};
                chunk* bad = pf->host.ops->chunk_cow_break(&pf->host, 0, &bk);
                check(bad == nullptr && error_kurd(bk),
                      "cowBad: bad source alias rejected");
                check_u64((uint64_t)g_host_fpa_frames_outstanding,
                          (uint64_t)fpa_before,
                          "cowBad: failure allocates no frame/no leak");
                check_u64(g_host_fpa_free_calls, free_before,
                          "cowBad: failure frees no source frame");
                check(find_chunk_unlocked(&pf->host, 0) == alias &&
                          alias && alias->state() == ummu::chunk_state::borrowed,
                      "cowBad: alias record retained on failure");
                check_u64(src0->borrow_count, 1,
                          "cowBad: source borrow_count retained on failure");
                {
                    spinlock_interrupt_about_guard sg(src->host.lock);
                    src0->set_state(ummu::chunk_state::resident);
                }
                KURD_t okk{};
                chunk* owned = pf->host.ops->chunk_cow_break(&pf->host, 0, &okk);
                check(owned && owned->state() == ummu::chunk_state::resident &&
                          success_kurd(okk),
                      "cowBad: retry succeeds after source restored");
                if (owned) drop_pin(pf, owned);
                release_pf(pf, "cowBad: release pf");
                check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
                          "cowBad: no frame leak at end");
            }
            vfs_file_put(fd);
            check(vfs_unlink(view, nullptr, "/cow_bad") == 0, "cowBad: unlink");
        }
    }
}

/* ── D. ummu_ensure_page(for_write=true) 分派（user_mem 写路径核心）── */
static void test_ensure_page_dispatch(vfs_view_t* view)
{
    const int fpa0 = g_host_fpa_frames_outstanding;
    long fd_l = make_tmpfs_file(view, "/cow_um", 1, 0, 0x88);
    check(fd_l > 0, "cowUM: create file");
    if (fd_l <= 0) return;
    file_t* fd = reinterpret_cast<file_t*>(fd_l);
    inode_t* src = fd->f_inode;
    chunk* src0 = find_chunk_unlocked(&src->host, 0);
    private_file_t* pf = make_pf(src, 0, kPage, kPage, "cowUM: create pf");
    if (pf && src0) {
        process_vm_table vm{};
        vm.address_space = host_fake_as_ptr();
        KURD_t k{};
        pgaccess rwp = rw_prot();
        ummu_interval_t* iv = ummu_interval_create(0x80000, 1, rwp, k);
        check(iv != nullptr, "cowUM: interval create");
        if (iv) {
            iv->owner_slot = &vm;
            iv->fault = dummy_fault;
            check(vm.insert_interval(*iv), "cowUM: insert interval");
            KURD_t bk{};
            check(success_kurd(ummu_bind(iv, &pf->host, 0x80000, kPage, 0, bk)),
                  "cowUM: bind");
            host_fake_as_reset();

            process p{};
            p.vm = &vm;
            p.as = host_fake_as_ptr();

            /* 1) 缺 PTE 写：ensure_page(for_write=true) 直接播种 owned 可写页 */
            KURD_t ek = ummu_ensure_page(&p, 0x80000, true);
            check(success_kurd(ek), "cowUM: ensure_page write missing PTE");
            check_u64(host_fake_as_pte_count(), 1, "cowUM: PTE created");
            pgaccess got{};
            check(host_fake_as_get_prot(0x80000 >> 12, &got) &&
                      got.is_writeable == 1,
                  "cowUM: PTE writable after ensure");
            chunk* owned = find_chunk_unlocked(&pf->host, 0);
            check(owned && owned->state() == ummu::chunk_state::resident &&
                      owned->map_count == 1,
                  "cowUM: owned chunk map_count 1");
            check(owned && verify_pattern(frame_va(owned->real_address), 0, 0x88),
                  "cowUM: content seeded from source");
            check(verify_pattern(frame_va(src0->real_address), 0, 0x88),
                  "cowUM: source unchanged");

            /* 2) 只读借用 present PTE：ensure_page(for_write=true) 触发 CoW 替换 */
            host_fake_as_reset();
            /* 先撤 owned 记录，重新走借用：释放 pf 重建更干净。 */
            ummu_unmap_result ur{};
            (void)ummu_interval_unmap_range(host_fake_as_ptr(), iv,
                                            iv->vbase, iv->vend, &ur);
            check(vm.erase_interval(*iv), "cowUM: erase old interval");
            KURD_t ub{};
            (void)ummu_unbind_all(iv, ub);
            KURD_t dk{};
            (void)ummu_interval_destroy(iv, dk);
            release_pf(pf, "cowUM: release pf1");
            pf = make_pf(src, 0, kPage, kPage, "cowUM: create pf2");
            if (pf) {
                KURD_t k2{};
                iv = ummu_interval_create(0x81000, 1, rwp, k2);
                iv->owner_slot = &vm;
                iv->fault = dummy_fault;
                check(vm.insert_interval(*iv), "cowUM: insert interval2");
                KURD_t bk2{};
                check(success_kurd(ummu_bind(iv, &pf->host, 0x81000, kPage, 0, bk2)),
                      "cowUM: bind2");
                host_fake_as_reset();
                /* 读方向 ensure -> RO 借用 alias */
                KURD_t rk = ummu_ensure_page(&p, 0x81000, false);
                check(success_kurd(rk), "cowUM: ensure read borrow success");
                check(host_fake_as_get_prot(0x81000 >> 12, &got) &&
                          got.is_readable == 1 && got.is_writeable == 0,
                      "cowUM: read ensure maps RO borrowed PTE");
                chunk* alias = find_chunk_unlocked(&pf->host, 0);
                check(alias && alias->state() == ummu::chunk_state::borrowed && alias->map_count == 1,
                      "cowUM: borrowed alias mapped");
                const uint64_t dis0 = g_host_fake_as_disable_calls;
                KURD_t wk = ummu_ensure_page(&p, 0x81000, true);
                check(success_kurd(wk), "cowUM: ensure write on borrowed RO success");
                check_u64(g_host_fake_as_disable_calls, dis0 + 1,
                          "cowUM: old RO PTE replaced");
                check(host_fake_as_get_prot(0x81000 >> 12, &got) &&
                          got.is_writeable == 1,
                      "cowUM: PTE writable after CoW");
                chunk* owned2 = find_chunk_unlocked(&pf->host, 0);
                check(owned2 && owned2 != alias &&
                          owned2->state() == ummu::chunk_state::resident &&
                          owned2->map_count == 1,
                      "cowUM: owned chunk after write ensure");
                check_u64(src0->borrow_count, 0,
                          "cowUM: borrow_count released");
                check(verify_pattern(frame_va(src0->real_address), 0, 0x88),
                      "cowUM: source unchanged after ensure CoW");

                ummu_unmap_result ur2{};
                (void)ummu_interval_unmap_range(host_fake_as_ptr(), iv,
                                                iv->vbase, iv->vend, &ur2);
                check(vm.erase_interval(*iv), "cowUM: erase interval2");
                KURD_t ub2{};
                (void)ummu_unbind_all(iv, ub2);
                KURD_t dk2{};
                (void)ummu_interval_destroy(iv, dk2);
                release_pf(pf, "cowUM: release pf2");
            }
        }
    }
    vfs_file_put(fd);
    check(vfs_unlink(view, nullptr, "/cow_um") == 0, "cowUM: unlink");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
              "cowUM: no frame leak");
}

/* ── E. 竞争复核：两线程同时写同一借用页只生成一个 owned 帧 ── */
static void test_cow_race(vfs_view_t* view)
{
    const int fpa0 = g_host_fpa_frames_outstanding;
    long fd_l = make_tmpfs_file(view, "/cow_race", 1, 0, 0x99);
    check(fd_l > 0, "cowR: create file");
    if (fd_l <= 0) return;
    file_t* fd = reinterpret_cast<file_t*>(fd_l);
    inode_t* src = fd->f_inode;
    chunk* src0 = find_chunk_unlocked(&src->host, 0);
    const int tmpfs0 = g_tmpfs_frames;
    check(src0 && src0->state() == ummu::chunk_state::resident, "cowR: source resident");

    for (int iter = 0; iter < 4; ++iter) {
        private_file_t* pf = make_pf(src, 0, kPage, kPage, "cowR: create pf");
        if (!pf || !src0) break;
        chunk* alias = load_ro(pf, 0);
        check(alias && alias->state() == ummu::chunk_state::borrowed, "cowR: alias");
        if (alias) drop_pin(pf, alias);
        check_u64(src0->borrow_count, 1, "cowR: borrow 1 before race");

        std::atomic<int> ready{0};
        chunk* res[2] = { nullptr, nullptr };
        KURD_t res_k[2]{};
        auto worker = [&](int idx) {
            ready.fetch_add(1, std::memory_order_release);
            while (ready.load(std::memory_order_acquire) < 2) {
                asm volatile("pause" ::: "memory");
            }
            res[idx] = pf->host.ops->chunk_cow_break(&pf->host, 0, &res_k[idx]);
        };
        std::thread t0(worker, 0);
        std::thread t1(worker, 1);
        t0.join();
        t1.join();

        check(res[0] != nullptr && success_kurd(res_k[0]), "cowR: t0 success");
        check(res[1] != nullptr && success_kurd(res_k[1]), "cowR: t1 success");
        check(res[0] != nullptr && res[0] == res[1],
              "cowR: both reuse one owned winner");
        chunk* owned = find_chunk_unlocked(&pf->host, 0);
        check(owned != nullptr && owned == res[0] &&
                  owned->state() == ummu::chunk_state::resident,
              "cowR: tree holds single owned chunk");
        check(owned && owned->pin_count == 2,
              "cowR: both caller pins returned on winner");
        check(owned && verify_pattern(frame_va(owned->real_address), 0, 0x99),
              "cowR: content correct after race");
        check_u64(src0->borrow_count, 0, "cowR: borrow released once");
        check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)(fpa0 + 1),
                  "cowR: race allocates/frees to single private frame");
        check_u64((uint64_t)g_tmpfs_frames, (uint64_t)tmpfs0,
                  "cowR: source frames untouched");
        if (res[0]) drop_pin(pf, res[0]);
        if (res[1]) drop_pin(pf, res[1]);
        check(owned && owned->pin_count == 0, "cowR: pins consumed");
        release_pf(pf, "cowR: release pf");
        check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
                  "cowR: frame freed each iteration");
    }
    vfs_file_put(fd);
    check(vfs_unlink(view, nullptr, "/cow_race") == 0, "cowR: unlink");
    check_u64((uint64_t)g_tmpfs_frames, 0, "cowR: source frames freed");
}

int main()
{
    {
        KURD_t ik{};
        (void)ummu_init(ik);
        (void)ummu_tree_registry_init(64, ik);
    }

    vfs_view_t* view = vfs_view_create();
    if (view) {
        vfsmount_t* root = nullptr;
        tmpfs_mount_opts_t opts{ 512, 64 };
        if (vfs_mount_tmpfs(view, "/", &opts, &root) == 0 && root) {
            const int fpa0 = g_host_fpa_frames_outstanding;
            superblock_t* sb = root->mnt_sb;

            test_cow_break_basic(view);
            test_write_fault_pte_replace(view);
            test_boundaries_and_rollback(view);
            test_ensure_page_dispatch(view);
            test_cow_race(view);

            check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa0,
                      "s3b: no FPA frame leak at end");
            check_u64((uint64_t)g_tmpfs_frames, 0,
                      "s3b: no tmpfs frame leak at end");
            sb->s_root->d_inode->i_nlink = 0;
            check(vfs_umount(view, root) == 0, "s3b: umount /");
        }
        vfs_view_put(view);
    }

    std::printf("pass=%d fail=%d\n", g_pass, g_fail);
    if (g_fail == 0) {
        std::printf("##S3B_HOST_PASS##\n");
        return 0;
    }
    return 1;
}
