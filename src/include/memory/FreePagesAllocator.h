#pragma once
#include "stdint.h"
#include "memmodule_err_definitions.h"
#include "memory/memory_base.h"
#include "util/lock.h"
#include "lib/Ktemplats.h"
#include "memory/BCB_fnd_V5.h"
#include "memory/all_pages_arr.h"
class KspacePageTable;
struct fpa_stats {
    uint64_t alloc_count;
    uint64_t bcb_scan_total;
    uint64_t bcb_scan_max;//一次alloc中最高扫描BCB数量
    uint64_t alloc_fail;
    uint64_t lock_try_fail;
    uint64_t free_count;
};

namespace MEMMODULE_LOCATIONS{
    constexpr uint8_t LOCATION_CODE_FREEPAGES_ALLOCATOR=28;
    
    constexpr uint8_t LOCATION_CODE_FREEPAGES_ALLOCATOR_BUDDY_CONTROL_BLOCK=32;

    namespace FREEPAGES_ALLOCATOR{
        constexpr uint8_t EVENT_CODE_INIT= 0;
        constexpr uint8_t EVENT_CODE_INIT_SECOND_STAGE = 1;
        constexpr uint8_t EVENT_CODE_ALLOC = 2;
        constexpr uint8_t EVENT_CODE_FREE = 3;

        namespace COMMON_FAIL_REASONS { }     // [0x00, 0x100)
        namespace COMMON_FATAL_REASONS { }    // [0x00, 0x100)
        namespace COMMON_RETRY_REASONS { }    // [0x00, 0x100)

        namespace init_results::FATAL_REASONS {
            constexpr uint16_t FAIL_NO_AVALIABLE_MEM          = 0x100;
            constexpr uint16_t FAIL_THREAD_COUNT_ZERO          = 0x101;
            // 初始化期 plan/cand 定容数组（栈，256 项）被超出：fail-closed。
            constexpr uint16_t FAIL_PLAN_CAPACITY_EXCEEDED     = 0x102;
        }
        namespace init_results::FAIL_REASONS {
            constexpr uint16_t FAIL_REASON_CODE_BAD_PARAM_MATCH_THREAD_BUT_BAD_ZERO_CONEFFICIENCY = 0x100;
        }
        namespace alloc_results::FAIL_REASONS {
            constexpr uint16_t FAIL_REASON_CODE_INVALID_SIZE     = 0x100;
            constexpr uint16_t FAIL_REASON_CODE_NUMA_NOT_SUPPORTED = 0x101;
            constexpr uint16_t FAIL_REASON_CODE_INVALID_CONSTRAIN  = 0x102;
            constexpr uint16_t FAIL_REASON_CODE_NO_MATCHED_BCB    = 0x103;
            constexpr uint16_t FAIL_REASON_CODE_NO_AVALIABLE_BCB  = 0x104;
        }
        namespace alloc_results::RETRY_REASONS {
            constexpr uint16_t RETRY_REASON_CODE_TIME_OUT        = 0x100;
        }
        namespace alloc_results::FATAL_REASONS {
            constexpr uint16_t UNREACHABLE_CODE                  = 0x100;
        }
        namespace free_results::FAIL_REASONS {
            constexpr  uint16_t FAIL_REASON_CODE_BASE_NOT_BELONG = 0x100;
        }
        namespace call_violation_results::FATAL_REASONS {
            constexpr uint16_t CALL_VIOLATION                    = 0x100;
        }
    }

   namespace FREEPAGES_ALLOCATOR_BUDDY_CONTROL_BLOCK_EVENTS_CODES{ 

        constexpr uint8_t EVENT_CODE_INIT= 0;
        constexpr uint8_t EVENT_CODE_ALLOCATE_BUDY_WAY = 1;
        constexpr uint8_t EVENT_CODE_CONANICO_FREE = 2;
        constexpr uint8_t EVENT_CODE_SPLIT_PAGE = 3;
        constexpr uint8_t EVENT_CODE_FLUSH_FREE_COUNT = 4;
        constexpr uint8_t EVENT_CODE_TOP_FOLD = 5;
        constexpr uint8_t EVENT_CODE_FREE_PAGES_FLUSH = 6;
        constexpr uint8_t EVENT_CODE_FREE=7;
        constexpr uint8_t EVENT_CODE_REPLAY_VALIDATE=8;

        namespace COMMON_FAIL_REASONS {}      // [0x00, 0x100)
        namespace COMMON_FATAL_REASONS {}     // [0x00, 0x100)

        namespace allocate_results::FAIL_REASONS {
            constexpr uint16_t FAIL_REASON_CODE_ACQUIRE_SIZE_TO_BIG = 0x100;
            constexpr uint16_t FAIL_REASON_CODE_NO_AVALIABLE_BUDDY  = 0x101;
            // 精确页分配专用：size == 0（无法换算成页数，也不该被上取整成 1 页）。
            constexpr uint16_t FAIL_REASON_CODE_INVALID_SIZE        = 0x102;
        }
        namespace conanico_free_results::FAIL_REASONS {
            constexpr uint16_t FAIL_REASON_CODE_INVALID_PAGE_INDEX = 0x100;
            constexpr uint16_t FAIL_REASON_CODE_INVALID_ORDER      = 0x101;
            constexpr uint16_t FAIL_REASON_CODE_COALESCING_FAILED  = 0x102;
            constexpr uint16_t FAIL_REASON_CODE_DOUBLE_FREE        = 0x103;
        }
        namespace conanico_free_results::FATAL_REASONS {
            constexpr uint16_t BIN_TREE_CONSISTENCY_VIOLATION      = 0x100;
        }
        namespace split_page_results::FAIL_REASONS {
            constexpr uint16_t FAIL_REASON_CODE_INVALID_ORDER    = 0x100;
            constexpr uint16_t FAIL_REASON_CODE_PAGE_NOT_FREE    = 0x101;
        }
        namespace flush_free_count_results::FATAL_REASONS {
            constexpr uint16_t COSISTENCY_VIOLATION               = 0x100;
        }
        namespace free_pages_flush_results::FAIL_REASONS {
            constexpr uint16_t FAIL_REASON_ADDR_NOT_BELONG        = 0x100;
        }
        namespace free_pages_flush_results::FATAL_REASONS {
            constexpr uint16_t COSISTENCY_VIOLATION               = 0x100;
        }
        namespace free_results::FAIL_REASONS {
            constexpr uint16_t FAIL_REASON_CODE_BASE_NOT_BELONG   = 0x100;
        }
        namespace replay_validate_results::FATAL_REASONS {
            constexpr uint16_t FAIL_REASON_CODE_INVALID_ORDER     = 0x100;
            constexpr uint16_t FAIL_REASON_CODE_INVALID_INDEX     = 0x101;
            constexpr uint16_t FAIL_REASON_CODE_INTERNAL_CONFLICT = 0x102;
            constexpr uint16_t FAIL_REASON_CODE_PARENT_FREE_CHILD_USED = 0x103;
            constexpr uint16_t FAIL_REASON_CODE_PARENT_USED_CHILD_USED = 0x104;
            constexpr uint16_t FAIL_REASON_CODE_INTERNAL_BITMAP_MISSING = 0x105;
        }
    }
    constexpr uint8_t LOCATION_CODE_FREEPAGES_ALLOCATOR_BUDDY_CONTROL_BLOCK_BITMAP=33;
    namespace FREEPAGES_ALLOCATOR_BUDDY_CONTROL_BLOCK_BITMAP{
        constexpr uint8_t EVENT_CODE_INIT=0;
    }
};
struct buddy_alloc_params;
struct Alloc_result{
    uint64_t base;
    KURD_t result;
};
enum second_stage_init_strategy{
    INIT_STRATEGY_BEST_ALIGN_FIT=0,
    INIT_STRATEGY_MATCH_THREAD=1
};
class FreePagesAllocator {
public:
    static constexpr uint16_t _4KB_PAGESIZE = 4096;

    class BuddyControlBlock {
    private:
        static constexpr uint64_t INVALID_INBCB_INDEX = ~0;
        static constexpr uint8_t DESINGED_MAX_SUPPORT_ORDER = 25;
        static constexpr uint8_t PER_ORDER_CACHE_SUGGEST_COUNT = 8;
        using cache_order_suggest_t = uint64_t[PER_ORDER_CACHE_SUGGEST_COUNT];

        uint8_t max_supprt_order;
        phyaddr_t base;
        // 本 BCB 页基址在 page_frame_state_mgr::pages_arr 中的条目下标。
        // 由构造函数经 phyaddr_to_page_idx(base) 计算（base 必落在某 freeSystemRam 区间内）。
        // alloc/free 据此用 idx_base_* 接口同步账本（O(1) 直写，免区间二分）。
        uint64_t pages_arr_base_idx;
        KURD_t default_kurd();
        KURD_t default_success();
        KURD_t default_error();
        KURD_t default_fatal();

        // ── BCB 级缓存（在底座之上） ──
        cache_order_suggest_t suggest_order_free_page_index[DESINGED_MAX_SUPPORT_ORDER];
        uint8_t suggest_order_cache_cursor[DESINGED_MAX_SUPPORT_ORDER];
        void cache_insert(uint8_t order, uint64_t idx);
        bool cache_pick(uint8_t order, uint64_t& out_idx);

        // ── 伙伴系统底座 ──
        // 默认 = V5（1-bit 堆编码 + 单层扫描 + next-fit 游标）；
        // ScanFirst/DeepFirst/ShallowFirst 仍保留，可替换本行做 A/B。
        BCB_fnd_V5 fnd;

        struct BCB_statistics {
            uint64_t suggest_hit[DESINGED_MAX_SUPPORT_ORDER];
            uint64_t suggest_miss[DESINGED_MAX_SUPPORT_ORDER];
            uint64_t alloc_times_success;
            uint64_t free_times_success;
            uint64_t alloc_times_fail;
            uint64_t scan_count;
            uint64_t split_count;
        } statistics;

        static uint8_t size_to_order(uint64_t size);
        bool is_addr_belong_to_this_BCB_no_lock(phyaddr_t addr);
        void print_basic_info_no_lock();
        void print_bitmap_info_no_lock();
        void print_bitmap_order_info_compress_no_lock(uint8_t order);
        void print_bitmap_order_interval_compress_no_lock(uint8_t order, uint64_t base, uint64_t length);

    public:
        bool is_bcb_avaliable();
        uint8_t get_max_order();
        void print_basic_info();
        void print_bitmap_info();
        void print_all_statistics();
        void print_bitmap_order_info_compress(uint8_t order);
        void print_bitmap_order_interval_compress(uint8_t order, uint64_t base, uint64_t length);
        KURD_t free_pages_flush();  // → fnd.btree_validation()
        // 本 BCB 当前空闲字节数 = Σ(各阶 free_count[o] << (12+o))。
        // 只读、无锁、无副作用；供启动期水位线判定（单核调用）。
        uint64_t free_bytes() const;
        BuddyControlBlock(
            phyaddr_t base,
            vaddr_t bitmap_vbase,
            uint8_t max_support_order
        );
        BuddyControlBlock();
        // ── 成年态专用分配/释放：仅 ADULT 态可调，违规即 error ──
        // （幼年态分配/释放请走 juvenile_alloc / juvenile_free）
        phyaddr_t allocate_buddy_way(
            uint64_t size,
            KURD_t& result,
            uint8_t align_log2=0
        );
        phyaddr_t get_base();
        uint8_t get_order();
        uint64_t get_pages_arr_base_idx() const { return pages_arr_base_idx; }
        KURD_t free_buddy_way(
            phyaddr_t base,
            uint64_t size
        );
        // 归还「预先占用」的一段连续页（地址/长度页对齐，任意页数/对齐）。
        // 与 free_buddy_way / free_exact_pages 的契约不同：不要求 size 为
        // 2 的幂、不假设块由本 BCB 的 alloc 形态产生。校验区间内每个最大
        // 对齐块都处于全占用态（无 FREE 节点/祖先），再按最大对齐 2^k 块
        // 规范分解逐块 order_return；先全量校验后修改，校验失败不改位图。
        // 调用方须持有本 BCB 的 lock（与 free() 同口径）。
        KURD_t free_range_pages(phyaddr_t base, uint64_t size);
        // 只读预检：区间内全部分解块均可归还（不修改位图）。
        bool range_all_occupied_no_lock(phyaddr_t base, uint64_t size) const;
        // ── 精确页分配 / 精确返还（BCB 层独立入口，FPA 尚未接线）──
        // allocate_exact_pages:
        //   size 按 4K 上取整得 N 页；按最小上界 order 找到候选块后，
        //   沿需求边界分裂，只把头部 [0, N) 的极大二进制块占用，
        //   尾部 [N, 2^order) 保持 FREE（不占用再返还）。
        //   返回 N 页连续物理区基址；失败返回 0，result 填 FAIL/FATAL。
        // free_exact_pages:
        //   base/size 必须与 allocate_exact_pages 的实参一致（size 允许落在
        //   同一个 4K 内，base 必须 4K 对齐），按同一组 (order, offset)
        //   逐块 order_return。
        //   与 allocate_buddy_way / free_buddy_way 的占用形态不兼容，
        //   禁止交叉释放（前者整块 OCCUPIED，后者是 NONLEAF + 子块）。
        phyaddr_t allocate_exact_pages(
            uint64_t size,
            KURD_t& result,
            uint8_t align_log2 = 0
        );
        KURD_t free_exact_pages(
            phyaddr_t base,
            uint64_t size
        );
        bool is_addr_belong_to_this_BCB(phyaddr_t addr);
        bool can_alloc(uint8_t order);
        spintrylock_cpp_t lock;
        ~BuddyControlBlock() = default;
    };
    friend KspacePageTable;
    static uint64_t BCB_count;
    static BuddyControlBlock*BCBS;
    static fpa_stats*statistics_arr;
    static uint64_t*processors_preffered_bcb_idx;//也是只有后
public:
    struct strategy_t{
        second_stage_init_strategy strategy;
        uint64_t thread_coefficient;//当 strategy 是 MATCH_THREAD 时有效，表示每个线程建议的主BCB个数
    };
    static constexpr strategy_t BEST_FIT = {
        .strategy = INIT_STRATEGY_BEST_ALIGN_FIT,
        .thread_coefficient = 1
    };
    static constexpr strategy_t DEFAULT_THREAD = {
        .strategy = INIT_STRATEGY_MATCH_THREAD,
        .thread_coefficient = 1
    };
    private:
    static KURD_t default_kurd();
    static KURD_t default_success();
    static KURD_t default_error();
    static KURD_t default_fatal();
    static KURD_t default_retry();
    public:
    // 位图池与 BCB 存储都在 Init 内部经 page_frame_state_mgr::early_alloc
    // 自取物理页（kernel_persisit），再经主窗口 PHYACC_VA 访问；不再由
    // init.elf 预分配池，也不依赖任何内核堆（此时链接堆已删除）。
    static KURD_t Init(strategy_t strategy);
    static phyaddr_t alloc(uint64_t size, buddy_alloc_params params,page_state_t interval_type,KURD_t&kurd);//params只有在
    // exact = false（默认）：按整块 2^order 返还（free_buddy_way）；
    // exact = true         ：按分配时的精确页数 N 逐块返还（free_exact_pages）。
    // 必须与 alloc 时的 params.exact_alloc 一致：两种占用形态不可交叉释放，
    // 传错会命中 TARGET_NOT_FREE / 静默释放相邻块（V5 底座无法区分
    // OCCUPIED 与 NONLEAF），调用方必须配对。
    static KURD_t free(phyaddr_t base, uint64_t size, bool exact = false);
    // 归还一段「预先占用」的连续物理页区间（如 init 时代登记的 initramfs
    // 线性区间）：base / size 均须 4K 对齐、任意页数/任意起始对齐。要求
    // 区间内每页在 page_frame_state_mgr 账本中状态均为 expected_state，
    // 且对应 BCB 中无任何 FREE 节点/祖先，否则 fail-closed 不修改任何状态。
    // 成功后按最大对齐 2^k 块逐块 order_return、账本翻 free 并累计 free_count。
    // 前置：boot 期单线程调用（跨 BCB 时先全量预检再逐段提交）。
    static KURD_t free_range(phyaddr_t base, uint64_t size,
                             page_state_t expected_state);
    static fpa_stats get_fpa_stats();//当前本地 CPU 的统计数据，必须在 second_stage 初始化完成后才可以调用，否则行为未定义
    static fpa_stats get_fpa_stats(uint64_t pid);//pid 为处理器 id，必须在 second_stage 初始化完成后才可以调用，否则行为未定义，不提供锁保护
    static fpa_stats get_fpa_stats_all();//所有统计信息的总计，除 bcb_scan_max 是取最大，其他字段是求和，不在锁保护下
    // 总 FPA 预算：Init 时累计的全部可用内存字节数（g_all_avaliable_mem_accumulate）。
    // 供测试水位线（如 MMU 压测取 75%）使用；必须在 Init 完成后调用。
    static uint64_t get_total_budget_bytes();
    // 当前空闲字节数（所有 BCB 各阶 free_count 求和）。只读、无锁——只在
    // 启动期单核调用；跑起来之后多核并发下的瞬时值没有意义。
    static uint64_t get_free_bytes();
    static constexpr uint64_t INVALID_ALLOC_BASE = ~0ULL;
    // 打印所有 BCB 的完整统计信息
    static void print_all_bcb_statistics();
};
extern spinlock_cpp_t FPA_modify;
