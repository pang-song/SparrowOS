#pragma once

/*
 * ummu/swap_internal.h — swap 引擎实现层纯逻辑（draft，内部头；不属于 UABI）
 *
 * 这里只放可宿主单测的零分配纯逻辑：
 *   · interval 校验/排序/逻辑槽域映射（逻辑槽 0 保留为 8B 头）；
 *   · 4K 槽分配器对 BCB_fnd_V5 的护栏包装与位图初始化；
 *   · 请求的跨 interval / max_hw_bytes 预分段（每段一条 kblk::bio，保证
 *     count <= effective max_blocks，gendisk::split 走单片内联零分配）；
 *   · 8B 槽 0 头编解码/校验。
 *
 * 不在本头定义锁或 storage 生命周期；锁与池在 swap.hpp/swap.cpp。
 */

#include <stdint.h>
#include <cerrno>
#include "block_device.hpp"
#include "memory/BCB_fnd_V5.h"

namespace ummu::swap_detail {

/* ── 槽 0 的 8B 固定头（R7.4：与 Linux swap 头 bootbits 0..7 重叠，
 *   不碰 1024/4086 的 Linux 字段；全 0 视为未写，首次 swapon 写入）── */
inline constexpr uint32_t kHeaderMagic0 = 'S';
inline constexpr uint32_t kHeaderMagic1 = 'W';
inline constexpr uint32_t kHeaderMagic2 = 'P';
inline constexpr uint32_t kHeaderMagic3 = 'O';
inline constexpr uint8_t  kHeaderVersion = 1;

inline bool header_is_zero(const uint8_t* bytes)
{
    if (bytes == nullptr) return false;
    for (uint32_t i = 0; i < 8; ++i)
        if (bytes[i] != 0) return false;
    return true;
}

inline void header_encode(uint8_t* bytes)
{
    if (bytes == nullptr) return;
    bytes[0] = static_cast<uint8_t>(kHeaderMagic0);
    bytes[1] = static_cast<uint8_t>(kHeaderMagic1);
    bytes[2] = static_cast<uint8_t>(kHeaderMagic2);
    bytes[3] = static_cast<uint8_t>(kHeaderMagic3);
    bytes[4] = kHeaderVersion;
    bytes[5] = 0;
    bytes[6] = 0;
    bytes[7] = 0;
}

inline bool header_valid(const uint8_t* bytes)
{
    if (bytes == nullptr) return false;
    return bytes[0] == static_cast<uint8_t>(kHeaderMagic0) &&
           bytes[1] == static_cast<uint8_t>(kHeaderMagic1) &&
           bytes[2] == static_cast<uint8_t>(kHeaderMagic2) &&
           bytes[3] == static_cast<uint8_t>(kHeaderMagic3) &&
           bytes[4] == kHeaderVersion &&
           bytes[5] == 0 && bytes[6] == 0 && bytes[7] == 0;
}

/* ── swap_alloc_engine 的模型与位图 ─────────────────────────────────── */

/* M = ceil_log2(pages_count)（至少 0）。 */
inline uint8_t calc_model_order(uint64_t pages_count)
{
    if (pages_count <= 1) return 0;
    uint64_t p = pages_count - 1;
    uint8_t m = 0;
    while (p != 0) {
        ++m;
        p >>= 1;
    }
    return m;
}

/* bitmap 字数：2^(M+1) bits 向上取整到 u64，至少 1 字（M<3 共用 word0）。 */
inline uint64_t alloc_bitmap_words(uint8_t model_order)
{
    if (model_order >= 63) return 0;
    const uint64_t bits = 2ull << model_order;
    uint64_t words = (bits + 63ull) >> 6;
    if (words == 0) words = 1;
    return words;
}

/*
 * 初始化叶子位图：清零后仅 [usable_lo=1, usable_hi=pages_count) 的 order-0
 * 叶子置 FREE=1；slot 0 与尾部 [pages_count, 2^M) 恒 occupied。
 * 之后由调用方 fnd.inherit_init + fold_up_from_leaves。
 */
inline bool init_alloc_bitmap(uint64_t* bitmap, uint64_t words,
                              uint8_t model_order, uint64_t pages_count)
{
    if (bitmap == nullptr || words == 0 || model_order >= 63) return false;
    if (pages_count == 0) return false;
    if (model_order < 63 && pages_count > (1ull << model_order)) return false;
    __builtin_memset(bitmap, 0, words * sizeof(uint64_t));

    const uint64_t leaf_base = 1ull << model_order;
    for (uint64_t slot = 1; slot < pages_count; ++slot) {
        const uint64_t idx = leaf_base + slot;
        const uint64_t wi = idx >> 6;
        if (wi >= words) return false;
        bitmap[wi] |= 1ull << (idx & 63);
    }
    return true;
}

/* 槽分配（调用方持 storage.lock）：对外 base_slot 是 4K 槽号。
 * BCB 内部 offset = base_slot >> order；分配后校验落在 usable 区间，
 * 越界立即回滚并返回 -EIO（内部护栏）。 */
inline int alloc_slot(BCB_fnd_V5& fnd, uint8_t model_order,
                      uint64_t usable_lo, uint64_t usable_hi,
                      uint8_t order, uint64_t* out_base_slot)
{
    if (out_base_slot == nullptr) return -EINVAL;
    *out_base_slot = 0;
    if (order >= 63 || order > model_order) return -ENOMEM;
    if (usable_lo > usable_hi) return -EIO;

    uint8_t base_order = order;
    uint64_t off = 0;
    int rc = fnd.find_candidate(base_order, off);
    if (rc < 0) return rc;                 /* -ENOMEM / -EIO */

    if (base_order > order) {
        rc = fnd.split(base_order, off, order);
        if (rc < 0) return rc;
    }
    const uint64_t node_off = off << (base_order - order);
    rc = fnd.order_occupy_try(order, node_off);
    if (rc < 0) return rc;

    const uint64_t slots = 1ull << order;
    const uint64_t base_slot = node_off << order;
    if (base_slot < usable_lo || base_slot > usable_hi ||
        slots > usable_hi - base_slot) {
        (void)fnd.order_return(order, node_off);
        return -EIO;
    }
    *out_base_slot = base_slot;
    return 0;
}

/* 归还槽（调用方持 storage.lock）：四道护栏缺一不可。
 *   1) order <= model_order 且移位不溢出；
 *   2) 槽对齐 2^order；
 *   3) 区间 [base_slot, base_slot+slots) 完全落在 [usable_lo, usable_hi)；
 *   4) BCB order_return 成功（阶/对齐/重复释放/释放进保留区由底座+本护栏拦）。 */
inline int free_slot(BCB_fnd_V5& fnd, uint8_t model_order,
                     uint64_t usable_lo, uint64_t usable_hi,
                     uint8_t order, uint64_t base_slot)
{
    if (order >= 63 || order > model_order) return -EINVAL;
    const uint64_t slots = 1ull << order;
    if ((base_slot & (slots - 1)) != 0) return -EINVAL;
    if (base_slot < usable_lo || base_slot > usable_hi ||
        slots > usable_hi - base_slot) {
        return -EINVAL;
    }
    int rc = fnd.order_return(order, base_slot >> order);
    if (rc < 0) return rc;
    return 0;
}

/* ── interval 校验 / 排序 / 逻辑槽域 ───────────────────────────────── */

struct interval_desc_t {
    kblk::block_device* blk = nullptr;
    uint64_t pages_count = 0;
    uint64_t in_blk_base_lba = 0;
    uint64_t logical_page_base = 0;
    uint32_t lbs = 0;
    uint64_t blocks_per_page = 0;
    uint64_t max_blocks_eff = 0;
    uint64_t disk_start_lba = 0;
    uint64_t disk_nr_lbas = 0;
};

/* 校验单个 swap_interval_t（blk 窗口/对齐/容量/LBS/max_hw），并填 geom。 */
inline int validate_interval(kblk::block_device* blk, uint64_t pages_count,
                             uint64_t in_blk_base_lba, interval_desc_t* out)
{
    if (blk == nullptr || out == nullptr) return -EINVAL;
    kblk::gendisk* disk = blk->disk();
    if (disk == nullptr || !blk->bound()) return -EINVAL;

    const kblk::limits& L = disk->get_limits();
    const uint32_t lbs = L.logical_block_size;
    if (lbs != 512 && lbs != 1024 && lbs != 2048 && lbs != 4096)
        return -EINVAL;
    if ((4096u % lbs) != 0) return -EINVAL;
    if (L.max_hw_bytes < lbs) return -EINVAL;
    if (pages_count == 0) return -EINVAL;

    const uint64_t cap = disk->capacity_lbas();
    const uint64_t win_start = blk->start_lba();
    const uint64_t win_nr = blk->nr_lbas();
    if (win_nr == 0) return -EINVAL;
    if (win_start > cap || win_nr > cap - win_start) return -EINVAL;

    const uint64_t bps = 4096ull / lbs;
    if (pages_count > UINT64_MAX / bps) return -EINVAL;
    const uint64_t blocks = pages_count * bps;
    if (in_blk_base_lba > win_nr || blocks > win_nr - in_blk_base_lba)
        return -EINVAL;

    /* effective max blocks：与 gendisk::split 完全同公式，不另写一套。 */
    uint64_t max_blocks = L.max_hw_bytes / lbs;
    if (L.dma_alignment > lbs) {
        const uint64_t align_blocks = static_cast<uint64_t>(L.dma_alignment) / lbs;
        if (align_blocks > 1) {
            const uint64_t rounded = (max_blocks / align_blocks) * align_blocks;
            if (rounded > 0) max_blocks = rounded;
        }
    }
    if (max_blocks == 0) return -EINVAL;
    if (max_blocks > 0xFFFFFFFFull) max_blocks = 0xFFFFFFFFull;

    out->blk = blk;
    out->pages_count = pages_count;
    out->in_blk_base_lba = in_blk_base_lba;
    out->logical_page_base = 0;
    out->lbs = lbs;
    out->blocks_per_page = bps;
    out->max_blocks_eff = max_blocks;
    out->disk_start_lba = win_start + in_blk_base_lba;
    out->disk_nr_lbas = blocks;
    return 0;
}

inline int compare_intervals(const interval_desc_t& a, const interval_desc_t& b)
{
    if (a.in_blk_base_lba != b.in_blk_base_lba)
        return a.in_blk_base_lba < b.in_blk_base_lba ? -1 : 1;
    if (a.blk != b.blk) {
        kblk::gendisk* da = a.blk ? a.blk->disk() : nullptr;
        kblk::gendisk* db = b.blk ? b.blk->disk() : nullptr;
        if (da != db) {
            const uintptr_t ua = reinterpret_cast<uintptr_t>(da);
            const uintptr_t ub = reinterpret_cast<uintptr_t>(db);
            return ua < ub ? -1 : 1;
        }
        const uintptr_t ua = reinterpret_cast<uintptr_t>(a.blk);
        const uintptr_t ub = reinterpret_cast<uintptr_t>(b.blk);
        return ua < ub ? -1 : 1;
    }
    return 0;
}

inline void sort_intervals(interval_desc_t* arr, uint32_t n)
{
    if (arr == nullptr || n < 2) return;
    for (uint32_t i = 1; i < n; ++i) {
        interval_desc_t key = arr[i];
        uint32_t j = i;
        while (j > 0 && compare_intervals(arr[j - 1], key) > 0) {
            arr[j] = arr[j - 1];
            --j;
        }
        arr[j] = key;
    }
}

/* 输入区间不得重叠（gendisk 坐标）；随后按序累加逻辑槽域。
 * 逻辑槽 0 保留，因此 pages_count 含头槽；total 必须不超过 56-bit 槽域。 */
inline int finalize_intervals(interval_desc_t* arr, uint32_t n,
                              uint64_t* out_total_pages)
{
    if (arr == nullptr || n == 0 || out_total_pages == nullptr) return -EINVAL;

    for (uint32_t i = 0; i < n; ++i) {
        for (uint32_t j = i + 1; j < n; ++j) {
            if (arr[i].blk->disk() != arr[j].blk->disk()) continue;
            const uint64_t ai = arr[i].disk_start_lba;
            const uint64_t aj = arr[j].disk_start_lba;
            const uint64_t ae = ai + arr[i].disk_nr_lbas;
            const uint64_t be = aj + arr[j].disk_nr_lbas;
            if (ai < be && aj < ae) return -EINVAL;
        }
    }

    uint64_t total = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (arr[i].pages_count > UINT64_MAX - total) return -EINVAL;
        arr[i].logical_page_base = total;
        total += arr[i].pages_count;
        if (total > (1ull << 56)) return -EINVAL;
    }
    *out_total_pages = total;
    return 0;
}

inline int resolve_slot(const interval_desc_t* arr, uint32_t n,
                        uint64_t slot, kblk::block_device** out_blk,
                        uint64_t* out_lba, uint64_t* out_max_lba)
{
    if (arr == nullptr || n == 0 || out_blk == nullptr || out_lba == nullptr)
        return -EINVAL;
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        const uint32_t mid = lo + ((hi - lo) >> 1);
        if (arr[mid].logical_page_base <= slot) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0) return -EINVAL;
    const uint32_t idx = lo - 1;
    const interval_desc_t& iv = arr[idx];
    if (slot < iv.logical_page_base ||
        slot - iv.logical_page_base >= iv.pages_count)
        return -EINVAL;
    const uint64_t pos = slot - iv.logical_page_base;
    const uint64_t lba = iv.in_blk_base_lba + pos * iv.blocks_per_page;
    if (out_blk != nullptr) *out_blk = iv.blk;
    if (out_lba != nullptr) *out_lba = lba;
    if (out_max_lba != nullptr)
        *out_max_lba = iv.in_blk_base_lba + iv.pages_count * iv.blocks_per_page;
    return 0;
}

/* ── 预分段游标：按 interval + max_hw_bytes 切成单条 bio ───────────── */

struct segment_cursor_t {
    const interval_desc_t* intervals = nullptr;
    uint32_t count = 0;
    uint32_t interval_idx = 0;
    uint64_t base_slot = 0;
    uint64_t paddr_base = 0;
    uint64_t byte_pos = 0;
    uint64_t total_bytes = 0;
    bool error = false;
};

struct bio_segment_t {
    uint32_t interval_idx = 0;
    kblk::block_device* blk = nullptr;
    uint64_t lba = 0;
    uint32_t blocks = 0;
    uint64_t byte_off = 0;
    uint64_t bytes = 0;
    uint64_t paddr = 0;
};

inline int segment_cursor_init(const interval_desc_t* intervals, uint32_t count,
                               uint64_t base_slot, uint8_t order,
                               uint64_t paddr_base, segment_cursor_t* cur)
{
    if (intervals == nullptr || count == 0 || cur == nullptr) return -EINVAL;
    if (order >= 52) return -EINVAL;
    const uint64_t slots = 1ull << order;
    if (base_slot > UINT64_MAX - slots) return -EINVAL;
    cur->intervals = intervals;
    cur->count = count;
    cur->interval_idx = 0;
    cur->base_slot = base_slot;
    cur->paddr_base = paddr_base;
    cur->byte_pos = 0;
    cur->total_bytes = slots * 4096ull;
    cur->error = false;
    return 0;
}

/* 取下一段；返回 false 表示自然结束（cur->error 为 false）或越界错误。 */
inline bool segment_next(segment_cursor_t* cur, bio_segment_t* out)
{
    if (cur == nullptr || out == nullptr) return false;
    if (cur->byte_pos >= cur->total_bytes) return false;

    const uint64_t global_slot = cur->base_slot + (cur->byte_pos >> 12);
    for (;;) {
        if (cur->interval_idx >= cur->count) {
            cur->error = true;
            return false;
        }
        const interval_desc_t& iv = cur->intervals[cur->interval_idx];
        if (global_slot >= iv.logical_page_base + iv.pages_count) {
            ++cur->interval_idx;
            continue;
        }
        if (global_slot < iv.logical_page_base) {
            cur->error = true;
            return false;
        }
        break;
    }

    const interval_desc_t& iv = cur->intervals[cur->interval_idx];
    const uint64_t pos_in_page = cur->byte_pos & 4095ull;
    if (iv.pages_count > (UINT64_MAX >> 12)) {
        cur->error = true;
        return false;
    }
    const uint64_t iv_total_bytes = iv.pages_count * 4096ull;
    const uint64_t iv_off =
        (global_slot - iv.logical_page_base) * 4096ull + pos_in_page;
    if (iv_off >= iv_total_bytes || iv.lbs == 0) {
        cur->error = true;
        return false;
    }
    const uint64_t iv_rem = iv_total_bytes - iv_off;
    const uint64_t req_rem = cur->total_bytes - cur->byte_pos;

    uint64_t cap_bytes = 0;
    if (iv.max_blocks_eff >= iv.blocks_per_page) {
        const uint64_t whole_pages = iv.max_blocks_eff / iv.blocks_per_page;
        if (whole_pages > (UINT64_MAX >> 12)) {
            cur->error = true;
            return false;
        }
        cap_bytes = whole_pages * 4096ull;
    } else {
        if (iv.max_blocks_eff > UINT64_MAX / iv.lbs) {
            cur->error = true;
            return false;
        }
        cap_bytes = iv.max_blocks_eff * iv.lbs;
        const uint64_t page_rem = 4096ull - pos_in_page;
        if (cap_bytes > page_rem) cap_bytes = page_rem;
    }
    if (cap_bytes == 0) {
        cur->error = true;
        return false;
    }

    uint64_t take = cap_bytes;
    if (take > iv_rem) take = iv_rem;
    if (take > req_rem) take = req_rem;
    if (take == 0 || (take % iv.lbs) != 0) {
        cur->error = true;
        return false;
    }
    const uint64_t blocks64 = take / iv.lbs;
    if (blocks64 == 0 || blocks64 > 0xFFFFFFFFull) {
        cur->error = true;
        return false;
    }

    out->interval_idx = cur->interval_idx;
    out->blk = iv.blk;
    out->lba = iv.in_blk_base_lba + (iv_off / iv.lbs);
    out->blocks = static_cast<uint32_t>(blocks64);
    out->byte_off = cur->byte_pos;
    out->bytes = take;
    out->paddr = cur->paddr_base + cur->byte_pos;

    cur->byte_pos += take;
    return true;
}

inline int count_bios(const interval_desc_t* intervals, uint32_t count,
                      uint64_t base_slot, uint8_t order, uint32_t* out_count)
{
    if (out_count == nullptr) return -EINVAL;
    segment_cursor_t cur{};
    int rc = segment_cursor_init(intervals, count, base_slot, order, 0, &cur);
    if (rc != 0) return rc;
    uint32_t n = 0;
    for (;;) {
        bio_segment_t seg{};
        if (!segment_next(&cur, &seg)) {
            if (cur.error) return -EINVAL;
            break;
        }
        if (n == 0xFFFFFFFFu) return -EINVAL;
        ++n;
    }
    *out_count = n;
    return 0;
}

} // namespace ummu::swap_detail
