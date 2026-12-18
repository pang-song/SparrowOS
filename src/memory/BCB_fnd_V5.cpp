// ════════════════════════════════════════════════════════════════
// BCB_fnd_V5 — 1-bit 堆编码底座实现
//
// 位图：bit 0 保留；[1,2^N) 内部节点 1bit；[2^N,2^(N+1)) 叶子 1bit。
// 节点 idx = 2^(N-order) + offset；FREE = 1。
//
// 与 v4 的差异只在"表示 + 搜索"：
//   · 空间 2·2^N bits（v4 3·2^N）；
//   · 搜索 = free_count 选阶 + 目标层 word 扫描 + next-fit 游标
//     （v4 是 root DFS）；
//   · 保留 v4 的账本纪律：自动 free_count + is_free 验证缓存 +
//     btree_validation。
// ════════════════════════════════════════════════════════════════

#include "memory/BCB_fnd_V5.h"
#include "abi/src_loc.h"

namespace {

// 与 BCB 错误树既有 KURD 字段保持一致（module/location/event）
constexpr uint8_t  LOC            = 1;   // LOCATION_CODE_BCB_FOUNDATION
constexpr uint8_t  EV_FIND        = 1;
constexpr uint8_t  EV_SPLIT       = 2;
constexpr uint8_t  EV_OCCUPY      = 3;
constexpr uint8_t  EV_RETURN      = 4;
constexpr uint8_t  EV_VALIDATE    = 6;

constexpr uint16_t R_ORDER_RANGE  = 0x01;
constexpr uint16_t R_NOT_FREE     = 0x02;
constexpr uint16_t R_NO_CAND      = 0x20;
constexpr uint16_t R_BAD_INDEX    = 0x100;
constexpr uint16_t R_BAD_ORDER    = 0x101;
constexpr uint16_t R_DOUBLE_FREE  = 0x103;
constexpr uint16_t R_CONSISTENCY  = 0x100;

inline KURD_t k_ok(uint8_t ev)
{
    return KURD_t(result_code::SUCCESS, 0, module_code::INFRA, LOC,
                  ev, level_code::INFO, err_domain::CORE_MODULE);
}
inline KURD_t k_fail(uint8_t ev, uint16_t reason)
{
    return KURD_t(result_code::FAIL, reason, module_code::INFRA, LOC,
                  ev, level_code::ERROR, err_domain::CORE_MODULE);
}
inline KURD_t k_fatal(uint8_t ev, uint16_t reason)
{
    return KURD_t(result_code::FATAL, reason, module_code::INFRA, LOC,
                  ev, level_code::FATAL, err_domain::CORE_MODULE);
}

// 统计 [bit_off, bit_off+bit_cnt) 内的置位数（u64 字 + 首尾掩码）
uint64_t count_set_bits_range(const uint64_t* words,
                              uint64_t bit_off, uint64_t bit_cnt)
{
    if (bit_cnt == 0) return 0;
    const uint64_t w0 = bit_off >> 6;
    const uint64_t w1 = (bit_off + bit_cnt - 1) >> 6;
    uint64_t total = 0;
    for (uint64_t w = w0; w <= w1; ++w) {
        uint64_t word = words[w];
        if (w == w0 && (bit_off & 63))
            word &= ~0ull << (bit_off & 63);
        if (w == w1 && ((bit_off + bit_cnt) & 63))
            word &= (1ull << ((bit_off + bit_cnt) & 63)) - 1;
        total += (uint64_t)__builtin_popcountll(word);
    }
    return total;
}

} // namespace

// ================================================================
// 初始化
// ================================================================

void BCB_fnd_V5::pure_init(vaddr_t bitmap_va, uint8_t max_order_val)
{
    max_order = max_order_val;
    bitmap    = reinterpret_cast<uint64_t*>(bitmap_va);

    const uint64_t total_bits = 2ull << max_order;   // 2^(N+1)
    __builtin_memset(bitmap, 0, (total_bits >> 3));

    for (uint8_t i = 0; i < ORDER_COUNT; ++i) {
        free_count[i] = 0;
        scan_hint[i]  = 0;
    }
    bit_set(1, true);                 // root 整块空闲
    free_count[max_order] = 1;
    state = STATE_ADULT;
}

void BCB_fnd_V5::inherit_init(vaddr_t bitmap_va, uint8_t max_order_val)
{
    max_order = max_order_val;
    bitmap    = reinterpret_cast<uint64_t*>(bitmap_va);

    for (uint8_t i = 0; i < ORDER_COUNT; ++i) {
        free_count[i] = 0;
        scan_hint[i]  = 0;
    }
    const uint64_t leaf_base = 1ull << max_order;
    free_count[0] = count_set_bits_range(bitmap, leaf_base, leaf_base);
    state = STATE_JUVENILE;
}

void BCB_fnd_V5::init_from_leaves(vaddr_t bitmap_va, uint8_t max_order_val)
{
    inherit_init(bitmap_va, max_order_val);
}

// 自底向上把叶子合并成规范的最大空闲块。
//
// 三段式（2026-12-09 第二修）：
//   1) 极端图一步到位：inherit_init 已经扫过 order-0，free_count[0] 就是空闲
//      叶子数。等于 2^N → 整块空闲，清内部+叶子后直接置 root；等于 0 →
//      空树。两种极端图都 O(1)（外加必要的 memset），不再二次扫叶区。
//   2) 混合图按叶字扫描：order-0 以 64 页一个 u64 字为单位。
//      · 全 0 字：无贡献，跳过；
//      · 混合字：字内 6 轮单级合并，最多产生 order-5 节点；
//      · 全 1 字：不立刻落成 order-6，而是攒成连续 run。
//        叶字 w 就是 order-6 块 offset w；一条连续 cnt 个满字的 run 可按
//        对齐的 2^k 叶字块直接落成 order (6+k) 节点（二进制分解），
//        run 被非满字打断时已落的块保留（继承部分遗产）。
//   3) 不再需要内部层逐级合并：混合字产生不了 order-6（那要求 64 叶全 1），
//      而 64 页叶字边界本身与 order-6 对齐，所以 1..5 阶节点不会跨字合并；
//      6 阶以上的节点全部由 run 的二进制分解直接给出，天然是规范的最大块。
//
// 前置条件：非叶半区必须已经是 0。调用方（构造函数 / inherit_init）只保证
// 叶区写实；叶区里可能被啃洞（0），若非叶区残留父节点 1，折叠后会得到
// "父=1 而子=0"，直接破坏规范态。故这里先用 __builtin_memset 把
// [0, 2^N) 位（即非叶半区）整段归零，再开始折叠。叶区不做清零
// （除全空闲图的整片叶子清 0）。
tmp_error_locator BCB_fnd_V5::fold_up_from_leaves()
{
    if (state != STATE_JUVENILE)
        return SRC_LOC();

    // 非叶半区：bit [0, 2^N)。N>=3 时是整字节，直接 memset；
    // N<3 时与叶区共用一个字节，只能按位清。
    const uint64_t internal_bits = 1ull << max_order;
    if (max_order >= 3) {
        __builtin_memset(bitmap, 0, internal_bits >> 3);
    } else {
        bitmap[0] &= ~((1ull << internal_bits) - 1ull);
    }

    // inherit_init 已经扫过一遍 order-0，free_count[0] 就是空闲叶子数。
    // 全空闲 / 全占用两张极端图不必再扫第二遍：直接一步成型（继承这份遗产）。
    const uint64_t leaf_total = 1ull << max_order;
    const uint64_t leaf_free  = free_count[0];

    for (uint8_t i = 0; i < ORDER_COUNT; ++i) {
        free_count[i] = 0;
        scan_hint[i]  = 0;
    }

    if (leaf_free == leaf_total) {          // 整块全空闲 → root
        // 规范态父 1 ⇒ 子 0：整片叶子也要清掉，不能只置 root。
        if (max_order >= 3) {
            __builtin_memset(reinterpret_cast<uint8_t*>(bitmap) + (leaf_total >> 3),
                             0, leaf_total >> 3);
        } else {
            bitmap[0] &= ~(((1ull << leaf_total) - 1ull) << leaf_total);
        }
        bit_set(idx_of(max_order, 0), true);
        free_count[max_order] = 1;
        state = STATE_ADULT;
        return 0;
    }
    if (leaf_free == 0) {                   // 整块全占用 → 空树
        state = STATE_ADULT;
        return 0;
    }

    // 把 src_level 层的一个 u64 字（64 个节点）做 6 轮单级合并。
    // 合并只会把"同父且都=1"的兄弟清掉、把父置 1；落单的 1 留在原层。
    auto fold_six_rounds = [this](uint8_t src_level, uint64_t w) {
        for (uint8_t o = 1; o <= 6; ++o) {
            const uint64_t cnt = 1ull << (6 - o);
            for (uint64_t j = 0; j < cnt; ++j) {
                const uint64_t off = (w << (6 - o)) + j;
                const uint64_t l   = idx_of((uint8_t)(src_level + o - 1), off << 1);
                const uint64_t r   = l + 1;
                if (bit_get(l) && bit_get(r)) {
                    bit_set(l, false);
                    bit_set(r, false);
                    bit_set(idx_of((uint8_t)(src_level + o), off), true);
                    free_count[src_level + o - 1] -= 2;
                    free_count[src_level + o]     += 1;
                }
            }
        }
    };

    // 单级折叠：src_level 层两两合并到 src_level+1（顶部不足 64 节点时用）。
    auto fold_one_level = [this](uint8_t src_level, uint64_t pair_cnt) {
        for (uint64_t j = 0; j < pair_cnt; ++j) {
            const uint64_t l = idx_of(src_level, j << 1);
            const uint64_t r = l + 1;
            if (bit_get(l) && bit_get(r)) {
                bit_set(l, false);
                bit_set(r, false);
                bit_set(idx_of((uint8_t)(src_level + 1), j), true);
                free_count[src_level]     -= 2;
                free_count[src_level + 1] += 1;
            }
        }
    };

    // 一条连续全 1 叶字 run 的"一步到位"落账：
    // 叶字 w 就是 order-6 块 offset w；连续 cnt 个全 1 叶字可以按
    // 对齐的 2^k 叶字块直接落成 order (6+k) 节点，跳过中间层的逐级写读。
    // run 被非全 1 字打断时，已经落下的块全部保留（继承部分遗产）。
    auto emit_full_word_run = [this](uint64_t start, uint64_t cnt) {
        if (cnt == 1) {   // 最常见的孤立满字：不必走对齐分解
            bit_set(idx_of(6, start), true);
            free_count[6] += 1;
            return;
        }
        uint64_t w = start, rem = cnt;
        while (rem) {
            const uint64_t hp = 1ull << (63 - __builtin_clzll(rem));
            const uint64_t align = (w == 0) ? hp : (w & (~w + 1ull));
            const uint64_t sz = (align < hp) ? align : hp;   // 2^k
            const uint8_t  k  = (uint8_t)(63 - __builtin_clzll(sz));
            bit_set(idx_of((uint8_t)(6 + k), w >> k), true);
            free_count[6 + k] += 1;
            w   += sz;
            rem -= sz;
        }
    };

    const uint64_t leaf_base_bit = 1ull << max_order;
    const uint64_t leaf_cnt      = 1ull << max_order;

    if (max_order >= 6) {
        // ── 叶区：每 64 页一个 u64 字 ──
        // 全 1 字不立刻写成 order-6，而是先攒成 run；run 结束时按对齐大块
        // 一次性落到尽量高的 order。全 1 字自身仍然清 0（规范态父 1 子 0）。
        const uint64_t leaf_word_base = leaf_base_bit >> 6;
        const uint64_t leaf_word_cnt  = leaf_cnt >> 6;

        // 主扫描：全 0 / 混合字走老路；遇到全 1 字时把它后面连续的满字
        // 一起吃掉，flushing 成对齐大块。run 中断时已 emit 的块保留。
        uint64_t w = 0;
        while (w < leaf_word_cnt) {
            const uint64_t word = bitmap[leaf_word_base + w];
            if (word == 0) {
                ++w;
                continue;
            }
            if (word != ~0ull) {
                // 混合字：先记 order-0 的落单叶子，再做 6 轮单级合并。
                // 混合字不可能产生 order-6（那要求 64 叶全 1），所以它产生的
                // 1..5 阶节点天然不会跨 64 页叶字边界（边界与 order-6 对齐），
                // 不需要再走内部层合并。
                free_count[0] += (uint64_t)__builtin_popcountll(word);
                fold_six_rounds(0, w);
                ++w;
                continue;
            }
            const uint64_t run_start = w;
            do {
                bitmap[leaf_word_base + w] = 0;   // 折到父块后叶子清 0
                ++w;
            } while (w < leaf_word_cnt &&
                     bitmap[leaf_word_base + w] == ~0ull);
            emit_full_word_run(run_start, w - run_start);
        }
    } else {
        // max_order < 6：叶区不足一个 u64 字，全部单级折叠。
        free_count[0] = count_set_bits_range(bitmap, leaf_base_bit, leaf_cnt);
        for (uint8_t o = 1; o <= max_order; ++o) {
            fold_one_level((uint8_t)(o - 1), 1ull << (max_order - o));
        }
    }

    state = STATE_ADULT;
    return 0;
}

// ================================================================
// 查询
// ================================================================

bool BCB_fnd_V5::is_free(uint8_t order, uint64_t offset) const
{
    if (order > max_order) return false;
    const uint64_t cnt = 1ull << (max_order - order);
    if (offset >= cnt) return false;
    return bit_get(idx_of(order, offset));
}

bool BCB_fnd_V5::can_return_block(uint8_t order, uint64_t offset) const
{
    if (order > max_order) return false;
    const uint64_t cnt = 1ull << (max_order - order);
    if (offset >= cnt) return false;
    if (bitmap == nullptr) return false;

    // 1) 目标与所有祖先都不得已是 FREE（否则重复释放/落入更大空闲块）。
    uint64_t off = offset;
    for (uint8_t a = order; a <= max_order; ++a) {
        if (is_free(a, off)) return false;
        if (a < max_order) off >>= 1;
    }

    // 2) 目标子树内不得有任何 FREE 节点（含内部节点与叶子）。堆编码下
    //    (order, offset) 节点的全部后裔落在位图下标
    //    [idx<<order, (idx+1)<<order)。order==0 时无后裔（目标已由上一步检查）。
    if (order > 0) {
        const uint64_t node = idx_of(order, offset);
        const uint64_t lo = node << order;
        const uint64_t hi = (node + 1) << order;
        const uint64_t w0 = lo >> 6;
        const uint64_t w1 = (hi - 1) >> 6;
        for (uint64_t w = w0; w <= w1; ++w) {
            uint64_t word = bitmap[w];
            if (w == w0 && (lo & 63)) word &= ~0ull << (lo & 63);
            if (w == w1 && (hi & 63)) word &= (1ull << (hi & 63)) - 1;
            if (word) return false;
        }
    }
    return true;
}

// ================================================================
// 分配：选阶 + 目标层扫描（word 并行 + next-fit 游标）
// ================================================================

uint64_t BCB_fnd_V5::find_candidate(uint8_t& base_order, KURD_t& kurd)
{
    uint8_t start_order = base_order;
    while (start_order <= max_order && free_count[start_order] == 0)
        start_order++;

    if (start_order > max_order) {
        base_order = ERROR_MARK;
        kurd       = k_fail(EV_FIND, R_NO_CAND);
        return INVALID_OFFSET;
    }

    const uint64_t level_cnt = 1ull << (max_order - start_order);
    const uint64_t basebit   = 1ull << (max_order - start_order);
    uint64_t hint = scan_hint[start_order];
    if (hint >= level_cnt) hint = 0;

    uint64_t found = INVALID_OFFSET;

    if (level_cnt >= 64) {
        // basebit 是 64 的倍数（N-start>=6），可字对齐扫描
        auto scan = [&](uint64_t b, uint64_t e) -> uint64_t {
            if (b >= e) return INVALID_OFFSET;
            const uint64_t w0 = (basebit + b) >> 6;
            const uint64_t w1 = (basebit + e - 1) >> 6;
            for (uint64_t wi = w0; wi <= w1; ++wi) {
                uint64_t word = bitmap[wi];
                if (wi == w0) word &= ~0ull << ((basebit + b) & 63);
                if (wi == w1) {
                    const uint64_t sh = (basebit + e) & 63;
                    if (sh) word &= (1ull << sh) - 1;
                }
                if (word) {
                    const uint64_t bit = (wi << 6) +
                                         (uint64_t)__builtin_ctzll(word) -
                                         basebit;
                    if (bit >= b && bit < e) return bit;
                }
            }
            return INVALID_OFFSET;
        };
        found = scan(hint, level_cnt);
        if (found == INVALID_OFFSET && hint != 0)
            found = scan(0, hint);
    } else {
        auto scan = [&](uint64_t b, uint64_t e) -> uint64_t {
            for (uint64_t x = b; x < e; ++x)
                if (bit_get(basebit + x)) return x;
            return INVALID_OFFSET;
        };
        found = scan(hint, level_cnt);
        if (found == INVALID_OFFSET && hint != 0)
            found = scan(0, hint);
    }

    if (found == INVALID_OFFSET) {
        // free_count 说有空闲块却扫不到 → 位图/计数不一致
        base_order = ERROR_MARK + 1;
        kurd       = k_fatal(EV_FIND, R_NOT_FREE);
        return INVALID_OFFSET;
    }

    scan_hint[start_order] = found + 1;
    base_order = start_order;
    kurd       = k_ok(EV_FIND);
    return found;
}

// ================================================================
// split：把 order 的 FREE 块沿左孩子分裂到 target_order；
// 左端 target 块保持 FREE（由调用方 occupy），每级右兄弟 FREE。
// ================================================================

KURD_t BCB_fnd_V5::split(uint8_t order, uint64_t offset,
                         uint8_t target_order)
{
    if (order > max_order || target_order > order)
        return k_fail(EV_SPLIT, R_BAD_ORDER);
    if (offset >= (1ull << (max_order - order)))
        return k_fail(EV_SPLIT, R_BAD_INDEX);
    if (!is_free(order, offset))
        return k_fail(EV_SPLIT, R_NOT_FREE);
    if (order == target_order)
        return k_ok(EV_SPLIT);

    uint64_t off = offset;
    for (uint8_t L = order; L > target_order; --L) {
        bit_set(idx_of(L, off), false);
        --free_count[L];

        const uint64_t loff = off << 1;
        bit_set(idx_of(L - 1, loff),     true);
        bit_set(idx_of(L - 1, loff + 1), true);
        free_count[L - 1] += 2;

        hint_lower(L - 1, loff + 1);   // 右兄弟成为新的空闲块
        off = loff;
    }
    return k_ok(EV_SPLIT);
}

// ================================================================
// occupy：只接受最大空闲块（bit=1）
// ================================================================

KURD_t BCB_fnd_V5::order_occupy_try(uint8_t order, uint64_t offset)
{
    if (order > max_order)
        return k_fail(EV_OCCUPY, R_BAD_ORDER);
    if (offset >= (1ull << (max_order - order)))
        return k_fail(EV_OCCUPY, R_BAD_INDEX);
    if (!is_free(order, offset))
        return k_fail(EV_OCCUPY, R_NOT_FREE);

    bit_set(idx_of(order, offset), false);
    --free_count[order];
    return k_ok(EV_OCCUPY);
}

// ================================================================
// return：置 FREE + 向上合并；返回最终合并到的 order
// ================================================================

uint8_t BCB_fnd_V5::order_return(uint8_t order, uint64_t offset,
                                 KURD_t& kurd)
{
    if (order > max_order) {
        kurd = k_fail(EV_RETURN, R_BAD_ORDER);
        return ERROR_MARK;
    }
    if (offset >= (1ull << (max_order - order))) {
        kurd = k_fail(EV_RETURN, R_BAD_INDEX);
        return ERROR_MARK;
    }
    if (is_free(order, offset)) {
        kurd = k_fail(EV_RETURN, R_DOUBLE_FREE);
        return ERROR_MARK;
    }
    // 释放到更大的空闲块里
    for (uint8_t a = order + 1; a <= max_order; ++a) {
        if (is_free(a, offset >> (a - order))) {
            kurd = k_fail(EV_RETURN, R_DOUBLE_FREE);
            return ERROR_MARK;
        }
    }
    // 释放一个已分裂节点（子位有 FREE）
    if (order > 0) {
        const uint64_t c = idx_of(order - 1, offset << 1);
        if (bit_get(c) || bit_get(c + 1)) {
            kurd = k_fail(EV_RETURN, R_DOUBLE_FREE);
            return ERROR_MARK;
        }
    }

    bit_set(idx_of(order, offset), true);
    ++free_count[order];

    uint8_t  co = order;
    uint64_t cf = offset;
    while (co < max_order) {
        const uint64_t buddy = cf ^ 1;
        if (!bit_get(idx_of(co, buddy)))
            break;
        bit_set(idx_of(co, cf),    false);
        bit_set(idx_of(co, buddy), false);
        free_count[co] -= 2;

        cf >>= 1;
        ++co;
        bit_set(idx_of(co, cf), true);
        ++free_count[co];
    }

    hint_lower(co, cf);
    kurd = k_ok(EV_RETURN);
    return co;
}

// ================================================================
// 校验：各阶计数 + 规范合并态
//   · 父 FREE ⇒ 子必须 0
//   · 兄弟不能同时 FREE
// ================================================================

KURD_t BCB_fnd_V5::btree_validation()
{
    uint64_t cnt[ORDER_COUNT] = {};
    const uint64_t total_bits = 2ull << max_order;
    const uint64_t word_cnt   = (total_bits + 63) >> 6;

    for (uint64_t wi = 0; wi < word_cnt; ++wi) {
        uint64_t word = bitmap[wi];
        if (wi == 0) word &= ~1ull;     // bit 0 保留
        while (word) {
            const uint64_t b   = (uint64_t)__builtin_ctzll(word);
            const uint64_t idx = (wi << 6) + b;
            word &= word - 1;

            const uint8_t lvl = (uint8_t)(63 - __builtin_clzll(idx));
            if (lvl > max_order)
                return k_fatal(EV_VALIDATE, R_CONSISTENCY);
            const uint8_t o = (uint8_t)(max_order - lvl);
            ++cnt[o];

            if (idx > 1) {
                if (bit_get(idx >> 1))          // 父也 FREE
                    return k_fatal(EV_VALIDATE, R_CONSISTENCY);
                if ((idx & 1) == 0 && bit_get(idx + 1))  // 兄弟也 FREE
                    return k_fatal(EV_VALIDATE, R_CONSISTENCY);
            }
        }
    }

    for (uint8_t o = 0; o <= max_order; ++o)
        if (cnt[o] != free_count[o])
            return k_fatal(EV_VALIDATE, R_CONSISTENCY);

    return k_ok(EV_VALIDATE);
}

// ================================================================
// 幼年态 order-0 连续页
// ================================================================

uint64_t BCB_fnd_V5::juvenile_alloc_order0(tmp_error_locator& kurd,
                                           uint64_t acquire_count)
{
    kurd = 0;
    if (state != STATE_JUVENILE) { kurd = SRC_LOC(); return INVALID_OFFSET; }
    if (acquire_count == 0 || acquire_count > (1ull << max_order)) {
        kurd = SRC_LOC();
        return INVALID_OFFSET;
    }
    if (free_count[0] < acquire_count) {
        kurd = SRC_LOC();
        return INVALID_OFFSET;
    }

    const uint64_t leaf_base = 1ull << max_order;
    const uint64_t leaf_cnt  = 1ull << max_order;
    uint64_t run = 0, start = 0;
    for (uint64_t o = 0; o < leaf_cnt; ++o) {
        if (bit_get(leaf_base + o)) {
            if (run == 0) start = o;
            if (++run >= acquire_count) break;
        } else {
            run = 0;
        }
    }
    if (run < acquire_count) {
        kurd = SRC_LOC();
        return INVALID_OFFSET;
    }

    for (uint64_t o = start; o < start + acquire_count; ++o)
        bit_set(leaf_base + o, false);
    free_count[0] -= acquire_count;
    return start;
}

tmp_error_locator BCB_fnd_V5::juvenile_free_order0(uint64_t offset,
                                                   uint64_t return_count)
{
    if (state != STATE_JUVENILE) return SRC_LOC();
    if (return_count == 0) return SRC_LOC();
    if (offset + return_count > (1ull << max_order)) return SRC_LOC();

    const uint64_t leaf_base = 1ull << max_order;
    for (uint64_t o = offset; o < offset + return_count; ++o)
        if (bit_get(leaf_base + o)) return SRC_LOC();   // 已空闲 → 重复释放
    for (uint64_t o = offset; o < offset + return_count; ++o)
        bit_set(leaf_base + o, true);
    free_count[0] += return_count;
    return 0;
}
