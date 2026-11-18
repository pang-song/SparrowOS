#pragma once
/**
 * rfs_nameplane.h — 目录**名字数据面**的只读映射层（W7.6）
 *
 * 为什么需要（真实卷约束）：
 *   · ddentry_t 的 name 内联上限 = DENTRY_INLINE_NAME_MAX(40)B；>40B 的名字
 *     前 40B 仍内联，剩余尾部存进**该目录 inode 的名字数据面**，条目里只留
 *     逻辑字节偏移 `full_char_remain_offset`（god：raven_dir_Inode_t）。
 *   · 真实 /mnt/huge_data（god 建卷）根目录里存在长名条目；trimmed 若不能读
 *     尾部，就无法完成 (hash, name) 复合序比较 → 连 open 都会被
 *     `RC_ERR_NOT_SUPPORTED` 拒绝（2026-10-28 vfio 实测 rc=-14 的根因）。
 *
 * 盘面模型（disk_struct_v2.0.h `raven_dir_Inode_t`，与 god name_data_plane.cpp 对位）：
 *   · 每目录一个**稠密、无洞、8K 对齐**的逻辑字节空间：片数 = pieces，容量 =
 *     pieces × 8192；片 = 2 个 FS_block。
 *   · `name_data_ctl`：ptr 域全 1 = 空态；否则 bit0=direct(1)/tree(0)，
 *     ptr = direct 物理基块 / 映射树根块（Bptree_dir_name_data_extent_*，
 *     魔数 NAMEDATA_EXTENT_MAGIC1..4，节点布局与文件 extent 树逐字节同构）。
 *   · 逻辑 **4K 块** → 物理块：direct = base + lblk；tree = ext.phys +
 *     (lblk − ext.lblk)（god name_data_resolve）。
 *
 * 范围（本轮只做读，理由：trimmed 自己永远只写 ≤40B 内联名，名字数据面的
 * 分配端（fr 树 / grow / 写尾部）不在需要面上；写路径若将来要建长名再单列）：
 *   · mount 时解析 root 目录 inode 的两态映射并校验不变量；
 *   · `read()` 供 ddentry 名字比较/校验回读外置尾部（≤512B，跨至多 2 块）。
 */
#include <stdint.h>
#include "init/ravenfs/rfs_env.h"
#include "ravenfs/disk_struct_v2.0.h"

namespace rfs {

struct mount;

/// 一条映射（单位 = 4K 块；与 ip_extent 同构，坐标仍是 FS_block）
struct nd_extent {
    uint64_t lblk;    ///< 逻辑 4K 块起点（8K 片 ⇒ 偶）
    uint64_t phys;    ///< 物理 FS_block 起点（偶，8K 片基）
    uint64_t length;  ///< 块数（偶且 > 0）
};

/**
 * 名字数据面（只读）。挂在 mount 上，boot 期 init，shutdown 幂等。
 */
class name_plane {
public:
    name_plane() = default;
    ~name_plane() { shutdown(); }
    name_plane(const name_plane&) = delete;
    name_plane& operator=(const name_plane&) = delete;

    /**
     * 读 root 目录 inode（RFS_ROOT_INODE_IDX）并解析 name_data_ctl 两态。
     * 不变量（god name_data_plane.cpp 对位）：空态 ⇒ pieces == 0；非空 ⇒
     * pieces > 0 且 Σlength == pieces×2、lblk 稠密无洞、条目 8K 对齐、
     * 物理区间在数据区（< bitmap_start）且两两不重叠。
     * @return RC_OK / RC_ERR_STATE / RC_ERR_IO
     */
    int init(mount& m);

    void shutdown();

    /* ── 观察口 ── */
    bool     empty() const { return n_ == 0; }
    bool     disk_direct() const { return disk_direct_; }
    uint64_t pieces() const { return pieces_; }
    uint64_t bytes() const { return pieces_ * 8192ULL; }
    uint32_t extent_count() const { return n_; }
    const nd_extent* extent_at(uint32_t i) const { return (i < n_) ? &ext_[i] : nullptr; }

    /// [off, off+len) 是否完整落在数据面逻辑空间内（空面恒 false）。
    bool contains(uint64_t off, uint64_t len) const;

    /**
     * 读逻辑区间（字节；god name_data_read 对位）：按 4K 块分段 RMW，最多跨 2 块。
     * @return true 成功；越界 / 未挂载 / I/O 失败 → false
     */
    bool read(mount& m, uint64_t off, uint32_t len, void* out) const;

private:
    bool push(uint64_t lblk, uint64_t phys, uint64_t length);
    bool phys_of(uint64_t lblock, uint64_t* phys) const;

    nd_extent* ext_ = nullptr;
    const heap_env_t* heap_ = nullptr;  ///< 堆能力（init 时取自 mount；nullptr = 迁移期旧路径）
    uint32_t   n_   = 0;
    uint32_t   cap_ = 0;

    uint64_t pieces_      = 0;
    bool     disk_direct_ = true;
};

} // namespace rfs
