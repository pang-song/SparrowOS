#pragma once
#include "Scheduler/task.h"
#include "lib/Ktemplats.h"
#include "util/lock.h"

static int task_tid_compare(const task& a, const task& b) {
    return a.get_tid() - b.get_tid();
}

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
    static task* get_by_tid(uint64_t tid, KURD_t& kurd);
    static task* spawn();
    static KURD_t release(uint64_t tid);
    static int Init();

    // 只读快照：在池读锁内把当前所有任务的 (tid/state/cpu/ctx/name) 拷到 out。
    // cap = out 可容纳条目数；返回值为任务总数（可能 > cap，调用方据此提示截断）。
    // 全树遍历期间持读锁，但只做字段拷贝，不做分配/打印；out 可为 nullptr + cap=0
    // 用于先取总数。
    static uint32_t snapshot(task_pool_snapshot_t* out, uint32_t cap);
};
