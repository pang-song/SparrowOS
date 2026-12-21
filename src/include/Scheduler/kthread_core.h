#pragma once
#include <stdint.h>
#include "Scheduler/task.h"

// kthread ABI 表内调用的架构无关业务层声明。
//
// 本头文件与 kthread_core.cpp 不出现架构中断帧类型：架构 wrapper 负责解帧、
// 写返回槽与构造 kthread_ctx_ops 实现；业务层只通过该接口完成
// 「保存现场（含默认返回码）→ 切走」与快路径返回写入。
//
// 设计依据：Docs/Sched/kthread_abi_wrapper_contract_draft.md §3/§4。

struct task_wait_queue;
class spinlock_cpp_t;

// 当前调用上下文句柄：由架构绑定层实现（内部持有中断帧指针）。
struct kthread_ctx_ops {
    // 把当前执行现场连同默认返回码保存到当前任务的 priv_ctx/uctx。
    // 内部分流由架构保存原语决定；调用方必须在持锁临界区内、任务可被唤醒前调用。
    virtual void save_current(uint64_t default_ret) = 0;
    // 快路径返回：把返回值写进调用帧的返回槽（x86 为 frame->rax）。
    virtual void return_now(uint64_t ret) = 0;
    // 切走当前执行流。仅 yield 的同任务就地落地路径会正常返回；
    // 其它调用方若观察到返回，必须自行 panic。
    virtual void switch_out() = 0;

protected:
    ~kthread_ctx_ops() = default;
};

// 架构无关的当前任务 / 当前核访问器（x86 实现见 kthread_abi_x64.cpp）。
task* kthread_current_task();
uint32_t kthread_current_cpu();

// 表内调用的架构无关业务体。
[[noreturn]] void kthread_exit_core(kthread_ctx_ops& ctx);
void kthread_yield_core(kthread_ctx_ops& ctx);
[[noreturn]] void kthread_block_core(kthread_ctx_ops& ctx);
void block_if_equal_core(task_wait_queue* q,
                         uint64_t* check_address,
                         uint64_t block_token,
                         task::event_type_t wait_type,
                         uint8_t wait_kind,
                         kthread_ctx_ops& ctx);
void block_if_equal_slot_core(spinlock_cpp_t* lk,
                              task** slot,
                              uint64_t* check_address,
                              uint64_t block_token,
                              task::event_type_t wait_type,
                              kthread_ctx_ops& ctx);
// default_ret 由架构入口给出：内核帧保留调用时 frame->rax，用户帧保留调用方
// 预置的默认返回值；保存时整字写入，不再回写旧栈帧。
[[noreturn]] void sleep_hres_core(task* sleeper_task,
                                   uint64_t us,
                                   uint64_t default_ret,
                                   kthread_ctx_ops& ctx);
void wait_task_dead_core(task* target, kthread_ctx_ops& ctx);

// 唤醒侧的高精度睡眠到点回调（实现留在 kthread_interfaces.cpp，不在本次
// 表内 wrapper 拆分范围内；业务 core 仅引用其地址挂 timer_node）。
uint64_t sched_timer_wake_task(void* ctx);
