#pragma once
#include "stdint.h"
// ────────────────────────────────────────────────────────────────
// 内存物理页分配「对外接口」头（原 all_pages_arr 类已移除）：
//   · 保留 MEMMODULE_LOCATIONS 错误码命名空间与 phyaddr_t。
//   · 保留 extern "C" 的页/栈分配包装（__wrapped_pgs_* / stack_alloc）。
// 说明：此处不再声明任何账本类；页账本统一由 page_frame_state_mgr 承担。
// ────────────────────────────────────────────────────────────────
#include "memory/memory_base.h"
#include <util/lock.h>
#include <lib/Ktemplats.h>
#include "memory/memmodule_err_definitions.h"
#include "abi/boot.h"
typedef  uint64_t phyaddr_t;
namespace MEMMODULE_LOCATIONS{
    constexpr uint8_t LOCATION_CODE_TRANSPARENT_PAGE=0x03;
    namespace TRANSPARENT_PAGE_EVENTS{
        constexpr uint8_t EVENT_CODE_SPLIT=0x01;
        constexpr uint8_t EVENT_CODE_MERGE=0x02;
        constexpr uint8_t EVENT_CODE_MERGE_FREE=0x03;

        namespace COMMON_FAIL_REASONS {}    // [0x00, 0x100)
        namespace COMMON_FATAL_REASONS {}   // [0x00, 0x100)

        namespace split_results::FAIL_REASONS {
            constexpr uint16_t FAIL_REASON_CODE_INVALID_TARGET_ORDER    = 0x100;
            constexpr uint16_t FAIL_REASON_CODE_TARGET_ORDER_NOT_SMALLER = 0x101;
            constexpr uint16_t FAIL_REASON_CODE_INDEX_ALIGN_TOO_SMALL   = 0x102;
            constexpr uint16_t NOT_HEAD_PAGE                            = 0x103;
            constexpr uint16_t FAIL_REASON_CODE_OUT_OF_RANGE            = 0x104;
        }
        namespace split_results::FATAL_REASONS {
            constexpr uint16_t CONSISTENCY_VIOLATION                    = 0x100;
        }
        namespace merge_results::FAIL_REASONS {
            constexpr uint16_t FAIL_REASON_CODE_INVALID_TARGET_ORDER    = 0x100;
            constexpr uint16_t FAIL_REASON_CODE_TARGET_ORDER_NOT_GREATER = 0x101;
            constexpr uint16_t FAIL_REASON_CODE_INDEX_ALIGN_TOO_SMALL   = 0x102;
            constexpr uint16_t FAIL_REASON_CODE_OUT_OF_RANGE            = 0x103;
            constexpr uint16_t FAIL_REASON_CODE_NOT_HEAD_PAGE           = 0x104;
            constexpr uint16_t FAIL_REASON_CODE_ORDER_MISMATCH          = 0x105;
            constexpr uint16_t FAIL_REASON_CODE_TYPE_MISMATCH           = 0x106;
            constexpr uint16_t FAIL_REASON_CODE_TRANSPARENT_PAGE_INVALID = 0x107;
            constexpr uint16_t FAIL_REASON_CODE_HEAD_PTR_MISMATCH       = 0x108;
            constexpr uint16_t FAIL_REASON_CODE_HUGE_ORDER_MISMATCH     = 0x109;
        }
        namespace merge_free_results::FAIL_REASONS {
            constexpr uint16_t FAIL_REASON_CODE_INVALID_TARGET_ORDER    = 0x100;
            constexpr uint16_t FAIL_REASON_CODE_TARGET_ORDER_NOT_GREATER = 0x101;
            constexpr uint16_t FAIL_REASON_CODE_INDEX_ALIGN_TOO_SMALL   = 0x102;
            constexpr uint16_t FAIL_REASON_CODE_OUT_OF_RANGE            = 0x103;
            constexpr uint16_t FAIL_REASON_CODE_NOT_HEAD_PAGE           = 0x104;
            constexpr uint16_t FAIL_REASON_CODE_ORDER_MISMATCH          = 0x105;
            constexpr uint16_t FAIL_REASON_CODE_NOT_FREE                = 0x106;
            constexpr uint16_t FAIL_REASON_CODE_NOT_ALLOCATABLE         = 0x107;
            constexpr uint16_t FAIL_REASON_CODE_REFCOUNT_NONZERO        = 0x108;
            constexpr uint16_t FAIL_REASON_CODE_TRANSPARENT_PAGE_INVALID = 0x109;
            constexpr uint16_t FAIL_REASON_CODE_HEAD_PTR_MISMATCH       = 0x10A;
            constexpr uint16_t FAIL_REASON_CODE_HUGE_ORDER_MISMATCH     = 0x10B;
        }
    };
    constexpr uint8_t LOCATION_CODE_PAGES_ARR=0x04;
    namespace PAGES_ARR_EVENTS{
        constexpr uint8_t EVENT_CODE_SIMP_PAGES_SET=0x01;

        namespace COMMON_FAIL_REASONS {}    // [0x00, 0x100)
        namespace COMMON_FATAL_REASONS {}   // [0x00, 0x100)

        namespace simp_pages_set_results::FAIL_REASONS {
            constexpr uint16_t FAIL_REASON_CODE_INTERVAL_NOT_IN_FREERAM = 0x100;
        }
    };

};
extern "C"{
    void* __wrapped_pgs_valloc(KURD_t*kurd_out,uint64_t _4kbpgscount, page_state_t TYPE, uint8_t alignment_log2, const char* interval_name);
    KURD_t __wrapped_pgs_vfree(void*vbase,uint64_t _4kbpgscount);
    vaddr_t stack_alloc(KURD_t*kurd_out,uint64_t _4kbpgscount, const char* interval_name);//专用栈分配接口，_4kbpgscount = 可用页数（不含guard page）
    //返回 priv_stack_base（栈顶，4K对齐），[base-4K, base)为guard page，[base, base+4K*pages)为可用栈空间
}
