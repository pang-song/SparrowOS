#pragma once
#include "abi/base_types.h"

/*
 * 向量号布局：
 *   0–31    — x86_exceptions            CPU 异常（架构固定）
 *   32–224  — [free pool]               alloc_vec 自由分配
 *   225–227 — x86_softinterrupt_abi     软中断（int N，不返回，UD2 sentinel）
 *   228–249 — [free pool]               空档
 *   250–251 — return_ipi_vec            系统 IPI（tokens，返回型）
 *   252–254 — runaway_ipi_vec           系统 IPI（soft 风格，不返回型）
 *   255     — SUPRIOUS_INTERRUPT        软中断（虚假中断检测）
 *
 * 约束：软中断、系统 IPI、硬件中断三组向量两两不可相交。
 */
namespace x86_exceptions{
    static constexpr u8 DIVIDE_ERROR = 0;
    static constexpr u8 DEBUG = 1;
    static constexpr u8 NMI = 2;
    static constexpr u8 BREAKPOINT = 3;
    static constexpr u8 OVERFLOW = 4;
    static constexpr u8 BOUND_RANGE_EXCEEDED = 5;
    static constexpr u8 INVALID_OPCODE = 6;
    static constexpr u8 DEVICE_NOT_AVAILABLE = 7;
    static constexpr u8 DOUBLE_FAULT = 8;
    static constexpr u8 COPROCESSOR_SEGMENT_OVERRUN = 9;
    static constexpr u8 INVALID_TSS = 10;
    static constexpr u8 SEGMENT_NOT_PRESENT = 11;
    static constexpr u8 STACK_SEGMENT_FAULT = 12;
    static constexpr u8 GENERAL_PROTECTION_FAULT = 13;
    static constexpr u8 PAGE_FAULT = 14;
    static constexpr u8 X87_FPU_ERROR = 16;
    static constexpr u8 ALIGNMENT_CHECK = 17;
    static constexpr u8 MACHINE_CHECK = 18;
    static constexpr u8 SIMD_FLOATING_POINT_EXCEPTION = 19;
    static constexpr u8 VIRTUALIZATION_EXCEPTION = 20;
    static constexpr u8 CONTROL_PROTECTION_EXCEPTION = 21;
};
// fred/idt 时代都兼容的 ABI
namespace x86_softinterrupt_abi{
    static constexpr u8 ASM_PANIC = 225;        // int 225 — 内核恐慌
    static constexpr u8 KTHREAD_CALL = 226;     // int 226 — 内核线程交出执行流
    static constexpr u8 USER_ABI_ENTER = 227;   // int 227 — 用户态入口
            // int 255 — 虚假中断
    // IDT 下 255 完全占用；FRED 下硬件中断不混淆 type=2，255 仍可用于虚假中断检测
};
// IPI（soft_interrupt_functions 风格，不返回）
namespace ipi_vecs{
    static constexpr u8 IPI_RUNAWAY = 254;
    static constexpr u8 IPI_RETURNABLE  = 253;
    static constexpr u8 IPI_HALT    = 252;
    static constexpr u8 IPI_RESCHED    = 251;
};
static constexpr u8 SUPRIOUS_INTERRUPT = 255;  
