#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * abi/tls_experiment.h — 0.1 TLS 选择子实验的编译期旋钮（临时，非契约）
 *
 * 背景：Docs/SparrowOS_user_call/tls_fs_gs_0_1_draft.md §4.2 要用三个变体
 * （A=0x00 NULL / B=0x23 U_ds_ss|3 / C=0x10 K_DS DPL0）实测「选择子特权级
 * 是否影响 64 位模式下的 FS 访问」。段选择子是 per-CPU、且只在 boot/AP
 * bring-up 装载一次，所以变体切换只能靠**改这一行常量 + 重新构建 + 重新起机**
 * ——这也是选择子全核一致性的唯一构造性保证。
 *
 * 只在 BSP（init Phase 4.5）与每个 AP（ap_bootstrap_init）的
 * gs_complex_load_gdt_tss() 里消费；实验结束后由设计方拍板取哪个值固化。
 *
 * 注意：这里只控制 FS 选择子。GS 选择子**故意不装**（保持固件/既有值）：
 *   · 用户 GS 的 base 来自 IA32_GS_BASE / IA32_KERNEL_GS_BASE，与选择子无关；
 *   · 按 SDM Vol 3A §6.4.1.1，64 位模式对 NULL 选择子不做运行时检查；
 *   · 而 MOV GS 是否会按隐藏描述符改 base 属于未实测路径，不值得在
 *     「选择子实验」里顺带冒险 —— GS 侧要测的是 base（MSR），不是 select。
 * ──────────────────────────────────────────────────────────────────────── */

#include "abi/base_types.h"

/* 三个实验档位（改这一行 → rebuild）：
 *   0x00 → A：NULL，Linux x86-64 同款（least assumptions）
 *   0x23 → B：U_ds_ss_idx(4)<<3 | RPL3
 *   0x10 → C：K_ds_ss_idx(2)<<3，DPL0（2026-12 之前的现状值）
 */
#ifndef SPARROW_TLS_EXPERIMENT_FS_SELECTOR
#define SPARROW_TLS_EXPERIMENT_FS_SELECTOR 0x00
#endif

namespace tls_experiment {

inline constexpr u64 FS_SELECTOR = SPARROW_TLS_EXPERIMENT_FS_SELECTOR;

}  // namespace tls_experiment
