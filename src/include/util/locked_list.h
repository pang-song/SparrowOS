#pragma once
#include "lib/Ktemplats.h"      // Ktemplats::list_doubly
#include "util/lock.h"          // spinlock_cpp_t

/*
 * locked_list —— 双链表 + 自旋锁的组合体（block_if_equal 的 arg0 载体）
 * ═══════════════════════════════════════════════════════════════════════
 * 为什么单独成头，而不是塞进 Ktemplats.h：
 *   Ktemplats.h 是**纯容器库**（位图/双链表/红黑树/rb_map），保持原子性——
 *   一个只谈数据结构的头一旦掺进锁，所有包含者都被迫依赖 util/lock.h，
 *   纯容器与同步原语的边界就没了。锁相关的组合体放这里（util/ 与 lock.h
 *   同层），Ktemplats.h 本身不认识任何锁。
 *
 * 组合而不是继承：list_doubly 管链表，spinlock_cpp_t 管出入互斥。
 *
 * 为什么只并排放两个成员、不提供「加锁版 push/pop」方法：
 *   判谓词与入队必须发生在**同一个**临界区内。若拆成
 *   「check() 拿锁→放锁 → push() 再拿锁」，唤醒者就可能恰好在两步之间
 *   pop_all 把队列弹空，等待者随后入队却再没人来弹 → 丢唤醒。
 *   而 block_if_equal 现在**没有超时兜底**（2026-11-06 决策：5s 自扫超时
 *   是「中断 CI 自动化水平不够」时代的产物，随句柄系统一起退役），丢了
 *   唤醒 = 该任务永久挂起，没有第二道防线。
 *   所以锁由调用方显式持有，并且必须跨「读谓词 + 入队」整段持有：
 *
 *     spinlock_interrupt_about_guard g(q->lock);
 *     if (*checker == token) { ...状态切换...; q->inner.push_back(t); }
 *
 * 锁纪律：locked_list::lock > task_lock > sched_lock
 * 登记表见 Docs/LockDiscipline.md（锁改动必须同 commit 同步该档案）。
 *
 * 生产/唤醒侧（中断、发布者）只做「锁内 pop_all → 出锁 bq_flush_pending」
 * 两段式，pop 实现见 Scheduler/bq_system.h::bq_pop_all。
 */
namespace Ktemplats {

template<typename T>
struct locked_list {
    list_doubly<T> inner;
    spinlock_cpp_t lock;
};

} // namespace Ktemplats
