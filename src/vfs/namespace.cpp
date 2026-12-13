/* ────────────────────────────────────────────────────────────────────────
 * vfs/namespace.cpp — 命名空间语义：rename（0.2.0，M4-3）
 *
 * 事务顺序（§5.2「rename」/ §7.3）：
 *
 *   1) flags 白名单：只认 0 / RENAME_NOREPLACE，其余 -EOPNOTSUPP；
 *   2) 两边名字检查（vfs_path_parent 拆父 + 最后一段，"." / ".." → -EINVAL）；
 *   3) 先在两把路径的**父挂载**上比 sb（不同 → -EXDEV）。这里不用终局 walk
 *      的 sb：目标若是挂载点，终局 walk 会跨进子 sb，掩盖「挂载点 → -EBUSY」
 *      这条语义；
 *   4) 对 old sb 取 `s_vfs_lock(write)`，锁内**重新解析**父目录与两个全路径；
 *   5) 校验：源正项、同 dentry、NOREPLACE、硬链接同 inode、挂载点、类型、
 *      目录后代；
 *   6) 分配 `d_move` 用的名字副本（OOM → -ENOMEM，真相未动）；
 *   7) 后端 `i_op->rename`（失败时 dentry 不变，名字副本退回）；
 *   8) 后端成功：`d_drop(目标 dentry)` → `d_move(源 dentry)`，然后统一放
 *      path 引用。
 *
 * 后端只读 dentry 的 `d_name/d_name_len`，不改 dentry；缓存迁移全部归
 * VFS（§3.8 dentry 所有权契约）。
 *
 * 错误码口径：0 / -errno，不包 KURD。本文件不打印。
 * ──────────────────────────────────────────────────────────────────────── */

#include "vfs/namespace.h"

#include "vfs/vfs.h"
#include "abi/usercall_abi.h"          /* RENAME_* / E*_V */
#include "Scheduler/sleep_sync.h"      /* krwlock_unique_guard */
#include "util/lock.h"                 /* spinlock_interrupt_about_guard */

namespace {

inline int vfs_err(int64_t code) { return -static_cast<int>(code); }

bool name_is_dot_or_dotdot(const char* name, uint16_t len)
{
    if (len == 1 && name[0] == '.') return true;
    return len == 2 && name[0] == '.' && name[1] == '.';
}

/* 父目录一侧的挂载点计数：终局 walk 会跨进子挂载，拿到的是子 sb 的根
 *（那个根的 d_mount_count 恒为 0）；只有父挂载里的挂载点 dentry 才有计数。
 * 计数在 d_lock 内快照，dput 放锁外。 */
int mountpoint_busy(dentry_t* parent, const char* name, uint16_t len)
{
    dentry_t* d = d_lookup(parent->d_sb, parent, name, len);
    if (!d) return 0;

    uint32_t count = 0;
    {
        spinlock_interrupt_about_guard g(d->d_lock);
        count = d->d_mount_count;
    }
    dput(d);
    return count > 0 ? vfs_err(EBUSY_V) : 0;
}

/* 名字检查 + 父 sb 快照（不持锁的预检与持锁后的复检共用）。 */
int resolve_parent_sb(vfs_view_t* view, const path_t* base, const char* path,
                      path_t* out_parent, const char** out_name,
                      uint16_t* out_len, superblock_t** out_sb)
{
    int ret = vfs_path_parent(view, base, path, out_parent, out_name, out_len);
    if (ret != 0) return ret;

    if (name_is_dot_or_dotdot(*out_name, *out_len)) {
        path_put(*out_parent);
        return vfs_err(EINVAL_V);
    }
    *out_sb = out_parent->mnt->mnt_sb;
    return 0;
}

/* 锁内主体。调用时 s_vfs_lock(write) 已由外层持有。 */
int rename_locked(vfs_view_t* view, const path_t* old_base, const char* old_path,
                  const path_t* new_base, const char* new_path, uint32_t flags)
{
    path_t opar{};
    path_t npar{};
    path_t old_p{};
    path_t new_p{};
    char*  name_buf = nullptr;
    int    ret = 0;

    const char* old_name = nullptr;
    const char* new_name = nullptr;
    uint16_t    old_len  = 0;
    uint16_t    new_len  = 0;
    superblock_t* old_sb = nullptr;
    superblock_t* new_sb = nullptr;

    dentry_t* old_d = nullptr;
    dentry_t* new_d = nullptr;
    inode_t*  src   = nullptr;
    inode_t*  target = nullptr;
    bool      src_is_dir = false;

    /* ── 1. 锁内重新解析父目录 + 名字检查 ── */
    ret = resolve_parent_sb(view, old_base, old_path, &opar, &old_name,
                            &old_len, &old_sb);
    if (ret != 0) goto out;

    ret = resolve_parent_sb(view, new_base, new_path, &npar, &new_name,
                            &new_len, &new_sb);
    if (ret != 0) goto out;

    if (old_sb != new_sb) { ret = vfs_err(EXDEV_V); goto out; }

    /* ── 2. 挂载点保护（源 / 目标都查 parent 侧的 dentry）── */
    ret = mountpoint_busy(opar.dentry, old_name, old_len);
    if (ret != 0) goto out;

    ret = mountpoint_busy(npar.dentry, new_name, new_len);
    if (ret != 0) goto out;

    /* ── 3. 全路径解析：源必须正项；目标允许负项（walk 会 d_add 负项）── */
    ret = vfs_path_walk(view, old_base, old_path, 0, &old_p);
    if (ret != 0) goto out;

    ret = vfs_path_walk(view, new_base, new_path, VFS_WALK_ALLOW_NEGATIVE,
                        &new_p);
    if (ret != 0) goto out;

    old_d = old_p.dentry;
    new_d = new_p.dentry;
    src   = old_d->d_inode;
    if (src == nullptr) { ret = vfs_err(ENOENT_V); goto out; }

    /* 同父同名（同一个 dentry）→ 成功且无副作用。 */
    if (old_d == new_d) { ret = 0; goto out; }

    target = new_d->d_inode;
    src_is_dir = SPARROW_S_ISDIR(src->i_mode);

    if (target != nullptr) {
        const bool target_is_dir = SPARROW_S_ISDIR(target->i_mode);

        if (flags & RENAME_NOREPLACE) { ret = vfs_err(EEXIST_V); goto out; }

        /* 硬链接同 inode：rename 成功但不产生变化（两个名字都保留）。 */
        if (target == src && !src_is_dir) { ret = 0; goto out; }

        if (src_is_dir && !target_is_dir) { ret = vfs_err(ENOTDIR_V); goto out; }
        if (!src_is_dir && target_is_dir) { ret = vfs_err(EISDIR_V); goto out; }
    }

    /* ── 4. 目录后代检查：new 的父目录沿 d_parent 链不得走到源 dentry。
     * 覆盖 `rename /a /a/x`（new_dir == /a）与更深的后代。── */
    if (src_is_dir) {
        for (dentry_t* p = npar.dentry; p != nullptr; p = p->d_parent) {
            if (p == old_d) { ret = vfs_err(EINVAL_V); goto out; }
        }
    }

    /* ── 5. 后端调用前先分配名字副本：OOM 时真相与 dentry 都未动。── */
    name_buf = new char[static_cast<size_t>(new_len) + 1u];
    if (!name_buf) { ret = vfs_err(ENOMEM_V); goto out; }
    for (uint16_t i = 0; i < new_len; ++i) name_buf[i] = new_name[i];
    name_buf[new_len] = '\0';

    {
        inode_t* old_dir = opar.dentry->d_inode;
        inode_t* new_dir = npar.dentry->d_inode;
        const inode_ops* iop = old_dir ? old_dir->i_op : nullptr;
        if (!iop || !iop->rename) { ret = vfs_err(EOPNOTSUPP_V); goto out; }

        ret = iop->rename(old_dir, old_d, new_dir, new_d, flags);
        if (ret != 0) goto out;   /* dentry 状态不变；name_buf 在 out 释放 */

        /* ── 6. 后端成功：摘目标缓存，源 dentry 迁到新父/新名。
         * d_drop 后 new_d 仍被 new_p 引用持有，d_parent 仍有效。── */
        dentry_t* target_parent = new_d->d_parent;
        d_drop(new_d);
        const int mret = d_move(old_d, target_parent, name_buf, new_len);
        if (mret == 0) {
            name_buf = nullptr;   /* 所有权已转进 dentry */
        } else {
            /* 前置违反（不应发生）：缓存未迁移；名字仍归调用者。 */
            ret = mret;
        }
    }

out:
    delete[] name_buf;
    path_put(new_p);
    path_put(old_p);
    path_put(npar);
    path_put(opar);
    return ret;
}

/* ══════════════════════════════ link（M4-4）═════════════════════════════
 *
 * 事务顺序（§5.2「link」）：
 *   1) 锁内重新解析两个父目录（名字检查与 EXDEV 复检在这里做）；
 *   2) 源全路径必须是正项；目录 → -EPERM；nlink 满 → -EMLINK；
 *   3) 目标全路径允许负项；`d_inode != nullptr` → -EEXIST；
 *   4) 后端 `i_op->link` 只插目录条目 + `i_nlink++`；
 *   5) 后端成功才给源 inode 一个**额外**引用并实例化目标 dentry：
 *      已入哈希的负项 → `d_instantiate` 原地转正；未入哈希的新候选 →
 *      `d_add` 入哈希 + 别名链。失败路径不动 dentry。
 */

int link_locked(vfs_view_t* view, const path_t* old_base, const char* old_path,
                const path_t* new_base, const char* new_path)
{
    path_t opar{};
    path_t npar{};
    path_t old_p{};
    path_t new_p{};
    int    ret = 0;

    const char*  old_name = nullptr;
    const char*  new_name = nullptr;
    uint16_t     old_len  = 0;
    uint16_t     new_len  = 0;
    superblock_t* old_sb  = nullptr;
    superblock_t* new_sb  = nullptr;

    dentry_t* old_d = nullptr;
    dentry_t* new_d = nullptr;
    inode_t*  src   = nullptr;

    /* ── 1. 锁内重新解析父目录 + 名字检查 + EXDEV 复检 ── */
    ret = resolve_parent_sb(view, old_base, old_path, &opar, &old_name,
                            &old_len, &old_sb);
    if (ret != 0) goto out;

    ret = resolve_parent_sb(view, new_base, new_path, &npar, &new_name,
                            &new_len, &new_sb);
    if (ret != 0) goto out;

    if (old_sb != new_sb) { ret = vfs_err(EXDEV_V); goto out; }

    /* ── 2. 源：正项、非目录、nlink 未满 ── */
    ret = vfs_path_walk(view, old_base, old_path, 0, &old_p);
    if (ret != 0) goto out;

    old_d = old_p.dentry;
    src   = old_d->d_inode;
    if (src == nullptr) { ret = vfs_err(ENOENT_V); goto out; }
    if (SPARROW_S_ISDIR(src->i_mode)) { ret = vfs_err(EPERM_V); goto out; }

    {
        uint32_t nlink = 0;
        {
            spinlock_interrupt_about_guard g(src->i_lock);
            nlink = src->i_nlink;
        }
        if (nlink == static_cast<uint32_t>(UINT32_MAX)) {
            ret = vfs_err(EMLINK_V); goto out;
        }
    }

    /* ── 3. 目标：必须不存在（负项或新候选）；同名 dentry 也算已存在 ── */
    ret = vfs_path_walk(view, new_base, new_path, VFS_WALK_ALLOW_NEGATIVE,
                        &new_p);
    if (ret != 0) goto out;

    new_d = new_p.dentry;
    if (new_d->d_inode != nullptr) { ret = vfs_err(EEXIST_V); goto out; }

    /* ── 4. 后端：插入目录条目 + nlink++（失败时目录真相与 dentry 都不变）── */
    {
        inode_t* old_dir = opar.dentry->d_inode;
        inode_t* new_dir = npar.dentry->d_inode;
        const inode_ops* iop = old_dir ? old_dir->i_op : nullptr;
        if (!iop || !iop->link) { ret = vfs_err(EOPNOTSUPP_V); goto out; }

        ret = iop->link(old_d, new_dir, new_d);
        if (ret != 0) goto out;   /* 负项保持原样 */
    }

    /* ── 5. 后端成功：目标 dentry 接管源 inode 的一个额外引用 ── */
    vfs_inode_get(src);
    if (new_d->d_hash_node.linked) {
        /* 已缓存的负项：原地转正（身份键不变，补一条别名边）。 */
        d_instantiate(new_d, src);
    } else {
        /* 新候选：入哈希 + 父链 + 别名链，并置正项状态。 */
        d_add(new_d, src);
    }

out:
    path_put(new_p);
    path_put(old_p);
    path_put(npar);
    path_put(opar);
    return ret;
}

} // namespace

/* ════════════════════════════════ vfs_rename ════════════════════════════ */

int vfs_rename(vfs_view_t* view, const path_t* old_base, const char* old_path,
               const path_t* new_base, const char* new_path, uint32_t flags)
{
    if (!view || !old_path || !new_path) return vfs_err(EINVAL_V);

    /* flags 白名单：0 / RENAME_NOREPLACE；EXCHANGE、WHITEOUT 等一律显式拒绝。 */
    if (flags & ~static_cast<uint32_t>(RENAME_NOREPLACE)) {
        return vfs_err(EOPNOTSUPP_V);
    }

    /* 不持锁预检：验证两边的父目录与名字，并挑出命名空间锁所属的 sb。
     * EXDEV 必须在取锁前就能判——两个父目录分属不同文件系统。 */
    {
        path_t opar{};
        path_t npar{};
        const char* name = nullptr;
        uint16_t    len  = 0;
        superblock_t* old_sb = nullptr;
        superblock_t* new_sb = nullptr;

        int ret = resolve_parent_sb(view, old_base, old_path, &opar, &name,
                                    &len, &old_sb);
        if (ret != 0) return ret;
        path_put(opar);

        ret = resolve_parent_sb(view, new_base, new_path, &npar, &name,
                                &len, &new_sb);
        if (ret != 0) return ret;
        path_put(npar);

        if (old_sb != new_sb) return vfs_err(EXDEV_V);
        if (old_sb == nullptr) return vfs_err(ENOENT_V);

        krwlock_unique_guard g(old_sb->s_vfs_lock);
        return rename_locked(view, old_base, old_path, new_base, new_path, flags);
    }
}

/* ════════════════════════════════ vfs_link ══════════════════════════════ */

int vfs_link(vfs_view_t* view, const path_t* old_base, const char* old_path,
             const path_t* new_base, const char* new_path)
{
    if (!view || !old_path || !new_path) return vfs_err(EINVAL_V);

    /* 不持锁预检：父目录 + 名字检查，并挑出命名空间锁所属的 sb。
     * EXDEV 必须在取锁前就判（两个父目录分属不同文件系统）。 */
    {
        path_t opar{};
        path_t npar{};
        const char* name = nullptr;
        uint16_t    len  = 0;
        superblock_t* old_sb = nullptr;
        superblock_t* new_sb = nullptr;

        int ret = resolve_parent_sb(view, old_base, old_path, &opar, &name,
                                    &len, &old_sb);
        if (ret != 0) return ret;
        path_put(opar);

        ret = resolve_parent_sb(view, new_base, new_path, &npar, &name,
                                &len, &new_sb);
        if (ret != 0) return ret;
        path_put(npar);

        if (old_sb != new_sb) return vfs_err(EXDEV_V);
        if (old_sb == nullptr) return vfs_err(ENOENT_V);

        krwlock_unique_guard g(old_sb->s_vfs_lock);
        return link_locked(view, old_base, old_path, new_base, new_path);
    }
}
