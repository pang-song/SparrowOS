#pragma once
#include "abi/base_types.h"
namespace AP_Init_error_observing_protocol{ 
    struct realmode_final_stack_frame {
    u16 magic;      // 最后入栈
    u16 cr0;
    u16 gs;         // ...
    u16 fs;
    u16 ss;
    u16 ds;
    u16 es;
    u16 di;         // 这些是pushad保存的
    u16 si;
    u16 bp;
    u16 sp;         // 这是pushad前的栈顶
    u16 dx;
    u16 cx;
    u16 bx;
    u16 ax;
    u16 cs;         // CPU自动保存
    u16 ip;
    u32 eflags;
};
struct pemode_final_stack_frame {
    u32 magic;      // 最后入栈
    u32 IA32_EFER;
    u32 cr4;
    u32 cr3;
    u32 cr2;
    u32 cr0;
    u32 gs;         // ...
    u32 fs;
    u32 ss;
    u32 ds;
    u32 es;
    u32 edi;       // pushad保存
    u32 esi;
    u32 ebp;
    u32 esp;       // 这是pushad前的esp
    u32 edx;
    u32 ecx;
    u32 ebx;
    u32 eax;
    u32 cs;        // CPU自动保存
    u32 eip;
    u32 eflags;
};
struct pemode_final_stack_frame_with_errcode{ 
    u32 magic;      // 最后入栈
    u32 IA32_EFER;
    u32 cr4;
    u32 cr3;
    u32 cr2;
    u32 cr0;
    u32 gs;         // ...
    u32 fs;
    u32 ss;
    u32 ds;
    u32 es;
    u32 edi;       // pushad保存
    u32 esi;
    u32 ebp;
    u32 esp;       // 这是pushad前的esp
    u32 edx;
    u32 ecx;
    u32 ebx;
    u32 eax;
    u32 errcode;
    u32 cs;        // CPU自动保存
    u32 eip;
    u32 eflags;
};
struct longmode_final_stack_frame {
    u64 magic;      // 最后入栈
    u64 IA32_EFER;
    u64 gs;         // ...
    u64 fs;
    u64 ss;
    u64 ds;
    u64 es;
    u64 cr4;
    u64 cr3;
    u64 cr2;
    u64 cr0;
    u64 r15;        // 通用寄存器
    u64 r14;
    u64 r13;
    u64 r12;
    u64 r11;
    u64 r10;
    u64 r9;
    u64 r8;
    u64 rdi;
    u64 rsi;
    u64 rbp;
    u64 rdx;
    u64 rcx;
    u64 rbx;
    u64 rax;
    u64 cs;        // CPU自动保存
    u64 rip;
    u64 rflags;
};
struct longmode_final_stack_frame_with_errcode{ 
    u64 magic;      // 最后入栈
    u64 IA32_EFER;
    u64 gs;         // ...
    u64 fs;
    u64 ss;
    u64 ds;
    u64 es;
    u64 cr4;
    u64 cr3;
    u64 cr2;
    u64 cr0;
    u64 r15;        // 通用寄存器
    u64 r14;
    u64 r13;
    u64 r12;
    u64 r11;
    u64 r10;
    u64 r9;
    u64 r8;
    u64 rdi;
    u64 rsi;
    u64 rbp;
    u64 rdx;
    u64 rcx;
    u64 rbx;
    u64 rax;
    u64 errcode;
    u64 cs;        // CPU自动保存
    u64 rip;
    u64 rflags;
};
constexpr u16 realmode_magic=0x15;
constexpr u32 PE_FINAL_STACK_NO_ERRCODE_TOP_MAGIC=0x11;
constexpr u32 PE_FINAL_STACK_WITH_ERRCODE_TOP_MAGIC=0x12;
constexpr u64 LONG_FINAL_STACK_NO_ERRCODE_TOP_MAGIC=0x13;
constexpr u64 LONG_FINAL_STACK_WITH_ERRCODE_TOP_MAGIC=0x14;
}
struct check_point{//不论长模式/保护模式/实模式都使用这个检查点结构
    u32 success_word;//ap和bsp约定成功的标志，不同的ap设计上此值必须不同，且必须不能为0，0xFFFFFFFF,推荐同一个ap不同检查点也不要只使用一个值
    u8 failure_flags;//[0]位标志是否失败，[1]标志是否触发异常，
    u8 failure_caused_excption_num;//触发异常的vector
    u16 failure_final_stack_top;//在停机前的栈顶
    u16 check_point_id;
    u16 reserved[3];
};
extern "C" check_point realmode_enter_checkpoint;
extern "C" check_point pemode_enter_checkpoint;
extern "C" char AP_realmode_start;
extern "C" u32 assigned_processor_id;
extern  check_point longmode_enter_checkpoint;
extern  check_point init_finish_checkpoint;

