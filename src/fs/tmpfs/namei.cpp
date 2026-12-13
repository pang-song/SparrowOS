/* ────────────────────────────────────────────────────────────────────────
 * fs/tmpfs/namei.cpp — tmpfs 名字操作：lookup / create / mkdir / unlink / rmdir
 *                     / link（0.2.0，M2-2a / M4-4）
 *
 * 这五个函数是 `inode_ops` 的回调（签名逐字按 vfs_types.h / §3.8）：
 *   · `dir`          一律是**父目录 inode**；
 *   · `candidate` / `new_dentry` 是 VFS 的名字载体，本文件**只读**
 *     `d_name` / `d_name_len`，不碰 d_inode / d_flags / 侵入链；
 *   · 目标 inode 的所有权经 `out_inode` 转交 VFS（命中/新建都带一个引用）。
 *
 * 名字比较与目录条目操作只走 `tmpfs_dir_*`（名字真相唯一入口），不另开第二套
 * 索引。正向能力：create=REG、mkdir=DIR、link=REG/LNK 再挂一个名字、
 * mknod=REG/CHR/BLK（0.2.0 空桩，只建 inode）。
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
                                 * EISDIR_V / ENOTEMPTY_V / ENAMETOOLONG_V /
                                 * EOPNOTSUPP_V */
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

/* ════════════════════════════════ mknod ══════════════════════════════ */

/* 0.2.0 空桩（§5.2）：只建 inode，不做设备接线。类型白名单与 VFS 同口径；
 * FIFO/SOCK（无 pipe/socket 子系统）与目录（走 mkdir）→ -EOPNOTSUPP。
 * `i_fop` 仍是 tmpfs file_ops——打开会被 VFS 的 ENODEV 拦住，后端不另造 fops。 */
int tmpfs_mknod(inode_t* dir, dentry_t* new_dentry, uint32_t mode,
                uint32_t rdev, inode_t** out_inode)
{
    if (out_inode) *out_inode = nullptr;
    if (!dir || !new_dentry || !out_inode) return -static_cast<int>(EINVAL_V);

    const uint32_t type = mode & static_cast<uint32_t>(S_IFMT);
    if (type != static_cast<uint32_t>(S_IFREG) &&
        type != static_cast<uint32_t>(S_IFCHR) &&
        type != static_cast<uint32_t>(S_IFBLK)) {
        return -static_cast<int>(EOPNOTSUPP_V);
    }

    if (!tmpfs_is_dir(dir)) return -static_cast<int>(ENOTDIR_V);

    const char*    name     = new_dentry->d_name;
    const uint16_t name_len = new_dentry->d_name_len;

    int ret = tmpfs_name_check(dir, name, name_len);
    if (ret != 0) return ret;

    /* 判重在分配之前：命中就不消耗 ino 号、不建条目。 */
    if (tmpfs_dir_find(dir, name, name_len) != nullptr) {
        return -static_cast<int>(EEXIST_V);
    }

    inode_t* ino = nullptr;
    ret = tmpfs_inode_new(dir->i_sb, type | (mode & 07777u), &ino);
    if (ret != 0) return ret;   /* *out_inode 保持 nullptr */

    /* 设备号：新建 inode 尚未发布（无 dentry / 无目录条目），单写者，
     * 不需要 i_lock。非设备节点按调用方给的 rdev 原样落值（通常为 0）。 */
    ino->i_rdev = rdev;

    /* 目录条目接管 target 的一个引用；失败则回滚刚建的 inode。 */
    ret = tmpfs_dir_add(dir, ino, name, name_len, nullptr);
    if (ret != 0) {
        ino->i_nlink = 0;        /* 尚无名字挂着：置 0 后 put 触发销毁 */
        vfs_inode_put(ino);
        return ret;
    }

    *out_inode = ino;           /* 所有权转交 VFS */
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

    /* `..` 指向父目录（getdents 合成用）。init_dir 里先填的是自己。 */
    tmpfs_i(ino)->u.dir.parent_ino = dir->i_ino;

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

/* ════════════════════════════════ link ════════════════════════════════ */

/* 硬链接（M4-4）：只在 `new_dir` 里插一条指向 `old_dentry->d_inode` 的目录
 * 条目，并给该 inode `i_nlink++`。目录条目在 `tmpfs_dir_add` 里自持一个
 * inode 引用；VFS 另外给目标 dentry 一个引用（§3.8 第 3 条），本函数不管。
 *
 * 失败路径：判重 / 名字检查 / nlink 上限都在 `tmpfs_dir_add` 之前，失败时
 * 目录真相与 nlink 都没动（`tmpfs_dir_add` 自身失败也不改 nr_entries）。 */
int tmpfs_link(dentry_t* old_dentry, inode_t* new_dir, dentry_t* new_dentry)
{
    if (!old_dentry || !new_dir || !new_dentry) {
        return -static_cast<int>(EINVAL_V);
    }

    inode_t* target = old_dentry->d_inode;
    if (!target) return -static_cast<int>(EINVAL_V);      /* 源不是正项 */
    if (SPARROW_S_ISDIR(target->i_mode)) {                /* 目录不能硬链接 */
        return -static_cast<int>(EPERM_V);
    }

    if (!tmpfs_is_dir(new_dir)) return -static_cast<int>(ENOTDIR_V);

    const char*    name = new_dentry->d_name;
    const uint16_t name_len = new_dentry->d_name_len;

    int ret = tmpfs_name_check(new_dir, name, name_len);
    if (ret != 0) return ret;

    /* 名字已存在（含与源同名）：EEXIST 在前，不消耗 nr_entries。 */
    if (tmpfs_dir_find(new_dir, name, name_len) != nullptr) {
        return -static_cast<int>(EEXIST_V);
    }

    /* nlink 满：POSIX 的 EMLINK（UINT32_MAX 是冻结布局的上限）。 */
    {
        bool full = false;
        {
            spinlock_interrupt_about_guard g(target->i_lock);
            full = (target->i_nlink == static_cast<uint32_t>(UINT32_MAX));
        }
        if (full) return -static_cast<int>(EMLINK_V);
    }

    /* 目录条目接管 target 的一个引用（M2-1 契约）。 */
    ret = tmpfs_dir_add(new_dir, target, name, name_len, nullptr);
    if (ret != 0) return ret;

    {
        spinlock_interrupt_about_guard g(target->i_lock);
        ++target->i_nlink;
    }
    return 0;
}

/* ════════════════════════════════ rename ═════════════════════════════ */

/* 目标目录必须是空的（替换空目录才允许）。只认真相 nr_entries。 */
static bool tmpfs_dir_is_empty(inode_t* dir)
{
    return tmpfs_i(dir)->u.dir.nr_entries == 0;
}

/* 删掉目标条目并维护目标 inode 的 nlink / orphan（文件与目录两种口径）。 */
namespace {

void tmpfs_drop_replaced(inode_t* target)
{
    if (!target) return;

    if (SPARROW_S_ISDIR(target->i_mode)) {
        /* 目录替换：目标目录失去唯一名字；它原本是 new_dir 的子目录，
         * 父 nlink 由调用方扣减（这里只改目标自身）。 */
        spinlock_interrupt_about_guard g(target->i_lock);
        target->i_nlink = 0;
        target->i_flags |= I_ORPHAN;
    } else {
        spinlock_interrupt_about_guard g(target->i_lock);
        if (target->i_nlink > 0) --target->i_nlink;
        if (target->i_nlink == 0) target->i_flags |= I_ORPHAN;
    }
}

void tmpfs_dir_child_dropped(inode_t* dir)
{
    spinlock_interrupt_about_guard g(dir->i_lock);
    if (dir->i_nlink > 0) --dir->i_nlink;
}

void tmpfs_reparent_dir(inode_t* old_dir, inode_t* new_dir)
{
    {
        spinlock_interrupt_about_guard g(old_dir->i_lock);
        if (old_dir->i_nlink > 0) --old_dir->i_nlink;
    }
    {
        spinlock_interrupt_about_guard g(new_dir->i_lock);
        ++new_dir->i_nlink;
    }
}

} // namespace

int tmpfs_rename(inode_t* old_dir, dentry_t* old_dentry,
                 inode_t* new_dir, dentry_t* new_dentry, uint32_t flags)
{
    if (!old_dir || !old_dentry || !new_dir || !new_dentry) {
        return -static_cast<int>(EINVAL_V);
    }
    if (!tmpfs_is_dir(old_dir) || !tmpfs_is_dir(new_dir)) {
        return -static_cast<int>(ENOTDIR_V);
    }
    (void)flags;   /* flags 由 VFS 语义层解释；后端只做目录真相迁移。 */

    const char*    old_name = old_dentry->d_name;
    const uint16_t old_len  = old_dentry->d_name_len;
    const char*    new_name = new_dentry->d_name;
    const uint16_t new_len  = new_dentry->d_name_len;

    int ret = tmpfs_name_check(old_dir, old_name, old_len);
    if (ret != 0) return ret;
    ret = tmpfs_name_check(new_dir, new_name, new_len);
    if (ret != 0) return ret;

    tmpfs_dirent_t* src = tmpfs_dir_find(old_dir, old_name, old_len);
    if (!src || !src->target) return -static_cast<int>(ENOENT_V);
    inode_t* moving = src->target;

    tmpfs_dirent_t* dst = tmpfs_dir_find(new_dir, new_name, new_len);
    if (dst == src) return 0;   /* 同目录同名：无副作用 */

    const bool moving_is_dir = SPARROW_S_ISDIR(moving->i_mode);

    /* 两个名字指向同一 inode（硬链接）：rename 成功但不产生任何变化。
     * 目录不会有硬链接，故只对非目录这样处理。 */
    if (dst && dst->target == moving && !moving_is_dir) return 0;

    /* 目标类型 / 空目录检查（真相侧，不靠 dcache）。 */
    if (dst && dst->target) {
        inode_t* target = dst->target;
        if (moving_is_dir) {
            if (!SPARROW_S_ISDIR(target->i_mode)) {
                return -static_cast<int>(ENOTDIR_V);
            }
            if (!tmpfs_dir_is_empty(target)) {
                return -static_cast<int>(ENOTEMPTY_V);
            }
        } else if (SPARROW_S_ISDIR(target->i_mode)) {
            return -static_cast<int>(EISDIR_V);
        }
    }

    /* 后端侧的廉价后代保护：`rename /a /a/x` 的 new_dir 就是 moving。
     * 更深的「目标父在 moving 子树里」由 VFS 沿 d_parent 链拒绝（§5.2）。 */
    if (moving_is_dir && new_dir == moving) return -static_cast<int>(EINVAL_V);

    /* ── 同目录：原位改键（保 d_off / by_off 位置）──
     * 名字副本必须在删目标之前分配好：改名本身不分配。 */
    if (old_dir == new_dir) {
        char* rename_buf = new char[static_cast<size_t>(new_len) + 1u];
        if (!rename_buf) return -static_cast<int>(ENOMEM_V);
        for (uint16_t i = 0; i < new_len; ++i) rename_buf[i] = new_name[i];
        rename_buf[new_len] = '\0';

        if (dst) {
            inode_t* target = dst->target;
            const bool target_is_dir = SPARROW_S_ISDIR(target->i_mode);
            vfs_inode_get(target);         /* 临时引用：del 会放掉条目引用 */

            ret = tmpfs_dir_del(new_dir, dst);
            if (ret != 0) {
                vfs_inode_put(target);
                delete[] rename_buf;
                return ret;
            }

            tmpfs_drop_replaced(target);
            if (target_is_dir) tmpfs_dir_child_dropped(new_dir);
            vfs_inode_put(target);         /* nlink=0 + 最后引用 → 销毁 */
        }

        ret = tmpfs_dir_rename_take(new_dir, src, rename_buf, new_len);
        if (ret != 0) {
            /* 名字已查重，理论上不可达；失败时 new_name 仍归调用者。 */
            delete[] rename_buf;
            return ret;
        }
        return 0;
    }

    /* ── 跨目录：先 prepare（可能 -ENOMEM，此时真相未动）→ 删目标 →
     *    commit → 删旧条目。── */
    tmpfs_dirent_t* prepared = nullptr;
    ret = tmpfs_dir_prepare(moving, new_name, new_len, &prepared);
    if (ret != 0) return ret;

    if (dst) {
        inode_t* target = dst->target;
        const bool target_is_dir = SPARROW_S_ISDIR(target->i_mode);
        vfs_inode_get(target);

        ret = tmpfs_dir_del(new_dir, dst);
        if (ret != 0) {
            vfs_inode_put(target);
            tmpfs_dir_discard(prepared);
            return ret;
        }

        tmpfs_drop_replaced(target);
        if (target_is_dir) tmpfs_dir_child_dropped(new_dir);
        vfs_inode_put(target);
    }

    ret = tmpfs_dir_commit(new_dir, prepared);
    if (ret != 0) {
        /* 名字已查重且目标已删，commit 不应失败（除逻辑错误）。 */
        tmpfs_dir_discard(prepared);
        return ret;
    }
    prepared = nullptr;   /* 所有权已转进 new_dir 索引 */

    ret = tmpfs_dir_del(old_dir, src);
    if (ret != 0) return ret;   /* 源条目必然在树里；逻辑错误才可能到这里 */

    /* 目录跨父：old_dir 少一个子目录、new_dir 多一个；`..` 跟随新父。
     * 同目录改名不在此路径（`..` 本来就不变）。 */
    if (moving_is_dir) {
        tmpfs_reparent_dir(old_dir, new_dir);
        tmpfs_i(moving)->u.dir.parent_ino = new_dir->i_ino;
    }
    return 0;
}
