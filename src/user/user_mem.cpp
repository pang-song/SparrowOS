/* ════════════════════════════════════════════════════════════════════════
 * user/user_mem.cpp — 内核态安全访问用户内存（0.1 第一版）
 *
 * 为什么不用 AddressSpace::vaddr_to_paddr：
 *   它只走低半区四级、且 4 KiB 叶子分支没有把 PTE 的物理地址/权限位带出来
 *   （返回的是 VA 的形状），不足以判断 present/user/writable。这里直接按
 *   「本进程 AS 根 + PHYACC 读页表项」做一次显式 walk，权限判据只有一处。
 *
 * 与 #PF 懒分配的关系（2026-12-14 设计方拍板 P1）：
 *   · read_span / write_span 在页表 walk 失败（PTE 缺失）时，调用
 *     ummu_ensure_page 同步补页（复用 #PF 的取页/映射核心），成功后重试
 *     一次 walk。真·未映射 VA / 不可缺页 VMA / 写只读页 / 分配失败仍返回
 *     -EFAULT，不 panic。
 *   · read_u64 / write_u64 保持 **strict**：不补页。它们服务于 futex 读取与
 *     clear_child_tid 退出写等不可分配上下文，只能碰已驻留页。
 *   · 并发口径：PTE 可能被 munmap 撤掉；补页凭 vm 读锁内快照 + host pin，
 *     回锁校验失败即 -EFAULT（见 ummu/ensure.h），不在这里加锁。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user/user_mem.h"

#include <stdint.h>

#include "Scheduler/process.h"                    // process / AddressSpace*
#include "memory/AddresSpace.h"                   // get_root_table_phybase()
#include "memory/main_phyaddr_access_window.h"    // PHYACC_VA / PHYACC_READU64
#include "ummu/ensure.h"                          // ummu_ensure_page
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

/* 先走页表；PTE 缺失或写方向遇到只读 present PTE 时按需补页一次再重试。
 * for_write=true 时补页核心会先看 VMA prot，只写映射直接 -EFAULT。
 * S3b：私有文件可写 VMA 的 present PTE 可能是只读 BORROWED alias 罩，
 * walk 成功但 RW=0 不能直接判 EFAULT；必须走同一 ummu_ensure_page(
 * for_write=true) → chunk_cow_break 做 CoW 替换 PTE 后重试写。
 * 补页失败或重试仍失败 → false（调用方统一报 EFAULT，不 kill）。 */
bool walk_or_faultin(process* p, uint64_t va, bool for_write, leaf_pte& out)
{
    const bool present = walk_user_pte(p->as, va, out);
    if (present) {
        if (!for_write) return true;
        if ((out.raw & PTE_US) != 0 && (out.raw & PTE_RW) != 0) return true;
        /* present 但当前不可写：交给 ensure_page 的 for_write 分派（私有
         * 借用页 CoW；只读 VMA / 不可补页 VMA 由 ensure_page 返回 EFAULT）。 */
    }

    KURD_t ek = ummu_ensure_page(p, va & ~0xFFFull, for_write);
    if (error_kurd(ek)) return false;

    if (!walk_user_pte(p->as, va, out)) return false;
    if (!for_write) return true;
    return (out.raw & PTE_US) != 0 && (out.raw & PTE_RW) != 0;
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
        if (!walk_or_faultin(p, va, /*for_write=*/false, pte))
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
        if (!walk_or_faultin(p, va, /*for_write=*/true, pte))
            return uproc::fail(uproc::EFAULT, uproc::ev::COPY);
        /* 写方向比读多一条 RW：只读页 / CoW 未落地的页一律 EFAULT。
         * 缺页补页时已由 ummu_ensure_page 先看 VMA prot；这里兜住
         * 「PTE 已存在但不可写」的剩余情形。 */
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
