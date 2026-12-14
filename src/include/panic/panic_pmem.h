#pragma once
#include <stdint.h>

#include "abi/panic_v2.h"          // interval_t / panic_bbs_t / PANIC_MEM_VIEW_*
#include "memory/memory_base.h"    // page_state_t / page

// ════════════════════════════════════════════════════════════════════
// panic_pmem — panic 世界的页框级内存管理
//
// 数据真相：init 交接的 mem_map（page[] 状态数组，1B/页）。
//
// 账本有两种模式（设计方 2026-12-09 拍板方案 A）：
//   · copy（默认）：init_from_bbs 先只读扫描原始账本，找一段连续 free 页，
//     把整份账本逐字节复制过去，g_pages 指向副本；之后 alloc/free/journal
//     只改副本。原始 pages_arr 从此刻起**只读**，是崩溃瞬间的取证真相；
//   · in-place（降级）：找不到足够大的连续 free run 时退回原地改标，
//     能力不变，但没有“原始账本未被改写”的保证（stats.ledger_copied=0）。
//
// 选页仍按状态分级（kOrder），命中即改标，并把改标前的状态记进 journal。
// 不建位图、不碰 FPA BCB；不修改共享的 page_frame_state_mgr。
//
// 分配策略（设计方 2026-10-31 拍板）：
//   禁止：panic_property / panic_bbs / kernel_pgtable / kernel_persisit /
//         kernel_pinned（自我运行环境 + 现场证据，绝不消费）
//   顺序：free → user_anonymous → user_file → dma → kernel_file_property
//         → init_tmp_use_mem → transfer_package → reserved
//   - user_anonymous 先于 kernel_file_property：后者是 init 阶段解包出的
//     临时文件类页，尽量晚动；
//   - init_tmp_use_mem 正常已被 kernel adopt 统一回收，这里只作 adopt 前/
//     降级路径的兜底；
//     （kimg 已删除，ksym 私有区间标 kernel_persisit — 均不在本状态）
//   - reserved 最后：里面可能有 FPA 位图等内存元数据。
//
// 分配出来的页一律标 panic_property（页表页标 kernel_pgtable），幂等保护：
// 后续再分配不会把 panic 自己的资产偷走。
//
// 失败语义：返回 0 = 没有满足条件的连续页；调用方降级，绝不 halt。
// 单线程、无锁、不可重入。
// ════════════════════════════════════════════════════════════════════

struct panic_pmem_desc {
    page*             pages;          ///< mem_map 线性基址（调用方已加 vbase；原地改状态）
    uint64_t          entries;        ///< 有效条目数
    const interval_t* intervals;      ///< free 区间描述符数组（借入，不拷贝）
    uint64_t          interval_count; ///< 区间数
};

struct panic_pmem_stats {
    uint64_t entries;
    uint64_t intervals;
    uint64_t total_pages;
    uint64_t by_state[16];       ///< page_state_t 0..13 的页数
    uint64_t reserved_pages;     ///< state == reserved(255) 的页数（不入 by_state）
    uint64_t stolen_runs;        ///< 本模块成功分配过的 run 数
    uint64_t stolen_pages;       ///< 本模块成功分配过的页数
    uint64_t journal_overflow;   ///< journal 满后未能记录的 run 数

    // ── 账本副本（方案 A）──
    phyaddr_t ledger_orig_pa;    ///< 原始 pages_arr 物理基址（只读真相）
    phyaddr_t ledger_copy_pa;    ///< 副本物理基址；0 = 未复制（原地模式）
    uint64_t  ledger_bytes;      ///< 账本字节数（entries * sizeof(page)）
    uint64_t  ledger_copy_pages; ///< 副本占用的物理页数
    uint32_t  ledger_crc;        ///< 原始账本的 CRC32（init 时取，崩溃瞬间指纹）
    uint8_t   ledger_copied;     ///< 1 = g_pages 指向副本；0 = 原地改标
    uint8_t   ledger_reserved[3];
};

/// journal 里 mark 的「已归还」记号（不是合法 page_state_t，故不会与真状态撞值）。
inline constexpr uint8_t panic_pmem_journal_freed = 0xFF;

struct panic_pmem_journal_entry {
    uint64_t pa;          ///< run 物理基址
    uint32_t pages;       ///< 页数
    uint8_t  old_state;   ///< 被改标前的状态
    uint8_t  mark;        ///< 改标后的状态；panic_pmem_journal_freed = 已归还
    uint16_t reserved;
};

// 初始化：校验区间边界（base 4K 对齐、baseidx+npages 不越界、区间不重叠），
// 统计各状态页数，清空游标。失败返回 false，之后 alloc 一律返回 0。
bool panic_pmem_init(const panic_pmem_desc* desc);

// 从 bbs 装配：校验 magic/version/LEDGER 标志/数组边界。
// bbs 指针是 panic 世界的可访问 VA（vbase + bbs_pa）。
bool panic_pmem_init_from_bbs(const panic_bbs_t* bbs, uint64_t vbase);

// 分配 pages 页连续物理内存，基址按 2^align_log2 对齐。
// mark 只接受 panic_property / kernel_pgtable；其它值返回 0。
phyaddr_t panic_pmem_alloc(uint64_t pages, uint8_t align_log2, page_state_t mark);

/**
 * @brief 归还一次 panic_pmem_alloc 的 run（按 journal 里记下的 old_state 翻回）。
 *
 * 只归还本模块分配、且 mark = panic_property 的 run —— kernel_pgtable 是页表
 * 资产的标记，panic 世界没有理由把它翻回 free。命中即把 journal 条目标成
 * panic_pmem_journal_freed（重复 free / 再次借用同一 pa 的旧记录都不会再动账本），
 * 返回 true；未命中（不是本模块分配 / 记录被 journal 容量挤掉 / 已归还）返回
 * false，调用方按「没归还」处理即可，绝不能因此 halt。
 *
 * 为什么不回退游标：panic 的消费顺序是单向的（见 kOrder），归还只让账本恢复
 * 真实；本次 panic 会话不会把这些页再发出去，也不需要"下一个使用者"。
 * 单线程、无锁、不可重入。
 */
bool panic_pmem_free(phyaddr_t pa, uint64_t pages);

// 统计 / journal（journal 返回内部静态数组，单线程只读）。
const panic_pmem_stats* panic_pmem_get_stats();
const panic_pmem_journal_entry* panic_pmem_journal(uint64_t* out_count);

// 物理地址 → 状态（不在任何区间内返回 false）。
bool panic_pmem_state_at(phyaddr_t pa, page_state_t* out_state);

/**
 * @brief 原始 pages_arr 是否仍与 init 时记录的 CRC32 一致。
 *
 * 只在副本模式（stats.ledger_copied == 1）下有含义：
 *   true  = 从 init 到现在，原始账本一个字节都没被改；
 *   false = 已被改写，或当前是原地模式（原地模式本来就允许改）。
 * 单线程；会完整遍历一遍账本（≤ 数 MiB），只在关键节点调用。
 */
bool panic_pmem_ledger_intact();
