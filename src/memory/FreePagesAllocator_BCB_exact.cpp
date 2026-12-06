// ════════════════════════════════════════════════════════════════
// FreePagesAllocator_BCB_exact.cpp
//
// BCB 层「精确页分配 / 精确返还」（BCB 独立入口；FPA 尚未接线）
//
// 背景：
//   allocate_buddy_way 把 size 上取整到 2 的幂 order 后整块占用。size 不是
//   2 的幂时，尾部 (2^order - N) 页在 buddy 图上被标 OCCUPIED，但这部分页
//   调用方永远用不到；而 FPA 的账本只按需求页数 N 记账，两套口径不一致。
//
// 本文件的做法：
//   N = ceil(size / 4K)
//   1) 按最小上界 order 取候选空闲块（缓存优先，其次 find_candidate）；
//   2) 沿需求边界把候选块分裂开；
//   3) 只把头部 [0, N) 的极大二进制块逐个 order_occupy_try；
//   4) 尾部 [N, 2^order) 一直是 FREE —— 不「先占再还」。
//
// 为什么不能「先整块占用、再用 free_buddy_way 还尾部」：
//   底座 split() 要求目标节点 NODE_FREE；occupy_internal 不写子树，
//   整块占用后子树是 NODE_NONEXIST；而 order_return() 要求目标节点
//   NODE_OCCUPIED。因此对已占块做 split / free 都会命中 TARGET_NOT_FREE。
//   「先雕后占」只依赖 FREE 节点上的 split + occupy，顺序反过来才成立。
//
// 关键不变量（与底座 btree_validation 对齐）：
//   * 头部使用 [0, N) 的规范前缀分解（N 的二进制位，从高到低、地址升序），
//     任意两个被占块互不为兄弟；否则它们会合成父块而不成其为极大块。
//     所以 occupy_internal 的「占用坍缩」不会在头部触发，free 侧能用同一组
//     (order, offset) 精确寻址。
//   * 尾部是 [N, 2^order) 的规范分解，同样不存在「兄弟同时 FREE」，
//     不会残留应合并未合并的 NONLEAF。
//
// 契约（刻意严格，违反即返错，不去猜）：
//   * free_exact_pages 的 base/size 必须与 allocate_exact_pages 的实参一致；
//     size 允许落在同一个 4K 内；base 必须 4K 对齐。
//   * 与 allocate_buddy_way / free_buddy_way 的占用形态不兼容：
//     整块占用是单个 OCCUPIED 节点，精确分配是 NONLEAF + 头部子块。
//     两种 API 禁止交叉释放（会命中 TARGET_NOT_FREE，而不是静默改错）。
// ════════════════════════════════════════════════════════════════

#include "memory/FreePagesAllocator.h"

namespace {

// 头部/尾部块数量上限：最大 order 下 popcount 不超过 ORDER_COUNT。
constexpr uint8_t EXACT_CHUNK_MAX = 65;

inline uint8_t exact_floor_log2(uint64_t v)
{
    return static_cast<uint8_t>(63 - __builtin_clzll(v));
}

} // namespace

// ================================================================
// allocate_exact_pages
// ================================================================

phyaddr_t FreePagesAllocator::BuddyControlBlock::allocate_exact_pages(
    uint64_t size, KURD_t& result, uint8_t align_log2)
{
    using namespace MEMMODULE_LOCATIONS::FREEPAGES_ALLOCATOR_BUDDY_CONTROL_BLOCK_EVENTS_CODES;

    const auto make_fail = [](uint16_t reason) {
        return KURD_t(result_code::FAIL, reason, module_code::MEMORY,
                      MEMMODULE_LOCATIONS::LOCATION_CODE_FREEPAGES_ALLOCATOR_BUDDY_CONTROL_BLOCK,
                      EVENT_CODE_ALLOCATE_BUDY_WAY,
                      level_code::ERROR, err_domain::CORE_MODULE);
    };
    const auto make_fatal = [](uint16_t reason) {
        return KURD_t(result_code::FATAL, reason, module_code::MEMORY,
                      MEMMODULE_LOCATIONS::LOCATION_CODE_FREEPAGES_ALLOCATOR_BUDDY_CONTROL_BLOCK,
                      EVENT_CODE_ALLOCATE_BUDY_WAY,
                      level_code::FATAL, err_domain::CORE_MODULE);
    };
    const auto make_success = []() {
        return KURD_t(result_code::SUCCESS, 0, module_code::MEMORY,
                      MEMMODULE_LOCATIONS::LOCATION_CODE_FREEPAGES_ALLOCATOR_BUDDY_CONTROL_BLOCK,
                      EVENT_CODE_ALLOCATE_BUDY_WAY,
                      level_code::INFO, err_domain::CORE_MODULE);
    };

    // ── 前置校验 ──
    if (!fnd.is_adult()) {
        // 幼年态请走 juvenile_alloc，不走成年态精确路径。
        result = make_fail(allocate_results::FAIL_REASONS::FAIL_REASON_CODE_NO_AVALIABLE_BUDDY);
        statistics.alloc_times_fail++;
        return 0;
    }
    if (size == 0) {
        result = make_fail(allocate_results::FAIL_REASONS::FAIL_REASON_CODE_INVALID_SIZE);
        statistics.alloc_times_fail++;
        return 0;
    }

    const uint64_t need_pages = (size + _4KB_PAGESIZE - 1) >> 12;
    const uint8_t  need_order = size_to_order(size);
    const uint8_t  align_order = align_log2 > 12
                                     ? static_cast<uint8_t>(align_log2 - 12)
                                     : 0;
    const uint8_t  target_order = need_order > align_order ? need_order : align_order;

    if (target_order > max_supprt_order) {
        result = make_fail(allocate_results::FAIL_REASONS::FAIL_REASON_CODE_ACQUIRE_SIZE_TO_BIG);
        statistics.alloc_times_fail++;
        return 0;
    }

    // ── 1. 取候选空闲块：(target_order, 块起页偏移) ──
    // 块起页偏移 = 该 order 下的 offset << order（页为单位，相对本 BCB base）。
    uint64_t block_page = 0;
    bool     found      = false;

    // Phase 1: 缓存（cache_pick 已用 is_free 验证过）
    for (uint8_t i = target_order; i <= max_supprt_order; ++i) {
        uint64_t cached_offset = 0;
        if (!cache_pick(i, cached_offset)) {
            continue;
        }
        block_page = cached_offset << i;
        if (i > target_order) {
            KURD_t split_kurd = fnd.split(i, cached_offset, target_order);
            if (!success_all_kurd(split_kurd)) {
                result = split_kurd;
                statistics.alloc_times_fail++;
                return 0;
            }
            statistics.split_count += (i - target_order);
        }
        found = true;
        break;
    }

    // Phase 2: 底座
    if (!found) {
        statistics.scan_count++;
        if (target_order < DESINGED_MAX_SUPPORT_ORDER) {
            statistics.suggest_miss[target_order]++;
        }

        uint8_t  base_order = target_order;
        uint64_t offset     = fnd.find_candidate(base_order, result);
        if (!success_all_kurd(result)) {
            statistics.alloc_times_fail++;
            return 0;
        }
        block_page = offset << base_order;
        if (base_order > target_order) {
            KURD_t split_kurd = fnd.split(base_order, offset, target_order);
            if (!success_all_kurd(split_kurd)) {
                result = split_kurd;
                statistics.alloc_times_fail++;
                return 0;
            }
            statistics.split_count += (base_order - target_order);
        }
        found = true;
    }

    // ── 2. 沿需求边界雕开，只占头部 ──
    // 已占块清单：任何一步失败都按清单回滚，不留半占用态。
    uint8_t  chunk_order[EXACT_CHUNK_MAX];
    uint64_t chunk_page[EXACT_CHUNK_MAX];
    uint8_t  chunk_count = 0;

    const auto rollback = [&]() {
        while (chunk_count > 0) {
            --chunk_count;
            KURD_t ignored;
            (void)fnd.order_return(chunk_order[chunk_count],
                                   chunk_page[chunk_count] >> chunk_order[chunk_count],
                                   ignored);
        }
    };

    uint64_t page   = block_page;
    uint64_t remain = need_pages;
    uint8_t  level  = target_order;

    while (remain > 0) {
        const uint8_t k = exact_floor_log2(remain);

        // 沿左孩子下降到 k，右兄弟保持 FREE。
        while (level > k) {
            const uint64_t off_at_level = page >> level;
            if (!fnd.is_free(level, off_at_level)) {
                rollback();
                result = make_fatal(0);
                statistics.alloc_times_fail++;
                return 0;
            }
            KURD_t split_kurd = fnd.split(level, off_at_level,
                                          static_cast<uint8_t>(level - 1));
            if (!success_all_kurd(split_kurd)) {
                rollback();
                result = split_kurd;
                statistics.alloc_times_fail++;
                return 0;
            }
            statistics.split_count++;
            --level;
        }

        // 只占这一块头部。
        const uint64_t off_at_k = page >> k;
        if (!fnd.is_free(k, off_at_k)) {
            rollback();
            result = make_fatal(0);
            statistics.alloc_times_fail++;
            return 0;
        }
        if (chunk_count >= EXACT_CHUNK_MAX) {
            // 规范分解块数不可能超过 ORDER_COUNT；到此说明内部状态已乱。
            rollback();
            result = make_fatal(0);
            statistics.alloc_times_fail++;
            return 0;
        }
        KURD_t occupy_kurd = fnd.order_occupy_try(k, off_at_k);
        if (!success_all_kurd(occupy_kurd)) {
            rollback();
            result = occupy_kurd;
            statistics.alloc_times_fail++;
            return 0;
        }
        chunk_order[chunk_count] = k;
        chunk_page[chunk_count]  = page;
        ++chunk_count;

        page   += (1ull << k);
        remain -= (1ull << k);
    }

    // ── 3. 尾部落缓存 ──
    // 尾部 [N, 2^order) 是规范分解，按「最大对齐块」逐段插入 cache，
    // 让后续小分配有机会直接命中，不必重新扫底座。
    const uint64_t block_end_page = block_page + (1ull << target_order);
    uint64_t tail_page = block_page + need_pages;
    while (tail_page < block_end_page) {
        uint64_t tail_remain = block_end_page - tail_page;
        uint64_t chunk_pages = tail_page & (~tail_page + 1ull);   // lowbit，tail_page > 0
        while (chunk_pages > tail_remain) {
            chunk_pages >>= 1;
        }
        const uint8_t tail_order = exact_floor_log2(chunk_pages);
        cache_insert(tail_order, tail_page >> tail_order);
        tail_page += chunk_pages;
    }

    statistics.alloc_times_success++;
    result = make_success();
    return base + (block_page << 12);
}

// ================================================================
// free_exact_pages
// ================================================================

KURD_t FreePagesAllocator::BuddyControlBlock::free_exact_pages(
    phyaddr_t addr, uint64_t size)
{
    using namespace MEMMODULE_LOCATIONS::FREEPAGES_ALLOCATOR_BUDDY_CONTROL_BLOCK_EVENTS_CODES;

    const auto make_fail = [](uint16_t reason) {
        return KURD_t(result_code::FAIL, reason, module_code::MEMORY,
                      MEMMODULE_LOCATIONS::LOCATION_CODE_FREEPAGES_ALLOCATOR_BUDDY_CONTROL_BLOCK,
                      EVENT_CODE_FREE,
                      level_code::ERROR, err_domain::CORE_MODULE);
    };
    const auto make_success = []() {
        return KURD_t(result_code::SUCCESS, 0, module_code::MEMORY,
                      MEMMODULE_LOCATIONS::LOCATION_CODE_FREEPAGES_ALLOCATOR_BUDDY_CONTROL_BLOCK,
                      EVENT_CODE_FREE,
                      level_code::INFO, err_domain::CORE_MODULE);
    };

    using namespace MEMMODULE_LOCATIONS::FREEPAGES_ALLOCATOR_BUDDY_CONTROL_BLOCK_EVENTS_CODES
        ::free_results::FAIL_REASONS;

    // 与 FreePagesAllocator::free 的口径一致：size == 0 也归为 BASE_NOT_BELONG。
    if (size == 0) {
        return make_fail(FAIL_REASON_CODE_BASE_NOT_BELONG);
    }
    if (!is_addr_belong_to_this_BCB_no_lock(addr) ||
        !is_addr_belong_to_this_BCB_no_lock(addr + size - 1)) {
        return make_fail(FAIL_REASON_CODE_BASE_NOT_BELONG);
    }
    if (!fnd.is_adult()) {
        return make_fail(FAIL_REASON_CODE_BASE_NOT_BELONG);
    }
    // 精确分解要求基址 4K 对齐（FPA 层的分配天然满足）。
    if (((addr - base) & (_4KB_PAGESIZE - 1)) != 0) {
        return make_fail(FAIL_REASON_CODE_BASE_NOT_BELONG);
    }

    const uint64_t need_pages = (size + _4KB_PAGESIZE - 1) >> 12;
    const uint64_t base_page  = (addr - base) >> 12;

    // 与分配侧完全相同的规范前缀分解：从大到小、地址升序。
    // 最后一块最小且在最高地址；它合并到顶后正好可以作为 cache hint。
    uint64_t page      = base_page;
    uint64_t remain    = need_pages;
    uint8_t  final_order = 0;
    uint64_t top_page  = page;

    while (remain > 0) {
        const uint8_t k = exact_floor_log2(remain);
        // 防御：分配侧保证 base_page 按最大块对齐；不满足说明 size/base 传错。
        if ((page & ((1ull << k) - 1)) != 0) {
            return make_fail(FAIL_REASON_CODE_BASE_NOT_BELONG);
        }

        KURD_t return_kurd;
        const uint8_t returned_order = fnd.order_return(k, page >> k, return_kurd);
        if (returned_order >= 0x40) {
            // 错误已由 order_return 填入；此前已返还的块不回卷（契约违反）。
            return return_kurd;
        }

        final_order = returned_order;
        top_page    = page;
        page       += (1ull << k);
        remain     -= (1ull << k);
    }

    // 最后一块向上折叠到 final_order，把折叠后的整块设为 hint。
    cache_insert(final_order, top_page >> final_order);
    statistics.free_times_success++;
    return make_success();
}
