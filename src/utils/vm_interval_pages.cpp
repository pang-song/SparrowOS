#include "memory/memory_base.h"
#include <stdint.h>

// ============================================================================
// vm_interval_pages.cpp — vm_interval::to_pages_info() 的唯一实现
// ============================================================================
// 为什么单独成 TU：这个函数是**三个世界共用**的区间拆分器。
//   · kernel.elf / init.elf —— 内存管理与 mmu_partition::map；
//   · panic.elf            —— 复用 mmu_root/mmu_partition 时必须能拆区间
//                             （1GB → 2MB → 4KB 同余收敛）。
// 原先它埋在 src/utils/util.cpp 里；panic.elf 不链接 util.cpp（那里带着
// 内核资产/符号表等一整套依赖），所以把它摘成零依赖的独立实现，
// 由三个 ELF 各自编译同一份源码，杜绝"两个世界两套拆分算法"。
//
// 语义与实现逐字保留（纯搬家，不改行为）；唯一变化是把 util.cpp 里的
// align_up/align_down 全局函数换成本 TU 内的等价静态函数，避免 panic.elf
// 为了两个位运算去链接整个 util.cpp。
// ============================================================================

namespace {
inline uint64_t vi_align_up(uint64_t x, uint64_t a)   { return (x + (a - 1)) & ~(a - 1); }
inline uint64_t vi_align_down(uint64_t x, uint64_t a) { return x & ~(a - 1); }
}

seg_to_pages_info_pakage_t vm_interval::to_pages_info() const
{
    constexpr uint64_t _4KB_SIZE = 0x1000;
    constexpr uint64_t _2MB_SIZE = 1ULL << 21;
    constexpr uint64_t _1GB_SIZE = 1ULL << 30;

    seg_to_pages_info_pakage_t result;
    result.clear();

    vaddr_t va_start = vbase();
    vaddr_t va_end   = va_start + byte_cnt();
    phyaddr_t pa_start = pbase();

    if (va_start >= va_end) return result;  // 空区间

    // 计算同余等级
    if (va_start % _1GB_SIZE == pa_start % _1GB_SIZE) {
        result.congruence_level = congruence_level_1gb;
    } else if (va_start % _2MB_SIZE == pa_start % _2MB_SIZE) {
        result.congruence_level = congruence_level_2mb;
    } else {
        result.congruence_level = congruence_level_4kb;
    }

    auto paddr_of = [va_start, pa_start](vaddr_t v) -> phyaddr_t {
        return pa_start + v - va_start;
    };
    auto mine = [](uint64_t a, uint64_t b) -> uint64_t { return a < b ? a : b; };
    auto maxe = [](uint64_t a, uint64_t b) -> uint64_t { return a > b ? a : b; };

    switch (result.congruence_level) {
    case congruence_level_1gb: {
        vaddr_t _1gb_begin = vi_align_up(va_start, _1GB_SIZE);
        vaddr_t _1gb_end   = vi_align_down(va_end, _1GB_SIZE);

        if (_1gb_end > _1gb_begin) {
            result.entryies[0] = {
                .vbase = _1gb_begin,
                .phybase = paddr_of(_1gb_begin),
                .page_size_in_byte = _1GB_SIZE,
                .num_of_pages = (_1gb_end - _1gb_begin) / _1GB_SIZE,
            };

            vaddr_t _2mb_begin = vi_align_up(va_start, _2MB_SIZE);
            vaddr_t _2mb_end   = vi_align_down(va_end, _2MB_SIZE);

            if (_2mb_begin < _1gb_begin) {
                result.entryies[1] = {
                    .vbase = _2mb_begin,
                    .phybase = paddr_of(_2mb_begin),
                    .page_size_in_byte = _2MB_SIZE,
                    .num_of_pages = (mine(_2mb_end, _1gb_begin) - _2mb_begin) / _2MB_SIZE,
                };
            }
            if (_1gb_end < _2mb_end) {
                result.entryies[2] = {
                    .vbase = _1gb_end,
                    .phybase = paddr_of(_1gb_end),
                    .page_size_in_byte = _2MB_SIZE,
                    .num_of_pages = (_2mb_end - maxe(_1gb_end, _2mb_begin)) / _2MB_SIZE,
                };
            }

            if (va_start < _2mb_begin) {
                result.entryies[3] = {
                    .vbase = va_start,
                    .phybase = pa_start,
                    .page_size_in_byte = _4KB_SIZE,
                    .num_of_pages = (_2mb_begin - va_start) / _4KB_SIZE,
                };
            }
            if (_2mb_end < va_end) {
                result.entryies[4] = {
                    .vbase = _2mb_end,
                    .phybase = paddr_of(_2mb_end),
                    .page_size_in_byte = _4KB_SIZE,
                    .num_of_pages = (va_end - _2mb_end) / _4KB_SIZE,
                };
            }
            break;
        }
    }
        [[fallthrough]];

    case congruence_level_2mb: {
        vaddr_t _2mb_begin = vi_align_up(va_start, _2MB_SIZE);
        vaddr_t _2mb_end   = vi_align_down(va_end, _2MB_SIZE);

        if (_2mb_begin < _2mb_end) {
            result.entryies[0] = {
                .vbase = _2mb_begin,
                .phybase = paddr_of(_2mb_begin),
                .page_size_in_byte = _2MB_SIZE,
                .num_of_pages = (_2mb_end - _2mb_begin) / _2MB_SIZE,
            };

            if (va_start < _2mb_begin) {
                result.entryies[1] = {
                    .vbase = va_start,
                    .phybase = pa_start,
                    .page_size_in_byte = _4KB_SIZE,
                    .num_of_pages = (_2mb_begin - va_start) / _4KB_SIZE,
                };
            }
            if (_2mb_end < va_end) {
                result.entryies[2] = {
                    .vbase = _2mb_end,
                    .phybase = paddr_of(_2mb_end),
                    .page_size_in_byte = _4KB_SIZE,
                    .num_of_pages = (va_end - _2mb_end) / _4KB_SIZE,
                };
            }
            break;
        }
    }
        [[fallthrough]];

    case congruence_level_4kb: {
        result.entryies[0] = {
            .vbase = va_start,
            .phybase = pa_start,
            .page_size_in_byte = _4KB_SIZE,
            .num_of_pages = (va_end - va_start) / _4KB_SIZE,
        };
        break;
    }
    }

    return result;
}

