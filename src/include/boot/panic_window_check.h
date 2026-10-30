#pragma once

// panic 已知世界的地址空间验收（boot 期一次性自检，只读、不 halt）。
//
// 验什么：
//   1) kernel.elf 的高半页表（gKernelSpace）里，抽样的 .text/.rodata VA
//      能走出一致的 PA；
//   2) 该 PA 经 kernel 主窗口（main_window_vbase + PA）读到的字节与 VA 处一致；
//   3) 同一 PA 在 init 预铺的 panic_table 里有恒等叶子（VA == PA），且 WB/RW；
//   4) 蹦床页 0x80000 在 gKernelSpace 与 panic_table 里都存在且可执行；
//   5) pages_arr（mem_map）首/末页在 panic 恒等窗里可访问。
void panic_window_check();
