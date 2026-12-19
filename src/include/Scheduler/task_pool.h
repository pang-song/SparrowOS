#pragma once
#include "Scheduler/task.h"
#include "lib/Ktemplats.h"
#include "util/lock.h"

static int task_tid_compare(const task& a, const task& b) {
    return a.get_tid() - b.get_tid();
}

// 单个任务的时间桶只读快照（task_event_shift 的累计值）。
//   · time_us[e] / counters[e]：已经结算进第 e 个事件的累计时长/次数；
//   · current_event / current_elapsed_us：当前事件尚未结算的那一段（读的瞬间
//     到现在）。消费方需要「含当前段」的总量时自己把这段加到 current_event 桶上。
// 用途：收尸前打印运行凭证（run_uthread / sleep / offline 各占多少、切了几次）。
struct task_time_bank_t {
    uint64_t time_us[task::event_type_COUNT];
    uint64_t counters[task::event_type_COUNT];
    uint8_t  current_event;        // task::event_type_t
    uint64_t current_elapsed_us;
};

// task_pool 的只读快照条目：供 kshell / 事后分析工具在不持有池锁时消费。
// name 在快照内深拷贝（task 释放后仍有效），超长截断。
struct task_pool_snapshot_t {
    uint64_t tid;
    uint32_t cpu;            // belonged_processor_id
    uint8_t  state;          // task_state_t
    uint8_t  ctx;            // task::ctx_choose（priv / u_ctx / vCPU）
    char     name[32];       // NUL 结尾；"(unnamed)" 由消费方决定是否替换
};

class task_pool {
    static spinrwlock_cpp_t lock;
    static Ktemplats::RBTree<task, task_tid_compare> m_tree;
public:
    /* 按 tid 查任务。
     * 返回：找到返回 task*，并把 rc 置 0；找不到返回 nullptr，rc = -ESRCH。
     * 失败副作用：无。 */
    static task* get_by_tid(uint64_t tid, int& rc);
    static task* spawn();
    /* 两阶段提交（0.1 线程）：调用方先离线构造完整 task（不含 tid），本函数在
     * 池写锁内「取号 + 插入」同一临界区完成，返回池内节点指针。池节点拿到的是
     * src 的拷贝，commit 成功后调用方必须把 src.name 置 nullptr（名字所有权已
     * 转移）；失败返回 nullptr，src 仍归调用方。 */
    static task* commit(task& src);
    /* 从池里摘除 tid。
     * 返回：0 成功；-ESRCH 池中无此 tid。
     * 成功副作用：触发 ~task 释放 name，节点指针失效。 */
    static int release(uint64_t tid);
    static int Init();

    // 只读快照：在池读锁内把当前所有任务的 (tid/state/cpu/ctx/name) 拷到 out。
    // cap = out 可容纳条目数；返回值为任务总数（可能 > cap，调用方据此提示截断）。
    // 全树遍历期间持读锁，但只做字段拷贝，不做分配/打印；out 可为 nullptr + cap=0
    // 用于先取总数。
    static uint32_t snapshot(task_pool_snapshot_t* out, uint32_t cap);
    // 只读时间桶（task_lock 内拷贝，不分配、不打印）。
    // 返回：0 成功；-EINVAL out 为空；-ESRCH tid 不存在。
    // 失败副作用：无（out 内容未定义）。 */
    static int time_bank(uint64_t tid, task_time_bank_t* out);
};
