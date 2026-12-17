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
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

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
    swapped  = 1,   /* 已换出；real_address = 槽位编码（待定） */
    faulting = 2,   /* 正在抓取；等待者阻塞在 state 上 */
    borrowed = 3,   /* 只读借用别名（private_file_t 树内）；real_address = 源 chunk*，非拥有 */
};

namespace chunk_flags {
inline constexpr uint16_t kDirty     = 1u << 0; // 逻辑 bit 0 -> 字位 12
inline constexpr uint16_t kWriteback = 1u << 1; // 逻辑 bit 1 -> 字位 13
inline constexpr uint16_t kLocked    = 1u << 2; // 逻辑 bit 2 -> 字位 14
inline constexpr uint16_t kUptodate  = 1u << 3; // 逻辑 bit 3 -> 字位 15
inline constexpr uint16_t kAccessed  = 1u << 4; // 逻辑 bit 4 -> 字位 16
inline constexpr uint16_t kDetached  = 1u << 5; // 逻辑 bit 5 -> 字位 17
inline constexpr uint16_t kUsedMask  =
    kDirty | kWriteback | kLocked | kUptodate | kAccessed | kDetached;
inline constexpr uint16_t kReservedMask =
    static_cast<uint16_t>(0x0FFFu & ~kUsedMask); // 逻辑 bit 6..11 保留，恒 0
} // namespace chunk_flags
} // namespace ummu

struct chunk {
    /* 元数据字。仅允许本结构的访问器读写；调用方禁止直接碰 raw_meta。
     * 默认值 0 = order 0 / state resident(0) / flags 0。
     * 布局 [0:5] order, [6:11] state, [12:23] flags, [24:63] 保留=0。 */
    uint64_t raw_meta = 0;

    uint64_t real_address  = 0;   /* RESIDENT=paddr（chunk 基址）；SWAPPED=编码槽位（待定）；
                                   * BORROWED=源 inode chunk*（非拥有，见 chunk_borrow_source） */
    uint32_t map_count     = 0;   /* 当前映射此页的 PTE 数（按实际新增 PTE 记账，见 ummu_chunk_put）。
                                   * BORROWED 别名只记自己（private host）的 PTE 数，不继承到源 chunk。 */
    uint32_t pin_count     = 0;   /* 钉住计数：DMA pin + #PF 在途映射 pin；>0 时不得迁移/回收/换出（见 pin 语义） */
    uint32_t borrow_count  = 0;   /* 源 chunk 的借用引用计数：被 BORROWED 别名引用的次数；
                                   * >0 时不得迁移/回收/换出/释放（源 truncate/punch/reclaim 必须先清 alias）。
                                   * BORROWED 别名自身保持 0（它不计自己的借用引用）。 */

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

/* BORROWED 别名 → 源 chunk 的集中解码入口；real_address 在其它状态下仍是
 * paddr / swap 槽编码，禁止绕过本函数直接把 BORROWED 的 real_address 当
 * 物理地址或槽编码使用。源 chunk 首版要求 order=0、RESIDENT（见文档）。 */
inline chunk* chunk_borrow_source(const chunk& c) noexcept
{
    if (c.state() != ummu::chunk_state::borrowed || c.real_address == 0)
        return nullptr;
    return reinterpret_cast<chunk*>(static_cast<uintptr_t>(c.real_address));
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
