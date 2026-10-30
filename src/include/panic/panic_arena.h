#pragma once
#include <stdint.h>

// ════════════════════════════════════════════════════════════════
// panic_arena —— panic.elf 的唯一动态分配出口
//
// panic 世界没有堆，也不允许在崩溃现场向内核要内存。init.elf 在 boot 期就按
// 真实分辨率把 shell_screen 的 cell_matrix 空间算好（bbs->cell_matrix_arena），
// 这里只是把全局 operator new/new[] 接到那块区间上：bump 分配、永不释放。
//
// 三条纪律：
//  1) bind 之前任何分配都返回 nullptr —— 宁可构造失败，也不去写未映射的地址；
//  2) 用尽同样返回 nullptr —— 调用方（backend_screen）先算够不够再 new，
//     不在 panic 世界赌"应该够"；
//  3) 不提供 free 语义：delete 是空操作。panic 全程不回收，回收本身就可能
//     变成第二处故障源。
// ════════════════════════════════════════════════════════════════

// 绑定 arena（init 交来的 vm_interval，恒等映射 → 直接给 VA）。
extern "C" void     panic_arena_bind(void* base, uint64_t bytes);

// 容量 / 已用字节（调用方据此判断"装不装得下"）。
extern "C" uint64_t panic_arena_size();
extern "C" uint64_t panic_arena_used();

// 原始分配入口（16B 对齐）。耗尽返回 nullptr。
extern "C" void*    panic_arena_alloc(uint64_t bytes);
