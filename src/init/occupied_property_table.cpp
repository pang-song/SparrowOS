#include "abi/base_types.h"
#include "init/occupied_property_table.h"

// ════════════════════════════════════════════════════════════════
// occupied_property_table 实现
//
// regist 是唯一写入口，三条不变量全由它守：
//   1. 节点不重叠；base 是树键，故唯一。
//   2. state != free —— free 不是声明，是"没进树"的默认事实。
//   3. base/size 4KB 对齐（节点以 ppn/pg_cnt 表达，天然页粒度）。
// ════════════════════════════════════════════════════════════════

namespace {
constexpr u64 PAGE_SIZE = 0x1000;
constexpr u64 PAGE_MASK = PAGE_SIZE - 1;
} // namespace

occupied_property_table::occupied_property_table() {}

occupied_property_table::~occupied_property_table() {
    // Ktemplats::RBTree 自身没有析构函数；节点是 init heap 上的 new Node，
    // 不在这里归还就是泄漏。clear() 递归深度 = 树高（O(log n)），不会爆栈。
    m_tree.clear();
}

int occupied_property_table::regist(u64 base_addr, u64 size, page_state_t state)
{
    // free 不是声明；要"归还"就说明这张表不该在处理这件事（append-only）。
    if (state == page_state_t::free) return -1;
    if (size == 0) return -1;
    if ((base_addr & PAGE_MASK) != 0 || (size & PAGE_MASK) != 0) return -1;

    const u64 end = base_addr + size;
    if (end < base_addr) return -1;   // 溢出：别让 wrap 后的 end 骗过重叠检测

    // 重叠检测。Ktemplats::RBTree 没有 lower_bound，这里用有序迭代 + 提前退出：
    // 节点数 = init 阶段的几十条声明，O(k) 足够。若将来长到几千条，再给 lib 补
    // lower_bound —— 那是 lib 层的设计变更，需审核，不在业务文件里擅自动手。
    for (auto it = m_tree.cbegin(); it != m_tree.cend(); ++it) {
        if (it->end() <= base_addr) continue;   // 完全在左侧
        if (it->base() >= end) break;           // 升序：再往后只会更远，不可能相交
        return -1;                              // 与 [base_addr, end) 相交
    }

    occupied_interval_t node{};
    node.ppn    = base_addr >> 12;
    node.pg_cnt = size >> 12;
    node.state  = state;

    // 单条原子：insert 只在分配节点成功后写树，失败不留半截状态。
    // 同 base 已存在（理论上上面已挡）也不覆盖 —— 静默覆写正是本表要消灭的行为。
    return m_tree.insert(node) ? 0 : -1;
}
