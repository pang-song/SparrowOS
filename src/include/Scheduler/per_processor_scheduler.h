#pragma once
#include "Scheduler/task.h"
#include "lib/Ktemplats.h"
#include "util/lock.h"

struct per_processor_hardware_stack_t;

class alignas(64) per_processor_scheduler {
private:
    task idle;
    void sched();
public:
    static constexpr uint32_t GANTT_CAPACITY = 4096;
    dts_gantt_entry* dts_gantt = nullptr;
    uint32_t dts_gantt_head = 0;
    task_ready_list_t ready_queue;

    // sleep_queue / sleep_tasks_wake 已于 2026-12-07 退役：睡眠节点改挂
    // ktime 的每核 deadline 队列（见 Docs/Sched/per_cpu_timer_draft.md）。
    spinlock_cpp_t sched_lock;
    bool is_idle;
    void next_task_with_routine();
    /* 把任务挂进本核 ready_queue。
     * 返回：
     *   0        成功（含 task_ptr == &idle 的幂等空操作）
     *   -EINVAL  task_ptr 为空，或状态不是 ready
     *   -EBUSY   任务已在某条侵入链表上（重复入队；调用方编排出错）
     * 失败副作用：无（不变更任务状态/链表）。 */
    int insert_ready_task(task* task_ptr, bool front = false);
    int dts_gantt_enable();
    void dts_gantt_disable();
    void dts_gantt_write(task* to_run, uint8_t reason, uint8_t io_urgency);
    friend task;
    bool is_the_idle_task(task* t);
    // processor_id = 本调度器所属核号；用于 idle 任务的 tid/名字/idle_<pid>。
    void placed_init(per_processor_hardware_stack_t* stacks_ptr, uint32_t processor_id);
};

per_processor_scheduler* get_self_scheduler();
per_processor_scheduler* get_other_scheduler(uint32_t pid);

// ── [affinity] 创建期 CPU 亲和（2026-12-06）──────────────────────────────
// task::affinity 的 u64 掩码语义见 task.h；下面三件是调度侧唯一入口，
// 约束「任务只允许出现在掩码置位的 CPU 上」这条不变量。
//
// scheduler_valid_cpu_mask：有效 CPU 位范围 [0, logical_processor_count)。
//   boot 期已断言核数 ≤ 64；未初始化（n==0）时按全 64 位返回，避免早期拒绝一切。
uint64_t scheduler_valid_cpu_mask();
// t->affinity == 0 → 任意核可跑（true）；否则仅置位核为 true。
bool task_allows_cpu(const task* t, uint32_t cpu);
// 入队选核：affinity == 0 → 沿用 belonged（软亲和）；
//           非 0 → belonged 在掩码内就用它，否则取最低置位核。
// fallback 仅用于「掩码非 0 但有效位全 0」的防御分支（创建期已拒绝该输入）。
uint32_t task_pick_cpu(const task* t, uint32_t belonged, uint32_t fallback);

// ── 启动提交公共尾段（task_launch / user_task_launch 共用）────────────────
// 前置：调用方已完成「身份 / 上下文形态 / rip-rsp 地址 / 掩码成员」校验，
//       t 停在 init 态，pid 已确认在 [0, logical_processor_count)。
// 职责：init→ready（task_lock）→ 插入目标核 ready_queue（sched_lock）→ 可选踢核。
// kick_immediate：入队成功后是否对目标核补发定向 resched IPI
// （语义与落点正交，见 Scheduler::LAUNCH_PREEMPT）。
// 返回：
//   0        成功（已发布并可选踢核）
//   -EIO     init→ready 状态迁移失败（任务停在 init，未入队）
//   -EINVAL  insert_ready_task 拒绝（参数/状态不满足；未入队）
//   -EBUSY   任务已在就绪链表上（重复发布；未额外入队）
// 失败副作用：状态迁移失败/入队失败时任务可能已离开 init（若 set_ready 成功但
// 入队失败），调用方不得把失败任务当作已启动；踢核只在成功后发生。
int task_publish_ready(task* t, uint32_t pid, bool kick_immediate);
