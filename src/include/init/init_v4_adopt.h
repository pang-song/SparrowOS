#pragma once
#include "abi/base_types.h"
// ============================================================================
// init_v4_adopt.h — T1 adopt（loader → init 的 init_tmp_table 收养）辅助面
//
// 设计依据（冻结契约）：
//   · src/include/abi/bl_to_init_abi.h（E1 入口契约 / PA-VA 矩阵 / 映射账本）
//   · Docs/init_init/init_v4_init_tmp_table.md（E1/E2 语义、dram_top、登记顺序）
//   · Docs/init_init/init_v4_mmu_root_partition_draft.md（T1 模板、F2、不变量 §九）
//
// 职责切分：
//   kernel_mmu.h 的 mmu_root / mmu_partition —— 页表对象本身（root / 槽位 / 台账）；
//   本文件 —— 契约层：账本 6 条的解析与校验、CR3 树 walk 校验 + DFS 页表页清点、
//   映像 VA→PA（init_image_pbase 已废，唯一来源是账本 ppn）、E2 换表后旧根释放。
//
// 纪律：
//   · 只用 loc_code_t / SRC_LOC()，失败原因先 init_printk 再返回错误码；
//   · 一切页表页 / 包内结构访问经窗口（PHYACC_VA），PA 不当指针；
//   · 本文件不分配物理页（DFS 只读；释放走 page_allocator_v2::pages_set）。
// ============================================================================

#include "memory/memory_base.h"
#include "abi/src_loc.h"
#include "abi/bl_to_init_abi.h"
#include "init/kernel_mmu.h"      // g_phy_window_vbase / PHYACC_VA

// 占用声明单只以指针形式出现（DFS 把页表页落进它），前向声明足够
class occupied_property_table;

/**
 * init_ledger_t — loader 交付的 6 条映射账本（adopt 成功后定格，之后只读）。
 *
 * image[] 顺序固定 = text / stack / rodata / data / bss（名字宏序，不是地址序）；
 * window  = init_main_window（pbase=0 的偏移保持窗口，vbase = arg1）。
 * 映射账本 ≠ 所有权账本：window 是 DRAM 视图，其底层页绝不进 occ/mem_map。
 */
struct init_ledger_t {
    vm_interval image[5];
    vm_interval window;
    vaddr_t     image_end;   // 5 段最高 VA（P1 arena 起点 = align_up(它, 2MB)）
};
extern init_ledger_t g_init_ledger;

struct init_pgtable_dfs_info_t {
    u64  page_count;   // DFS 收集到的页表页数（含根页）
    phyaddr_t pa_min;       // inclusive
    phyaddr_t pa_max;       // exclusive（按页对齐）
};

// 当前 CR3 的根表物理基址（屏蔽 bit63 no-flush 与 PCID 低位）
phyaddr_t read_cr3_pa(void);

/**
 * T1 adopt 第一步：解析并校验账本 → g_init_ledger。
 * 校验（fail-closed，任一不过打印具体原因并返回错误码）：
 *   · 签名 / 版本 / total_size 下界；
 *   · vmintervals_count == 6、名字严格匹配（缺/多/重名/未知名字即拒）；
 *   · init_main_window 三条硬约束：ppn==0、vpn<<12 == arg1、npages<<12 == dram_top；
 *   · window vbase 1GB 对齐、落在活动区 [32T,128T)；
 *   · 5 条映像条目都在活动区、彼此不重叠、与 window 不重叠。
 * 不做 walk（第二步做），不建页表，不发页。
 */
loc_code_t init_ledger_adopt(const BootInfoHeader_v2* hdr);

/**
 * T1 adopt 第二步：在 CR3 树上做【单趟全量遍历】（裁决 E，推翻首版 3 探针），
 * 同时完成两件事：
 *   ① DFS 收集全部页表页（含根页、含蹦床 [0,32T) 的页表页；PS 叶子不下降），
 *      occ 非空时逐页以 kernel_pgtable 落进占用声明单；
 *   ② 活动区 [64..255] 逐叶子验收（fail-closed，任一不过打印具体 VA/PA/原因）：
 *      归属（叶子完整落在 6 条账本内）/ 覆盖（每条账本按字节无洞，大页正确
 *      累加）/ guard 洞内无叶子 / 偏移保持（PA = 账本 ppn + 页内偏移）/
 *      RWX + is_kernel + is_global 对账；cache 只打印不 halt。
 *   ③ 前置：PML4[256..511] 必须全空（F2，本函数第一道门，早于 mmu_root ctor）；
 *      蹦床槽 [0..63] 只收集页表页、不做叶子验收（foreign，不在验收范围）。
 * 任一不过即拒绝 adopt（调用方 halt）。
 */
loc_code_t init_tmptable_walk_check_and_dfs(init_pgtable_dfs_info_t* out,
                                            occupied_property_table* occ);

/**
 * 映像 VA → PA：查账本 5 条映像区间（init_image_pbase 已废的唯一替代）。
 * 返回物理地址；0 = 该 VA 不在映像内。
 */
phyaddr_t init_va_to_pa(vaddr_t va);

/**
 * E2 换表后立即释放旧根（loader 建的 init_tmp_table）全部页表页（含根页）。
 * P2 是全量深拷贝，旧树已无引用；kernel 的 BFS 从 kernel_tmp_table 出发，
 * 看不到这棵树，所以必须 init 自己释放。返回释放页数。
 * 前置：page_allocator_v2 已 init；调用点已在新根上（窗口仍可译旧树页）。
 */
u64 init_tmptable_release(phyaddr_t old_root_pa);
