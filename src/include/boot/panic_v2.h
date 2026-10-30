#pragma once
#include <stdint.h>

// ════════════════════════════════════════════════════════════════
// panic_v2 — kernel.elf 侧 panic 早初始化 + 发动（MVP）
//
// 时间线（见 Docs/abi/page_table_switch.drawio E4 注记）：
//   · panic_v2_prepare 在 _kernel_Init 里、lidt [global_idtr] **之前**调用；
//     此刻 IDTR 仍指向 init 的 bsp_init_idtr，失败走 init_fatal（init 屏幕/串口）。
//   · lidt 之后 kernel panic 才归 kernel 管；panic_v2 是真正的"跳出 kernel"入口：
//     填 bbs 遗言 → 从 bbs 取 panic_table 根/入口 → jmp 低半恒等蹦床 →
//     蹦床清 PGE / mov cr3 / jmp panic.elf 入口。
//
// MVP 边界：
//   · 不选举（winner = caller）；
//   · 不读 kernel 高半（切表后 panic.elf 只认低半恒等窗 + 64TB 自身映像）；
//   · 打印只走 COM1（端口号来自 bbs->COM1_port_addr，见 abi/panic_v2.h）。
// ════════════════════════════════════════════════════════════════

// 信息包 v2 magic（与 info_fill.cpp / info_pkg_link.cpp 同一常量）
constexpr uint64_t INFO_PKG_V2_MAGIC = 0x494E494B524E4C48ULL;   // "INIKRNLH"

// 早初始化：pkg = kernel 世界页表下的信息包 VA；window_vbase = kernel 世界
// 物理访问窗口基址（_kernel_Init 的 arg1）。失败 → init_fatal::halt。
extern "C" void panic_v2_prepare(void* pkg, uint64_t window_vbase);

// 发动：fmt + ... 经 klog::vprintkv2 格式化进 bbs->will（512 字节含 NUL，
// 超限自动截断、保证 NUL 结尾），写 whistle 方 x2apic id，然后跳 panic.elf。
// 永不返回。
// 转换符与 init_printk 一致（%c %s %d %i %u %o %x %X %b %p %% + flags/width/
// precision/length，不支持浮点）；%b 是本内核 formatter 的扩展，printf format
// 属性可能对其报 -Wformat 警告——用不用自己权衡。
extern "C" [[noreturn]] void panic_v2(const char* fmt, ...)
    __attribute__((format(printf, 1, 2)));
