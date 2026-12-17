/* ════════════════════════════════════════════════════════════════════════
 * memory/arch/x86_64/AddresSpace_lowhalf.cpp
 *   — 低半区（用户 VA）映射的 enable / disable 两条路径
 *
 * 2026-12-08 从 AddresSpace.cpp 拆出（该文件曾 1303 行，其中这两条路径
 * 共 844 行）。同时把原函数内的四个页粒度量 lambda（get_sub_tb /
 * 4KB / 2MB / 1GB）升格为文件内 ctx 结构的方法，使 enable/disable
 * 本体只保留「参数校验 + 分派」。
 *
 * 语义与拆分前逐行一致：
 *   · enable：按 entry.page_size_in_byte 分派到三级 setter，跨 512 边界切批；
 *   · disable：按 congruence_level 分派到三级 clear，失败经 clear_status 映射。
 * ════════════════════════════════════════════════════════════════════════ */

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
#include "log/printk.h"
#include <arch/x86_64/cpuid_intel.h>
#include "arch/x86_64/abi/GS_complex.h"
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"
#include "ktime.h"
#include "panic.h"
#include "boot/panic_v2.h"
#include "util/lock.h"

using namespace MEMMODULE_LOCATIONS::ADDRESSPACE_EVENTS;

constexpr uint16_t ILLEAGLE_PAGES_COUNT = 0x1;
constexpr uint16_t PAGES_COUNT_AND_BASE_OUT_OF_RANGE = 0x2;
constexpr uint16_t NOT_ALIGNED_INPUT_BASE = 0x3;
constexpr uint16_t TRY_TO_GET_SUB_ENTRY_FOT_BIG_ATOM_PAGE_ENTRY = 0x4;

/* 页粒度常量：原实现用的是 AddressSpace / 内部类的静态成员，在自由函数
 * （本文件的 ctx 方法）里不可见，这里按同值在文件作用域补齐。 */
constexpr uint32_t _4KB_SIZE = 0x1000;
constexpr uint32_t _2MB_SIZE = 1ULL << 21;
constexpr uint32_t _1GB_SIZE = 1ULL << 30;

/* 非当前 AS 的 TLB 失效 / 无 INVPCID 兜底 / PCID 槽逐出。
 * INVPCID 是 CPUID.7.0:EBX[10] 可选指令；TCG 等环境可能未暴露（直接执行
 * `#UD` → panic）。所有 INVPCID 使用点必须经 x86_cpu_has_invpcid() 门控；
 * 没有 INVPCID 时退回单核 all-context 刷新（清 CR4.PGE 再恢复，或 PGE=0
 * 时重载 CR3），只作用于当前目标 CPU，不广播、绝不 #UD。 */
bool x86_cpu_has_invpcid()
{
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    asm volatile("cpuid"
                 : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx)
                 :
                 : "memory");
    if (eax < 7) return false;
    eax = 7; ecx = 0;
    asm volatile("cpuid"
                 : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx)
                 :
                 : "memory");
    return (ebx & (1u << 10)) != 0;
}

void x86_flush_local_all_tlb()
{
    /* 无 INVPCID 兜底：关中断下短促清 CR4.PGE 触发整 TLB 刷新再恢复。
     * CR4.PGE=0 时改为重载当前 CR3（非全局项随之失效；用户页均非 global）。 */
    interrupt_guard ig;
    uint64_t cr4 = 0;
    asm volatile("mov %%cr4, %0" : "=r"(cr4) : : "memory");
    constexpr uint64_t kCr4Pge = 1ull << 7;
    if ((cr4 & kCr4Pge) != 0) {
        const uint64_t cr4_off = cr4 & ~kCr4Pge;
        asm volatile("mov %0, %%cr4" : : "r"(cr4_off) : "memory");
        asm volatile("mov %0, %%cr4" : : "r"(cr4) : "memory");
    } else {
        uint64_t cr3 = 0;
        asm volatile("mov %%cr3, %0" : "=r"(cr3) : : "memory");
        asm volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
    }
}

void x86_flush_local_pcid(uint16_t pcid)
{
    if (x86_cpu_has_invpcid()) {
        struct { uint64_t pcid; uint64_t reserved; } desc = {
            static_cast<uint64_t>(pcid) & 0xFFFu, 0
        };
        asm volatile("invpcid (%1), %0"
                     :
                     : "r"(1ULL), "r"(&desc)
                     : "memory");
        return;
    }
    /* 无 INVPCID：只能单核 all-context 兜底（影响所有 PCID 但语义只更强）。 */
    x86_flush_local_all_tlb();
}

void x86_invpcid_invalidate_addr(uint16_t pcid, uint64_t vaddr)
{
    /* 调用方保证 x86_cpu_has_invpcid() 为真。 */
    struct { uint64_t pcid; uint64_t vaddr; } desc = {
        static_cast<uint64_t>(pcid) & 0xFFFu, vaddr
    };
    asm volatile("invpcid (%1), %0"
                 :
                 : "r"(0ULL), "r"(&desc)
                 : "memory");
}

void flush_other_context_tlb()
{
    if (x86_cpu_has_invpcid()) {
        struct { uint64_t pcid; uint64_t vaddr; } desc = { 0, 0 };
        const uint64_t type = 3;
        asm volatile("invpcid (%1), %0"
                     :
                     : "r"(type), "r"(&desc)
                     : "memory");
        return;
    }
    x86_flush_local_all_tlb();
}

namespace {

/* ════════════════════════════════════════════════════════════════════════
 * enable 侧：三级 setter + 公共子表获取
 * ════════════════════════════════════════════════════════════════════════ */
struct lowhalf_enable_ctx {
    pgaccess access;
    cache_table_idx_struct_t cache;
    phyaddr_t pml4_base;
    bool kernel_space;
    /* 可选出参：统计本次「值发生变化」的 4K PTE。nullptr = 不统计。
     * 直接写进调用方的结构体，所以中途失败也保留已写部分——
     * 部分映射确实改了页表，调用方必须据此记账。 */
    vm_map_stats_t* stats = nullptr;

    phyaddr_t get_sub_tb(PageTableEntryUnion& entry, PageTableEntryType level)
    {
        if (level == PageTableEntryType::PT) return 0;
        constexpr uint32_t _4KB_SIZE_LOCAL = 0x1000;
        PageTableEntryUnion copy = entry;
        if (copy.raw & PageTableEntry::P_MASK) {
            phyaddr_t subtb_phybase = (copy.pte.page_addr * _4KB_SIZE_LOCAL) & PHYS_ADDR_MASK;
            if (level == PageTableEntryType::PDPT || level == PageTableEntryType::PD) {
                if (copy.raw & PDE::PS_MASK) return 0;
            }
            return subtb_phybase;
        } else {
            KURD_t contain;
            phyaddr_t entry_to_alloc_phybase = pgtable_page_alloc(
                kernel_space ? BUDDY_ALLOC_DOWN_4GB : BUDDY_ALLOC_DEFAULT_FLAG, contain);
            if (!entry_to_alloc_phybase || error_kurd(contain)) return 0;

            entry.raw = 0;
            entry.pte.KERNELbit = 1;
            entry.pte.present = 1;
            entry.pte.RWbit = 1;
            entry.pte.page_addr = entry_to_alloc_phybase / _4KB_SIZE_LOCAL;
            return entry_to_alloc_phybase;
        }
    }

    uint16_t pte_4kb(phyaddr_t phybase, vaddr_t vaddr_base, uint16_t count)
    {
        if (count == 0 || count > 512) {
            pr_err("AddressSpace::enable_low_half_vm_interval::_4lv_pte_4KB_entries_set:invalid count\n");
            return ILLEAGLE_PAGES_COUNT;
        }
        if (phybase % _4KB_SIZE || vaddr_base % _4KB_SIZE) {
            return NOT_ALIGNED_INPUT_BASE;
        }
        uint16_t pml4_index = (vaddr_base >> 39) & ((1 << 9) - 1);
        uint16_t pdpte_index = (vaddr_base >> 30) & ((1 << 9) - 1);
        uint16_t pde_index = (vaddr_base >> 21) & ((1 << 9) - 1);
        uint16_t pte_index = (vaddr_base >> 12) & ((1 << 9) - 1);
        if (pte_index + count > 512) {
            pr_err("AddressSpace::enable_low_half_vm_interval::_4lv_pte_4KB_entries_set:cross page directory boundary not allowed\n");
            return PAGES_COUNT_AND_BASE_OUT_OF_RANGE;
        }

        uint64_t pml4_offset = sizeof(PageTableEntryUnion) * pml4_index;
        uint64_t pml4_addr = pml4_base + pml4_offset;
        uint64_t pml4_raw = PHYACC_READU64(pml4_addr);
        PageTableEntryUnion pml4e = { .raw = pml4_raw };

        phyaddr_t pdpte_tb_phyaddr = get_sub_tb(pml4e, PageTableEntryType::PML4);
        if (!pdpte_tb_phyaddr) return OS_OUT_OF_MEMORY;

        if (!(pml4_raw & PageTableEntry::P_MASK) && (pml4e.pml4.present)) {
            PHYACC_WRITEU64(pml4_addr, pml4e.raw);
        }

        uint64_t pdpte_offset = sizeof(PageTableEntryUnion) * pdpte_index;
        uint64_t pdpte_addr = pdpte_tb_phyaddr + pdpte_offset;
        uint64_t pdpte_raw = PHYACC_READU64(pdpte_addr);
        PageTableEntryUnion pdpte_entry = { .raw = pdpte_raw };

        phyaddr_t pde_tb_phyaddr = get_sub_tb(pdpte_entry, PageTableEntryType::PDPT);
        if (!pde_tb_phyaddr) {
            if ((pdpte_raw & PDPTE::PS_MASK) && (pdpte_raw & PageTableEntry::P_MASK))
                return TRY_TO_GET_SUB_ENTRY_FOT_BIG_ATOM_PAGE_ENTRY;
            else
                return OS_OUT_OF_MEMORY;
        }
        if (!(pdpte_raw & PageTableEntry::P_MASK) && (pdpte_entry.pdpte.present)) {
            PHYACC_WRITEU64(pdpte_addr, pdpte_entry.raw);
        }

        uint64_t pde_offset = sizeof(PageTableEntryUnion) * pde_index;
        uint64_t pde_addr = pde_tb_phyaddr + pde_offset;
        uint64_t pde_raw = PHYACC_READU64(pde_addr);
        PageTableEntryUnion pde_entry = { .raw = pde_raw };

        phyaddr_t pte_tb_phyaddr = get_sub_tb(pde_entry, PageTableEntryType::PD);
        if (!pte_tb_phyaddr) {
            if (pde_raw & PageTableEntry::P_MASK && pde_raw & PDE::PS_MASK)
                return TRY_TO_GET_SUB_ENTRY_FOT_BIG_ATOM_PAGE_ENTRY;
            else
                return OS_OUT_OF_MEMORY;
        }

        if (!(pde_raw & PageTableEntry::P_MASK) && (pde_entry.pde.present)) {
            PHYACC_WRITEU64(pde_addr, pde_entry.raw);
        }

        PageTableEntryUnion* pte_arr = (PageTableEntryUnion*)PHYACC_VA(pte_tb_phyaddr);
        for (uint16_t i = 0; i < count; i++) {
            PageTableEntryUnion pte_entry;
            pte_entry.raw = 0;
            pte_entry.pte.present = 1;
            pte_entry.pte.RWbit = access.is_writeable;
            pte_entry.pte.KERNELbit = !access.is_kernel;
            pte_entry.pte.page_addr = (phybase / 0x1000) + i;
            pte_entry.pte.PWT = cache.PWT;
            pte_entry.pte.PCD = cache.PCD;
            pte_entry.pte.PAT = cache.PAT;
            pte_entry.pte.EXECUTE_DENY = !access.is_executable;
            pte_entry.pte.global = access.is_global;

            const uint64_t old_raw = pte_arr[pte_index + i].raw;
            pte_arr[pte_index + i].raw = pte_entry.raw;
            /* S4 map_count 覆盖口径：只有在 PTE 原不存在、或物理页变了时
             * 才算新增 1 个映射；仅权限位（RO→RW 等）原位刷新不重复计
             * map_count（否则 present 写 fault 的 owned RO→RW 竞态会双计）。 */
            const uint64_t addr_mask = 0x000FFFFFFFFFF000ull;
            if (stats != nullptr &&
                (!(old_raw & PageTableEntry::P_MASK) ||
                 (old_raw & addr_mask) != (pte_entry.raw & addr_mask))) {
                ++stats->pte_new;
            }
        }
        return 0;
    }

    uint16_t pde_2mb(phyaddr_t phybase, vaddr_t vaddr_base, uint16_t count)
    {
        if (count == 0 || count > 512) {
            pr_err("AddressSpace::enable_low_half_vm_interval::_4lv_pde_2MB_entries_set:cross invalid count\n");
            return ILLEAGLE_PAGES_COUNT;
        }
        constexpr uint32_t _2MB_SIZE_LOCAL = 0x200000;
        if (phybase % _2MB_SIZE_LOCAL || vaddr_base % _2MB_SIZE_LOCAL) {
            return NOT_ALIGNED_INPUT_BASE;
        }

        uint16_t pml4_index  = (vaddr_base >> 39) & 0x1FF;
        uint16_t pdpte_index = (vaddr_base >> 30) & 0x1FF;
        uint16_t pde_index   = (vaddr_base >> 21) & 0x1FF;

        if (pde_index + count > 512) {
            pr_err("AddressSpace::enable_low_half_vm_interval::_4lv_pde_2MB_entries_set:cross page directory boundary not allowed\n");
            return PAGES_COUNT_AND_BASE_OUT_OF_RANGE;
        }

        uint64_t pml4_offset = sizeof(PageTableEntryUnion) * pml4_index;
        uint64_t pml4_addr = pml4_base + pml4_offset;
        uint64_t pml4_raw = PHYACC_READU64(pml4_addr);
        PageTableEntryUnion pml4e = { .raw = pml4_raw };

        phyaddr_t pdpte_tb_phyaddr = get_sub_tb(pml4e, PageTableEntryType::PML4);
        if (!pdpte_tb_phyaddr) return OS_OUT_OF_MEMORY;

        if (!(pml4_raw & PageTableEntry::P_MASK) && (pml4e.pml4.present)) {
            PHYACC_WRITEU64(pml4_addr, pml4e.raw);
        }

        uint64_t pdpte_offset = sizeof(PageTableEntryUnion) * pdpte_index;
        uint64_t pdpte_addr = pdpte_tb_phyaddr + pdpte_offset;
        uint64_t pdpte_raw = PHYACC_READU64(pdpte_addr);
        PageTableEntryUnion pdpte_entry = { .raw = pdpte_raw };

        phyaddr_t pde_tb_phyaddr = get_sub_tb(pdpte_entry, PageTableEntryType::PDPT);
        if (!pde_tb_phyaddr) {
            if ((pdpte_raw & PDPTE::PS_MASK) && (pdpte_raw & PageTableEntry::P_MASK))
                return TRY_TO_GET_SUB_ENTRY_FOT_BIG_ATOM_PAGE_ENTRY;
            else
                return OS_OUT_OF_MEMORY;
        }

        if (!(pdpte_raw & PageTableEntry::P_MASK) && (pdpte_entry.pdpte.present)) {
            PHYACC_WRITEU64(pdpte_addr, pdpte_entry.raw);
        }

        PageTableEntryUnion* pde_arr = (PageTableEntryUnion*)PHYACC_VA(pde_tb_phyaddr);
        for (uint16_t i = 0; i < count; i++) {
            PageTableEntryUnion pde_entry;
            pde_entry.raw = 0;
            pde_entry.raw |= PDE::PS_MASK;
            pde_entry.pde2MB.present = 1;
            pde_entry.pde2MB.RWbit = access.is_writeable;
            pde_entry.pde2MB.KERNELbit = !access.is_kernel;
            pde_entry.pde2MB._2mb_Addr = phybase / _2MB_SIZE_LOCAL + i;
            pde_entry.pde2MB.PWT = cache.PWT;
            pde_entry.pde2MB.PCD = cache.PCD;
            pde_entry.pde2MB.PAT = cache.PAT;
            pde_entry.pde2MB.EXECUTE_DENY = !access.is_executable;
            pde_entry.pde2MB.global = access.is_global;

            const uint64_t old_raw = pde_arr[pde_index + i].raw;
            pde_arr[pde_index + i].raw = pde_entry.raw;
            /* 一条 2 MiB 项覆盖 512 个 4K 页：统计口径与 4K 路径保持一致。 */
            const uint64_t addr_mask = 0x000FFFFFFFFFF000ull;
            if (stats != nullptr &&
                (!(old_raw & PageTableEntry::P_MASK) ||
                 (old_raw & addr_mask) != (pde_entry.raw & addr_mask))) {
                stats->pte_new += 512;
            }
        }
        return 0;
    }

    uint16_t pdpte_1gb(phyaddr_t phybase, vaddr_t vaddr_base, uint64_t count)
    {
        if (count == 0 || count > 512) {
            pr_err("AddressSpace::enable_low_half_vm_interval::_4lv_pdpte_1GB_entries_set:invalid pages count\n");
            return ILLEAGLE_PAGES_COUNT;
        }
        constexpr uint64_t _1GB_SIZE_LOCAL = 0x40000000ULL;
        if (phybase % _1GB_SIZE_LOCAL || vaddr_base % _1GB_SIZE_LOCAL) {
            return NOT_ALIGNED_INPUT_BASE;
        }

        uint16_t pml4_index  = (vaddr_base >> 39) & 0x1FF;
        uint16_t pdpte_index = (vaddr_base >> 30) & 0x1FF;

        if (pdpte_index + count > 512) {
            pr_err("AddressSpace::enable_low_half_vm_interval::_4lv_pdpte_1GB_entries_set:cross page directory boundary not allowed\n");
            return PAGES_COUNT_AND_BASE_OUT_OF_RANGE;
        }

        uint64_t pml4_offset = sizeof(PageTableEntryUnion) * pml4_index;
        uint64_t pml4_addr = pml4_base + pml4_offset;
        uint64_t pml4_raw = PHYACC_READU64(pml4_addr);
        PageTableEntryUnion pml4e = { .raw = pml4_raw };

        phyaddr_t pdpte_tb_phyaddr = get_sub_tb(pml4e, PageTableEntryType::PML4);
        if (!pdpte_tb_phyaddr) return OS_OUT_OF_MEMORY;

        if (!(pml4_raw & PageTableEntry::P_MASK) && (pml4e.pml4.present)) {
            PHYACC_WRITEU64(pml4_addr, pml4e.raw);
        }

        PageTableEntryUnion* pdpte_arr = (PageTableEntryUnion*)PHYACC_VA(pdpte_tb_phyaddr);
        for (uint16_t i = 0; i < count; i++) {
            PageTableEntryUnion pdpte_entry;
            pdpte_entry.raw = 0;
            pdpte_entry.raw |= PDPTE::PS_MASK;
            pdpte_entry.pdpte1GB.present = 1;
            pdpte_entry.pdpte1GB.RWbit = access.is_writeable;
            pdpte_entry.pdpte1GB.KERNELbit = !access.is_kernel;
            pdpte_entry.pdpte1GB._1GB_Addr = (phybase / _1GB_SIZE_LOCAL) + i;
            pdpte_entry.pdpte1GB.PWT = cache.PWT;
            pdpte_entry.pdpte1GB.PCD = cache.PCD;
            pdpte_entry.pdpte1GB.PAT = cache.PAT;
            pdpte_entry.pdpte1GB.EXECUTE_DENY = !access.is_executable;
            pdpte_entry.pdpte1GB.global = access.is_global;

            const uint64_t old_raw = pdpte_arr[pdpte_index + i].raw;
            pdpte_arr[pdpte_index + i].raw = pdpte_entry.raw;
            /* 一条 1 GiB 项覆盖 512*512 个 4K 页。 */
            const uint64_t addr_mask = 0x000FFFFFFFFFF000ull;
            if (stats != nullptr &&
                (!(old_raw & PageTableEntry::P_MASK) ||
                 (old_raw & addr_mask) != (pdpte_entry.raw & addr_mask))) {
                stats->pte_new += 512ull * 512ull;
            }
        }
        return 0;
    }
};

/* ════════════════════════════════════════════════════════════════════════
 * disable 侧：三级 clear + 页表回收
 * ════════════════════════════════════════════════════════════════════════ */
enum pages_clear_error_status : uint8_t {
    SUCCESS,
    COUNT_OUT_OF_RANGE,
    ADDRESS_NOT_ALIGNED,
    TRY_TO_GET_SUB_PAGE_OF_HUGE_PAGE,
    TRY_TO_GET_SUB_PAGE_OF_NOT_PRESENT_PAGE,
    TRY_TO_CLEAR_UNPRESENT_PAGE,
    CONSISTENCY_VIOLATION_WHEN_CLEAR_PAGE_TABLE_ENTRY
};

struct lowhalf_clear_ctx {
    phyaddr_t pml4_base;
    bool will_invalidate_soon;
    vm_unmap_stats_t* stats = nullptr;   /* 可选出参：实际清掉的 4K PTE 数 */

    pages_clear_error_status pte_4kb(phyaddr_t phybase, vaddr_t vaddr_base, uint16_t count)
    {
        if (count == 0 || count > 512) {
            pr_err("OS_PGTB_FREE_VALIDATION_FAIL\n");
            return COUNT_OUT_OF_RANGE;
        }
        if (phybase % _4KB_SIZE || vaddr_base % _4KB_SIZE) return ADDRESS_NOT_ALIGNED;

        uint16_t pml4_index  = (vaddr_base >> 39) & 0x1FF;
        uint16_t pdpte_index = (vaddr_base >> 30) & 0x1FF;
        uint16_t pde_index   = (vaddr_base >> 21) & 0x1FF;
        uint16_t pte_index   = (vaddr_base >> 12) & 0x1FF;

        if (pte_index + count > 512) return TRY_TO_GET_SUB_PAGE_OF_HUGE_PAGE;

        uint64_t pml4_offset = sizeof(PageTableEntryUnion) * pml4_index;
        uint64_t pml4_addr = pml4_base + pml4_offset;
        uint64_t pml4_raw = PHYACC_READU64(pml4_addr);
        PageTableEntryUnion pml4e = { .raw = pml4_raw };
        if (!(pml4_raw & PageTableEntry::P_MASK)) {
            /* 顶层不存在：整个地址空间该槽位没有映射。 */
            return SUCCESS;
        }

        phyaddr_t pdpt_base = pml4e.pml4.pdpte_addr << 12;
        uint64_t pdpte_raw = PHYACC_READU64(pdpt_base + pdpte_index * sizeof(PageTableEntryUnion));
        if (!(pdpte_raw & PageTableEntry::P_MASK)) {
            /* 整段未映射：zap 是 no-op（与 protect_low_half_range 同口径）。 */
            return SUCCESS;
        } else {
            if (pdpte_raw & PDPTE::PS_MASK) return TRY_TO_GET_SUB_PAGE_OF_HUGE_PAGE;
        }
        phyaddr_t pde_base = align_down(pdpte_raw, _4KB_SIZE) & PHYS_ADDR_MASK;
        uint64_t pde_raw = PHYACC_READU64(pde_base + pde_index * sizeof(PageTableEntryUnion));
        if (!(pde_raw & PageTableEntry::P_MASK)) {
            /* 该 2 MiB PD 项不存在：本段没有 4K 映射可清。 */
            return SUCCESS;
        } else {
            if (pde_raw & PDE::PS_MASK) return TRY_TO_GET_SUB_PAGE_OF_HUGE_PAGE;
        }
        phyaddr_t pte_base = align_down(pde_raw, _4KB_SIZE) & PHYS_ADDR_MASK;
        PageTableEntryUnion* pte_arr = (PageTableEntryUnion*)PHYACC_VA(pte_base);
        uint64_t cleared_present = 0;
        for (uint16_t i = pte_index; i < pte_index + count; i++) {
            uint64_t raw = pte_arr[i].raw;
            if (!(raw & PageTableEntry::P_MASK)) {
                /* 已不在（部分 munmap / 从未映射）：跳过，不当作错误。
                 * 多页 chunk 的「块内某页先被 munmap」会留下空洞，teardown
                 * 仍按整块清 PTE，必须容忍这种洞。 */
                continue;
            }
            phyaddr_t pte_phyaddr = align_down(raw, _4KB_SIZE) & PHYS_ADDR_MASK;
            if (pte_phyaddr != phybase + (i - pte_index) * _4KB_SIZE)
                return CONSISTENCY_VIOLATION_WHEN_CLEAR_PAGE_TABLE_ENTRY;
            ++cleared_present;
        }
        ksetmem_64(&pte_arr[pte_index], 0, sizeof(PageTableEntryUnion) * count);
        if (stats != nullptr) stats->pte_cleared += cleared_present;
        bool all_clear = true;
        for (uint16_t i = 0; i < 512; i++) {
            if (pte_arr[i].raw) {
                all_clear = false;
                break;
            }
        }
        if (all_clear) {
            pgtable_page_free(pte_base);
            PHYACC_WRITEU64(pde_base + pde_index * sizeof(PageTableEntryUnion), 0);

            PageTableEntryUnion* pd_arr = (PageTableEntryUnion*)PHYACC_VA(pde_base);
            bool pd_all_clear = true;
            for (uint16_t i = 0; i < 512; i++) {
                if (pd_arr[i].raw) {
                    pd_all_clear = false;
                    break;
                }
            }

            if (pd_all_clear) {
                pgtable_page_free(pde_base);
                PHYACC_WRITEU64(pdpt_base + pdpte_index * sizeof(PageTableEntryUnion), 0);

                PageTableEntryUnion* pdpt_arr = (PageTableEntryUnion*)PHYACC_VA(pdpt_base);
                bool pdpt_all_clear = true;
                for (uint16_t i = 0; i < 512; i++) {
                    if (pdpt_arr[i].raw) {
                        pdpt_all_clear = false;
                        break;
                    }
                }

                if (pdpt_all_clear) {
                    pgtable_page_free(pdpt_base);
                    PHYACC_WRITEU64(pml4_base + pml4_index * sizeof(PageTableEntryUnion), 0);
                }
            }
        }
        return SUCCESS;
    }

    pages_clear_error_status pde_2mb(phyaddr_t phybase, vaddr_t vaddr_base, uint16_t count)
    {
        if (count == 0 || count > 512) {
            pr_err("AddressSpace::disable_low_half_vm_interval: out of range\n");
            return COUNT_OUT_OF_RANGE;
        }
        constexpr uint32_t _2MB_SIZE_LOCAL = 0x200000;
        if (vaddr_base % _2MB_SIZE_LOCAL) return ADDRESS_NOT_ALIGNED;

        uint16_t pml4_index  = (vaddr_base >> 39) & 0x1FF;
        uint16_t pdpte_index = (vaddr_base >> 30) & 0x1FF;
        uint16_t pde_index   = (vaddr_base >> 21) & 0x1FF;

        if (pde_index + count > 512) return COUNT_OUT_OF_RANGE;

        uint64_t pml4_offset = sizeof(PageTableEntryUnion) * pml4_index;
        uint64_t pml4_addr = pml4_base + pml4_offset;
        uint64_t pml4_raw = PHYACC_READU64(pml4_addr);
        PageTableEntryUnion pml4e = { .raw = pml4_raw };

        phyaddr_t pdpt_base = pml4e.pml4.pdpte_addr << 12;
        uint64_t pdpte_raw = PHYACC_READU64(pdpt_base + pdpte_index * sizeof(PageTableEntryUnion));

        if (!(pdpte_raw & PageTableEntry::P_MASK)) {
            return TRY_TO_GET_SUB_PAGE_OF_NOT_PRESENT_PAGE;
        } else {
            if (pdpte_raw & PDPTE::PS_MASK) return TRY_TO_GET_SUB_PAGE_OF_HUGE_PAGE;
        }

        phyaddr_t pde_base = align_down(pdpte_raw, _4KB_SIZE) & PHYS_ADDR_MASK;

        uint64_t expected_2mb = phybase / _2MB_SIZE_LOCAL;
        PageTableEntryUnion* pd_arr = (PageTableEntryUnion*)PHYACC_VA(pde_base);
        for (int i = 0; i < count; i++) {
            uint64_t raw = pd_arr[pde_index + i].raw;
            if (!(raw & PDE::PS_MASK)) {
                return CONSISTENCY_VIOLATION_WHEN_CLEAR_PAGE_TABLE_ENTRY;
            }
            uint64_t pde_phyaddr = align_down(raw, _2MB_SIZE_LOCAL) & PHYS_ADDR_MASK;
            if (pde_phyaddr != (expected_2mb + i) * _2MB_SIZE_LOCAL) {
                return CONSISTENCY_VIOLATION_WHEN_CLEAR_PAGE_TABLE_ENTRY;
            }
        }
        ksetmem_64(&pd_arr[pde_index], 0, sizeof(PageTableEntryUnion) * count);
        if (stats != nullptr) stats->pte_cleared += static_cast<uint64_t>(count) * 512ull;
        if (will_invalidate_soon) {
            for (int i = 0; i < count; i++) {
                vaddr_t va = vaddr_base + (vaddr_t)i * _2MB_SIZE_LOCAL;
                (void)va;   // 与拆分前一致：此路径历史上未发 invlpg
            }
        }

        bool pde_all_empty = true;
        for (int i = 0; i < 512; i++) {
            if (pd_arr[i].raw) {
                pde_all_empty = false;
                break;
            }
        }
        if (!pde_all_empty) return SUCCESS;

        pgtable_page_free(pde_base);
        PHYACC_WRITEU64(pdpt_base + pdpte_index * sizeof(PageTableEntryUnion), 0);

        PageTableEntryUnion* pdpt_arr = (PageTableEntryUnion*)PHYACC_VA(pdpt_base);
        bool pdpt_all_empty = true;
        for (int i = 0; i < 512; i++) {
            if (pdpt_arr[i].raw) {
                pdpt_all_empty = false;
                break;
            }
        }
        if (!pdpt_all_empty) return SUCCESS;

        pgtable_page_free(pdpt_base);
        PHYACC_WRITEU64(pml4_base + pml4_index * sizeof(PageTableEntryUnion), 0);
        return SUCCESS;
    }

    pages_clear_error_status pdpte_1gb(phyaddr_t phybase, vaddr_t vaddr_base, uint64_t count)
    {
        if (count == 0 || count > 512) {
            pr_err("AddressSpace::disable_low_half_vm_interval::_4lv_pdpte_1GB_entries_clear: invalid count\n");
            return COUNT_OUT_OF_RANGE;
        }
        constexpr uint64_t _1GB_SIZE_LOCAL = 0x40000000ULL;
        if (vaddr_base % _1GB_SIZE_LOCAL) return ADDRESS_NOT_ALIGNED;

        uint16_t pml4_index  = (vaddr_base >> 39) & 0x1FF;
        uint16_t pdpte_index = (vaddr_base >> 30) & 0x1FF;

        if (pdpte_index + count > 512) return COUNT_OUT_OF_RANGE;

        uint64_t pml4_offset = sizeof(PageTableEntryUnion) * pml4_index;
        uint64_t pml4_addr = pml4_base + pml4_offset;
        uint64_t pml4_raw = PHYACC_READU64(pml4_addr);
        PageTableEntryUnion pml4e = { .raw = pml4_raw };

        phyaddr_t pdpt_base = pml4e.pml4.pdpte_addr << 12;

        uint64_t expected_1gb = phybase / _1GB_SIZE_LOCAL;
        PageTableEntryUnion* pdpt_arr = (PageTableEntryUnion*)PHYACC_VA(pdpt_base);
        for (uint16_t i = 0; i < count; i++) {
            uint64_t raw = pdpt_arr[pdpte_index + i].raw;
            if (!(raw & PDPTE::PS_MASK)) return CONSISTENCY_VIOLATION_WHEN_CLEAR_PAGE_TABLE_ENTRY;
            uint64_t pdpte_phyaddr = align_down(raw, _1GB_SIZE_LOCAL) & PHYS_ADDR_MASK;
            if (pdpte_phyaddr != (expected_1gb + i) * _1GB_SIZE_LOCAL)
                return CONSISTENCY_VIOLATION_WHEN_CLEAR_PAGE_TABLE_ENTRY;
        }
        ksetmem_64(&pdpt_arr[pdpte_index], 0, sizeof(PageTableEntryUnion) * count);
        if (stats != nullptr)
            stats->pte_cleared += static_cast<uint64_t>(count) * 512ull * 512ull;
        for (uint16_t i = 0; i < count; i++) {
            if (will_invalidate_soon) {
                vaddr_t va = vaddr_base + (vaddr_t)i * _1GB_SIZE_LOCAL;
                asm volatile("invlpg %0" : : "m"(va));
            }
        }

        bool pdpt_all_empty = true;
        for (uint16_t i = 0; i < 512; i++) {
            if (pdpt_arr[i].raw) {
                pdpt_all_empty = false;
                break;
            }
        }
        if (!pdpt_all_empty) return SUCCESS;

        pgtable_page_free(pdpt_base);
        PHYACC_WRITEU64(pml4_base + pml4_index * sizeof(PageTableEntryUnion), 0);
        return SUCCESS;
    }
};

uint64_t min_u64(uint64_t a, uint64_t b) { return a < b ? a : b; }

}  // namespace

KURD_t AddressSpace::enable_low_half_vm_interval(vm_interval interval,
                                                 vm_map_stats_t* stats)
{
    if (stats != nullptr) *stats = vm_map_stats_t{};
    KURD_t success = default_success();
    KURD_t fail = default_fail();
    KURD_t fatal = default_fatal();
    success.event_code = EVENT_CODE_ENABLE_VMENTRY;
    fail.event_code = EVENT_CODE_ENABLE_VMENTRY;
    fatal.event_code = EVENT_CODE_ENABLE_VMENTRY;

    vaddr_t curr_vaddr = interval.vbase();
    phyaddr_t curr_paddr = interval.pbase();
    vaddr_t end_vaddr = interval.vbase() + interval.byte_cnt();
    bool is_reach_va_bottom = false;
    if (curr_vaddr < ADDR_VM_BOTTOM) {
        uint32_t gap = ADDR_VM_BOTTOM - curr_vaddr;
        curr_vaddr = ADDR_VM_BOTTOM;
        curr_paddr += gap;
        is_reach_va_bottom = true;
    }
    if (curr_vaddr >= end_vaddr ||
        end_vaddr > (pglv_4_or_5 ? PAGE_LV4_USERSPACE_SIZE : PAGE_LV5_USERSPACE_SIZE) ||
        curr_vaddr % _4KB_SIZE ||
        end_vaddr % _4KB_SIZE) {
        fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY;
        return fail;
    }

    lowhalf_enable_ctx ctx{};
    ctx.access = interval.access;
    ctx.cache = cache_strategy_to_idx(interval.access.cache_strategy);
    ctx.pml4_base = pml4_phybase;
    ctx.kernel_space = (this == gKernelSpace);
    ctx.stats = stats;

    seg_to_pages_info_pakage_t package = interval.to_pages_info();
    uint16_t contain = 0;
    if (pglv_4_or_5 == PAGE_TBALE_LV::LV_4) {
        spinrwlock_interrupt_about_write_guard lock_guard(lock);
        for (int i = 0; i < 5; i++) {
            auto& entry = package.entryies[i];
            if (entry.num_of_pages == 0) continue;
            uint64_t psize = entry.page_size_in_byte;
            if (psize == 0) goto page_size_invalid;
            if ((entry.vbase % psize) != 0 || (entry.phybase % psize) != 0) {
                fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY;
                goto bad_vmentry_unlock;
            }
            switch (entry.page_size_in_byte) {
            case _1GB_SIZE: {
                uint64_t left = entry.num_of_pages;
                uint16_t pdpte_idx = (entry.vbase / _1GB_SIZE) & 0x1FF;
                uint64_t processed = 0;
                while (left > 0) {
                    uint16_t this_count = static_cast<uint16_t>(min_u64(left, 512 - pdpte_idx));
                    phyaddr_t this_phybase = entry.phybase + processed * _1GB_SIZE;
                    vaddr_t this_vbase = entry.vbase + processed * _1GB_SIZE;
                    contain = ctx.pdpte_1gb(this_phybase, this_vbase, this_count);
                    if (contain == OS_OUT_OF_MEMORY) goto pages_runout_chech;
                    if (contain != 0) goto sub_step_invalid;
                    left -= this_count;
                    processed += this_count;
                    pdpte_idx = 0;
                }
                break;
            }
            case _2MB_SIZE: {
                uint64_t left = entry.num_of_pages;
                uint16_t pde_idx = (entry.vbase / _2MB_SIZE) & 0x1FF;
                uint64_t processed = 0;
                while (left > 0) {
                    uint16_t this_count = static_cast<uint16_t>(min_u64(left, 512 - pde_idx));
                    phyaddr_t this_phybase = entry.phybase + processed * _2MB_SIZE;
                    vaddr_t this_vbase = entry.vbase + processed * _2MB_SIZE;
                    contain = ctx.pde_2mb(this_phybase, this_vbase, this_count);
                    if (contain == OS_OUT_OF_MEMORY) goto pages_runout_chech;
                    if (contain != 0) goto sub_step_invalid;
                    left -= this_count;
                    processed += this_count;
                    pde_idx = 0;
                }
                break;
            }
            case _4KB_SIZE: {
                uint64_t left = entry.num_of_pages;
                uint16_t pte_idx = (entry.vbase / _4KB_SIZE) & 0x1FF;
                uint64_t processed = 0;
                while (left > 0) {
                    uint16_t this_count = static_cast<uint16_t>(min_u64(left, 512 - pte_idx));
                    phyaddr_t this_phybase = entry.phybase + processed * _4KB_SIZE;
                    vaddr_t this_vbase = entry.vbase + processed * _4KB_SIZE;
                    contain = ctx.pte_4kb(this_phybase, this_vbase, this_count);
                    if (contain == OS_OUT_OF_MEMORY) goto pages_runout_chech;
                    if (contain != 0) goto sub_step_invalid;
                    left -= this_count;
                    processed += this_count;
                    pte_idx = 0;
                }
                break;
            }
            default:
                goto page_size_invalid;
            }
        }
        occupyied_size += (end_vaddr - curr_vaddr);
        goto success;
    } else {
        fail.reason = COMMON_FAIL_REASONS::REASON_CODE_NOT_SUPPORT_LV5_PAGING;
    }

success:
    if (is_reach_va_bottom) {
        success.result = result_code::SUCCESS_BUT_SIDE_AFFECTS;
        success.reason = enable_vmentry_results::SUCCESS_BUT_SIDE_AFFECTS::REASON_CODE_MAP_LOW_16K;
    }
    return success;
page_size_invalid:
    fatal.reason = COMMON_FATAL_REASONS::REASON_CODE_INVALID_PAGE_SIZE;
    return fatal;
bad_vmentry_unlock:
    return fail;
sub_step_invalid:
    fatal.reason = COMMON_FATAL_REASONS::REASON_CODE_TRY_TO_GET_SUB_PAGE_IN_ATOM_PAGE;
pages_runout_chech:
    /* 页表页分配失败：不能返回 KURD_t()——它的 result==SUCCESS，#PF 会把
     * 「一页都没映射」当成功 resume，随后无限重复缺页。 */
    fatal.reason = COMMON_FATAL_REASONS::REASON_CODE_PAGES_SET_FALT;
    return fatal;
}

KURD_t AddressSpace::disable_low_half_vm_interval(vm_interval interval,
                                                  vm_unmap_stats_t* stats)
{
    if (stats != nullptr) *stats = vm_unmap_stats_t{};
    KURD_t success = default_success();
    KURD_t fail = default_fail();
    KURD_t fatal = default_fatal();
    success.event_code = EVENT_CODE_DISABLE_VMENTRY;
    fail.event_code = EVENT_CODE_DISABLE_VMENTRY;
    fatal.event_code = EVENT_CODE_DISABLE_VMENTRY;

    vaddr_t end_vaddr = interval.vbase() + interval.byte_cnt();
    if (interval.vbase() >= end_vaddr ||
        end_vaddr > (pglv_4_or_5 ? PAGE_LV4_USERSPACE_SIZE : PAGE_LV5_USERSPACE_SIZE) ||
        interval.pbase() < 16 * _4KB_SIZE) {
        fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY;
        return fail;
    }

    uint64_t currunt_roottb_phyaddr = 0;
    asm volatile("mov %%cr3, %0" : "=r"(currunt_roottb_phyaddr));
    lowhalf_clear_ctx ctx{};
    ctx.pml4_base = pml4_phybase;
    ctx.will_invalidate_soon =
        align_down(currunt_roottb_phyaddr, _4KB_SIZE) == this->pml4_phybase;
    ctx.stats = stats;

    seg_to_pages_info_pakage_t package = interval.to_pages_info();
    pages_clear_error_status clear_status = SUCCESS;
    if (pglv_4_or_5 == PAGE_TBALE_LV::LV_4) {
        spinrwlock_interrupt_about_write_guard lock_guard(lock);
        switch (package.congruence_level) {
        case congruence_level_1gb: {
            for (int i = 0; i < 5; i++) {
                auto& entry = package.entryies[i];
                if (entry.num_of_pages == 0) continue;
                uint64_t psize = entry.page_size_in_byte;
                if (psize == 0) goto page_size_invalid;
                if ((entry.vbase % psize) != 0 || (entry.phybase % psize) != 0) {
                    fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY;
                    goto bad_vmentry_unlock;
                }
                switch (entry.page_size_in_byte) {
                case _1GB_SIZE: {
                    uint64_t left = entry.num_of_pages;
                    uint16_t pdpte_idx = (entry.vbase / _1GB_SIZE) & 0x1FF;
                    uint64_t processed = 0;
                    while (left > 0) {
                        uint16_t this_count = static_cast<uint16_t>(min_u64(left, 512 - pdpte_idx));
                        phyaddr_t this_phybase = entry.phybase + processed * _1GB_SIZE;
                        vaddr_t this_vbase = entry.vbase + processed * _1GB_SIZE;
                        clear_status = ctx.pdpte_1gb(this_phybase, this_vbase, this_count);
                        if (clear_status != pages_clear_error_status::SUCCESS) goto sub_step_invalid;
                        left -= this_count;
                        processed += this_count;
                        pdpte_idx = 0;
                    }
                    break;
                }
                case _2MB_SIZE: {
                    clear_status = ctx.pde_2mb(entry.phybase, entry.vbase,
                                               static_cast<uint16_t>(entry.num_of_pages));
                    if (clear_status != pages_clear_error_status::SUCCESS) goto sub_step_invalid;
                    break;
                }
                case _4KB_SIZE: {
                    clear_status = ctx.pte_4kb(entry.phybase, entry.vbase,
                                               static_cast<uint16_t>(entry.num_of_pages));
                    if (clear_status != pages_clear_error_status::SUCCESS) goto sub_step_invalid;
                    break;
                }
                default:
                    goto page_size_invalid;
                }
            }
            break;
        }
        case congruence_level_2mb: {
            for (int i = 0; i < 5; i++) {
                auto& entry = package.entryies[i];
                if (entry.num_of_pages == 0) continue;
                uint64_t psize = entry.page_size_in_byte;
                if (psize == 0) goto page_size_invalid;
                if ((entry.vbase % psize) != 0 || (entry.phybase % psize) != 0) {
                    fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY;
                    goto bad_vmentry_unlock;
                }
                switch (entry.page_size_in_byte) {
                case _2MB_SIZE: {
                    for (uint64_t j = 0; j < entry.num_of_pages; j++) {
                        clear_status = ctx.pde_2mb(entry.phybase + j * _2MB_SIZE,
                                                   entry.vbase + j * _2MB_SIZE, 1);
                        if (clear_status != pages_clear_error_status::SUCCESS) goto sub_step_invalid;
                    }
                    break;
                }
                case _4KB_SIZE: {
                    clear_status = ctx.pte_4kb(entry.phybase, entry.vbase,
                                               static_cast<uint16_t>(entry.num_of_pages));
                    if (clear_status != pages_clear_error_status::SUCCESS) goto sub_step_invalid;
                    break;
                }
                default:
                    goto page_size_invalid;
                }
            }
            break;
        }
        case congruence_level_4kb: {
            for (int i = 0; i < 5; i++) {
                auto& entry = package.entryies[i];
                if (entry.page_size_in_byte != _4KB_SIZE) continue;
                for (uint64_t j = 0; j < entry.num_of_pages; j++) {
                    clear_status = ctx.pte_4kb(entry.phybase + j * _4KB_SIZE,
                                               entry.vbase + j * _4KB_SIZE, 1);
                    if (clear_status != pages_clear_error_status::SUCCESS) goto sub_step_invalid;
                }
            }
            break;
        }
        default:
            goto page_size_invalid;
        }
        occupyied_size -= interval.byte_cnt();
        goto success;
    } else {
        fail.reason = COMMON_FAIL_REASONS::REASON_CODE_NOT_SUPPORT_LV5_PAGING;
        return fail;
    }

success:
    return success;
page_size_invalid:
    fatal.reason = COMMON_FATAL_REASONS::REASON_CODE_INVALID_PAGE_SIZE;
    return fatal;
bad_vmentry_unlock:
    return fail;
sub_step_invalid:
    switch (clear_status) {
    case pages_clear_error_status::TRY_TO_CLEAR_UNPRESENT_PAGE:
        fatal.reason = disable_vmentry_results::FATAL_REASONS::REASON_CODE_TRY_TO_CLEAR_UNPRESENT_PAGE;
        break;
    case pages_clear_error_status::TRY_TO_GET_SUB_PAGE_OF_HUGE_PAGE:
        fatal.reason = COMMON_FATAL_REASONS::REASON_CODE_TRY_TO_GET_SUB_PAGE_IN_ATOM_PAGE;
        break;
    case pages_clear_error_status::CONSISTENCY_VIOLATION_WHEN_CLEAR_PAGE_TABLE_ENTRY:
        fatal.reason = disable_vmentry_results::FATAL_REASONS::REASON_CODE_CONSISTENCY_VIOLATION_WHEN_CLEAR_PAGE_TABLE_ENTRY;
        break;
    default:
        fatal.reason = disable_vmentry_results::FATAL_REASONS::REASON_CODE_OTHER_PAGES_SET_FATAL;
    }
    return fatal;
}

/* ── TLB 失效（R-07）：当前 AS 逐页 invlpg；非当前 AS INVPCID type 3 ──
 * 与 protect_low_half_range 同口径；不改页表、不动 occupied_size。 */
KURD_t AddressSpace::invalidate_low_half_range(uint64_t vpn, uint64_t npages)
{
    KURD_t success = default_success();
    KURD_t fail = default_fail();
    success.event_code = EVENT_CODE_INVALIDATE_TLB;
    fail.event_code = EVENT_CODE_INVALIDATE_TLB;

    if (pglv_4_or_5 != PAGE_TBALE_LV::LV_4) {
        fail.reason = COMMON_FAIL_REASONS::REASON_CODE_NOT_SUPPORT_LV5_PAGING;
        return fail;
    }
    if (npages == 0) return success;
    if (vpn > (UINT64_MAX >> 12) || npages > (UINT64_MAX >> 12) - vpn) {
        fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY;
        return fail;
    }
    const uint64_t start_vaddr = vpn << 12;
    const uint64_t end_vaddr   = start_vaddr + (npages << 12);
    if (start_vaddr < ADDR_VM_BOTTOM || end_vaddr > PAGE_LV4_USERSPACE_SIZE) {
        fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY;
        return fail;
    }

    /* 两阶段：持 AS 写锁递增 epoch + 快照持有位图；出锁后再做本地刷新与
     * 定向远端 IPI/等 ACK（持 AS 叶锁发阻塞 IPI 会违反锁纪律/v4 R3）。 */
    uint64_t target_mask[TLB_CPU_MASK_WORDS];
    uint64_t epoch = 0;
    {
        spinrwlock_interrupt_about_write_guard lock_guard(lock);
        epoch = tlb_invalidate_prepare(target_mask);
    }
    tlb_invalidate_execute(vpn, npages, epoch, target_mask);
    return success;
}

/* ════════════════════════════════════════════════════════════════════════
 * protect_low_half_range — 只改 access / cache 位，保留 ppn
 *
 * 为什么直接写 PTE 而不是复用 enable_low_half_vm_interval：
 *   · enable 需要 paddr（它把整页重新填一遍），而 blob 页不在 proxy.pages 里，
 *     调用方根本拿不到 paddr；走 vaddr_to_paddr 还要为每页多做一次 walk。
 *   · enable 会重写 present / accessed / dirty 等位，本身也会动 pages_set 统计
 *     和 occupied_size；mprotect 不应该改占用账目。
 * 所以这里做一次只读 walk + 原位改写：
 *   · 上级表项不存在 → 该页未映射，跳过（不是错误）；
 *   · 命中 1GB / 2MB 大页 → 失败（无法在不拆页的前提下只改子范围权限）；
 *   · 4KB 页 present → 保留 page_addr / accessed / dirty / reserved，
 *     只改 RW / US / XD / PAT / PWT / PCD / global。
 *
 * TLB 方案：
 *   · CR3 正好是本 AS 时，逐页 invlpg（精确、开销与页数线性）；
 *   · 否则不能用 invlpg（它只作用于当前 CR3），退化为 INVPCID type 2
 *     （all-context，忽略 PCID）。用户页 is_global=0，所以整机失效不会漏。
 *     调用方若日后在别的 AS 上下文中调用，应自行评估 shootdown 成本。
 *
 * 不分配页、不改 VMA、不更新 occupied_size。
 * ════════════════════════════════════════════════════════════════════════ */
KURD_t AddressSpace::protect_low_half_range(uint64_t vpn, uint64_t npages,
                                             pgaccess access)
{
    KURD_t success = default_success();
    KURD_t fail = default_fail();
    KURD_t fatal = default_fatal();
    success.event_code = EVENT_CODE_ENABLE_VMENTRY;
    fail.event_code = EVENT_CODE_ENABLE_VMENTRY;
    fatal.event_code = EVENT_CODE_ENABLE_VMENTRY;

    if (pglv_4_or_5 != PAGE_TBALE_LV::LV_4) {
        fail.reason = COMMON_FAIL_REASONS::REASON_CODE_NOT_SUPPORT_LV5_PAGING;
        return fail;
    }
    if (npages == 0) return success;                 /* 空范围 = no-op */
    if (vpn > (UINT64_MAX >> 12) || npages > (UINT64_MAX >> 12) - vpn) {
        fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY;
        return fail;
    }
    const uint64_t start_vaddr = vpn << 12;
    const uint64_t end_vaddr   = start_vaddr + (npages << 12);
    if (start_vaddr < ADDR_VM_BOTTOM || end_vaddr > PAGE_LV4_USERSPACE_SIZE) {
        fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY;
        return fail;
    }

    const cache_table_idx_struct_t cache =
        cache_strategy_to_idx(access.cache_strategy);

    uint64_t target_mask[TLB_CPU_MASK_WORDS];
    uint64_t epoch = 0;

    {
        spinrwlock_interrupt_about_write_guard lock_guard(lock);

        for (uint64_t i = 0; i < npages; ++i) {
            const uint64_t cur_vpn = vpn + i;

            /* 每页从 PML4 重新走：范围一般不跨页表边界，但按页独立最稳。 */
            const uint16_t pml4_index  = (cur_vpn >> 27) & 0x1FF;
            const uint16_t pdpte_index = (cur_vpn >> 18) & 0x1FF;
            const uint16_t pde_index   = (cur_vpn >> 9)  & 0x1FF;
            const uint16_t pte_index   =  cur_vpn        & 0x1FF;

            const uint64_t pml4_addr =
                pml4_phybase + pml4_index * sizeof(PageTableEntryUnion);
            const uint64_t pml4_raw = PHYACC_READU64(pml4_addr);
            if (!(pml4_raw & PageTableEntry::P_MASK)) continue;   /* 未映射 */
            const PageTableEntryUnion pml4e = { .raw = pml4_raw };

            const phyaddr_t pdpt_base = (pml4e.pml4.pdpte_addr << 12) & PHYS_ADDR_MASK;
            const uint64_t pdpte_addr =
                pdpt_base + pdpte_index * sizeof(PageTableEntryUnion);
            const uint64_t pdpte_raw = PHYACC_READU64(pdpte_addr);
            if (!(pdpte_raw & PageTableEntry::P_MASK)) continue;
            if (pdpte_raw & PDPTE::PS_MASK) goto huge_page_unsupported;  /* 1GB */

            const PageTableEntryUnion pdpte = { .raw = pdpte_raw };
            const phyaddr_t pde_base = (pdpte.pdpte.PD_addr << 12) & PHYS_ADDR_MASK;
            const uint64_t pde_addr = pde_base + pde_index * sizeof(PageTableEntryUnion);
            const uint64_t pde_raw = PHYACC_READU64(pde_addr);
            if (!(pde_raw & PageTableEntry::P_MASK)) continue;
            if (pde_raw & PDE::PS_MASK) goto huge_page_unsupported;       /* 2MB */

            const PageTableEntryUnion pde = { .raw = pde_raw };
            const phyaddr_t pt_base = (pde.pde.pt_addr << 12) & PHYS_ADDR_MASK;
            const uint64_t pte_addr = pt_base + pte_index * sizeof(PageTableEntryUnion);
            const uint64_t pte_raw = PHYACC_READU64(pte_addr);
            if (!(pte_raw & PageTableEntry::P_MASK)) continue;   /* 未映射：跳过 */

            PageTableEntryUnion np = { .raw = pte_raw };   /* 保留 page_addr 等 */
            np.pte.RWbit        = access.is_writeable;
            np.pte.KERNELbit    = !access.is_kernel;
            np.pte.EXECUTE_DENY = !access.is_executable;
            np.pte.global       = access.is_global;
            np.pte.PWT          = cache.PWT;
            np.pte.PCD          = cache.PCD;
            np.pte.PAT          = cache.PAT;
            PHYACC_WRITEU64(pte_addr, np.raw);
        }
        /* 权限 PTE 全部写完（仍持写锁）后发布 epoch + 快照目标核。 */
        epoch = tlb_invalidate_prepare(target_mask);
    }

    /* 出 AS 锁：本地精确刷新 + 定向远端 shootdown，等全部 ACK 才返回。 */
    tlb_invalidate_execute(vpn, npages, epoch, target_mask);
    return success;

huge_page_unsupported:
    /* 大页无法在不拆分的前提下只改子范围权限；调用方应先避免大页 VMA。 */
    fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY_CANT_SPLIT;
    return fail;
}

/* ════════════════════════════════════════════════════════════════════════
 * scan_clear_pte_dirty — 扫描并清除 4K present PTE 的 D 位（0.2.2.5 D0-1）
 *
 * 与 protect_low_half_range 同口径的边界校验与错误 KURD：
 *   · 只接受 4 级页表、页对齐范围（vpn/npages 参数本身按页号给出）、
 *     低半用户区 [ADDR_VM_BOTTOM, PAGE_LV4_USERSPACE_SIZE)；
 *   · 上级表项缺页 = 未映射跳过（非法）；1GB/2MB 大页 = FAIL
 *     BAD_VMENTRY_CANT_SPLIT（无法在不清掉子页表的前提下精确处理）；
 *   · 只改 PTEEntry.dirty 位（PageTableEntryUnion.pte.dirty），保留 present/
 *     ppn/RW/US/XD/cache/accessed/global，不动 occupied_size 与 stats。
 *
 * 两阶段：AS 写锁内只做页表 CRT 扫描/清位与批量记录（不分配、不发 IPI）；
 * 出锁后对已清 D 的连续 vpn 区间调用 invalidate_low_half_range（其自身再次
 * 持 AS 写锁发布 epoch，出锁后做本地刷新 + 跨核 shootdown 等 ACK）。
 * 清 D 后不失效 TLB 会让处理器继续用缓存的 dirty=1 项，后续 store 不再回写
 * D 位，因此 TLB 失效必须完成。
 * ════════════════════════════════════════════════════════════════════════ */
KURD_t AddressSpace::scan_clear_pte_dirty(uint64_t vpn, uint64_t npages,
                                          uint64_t* out_vpns, uint32_t cap,
                                          uint64_t* cursor, uint32_t* out_count)
{
    KURD_t success = default_success();
    KURD_t fail = default_fail();
    success.event_code = EVENT_CODE_INVALIDATE_TLB;
    fail.event_code = EVENT_CODE_INVALIDATE_TLB;

    if (out_count != nullptr) *out_count = 0;
    if (pglv_4_or_5 != PAGE_TBALE_LV::LV_4) {
        fail.reason = COMMON_FAIL_REASONS::REASON_CODE_NOT_SUPPORT_LV5_PAGING;
        return fail;
    }
    if (cursor == nullptr || out_count == nullptr || out_vpns == nullptr ||
        cap == 0) {
        fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY;
        return fail;
    }
    if (npages == 0) {
        *cursor = vpn;
        return success;
    }
    if (vpn > (UINT64_MAX >> 12) || npages > (UINT64_MAX >> 12) - vpn) {
        fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY;
        return fail;
    }
    const uint64_t start_vaddr = vpn << 12;
    const uint64_t end_vaddr   = start_vaddr + (npages << 12);
    if (start_vaddr < ADDR_VM_BOTTOM || end_vaddr > PAGE_LV4_USERSPACE_SIZE) {
        fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY;
        return fail;
    }

    const uint64_t end_vpn = vpn + npages;
    uint64_t cur = *cursor;
    if (cur < vpn) cur = vpn;
    if (cur >= end_vpn) {
        *cursor = end_vpn;
        return success;
    }

    uint32_t n = 0;
    bool huge = false;
    {
        spinrwlock_interrupt_about_write_guard lock_guard(lock);

        while (cur < end_vpn) {
            const uint16_t pml4_index  = (cur >> 27) & 0x1FF;
            const uint16_t pdpte_index = (cur >> 18) & 0x1FF;
            const uint16_t pde_index   = (cur >> 9)  & 0x1FF;
            const uint16_t pte_index   =  cur        & 0x1FF;

            const uint64_t pml4_addr =
                pml4_phybase + pml4_index * sizeof(PageTableEntryUnion);
            const uint64_t pml4_raw = PHYACC_READU64(pml4_addr);
            if (!(pml4_raw & PageTableEntry::P_MASK)) { ++cur; continue; }
            const PageTableEntryUnion pml4e = { .raw = pml4_raw };

            const phyaddr_t pdpt_base = (pml4e.pml4.pdpte_addr << 12) & PHYS_ADDR_MASK;
            const uint64_t pdpte_addr =
                pdpt_base + pdpte_index * sizeof(PageTableEntryUnion);
            const uint64_t pdpte_raw = PHYACC_READU64(pdpte_addr);
            if (!(pdpte_raw & PageTableEntry::P_MASK)) { ++cur; continue; }
            if (pdpte_raw & PDPTE::PS_MASK) { huge = true; break; }

            const PageTableEntryUnion pdpte = { .raw = pdpte_raw };
            const phyaddr_t pde_base = (pdpte.pdpte.PD_addr << 12) & PHYS_ADDR_MASK;
            const uint64_t pde_addr = pde_base + pde_index * sizeof(PageTableEntryUnion);
            const uint64_t pde_raw = PHYACC_READU64(pde_addr);
            if (!(pde_raw & PageTableEntry::P_MASK)) { ++cur; continue; }
            if (pde_raw & PDE::PS_MASK) { huge = true; break; }

            const PageTableEntryUnion pde = { .raw = pde_raw };
            const phyaddr_t pt_base = (pde.pde.pt_addr << 12) & PHYS_ADDR_MASK;
            const uint64_t pte_addr = pt_base + pte_index * sizeof(PageTableEntryUnion);
            const uint64_t pte_raw = PHYACC_READU64(pte_addr);
            if (!(pte_raw & PageTableEntry::P_MASK)) { ++cur; continue; }

            PageTableEntryUnion pte = { .raw = pte_raw };
            if (!pte.pte.dirty) { ++cur; continue; }

            /* cap 满：停在这条尚未清位的 dirty PTE 上，留给下一批，避免
             * 「已清 D 但没记进 out_vpns」导致宿主漏标脏。 */
            if (n >= cap) break;

            pte.pte.dirty = 0;
            PHYACC_WRITEU64(pte_addr, pte.raw);
            if (out_vpns != nullptr) out_vpns[n] = cur;
            ++n;
            ++cur;
        }
    }

    *out_count = n;
    /* 若因 cap 满停在 cur<end_vpn 则 *cursor 就是那条未清 dirty vpn；若正常
     * 扫完 cur==end_vpn；huge 时 cur 指向命中的大页 vpn。 */
    *cursor = cur;

    /* 出 AS 写锁：对本次已清 D 的连续 vpn 区间做 TLB 失效（本地精确刷新 +
     * 定向跨核 shootdown 等 ACK）。out_vpns 按扫描升序，天然有序。 */
    KURD_t inv_err = success;
    bool inv_failed = false;
    uint32_t i = 0;
    while (i < n) {
        const uint64_t r_start = out_vpns[i];
        uint64_t r_len = 1;
        while (i + r_len < n &&
               out_vpns[i + r_len] == r_start + r_len) {
            ++r_len;
        }
        KURD_t ik = invalidate_low_half_range(r_start, r_len);
        if (!inv_failed && error_kurd(ik)) {
            inv_err = ik;
            inv_failed = true;
        }
        i += static_cast<uint32_t>(r_len);
    }

    if (huge) {
        fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY_CANT_SPLIT;
        return fail;
    }
    return inv_failed ? inv_err : success;
}
