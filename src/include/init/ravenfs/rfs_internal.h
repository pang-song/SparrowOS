#pragma once
/**
 * rfs_internal.h — 裁剪版 RavenFS 的内部契约（W1：io / geom / mount；W4：blk_group + 常驻位图）
 *
 * 定位：
 *   · 只给 src/init/ravenfs/ 下的 .cpp 与宿主自测用，不进公共头；
 *   · 盘结构真值只用 <ravenfs/disk_struct_v2.0.h> / <ravenfs/rc.hpp>；
 *   · 单线程、同步；堆由 env 注入（mount 要求非空 heap）；无异常/RTTI。
 *
 * 数据地址契约：
 *   · blk::device 的 read/write 收物理地址；本层所有数据经 64KB DMA scratch
 *     中转，调用方给的是普通 CPU VA。
 *   · FS_block 恒 4096B；设备 LBS 可以是 512/4096，按
 *     `world_base_lba * lbs == 4096` 换算。
 */
#include <stdint.h>
#include "util/crc32.h"
#include "abi/env_page_space.h"
#include "init/core_hardwares/block_device.h"
#include "init/ravenfs/rfs_env.h"
#include "init/ravenfs/rfs_platform.h"
#include "init/ravenfs/rfs_alloc.h"
#include "init/ravenfs/rfs_alloc_core.h"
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

/* ── 位图粒度：1 个盘上位图块 = 4K × 8bit = 32768 bit（128MiB 数据区）──
 * mkfs v2.0 的几何（每 32768 块一个位图块）与 blk_group 单分片的片下限
 * 都用这一对常量；`bitmap_block_bytes` 必须等于 fs_block_bytes（下面有
 * static_assert 锁死）。名字从 W2 的 bitmap_window_* 改来——窗口分配器已在
 * W4 换芯时删除，这个常量现在描述的是「一个位图块的粒度」，不再是内存窗口。 */
inline constexpr uint64_t bitmap_block_bytes = 4096;
inline constexpr uint64_t bitmap_block_bits  = bitmap_block_bytes * 8;  ///< 32768 bit

struct mount;

/* ════════════════════════════════════════════════════════════════
 * 环境分派层 —— 四个平台自由函数的「env 优先」入口
 *
 * 语义统一：env（或其上的某张子表）为空 → 退回 rfs_platform.h 的旧自由函数，
 * 逐字节保持迁移期行为；env 齐备 → 走世界注入的表。两条路径都能跑通，这一跳
 * 不删兼容分支（接线条款见 rfs_env.h）。
 *
 * 为什么都做成 inline 小函数而不是宏：调用点要能按名传 mount 的 env，宏会把
 * 参数求值两次；这些 helper 无状态，编译器在 env 为编译期 nullptr 时直接消掉
 * 分支。
 * ════════════════════════════════════════════════════════════════ */

/**
 * 日志分派。level 取 LOG_LEVEL_*（abi/env_properties.h）；旧路径的
 * platform_log 没有级别参数，丢弃 level —— 这是"世界还没接线"时唯一可行的
 * 保真做法（旧世界自己决定格式与出口）。
 *
 * varargs 转发说明：platform_log 与 log_env_t::log **都只收 `...`，没有
 * va_list 变体**，所以这里无法 va_start/va_end 二次转发。改用 GCC 的
 * `__builtin_va_arg_pack()`：inline helper 把调用方的参数包原样透传给下游，
 * 零格式化、零截断、零中间缓冲（格式化仍由目标出口自己做，与直呼完全同形）。
 * 代价：本函数**必须**被内联 —— 用 always_inline 钉死，否则大函数（如
 * mount::boot）里 GCC 会按成本模型放弃内联并报 invalid use of va_arg_pack。
 * 也不可用于非 GCC 编译器；本项目内核/宿主自测均为 g++，符合宪法 §1.2。
 */
inline __attribute__((always_inline)) void
rfs_log(const rfs_env_t* env, uint8_t level, const char* fmt, ...)
    __attribute__((format(printf, 3, 4)));

inline __attribute__((always_inline)) void
rfs_log(const rfs_env_t* env, uint8_t level, const char* fmt, ...)
{
    if (env != nullptr && env->log != nullptr && env->log->log != nullptr) {
        env->log->log(env->log->ctx, level, fmt, __builtin_va_arg_pack());
    } else {
        platform_log(fmt, __builtin_va_arg_pack());
    }
}

/**
 * 墙钟分派。env->clock->now 与 platform_time_now 同一契约（一次调用 = 一个
 * 相干瞬间；posix_s == 0 = 本世界无墙钟），见 util/wall_clock.h。
 * 类型对齐已静态确认：wall_clock_point_t::nanoseconds 是 uint32_t，
 * wall_clock_env_t::now 的第三个入参正是 uint32_t*。
 */
inline void rfs_time_now(const rfs_env_t* env, wall_clock_point_t* out)
{
    if (out == nullptr) return;
    if (env == nullptr || env->clock == nullptr || env->clock->now == nullptr) {
        platform_time_now(out);
        return;
    }
    env->clock->now(env->clock->ctx, &out->posix_s, &out->nanoseconds);
}

/**
 * DMA 两表（page + window）是否可用 —— alloc 与 free **必须**共用这一条判据，
 * 否则会出现「alloc 走了旧路径、free 走进 env 池」的跨池归还（同一批页被两份
 * 账本各算一次，比泄漏更糟）。任何一项缺失都退回旧路径。
 */
inline bool rfs_dma_env_usable(const rfs_env_t* env)
{
    if (env == nullptr || env->page == nullptr || env->window == nullptr) return false;
    if (env->page->calloc == nullptr || env->page->calloc_alignlog2 == nullptr ||
        env->page->free == nullptr)
        return false;
    if (env->page->pg_size_log2 != page_space_4k::pg_size_log2) return false;
    if (env->window->ram_va == nullptr) return false;
    return true;
}

/**
 * 物理连续 DMA 缓冲分派。env 路径 = page（页框 PA）+ window（PA→VA）两张表
 * 拼出 dma_mem，与 platform_dma_alloc 的输出结构完全同形。
 *
 * 清零：用 calloc 族而不是 alloc —— 旧 platform_dma_alloc 在返回前就把整段
 * 写 0（三世界 8 份实现一致），调用方也依赖这一点（例如网卡 RMON 页靠全零
 * 做受控回退）。这里必须逐字节对齐旧行为；省掉那次清零是单独一跳的优化。
 *
 * 对齐：align 由设备 dma_alignment 决定，必须尊重（否则设备收到不合规 PA）。
 * 因此 calloc 也走 _alignlog2 变体，align_ppn 就是 page_space_4k 换算出的
 * ppn 坐标对齐；align_ppn == 0（4K 对齐）时退回普通 calloc。
 *
 * 页框大小守卫见 rfs_dma_env_usable：page_space_4k 的 to_pa / page_count 是
 * 编译期常量口径，世界若给的不是 4K 页框，换算会整段错位 —— 退回旧路径。
 */
inline bool rfs_dma_alloc(const rfs_env_t* env, uint64_t bytes, uint32_t align,
                          dma_mem* out)
{
    if (out == nullptr) return false;
    *out = dma_mem{};

    if (!rfs_dma_env_usable(env)) {
        return platform_dma_alloc(bytes, align, out);
    }
    if (bytes == 0) return false;

    const uint64_t pages     = page_space_4k::page_count(bytes);
    const uint8_t  align_ppn = page_space_4k::align_ppn_log2(align);
    if (pages == 0) return false;

    const uint64_t ppn = (align_ppn == 0)
                             ? env->page->calloc(env->page->ctx, pages)
                             : env->page->calloc_alignlog2(env->page->ctx, pages,
                                                           align_ppn);
    if (!page_space_4k::valid(ppn)) return false;

    const uint64_t pa = page_space_4k::to_pa(ppn);
    void* va = env->window->ram_va(env->window->ctx, pa);
    if (va == nullptr) {
        /* 拿不到 VA 的页框无人能用：立刻归还，别把它记成一次泄漏 */
        env->page->free(env->page->ctx, ppn, pages);
        return false;
    }

    out->va    = va;
    out->pa    = pa;
    out->bytes = page_space_4k::bytes_of(pages);
    return true;
}

/// 归还 rfs_dma_alloc 的结果；无效值（va == nullptr）no-op，与旧路径同语义。
inline void rfs_dma_free(const rfs_env_t* env, dma_mem m)
{
    if (!m.valid()) return;

    /* 判据与 rfs_dma_alloc 共用 rfs_dma_env_usable：不可用时那块内存就是
     * platform_dma_alloc 给的，只能还给 platform。 */
    if (!rfs_dma_env_usable(env)) {
        platform_dma_free(m);
        return;
    }

    const uint64_t pages = m.bytes >> page_space_4k::pg_size_log2;
    if (pages == 0) return;
    env->page->free(env->page->ctx, m.pa >> page_space_4k::pg_size_log2, pages);
}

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
 *
 * ── 暂存缓冲的归属（DMA 纪律）────────────────────────────────────
 * 与盘面块数据打交道、且**生命周期 = 整个挂载期**的暂存缓冲，一律走
 * `platform_dma_alloc`（物理连续、可作设备目标），挂在 io 上，mount 时一次
 * 分配、shutdown 一次归还：
 *   · scratch_  64K..1M  批量/4K/8K 的通用 DMA 中转（read_lba/write_lba）；
 *   · page_     4K       单块暂存（boot 位图自检 / fr load / nameplane / SB 副本）；
 *   · piece_    8K       inode 片 RMW（inode_read/inode_write 直接对设备读写）。
 * 它们**绝不能**再放回线程栈或 `new[]`：前者会叠穿内核栈（2026-11-07 事故），
 * 后者既不是 DMA 可见、失败时又是 `operator new` panic 而不是可回滚的 false。
 *
 * 例外（保持 `new[]`）：按调用分配的**变长**缓冲（fr 快照区最多数百 KB、
 * extent/dentry 的 8K 节点缓冲）。它们不与设备直接交换地址（先经 scratch_
 * 中转），且 panic.elf 的 platform_dma_free 是空实现——按调用 DMA 分配会在
 * panic 现场逐次泄漏。这类缓冲的生命周期纪律见 rfs_extent.cpp 的 node_mem。
 *
 * 单线程世界：page_/piece_ 是每卷一份的共享暂存，调用方只允许「读/写一块 →
 * 立刻用完」，不得跨调用持有，也不得在持有期间再进入会使用同一块的路径。
 */
class io {
public:
    io() = default;
    ~io();
    io(const io&) = delete;
    io& operator=(const io&) = delete;

    /**
     * 绑定设备并分配三块常驻 DMA 暂存（scratch / page / piece）。
     *
     * @param m   mount 本体的前身：只用它的 env（env == nullptr = 迁移期旧路径，
     *            三块缓冲仍走 platform_dma_alloc）。
     * @param dev 借入的块设备；失败时内部已回滚并把 dev_ 置空。
     * @param lbs 设备逻辑块大小；0 按 4096 处理。
     */
    bool init(mount& m, blk::device* dev, uint32_t lbs);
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

    /// 4K 单块暂存页（DMA）。成功时 *out 指向 page_ 的 CPU 地址。
    bool read_block_dma(uint64_t blk, uint8_t** out);
    uint8_t* page_va() const { return static_cast<uint8_t*>(page_.va); }

    /// 8K 片暂存（DMA）：直接对设备读/写，不经 scratch、无 memcpy。
    bool read_piece_dma(uint64_t blk);
    bool write_piece_dma(uint64_t blk);
    uint8_t* piece_va() const { return static_cast<uint8_t*>(piece_.va); }

private:
    blk::device* dev_ = nullptr;
    dma_mem      scratch_{};
    dma_mem      page_{};     ///< 4K 单块暂存（DMA）
    dma_mem      piece_{};    ///< 8K inode 片暂存（DMA）
    uint32_t     lbs_ = 4096;
    uint64_t     world_base_lba_ = 1;

    /** 分配这三块缓冲的那个世界的 env（init 时从 mount 取，shutdown 归还时用）。
     *  必须与分配时同一份，否则会把 init 页框池的页还给别的池子。 */
    const rfs_env_t* env_ = nullptr;
};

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

    /// 堆能力注入（mount::boot 调用一次，必须早于任何 add）。
    void set_heap(const heap_env_t* h) { heap_ = h; }

private:
    bool grow();
    const heap_env_t* heap_ = nullptr;  ///< 由 mount::boot 注入；nullptr = 迁移期旧路径
    pending_free* v_ = nullptr;
    uint32_t n_   = 0;
    uint32_t cap_ = 0;
};

/**
 * 一个已挂载卷的内部状态（entity 通过 pimpl 持有）。
 * W1：SB 三连验 + 几何 + root inode；
 * W4：块分配 = blk_group 单分片 + 全量常驻位图 + meta_sync 落盘；
 * W6：延迟释放账本（extent 树 / punch / truncate）；
 * W7.5：inode 数据面映射面（direct / tree 两态）+ fr 用尽动态扩容。
 */
struct mount {
    io    io_;
    geom  g{};
    RavenSuperblock sb{};

    /**
     * 环境装配（借入；nullptr = 未注入，boot 会在需要堆时拒绝挂载）。
     * 由 ravenfs_entity_t 构造函数校验后转交，生命周期与本挂载相同。
     */
    const rfs_env_t* env = nullptr;

    /// 堆能力视图：env 未注入时为 nullptr。块分配器的位图常驻需要它，
    /// boot 会因此返回 RC_ERR_STATE（不再有 operator new 的迁移期后门）。
    const heap_env_t* heap() const { return (env != nullptr) ? env->heap : nullptr; }

    /* ── 分配器内存态（W4：块分配器换芯，2026-11-18）──
     *
     * 位图**全量常驻**：mount 一次读完整幅位图到 4K 对齐的堆缓冲，整个挂载
     * 会话只改内存（blk_group 的区间树 + 位图缓冲两份必须同步）；只有
     * `meta_sync()` / umount 才把位图写回盘。崩溃窗口因此扩大到整个挂载
     * 会话（设计方批准的取舍：掉电只泄漏，不双发）。
     *
     * 单分片：cpu_slots = 1、cpu_id = nullptr、min_slice_bits = 1 个位图块
     * → slice_count() == 1。trimmed 是单线程世界，不做多核分片路由。
     *
     * 可分配区域 [data_start_, data_end_)：
     *   · meta_floor_ = 1（设计方拍板 2026-11-18）——只含**块 0 的 SB 区**。
     *     不再钉任何地址区间：inode 平面（D4）与根 dentry（W5 追加拍板）的
     *     当前占用都由位图 used 保护 + boot §5.4 三条断言逐块证明。根树增长
     *     会搬家（w3/w75 实测），地址 floor 必然漂移，钉上去轻则丢空间、
     *     重则 best-fit 落到 floor 之下被守卫打成 STATE（分配器瘫痪）。
     *   · data_end_ = bitmap_start（位图区起点，开区间）。
     *   · blk_alloc 的落点守卫只剩两头：落进 [0, floor) 或 ≥ data_end = 位图
     *     漏标（命中 = 回滚树 + RC_ERR_STATE）。
     */
    uint8_t* bitmap_ = nullptr;             ///< 常驻；4K 对齐；大小 = bitmap_blocks × 4K
    uint64_t bitmap_bytes_ = 0;
    uint64_t meta_floor_ = 0;               ///< = 1（拍板 2026-11-18：只保块 0 SB 区；根 dentry 归 §5.4 断言③）
    uint64_t data_start_ = 0;               ///< = meta_floor_
    uint64_t data_end_   = 0;               ///< = g.bitmap_start
    uint64_t blk_free_overlap_ = 0;         ///< 幂等释放吞掉的重叠次数（诊断）
    blk_group blocks_;                      ///< 块组（单分片）：区间树 + 位图两份账

    fr_allocator  fr_alloc_;     ///< inode 数据面 fr（快照 load / sync 仍在本类）
    iplane        inode_plane_;  ///< W7.5：inode 数据面映射面（direct / tree 两态）
    name_plane    name_plane_;   ///< W7.6：root 目录名字数据面映射（只读，长名尾部）
    pending_frees pending_;      ///< W6：inode 提交后再释放的物理区间
    bool     mounted = false;
    bool     unclean_prev_ = false;  ///< 上次会话没有干净卸载收据（write_lifecycle(true) 判定）
    uint64_t mount_start_s = 0;  ///< 本次挂载的墙钟秒（system_mount_time_accumulate 用）

    /* ── 块操作的全部入口（调用点只允许走这里，不直接碰 blocks_）──
     *
     * 每一层都把「区间树」与「常驻位图」两份账同步；失败原子性由
     * blk_group 的 prepare/trim 保证，位图只在树操作成功之后才改。
     */

    /// 硬分配：best-fit + 2^align_log2 对齐。成功后校验落点不越出
    /// [meta_floor_, data_end_)；越界 = 位图漏标 → 回滚树并 RC_ERR_STATE。
    /// @return RC_OK / RC_ERR_NO_BLOCK / RC_ERR_STATE
    int blk_alloc(uint64_t count, uint8_t align_log2, uint64_t* base);

    /// 软分配（hint 起扫、允许部分交付），语义对位 blk_group::alloc_soft。
    /// @return RC_OK（*got ∈ [1, want]）/ RC_ERR_NO_BLOCK / RC_ERR_STATE
    int blk_alloc_soft(uint64_t want, uint64_t* base, uint64_t* got);

    /// 物理尾锚定认领：从 after_base 的紧邻块起认领 ≤ count 的连续空闲前缀。
    /// @return RC_OK（*got ≥ 1，可能 < count）/ RC_ERR_NO_BLOCK（*got = 0）/
    ///         RC_ERR_STATE（参数非法 / 落在不可搬迁结构区）
    int blk_occupy_tail(uint64_t after_base, uint64_t count, uint64_t* got);

    /// 释放 [base, base+count)。**幂等**：整段已空闲（RC_ERR_OVERLAP）按成功
    /// 返回并累加 blk_free_overlap_ ——既有 46 处调用点依赖重复释放不报错。
    /// 部分重叠时 blk_group 不会释放任何一段（只泄漏，不误放他人块）。
    /// @return RC_OK / RC_ERR_STATE（越出数据区）
    int blk_free(uint64_t base, uint64_t count);

    /// 某块是否已占用（越界 false）。
    bool blk_test(uint64_t blk) const;

    /**
     * 把一段已归属但盘面位图漏标的块重新钉成 used（崩溃恢复专用）。
     * 逐块走 occupy_soft：已 used 的块幂等跳过，free 的块即时占住；
     * 最后把整段同步进常驻位图。落在 [0, meta_floor_) 的块本来就不由数据区
     * 发放（mkfs 的根 dentry 叶可能在块 0），视为已受保护；越出数据区 /
     * 占块失败 → RC_ERR_STATE。只供 reconcile_inode_free_set 用，热路径不用。
     */
    int blk_mark_used(uint64_t base, uint64_t count);

    /// 常驻位图整幅写回盘面（无 dirty 概念）。@return RC_OK / RC_ERR_IO
    int blk_bitmap_flush();

    /**
     * 元数据提交的**唯一落盘点**（幂等）：
     *   位图 → 映射树节点 → fr 快照 → flush → 单块换 SB → flush
     * （前四步由 fr_allocator::sync 编排；此处再补一次位图兜底与设备 flush）
     * → `blk_bitmap_flush()` → `io_.flush()`。
     *
     * 为什么位图是最后一次兜底：fr sync 的 ③ 已经写过一次位图，但失败返回
     * 之前可能又分配过块；重复整幅写代价 = bitmap_blocks×4K，换来「任何一步
     * 失败后重试」都不会留下盘面旧位图（重试幂等）。
     */
    int meta_sync();

    /// 可分配区空间账（只读；字段与旧 blk_allocator::space 同口径）。
    struct space_info {
        uint64_t data_start;
        uint64_t data_end;
        uint64_t free_blocks;
        uint64_t largest_run;
    };
    /// @return RC_OK / RC_ERR_STATE（未挂载）
    int space_scan(space_info* out);

    /**
     * 挂载。
     * @param res 0 = RC_OK；否则 RC_ERR_*（正数）。res 非空。
     * 失败时对象已 shutdown，可安全析构。
     *
     * 挂载成功后会回写 Primary SB 的卷生命周期字段（挂载收据）。这是本驱动
     * **唯一一处挂载期写盘**；写失败只降级（打日志），不改挂载结果。
     */
    bool boot(blk::device* dev, int* res, const rfs_env_t* env = nullptr);

    /**
     * 卷生命周期字段回写（Primary SB = 设备字节 0，读改写 + 重算 crc + flush）。
     *   is_mount = true  → latest_mount_time = now；system_mount_counter++；
     *                      上次会话没有干净收据（max(latest_mount, latest_syn) >
     *                      latest_umount）时 abnormal_shutdown_counts++；
     *                      mount_start_s = now。
     *   is_mount = false → latest_umount_time = now；latest_syn_time = 同一个 now
     *                      （设计方口径 2026-11-07：本驱动不做周期 syn 戳，
     *                      latest_syn 就写最后一次干净卸载时刻）；
     *                      system_mount_time_accumulate += now - mount_start_s。
     * 无墙钟（posix_s == 0）、SB 正身/crc 复核失败、I/O 失败 → 返回 false，
     * 盘上一个字节都不动。
     */
    bool write_lifecycle(bool is_mount);

    /// 卸载：回写干净卸载收据 → fr 兜底 → 位图整幅写回 → 拆块组 → 还位图 → scratch。幂等。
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

    /// 上次会话是否缺干净卸载收据（由 write_lifecycle(true) 在 boot 末尾判定）。
    /// 只表达「盘上 fr 可能落后于 inode 写入」这一事实，不代表本次挂载已修复。
    bool unclean_previous_session() const { return unclean_prev_; }

    /**
     * 崩溃恢复：按 dentry 可达集重建 inode 空闲集（fr），并原地落盘。
     *
     * 前提：inode 写入是即时写穿、fr 快照只在 meta_sync 落盘 —— 掉电后盘上
     * fr 会把已分配 inode 仍当空闲，下次挂载再分配就会覆盖活 inode（实测把
     * `sparrowOS_logs/` 目录本身覆盖成 REGULAR，随后 open 报 RC_ERR_STATE）。
     *
     * 流程：DFS 全部目录树（只读、不解析名字）→ 可达 inode 位图 → fr 重建 →
     * 原地重写快照 + 位图 + SB。**不分配任何新块**：空闲区间装不进旧快照区
     * 时返回 RC_ERR_NOT_SUPPORTED，绝不从掉电后的旧块位图里换区。
     *
     * 只应由「确实是脏卷、且可接受恢复成本」的调用方（当前 = kernel 日志卷）
     * 在 unclean_previous_session() 为真时调用；init / panic 不调用。
     *
     * @return RC_OK / RC_ERR_NOT_SUPPORTED（树过深/过大/快照区装不下）/
     *         RC_ERR_STATE / RC_ERR_IO
     */
    int reconcile_inode_free_set();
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
 * 时钟唯一来源：rfs_time_now()（env 注入时走 env->clock，否则退回
 * platform_time_now() = init_time_now，RTC 锚定 + TSC/HPET 外推，
 * 见 init/util/init_time.h）。RTC 读失败时 posix_s = 0 —— 那是"这台机器没有
 * 可用墙钟"，与"根本没写"在宿主上看起来一样，但至少这里不再人为制造 0。
 *
 * 语义按 POSIX / Linux 惯例：
 *   · create            → mtime = ctime = atime = now（新文件三者同刻）
 *   · write / truncate  → mtime = ctime = now，atime 不动
 *     （本裁剪版不做读时间戳；Linux 侧也走 relatime，读不动 mtime）
 *
 * env 入参：这两个 helper 本身不持有 mount，调用方（rfs_dentry / rfs_file）
 * 都有 `mount& m`，传 m.env 即可；nullptr = 迁移期旧路径。
 * ════════════════════════════════════════════════════════════════ */
inline void inode_touch_create(raven_Inode_t& in, const rfs_env_t* env)
{
    wall_clock_point_t now{};
    rfs_time_now(env, &now);
    in.mtime      = now.posix_s;
    in.ctime      = now.posix_s;
    in.atime      = now.posix_s;
    in.m_ns_stamp = now.nanoseconds;
    in.c_ns_stamp = now.nanoseconds;
    in.a_ns_stamp = now.nanoseconds;
}

inline void inode_touch_modify(raven_Inode_t& in, const rfs_env_t* env)
{
    wall_clock_point_t now{};
    rfs_time_now(env, &now);
    in.mtime      = now.posix_s;
    in.ctime      = now.posix_s;
    in.m_ns_stamp = now.nanoseconds;
    in.c_ns_stamp = now.nanoseconds;
}

} // namespace rfs
