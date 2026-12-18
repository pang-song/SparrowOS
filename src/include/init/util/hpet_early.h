#pragma once
#include "memory/memory_base.h"   // phyaddr_t / vaddr_t

// ── init.elf 摸黑时基（参考 kernel 侧 HPET_driver / time.cpp）──
//
// v4 拆成两步（D6 已结案：MMIO 不在 DRAM 窗口内，init 认领页表后自映射）：
//   1. init_hpet_discover_pa()：XSDT（Phase 1a 已定格进全局 g_init_xsdt_pbase，
//      经窗口访问）→ 签名 "HPET" → Base_Address（PA，0 = 无 HPET）；
//   2. init_main 把该 PA 按 UC 映射进 P1 活动区，再调 init_hpet_early(va)：
//      照 HPET_driver::Init 时序启主计数器。va==0 → 静默返回。
//
// 成功：now_ts_us() 返回自使能以来的微秒数。
// 失败：XSDT 缺失 / 无 HPET 表 / counter_clk_period==0 → 【静默失败】，
//       now_ts_us() 恒返回 0。
phyaddr_t init_hpet_discover_pa();
void init_hpet_early(vaddr_t regs_va);

// init_hpet_early() 是否已经跑过（无论成败）。init_time 的 TSC 探测靠它区分
// 「HPET 还没初始化」与「HPET 确实不可用」：boot_salt 早于 HPET，此时不能把
// 校准失败（now_ts_us()==0）钉死成终局结论。
extern bool g_init_hpet_settled;

// 最近一次 init_hpet_discover_pa() 的解析结果（0 = 无 HPET 表 / XSDT 缺失）。
// Phase 4 交接给 panic.elf 的 bbs->hpet_mmio_pa 就是它：同一次解析，不重爬
// XSDT —— init 和 panic 对"哪颗 HPET"必须没有第二种答案。
extern phyaddr_t g_init_hpet_pa;
