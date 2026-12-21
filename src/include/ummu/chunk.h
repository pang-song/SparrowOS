#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * ummu/chunk.h — 窗口内页记录
 *
 * 它替代的是 struct page「对象侧」的那一半（索引 + 状态），不是物理页的
 * 规范身份。物理页身份只在「共享」时才需要：v0 一页一 owner 即可；一旦
 * COW/fork/shared file mmap 落地，按 ummu.h 的「待拍板」二选一补
 * （clone-proxy 或薄共享页身份）。不要用全局 pfn 表复活 struct page。
 *
 * 去自描述化：窗口内偏移归 page_index 的树键（页索引），chunk 自身不再
 * 保存任何窗口偏移；遍历时偏移由 XArray 回调的 key 携带。
 *
 * 元数据字（raw_meta，仅允许本结构访问器读写，调用方禁止直接碰 raw_meta）：
 *   [0:5]   order  = 伙伴 order；chunk 覆盖 2^order 个连续 4K 页 (0..63)
 *   [6:11]  state  = ummu::chunk_state 枚举（resident/swapped/faulting/borrowed）
 *   [12:23] flags  = 正交状态位（chunk_flags::*，逻辑 bit 0..11）
 *   [24:63] 保留，必须恒为 0；本轮不得读写
 * 默认值 0 = order 0 / state resident(0) / flags 0。
 *
 * DMA 在途协议（2026-12-21 设计方拍板，替代分散的 SWAP_IN/SWAPOUT/kWriteback）：
 *   · kOnDma 是唯一在途 latch；方向由 state 与请求对象决定：
 *       resident + on_dma = 写回/换出写（real_address 仍是 paddr）
 *       swapped  + on_dma = 换入读（real_address 仍是槽编码，目标帧在请求里）
 *   · 内部 DMA 同时取一个 pin_count（寿命钉）；开始/结束必须持
 *     content_host_t::lock，通过 chunk_dma_begin/chunk_dma_end 成对维护。
 *   · dma_gen 在每次 begin 递增（0 保留，不回绕到 0）；请求保存 generation，
 *     end 时校验匹配才允许清 on_dma，防双 wait/迟到完成误清下一次 DMA。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include "memory/vm_stat.h"

namespace ummu::chunk_meta {
inline constexpr uint64_t kOrderShift = 0;
inline constexpr uint64_t kOrderBits  = 6;
inline constexpr uint64_t kOrderMask  =
    ((1ull << kOrderBits) - 1) << kOrderShift;          // [0:5]

inline constexpr uint64_t kStateShift = 6;
inline constexpr uint64_t kStateBits  = 6;
inline constexpr uint64_t kStateMask  =
    ((1ull << kStateBits) - 1) << kStateShift;          // [6:11]

inline constexpr uint64_t kFlagShift  = 12;
inline constexpr uint64_t kFlagBits   = 12;
inline constexpr uint64_t kFlagMask   =
    ((1ull << kFlagBits) - 1) << kFlagShift;            // [12:23]

inline constexpr uint64_t kReservedShift = 24;
inline constexpr uint64_t kReservedMask  = ~0ull << kReservedShift; // [24:63] must stay 0
} // namespace ummu::chunk_meta

namespace ummu {
enum class chunk_state : uint8_t {
    resident = 0,   /* 驻留；real_address = paddr */
    swapped  = 1,   /* 已换出；real_address = 槽位编码（含换入 on_dma 在途） */
    faulting = 2,   /* 首次抓取、内容尚不可用；等待者阻塞在 busy 上 */
    borrowed = 3,   /* 只读借用别名（private_file_t 树内）；real_address = 源 chunk*，非拥有；
                     * 别名自身永不置 kOnDma，操作落到源 chunk */
};

namespace chunk_flags {
inline constexpr uint16_t kDirty     = 1u << 0; // 逻辑 bit 0 -> 字位 12（D：相对背衬脏）
inline constexpr uint16_t kOnDma     = 1u << 1; // 逻辑 bit 1 -> 字位 13（DMA 在途，统一旧 kWriteback/SWAPOUT/SWAP_IN）
inline constexpr uint16_t kUptodate  = 1u << 2; // 逻辑 bit 2 -> 字位 14
inline constexpr uint16_t kAccessed  = 1u << 3; // 逻辑 bit 3 -> 字位 15（A：CLOCK 引用位）
inline constexpr uint16_t kDetached  = 1u << 4; // 逻辑 bit 4 -> 字位 16
inline constexpr uint16_t kUsedMask  =
    kDirty | kOnDma | kUptodate | kAccessed | kDetached;
inline constexpr uint16_t kReservedMask =
    static_cast<uint16_t>(0x0FFFu & ~kUsedMask); // 逻辑 bit 5..11 保留，恒 0
} // namespace chunk_flags
} // namespace ummu

struct chunk {
    /* 元数据字。仅允许本结构的访问器读写；调用方禁止直接碰 raw_meta。
     * 默认值 0 = order 0 / state resident(0) / flags 0。
     * 布局 [0:5] order, [6:11] state, [12:23] flags, [24:63] 保留=0。 */
    uint64_t raw_meta = 0;

    uint64_t real_address  = 0;   /* RESIDENT（含 on_dma 写回/换出）=paddr（chunk 基址）；
                                   * SWAPPED（含 on_dma 换入）=编码槽位（swap.hpp 编解码）；
                                   * BORROWED=源 inode chunk*（非拥有，见 chunk_borrow_source） */
    uint32_t map_count     = 0;   /* 当前映射此页的 PTE 数（按实际新增 PTE 记账，见 ummu_chunk_put）。
                                   * BORROWED 别名只记自己（private host）的 PTE 数，不继承到源 chunk。 */
    uint32_t pin_count     = 0;   /* 钉住计数：DMA pin + #PF 在途映射 pin；>0 时不得迁移/回收/换出（见 pin 语义） */
    uint32_t borrow_count  = 0;   /* 源 chunk 的借用引用计数：被 BORROWED 别名引用的次数；
                                   * >0 时不得迁移/回收/换出/释放（源 truncate/punch/reclaim 必须先清 alias）。
                                   * BORROWED 别名自身保持 0（它不计自己的借用引用）。 */
    uint32_t dma_gen       = 0;   /* 最近一次 chunk_dma_begin 分配的 generation（0=初始保留）；
                                   * 不复用/不回绕 0；在途与否看 kOnDma，不用 0 判断。 */

    constexpr uint8_t order() const noexcept
    {
        return static_cast<uint8_t>(
            (raw_meta & ummu::chunk_meta::kOrderMask) >>
            ummu::chunk_meta::kOrderShift);
    }
    constexpr void set_order(uint8_t order) noexcept
    {
        raw_meta = (raw_meta & ~ummu::chunk_meta::kOrderMask) |
                   ((static_cast<uint64_t>(order) <<
                     ummu::chunk_meta::kOrderShift) &
                    ummu::chunk_meta::kOrderMask);
    }

    constexpr ummu::chunk_state state() const noexcept
    {
        return static_cast<ummu::chunk_state>(
            (raw_meta & ummu::chunk_meta::kStateMask) >>
            ummu::chunk_meta::kStateShift);
    }
    constexpr void set_state(ummu::chunk_state s) noexcept
    {
        raw_meta = (raw_meta & ~ummu::chunk_meta::kStateMask) |
                   ((static_cast<uint64_t>(s) <<
                     ummu::chunk_meta::kStateShift) &
                    ummu::chunk_meta::kStateMask);
    }

    constexpr uint16_t flags() const noexcept
    {
        return static_cast<uint16_t>(
            (raw_meta & ummu::chunk_meta::kFlagMask) >>
            ummu::chunk_meta::kFlagShift);
    }
    constexpr bool has_flag(uint16_t flag) const noexcept
    {
        return (flags() & flag) != 0;
    }
    constexpr void add_flag(uint16_t flag) noexcept
    {
        raw_meta |= (static_cast<uint64_t>(flag) <<
                     ummu::chunk_meta::kFlagShift) &
                    ummu::chunk_meta::kFlagMask;
    }
    constexpr void clear_flag(uint16_t flag) noexcept
    {
        raw_meta &= ~((static_cast<uint64_t>(flag) <<
                       ummu::chunk_meta::kFlagShift) &
                      ummu::chunk_meta::kFlagMask);
    }
    constexpr void set_flag(uint16_t flag, bool on) noexcept
    {
        if (on) add_flag(flag); else clear_flag(flag);
    }
};

static_assert(sizeof(chunk) == 32, "chunk packed layout changed");
static_assert(sizeof(chunk*) <= sizeof(uint64_t),
              "chunk.real_address cannot hold a source chunk pointer");
static_assert(ummu::chunk_meta::kOrderMask == 0x3Full, "order bit range drift");
static_assert(ummu::chunk_meta::kStateMask == 0xFC0ull, "state bit range drift");
static_assert(ummu::chunk_meta::kFlagMask == 0xFFF000ull, "flag bit range drift");
static_assert(ummu::chunk_flags::kUsedMask == 0x001Full,
              "used flags must stay 5 bits (bit0..4)");
static_assert(ummu::chunk_flags::kReservedMask == 0x0FE0u,
              "reserved flags must stay bit5..11");

/* BORROWED 别名 → 源 chunk 的集中解码入口；real_address 在其它状态下仍是
 * paddr / swap 槽编码，禁止绕过本函数直接把 BORROWED 的 real_address 当
 * 物理地址或槽编码使用。源 chunk 首版要求 order=0、RESIDENT（见文档）。 */
inline chunk* chunk_borrow_source(const chunk& c) noexcept
{
    if (c.state() != ummu::chunk_state::borrowed || c.real_address == 0)
        return nullptr;
    return reinterpret_cast<chunk*>(static_cast<uintptr_t>(c.real_address));
}

/* DMA/fault 在途判据：等待者据此睡 page_wait，回收/换出/摘树据此跳过。
 * 注意 BORROWED 别名自身不算 busy；调用方应按需要解到源 chunk 再判。 */
constexpr bool chunk_is_busy(const chunk& c) noexcept
{
    return c.has_flag(ummu::chunk_flags::kOnDma) ||
           c.state() == ummu::chunk_state::faulting;
}

/* 开始一次内部 DMA（写回/换出写/换入读/首次抓取读）：
 *   · 调用方必须持 content_host_t::lock，并已校验 expect_state/precondition；
 *   · kOnDma 必须未置（独占 latch）；成功时置 kOnDma、递增 dma_gen（跳过 0）、
 *     pin_count++（寿命钉），把本次 generation 写入 *out_gen；
 *   · 失败返回 false 且不修改任何字段（不产生 pin/flag）。 */
inline bool chunk_dma_begin(chunk* c, ummu::chunk_state expect_state,
                            uint32_t* out_gen) noexcept
{
    if (c == nullptr || out_gen == nullptr) return false;
    if (c->state() != expect_state) return false;
    if (c->has_flag(ummu::chunk_flags::kOnDma)) return false;
    uint32_t next = c->dma_gen + 1u;
    if (next == 0u) next = 1u;                 /* 回绕也不占用保留值 0 */
    c->dma_gen = next;
    c->add_flag(ummu::chunk_flags::kOnDma);
    ++c->pin_count;
    *out_gen = next;
    /* R5 Writeback：RESIDENT 出站 DMA（文件 sync / swapout 写盘）才计；
     * SWAPPED 换入读不计。调用方持 host.lock。 */
    if (expect_state == ummu::chunk_state::resident) {
        vm_stat_writeback_add(1ull << c->order());
    }
    return true;
}

/* 结束一次内部 DMA：校验 kOnDma 与 generation 均匹配后才清位并还 pin。
 * 调用方必须持 content_host_t::lock。返回 false 表示状态/gen 不匹配（迟到或
 * 重复 wait），不修改任何字段；调用方不得据 false 再做状态提交。 */
inline bool chunk_dma_end(chunk* c, uint32_t gen) noexcept
{
    if (c == nullptr || gen == 0u) return false;
    if (!c->has_flag(ummu::chunk_flags::kOnDma) || c->dma_gen != gen)
        return false;
    const bool was_resident =
        (c->state() == ummu::chunk_state::resident);
    c->clear_flag(ummu::chunk_flags::kOnDma);
    if (c->pin_count > 0u) --c->pin_count;
    if (was_resident) {
        vm_stat_writeback_sub(1ull << c->order());
    }
    return true;
}

/* 返回 chunk 覆盖范围的物理基址；BORROWED 解引用源 chunk（源非 RESIDENT
 * 视为坏记录，返回 0 由调用方按坏 chunk 处理）。 */
inline uint64_t chunk_phys_base(const chunk& c) noexcept
{
    if (c.state() == ummu::chunk_state::borrowed) {
        const chunk* src = chunk_borrow_source(c);
        if (src == nullptr || src->state() != ummu::chunk_state::resident)
            return 0;
        return src->real_address;
    }
    return c.real_address;
}

/* ── 状态/标志访问 helpers（0.2.3 阶段 2 骨架）──
 * 统一 state 判定与 kAccessed 写入口，避免各模块各自手写比较/位操作。
 * kAccessed 写者/清位者必须持 content_host_t::lock（R3.2：CLOCK helper
 * 在 host.lock 内清 kAccessed 并跳过二次机会；访问路径在 host.lock 内置位）。 */
inline bool chunk_is_resident(const chunk& c) noexcept
{
    return c.state() == ummu::chunk_state::resident;
}
inline bool chunk_is_swapped(const chunk& c) noexcept
{
    return c.state() == ummu::chunk_state::swapped;
}
inline bool chunk_is_faulting(const chunk& c) noexcept
{
    return c.state() == ummu::chunk_state::faulting;
}
inline bool chunk_is_borrowed(const chunk& c) noexcept
{
    return c.state() == ummu::chunk_state::borrowed;
}

/* 活树 chunk 的状态不变量（文档 §4.1/§5）：
 *   · claimed 状态（resident/swapped）的 real_address 非 0（resident=paddr，
 *     swapped=槽编码；含 on_dma 在途）；
 *   · borrowed alias 的 real_address 指向合法源 chunk*，且自身永不带 kOnDma；
 *   · faulting 占位允许 real_address==0（首次抓取尚未拿到帧）；
 *   · raw_meta/flags 保留位恒 0。
 * 注意：默认构造的 `chunk{}` 不是活树记录（resident 且 real_address==0），
 * 不满足本条；插入树前必须按各宿主路径填好字段。 */
inline bool chunk_state_invariant_ok(const chunk& c) noexcept
{
    if ((c.raw_meta & ummu::chunk_meta::kReservedMask) != 0) return false;
    if ((c.flags() & ummu::chunk_flags::kReservedMask) != 0) return false;
    switch (c.state()) {
    case ummu::chunk_state::resident:
    case ummu::chunk_state::swapped:
        return c.real_address != 0;
    case ummu::chunk_state::faulting:
        return true;
    case ummu::chunk_state::borrowed:
        return chunk_borrow_source(c) != nullptr &&
               !c.has_flag(ummu::chunk_flags::kOnDma);
    default:
        return false;
    }
}

inline bool chunk_accessed(const chunk& c) noexcept
{
    return c.has_flag(ummu::chunk_flags::kAccessed);
}
inline void chunk_mark_accessed(chunk* c) noexcept
{
    if (c != nullptr) c->add_flag(ummu::chunk_flags::kAccessed);
}
inline void chunk_clear_accessed(chunk* c) noexcept
{
    if (c != nullptr) c->clear_flag(ummu::chunk_flags::kAccessed);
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
