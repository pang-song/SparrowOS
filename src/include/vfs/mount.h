#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * vfs/mount.h — vfsmount_t：挂载点 → sb 的桥（0.2.0，M1-3）
 *
 * 一个 `vfsmount_t` 属于**恰好一个** `vfs_view_t`（`mnt_view`），是 view 的
 * `mounts` 链成员。它把「这个 sb 的根从谁开始可见」表达出来：
 *   · 根挂载（M1 唯一支持的形态）：`mnt_mountpoint == nullptr`、
 *     `mnt_parent == nullptr`、`mnt_root == sb->s_root`；
 *   · 子挂载（M2 路径解析落地后）：`mnt_mountpoint` 是父挂载里的挂载点 dentry。
 *
 * 引用计数：
 *   · view 持 1 个（创建时 `mnt_count = 1`，umount 时归零）；
 *   · 每个 `path_t` 各持 1 个（`path_get` / `path_put`）。
 *   **`mnt_count` 归零不释放 mount**：mount 的生命期只由 `vfs_umount` 决定
 *   （摘下 view 链、放根 dentry/sb 引用、销毁）。这与「最后一个 path 释放
 *   mount」的惰性语义不同，避免 path_put 在任意上下文触发 sb 销毁。
 *
 * 锁（LockDiscipline §3.2 / §五）：
 *   · `view->lock` 保护 `view->mounts` / `view->root`，并顺带包住
 *     `mnt_count` 的增减（短持有，只做链/计数操作）；
 *   · 不在持 `view->lock` 时 `dput` / `delete`（根 dentry 归 `d_lock`，
 *     锁序 `view->lock > d_lock` 只在确实需要时嵌套）。
 *
 * 本包边界（M1）：只支持根挂载；不做路径解析、不建全局根、不提供
 * `vfs_mount_tmpfs`（M2）。子挂载在 M2 补，接口不变。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include <stddef.h>

#include "vfs/vfs_types.h"
#include "lib/Ktemplats.h"
#include "util/lock.h"

/* view 在这个头里只有指针成员，完整定义在 vfs/view.h。 */
struct vfs_view_t;

struct vfsmount_t {
    struct dentry_t*    mnt_root;       /* [冻] 本挂载的根（根挂载 = sb->s_root） */
    struct superblock_t* mnt_sb;        /* [冻] 被挂载的文件系统实例 */
    struct vfs_view_t*  mnt_view;       /* [冻] 所属 view；`..` 到根时用 */
    struct vfsmount_t*  mnt_parent;     /* [软] 同一 view 内的父挂载；根挂载为 null */
    struct dentry_t*    mnt_mountpoint; /* [软] 父挂载里的挂载点；根挂载为 null */
    uint32_t            mnt_count;      /* [软] vfsmount 引用（view 1 + path 各 1） */
    uint32_t            mnt_flags;      /* [软] 0.2.0 恒 0 */
    Ktemplats::ListIntrusiveNode mnt_view_node; /* [软] view->mounts 链节点 */
};

/* hooks：offsetof 回投（照 dentry/file 的同款写法）。 */
struct mount_view_hooks {
    static Ktemplats::ListIntrusiveNode& node(vfsmount_t& n) { return n.mnt_view_node; }
    static vfsmount_t& owner(Ktemplats::ListIntrusiveNode& x) {
        return *reinterpret_cast<vfsmount_t*>(
            reinterpret_cast<char*>(&x) - offsetof(vfsmount_t, mnt_view_node));
    }
};

/* ── 挂载 / 卸载（M1：只支持根挂载）──
 *
 * vfs_mount(view, mountpoint, sb, out)：
 *   · view/sb 非空、sb->s_root 非空，否则 -EINVAL；
 *   · mountpoint == nullptr 或 "/" → 根挂载；其它路径 → -EOPNOTSUPP（M2 补）；
 *   · view 已有 root → -EBUSY；失败时 `*out == nullptr`；
 *   · sb->s_dev == 0 时分配全局单调 dev（原子自增，跳过 0）；
 *   · 成功：`view->root == *out`，mount 接管 sb 的一个引用
 *     （`sb->s_mount_count++`），`mnt_root` 上额外 `dget` 一次。
 *
 * vfs_umount(view, mnt)：
 *   · view/mnt 非空且 `mnt->mnt_view == view`，否则 -EINVAL；
 *   · 已摘链（double umount）→ -EINVAL；`mnt_count != 1` → -EBUSY；
 *   · 释放顺序：先摘 view 链 / 清 root，再放 `mnt_root` 与 `sb->s_root`
 *     引用，最后 drain dcache/inode_hash 并释放 sb（顺序反了 drain 会
 *     因为根 dentry 仍有引用而跳过它）。
 *
 * vfs_view_find_mount(view, mountpoint)：遍历 view->mounts，返回
 *   `mnt_mountpoint == mountpoint` 的 mount；命中**不取引用**（调用方已持
 *   view 引用）。根挂载的 `mnt_mountpoint` 为 null，故按「根 dentry」查
 *   不到它——调用方按 `view->root->mnt_root` 判根。
 *
 * 错误码口径：VFS 内部统一 `0 / -errno`，不包 KURD。
 */
int         vfs_mount(vfs_view_t* view, const char* mountpoint,
                      superblock_t* sb, vfsmount_t** out);
int         vfs_umount(vfs_view_t* view, vfsmount_t* mnt);
vfsmount_t* vfs_view_find_mount(vfs_view_t* view, dentry_t* mountpoint);
