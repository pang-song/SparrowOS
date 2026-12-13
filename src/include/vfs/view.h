#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * vfs/view.h — vfs_view_t：一张挂载表 + 一个根（0.2.0，M1-3）
 *
 * view 是**挂载表的归属单位**：kshell / 测试命令 / 用户进程各持一个引用。
 * 绝对路径从 `root` 开始；跨挂载查 `mounts`（M2 的路径解析用）。
 *
 * 0.2.0 **没有全局 VFS 根**：`default_view` 可以是空根，`tmpfs_test` 每次
 * 会话自建私有 view，第一条命令显式 `mount / ...`；跑完 umount 全部 mount
 * 再 `vfs_view_put`。（切片决策见 vfs_0_2_0_tmpfs_struct_draft.md §1.3）
 *
 * 不变式：
 *   · **view 拥有 mount**：`vfs_view_put` 归零前必须 `mounts` 为空；
 *     mounts 非空而归零属调用方违约——本实现保留对象不 delete（mount 的
 *     `mnt_view` 还得用），由测试的计数发现泄漏。
 *   · **dcache 不随 view 复制**：dcache / inode_hash 是全局缓存（键含 sb），
 *     同一 sb 可出现在多个 view 里共享 dentry；view 只隔离「谁是挂载点」。
 *   · `path_t` 不持 view 引用：`mnt->mnt_view` 是裸指针，调用者（process /
 *     kshell / tmpfs_test）负责让 view 活到自己用完 path 为止。
 *
 * 锁（LockDiscipline §3.2 / §五）：`view->lock`（自旋、短持有）只保护
 * `mounts` 链 + `root`（并顺带包住 `mnt_count`）；mount/umount 的正式锁序
 * 是 `sb->s_vfs_lock(write) → view->lock`——M1 只做根挂载、不取
 * `s_vfs_lock`，M2 补路径解析时按此顺序加，且持 view 锁只做链操作、
 * 不睡眠、不 dput、不 delete。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

#include "vfs/mount.h"
#include "lib/Ktemplats.h"
#include "util/lock.h"

struct vfs_view_t {
    struct vfsmount_t*  root;   /* [冻] 绝对路径的起点；根挂载时设置 */
    Ktemplats::ListIntrusive<vfsmount_t, mount_view_hooks> mounts; /* [软] 本视图全部挂载 */
    uint32_t            refcount;   /* [软] 原子；谁持有 view */
    uint32_t            flags;      /* [软] 0.2.0 恒 0（留给 private/shared 标记） */
    uint32_t            view_id;    /* [实验] 调试/日志；全局单调 */
    spinlock_cpp_t      lock;       /* [软] 保护 mounts / root（+ mnt_count 增减） */
};

/* ── 生命期 ──
 * vfs_view_create：`new vfs_view_t{}`，refcount=1、root=null、flags=0、mounts
 *   空、view_id 取全局单调；顺序调用 `dcache_init(256)` / `inode_hash_init(256)`
 *   保证后续 mount 前两表可用（两者幂等）。失败 / OOM → nullptr。
 * vfs_view_get：refcount++（原子）。
 * vfs_view_put：refcount 归零且 mounts 空 → delete；mounts 非空 → 保留。
 */
vfs_view_t* vfs_view_create();
void        vfs_view_get(vfs_view_t* view);
void        vfs_view_put(vfs_view_t* view);
