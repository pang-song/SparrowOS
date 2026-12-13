#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * ummu/chunk.h — 窗口内页记录
 *
 * 它替代的是 struct page「对象侧」的那一半（索引 + 状态），不是物理页的
 * 规范身份。物理页身份只在「共享」时才需要：v0 一页一 owner 即可；一旦
 * COW/fork/shared file mmap 落地，按 ummu.h 的「待拍板」二选一补
 * （clone-proxy 或薄共享页身份）。不要用全局 pfn 表复活 struct page。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

enum ummu_chunk_state_t : uint8_t {
    UMMU_CHUNK_RESIDENT = 0,   /* 驻留；real_address = paddr */
    UMMU_CHUNK_SWAPPED  = 1,   /* 已换出；real_address = 槽位编码（待定） */
    UMMU_CHUNK_FAULTING = 2,   /* 正在抓取；等待者阻塞在 state 上 */
};

struct chunk {
    uint64_t in_window_off = 0;   /* 窗口内 4K 对齐字节偏移；pages 树键（键=off>>12） */
    uint64_t real_address  = 0;   /* RESIDENT=paddr（chunk 基址）；SWAPPED=编码槽位（待定） */
    uint8_t  order         = 0;   /* 伙伴 order；覆盖 2^order 个连续 4K 页 */
    uint8_t  state         = UMMU_CHUNK_RESIDENT;  /* ummu_chunk_state_t */
    uint16_t _pad          = 0;
    uint32_t map_count     = 0;   /* 当前映射此页的 PTE 数（按实际新增 PTE 记账，见 ummu_chunk_put） */
    uint32_t pin_count     = 0;   /* 钉住计数：DMA pin + #PF 在途映射 pin；>0 时不得迁移/回收/换出（见 pin 语义） */
};

inline int chunk_cmp(const chunk& a, const chunk& b)
{
    if (a.in_window_off < b.in_window_off) return -1;
    if (a.in_window_off > b.in_window_off) return 1;
    return 0;
}
