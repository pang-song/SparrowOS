#pragma once
/**
 * rfs_internal.h — 裁剪版 RavenFS 的内部契约（W1：io / geom / mount；W2：挂 allocator）
 *
 * 定位：
 *   · 只给 src/init/ravenfs/ 下的 .cpp 与宿主自测用，不进公共头；
 *   · 盘结构真值只用 <ravenfs/disk_struct_v2.0.h> / <ravenfs/rc.hpp>；
 *   · 单线程、同步、无锁；有堆；无异常/RTTI。
 *
 * 数据地址契约：
 *   · blk::device 的 read/write 收物理地址；本层所有数据经 64KB DMA scratch
 *     中转，调用方给的是普通 CPU VA。
 *   · FS_block 恒 4096B；设备 LBS 可以是 512/4096，按
 *     `world_base_lba * lbs == 4096` 换算。
 */
#include <stdint.h>
#include "init/core_hardwares/block_device.h"
#include "init/ravenfs/rfs_platform.h"
#include "init/ravenfs/rfs_alloc.h"
#include "ravenfs/disk_struct_v2.0.h"
#include "ravenfs/rc.hpp"

namespace rfs {

inline constexpr uint64_t fs_block_bytes  = 4096;   ///< FS_block 恒 4K
inline constexpr uint64_t piece_bytes     = 8192;   ///< inode/B+tree 片 8K
inline constexpr uint32_t inodes_per_piece = 32;    ///< 每 8K 片 32 个 256B inode
inline constexpr uint64_t inode_bytes     = 256;    ///< raven_Inode_t
inline constexpr uint64_t scratch_bytes   = 64 * 1024; ///< DMA scratch（16 个 FS_block）

/// 从 SB 推导出的几何。所有块号都是 FS_block 坐标（0 = SB 之后第一块）。
struct geom {
    uint32_t lbs            = 4096;
    uint64_t world_base_lba = 1;   ///< FS_block[0] 在设备 LBA 空间的起点（mkfs 契约：1×4Kn）
    uint64_t total_blocks   = 0;
    uint64_t bitmap_start   = 0;
    uint64_t bitmap_blocks  = 0;
    uint64_t inode_plane_base = 0; ///< inode 数据面 direct 段首块
    uint64_t inode_pieces     = 0; ///< 8K 片数（inode 上限 = pieces × 32）
    uint64_t root_dentry_blk  = 0; ///< root inode.data_root（dentry 树根）
};

/**
 * 同步块 I/O。构造后必须 init()；所有数据经 scratch 中转。
 *
 * 失败语义：返回 false 即本次 I/O 未完成；调用方按 RC_ERR_IO 处理。
 * 不做重试、不做缓存、不做地址合法性校验（契约同 blk::device）。
 */
class io {
public:
    io() = default;
    ~io();
    io(const io&) = delete;
    io& operator=(const io&) = delete;

    bool init(blk::device* dev, uint32_t lbs);
    void shutdown();

    /// 挂载读 SB 后才知道 world_base_lba；之前只允许 read_sb / read_lba。
    void set_world_base_lba(uint64_t v) { world_base_lba_ = v; }

    /// 设备 LBA 0 起读 4K（Primary Superblock）。
    bool read_sb(void* dst);

    /// 设备 LBA 原语（count 单位 = 设备逻辑块）。
    bool read_lba(uint64_t lba, uint64_t count, void* dst);
    bool write_lba(uint64_t lba, uint64_t count, const void* src);

    /// FS_block 原语（4K；自动换算 world_base_lba / LBS）。
    bool read_block(uint64_t blk, void* dst);
    bool write_block(uint64_t blk, const void* src);

    /// 8K 片原语（blk 必须偶；B+tree 节点 / inode 数据面片）。
    bool read_piece(uint64_t blk, void* dst);
    bool write_piece(uint64_t blk, const void* src);

    /// 批量 FS_block（n 无上限，内部按 scratch 分片）。
    bool read_blocks(uint64_t blk, uint64_t n, void* dst);
    bool write_blocks(uint64_t blk, uint64_t n, const void* src);

    bool flush();

    blk::device* dev() const { return dev_; }
    uint32_t lbs() const { return lbs_; }
    uint64_t world_base_lba() const { return world_base_lba_; }
    void* scratch_va() const { return scratch_.va; }
    uint64_t scratch_pa() const { return scratch_.pa; }
    uint64_t scratch_size() const { return scratch_.bytes; }

private:
    blk::device* dev_ = nullptr;
    dma_mem      scratch_{};
    uint32_t     lbs_ = 4096;
    uint64_t     world_base_lba_ = 1;
};

/**
 * 一个已挂载卷的内部状态（entity 通过 pimpl 持有）。
 * W1：SB 三连验 + 几何 + root inode；W2：block 位图窗口分配器 + inode 数据面 fr。
 */
struct mount {
    io    io_;
    geom  g{};
    RavenSuperblock sb{};
    /* 分配器内存态（W2）：block 位图 = 单个 4K 窗口（平台 DMA 分配，物理连续，
     * 不走 init 的 2MB 堆——32GiB 全量位图 1MiB 常驻曾是 W1 审核必修 1 的前兆）；
     * mount 不再常驻全量位图，自检已降级为流式单页扫描（验完即弃）。 */
    blk_allocator blk_alloc_;
    fr_allocator  fr_alloc_;
    bool     mounted = false;

    /**
     * 挂载。
     * @param res 0 = RC_OK；否则 RC_ERR_*（正数）。res 非空。
     * 失败时对象已 shutdown，可安全析构。
     */
    bool boot(blk::device* dev, int* res);

    /// 卸载：释放分配器内存态（含窗口页）+ scratch。幂等。
    void shutdown();

    /// 析构即卸载（RAII）：避免持有者只 delete 不 shutdown 时漏掉窗口/scratch。
    ~mount() { shutdown(); }

    uint64_t inode_count() const { return g.inode_pieces * inodes_per_piece; }
};

/**
 * CRC32（反射多项式 0xEDB88320，与盘侧 mkfs/sbinfo 同算法）。
 * SB 与 fr 快照共用；rfs_mount.cpp 提供定义。
 */
uint32_t crc32_compute(const void* data, uint64_t len);

/**
 * inode 访问（W1：只支持 inode 数据面 direct 态）。
 * inode_write 做 8K 片 RMW，不维护任何缓存。
 */
bool inode_read(mount& m, uint64_t ino, raven_Inode_t* out);
bool inode_write(mount& m, uint64_t ino, const raven_Inode_t& in);

} // namespace rfs
