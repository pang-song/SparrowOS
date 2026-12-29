#pragma once
#include "abi/base_types.h"

// ════════════════════════════════════════════════════════════════
// main_phyaddr_access_window — 主窗口直映射访问（完全信任 / 高性能扁平旁路）
//
// 语义：与 Linux 直映射 __va() 同级——地址必须在主窗口 [0, dram_top) 内
//       （窗口 pbase=0 归一化），不做任何边界检查、无兜底，直接
//       `main_window_vbase + addr` 解引用。违规使用（addr ≥ dram_top、
//       窗口未就绪 main_window_vbase=0）即访问非法地址。
// 前提：main_window_vbase 在窗口建立时由 PhyAddrAccessor::Init 设置
//       （= vbase - pbase；当前窗口 pbase=0，即窗口 vbase）。
// 非 volatile 原生指针访问：语义与普通 RAM 相同、无 READ_ONCE 屏障，
//       跨 flus/invlpg 的序由调用方自行保证（需屏障的页表场景请配合
//       带 memory clobber 的 asm 或改用 volatile 指针）。
// 窗口外 / 不确定的地址 → 一律走 memory/phyaddr_accessor.h 安全层。
// ════════════════════════════════════════════════════════════════

extern u64 main_window_vbase;

// 物理地址 → 主窗口内虚拟地址（纯 add，无检查；完全信任 addr < dram_top）
// 也可用于基址提升：把数组基址算一次，随后以 (T*)PHYACC_VA(base) 数组遍历，
// 循环内不再每次重算主窗口基址。
#define PHYACC_VA(addr) (main_window_vbase + (u64)(addr))

#define PHYACC_READU8(addr)  (*(u8*)(PHYACC_VA(addr)))
#define PHYACC_READU16(addr) (*(u16*)(PHYACC_VA(addr)))
#define PHYACC_READU32(addr) (*(u32*)(PHYACC_VA(addr)))
#define PHYACC_READU64(addr) (*(u64*)(PHYACC_VA(addr)))

#define PHYACC_WRITEU8(addr, val)  (*(u8*)(PHYACC_VA(addr)) = (u8)(val))
#define PHYACC_WRITEU16(addr, val) (*(u16*)(PHYACC_VA(addr)) = (u16)(val))
#define PHYACC_WRITEU32(addr, val) (*(u32*)(PHYACC_VA(addr)) = (u32)(val))
#define PHYACC_WRITEU64(addr, val) (*(u64*)(PHYACC_VA(addr)) = (u64)(val))
