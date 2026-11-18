#pragma once
/**
 * rfs_extent.h — 裁剪版 RavenFS 的文件区段树（extent B+tree，W6）
 *
 * 定位（draft §8 W6 红线：extent 的 map/unmap 必须真做）：
 *   · 本头只给 src/init/ravenfs/ 下的 .cpp 与宿主自测用，不进公共头；
 *   · 盘结构真值只用 <ravenfs/disk_struct_v2.0.h> / <ravenfs/magics.h>；
 *   · 单线程、同步、无锁、无元数据缓存——节点按需直读盘（8K 片），改完立即写回；
 *   · 本层**只动树**：数据块 alloc/free 归调用方（god `extent_map_range` 责任外显
 *     契约同款），树节点块（8K = 2 FS_block，恒 2 块对齐）的分配/释放在本层内部；
 *   · 根更替（分裂建新根 / 根收缩）经 `uint64_t* root_blk` 带出，**不碰 inode**；
 *     提交权归调用方（句柄里的 inode 映像 → entity close 写回）。
 *
 * 盘上编码（对照 god extent_* 五件套 + disk_struct_v2.0.h）：
 *   · 节点恒 8192B = 2 个 FS_block，起点 2 块对齐（io::read_piece/write_piece）；
 *   · 阶 337、数组容量 338（第 338 槽 = 插入瞬时槽）；非根欠载阈值 < 168；
 *   · 叶：`Bptree_extent_leaf_node_t`，条目 `extent_t{length, fblkbase, block_base}`，
 *     按 fblkbase 严格升序、互不重叠；`block_base` 是 **ptr_in_idx 编码**
 *     （物理块号 << 12，与 direct 态 inode.data_root 的“原值”不同）；
 *   · 内节点：`Bptree_extent_inner_node_t`，hint.key = 子树**最大开边界**
 *     （fblkbase+length），路由 = 第一个 key > target（严格上界；target == key
 *     必须落右子树）；
 *   · meta.parent_ptr 四件套：count[0:10) | inner:1 | root:1 | ptr[12:64) 52 位；
 *     文件树根无 ".."：ptrs[1] 恒 INVALID；根 meta.ptr = owner inode（审计锚）；
 *   · 叶链：ptrs[1] 前驱 / ptrs[2] 后继（仅非根叶有效）；根叶两者恒 INVALID；
 *   · 魔数：普通文件区段树用 BPTREE_MAGIC1..4（`is_extent_node_kind` 的默认档）。
 *
 * 不变量（map/unmap 的共同义务）：
 *   1. 叶内按 fblkbase 升序、互不重叠、**无“可合并的相邻条目”**——即不存在
 *      `a.fblkbase + a.length == b.fblkbase && phys(a)+a.length == phys(b)`。
 *      god 的 map 只做叶内四形态融合、跨界残留交激进重建；本实现把 L/R 融合
 *      扩展到**跨叶**（前驱叶末项 / 后继叶首项），让不变量在叶边界也成立。
 *   2. 内节点 hint.key == 子树最大开边界（任何改变子树 max 的改动都要上溯刷新）。
 *   3. 非根节点 count ∈ [168, 337]（叶/内同）；根可空、可单条。
 */
#include <stdint.h>
#include "init/ravenfs/rfs_internal.h"

namespace rfs {

inline constexpr uint64_t extent_node_bytes = 8192;   ///< 一个 B+tree 节点 = 8K = 2 FS_block
inline constexpr uint64_t extent_node_blocks = 2;
inline constexpr uint64_t extent_node_align  = 2;     ///< 起点 2 块（8K）对齐
inline constexpr uint16_t extent_order       = 337;   ///< 阶（+1 瞬时槽 = 数组 338）
inline constexpr uint16_t extent_min_fill    = 168;   ///< 非根欠载阈值
inline constexpr uint16_t extent_glb_none    = 0xFFFF;

/**
 * 树种类（W7.5：同一套 B+tree 轮子服务两种盘上映射面）
 *
 * 节点布局逐字节同构（Bptree_meta_t + extent_t[338] / extent_hint_t[338]），
 * 唯一区别是 256-bit 魔数（magics.h）：普通文件区段树 BPTREE_MAGIC*、全局
 * inode 数据面映射树 INODE_DATA_EXTENT_MAGIC*、目录名字数据面映射树
 * NAMEDATA_EXTENT_MAGIC*（W7.6）。魔数是全盘扫描区分节点归属的唯一真相，
 * 读节点必须按**期望种类**校验，不能几种都认。
 */
enum class bptree_kind : uint8_t {
    file_extent = 0,   ///< 普通文件 extent 树（inode.data_root）
    inode_data  = 1,   ///< 全局 inode 数据面映射树（SB.inode_data_ctl）
    name_data   = 2,   ///< 目录名字数据面映射树（dir_inode.name_data_ctl，W7.6）
};

/// 种类 → 魔数四元组（magics.h；定义在 rfs_extent.cpp）
const uint64_t* bptree_magics(bptree_kind kind);

/// walk 轨迹（god bptree_path_t 的裁剪版：深度上限 64）
struct extent_trace {
    uint64_t blocks[64];      ///< [0] = 根 … [depth-1] = 叶
    uint16_t child_idx[64];   ///< 每层选中项（叶层 = GLB，可为 extent_glb_none）
    int      depth   = 0;
    bool     leaf_hit = false;///< 叶层 GLB 是否**覆盖**目标逻辑块
};

/* ── 树生命周期 ── */

/// 新建空根叶（count=0 / root / ptrs[0..2] = INVALID）。root_blk 出参。
int extent_new_root_leaf(mount& m, uint64_t owner_ino, uint64_t* root_blk,
                         bptree_kind kind = bptree_kind::file_extent);

/// 根到叶下钻（只读）。root 必须是 extent 树根。
int extent_walk(mount& m, uint64_t root_blk, uint64_t lblk, extent_trace* tr,
                bptree_kind kind = bptree_kind::file_extent);

/// 逻辑块 → 物理块解析：RC_OK + *phys；洞 → RC_ERR_NOT_FOUND；结构/IO → 其它。
int extent_lookup(mount& m, uint64_t root_blk, uint64_t lblk, uint64_t* phys,
                  bptree_kind kind = bptree_kind::file_extent);

/**
 * 声明式映射：把 [ext.fblkbase, +ext.length) 映射到 phys(ext) 起的连续块。
 *   · 物理块必须**已经分配**（本层不碰位图）；
 *   · 叶内四形态（纯插 / 左融合 / 右融合 / 双融合）+ 跨叶 L/R 融合；
 *   · 纯插满叶 → 按树高预分配分裂预算（失败 = 树零改动真原子）；
 *   · 双融合欠载 → 平衡链（含根收缩，新根经 root_blk 带出）。
 * @return RC_OK / RC_ERR_OVERLAP（起点或终点与既有记录重叠）/ RC_ERR_STATE /
 *         RC_ERR_NO_BLOCK（分裂预算）/ RC_ERR_IO
 */
int extent_map(mount& m, uint64_t* root_blk, uint64_t owner_ino, const extent_t& ext,
               bptree_kind kind = bptree_kind::file_extent);

/**
 * 子集撤销（god `extent_unmap_range_loose` 对位）：挖掉 [ext.fblkbase, +length)。
 *   · 前置：区间必须被**单条记录**完全覆盖；phys 必须按逻辑偏移自洽
 *     （rec.phys + off == ext.phys），否则 RC_ERR_STATE —— 防“账本与树脱节”错删；
 *   · 三分支（+整条）：full = 整条删（欠载走平衡链）；head = 贴头缩水（起点右移）；
 *     tail = 贴尾缩水；mid = 中间挖洞 → 一拆二（满叶预分配分裂预算）；
 *   · 数据块由调用方按侦查结果 free（本层只动树）。
 * @return RC_OK / RC_ERR_NOT_FOUND（起点是洞）/ RC_ERR_STATE / RC_ERR_NO_BLOCK / RC_ERR_IO
 */
int extent_unmap(mount& m, uint64_t* root_blk, uint64_t owner_ino, const extent_t& ext,
                 bptree_kind kind = bptree_kind::file_extent);

/**
 * 整树回收（truncate 缩到 0 / 回迁 inline 用）：把树上**全部数据区间**与
 * **全部节点块**挂进 mount.pending_（按 owner_ino 分组，inode 提交后才 free）。
 * 调用后树已不可再用（节点仍可读，但全部在待释放账本里）。
 */
int extent_release_tree(mount& m, uint64_t root_blk, uint64_t owner_ino,
                        bptree_kind kind = bptree_kind::file_extent);

/**
 * 只回收**节点块**（W7.5 inode 数据面映射面重建用）：树上的数据区间是
 * inode 数据面片，归映射面自己管，绝不能当垃圾 free；因此这里只把叶/内节点
 * 挂进 mount.pending_（owner_ino 分组），由调用方在 SB 换根成功后 flush。
 */
int extent_release_tree_nodes(mount& m, uint64_t root_blk, uint64_t owner_ino,
                              bptree_kind kind = bptree_kind::file_extent);

/// 丢弃一棵从未被 inode 引用的孤儿树：节点块立即 free（数据块归调用方）。
int extent_discard_tree(mount& m, uint64_t root_blk,
                        bptree_kind kind = bptree_kind::file_extent);

/**
 * 叶链顺序扫描（读路径 / punch / truncate 共用）：
 *   begin(root, from) 定位到「第一条 end > from 的记录」；
 *   next() 返回 1 有条目 / 0 树尾 / <0 = -RC_ERR_*。
 * 记录按 fblkbase 升序，空叶透明跳过。
 */
class extent_scan {
public:
    extent_scan() = default;
    ~extent_scan();
    extent_scan(const extent_scan&) = delete;
    extent_scan& operator=(const extent_scan&) = delete;

    int begin(mount& m, uint64_t root_blk, uint64_t from_lblk,
              bptree_kind kind = bptree_kind::file_extent);
    int next(mount& m, extent_t* out);

private:
    uint64_t leaf_   = 0;
    uint16_t idx_    = 0;
    uint16_t count_  = 0;
    uint8_t* buf_    = nullptr;   ///< 当前叶节点副本（8K，惰性分配）
    const heap_env_t* heap_ = nullptr;  ///< 堆能力（begin 时取自 mount；nullptr = 迁移期旧路径）
    bool     loaded_ = false;
    bool     end_    = false;
    bptree_kind kind_ = bptree_kind::file_extent;  ///< W7.5：跨 next() 保持期望种类
};

} // namespace rfs
