#pragma once
#include <stdint.h>

// ════════════════════════════════════════════════════════════════
// serial_port — 三端共用的 16550 轮询串口驱动
//
// 为什么是一个独立模块：
//   init.elf 的启动日志、kernel.elf 的启动期日志（含异常入口汇编里的 #WF# 记号）、
//   panic.elf 的遗言打印，走的是同一颗 UART 的同一套寄存器时序。三端各写一份 =
//   三份时序/超时/FIFO 细节迟早在某个 qemu 版本上分叉。故：以 kernel.elf 的既有
//   实现（原 x86_arch/PortDriver.cpp 的 serial_init_stage1 + polling_*）为准抽出
//   本模块，另两端复用同一份代码。
//
// 模块边界（刻意地窄）：
//   · 只做 16550 兼容 UART 的【端口编程 + 轮询发送】；不碰调度、不碰日志环、
//     不做格式化（%x / %lu 之类留在各世界的 printk 面层）；
//   · 不 include 任何 libc 头（inb/outb 用内联汇编自带），freestanding 直接可用，
//     panic.elf 这种没有运行时的世界也能链；
//   · 全部状态只有一个全局标量 g_uart_base_port；
//   · 0 = 无串口：所有入口一律 no-op，绝不对未知端口做 I/O（连 LSR 都不读）。
//
// 谁写基址（三端都走 serial_set_base_port 的同一套校验）：
//   · init.elf  ：init_main 拿 loader 包字段 BootInfoHeader_v2::uart_base_port
//   · kernel.elf：exec_env_prepare 认领 init 交接的 "uart_base scalar" 资产
//   · panic.elf ：panic_main 从 bbs->COM1_port_addr（loader 包字段的交接值）
//
// 构建：CMake OBJECT 库 serial_module，同时注入 kernel.elf / init.elf / panic.elf
//       （宪法 §1.3：每个子系统一个 OBJECT 库）。
// ════════════════════════════════════════════════════════════════

extern "C" {

/// 串口寄存器基址。0 = 无串口（默认值：任一端尚未落账时绝不 I/O）。
/// ⚠ kernel 异常入口汇编按【裸符号名】直接读它的低 16 位当 I/O 端口
///   （src/arch/x86_64/Interrupts/Sysdef_exception_entries.asm），勿改名/改类型。
extern uint32_t g_uart_base_port;

/// 定格基址：0 或 1..0xFFFF 合法；其余一律按"无串口"处理（fail-safe）。
void serial_set_base_port(uint32_t port);

/// 把 UART 编成 115200 8N1、FIFO 开、轮询发送（关中断）。
/// 基址 == 0 时直接返回，不碰任何端口。
void serial_port_init();

/// 轮询发送一个字符：等 LSR.THRE 后写 THR。基址 == 0 时 no-op。
void polling_putc(char c);

/// 轮询发送 len 字节（遇 '\0' 跳过）。基址 == 0 时整段 no-op。
void polling_puts(const char* str, uint64_t len);

}
