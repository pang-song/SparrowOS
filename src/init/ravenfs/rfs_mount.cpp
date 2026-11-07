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
 *   ⑥ 位图流式自检（W2：单页扫「已占用区」结构不变性——结构区/尾垫位恒 1，
 *      验完即弃、不驻内存；位图内存态归窗口分配器 blk_alloc_）
 *   ⑦ root inode（契约硬编码索引 0）必须是 DIR 且带有效 dentry 根
 *   ⑧ inode 数据面 fr 装载（magic / crc32 / 条目数交叉校验）+ block 分配器初始化
 *
 * inode 访问（W7.5：direct + tree 两态）：
 *   inode 逻辑索引 → iplane::locate（映射面唯一换算入口）→ 8K 片 + 片内 256B
 *   偏移；读写都不缓存，写是整片 RMW。
 *
 * 参考实现只读参考（ravenfs/juvenile_god），本文件不复用其类与容器。
 */
#include "init/ravenfs/rfs_internal.h"

namespace rfs {

/* ════════════════════════════════════════════════════════════════
 * mount::boot — 挂载
 * ════════════════════════════════════════════════════════════════ */
bool mount::boot(blk::device* dev, int* res)
{
    if (res == nullptr) return false;      /* 内部契约：res 非空 */
    *res = RC_ERR_STATE;                   /* 兜底：任何未显式赋值的出口都是 STATE */

    if (dev == nullptr) return false;

    /* 允许在同一对象上重挂：先释放上一轮的分配器 / scratch，避免覆盖泄漏 */
    shutdown();

    /* 统一失败出口：先回滚（释放 scratch / 分配器），再落错误码 */
    auto fail = [this, res](int code) -> bool {
        shutdown();
        *res = code;
        return false;
    };

    if (!io_.init(dev, dev->logical_block_size())) return fail(RC_ERR_IO);

    g.lbs = io_.lbs();

    if (!io_.read_sb(&sb)) return fail(RC_ERR_IO);

    /* ── 三连验：magic 前缀 / 版本 / 整块 crc32 ── */
    if (sb.magic[0] != RFS_SB_MAGIC_W0) return fail(RC_ERR_MAGIC);
    if (sb.version != RAVENFS_VERSION)  return fail(RC_ERR_VERSION);
    {
        RavenSuperblock tmp = sb;
        tmp.crc32 = 0;
        if (crc32_compute(&tmp, sizeof(tmp)) != sb.crc32) return fail(RC_ERR_CRC);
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
    g.bitmap_blocks = (g.total_blocks + 32767) / 32768;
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

    /* ── 位图流式自检（W2：不常驻内存）──
     * 单页缓冲逐块扫：只保留结构不变性检查——结构区 [bitmap_start, total_blocks)
     * 与尾垫 [total_blocks, bitmap_blocks×32768) 位恒 1；验完即弃。
     * 位图内存态归窗口分配器（blk_alloc_，单 4K 窗 + hint），按需换入换出。 */
    {
        uint8_t page[fs_block_bytes];
        const uint64_t bits_total = g.bitmap_blocks * bitmap_window_bits;
        for (uint64_t b = 0; b < g.bitmap_blocks; ++b) {
            if (!io_.read_block(g.bitmap_start + b, page)) return fail(RC_ERR_IO);

            const uint64_t lo = b * bitmap_window_bits;
            const uint64_t hi = lo + bitmap_window_bits;

            /* 本页内属于结构区 [bitmap_start, total_blocks) 的位 */
            const uint64_t s_from = (lo > g.bitmap_start) ? lo : g.bitmap_start;
            const uint64_t s_to   = (hi < g.total_blocks) ? hi : g.total_blocks;
            for (uint64_t i = s_from; i < s_to; ++i) {
                const uint64_t li = i - lo;
                if ((page[li >> 3] & (uint8_t)(1u << (li & 7))) == 0) {
                    platform_log("ravenfs: bitmap self check failed at bit=%lu (byte=%lu val=0x%02x)",
                                 (unsigned long)i, (unsigned long)(li >> 3),
                                 (unsigned)page[li >> 3]);
                    return fail(RC_ERR_BITMAP_SELF);
                }
            }
            /* 本页内属于尾垫 [total_blocks, bits_total) 的位 */
            const uint64_t t_from = (lo > g.total_blocks) ? lo : g.total_blocks;
            const uint64_t t_to   = (hi < bits_total) ? hi : bits_total;
            for (uint64_t i = t_from; i < t_to; ++i) {
                const uint64_t li = i - lo;
                if ((page[li >> 3] & (uint8_t)(1u << (li & 7))) == 0) {
                    platform_log("ravenfs: bitmap tail check failed at bit=%lu (byte=%lu val=0x%02x)",
                                 (unsigned long)i, (unsigned long)(li >> 3),
                                 (unsigned)page[li >> 3]);
                    return fail(RC_ERR_BITMAP_SELF);
                }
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

    /* ── block 位图窗口分配器（W2）：hint = 数据区首块（结构区上界）── */
    if (!blk_alloc_.init(this)) return fail(RC_ERR_STATE);

    mounted = true;
    *res = RC_OK;

    platform_log("ravenfs: mounted dev=%s lbs=%u world_base_lba=%lu total_blocks=%lu "
                 "bitmap_start=%lu bitmap_blocks=%lu inode_base=%lu inode_pieces=%lu "
                 "inodes=%lu root_dentry=%lu",
                 dev->name(),
                 (unsigned)g.lbs,
                 (unsigned long)g.world_base_lba,
                 (unsigned long)g.total_blocks,
                 (unsigned long)g.bitmap_start,
                 (unsigned long)g.bitmap_blocks,
                 (unsigned long)g.inode_plane_base,
                 (unsigned long)g.inode_pieces,
                 (unsigned long)inode_count(),
                 (unsigned long)g.root_dentry_blk);

    platform_log("ravenfs: inode data plane mode=%s extents=%u pieces=%lu",
                 inode_plane_.disk_is_direct() ? "direct" : "tree",
                 (unsigned)inode_plane_.extent_count(),
                 (unsigned long)inode_plane_.pieces());

    platform_log("ravenfs: root inode type=%u link_count=%u size=%lu",
                 (unsigned)RFS_INO1_GET_TYPE(root.word1),
                 (unsigned)root.link_count,
                 (unsigned long)root.size);

    if (name_plane_.empty()) {
        platform_log("ravenfs: name data plane empty (无长名或未分配)");
    } else {
        platform_log("ravenfs: name data plane mode=%s extents=%u pieces=%lu bytes=%lu",
                     name_plane_.disk_direct() ? "direct" : "tree",
                     (unsigned)name_plane_.extent_count(),
                     (unsigned long)name_plane_.pieces(),
                     (unsigned long)name_plane_.bytes());
    }
    return true;
}

void mount::shutdown()
{
    /* 分配器先拆（fr 的兜底落盘可能还要写 SB；blk 的窗口页靠它释放），
     * io 最后关。W6：未 flush 的 pending 区间直接丢弃——只泄漏，绝不提前 free。 */
    pending_.drop();
    fr_alloc_.shutdown();      /* 兜底 best-effort 落盘：可能还要用映射面 */
    inode_plane_.shutdown();
    name_plane_.shutdown();
    blk_alloc_.shutdown();
    io_.shutdown();
    mounted = false;
}

/* ════════════════════════════════════════════════════════════════
 * inode 读写（direct 态数据面）
 * ════════════════════════════════════════════════════════════════ */

/**
 * inode 8K 片的 RMW 缓冲（W7.5）。
 *
 * 纪律与 `rfs_extent.cpp` 的 `node_mem` 相同：8K 级缓冲一律走堆 + RAII，
 * 退出即还，**不占调用者线程栈**。
 *
 * 为什么必须走堆：这块缓冲曾经是 `uint8_t piece[piece_bytes]`。kshell 线程的
 * 私有内核栈默认只有 4 页（16 KiB），而挂载链本身已经要 `mount::boot` 4.2 KiB
 * + `fr_allocator::load` 4.2 KiB，再从 `mount::boot` 掉进 `inode_read` 时叠上
 * 这 8.2 KiB，直接踩到栈底 guard page（2026-11-07 实测 #PF，CR2 = guard 末字节）。
 * 根因是这块 8K 片放错了地方，不是栈分配器少给页：`stack_alloc(4)` 给的是
 * 4 页可用 + 1 页 guard，账目正确。
 *
 * 为什么按调用分配而不是挂到 mount 上：一次 RMW 用完即还，不需要让每个挂载卷
 * 常驻 8 KiB；且 inode_read/inode_write 只互相独立调用（read 的 callee 只有
 * locate/read_piece），不存在同一缓冲被重入使用的情况。
 */
namespace {

struct piece_mem {
    uint8_t* p = new uint8_t[piece_bytes];
    piece_mem() = default;
    ~piece_mem() { delete[] p; }
    piece_mem(const piece_mem&) = delete;
    piece_mem& operator=(const piece_mem&) = delete;
    bool ok() const { return p != nullptr; }
    uint8_t* data() const { return p; }
};

} // namespace

bool inode_read(mount& m, uint64_t ino, raven_Inode_t* out)
{
    if (out == nullptr) return false;

    uint64_t piece_blk = 0, off = 0;
    if (!m.inode_plane_.locate(m, ino, &piece_blk, &off)) return false;

    piece_mem piece;
    if (!piece.ok()) return false;
    if (!m.io_.read_piece(piece_blk, piece.data())) return false;

    __builtin_memcpy(out, piece.data() + off, inode_bytes);
    return true;
}

bool inode_write(mount& m, uint64_t ino, const raven_Inode_t& in)
{
    uint64_t piece_blk = 0, off = 0;
    if (!m.inode_plane_.locate(m, ino, &piece_blk, &off)) return false;

    /* 8K 片 RMW：同片的其它 31 个 inode 不能被顺手覆盖 */
    piece_mem piece;
    if (!piece.ok()) return false;
    if (!m.io_.read_piece(piece_blk, piece.data())) return false;

    __builtin_memcpy(piece.data() + off, &in, inode_bytes);
    return m.io_.write_piece(piece_blk, piece.data());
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

} // namespace rfs
