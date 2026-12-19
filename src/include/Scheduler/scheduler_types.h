#pragma once
#include <stdint.h>
#include "ktime.h"

namespace Scheduler {
    // ── 启动策略位（kthread/process 创建包的 launch_flags）──────────────────
    // 与 placement（launch_pid / affinity）正交：
    //   placement 决定"放到哪颗核"，本位决定"放好之后是否立刻叫醒那颗核"。
    //   0（默认）= 只入 ready_queue，等目标核下一个调度点自己认领；
    //   LAUNCH_PREEMPT = 入队成功后补一发定向 resched IPI，把在 common_idle
    //   的 hlt 里、或正跑长任务的目标核立刻踢进 sched()。
    // 同核启动不投 IPI（调用者返回路径自己会经过调度点）。
    // 设计记录：Docs/Sched/launch_kick_draft.md。
    constexpr uint32_t LAUNCH_PREEMPT = 1u << 0;
};

enum task_state_t : uint8_t {
    init = 0,
    ready,
    running,
    blocked,
    zombie,
    dead
};

enum task_blocked_reason_t : uint8_t {
    invalid,
    sleeping,
    mutex,
    no_job
};

// 等待队列标签：只在任务挂在等待队列上期间有效（on_blockers_queue_bit==true），
// 入队时写、出队时清、排队期间冻结。FIFO 读写锁靠它区分队首是读者还是写者，
// 从而只醒「连续的读者」或「一个写者」，不广播整条队列。
enum sync_wait_kind_t : uint8_t {
    wait_none = 0,
    wait_generic,
    wait_reader,
    wait_writer
};

namespace kthread_call_num {
    // 5 = block_to_queue、6 = block_to_queue_if_equal 随句柄系统退役删除，编号不复用
    // （历史栈回溯/日志里的调用号需要保持可解读；3 = WAIT 从未落地，同此理留空）。
    constexpr uint64_t exit = 0;
    // 1 号 `sleep` 于 2026-12-07 退役（老 sleep_queue 路径整体删除），
    // 编号不复用；高精度睡眠见 10 号 `sleep_hres`。
    constexpr uint64_t yield = 2;
    constexpr uint64_t block = 4;
    // 指针版 block_if_equal：arg0 = task_wait_queue*，第 4 参 = wait_type。
    constexpr uint64_t block_if_equal = 7;
    // 带等待标签版：参数同 7，另加第 5 参 r8 = sync_wait_kind_t。
    // 睡眠锁（kmutex/krwlock/ksemaphore）用它入队；7 号继续服务既有驱动。
    constexpr uint64_t block_if_equal_tagged = 8;
    // 单槽版（futex 风格）：等待者落进调用方给的 task* 单槽，而不是链表。
    //   rdi = 保护「谓词 + 等待槽」的锁（调用方提供）
    //   rsi = task** 单槽    rdx = 谓词地址    rcx = 哨兵    r8 = wait_type
    // 无节点分配、无队列锁：唤醒侧在同一把锁下取走槽指针，出锁后 flush。
    constexpr uint64_t block_if_equal_slot = 9;
    // 10 号：高精度睡眠。rdi = 相对微秒。把任务的内嵌 timer_node 挂进 ktime 的
    // 「每核 deadline 队列」，由 timer_tick 按队首精确唤醒。1 号已退役后，这是
    // 全仓库唯一的睡眠路径（`kthread_sleep_hres`）。
    constexpr uint64_t sleep_hres = 10;
    // 11 号：等待目标 task 变 zombie（单等待者）。rdi = task* target。
    // 返回 0=阻塞后被唤醒 / 1=目标已死 / 2=已有等待者（terminate 草案 §7.4）。
    constexpr uint64_t wait_task_dead = 11;
};

constexpr uint8_t DEFAULT_PRIVSTACK_PGS_COUNT = 4;
constexpr uint64_t INVALID_TID = ~0ull;
constexpr miusecond_time_stamp_t DEFALUT_TIMER_SPAN_MIUS = 20000;
constexpr uint64_t INIT_DEFAULT_RFLAGS = 0x202;
constexpr uint32_t INVALID_NODE_INDEX = ~0;

enum zombie_observe_results_t {
    ZOMBIE_DEAD,
    ZOMBIE_ALIVE,
    ZOMBIE_TID_NOT_FOUND
};

struct dts_gantt_entry {
    uint64_t tsc;
    uint32_t tid;
    uint16_t dts_timeslice_us;
    uint8_t  reason : 4;
    uint8_t  preempt_cnt : 2;
    uint8_t  voluntary_cnt : 2;
    uint8_t  io_urgency : 2;
} __attribute__((packed));
static_assert(sizeof(dts_gantt_entry) == 16, "dts_gantt_entry size mismatch");


