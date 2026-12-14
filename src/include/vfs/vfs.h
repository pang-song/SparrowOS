#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * vfs/vfs.h — VFS 公共头（umbrella）
 *
 * 包含顺序即依赖顺序（由底向上，无循环）：
 *   vfs_types（前向声明 / 常量 / ops 签名）
 *     → dentry（仅依赖 types）
 *     → inode（依赖 types + dentry 的 alias hooks + ummu host/tree）
 *     → superblock（依赖 types + dentry + inode）
 *     → dcache（全局 dentry 缓存：依赖 dentry + superblock）
 *     → inode_hash（全局 inode 身份表：依赖 inode + superblock）
 *     → file（依赖 types + inode）
 *     → mount（vfsmount：依赖 types + 侵入链）
 *     → view（vfs_view：依赖 mount 的 hooks + 挂载链）
 *     → path（(mount, dentry) 临时值）
 *     → namei（路径解析：依赖 path + view + dcache + inode_ops）
 *
 * M1-1 交付对象存储与引用计数；M1-2 追加 dcache / inode_hash；
 * M1-3 追加 view / mount / path（根挂载 + 内部 mount/umount API）；
 * M2-3a 追加 namei 路径解析（vfs_path_walk / vfs_path_parent）；
 * M2-3b 追加 open（open / mkdir / unlink / rmdir / read / write / lseek / fstat）。
 * ──────────────────────────────────────────────────────────────────────── */

#include "vfs/vfs_types.h"
#include "vfs/dentry.h"
#include "vfs/inode.h"
#include "vfs/superblock.h"
#include "vfs/dcache.h"
#include "vfs/inode_hash.h"
#include "vfs/file.h"
#include "vfs/mount.h"
#include "vfs/view.h"
#include "vfs/path.h"
#include "vfs/namei.h"
#include "vfs/open.h"
#include "vfs/inode_read.h"
