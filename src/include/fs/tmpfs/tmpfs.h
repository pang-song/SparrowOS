#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * fs/tmpfs/tmpfs.h — tmpfs（0.2.0）公共入口：常量 / mount 参数 / 后端能力表
 *
 * 读法（契约来源 `Docs/SparrowOS_user_call/vfs_0_2_0_tmpfs_struct_draft.md`）：
 *   · 本头只放「挂载一个 tmpfs 实例」和「取后端 vtable」两件事；
 *   · 结构体形状在 tmpfs_inode.h / tmpfs_dir.h；
 *   · 目录条目（tmpfs_dir_t）是**后端真相**，与 dcache 分离（§2）；
 *   · mount 参数必须显式给 max_pages / max_inodes，没有隐式默认（§3.2）。
 *
 * 本包（M2-1）边界：superblock / inode 容器 / 目录真相 / 根挂载。
 * 文件读写（file_ops / inode_ops 的 create/lookup 等）在 M2-2 填。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

#include "vfs/vfs_types.h"   /* super_ops / inode_ops / file_ops 的签名 */

struct vfs_view_t;   /* vfs/view.h */
struct vfsmount_t;   /* vfs/mount.h */

/* Linux TMPFS_MAGIC：statfs.f_type 用它，便于与 Linux 的 tmpfs 对照。 */
inline constexpr uint64_t TMPFS_MAGIC = 0x01021994ull;
/* 后端名字上限（字节，不含 NUL）；VFS 通过 sb->s_max_name_len 取用。 */
inline constexpr uint32_t TMPFS_MAX_NAME_LEN = 255;
/* 计费单位：一页 = 一个 4K 帧（nr_pages 只统计文件页，不含 inode 对象）。 */
inline constexpr uint64_t TMPFS_PAGE_SIZE = 4096;

/* 显式 mount 参数：0 不解释成「无限」，一律 -EINVAL（§3.2 / §10-Q2）。 */
struct tmpfs_mount_opts_t {
    uint64_t max_pages;
    uint64_t max_inodes;
};

/* 挂载一个 tmpfs 实例。
 *   · opts == nullptr / max_pages == 0 / max_inodes == 0 → -EINVAL；
 *   · 非根 mountpoint 由 vfs_mount 统一回 -EOPNOTSUPP（M2 只有根挂载）；
 *   · 成功：*out 是 mount，view->root == *out。
 * 错误码口径：0 / -errno（不包 KURD）。 */
int vfs_mount_tmpfs(vfs_view_t* view, const char* mountpoint,
                    const tmpfs_mount_opts_t* opts, vfsmount_t** out);

/* 后端能力表（静态 const，非虚函数）。M2-1 只填 inode 的分配/析构与
 * put_super；statfs 归 M6，inode_ops / file_ops 的成员归 M2-2。
 * 表指针恒非空：空**成员**由 VFS 翻成 -EOPNOTSUPP。 */
const super_ops* tmpfs_super_ops();
const inode_ops* tmpfs_inode_ops();
const file_ops*  tmpfs_file_ops();
