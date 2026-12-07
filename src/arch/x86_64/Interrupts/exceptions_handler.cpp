#include "arch/x86_64/Interrupt_system/Interrupt.h"
#include "arch/x86_64/abi/msr_offsets_definitions.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/core_hardwares/lapic.h"
#include "log/printk.h"
#include "util/OS_utils.h"
#include "panic.h"
#include "arch/x86_64/abi/pt_regs.h"
#include "arch/x86_64/cpuid_intel.h"
#include "debug/wraith_probe.h"   // WRAITH 首爆取证：异常帧自证 + 留证环
#include "boot/panic_v2.h"        // panic_gate()：SMP panic 公共门闩
#include "Scheduler/task.h"       // task / u_ctx_t：用户 fault 现场只读取 pid
#include "Scheduler/process.h"    // process::pid（u_ctx->proc 反指）
#include "user/syscall.h"         // user_syscall_dispatch：int 227 直接系统调用

#include "arch/x86_64/Interrupt_system/exc_stats.h"   // 每 CPU 异常计数 / 斩杀现场
#include "Scheduler/per_processor_scheduler.h"        // next_task_with_routine
#include "util/lock.h"                                // task_lock 守卫

// ════════════════════════════════════════════════════════════════════════
// 用户态（ring3）异常策略 —— v0.0.0.2：留证 + 标死 task + 调度走
//
// v0.0.0 是「留证 + panic」，理由是当时没有安全的 kill 路径。v0.0.0.2 把
// 终止策略换掉，留证部分原样保留：
//   · 用户态异常 = 这个进程的失败，不是内核 bug，不应该停掉整机；
//   · 只要 CS.RPL==3，故障现场在用户 AS、故障 task 在 ring3 时没有持任何
//     内核锁，也没有半截的内核调用帧要恢复 —— 与 kthread exit 的处境同构；
//   · 所以可以安全地 set_zombie + next_task_with_routine()：放弃当前
//     TSS.rsp0 / IST 上的异常帧，由调度器从下一个任务的 uctx/priv_ctx iret。
//     之后由收尸者 release_user_process 拆 AS / 映射 / 内核栈。
//
// 仍然 panic 的两类（不是「用户程序的失败」）：
//   · #DF（Double Fault）：帧已不可信，继续跑就是拿损坏现场赌；
//   · 内核态（RPL==0）异常：真正的主人 bug。
// 用户态 #MC 也走斩杀：在模拟器语境里它是「这个 vCPU 上的进程吃到硬件错误」，
// 杀掉进程比停整机更符合 v0.0.0.2 的目标；真机语义要另开一笔重新评估。
//
// 计数器：每个架构异常向量在入口处先记账（excstats::count），所以
// excstat 命令看到的是「硬件确实发生过」的独立证据，不依赖日志是否被读。
// ════════════════════════════════════════════════════════════════════════ */

// tag       : 留证标签（PF-user / GP-user / DE-user / ...）
// vec       : 向量号（日志与遗言都要，方便与 IDT/FRED 表对照）
// errcode   : 硬件压入的错误码。无错误码向量一律传 0：IDT 无错误码帧在该
//             槽位是 asm 的 8 字节 filler（栈残值），FRED 无错误码事件该位
//             也无语义 —— 都不能当 errcode 打印。
// cr2_valid : 仅 #PF 为 true；false 时 cr2 打印为 ~0ULL（无 CR2 语义）
[[noreturn]] static void user_fault_kill(const char* tag, uint8_t vec,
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

static void double_fault_handler(x64_standard_context_v2* frame,uint64_t errcode){
    excstats::count(x86_exceptions::DOUBLE_FAULT, (IDT_CS(frame) & 0x3) == 0x3);
    panic_v2(frame, "kernel_context cause #DF(Double Fault)");
}

static void page_fault_handler(x64_standard_context_v2* frame,uint64_t errcode,vaddr_t liner_addr){
    excstats::count(x86_exceptions::PAGE_FAULT, (IDT_CS(frame) & 0x3) == 0x3);
    const uint64_t cs = IDT_CS(frame);
    const uint8_t  lo = (uint8_t)(cs & 0x3);
    if(lo == 0x3){
        // 用户态 #PF：v0.0.0 无按需分页，回跳 = 同指令再 #PF 风暴。
        // 留证（vec/errcode/cr2/rip/rsp/cs/ss/rflags/tid/pid）后 panic。
        // 懒分配代在这里换成「能补的映射补上 → 返回；补不了 → 标死 task」。
        user_fault_kill("PF-user", x86_exceptions::PAGE_FAULT,
                             frame, errcode, (uint64_t)liner_addr, true);
    } else {
        // 内核态 panic；或 CS 低位【既非 0 也非 3】= 异常帧已被踩坏。
        // 原实现后者两个分支都不进 → 静默 iretq 回野帧（报告 w22：首爆 #PF 被吞的放大器）。
        // 现改为：先向中断黑匣子落证，再 panic（把「静默损坏」升级为「首爆即留证」）。
        wraith::log_exc_frame(lo == 0x0 ? "PF-kern" : "PF-CS-CLOBBERED",
                              frame, errcode, (uint64_t)liner_addr);
        char* msg = (char*)(lo == 0x0
            ? "kernel_context cause #PF(Page Fault)"
            : "kernel_context cause #PF(Page Fault) [FRAME-CLOBBERED: cs&3 not 0/3]");
        panic_v2(frame, msg);
    }
}

static void general_protection_handler(x64_standard_context_v2* frame,uint64_t errcode){
    excstats::count(x86_exceptions::GENERAL_PROTECTION_FAULT, (IDT_CS(frame) & 0x3) == 0x3);
    const uint64_t cs = IDT_CS(frame);
    const uint8_t  lo = (uint8_t)(cs & 0x3);
    if(lo == 0x3){
        // 用户态 #GP：无「可修复的段/权限例外」语义（v0.0.0），直接留证 + 终止。
        user_fault_kill("GP-user", x86_exceptions::GENERAL_PROTECTION_FAULT,
                             frame, errcode, 0, false);
    } else {
        // 内核态 panic；或 CS 低位非 0/3（帧被踩）。同 #PF：先落证再 panic。
        // 报告 w22：#GP e=9d50 是「iretq 装野 CS」的次生伤——把次生现场也留证。
        wraith::log_exc_frame(lo == 0x0 ? "GP-kern" : "GP-CS-CLOBBERED",
                              frame, errcode, 0);
        char* msg = (char*)(lo == 0x0
            ? "kernel_context cause #GP(General Protection)"
            : "kernel_context cause #GP(General Protection) [FRAME-CLOBBERED: cs&3 not 0/3]");
        panic_v2(frame, msg);
    }
}

static void invalid_tss_handler(x64_standard_context_v2* frame,uint64_t errcode){
    excstats::count(x86_exceptions::INVALID_TSS, (IDT_CS(frame) & 0x3) == 0x3);
    const uint64_t cs = IDT_CS(frame);
    const uint8_t  lo = (uint8_t)(cs & 0x3);
    if(lo == 0x3){
        // 用户态 #TS：v0.0.0 没有合法的用户态 TSS 例外，留证 + 终止。
        // （注意：内核态分支保持原样，含既有的 pr_fatal + panic_v2。）
        user_fault_kill("TS-user", x86_exceptions::INVALID_TSS,
                             frame, errcode, 0, false);
    } else {
        // 内核态 panic；或 CS 低位非 0/3（帧被踩）。先落证再 panic。
        wraith::log_exc_frame(lo == 0x0 ? "TS-kern" : "TS-CS-CLOBBERED",
                              frame, errcode, 0);
        pr_fatal("[PANIC] Invalid TSS (#TS), errcode: %llu\n", (unsigned long long)errcode);
        panic_v2(frame, "kernel_context cause #TS(Invalid TSS)");
    }
}

void div_by_zero_cpp_enter(x64_standard_context_v2 *frame)
{
    excstats::count(x86_exceptions::DIVIDE_ERROR, (IDT_CS(frame) & 0x3) == 0x3);
    if((IDT_CS(frame) & 0x3) == 0x3){
        // 用户态 #DE：直接留证 + 终止（无错误码）。
        user_fault_kill("DE-user", x86_exceptions::DIVIDE_ERROR,
                             frame, 0, 0, false);
    }else if((IDT_CS(frame) & 0x3) == 0x0){
        // 内核态,panic
        panic_v2(frame, "kernel_context cause #DE");
    }
}

void debug_cpp_enter(x64_standard_context_v2 *frame)
{
    excstats::count(x86_exceptions::DEBUG, (IDT_CS(frame) & 0x3) == 0x3);
    // #DB（硬件断点/单步）：原实现全空 = 静默 iretq。
    // 用户态出现 #DB 且 v0.0.0 没有 ptrace 语义，一律留证 + 终止；
    // 内核态路径保持原行为（空），不在此处扩大改动面。
    if((IDT_CS(frame) & 0x3) == 0x3){
        user_fault_kill("DB-user", x86_exceptions::DEBUG,
                             frame, 0, 0, false);
    }
}

void nmi_cpp_enter(x64_standard_context_v2 *frame)
{
    excstats::count(x86_exceptions::NMI, (IDT_CS(frame) & 0x3) == 0x3);
    pr_info("NMI listening\n");
}

void breakpoint_cpp_enter(x64_standard_context_v2 *frame)
{
    const bool bp_from_user = (IDT_CS(frame) & 0x3) == 0x3;
    excstats::count(x86_exceptions::BREAKPOINT, bp_from_user);
    // 用户态 int3：v0.0.0.2 起按「进程级异常」斩杀，而不是把整机 cli/hlt
    // 停掉（旧行为会把一个用户程序的断点变成整机停机）。
    if (bp_from_user) {
        user_fault_kill("BP-user", x86_exceptions::BREAKPOINT,
                        frame, 0, 0, false);
    }
    // 原「魔法断点」outb(0xDB,0x80) 已拆除（2026-09-17）：
    //   该机制依赖打过补丁的 QEMU（ioport80 写 0xDB → vm_stop(DEBUG)），
    //   且 QEMU 侧补丁不随发行包走、易丢；现改为不依赖外部补丁的干净停机。
    //   kernel.elf 异常取证统一改走 #PF/#GP 入口的 FAULT_FREEZE 钩子
    //   （Sysdef_exception_entries.asm，编译期宏 SPDB_FAULT_FREEZE 门控）。
    (void)frame;
    for (;;) { asm volatile("cli; hlt"); }
}

void overflow_cpp_enter(x64_standard_context_v2 *frame)
{
    excstats::count(x86_exceptions::OVERFLOW, (IDT_CS(frame) & 0x3) == 0x3);
    if((IDT_CS(frame) & 0x3) == 0x3){
        // 用户态 #OF（INTO / into 指令）：留证 + 终止，不静默回跳。
        user_fault_kill("OF-user", x86_exceptions::OVERFLOW,
                             frame, 0, 0, false);
    } else if((IDT_CS(frame) & 0x3) == 0x0){
        // 内核态, panic
        panic_v2(frame, "kernel_context cause #OF(Overflow)");
    }
}

void invalid_opcode_cpp_enter(x64_standard_context_v2 *frame)
{
    excstats::count(x86_exceptions::INVALID_OPCODE, (IDT_CS(frame) & 0x3) == 0x3);
    if((IDT_CS(frame) & 0x3) == 0x3){
        // 用户态 #UD：#UD 的 rip 已指向下一条指令（不是故障指令），
        // 但 v0.0.0 不模拟非法指令，仍按统一策略留证 + 终止。
        user_fault_kill("UD-user", x86_exceptions::INVALID_OPCODE,
                             frame, 0, 0, false);
    } else if((IDT_CS(frame) & 0x3) == 0x0){
        // 内核态, panic
        panic_v2(frame, "kernel_context cause #UD(Invalid Opcode)");
    }
}

extern "C" void double_fault_cpp_enter(x64_errcode_exception_frame *frame)
{
    double_fault_handler((x64_standard_context_v2*)frame, frame->errcode);
}

extern "C" void invalid_tss_cpp_enter(x64_errcode_exception_frame *frame)
{
    invalid_tss_handler((x64_standard_context_v2*)frame, frame->errcode);
}

extern "C" void general_protection_cpp_enter(x64_errcode_exception_frame *frame)
{
    general_protection_handler((x64_standard_context_v2*)frame, frame->errcode);
}

extern "C" void page_fault_cpp_enter(x64_errcode_exception_frame *frame)
{
    vaddr_t linear_addr;
    asm volatile("mov %%cr2, %0" : "=r"(linear_addr));
    page_fault_handler((x64_standard_context_v2*)frame, frame->errcode, linear_addr);
}

extern "C" void user_abi_cpp_enter(x64_standard_context_v2 *frame)
{
    // int 227 直接系统调用入口（DPL=3）。asm 侧已完成 swapgs 与 15 GPR 保存，
    // 这里拿到的是标准帧；dispatcher 把 *frame 存进当前 task 的 uctx 后按
    // rax[63:62]=class / rax[61:0]=nr 分派，结果写回 frame->rax，asm iretq 回用户。
    //
    // v0.0.0 简化：直接在 TSS.rsp0 上同步执行（不切 priv_stack 影子），
    // exit 由 dispatcher 内部走调度器、永不返回。SHADOW 切换在 0.0.1 补。
    (void)user_syscall_dispatch(frame);
}

void machine_check_cpp_enter(x64_standard_context_v2 *frame)
{
    excstats::count(x86_exceptions::MACHINE_CHECK, (IDT_CS(frame) & 0x3) == 0x3);
    if((IDT_CS(frame) & 0x3) == 0x3){
        // 用户态 #MC：原实现静默回跳。硬件不可恢复错误，至少留证再终止。
        user_fault_kill("MC-user", x86_exceptions::MACHINE_CHECK,
                        frame, 0, 0, false);
    } else if((IDT_CS(frame) & 0x3) == 0x0){
        // 内核态, panic
        panic_v2(frame, "kernel_context cause #MC(Machine Check)");
    }
}

void simd_floating_point_cpp_enter(x64_standard_context_v2 *frame)
{
    excstats::count(x86_exceptions::SIMD_FLOATING_POINT_EXCEPTION, (IDT_CS(frame) & 0x3) == 0x3);
    if((IDT_CS(frame) & 0x3) == 0x3){
        // 用户态 #XM：原实现静默回跳。v0.0.0 无「屏蔽异常位后重试」语义，
        // 按统一策略留证 + 终止。
        user_fault_kill("XM-user", x86_exceptions::SIMD_FLOATING_POINT_EXCEPTION,
                             frame, 0, 0, false);
    } else if((IDT_CS(frame) & 0x3) == 0x0){
        // 内核态, panic
        panic_v2(frame, "kernel_context cause #XM(SIMD Floating Point)");
    }
}

void virtualization_cpp_enter(x64_standard_context_v2 *frame)
{
    excstats::count(x86_exceptions::VIRTUALIZATION_EXCEPTION, (IDT_CS(frame) & 0x3) == 0x3);
    // #VC：原实现全空 = 静默 eretu/iretq。
    // 用户态下 v0.0.0 没有 SEV-ES #VC 处理（也就不可能有合法可返回的 #VC），
    // 至少留证再终止；内核态路径保持原样（空）。
    if((IDT_CS(frame) & 0x3) == 0x3){
        user_fault_kill("VC-user", x86_exceptions::VIRTUALIZATION_EXCEPTION,
                             frame, 0, 0, false);
    }
}

void Control_Protection_cpp_enter(x64_standard_context_v2 *frame)
{
    excstats::count(x86_exceptions::CONTROL_PROTECTION_EXCEPTION, (IDT_CS(frame) & 0x3) == 0x3);
    // #CP（CET）：原实现全空 = 静默回跳。
    // 用户态下 v0.0.0 没有影子栈语义，留证 + 终止；内核态路径保持原样（空）。
    // 注意：IDT 侧未注册 21 号向量（asm/IDT 初始化不在本 WP 文件所有权内），
    // 本函数目前只在 FRED 路由里可达。
    if((IDT_CS(frame) & 0x3) == 0x3){
        user_fault_kill("CP-user", x86_exceptions::CONTROL_PROTECTION_EXCEPTION,
                             frame, 0, 0, false);
    }
}

void asm_panic_cpp_enter(x64_standard_context_v2 *frame)
{
    panic_v2(frame, "[ASM PANIC] rax=0x%llx", (unsigned long long)frame->rax);
}

void suprious_interrupt_cpp_enter(x64_standard_context_v2 *frame)
{
    pr_warn("[suprious_interrupt_cpp_enter] fake interrupt detected on processor %u\n", (uint32_t)fast_get_processor_id());
}

extern void fred_vec_demux_hw_dispatch(x64_standard_context_v2* frame, uint8_t vec);
extern void fred_vec_demux_soft_dispatch(x64_standard_context_v2* frame, uint8_t vec);

// ── FRED 异常路由器 ──
static void fred_exceptions_router(x64_standard_context_v2* context)
{
    uint8_t vec = context->core_ctx.fred.vec;
    uint64_t event_data = context->core_ctx.fred.event_data;

    switch (vec) {
    case x86_exceptions::DIVIDE_ERROR:
        div_by_zero_cpp_enter(context); return;
    case x86_exceptions::DEBUG:
        debug_cpp_enter(context); return;
    case x86_exceptions::BREAKPOINT:
        breakpoint_cpp_enter(context); return;
    case x86_exceptions::OVERFLOW:
        overflow_cpp_enter(context); return;
    case x86_exceptions::INVALID_OPCODE:
        invalid_opcode_cpp_enter(context); return;
    case x86_exceptions::DOUBLE_FAULT:
        double_fault_handler(context, context->core_ctx.fred.errcode); return;
    case x86_exceptions::INVALID_TSS:
        invalid_tss_handler(context, context->core_ctx.fred.errcode); return;
    case x86_exceptions::GENERAL_PROTECTION_FAULT:
        general_protection_handler(context, context->core_ctx.fred.errcode); return;
    case x86_exceptions::PAGE_FAULT:
        page_fault_handler(context, context->core_ctx.fred.errcode, (vaddr_t)event_data); return;
    case x86_exceptions::MACHINE_CHECK:
        machine_check_cpp_enter(context); return;
    case x86_exceptions::SIMD_FLOATING_POINT_EXCEPTION:
        simd_floating_point_cpp_enter(context); return;
    case x86_exceptions::VIRTUALIZATION_EXCEPTION:
        virtualization_cpp_enter(context); return;
    case x86_exceptions::CONTROL_PROTECTION_EXCEPTION:
        // #CP 在 IDT 侧未注册入口；FRED 下补齐路由，至少让用户态 #CP 留证，
        // 而不是落进 default 静默 eretu。
        Control_Protection_cpp_enter(context); return;
    default:
        break;
    }
}

void fred_common_enter(x64_standard_context_v2* context)
{
    // NMI 自锁存：已有一个停车者时，NMI 不再走门闩记账，直接快捷停车。
    // （FRED 的帧已经由硬件压好，这里省掉的是后续 handler 与门闩扫描。）
    if (context->core_ctx.fred.type == 2 && g_panic_park_latched)
        panic_nmi_park_fast();
    panic_gate();   // 公共门闩：已 panic 且本核不是赢家 → 原地停车
    switch (context->core_ctx.fred.type) {
    case 0:   // 外部中断
    {
        fred_vec_demux_hw_dispatch(context, context->core_ctx.fred.vec);
        return;
    }
    case 2:   // NMI
    {
        nmi_cpp_enter(context);
        return;
    }
    case 3:   // 异常
        fred_exceptions_router(context);
        return;
    case 4:   // 软中断
    {
        fred_vec_demux_soft_dispatch(context, context->core_ctx.fred.vec);
        return;
    }
    case 7:   // SYSCALL/SYSENTER
        // TODO: 用户态系统调用入口
        return;
    default:
        return;
    }
}

extern "C" void fred_user_cpp_enter(x64_standard_context_v2*context){
    fred_common_enter(context);
}
extern "C" void fred_supervisor_cpp_entry(x64_standard_context_v2*context){
    fred_common_enter(context);
}

// ── filt_frame: FRED → x64_standard_context_v2 ──
void filt_frame(x64_standard_context_v2* frame, x64_fred_context* raw)
{
    frame->rax = raw->rax;
    frame->rbx = raw->rbx;
    frame->rcx = raw->rcx;
    frame->rdx = raw->rdx;
    frame->rsi = raw->rsi;
    frame->rdi = raw->rdi;
    frame->r8 = raw->r8;
    frame->r9 = raw->r9;
    frame->r10 = raw->r10;
    frame->r11 = raw->r11;
    frame->r12 = raw->r12;
    frame->r13 = raw->r13;
    frame->r14 = raw->r14;
    frame->r15 = raw->r15;
    frame->rbp = raw->rbp;

    // FRED frame 的 RIP/CS/RFLAGS/RSP/SS 通过 fred_complex 复制到 core_ctx
    // 注意: fred_complex+8 与 iret_complex_context 布局兼容
    frame->core_ctx.fred = raw->fred;
}

// ── filt_frame: 带错误码 IDT → x64_standard_context_v2 ──
void filt_frame(x64_standard_context_v2* frame, x64_errcode_exception_frame* raw)
{
    frame->rax = raw->rax;
    frame->rbx = raw->rbx;
    frame->rcx = raw->rcx;
    frame->rdx = raw->rdx;
    frame->rsi = raw->rsi;
    frame->rdi = raw->rdi;
    frame->r8 = raw->r8;
    frame->r9 = raw->r9;
    frame->r10 = raw->r10;
    frame->r11 = raw->r11;
    frame->r12 = raw->r12;
    frame->r13 = raw->r13;
    frame->r14 = raw->r14;
    frame->r15 = raw->r15;
    frame->rbp = raw->rbp;

    // 将 raw 的 errcode + iret_context 映射到 core_ctx.idtctx
    frame->core_ctx.idtctx.num.errocode = raw->errcode;
    frame->core_ctx.idtctx.iret.rip    = raw->iret_context.rip;
    frame->core_ctx.idtctx.iret.cs     = raw->iret_context.cs;
    frame->core_ctx.idtctx.iret.rflags = raw->iret_context.rflags;
    frame->core_ctx.idtctx.iret.rsp    = raw->iret_context.rsp;
    frame->core_ctx.idtctx.iret.ss     = raw->iret_context.ss;
}


