/* ════════════════════════════════════════════════════════════════════════
 * user/user_mem.cpp — 内核态安全访问用户内存（0.1 第一版）
 *
 * 为什么不用 AddressSpace::vaddr_to_paddr：
 *   它只走低半区四级、且 4 KiB 叶子分支没有把 PTE 的物理地址/权限位带出来
 *   （返回的是 VA 的形状），不足以判断 present/user/writable。这里直接按
 *   「本进程 AS 根 + PHYACC 读页表项」做一次显式 walk，权限判据只有一处。
 *
 * 与 #PF 懒分配的关系：本文件**不补页**。PTE 不存在就 -EFAULT，绝不在这里
 * 触发缺页（内核态 #PF 会 panic，正是本原语要避免的事）。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user/user_mem.h"

#include <stdint.h>

#include "Scheduler/process.h"                    // process / AddressSpace*
#include "memory/AddresSpace.h"                   // get_root_table_phybase()
#include "memory/main_phyaddr_access_window.h"    // PHYACC_VA / PHYACC_READU64
#include "ummu/process_vm_table.h"                // USER_VA_ARENA_TOP
#include "user/uproc.h"                           // uproc::fail / ev / errno

namespace {

/* x86-64 4 KiB 页表项位（SDM Vol 3A §4.5）。 */
constexpr uint64_t PTE_P   = 1ull << 0;
constexpr uint64_t PTE_RW  = 1ull << 1;
constexpr uint64_t PTE_US  = 1ull << 2;
constexpr uint64_t PTE_PS  = 1ull << 7;      // PDE/PDPTE 大页标志
constexpr uint64_t PTE_ADDR_MASK = 0x000FFFFFFFFFF000ull;

struct leaf_pte {
    uint64_t raw = 0;
    uint64_t page_off = 0;
};

/* 走当前进程 AS 的页表，取 4 KiB 叶子 PTE。途中任一上级不存在 / 大页 /
 * 非用户页 → false。 */
bool walk_user_pte(AddressSpace* as, uint64_t va, leaf_pte& out)
{
    if (as == nullptr) return false;
    const uint64_t root = as->get_root_table_phybase();
    if (root == 0) return false;

    const uint64_t pml4e = PHYACC_READU64(root + ((va >> 39) & 511) * 8);
    if ((pml4e & PTE_P) == 0 || (pml4e & PTE_PS) != 0) return false;

    const uint64_t pdpt = pml4e & PTE_ADDR_MASK;
    const uint64_t pdpte = PHYACC_READU64(pdpt + ((va >> 30) & 511) * 8);
    if ((pdpte & PTE_P) == 0) return false;
    if ((pdpte & PTE_PS) != 0) return false;              // 1 GiB 叶子不支持

    const uint64_t pd = pdpte & PTE_ADDR_MASK;
    const uint64_t pde = PHYACC_READU64(pd + ((va >> 21) & 511) * 8);
    if ((pde & PTE_P) == 0) return false;
    if ((pde & PTE_PS) != 0) return false;                // 2 MiB 叶子不支持

    const uint64_t pt = pde & PTE_ADDR_MASK;
    const uint64_t pte = PHYACC_READU64(pt + ((va >> 12) & 511) * 8);
    if ((pte & PTE_P) == 0) return false;

    out.raw = pte;
    out.page_off = va & 0xFFFull;
    return true;
}

bool user_range_ok(uint64_t va, uint64_t n)
{
    if (va >= USER_VA_ARENA_TOP) return false;
    if (n == 0) return false;
    if (n > USER_VA_ARENA_TOP - va) return false;         // 溢出
    return true;
}

}  // namespace

namespace user_mem {

KURD_t write_u64(process* p, uint64_t user_va, uint64_t value)
{
    if (p == nullptr) return uproc::fail(uproc::EFAULT, uproc::ev::COPY);
    if (!user_range_ok(user_va, sizeof(uint64_t)))
        return uproc::fail(uproc::EFAULT, uproc::ev::COPY);
    if ((user_va & 7ull) != 0 || (user_va & 0xFFFull) > 0xFF8ull)
        return uproc::fail(uproc::EFAULT, uproc::ev::COPY);   // 不允许跨页

    leaf_pte pte;
    if (!walk_user_pte(p->as, user_va, pte))
        return uproc::fail(uproc::EFAULT, uproc::ev::COPY);
    if ((pte.raw & PTE_US) == 0 || (pte.raw & PTE_RW) == 0)
        return uproc::fail(uproc::EFAULT, uproc::ev::COPY);

    uint64_t* dst = reinterpret_cast<uint64_t*>(
        PHYACC_VA((pte.raw & PTE_ADDR_MASK) + pte.page_off));
    *dst = value;
    return uproc::ok(uproc::ev::COPY);
}

KURD_t read_u64(process* p, uint64_t user_va, uint64_t* kdst)
{
    if (p == nullptr || kdst == nullptr)
        return uproc::fail(uproc::EFAULT, uproc::ev::COPY);
    if (!user_range_ok(user_va, sizeof(uint64_t)))
        return uproc::fail(uproc::EFAULT, uproc::ev::COPY);
    if ((user_va & 7ull) != 0 || (user_va & 0xFFFull) > 0xFF8ull)
        return uproc::fail(uproc::EFAULT, uproc::ev::COPY);   /* 不允许跨页 */

    leaf_pte pte;
    if (!walk_user_pte(p->as, user_va, pte))
        return uproc::fail(uproc::EFAULT, uproc::ev::COPY);
    if ((pte.raw & PTE_US) == 0)
        return uproc::fail(uproc::EFAULT, uproc::ev::COPY);

    /* 单次对齐 8 字节 load：futex expected 比较必须看到用户原子写的完整值，
     * 不能用逐字节拷贝。PHYACC 窗口是恒映射的内核 VA，不会缺页。 */
    const volatile uint64_t* src = reinterpret_cast<const volatile uint64_t*>(
        PHYACC_VA((pte.raw & PTE_ADDR_MASK) + pte.page_off));
    *kdst = *src;
    return uproc::ok(uproc::ev::COPY);
}

KURD_t read_span(process* p, uint64_t user_va, void* kdst, uint64_t n)
{
    if (p == nullptr || kdst == nullptr)
        return uproc::fail(uproc::EFAULT, uproc::ev::COPY);
    if (!user_range_ok(user_va, n))
        return uproc::fail(uproc::EFAULT, uproc::ev::COPY);

    uint8_t* dst = reinterpret_cast<uint8_t*>(kdst);
    uint64_t done = 0;
    while (done < n) {
        const uint64_t va = user_va + done;
        leaf_pte pte;
        if (!walk_user_pte(p->as, va, pte))
            return uproc::fail(uproc::EFAULT, uproc::ev::COPY);
        if ((pte.raw & PTE_US) == 0)
            return uproc::fail(uproc::EFAULT, uproc::ev::COPY);

        uint64_t chunk = 0x1000ull - pte.page_off;
        if (chunk > n - done) chunk = n - done;
        const void* src = reinterpret_cast<const void*>(
            PHYACC_VA((pte.raw & PTE_ADDR_MASK) + pte.page_off));
        for (uint64_t i = 0; i < chunk; ++i) dst[done + i] = ((const uint8_t*)src)[i];
        done += chunk;
    }
    return uproc::ok(uproc::ev::COPY);
}

KURD_t write_span(process* p, uint64_t user_va, const void* ksrc, uint64_t n)
{
    if (p == nullptr || ksrc == nullptr)
        return uproc::fail(uproc::EFAULT, uproc::ev::COPY);
    if (!user_range_ok(user_va, n))
        return uproc::fail(uproc::EFAULT, uproc::ev::COPY);

    const uint8_t* src = reinterpret_cast<const uint8_t*>(ksrc);
    uint64_t done = 0;
    while (done < n) {
        const uint64_t va = user_va + done;
        leaf_pte pte;
        if (!walk_user_pte(p->as, va, pte))
            return uproc::fail(uproc::EFAULT, uproc::ev::COPY);
        /* 写方向比读多一条 RW：只读页 / CoW 未落地的页一律 EFAULT，
         * 由用户态先把它写成可写（与 §3.4 的「不代替用户补页」一致）。 */
        if ((pte.raw & PTE_US) == 0 || (pte.raw & PTE_RW) == 0)
            return uproc::fail(uproc::EFAULT, uproc::ev::COPY);

        uint64_t chunk = 0x1000ull - pte.page_off;
        if (chunk > n - done) chunk = n - done;
        void* dst = reinterpret_cast<void*>(
            PHYACC_VA((pte.raw & PTE_ADDR_MASK) + pte.page_off));
        for (uint64_t i = 0; i < chunk; ++i) ((uint8_t*)dst)[i] = src[done + i];
        done += chunk;
    }
    return uproc::ok(uproc::ev::COPY);
}

}  // namespace user_mem
