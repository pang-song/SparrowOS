#pragma once
#include <stdint.h>
#include "lib/Ktemplats.h"
#include "memory/memory_base.h"   // page_state_t / phyaddr_t

/**
 * ────────────────────────────────────────────────────────────────────────────
 * occupied_property_table — phase 2 的「占用声明单」（局部件，随作用域销毁）
 *
 * 为什么存在：同一批区间曾被声明 2~3 次，还分属两套词汇——
 *   init_init.cpp 的 basic_allocator::pages_set(_, OS_KERNEL_DATA)
 *   page_allocator_v2 的 pages_set(_, init_tmp_use_mem)
 *   4.5 的 pages_set(_, free)
 * 本表把"声明"收成唯一一份，两个消费者自己读：
 *   · basic_allocator（不转生）只读"占位"事实 → pages_set(_, OS_KERNEL_DATA)
 *   · page_allocator_v2 读语义态 → 物化 mem_map
 *
 * 语义（刻意窄）：
 *   · 树里只放【已声明占用】的区间。没进树的区间 = 没被占用；free 基线不进表，
 *     两个模块拿到树以后自己按冻结的 pure view 补齐（它们各自本来就知道）。
 *   · **append-only**：只有 regist，没有 unregist，也没有原地改写。
 *     一次声明就是一次事实陈述；要改口说明当初就错了，应该 fail 而不是悄悄翻页。
 *     状态演化不在这里发生——2.5 的 initramfs 升格、4.5 的归还都晚于表的析构，
 *     直接作用于 mem_map。
 *   · 重复声明不是幂等：与已有节点重叠的 regist 一律返回 -1（且不部分写入）。
 *     重声明正是本表要消灭的那类 bug，必须响亮。
 *   · init 的临时财产统一用 page_state_t::init_tmp_use_mem；kernel 侧
 *     page_frame_state_mgr::adopt 会统一扫描并翻回 free。需要穿越世界的资产
 *     （initramfs / transfer_package / panic 资产等）由后续阶段升格/登记为
 *     对应的持久状态，不能停留在 init_tmp_use_mem。
 *   · 单语言：节点只存 page_state_t（"OS 拿它干什么"）。
 *     PHY_MEM_TYPE（"固件为什么说不能碰"）是冻结事实，由 pure view 承载，表里不复制。
 *     OS_KERNEL_DATA 只在回灌 basic_allocator 时充当占位符，不表达语义——
 *     因为 basic_allocator 不转生，它的类型细节无人消费。
 *
 * 写入者：两个模块都可以登记（init_memory_base 登记已知的占用；
 * page_allocator_v2 挖到 mem_map 缓冲后补登自己那份），但入口只有 regist 一个。
 *
 * m_tree 公开（设计方拍板）：两个模块自己设迭代器读。
 *   · 读：随便读。写：只能走 regist —— 直接 insert 会破坏"不重叠 + base 唯一"。
 *   · 迭代器/节点指针不得带出作用域：节点在 init heap，表析构即回收。
 *   · 表不穿越、不进 handoff、不进资产表。它死了以后，占用信息只允许存在于
 *     mem_map，EFI 类型只允许存在于 pure view —— 不得出现第三处。
 * ────────────────────────────────────────────────────────────────────────────
 */

/**
 * @brief 表节点：一段物理连续、语义态一致的页框区间。
 *
 * 不变量：同表内任意两节点 a.end() <= b.base（不重叠）；base 即树键，故唯一。
 * 不存 pure view 下标：分裂/合并会迫使它跟着维护，那正是漂移的来源。
 */
struct occupied_interval_t {
    phyaddr_t    ppn;     // 起始页框号（物理地址 >> 12）
    uint64_t     pg_cnt;  // 页框数（不是字节数）
    page_state_t state;   // OS 语义态（page_state_t::free 不应出现在表里）

    phyaddr_t base() const { return ppn << 12; }
    uint64_t  size() const { return pg_cnt << 12; }
    phyaddr_t end()  const { return base() + size(); }
};

class occupied_property_table {
public:
    occupied_property_table();
    ~occupied_property_table();   // 析构 = m_tree.clear()（RBTree 自身无析构）

    // 节点用 init heap（phase 1 的 V3 伴侣堆），与物理页账本无关，无自举循环。
    occupied_property_table(const occupied_property_table&)            = delete;
    occupied_property_table& operator=(const occupied_property_table&) = delete;

    // ── 序关系（inline 提供：Ktemplats::RBTree 的非类型模板实参）────────────
    // 只按 base 比较；不重叠 → base 相等即节点相等。不做间接序，
    // 树里不允许"同 base 不同 pg_cnt"的歧义。
    static int interval_compare(const occupied_interval_t& a, const occupied_interval_t& b) {
        if (a.base() > b.base()) return 1;
        if (a.base() < b.base()) return -1;
        return 0;
    }

    /**
     * @brief 声明一条占用：[base_addr, base_addr + size) 以 state 入表。
     *
     * 入参形状刻意与 occupied_interval_t 的 accessor 对齐（base()/size()/state）：
     * 调用方不需要在 mem_interval / phymem_segment / 节点之间来回换算，
     * 想把某个节点原样搬进来也是同一套词。
     *
     * 契约：
     *   · base_addr 与 size 都必须 4KB 对齐；size 是字节数，不是页数。
     *   · state 必须 != free。free 不是一种声明，是"没进树"的默认事实。
     *   · 本表不查 pure view、不做类型判断：这条区间是否真的落在可分配内存里，
     *     由调用方负责。声明到设备区/空洞里不会在 regist 处失败，但会在回灌
     *     basic_allocator 和物化 mem_map 时被跳过——那是调用方口径可疑，
     *     不是树的职责（树不认识 PHY_MEM_TYPE）。
     *   · 与已有节点重叠 → -1；单次调用原子（不进树就一个字节也不改）。
     *   · 多次调用之间的一致性由调用方负责：本接口是单区间原子写入，
     *     不提供"这批要么全进要么全不进"的事务语义——要那样的语义就一次算清
     *     再逐条 regist，别指望中间态。
     *
     * @return int 0 成功；负值 = 未对齐 / size==0 / state==free / 与已有节点重叠
     */
    int regist(uint64_t base_addr, uint64_t size, page_state_t state);

    // ── 消费者入口：两个模块自己设迭代器读 ────────────────────────────────
    //   for (auto it = t.m_tree.begin(); it != t.m_tree.end(); ++it) { ... }
    // 迭代顺序 = base 升序。取 const 迭代器请用 cbegin()/cend()。
    using tree_t = Ktemplats::RBTree<occupied_interval_t,
                                    &occupied_property_table::interval_compare>;

    static_assert(sizeof(page_state_t) == 1, "page_state_t 必须 1B：与 mem_map 的 1B/页口径对齐");

    tree_t m_tree;   // 自己设置迭代器
};

static_assert(sizeof(occupied_interval_t) % 8 == 0,
              "节点按 8B 对齐，避免树内填充不一致");
