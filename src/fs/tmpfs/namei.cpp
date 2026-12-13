/* ────────────────────────────────────────────────────────────────────────
 * fs/tmpfs/namei.cpp — tmpfs 名字操作：lookup / create / mkdir / unlink / rmdir
 *                     （0.2.0，M2-2a）
 *
 * 这五个函数是 `inode_ops` 的回调（签名逐字按 vfs_types.h / §3.8）：
 *   · `dir`          一律是**父目录 inode**；
 *   · `candidate` / `new_dentry` 是 VFS 的名字载体，本文件**只读**
 *     `d_name` / `d_name_len`，不碰 d_inode / d_flags / 侵入链；
 *   · 目标 inode 的所有权经 `out_inode` 转交 VFS（命中/新建都带一个引用）。
 *
 * 名字比较与目录条目操作只走 `tmpfs_dir_*`（名字真相唯一入口），不另开第二套
 * 索引。正向能力：create=REG、mkdir=DIR；mknod/symlink 等归 M4/M6。
 *
 * 引用纪律（每条失败路径成对）：
 *   · `tmpfs_inode_new` 成功 → 调用者持 1 个引用；
 *   · `tmpfs_dir_add` 成功 → 目录条目另持 1 个引用；
 *   · `dir_add` 失败（无条目引用）→ nlink 置 0 + put，触发销毁；
 *   · unlink/rmdir 在 `tmpfs_dir_del` 前先取一个临时引用，改完 nlink 再放，
 *     避免「del 放掉条目引用后目标悬垂」。
 *
 * 不打印、不取 `s_vfs_lock`（M2-3 串行化）、不分配数据页（M2-2b）。
 * 计数改写持 `i_lock`，锁内只改计数，不分配、不释放。
 * ──────────────────────────────────────────────────────────────────────── */

#include "fs/tmpfs/tmpfs.h"
#include "fs/tmpfs/tmpfs_inode.h"
#include "fs/tmpfs/tmpfs_dir.h"

#include "vfs/vfs.h"            /* inode_t / dentry_t / vfs_inode_get */
#include "abi/usercall_abi.h"   /* EINVAL_V / ENOTDIR_V / ENOENT_V / EEXIST_V /
                                 * EISDIR_V / ENOTEMPTY_V / ENAMETOOLONG_V */
#include "util/lock.h"          /* spinlock_interrupt_about_guard（i_lock） */

namespace {

/* 名字载体校验：与 `tmpfs_dir_find` / `tmpfs_dir_add` 的长度判据一致
 * （空名 → EINVAL；超 sb->s_max_name_len → ENAMETOOLONG）。
 * 放在分配 inode 之前，失败不消耗 ino 号、不建目录条目。 */
int tmpfs_name_check(inode_t* dir, const char* name, uint16_t name_len)
{
    if (!dir || !dir->i_sb) return -static_cast<int>(EINVAL_V);
    if (!name || name_len == 0) return -static_cast<int>(EINVAL_V);
    if (name_len > dir->i_sb->s_max_name_len) {
        return -static_cast<int>(ENAMETOOLONG_V);
    }
    return 0;
}

/* 父必须是目录（lookup / create / mkdir / unlink / rmdir 共用）。 */
bool tmpfs_is_dir(const inode_t* ino)
{
    return ino && SPARROW_S_ISDIR(ino->i_mode);
}

} // namespace

/* ════════════════════════════════ lookup ═════════════════════════════ */

int tmpfs_lookup(inode_t* dir, dentry_t* candidate, inode_t** out_inode)
{
    if (!dir || !candidate || !out_inode) return -static_cast<int>(EINVAL_V);
    if (!tmpfs_is_dir(dir)) return -static_cast<int>(ENOTDIR_V);

    /* 未命中是**正常结果**（负项由 VFS 决定），不是错误。 */
    tmpfs_dirent_t* de =
        tmpfs_dir_find(dir, candidate->d_name, candidate->d_name_len);
    if (!de || !de->target) {
        *out_inode = nullptr;
        return 0;
    }

    /* 命中：给 VFS 一个**额外**引用；目录条目自己的引用不动。 */
    inode_t* target = de->target;
    vfs_inode_get(target);
    *out_inode = target;
    return 0;
}

/* ════════════════════════════════ create ═════════════════════════════ */

int tmpfs_create(inode_t* dir, dentry_t* new_dentry, uint32_t mode,
                 inode_t** out_inode)
{
    if (out_inode) *out_inode = nullptr;
    if (!dir || !new_dentry || !out_inode) return -static_cast<int>(EINVAL_V);
    if (!tmpfs_is_dir(dir)) return -static_cast<int>(ENOTDIR_V);

    const char* name = new_dentry->d_name;
    const uint16_t name_len = new_dentry->d_name_len;

    int ret = tmpfs_name_check(dir, name, name_len);
    if (ret != 0) return ret;

    /* 先判重：命中就不分配 inode、不消耗 ino 号。 */
    if (tmpfs_dir_find(dir, name, name_len) != nullptr) {
        return -static_cast<int>(EEXIST_V);
    }

    inode_t* ino = nullptr;
    ret = tmpfs_inode_new(dir->i_sb,
                          static_cast<uint32_t>(S_IFREG) | (mode & 07777u),
                          &ino);
    if (ret != 0) return ret;   /* *out_inode 保持 nullptr */

    /* 目录条目接管 target 的一个引用；失败则回滚刚建的 inode。 */
    ret = tmpfs_dir_add(dir, ino, name, name_len, nullptr);
    if (ret != 0) {
        ino->i_nlink = 0;        /* 尚无名字挂着：置 0 后 put 触发销毁 */
        vfs_inode_put(ino);
        return ret;
    }

    *out_inode = ino;           /* 所有权转交 VFS（仍是分配时的那个引用） */
    return 0;
}

/* ════════════════════════════════ mkdir ══════════════════════════════ */

int tmpfs_mkdir(inode_t* dir, dentry_t* new_dentry, uint32_t mode,
                inode_t** out_inode)
{
    if (out_inode) *out_inode = nullptr;
    if (!dir || !new_dentry || !out_inode) return -static_cast<int>(EINVAL_V);
    if (!tmpfs_is_dir(dir)) return -static_cast<int>(ENOTDIR_V);

    const char* name = new_dentry->d_name;
    const uint16_t name_len = new_dentry->d_name_len;

    int ret = tmpfs_name_check(dir, name, name_len);
    if (ret != 0) return ret;

    if (tmpfs_dir_find(dir, name, name_len) != nullptr) {
        return -static_cast<int>(EEXIST_V);
    }

    /* 新目录 inode：`tmpfs_inode_new` 负责 nlink=2 + u.dir 初始化。 */
    inode_t* ino = nullptr;
    ret = tmpfs_inode_new(dir->i_sb,
                          static_cast<uint32_t>(S_IFDIR) | (mode & 07777u),
                          &ino);
    if (ret != 0) return ret;

    ret = tmpfs_dir_add(dir, ino, name, name_len, nullptr);
    if (ret != 0) {
        ino->i_nlink = 0;
        vfs_inode_put(ino);
        return ret;             /* 父 nlink 未动 */
    }

    /* DIR 的 nlink = 2 + 直属子目录数：新建子目录让父 +1（§3.3 语义 4）。 */
    {
        spinlock_interrupt_about_guard g(dir->i_lock);
        ++dir->i_nlink;
    }

    *out_inode = ino;
    return 0;
}

/* ════════════════════════════════ unlink ═════════════════════════════ */

int tmpfs_unlink(inode_t* dir, dentry_t* dentry)
{
    if (!dir || !dentry) return -static_cast<int>(EINVAL_V);
    if (!tmpfs_is_dir(dir)) return -static_cast<int>(ENOTDIR_V);

    tmpfs_dirent_t* de =
        tmpfs_dir_find(dir, dentry->d_name, dentry->d_name_len);
    if (!de || !de->target) return -static_cast<int>(ENOENT_V);

    inode_t* target = de->target;
    if (SPARROW_S_ISDIR(target->i_mode)) {
        return -static_cast<int>(EISDIR_V);   /* 删目录走 rmdir */
    }

    /* 临时引用：dir_del 会放掉条目引用；这里保证随后改 nlink 时目标仍活着。 */
    vfs_inode_get(target);

    int ret = tmpfs_dir_del(dir, de);
    if (ret != 0) {
        vfs_inode_put(target);
        return ret;
    }

    {
        spinlock_interrupt_about_guard g(target->i_lock);
        if (target->i_nlink > 0) --target->i_nlink;
        if (target->i_nlink == 0) target->i_flags |= I_ORPHAN;
    }

    /* inode 的实际销毁由引用归零驱动（vfs_inode_put 内部判 nlink）。 */
    vfs_inode_put(target);
    return 0;
}

/* ════════════════════════════════ rmdir ══════════════════════════════ */

int tmpfs_rmdir(inode_t* dir, dentry_t* dentry)
{
    if (!dir || !dentry) return -static_cast<int>(EINVAL_V);
    if (!tmpfs_is_dir(dir)) return -static_cast<int>(ENOTDIR_V);

    tmpfs_dirent_t* de =
        tmpfs_dir_find(dir, dentry->d_name, dentry->d_name_len);
    if (!de || !de->target) return -static_cast<int>(ENOENT_V);

    inode_t* target = de->target;
    if (!SPARROW_S_ISDIR(target->i_mode)) {
        return -static_cast<int>(ENOTDIR_V);  /* 不是目录 */
    }

    /* 空检查只认真相（nr_entries），不数 dentry / 负项（§3.4）。 */
    if (tmpfs_i(target)->u.dir.nr_entries != 0) {
        return -static_cast<int>(ENOTEMPTY_V);
    }

    vfs_inode_get(target);

    int ret = tmpfs_dir_del(dir, de);
    if (ret != 0) {
        vfs_inode_put(target);
        return ret;
    }

    {
        spinlock_interrupt_about_guard g(target->i_lock);
        target->i_nlink = 0;
        target->i_flags |= I_ORPHAN;
    }

    /* 父的 DIR nlink 回落到「2 + 剩余子目录数」。 */
    {
        spinlock_interrupt_about_guard g(dir->i_lock);
        if (dir->i_nlink > 0) --dir->i_nlink;
    }

    vfs_inode_put(target);
    return 0;
}
