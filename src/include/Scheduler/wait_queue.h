#pragma once
#include "Scheduler/task.h"     // task / task_wait_list_t（侵入式等待链）
#include "util/lock.h"          // spinlock_cpp_t

/*
 * task_wait_queue —— 等待队列（侵入式双向链 + 自旋锁）
 * ═══════════════════════════════════════════════════════════════════════
 * 取代旧的 `Ktemplats::locked_list<task*>`（容器拥有节点、每次入队/出队
 * new/delete）。现在节点内嵌在 task（task_sched_links::wait_node），
 * 入队/出队只做链接/摘链，零分配、零释放。
 *
 * 为什么锁和链同属一个结构、且不提供「加锁版 push/pop」方法：
 *   判谓词与入队必须发生在**同一个**临界区内。若拆成
 *   「check() 拿锁→放锁 → push() 再拿锁」，唤醒者就可能恰好在两步之间
 *   pop_all 把队列弹空，等待者随后入队却再没人来弹 → 丢唤醒。
 *   而 block_if_equal 现在**没有超时兜底**（2026-11-06 决策），丢了唤醒 =
 *   该任务永久挂起，没有第二道防线。所以锁由调用方显式持有，并且必须跨
 *   「读谓词 + 入队」整段持有：
 *
 *     spinlock_interrupt_about_guard g(q->lock);
 *     if (*checker == token) { ...状态切换...; q->inner.push_back(*t); }
 *
 * 锁纪律：task_wait_queue::lock > task_lock > sched_lock
 * 登记表见 Docs/LockDiscipline.md（锁改动必须同 commit 同步该档案）。
 *
 * 生产/唤醒侧（中断、发布者）只做「锁内 pop_all → 出锁 bq_flush_pending」
 * 两段式，pop 实现见 Scheduler/bq_system.h::bq_pop_all。
 *
 * 成员约束：一个 task 同一时刻至多挂在一条等待队列上（task::on_blockers_queue_bit
 * 的隐含契约）。wait_node 与 ready_node 是两个独立节点，互斥不复用。
 */
struct task_wait_queue {
    task_wait_list_t inner;
    spinlock_cpp_t   lock;
};
