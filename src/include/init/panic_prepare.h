#pragma once
#include "abi/src_loc.h"
#include "memory/memory_base.h"
#include "init/kernel_mmu.h"
#include "init/init_phase_ctx.h"
#include "abi/bl_to_init_abi.h"

// ════════════════════════════════════════════════════════════════
// panic_prepare — init.elf 的 panic 世界预铺（MVP）
//
// 职责（全部在 E2 换表之前完成）：
//   1. 蹦床页 PANIC_TRAMPOLINE_PA（<1MB，恒等）已由 Phase 3a 在借用
//      kernel.elf 时按 section 契约拷好；本阶段只负责在 panic_table（P4）和
//      kernel_tmp_table 里落 va==pa 的 RX 4K 映射（E4：lidt 之后、mem_init
//      之前 panic 也要跳得动）。
//   2. 从 initramfs 的 /panic.elf 装载映像 → 物理页（panic_property）+
//      建 panic_table（T3）+ P4（蹦床恒等页 + 物理访问窗 + 64TB 映像段）。
//   3. 分配 bbs 4K 页（panic_bbs），填静态字段（magic/version/窗口/COM1/root/entry…）。
//      panic 世界的物理访问口径**只有一条**：bbs->panic_img_paddr_access_window
//      （`vbase() + pa`；vbase 由 init 运行期选定，非 0、非恒等）。
//   4. 把 packet 一等字段（panic_bbs_pa / panic_phyacc_vbase）交给 info_fill。
//      panic_phyacc_vbase 是窗口基址的副本，只作 kernel 侧交叉校验用 ——
//      panic.elf 入口只收一个 arg0 = bbs_pa + 窗口基址（vbase 由它自己从 bbs 读）。
//
// 调用点：phase_3b 之后、build_init_to_kernel_header 之前（packet 一次定型）。
// 错误：loc_code_t（0 成功；失败 = SRC_LOC()），调用方 init_fatal::halt。
//
// 地址常量（MVP 契约）：
//   PANIC_IMG_BASE         = 64TB（panic.elf 映像基址，固定非 PIE）
//   PANIC_TRAMPOLINE_PA    = 0x80000（[0,1MB) 内恒等蹦床页，避开 0x0-0x3FFF
//                            IVT/BDA 与 0xA0000+ video/BIOS ROM）
// panic 世界的物理访问窗 **VA 基址由 init.elf 运行期决定**（不在 ABI 里写死，
// 也不做编译期常量）：按真实 dram_top 取 1GB 对齐、贴在 64TB 映像基址下方，
// 结果写进 bbs->panic_img_paddr_access_window.vpn 并随 bbs 交接。
// panic 世界**只有蹦床页**是恒等映射；其余物理访问一律 `window.vbase() + pa`，
// 绝不铺 [0, MAXPHYADDR) 低端恒等窗。
// MAXPHYADDR 必须 <= 46（4 级页表）；窗顶（vbase + dram_top）还必须低于 64TB
// 映像基址 —— 用真实 dram_top 做运行期闸门。
// ════════════════════════════════════════════════════════════════

constexpr vaddr_t   PANIC_IMG_BASE      = 0x400000000000ULL;   // 64 TiB
constexpr phyaddr_t PANIC_TRAMPOLINE_PA = 0x80000ULL;          // <1MB 恒等蹦床页

loc_code_t phase_4_panic_prepare(mmu_root* kernel_tmp_root,
                                 const ctx_early_mem* em,
                                 const BootInfoHeader_v2* header);

// packet 一等字段取值（info_fill 消费；未准备 = 0 = fail-closed）
phyaddr_t panic_prepare_bbs_pa();
vaddr_t   panic_prepare_phyacc_vbase();
