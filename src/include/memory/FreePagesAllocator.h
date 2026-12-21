#pragma once
#include <stdint.h>
#include <cerrno>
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
        /*
         * 校验伙伴位图一致性（fnd.btree_validation）。
         * 返回：0 一致；-EIO 结构/计数不一致。
         */
        int free_pages_flush();
        // 本 BCB 当前空闲字节数 = Σ(各阶 free_count[o] << (12+o))。
        // 只读、无锁、无副作用；供启动期水位线判定（单核调用）。
        uint64_t free_bytes() const;
        BuddyControlBlock(
            phyaddr_t base,
            vaddr_t bitmap_vbase,
            uint8_t max_support_order
        );
        BuddyControlBlock();
        // ── 成年态专用分配/释放：仅 ADULT 态可调，违规即失败 ──
        // （幼年态分配/释放请走 juvenile_alloc / juvenile_free）
        /*
         * 整块分配（size 上取整到 2 的幂后按整块 order 占用）。
         * 返回：
         *   0        成功，*out_base 为物理页基址（4K 对齐，非 0）
         *   -EINVAL  非成年态 / out_base 空
         *   -ERANGE  size/align 超出本 BCB 最大 order
         *   -ENOMEM  无可用空闲块
         *   -EIO     底座内部状态不一致（split/occupy 失败）
         * 失败副作用：已分裂/缓存变更可能保留（由底座规范态约束保证不变量），
         *             不返回已占用块。
         */
        int allocate_buddy_way(
            uint64_t size,
            phyaddr_t* out_base,
            uint8_t align_log2=0
        );
        phyaddr_t get_base();
        uint8_t get_order();
        uint64_t get_pages_arr_base_idx() const { return pages_arr_base_idx; }
        /*
         * 按整块 2^order 归还。
         * 返回：
         *   0        成功
         *   -EINVAL  非成年态 / size==0 / 重复释放或节点非占用态
         *   -ERANGE  地址或区间不归属本 BCB
         *   -EIO     内部一致性校验失败
         * 失败副作用：无（位图不变）。
         */
        int free_buddy_way(
            phyaddr_t base,
            uint64_t size
        );
        // 归还「预先占用」的一段连续页（地址/长度页对齐，任意页数/对齐）。
        // 与 free_buddy_way / free_exact_pages 的契约不同：不要求 size 为
        // 2 的幂、不假设块由本 BCB 的 alloc 形态产生。校验区间内每个最大
        // 对齐块都处于全占用态（无 FREE 节点/祖先），再按最大对齐 2^k 块
        // 规范分解逐块 order_return；先全量校验后修改，校验失败不改位图。
        // 调用方须持有本 BCB 的 lock（与 free() 同口径）。
        /*
         * 返回：
         *   0        成功
         *   -EINVAL  参数未 4K 对齐/size==0/非成年态/区间不是全占用
         *   -ERANGE  区间不归属本 BCB
         *   -EIO     逐块归还在预检后失败（并发或底座异常），可能部分生效
         * 预检失败副作用：无（位图不变）。
         */
        int free_range_pages(phyaddr_t base, uint64_t size);
        // 只读预检：区间内全部分解块均可归还（不修改位图）。
        bool range_all_occupied_no_lock(phyaddr_t base, uint64_t size) const;
        // ── 精确页分配 / 精确返还（BCB 层独立入口，FPA 尚未接线）──
        // allocate_exact_pages:
        //   size 按 4K 上取整得 N 页；按最小上界 order 找到候选块后，
        //   沿需求边界分裂，只把头部 [0, N) 的极大二进制块占用，
        //   尾部 [N, 2^order) 保持 FREE（不占用再返还）。
        //   返回 N 页连续物理区基址；失败返回 rc<0 且 *out_base==0。
        // free_exact_pages:
        //   base/size 必须与 allocate_exact_pages 的实参一致（size 允许落在
        //   同一个 4K 内，base 必须 4K 对齐），按同一组 (order, offset)
        //   逐块 order_return。
        //   与 allocate_buddy_way / free_buddy_way 的占用形态不兼容，
        //   禁止交叉释放（前者整块 OCCUPIED，后者是 NONLEAF + 子块）。
        /*
         * 返回：
         *   0        成功，*out_base 为精确连续物理区基址（4K 对齐，非 0）
         *   -EINVAL  非成年态 / out_base 空 / size==0
         *   -ERANGE  order/align 超出本 BCB 最大 order
         *   -ENOMEM  无可用候选空闲块
         *   -EIO     内部状态不一致（已占头部按清单回滚）
         * 失败副作用：回滚已占头部，不留半占用态。
         */
        int allocate_exact_pages(
            uint64_t size,
            phyaddr_t* out_base,
            uint8_t align_log2 = 0
        );
        /*
         * 返回：
         *   0        成功
         *   -EINVAL  参数非法（size==0/未 4K 对齐/非成年态/分解前缀对齐违例）
         *   -ERANGE  区间不归属本 BCB
         *   -EIO     底座一致性/重复释放失败
         * 失败副作用：中途失败时此前已返还块不回滚（契约违反，调用方不得
         *             对同一区间重试）。
         */
        int free_exact_pages(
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
    public:
    // 位图池与 BCB 存储都在 Init 内部经 page_frame_state_mgr::early_alloc
    // 自取物理页（kernel_persisit），再经主窗口 PHYACC_VA 访问；不再由
    // init.elf 预分配池，也不依赖任何内核堆（此时链接堆已删除）。
    /*
     * 初始化 FPA（boot 单线程调用，一次性）。
     * 返回：
     *   0        成功（结尾关闭 page_frame_state_mgr 初始分配）
     *   -EINVAL  未知 strategy / 逻辑 CPU 数为 0
     *   -ENOMEM  无候选内存/计划容量不足/位图或 BCB 存储页分配失败
     *   -EIO     账本区间数据不一致
     * 失败副作用：启动期 fail-closed，不保证部分结构回滚。
     */
    static int Init(strategy_t strategy);

    /*
     * 分配物理页（唯一分配入口）。
     * 返回：
     *   0        成功，*out_base 为物理页基址（4K 对齐，非 0）
     *   -EINVAL  参数非法：out_base 空 / size==0 / align_log2 非法
     *   -EOPNOTSUPP  params.numa != 0（暂不支持 NUMA）
     *   -ERANGE  请求大小/对齐超出所有 BCB 能力
     *   -ENOMEM  无足够空闲块
     *   -EBUSY   所有候选 BCB 均被占用/锁竞争超时；retryable
     *   -EIO     账本同步/BCB 内部一致性失败（已回滚本次占用）
     * 失败副作用：无（*out_base 置 0；已占页/账本已回滚）。
     */
    static int alloc(uint64_t size, buddy_alloc_params params,
                     page_state_t interval_type, phyaddr_t* out_base);

    // exact = false（默认）：按整块 2^order 返还（free_buddy_way）；
    // exact = true         ：按分配时的精确页数 N 逐块返还（free_exact_pages）。
    // 必须与 alloc 时的 params.exact_alloc 一致：两种占用形态不可交叉释放，
    // 传错会命中 TARGET_NOT_FREE / 静默释放相邻块（V5 底座无法区分
    // OCCUPIED 与 NONLEAF），调用方必须配对。
    /*
     * 归还物理页。
     * 返回：
     *   0        成功
     *   -EINVAL  size==0 或未 4K 对齐 / 重复释放 / 非本分配形态
     *   -ERANGE  区间不归属任何 BCB
     *   -ENODEV  FPA 未初始化
     *   -EIO     账本同步或 BCB 一致性失败
     * 失败副作用：失败时不修改账本（BCB 层可能在部分失败时已部分返还，
     *             见 BCB 契约）。
     */
    static int free(phyaddr_t base, uint64_t size, bool exact = false);

    // 归还一段「预先占用」的连续物理页区间（如 init 时代登记的 initramfs
    // 线性区间）：base / size 均须 4K 对齐、任意页数/任意起始对齐。要求
    // 区间内每页在 page_frame_state_mgr 账本中状态均为 expected_state，
    // 且对应 BCB 中无任何 FREE 节点/祖先，否则 fail-closed 不修改任何状态。
    // 成功后按最大对齐 2^k 块逐块 order_return、账本翻 free 并累计 free_count。
    // 前置：boot 期单线程调用（跨 BCB 时先全量预检再逐段提交）。
    /*
     * 返回：
     *   0        成功
     *   -EINVAL  参数非法（未对齐/size==0）/账本状态非 expected_state/区间非全占用
     *   -ERANGE  溢出或区间不归属任何 BCB
     *   -ENODEV  FPA 未初始化
     *   -EIO     提交阶段 BCB/账本失败（此前已提交段不回滚）
     * 预检失败副作用：无（账本与位图均未改）。
     */
    static int free_range(phyaddr_t base, uint64_t size,
                          page_state_t expected_state);
    static fpa_stats get_fpa_stats();//当前本地 CPU 的统计数据，必须在 second_stage 初始化完成后才可以调用，否则行为未定义
    static fpa_stats get_fpa_stats(uint64_t pid);//pid 为处理器 id，必须在 second_stage 初始化完成后才可以调用，否则行为未定义，不提供锁保护
    static fpa_stats get_fpa_stats_all();//所有统计信息的总计，除 bcb_scan_max 是取最大，其他字段是求和，不在锁保护下
    // 总 FPA 预算：Init 时累计的全部可用内存字节数（g_all_avaliable_mem_accumulate）。
    // 供测试水位线（如 MMU 压测取 75%）使用；必须在 Init 完成后调用。
    static uint64_t get_total_budget_bytes();
    // 总可用物理页数（4K 页；= get_total_budget_bytes() >> 12）。启动 Init 后有效。
    static uint64_t get_total_pages();
    // 当前空闲物理页数（4K 页；原子计数，alloc/free/free_range 成功路径同步维护）。
    // 水位判定 / meminfo / vm_stat 的唯一 free 真值；Init 完成前返回 0。
    static uint64_t get_free_pages();
    // 当前空闲字节数（= get_free_pages() << 12；与水位同源的原子快照）。
    static uint64_t get_free_bytes();
    // 打印所有 BCB 的完整统计信息
    static void print_all_bcb_statistics();
};
extern spinlock_cpp_t FPA_modify;
