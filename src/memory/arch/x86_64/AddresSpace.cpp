#include "memory/AddresSpace.h"
#include "memory/memory_base.h"
#include "memory/all_pages_arr.h"
#include "memory/kpoolmemmgr.h"
#include "memory/FreePagesAllocator.h"
#include "memory/phyaddr_accessor.h"    
#include "memory/main_phyaddr_access_window.h"
#include "memory/pgtable_page.h"
#include "linker_symbols.h"
#include "util/OS_utils.h"
#include "arch/x86_64/mem_init.h"
#include "log/printk.h"
#include <arch/x86_64/cpuid_intel.h>
#include "arch/x86_64/abi/GS_complex.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"
#include "arch/x86_64/Interrupt_system/fixed_interrupt_vectors.h"
#include "Scheduler/each_cpu_sched_cmplx.h"
#include "Scheduler/task.h"
#include "arch/x86_64/core_hardwares/serial_port.h"
#include "ktime.h"
#include "panic.h"
#include "boot/panic_v2.h"
extern uint32_t logical_processor_count;
extern vm_interval conjucnt_GSs;
AddressSpace*gKernelSpace;

/* ── 用户态 AS TLB shootdown 全局观测（seqlock + 写者叶锁） ──
 * 写者：tlb_invalidate_execute（线程态 IF=1，锁只包住字段发布，绝不跨 IPI）；
 * 读者：kshell tlbstat（snapshot 重试读，无撕裂）；reset 同写者锁清零。 */
namespace {
spinlock_cpp_t g_utlb_stats_lock;
uint32_t g_utlb_stats_seq = 0;             /* 偶=稳定，奇=写入中 */
uint64_t g_utlb_shootdown_total = 0;
uint64_t g_utlb_last_target_mask = 0;
uint64_t g_utlb_last_range_pages = 0;
uint64_t g_utlb_last_epoch = 0;

void utlb_stats_publish(uint64_t target_mask, uint64_t range_pages,
                        uint64_t epoch)
{
    spinlock_interrupt_about_guard g(g_utlb_stats_lock);
    const uint32_t seq = __atomic_load_n(&g_utlb_stats_seq, __ATOMIC_RELAXED);
    __atomic_store_n(&g_utlb_stats_seq, seq + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_add_fetch(&g_utlb_shootdown_total, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&g_utlb_last_target_mask, target_mask, __ATOMIC_RELAXED);
    __atomic_store_n(&g_utlb_last_range_pages, range_pages, __ATOMIC_RELAXED);
    __atomic_store_n(&g_utlb_last_epoch, epoch, __ATOMIC_RELAXED);
    __atomic_store_n(&g_utlb_stats_seq, seq + 2, __ATOMIC_RELEASE);
}
}  // namespace

void utlb_stats_snapshot(utlb_stats_snapshot_t* out)
{
    if (out == nullptr) return;
    __builtin_memset(out, 0, sizeof *out);
    uint32_t s1 = 0, s2 = 0;
    for (;;) {
        s1 = __atomic_load_n(&g_utlb_stats_seq, __ATOMIC_ACQUIRE);
        if (s1 & 1u) continue;
        out->shootdown_total =
            __atomic_load_n(&g_utlb_shootdown_total, __ATOMIC_RELAXED);
        out->last_target_mask =
            __atomic_load_n(&g_utlb_last_target_mask, __ATOMIC_RELAXED);
        out->last_range_pages =
            __atomic_load_n(&g_utlb_last_range_pages, __ATOMIC_RELAXED);
        out->last_epoch =
            __atomic_load_n(&g_utlb_last_epoch, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        s2 = __atomic_load_n(&g_utlb_stats_seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) break;
    }

    uint32_t ncpu = logical_processor_count;
    if (ncpu > MAX_PROCESSORS_COUNT) ncpu = MAX_PROCESSORS_COUNT;
    out->cpu_count = ncpu;
    for (uint32_t p = 0; p < ncpu; ++p) {
        const gs_complex_t* cx = reinterpret_cast<const gs_complex_t*>(
            conjucnt_GSs.vbase() + static_cast<uint64_t>(p) * GS_COMPLEX_STRIDE);
        out->ipi_handled[p] =
            __atomic_load_n(&cx->utlb_ipi_handled, __ATOMIC_RELAXED);
        out->ipi_miss[p] =
            __atomic_load_n(&cx->utlb_ipi_miss, __ATOMIC_RELAXED);
    }
}

void utlb_stats_reset()
{
    {
        spinlock_interrupt_about_guard g(g_utlb_stats_lock);
        const uint32_t seq =
            __atomic_load_n(&g_utlb_stats_seq, __ATOMIC_RELAXED);
        __atomic_store_n(&g_utlb_stats_seq, seq + 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_store_n(&g_utlb_shootdown_total, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_utlb_last_target_mask, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_utlb_last_range_pages, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_utlb_last_epoch, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_utlb_stats_seq, seq + 2, __ATOMIC_RELEASE);
    }
    uint32_t ncpu = logical_processor_count;
    if (ncpu > MAX_PROCESSORS_COUNT) ncpu = MAX_PROCESSORS_COUNT;
    for (uint32_t p = 0; p < ncpu; ++p) {
        gs_complex_t* cx = reinterpret_cast<gs_complex_t*>(
            conjucnt_GSs.vbase() + static_cast<uint64_t>(p) * GS_COMPLEX_STRIDE);
        __atomic_store_n(&cx->utlb_ipi_handled, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&cx->utlb_ipi_miss, 0, __ATOMIC_RELAXED);
    }
}
int AddressSpace::invalidate_tlb_of_VM_desc(kernel_vm_desc desc, tlb_invalidate_flags flags)
{
    seg_to_pages_info_pakage_t info_package;
    int stauts=vm_interval_to_pages_info(info_package,desc.core_map);
    if(stauts){
        return -EINVAL;
    }
    auto x64_invalidate_tlb=[flags](vaddr_t vaddr){
    if(flags.if_not_currunt_space){
        // 刷新其他地址空间的TLB（使用PCID和INVPCID指令）
        if(flags.if_hardware_addresspace_id_valid){
            // 使用INVPCID指令刷新指定PCID的TLB项
            // INVPCID type 0: 使单个PCID的单个地址无效
            struct {
                uint64_t pcid;
                uint64_t vaddr;
            } descriptor = {
                .pcid = flags.hardware_addresspace_id & 0xFFF,
                .vaddr = vaddr
            };
            
            asm volatile(
                "invpcid (%1), %0"
                : 
                : "r"(0ULL),  // type=0: INVPCID_TYPE_INDIV_ADDR
                  "r"(&descriptor)
                : "memory"
            );
        } else {
            // 如果没有指定有效的PCID，回退到普通的INVLPG
            asm volatile("invlpg (%0)" : : "r"(vaddr) : "memory");
        }
    } else {
        // 刷新当前地址空间的TLB
        asm volatile("invlpg (%0)" : : "r"(vaddr) : "memory");
    }
};
    for(int i=0;i<5;i++){
        switch(info_package.entryies[i].page_size_in_byte){
            case _4KB_SIZE:
            case _2MB_SIZE:
            case _1GB_SIZE:
            {
                seg_to_pages_info_pakage_t::pages_info_t& entry=info_package.entryies[i];
                for(uint64_t i=0;i<entry.num_of_pages;i++){
                    vaddr_t vaddr=entry.vbase+i*entry.page_size_in_byte;
                    x64_invalidate_tlb(vaddr);
                }
            }
            default:
            {
                return -EIO;
            }   
        }
    }
    return 0;
}
AddressSpace::AddressSpace()
{
}

void AddressSpace::add_ref()
{
    __atomic_add_fetch(&refcount, 1u, __ATOMIC_ACQ_REL);
}

uint32_t AddressSpace::put_ref()
{
    return __atomic_sub_fetch(&refcount, 1u, __ATOMIC_ACQ_REL);
}

uint32_t AddressSpace::ref_count()
{
    return __atomic_load_n(&refcount, __ATOMIC_ACQUIRE);
}

/* ── 0.2.3 阶段6 R1：AS 回收保活引用（单字原子；dying 后拒绝新引用）──
 * 保证「回收线程持有 AS 引用期间，teardown 不得 purge/delete AS，也不得
 * 提前 delete 它锚住的 process_vm_table」。teardown 在置 dying 并拆完
 * interval/rmap 后 drain as_reclaim_refs()==0（无锁让出），之后才销毁。 */
bool AddressSpace::as_try_get_reclaim()
{
    uint64_t s = __atomic_load_n(&reclaim_state, __ATOMIC_ACQUIRE);
    for (;;) {
        if ((s & kReclaimDyingBit) != 0) return false;
        if ((s & ~kReclaimDyingBit) == ~kReclaimDyingBit) return false;
        const uint64_t n = s + 1ull;
        if (__atomic_compare_exchange_n(&reclaim_state, &s, n, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return true;
        }
    }
}

void AddressSpace::as_put_reclaim()
{
    const uint64_t old = __atomic_sub_fetch(&reclaim_state, 1ull,
                                            __ATOMIC_ACQ_REL);
    (void)old;
}

void AddressSpace::as_begin_destroy()
{
    __atomic_fetch_or(&reclaim_state, kReclaimDyingBit, __ATOMIC_ACQ_REL);
}

uint32_t AddressSpace::as_reclaim_refs() const
{
    const uint64_t s = __atomic_load_n(&reclaim_state, __ATOMIC_ACQUIRE);
    return static_cast<uint32_t>(s & ~kReclaimDyingBit);
}

bool AddressSpace::as_reclaim_dying() const
{
    const uint64_t s = __atomic_load_n(&reclaim_state, __ATOMIC_ACQUIRE);
    return (s & kReclaimDyingBit) != 0;
}

// ─── TLB 存在性位图 CAS 操作 ────────────────────────────

bool AddressSpace::tlb_on_set()
{
    interrupt_guard irq_guard;
    uint32_t id = fast_get_processor_id();
    if (id >= MAX_PROCESSORS_COUNT) return false;
    uint32_t w = id / 64;
    uint64_t b = 1ULL << (id % 64);
    /* 恒用 seq_cst RMW：即使位已置 1 也保留全序语义（与 epoch 递增/
     * 快照配对；见 AddresSpace.h tlb_epoch 注释）。 */
    uint64_t old = __atomic_fetch_or(&tlb_holding_bitmap[w], b,
                                     __ATOMIC_SEQ_CST);
    return (old & b) == 0;
}

bool AddressSpace::tlb_on_clear()
{
    interrupt_guard irq_guard;
    uint32_t id = fast_get_processor_id();
    if (id >= MAX_PROCESSORS_COUNT) return false;
    uint32_t w = id / 64;
    uint64_t b = 1ULL << (id % 64);
    uint64_t old = __atomic_fetch_and(&tlb_holding_bitmap[w], ~b,
                                      __ATOMIC_SEQ_CST);
    return (old & b) != 0;
}

int AddressSpace::peek_low_half_va(vaddr_t vaddr, vm_peek_result_t* out)
{
    if (out == nullptr) return -EINVAL;
    *out = vm_peek_result_t{};
    if (pglv_4_or_5 != PAGE_TBALE_LV::LV_4) return -EOPNOTSUPP;
    if (vaddr >= PAGE_LV4_USERSPACE_SIZE) return -EINVAL;

    const uint16_t pml4_idx  = (uint16_t)((vaddr >> 39) & 0x1FF);
    const uint16_t pdpte_idx = (uint16_t)((vaddr >> 30) & 0x1FF);
    const uint16_t pde_idx   = (uint16_t)((vaddr >> 21) & 0x1FF);
    const uint16_t pte_idx   = (uint16_t)((vaddr >> 12) & 0x1FF);

    spinrwlock_interrupt_about_read_guard lock_guard(lock);

    const uint64_t win_lo = Kspace_phyaddr_access_window.pbase();
    const uint64_t win_bytes = Kspace_phyaddr_access_window.byte_cnt();
    auto safe_read = [&](uint64_t pa, uint64_t* raw_out) -> bool {
        if (main_window_vbase == 0 || win_bytes < 8 ||
            pa < win_lo || pa > win_lo + win_bytes - 8) {
            return false;
        }
        /* SHOULD-FIX-2：按既有 RAM 段表确认目标 4K 页落在可直读 RAM 段内；
         * 越界/MMIO/洞则不解引用，由调用方按坏页表项处理。 */
        if (!phys_range_is_dumpable_ram(pa & ~0xFFFull, 4096ull))
            return false;
        *raw_out = PHYACC_READU64(pa);
        return true;
    };

    uint64_t pml4_raw = 0;
    if (!safe_read(pml4_phybase +
                       (uint64_t)pml4_idx * sizeof(PageTableEntryUnion),
                   &pml4_raw)) {
        out->bad_table = 1;
        return 0;
    }
    out->pml4e = pml4_raw;
    out->have_pml4e = 1;
    if ((pml4_raw & PageTableEntry::P_MASK) == 0) return 0;

    const phyaddr_t pdpt_base = pml4_raw & PML4E::ADDR_MASK;
    uint64_t pdpte_raw = 0;
    if (!safe_read(pdpt_base +
                       (uint64_t)pdpte_idx * sizeof(PageTableEntryUnion),
                   &pdpte_raw)) {
        out->bad_table = 1;
        return 0;
    }
    out->pdpte = pdpte_raw;
    out->have_pdpte = 1;
    if ((pdpte_raw & PageTableEntry::P_MASK) == 0) return 0;
    if ((pdpte_raw & PDPTE::PS_MASK) != 0) {
        out->present = 1;
        out->large = 1;
        out->page_size_log2 = 30;
        out->paddr = (pdpte_raw & PDPTE::ADDR_1GB_MASK) |
                     (vaddr & ((1ull << 30) - 1ull));
        return 0;
    }

    const phyaddr_t pd_base = pdpte_raw & PDPTE::ADDR_PD_MASK;
    uint64_t pde_raw = 0;
    if (!safe_read(pd_base +
                       (uint64_t)pde_idx * sizeof(PageTableEntryUnion),
                   &pde_raw)) {
        out->bad_table = 1;
        return 0;
    }
    out->pde = pde_raw;
    out->have_pde = 1;
    if ((pde_raw & PageTableEntry::P_MASK) == 0) return 0;
    if ((pde_raw & PDE::PS_MASK) != 0) {
        out->present = 1;
        out->large = 1;
        out->page_size_log2 = 21;
        out->paddr = (pde_raw & PDE::ADDR_2MB_MASK) |
                     (vaddr & ((1ull << 21) - 1ull));
        return 0;
    }

    const phyaddr_t pt_base = pde_raw & PDE::ADDR_PT_MASK;
    uint64_t pte_raw = 0;
    if (!safe_read(pt_base +
                       (uint64_t)pte_idx * sizeof(PageTableEntryUnion),
                   &pte_raw)) {
        out->bad_table = 1;
        return 0;
    }
    out->pte = pte_raw;
    out->have_pte = 1;
    if ((pte_raw & PageTableEntry::P_MASK) == 0) return 0;

    out->present = 1;
    out->large = 0;
    out->page_size_log2 = 12;
    out->paddr = (pte_raw & PTE::ADDR_MASK) | (vaddr & 0xFFFull);
    return 0;
}

int AddressSpace::vaddr_to_paddr(vaddr_t vaddr, phyaddr_t* out_paddr)
{
    if (out_paddr == nullptr) return -EINVAL;
    *out_paddr = 0;
    uint16_t pml5_idx = (vaddr >> 48)&511;
    uint16_t pml4_idx = (vaddr >> 39)&511;
    uint16_t pdpte_idx = (vaddr >> 30)&511;
    uint16_t pde_idx = (vaddr >> 21)&511;
    uint16_t pte_idx = (vaddr >> 12)&511;
    spinrwlock_interrupt_about_read_guard lock_guard(lock);
    if(pglv_4_or_5 == PAGE_TBALE_LV::LV_4){
        if(pml4_idx>255) return -EINVAL;// 高一半是内核空间,这里无权限访问
        
        // 使用pml4_phybase访问PML4表项
        uint64_t pml4_offset = sizeof(PageTableEntryUnion) * pml4_idx;
        uint64_t pml4_addr = pml4_phybase + pml4_offset;
        uint64_t pml4_raw = PHYACC_READU64(pml4_addr);
        PageTableEntryUnion pml4e_union;
        pml4e_union.raw = pml4_raw;
        PML4Entry pml4_entry = pml4e_union.pml4;
        
        if(!pml4_entry.present) return -ENOENT;
        phyaddr_t pdpte_base_phyaddr = pml4_entry.pdpte_addr << 12;
        uint64_t pdpte_raw = PHYACC_READU64(pdpte_base_phyaddr + pdpte_idx * sizeof(PageTableEntryUnion));
        PageTableEntryUnion pdpte;
        pdpte.raw = pdpte_raw;
        if(!pdpte.pdpte.present) return -ENOENT;
        if(pdpte.pdpte.large) {
            *out_paddr = (uint64_t(pml5_idx)<<48)+(uint64_t(pml4_idx)<<39)+(uint64_t(pdpte_idx)<<30)+(vaddr&(_1GB_SIZE-1));
            return 0;
        }
        
        phyaddr_t pde_base_phyaddr = pdpte.pdpte.PD_addr << 12;
        uint64_t pde_raw = PHYACC_READU64(pde_base_phyaddr + pde_idx * sizeof(PageTableEntryUnion));
        PageTableEntryUnion pde;
        pde.raw = pde_raw;
        if(!pde.pde.present) return -ENOENT;
        if(pde.raw&PDE::PS_MASK) {
            *out_paddr = (uint64_t(pml5_idx)<<48)+(uint64_t(pml4_idx)<<39)+(uint64_t(pde_idx)<<21)+(vaddr&(_2MB_SIZE-1));
            return 0;
        }
        phyaddr_t pte_base_phyaddr = pde.pde.pt_addr << 12;
        uint64_t pte_raw = PHYACC_READU64(pte_base_phyaddr + pte_idx * sizeof(PageTableEntryUnion));
        PageTableEntryUnion pte;
        pte.raw = pte_raw;
        *out_paddr = (uint64_t(pml5_idx)<<48)+(uint64_t(pml4_idx)<<39)+(uint64_t(pde_idx)<<21)+(uint64_t(pte_idx)<<12)+(vaddr&(_4KB_SIZE-1));
        return 0;
    }else{
        return -EOPNOTSUPP;
    }
}
/**
 * 不对pcid内容进行校验直接位运算
 */
int VM_desc_cmp(const kernel_vm_desc &a, const kernel_vm_desc &b)
{
    vaddr_t as=a.core_map.vbase(), ae=as+a.core_map.byte_cnt();
    vaddr_t bs=b.core_map.vbase(), be=bs+b.core_map.byte_cnt();
    if(as>=be)return 1;
    if(ae<=bs)return -1;
    return 0;
}
void AddressSpace::unsafe_load_pml4_to_cr3(uint16_t pcid)
{
    uint64_t cr3_value=pml4_phybase|pcid;
    asm volatile("mov %0, %%cr3"::"r"(cr3_value));
}

AddressSpace::~AddressSpace()//深度优先搜索折构低一半的页表
{
    /* 低半 DFS：回收本 AS 私有的 PDPT/PD/PT。
     *
     * 为什么需要这一步：disable_low_half_vm_interval 是「按 interval 增量清」，
     * 只有某级表 512 项全空才会级联 free 上层；一个进程有多个 interval
     * （PT_LOAD + 8 MiB 栈 + mmap）时，最后几段清完仍可能留下未被级联的
     * PDPT/PD/PT。旧实现只 free(pml4)，这些表就永久留在 FPA 里。
     * 2026-12-09 实测：每个进程稳定漏 3 页（meminfo page-table live
     * 6 轮 +18，FPA 同步 -18 页）；umem（不用 FPU）同样复现，与 0.1.0 无关。
     *
     * 这里只走 PML4 的低 256 项（用户半区）；高半是内核共享表，绝不释放。
     * 1GB/2MB 大页没有下级表，直接跳过（叶子数据页归 interval teardown）。
     * 已被 disable 释放的表在父项里已清零，DFS 自然跳过，不会 double free。
     * gKernelSpace 的根表不在这里回收（全局对象，生命周期到关机）。 */
    if (pml4_phybase != 0 && this != gKernelSpace) {
        constexpr uint64_t kPageMask = ~(uint64_t(_4KB_SIZE) - 1);
        for (uint16_t i = 0; i < 256; ++i) {
            const uint64_t pml4e_raw = PHYACC_READU64(
                pml4_phybase + i * sizeof(PageTableEntryUnion));
            if ((pml4e_raw & PageTableEntry::P_MASK) == 0) continue;
            if (pml4e_raw & PML4E::PS_MASK) continue;
            const phyaddr_t pdpt =
                (pml4e_raw & kPageMask) & PHYS_ADDR_MASK;
            for (uint16_t j = 0; j < 512; ++j) {
                const uint64_t pdpte_raw = PHYACC_READU64(
                    pdpt + j * sizeof(PageTableEntryUnion));
                if ((pdpte_raw & PageTableEntry::P_MASK) == 0) continue;
                if (pdpte_raw & PDPTE::PS_MASK) continue;   // 1GB 叶子
                const phyaddr_t pd =
                    (pdpte_raw & kPageMask) & PHYS_ADDR_MASK;
                for (uint16_t k = 0; k < 512; ++k) {
                    const uint64_t pde_raw = PHYACC_READU64(
                        pd + k * sizeof(PageTableEntryUnion));
                    if ((pde_raw & PageTableEntry::P_MASK) == 0) continue;
                    if (pde_raw & PDE::PS_MASK) continue;   // 2MB 叶子
                    const phyaddr_t pt =
                        (pde_raw & kPageMask) & PHYS_ADDR_MASK;
                    pgtable_page_free(pt);
                }
                pgtable_page_free(pd);
            }
            pgtable_page_free(pdpt);
        }
    }

    int rc = pgtable_page_free(pml4_phybase);
    if (rc < 0) {
        pr_err("phymemspace_mgr::pages_recycle failed rc=%d\n", rc);
    }
}

int AddressSpace::second_stage_init()
{
    phyaddr_t pml4 = 0;
    int rc = pgtable_page_alloc((this == gKernelSpace) ? BUDDY_ALLOC_DOWN_4GB : BUDDY_ALLOC_DEFAULT_FLAG, &pml4);
    if (rc < 0) return rc;
    if (pml4 == 0) return -ENOMEM;
    pml4_phybase = pml4;
    phyaddr_t kspacUPpdpt_phybase=KspacePageTable::kspace_uppdpt_phyaddr;
    PageTableEntryUnion Up_pml4e_template=KspacePageTable::high_half_template;
    // 高半区填充（主窗口基址提升后数组遍历）
    PageTableEntryUnion* pml4_arr = (PageTableEntryUnion*)PHYACC_VA(pml4_phybase);
    for(uint16_t i=0;i<256;i++)
    {
        uint64_t raw=Up_pml4e_template.raw;
        raw|=(kspacUPpdpt_phybase+i*4096)&PHYS_ADDR_MASK;
        pml4_arr[i+256].raw = raw;
    }
    occupyied_size=0;
    tlb_epoch=0;
    ksetmem_8(tlb_holding_bitmap,0,sizeof(tlb_holding_bitmap));
    return 0;
}
void shift_addresSpace(AddressSpace *new_address_space)
{
    /* 防御性不变量：AddressSpace 对象不可能落在内核映像段内。若传进来
     * 这里（典型症状是 task/uctx 已损坏的悬空指针），早停给出 AS/返回地址，
     * 比落进 tlb_on_set 写只读 text 的 #PF 更好定位。 */
    {
        const uint64_t p = reinterpret_cast<uint64_t>(new_address_space);
        if (p >= reinterpret_cast<uint64_t>(&text_begin) &&
            p < reinterpret_cast<uint64_t>(&_bss_end)) {
            panic_v2(nullptr,
                     "shift_addresSpace: bad AS=%p ret=%p",
                     static_cast<void*>(new_address_space),
                     __builtin_return_address(0));
        }
    }
    interrupt_guard g;
    gs_complex_t* gs = get_gs_base();
    pcid_complex_t* pcc = &gs->pcid_complex;
    // ── 切到内核空间：PCID 0，用户槽全部视为 cached ──
    if (new_address_space == gKernelSpace) {
        new_address_space->unsafe_load_pml4_to_cr3(0);
        pcc->now_using_pcid_idx = 0;
        return;
    }

    // ── 取本核 pcid_complex ──
    pcid_entry_t* entries = pcc->entries;
    uint64_t now = ktime::get_microsecond_stamp();
    int8_t cached_idx = -1;
    int8_t free_idx  = -1;
    int8_t victim_idx = -1;
    uint64_t victim_oldest = UINT64_MAX;

    // ── 扫描 slots[1..5]：查缓存命中 + 找空闲/最久 ──
    for (int i = 1; i <= 5; i++) {
        if (entries[i].addrSpace == new_address_space) {
            cached_idx = i;                         // 缓存命中
        } else if (entries[i].addrSpace == nullptr) {
            if (free_idx < 0) free_idx = i;         // 空闲槽
        } else {
            uint64_t age = entries[i].last_accees_microsecond_timestamp;
            if (age < victim_oldest) {
                victim_oldest = age;
                victim_idx = i;                     // 最久未用
            }
        }
    }

    if (cached_idx >= 0) {
        // ── cached → online：先置位图，再 acquire 读 epoch；落后先本地刷 ──
        entries[cached_idx].last_accees_microsecond_timestamp = now;
        pcc->now_using_pcid_idx = cached_idx;
        new_address_space->tlb_on_set();
        const uint64_t cur_epoch = new_address_space->tlb_epoch_read();
        if (entries[cached_idx].tlb_epoch < cur_epoch) {
            /* 该缓存 TLB 可能含旧映射：先整刷本核该 PCID（无 INVPCID 时
             * 单核 all-context 兜底），再加载 CR3。 */
            x86_flush_local_pcid(static_cast<uint16_t>(cached_idx));
            entries[cached_idx].tlb_epoch = cur_epoch;
        }
        new_address_space->unsafe_load_pml4_to_cr3(cached_idx);
        // 旧 AS 自动变为 cached（tlb_bitmap 不动，PCID slot 不动）
        return;
    }

    // ── offline → online：需要分配 PCID 槽 ──
    int8_t slot;
    if (free_idx >= 0) {
        slot = free_idx;
    } else {
        // LRU 逐出
        slot = victim_idx;
        AddressSpace* victim_as = static_cast<AddressSpace*>(entries[slot].addrSpace);

        // 清除此 PCID 的 TLB（无 INVPCID 时单核 all-context 兜底，绝不 #UD）
        x86_flush_local_pcid(static_cast<uint16_t>(slot));
        victim_as->tlb_on_clear();
        entries[slot].addrSpace = nullptr;
        entries[slot].last_accees_microsecond_timestamp = 0;
        entries[slot].tlb_epoch = 0;
    }

    // 填入新 AS：先置位图（seq_cst）再读 epoch（seq_cst），与失效侧
    // 「递增 epoch → 快照位图」配对；新槽无旧 TLB，直接记下 epoch 即可。
    entries[slot].addrSpace = new_address_space;
    entries[slot].last_accees_microsecond_timestamp = now;
    entries[slot].tlb_epoch = 0;
    pcc->now_using_pcid_idx = slot;
    new_address_space->tlb_on_set();
    const uint64_t cur_epoch = new_address_space->tlb_epoch_read();
    entries[slot].tlb_epoch = cur_epoch;
    new_address_space->unsafe_load_pml4_to_cr3(slot);
}

/* ─── AS 销毁前置：定向清空各核 PCID 槽中的该 AS 指针并失效 TLB ───
 * 执行在目标核 IPI handler（IF=0，叶子：无锁/无分配/不等待）。
 * 返回 1=找到并清理，0=该核无此 AS（位图与槽短暂竞态时仍 ACK）。 */
extern "C" uint64_t utlb_purge_as_handler(AddressSpace* as)
{
    if (as == nullptr) return 0;
    gs_complex_t* gs = get_gs_base();
    pcid_entry_t* entries = gs->pcid_complex.entries;
    uint64_t found = 0;
    for (int i = 1; i <= 5; i++) {
        if (entries[i].addrSpace != as) continue;
        x86_flush_local_pcid(static_cast<uint16_t>(i));
        entries[i].addrSpace = nullptr;
        entries[i].last_accees_microsecond_timestamp = 0;
        entries[i].tlb_epoch = 0;
        found = 1;
    }
    return found;
}

void AddressSpace::purge_pcid_caches_before_destroy()
{
    if (this == gKernelSpace) return;
    const uint32_t words = (MAX_PROCESSORS_COUNT + 63) / 64;
    const uint32_t nproc = logical_processor_count;
    const uint32_t self = fast_get_processor_id();
    uint64_t pending[words];
    for (uint32_t w = 0; w < words; ++w) {
        pending[w] = __atomic_load_n(&tlb_holding_bitmap[w], __ATOMIC_SEQ_CST);
    }
    /* 本核先直接清理（不给自己发 IPI）。 */
    if (self < MAX_PROCESSORS_COUNT) {
        pending[self / 64] &= ~(1ULL << (self % 64));
    }
    utlb_purge_as_handler(this);

    auto any_pending = [&]() -> bool {
        for (uint32_t w = 0; w < words; ++w)
            if (pending[w] != 0) return true;
        return false;
    };

    if (any_pending()) {
        uint64_t deadline = ktime::get_microsecond_stamp() +
                            500000ULL + static_cast<uint64_t>(nproc) * 1000ULL;
        while (any_pending()) {
            if (ktime::get_microsecond_stamp() >= deadline) {
                panic_v2(nullptr,
                         "utlb_purge_as: timeout as=%p pending_mask=0x%llx",
                         static_cast<void*>(this),
                         static_cast<unsigned long long>(pending[0]));
            }
            bool progress = false;
            for (uint32_t pid = 0; pid < nproc; ++pid) {
                if (pid == self || pid >= MAX_PROCESSORS_COUNT) continue;
                uint32_t w = pid / 64;
                uint64_t b = 1ULL << (pid % 64);
                if (!(pending[w] & b)) continue;
                ipi_package_t ipi{};
                ipi.arg = this;
                ipi.func = reinterpret_cast<uint64_t>(&utlb_purge_as_handler);
                ipi.id = pid;
                ipi.is_apicid = false;
                ipi.is_returnable = true;
                __uint128_t res = returnable_ipi_send(&ipi);
                uint64_t lo = static_cast<uint64_t>(res);
                if (lo == 1 || lo == 4) {
                    pending[w] &= ~b;
                    progress = true;
                }
            }
            if (!progress) {
                for (volatile int p = 0; p < 8; p = p + 1)
                    asm volatile("pause");
            }
        }
    }

    /* 所有 CPU 槽已清空：位图归零，避免残留位在后续被误当持有者。 */
    for (uint32_t w = 0; w < words; ++w) {
        __atomic_store_n(&tlb_holding_bitmap[w], 0, __ATOMIC_SEQ_CST);
    }
}

// ─── 用户态 AddressSpace 精准点名 TLB shootdown ────────────
//
// 协议（2026-12-15，设计方拍板 mmap_mt_smp_tlb_shootdown_test_draft §6）：
//   · 目标集合 = 该 AS 的 PCID 缓存持有者（cached + online，tlb_holding_bitmap）；
//   · 失效侧（持 AS 写锁）：PTE 修改完成后 tlb_invalidate_prepare 递增 epoch，
//     再 seq_cst 快照持有位图；随后出锁调 tlb_invalidate_execute。
//   · 加载侧（shift_addresSpace，IF=0）：先 seq_cst 置位图位，再 seq_cst 读
//     epoch；若本槽已应用 epoch 落后，先本地刷该 PCID（无 INVPCID 允许单核
//     all-context 兜底）再加载 CR3。
//   · 远端 handler（utlb_invalidate，目标核 IF=0 叶子）：扫描 entries[1..5]
//     找目标 AS；当前 CR3 逐页 invlpg，cached 槽 INVPCID type 0（无 INVPCID
//     时目标核 all-context 兜底）；全程无锁/无分配/不等待；更新槽 epoch。
//   · 发送方逐轮向剩余目标发 returnable_ipi_send；BUSY(2)/内部超时(3) 下轮
//     重臂+重 kick；总 deadline 到达 panic；全部 ACK（lo==1）或目标不存在(4)
//     后才返回——上层只在返回后释放物理帧。
//   · 大范围（>4096 页）退化为整 PCID 失效（INVPCID type 1 / 兜底），界住
//     handler 时延（v4 R5）。

namespace {

constexpr uint64_t kUtlbPreciseFlushPageLimit = 4096;

/* 本核对 as 的范围失效：返回 true=命中 PCID 槽并执行失效，false=无槽（脱靶）。 */
bool utlb_apply_local(AddressSpace* as, uint64_t vpn, uint64_t npages,
                      uint64_t epoch, bool from_ipi)
{
    if (as == nullptr) return false;
    gs_complex_t* gs = get_gs_base();
    pcid_complex_t* pcc = &gs->pcid_complex;
    pcid_entry_t* entries = pcc->entries;
    const bool has_invpcid = x86_cpu_has_invpcid();

    for (int i = 1; i <= 5; i++) {
        if (entries[i].addrSpace != as) continue;

        const bool is_current = (pcc->now_using_pcid_idx == i);
        if (npages > kUtlbPreciseFlushPageLimit) {
            /* 大范围：整 PCID 失效（当前/缓存槽通用；无 INVPCID 允许
             * 目标核单核 all-context 兜底）。 */
            x86_flush_local_pcid(static_cast<uint16_t>(i));
        } else if (is_current) {
            /* 当前 CR3：精确逐页 invlpg（不依赖 INVPCID）。 */
            for (uint64_t j = 0; j < npages; ++j) {
                const uint64_t va = (vpn + j) << 12;
                asm volatile("invlpg (%0)" : : "r"(va) : "memory");
            }
        } else if (has_invpcid) {
            /* cached 槽：INVPCID type 0 按 (PCID, VA) 精确失效。 */
            for (uint64_t j = 0; j < npages; ++j) {
                x86_invpcid_invalidate_addr(static_cast<uint16_t>(i),
                                            (vpn + j) << 12);
            }
        } else {
            /* 无 INVPCID 的 cached 槽：允许目标核 all-context 兜底，
             * 只作用于本 CPU，不广播、绝不 #UD。 */
            x86_flush_local_all_tlb();
        }

        if (entries[i].tlb_epoch < epoch)
            entries[i].tlb_epoch = epoch;
        if (from_ipi)
            __atomic_add_fetch(&gs->utlb_ipi_handled, 1, __ATOMIC_RELAXED);
        return true;
    }

    if (from_ipi)
        __atomic_add_fetch(&gs->utlb_ipi_miss, 1, __ATOMIC_RELAXED);
    return false;
}

/* ── WP9B-2：deadline 诊断快照（无锁只读；不改 shootdown 语义）── */
struct utlb_try_diag_t {
    uint32_t attempts;
    uint32_t ack;      /* lo==1 */
    uint32_t busy;     /* lo==2 */
    uint32_t timeout;  /* lo==3 */
    uint32_t missing;  /* lo==4 */
    uint32_t other;
    uint32_t start_irq253;
    uint32_t start_handled;
    uint32_t start_miss;
    uint8_t  last_lo;
    uint8_t  pad[3];
};

static inline bool utlb_kptr_ok(uint64_t p)
{
    return p >= 0xFFFF800000000000ULL;
}

static void utlb_diag_appendf(char* buf, uint32_t cap, uint32_t* off,
                              const char* fmt, ...)
{
    if (*off + 1 >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    const uint64_t packed =
        klog::vprintkv2(fmt, ap, buf + *off, cap - *off);
    va_end(ap);
    const uint32_t n = static_cast<uint32_t>(packed & 0xFFFFFFFFu);
    if (*off + n >= cap) *off = cap - 1;
    else *off += n;
}

static void utlb_diag_append_target(char* buf, uint32_t cap, uint32_t* off,
                                    AddressSpace* self, uint32_t pid,
                                    uint64_t epoch,
                                    uint64_t expected_func,
                                    uint64_t expected_arg,
                                    const utlb_try_diag_t* d,
                                    uint32_t held)
{
    const uint32_t ncpu = logical_processor_count;
    if (pid >= MAX_PROCESSORS_COUNT || pid >= ncpu) {
        utlb_diag_appendf(buf, cap, off, " | c%u:out-of-range", pid);
        return;
    }
    gs_complex_t* cx = reinterpret_cast<gs_complex_t*>(
        conjucnt_GSs.vbase() + static_cast<uint64_t>(pid) * GS_COMPLEX_STRIDE);

    const __uint128_t slot = cx->local_ipi_complex;
    const uint64_t slo = static_cast<uint64_t>(slot);
    const uint64_t shi = static_cast<uint64_t>(slot >> 64);
    const __uint128_t expected =
        static_cast<__uint128_t>(expected_func) |
        (static_cast<__uint128_t>(expected_arg) << 64);
    uint32_t slot_state = 3;  /* 3=other/nonzero */
    if (slot == 0) slot_state = 0;
    else if (slot == expected) slot_state = 1;
    else if (slo == 1) slot_state = 2;

    const uint64_t irq253 =
        __atomic_load_n(&cx->out_interrupt_count[ipi_vecs::IPI_RETURNABLE],
                        __ATOMIC_RELAXED);
    const uint64_t handled =
        __atomic_load_n(&cx->utlb_ipi_handled, __ATOMIC_RELAXED);
    const uint64_t miss =
        __atomic_load_n(&cx->utlb_ipi_miss, __ATOMIC_RELAXED);
    const uint32_t d_irq = static_cast<uint32_t>(irq253) - d->start_irq253;
    const uint32_t d_h = static_cast<uint32_t>(handled) - d->start_handled;
    const uint32_t d_m = static_cast<uint32_t>(miss) - d->start_miss;

    int pcid_idx = -1;
    uint64_t pcid_ep = 0;
    for (int i = 1; i <= 5; ++i) {
        if (cx->pcid_complex.entries[i].addrSpace == self) {
            pcid_idx = i;
            pcid_ep = cx->pcid_complex.entries[i].tlb_epoch;
            break;
        }
    }
    const uint32_t now_pcid = cx->pcid_complex.now_using_pcid_idx;

    uint64_t run = 0, leaving = 0, in_sched = 0, idle = 0, slock = 0;
    uint64_t tid = 0;
    uint32_t tst = 0xFF;
    const uint64_t sc_raw = cx->slots[EACH_CPU_SCHED_CMPLX_GS_INDEX];
    if (utlb_kptr_ok(sc_raw)) {
        each_cpu_sched_cmplx* sc =
            reinterpret_cast<each_cpu_sched_cmplx*>(sc_raw);
        run = reinterpret_cast<uint64_t>(sc->running);
        leaving = reinterpret_cast<uint64_t>(sc->leaving);
        in_sched = sc->in_sched ? 1u : 0u;
        idle = sc->sched.is_idle ? 1u : 0u;
        slock = sc->sched.sched_lock.is_locked() ? 1u : 0u;
    }
    task* t = reinterpret_cast<task*>(run);
    if (utlb_kptr_ok(run) && t != nullptr) {
        tid = t->get_tid();
        tst = static_cast<uint32_t>(t->get_state());
    }

    utlb_diag_appendf(buf, cap, off,
        " | c%u:at=%u[%u/%u/%u/%u/%u] l=%u ss=%u sl=%llx.%llx hb=%u "
        "pc=%d/%u/%llu/%llu irq=%u/%u hm=%u/%u/%u rp=%llx td=%llu ts=%u "
        "le=%llx sc=%u/%u/%u",
        pid, d->attempts, d->ack, d->busy, d->timeout, d->missing, d->other,
        (unsigned)d->last_lo, slot_state,
        (unsigned long long)shi, (unsigned long long)slo,
        held, pcid_idx, (unsigned)now_pcid,
        (unsigned long long)pcid_ep, (unsigned long long)epoch,
        (unsigned)d_irq, (unsigned)irq253,
        (unsigned)d_h, (unsigned)d_m, (unsigned)handled,
        (unsigned long long)run, (unsigned long long)tid, (unsigned)tst,
        (unsigned long long)leaving, (unsigned)in_sched, (unsigned)idle,
        (unsigned)slock);
}

/* WP9B-2：扫描目标核运行任务的内核栈，抓候选返回地址（仅文本段区间），
 * 用于在 deadline 现场反查目标核卡在哪条内核路径（只读、无锁、panic 前一次）。 */
static void utlb_diag_scan_stack_range(char* buf, uint32_t cap, uint32_t* off,
                                       const char* tag, uint64_t base,
                                       uint64_t top, uint32_t max_shown)
{
    if (!utlb_kptr_ok(base) || top <= base || (top - base) > (64ULL << 12))
        return;
    const uint64_t tb = reinterpret_cast<uint64_t>(&text_begin);
    const uint64_t te = reinterpret_cast<uint64_t>(&text_end);
    utlb_diag_appendf(buf, cap, off, " | stk_%s[", tag);
    uint32_t shown = 0;
    for (uint64_t a = (top & ~7ULL) - 8; a >= base + 8 && shown < max_shown; a -= 8) {
        const uint64_t v =
            *reinterpret_cast<const volatile uint64_t*>(a);
        if (v >= tb && v < te) {
            utlb_diag_appendf(buf, cap, off, "%s%llx", shown ? "," : "",
                              (unsigned long long)v);
            ++shown;
        }
    }
    utlb_diag_appendf(buf, cap, off, "]");
}

static void utlb_diag_append_target_stacks(char* buf, uint32_t cap,
                                           uint32_t* off, uint32_t pid)
{
    if (pid >= logical_processor_count || pid >= MAX_PROCESSORS_COUNT) return;
    gs_complex_t* cx = reinterpret_cast<gs_complex_t*>(
        conjucnt_GSs.vbase() + static_cast<uint64_t>(pid) * GS_COMPLEX_STRIDE);
    const uint64_t sc_raw = cx->slots[EACH_CPU_SCHED_CMPLX_GS_INDEX];
    uint64_t run = 0;
    if (utlb_kptr_ok(sc_raw)) {
        each_cpu_sched_cmplx* sc =
            reinterpret_cast<each_cpu_sched_cmplx*>(sc_raw);
        run = reinterpret_cast<uint64_t>(sc->running);
    }
    if (utlb_kptr_ok(run)) {
        task* t = reinterpret_cast<task*>(run);
        const uint64_t base = t->priv_stack_base;
        const uint32_t pages = t->priv_stack_pages;
        if (utlb_kptr_ok(base) && pages > 0 && pages <= 64) {
            utlb_diag_scan_stack_range(buf, cap, off, "priv", base,
                                       base + (static_cast<uint64_t>(pages) << 12),
                                       32);
        }
    }
    const uint64_t sp_raw = reinterpret_cast<uint64_t>(cx->stacks_ptr);
    if (utlb_kptr_ok(sp_raw)) {
        const per_processor_hardware_stack_t* sp =
            reinterpret_cast<const per_processor_hardware_stack_t*>(sp_raw);
        const uint64_t r0 = reinterpret_cast<uint64_t>(sp->stack_rsp0);
        if (utlb_kptr_ok(r0)) {
            utlb_diag_scan_stack_range(buf, cap, off, "rsp0", r0,
                                       r0 + RSP0_STACKSIZE, 16);
        }
    }
}

}  // namespace

extern "C" uint64_t utlb_invalidate(uspace_tlb_shutdown_infopak* pak)
{
    if (pak == nullptr || pak->target_space == nullptr) return 0;
    return utlb_apply_local(pak->target_space, pak->vpn, pak->npages,
                            pak->epoch, true) ? 1 : 0;
}

uint64_t AddressSpace::tlb_invalidate_prepare(uint64_t* target_mask_out)
{
    /* 调用方持本 AS 写锁；先递增 epoch（seq_cst，release 语义把前面 PTE
     * 修改发布出去），再 seq_cst 快照持有位图。与加载侧「置位 → 读 epoch」
     * 形成顺序：新加载核要么出现在快照里被点名，要么读到新 epoch 自刷。 */
    const uint64_t epoch =
        __atomic_add_fetch(&tlb_epoch, 1, __ATOMIC_SEQ_CST);
    for (uint32_t w = 0; w < TLB_CPU_MASK_WORDS; ++w) {
        target_mask_out[w] =
            __atomic_load_n(&tlb_holding_bitmap[w], __ATOMIC_SEQ_CST);
    }
    return epoch;
}

void AddressSpace::tlb_invalidate_execute(uint64_t vpn, uint64_t npages,
                                          uint64_t epoch,
                                          const uint64_t* target_mask)
{
    if (npages == 0) return;
    const uint32_t words = TLB_CPU_MASK_WORDS;
    const uint32_t self = fast_get_processor_id();
    const uint32_t nproc = logical_processor_count;

    uint64_t pending[words];
    for (uint32_t w = 0; w < words; ++w) {
        pending[w] = target_mask[w];
        /* 超出 nproc 的位（含未上电逻辑核）不投递。 */
        const uint32_t base = w * 64;
        if (nproc <= base) {
            pending[w] = 0;
        } else if (nproc < base + 64) {
            const uint32_t keep = nproc - base;
            pending[w] &= (keep == 64) ? ~0ULL : ((1ULL << keep) - 1);
        }
    }

    /* 本核总是先做本地失效（即使位图暂时缺本核位也不漏）；本地直调不计
     * IPI handler 计数（该计数只统计远端 handler 执行次数）。 */
    utlb_apply_local(this, vpn, npages, epoch, false);
    if (self < MAX_PROCESSORS_COUNT) {
        pending[self / 64] &= ~(1ULL << (self % 64));
    }

    /* 观测：last_target_mask = 定向远端目标（不含本核；本核走本地刷新）。
     * MAX_PROCESSORS_COUNT=64，pending[0] 即完整 64-bit 掩码。 */
    utlb_stats_publish(pending[0], npages, epoch);

    auto any_pending = [&]() -> bool {
        for (uint32_t w = 0; w < words; ++w)
            if (pending[w] != 0) return true;
        return false;
    };
    if (!any_pending()) return;

    /* 栈上请求包：returnable RPC 返回即目标已消费，整个等待期间有效。 */
    uspace_tlb_shutdown_infopak pak{};
    pak.target_space = this;
    pak.vpn = vpn;
    pak.npages = npages;
    pak.epoch = epoch;

    /* WP9B-2：本次 shootdown 的按目标尝试统计（仅 pending 目标惰性初始化；
     * 无锁、无全局原子，成功路径只多几条本地自增）。 */
    utlb_try_diag_t diag[MAX_PROCESSORS_COUNT];
    uint64_t diag_inited = 0;

    uint64_t deadline = ktime::get_microsecond_stamp() +
                        500000ULL + static_cast<uint64_t>(nproc) * 1000ULL;
    while (any_pending()) {
        if (ktime::get_microsecond_stamp() >= deadline) {
            char dbuf[512];
            uint32_t off = 0;
            utlb_diag_appendf(
                dbuf, sizeof dbuf, &off,
                "utlb_invalidate: deadline exceeded as=%p vpn=0x%llx "
                "pages=%llu epoch=%llu pending=0x%llx",
                static_cast<void*>(this),
                static_cast<unsigned long long>(vpn << 12),
                static_cast<unsigned long long>(npages),
                static_cast<unsigned long long>(epoch),
                static_cast<unsigned long long>(pending[0]));
            for (uint32_t w = 0; w < words; ++w) {
                uint64_t m = pending[w];
                while (m != 0) {
                    const uint32_t bit = static_cast<uint32_t>(
                        __builtin_ctzll(m));
                    const uint32_t pid = w * 64 + bit;
                    m &= m - 1;
                    if (pid >= MAX_PROCESSORS_COUNT || pid >= nproc) continue;
                    if ((diag_inited & (1ULL << pid)) == 0) {
                        utlb_diag_appendf(dbuf, sizeof dbuf, &off,
                                          " | c%u:no-attempt", pid);
                        continue;
                    }
                    const uint64_t bm = __atomic_load_n(
                        &tlb_holding_bitmap[w], __ATOMIC_RELAXED);
                    const uint32_t held = (bm & (1ULL << bit)) ? 1u : 0u;
                    utlb_diag_append_target(
                        dbuf, sizeof dbuf, &off, this, pid, epoch,
                        reinterpret_cast<uint64_t>(&utlb_invalidate),
                        reinterpret_cast<uint64_t>(&pak),
                        &diag[pid], held);
                }
            }
            returnable_ipi_diag_t rd{};
            returnable_ipi_diag_snapshot(&rd);
            utlb_diag_appendf(
                dbuf, sizeof dbuf, &off,
                " | g:busy=%llu to=%llu la=%llu cl=%llu un=%llu rel=%llu "
                "u=%llx.%llx@%u/%u",
                (unsigned long long)rd.arm_busy,
                (unsigned long long)rd.timeout_total,
                (unsigned long long)rd.timeout_late_ack,
                (unsigned long long)rd.timeout_cleared,
                (unsigned long long)rd.timeout_unexpected,
                (unsigned long long)rd.release_cas_fail,
                (unsigned long long)rd.last_unexpected_hi,
                (unsigned long long)rd.last_unexpected_lo,
                (unsigned)rd.last_unexpected_id,
                (unsigned)rd.last_unexpected_apic);
            /* 串口详细旁路：panic.elf 的 will 只有 512B，这里直接 polling 输出
             * 目标核内核栈候选返回地址（供离线 addr2line 反查卡住路径）。 */
            {
                char sbuf[2048];
                uint32_t soff = 0;
                utlb_diag_appendf(sbuf, sizeof sbuf, &soff,
                                  "\r\n[utlb-diag] %s", dbuf);
                for (uint32_t w = 0; w < words; ++w) {
                    uint64_t m = pending[w];
                    while (m != 0) {
                        const uint32_t bit = static_cast<uint32_t>(
                            __builtin_ctzll(m));
                        const uint32_t pid = w * 64 + bit;
                        m &= m - 1;
                        utlb_diag_append_target_stacks(
                            sbuf, sizeof sbuf, &soff, pid);
                    }
                }
                utlb_diag_appendf(sbuf, sizeof sbuf, &soff, "\r\n");
                polling_puts(sbuf, soff);
            }
            panic_v2(nullptr, "%s", dbuf);
        }
        bool made_progress = false;
        for (uint32_t pid = 0; pid < nproc; ++pid) {
            if (pid == self || pid >= MAX_PROCESSORS_COUNT) continue;
            const uint32_t w = pid / 64;
            const uint64_t b = 1ULL << (pid % 64);
            if (!(pending[w] & b)) continue;

            if ((diag_inited & (1ULL << pid)) == 0) {
                diag_inited |= (1ULL << pid);
                utlb_try_diag_t& dd = diag[pid];
                dd = utlb_try_diag_t{};
                const gs_complex_t* tcx =
                    reinterpret_cast<const gs_complex_t*>(
                        conjucnt_GSs.vbase() +
                        static_cast<uint64_t>(pid) * GS_COMPLEX_STRIDE);
                dd.start_irq253 = static_cast<uint32_t>(__atomic_load_n(
                    &tcx->out_interrupt_count[ipi_vecs::IPI_RETURNABLE],
                    __ATOMIC_RELAXED));
                dd.start_handled = static_cast<uint32_t>(__atomic_load_n(
                    &tcx->utlb_ipi_handled, __ATOMIC_RELAXED));
                dd.start_miss = static_cast<uint32_t>(__atomic_load_n(
                    &tcx->utlb_ipi_miss, __ATOMIC_RELAXED));
            }
            utlb_try_diag_t& dd = diag[pid];

            ipi_package_t ipi{};
            ipi.arg = &pak;
            ipi.func = (uint64_t)utlb_invalidate;
            ipi.id = pid;
            ipi.is_apicid = false;
            ipi.is_returnable = true;
            __uint128_t result = returnable_ipi_send(&ipi);
            const uint64_t lo = static_cast<uint64_t>(result);
            ++dd.attempts;
            dd.last_lo = static_cast<uint8_t>(lo);
            if (lo == 1) ++dd.ack;
            else if (lo == 2) ++dd.busy;
            else if (lo == 3) ++dd.timeout;
            else if (lo == 4) ++dd.missing;
            else ++dd.other;
            if (lo == 1 || lo == 4) {
                /* 1=收到 ACK（远端已执行/脱靶空操作）；4=目标不存在。 */
                pending[w] &= ~b;
                made_progress = true;
            }
            /* lo==2(BUSY) / lo==3(超时)：下轮重臂 + 重 kick（v4 R6）。 */
        }
        if (!made_progress) {
            for (volatile int p = 0; p < 8; p = p + 1)
                asm volatile("pause");
        }
    }
}
