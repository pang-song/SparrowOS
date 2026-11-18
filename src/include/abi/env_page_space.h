#pragma once
/**
 * env_page_space.h — ppn 坐标系的换算包装层（C++ only，默认 4K 页）
 *
 * ══════════════════════════════════════════════════════════════
 * 为什么需要这一层
 * ══════════════════════════════════════════════════════════════
 *   仓库里同时存在两套对齐坐标：
 *
 *     · 字节坐标  align_log2 ∈ [12,30]，1<<align_log2 是字节对齐
 *       使用者：page_allocator_v2::free_ram_explore、buddy_alloc_params、
 *              FreePagesAllocator::alloc、以及所有驱动 dma_alloc 的入参
 *     · ppn 坐标   align_log2 ≥ 0，1<<align_log2 是页框对齐
 *       使用者：page_alloc_env_t::alloc_alignlog2（ppn 全 1 = 失败）
 *
 *   两套坐标之间只差一个 pg_size_log2，但漏减一次就会把「4 KiB 对齐」
 *   解释成「2^12 页 = 16 MiB 对齐」——分配直接失败，或者更糟，成功但地址
 *   不符合设备要求。换算散在每个适配层里迟早会错一次，所以收成这一层。
 *
 *   本头是纯 C++（模板），不污染 abi/env_properties.h 的 C 兼容性。
 *
 * ══════════════════════════════════════════════════════════════
 * 用法
 * ══════════════════════════════════════════════════════════════
 *   constexpr auto sp = page_space_4k{};
 *
 *   // 分配 64 KiB、4 KiB 字节对齐：
 *   uint64_t ppn = page->alloc_alignlog2(page->ctx, sp.page_count(65536),
 *                                        sp.align_ppn_log2(4096));   // → 0
 *   if (!sp.valid(ppn)) return false;
 *   uint64_t pa = sp.to_pa(ppn);
 *   void*    va = window->ram_va(window->ctx, pa);
 *
 *   // 把现有的字节坐标实现接到表上（适配层）：
 *   uint8_t byte_log2 = sp.align_bytes_log2(align);   // 直接喂 free_ram_explore
 */
#include <stdint.h>

/**
 * @tparam PG_SIZE_LOG2 页框大小的以 2 为底指数；x86_64 恒为 12（4 KiB）。
 *
 * 所有成员都是 constexpr、无状态、无副作用：编译器应当把它们消成常量，
 * 调用点不会因此多出任何指令。
 */
template <uint8_t PG_SIZE_LOG2 = 12>
struct page_space {
    static constexpr uint8_t  pg_size_log2 = PG_SIZE_LOG2;
    static constexpr uint64_t pg_size      = 1ull << PG_SIZE_LOG2;

    /** 页框分配失败的哨兵，与 page_alloc_env_t 的「全 1 = 失败」同一个值。 */
    static constexpr uint64_t invalid_ppn = ~0ull;

    /** 该 ppn 是否为失败哨兵。 */
    static constexpr bool valid(uint64_t ppn) noexcept
    {
        return ppn != invalid_ppn;
    }

    /**
     * ppn → 物理地址。
     * 入参必须是 valid(ppn) 为真的页框；哨兵左移得到的是非规范地址
     * （0xFFFF_FFFF_FFFF_F000），解引用会 #GP 而不是静默读写错页。
     */
    static constexpr uint64_t to_pa(uint64_t ppn) noexcept
    {
        return ppn << PG_SIZE_LOG2;
    }

    /** 物理地址 → ppn。pa 必须按 pg_size 对齐，否则低位被截掉。 */
    static constexpr uint64_t to_ppn(uint64_t pa) noexcept
    {
        return pa >> PG_SIZE_LOG2;
    }

    /** 字节数 → 页框数（向上取整）。 */
    static constexpr uint64_t page_count(uint64_t bytes) noexcept
    {
        return (bytes + pg_size - 1) >> PG_SIZE_LOG2;
    }

    /** 页框数 → 字节数。 */
    static constexpr uint64_t bytes_of(uint64_t pages) noexcept
    {
        return pages << PG_SIZE_LOG2;
    }

    /**
     * 字节对齐 → 字节坐标 log2，下限 pg_size_log2、上限 63。
     * 与 page_allocator_v2::free_ram_explore / buddy_alloc_params::align_log2
     * 同一口径：12 = 4 KiB，13 = 8 KiB，……
     */
    static constexpr uint8_t align_bytes_log2(uint64_t align_bytes) noexcept
    {
        uint8_t e = PG_SIZE_LOG2;
        while (e < 63 && (1ull << e) < align_bytes)
            ++e;
        return e;
    }

    /**
     * 字节对齐 → ppn 坐标 log2，下限 0。
     * 这是 page_alloc_env_t::alloc_alignlog2 唯一接受的坐标：
     *   4 KiB → 0，8 KiB → 1，1 MiB → 8，1 GiB → 18
     */
    static constexpr uint8_t align_ppn_log2(uint64_t align_bytes) noexcept
    {
        return static_cast<uint8_t>(align_bytes_log2(align_bytes) - PG_SIZE_LOG2);
    }

    /** ppn 坐标 log2 → 字节对齐。反向换算，用于日志/断言。 */
    static constexpr uint64_t ppn_align_bytes(uint8_t ppn_log2) noexcept
    {
        return 1ull << (PG_SIZE_LOG2 + ppn_log2);
    }
};

using page_space_4k = page_space<12>;
