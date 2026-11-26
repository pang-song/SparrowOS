/**
 * rfs_alloc.cpp — 裁剪版 RavenFS 的 inode 数据面 fr 分配器实现（W2 / W7.5）
 *
 * 2026-11-18（W4 换芯）：**block 位图窗口分配器 blk_allocator 已整体删除**。
 * 块操作改走 mount 的 blk_* 包装 → `blk_group`（单分片、位图全量常驻，
 * 见 rfs_internal.h 的 mount 分配器内存态注释）；本文件只保留 fr。
 *
 * fr_allocator — inode 数据面空闲区间（扁快照）内存态：装载 / 分配 / 写回。
 *
 * W7.5（inode 数据面 direct+tree + fr 用尽扩容）：
 *   · 位图分配器拆出 **两个下界**：`meta_floor_`（不可搬迁 = inode 数据面物理
 *     上界，free/occupy_tail 的硬 guard）与 `data_start_`（扫描起点，含当前
 *     fr 快照区 / root dentry，偏保守）。旧 fr 区 / 旧 dentry 根是可回收的
 *     元数据空洞，不能永久钉死（「物理尾邻接 grow」与 fr 换区依赖这一点）。
 *   · fr 快照支持**多块**（capacity = 条目数），条目数变化或片数变化时**换区**
 *     + SB 一次换指针（掉电只剩孤儿区 = 泄漏，不会出现「旧 pieces + 越界 fr」）。
 *   · sync() 成为元数据提交的唯一编排点（映射树 → 快照 → 位图 → flush → SB）。
 *
 * 参考实现只读参考（ravenfs/juvenile_god），本文件不复用其类与容器。
 */
#include "init/ravenfs/rfs_internal.h"
#include "ravenfs/magics.h"

namespace rfs {

/* ════════════════════════════════════════════════════════════════
 * fr_allocator — inode 数据面空闲区间（主从双红黑树，忠实翻译上帝类）
 *   god 对位：ravenfs/juvenile_god/fs_allocator.cpp · inode_data_plane_t
 *   （pos_/size_ 双树 + fr_free_ + alloc_locked/free_inode/dump_fr）
 * ════════════════════════════════════════════════════════════════ */

/* 主树序：base 唯一（god fs_pos_less 只看 base）。 */
int cmp_fr_pos(const fr_interval& a, const fr_interval& b)
{
    if (a.base < b.base) return -1;
    if (a.base > b.base) return 1;
    return 0;
}

/* 从树序：(len, base) 全序（god 从树复合序对位；同 len 内 base 升序 = best-fit 平局取小）。 */
int cmp_fr_size(const fr_interval& a, const fr_interval& b)
{
    if (a.len != b.len) return (a.len < b.len) ? -1 : 1;
    if (a.base < b.base) return -1;
    if (a.base > b.base) return 1;
    return 0;
}

/* 成对插入：主树先（唯一真相源）、从树后（派生索引）——god insert_both 对位。 */
bool fr_allocator::insert_both(uint64_t base, uint64_t len)
{
    const fr_interval iv{base, len};
    if (!pos_.insert(iv)) return false;              /* base 重复 = 契约违反 */
    if (!size_.insert(iv)) { pos_.erase(iv); return false; }
    ++entry_count_;
    dirty_ = true;
    return true;
}

/* 成对摘除：从树先、主树后——god erase_both 的纪律对位。 */
bool fr_allocator::erase_both(const fr_interval& iv)
{
    if (!size_.erase(iv)) return false;
    if (!pos_.erase(iv)) return false;
    --entry_count_;
    dirty_ = true;
    return true;
}

int fr_allocator::load(mount* m)
{
    shutdown();
    if (m == nullptr) return RC_ERR_STATE;

    /* 树的节点内存属于核心堆账：绑定注入堆后才允许插入（见 rfs_alloc.h
     * fr_pos_tree 的注释）。没有堆直接拒绝，不退回 ::operator new。 */
    const heap_env_t* tree_heap = m->heap();
    if (tree_heap == nullptr || tree_heap->alloc == nullptr)
        return RC_ERR_STATE;
    pos_.bind_heap(tree_heap);
    size_.bind_heap(tree_heap);

    if (!RFS_IDP_FR_CTL_RSV0_OK(m->sb.inode_data_fr_ctl)) return RC_ERR_STATE;

    const uint64_t base = RFS_IDP_FR_CTL_PTR(m->sb.inode_data_fr_ctl);
    if (base == RFS_IDP_FR_CTL_PTR_INVALID) return RC_ERR_STATE;   /* 有效 FS 恒有 fr 区 */

    /* 块头先按单块读（hdr 恒在首 64B），再据此决定整段块数（W7.5 多块快照）。
     * 用 io 的 4K DMA 暂存页，避免在调用栈上摊 4K 块缓冲。 */
    uint8_t* page = nullptr;
    if (!m->io_.read_block_dma(base, &page)) return RC_ERR_IO;

    inode_data_fr_snapshot_hdr h;
    __builtin_memcpy(&h, page, sizeof(h));

    if (h.magic[0] != INODE_DATA_FR_SNAPSHOT_MAGIC1 ||
        h.magic[1] != INODE_DATA_FR_SNAPSHOT_MAGIC2 ||
        h.magic[2] != INODE_DATA_FR_SNAPSHOT_MAGIC3 ||
        h.magic[3] != INODE_DATA_FR_SNAPSHOT_MAGIC4) {
        rfs_log(m->env, LOG_LEVEL_ERROR,
                "ravenfs: fr snapshot magic mismatch at block=%lu",
                (unsigned long)base);
        return RC_ERR_MAGIC;
    }
    /* 条目数与 SB 交叉校验（盘侧契约：hdr.entry_count == SB.inode_data_fr_count） */
    if (h.entry_count != RFS_IDP_FR_COUNT(m->sb.inode_data_fr_count)) {
        rfs_log(m->env, LOG_LEVEL_ERROR,
                "ravenfs: fr entry_count=%lu ≠ SB.inode_data_fr_count=%lu",
                (unsigned long)h.entry_count,
                (unsigned long)RFS_IDP_FR_COUNT(m->sb.inode_data_fr_count));
        return RC_ERR_STATE;
    }

    /* W7.5：快照区可多块，容量由 hdr.capacity 决定；条目数必须 ≤ 容量，
     * 且整段（hdr + 全部条目）不得超出本区块数（防越界读 / 越界覆盖）。 */
    if (h.capacity < h.entry_count) {
        rfs_log(m->env, LOG_LEVEL_ERROR,
                "ravenfs: fr capacity=%lu < entry_count=%lu at block=%lu",
                (unsigned long)h.capacity, (unsigned long)h.entry_count,
                (unsigned long)base);
        return RC_ERR_STATE;
    }
    const uint64_t blocks = snapshot_blocks(h.capacity);
    const uint64_t entry_bytes =
        sizeof(h) + h.entry_count * sizeof(inode_dataplane_coordinate_free_range_t);
    /* 规模防御：16MiB（4096 块）≫ 任何真实 inode 面碎片量（1M 条目）；
     * 防「损坏的 capacity 诱导超大堆分配」——堆经 env 注入，OOM 返回 NULL
     * （可回滚），但不能把盘面垃圾变成一次 16MiB 的无谓分配。 */
    if (blocks == 0 || blocks > 4096 || blocks * fs_block_bytes < entry_bytes ||
        base + blocks > m->g.bitmap_start) {
        rfs_log(m->env, LOG_LEVEL_ERROR,
                "ravenfs: fr region invalid base=%lu cap=%lu blocks=%lu",
                (unsigned long)base, (unsigned long)h.capacity,
                (unsigned long)blocks);
        return RC_ERR_STATE;
    }

    /* 整段读入堆（1..N 块；1024 inode 的碎片上限 3 块 ≈ 12KB） */
    uint8_t* buf = static_cast<uint8_t*>(
        rfs_heap_alloc(m->heap(), (uint64_t)blocks * fs_block_bytes));
    if (buf == nullptr) return RC_ERR_STATE;
    if (!m->io_.read_blocks(base, blocks, buf)) { rfs_heap_free(m->heap(), buf); return RC_ERR_IO; }

    /* crc32：hdr.crc32 置零后覆盖 hdr + 全部有效条目（与盘侧 mkfs/sbinfo 同口径） */
    {
        inode_data_fr_snapshot_hdr hc;
        __builtin_memcpy(&hc, buf, sizeof(hc));
        const uint32_t stored = hc.crc32;
        hc.crc32 = 0;
        __builtin_memcpy(buf, &hc, sizeof(hc));        /* 置零后的 hdr 回缓冲 */
        const uint32_t calc = crc32_compute(buf, entry_bytes);
        hc.crc32 = stored;
        __builtin_memcpy(buf, &hc, sizeof(hc));        /* 原 hdr 复位 */
        if (calc != stored) {
            rfs_log(m->env, LOG_LEVEL_ERROR,
                    "ravenfs: fr snapshot crc mismatch at block=%lu (stored=%#x calc=%#x)",
                    (unsigned long)base, (unsigned)stored, (unsigned)calc);
            rfs_heap_free(m->heap(), buf);
            return RC_ERR_CRC;
        }
    }

    /* ── 主从双树填充（god enable_slice 同口径）──
     * len==0 条目跳过；base==0（root）拒绝；越界 / 与前驱后继重叠拒绝；
     * 纯邻接合法（god 的 lower_bound 前驱/自身判定对位：本实现按主树线性定位）。 */
    m_ = m;
    /* 快照由 god dump_fr 按主树 base 升序写出；真实脏卷 46k 条时，
     * 「每条从 pos_.begin() 线性 lower_bound」是纯 O(n²)（TCG 下分钟级）。
     * 单调快路径：ent.base > 已插入最大 base ⇒ lower_bound 必为 end()；
     * 非升序输入回退原线性查找，语义（前驱/后继重叠判定）不变。 */
    uint64_t max_base = 0;
    bool     have_max = false;
    for (uint64_t i = 0; i < h.entry_count; ++i) {
        inode_dataplane_coordinate_free_range_t ent;
        __builtin_memcpy(&ent, buf + sizeof(h) + i * sizeof(ent), sizeof(ent));
        if (ent.len == 0) continue;
        if (ent.base == 0 || ent.base >= m->inode_count() ||
            ent.len > m->inode_count() - ent.base) {
            rfs_log(m->env, LOG_LEVEL_ERROR,
                    "ravenfs: fr entry %lu out of range (base=%lu len=%lu)",
                    (unsigned long)i, (unsigned long)ent.base, (unsigned long)ent.len);
            rfs_heap_free(m->heap(), buf);
            m_ = nullptr;
            return RC_ERR_STATE;
        }
        /* lower_bound(base)：主树升序首个 base >= ent.base */
        auto it = (have_max && ent.base > max_base) ? pos_.end() : pos_.begin();
        while (it != pos_.end() && it->base < ent.base) ++it;
        if (it != pos_.end() && it->base < ent.base + ent.len) {      /* 与后继重叠 */
            rfs_log(m->env, LOG_LEVEL_ERROR,
                    "ravenfs: fr entry %lu overlaps successor", (unsigned long)i);
            rfs_heap_free(m->heap(), buf);
            m_ = nullptr;
            return RC_ERR_STATE;
        }
        if (it != pos_.begin()) {
            auto prev = it;
            --prev;
            if (prev->base + prev->len > ent.base) {                  /* 与前驱重叠 */
                rfs_log(m->env, LOG_LEVEL_ERROR,
                        "ravenfs: fr entry %lu overlaps predecessor", (unsigned long)i);
                rfs_heap_free(m->heap(), buf);
                m_ = nullptr;
                return RC_ERR_STATE;
            }
        }
        if (!insert_both(ent.base, ent.len)) {
            rfs_heap_free(m->heap(), buf);
            m_ = nullptr;
            return RC_ERR_STATE;
        }
        fr_free_ += ent.len;
        if (!have_max || ent.base > max_base) {
            max_base = ent.base;
            have_max = true;
        }
    }
    rfs_heap_free(m->heap(), buf);

    region_base_   = base;
    region_blocks_ = blocks;
    capacity_      = h.capacity;
    loaded_        = true;
    dirty_         = false;          /* 装载不是修改：杜绝 shutdown 时无谓回写 */
    return RC_OK;
}

int fr_allocator::alloc(uint64_t count, uint64_t* ino)
{
    if (m_ == nullptr || !loaded_ || ino == nullptr) return RC_ERR_STATE;
    if (count == 0) return RC_ERR_STATE;

    /* best-fit（god alloc_locked 判据）：从树升序（(len,base)）首个 len ≥ count；
     * 取该区间**头部下挖**，残余 (b+count, len-count) 回插。 */
    for (auto it = size_.begin(); it != size_.end(); ++it) {
        if (it->len < count) continue;
        const fr_interval iv = *it;
        const uint64_t b = iv.base, l = iv.len;
        if (!erase_both(iv)) return RC_ERR_STATE;
        if (l > count && !insert_both(b + count, l - count)) return RC_ERR_STATE;
        fr_free_ -= count;
        *ino = b;
        return RC_OK;
    }
    return RC_ERR_NO_INODE;
}

int fr_allocator::add_free_range(uint64_t base, uint64_t len)
{
    if (m_ == nullptr || !loaded_) return RC_ERR_STATE;
    if (len == 0) return RC_ERR_STATE;
    if (base == 0) return RC_ERR_STATE;                       /* idx0 归 root，永不空闲 */
    if (base >= m_->inode_count() || len > m_->inode_count() - base)
        return RC_ERR_STATE;                                  /* 越界（调用方契约违反） */
    if (!insert_both(base, len)) return RC_ERR_STATE;
    fr_free_ += len;
    return RC_OK;
}

int fr_allocator::free_inode(uint64_t inum)
{
    if (m_ == nullptr || !loaded_) return RC_ERR_STATE;
    if (inum == 0) return RC_OK;                       /* root 永不释放（god 同） */
    if (inum >= m_->inode_count()) return RC_OK;       /* 越界忽略（god 同） */
    if (contains(inum)) return RC_OK;                  /* 幂等：重复释放忽略（god 同） */
    if (!insert_both(inum, 1)) return RC_ERR_STATE;
    fr_free_ += 1;
    return RC_OK;
}

bool fr_allocator::contains(uint64_t inum) const
{
    /* god fr_contains：upper_bound(inum) 的前驱若覆盖 inum 则空闲 */
    auto it = pos_.begin();
    while (it != pos_.end() && it->base <= inum) ++it;
    if (it == pos_.begin()) return false;
    --it;
    return inum < it->base + it->len;
}

uint64_t fr_allocator::snapshot_blocks(uint64_t count)
{
    if (count > (~0ULL - sizeof(inode_data_fr_snapshot_hdr)) /
                    sizeof(inode_dataplane_coordinate_free_range_t))
        return 0;
    const uint64_t bytes = sizeof(inode_data_fr_snapshot_hdr) +
                           count * sizeof(inode_dataplane_coordinate_free_range_t);
    uint64_t blocks = (bytes + fs_block_bytes - 1) / fs_block_bytes;
    if (blocks == 0) blocks = 1;
    return blocks;
}

int fr_allocator::rebuild_from_used(const uint8_t* used, uint64_t total)
{
    if (m_ == nullptr || !loaded_ || used == nullptr) return RC_ERR_STATE;
    if (total == 0 || total > m_->inode_count()) return RC_ERR_STATE;

    /* 失败出口：把半成品清干净，且 dirty_ 保持 false —— mount::shutdown 的
     * fr 兜底 sync 就不会把这份残缺账写回盘面（宁可挂载失败，也不写坏 fr）。 */
    auto abort_clean = [this]() {
        size_.clear();
        pos_.clear();
        entry_count_ = 0;
        fr_free_     = 0;
        dirty_       = false;
    };

    size_.clear();
    pos_.clear();
    entry_count_ = 0;
    fr_free_     = 0;

    uint64_t i = 1;                       /* root(0) 永不出现在空闲集 */
    while (i < total) {
        if (used[i >> 3] & (uint8_t)(1u << (i & 7))) { ++i; continue; }
        const uint64_t start = i;
        while (i < total && (used[i >> 3] & (uint8_t)(1u << (i & 7))) == 0) ++i;
        if (!insert_both(start, i - start)) { abort_clean(); return RC_ERR_STATE; }
        fr_free_ += (i - start);
    }

    /* 就地重写的前提：新条目数装得进当前快照区。装不下就必须换区，而此刻
     * 块位图仍是掉电前的旧账 —— 换区可能踩到已分配块。拒绝（交给宿主重建）。 */
    if (snapshot_blocks(entry_count_) > region_blocks_) {
        abort_clean();
        return RC_ERR_NOT_SUPPORTED;
    }

    /* sync() 的换区判据是 (count != capacity_)：令二者相等 → 原地重写。 */
    capacity_ = entry_count_;
    dirty_    = true;
    return RC_OK;
}

int fr_allocator::write_snapshot(mount& m, uint64_t base, uint64_t blocks, uint64_t count)
{
    if (base == 0 || blocks == 0) return RC_ERR_STATE;
    if (blocks * fs_block_bytes <
        sizeof(inode_data_fr_snapshot_hdr) +
            count * sizeof(inode_dataplane_coordinate_free_range_t))
        return RC_ERR_STATE;

    /* 多块快照（W7.5）：容量不再是单块 252 条，整段缓冲必须走堆。
     * 3 块 ≈ 12KB（1024 inode 的碎片上限），不构成 init/panic 现场负担。 */
    const uint64_t bytes = blocks * fs_block_bytes;
    uint8_t* buf = static_cast<uint8_t*>(rfs_heap_alloc(m.heap(), bytes));
    if (buf == nullptr) return RC_ERR_STATE;
    __builtin_memset(buf, 0, bytes);

    inode_data_fr_snapshot_hdr h;
    __builtin_memset(&h, 0, sizeof(h));
    h.magic[0]    = INODE_DATA_FR_SNAPSHOT_MAGIC1;
    h.magic[1]    = INODE_DATA_FR_SNAPSHOT_MAGIC2;
    h.magic[2]    = INODE_DATA_FR_SNAPSHOT_MAGIC3;
    h.magic[3]    = INODE_DATA_FR_SNAPSHOT_MAGIC4;
    h.entry_count = count;
    h.capacity    = count;              /* god：capacity = cnt（换区时按实际条目定容） */
    __builtin_memcpy(buf, &h, sizeof(h));

    /* 按主树 base 升序落条目（god dump_fr 同顺序） */
    uint64_t n = 0;
    for (auto it = pos_.cbegin(); it != pos_.cend() && n < count; ++it, ++n) {
        inode_dataplane_coordinate_free_range_t ent{it->base, it->len};
        __builtin_memcpy(buf + sizeof(h) + n * sizeof(ent), &ent, sizeof(ent));
    }
    if (n != count) { rfs_heap_free(m.heap(), buf); return RC_ERR_STATE; }   /* 双树失配：内部错误 */

    h.crc32 = crc32_compute(buf, sizeof(h) + count * sizeof(inode_dataplane_coordinate_free_range_t));
    __builtin_memcpy(buf, &h, sizeof(h));                    /* 带 crc 的 hdr 落回页首 */

    const bool ok = m.io_.write_blocks(base, blocks, buf);
    rfs_heap_free(m.heap(), buf);
    return ok ? RC_OK : RC_ERR_IO;
}

/**
 * sync —— 元数据提交的唯一编排点（W7.5）
 *
 * 顺序（硬）：映射面节点 → fr 快照 → 位图 → flush → **单块 SB** → 释放旧结构。
 * 为什么位图要在 SB 之前再写一次：本轮新建的树节点 / 新快照区都是**刚刚**
 * 从 block 分配器拿的块，位图若还停在旧态，掉电后这些块会被当成空闲重新
 * 发放（双引用）。entity 的 sync 已经先写过一次位图（数据面分配），这里补的
 * 是「提交期分配」那部分。
 *
 * 为什么 fr 条目数变化必须换区：旧区仍被旧 SB 指着，若原地写入「含新片
 * inode」的条目后掉电（SB 未换），重挂载会得到「旧 pieces + 越界 fr」=
 * RC_ERR_STATE。换新区 + SB 一次换指针，掉电只会留孤儿区（泄漏）。
 */
int fr_allocator::sync()
{
    if (m_ == nullptr || !loaded_) return RC_ERR_STATE;
    mount& m = *m_;

    const bool ip_dirty = m.inode_plane_.dirty();
    if (!dirty_ && !ip_dirty) return RC_OK;

    /* ① 映射面：需要时整棵重建（节点先落盘；不碰 SB） */
    int rc = m.inode_plane_.prepare(m);
    if (rc != RC_OK) return rc;

    /* ② fr 快照区：容量不足 / 片数变化 → 新块（1 块对齐，god align_log2=0） */
    const uint64_t count = entry_count_;
    const uint64_t need_blocks = snapshot_blocks(count);
    if (need_blocks == 0 || need_blocks > 4096) { m.inode_plane_.abort(m); return RC_ERR_STATE; }

    const bool move = (count != capacity_) || ip_dirty || region_base_ == 0;
    const uint64_t old_base   = region_base_;
    const uint64_t old_blocks = region_blocks_;
    uint64_t snap_base   = region_base_;
    uint64_t snap_blocks = region_blocks_;
    if (move) {
        uint64_t nb = 0;
        rc = m.blk_alloc(need_blocks, 0, &nb);
        if (rc != RC_OK) { m.inode_plane_.abort(m); return rc; }
        snap_base   = nb;
        snap_blocks = need_blocks;
    }

    rc = write_snapshot(m, snap_base, snap_blocks, count);
    if (rc != RC_OK) {
        if (move) (void)m.blk_free(snap_base, snap_blocks);
        m.inode_plane_.abort(m);
        return rc;
    }

    /* ③ 提交期新分配的位图落盘（树节点 / 新快照区） */
    rc = m.blk_bitmap_flush();
    if (rc != RC_OK) {
        if (move) (void)m.blk_free(snap_base, snap_blocks);
        m.inode_plane_.abort(m);
        return rc;
    }

    /* ④ 结构先落盘，再单块换 SB */
    if (!m.io_.flush()) {
        if (move) (void)m.blk_free(snap_base, snap_blocks);
        m.inode_plane_.abort(m);
        return RC_ERR_IO;
    }

    RavenSuperblock* next = reinterpret_cast<RavenSuperblock*>(m.io_.page_va());
    if (next == nullptr) {
        if (move) (void)m.blk_free(snap_base, snap_blocks);
        m.inode_plane_.abort(m);
        return RC_ERR_STATE;
    }
    *next = m.sb;
    if (ip_dirty) next->inode_data_ctl = m.inode_plane_.built_ctl();
    RFS_IDP_PIECE_SET_COUNT(next->inode_data_plane_pieces_count, m.inode_plane_.pieces());
    RFS_IDP_FR_CTL_SET_PTR(next->inode_data_fr_ctl, snap_base);
    RFS_IDP_FR_SET_COUNT(next->inode_data_fr_count, count);
    next->crc32 = 0;
    next->crc32 = crc32_compute(next, sizeof(*next));

    const uint64_t per = fs_block_bytes / m.io_.lbs();
    if (per == 0 || !m.io_.write_lba(0, per, next)) {
        if (move) (void)m.blk_free(snap_base, snap_blocks);
        m.inode_plane_.abort(m);
        return RC_ERR_IO;
    }

    /* ⑤ 采纳新态：旧映射树节点 / 旧快照区延迟释放（SB 已指向新结构） */
    m.inode_plane_.finalize(m);
    if (move && old_base != 0 && old_blocks != 0) {
        if (!m.pending_.add(0, old_base, old_blocks)) { /* 堆耗尽：只泄漏 */ }
    }
    region_base_   = snap_base;
    region_blocks_ = snap_blocks;
    capacity_      = count;
    m.sb           = *next;
    dirty_         = false;

    if (!m.io_.flush()) return RC_ERR_IO;
    m.pending_.flush(m, 0);          /* owner 0 = 元数据区（不是文件 inode） */
    return RC_OK;
}

void fr_allocator::shutdown()
{
    if (m_ != nullptr && loaded_ && dirty_) {
        (void)sync();   /* 兜底 best-effort：dirty 快照能落则落，失败只泄漏 */
    }
    /* 双树析构纪律（god clear_both）：先摘从树、再拆主树 */
    size_.clear();
    pos_.clear();
    m_             = nullptr;
    entry_count_   = 0;
    fr_free_       = 0;
    region_base_   = 0;
    region_blocks_ = 0;
    capacity_      = 0;
    loaded_        = false;
    dirty_         = false;
}

uint64_t fr_allocator::dump(inode_dataplane_coordinate_free_range_t* out, uint64_t cap) const
{
    if (out == nullptr) return 0;
    uint64_t n = 0;
    for (auto it = pos_.cbegin(); it != pos_.cend() && n < cap; ++it, ++n) {
        out[n].base = it->base;
        out[n].len  = it->len;
    }
    return n;
}

} // namespace rfs
