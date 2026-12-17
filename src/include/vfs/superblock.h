#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * vfs/superblock.h — 文件系统实例（0.2.0）
 *
 * 生命周期：mount → umount，`s_mount_count` 归零才销毁。
 * `s_dev` 由 VFS 在 mount 时分配（全局单调，0 表示未分配）；
 * `s_op->alloc_inode/destroy_inode` 让后端决定 inode 的真实分配尺寸。
 *
 * 全局 dcache / inode_hash 不挂在 sb 上；s_dentries / s_inodes 只是**本 sb
 * 的拥有链**，供 umount 时把该 sb 的 dentry/inode 从全局表里摘干净。
 *
 * 本包边界：只做分配 / 释放。view/mount 表、s_dev 分配、s_root 钉引用归 M1-3。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include <stddef.h>

#include "vfs/vfs_types.h"
#include "vfs/dentry.h"
#include "vfs/inode.h"
#include "Scheduler/sleep_sync.h"   /* krwlock s_vfs_lock（只声明，M2 使用） */
#include "lib/Ktemplats.h"
#include "util/lock.h"

struct superblock_t {
    uint64_t              s_dev;          /* [冻] stat.st_dev；每个 sb 唯一 */
    uint64_t              s_magic;        /* [软] 文件系统类型 magic（调试/statfs.f_type） */
    uint32_t              s_flags;        /* [软] SB_RDONLY 等；0.2.0 恒 0 */
    uint32_t              s_max_name_len; /* [冻] 后端最大名字字节数；tmpfs=255, RavenFS=552 */
    uint32_t              s_mount_count;  /* [软] 有多少个 vfsmount 引用本 sb；归零才销毁 */
    uint32_t              _pad;
    const super_ops*      s_op;           /* [实验] alloc_inode/destroy_inode/statfs */
    struct dentry_t*      s_root;         /* [冻] 根 dentry，mount 期间恒钉住 */
    struct tmpfs_sb_info* s_fs_info;      /* [软] 后端私有；VFS 不解释 */
    /* 全局 dcache / inode_hash 不挂在 sb 上；这两个链只是**本 sb 的拥有链**，
     * 供 umount 时把该 sb 的 dentry/inode 从全局表里摘干净。 */
    Ktemplats::ListIntrusive<dentry_t, dentry_sb_hooks> s_dentries; /* [软] */
    Ktemplats::ListIntrusive<inode_t, inode_sb_hooks>   s_inodes;   /* [软] */
    krwlock               s_vfs_lock;     /* [实验] 命名空间串行化 */
    spinlock_cpp_t        s_lock;         /* [软] 保护计数/标志 */
};

/* ── 生命期入口（M1-1）──
 * vfs_sb_alloc 返回即带 1 个引用（由调用方/umount 路径拥有），字段按 §3.2
 * 置初值：s_dev = 0（mount 时才分配）、s_mount_count = 0、s_root = nullptr、
 * s_fs_info = nullptr、s_flags = 0。
 * vfs_sb_free 前置：s_mount_count == 0 且 s_dentries / s_inodes 为空。 */
superblock_t* vfs_sb_alloc(const super_ops* op, uint64_t magic, uint32_t max_name_len);
void          vfs_sb_free(superblock_t* sb);

/* 0.2.2.5 S2：从全局单调 s_dev 序列取一个非 0 编号。真实挂载在
 * vfs_mount 内使用；伪 sb（bdevfs）不挂载也需要稳定 st_dev 来源。 */
uint64_t      vfs_sb_dev_alloc();
