/* ════════════════════════════════════════════════════════════════════════
 * arch/x86_64/Interrupts/user_fault.cpp — ring3 异常终止策略（v0.0.0.2）
 *
 * 2026-12-08 从 exceptions_handler.cpp 拆出（该文件 520 行 / 28 个函数，
 * 混着 20+ 向量桩与路由器）。语义逐行不变：留证 → 记账 → 写 PCB 终止原因
 * → task_lock 内标 zombie → next_task_with_routine 放弃异常帧。
 * ════════════════════════════════════════════════════════════════════════ */

#include "arch/x86_64/Interrupt_system/user_fault.h"

#include "arch/x86_64/Interrupt_system/Interrupt.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/abi/pt_regs.h"
#include "arch/x86_64/cpuid_intel.h"

#include "log/printk.h"
#include "panic.h"
#include "boot/panic_v2.h"
#include "debug/wraith_probe.h"       // WRAITH 首帧留证
#include "util/OS_utils.h"
#include "util/lock.h"

#include "Scheduler/task.h"
#include "Scheduler/process.h"
#include "Scheduler/per_processor_scheduler.h"   // get_self_scheduler
#include "arch/x86_64/Interrupt_system/exc_stats.h"

[[noreturn]] void user_fault_kill(const char* tag, uint8_t vec,
                                         x64_standard_context_v2* frame,
                                         uint64_t errcode, uint64_t cr2,
                                         bool cr2_valid)
{
    const uint64_t cs   = IDT_CS(frame);
    const uint64_t rip  = IDT_RIP(frame);
    const uint64_t rsp  = IDT_RSP(frame);
    const uint64_t ss   = IDT_SS(frame);
    const uint64_t rfl  = IDT_RFLAGS(frame);

    // 汇编入口已把 GS 换回内核区（IDT：EXCEPTION_ENTRY* 的 swapgs；
    // FRED：事件交付时硬件用 IA32_KERNEL_GS_BASE 换基址），
    // 所以这里的 read_gs_u64 读的是本核 gs_complex，不会碰用户 GS。
    const uint64_t tid = read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);

    // pid / PCB 只做「只读反查」：task 指针先过内核高半区自证，uctx/proc 逐级
    // 判空。拿不到 PCB 就没有可标死的对象 —— 这类情况只能回到 panic 留证。
    uint64_t pid = 0;
    uint32_t pid_ok = 0;
    task* t = nullptr;
    process* p = nullptr;
    if (tid != 0 && wraith::kernel_va_ok((const void*)(uint64_t)tid)) {
        t = (task*)(uint64_t)tid;
        if (t->uctx != nullptr && t->uctx->proc != nullptr) {
            p = t->uctx->proc;
            pid = p->pid;
            pid_ok = 1;
        }
    }

    // 1) 中断黑匣子留证（与内核态 #PF/#GP 同一格式，便于事后 grep 对照）
    wraith::log_exc_frame(tag, frame, errcode, cr2_valid ? cr2 : 0);

    // 2) 串口/屏幕留证：USER-FAULT 前缀是本条纪律的检索锚点。
    //    级别从 FATAL 降为 ERROR：这不是内核致命错误，是进程级事件。
    pr_err("[USER-FAULT] vec=%u err=%llx cr2=%llx rip=%llx rsp=%llx "
           "cs=%llx ss=%llx rflags=%llx tid=%llx pid=%llu pid_ok=%u\n",
           (unsigned)vec, (unsigned long long)errcode,
           (unsigned long long)(cr2_valid ? cr2 : ~0ULL),
           (unsigned long long)rip, (unsigned long long)rsp,
           (unsigned long long)cs, (unsigned long long)ss,
           (unsigned long long)rfl, (unsigned long long)tid,
           (unsigned long long)pid, (unsigned)pid_ok);

    if (p == nullptr) {
        // 没有可标死的进程（内核线程 / uctx 已被拆）：不能假装能恢复。
        panic_v2(frame,
                 "user_context fault without a valid process (vec=%u) "
                 "[USER-FAULT: cannot attribute to a PCB]",
                 (unsigned)vec);
    }

    // 3) per-CPU 记账：向量计数 + 最近一次斩杀现场（excstat 可查）
    excstats::record_user_kill(tid, vec, errcode, rip,
                               cr2_valid ? cr2 : 0);

    // 4) 写 PCB 终止原因（权威字段）+ 给 wait/日志看的数值。
    //    128+vec 是借用 shell 的「被信号杀死」编码，便于一眼看出不是正常 exit；
    //    vec 在 0..31，所以 128+vec 落在 128..159，不会溢出低 8 位。
    p->termination.kind    = (uint8_t)termination_kind_t::fault;
    p->termination.vector  = vec;
    p->termination.errcode = (uint32_t)errcode;
    p->termination.address = cr2_valid ? cr2 : 0;
    p->termination.rip     = rip;
    p->exit_status         = 128ull + vec;
    // zombie_observe 从 priv_ctx.rdi 取退出码；uctx 副本同步一份，
    // 与 do_exit 的三处单写点保持一致。
    t->priv_ctx.rdi        = p->exit_status;
    t->uctx->xtd_ctx.rdi   = p->exit_status;

    // 5) 标死：task_lock 内结算当前事件（time_bank 的 run_uthread 切片）
    //    并置 zombie。ring3 故障时任务没持任何内核锁，临界区很短。
    bool ok = false;
    {
        spinlock_interrupt_about_guard g(t->task_lock);
        t->task_event_shift(task::event_type_t::offline);
        ok = t->set_zombie();
    }
    if (!ok) {
        panic_v2(frame,
                 "user fault: set_zombie rejected state (vec=%u tid=%llx)",
                 (unsigned)vec, (unsigned long long)tid);
    }

    pr_notice("[USER-KILL] tid=%llx pid=%llu vec=%u -> zombie status=%llu\n",
              (unsigned long long)tid, (unsigned long long)pid, (unsigned)vec,
              (unsigned long long)p->exit_status);

    // 6) 从异常上下文接入调度器：放弃本异常帧，下一个任务通过 iret 恢复。
    //    此后本栈不再被触碰（与 kthread exit 同一条交接路径）。
    get_self_scheduler()->next_task_with_routine();

    panic_v2(frame,
             "user fault: scheduler returned to fault path (vec=%u)",
             (unsigned)vec);
}

