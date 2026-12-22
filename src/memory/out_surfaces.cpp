#include "memory/kpoolmemmgr.h"
#include "memory/all_pages_arr.h"
#include "memory/AddresSpace.h"
#include "memory/FreePagesAllocator.h"
#include "memory/page_frame_state_mgr.h"
#include "memory/main_phyaddr_access_window.h"
#include "memory/pgtable_page.h"
#include "panic.h"
#include "boot/panic_v2.h"
#include "util/OS_utils.h"
#include "ktime.h"
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"
#include "arch/x86_64/Interrupt_system/Interrupt.h"
#include "arch/x86_64/cpuid_intel.h"
#include <cerrno>

// 远端 TLB 失效函数，实现在 KspacMapMgr_pagediretct_operate.cpp
extern "C" uint64_t remote_invalidate_seg(void* ptr);
#ifdef USER_MODE
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#endif

#ifdef USER_MODE
namespace {
int g_userspace_devmem_fd = -1;
struct userspace_direct_map_record_t {
    void* user_vbase;
    void* mmap_base;
    uint64_t mmap_len;
};
static constexpr uint32_t USERSPACE_DIRECT_MAP_MAX = 1024;
userspace_direct_map_record_t g_userspace_direct_maps[USERSPACE_DIRECT_MAP_MAX] = {};

int userspace_direct_map_record_add(void* user_vbase, void* mmap_base, uint64_t mmap_len)
{
    for (uint32_t i = 0; i < USERSPACE_DIRECT_MAP_MAX; ++i) {
        if (g_userspace_direct_maps[i].user_vbase == nullptr) {
            g_userspace_direct_maps[i].user_vbase = user_vbase;
            g_userspace_direct_maps[i].mmap_base = mmap_base;
            g_userspace_direct_maps[i].mmap_len = mmap_len;
            return 0;
        }
    }
    return -ENOSPC;
}

userspace_direct_map_record_t* userspace_direct_map_record_find(void* user_vbase)
{
    for (uint32_t i = 0; i < USERSPACE_DIRECT_MAP_MAX; ++i) {
        if (g_userspace_direct_maps[i].user_vbase == user_vbase) {
            return &g_userspace_direct_maps[i];
        }
    }
    return nullptr;
}

void userspace_direct_map_record_clear(userspace_direct_map_record_t* rec)
{
    if (!rec) return;
    rec->user_vbase = nullptr;
    rec->mmap_base = nullptr;
    rec->mmap_len = 0;
}
}
#endif

extern "C" int userspace_compatible_phymem_direct_map_enable()
{
#ifdef USER_MODE
    if (g_userspace_devmem_fd >= 0) return 0;
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) return -errno;
    g_userspace_devmem_fd = fd;
    return 0;
#else
    return -EOPNOTSUPP;
#endif
}

extern "C" int userspace_compatible_phymem_direct_map_disable()
{
#ifdef USER_MODE
    for (uint32_t i = 0; i < USERSPACE_DIRECT_MAP_MAX; ++i) {
        if (g_userspace_direct_maps[i].user_vbase != nullptr &&
            g_userspace_direct_maps[i].mmap_base != nullptr &&
            g_userspace_direct_maps[i].mmap_len != 0) {
            (void)munmap(g_userspace_direct_maps[i].mmap_base, g_userspace_direct_maps[i].mmap_len);
            userspace_direct_map_record_clear(&g_userspace_direct_maps[i]);
        }
    }
    if (g_userspace_devmem_fd >= 0) {
        (void)close(g_userspace_devmem_fd);
    }
    g_userspace_devmem_fd = -1;
    return 0;
#else
    return -EOPNOTSUPP;
#endif
}

extern "C" int Kspace_phyaddr_direct_map(vm_interval interval, const char* interval_name)
{
    if (!interval.is_kernel_address() || interval.npages == 0) {
        return -EINVAL;
    }

    interrupt_guard g;
    spinlock_interrupt_about_guard guard(kspace_pagetable_modify_lock);

    if (!kspace_vm_table->insert(true, true, interval, interval_name)) {
        return -ENOMEM;
    }
    int rc = KspacePageTable::enable_VMentry(interval);
    if (rc < 0) {
        (void)kspace_vm_table->remove(interval.vbase());
        return rc;
    }
    return 0;
}

extern "C" int Kspace_pinterval_alloc_and_map(vm_interval interval,
                                              vaddr_t* out_vbase,
                                              const char* interval_name)
{
    if (out_vbase == nullptr) return -EINVAL;
    *out_vbase = 0;
    if (interval.vpn != 0 || interval.ppn == 0 || interval.npages == 0) {
        return -EINVAL;
    }

    interrupt_guard g;
    spinlock_interrupt_about_guard guard(kspace_pagetable_modify_lock);

    vaddr_t vbase = kspace_vm_table->alloc_available_space(
        interval.byte_cnt(), interval.pbase() % 0x40000000);
    if (vbase == 0) {
        return -ENOMEM;
    }

    vm_interval mapped = {
        .vpn    = vbase >> 12,
        .ppn    = interval.ppn,
        .npages = interval.npages,
        .access = interval.access,
    };
    if (!kspace_vm_table->insert(true, true, mapped, interval_name)) {
        return -ENOMEM;
    }
    int rc = KspacePageTable::enable_VMentry(mapped);
    if (rc < 0) {
        (void)kspace_vm_table->remove(vbase);
        return rc;
    }
    *out_vbase = vbase;
    return 0;
}

extern "C" int Kspace_phyaddr_direct_unmap(vm_interval interval)
{
    if (!interval.is_kernel_address()) {
        return -EINVAL;
    }
    seg_to_pages_info_pakage_t pak{};
    {
        spinlock_interrupt_about_guard guard(kspace_pagetable_modify_lock);

        int result = kspace_vm_table->remove(interval.vbase());
        if (result != 0) {
            return -ENOENT;
        }
        int rc = KspacePageTable::disable_VMentry(interval, &pak);
        if (rc < 0)
            return rc;
    }

    return broadcast_invalidate_tlb(&pak);
}
// ── TLB 广播分块（v4 规范 R5）──────────────────────────────────
// 单个 entry 页数上限：超出则拆成多个子包逐包广播，
// 以界住 IPI handler（目标核 IF=0）内的单次执行时延。
static constexpr uint64_t TLB_BROADCAST_CHUNK_PAGES = 4096;

static uint64_t tlb_broadcast_chunk_count(const seg_to_pages_info_pakage_t* pak)
{
    uint64_t total = 0;
    for (int i = 0; i < 5; ++i) {
        const auto& e = pak->entryies[i];
        if (e.page_size_in_byte == 0 || e.num_of_pages == 0) continue;
        total += (e.num_of_pages + TLB_BROADCAST_CHUNK_PAGES - 1) / TLB_BROADCAST_CHUNK_PAGES;
    }
    return total;
}

// 取第 idx 个分块（entry-major 顺序），输出为「单 entry」子包
static bool tlb_broadcast_chunk_at(const seg_to_pages_info_pakage_t* pak, uint64_t idx,
                                   seg_to_pages_info_pakage_t* out)
{
    out->clear();
    out->congruence_level = pak->congruence_level;
    for (int i = 0; i < 5; ++i) {
        const auto& e = pak->entryies[i];
        if (e.page_size_in_byte == 0 || e.num_of_pages == 0) continue;
        uint64_t chunks = (e.num_of_pages + TLB_BROADCAST_CHUNK_PAGES - 1) / TLB_BROADCAST_CHUNK_PAGES;
        if (idx >= chunks) { idx -= chunks; continue; }
        uint64_t off = idx * TLB_BROADCAST_CHUNK_PAGES;
        uint64_t n   = e.num_of_pages - off;
        if (n > TLB_BROADCAST_CHUNK_PAGES) n = TLB_BROADCAST_CHUNK_PAGES;
        out->entryies[0].vbase             = e.vbase + off * e.page_size_in_byte;
        out->entryies[0].phybase           = e.phybase ? (e.phybase + off * e.page_size_in_byte) : 0;
        out->entryies[0].page_size_in_byte = e.page_size_in_byte;
        out->entryies[0].num_of_pages      = n;
        return true;
    }
    return false;
}

int broadcast_invalidate_tlb(seg_to_pages_info_pakage_t *pak)
{
    if (!pak)
        return 0;

    // 等待各核回写期间全程 IF=1：并行 shootdown 互不阻塞的前提（v4 规范 R2）。
    // 调用方可能仍处 IF=0，此处强制开出可中断等待窗口；出作用域按原 IF 还原。
    enable_interrupt_guard eg;

    uint32_t self  = fast_get_processor_id();
    uint32_t nproc = logical_processor_count;

    // DEADLINE 重标：轮内每次 returnable_ipi_send 最多阻塞 ~100ms（单次 RPC 超时），
    // 故总 deadline 必须显著 > 100ms，并随 nproc 伸缩（v4 规范 §5.3）。
    uint64_t deadline = ktime::get_microsecond_stamp()
                      + 500000ULL + (uint64_t)nproc * 1000ULL;

    // 大 packet 分块：界住单次 handler 在目标核（IF=0）上的执行时延（v4 规范 R5）。
    uint64_t nchunks = tlb_broadcast_chunk_count(pak);
    for (uint64_t c = 0; c < nchunks; ++c) {
        seg_to_pages_info_pakage_t sub;
        if (!tlb_broadcast_chunk_at(pak, c, &sub)) break;

        remote_invalidate_seg(&sub);            // 本核直调
        if (nproc <= 1) continue;

        uint8_t done_bitmap[512];
        ksetmem_8(done_bitmap, 0, sizeof(done_bitmap));
        done_bitmap[self / 8] |= (1 << (self % 8));
        uint32_t confirmed = 1;

        while (confirmed < nproc) {
            if (ktime::get_microsecond_stamp() >= deadline) {
                panic_v2(nullptr,
                    "broadcast_invalidate_tlb: deadline exceeded errno=%d (-ETIMEDOUT)",
                    -ETIMEDOUT);
            }

            bool made_progress = false;

            for (uint32_t pid = 0; pid < nproc; pid++) {
                uint32_t byte_idx = pid / 8;
                uint8_t  bit_mask = 1 << (pid % 8);
                if (done_bitmap[byte_idx] & bit_mask)
                    continue;

                ipi_package_t ipi;
                ipi.arg         = &sub;         // 本分块的在栈地址；RPC 返回即已确认消费
                ipi.func        = (uint64_t)remote_invalidate_seg;
                ipi.id          = pid;
                ipi.is_apicid   = false;
                ipi.is_returnable = true;

                __uint128_t result = returnable_ipi_send(&ipi);
                uint64_t ipi_status = (uint64_t)result;

                if (ipi_status == 1) {
                    done_bitmap[byte_idx] |= bit_mask;
                    confirmed++;
                    made_progress = true;
                }
                // lo64==2(BUSY)/3(超时)：本轮跳过，下一轮重臂 + 重 kick（v4 规范 R6）
            }

            if (!made_progress) {
                for (int i = 0; i < 8; i++)
                    asm volatile("pause");
            }
        }
    }

    return 0;
}
// ================================================================
// 页表页专用分配/释放轮子（声明见 memory/pgtable_page.h）
// ================================================================

// 诊断计数器：只服务 `meminfo` 的 MMU 段，不参与任何分配决策。
// early 阶段分配的页表页永驻（free 为 no-op），因此 free 只在真正归还时
// 递减 → 计数天然包含早期驻留页，语义是“本映像当前持有的页表页”。
static uint64_t g_pgtable_live = 0;

uint64_t pgtable_page_live_count()
{
    return __atomic_load_n(&g_pgtable_live, __ATOMIC_RELAXED);
}

int pgtable_page_alloc(buddy_alloc_params params, phyaddr_t* out_phyaddr)
{
    if (out_phyaddr == nullptr) return -EINVAL;
    *out_phyaddr = 0;
    constexpr uint64_t _4KB_SIZE = 0x1000;
#ifdef USER_MODE
    (void)params;
    void* p = mmap(nullptr, _4KB_SIZE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        return -ENOMEM;
    }
    __atomic_add_fetch(&g_pgtable_live, 1, __ATOMIC_RELAXED);
    *out_phyaddr = (phyaddr_t)p;
    return 0;
#else
    phyaddr_t p = 0;
    if (page_frame_state_mgr::early_alloc_open()) [[unlikely]] {
        // 早期：page_frame_state_mgr 直配（记账 kernel_pgtable，4KB 对齐）
        p = page_frame_state_mgr::early_alloc(1, 12, page_state_t::kernel_pgtable);
        if (p == 0) {
            return -ENOMEM;
        }
    } else {
        // 运行时（绝大多数，热路径）：FPA
        int rc = FreePagesAllocator::alloc(_4KB_SIZE, params,
                                           page_state_t::kernel_pgtable, &p);
        if (rc < 0 || p == 0)
            return rc < 0 ? rc : -ENOMEM;
    }
    // 整页清零（rep stosq，经主窗口）
    ksetmem_64((void*)PHYACC_VA(p), 0, _4KB_SIZE);
    __atomic_add_fetch(&g_pgtable_live, 1, __ATOMIC_RELAXED);
    *out_phyaddr = p;
    return 0;
#endif
}

int pgtable_page_free(phyaddr_t base)
{
    constexpr uint64_t _4KB_SIZE = 0x1000;
#ifdef USER_MODE
    if (munmap((void*)base, _4KB_SIZE) != 0) {
        return -errno;
    }
    __atomic_sub_fetch(&g_pgtable_live, 1, __ATOMIC_RELAXED);
    return 0;
#else
    if (page_frame_state_mgr::early_alloc_open()) [[unlikely]] {
        // early 阶段分配的页表页生命周期 = 内核，不可释放（no-op）
        // 计数随之只增不减：它们仍然是本映像持有的页表页。
        return 0;
    }
    int rc = FreePagesAllocator::free(base, _4KB_SIZE);
    if (rc == 0)
        __atomic_sub_fetch(&g_pgtable_live, 1, __ATOMIC_RELAXED);
    return rc;
#endif
}

int __wrapped_pgs_valloc(void** out_va, uint64_t _4kbpgscount, page_state_t TYPE,
                         uint8_t alignment_log2, const char* interval_name)
{
    if (out_va == nullptr) return -EINVAL;
    *out_va = nullptr;
#ifdef USER_MODE
    (void)TYPE;
    (void)alignment_log2;
    (void)interval_name;
    if (_4kbpgscount == 0) {
        return -EINVAL;
    }

    const uint64_t size = _4kbpgscount * 0x1000;
    void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        return (errno == ENOMEM) ? -ENOMEM : -EIO;
    }

    *out_va = p;
    return 0;
#else
    if (_4kbpgscount == 0) {
        return -EINVAL;
    }
    interrupt_guard g;
    phyaddr_t result = 0;
    buddy_alloc_params params = {
        .numa = 0,
        .try_lock_always_try = 0,
        .must_down_4gb = 0,
        .exact_alloc = 0,
        .align_log2 = alignment_log2
    };
    int rc = FreePagesAllocator::alloc(_4kbpgscount * 0x1000, params, TYPE, &result);
    if (rc < 0)
        return rc;
    if (result == 0)
        return -ENOMEM;

    spinlock_interrupt_about_guard guard(kspace_pagetable_modify_lock);
    vaddr_t vbase = kspace_vm_table->alloc_available_space(
        _4kbpgscount * 0x1000, result % 0x40000000);
    if (vbase == 0) {
        (void)FreePagesAllocator::free(result, _4kbpgscount * 0x1000);
        return -ENOMEM;
    }

    vm_interval interval = {
        .vpn    = vbase >> 12,
        .ppn    = result >> 12,
        .npages = _4kbpgscount,
        .access = KspacePageTable::PG_RW,
    };
    if (!kspace_vm_table->insert(true, true, interval, interval_name)) {
        (void)FreePagesAllocator::free(result, _4kbpgscount * 0x1000);
        return -ENOMEM;
    }

    rc = KspacePageTable::enable_VMentry(interval);
    if (rc < 0) {
        (void)kspace_vm_table->remove(vbase);
        (void)FreePagesAllocator::free(result, _4kbpgscount * 0x1000);
        return rc;
    }
    *out_va = reinterpret_cast<void*>(vbase);
    return 0;
#endif
}
// 栈分配：_4kbpgscount = 可用页数（不含 guard page）
// 返回 base —— **可用区低端**（4K 对齐），不是栈顶；新线程初始 rsp 由调用方
// 算成 base + 4K * pages - 64（见 kthread_init）。
// 布局（低→高）：
//   [base - 4K, base)                    — guard page（未映射，#PF not-present）
//   [base, base + 4K * _4kbpgscount)     — 可用栈空间（RSP 向下增长到 base）
//   base + 4K * _4kbpgscount - 64        — 初始 RSP
int stack_alloc(vaddr_t* out_base, uint64_t _4kbpgscount, const char* interval_name)
{
    if (out_base == nullptr) return -EINVAL;
    *out_base = 0;
    if (_4kbpgscount == 0) {
        return -EINVAL;
    }
#ifdef USER_MODE
    (void)interval_name;
    // 总页数 = 1 guard + _4kbpgscount 可用
    const uint64_t total_pages = _4kbpgscount + 1;
    void* raw = mmap(nullptr, total_pages * 0x1000,
                     PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) {
        return (errno == ENOMEM) ? -ENOMEM : -EIO;
    }

    // 最低页作为 guard page
    mmap(raw, 0x1000, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    // priv_stack_base = raw + 0x1000
    *out_base = reinterpret_cast<vaddr_t>(raw) + 0x1000;
    return 0;
#else
    interrupt_guard g;
    phyaddr_t phys_base = 0;
    buddy_alloc_params params = {
        .numa = 0,
        .try_lock_always_try = 0,
        .must_down_4gb = 0,
        .exact_alloc = 0,
        .align_log2 = 12
    };
    int rc = FreePagesAllocator::alloc(
        _4kbpgscount * 0x1000, params, page_state_t::kernel_pinned, &phys_base);
    if (rc < 0)
        return rc;
    if (phys_base == 0)
        return -ENOMEM;

    spinlock_interrupt_about_guard guard(kspace_pagetable_modify_lock);

    uint64_t total_virt_pages = _4kbpgscount + 1;
    vaddr_t vaddr = kspace_vm_table->alloc_available_space(
        total_virt_pages * 0x1000, phys_base % 0x40000000);
    if (vaddr == 0) {
        (void)FreePagesAllocator::free(phys_base, _4kbpgscount * 0x1000);
        return -ENOMEM;
    }

    vaddr_t base = vaddr + 0x1000;

    vm_interval map_interval = {
        .vpn    = base >> 12,
        .ppn    = phys_base >> 12,
        .npages = _4kbpgscount,
        .access = KspacePageTable::PG_RW,
    };
    // 台账登记整段（guard + 可用区）；guard 页不建映射，但 VA 必须先圈住，
    // 否则后续分配可能把别的区间塞进 guard。核心区间的 npages 用总页数。
    vm_interval ledger_interval = {
        .vpn    = vaddr >> 12,
        .ppn    = phys_base >> 12,
        .npages = total_virt_pages,
        .access = KspacePageTable::PG_RW,
    };
    if (!kspace_vm_table->insert(true, true, ledger_interval, interval_name)) {
        (void)FreePagesAllocator::free(phys_base, _4kbpgscount * 0x1000);
        return -ENOMEM;
    }

    rc = KspacePageTable::enable_VMentry(map_interval);
    if (rc < 0) {
        (void)kspace_vm_table->remove(vaddr);
        (void)FreePagesAllocator::free(phys_base, _4kbpgscount * 0x1000);
        return rc;
    }
    *out_base = base;
    return 0;
#endif
}

int __wrapped_pgs_vfree(void* vbase, uint64_t _4kbpgscount)
{
    if (vbase == nullptr || _4kbpgscount == 0) {
        return -EINVAL;
    }
#ifdef USER_MODE
    const uint64_t size = _4kbpgscount * 0x1000;
    if (munmap(vbase, size) != 0) {
        return -errno;
    }
    return 0;
#else
    phyaddr_t pbase = 0;
    int trans_rc = KspacePageTable::v_to_phyaddrtraslation((vaddr_t)vbase, pbase);
    if (trans_rc < 0)
        return trans_rc;

    vm_interval interval = {
        .vpn    = reinterpret_cast<vaddr_t>(vbase) >> 12,
        .ppn    = pbase >> 12,
        .npages = _4kbpgscount,
        .access = KspacePageTable::PG_RW
    };
    seg_to_pages_info_pakage_t pak{};
    int unmap_rc = 0;
    {
        spinlock_interrupt_about_guard guard(kspace_pagetable_modify_lock);
        int result = kspace_vm_table->remove((vaddr_t)vbase);
        if (result != 0) {
            unmap_rc = -ENOENT;
        } else {
            unmap_rc = KspacePageTable::disable_VMentry(interval, &pak);
        }
    }
    if (unmap_rc < 0)
        return unmap_rc;
    int tlb_rc = broadcast_invalidate_tlb(&pak);
    if (tlb_rc < 0)
        return tlb_rc;
    /* 撤销并等全部核 ACK 后才归还物理页：旧实现先 free 后拆映射，
     * 其他核若仍持有旧映射就会读到已被复用的帧（静默数据破坏）。 */
    const int free_rc = FreePagesAllocator::free(pbase, _4kbpgscount * 0x1000);
    return free_rc;
#endif
}
#ifdef KERNEL_MODE
int __wrapped_heap_alloc(uint64_t size, void** out, alloc_flags_t flags) {
    interrupt_guard g;
    return kpoolmemmgr_t::kalloc(size, out, flags);
}
void __wrapped_heap_free(void*addr){
    interrupt_guard g;
    kpoolmemmgr_t::kfree(addr);
}
int __wrapped_heap_realloc(void*addr, void** out, uint64_t size, alloc_flags_t flags) {
    interrupt_guard g;
    return kpoolmemmgr_t::realloc(addr, out, size, flags);
}
void* operator new(size_t size) {
    void* result = nullptr;
    int rc = __wrapped_heap_alloc(size, &result, default_flags);
    if(rc < 0 || result == nullptr){
        panic_v2(nullptr, "new operator failed rc=%d", rc);
    }
    return result;
}

void *operator new(size_t size, alloc_flags_t flags)
{
    void* result = nullptr;
    int rc = __wrapped_heap_alloc(size, &result, flags);
    if(rc < 0 || result == nullptr){
        panic_v2(nullptr, "new operator failed rc=%d", rc);
    }
    return result;
}
void *operator new[](size_t size)
{
    void* result = nullptr;
    // 必须走 wrapper：它负责在 kalloc 期间关中断。直调 kalloc 会让"持 hcb_lock
    // 且 IF=1"的窗口暴露给同核中断（NVMe CQ ISR 里会 kfree → 同一把锁 → 自死锁）。
    int rc = __wrapped_heap_alloc(size, &result, default_flags);
    if(rc < 0 || result == nullptr){
        panic_v2(nullptr, "new operator failed rc=%d", rc);
    }
    return result;
}

void *operator new[](size_t size, alloc_flags_t flags)
{
    void* result = nullptr;
    int rc = __wrapped_heap_alloc(size, &result, flags);
    if(rc < 0 || result == nullptr){
        panic_v2(nullptr, "new operator failed rc=%d", rc);
    }
    return result;
}

void operator delete(void* ptr) noexcept {
    __wrapped_heap_free(ptr);
}

// sized delete（`_ZdlPvm` / `_ZdaPvm`）绝不能留空。
//
// GCC 对**非平凡析构类型**的 `delete p` / `delete[] p` 会发出带 size 的版本
// （C++14 sized deallocation）。此前这两个是空实现，于是：
//   · `delete[] gendisks`（NVMe_gendisk 有虚析构）静默不释放整块数组，
//     每轮 `nvme offline → online` 泄漏 5,640 B（2026-11-07 CI 实测）；
//   · 全内核另有 22 处 sized scalar delete 同样不生效。
// kpool 的 kfree 只认指针，不需要 size，忽略即可。
void operator delete(void* ptr, size_t) noexcept {
    __wrapped_heap_free(ptr);
}

void operator delete[](void* ptr) noexcept {
    __wrapped_heap_free(ptr);
}

void operator delete[](void* ptr, size_t) noexcept {
    __wrapped_heap_free(ptr);
}

// 放置 new 操作符
void* operator new(size_t, void* ptr) noexcept {
    return ptr;
}

void* operator new[](size_t, void* ptr) noexcept {
    return ptr;
}

#endif
