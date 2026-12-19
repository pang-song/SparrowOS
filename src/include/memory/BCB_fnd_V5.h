#pragma once
#include <stdint.h>
#include <stddef.h>
#include <cerrno>
#include "abi/src_loc.h"

typedef uint64_t vaddr_t;

// ════════════════════════════════════════════════════════════════
// BCB_fnd_V5 — 1-bit 堆编码伙伴底座 + 单层扫描搜索
//
// 设计取舍（2026-12-06，基于 BCB_16g_stress 实测）：
//   · v3（mixed_bitmap_v2）用 1 bit/节点，位图 2·2^N bits；v4 为了
//     "4-state 剪枝 + DFS" 改成 2 bit/内部节点，位图 3·2^N bits（+50%）。
//     实测 v4 的 DFS 在 78% 占用下每次 find_candidate 访问 ~6.9 万节点，
//     单次 miss ~512 µs；v4 文档宣称的 "O(N)、与碎片化无关" 不成立。
//   · v5 回到 1 bit/节点（FREE=1, 非 FREE=0），保留 v3 的空间优势；
//     搜索改成"free_count 选阶 + 目标层 word 扫描 + next-fit 游标"，
//     不再从 root 做树遍历。
//   · 账本纪律沿用 v4：free_count 自动维护、cache 用 is_free 验证、
//     btree_validation 校验各阶计数与规范合并态。
//
// 位图布局（每 BCB 2·2^N bits，N=max_order）：
//   bit 0            保留（恒 0）
//   bit [1, 2^N)     非 order0 节点（1 bit/node，heap 编码）
//   bit [2^N, 2^(N+1)) order-0 叶子（1 bit/page）
//   节点 idx = 2^(N-order) + offset；bit=1 表示该块整块空闲。
//
// 规范态约束（fold/return 必须维持，validator 检查）：
//   1) 父节点 bit=1 ⇒ 两个子节点 bit 必须为 0；
//   2) 同一父下的两个兄弟不能同时为 1（必须已合并到父）。
//
// 已知能力边界（相对 v4）：
//   · 无法区分 OCCUPIED 与 NONLEAF：对"已分裂节点的子块"做释放时，若其
//     子位全 0，无法像 v4 那样可靠拒绝；健全性依赖调用方配对释放。
//   · 仍保留三道可查防线：目标 bit 已为 1（重复释放）、祖先 bit=1（释放
//     到更大的空闲块里）、子位有 1（释放一个已分裂节点）。
// ════════════════════════════════════════════════════════════════

class BCB_fnd_V5 {
public:
    static constexpr uint8_t  ORDER_COUNT   = 65;
    static constexpr uint64_t INVALID_OFFSET = ~0ull;
    static constexpr uint8_t  ERROR_MARK    = 0x40;

    BCB_fnd_V5() = default;

    // ── 初始化 / 状态 ──
    void pure_init(vaddr_t bitmap_va, uint8_t max_order_val);
    void inherit_init(vaddr_t bitmap_va, uint8_t max_order_val);
    void init_from_leaves(vaddr_t bitmap_va, uint8_t max_order_val);
    /* 幼年态折叠为规范成年态。开发期位置码：0 成功 / 非 0 SRC_LOC()。 */
    loc_code_t fold_up_from_leaves();

    bool is_juvenile() const { return state == STATE_JUVENILE; }
    bool is_adult()    const { return state == STATE_ADULT; }

    // ── 查询 ──
    bool is_free(uint8_t order, uint64_t offset) const;
    // 该 (order, offset) 节点是否可被归还：目标及所有祖先均不得为 FREE，
    // 且目标子树内不得残留任何 FREE 节点（= 整块当前确实处于被占用态，
    // 兼容"init 时代以全 0 叶子继承的线性占用区间"）。只读，不加锁。
    bool can_return_block(uint8_t order, uint64_t offset) const;
    bool order_exist_check(uint8_t order) const {
        return order < ORDER_COUNT && free_count[order] > 0;
    }
    uint64_t get_free_count(uint8_t order) const {
        return order < ORDER_COUNT ? free_count[order] : 0;
    }
    uint8_t get_max_order() const { return max_order; }

    // ── 分配 / 释放（成熟内部接口：0 成功 / 负 errno 失败）──
    /*
     * 从 >= base_order 的最小可用阶选候选块。
     * 返回：
     *   0        成功，*out_offset 为该阶内 offset，base_order 更新为实际阶
     *   -ENOMEM  所有 >= base_order 的阶均无空闲块
     *   -EIO     free_count 与位图不一致（内部错误，base_order 置 ERROR_MARK+1）
     */
    int find_candidate(uint8_t& base_order, uint64_t& out_offset);

    /*
     * 把 order 的 FREE 块沿左孩子分裂到 target_order。
     * 返回：0 成功；-EINVAL 阶非法或目标块非 FREE；-ERANGE offset 越界。
     */
    int split(uint8_t order, uint64_t offset, uint8_t target_order);

    /*
     * 占用一个最大空闲块（bit==1）。
     * 返回：0 成功；-EINVAL 阶非法或非 FREE；-ERANGE offset 越界。
     */
    int order_occupy_try(uint8_t order, uint64_t offset);

    /*
     * 置 FREE 并向上合并。
     * 返回：>=0 最终合并到的 order；<0 失败：
     *   -EINVAL 阶非法 / 重复释放（含祖先 FREE、子位仍 FREE）
     *   -ERANGE offset 越界
     * 失败副作用：无（位图不变）。
     */
    int order_return(uint8_t order, uint64_t offset);

    /*
     * 校验各阶计数与规范合并态。
     * 返回：0 一致；-EIO 发现计数或结构不一致（诊断用，不修树）。
     */
    int btree_validation();

    // ── 幼年态 order-0 连续页（init 交接期，开发期位置码）──
    uint64_t juvenile_alloc_order0(loc_code_t& err_loc,
                                   uint64_t acquire_count);
    loc_code_t juvenile_free_order0(uint64_t offset,
                                    uint64_t return_count);

private:
    enum state_t : uint8_t { STATE_JUVENILE = 0, STATE_ADULT = 1 };

    state_t   state   = STATE_ADULT;
    uint64_t* bitmap  = nullptr;
    uint8_t   max_order = 0;
    uint64_t  free_count[ORDER_COUNT] = {};
    // 每阶 next-fit 游标（offset 单位）。free / split 会把它向低处压，
    // 使其近似 first-fit；扫描始终两段覆盖整层，游标过期不影响正确性。
    uint64_t  scan_hint[ORDER_COUNT] = {};

    inline uint64_t idx_of(uint8_t order, uint64_t offset) const
    {
        return (1ull << (max_order - order)) + offset;
    }
    inline bool bit_get(uint64_t idx) const
    {
        return (bitmap[idx >> 6] >> (idx & 63)) & 1ull;
    }
    inline void bit_set(uint64_t idx, bool v)
    {
        uint64_t& w = bitmap[idx >> 6];
        const uint64_t m = 1ull << (idx & 63);
        if (v) w |= m; else w &= ~m;
    }
    inline void hint_lower(uint8_t order, uint64_t offset)
    {
        if (offset < scan_hint[order]) scan_hint[order] = offset;
    }
};
