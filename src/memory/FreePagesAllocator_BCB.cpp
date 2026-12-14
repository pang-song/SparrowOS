#include "memory/FreePagesAllocator.h"
#include "memory/all_pages_arr.h"
#include "memory/page_frame_state_mgr.h"
#include "log/printk.h"
#include "util/OS_utils.h"
#include "panic.h"
#include "abi/src_loc.h"

// ════════════════════════════════════════════════════════════════
// BCB v5: BCB_fnd_V5 适配
//   - 1-bit 堆编码位图 (2·2^N bits)，单层扫描 + next-fit 游标
//   - BCB 层缓存: 单 hint/order，用 is_free 低成本验证
//   - 底座负责块操作: find_candidate + split + order_occupy_try + order_return
// ════════════════════════════════════════════════════════════════

// ================================================================
// 地址归属
// ================================================================

bool FreePagesAllocator::BuddyControlBlock::is_addr_belong_to_this_BCB_no_lock(phyaddr_t addr)
{
    return (addr >= this->base) && (addr < (this->base + (1ull << (max_supprt_order + 12))));
}

// ================================================================
// KURD 模板（空 KURD 占位）
// ================================================================

KURD_t FreePagesAllocator::BuddyControlBlock::default_success()
{
    return KURD_t();
}

KURD_t FreePagesAllocator::BuddyControlBlock::default_error()
{
    return KURD_t();
}

KURD_t FreePagesAllocator::BuddyControlBlock::default_fatal()
{
    return KURD_t();
}

KURD_t FreePagesAllocator::BuddyControlBlock::default_kurd()
{
    return KURD_t();
}

// ================================================================
// size_to_order
// ================================================================

uint8_t FreePagesAllocator::BuddyControlBlock::size_to_order(uint64_t size)
{
    if (size == 0) return 0;
    uint64_t numof_4kbpgs = (size + _4KB_PAGESIZE - 1) / _4KB_PAGESIZE;
    auto next_pow2 = [](uint64_t n) -> uint64_t {
        n--; n |= n >> 1; n |= n >> 2; n |= n >> 4; n |= n >> 8; n |= n >> 16; n |= n >> 32; n++;
        return n;
    };
    return 63 - __builtin_clzll(next_pow2(numof_4kbpgs));
}

// ================================================================
// 缓存: 单 hint/order, 用 is_free 低成本验证
// ================================================================

void FreePagesAllocator::BuddyControlBlock::cache_insert(uint8_t order, uint64_t idx)
{
    if (order >= DESINGED_MAX_SUPPORT_ORDER) return;
    // 单 hint: 直接覆盖旧条目（最近释放原则）
    for (uint8_t i = 0; i < PER_ORDER_CACHE_SUGGEST_COUNT; ++i) {
        if (suggest_order_free_page_index[order][i] == INVALID_INBCB_INDEX) {
            suggest_order_free_page_index[order][i] = idx;
            return;
        }
    }
    uint8_t& cursor = suggest_order_cache_cursor[order];
    suggest_order_free_page_index[order][cursor] = idx;
    cursor = (cursor + 1) % PER_ORDER_CACHE_SUGGEST_COUNT;
}

bool FreePagesAllocator::BuddyControlBlock::cache_pick(uint8_t order, uint64_t& out_idx)
{
    if (order >= DESINGED_MAX_SUPPORT_ORDER) return false;
    for (uint8_t i = 0; i < PER_ORDER_CACHE_SUGGEST_COUNT; ++i) {
        uint64_t idx = suggest_order_free_page_index[order][i];
        if (idx == INVALID_INBCB_INDEX) continue;
        // 快速验证：检查 (order,idx) 在底座中是否仍为 FREE
        if (!fnd.is_free(order, idx)) {
            // 过期（因折叠合并），移除
            suggest_order_free_page_index[order][i] = INVALID_INBCB_INDEX;
            continue;
        }
        out_idx = idx;
        suggest_order_free_page_index[order][i] = INVALID_INBCB_INDEX;
        statistics.suggest_hit[order]++;
        return true;
    }
    statistics.suggest_miss[order]++;
    return false;
}

// ================================================================
// can_alloc
// ================================================================

bool FreePagesAllocator::BuddyControlBlock::can_alloc(uint8_t order)
{
    // 状态自适应：幼年态只有 free_count[0] 有意义（所需页数 = 1<<order）；
    // 成年态按 per-order 检查（允许从高阶分裂）
    if (fnd.is_juvenile()) {
        return fnd.get_free_count(0) >= (1ull << order);
    }
    for (uint8_t o = order; o <= max_supprt_order; o++) {
        if (fnd.order_exist_check(o)) return true;
    }
    return false;
}

// ================================================================
// 叶子位图批量打包（构造期专用，纯 GPR 无 SIMD）
// ================================================================
// 账本每条 = 1 字节（page_state_t），free == 0。一次读 8 页（8 字节）压成 8 bit：
//   · 快路：v == 0（8 页全 free）直接 0xFF —— 真实负载绝大多数走这里；
//   · 慢路：精确零字节判定
//       t = (v & 0x7F..) + 0x7F..  非零页的 bit7 必被顶成 1，且不进位到相邻字节；
//       z = ~(t | v | 0x7F..)      只有零页残留 0x80；
//       z 的 bit7 落在 0/8/…/56，乘 0x0102040810204080 后高 8 位即压缩结果
//     （乘法的高位项被 64 位截断，只有 j==i 的对齐项落在 bit 56+i）。
namespace {

static_assert(sizeof(page) == 1, "pages_arr 必须是 1B/页，批量打包以此为前提");

inline uint64_t pack_eight_page_states(uint64_t v)
{
    if (v == 0) return 0xFFull;
    const uint64_t t = (v & 0x7F7F7F7F7F7F7F7FULL) + 0x7F7F7F7F7F7F7F7FULL;
    const uint64_t z = ~(t | v | 0x7F7F7F7F7F7F7F7FULL) & 0x8080808080808080ULL;
    return ((z >> 7) * 0x0102040810204080ULL) >> 56;
}

// 64 页状态 → 一个叶位图字（bit i = 第 i 页 free）
inline uint64_t pack_leaf_word(const page* pages)
{
    uint64_t word = 0;
    for (uint64_t g = 0; g < 8; ++g) {
        uint64_t v;
        __builtin_memcpy(&v, pages + (g << 3), sizeof v);   // 1B/页 × 8 页
        word |= pack_eight_page_states(v) << (g << 3);
    }
    return word;
}

} // namespace

// ================================================================
// 构造
// ================================================================

FreePagesAllocator::BuddyControlBlock::BuddyControlBlock(phyaddr_t base,vaddr_t bitmap_vbase, uint8_t max_support_order)
{
    this->max_supprt_order = max_support_order;
    this->base = base;

    // 一次区间定位，同时拿到 pages_arr 在该区间上的线性入口。
    // 之后整块叶子位图都在这条连续 VA 上批量读，不再逐页做区间二分。
    page_frame_state_mgr::region_desc_t region;
    const bool region_ok = (page_frame_state_mgr::region_of(base, &region) == 0);
    const uint64_t region_off_pages = region_ok ? ((base - region.base) >> 12) : 0;

    // 计算本 BCB 页基址在 page_frame_state_mgr::pages_arr 中的条目下标
    // （alloc/free 据此用 idx_base_* 直写账本）。失败置 INVALID，alloc/free 会拒绝。
    {
        uint64_t bidx = INVALID_INBCB_INDEX;
        if (region_ok && region_off_pages < region.numof4kbpgs)
            bidx = region.baseidx_in_memmap + region_off_pages;
        this->pages_arr_base_idx = bidx;
    }
    for (uint8_t i = 0; i < DESINGED_MAX_SUPPORT_ORDER; i++) {
        for (uint8_t j = 0; j < PER_ORDER_CACHE_SUGGEST_COUNT; j++)
            suggest_order_free_page_index[i][j] = INVALID_INBCB_INDEX;
        suggest_order_cache_cursor[i] = 0;
    }
    __builtin_memset(&statistics, 0, sizeof(statistics));

    // 依据 page_frame_state_mgr（收养自 init 的 pages_arr 账本）写实 order-0 叶子位图：
    // 本 BCB 管理物理区间 [base, base + 2^max_support_order 页)，free → 叶位置 1，
    // 否则 0。随后 inherit_init 按叶子位图统计 free_count[0]。
    // V5 位图布局：bit [0,2^N) 内部节点，bit [2^N,2^(N+1)) 叶子；
    // 第 i 叶对应物理页 base + i*4096，叶子位 = (1<<N) + i。
    //
    // 批量口径（2026-12-09 第三修）：账本在区间内是连续 1B/页，region_of 一次
    // 定位给出入口后，按 8 页一个 u64 读、压成 8 bit，整块叶子位图一次扫完；
    // 不再每页一次 state_query（那等于每页重复一次区间二分）。
    //
    // 清 0 纪律（2026-12-09）：
    //   · 叶区不做预清零：按 64 页一个 u64 字整字覆盖写（0 也写），
    //     既省掉"逐位清 2^N 次"的扫描，也不留旧位。
    //   · 非叶区不在这里清：fold_up_from_leaves 折叠前会用 __builtin_memset
    //     把整个非叶半区归零。叶区被啃洞（0）时，若残留父节点 1，折叠后会
    //     出现"父=1 而子=0"的结构性矛盾——所以半区清零是折叠的前置条件。
    {
        const uint64_t leaf_cnt      = 1ull << max_support_order;
        const uint64_t leaf_bit_base = 1ull << max_support_order;
        uint64_t* const words        = reinterpret_cast<uint64_t*>(bitmap_vbase);

        // BCB 计划块由 Init 从某个区间内部切出，正常情况下整块落在同一区间内。
        // 覆盖校验失败才退回旧的逐页 state_query 路径（防御，正常不触发）。
        const bool region_covers =
            region_ok && region_off_pages <= region.numof4kbpgs &&
            leaf_cnt <= region.numof4kbpgs - region_off_pages;

        if (max_support_order >= 6) {
            // 叶区起点 2^N 是 64 的整数倍（N>=6），可整字覆盖写。
            const uint64_t leaf_word_base = leaf_bit_base >> 6;
            const uint64_t leaf_word_cnt  = leaf_cnt >> 6;
            if (region_covers) {
                const page* src = region.pages + region_off_pages;
                for (uint64_t w = 0; w < leaf_word_cnt; ++w)
                    words[leaf_word_base + w] = pack_leaf_word(src + (w << 6));
            } else {
                for (uint64_t w = 0; w < leaf_word_cnt; ++w) {
                    uint64_t word = 0;
                    const uint64_t page_base = w << 6;   // 本字第 0 页在本 BCB 内的页偏移
                    for (uint64_t b = 0; b < 64; ++b) {
                        const phyaddr_t page = base + ((page_base + b) << 12);
                        page_state_t st;
                        const bool is_free = (page_frame_state_mgr::state_query(page, &st) == 0)
                                          && (st == page_state_t::free);
                        if (is_free)
                            word |= (1ull << b);
                    }
                    words[leaf_word_base + w] = word;
                }
            }
        } else {
            // 兼容路径：N<6 时叶区不足一字，逐位清 + 置。当前 FPA 只构造
            // order>=min_bcb_order(10) 的 BCB，这里仅为类契约完整保留。
            for (uint64_t b = leaf_bit_base; b < leaf_bit_base + leaf_cnt; b++)
                words[b >> 6] &= ~(1ull << (b & 63));
            for (uint64_t i = 0; i < leaf_cnt; i++) {
                const phyaddr_t page = base + (i << 12);
                page_state_t st;
                const bool is_free = (page_frame_state_mgr::state_query(page, &st) == 0)
                                  && (st == page_state_t::free);
                if (is_free) {
                    const uint64_t bit = leaf_bit_base + i;
                    words[bit >> 6] |= (1ull << (bit & 63));
                }
            }
        }
    }

    fnd.inherit_init(bitmap_vbase,max_support_order);
    fnd.fold_up_from_leaves();
}

FreePagesAllocator::BuddyControlBlock::BuddyControlBlock()
{
    this->pages_arr_base_idx = INVALID_INBCB_INDEX;
}

// ================================================================
// allocate_buddy_way — 成年态专用分配（仅 ADULT 态可调）
// 先试缓存，miss 则 fallback 底座。幼年态请走 juvenile_alloc。
// ================================================================

phyaddr_t FreePagesAllocator::BuddyControlBlock::allocate_buddy_way(
    uint64_t size, KURD_t& result, uint8_t align_log2)
{
    KURD_t error = default_error();

    // ── 状态校验：仅成年态允许（幼年态请走 juvenile_alloc） ──
    if (!fnd.is_adult()) {
        result = error;
        statistics.alloc_times_fail++;
        return 0;
    }

    uint8_t order = size_to_order(size);
    uint8_t align_order = align_log2 > 12 ? align_log2 - 12 : 0;
    order = order > align_order ? order : align_order;

    if (order > max_supprt_order || align_order > max_supprt_order) {
        result = error;
        return 0;
    }

    // ── Phase 1: 试缓存 (从低到高扫 orders, is_free 低成本验证) ──
    for (uint8_t i = order; i <= max_supprt_order; i++) {
        uint64_t cached_offset = INVALID_INBCB_INDEX;
        if (!cache_pick(i, cached_offset))
            continue;

        // 缓存命中（cache_pick 已通过 is_free 验证有效）
        uint64_t final_offset = cached_offset;
        if (i > order) {
            result = fnd.split(i, cached_offset, order);
            if (!success_all_kurd(result))
                return 0;
            final_offset = cached_offset << (i - order);
        }

        result = fnd.order_occupy_try(order, final_offset);
        if (!success_all_kurd(result))
            return 0;
        statistics.alloc_times_success++;
        phyaddr_t res_addr = base + (final_offset << (order + 12));
        result = default_success();
        return res_addr;
    }

    // ── Phase 2: 缓存全 miss → 底座 find_candidate ──
    statistics.suggest_miss[order]++;
    statistics.scan_count++;

    uint8_t base_order = order;
    uint64_t offset = fnd.find_candidate(base_order, result);
    if (!success_all_kurd(result)) {
        statistics.alloc_times_fail++;
        return 0;
    }

    // ── Phase 3: 分裂 → 缓存右兄弟链 ──
    if (base_order > order) {
        result = fnd.split(base_order, offset, order);
        if (!success_all_kurd(result))
            return 0;

        // 缓存各级右兄弟
        uint64_t so = offset;
        for (uint8_t o = base_order; o > order + 1; o--) {
            cache_insert(o - 1, so * 2 + 1);
            so = so * 2;
        }
        cache_insert(order, so * 2 + 1);

        offset <<= (base_order - order);
    }

    // ── Phase 4: 占用 ──
    result = fnd.order_occupy_try(order, offset);
    if (!success_all_kurd(result))
        return 0;

    statistics.alloc_times_success++;
    statistics.split_count += (base_order - order);

    phyaddr_t res_addr = base + (offset << (order + 12));
    result = default_success();
    return res_addr;
}

// ================================================================
// free_buddy_way
// ================================================================

KURD_t FreePagesAllocator::BuddyControlBlock::free_buddy_way(phyaddr_t addr, uint64_t size)
{
    KURD_t error = default_error();

    if (!is_addr_belong_to_this_BCB_no_lock(addr) ||
        !is_addr_belong_to_this_BCB_no_lock(addr + size - 1)) {
        return error;
    }

    // ── 状态校验：仅成年态允许（幼年态请走 juvenile_free） ──
    if (!fnd.is_adult()) {
        return error;
    }

    uint8_t order = size_to_order(size);
    uint64_t offset = (addr - this->base) >> (order + 12);

    KURD_t kurd;
    uint8_t final_order = fnd.order_return(order, offset, kurd);
    if (final_order >= 0x40)
        return kurd;  // 错误已由 order_return 填入 kurd

    // 缓存折叠后的最终块（原始 offset 可能已折叠到更高 order）
    uint64_t coalesced_offset = offset >> (final_order - order);
    cache_insert(final_order, coalesced_offset);

    statistics.free_times_success++;
    return kurd;
}

// ================================================================
// range_all_occupied_no_lock / free_range_pages
//   「预先占用的连续页区间」归还（init 继承的线性占用块，不来自 alloc）。
//   与 free_buddy_way 的区别：size 任意、base 任意页对齐；按最大对齐 2^k
//   块规范分解，逐块校验无 FREE 节点/祖先后 order_return。
// ================================================================

namespace {

inline uint8_t range_floor_log2_u64(uint64_t v)
{
    return static_cast<uint8_t>(63 - __builtin_clzll(v));
}

/* 在 BCB 相对页偏移 [page_off, page_off+pages) 上按「当前页对齐与剩余页数
 * 取最大 k」做规范分解；对每块调用 pred(k, block_offset)（返回 false 表示
 * 校验失败）。返回 false 即某块校验失败。 */
template <typename Pred>
bool walk_aligned_blocks(uint64_t page_off, uint64_t pages, uint8_t max_order,
                         Pred pred)
{
    uint64_t p = page_off;
    uint64_t rem = pages;
    while (rem > 0) {
        const uint64_t align_sz =
            (p == 0) ? (1ull << max_order) : (p & (~p + 1ull));
        const uint64_t rem_sz = 1ull << range_floor_log2_u64(rem);
        const uint64_t sz = (align_sz < rem_sz) ? align_sz : rem_sz;
        const uint8_t k = range_floor_log2_u64(sz);
        if (!pred(k, p >> k)) return false;
        p += sz;
        rem -= sz;
    }
    return true;
}

}  // namespace

bool FreePagesAllocator::BuddyControlBlock::range_all_occupied_no_lock(
    phyaddr_t addr, uint64_t size) const
{
    if (size == 0 || (addr & 0xFFF) != 0 || (size & 0xFFF) != 0)
        return false;
    if (addr < base) return false;
    const uint64_t total_span = 1ull << (max_supprt_order + 12);
    if (addr - base >= total_span) return false;
    if (size > total_span - (addr - base)) return false;
    const uint64_t page_off = (addr - base) >> 12;
    const uint64_t pages = size >> 12;
    return walk_aligned_blocks(page_off, pages, max_supprt_order,
        [this](uint8_t k, uint64_t offset) {
            return fnd.can_return_block(k, offset);
        });
}

KURD_t FreePagesAllocator::BuddyControlBlock::free_range_pages(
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

    if (size == 0 || (addr & 0xFFF) != 0 || (size & 0xFFF) != 0)
        return make_fail(FAIL_REASON_CODE_BASE_NOT_BELONG);
    if (!is_addr_belong_to_this_BCB_no_lock(addr) ||
        !is_addr_belong_to_this_BCB_no_lock(addr + size - 1)) {
        return make_fail(FAIL_REASON_CODE_BASE_NOT_BELONG);
    }
    if (!fnd.is_adult()) {
        return make_fail(FAIL_REASON_CODE_BASE_NOT_BELONG);
    }

    const uint64_t page_off = (addr - base) >> 12;
    const uint64_t pages = size >> 12;

    // 先全量校验：任一分解块不满足「全占用」即失败，位图一字不改。
    if (!walk_aligned_blocks(page_off, pages, max_supprt_order,
            [this](uint8_t k, uint64_t offset) {
                return fnd.can_return_block(k, offset);
            })) {
        return make_fail(FAIL_REASON_CODE_BASE_NOT_BELONG);
    }

    // 再逐块归还：规范分解块互不为祖先；order_return 内部按 V5 规范折叠。
    bool ok = true;
    uint64_t failed_p = 0;
    walk_aligned_blocks(page_off, pages, max_supprt_order,
        [&](uint8_t k, uint64_t offset) -> bool {
            KURD_t return_kurd;
            const uint8_t final_order =
                fnd.order_return(k, offset, return_kurd);
            if (final_order >= 0x40) {
                ok = false;
                failed_p = offset << k;
                return false;
            }
            // 折叠后的整块（页偏移 offset<<k 向右折叠）作为 cache hint。
            const uint64_t block_page = offset << k;
            cache_insert(final_order, block_page >> final_order);
            return true;
        });
    if (!ok) {
        // 校验阶段已保证可归还；走到这里说明运行时树与预检之间被并发改动，
        // 或底座内部状态异常。上报具体失败块页偏移，交调用方 fail-closed。
        (void)failed_p;
        return make_fail(FAIL_REASON_CODE_BASE_NOT_BELONG);
    }

    statistics.free_times_success++;
    return make_success();
}

// ================================================================
// free_pages_flush → 底座 btree_validation
// ================================================================

KURD_t FreePagesAllocator::BuddyControlBlock::free_pages_flush()
{
    return fnd.btree_validation();
}

// ================================================================
// is_addr_belong_to_this_BCB
// ================================================================

bool FreePagesAllocator::BuddyControlBlock::is_addr_belong_to_this_BCB(phyaddr_t addr)
{
    return is_addr_belong_to_this_BCB_no_lock(addr);
}

// ================================================================
// 辅助查询
// ================================================================

phyaddr_t FreePagesAllocator::BuddyControlBlock::get_base() { return this->base; }
uint8_t FreePagesAllocator::BuddyControlBlock::get_order() { return this->max_supprt_order; }
uint8_t FreePagesAllocator::BuddyControlBlock::get_max_order() { return this->max_supprt_order; }
bool FreePagesAllocator::BuddyControlBlock::is_bcb_avaliable() { return true; }

// 本 BCB 的空闲字节数：各阶 free_count 乘以该阶的块大小（4096 << order）。
// free_count 在 split/coalesce/occupy 里被同步维护（见 BCB_fnd），所以这里
// 只是求和，不重扫位图。启动期单核调用，不加锁。
//
// ⚠ 上界必须是 <= max_order，不能是 <：
//   pure_init() 把「整块全空闲」记成 free_count[max_order] = 1（根节点），
//   一个还没被 split 过的 BCB 在 order < max_order 上全是 0。写成 < 会让
//   这类 BCB 报 0 字节 —— 真机首测正是这样：31.6 GiB 里只数到 506 MiB
//   （只有被内核/位图切过的那几个低地址 BCB 算数），25% 水位线当场误判。
uint64_t FreePagesAllocator::BuddyControlBlock::free_bytes() const
{
    uint64_t bytes = 0;
    const uint8_t top = fnd.get_max_order();
    for (uint8_t o = 0; o <= top; ++o)
        bytes += fnd.get_free_count(o) << (12 + o);
    return bytes;
}

// ================================================================
// print 函数
// ================================================================

void FreePagesAllocator::BuddyControlBlock::print_basic_info_no_lock()
{
    pr_info("BCB base=0x%llx max_order=%u\n",
            (unsigned long long)(uintptr_t)(void*)(uint64_t)base,
            (uint32_t)max_supprt_order);
}

void FreePagesAllocator::BuddyControlBlock::print_bitmap_info_no_lock() {}
void FreePagesAllocator::BuddyControlBlock::print_basic_info()  { print_basic_info_no_lock(); }
void FreePagesAllocator::BuddyControlBlock::print_bitmap_info() {}
void FreePagesAllocator::BuddyControlBlock::print_bitmap_order_info_compress_no_lock(uint8_t) {}
void FreePagesAllocator::BuddyControlBlock::print_bitmap_order_interval_compress_no_lock(uint8_t, uint64_t, uint64_t) {}
void FreePagesAllocator::BuddyControlBlock::print_bitmap_order_info_compress(uint8_t o) { print_bitmap_order_info_compress_no_lock(o); }
void FreePagesAllocator::BuddyControlBlock::print_bitmap_order_interval_compress(uint8_t o, uint64_t b, uint64_t l) { print_bitmap_order_interval_compress_no_lock(o, b, l); }
void FreePagesAllocator::BuddyControlBlock::print_all_statistics()
{
    pr_info("  alloc_ok=%llu alloc_fail=%llu free_ok=%llu scan=%llu split=%llu\n",
            (unsigned long long)statistics.alloc_times_success,
            (unsigned long long)statistics.alloc_times_fail,
            (unsigned long long)statistics.free_times_success,
            (unsigned long long)statistics.scan_count,
            (unsigned long long)statistics.split_count);
}
