#pragma once

/*
 * ummu/chunk_account.h — chunk 状态/标志变化时的 vm_stat 集中记账 helper（R5）
 *
 * 所有调用方必须持对应 content_host_t::lock（或已把 chunk 从树中摘除、独占
 * 记录后立即调用 ummu_chunk_release）。目标是让 Cached/Dirty 的写入口唯一：
 *   · kDirty 的置/清必须走 vm_chunk_set_dirty()（禁止直接 add_flag/clear_flag）；
 *   · 新 RESIDENT chunk 入树走 vm_chunk_note_inserted()；
 *   · 删除/释放走 vm_chunk_note_removed()（由 ummu_chunk_release 集中调用）；
 *   · RESIDENT<->SWAPPED 状态提交走 before_swapout/after_swapin helper。
 */

#include <stdint.h>
#include "ummu/chunk.h"
#include "memory/vm_stat.h"

namespace ummu::chunk_account {

inline uint64_t pages_of(const chunk& c)
{
    const uint8_t order = c.order();
    return (order < 63) ? (1ull << order) : 0;
}

/* 与 content_class_t 数值一致（host.h：ANON=0 PRIVATE_FILE=1 INODE=2 BLOCK=3）。 */
inline bool is_cached_class(uint8_t klass)
{
    return klass == 2 || klass == 3;
}

inline bool is_resident_paged(const chunk& c)
{
    return c.state() == ummu::chunk_state::resident && c.real_address != 0;
}

/* 设置/清除 kDirty 并同步 Dirty 计数（仅 RESIDENT 页计入）。 */
inline void set_dirty(chunk* c, bool dirty)
{
    if (c == nullptr) return;
    const bool old = c->has_flag(ummu::chunk_flags::kDirty);
    if (old == dirty) return;
    c->set_flag(ummu::chunk_flags::kDirty, dirty);
    if (!is_resident_paged(*c)) return;
    const uint64_t pages = pages_of(*c);
    if (dirty) vm_stat_dirty_add(pages);
    else vm_stat_dirty_sub(pages);
}

inline void mark_dirty(chunk* c) { set_dirty(c, true); }

/* 新 RESIDENT chunk 入树后调用：Cached（仅 INODE/BLOCK）+ Dirty（若已置位）。 */
inline void note_inserted(uint8_t klass, chunk* c)
{
    if (c == nullptr || !is_resident_paged(*c)) return;
    const uint64_t pages = pages_of(*c);
    if (is_cached_class(klass)) vm_stat_cached_add(pages);
    if (c->has_flag(ummu::chunk_flags::kDirty)) vm_stat_dirty_add(pages);
}

/* chunk 摘树/释放前（或锁外独占后立即）调用：扣 Cached/Dirty 及 Writeback
 * （busy chunk 不应进入 release；防御性扣 Writeback 若仍带 kOnDma）。 */
inline void note_removed(uint8_t klass, const chunk& c)
{
    if (!is_resident_paged(c)) return;
    const uint64_t pages = pages_of(c);
    if (is_cached_class(klass)) vm_stat_cached_sub(pages);
    if (c.has_flag(ummu::chunk_flags::kDirty)) vm_stat_dirty_sub(pages);
    if (c.has_flag(ummu::chunk_flags::kOnDma)) vm_stat_writeback_sub(pages);
}

/* swapout 提交：clunk 仍 RESIDENT 且 real_address 有效；清残留 kDirty 并扣
 * Cached（若为 INODE/BLOCK）。调用后由调用方 set_state(swapped)。 */
inline void before_swapout_commit(uint8_t klass, chunk* c)
{
    if (c == nullptr || !is_resident_paged(*c)) return;
    set_dirty(c, false);
    if (is_cached_class(klass)) vm_stat_cached_sub(pages_of(*c));
}

/* swapin 提交：chunk 已置 RESIDENT/real_address=paddr；加 Cached（若 INODE/BLOCK）。 */
inline void after_swapin_commit(uint8_t klass, chunk* c)
{
    if (c == nullptr || !is_resident_paged(*c)) return;
    if (is_cached_class(klass)) vm_stat_cached_add(pages_of(*c));
}

} // namespace ummu::chunk_account
