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
/* 中序快照行（procs / wait 诊断用）：锁内从 PCB 拷贝字段，出锁后不再触碰
 * process*。path 截断到 255 字节并保证 NUL 结尾。 */
inline constexpr uint32_t PROC_REG_PATH_MAX = 256;
struct proc_reg_snapshot_t {
    uint64_t pid = 0;
    uint64_t launch_us = 0;
    uint64_t exit_status = 0;
    uint32_t proc_flags = 0;
    uint8_t  zombie = 0;
    uint8_t  termination_kind = 0;
    char     path[PROC_REG_PATH_MAX] = {};
};

/* 登记树规模（锁内读 count）。 */
uint32_t process_registry_count();

/* 中序遍历快照：按 pid 升序拷贝最多 cap 条已登记进程字段。
 * 返回实际写入条数（<= cap）；整树在锁内遍历，不分配、不睡眠。 */
uint32_t process_registry_snapshot(proc_reg_snapshot_t* out, uint32_t cap);

/* 按主线程 tid 查 PCB。返回的指针仅在「调用方与 reaper 串行」时可直接
 * 引用（kshell 单线程收尸；kshell kill 也在该线程同步执行、只在本命令
 * 生命周期内使用，不与 wait/release 并发）；锁内只做查找，锁外不得长期持有。 */
process* process_registry_find(uint64_t pid);
