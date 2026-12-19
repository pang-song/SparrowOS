#pragma once

#include <cerrno>

/* ────────────────────────────────────────────────────────────────────────
 * fs/tmpfs/tmpfs_inode.h — tmpfs 后端 inode 容器 + superblock 私有信息
 *                        （0.2.0，M2-1）
 *
 * 容器模式（§3.3）：`inode_t` 是**首成员**（偏移 0），后端在 alloc_inode 里
 * 分配更大的 `tmpfs_inode_t`；VFS 拿到首成员地址，回投只做 reinterpret，
 * 不字节拷贝、不塞 `void* i_private`。
 *
 * 非平凡成员（tmpfs_dir_t 里的树/链）必须真构造：
 *   · `tmpfs_inode_t{}` 走本类构造函数 → `inode{}` + `k = none`，**不**构造
 *     union 的 dir 成员；
 *   · 只有目录才 `tmpfs_inode_init_dir`（placement-new u.dir），析构时按 k
 *     决定是否调 `u.dir.~tmpfs_dir_t()`；
 *   · 禁止 memset（宪法 §3.4.1）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include <stddef.h>

#include "fs/tmpfs/tmpfs.h"
#include "fs/tmpfs/tmpfs_dir.h"
#include "vfs/inode.h"        /* inode_t 完整定义（offsetof / 内联回投） */

/* ── superblock 私有信息（sb->s_fs_info 指向本结构）──
 *
 * `superblock_t::s_fs_info` 的前向声明是 `struct tmpfs_sb_info`（vfs_types.h /
 * superblock.h 的既有标签），故真实类型名用 `tmpfs_sb_info`，对外仍以
 * `tmpfs_sb_info_t` 别名使用（形状与 §3.2 一致）。 */
struct tmpfs_sb_info {
    uint64_t ino_next;       /* [软] 下一个 inode 号；root=1，首次分配=2，不回卷 */
    uint64_t nr_inodes;      /* [软] 当前 inode 数 */
    uint64_t max_inodes;     /* [冻] mount 参数；不传 → -EINVAL */
    uint64_t nr_pages;       /* [软] 逻辑 4K 页容量占用（D11：驻留 + 已换出） */
    uint64_t max_pages;      /* [冻] mount 参数；该 sb 所有普通文件逻辑页上限 */
    uint64_t mount_time_s;   /* [实验] 时间戳；M2 不取时钟，恒 0 */
};
using tmpfs_sb_info_t = tmpfs_sb_info;

/* ── 后端 inode 容器 ── */
struct tmpfs_inode_t {
    inode_t inode;           /* ⚠️ 偏移 0：容器模式，inode → tmpfs_inode 只做 reinterpret */

    enum class kind : uint8_t { none = 0, dir = 1 };
    kind k;                  /* 当前 union 的有效成员；none = 无后端私有数据 */

    /* 只有目录用；REG/LNK/设备的内容走 inode.tree（M2-2）。 */
    union u_t {
        u_t() {}
        ~u_t() {}
        tmpfs_dir_t dir;
    } u;

    tmpfs_inode_t();         /* inode{} + k=none；不构造 u.dir */
    ~tmpfs_inode_t();        /* k == dir 时 u.dir.~tmpfs_dir_t() */
};

static_assert(offsetof(tmpfs_inode_t, inode) == 0,
              "inode 必须是容器首成员");

/* inode_t* → tmpfs_inode_t* 的唯一合法回投（首成员偏移 0）。 */
inline tmpfs_inode_t* tmpfs_i(inode_t* ino)
{
    return reinterpret_cast<tmpfs_inode_t*>(ino);
}

/* placement-new u.dir 并把 k 置 dir；已初始化过 → -EINVAL。
 * next_off / nr_entries 在此显式置初值（不 memset 非平凡对象）。 */
int tmpfs_inode_init_dir(inode_t* ino);

/* 分配一个已入 inode_hash 的新 inode；mode = S_IF*|perm（不含类型推导）。
 * 成功：*out 带 1 个引用（所有权转交调用者），返回 0；
 * 失败：*out=nullptr，返回 -ENOSPC（超 max_inodes）/ -ENOMEM / -EINVAL。
 *
 * 号源（`ino_next`）与 `nr_inodes` 在 `sb->s_lock` 内改写；销毁路径由
 * `destroy_inode` 回落 `nr_inodes`，两边配平。执行模型见
 * `Docs/vfs/vfs_0_2_0_tmpfs_struct_draft.md` §3.2 / §3.3。 */
int tmpfs_inode_new(superblock_t* sb, uint32_t mode, inode_t** out);
