#pragma once

#include "abi/base_types.h"

namespace Interrupt_context {
constexpr u64 interrupt_context_specify_no_magic = 0x8000000000000000;
constexpr u64 interrupt_context_specify_magic = 0x8000000000000001;

struct x64_context_no_errcode {
    u64 self_specify_magic;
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
    u64 interrupt_context_specify_magic;
    u64 rip;
    u64 cs;
    u64 rflags;
    u64 rsp;
    u64 ss;
};

struct x64_context {
    u64 self_specify_magic;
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
    u64 interrupt_context_specify_magic;
    u64 errcode;
    u64 rip;
    u64 cs;
    u64 rflags;
    u64 rsp;
    u64 ss;
};
}

struct x64_Interrupt_saved_context_no_errcode {
    u64 self_specify_magic;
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
    u64 interrupt_context_specify_magic;
    u64 rip;
    u64 cs;
    u64 rflags;
    u64 rsp;
    u64 ss;
};

struct x64_Interrupt_saved_context {
    u64 self_specify_magic;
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
    u64 interrupt_context_specify_magic;
    u64 errcode;
    u64 rip;
    u64 cs;
    u64 rflags;
    u64 rsp;
    u64 ss;
};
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
    panic_error_specific_t specific;
    u16 gs;         // ...
    u16 fs;
    u16 ss;
    u16 ds;
    u16 es;
    u16 cs;
};
}
