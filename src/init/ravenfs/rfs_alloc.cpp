/**
 * rfs_alloc.cpp — 裁剪版 RavenFS 的分配器实现（W2）
 *
 * 两件东西（设计方 2026-10-28 二次拍板）：
 *   ① blk_allocator — block 位图**窗口**分配器：位图内存态 = 单个 4K 窗
 *      （1 盘上位图块 = 32768 bit = 128MiB 数据区）+ 单调 hint。换窗前
 *      dirty 必先回写；free 直接切窗清位（无懒返还、无批量状态）；跨窗 run
 *      按窗边界分段循环处理。盘上位图格式零改动。
 *   ② fr_allocator — inode 数据面空闲区间（扁快照）内存态：装载 / 分配 / 写回。
 *
 * 参考实现只读参考（ravenfs/juvenile_god），本文件不复用其类与容器。
 */
#include "init/ravenfs/rfs_internal.h"
#include "ravenfs/magics.h"

namespace rfs {

/* 位图窗口 = 1 个 4K 盘上位图块：与 rfs_internal.h 的 fs_block_bytes 锁死同源 */
static_assert(fs_block_bytes == bitmap_window_bytes, "位图窗口必须恰为 1 个 FS_block");

namespace {

inline uint64_t min_u64(uint64_t a, uint64_t b) { return (a < b) ? a : b; }

} // namespace

/* ════════════════════════════════════════════════════════════════
 * blk_allocator — block 位图窗口分配器
 * ════════════════════════════════════════════════════════════════ */
bool blk_allocator::init(mount* m)
{
    shutdown();
    if (m == nullptr) return false;
    if (m->g.bitmap_start == 0 || m->g.bitmap_blocks == 0) return false;

    /* 数据区首块 = 结构区上界：root dentry 叶（2 块）/ inode 平面 direct 段 /
     * fr 快照区三者取最大。mkfs 的 Backup SB 散布在数据区里、位图恒标 used，
     * 分配扫描会自然跳过，不计入结构区上界。 */
    uint64_t ds = m->g.inode_plane_base + m->g.inode_pieces * 2;
    const uint64_t fr_end = m->fr_alloc_.region_base() + m->fr_alloc_.region_blocks();
    if (fr_end > ds) ds = fr_end;
    if (m->g.root_dentry_blk + 2 > ds) ds = m->g.root_dentry_blk + 2;
    if (ds >= m->g.bitmap_start) return false;   /* 几何自相矛盾：结构区吃光数据区 */

    m_          = m;
    data_start_ = ds;
    data_end_   = m->g.bitmap_start;
    hint_       = ds;    /* hint 初值 = 数据区首块（随分配单调推进，free 不回退） */
    return true;
}

void blk_allocator::shutdown()
{
    if (m_ != nullptr) {
        /* 兜底 best-effort 落盘：dirty 窗丢弃会造成「盘面标空闲、run 已外发」
         * 的双引用风险，与 §5.1「只允许泄漏」纪律相悖——能落则落，失败只泄漏。 */
        (void)sync();
    }
    platform_dma_free(win_mem_);
    win_mem_    = dma_mem{};
    win_        = nullptr;
    win_idx_    = 0;
    win_valid_  = false;
    dirty_      = false;
    m_          = nullptr;
    hint_       = 0;
    data_start_ = 0;
    data_end_   = 0;
}

bool blk_allocator::load_window(uint64_t win)
{
    if (m_ == nullptr) return false;
    if (win_valid_ && win == win_idx_) return true;

    /* 淘汰纪律：载入新窗前，旧窗 dirty 必先回写 */
    if (win_valid_ && dirty_) {
        if (!m_->io_.write_block(m_->g.bitmap_start + win_idx_, win_)) return false;
        dirty_ = false;
    }
    if (!win_mem_.valid()) {   /* 惰性拿窗口页：恰好 1 页 */
        if (!platform_dma_alloc(bitmap_window_bytes, 4096, &win_mem_)) return false;
        win_ = static_cast<uint8_t*>(win_mem_.va);
    }
    if (!m_->io_.read_block(m_->g.bitmap_start + win, win_)) return false;
    win_idx_   = win;
    win_valid_ = true;
    return true;
}

int blk_allocator::sync()
{
    if (m_ == nullptr) return RC_ERR_STATE;
    if (!win_valid_ || !dirty_) return RC_OK;
    if (!m_->io_.write_block(m_->g.bitmap_start + win_idx_, win_)) return RC_ERR_IO;
    dirty_ = false;
    return RC_OK;
}

/**
 * 在 [from, to) 内找首个长度 ≥ need 的连续空闲 run（不落窗、不标位）。
 * 扫描按窗分段推进：游标越过窗边界即切窗换入（此阶段窗口不 dirty）。
 * 整字（64bit）快扫 + 混杂字逐位，兼顾 32GiB 卷的回扫开销。
 */
int blk_allocator::find_free_run(uint64_t need, uint64_t from, uint64_t to, uint64_t* out)
{
    if (from >= to) return RC_ERR_NO_BLOCK;

    uint64_t run_start = from;
    uint64_t run_len   = 0;
    uint64_t i = from;

    while (i < to) {
        const uint64_t win  = i / bitmap_window_bits;
        const uint64_t woff = win * bitmap_window_bits;
        const uint64_t win_scan_end = min_u64(to, woff + bitmap_window_bits);
        if (!load_window(win)) return RC_ERR_IO;
        const uint64_t seg_bits = win_scan_end - woff;   /* 本窗可扫位数 */

        while (i < win_scan_end) {
            const uint64_t li = i - woff;                /* 窗内位偏移 */
            uint64_t nbits = 0;
            bool     chunk_free = false;

            if ((li & 63u) == 0 && li + 64 <= seg_bits) {
                uint64_t w;
                __builtin_memcpy(&w, win_ + (li >> 3), 8);   /* 窗页 4K 对齐，整字对齐读 */
                if (w == ~0ULL) { run_len = 0; i += 64; run_start = i; continue; }
                if (w != 0) {   /* 混杂字：逐位处理 */
                    for (uint64_t b = 0; b < 64; ++b) {
                        const uint64_t p = i + b;
                        if ((win_[(p - woff) >> 3] >> ((p - woff) & 7)) & 1u) {
                            run_len = 0;
                            run_start = p + 1;
                        } else if (++run_len >= need) {
                            *out = run_start;
                            return RC_OK;
                        }
                    }
                    i += 64;
                    continue;
                }
                nbits = 64;
                chunk_free = true;
            } else {
                nbits = 1;
                chunk_free = ((win_[li >> 3] >> (li & 7)) & 1u) == 0;
            }

            if (chunk_free) {
                run_len += nbits;
                if (run_len >= need) { *out = run_start; return RC_OK; }
            } else {
                run_len = 0;
                run_start = i + nbits;
            }
            i += nbits;
        }
    }
    return RC_ERR_NO_BLOCK;
}

/** 把 [base, base+count) 置 used / 清 free；按窗边界分段，段内首/尾字节用掩码。 */
int blk_allocator::mark_range(uint64_t base, uint64_t count, bool used)
{
    const uint64_t end = base + count;
    uint64_t i = base;
    while (i < end) {
        const uint64_t win  = i / bitmap_window_bits;
        const uint64_t woff = win * bitmap_window_bits;
        if (!load_window(win)) return RC_ERR_IO;
        const uint64_t seg_end = min_u64(end, woff + bitmap_window_bits);

        const uint64_t lo = i - woff;            /* 段首窗内位 */
        const uint64_t hi = seg_end - woff;      /* 段尾窗内位（开） */
        const uint64_t fb = lo >> 3;
        const uint64_t lb = (hi - 1) >> 3;
        const uint8_t head_mask = (uint8_t)(0xFFu << (lo & 7));
        const uint8_t tail_mask = (uint8_t)(0xFFu >> (7 - ((hi - 1) & 7)));

        if (fb == lb) {
            const uint8_t m = (uint8_t)(head_mask & tail_mask);
            if (used) win_[fb] |= m; else win_[fb] &= (uint8_t)~m;
        } else if (used) {
            win_[fb] |= head_mask;
            __builtin_memset(win_ + fb + 1, 0xFF, (size_t)(lb - fb - 1));
            win_[lb] |= tail_mask;
        } else {
            win_[fb] &= (uint8_t)~head_mask;
            __builtin_memset(win_ + fb + 1, 0x00, (size_t)(lb - fb - 1));
            win_[lb] &= (uint8_t)~tail_mask;
        }
        dirty_ = true;
        i = seg_end;
    }
    return RC_OK;
}

/**
 * 在 [base, base+count) 内找**首个占用位**（occupy_tail 前缀认领的半程）。
 * @return false = 窗口 I/O 失败；true 且 *off = 相对偏移（无占用位时 = count）。
 * 整字快扫只看段内位（段界 = min(区间尾, 窗尾)），不得越段取样。
 */
bool blk_allocator::first_used(uint64_t base, uint64_t count, uint64_t* off)
{
    const uint64_t end = base + count;
    uint64_t i = base;
    while (i < end) {
        const uint64_t win  = i / bitmap_window_bits;
        const uint64_t woff = win * bitmap_window_bits;
        if (!load_window(win)) return false;
        const uint64_t seg_end  = min_u64(end, woff + bitmap_window_bits);
        const uint64_t seg_bits = seg_end - woff;

        uint64_t p = i;
        while (p < seg_end) {
            const uint64_t lp = p - woff;
            if ((lp & 63u) == 0 && lp + 64 <= seg_bits) {
                uint64_t w;
                __builtin_memcpy(&w, win_ + (lp >> 3), 8);
                if (w != 0) {
                    for (uint64_t b = 0; b < 64; ++b) {
                        if ((w >> b) & 1u) { *off = (p + b) - base; return true; }
                    }
                }
                p += 64;
            } else {
                if ((win_[lp >> 3] >> (lp & 7)) & 1u) { *off = p - base; return true; }
                ++p;
            }
        }
        i = seg_end;
    }
    *off = count;
    return true;
}

int blk_allocator::alloc_contiguous(uint64_t count, uint64_t* base)
{
    if (m_ == nullptr || base == nullptr) return RC_ERR_STATE;
    if (count == 0) return RC_ERR_STATE;
    if (count > data_end_ - data_start_) return RC_ERR_NO_BLOCK;   /* 需求超数据区 */

    /* hint 夹紧到数据区（正常恒真；防御性收敛，绝不指回结构区） */
    if (hint_ < data_start_ || hint_ > data_end_) hint_ = data_start_;

    /* 两遍扫描：① 从 hint 顺扫到数据区尾 ② 从数据区首块回扫到 hint */
    const uint64_t pass_from[2] = { hint_, data_start_ };
    const uint64_t pass_to[2]   = { data_end_, hint_ };
    for (int p = 0; p < 2; ++p) {
        uint64_t found = 0;
        const int rc = find_free_run(count, pass_from[p], pass_to[p], &found);
        if (rc == RC_ERR_IO) return rc;
        if (rc != RC_OK) continue;

        const int mrc = mark_range(found, count, true);   /* 先标 used：崩溃只泄漏不双发 */
        if (mrc != RC_OK) return mrc;
        *base = found;
        if (found + count > hint_) hint_ = found + count;  /* 单调推进 */
        return RC_OK;
    }
    return RC_ERR_NO_BLOCK;
}

int blk_allocator::occupy_tail(uint64_t after_base, uint64_t count, uint64_t* got)
{
    if (m_ == nullptr || got == nullptr) return RC_ERR_STATE;
    if (count == 0) return RC_ERR_STATE;
    *got = 0;

    const uint64_t tail = after_base + 1;                 /* 物理尾的紧邻块 */
    if (tail < data_start_) return RC_ERR_STATE;           /* 结构区禁占 */
    if (tail >= data_end_) return RC_ERR_NO_BLOCK;         /* 物理尾已在数据区尽头 */

    /* 前缀认领（对齐真 block_occupy_soft）：能占多少占多少，遇首个占用位即止。
     * 请求跨出数据区尾时按可用量收敛（越界块本属位图/结构区，恒 used）。 */
    uint64_t avail = data_end_ - tail;
    const uint64_t want = (count < avail) ? count : avail;

    uint64_t off = 0;
    if (!first_used(tail, want, &off)) return RC_ERR_IO;   /* 窗口 I/O 失败 */
    if (off == 0) return RC_ERR_NO_BLOCK;                  /* 一位未占（前缀断在首块） */

    const int rc = mark_range(tail, off, true);
    if (rc != RC_OK) return rc;
    *got = off;                                            /* ∈ [1, count]，调用方必须检查 */
    if (tail + off > hint_) hint_ = tail + off;
    return RC_OK;
}

int blk_allocator::free_run(uint64_t base, uint64_t count)
{
    if (m_ == nullptr) return RC_ERR_STATE;
    if (count == 0) return RC_ERR_STATE;
    if (base < data_start_ || base + count > data_end_) return RC_ERR_STATE;  /* 结构区禁碰 */

    /* 目标不在窗内 = 直接切窗过去清位（无懒返还）；hint 不回退 */
    return mark_range(base, count, false);
}

/* ════════════════════════════════════════════════════════════════
 * fr_allocator — inode 数据面空闲区间（扁快照）
 * ════════════════════════════════════════════════════════════════ */
int fr_allocator::load(mount* m)
{
    shutdown();
    if (m == nullptr) return RC_ERR_STATE;
    if (!RFS_IDP_FR_CTL_RSV0_OK(m->sb.inode_data_fr_ctl)) return RC_ERR_STATE;

    const uint64_t base = RFS_IDP_FR_CTL_PTR(m->sb.inode_data_fr_ctl);
    if (base == RFS_IDP_FR_CTL_PTR_INVALID) return RC_ERR_STATE;   /* 有效 FS 恒有 fr 区 */

    uint8_t page[fs_block_bytes];
    if (!m->io_.read_block(base, page)) return RC_ERR_IO;

    inode_data_fr_snapshot_hdr h;
    __builtin_memcpy(&h, page, sizeof(h));

    if (h.magic[0] != INODE_DATA_FR_SNAPSHOT_MAGIC1 ||
        h.magic[1] != INODE_DATA_FR_SNAPSHOT_MAGIC2 ||
        h.magic[2] != INODE_DATA_FR_SNAPSHOT_MAGIC3 ||
        h.magic[3] != INODE_DATA_FR_SNAPSHOT_MAGIC4) {
        platform_log("ravenfs: fr snapshot magic mismatch at block=%lu",
                     (unsigned long)base);
        return RC_ERR_MAGIC;
    }
    /* 条目数与 SB 交叉校验（盘侧契约：hdr.entry_count == SB.inode_data_fr_count） */
    if (h.entry_count != RFS_IDP_FR_COUNT(m->sb.inode_data_fr_count)) {
        platform_log("ravenfs: fr entry_count=%lu ≠ SB.inode_data_fr_count=%lu",
                     (unsigned long)h.entry_count,
                     (unsigned long)RFS_IDP_FR_COUNT(m->sb.inode_data_fr_count));
        return RC_ERR_STATE;
    }
    if (h.entry_count > fr_mem_max_entries) return RC_ERR_NOT_SUPPORTED;

    /* crc32：hdr.crc32 置零后覆盖 hdr + 全部有效条目（与盘侧 mkfs/sbinfo 同口径） */
    {
        const uint32_t stored = h.crc32;
        h.crc32 = 0;
        __builtin_memcpy(page, &h, sizeof(h));   /* 置零后的 hdr 回页 */
        const uint64_t span = sizeof(h) + h.entry_count * sizeof(entries_[0]);
        const uint32_t calc = crc32_compute(page, span);
        h.crc32 = stored;
        __builtin_memcpy(page, &h, sizeof(h));   /* 原 hdr 复位，供条目拷贝 */
        if (calc != stored) {
            platform_log("ravenfs: fr snapshot crc mismatch at block=%lu (stored=%#x calc=%#x)",
                         (unsigned long)base, (unsigned)stored, (unsigned)calc);
            return RC_ERR_CRC;
        }
    }

    /* 条目校验 + 拷入内存态：区间互不重叠、升序、落在 [0, inode_count) 内 */
    uint64_t prev_end = 0;
    for (uint64_t i = 0; i < h.entry_count; ++i) {
        inode_dataplane_coordinate_free_range_t ent;
        __builtin_memcpy(&ent, page + sizeof(h) + i * sizeof(ent), sizeof(ent));
        if (ent.len == 0 || ent.base < prev_end || ent.base + ent.len > m->inode_count()) {
            platform_log("ravenfs: fr entry %lu invalid (base=%lu len=%lu prev_end=%lu)",
                         (unsigned long)i, (unsigned long)ent.base,
                         (unsigned long)ent.len, (unsigned long)prev_end);
            return RC_ERR_STATE;
        }
        entries_[i] = ent;
        prev_end = ent.base + ent.len;
    }

    /* 区块数由 hdr.capacity 推导（[0:64) hdr + capacity×16B 条目，向上取整到块） */
    const uint64_t blocks = (sizeof(h) + h.capacity * sizeof(entries_[0])
                             + fs_block_bytes - 1) / fs_block_bytes;
    if (blocks == 0 || base + blocks > m->g.bitmap_start) return RC_ERR_STATE;

    m_            = m;
    entry_count_  = h.entry_count;
    region_base_   = base;
    region_blocks_ = blocks;
    capacity_      = h.capacity;
    loaded_        = true;
    dirty_         = false;
    return RC_OK;
}

int fr_allocator::alloc(uint64_t count, uint64_t* ino)
{
    if (m_ == nullptr || !loaded_ || ino == nullptr) return RC_ERR_STATE;
    if (count == 0) return RC_ERR_STATE;

    for (uint64_t i = 0; i < entry_count_; ++i) {
        if (entries_[i].len < count) continue;
        *ino = entries_[i].base;
        entries_[i].base += count;
        entries_[i].len  -= count;
        if (entries_[i].len == 0) {   /* 条目耗尽：左移压缩 */
            for (uint64_t j = i + 1; j < entry_count_; ++j) entries_[j - 1] = entries_[j];
            --entry_count_;
        }
        dirty_ = true;
        return RC_OK;
    }
    return RC_ERR_NO_INODE;
}

int fr_allocator::sync()
{
    if (m_ == nullptr || !loaded_) return RC_ERR_STATE;
    if (!dirty_) return RC_OK;
    /* 换区扩容（条目数超出本区容量）推迟：trimmed 范围内 unlink 不做、fr 条目
     * 只缩不增，mkfs 起步容量即足够；真发生只报错不猜。 */
    if (entry_count_ > capacity_) return RC_ERR_NOT_SUPPORTED;

    uint8_t page[fs_block_bytes];
    __builtin_memset(page, 0, sizeof(page));

    inode_data_fr_snapshot_hdr h;
    __builtin_memset(&h, 0, sizeof(h));
    h.magic[0]   = INODE_DATA_FR_SNAPSHOT_MAGIC1;
    h.magic[1]   = INODE_DATA_FR_SNAPSHOT_MAGIC2;
    h.magic[2]   = INODE_DATA_FR_SNAPSHOT_MAGIC3;
    h.magic[3]   = INODE_DATA_FR_SNAPSHOT_MAGIC4;
    h.entry_count = entry_count_;
    h.capacity    = capacity_;
    __builtin_memcpy(page, &h, sizeof(h));
    __builtin_memcpy(page + sizeof(h), entries_, entry_count_ * sizeof(entries_[0]));

    h.crc32 = crc32_compute(page, sizeof(h) + entry_count_ * sizeof(entries_[0]));
    __builtin_memcpy(page, &h, sizeof(h));   /* 带 crc 的 hdr 落回页首 */

    if (!m_->io_.write_block(region_base_, page)) return RC_ERR_IO;

    /* 条目数有变：单块写 SB 提交（先写快照区、再换 SB 指针/计数，掉电只孤儿不错配） */
    if (entry_count_ != RFS_IDP_FR_COUNT(m_->sb.inode_data_fr_count)) {
        RFS_IDP_FR_SET_COUNT(m_->sb.inode_data_fr_count, entry_count_);
        m_->sb.crc32 = 0;
        m_->sb.crc32 = crc32_compute(&m_->sb, sizeof(m_->sb));
        const uint64_t per = fs_block_bytes / m_->io_.lbs();
        if (per == 0 || !m_->io_.write_lba(0, per, &m_->sb)) return RC_ERR_IO;
    }

    dirty_ = false;
    return RC_OK;
}

void fr_allocator::shutdown()
{
    if (m_ != nullptr && loaded_ && dirty_) {
        (void)sync();   /* 兜底 best-effort：dirty 快照能落则落，失败只泄漏 */
    }
    m_            = nullptr;
    entry_count_  = 0;
    region_base_  = 0;
    region_blocks_ = 0;
    capacity_     = 0;
    loaded_       = false;
    dirty_        = false;
}

} // namespace rfs
