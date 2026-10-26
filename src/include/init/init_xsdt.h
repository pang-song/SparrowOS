#pragma once
#include "memory/memory_base.h"   // phyaddr_t

// ── init.elf 摸黑期打捞到的 XSDT 物理基址（0 = ACPI 2.0 不存在）──
//
// 只在 init_io_and_mmu 的摸黑段，由 XSDT_prase() 解析一次：
//   · v4 非恒等映射后，gST → RSDP → XSDT 的每一步都要经 init 世界窗口换算；
//     把结果在"窗口仍有效"的时刻（当前是全物理恒等映射，v4 是 loader 交付的
//     init_tmp_table 窗口）定格成 PA，后续消费者只读 PA，不再重复爬表。
//   · 消费者：init_hpet_early（摸黑时基）、phase 3b（HPET MMIO 生产 +
//     xsdt_pbase 标量资产）、arch_info.XSDT_base（随包穿越给 kernel）。
//   · 这是对「阶段上下文消除文件级全局」纪律的一次显式例外：XSDT 是 boot 期
//     单次解析、跨阶段只读的物理事实，不属于任何单一 phase 的产物。
extern phyaddr_t g_init_xsdt_pbase;
