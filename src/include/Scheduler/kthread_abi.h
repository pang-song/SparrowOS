#pragma once
#include <stdint.h>
#include "Scheduler/scheduler_types.h"
#include "Scheduler/task.h"                  // task::event_type_t（指针版第 4 参）
#include "util/locked_list.h"                // Ktemplats::locked_list（指针版 arg0）
#include "util/lock.h"                       // spinlock_cpp_t（单槽版 arg0）
#include "arch/x86_64/abi/pt_regs.h"
struct kthread_creating_package;
class task;
struct process;
struct sparrow_thread_ctx;

struct kthread_creating_package {
    uint64_t func_raw;
    uint64_t args[5];
    uint32_t launch_pid;
    // 线程名（外部注入）：仅借用指针，creat_kthread 在堆上深拷贝后交给 task；
    // 调用方无需保证 name 在任务存活期间有效。
    const char* name = nullptr;
    // [affinity] 创建期 CPU 亲和掩码：位 i = 允许 CPU i，0 = 不限制（随波逐流）。
    // 置位必须落在 [0, logical_processor_count) 内，否则 creat_kthread 拒绝；
    // 非 0 时 launch_pid 必须落在掩码内，否则 task_launch 拒绝。
    // 创建后不可改（本跳不做运行期 setaffinity）。
    uint64_t affinity = 0;
    // [launch] 启动策略位（Scheduler::LAUNCH_PREEMPT 等）。0 = 只入队。
    // 与 launch_pid 正交：本字段只影响"入队后是否立刻踢目标核"，不改落点。
    uint32_t launch_flags = 0;
};

extern "C" {
    ckurd kthread_init(task* t, kthread_creating_package* p);
    // kick_immediate：入队后是否补发定向 resched IPI（见 Scheduler::LAUNCH_PREEMPT）。
    // 落点始终由 pid / affinity 决定，本参数不影响 placement。
    KURD_t task_launch(task* t, uint32_t pid, bool kick_immediate);
    // v0.0.0 用户任务：填 ring3 iret 帧 + uctx，然后发布到目标核。
    // 用户上下文只含 GPRs + iret；FPU / FS / GS / DR 不参与（0.1 起解禁）。
    KURD_t user_task_init(task* t, process* p, uint64_t entry, uint64_t stack_top);
    KURD_t user_task_launch(task* t, uint32_t pid, bool kick_immediate);
    // 0.1 thread_spawn：把用户 thread_ctx 翻译成入口帧（IDT/FRED 双路径）。
    // 前置：t->uctx 已分配、t->priv_stack_base 已就绪。两种模式都写
    // uctx->{fs_base,gs_base}，xsave_area/xsave_size 保持 0（懒分配）。
    void task_build_user_entry_frame(task* t, const sparrow_thread_ctx* u,
                                     bool fred_mode);
    uint64_t creat_kthread(kthread_creating_package* p, KURD_t* kurd);
    void kthread_yield();
    uint64_t* get_scheduler_private_stack_top();
    void kthread_exit(uint64_t will);
    void kthread_self_blocked(task_blocked_reason_t reason);
    // 高精度睡眠（调用号 10）：把任务的内嵌 timer_node 挂进本核 deadline 队列，
    // 由时钟 ISR 按队首精确唤醒。老 1 号 `sleep` 已退役（2026-12-07）。
    void kthread_sleep_hres(miusecond_time_stamp_t offset);
    // 等待目标 task 变 zombie（调用号 11，单等待者，terminate 草案 §7.4）。
    // 返回：0 = 登记后阻塞、被 victim 的死亡唤醒；1 = 目标已 zombie/dead；
    //       2 = 已有等待者（v1 单等待者，调用方自行决定重试或放弃）。
    uint64_t kthread_wait_task_dead(task* target);
    // v0.0.0.1 用户 task 的 class-2 nanosleep：把**用户帧**存进 uctx（不碰
    // priv_ctx）、置 blocked、挂同一个 deadline 队列；到点由
    // sched_timer_wake_task 唤醒，调度器按 choose==u_ctx 从 uctx iret 回用户态。
    // 永不返回（返回 = 调度器在 blocked 路径上折返，就地 panic）。
    // 调用前提：t 正在 running、frame->CS.RPL==3、*frame 已含最终返回值。
    void user_task_sleep_hres(task* t, x64_standard_context_v2* frame, uint64_t us);
    ckurd wakeup_thread(uint64_t tid, bool front_insert = false);
    // 指针版（调用号 7）：arg0 直接是等待队列本体，无查表、无句柄。
    //   · 判谓词 + 入队在 q->lock 一个临界区内完成（见 Ktemplats::locked_list 注释）
    //   · 无超时兜底：本原语睡下去就只有「唤醒者 pop + flush」一条出路
    //   · wait_type 记入 accumulates_bank 的桶（wait_io/wait_other/…）
    //   返回值：0 = 谓词已翻、没等；1 = 阻塞后被唤醒
    uint64_t block_if_equal(Ktemplats::locked_list<task*>* q, uint64_t* checker,
                            uint64_t block_token, task::event_type_t wait_type);
    // 带等待标签版（调用号 8）：参数同 block_if_equal，另加第 5 参
    // wait_kind（sync_wait_kind_t）。标签在 trap 内、task_lock 下写入，
    // 与入队同一临界区；出队时由 bq_flush_pending 清零。
    uint64_t block_if_equal_tagged(Ktemplats::locked_list<task*>* q, uint64_t* checker,
                                   uint64_t block_token, task::event_type_t wait_type,
                                   uint64_t wait_kind);
    // 单槽版（调用号 9）：等待者落进「每 (对象, 槽号) 一格」的 task* 单槽，
    // 「判谓词 + 落槽」由调用方提供的锁保护，不分配节点、不建链表、不引入队列锁。
    //   · 锁序：lk > task_lock；唤醒侧必须在**同一把 lk** 下取槽，出锁后再
    //     bq_flush_pending（两段式，与 locked_list 版同纪律）
    //   · 槽位非空时再落第二个等待者 = 调用方记账错误，trap 内 panic
    //   返回值：0 = 谓词已翻、没等；1 = 阻塞后被唤醒
    uint64_t block_if_equal_slot(spinlock_cpp_t* lk, task** slot, uint64_t* checker,
                                 uint64_t block_token, task::event_type_t wait_type);
    uint64_t zombie_observe(uint64_t tid, zombie_observe_results_t* result);
    ckurd release_kthread(uint64_t tid);
    // 内部斩杀请求：只置 target->pending_signals 的 SIGNAL_KILL 位，不 set_zombie。
    // 自裁由 victim 在调度点（sched 检查点 B / 阻塞原语入口）完成。
    // v1 只允许内核实体杀内核实体。
    // 返回 true=已置位；false=不允许（null/自我/user/unset，idle 因 unset 被拒）。
    bool request_kill(task* target);
    // 用户进程收尸（WP5）：与 release_kthread 同形，但在任务离核后额外释放
    // 用户 AS / VMA(interval/proxy/匿名页) / blob 镜像 / uctx / PCB。
    // 只接受 zombie 用户任务；失败码见 scheduler_types.h
    // KTHREADS_EVENTS::release_user_process_results。
    ckurd release_user_process(uint64_t tid);
    // bq_pop_all / bq_flush_pending 见 Scheduler/bq_system.h（C++ 链接，非 syscall 入口）
    void common_idle();
    extern char allkthread_true_enter;
    // [FIX-F3 / MS-2/14] 取消 [[noreturn]]：每核调度门命中时 resched 会直接返回
    // （让进行中的那次调度在退栈时完成），调用方需处理“返回”分支。
    void resched(x64_standard_context_v2* frame);
}
// raw #PF body → uctx：把已经冻结的 ring3 现场（GPRs + iret 帧）存进
// task->uctx，并把 choose 切到 u_ctx。懒 #PF upcall 的公共入口：
// 唯一调用点是 raw #PF body（存现场后切 priv shadow）；
// ummu_fault_resume_user 只做 choose=u_ctx + atomic_load，不再保存帧。
// 前置：task 与 uctx 非空；frame 是刚刚的 #PF 现场，不是伪造帧。
void save_user_frame_to_uctx(task* task_ptr, x64_standard_context_v2* frame);
