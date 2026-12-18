/**
 * rfs_mount.cpp — 裁剪版 RavenFS 的挂载（W1 流程 + W2 分配器接线）+ inode 面访问
 *
 * 挂载流程（顺序是契约，失败即回滚）：
 *   ① 分配 DMA scratch（io_.init）
 *   ② 设备 LBA 0 读 4K Primary SB
 *   ③ magic / version / crc32 三连验（crc 覆盖整 4096B，计算时把 crc32 字段清零）
 *   ④ world_base_lba 换算校验：world_base_lba × lbs 必须恰为 4096（FS_block 恒 4K）
 *   ⑤ 几何推导：位图在块世界尾部，inode 数据面在头部（W7.5：direct 单段
 *      或 tree 态映射树——由 iplane::init 解析并校验不变量）
 *   ⑥ 位图全量常驻（W4）：一次读入 4K 对齐堆缓冲，并在缓冲上自检位图区/
 *      尾垫位恒 1；整个会话只改内存，meta_sync/umount 才整幅写回
 *   ⑦ root inode（契约硬编码索引 0）必须是 DIR 且带有效 dentry 根
 *   ⑧ inode 数据面 fr 装载（magic / crc32 / 条目数交叉校验）+ blk_group
 *      单分片初始化（meta_floor / data 区间）
 *
 * inode 访问（W7.5：direct + tree 两态）：
 *   inode 逻辑索引 → iplane::locate（映射面唯一换算入口）→ 8K 片 + 片内 256B
 *   偏移；读写都不缓存，写是整片 RMW。
 *
 * 参考实现只读参考（ravenfs/juvenile_god），本文件不复用其类与容器。
 */
#include "init/ravenfs/rfs_internal.h"
#include "init/ravenfs/rfs_dentry.h"   /* reconcile_inode_free_set 的全树枚举 */

namespace rfs {

/* ════════════════════════════════════════════════════════════════
 * mount::write_lifecycle — 卷生命周期字段回写（Primary SB）
 *
 * 参照 `../ravenfs/linux/super.c` 的 ravenfs_sb_write_lifecycle，但按裁剪版
 * 的单卷/单线程模型收窄：
 *   · 只写 Primary SB（设备字节 0），Backup SB 不随动（与 ko 同口径）；
 *   · born 恒为 mkfs 值，tools_mount_* 属工具端，本驱动一个字节都不碰；
 *   · 写前重读 + 重验 magic/version/crc：盘可能在本会话期间被外部工具改过，
 *     验不过就拒写 —— 绝不把一份已损坏的 SB 重新盖章认证；
 *   · 时间未知（posix_s == 0，RTC 读失败）时整笔跳过，保留旧值/0 哨兵。
 *
 * 为什么 mount 也写盘（与"W1 挂载只读"的旧说法不同）：
 *   卷生命周期字段是**观测面**，不写就等于每次挂载都丢失会话记录；而真正
 *   让掉电可判断的是 latest_umount 收据。设计方 2026-11-07 明确要求补齐。
 *   代价 = 挂载/卸载各 1×4K 写 + 一次 flush，与 Linux 侧一致。
 *
 * 失败语义：返回 false 只表示"这次收据没写上"，挂载/卸载结果不受影响。
 * ════════════════════════════════════════════════════════════════ */
bool mount::write_lifecycle(bool is_mount)
{
    uint8_t* page = io_.page_va();
    if (page == nullptr) return false;
    const uint64_t per = fs_block_bytes / io_.lbs();
    if (per == 0) return false;

    if (!io_.read_lba(0, per, page)) {
        rfs_log(env, LOG_LEVEL_ERROR, "ravenfs: lifecycle %s: read SB failed",
                is_mount ? "mount" : "umount");
        return false;
    }
    auto* disk = reinterpret_cast<RavenSuperblock*>(page);

    if (disk->magic[0] != RFS_SB_MAGIC_W0 || disk->version != RAVENFS_VERSION) {
        rfs_log(env, LOG_LEVEL_ERROR,
                "ravenfs: lifecycle %s refused (SB magic/version changed)",
                is_mount ? "mount" : "umount");
        return false;
    }
    {
        const uint32_t stored = disk->crc32;
        disk->crc32 = 0;
        const uint32_t calc = crc32_compute(disk, sizeof(*disk));
        disk->crc32 = stored;
        if (stored != calc) {
            rfs_log(env, LOG_LEVEL_ERROR,
                    "ravenfs: lifecycle %s refused (SB crc mismatch "
                    "stored=0x%08x calc=0x%08x)",
                    is_mount ? "mount" : "umount",
                    (unsigned)stored, (unsigned)calc);
            return false;
        }
    }

    wall_clock_point_t now{};
    rfs_time_now(env, &now);
    const uint64_t t = now.posix_s;

    /* 上次会话是否缺收据：max(latest_mount, latest_syn) > latest_umount。
     * latest_mount 也参与判据，覆盖"挂载后、首次落盘前就掉电"的会话
     * （此时 latest_syn 还停在上一次干净值）。
     * **与墙钟无关**：即使本次没有墙钟、收据写不了，调用方仍需要知道盘上的
     * fr 是否可能落后于 inode 写入（见 mount::reconcile_inode_free_set）。 */
    if (is_mount) {
        const uint64_t prev_mount = disk->latest_mount_time;
        const uint64_t prev_syn   = disk->latest_syn_time;
        const uint64_t prev_umount = disk->latest_umount_time;
        unclean_prev_ = (prev_mount != 0) &&
                        ((prev_mount > prev_umount) || (prev_syn > prev_umount));
    }

    if (t == 0) {
        rfs_log(env, LOG_LEVEL_WARNING,
                "ravenfs: lifecycle %s skipped (no wall clock)",
                is_mount ? "mount" : "umount");
        return false;
    }

    if (is_mount) {
        if (unclean_prev_) ++disk->abnormal_shutdown_counts;
        disk->latest_mount_time = t;
        ++disk->system_mount_counter;
        mount_start_s = t;
    } else {
        disk->latest_umount_time = t;
        if (mount_start_s != 0 && t > mount_start_s) {
            disk->system_mount_time_accumulate += t - mount_start_s;
        }
        /* 设计方口径（2026-11-07）：本驱动不做 30s 周期 syn 戳，"latest_syn"
         * 就写最后一次干净卸载时刻 —— 于是正常挂载/卸载后
         * max(latest_mount, latest_syn) == latest_umount，sbinfo 不再误报 WARN；
         * 真掉电会话则由 latest_mount > latest_umount 判出来。 */
        disk->latest_syn_time = t;
    }

    disk->crc32 = 0;
    disk->crc32 = crc32_compute(disk, sizeof(*disk));

    if (!io_.write_lba(0, per, disk)) {
        rfs_log(env, LOG_LEVEL_ERROR, "ravenfs: lifecycle %s: write SB failed",
                is_mount ? "mount" : "umount");
        return false;
    }
    if (!io_.flush()) {
        rfs_log(env, LOG_LEVEL_ERROR, "ravenfs: lifecycle %s: flush failed",
                is_mount ? "mount" : "umount");
        return false;
    }

    /* 采纳到内存态：后续 sync 以这份为基底，不会把刚写的生命周期字段抹回去 */
    sb = *disk;
    return true;
}

/* ════════════════════════════════════════════════════════════════
 * 常驻位图读写helper（纯内存）
 *
 * bitmap_set 只接受**已经过守卫**的区间（[meta_floor_, data_end)）；越界
 * 是调用方 bug，本层不重复检查（blk_* 每个入口都先验过）。
 * 8 位整字节 fast path：头/尾按位掩码，中间整段 __builtin_memset。
 * ════════════════════════════════════════════════════════════════ */
static_assert(bitmap_block_bytes == fs_block_bytes,
              "位图块必须是 1 个 FS_block（4K）");

namespace {

void bitmap_set(uint8_t* bm, uint64_t base, uint64_t len, bool used)
{
    if (bm == nullptr || len == 0) return;
    uint64_t i = base;
    const uint64_t end = base + len;

    const uint8_t fill = used ? 0xFFu : 0x00u;
    const uint8_t bit  = 1u;

    /* 头：补齐到字节边界 */
    while (i < end && (i & 7u) != 0) {
        if (used) bm[i >> 3] |= (uint8_t)(bit << (i & 7));
        else      bm[i >> 3] &= (uint8_t)~(bit << (i & 7));
        ++i;
    }
    /* 中：整字节 */
    const uint64_t bytes = (end - i) >> 3;
    if (bytes != 0) {
        __builtin_memset(bm + (i >> 3), fill, (size_t)bytes);
        i += bytes << 3;
    }
    /* 尾：剩余位 */
    while (i < end) {
        if (used) bm[i >> 3] |= (uint8_t)(bit << (i & 7));
        else      bm[i >> 3] &= (uint8_t)~(bit << (i & 7));
        ++i;
    }
}

} // namespace

/* ════════════════════════════════════════════════════════════════
 * mount::blk_* — 块操作的全部入口（调用点不直接碰 blocks_）
 *
 * 两份账必须同步：blk_group 的主从区间树是「找块」的索引，常驻位图是
 * 「盘面写回」的权威副本。失败原子性由 blk_group 的 prepare/trim 保证；
 * 位图只在树操作成功之后才改。落到数据区外的结果一律回滚 + STATE
 * （位图漏标 = 盘面病态，绝不放行去踩元数据）。
 * ════════════════════════════════════════════════════════════════ */
int mount::blk_alloc(uint64_t count, uint8_t align_log2, uint64_t* base)
{
    if (base == nullptr || count == 0) return RC_ERR_STATE;

    uint64_t b = 0;
    const int rc = blocks_.alloc_hard(count, align_log2, &b);
    if (rc != RC_OK) return rc;                       /* 树未动，位图未动 */

    if (b < meta_floor_ || b > data_end_ || count > data_end_ - b) {
        /* 位图漏标：块树认为空闲、但落点踩到不可搬迁结构 / 位图区。
         * 回滚树（把这段重新记为空闲），位图保持不动，报内部状态异常。 */
        (void)blocks_.free_run(b, count);
        rfs_log(env, LOG_LEVEL_ERROR,
                "ravenfs: blk_alloc out of data region base=%lu count=%lu "
                "floor=%lu end=%lu (bitmap under-marked?)",
                (unsigned long)b, (unsigned long)count,
                (unsigned long)meta_floor_, (unsigned long)data_end_);
        return RC_ERR_STATE;
    }

    bitmap_set(bitmap_, b, count, true);
    *base = b;
    return RC_OK;
}

int mount::blk_alloc_soft(uint64_t want, uint64_t* base, uint64_t* got)
{
    if (base == nullptr || got == nullptr || want == 0) return RC_ERR_STATE;
    *got = 0;

    uint64_t b = 0, n = 0;
    const int rc = blocks_.alloc_soft(want, &b, &n);
    if (rc != RC_OK) return rc;

    if (n == 0 || n > want || b < meta_floor_ || b > data_end_ ||
        n > data_end_ - b) {
        if (n != 0) (void)blocks_.free_run(b, n);
        rfs_log(env, LOG_LEVEL_ERROR,
                "ravenfs: blk_alloc_soft out of data region base=%lu got=%lu "
                "floor=%lu end=%lu (bitmap under-marked?)",
                (unsigned long)b, (unsigned long)n,
                (unsigned long)meta_floor_, (unsigned long)data_end_);
        return RC_ERR_STATE;
    }

    bitmap_set(bitmap_, b, n, true);
    *base = b;
    *got  = n;
    return RC_OK;
}

int mount::blk_occupy_tail(uint64_t after_base, uint64_t count, uint64_t* got)
{
    if (got == nullptr || count == 0) return RC_ERR_STATE;
    *got = 0;
    if (after_base == ~0ULL) return RC_ERR_STATE;      /* 尾块号溢出 */

    const uint64_t tail = after_base + 1;              /* 已持有 run 的紧邻块 */
    if (tail < meta_floor_) return RC_ERR_STATE;       /* 不可搬迁结构区禁占 */
    if (tail >= data_end_) return RC_ERR_NO_BLOCK;     /* 物理尾已在数据区尽头 */

    /* blk_group::occupy_soft 的 rest 入 = 已满足量（此处 0），出 = 缺口。
     * 跨出数据区尾的部分位图恒 used，认领会自然停在边界前。 */
    uint64_t rest = 0;
    const int rc = blocks_.occupy_soft(tail, count, &rest);
    if (rc != RC_OK) return rc;                        /* NO_BLOCK / STATE 原码 */

    const uint64_t g = count - rest;
    if (g == 0) return RC_ERR_NO_BLOCK;                /* 防御：契约上不会到这 */
    if (tail > data_end_ || g > data_end_ - tail) {
        (void)blocks_.free_run(tail, g);
        rfs_log(env, LOG_LEVEL_ERROR,
                "ravenfs: blk_occupy_tail out of data region tail=%lu got=%lu "
                "end=%lu (bitmap under-marked?)",
                (unsigned long)tail, (unsigned long)g, (unsigned long)data_end_);
        return RC_ERR_STATE;
    }

    bitmap_set(bitmap_, tail, g, true);
    *got = g;
    return RC_OK;
}

int mount::blk_free(uint64_t base, uint64_t count)
{
    if (count == 0) return RC_ERR_STATE;               /* 旧语义：空释放是参数错 */
    if (base < meta_floor_ || base > data_end_ || count > data_end_ - base)
        return RC_ERR_STATE;                           /* 结构区 / 位图区禁碰 */

    const int rc = blocks_.free_run(base, count);
    if (rc == RC_OK) {
        bitmap_set(bitmap_, base, count, false);
        return RC_OK;
    }
    if (rc == RC_ERR_OVERLAP) {
        /* 幂等释放：区间整段已空闲（或部分重叠）。既有 46 处调用点依赖
         * 「重复释放不报错」；重叠段不重复清位（位本来就是 0，清了也无害，
         * 但不做无谓的位图写）。部分重叠时核心一块都没释放，只泄漏不双发。 */
        ++blk_free_overlap_;
        return RC_OK;
    }
    return rc;                                         /* OOM 等：位图不动 */
}

bool mount::blk_test(uint64_t blk) const
{
    return blocks_.test_block(blk);
}

int mount::blk_mark_used(uint64_t base, uint64_t count)
{
    if (count == 0) return RC_ERR_STATE;
    if (base > data_end_ || count > data_end_ - base) return RC_ERR_STATE;

    /* [0, meta_floor_) = 不可搬迁结构区（块 0 的 SB 区；mkfs 的根 dentry 叶
     * 就可能落在块 0）。这一段本来就不由数据区分配器发放，无需也不允许在此
     * 重钉；整段落在里面 = 已经受保护，直接成功。 */
    if (base < meta_floor_) {
        const uint64_t skip = meta_floor_ - base;
        if (skip >= count) return RC_OK;
        base += skip;
        count -= skip;
    }

    /* 逐块占：已 used 的块 occupy_soft 返回 NO_BLOCK（幂等跳过），free 的块
     * 就地占住（它会同时维护块树与片内位图）。恢复路径低频、块数量级小，
     * 不做区间批量化。 */
    for (uint64_t i = 0; i < count; ++i) {
        if (blocks_.test_block(base + i)) continue;
        uint64_t rest = 0;
        const int rc = blocks_.occupy_soft(base + i, 1, &rest);
        if (rc != RC_OK || rest != 0) return RC_ERR_STATE;
    }
    bitmap_set(bitmap_, base, count, true);
    return RC_OK;
}

int mount::blk_bitmap_flush()
{
    if (bitmap_ == nullptr || g.bitmap_blocks == 0) return RC_ERR_STATE;
    return io_.write_blocks(g.bitmap_start, g.bitmap_blocks, bitmap_)
               ? RC_OK
               : RC_ERR_IO;
}

int mount::meta_sync()
{
    if (!mounted) return RC_ERR_STATE;

    /* fr_allocator::sync 内部顺序（唯一编排点）：
     *   ① 映射树节点 → ② fr 快照（必要时换区）→ ③ 位图落盘 →
     *   ④ flush → 单块换 SB → ⑤ finalize（旧结构挂 pending）。
     * 第 ③ 步已经调用过 blk_bitmap_flush；这里再补一次是兜底幂等：
     * 本函数返回前位图必须与内存态一致，失败重试也安全。 */
    int rc = fr_alloc_.sync();
    if (rc != RC_OK) return rc;

    rc = blk_bitmap_flush();
    if (rc != RC_OK) return rc;

    return io_.flush() ? RC_OK : RC_ERR_IO;
}

int mount::space_scan(space_info* out)
{
    if (out == nullptr) return RC_ERR_STATE;
    if (bitmap_ == nullptr || !mounted) return RC_ERR_STATE;
    out->data_start  = data_start_;
    out->data_end    = data_end_;
    out->free_blocks = blocks_.free_total();
    out->largest_run = blocks_.largest_run();
    return RC_OK;
}

/* ════════════════════════════════════════════════════════════════
 * mount::boot — 挂载
 * ════════════════════════════════════════════════════════════════ */
bool mount::boot(blk::device* dev, int* res, const rfs_env_t* env_in)
{
    if (res == nullptr) return false;      /* 内部契约：res 非空 */
    *res = RC_ERR_STATE;                   /* 兜底：任何未显式赋值的出口都是 STATE */

    if (dev == nullptr) return false;

    /* 允许在同一对象上重挂：先按**旧的** env 释放上一轮分配器 / scratch，
     * 再切换 env —— 否则新旧堆不一致时会还错池子。 */
    shutdown();

    env = env_in;
    unclean_prev_ = false;          /* 每次 boot 重新判定，不复用上一轮结论 */
    pending_.set_heap(heap());

    /* 统一失败出口：先回滚（释放 scratch / 分配器），再落错误码 */
    auto fail = [this, res](int code) -> bool {
        shutdown();
        *res = code;
        return false;
    };

    if (!io_.init(*this, dev, dev->logical_block_size())) return fail(RC_ERR_IO);

    g.lbs = io_.lbs();

    if (!io_.read_sb(&sb)) return fail(RC_ERR_IO);

    /* ── 三连验：magic 前缀 / 版本 / 整块 crc32 ── */
    if (sb.magic[0] != RFS_SB_MAGIC_W0) return fail(RC_ERR_MAGIC);
    if (sb.version != RAVENFS_VERSION)  return fail(RC_ERR_VERSION);
    {
        /* SB 是 4K 块：清零副本用 io 的 DMA 暂存页，不再在栈上摊 4K
         * （暂存缓冲归属与纪律见 rfs_internal.h 的 io 注释）。 */
        auto* tmp = reinterpret_cast<RavenSuperblock*>(io_.page_va());
        if (tmp == nullptr) return fail(RC_ERR_STATE);
        *tmp = sb;
        tmp->crc32 = 0;
        if (crc32_compute(tmp, sizeof(*tmp)) != sb.crc32) return fail(RC_ERR_CRC);
    }

    /* ── world_base_lba：FS_block[0] 必须恰好落在设备 4K 偏移上 ── */
    io_.set_world_base_lba(sb.world_base_lba);
    g.world_base_lba = sb.world_base_lba;
    if (sb.world_base_lba * (uint64_t)g.lbs != fs_block_bytes) {
        return fail(RC_ERR_STATE);
    }

    /* ── 几何（mkfs v2.0 契约）── */
    g.total_blocks = sb.total_blocks;
    if (g.total_blocks == 0) return fail(RC_ERR_STATE);

    /* 位图占块世界尾部：每 32768 块（4K × 8bit）一个 4K 位图块 */
    g.bitmap_blocks = (g.total_blocks + bitmap_block_bits - 1) / bitmap_block_bits;
    if (g.bitmap_blocks == 0 || g.bitmap_blocks > g.total_blocks) {
        return fail(RC_ERR_STATE);
    }
    g.bitmap_start = g.total_blocks - g.bitmap_blocks;
    if (g.bitmap_start >= g.total_blocks) return fail(RC_ERR_STATE);

    /* ── inode 数据面（W7.5：direct / tree 两态）──
     * init 解析 SB.inode_data_ctl（direct 单段 或 盘上 B+tree），把映射收进内存
     * 有序表并按 god 不变量校验（稠密无洞 / 2 对齐 / Σ == pieces×2 / 物理不越
     * 位图区）。任何不符 = RC_ERR_STATE（不猜、不静默修盘）。 */
    {
        const int irc = inode_plane_.init(*this);
        if (irc != RC_OK) return fail(irc);
    }

    /* ── 位图全量常驻（W4 换芯，2026-11-18）──
     * 一次读完整幅位图到 4K 对齐的堆缓冲，整个挂载会话只改内存；只有
     * meta_sync()/umount 才写回盘面（崩溃窗口 = 整个会话，设计方批准）。
     * 堆必须由 env 注入：没有堆就没有常驻位图，直接 RC_ERR_STATE
     * （宿主测试统一注入 tests/host/rfs_host_env.h；未迁移的世界不该静默
     * 走 operator new —— 那条路径在 init/panic 是 panic，不可回滚）。 */
    {
        const heap_env_t* h = heap();
        if (h == nullptr) {
            rfs_log(env, LOG_LEVEL_ERROR,
                    "ravenfs: mount needs an injected heap for resident bitmap");
            return fail(RC_ERR_STATE);
        }
        bitmap_bytes_ = g.bitmap_blocks * fs_block_bytes;
        bitmap_ = static_cast<uint8_t*>(
            h->alloc_alignlog2(h->ctx, bitmap_bytes_, 12));   /* 4K 对齐 */
        if (bitmap_ == nullptr) return fail(RC_ERR_STATE);
        if (!io_.read_blocks(g.bitmap_start, g.bitmap_blocks, bitmap_))
            return fail(RC_ERR_IO);

        /* 结构不变性自检（在常驻缓冲上做，不再逐块读 DMA 页）：
         * [bitmap_start, total_blocks) = 位图区自身、[total_blocks, 尾垫)
         * 必须位恒 1。位图其余位（数据区）不在这里断言 —— 那是 mkfs / 运行期
         * 的账，挂载只验「位图自己的保护区」。 */
        const uint64_t bits_total = g.bitmap_blocks * bitmap_block_bits;
        for (uint64_t i = g.bitmap_start; i < g.total_blocks; ++i) {
            if ((bitmap_[i >> 3] & (uint8_t)(1u << (i & 7))) == 0) {
                rfs_log(env, LOG_LEVEL_ERROR,
                        "ravenfs: bitmap self check failed at bit=%lu (byte=%lu val=0x%02x)",
                        (unsigned long)i, (unsigned long)(i >> 3),
                        (unsigned)bitmap_[i >> 3]);
                return fail(RC_ERR_BITMAP_SELF);
            }
        }
        for (uint64_t i = g.total_blocks; i < bits_total; ++i) {
            if ((bitmap_[i >> 3] & (uint8_t)(1u << (i & 7))) == 0) {
                rfs_log(env, LOG_LEVEL_ERROR,
                        "ravenfs: bitmap tail check failed at bit=%lu (byte=%lu val=0x%02x)",
                        (unsigned long)i, (unsigned long)(i >> 3),
                        (unsigned)bitmap_[i >> 3]);
                return fail(RC_ERR_BITMAP_SELF);
            }
        }
    }

    /* ── root inode（契约级硬编码索引 0）── */
    raven_Inode_t root{};
    if (!inode_read(*this, RFS_ROOT_INODE_IDX, &root)) return fail(RC_ERR_IO);
    if (RFS_INO1_GET_TYPE(root.word1) != INODE_TYPE_DIR) return fail(RC_ERR_STATE);
    if (root.data_root == PTR_INVALID) return fail(RC_ERR_STATE);

    g.root_dentry_blk = root.data_root;

    /* ── root 目录名字数据面（W7.6）：真实卷上存在 >40B 长名，条目只存 40B
     * 内联前缀 + 逻辑偏移，比较时必须能回读尾部。空态也合法（本卷无长名）。 ── */
    {
        const int nrc = name_plane_.init(*this);
        if (nrc != RC_OK) return fail(nrc);
    }

    /* ── inode 数据面 fr 装载（W2）：快照区 magic / crc32 / 条目数交叉校验 ── */
    {
        const int frc = fr_alloc_.load(this);
        if (frc != RC_OK) return fail(frc);
    }

    /* ── 块组（W4 换芯，2026-11-18）：单分片、位图全量常驻 ──
     * 位图是块归属的唯一权威（D4）：inode 片 / fr 快照区 / 根 dentry 的当前
     * 占用都由位图 used 保护，旧位置释放后可以被复用。
     *
     * ── D4/W5 拍板（设计方 2026-11-18）：meta_floor_ = 1，只保块 0 SB 区 ──
     * 曾取 max(root_dentry_blk + 2, 1)，前提是「根 dentry 恒在低地址」——但根树
     * 一增长/建新根就搬家（trimmed w3 建新根到 7078、w75 1024 文件后到 74），
     * 重挂载后 floor 跳到中高地址，位图明明说 [67, floor) 空闲，best-fit 落
     * 下去就被越界守卫按「位图漏标」打成 RC_ERR_STATE，整个分配器瘫痪。
     * 这与 D4「位图是块归属的唯一权威」直接冲突：根 dentry 的块在被分配的
     * 当一刻就已标 used，由位图覆盖；下面 §5.4 断言第 ③ 条补上逐块证明。
     * 落点守卫因此只剩「块 0（SB）+ 位图区」两头，地址无关，不随根搬家漂移。 */
    meta_floor_ = 1;
    data_start_ = meta_floor_;
    data_end_   = g.bitmap_start;
    if (data_start_ >= data_end_) return fail(RC_ERR_STATE);

    {
        rfs_blk_group_cfg bcfg{};
        bcfg.bitmap         = bitmap_;
        bcfg.nbits          = g.bitmap_blocks * bitmap_block_bits;
        bcfg.cpu_slots      = 1;                 /* 单分片：trimmed 单线程世界 */
        bcfg.min_slice_bits = bitmap_block_bits; /* 一个位图块 = 片区下限 */
        bcfg.cpu_id         = nullptr;
        const int brc = blocks_.init(bcfg, heap());
        if (brc != RC_OK) return fail(brc);
    }

    /* ── D4 §5.4 安全断言：位图权威不能变成「踩元数据」──
     * 分配下界只保块 0（拍板 2026-11-18：floor 不再含根 dentry 地址区间——根会
     * 搬家，地址 floor 必然漂移），所以必须在挂载时证明：
     *   ① inode 平面每条 extent 的物理块；
     *   ② 当前 fr 快照区占用的块；
     *   ③ 根 dentry 叶（root_dentry_blk 起 2 块）；
     * 在盘面位图里都是 used。否则分配器会把它们当空闲发出去，写路径直接
     * 覆盖元数据。校验失败 = 脏卷/漏标，拒绝挂载（RC_ERR_STATE），不猜不修。
     * 直接读常驻位图（此时单线程、group 刚建好，位图与树同源）。 */
    {
        auto find_free_bit = [this](uint64_t base, uint64_t len,
                                    uint64_t* out) -> bool {
            for (uint64_t i = 0; i < len; ++i) {
                const uint64_t b = base + i;
                if (b >= g.total_blocks) { *out = b; return true; }
                if ((bitmap_[b >> 3] & (uint8_t)(1u << (b & 7))) == 0) {
                    *out = b;
                    return true;
                }
            }
            return false;
        };

        for (uint32_t i = 0; i < inode_plane_.extent_count(); ++i) {
            const ip_extent* e = inode_plane_.extent_at(i);
            if (e == nullptr) continue;
            uint64_t bad = 0;
            if (find_free_bit(e->phys, e->length, &bad)) {
                rfs_log(env, LOG_LEVEL_ERROR,
                        "ravenfs: inode extent bitmap under-marked phys=%lu "
                        "len=%lu free_bit=%lu (extent #%u) — refuse mount",
                        (unsigned long)e->phys, (unsigned long)e->length,
                        (unsigned long)bad, (unsigned)i);
                return fail(RC_ERR_STATE);
            }
        }

        const uint64_t fr_base = fr_alloc_.region_base();
        const uint64_t fr_blocks = fr_alloc_.region_blocks();
        if (fr_base != 0 && fr_blocks != 0) {
            uint64_t bad = 0;
            if (find_free_bit(fr_base, fr_blocks, &bad)) {
                rfs_log(env, LOG_LEVEL_ERROR,
                        "ravenfs: fr snapshot bitmap under-marked base=%lu "
                        "blocks=%lu free_bit=%lu — refuse mount",
                        (unsigned long)fr_base, (unsigned long)fr_blocks,
                        (unsigned long)bad);
                return fail(RC_ERR_STATE);
            }
        }

        /* ③ 根 dentry 叶（2 块）。它原来由地址 floor（root+2）保护，拍板后归
         * 位图权威——根会搬家，地址区间不可作判据，这里逐块证明盘面已标 used。 */
        {
            uint64_t bad = 0;
            if (find_free_bit(g.root_dentry_blk, 2, &bad)) {
                rfs_log(env, LOG_LEVEL_ERROR,
                        "ravenfs: root dentry bitmap under-marked root=%lu "
                        "free_bit=%lu — refuse mount",
                        (unsigned long)g.root_dentry_blk, (unsigned long)bad);
                return fail(RC_ERR_STATE);
            }
        }
    }
    mounted = true;
    *res = RC_OK;

    rfs_log(env, LOG_LEVEL_INFO,
            "ravenfs: mounted dev=%s lbs=%u world_base_lba=%lu total_blocks=%lu "
            "bitmap_start=%lu bitmap_blocks=%lu bitmap=%luB shard=1 lock=%s "
            "inode_base=%lu inode_pieces=%lu inodes=%lu root_dentry=%lu "
            "data=[%lu,%lu)",
            dev->name(),
            (unsigned)g.lbs,
            (unsigned long)g.world_base_lba,
            (unsigned long)g.total_blocks,
            (unsigned long)g.bitmap_start,
            (unsigned long)g.bitmap_blocks,
            (unsigned long)bitmap_bytes_,
            rfs_lock_impl_name(),
            (unsigned long)g.inode_plane_base,
            (unsigned long)g.inode_pieces,
            (unsigned long)inode_count(),
            (unsigned long)g.root_dentry_blk,
            (unsigned long)data_start_,
            (unsigned long)data_end_);

    rfs_log(env, LOG_LEVEL_INFO,
            "ravenfs: inode data plane mode=%s extents=%u pieces=%lu",
            inode_plane_.disk_is_direct() ? "direct" : "tree",
            (unsigned)inode_plane_.extent_count(),
            (unsigned long)inode_plane_.pieces());

    rfs_log(env, LOG_LEVEL_INFO,
            "ravenfs: root inode type=%u link_count=%u size=%lu",
            (unsigned)RFS_INO1_GET_TYPE(root.word1),
            (unsigned)root.link_count,
            (unsigned long)root.size);

    if (name_plane_.empty()) {
        rfs_log(env, LOG_LEVEL_INFO,
                "ravenfs: name data plane empty (无长名或未分配)");
    } else {
        rfs_log(env, LOG_LEVEL_INFO,
                "ravenfs: name data plane mode=%s extents=%u pieces=%lu bytes=%lu",
                name_plane_.disk_direct() ? "direct" : "tree",
                (unsigned)name_plane_.extent_count(),
                (unsigned long)name_plane_.pieces(),
                (unsigned long)name_plane_.bytes());
    }

    /* ── 卷生命周期：挂载收据（Primary SB）──
     * 放在全部校验通过之后：挂不上就不该在盘上记一次"我来过"。写失败只降级
     * （打日志），不改挂载结果 —— 时间戳是诊断面，不是挂载前提。 */
    (void)write_lifecycle(true);
    return true;
}

void mount::shutdown()
{
    /* 顺序是契约（W4 换芯后重排）：
     * ① 未提交的 pending 区间直接丢弃——只泄漏，绝不提前 free；
     * ② fr 兜底落盘（可能还要分配/释放块 → blocks_ 必须还活着）；
     * ③ 干净卸载收据（io_ 还开着）；
     * ④ 映射面 / 名字面（不再碰块）；
     * ⑤ 位图整幅写回（best-effort；失败只泄漏，不双发）；
     * ⑥ 拆块组 → 还常驻位图 → 关 io。
     * 顺序错了会让 fr 的兜底 sync 用到已拆的 group / 已归还的位图。幂等。 */
    pending_.drop();
    fr_alloc_.shutdown();      /* 兜底 best-effort 落盘：可能还要用映射面与块组 */
    if (mounted) (void)write_lifecycle(false);
    inode_plane_.shutdown();
    name_plane_.shutdown();
    /* 位图只在**成功挂载过**的会话结束时回写：boot 失败路径上盘面没有被
     * 改过（失败前不做任何块分配），写回只会多一次无谓 I/O。 */
    if (mounted && bitmap_ != nullptr) (void)blk_bitmap_flush();
    blocks_.shutdown();
    if (bitmap_ != nullptr) {
        const heap_env_t* h = heap();
        if (h != nullptr) h->free(h->ctx, bitmap_);
    }
    bitmap_ = nullptr;
    bitmap_bytes_ = 0;
    meta_floor_ = 0;
    data_start_ = 0;
    data_end_ = 0;
    io_.shutdown();
    mounted = false;
    mount_start_s = 0;
}

/* ════════════════════════════════════════════════════════════════
 * inode 读写（direct 态数据面）
 * ════════════════════════════════════════════════════════════════ */

/**
 * inode 读写（direct 态数据面）
 *
 * 8K 片 RMW 用 `io` 的 DMA 片暂存（piece_）：设备直接读/写到它的物理地址，
 * 不再经过栈或 `new[]`，也不再多一次 scratch→CPU 的 8K memcpy。
 * 归属与纪律见 rfs_internal.h 的 io 注释。
 * ════════════════════════════════════════════════════════════════ */
bool inode_read(mount& m, uint64_t ino, raven_Inode_t* out)
{
    if (out == nullptr) return false;

    uint64_t piece_blk = 0, off = 0;
    if (!m.inode_plane_.locate(m, ino, &piece_blk, &off)) return false;

    if (!m.io_.read_piece_dma(piece_blk)) return false;
    const uint8_t* piece = m.io_.piece_va();
    if (piece == nullptr) return false;

    __builtin_memcpy(out, piece + off, inode_bytes);
    return true;
}

bool inode_write(mount& m, uint64_t ino, const raven_Inode_t& in)
{
    uint64_t piece_blk = 0, off = 0;
    if (!m.inode_plane_.locate(m, ino, &piece_blk, &off)) return false;

    /* 8K 片 RMW：同片的其它 31 个 inode 不能被顺手覆盖 */
    if (!m.io_.read_piece_dma(piece_blk)) return false;
    uint8_t* piece = m.io_.piece_va();
    if (piece == nullptr) return false;

    __builtin_memcpy(piece + off, &in, inode_bytes);
    return m.io_.write_piece_dma(piece_blk);
}

/* ════════════════════════════════════════════════════════════════
 * inode 分配（W7.5：fr 用尽 → grow 增片 → 重试）
 * ════════════════════════════════════════════════════════════════ */
int mount::alloc_inode(uint64_t* ino)
{
    if (ino == nullptr) return RC_ERR_STATE;
    if (!mounted) return RC_ERR_STATE;

    int rc = fr_alloc_.alloc(1, ino);
    if (rc != RC_ERR_NO_INODE) return rc;

    /* fr 用尽 = 1024 个 inode 上限（W7.5 前）：增 1 片（god 默认 grow_batch），
     * 映射与 fr 同步扩展；失败时映射/pieces/fr 全部保持原状。 */
    rc = inode_plane_.grow(*this, 1);
    if (rc != RC_OK) return rc;

    return fr_alloc_.alloc(1, ino);
}

/* ════════════════════════════════════════════════════════════════
 * 崩溃恢复：按可达集重建 inode 空闲集（fr）
 *
 * 为什么要它：inode_write 是即时写穿，fr 快照只在 meta_sync 落盘。掉电后
 * 盘上 fr 仍把本会话分配过的 inode 标成空闲 —— 下次挂载的 dentry_create /
 * dentry_mkdir 会把它们再发一次。实测后果：`sparrowOS_logs/` 目录（ino 1）
 * 被覆盖成 REGULAR，随后的 open 在 resolve_dir 里报 RC_ERR_STATE。
 *
 * 做法：DFS 全部目录树（dentry_for_each_entry，只读、不解析名字）得到可达
 * inode 位图，交给 fr_allocator::rebuild_from_used 重建空闲区间，再 sync()
 * 就地重写快照 / 位图 / SB。**不分配任何新块**（见 rebuild_from_used）。
 *
 * 边界：超大卷（> 8M inode）、树超过 20000 节点、目录嵌套过深、空闲区间装
 * 不进旧快照区 —— 一律 RC_ERR_NOT_SUPPORTED，交由宿主 fsck / 重建处理，
 * 绝不在脏位图上猜。
 * ════════════════════════════════════════════════════════════════ */
namespace {

constexpr uint32_t kRecoverMaxDirDepth = 64;   ///< 目录嵌套上限（防御环/恶意深树）

struct reach_ctx {
    mount*   m;
    uint8_t* used;      ///< 位图：bit=1 = 可达（已用）
    uint32_t depth;     ///< 已下钻的目录层数
};

int expand_dir(reach_ctx& c, uint64_t dir_ino);

/// 目录树节点 = 2 个 FS_block（与 rfs_dentry.cpp 的 dentry_node_blocks 同口径）
constexpr uint64_t kRecoverDentryNodeBlocks = 2;

/// 遍历中读到的每个 dentry 节点块 → 重新钉成 used（块位图在掉电后可能漏标，
/// 不钉住就会被本次会话的新分配踩掉；实测症状 = 目录树根块魔数被覆盖）。
int reach_mark_node(void* p, uint64_t blk)
{
    auto* c = static_cast<reach_ctx*>(p);
    return c->m->blk_mark_used(blk, kRecoverDentryNodeBlocks);
}

int reach_visit(void* p, uint64_t ino)
{
    auto* c = static_cast<reach_ctx*>(p);
    uint8_t& slot = c->used[ino >> 3];
    const uint8_t mask = (uint8_t)(1u << (ino & 7));
    const bool first = (slot & mask) == 0;
    slot |= mask;
    if (!first) return RC_OK;      /* 已访问：不重复下钻（防环 / 多父） */

    raven_Inode_t in{};
    if (!inode_read(*c->m, ino, &in)) return RC_ERR_IO;
    if (RFS_INO1_GET_TYPE(in.word1) != INODE_TYPE_DIR) return RC_OK;

    if (c->depth + 1 > kRecoverMaxDirDepth) return RC_ERR_NOT_SUPPORTED;
    reach_ctx sub{c->m, c->used, c->depth + 1};
    return expand_dir(sub, ino);
}

int expand_dir(reach_ctx& c, uint64_t dir_ino)
{
    raven_Inode_t in{};
    if (!inode_read(*c.m, dir_ino, &in)) return RC_ERR_IO;
    if (RFS_INO1_GET_TYPE(in.word1) != INODE_TYPE_DIR) return RC_ERR_STATE;
    if (in.data_root == PTR_INVALID) return RC_ERR_STATE;
    return dentry_for_each_entry(*c.m, in.data_root, reach_visit,
                                 reach_mark_node, &c);
}

} // namespace

int mount::reconcile_inode_free_set()
{
    if (!mounted) return RC_ERR_STATE;

    const uint64_t total = inode_count();
    if (total == 0) return RC_ERR_STATE;
    const uint64_t bytes = (total + 7) / 8;
    /* 恢复用位图上限 1 MiB（= 8M inode）。恢复是崩溃后的低频路径，但不是
     * 无界分配：超大卷留给宿主工具，内核不在这里摊一张巨型位图。 */
    if (bytes == 0 || bytes > (1ull << 20)) return RC_ERR_NOT_SUPPORTED;

    const heap_env_t* h = heap();
    uint8_t* used = static_cast<uint8_t*>(rfs_heap_alloc(h, bytes));
    if (used == nullptr) return RC_ERR_STATE;
    __builtin_memset(used, 0, bytes);

    used[0] |= 1u;                     /* root 恒为已用 */

    reach_ctx c{this, used, 0};
    int rc = expand_dir(c, RFS_ROOT_INODE_IDX);
    if (rc == RC_OK) rc = fr_alloc_.rebuild_from_used(used, total);
    rfs_heap_free(h, used);

    if (rc != RC_OK) {
        rfs_log(env, LOG_LEVEL_ERROR,
                "ravenfs: inode fr reconcile failed rc=%d (volume stays dirty)",
                rc);
        return rc;
    }

    /* 原地写快照 + 位图（未变）+ SB；不换区、不分配。 */
    rc = fr_alloc_.sync();
    if (rc != RC_OK) {
        rfs_log(env, LOG_LEVEL_ERROR,
                "ravenfs: inode fr reconcile sync failed rc=%d", rc);
        return rc;
    }

    unclean_prev_ = false;             /* 已按可达集修复并落盘 */
    rfs_log(env, LOG_LEVEL_WARNING,
            "ravenfs: inode fr reconciled from dentry reachability "
            "(free=%lu/%lu)",
            (unsigned long)fr_alloc_.free_inodes(), (unsigned long)total);
    return RC_OK;
}

} // namespace rfs
