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
    UMMU_CHUNK_BORROWED = 3,   /* 只读借用别名（private_file_t 树内）；real_address = 源 chunk*，非拥有 */
};

struct chunk {
    /* 低 12 位复用（GCC x86_64 小端：按声明顺序从 LSB 分配）：
     *   [0:5]   state = ummu_chunk_state_t
     *   [6:11]  order = 伙伴 order；覆盖 2^order 个连续 4K 页
     *   [12:63] in_window_pfn = 窗口内 4K 页号（字节偏移 >> 12）
     * 依赖编译器位域布局，故用 static_assert 锁住总大小。 */
    uint64_t state         : 6 = UMMU_CHUNK_RESIDENT;
    uint64_t order         : 6 = 0;
    uint64_t in_window_pfn : 52 = 0;

    uint64_t real_address  = 0;   /* RESIDENT=paddr（chunk 基址）；SWAPPED=编码槽位（待定）；
                                   * BORROWED=源 inode chunk*（非拥有，见 chunk_borrow_source） */
    uint32_t map_count     = 0;   /* 当前映射此页的 PTE 数（按实际新增 PTE 记账，见 ummu_chunk_put）。
                                   * BORROWED 别名只记自己（private host）的 PTE 数，不继承到源 chunk。 */
    uint32_t pin_count     = 0;   /* 钉住计数：DMA pin + #PF 在途映射 pin；>0 时不得迁移/回收/换出（见 pin 语义） */
    uint32_t borrow_count  = 0;   /* 源 chunk 的借用引用计数：被 BORROWED 别名引用的次数；
                                   * >0 时不得迁移/回收/换出/释放（源 truncate/punch/reclaim 必须先清 alias）。
                                   * BORROWED 别名自身保持 0（它不计自己的借用引用）。 */

    /* 窗口内 4K 对齐字节偏移；pages 树键为 in_window_pfn。 */
    uint64_t in_window_off() const noexcept { return in_window_pfn << 12; }
    void set_in_window_off(uint64_t off) noexcept { in_window_pfn = off >> 12; }
};

static_assert(sizeof(chunk) == 32, "chunk packed layout changed");
static_assert(sizeof(chunk*) <= sizeof(uint64_t),
              "chunk.real_address cannot hold a source chunk pointer");

/* BORROWED 别名 → 源 chunk 的集中解码入口；real_address 在其它状态下仍是
 * paddr / swap 槽编码，禁止绕过本函数直接把 BORROWED 的 real_address 当
 * 物理地址或槽编码使用。源 chunk 首版要求 order=0、RESIDENT（见文档）。 */
inline chunk* chunk_borrow_source(const chunk& c) noexcept
{
    if (c.state != UMMU_CHUNK_BORROWED || c.real_address == 0) return nullptr;
    return reinterpret_cast<chunk*>(static_cast<uintptr_t>(c.real_address));
}

/* 返回 chunk 覆盖范围的物理基址；BORROWED 解引用源 chunk（源非 RESIDENT
 * 视为坏记录，返回 0 由调用方按坏 chunk 处理）。 */
inline uint64_t chunk_phys_base(const chunk& c) noexcept
{
    if (c.state == UMMU_CHUNK_BORROWED) {
        const chunk* src = chunk_borrow_source(c);
        if (src == nullptr || src->state != UMMU_CHUNK_RESIDENT) return 0;
        return src->real_address;
    }
    return c.real_address;
}

/* map_count 对称记账辅助（R-05）：
 *   add：ummu_chunk_put 在 PTE 新写成功后按实际新增 4K 页数累加；
 *   sub：所有撤 PTE 出口（munmap / teardown / truncate / punch / rmap 失效）
 *        按 AddressSpace 统计的实际清除 PTE 数扣减；下溢防御性夹到 0。
 * 调用方持 content_host_t::lock（与 ummu_chunk_put 同锁）。 */
inline void chunk_map_count_add(chunk* c, uint64_t pte_new) noexcept
{
    if (c == nullptr || pte_new == 0) return;
    c->map_count = static_cast<uint32_t>(c->map_count + pte_new);
}

inline void chunk_map_count_sub(chunk* c, uint64_t pte_cleared) noexcept
{
    if (c == nullptr || pte_cleared == 0) return;
    const uint64_t cur = c->map_count;
    c->map_count = static_cast<uint32_t>(pte_cleared >= cur ? 0 : cur - pte_cleared);
}

inline int chunk_cmp(const chunk& a, const chunk& b)
{
    if (a.in_window_off() < b.in_window_off()) return -1;
    if (a.in_window_off() > b.in_window_off()) return 1;
    return 0;
}
