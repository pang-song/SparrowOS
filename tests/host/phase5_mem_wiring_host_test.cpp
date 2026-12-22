// phase5_mem_wiring_host_test.cpp — 0.2.3 阶段5 宿主 mem_wiring + 换出/换入验收
//
// 覆盖：
//   · 各宿主 mem_wiring 槽（pure/private/inode/bdev）存在且按 reclaim_policy 动作；
//   · 碎片化多 interval swap 夹具（swap_fragmented_fixture.h）贯穿所有 swap
//     换出/换入：逻辑槽映射、跨 interval/硬件分段 I/O、槽归还；
//   · pure_mem 未映射 + 映射页（fake AS/rmap）unmap-first：拆 PTE → 同步
//     TLB 失效（fake invalidate）→ swapout → SWAPPED → 被动换入数据一致；
//   · tmpfs / private owned swapout→swapin 数据一致、槽/帧对账；
//   · writeback_drop：bdev clean drop（映射页 unmap-first）、dirty sync+drop、
//     失败保留 kDirty 不丢帧、策略隔离（同 CONTENT_INODE class tmpfs vs 合成
//     writeback_drop host）；
//   · R2 等待/唤醒：SWAPPED、FAULTING、kOnDma（resident/swapped）page_wait
//     序数法等待后重查；swapin I/O 失败返回 -EIO、保持 SWAPPED/槽并唤醒；
//   · BORROWED 别名跳过 + 被借用源页最后尝试 + 换出前撤 alias PTE/TLB；
//     private 只读源 SWAPPED 回退私有播种（R2.5）；
//   · CLOCK 二次机会、PTE A/D 收割接线、零堆分配观测。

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
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <shared_mutex>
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

/* ── 宿主 krwlock / kmutex 桩 ── */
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

/* tmpfs 页数据面 OS 钩子：走共享 FPA 宿主桩，保证与 swap 引擎/frame 对账一致。 */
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
extern AddressSpace* host_fake_as_ptr();
extern void host_fake_as_reset();
extern uint64_t host_fake_as_pte_count();
extern void host_fake_as_set_pte_accessed(uint64_t vpn, bool accessed);
extern void host_fake_as_set_pte_dirty(uint64_t vpn, bool dirty);
extern bool host_fake_as_pte_accessed(uint64_t vpn);
extern bool host_fake_as_pte_dirty(uint64_t vpn);
extern uint64_t g_host_fake_as_disable_calls;
extern uint64_t g_host_fake_as_invalidate_calls;
extern uint64_t g_host_fake_as_invalidate_pages;
extern uint64_t g_host_fake_as_scan_ad_calls;
extern void (*g_host_fake_as_disable_hook)(uint64_t vpn, uint64_t npages);
extern uint64_t g_host_bq_pop_all_calls;
extern uint64_t g_host_bq_flush_pending_calls;
extern uint64_t g_host_block_if_equal_calls;
extern void (*g_host_block_if_equal_hook)(task_wait_queue* q,
                                          uint64_t* checker, uint64_t token);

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
        std::printf("##PHASE5_WIRING_FAIL## %s\n", what);
    }
}

void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) ++g_pass;
    else {
        ++g_fail;
        std::printf("##PHASE5_WIRING_FAIL## %s: got=%llu want=%llu\n", what,
                    (unsigned long long)got, (unsigned long long)want);
    }
}

void check_i64(int64_t got, int64_t want, const char* what)
{
    if (got == want) ++g_pass;
    else {
        ++g_fail;
        std::printf("##PHASE5_WIRING_FAIL## %s: got=%lld want=%lld\n", what,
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

bool verify_backing_disk_page(uint64_t disk_page, uint64_t in_page_off,
                              uint64_t bytes, uint8_t seed)
{
    const uint64_t off = disk_page * 4096ull + in_page_off;
    if (off > sizeof(g_disk_backing) || bytes > sizeof(g_disk_backing) - off)
        return false;
    const uint8_t* p = g_disk_backing + off;
    for (uint64_t i = 0; i < bytes; ++i) {
        const uint8_t want = static_cast<uint8_t>(
            seed ^ ((in_page_off + i) & 0xFFu) ^
            static_cast<uint8_t>((in_page_off + i) >> 8));
        if (p[i] != want) return false;
    }
    return true;
}

/* 碎片化 swap 环境：存储全部由 swap_fragmented_fixture 构造。 */
struct swap_env {
    kblk_test::gated_fake_disk disk;
    kblk::block_device dev;
    swap_storage_t* st = nullptr;
    bool ok = false;
};

bool swap_env_init(swap_env& e, uint32_t pool = 32)
{
    std::memset(g_disk_backing, 0, sizeof(g_disk_backing));
    e.disk.cap = 2048; /* 256 个 4K 页 @ lbs=512 */
    e.disk.lim = kblk::limits{};
    e.disk.lim.logical_block_size = 512;
    e.disk.lim.max_hw_bytes = 8192; /* 2 个 4K 页/bio，order3 需 4 段 */
    e.disk.lim.dma_alignment = 4096;
    e.disk.lim.max_inflight = 16;
    e.disk.backing = g_disk_backing;
    e.disk.backing_bytes = sizeof(g_disk_backing);
    e.disk.open_gate();
    e.disk.reset_stats();
    if (e.disk.open_window(e.dev, 0, 2048, "swapfrag") != kblk::status::ok)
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

bool bind_host(binding_env* be, content_host_t* h, uint64_t vbase,
               uint64_t npages, uint64_t host_off, bool write = true)
{
    host_fake_as_reset();
    be->vm.address_space = host_fake_as_ptr();
    if (ummu_interval_create(vbase, npages, make_prot(write), &be->iv) != 0 ||
        be->iv == nullptr) {
        return false;
    }
    be->iv->owner_slot = &be->vm;
    return ummu_bind(be->iv, h, vbase, npages * kPage, host_off) == 0;
}

void unbind_host(binding_env* be)
{
    if (be->iv != nullptr) {
        (void)ummu_unbind_all(be->iv);
        (void)ummu_interval_destroy(be->iv);
        be->iv = nullptr;
    }
}

/* ── 1) pure_mem：未映射 + 映射页 swapout/swapin、unmap-first、零分配 ── */
void test_pure_unmapped_and_mapped()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    host_fake_as_reset();
    ummu_anon_max_order_set(0);

    /* A. 未映射页：swapout → SWAPPED → load 被动换入数据一致 + 零分配。 */
    {
        swap_env se;
        check(swap_env_init(se), "pure: swap env fragmented init");
        if (!se.ok) return;
        check_u64(se.st->total_slots(), swap_frag_fixture::total_pages(),
                  "pure: fragmented total slots");
        check_u64(se.st->free_slots(), swap_frag_fixture::total_pages() - 1,
                  "pure: slot0 header reserved");

        content_host_t* h = nullptr;
        check(ummu_host_zero_create(kPage, &h) == 0 && h != nullptr,
              "pure: host create");
        check(h->ops->mem_wiring != nullptr, "pure: mem_wiring slot set");
        if (h == nullptr) { swap_env_cleanup(se); return; }

        chunk* c = nullptr;
        check(load_pinned(h, 0, &c), "pure: initial load");
        if (c == nullptr) { ummu_host_put(h); swap_env_cleanup(se); return; }
        fill_pattern(c->real_address, kPage, 0x21);
        ummu_chunk_put(h, c, 0);
        check_u64(g_host_fpa_frames_outstanding, frames0 + 1,
                  "pure: one frame resident");
        clear_accessed(h, 0);

        content_mem_wiring_result res{};
        const uint64_t heap0 = g_heap_allocs.load(std::memory_order_relaxed);
        const int wrc = h->ops->mem_wiring(h, 1, &res);
        const uint64_t heap1 = g_heap_allocs.load(std::memory_order_relaxed);
        check(wrc == 0, "pure: unmapped swapout mem_wiring rc0");
        check_u64(heap1, heap0, "pure: unmapped swapout zero heap alloc");
        check_u64(res.reclaimed_pages, 1, "pure: unmapped reclaimed 1");
        check_u64(res.scanned_chunks, 1, "pure: unmapped scanned 1");
        check(c->state() == ummu::chunk_state::swapped,
              "pure: unmapped chunk SWAPPED");
        check_u64(c->map_count, 0, "pure: unmapped map_count 0");
        check_u64(g_host_fpa_frames_outstanding, frames0,
                  "pure: original frame freed on swapout");
        check_u64(se.st->swapped_chunks(), 1, "pure: storage swapped_chunks 1");
        const uint8_t area = swap_decode_area(c->real_address);
        const uint64_t slot = swap_decode_base_slot(c->real_address);
        check_u64(area, se.st->area_id(), "pure: slot area id");
        uint64_t disk_page = 0;
        check(swap_frag_fixture::slot_to_disk_page(slot, &disk_page),
              "pure: fragmented slot mapping");
        check(disk_page != 0 || slot == 0, "pure: usable slot >=1");
        check(verify_backing_disk_page(disk_page, 0, kPage, 0x21),
              "pure: swapout data written to fragmented backing page");
        check_u64(se.st->free_slots(), swap_frag_fixture::total_pages() - 2,
                  "pure: slot reserved after swapout");

        /* 第二次 mem_wiring 对 SWAPPED 页无候选（scanned=0）。 */
        content_mem_wiring_result res2{};
        check(h->ops->mem_wiring(h, 1, &res2) == 0 &&
                  res2.reclaimed_pages == 0,
              "pure: swapped page skipped by mem_wiring");

        /* 被动换入：load 命中 SWAPPED → 引擎 swapin_async/wait → RESIDENT。 */
        chunk* c2 = nullptr;
        check(load_pinned(h, 0, &c2), "pure: load triggers passive swapin");
        check(c2 == c && c2->state() == ummu::chunk_state::resident &&
                  c2->real_address != 0,
              "pure: chunk RESIDENT after swapin");
        check(verify_pattern(c2->real_address, kPage, 0x21),
              "pure: swapin data integrity");
        check_u64(se.st->swapped_chunks(), 0,
                  "pure: storage swapped_chunks back 0");
        check_u64(se.st->free_slots(), swap_frag_fixture::total_pages() - 1,
                  "pure: slot returned on swapin complete");
        check_u64(se.st->swap_in_pages(), 1, "pure: swap_in_pages 1");
        check(c2->has_flag(ummu::chunk_flags::kAccessed),
              "pure: swapin commit marks kAccessed");
        ummu_chunk_put(h, c2, 0);

        ummu_host_put(h);
        swap_env_cleanup(se);
    }

    /* B. 映射页（fake AS/rmap binding）：unmap-first + 同步 TLB + swapout。 */
    {
        swap_env se;
        check(swap_env_init(se), "mapped: swap env init");
        if (!se.ok) return;
        content_host_t* h = nullptr;
        check(ummu_host_zero_create(kPage, &h) == 0 && h != nullptr,
              "mapped: host create");
        if (h == nullptr) { swap_env_cleanup(se); return; }
        binding_env be{};
        const uint64_t vbase = 0x40000;
        check(bind_host(&be, h, vbase, 1, 0),
              "mapped: bind host to fake AS rmap");

        ummu_faultin_req req{};
        req.as = host_fake_as_ptr();
        req.host = h;
        req.vbase = vbase;
        req.bytes = kPage;
        req.host_off = 0;
        req.vend = vbase + kPage;
        req.vaddr = vbase;
        req.prot = make_prot();
        req.write_fault = false;
        check(ummu_faultin_page(&req, nullptr) == 0,
              "mapped: faultin maps PTE");
        check_u64(host_fake_as_pte_count(), 1, "mapped: one present PTE");
        chunk* c = find_chunk(h, 0);
        check(c != nullptr && c->map_count == 1, "mapped: map_count 1");
        if (c == nullptr) { unbind_host(&be); ummu_host_put(h); swap_env_cleanup(se); return; }
        fill_pattern(c->real_address, kPage, 0x37);
        clear_accessed(h, 0);
        /* 置 PTE A 位：mem_wiring 选 victim 前应收割 A（置 kAccessed → 二次机会）。 */
        host_fake_as_set_pte_accessed(vbase >> 12, true);
        const uint64_t scan0 = g_host_fake_as_scan_ad_calls;

        content_mem_wiring_result res_clock{};
        check(h->ops->mem_wiring(h, 1, &res_clock) == 0,
              "mapped: CLOCK first pass harvests PTE.A");
        check_u64(res_clock.reclaimed_pages, 0,
                  "mapped: PTE.A gives second chance (not reclaimed yet)");
        check(!c->has_flag(ummu::chunk_flags::kAccessed),
              "mapped: CLOCK consumed harvested kAccessed, skip this pass");
        check(g_host_fake_as_scan_ad_calls > scan0,
              "mapped: scan_clear_pte_ad called before victim select");
        check(!host_fake_as_pte_accessed(vbase >> 12),
              "mapped: PTE.A cleared by harvest");

        /* 第二轮真实回收映射页。观察 disable 时 chunk 仍 RESIDENT（未先翻
         * SWAPPED）、invalidate 被调、且整段回收零堆分配。 */
        const uint64_t dis0 = g_host_fake_as_disable_calls;
        const uint64_t inv0 = g_host_fake_as_invalidate_calls;
        content_mem_wiring_result res_sw{};
        const uint64_t heap0 = g_heap_allocs.load(std::memory_order_relaxed);
        const int src = h->ops->mem_wiring(h, 1, &res_sw);
        const uint64_t heap1 = g_heap_allocs.load(std::memory_order_relaxed);
        check(src == 0, "mapped: mapped-page swapout rc0");
        check_u64(heap1, heap0, "mapped: mapped-page swapout zero heap alloc");
        check_u64(res_sw.reclaimed_pages, 1,
                  "mapped: map_count>0 page reclaimed (not skipped)");
        check_u64(g_host_fake_as_disable_calls - dis0, 1,
                  "mapped: unmap-first disabled PTE");
        check(g_host_fake_as_invalidate_calls > inv0 &&
                  g_host_fake_as_invalidate_pages >= 1,
              "mapped: synchronous TLB invalidate called");
        check(c->state() == ummu::chunk_state::swapped,
              "mapped: chunk SWAPPED after commit");
        check_u64(c->map_count, 0, "mapped: map_count converged 0");
        check_u64(host_fake_as_pte_count(), 0, "mapped: PTE removed");
        check_u64(g_host_fpa_frames_outstanding, frames0,
                  "mapped: frame freed after unmap-first+swapout");

        /* 再 fault：SWAPPED → 换入 + 重装 PTE，数据一致。 */
        check(ummu_faultin_page(&req, nullptr) == 0,
              "mapped: refault swaps in and maps");
        check_u64(host_fake_as_pte_count(), 1, "mapped: PTE restored");
        c = find_chunk(h, 0);
        check(c != nullptr && c->state() == ummu::chunk_state::resident &&
                  c->map_count == 1,
              "mapped: chunk RESIDENT mapped after refault");
        check(c != nullptr && verify_pattern(c->real_address, kPage, 0x37),
              "mapped: swapin data integrity after mapped reclaim");

        unbind_host(&be);
        ummu_host_put(h);
        swap_env_cleanup(se);
    }

    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "pure/mapped: FPA balanced");
}

/* ── 2) tmpfs swapout→swapin 数据一致 + 策略/回收字段 ── */
void test_tmpfs_swapout_swapin()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    host_fake_as_reset();
    swap_env se;
    check(swap_env_init(se), "tmpfs: swap env init");
    if (!se.ok) return;

    vfs_view_t* view = vfs_view_create();
    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 256, 64 };
    check(view != nullptr && vfs_mount_tmpfs(view, "/", &opts, &root) == 0,
          "tmpfs: mount");
    if (view == nullptr || root == nullptr) { swap_env_cleanup(se); return; }
    inode_t* root_ino = root->mnt_sb->s_root->d_inode;

    file_t* f = nullptr;
    check(vfs_open(view, {nullptr, "/tf"}, {O_CREAT | O_RDWR, 0644}, &f) == 0 &&
              f != nullptr,
          "tmpfs: create /tf");
    if (f == nullptr) { vfs_view_put(view); swap_env_cleanup(se); return; }
    inode_t* ino = f->f_inode;
    check(ino->tree.reclaim_policy == CONTENT_RECLAIM_SWAPOUT,
          "tmpfs: reclaim_policy swapout");
    check(ino->host.ops->mem_wiring != nullptr, "tmpfs: mem_wiring slot set");

    uint8_t wbuf[4096];
    for (uint64_t i = 0; i < sizeof wbuf; ++i)
        wbuf[i] = static_cast<uint8_t>(0x5A ^ (i & 0xFF));
    check(tmpfs_pages_write(ino, 0, wbuf, sizeof wbuf) ==
              static_cast<int64_t>(sizeof wbuf),
          "tmpfs: write page 0");
    clear_accessed(&ino->host, 0);

    content_mem_wiring_result res{};
    check(ino->host.ops->mem_wiring(&ino->host, 1, &res) == 0,
          "tmpfs: mem_wiring swapout rc0");
    check_u64(res.reclaimed_pages, 1, "tmpfs: reclaimed 1 page");
    chunk* swc = find_chunk(&ino->host, 0);
    check(swc != nullptr && swc->state() == ummu::chunk_state::swapped,
          "tmpfs: chunk SWAPPED");
    check_u64(g_host_fpa_frames_outstanding, frames0,
              "tmpfs: tmpfs frame freed by swapout");
    check_u64(se.st->swapped_chunks(), 1, "tmpfs: storage sees swapped chunk");

    uint8_t rbuf[4096] = {};
    check(tmpfs_pages_read(ino, 0, rbuf, sizeof rbuf) ==
              static_cast<int64_t>(sizeof rbuf),
          "tmpfs: read SWAPPED triggers swapin");
    check(std::memcmp(rbuf, wbuf, sizeof wbuf) == 0,
          "tmpfs: swapout→swapin data integrity");
    swc = find_chunk(&ino->host, 0);
    check(swc != nullptr && swc->state() == ummu::chunk_state::resident,
          "tmpfs: chunk RESIDENT after swapin");
    check_u64(se.st->swapped_chunks(), 0, "tmpfs: storage swapped_chunks 0");
    check_u64(se.st->swap_in_pages(), 1, "tmpfs: swap_in_pages 1");

    /* 截断释放换入后的页，再清理 VFS。 */
    check(vfs_truncate(view, nullptr, "/tf", 0) == 0, "tmpfs: truncate 0");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "tmpfs: frames balanced after truncate");
    vfs_file_put(f);
    check(vfs_unlink(view, nullptr, "/tf") == 0, "tmpfs: unlink");
    root_ino->i_nlink = 0;
    check(vfs_umount(view, root) == 0, "tmpfs: umount");
    vfs_view_put(view);
    swap_env_cleanup(se);
}

/* ── 3) private owned swapout/swapin + BORROWED alias 跳过/源页最后回收 ── */
void test_private_and_borrowed_source()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    host_fake_as_reset();
    swap_env se;
    check(swap_env_init(se), "priv: swap env init");
    if (!se.ok) return;

    vfs_view_t* view = vfs_view_create();
    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 256, 64 };
    check(view != nullptr && vfs_mount_tmpfs(view, "/", &opts, &root) == 0,
          "priv: mount tmpfs");
    if (view == nullptr || root == nullptr) { swap_env_cleanup(se); return; }
    inode_t* root_ino = root->mnt_sb->s_root->d_inode;

    file_t* f = nullptr;
    check(vfs_open(view, {nullptr, "/src"}, {O_CREAT | O_RDWR, 0644}, &f) == 0 &&
              f != nullptr,
          "priv: create /src");
    if (f == nullptr) { vfs_view_put(view); swap_env_cleanup(se); return; }
    inode_t* src = f->f_inode;

    uint8_t p0[4096], p1[4096];
    for (uint64_t i = 0; i < 4096; ++i) {
        p0[i] = static_cast<uint8_t>(0x11 ^ (i & 0xFF));
        p1[i] = static_cast<uint8_t>(0x77 ^ ((i * 3) & 0xFF));
    }
    check(tmpfs_pages_write(src, 0, p0, 4096) == 4096,
          "priv: source write page0");
    check(tmpfs_pages_write(src, 4096, p1, 4096) == 4096,
          "priv: source write page1");
    /* 清零访问位，确保 CLOCK 第一轮直接可选。 */
    clear_accessed(&src->host, 0);
    clear_accessed(&src->host, 4096);

    /* A. 私有 owned 页 swapout→swapin 数据一致。 */
    {
        content_host_t* ph = nullptr;
        check(vfs_private_file_create(src, {0, 4096, 4096},
                                      PRIVATE_FILE_USER_MAP, &ph) == 0 &&
                  ph != nullptr,
              "priv: create private owned host");
        if (ph != nullptr) {
            check(content_host_tree(ph)->reclaim_policy ==
                      CONTENT_RECLAIM_SWAPOUT,
                  "priv: reclaim_policy swapout");
            check(ph->ops->mem_wiring != nullptr,
                  "priv: mem_wiring slot set");
            chunk* pc = nullptr;
            check(load_pinned(ph, 0, &pc) && pc != nullptr,
                  "priv: load owned page");
            if (pc != nullptr) {
                check(verify_pattern(pc->real_address, 4096, 0x11) ||
                          std::memcmp(reinterpret_cast<void*>(
                                          static_cast<uintptr_t>(
                                              PHYACC_VA(pc->real_address))),
                                      p0, 4096) == 0,
                      "priv: seeded data copied from source");
                fill_pattern(pc->real_address, 4096, 0x42);
                ummu_chunk_put(ph, pc, 0);
                clear_accessed(ph, 0);
                content_mem_wiring_result res{};
                check(ph->ops->mem_wiring(ph, 1, &res) == 0,
                      "priv: owned mem_wiring swapout rc0");
                check_u64(res.reclaimed_pages, 1,
                          "priv: owned page reclaimed");
                check(pc->state() == ummu::chunk_state::swapped,
                      "priv: owned chunk SWAPPED");
                chunk* pc2 = nullptr;
                check(load_pinned(ph, 0, &pc2) && pc2 == pc,
                      "priv: load owned swaps in");
                check(pc2 != nullptr &&
                          verify_pattern(pc2->real_address, 4096, 0x42),
                      "priv: private owned swapin data integrity");
                if (pc2) ummu_chunk_put(ph, pc2, 0);
            }
            ummu_host_put(ph);
        }
    }

    /* B. 借源页最后尝试 + alias 解除 + 源 SWAPPED 回退私有播种（R2.5）。 */
    {
        content_host_t* ph = nullptr;
        check(vfs_private_file_create(src, {0, 4096, 4096},
                                      PRIVATE_FILE_USER_MAP, &ph) == 0 &&
                  ph != nullptr,
              "borrow: create private host");
        if (ph == nullptr) { vfs_file_put(f); vfs_view_put(view); swap_env_cleanup(se); return; }
        binding_env be{};
        const uint64_t vbase = 0x60000;
        check(bind_host(&be, ph, vbase, 1, 0, /*write=*/false),
              "borrow: bind private host ro to fake AS");

        ummu_faultin_req req{};
        req.as = host_fake_as_ptr();
        req.host = ph;
        req.vbase = vbase;
        req.bytes = kPage;
        req.host_off = 0;
        req.vend = vbase + kPage;
        req.vaddr = vbase;
        req.prot = make_prot(false);
        req.write_fault = false;
        check(ummu_faultin_page(&req, nullptr) == 0,
              "borrow: RO fault creates BORROWED alias + PTE");
        chunk* alias = find_chunk(ph, 0);
        chunk* src0 = find_chunk(&src->host, 0);
        check(alias != nullptr && alias->state() == ummu::chunk_state::borrowed &&
                  alias->map_count == 1 && alias->real_address ==
                      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(src0)),
              "borrow: alias BORROWED mapped to source chunk");
        check(src0 != nullptr && src0->borrow_count == 1,
              "borrow: source borrow_count 1");
        check_u64(host_fake_as_pte_count(), 1, "borrow: alias PTE present");

        /* private host mem_wiring 只跳过 BORROWED 别名记录本身。 */
        content_mem_wiring_result pres{};
        check(ph->ops->mem_wiring(ph, 4, &pres) == 0 &&
                  pres.reclaimed_pages == 0,
              "borrow: private mem_wiring skips BORROWED alias");
        check(alias->state() == ummu::chunk_state::borrowed &&
                  alias->map_count == 1 && src0->borrow_count == 1,
              "borrow: alias untouched by private mem_wiring");

        /* 源树 budget=1：普通页 page1 先回收，被借用 page0 必须最后。 */
        clear_accessed(&src->host, 0);
        clear_accessed(&src->host, 4096);
        content_mem_wiring_result sres{};
        check(src->host.ops->mem_wiring(&src->host, 1, &sres) == 0,
              "borrow: source mem_wiring pass1 rc0");
        check_u64(sres.reclaimed_pages, 1,
                  "borrow: normal page reclaimed first");
        chunk* s1 = find_chunk(&src->host, 4096);
        check(s1 != nullptr && s1->state() == ummu::chunk_state::swapped,
              "borrow: source page1 SWAPPED first");
        check(src0->state() == ummu::chunk_state::resident &&
                  src0->borrow_count == 1 &&
                  alias->state() == ummu::chunk_state::borrowed &&
                  alias->map_count == 1 && host_fake_as_pte_count() == 1,
              "borrow: source page0 deferred while borrowed + alias PTE intact");

        /* 再一轮 budget=1：仅剩被借用源页 → 撤 alias（PTE/TLB + 删记录）→
         * borrow_count 归零 → 源页换出。 */
        const uint64_t inv0 = g_host_fake_as_invalidate_calls;
        content_mem_wiring_result sres2{};
        check(src->host.ops->mem_wiring(&src->host, 1, &sres2) == 0,
              "borrow: source mem_wiring pass2 rc0");
        check_u64(sres2.reclaimed_pages, 1,
                  "borrow: borrowed source reclaimed last");
        check(src0->state() == ummu::chunk_state::swapped &&
                  src0->borrow_count == 0,
              "borrow: source page0 SWAPPED after alias invalidation");
        check(find_chunk(ph, 0) == nullptr,
              "borrow: alias record removed by invalidate path");
        check_u64(host_fake_as_pte_count(), 0,
                  "borrow: alias PTE cleared before source swapout");
        check(g_host_fake_as_invalidate_calls > inv0,
              "borrow: alias TLB invalidate issued synchronously");

        /* private 重新读 page0：源 SWAPPED 不建 alias（R2.5），回退私有播种
         * read_kernel → 源 inode 被动换入已有页 → 数据一致。 */
        chunk* pc = nullptr;
        check(ph->ops->chunk_load_or_found_ro(ph, 0, &pc) == 0 &&
                  pc != nullptr,
              "borrow: private read after source swapout succeeds");
        if (pc != nullptr) {
            check(pc->state() == ummu::chunk_state::resident,
                  "borrow: private page owned RESIDENT");
            check(chunk_borrow_source(*pc) == nullptr,
                  "borrow: source SWAPPED did not rebuild BORROWED alias");
            const uint8_t* got = reinterpret_cast<const uint8_t*>(
                static_cast<uintptr_t>(PHYACC_VA(pc->real_address)));
            check(std::memcmp(got, p0, 4096) == 0,
                  "borrow: R2.5 fallback private seed data matches");
            ummu_chunk_put(ph, pc, 0);
        }
        check(src0->state() == ummu::chunk_state::resident,
              "borrow: source page0 swapped in by read_kernel");

        /* 清理剩余 SWAPPED page1：触发换入后截断。 */
        uint8_t tmp[16];
        check(tmpfs_pages_read(src, 4096, tmp, 1) == 1,
              "borrow: swapin source page1 for cleanup");
        check(std::memcmp(tmp, p1, 1) == 0, "borrow: source page1 data ok");

        unbind_host(&be);
        ummu_host_put(ph);
    }

    check(vfs_truncate(view, nullptr, "/src", 0) == 0, "priv: truncate src");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "priv/borrow: FPA balanced");
    vfs_file_put(f);
    check(vfs_unlink(view, nullptr, "/src") == 0, "priv: unlink src");
    root_ino->i_nlink = 0;
    check(vfs_umount(view, root) == 0, "priv: umount");
    vfs_view_put(view);
    swap_env_cleanup(se);
}

/* ── 4) R2 等待/唤醒：FAULTING、resident kOnDma、SWAPPED+kOnDma、失败唤醒 ── */
struct wait_hook_ctx {
    content_host_t* h = nullptr;
    chunk* c = nullptr;
    uint32_t gen = 0;
    int mode = 0; /* 1=clear latch, 2=clear faulting, 3=clear latch keep swapped */
    int calls = 0;
};

wait_hook_ctx g_wait_ctx;

void wait_hook(task_wait_queue*, uint64_t*, uint64_t)
{
    ++g_wait_ctx.calls;
    spinlock_interrupt_about_guard g(g_wait_ctx.h->lock);
    if (g_wait_ctx.c == nullptr) return;
    if (g_wait_ctx.mode == 1 || g_wait_ctx.mode == 3) {
        (void)chunk_dma_end(g_wait_ctx.c, g_wait_ctx.gen);
    } else if (g_wait_ctx.mode == 2) {
        g_wait_ctx.c->set_state(ummu::chunk_state::resident);
    }
}

void test_wait_states_and_swapin_failure()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    host_fake_as_reset();
    swap_env se;
    check(swap_env_init(se), "wait: swap env init");
    if (!se.ok) return;

    content_host_t* h = nullptr;
    check(ummu_host_zero_create(kPage, &h) == 0 && h != nullptr,
          "wait: host create");
    if (h == nullptr) { swap_env_cleanup(se); return; }
    chunk* c = nullptr;
    check(load_pinned(h, 0, &c), "wait: load chunk");
    if (c == nullptr) { ummu_host_put(h); swap_env_cleanup(se); return; }
    fill_pattern(c->real_address, kPage, 0x63);
    ummu_chunk_put(h, c, 0);

    /* A. FAULTING 等待：hook 把占位改为 RESIDENT，load 重查成功。 */
    {
        uint64_t fpa = c->real_address;
        {
            spinlock_interrupt_about_guard g(h->lock);
            c->real_address = fpa;
            c->set_state(ummu::chunk_state::faulting);
        }
        g_wait_ctx = wait_hook_ctx{};
        g_wait_ctx.h = h;
        g_wait_ctx.c = c;
        g_wait_ctx.mode = 2;
        g_host_block_if_equal_hook = wait_hook;
        const uint64_t bq0 = g_host_block_if_equal_calls;
        chunk* c2 = nullptr;
        check(load_pinned(h, 0, &c2), "wait: FAULTING waiter wakes then loads");
        check(c2 == c && c2->state() == ummu::chunk_state::resident,
              "wait: FAULTING resolved to RESIDENT");
        check_u64(g_host_block_if_equal_calls - bq0, 1,
                  "wait: block_if_equal called for FAULTING");
        check_u64(g_wait_ctx.calls, 1, "wait: FAULTING hook called once");
        g_host_block_if_equal_hook = nullptr;
        if (c2) ummu_chunk_put(h, c2, 0);
    }

    /* B. resident + kOnDma（换出/写回在途）等待后重查。 */
    {
        uint32_t gen = 0;
        {
            spinlock_interrupt_about_guard g(h->lock);
            check(chunk_dma_begin(c, ummu::chunk_state::resident, &gen),
                  "wait: latch resident on_dma");
        }
        g_wait_ctx = wait_hook_ctx{};
        g_wait_ctx.h = h;
        g_wait_ctx.c = c;
        g_wait_ctx.gen = gen;
        g_wait_ctx.mode = 1;
        g_host_block_if_equal_hook = wait_hook;
        const uint64_t bq0 = g_host_block_if_equal_calls;
        chunk* c2 = nullptr;
        check(load_pinned(h, 0, &c2), "wait: resident on_dma waiter loads");
        check(c2 == c && !c->has_flag(ummu::chunk_flags::kOnDma),
              "wait: resident on_dma cleared by waker");
        check_u64(g_host_block_if_equal_calls - bq0, 1,
                  "wait: block_if_equal called for resident on_dma");
        g_host_block_if_equal_hook = nullptr;
        if (c2) ummu_chunk_put(h, c2, 0);
    }

    /* C. SWAPPED 后 kOnDma（另一换入已 latch）：等待 latch 落地后重查并真正
     * 被动换入。先用 mem_wiring 换出。 */
    clear_accessed(h, 0);
    content_mem_wiring_result res{};
    check(h->ops->mem_wiring(h, 1, &res) == 0 && res.reclaimed_pages == 1,
          "wait: swapout prepare SWAPPED chunk");
    check(c->state() == ummu::chunk_state::swapped,
          "wait: prepare chunk SWAPPED");
    {
        uint32_t gen = 0;
        {
            spinlock_interrupt_about_guard g(h->lock);
            check(chunk_dma_begin(c, ummu::chunk_state::swapped, &gen),
                  "wait: latch swapped on_dma");
        }
        g_wait_ctx = wait_hook_ctx{};
        g_wait_ctx.h = h;
        g_wait_ctx.c = c;
        g_wait_ctx.gen = gen;
        g_wait_ctx.mode = 3; /* 只清 latch，保持 SWAPPED，让 helper 走真换入 */
        g_host_block_if_equal_hook = wait_hook;
        const uint64_t bq0 = g_host_block_if_equal_calls;
        chunk* c2 = nullptr;
        check(load_pinned(h, 0, &c2), "wait: swapped on_dma waiter then swapin");
        check_u64(g_host_block_if_equal_calls - bq0, 1,
                  "wait: block_if_equal called for swapped on_dma");
        check(c2 == c && c->state() == ummu::chunk_state::resident,
              "wait: swapped on_dma resolved by swapin");
        check(verify_pattern(c2->real_address, kPage, 0x63),
              "wait: swapped on_dma data intact");
        g_host_block_if_equal_hook = nullptr;
        if (c2) ummu_chunk_put(h, c2, 0);
    }

    /* D. swapin I/O 失败：返回 -EIO、保持 SWAPPED/槽、帧归还、失败唤醒。 */
    clear_accessed(h, 0);
    content_mem_wiring_result res3{};
    check(h->ops->mem_wiring(h, 1, &res3) == 0 && res3.reclaimed_pages == 1,
          "fail: prepare SWAPPED chunk");
    const uint64_t slot_before = c->real_address;
    const uint64_t free_before = se.st->free_slots();
    se.disk.reset_stats();
    se.disk.set_fail(0, kblk::status::io_error, 0x55);
    const uint64_t pop0 = g_host_bq_pop_all_calls;
    const uint64_t flush0 = g_host_bq_flush_pending_calls;
    chunk* cf = nullptr;
    const int frc = h->ops->chunk_load_or_found(h, 0, &cf);
    check_i64(frc, -EIO, "fail: swapin I/O error propagates -EIO");
    check(cf == nullptr, "fail: no pin on failed load");
    check(c->state() == ummu::chunk_state::swapped &&
              c->real_address == slot_before,
          "fail: chunk stays SWAPPED with slot encoding");
    check(!c->has_flag(ummu::chunk_flags::kOnDma) && c->pin_count == 0,
          "fail: latch cleared on failure");
    check_u64(se.st->free_slots(), free_before,
              "fail: slot retained for retry");
    check(g_host_bq_pop_all_calls > pop0 &&
              g_host_bq_flush_pending_calls > flush0,
          "fail: failure path wakes page_wait");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0),
              "fail: allocated swapin frame released");

    /* 清除注入重试成功。 */
    se.disk.reset_stats();
    chunk* c2 = nullptr;
    check(load_pinned(h, 0, &c2), "fail: retry swapin succeeds");
    check(c2 != nullptr && verify_pattern(c2->real_address, kPage, 0x63),
          "fail: retry data intact");
    if (c2) ummu_chunk_put(h, c2, 0);

    ummu_host_put(h);
    swap_env_cleanup(se);
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "wait/fail: FPA balanced");
}

/* ── 5) bdev writeback_drop：clean drop（含 unmap-first）、dirty sync+drop ── */
void test_bdev_writeback_drop()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    host_fake_as_reset();
    swap_env se;
    check(swap_env_init(se), "bdev: swap env init");
    if (!se.ok) return;

    /* bdev 窗口放在 gendisk 页 128..191（与 swap 碎片区间 0..83 不重叠）。 */
    const uint64_t bdev_start_lba = 128 * 8;
    const uint64_t bdev_lbas = 64 * 8;
    uint32_t rdev = 0;
    check(bdev_register_window(&se.disk, bdev_start_lba, bdev_lbas, "tbdev",
                               &rdev) == 0 && rdev != 0,
          "bdev: register window");
    inode_t* ino = nullptr;
    check(bdev_lookup_inode(rdev, &ino) == 0 && ino != nullptr,
          "bdev: lookup shared bdev inode");
    if (ino == nullptr) { swap_env_cleanup(se); return; }
    check(ino->tree.reclaim_policy == CONTENT_RECLAIM_WRITEBACK_DROP,
          "bdev: reclaim_policy writeback_drop");
    check(ino->host.ops->mem_wiring != nullptr, "bdev: mem_wiring slot set");

    /* 预置盘上数据；首次读建立 clean RESIDENT chunk。 */
    for (uint64_t i = 0; i < 4096; ++i)
        g_disk_backing[bdev_start_lba * 512ull + i] =
            static_cast<uint8_t>(0xA5 ^ (i & 0xFF));
    uint8_t buf[4096] = {};
    int64_t rd = bdev_read(ino, 0, buf, sizeof buf);
    check(rd == 4096 && buf[0] == static_cast<uint8_t>(0xA5),
          "bdev: initial read loads clean page");
    check_u64(g_host_fpa_frames_outstanding, frames0 + 1,
              "bdev: one resident frame");

    /* 映射 clean 页（fake AS binding）→ mem_wiring 必须 unmap-first 再 drop。 */
    binding_env be{};
    const uint64_t vbase = 0x90000;
    check(bind_host(&be, &ino->host, vbase, 1, 0, /*write=*/false),
          "bdev: bind read-only mapping");
    ummu_faultin_req req{};
    req.as = host_fake_as_ptr();
    req.host = &ino->host;
    req.vbase = vbase;
    req.bytes = kPage;
    req.host_off = 0;
    req.vend = vbase + kPage;
    req.vaddr = vbase;
    req.prot = make_prot(false);
    req.write_fault = false;
    check(ummu_faultin_page(&req, nullptr) == 0,
          "bdev: faultin maps clean bdev page");
    chunk* c = find_chunk(&ino->host, 0);
    check(c != nullptr && c->map_count == 1, "bdev: mapped chunk map_count 1");
    clear_accessed(&ino->host, 0);
    const uint64_t dis0 = g_host_fake_as_disable_calls;
    const uint64_t inv0 = g_host_fake_as_invalidate_calls;
    const uint64_t heap0 = g_heap_allocs.load(std::memory_order_relaxed);
    content_mem_wiring_result res{};
    const int crc = ino->host.ops->mem_wiring(&ino->host, 1, &res);
    const uint64_t heap1 = g_heap_allocs.load(std::memory_order_relaxed);
    check(crc == 0, "bdev: clean drop mem_wiring rc0");
    check_u64(heap1, heap0, "bdev: clean drop zero heap alloc");
    check_u64(res.reclaimed_pages, 1, "bdev: clean page dropped");
    check_u64(g_host_fake_as_disable_calls - dis0, 1,
              "bdev: mapped clean page unmap-first");
    check(g_host_fake_as_invalidate_calls > inv0,
          "bdev: bdev drop TLB invalidation");
    check(find_chunk(&ino->host, 0) == nullptr,
          "bdev: clean chunk erased from tree");
    check_u64(host_fake_as_pte_count(), 0, "bdev: mapped PTE cleared");
    check_u64(g_host_fpa_frames_outstanding, frames0,
              "bdev: clean drop frees frame");
    unbind_host(&be);

    /* 重读：chunk 不在，从块设备重新填充，数据一致。 */
    std::memset(buf, 0, sizeof buf);
    rd = bdev_read(ino, 0, buf, sizeof buf);
    check(rd == 4096 && buf[0] == static_cast<uint8_t>(0xA5) &&
              buf[4095] == static_cast<uint8_t>(0xA5 ^ 0xFF),
          "bdev: clean drop rereads disk data");

    /* dirty 页：写后 kDirty → mem_wiring sync 回写背衬 → drop。 */
    uint8_t wbuf[4096];
    for (uint64_t i = 0; i < sizeof wbuf; ++i)
        wbuf[i] = static_cast<uint8_t>(0x3C ^ (i & 0xFF));
    uint64_t wb_before = 0;
    {
        bdev_stats_t st{};
        bdev_get_stats(&st);
        wb_before = st.writeback_attempts;
    }
    check(bdev_write(ino, 0, wbuf, sizeof wbuf) == 4096,
          "bdev: dirty write");
    c = find_chunk(&ino->host, 0);
    check(c != nullptr && c->has_flag(ummu::chunk_flags::kDirty),
          "bdev: chunk marked dirty");
    clear_accessed(&ino->host, 0);
    content_mem_wiring_result dres{};
    check(ino->host.ops->mem_wiring(&ino->host, 1, &dres) == 0,
          "bdev: dirty mem_wiring rc0");
    check_u64(dres.reclaimed_pages, 1, "bdev: dirty page synced+dropped");
    check(find_chunk(&ino->host, 0) == nullptr,
          "bdev: dirty chunk erased after sync");
    check_u64(g_host_fpa_frames_outstanding, frames0,
              "bdev: dirty drop frees frame");
    bdev_stats_t st2{};
    bdev_get_stats(&st2);
    check(st2.writeback_attempts > wb_before,
          "bdev: reuse existing sync/writeback path");
    check(std::memcmp(g_disk_backing + bdev_start_lba * 512ull, wbuf, 4096) == 0,
          "bdev: dirty sync wrote new data to backing");
    std::memset(buf, 0, sizeof buf);
    check(bdev_read(ino, 0, buf, sizeof buf) == 4096 &&
              std::memcmp(buf, wbuf, 4096) == 0,
          "bdev: dirty sync+drop reread matches");

    /* 1 号 bdev clean drop 后，dirty 写失败保留 kDirty/帧（失败注入）。 */
    check(bdev_write(ino, 0, wbuf, sizeof wbuf) == 4096,
          "bdev: rewrite dirty for failure injection");
    clear_accessed(&ino->host, 0);
    se.disk.reset_stats();
    se.disk.set_fail(0, kblk::status::io_error, 0x77);
    content_mem_wiring_result fres{};
    const int frc = ino->host.ops->mem_wiring(&ino->host, 1, &fres);
    check(frc == -EIO, "bdev: dirty sync failure propagates -EIO");
    check_u64(fres.reclaimed_pages, 0, "bdev: failed sync reclaims 0");
    c = find_chunk(&ino->host, 0);
    check(c != nullptr && c->state() == ummu::chunk_state::resident &&
              c->has_flag(ummu::chunk_flags::kDirty) &&
              !c->has_flag(ummu::chunk_flags::kOnDma) && c->pin_count == 0,
          "bdev: sync failure keeps dirty RESIDENT frame");
    check_u64(g_host_fpa_frames_outstanding, frames0 + 1,
              "bdev: sync failure does not free frame");
    /* 清注入重试成功。 */
    se.disk.reset_stats();
    content_mem_wiring_result rres{};
    check(ino->host.ops->mem_wiring(&ino->host, 1, &rres) == 0 &&
              rres.reclaimed_pages == 1,
          "bdev: retry dirty sync+drop succeeds");
    check_u64(g_host_fpa_frames_outstanding, frames0,
              "bdev: retry frees frame");

    vfs_inode_put(ino);
    check(bdev_unregister(rdev) == 0, "bdev: unregister after drop");
    swap_env_cleanup(se);
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "bdev: FPA balanced");
}

/* ── 6) 策略隔离：同 CONTENT_INODE class，tmpfs(swapout) vs 合成 RavenFS policy ── */
struct synth_sync_ctx {
    int calls = 0;
    uint64_t last_off = 0;
};

synth_sync_ctx* g_synth_ctx = nullptr;

int synth_sync(content_host_t*, uint64_t off, chunk* c)
{
    (void)c;
    if (g_synth_ctx) {
        ++g_synth_ctx->calls;
        g_synth_ctx->last_off = off;
    }
    return 0;
}

int synth_mem_wiring(content_host_t* h, uint32_t budget,
                     content_mem_wiring_result* out)
{
    return ummu_host_mem_wiring_common(h, budget, out);
}

void test_policy_isolation()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    host_fake_as_reset();
    swap_env se;
    check(swap_env_init(se), "iso: swap env init");
    if (!se.ok) return;

    /* 合成 CONTENT_INODE + writeback_drop + sync：走 drop 而非 swapout。 */
    inode_t ino{};
    ino.host.klass = CONTENT_INODE;
    ino.host.page_state = page_state_t::user_file;
    ino.i_count = 1;
    ino.host.refcount = &ino.i_count;
    static const content_host_ops synth_ops = {
        .chunk_load_or_found = nullptr,
        .release = nullptr,
        .range_ok = nullptr,
        .range_page_ok = nullptr,
        .chunk_lookup_resident = nullptr,
        .chunk_load_or_found_ro = nullptr,
        .retire_borrowed = nullptr,
        .chunk_cow_break = nullptr,
        .borrow_map_commit = nullptr,
        .note_writable_map = nullptr,
        .sync = synth_sync,
        .evict = nullptr,
        .mem_wiring = synth_mem_wiring,
        .reclaim_unborrow = nullptr,
    };
    ino.host.ops = &synth_ops;
    ino.tree.klass = static_cast<uint8_t>(CONTENT_INODE);
    ino.tree.host = &ino.host;
    ino.tree.reclaim_policy = CONTENT_RECLAIM_WRITEBACK_DROP;

    phyaddr_t pa = 0;
    check(FreePagesAllocator::alloc(kPage, BUDDY_ALLOC_EXACT,
                                    page_state_t::user_file, &pa) == 0 &&
              pa != 0,
          "iso: alloc synth frame");
    chunk* c = new chunk{};
    c->real_address = pa;
    c->set_order(0);
    c->set_state(ummu::chunk_state::resident);
    c->add_flag(ummu::chunk_flags::kDirty);
    check(ino.tree.pages.insert(0, c), "iso: insert synth chunk");
    content_mem_wiring_result res{};
    synth_sync_ctx ctx{};
    g_synth_ctx = &ctx;
    check(synth_ops.mem_wiring(&ino.host, 1, &res) == 0,
          "iso: synthetic INODE writeback_drop mem_wiring rc0");
    check_u64(ctx.calls, 1, "iso: writeback_drop calls sync");
    check_u64(ctx.last_off, 0, "iso: sync offset 0");
    check_u64(res.reclaimed_pages, 1, "iso: synthetic dirty page dropped");
    check(ino.tree.pages.nr_entries() == 0,
          "iso: synthetic page removed (drop, not swap)");
    check_u64(se.st->swapped_chunks(), 0,
              "iso: writeback_drop used 0 swap slots");
    g_synth_ctx = nullptr;
    ino.tree.pages.clear();
    check_u64(g_host_fpa_frames_outstanding, frames0,
              "iso: synthetic frame freed");

    swap_env_cleanup(se);
}

/* ── 7) 碎片化多 interval + order3 跨段/硬件分段换出/换入 + CLOCK/AD ── */
void test_fragmented_order3_roundtrip()
{
    const int frames0 = g_host_fpa_frames_outstanding;
    host_fake_as_reset();
    swap_env se;
    check(swap_env_init(se, 32), "frag: swap env init");
    if (!se.ok) return;

    const uint64_t bytes = 8 * kPage;
    phyaddr_t pa = 0;
    check(FreePagesAllocator::alloc(bytes, BUDDY_ALLOC_EXACT,
                                    page_state_t::user_anonymous, &pa) == 0 &&
              pa != 0,
          "frag: alloc order3 frame");
    for (uint64_t p = 0; p < 8; ++p)
        fill_pattern(pa + p * kPage, kPage, static_cast<uint8_t>(0x10 + p));

    content_host_t* h = nullptr;
    check(ummu_host_zero_create(bytes, &h) == 0 && h != nullptr,
          "frag: pure host 8 pages");
    if (h == nullptr) { swap_env_cleanup(se); return; }
    chunk* c = new chunk{};
    c->real_address = pa;
    c->set_order(3);
    c->set_state(ummu::chunk_state::resident);
    {
        spinlock_interrupt_about_guard g(h->lock);
        check(content_host_tree(h)->pages.insert(0, c),
              "frag: insert order3 chunk at 0");
    }

    /* CLOCK 二次机会：先置 kAccessed，首轮只清位不回收。 */
    {
        spinlock_interrupt_about_guard g(h->lock);
        c->add_flag(ummu::chunk_flags::kAccessed);
    }
    content_mem_wiring_result pass0{};
    check(h->ops->mem_wiring(h, 8, &pass0) == 0 &&
              pass0.reclaimed_pages == 0,
          "frag: CLOCK second chance skips accessed order3 chunk");
    check(!c->has_flag(ummu::chunk_flags::kAccessed),
          "frag: CLOCK cleared kAccessed");

    content_mem_wiring_result res{};
    check(h->ops->mem_wiring(h, 8, &res) == 0, "frag: order3 swapout rc0");
    check_u64(res.reclaimed_pages, 8, "frag: order3 reclaimed 8 pages");
    check(c->state() == ummu::chunk_state::swapped,
          "frag: order3 chunk SWAPPED");
    check_u64(se.st->swapped_chunks(), 1,
          "frag: storage swapped_chunks 1");
    check_u64(se.st->free_slots(),
              swap_frag_fixture::total_pages() - 1 - 8,
              "frag: 8 consecutive slots reserved across fragmented intervals");
    const uint64_t base_slot = swap_decode_base_slot(c->real_address);
    check((base_slot & 7ull) == 0 && base_slot >= 1,
          "frag: order3 base_slot 8-aligned");
    /* 逐页在碎片化 backing 的 slot→disk page 处验证数据（多 interval/硬件分段）。 */
    bool backing_ok = true;
    for (uint64_t p = 0; p < 8; ++p) {
        uint64_t disk_page = 0;
        if (!swap_frag_fixture::slot_to_disk_page(base_slot + p, &disk_page) ||
            !verify_backing_disk_page(disk_page, 0, kPage,
                                      static_cast<uint8_t>(0x10 + p))) {
            backing_ok = false;
        }
    }
    check(backing_ok, "frag: order3 data mapped across fragmented intervals");

    /* 任意页缺页触发整块换入（数据 8 页全部一致），槽归还。 */
    chunk* c2 = nullptr;
    check(h->ops->chunk_load_or_found(h, 3 * kPage, &c2) == 0 && c2 == c,
          "frag: load page3 triggers order3 swapin");
    bool all_ok = true;
    for (uint64_t p = 0; p < 8; ++p) {
        if (!verify_pattern(c2->real_address + p * kPage, kPage,
                            static_cast<uint8_t>(0x10 + p))) {
            all_ok = false;
        }
    }
    check(all_ok, "frag: order3 swapin all 8 pages intact");
    check_u64(se.st->swapped_chunks(), 0, "frag: swapped_chunks 0 after swapin");
    check_u64(se.st->free_slots(), swap_frag_fixture::total_pages() - 1,
              "frag: 8 slots returned");
    check_u64(se.st->swap_in_pages(), 8, "frag: swap_in_pages 8");
    ummu_chunk_put(h, c2, 0);

    ummu_host_put(h); /* pure_mem_release frees order3 frame + chunk */
    swap_env_cleanup(se);
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(frames0), "frag: FPA balanced");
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

    test_pure_unmapped_and_mapped();
    test_tmpfs_swapout_swapin();
    test_private_and_borrowed_source();
    test_wait_states_and_swapin_failure();
    test_bdev_writeback_drop();
    test_policy_isolation();
    test_fragmented_order3_roundtrip();

    std::printf("##PHASE5_WIRING_HOST_RESULT## pass=%d fail=%d\n", g_pass,
                g_fail);
    return g_fail == 0 ? 0 : 1;
}
