// ════════════════════════════════════════════════════════════════
// panic_frame.cpp — 老 panic.cpp 拆掉之后，只剩两件「被 panic 世界借用」的东西：
//
//   1. kernel_state GlobalKernelStatus —— 内核启动状态机。它不是 panic 私有状态：
//      kinit / mem_init / exec_env_prepare / basic_init 是赋值方，i8042 与
//      phyaddr_accessor 是读者。panic 只把它当「叙事材料」抄进遗言的
//      final_state，胜负判定归 g_panic_owner（见 boot/panic_v2.cpp）。
//   2. panic_frame() —— 现场捕获：把异常帧归一化成 panic_context::x64_context。
//      只有 boot/panic_v2.cpp 的两处槽填充调用它。
//
// 真正的 panic 已经全部搬到 boot/panic_v2.cpp（选举 + 槽 + 跳 panic.elf）；
// 这里不再有 Panic 类、遗言结构和 dumpregisters —— 那些都随老 TU 一起删了。
// ════════════════════════════════════════════════════════════════
#include "abi/base_types.h"
#include "panic.h"
#include "arch/x86_64/abi/msr_offsets_definitions.h"   // msr::syscall::IA32_KERNEL_GS_BASE
#include "arch/x86_64/cpuid_intel.h"                   // rdmsr()

// 内核启动状态机（不是 panic 私有状态，见文件头注释）
kernel_state GlobalKernelStatus;

// ── 工具宏：统一提取 IDT 框架的 CS ──
// 在 x64_standard_context_v2 中, IDT 事件递送的 iret 帧通过 core_ctx.idtctx.iret 访问
void panic_frame(x64_standard_context_v2* frame, panic_context::x64_context* panic_frame)
{
    // 直接从标准上下文中复制已有寄存器值
    panic_frame->rax = frame->rax;
    panic_frame->rbx = frame->rbx;
    panic_frame->rcx = frame->rcx;
    panic_frame->rdx = frame->rdx;
    panic_frame->rsi = frame->rsi;
    panic_frame->rdi = frame->rdi;
    panic_frame->r8 = frame->r8;
    panic_frame->r9 = frame->r9;
    panic_frame->r10 = frame->r10;
    panic_frame->r11 = frame->r11;
    panic_frame->r12 = frame->r12;
    panic_frame->r13 = frame->r13;
    panic_frame->r14 = frame->r14;
    panic_frame->r15 = frame->r15;
    panic_frame->rbp = frame->rbp;
    panic_frame->rip = IDT_RIP(frame);
    panic_frame->cs = static_cast<u16>(IDT_CS(frame));
    panic_frame->rflags = IDT_RFLAGS(frame);
    panic_frame->rsp = IDT_RSP(frame);
    panic_frame->ss = static_cast<u16>(IDT_SS(frame));

    // 使用内联汇编获取其他寄存器值
    u16 ds_val, es_val, fs_val, gs_val;
    u64 cr0_val, cr2_val, cr3_val, cr4_val, efer_val;
    u64 fs_base_val, gs_base_val;

    asm volatile("movw %%ds, %0" : "=r"(ds_val));
    asm volatile("movw %%es, %0" : "=r"(es_val));
    asm volatile("movw %%fs, %0" : "=r"(fs_val));
    asm volatile("movw %%gs, %0" : "=r"(gs_val));

    asm volatile("mov %%cr0, %0" : "=r"(cr0_val));
    asm volatile("mov %%cr2, %0" : "=r"(cr2_val));
    asm volatile("mov %%cr3, %0" : "=r"(cr3_val));
    asm volatile("mov %%cr4, %0" : "=r"(cr4_val));

    // 读取EFER MSR
    efer_val = rdmsr(0xC0000080); // IA32_EFER

    // 读取FS/GS基址
    fs_base_val = rdmsr(0xC0000100); // IA32_FS_BASE
    gs_base_val = rdmsr(0xC0000101); // IA32_GS_BASE

    // 获取GDTR和IDTR
    asm volatile("sgdt %0" : "=m"(panic_frame->gdtr));
    asm volatile("sidt %0" : "=m"(panic_frame->idtr));

    // 设置获取的值
    panic_frame->ds = ds_val;
    panic_frame->es = es_val;
    panic_frame->fs = fs_val;
    panic_frame->gs = gs_val;
    panic_frame->cr0 = cr0_val;
    panic_frame->cr2 = cr2_val;
    panic_frame->cr3 = cr3_val;
    panic_frame->cr4 = cr4_val;
    panic_frame->IA32_EFER = efer_val;
    panic_frame->fs_base = fs_base_val;
    panic_frame->gs_base = gs_base_val;
    panic_frame->gs_kernel_base=rdmsr(msr::syscall::IA32_KERNEL_GS_BASE);
}
