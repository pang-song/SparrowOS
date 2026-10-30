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
//   1. 从 kimg 按 **section 名** 扫出 ".panic_trampoline"，拷到约定物理页
//      PANIC_TRAMPOLINE_PA（<1MB，恒等）；并在 kernel_tmp_table 里落一条
//      va==pa 的 RX 4K 映射（E4：lidt 之后、mem_init 之前 panic 也要跳得动）。
//   2. 从 initramfs 的 /panic.elf 装载映像 → 物理页（panic_property）+
//      建 panic_table（T3）+ P4（低半恒等 + 64TB 映像段）。
//   3. 分配 bbs 4K 页（panic_bbs），填静态字段（magic/version/COM1/root/entry…）。
//   4. 把 packet 一等字段（panic_bbs_pa / panic_phyacc_vbase）交给 info_fill。
//
// 调用点：phase_3b 之后、build_init_to_kernel_header 之前（packet 一次定型）。
// 错误：loc_code_t（0 成功；失败 = SRC_LOC()），调用方 init_fatal::halt。
//
// 地址常量（MVP 契约）：
//   PANIC_IMG_BASE       = 64TB（panic.elf 映像基址，固定非 PIE）
//   PANIC_TRAMPOLINE_PA  = 0x80000（[0,1MB) 内恒等蹦床页，避开 0x0-0x3FFF
//                          IVT/BDA 与 0xA0000+ video/BIOS ROM）
//   MAXPHYADDR 必须 <= 46：否则 [0,MAXPHYADDR) 恒等窗会与 64TB 映像重叠，
//   且 4 级页表低半上界 2^47 塞不下两者 → 直接 fail-closed。
// ════════════════════════════════════════════════════════════════

constexpr vaddr_t   PANIC_IMG_BASE      = 0x400000000000ULL;   // 64 TiB
constexpr phyaddr_t PANIC_TRAMPOLINE_PA = 0x80000ULL;          // <1MB 恒等蹦床页

loc_code_t phase_4_panic_prepare(mmu_root* kernel_tmp_root,
                                 const ctx_early_mem* em,
                                 const BootInfoHeader_v2* header);

// packet 一等字段取值（info_fill 消费；未准备 = 0 = fail-closed）
phyaddr_t panic_prepare_bbs_pa();
vaddr_t   panic_prepare_phyacc_vbase();
