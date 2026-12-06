// ════════════════════════════════════════════════════════════════
// BCB_fnd_ScanFirst — 平铺层扫描版候选搜索
//
// 背景（实测数据来自 BCB_16g_stress，order-22 / 16 GiB / 78% 占用）：
//   DeepFirst 的一次 find_candidate 平均访问 ~6.9 万节点（成功 miss 时
//   ~14.7 万），但其中 L1D load miss 率只有 0.044%、LLC miss 每节点
//   ~7e-8——瓶颈是 300 亿量级的「节点访问 + 分支」指令流，不是 CPU cache。
//   热点集中在 order 3..6 的层数组（合计约 240 KiB，L2 常驻）。
//
// 本派生类的做法：
//   1) 选好 start_order（第一个 free_count > 0 的阶）后，不再从 root DFS，
//      直接扫描该 order 的层数组：v4 位图里同一阶的节点是连续的；
//   2) 每个 64-bit 字判 32 个节点（FREE = 0b11，用 w & (w>>1) & 0x5555…）；
//      order-0 是 1 bit/叶，一个字判 64 叶，用 ctz 取第一个空闲；
//   3) 每阶一个 next-fit 游标，命中后从 found+1 继续；扫到尾部回绕。
//
// 与 DeepFirst 共用 split / order_occupy_try / order_return，本文件只实现
// find_candidate。
// ════════════════════════════════════════════════════════════════

#include "memory/BCB_fnd_ScanFirst.h"

uint64_t BCB_fnd_ScanFirst::find_candidate(uint8_t& base_order,
                                           KURD_t& kurd)
{
    // ── 1. 选阶：与 DeepFirst 相同的「最低可用阶」策略 ──
    uint8_t start_order = base_order;
    while (start_order <= max_order && free_count[start_order] == 0)
        start_order++;

    if (start_order > max_order) {
        base_order = ERROR_MARK;
        kurd       = find_cand_no_candidate();
        return INVALID_OFFSET;
    }

    const uint64_t level_count = 1ull << (max_order - start_order);
    uint64_t hint = scan_hint[start_order];
    if (hint >= level_count) hint = 0;

    uint64_t found = INVALID_OFFSET;

    if (start_order == 0) {
        // ── order-0：叶子位图，1 bit/叶，基址与字对齐 ──
        const uint64_t L = 2ull << max_order;
        auto scan_leaf = [&](uint64_t begin, uint64_t end) -> uint64_t {
            if (begin >= end) return INVALID_OFFSET;
            const uint64_t w0 = (L + begin) >> 6;
            const uint64_t w1 = (L + end - 1) >> 6;
            for (uint64_t wi = w0; wi <= w1; ++wi) {
                uint64_t w = bitmap[wi];
                if (wi == w0) w &= ~0ull << ((L + begin) & 63);
                if (wi == w1) {
                    const uint64_t sh = (L + end) & 63;
                    if (sh) w &= (1ull << sh) - 1;
                }
                if (w) {
                    const uint64_t bit =
                        (wi << 6) + (uint64_t)__builtin_ctzll(w) - L;
                    if (bit >= begin && bit < end) return bit;
                }
            }
            return INVALID_OFFSET;
        };
        found = scan_leaf(hint, level_count);
        if (found == INVALID_OFFSET && hint != 0)
            found = scan_leaf(0, hint);
    } else {
        // ── order≥1：层数组，2 bit/节点；一个字覆盖 32 个节点 ──
        const uint64_t heap_base = 1ull << (max_order - start_order);
        auto scan_nodes = [&](uint64_t begin, uint64_t end) -> uint64_t {
            for (uint64_t x = begin; x < end; x += 32) {
                const uint64_t bit0 = (heap_base + x) << 1;
                const uint64_t wi   = bit0 >> 6;
                const uint64_t sh   = bit0 & 63;
                uint64_t w = bitmap[wi] >> sh;
                if (sh) w |= bitmap[wi + 1] << (64 - sh);

                const uint64_t free_bits =
                    w & (w >> 1) & 0x5555555555555555ull;
                if (free_bits) {
                    const uint64_t k =
                        (uint64_t)__builtin_ctzll(free_bits) >> 1;
                    if (x + k < end) return x + k;
                }
            }
            return INVALID_OFFSET;
        };
        found = scan_nodes(hint, level_count);
        if (found == INVALID_OFFSET && hint != 0)
            found = scan_nodes(0, hint);
    }

    // free_count[start_order] > 0 ⇒ 该层必有 FREE 节点（btree_validation
    // 已强制的不变量）；扫不到只可能是位图/计数不一致。
    if (found == INVALID_OFFSET) {
        base_order = ERROR_MARK + 1;
        kurd       = find_cand_free_count_violation();
        return INVALID_OFFSET;
    }

    scan_hint[start_order] = found + 1;
    base_order = start_order;
    kurd       = find_cand_success();
    return found;
}
