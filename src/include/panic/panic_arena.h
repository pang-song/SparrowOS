#pragma once
#include <stdint.h>

// ════════════════════════════════════════════════════════════════
// panic_arena —— panic.elf 的唯一动态分配出口
//
// panic 世界有页框级 MM（panic_pmem），但没堆。这里把全局 operator new
// 接到 panic_pmem 上：按调用方算好的字节数要一块连续页（标 panic_property），
// 经低半恒等窗（VA = vbase + PA）暴露成 C++ 可写地址；块内 bump、永不释放。
//
// 容量由调用方按真实需求精确申报（屏幕矩阵 = GOP 分辨率推出的格数），
// 不在分配器里做探测/裁剪 —— 要不到就失败，让调用方整块降级。
//
// 三条纪律：
//  1) 未 attach、或物理地址越过恒等窗上界 → 一律失败（nullptr / false），
//     宁可构造失败，也不去写未映射的地址；
//  2) 块内用尽同样返回 nullptr —— 调用方按申报量规划，不在 panic 世界赌；
//  3) 不提供 free 语义：delete 是空操作。panic 全程不回收，回收本身就可能
//     变成第二处故障源。
// ════════════════════════════════════════════════════════════════

// 申请并绑定一块容量 ≥ bytes 的连续页（额外留一页给对象头/对齐）。
// vbase = 物理访问窗基址（非恒等，VA = vbase + PA），
// va_limit = 窗可访问物理上界（bbs->dram_top）。
// 语义是"确保容量"：已有块剩余 ≥ bytes → 直接返回 true（不重开）；
// 否则再要一块新页并把 bump 游标切过去（旧对象地址仍有效，页永不回收）。
// 账本未就绪 / 没有连续页 / 越过窗 → false，此后 alloc 一律 nullptr。
extern "C" bool panic_arena_attach(uint64_t vbase, uint64_t va_limit, uint64_t bytes);

// 块总字节（页对齐）/ 已 bump 出去的字节。
extern "C" uint64_t panic_arena_size();
extern "C" uint64_t panic_arena_used();

// 原始分配入口（16B 对齐）。未 attach / 耗尽返回 nullptr。
extern "C" void* panic_arena_alloc(uint64_t bytes);
