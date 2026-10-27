/**
 * rfs_mount.cpp — 裁剪版 RavenFS 的挂载（W1：只读挂载）+ inode 面访问
 *
 * 挂载流程（顺序是契约，失败即回滚）：
 *   ① 分配 DMA scratch（io_.init）
 *   ② 设备 LBA 0 读 4K Primary SB
 *   ③ magic / version / crc32 三连验（crc 覆盖整 4096B，计算时把 crc32 字段清零）
 *   ④ world_base_lba 换算校验：world_base_lba × lbs 必须恰为 4096（FS_block 恒 4K）
 *   ⑤ 几何推导：位图在块世界尾部，inode 数据面 direct 段在头部
 *   ⑥ 位图装载 + 「已占用区」自描述校验（结构区/尾垫位必须全 1）
 *   ⑦ root inode（契约硬编码索引 0）必须是 DIR 且带有效 dentry 根
 *
 * inode 访问（W1 只支持 direct 态数据面）：
 *   inode 逻辑索引 → 8K 片 + 片内 256B 偏移；读写都不缓存，写是整片 RMW。
 *
 * 参考实现只读参考（ravenfs/juvenile_god），本文件不复用其类与容器。
 */
#include "init/ravenfs/rfs_internal.h"

namespace rfs {

namespace {

/* ── CRC32 / Castagnoli 反射多项式 0xEDB88320（与盘侧 mkfs 同算法）──
 * 表用零初始化的静态数组 + 惰性建表：不产生全局 C++ 构造函数。 */
uint32_t crc32_table[256];
bool     crc32_ready = false;

void crc32_init_table()
{
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int j = 0; j < 8; ++j) {
            c = (c >> 1) ^ ((c & 1u) ? 0xEDB88320u : 0u);
        }
        crc32_table[i] = c;
    }
    crc32_ready = true;
}

uint32_t crc32_compute(const void* data, uint64_t len)
{
    if (!crc32_ready) crc32_init_table();

    uint32_t crc = 0xFFFFFFFFu;
    const auto* p = static_cast<const uint8_t*>(data);
    for (uint64_t i = 0; i < len; ++i) {
        crc = crc32_table[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

/* ── inode 平面定位：逻辑索引 → (8K 片首块, 片内字节偏移) ──
 * lblk = idx >> 4（inode → 逻辑 4K 块）; 片 = 2 块 ⇒ 片首块 = base + (lblk & ~1)；
 * 片内偏移 = (idx & 31) × 256B。这是全链路唯一换算入口。 */
struct inode_loc {
    uint64_t piece_blk = 0;
    uint64_t off       = 0;
};

bool inode_locate(const mount& m, uint64_t ino, inode_loc* out)
{
    if (out == nullptr) return false;
    if (m.g.inode_pieces == 0) return false;
    if (ino >= m.inode_count()) return false;

    const uint64_t lblk = ino >> RFS_IDP_SHIFT_INODE_BLOCK;
    out->piece_blk = m.g.inode_plane_base + (lblk & ~1ULL);
    out->off       = (ino & (inodes_per_piece - 1)) * inode_bytes;
    return true;
}

} // namespace

/* ════════════════════════════════════════════════════════════════
 * mount::boot — 挂载
 * ════════════════════════════════════════════════════════════════ */
bool mount::boot(blk::device* dev, int* res)
{
    if (res == nullptr) return false;      /* 内部契约：res 非空 */
    *res = RC_ERR_STATE;                   /* 兜底：任何未显式赋值的出口都是 STATE */

    if (dev == nullptr) return false;

    /* 允许在同一对象上重挂：先释放上一轮的 bitmap / scratch，避免覆盖泄漏 */
    shutdown();

    /* 统一失败出口：先回滚（释放 scratch / bitmap），再落错误码 */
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
    if (!RFS_IDP_CTL_IS_DIRECT(sb.inode_data_ctl)) {
        /* tree 态数据面在 W1 不落地（本卷 inode 上限 1024，mkfs 恒 direct） */
        return fail(RC_ERR_NOT_SUPPORTED);
    }

    g.inode_plane_base = RFS_IDP_CTL_PTR(sb.inode_data_ctl);
    g.inode_pieces     = RFS_IDP_PIECE_COUNT(sb.inode_data_plane_pieces_count);
    g.total_blocks     = sb.total_blocks;

    if (g.total_blocks == 0 || g.inode_pieces == 0) return fail(RC_ERR_STATE);

    /* 位图占块世界尾部：每 32768 块（4K × 8bit）一个 4K 位图块 */
    g.bitmap_blocks = (g.total_blocks + 32767) / 32768;
    if (g.bitmap_blocks == 0 || g.bitmap_blocks > g.total_blocks) {
        return fail(RC_ERR_STATE);
    }
    g.bitmap_start = g.total_blocks - g.bitmap_blocks;
    if (g.bitmap_start >= g.total_blocks) return fail(RC_ERR_STATE);

    /* inode 数据面（每片 2 个 FS_block）不得越进位图区 */
    if (g.inode_plane_base + g.inode_pieces * 2 > g.bitmap_start) {
        return fail(RC_ERR_STATE);
    }

    /* ── 位图装载 ──
     * 走平台 DMA 分配而不是 new：32GiB 卷位图 1MiB，init 堆只有 2MB 且此刻
     * 已被 nvme::init_env 占用一部分；new 的 OOM 是 __builtin_trap() 而非返回空。
     * 平台钩子已把整段清零，这里不再 memset。 */
    bitmap_bytes = g.bitmap_blocks * fs_block_bytes;
    if (!platform_dma_alloc(bitmap_bytes, 4096, &bitmap_mem)) {
        /* 平台钩子只给 bool，没有更细的“无资源”码 */
        return fail(RC_ERR_STATE);
    }
    bitmap = static_cast<uint8_t*>(bitmap_mem.va);

    if (!io_.read_blocks(g.bitmap_start, g.bitmap_blocks, bitmap)) {
        return fail(RC_ERR_IO);
    }

    /* 自描述校验：结构区 [bitmap_start, total_blocks) 与尾垫 [total_blocks, bits) 全 1 */
    for (uint64_t i = g.bitmap_start; i < g.total_blocks; ++i) {
        if ((bitmap[i >> 3] & (uint8_t)(1u << (i & 7u))) == 0) {
            platform_log("ravenfs: bitmap self check failed at bit=%lu (byte=%lu val=0x%02x)",
                         (unsigned long)i, (unsigned long)(i >> 3),
                         (unsigned)bitmap[i >> 3]);
            return fail(RC_ERR_BITMAP_SELF);
        }
    }
    {
        const uint64_t bits_total = g.bitmap_blocks * 32768;
        for (uint64_t i = g.total_blocks; i < bits_total; ++i) {
            if ((bitmap[i >> 3] & (uint8_t)(1u << (i & 7u))) == 0) {
                platform_log("ravenfs: bitmap tail check failed at bit=%lu (byte=%lu val=0x%02x)",
                             (unsigned long)i, (unsigned long)(i >> 3),
                             (unsigned)bitmap[i >> 3]);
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

    platform_log("ravenfs: root inode type=%u link_count=%u size=%lu",
                 (unsigned)RFS_INO1_GET_TYPE(root.word1),
                 (unsigned)root.link_count,
                 (unsigned long)root.size);
    return true;
}

void mount::shutdown()
{
    if (bitmap_mem.valid()) {
        /* 用 bitmap_mem 原值释放：bytes 是平台页对齐后的实际大小 */
        platform_dma_free(bitmap_mem);
    }
    bitmap_mem = dma_mem{};
    bitmap = nullptr;
    bitmap_bytes = 0;
    io_.shutdown();
    mounted = false;
}

/* ════════════════════════════════════════════════════════════════
 * inode 读写（direct 态数据面）
 * ════════════════════════════════════════════════════════════════ */
bool inode_read(mount& m, uint64_t ino, raven_Inode_t* out)
{
    if (out == nullptr) return false;

    inode_loc loc{};
    if (!inode_locate(m, ino, &loc)) return false;

    uint8_t piece[piece_bytes];
    if (!m.io_.read_piece(loc.piece_blk, piece)) return false;

    __builtin_memcpy(out, piece + loc.off, inode_bytes);
    return true;
}

bool inode_write(mount& m, uint64_t ino, const raven_Inode_t& in)
{
    inode_loc loc{};
    if (!inode_locate(m, ino, &loc)) return false;

    /* 8K 片 RMW：同片的其它 31 个 inode 不能被顺手覆盖 */
    uint8_t piece[piece_bytes];
    if (!m.io_.read_piece(loc.piece_blk, piece)) return false;

    __builtin_memcpy(piece + loc.off, &in, inode_bytes);
    return m.io_.write_piece(loc.piece_blk, piece);
}

} // namespace rfs
