#pragma once

// kpoolmemmgr_t — kemalloc 的薄 facade（M4 辞旧后）。
//
// 外部 API（kalloc/kfree/realloc/clear、get_usage、multi_heap_enable）保持
// 不变，调用方零改动；实现全部转发到 kemalloc。旧 HCB_v2 / flat bitmap /
// data_meta / pbase→idx 反查表已删除（历史见 git log 与 Docs）。
//
// 只有 multi_heap_enable()（= kemalloc::enable()）之后才可分配；更早的
// new/kalloc 以 REASON_CODE_HEAP_NOT_ONLINE 失败（operator new → panic）。

#include "stdint.h"
#include "memmodule_err_definitions.h"
#include "abi/boot.h"
#include "memory/memory_base.h"

typedef uint64_t size_t;
typedef uint64_t phyaddr_t;
typedef uint64_t vaddr_t;

namespace MEMMODULE_LOCATIONS {
    // kpoolmemmgr facade 使用位置码 4
    constexpr uint8_t LOCATION_CODE_KPOOLMEMMGR = 4;
    namespace KPOOLMEMMGR_EVENTS {
        constexpr uint8_t EVENT_CODE_INIT = 0;
        constexpr uint8_t EVENT_CODE_ALLOC = 1;
        constexpr uint8_t EVENT_CODE_REALLOC = 2;
        constexpr uint8_t EVENT_CODE_PER_PROCESSOR_HEAP_INIT = 3;

        namespace alloc_results::FAIL_REASONS {
            constexpr uint16_t REASON_CODE_NO_AVALIABLE_MEM = 0x04;
            constexpr uint16_t REASON_CODE_SIZE_IS_ZERO     = 0x05;
            constexpr uint16_t REASON_CODE_HEAP_NOT_ONLINE  = 0x06;
        }
        namespace realloc_results::FAIL_REASONS {
            constexpr uint16_t REASON_CODE_DEMAND_SIZE_IS_ZERO  = 0x04;
            constexpr uint16_t REASON_CODE_PTR_NOT_IN_ANY_HEAP  = 0x05;
            constexpr uint16_t REASON_CODE_NO_AVALIABLE_MEM     = 0x06;
        }
        namespace per_processor_heap_init_results::FAIL_REASONS {
            constexpr uint16_t REASON_CODE_ALREADY_ENABLED       = 0x01;
            constexpr uint16_t REASON_CODE_BAD_PROCESSOR_COUNT   = 0x02;
            constexpr uint16_t REASON_CODE_NO_VADDR_SPACE        = 0x03;
            constexpr uint16_t REASON_CODE_VM_ADD_FAIL           = 0x04;
            constexpr uint16_t REASON_CODE_IDX_OUT_OF_RANGE      = 0x05;
            constexpr uint16_t REASON_CODE_HEAP_ALREADY_EXISTS   = 0x06;
            constexpr uint16_t REASON_CODE_HEAP_NOT_EXIST        = 0x07;
        }
    }
}

/// 堆分配器的只读汇总快照（kshell `meminfo` 用）。
///
/// 口径（M4 起由 kemalloc snapshot 映射）：
///   · used_bytes / total_bytes = slab region + extent 容量；
///   · heap_online = slab 数（无旧 HCB 逐堆概念）；
///   · stat_* 来自 kemalloc 原子计数，读取不加锁、为近似快照。
struct kpool_usage_t {
    uint32_t heap_capacity;
    uint32_t heap_online;
    uint64_t used_bytes;
    uint64_t total_bytes;
    uint64_t stat_alloc;
    uint64_t stat_free;
    uint64_t stat_alloc_fail;
    uint64_t stat_oom;
};

/// 保留类型（`meminfo -v` 路径）；kemalloc 无逐堆视图，明细返回 0。
struct kpool_heap_info_t {
    uint32_t idx;
    uint64_t used_bytes;
    uint64_t total_bytes;
    uint64_t stat_alloc;
    uint64_t stat_free;
    uint64_t stat_alloc_fail;
    uint64_t stat_oom;
};

class kpoolmemmgr_t {
public:
    static kpool_usage_t get_usage();
    /// 无逐堆视图：返回 0（meminfo -v 不再打印明细）。
    static uint32_t get_usage_detail(kpool_heap_info_t* out, uint32_t cap);

    static void* kalloc(uint64_t size, KURD_t& no_succes_report,
                        alloc_flags_t flags = default_flags);
    static void* realloc(void* ptr, KURD_t& no_succes_report,
                         uint64_t size, alloc_flags_t flags = default_flags);
    static void  clear(void* ptr);
    static KURD_t multi_heap_enable();
    static void   kfree(void* ptr);

    kpoolmemmgr_t() = default;
    ~kpoolmemmgr_t() = default;
};

extern "C" {
    void* __wrapped_heap_alloc(uint64_t size, KURD_t* kurd,
                               alloc_flags_t flags = default_flags);
    void  __wrapped_heap_free(void* addr);
    void* __wrapped_heap_realloc(void* addr, uint64_t size,
                                 KURD_t* kurd, alloc_flags_t flags);
}

// ── new/delete ──
void* operator new(size_t size);
void* operator new(size_t size, alloc_flags_t flags);
void* operator new[](size_t size);
void* operator new[](size_t size, alloc_flags_t flags);
void  operator delete(void* ptr) noexcept;
void  operator delete(void* ptr, size_t) noexcept;
void  operator delete[](void* ptr) noexcept;
void  operator delete[](void* ptr, size_t) noexcept;
void* operator new(size_t, void* ptr) noexcept;
void* operator new[](size_t, void* ptr) noexcept;
