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

// ── 运行期 MMIO 映射（panic 世界的设备访问出口）──────────────────────────
// 物理窗只铺 RAM（[0, dram_top) 的纯物理视图），设备寄存器永远不在窗里；
// 需要读 BAR / HPET 这类 MMIO 时，一律经运行期分区另开 UC 叶子：
//   · pa 必须 4K 对齐；bytes 向上取整到页；
//   · 只建访问路径，不碰设备状态（调用方自己保证"只读"或"读改写"）；
//   · 失败（未重建 / 无 arena / 越界）返回 false，*va_out 不动。
// 成功时 *va_out = 运行期分区选定的 VA（区间起点，整段连续）。
bool panic_mmu_map_mmio(phyaddr_t pa, uint64_t bytes, vaddr_t* va_out);

// 解除 panic_mmu_map_mmio 建的整段映射（base 必须是那次返回的起点）。
// 只清叶子、不回收页表页（panic 世界不回收），之后该 VA 可被重新分配。
bool panic_mmu_unmap_mmio(vaddr_t base);

// ── 运行期 RAM 映射：上下各带一个 guard 洞（大业务栈专用）─────────────
// 与 map_mmio 的区别：
//   · 缓存策略是 WB（这段是内存，不是设备）；
//   · **两端各圈一个 guard_bytes 的洞**（reserve：只入台账、不建页表，
//     not-present），栈向下溢出 / 向上越界都会落在洞里 #PF，而不是静默
//     踩坏邻居；
//   · VA 固定在**运行期 arena 的顶部**：span 的上界 = arena_limit，arena
//     之外的地址永远不会有别的映射；arena 的 bump/gap 分配从 arena_base
//     起，panic 运行期映射总量 < 1 MiB，永远够不到顶部。所以这两个洞不会
//     像"先 reserve 后 unmap"那样被后续分配复用。
//
// @param pa         物理基址（4K 对齐，来自 panic_pmem，物理连续）
// @param bytes      数据区字节数（4K 对齐）
// @param guard_bytes 两端各留的洞（4K 对齐，通常一页）
// @param data_va    成功时写数据区起点（洞之后的第一页）
// @param span_lo    成功时写整段（含洞）起点
// @param span_hi    成功时写整段（含洞）上界（exclusive）
// @return true = 数据区已映射、两个洞已圈地；失败不留半成品。
bool panic_mmu_map_guarded_ram(phyaddr_t pa, uint64_t bytes, uint64_t guard_bytes,
                               vaddr_t* data_va, vaddr_t* span_lo,
                               vaddr_t* span_hi);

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
