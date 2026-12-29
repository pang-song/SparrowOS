#pragma once
#include "abi/base_types.h"
#define IDT_CS(frame)   ((frame)->core_ctx.idtctx.iret.cs)
#define IDT_RIP(frame)  ((frame)->core_ctx.idtctx.iret.rip)
#define IDT_RFLAGS(frame) ((frame)->core_ctx.idtctx.iret.rflags)
#define IDT_RSP(frame)  ((frame)->core_ctx.idtctx.iret.rsp)
#define IDT_SS(frame)   ((frame)->core_ctx.idtctx.iret.ss)
/**
 * 几个关于magic的abi规范：
 * 1. self_specify_magic的高32位为0时标记无错误码的中断上下文，低32位标记向量号
 * 2.interrupt_context_specify_magic，设计意图是在rbp中rbp+8的是非法地址，
 * 但是是特定魔数，由此可以保证是那两种类型中断栈结构，由此又可以回溯
 * 为了兼容五级分页规定[56:63]为0x80,[0:55]是自由安排
 */
struct iret_complex_context{
    u64 rip;
    u64 cs;
    u64 rflags;
    u64 rsp;    // 长模式强制无条件压入
    u64 ss;     // 长模式强制无条件压入
};
struct idt_core_ctx{
    union{
        u64 vec;
        u64 errocode;
        u64 no_errcode_exception_shim;
    }num;
    iret_complex_context iret;
    u64 reserved[2];
};
struct fred_complex{
    u64 errcode:16;
    u64 reserved1:48;
    u64 rip;
    u64 cs:16;
    u64 stack_level:2;
    u64 WFE:1;
    u64 reserved2:45;
    u64 rflags;
    u64 rsp;
    u64 ss:16;
    u64 STB:1;
    u64 SYS:1;
    u64 NMI:1;
    u64 reserved3:13;
    u64 vec:8;
    u64 reserved4:8;
    u64 type:4;
    u64 reserved5:4;
    u64 NEC:1;
    u64 Long:1;
    u64 nested_event:1;
    u64 reserved6:1;
    u64 instruction_length:4;
    u64 event_data;
    u64 reserved7;
};
static_assert(sizeof(fred_complex)==64,"fred_complex must size in 64byte");
namespace panic_context {
    struct GDTR
{
    u16 limit;
    u64 base;
}__attribute__((packed));
struct IDTR
{
    u16 limit;
    u64 base;
}__attribute__((packed));  
struct panic_error_specific_t{
    u32 hardware_errorcode;
    u8 interrupt_vec_num;
    u8 is_hadware_interrupt:1;//非policy中断都有上下文，但是
};    
struct x64_context {
    u64 rax;
    u64 rbx;
    u64 rcx;
    u64 rdx;
    u64 rsp;   
    u64 rbp;
    u64 rsi;
    u64 rdi;
    u64 r8;
    u64 r9;
    u64 r10;
    u64 r11;
    u64 r12;
    u64 r13;
    u64 r14;
    u64 r15;
    u64 rflags;
    u64 rip;
    GDTR gdtr;
    IDTR idtr;
    u64 IA32_EFER;
    u64 cr4;
    u64 cr3;
    u64 cr2;
    u64 cr0;
    u64 fs_base;
    u64 gs_base;
    u64 gs_kernel_base;
    u16 gs;         // ...
    u16 fs;
    u16 ss;
    u16 ds;
    u16 es;
    u16 cs;
};
}
struct x64_standard_context_v2{
    u64 rax;
    u64 rbx;
    u64 rcx;
    u64 rdx;
    u64 rsi;
    u64 rdi;
    u64 r8;
    u64 r9;
    u64 r10;
    u64 r11;
    u64 r12;
    u64 r13;
    u64 r14;
    u64 r15;
    u64 rbp;
    union {
        fred_complex fred;
        idt_core_ctx idtctx;
    }core_ctx;
};
struct x64_errcode_exception_frame {
    u64 rax;
    u64 rbx;
    u64 rcx;
    u64 rdx;
    u64 rsi;
    u64 rdi;
    u64 r8;
    u64 r9;
    u64 r10;
    u64 r11;
    u64 r12;
    u64 r13;
    u64 r14;
    u64 r15;
    u64 rbp;
    u64 errcode;
    iret_complex_context iret_context;
};
struct x64_fred_context{
    u64 rax;
    u64 rbx;
    u64 rcx;
    u64 rdx;
    u64 rsi;
    u64 rdi;
    u64 r8;
    u64 r9;
    u64 r10;
    u64 r11;
    u64 r12;
    u64 r13;
    u64 r14;
    u64 r15;
    u64 rbp;
    fred_complex fred;
};
void filt_frame(x64_standard_context_v2*frame,x64_errcode_exception_frame*raw);
void filt_frame(x64_standard_context_v2*frame,x64_fred_context*raw);
