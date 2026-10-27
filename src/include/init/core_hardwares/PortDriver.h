#pragma once
#include <stdint.h>

// ── init.elf 串口面（裁决 C：uart_base_port 是权威值）─────────────────────
//
// g_uart_base_port：串口寄存器基址，**由 loader 包字段 BootInfoHeader_v2::
// uart_base_port 定格**（固件可设置，故它是唯一权威，不再写死 COM1）。
//   · 定格时机：init_main 拿到包后、第一次串口输出之前（见 init_init.cpp）；
//   · 取值规则（裁决 C）：字段 <= 0xFFFF → 合法基址；>= 0x10000 → 本机无串口。
//     字段 0 一并按"无串口"处理（与"全局 0 = 无串口"哨兵一致；PC 上不存在
//     合法 UART@0，宁可不写也绝不去轮询不存在端口的 LSR 位）。
//   · == 0 时**所有**串口路径必须 no-op（uart_write / serial_init_stage1 /
//     init_fatal 的 halt 打印都已按此改造）；日志只剩 ringlog + 屏幕。
//
// 定义在 init_fatal.cpp（该 TU 同时链进 init.elf / kernel.elf）：
//   · init.elf  ：init_main 按 loader 包字段定格；
//   · kernel.elf：exec_env_prepare 认领 "uart_base scalar" 资产后写入。
// 默认值 0 = 无串口：任何一侧尚未落账时都绝不轮询未知端口。
extern uint32_t g_uart_base_port;

extern "C" void serial_init_stage1();
extern "C" void uart_write(const char* buf, uint64_t len);
