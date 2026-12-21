#pragma once
// content_tree —— 页元数据容器（H1-a：先从 proxy 抽出 pages；host/class 为后续占位）
//
// 所有权（2026-12-13 设计方拍板）：content_tree 由具体宿主**内联**（v0:
// pure_mem_t::tree），base content_host_t 不再存 tree 指针。它随宿主的构造/
// 析构存在；挂入全局分桶存活链的时序由宿主创建路径显式决定（host_publish），
// 不在分配瞬间就对外可见。
#include <stdint.h>
#include "ummu/page_index.h"
#include <Scheduler/wait_queue.h>   // task_wait_queue（per-tree page_wait/lock）

struct content_host_t;   // 前向声明，H1-b 才定义

/* 每棵 content_tree 的回收策略（2026-12-21 设计方拍板；content_tree_draft §3/§8）：
 * publish 前由具体后端写定一次，publish 之后只读。
 * 与 class 正交：class 说明宿主种类，本枚举决定 mem_wiring 按换出还是写回丢弃回收。 */
enum content_reclaim_policy_t : uint8_t {
    CONTENT_RECLAIM_WRITEBACK_DROP = 0, // 文件背衬：clean 丢弃；dirty sync 成功后丢弃
    CONTENT_RECLAIM_SWAPOUT        = 1, // RAM 背衬：RESIDENT 换出，保留 SWAPPED 记录
};

static_assert(sizeof(content_reclaim_policy_t) == 1,
              "content_reclaim_policy_t must stay 1 byte (content_tree ABI)");
static_assert(CONTENT_RECLAIM_WRITEBACK_DROP == 0 &&
              CONTENT_RECLAIM_SWAPOUT == 1,
              "reclaim policy numeric values are part of the tree metadata contract");

struct content_tree {
    uint64_t nr_chunks = 0;          // H1-a 暂不维护（保留字段；新代码用 pages.nr_entries()）
    uint8_t  klass     = 0;          // 宿主种类（CONTENT_*；H1-b 起用）
    uint8_t  reclaim_policy = CONTENT_RECLAIM_SWAPOUT; // publish 前定值，之后只读
    uint8_t  _pad[6]   = {};
    content_host_t* host = nullptr;  // 非拥有反指；H1-b 起用
    content_tree* reg_next = nullptr;  // 存活链分桶注册表侵入指针（H1-b / 分桶 2026-12-13）
    uint32_t reg_bucket = 0;           // 所属分桶下标（删除时定位；插入后不可变）
    uint32_t _reg_pad   = 0;
    page_index_t pages;   // H1.5-d：接口固定，后端 XArray 存 chunk*（entry 独立分配）

    /* ── 0.2.3 阶段 2（R2/R3 接口骨架；不改 0.2.2.5 行为）──
     * page_seq       等待谓词代次；由 page_wait.lock 保护（不用 host.lock）。
     * page_wait      per-tree 粗粒度等待队列；锁实体 = page_wait.lock
     *                （task_wait_queue::lock，沿用 task_wait_queue::lock > task_lock >
     *                sched_lock；与 host.lock/vm.lock/i_lock 均不嵌套）。
     * clock_cursor_off  per-tree CLOCK 游标：4K 对齐 host 字节偏移（0=从头）；
     *                由公共 CLOCK helper 在 host.lock 内读写。 */
    uint64_t     page_seq        = 0;
    uint64_t     clock_cursor_off = 0;
    task_wait_queue page_wait;

    content_tree() = default;
    content_tree(const content_tree&) = delete;
    content_tree& operator=(const content_tree&) = delete;
};

/* 完成侧：状态变更后 bump page_seq 一次并清空等待队列（R2.2 序数法）。
 * 调用方必须线程态（IF=1）、不持 host.lock / 任何 IF=0 自旋锁；实现见 ummu.cpp：
 * 锁内 bump + bq_pop_all，出锁后 bq_flush_pending（多批仅用于 >64 等待者）。 */
void content_page_wake_all(content_tree* tree) noexcept;
