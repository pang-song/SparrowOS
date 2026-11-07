#pragma once
#include <stdint.h>
#include "Scheduler/scheduler_types.h"
#include "Scheduler/task.h"                  // task::event_type_t（指针版第 4 参）
#include "util/locked_list.h"                // Ktemplats::locked_list（指针版 arg0）
#include "arch/x86_64/abi/pt_regs.h"
struct kthread_creating_package;
class task;

struct kthread_creating_package {
    uint64_t func_raw;
    uint64_t args[5];
    uint32_t launch_pid;
    /*
     * 私有内核栈页数（0 = DEFAULT_PRIVSTACK_PGS_COUNT）。
     *
     * 为什么需要按线程给：kshell 现在要在本线程里跑 RavenFS 挂载/读写。
     * ravenfs 核心的 inode_read / inode_write / file_pread 单帧就 8 KiB 级，
     * mount 链把「kshell 55 + handler + mount_volume ~2.5K + mount::boot 4.6K
     * + inode_read 8.2K」叠起来，16 KiB 默认栈会踩进 guard page（实测 #PF，
     * CR2 = 栈底 guard 最后一字节）。只给 kshell 16 页（64 KiB），其余线程
     * 保持默认，不把整个调度器的栈预算拉大。
     *
     * 默认成员初始化保证 `kthread_creating_package pkg;` 的老调用点也不会
     * 读到垃圾值（仍走默认页数）。
     */
    uint8_t stack_pages = 0;
};

extern "C" {
    ckurd kthread_init(task* t, kthread_creating_package* p);
    KURD_t task_launch(task* t, uint32_t pid);
    uint64_t creat_kthread(kthread_creating_package* p, KURD_t* kurd);
    void kthread_yield();
    uint64_t* get_scheduler_private_stack_top();
    void kthread_exit(uint64_t will);
    void kthread_self_blocked(task_blocked_reason_t reason);
    void kthread_sleep(miusecond_time_stamp_t offset);
    ckurd wakeup_thread(uint64_t tid, bool front_insert = false);
    // 指针版（调用号 7）：arg0 直接是等待队列本体，无查表、无句柄。
    //   · 判谓词 + 入队在 q->lock 一个临界区内完成（见 Ktemplats::locked_list 注释）
    //   · 无超时兜底：本原语睡下去就只有「唤醒者 pop + flush」一条出路
    //   · wait_type 记入 accumulates_bank 的桶（wait_io/wait_other/…）
    //   返回值：0 = 谓词已翻、没等；1 = 阻塞后被唤醒
    uint64_t block_if_equal(Ktemplats::locked_list<task*>* q, uint64_t* checker,
                            uint64_t block_token, task::event_type_t wait_type);
    uint64_t zombie_observe(uint64_t tid, zombie_observe_results_t* result);
    ckurd release_kthread(uint64_t tid);
    // bq_pop_all / bq_flush_pending 见 Scheduler/bq_system.h（C++ 链接，非 syscall 入口）
    void common_idle();
    extern char allkthread_true_enter;
    // [FIX-F3 / MS-2/14] 取消 [[noreturn]]：每核调度门命中时 resched 会直接返回
    // （让进行中的那次调度在退栈时完成），调用方需处理“返回”分支。
    void resched(x64_standard_context_v2* frame);
}
