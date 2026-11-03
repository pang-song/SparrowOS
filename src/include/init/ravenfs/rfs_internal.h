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
#include "util/crc32.h"
#include "init/core_hardwares/block_device.h"
#include "init/ravenfs/rfs_platform.h"
#include "init/ravenfs/rfs_alloc.h"
#include "init/ravenfs/rfs_iplane.h"
#include "init/ravenfs/rfs_nameplane.h"
#include "ravenfs/disk_struct_v2.0.h"
#include "ravenfs/rc.hpp"

namespace rfs {

inline constexpr uint64_t fs_block_bytes  = 4096;   ///< FS_block 恒 4K
inline constexpr uint64_t piece_bytes     = 8192;   ///< inode/B+tree 片 8K
inline constexpr uint32_t inodes_per_piece = 32;    ///< 每 8K 片 32 个 256B inode
inline constexpr uint64_t inode_bytes     = 256;    ///< raven_Inode_t
/* DMA scratch 目标 1 MiB：设备单命令上限由 PRP/MDTS 决定（本机 PRP ≈ 2 MiB），
 * 大请求才能摊薄小命令延迟（真盘 64K 单条 ~0.4ms，1 MiB 单条 ~0.37ms@2.9GB/s）。
 * 分配要物理连续：拿不到按 512K/256K/64K 阶梯回退（见 rfs_io.cpp::init）。 */
inline constexpr uint64_t scratch_bytes     = 1 * 1024 * 1024;
inline constexpr uint64_t scratch_min_bytes = 64 * 1024;

/// 从 SB 推导出的几何。所有块号都是 FS_block 坐标（0 = SB 之后第一块）。
struct geom {
    uint32_t lbs            = 4096;
    uint64_t world_base_lba = 1;   ///< FS_block[0] 在设备 LBA 空间的起点（mkfs 契约：1×4Kn）
    uint64_t total_blocks   = 0;
    uint64_t bitmap_start   = 0;
    uint64_t bitmap_blocks  = 0;
    uint64_t inode_plane_base = 0; ///< inode 数据面**首个**物理片基（日志/观察用）
    uint64_t inode_plane_end  = 0; ///< 数据面物理上界（max phys+length；结构区推导）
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

struct mount;

/**
 * 延迟释放账本（W6）：extent 树 unmap / truncate 缩容 / 整树回收产生的物理区间。
 *
 * 纪律（draft §5.1）：新 inode 落盘之前绝不 free——先 inode 后 free。
 *   · 数据面把待释放区间按 inode 索引挂在这里（不区分 direct run / 树节点）；
 *   · entity 在 inode_write 成功之后 flush(ino)，此时旧引用已从盘面消失；
 *   · 提交失败 / 卸载：drop()——只允许泄漏，绝不让盘上 inode 指向已 free 的块。
 *
 * 与 W5 的 `file_t.delayed[32]` 并存：那条路径是 direct 换 run 的定长账本；
 * 本账本是动态的（extent 缩容可能涉及成百上千条记录），按 ino 分桶。
 */
struct pending_free {
    uint64_t ino    = 0;   ///< 归属 inode（提交点分组）
    uint64_t base   = 0;   ///< FS_block 基块
    uint64_t blocks = 0;   ///< 块数
};

class pending_frees {
public:
    pending_frees() = default;
    ~pending_frees() { drop(); }
    pending_frees(const pending_frees&) = delete;
    pending_frees& operator=(const pending_frees&) = delete;

    /// 挂账一条区间（base/blocks 非零）。返回 false = 堆耗尽（区间未挂上）。
    bool add(uint64_t ino, uint64_t base, uint64_t blocks);
    /// 释放 ino 名下全部挂账（**调用前该 inode 必须已成功写回盘面**）。
    void flush(mount& m, uint64_t ino);
    /// 丢弃全部挂账（只泄漏，不提前 free）。
    void drop();
    /// 观察口（自测）：条目数 / 某 inode 的挂账块数
    uint32_t count() const { return n_; }
    uint64_t blocks_for(uint64_t ino) const;

private:
    bool grow();
    pending_free* v_ = nullptr;
    uint32_t n_   = 0;
    uint32_t cap_ = 0;
};

/**
 * 一个已挂载卷的内部状态（entity 通过 pimpl 持有）。
 * W1：SB 三连验 + 几何 + root inode；W2：block 位图窗口分配器 + inode 数据面 fr；
 * W6：延迟释放账本（extent 树 / punch / truncate）；
 * W7.5：inode 数据面映射面（direct / tree 两态）+ fr 用尽动态扩容。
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
    iplane        inode_plane_;  ///< W7.5：inode 数据面映射面（direct / tree 两态）
    name_plane    name_plane_;   ///< W7.6：root 目录名字数据面映射（只读，长名尾部）
    pending_frees pending_;      ///< W6：inode 提交后再释放的物理区间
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

    /**
     * 分配一个 inode 槽（W7.5）：fr best-fit；用尽 → **grow** 增片后重试。
     * 这是「fr 用尽动态扩容」的唯一上层入口（dentry_create 走它）。
     * @return RC_OK / RC_ERR_NO_INODE / RC_ERR_NO_BLOCK（卷满增片失败）/
     *         RC_ERR_STATE / RC_ERR_IO
     */
    int alloc_inode(uint64_t* ino);
};

/**
 * CRC32（反射多项式 0xEDB88320，与盘侧 mkfs/sbinfo 同算法）。
 * SB 与 fr 快照共用。
 *
 * 实现已提到 `util/crc32.h`（GPT 解析也要用同一条算法）。这里保留
 * `rfs::crc32_compute` 这个名字只是让既有调用点与宿主测试不改名；
 * 新代码直接包含 util/crc32.h，不要再从这里借道。
 */
inline uint32_t crc32_compute(const void* data, uint64_t len)
{
    return crc32::compute(data, len);
}

/**
 * inode 访问（W7.5：direct + tree 两态统一走 iplane::locate，不再做 direct 算术）。
 * inode_write 做 8K 片 RMW，不维护任何缓存。
 */
bool inode_read(mount& m, uint64_t ino, raven_Inode_t* out);
bool inode_write(mount& m, uint64_t ino, const raven_Inode_t& in);

/* ════════════════════════════════════════════════════════════════
 * inode 时间戳 —— 建/改文件时必须落盘的东西
 *
 * 盘上格式本来就有：raven_Inode_t 的 mtime/ctime/atime（各 8B 秒，偏移
 * [48:72)）与三个纳秒余数（m_ns_stamp/c_ns_stamp/a_ns_stamp，[16:28)）。
 * Linux 侧驱动自己建文件时会填（ravenfs/linux/.../inode_cache.c:129
 * inode_set_mtime），但**这套裁剪版驱动此前一处都没写** —— 结构体零初始化后
 * 直接落盘。后果：所有由 init 写出的日志在宿主眼里都是 1970-01-01，
 * 打捞时只能靠内容猜"哪个是刚才那次实验"。
 *
 * 时钟唯一来源：platform_time_now()（= init_time_now，RTC 锚定 + TSC/HPET 外推，
 * 见 init/util/init_time.h）。RTC 读失败时 posix_s = 0 —— 那是"这台机器没有
 * 可用墙钟"，与"根本没写"在宿主上看起来一样，但至少这里不再人为制造 0。
 *
 * 语义按 POSIX / Linux 惯例：
 *   · create            → mtime = ctime = atime = now（新文件三者同刻）
 *   · write / truncate  → mtime = ctime = now，atime 不动
 *     （本裁剪版不做读时间戳；Linux 侧也走 relatime，读不动 mtime）
 * ════════════════════════════════════════════════════════════════ */
inline void inode_touch_create(raven_Inode_t& in)
{
    wall_clock_point_t now{};
    platform_time_now(&now);
    in.mtime      = now.posix_s;
    in.ctime      = now.posix_s;
    in.atime      = now.posix_s;
    in.m_ns_stamp = now.nanoseconds;
    in.c_ns_stamp = now.nanoseconds;
    in.a_ns_stamp = now.nanoseconds;
}

inline void inode_touch_modify(raven_Inode_t& in)
{
    wall_clock_point_t now{};
    platform_time_now(&now);
    in.mtime      = now.posix_s;
    in.ctime      = now.posix_s;
    in.m_ns_stamp = now.nanoseconds;
    in.c_ns_stamp = now.nanoseconds;
}

} // namespace rfs
