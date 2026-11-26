#pragma once
#include <stdint.h>

// ════════════════════════════════════════════════════════════════════
// panic_heap — panic.elf 的堆（算法直接复用 init.elf 的 init_heap）
//
// 时机：页框级 MM（panic_pmem）就绪后**第一时间**建，早于 MMU 重建：
//   mmu_partition 的台账节点（RBTree）走全局 operator new，所以重建之前
//   必须已经有堆；而堆自身只要页框，不需要页表。
//
// 数据面：128 MiB 连续页（panic_pmem，mark = panic_property）+ 紧跟其后的
//   2 MiB 位图（init_heap 约定 1 bit = 8 字节 ⇒ 数据面/64）。
//   两者都在 init 交接的物理访问窗里（[0, dram_top) 已整段映射），
//   地址一律 `vbase + PA` —— **不为堆另建任何 MMU 映射**。
//
// 语义：
//   · panic_heap_init 成功后，全局 operator new/new[] 走这个堆，
//     delete/delete[] 真正归还（init_heap::free，可再复用）；
//   · 失败 = 没有堆，MMU 重建与屏幕整块降级（串口照旧），绝不 halt；
//   · OOM 在 panic 世界不可恢复：operator new 打一行日志后停住，
//     绝不返回 nullptr 让调用方踩空。想优雅降级的调用方先用 free_bytes()
//     做预算闸门（屏幕矩阵即如此），或走 panic_heap_try_alloc（返 nullptr）。
// ════════════════════════════════════════════════════════════════════

// 建堆。vbase = 物理访问窗基址，pa_limit = 窗的物理上界（bbs->dram_top）。
// 成功返回 true（幂等：已建好直接返回 true）；失败返回 false，此后 new 不可用。
bool panic_heap_init(uint64_t vbase, uint64_t pa_limit);

bool     panic_heap_ready();
uint64_t panic_heap_capacity();    ///< 数据面字节数（128 MiB）
uint64_t panic_heap_free_bytes();  ///< 剩余可分配字节（按 8B 粒度折算）
uint64_t panic_heap_used_bytes();  ///< 当前存活分配的 payload 累计

/**
 * 可失败的分配入口（2026-11-18 新增，给环境注入用）。
 *
 * 为什么需要它：全局 operator new 的契约是「OOM 停住」，而 ravenfs 分配器
 * 的失败原子要求「拿不到就返回 nullptr，树/位图一位不动」。同一块堆上并存
 * 两种语义：调用方自己决定要哪一种 —— 想停机用 operator new，想回滚用这里。
 *
 *   · 堆未建好 / size 超 4GiB / 真 OOM → 返回 nullptr，**不打印、不停机**；
 *   · 归还用 panic_heap_free（与 operator delete 同一条 free 路径）；
 *   · 对齐分配仍由调用方用「多要一块 + 原指针存前面」包装（panic_heap.h
 *     不导出 g_panic_heap，拿不到 alloc_flags_t 的重载）。
 */
void* panic_heap_try_alloc(uint64_t size);
void  panic_heap_free(void* ptr);
