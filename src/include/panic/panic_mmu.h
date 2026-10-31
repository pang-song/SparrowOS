#pragma once
#include <stdint.h>

#include "abi/panic_v2.h"

// ════════════════════════════════════════════════════════════════════
// panic_mmu — panic 世界自建 MMU（复用 init.elf 的 mmu_root / mmu_partition）
//
// 定位：init.elf 在 boot 期用 kernel_mmu 的 mmu_root/mmu_partition 预铺
// panic_table（P4: 蹦床/物理窗/映像/GOP），并把「怎么建的」整包写进 bbs
// （v6: 锚点槽 / arena / 台账 / CRC / 封印位）。panic.elf 起来后：
//
//   1) 用**同一份** kernel_mmu.cpp（平台回调换成 panic_pmem + bbs 物理窗）
//      在 bbs->panic_table_root 上原样重建 P4 —— adopt 根、标 foreign 高半、
//      claim 同名槽、逐条 adopt 台账、set_arena、seal（与 init 一一对应）；
//   2) 重建后逐条对账：台账条目 vs 页表真值（mmu_walk），并把每一条打进
//      日志，格式与 init 的 `panic_mmu: ledger[i] ...` 逐行一致；
//   3) 另开一个**未封印**的运行期分区（同一根、空闲槽 129..255），把
//      panic_pmem 现取的页通过 vbase_alloc_map 映射进来 —— 这就是 panic
//      世界真正"自己的 MMU"：以后 NVMe BAR、临时缓冲都走这条路。
//
// 失败语义：任何一步失败都只降级（重建失败 = 只读取证；probe 失败 = 不分配），
// 绝不 halt —— panic 世界的串口/屏幕出口必须先活着。
// ════════════════════════════════════════════════════════════════════

// 从 bbs 重建 P4。vbase = 物理访问窗基址（= bbs->panic_img_paddr_access_window.vbase()）。
// 成功返回 true，之后 panic_mmu_probe_map() 可用。
bool panic_mmu_rebuild(const panic_bbs_t* bbs, uint64_t vbase);

// 运行期映射探针：向 panic_pmem 要 1 页 → 运行期分区 vbase_alloc_map →
// 写读回环校验。成功说明"页框分配 + 页表页分配 + map + 窗访问"整条链是通的。
bool panic_mmu_probe_map();

// 验收统计（重建成功后有效）。
struct panic_mmu_stats {
    uint64_t entries;        ///< 重建的台账条目数
    uint64_t verified_pages; ///< 对账抽样的页数（每 1GB + 每段首末页）
    uint64_t mismatches;     ///< 台账与页表不一致的抽样数
    uint64_t ledger_crc;     ///< 重建后重算的台账 CRC
    uint64_t init_ledger_crc;///< bbs 里 init 写的 CRC
    uint32_t slot_lo;        ///< P4 锚点槽下界
    uint32_t slot_hi;        ///< P4 锚点槽上界
    uint8_t  sealed;         ///< P4 重建后是否按 init 的配方封印
    uint8_t  crc_match;      ///< 两边台账 CRC 是否相等
};
const panic_mmu_stats* panic_mmu_get_stats();
