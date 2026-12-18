#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * Scheduler/process_registry.h — 全局用户进程登记树（D5，2026-12-18）
 *
 * 需求来源：Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md
 *           §4 / §4.1（draft，非契约）；本文件只落「跳 1」底座：插入 / 摘除。
 *
 * 定位：
 *   · 所有用户进程登记在一棵全局侵入式红黑树里，键 = process::pid
 *     （= leader / 主线程 tid；tid 单调分配不复用）；
 *   · 节点内嵌在 process::reg_node（零分配），本模块不做任何堆分配；
 *   · 保护树本身的短临界区锁是全局 process_registry_lock（spinlock +
 *     irq-save guard），叶锁：锁内只做树 insert/erase，不分配、不嵌套其它锁。
 *
 * 使用纪律（draft §4）：
 *   · 查找（后续跳）只在该锁内完成或把所需字段快照拷出；
 *     禁止锁外长期持有 process* 当稳定引用（PCB 归 reaper 所有）；
 *   · 创建：进程对象构造完成、pid 已分配后插入，先于 launch_process；
 *   · 收尸：process_release_resources 在释放 PCB 之前摘除（erase 幂等）。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>
#include <stddef.h>

#include "lib/Ktemplats.h"
#include "Scheduler/process.h"
#include "util/lock.h"

/* 全局登记树锁（定义在 src/scheduler/process_registry.cpp，spinlock_cpp_t
 * 的 constexpr 默认构造保证常量初始化，不依赖全局 C++ 构造函数）。 */
extern spinlock_cpp_t process_registry_lock;

/* 节点 ↔ PCB 双向映射（标准布局基类 offsetof 回投，照 task.h 先例）。 */
struct proc_reg_hooks {
    static Ktemplats::RBIntrusiveNode& node(process& p) { return p.reg_node; }
    static process& owner(Ktemplats::RBIntrusiveNode& n)
    {
        process_reg_links* b = reinterpret_cast<process_reg_links*>(
            reinterpret_cast<char*>(&n) - offsetof(process_reg_links, reg_node));
        return static_cast<process&>(*b);
    }
};

/* 比较器只读 pid（键唯一；pid 单调不复用）。外部链接：模板非类型参数要求。 */
int proc_reg_cmp(const process& a, const process& b);

/* 插入登记树。成功 true；false = 等键已存在 / 节点已在树中（树不动）。
 * 调用方已把 pid / proc_flags / path / launch_us 设好（插入后只读）。 */
bool process_registry_insert(process* p);

/* 从登记树摘除。幂等：节点本来就不在树里返回 false，不 panic。
 * reaper / 创建失败回滚都经这里；调用后该 tid 不再可查。 */
bool process_registry_erase(process* p);
