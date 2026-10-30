#include "arch/x86_64/Interrupt_system/Interrupt.h"
#include "arch/x86_64/abi/msr_offsets_definitions.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/core_hardwares/lapic.h"
#include "log/printk.h"
#include "util/OS_utils.h"
#include "panic.h"
#include "arch/x86_64/abi/pt_regs.h"
#include "debug/kptrace.h"
#include "arch/x86_64/cpuid_intel.h"
#include "debug/wraith_probe.h"   // WRAITH 首爆取证：异常帧自证 + 留证环
#include "boot/panic_v2.h"        // panic_gate()：SMP panic 公共门闩
static void double_fault_handler(x64_standard_context_v2* frame,uint64_t errcode){
    panic_info_inshort inshort={
        .is_bug=1,
        .is_policy=0,
        .is_hw_fault=0,
        .is_mem_corruption=0,
        .is_escalated=0
    };
    panic_context::x64_context panic_context;
    panic_frame(frame,&panic_context);
    Panic::panic(default_panic_behaviors_flags,"kernel_context cause #DF(Double Fault)", &panic_context,&inshort,kurd_get_raw(KURD_t()));
}

static void page_fault_handler(x64_standard_context_v2* frame,uint64_t errcode,vaddr_t liner_addr){
    const uint64_t cs = IDT_CS(frame);
    const uint8_t  lo = (uint8_t)(cs & 0x3);
    if(lo == 0x3){
        // 用户态,根据错误码处理(可能是缺页异常)
        // TODO: 实现用户态缺页处理
    } else {
        // 内核态 panic；或 CS 低位【既非 0 也非 3】= 异常帧已被踩坏。
        // 原实现后者两个分支都不进 → 静默 iretq 回野帧（报告 w22：首爆 #PF 被吞的放大器）。
        // 现改为：先向中断黑匣子落证，再 panic（把「静默损坏」升级为「首爆即留证」）。
        wraith::log_exc_frame(lo == 0x0 ? "PF-kern" : "PF-CS-CLOBBERED",
                              frame, errcode, (uint64_t)liner_addr);
        panic_info_inshort inshort={
            .is_bug=1,
            .is_policy=0,
            .is_hw_fault=0,
            .is_mem_corruption=0,
            .is_escalated=0
        };
        panic_context::x64_context panic_context;
        panic_frame(frame,&panic_context);
        char* msg = (char*)(lo == 0x0
            ? "kernel_context cause #PF(Page Fault)"
            : "kernel_context cause #PF(Page Fault) [FRAME-CLOBBERED: cs&3 not 0/3]");
        Panic::panic(default_panic_behaviors_flags, msg,
            &panic_context,&inshort,kurd_get_raw(KURD_t()));
    }
}

static void general_protection_handler(x64_standard_context_v2* frame,uint64_t errcode){
    const uint64_t cs = IDT_CS(frame);
    const uint8_t  lo = (uint8_t)(cs & 0x3);
    if(lo == 0x3){
        // 用户态,根据错误码处理
        // TODO: 实现用户态 GPF 处理
    } else {
        // 内核态 panic；或 CS 低位非 0/3（帧被踩）。同 #PF：先落证再 panic。
        // 报告 w22：#GP e=9d50 是「iretq 装野 CS」的次生伤——把次生现场也留证。
        wraith::log_exc_frame(lo == 0x0 ? "GP-kern" : "GP-CS-CLOBBERED",
                              frame, errcode, 0);
        panic_info_inshort inshort={
            .is_bug=1,
            .is_policy=0,
            .is_hw_fault=0,
            .is_mem_corruption=0,
            .is_escalated=0
        };
        panic_context::x64_context panic_context;
        panic_frame(frame,&panic_context);
        char* msg = (char*)(lo == 0x0
            ? "kernel_context cause #GP(General Protection)"
            : "kernel_context cause #GP(General Protection) [FRAME-CLOBBERED: cs&3 not 0/3]");
        Panic::panic(default_panic_behaviors_flags, msg,
            &panic_context,&inshort,kurd_get_raw(KURD_t()));
    }
}

static void invalid_tss_handler(x64_standard_context_v2* frame,uint64_t errcode){
    const uint64_t cs = IDT_CS(frame);
    const uint8_t  lo = (uint8_t)(cs & 0x3);
    if(lo == 0x3){
        // 用户态,根据错误码处理
        // TODO: 实现用户态 Invalid TSS 处理
    } else {
        // 内核态 panic；或 CS 低位非 0/3（帧被踩）。先落证再 panic。
        wraith::log_exc_frame(lo == 0x0 ? "TS-kern" : "TS-CS-CLOBBERED",
                              frame, errcode, 0);
        pr_fatal("[PANIC] Invalid TSS (#TS), errcode: %llu\n", (unsigned long long)errcode);
        panic_info_inshort inshort={
            .is_bug=1,
            .is_policy=0,
            .is_hw_fault=0,
            .is_mem_corruption=0,
            .is_escalated=0
        };
        panic_context::x64_context panic_context;
        panic_frame(frame,&panic_context);
        Panic::panic(default_panic_behaviors_flags,"kernel_context cause #TS(Invalid TSS)", &panic_context,&inshort,kurd_get_raw(KURD_t()));
    }
}

void div_by_zero_cpp_enter(x64_standard_context_v2 *frame)
{
    if((IDT_CS(frame) & 0x3) == 0x3){
        // 用户态，根据
    }else if((IDT_CS(frame) & 0x3) == 0x0){
        // 内核态,panic
        panic_context::x64_context panic_context;
        panic_frame(frame,&panic_context);
        panic_info_inshort inshort={
            .is_bug=1,
            .is_policy=0,
            .is_hw_fault=0,
            .is_mem_corruption=0,
            .is_escalated=0
        };
        Panic::panic(default_panic_behaviors_flags,"kernel_context cause #DE", &panic_context,&inshort,kurd_get_raw(KURD_t()));
    }
}

void debug_cpp_enter(x64_standard_context_v2 *frame)
{
    
}

void nmi_cpp_enter(x64_standard_context_v2 *frame)
{
    pr_info("NMI listening\n");
}

void breakpoint_cpp_enter(x64_standard_context_v2 *frame)
{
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
    if((IDT_CS(frame) & 0x3) == 0x3){
        // 用户态，根据
    } else if((IDT_CS(frame) & 0x3) == 0x0){
        // 内核态, panic
        panic_info_inshort inshort={
            .is_bug=1,
            .is_policy=0,
            .is_hw_fault=0,
            .is_mem_corruption=0,
            .is_escalated=0
        };
        panic_context::x64_context panic_context;
        panic_frame(frame,&panic_context);
        Panic::panic(default_panic_behaviors_flags,"kernel_context cause #OF(Overflow)", &panic_context,&inshort,kurd_get_raw(KURD_t()));
    }
}

void invalid_opcode_cpp_enter(x64_standard_context_v2 *frame)
{
    if((IDT_CS(frame) & 0x3) == 0x3){
        // 用户态，根据
    } else if((IDT_CS(frame) & 0x3) == 0x0){
        panic_info_inshort inshort={
            .is_bug=1,
            .is_policy=0,
            .is_hw_fault=0,
            .is_mem_corruption=0,
            .is_escalated=0
        };
        // 内核态, panic
        panic_context::x64_context panic_context;
        panic_frame(frame,&panic_context);
        Panic::panic(default_panic_behaviors_flags,"kernel_context cause #UD(Invalid Opcode)", &panic_context,&inshort,kurd_get_raw(KURD_t()));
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
    (void)frame;
}

void machine_check_cpp_enter(x64_standard_context_v2 *frame)
{
    if((IDT_CS(frame) & 0x3) == 0x3){
        // 用户态，根据
    } else if((IDT_CS(frame) & 0x3) == 0x0){
        // 内核态, panic
        panic_info_inshort inshort={
            .is_bug=0,
            .is_policy=0,
            .is_hw_fault=0,
            .is_mem_corruption=1,
            .is_escalated=0
        };
        panic_context::x64_context panic_context;
        panic_frame(frame,&panic_context);
        Panic::panic(default_panic_behaviors_flags,"kernel_context cause #MC(Machine Check)", &panic_context,&inshort,kurd_get_raw(KURD_t()));
    }
}

void simd_floating_point_cpp_enter(x64_standard_context_v2 *frame)
{
    if((IDT_CS(frame) & 0x3) == 0x3){
        // 用户态，根据
    } else if((IDT_CS(frame) & 0x3) == 0x0){
        panic_info_inshort inshort={
            .is_bug=0,
            .is_policy=0,
            .is_hw_fault=0,
            .is_mem_corruption=1,
            .is_escalated=0
        };
        // 内核态, panic
        panic_context::x64_context panic_context;
        panic_frame(frame,&panic_context);
        Panic::panic(default_panic_behaviors_flags,"kernel_context cause #XM(SIMD Floating Point)", &panic_context,&inshort,kurd_get_raw(KURD_t()));
    }
}

void virtualization_cpp_enter(x64_standard_context_v2 *frame)
{
}

void Control_Protection_cpp_enter(x64_standard_context_v2 *frame)
{
}

void asm_panic_cpp_enter(x64_standard_context_v2 *frame)
{
    panic_info_inshort inshort={
            .is_bug=0,
            .is_policy=1,
            .is_hw_fault=0,
            .is_mem_corruption=0,
            .is_escalated=0
        };
    panic_context::x64_context panic_context;
    panic_frame(frame,&panic_context);
    Panic::panic(default_panic_behaviors_flags,"[ASM PANIC]",&panic_context,&inshort,frame->rax);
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
    default:
        break;
    }
}

void fred_common_enter(x64_standard_context_v2* context)
{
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


