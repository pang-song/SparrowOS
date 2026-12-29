#pragma once
#include "abi/base_types.h"
#include "memory/memory_base.h"
#include <cerrno>

// ════════════════════════════════════════════════════════════════
// pgtable_page — 页表页专用分配/释放轮子（4KB 物理页，页表页身份）
//
// 页表页身份特殊：一律以 page_state_t::kernel_pgtable 记账（FPA 重建 /
// 状态查询时页表页不会被当作普通内存复用），分配后立即整页清零
// （rep stosq，经主窗口 PHYACC_VA）。
//
// 分配阶段路由（early_alloc_open 判定）：
//   - true  → page_frame_state_mgr 早期直配（ascending first-fit，4KB 对齐）
//   - false → FPA（绝大多数 = 运行时履职，[[unlikely]] 标记早期分支，
//              即暗示编译器 FPA 为热路径）
//   params 仅 FPA 路径生效（如内核空间用 BUDDY_ALLOC_DOWN_4GB）。
//
// 释放：
//   - early 阶段分配的页表页生命周期 = 内核（不可释放，no-op）
//   - 运行时（early 已 close）走 FPA 归还
//   ⚠ 若早期分配的页表页拖到运行时才释放，会误走 FPA——early 页表页
//     设计上永驻，不允许释放（调用方保证）。
// ════════════════════════════════════════════════════════════════

/*
 * 分配一页页表页（4KB，已清零）。
 * 返回：
 *   0        成功，*out_phyaddr 为物理基址（4K 对齐，非 0）
 *   -EINVAL  out_phyaddr 空
 *   -ENOMEM  物理页分配失败（早期账本无空间或 FPA 无空闲块）
 *   -EIO     底层分配/账本一致性失败
 * 失败副作用：无（*out_phyaddr 置 0）。
 */
int pgtable_page_alloc(buddy_alloc_params params, phyaddr_t* out_phyaddr);

/*
 * 归还一页页表页。early 阶段为 no-op（页表页永驻）；运行时走 FPA。
 * 返回：
 *   0        成功（含 early no-op）
 *   -EINVAL  非页对齐/非法参数/重复释放
 *   -ERANGE  地址不归属 FPA 区间
 *   -EIO     账本/BCB 归还失败
 * 失败副作用：无（失败时不递减 live 计数）。
 */
int pgtable_page_free(phyaddr_t base);

/**
 * 当前 kernel 侧页表页 live 数（kshell `meminfo` 的 MMU 段用）。
 *
 * 口径：只统计自 kernel.elf 运行以来经 pgtable_page_alloc 成功分配的页；
 *   · early 阶段分配的页表页按设计永驻，free 为 no-op，故只增不减；
 *   · 由 init.elf 建好的早期页表不在计数内（它不是本映像的分配）。
 * 计数用原子加减，可跨核读取；不保护任何数据，只服务诊断显示。
 */
u64 pgtable_page_live_count();
