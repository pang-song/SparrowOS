#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * vfs/file.h — 一次 open 的文件对象（0.2.0）
 *
 * fd（per-process）→ file_t → inode_t。
 * **不设 handle 层（2026-12-14 D13）**：采用 Linux 式引用计数，fd 表项直接
 * 存 `file_t*`，每个表项各持 1 个 `f_count`；`dup` 将来也只需多一个表项
 * 共享同一个 file_t。全局不可复用的 handle 号在 0.2.x 不需要。
 * 0.2.0 file **不持 dentry**：open 只取 inode 引用，rename/unlink 不需要
 * 改任何打开文件（§3.6）。`f_inode` 禁止 null（fd 0/1/2 也是真 inode）。
 *
 * 本包边界：只做分配 / 引用计数 / 释放。f_lock 只保护 f_pos，是叶锁，
 * 不与任何锁嵌套。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include <stddef.h>

#include "vfs/vfs_types.h"
#include "vfs/inode.h"
#include "lib/Ktemplats.h"
#include "util/lock.h"

struct file_hash_hooks;

struct file_t {
    uint32_t  f_count;     /* [冻] 活动 fd 引用 + 临时引用（原子） */
    uint32_t  f_flags;     /* [软] O_* 子集；O_APPEND/O_NONBLOCK 等 */
    uint64_t  f_pos;       /* [冻] 文件偏移；f_lock 保护 */
    inode_t*  f_inode;     /* [冻] 强引用；**禁止 null**；0.2.0 不持 dentry */
    const file_ops* f_op;  /* [实验] */
    void*     f_private;   /* [软] 后端/console 私有；0.2.0 仅 console 用 */
    spinlock_cpp_t f_lock; /* [软] 保护 f_pos */
    Ktemplats::ListIntrusiveNode f_hash_node; /* [软] handle 表桶链 */
};

struct file_hash_hooks {
    static Ktemplats::ListIntrusiveNode& node(file_t& n) { return n.f_hash_node; }
    static file_t& owner(Ktemplats::ListIntrusiveNode& x) {
        return *reinterpret_cast<file_t*>(
            reinterpret_cast<char*>(&x) - offsetof(file_t, f_hash_node));
    }
};

/* ── 生命期入口（M1-1）──
 * vfs_file_alloc 返回即带 1 个引用；f_pos = 0、f_private = nullptr，同时对
 * f_inode 取一个强引用（inode 为 null → 返回 nullptr，f_inode 禁止 null）。
 * vfs_file_put 归零 → 丢 inode 引用 + 释放存储。 */
file_t* vfs_file_alloc(inode_t* inode, uint32_t flags, const file_ops* fop);
void    vfs_file_get(file_t* f);
void    vfs_file_put(file_t* f);
