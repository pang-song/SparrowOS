#pragma once
#include "memory/BCB_fnd_DeepFirst.h"

// ════════════════════════════════════════════════════════════════
// BCB_fnd_ScanFirst
//
// 与 BCB_fnd_DeepFirst 的唯一区别在 find_candidate：
//   · DeepFirst：从 root 做最左优先 DFS，找目标 order 的第一个 FREE 节点；
//   · ScanFirst：直接平铺扫描目标 order 所在的层数组（层内按 offset 连续、
//     2 bit/节点），一个 64-bit 字一次判 32 个节点；order-0 直接扫叶子位图，
//     一个字判 64 个叶子；每阶维护 next-fit 游标，避免每次从头扫。
//
// split / order_occupy_try / order_return 完全复用 DeepFirst 的实现。
//
// 语义差异（有意为之）：
//   候选选择从「first-fit（目标 order 最小地址的 FREE 块）」变成
//   「next-fit（游标之后的下一个 FREE 块，到尾部回绕）」。两者都只返回
//   FREE 节点，不改任何树不变量；差别是分配落点与碎片形态。
//
// 游标只是启发式：即使对象被 pure_init / inherit_init 复用导致游标过期，
// 扫描也一定会覆盖整层（[hint,end) → [0,hint) 两段），只影响先看哪一段。
// ════════════════════════════════════════════════════════════════

class BCB_fnd_ScanFirst : public BCB_fnd_DeepFirst {
private:
    // 每阶 next-fit 游标（相对该 order 的 offset）。
    uint64_t scan_hint[ORDER_COUNT] = {};

public:
    BCB_fnd_ScanFirst() = default;

    uint64_t find_candidate(uint8_t& base_order,
                            KURD_t& kurd) override;
};
