/* ────────────────────────────────────────────────────────────────────────
 * fs/tmpfs/super.cpp — tmpfs 挂载 / superblock 私有信息 / 能力表（M2-1 / 0.2.0）
 *
 * vfs_mount_tmpfs 做四件事：
 *   1) 校验显式 mount 参数（max_pages / max_inodes 必须非 0，无隐式默认）；
 *   2) 建 tmpfs_sb_info_t + superblock_t（s_fs_info 挂上，owner = tmpfs_put_super）；
 *   3) 造根 inode（ino=1, DIR|0755, nlink=2）与根 dentry（"/"，作 sb 钉引用）；
 *   4) 交 vfs_mount 挂载：`mountpoint` 原样透传——`nullptr` / "/" 挂成 view
 *      根，其它绝对路径挂成子挂载（挂载点解析与 EBUSY 判定全在 vfs_mount
 *      内部，本文件不自行拒绝非根路径）。
 *
 * 失败回滚按「与构造相反的顺序」：根 dentry → 根 inode → inode 身份表 → sb
 * （vfs_sb_free 会经 put_super 释放 s_fs_info，tmpfs 不单独 delete info）。
 *
 * 错误码口径：0 / -errno（不包 KURD）。本文件不打印。
 * ──────────────────────────────────────────────────────────────────────── */

#include <new>   /* ::operator new / ::operator delete 声明 */

#include "fs/tmpfs/tmpfs.h"
#include "fs/tmpfs/tmpfs_inode.h"

#include "vfs/vfs.h"
#include "abi/usercall_abi.h"   /* EINVAL_V / ENOMEM_V / sparrow_statfs */
#include "util/lock.h"          /* spinlock_interrupt_about_guard（s_lock） */

/* 本模块另外两个 TU 提供的后端回调（inode.cpp）。VFS 只经 s_op 看到它们。 */
inode_t* tmpfs_alloc_inode(superblock_t* sb);
void     tmpfs_destroy_inode(inode_t* ino);

namespace {

/* 释放后端私有信息。VFS 在 vfs_sb_free 里、delete sb 之前调用（见
 * vfs_types.h 的 super_ops::put_super）。 */
void tmpfs_put_super(superblock_t* sb)
{
    if (!sb) return;
    delete sb->s_fs_info;      /* 完整类型可见：直接 delete，不做 void* 转换 */
    sb->s_fs_info = nullptr;
}

/* ── statfs（M6-2，§5.2）──
 *
 * 计数（nr_pages / nr_inodes）与 max_* 一次在 `sb->s_lock` 内快照，避免
 * 「blocks 和 bfree 来自不同时刻」的对账偏差；max_* 挂载后不变，锁外读也
 * 安全，但一并放进临界区让快照语义只依赖一把锁。
 *
 * 负数保护：计数如果曾越界（不应发生），差值为负时钳到 0，绝不回绕成
 * 天文数字——statfs 是只读汇总，不在这里断言内部不变量。 */
int tmpfs_statfs(superblock_t* sb, sparrow_statfs* out)
{
    if (!sb || !out || !sb->s_fs_info) return -static_cast<int>(EINVAL_V);

    tmpfs_sb_info_t* info = sb->s_fs_info;

    uint64_t max_pages  = 0;
    uint64_t max_inodes = 0;
    uint64_t nr_pages   = 0;
    uint64_t nr_inodes  = 0;
    {
        spinlock_interrupt_about_guard g(sb->s_lock);
        max_pages  = info->max_pages;
        max_inodes = info->max_inodes;
        nr_pages   = info->nr_pages;
        nr_inodes  = info->nr_inodes;
    }

    __builtin_memset(out, 0, sizeof *out);   /* f_spare 全 0 */

    out->f_type    = static_cast<int64_t>(sb->s_magic);
    out->f_bsize   = static_cast<int64_t>(TMPFS_PAGE_SIZE);
    out->f_frsize  = static_cast<int64_t>(TMPFS_PAGE_SIZE);
    out->f_blocks  = max_pages;
    out->f_bfree   = max_pages > nr_pages ? max_pages - nr_pages : 0;
    out->f_bavail  = out->f_bfree;
    out->f_files   = max_inodes;
    out->f_ffree   = max_inodes > nr_inodes ? max_inodes - nr_inodes : 0;
    out->f_namelen = static_cast<int64_t>(sb->s_max_name_len);
    out->f_flags   = static_cast<int64_t>(sb->s_flags);
    /* f_fsid 是两个 int32：按 ABI 布局低/高 32 位各一半（§5.2 / abi 头）。 */
    out->f_fsid.val[0] = static_cast<int32_t>(static_cast<uint32_t>(sb->s_dev));
    out->f_fsid.val[1] =
        static_cast<int32_t>(static_cast<uint32_t>(sb->s_dev >> 32));
    return 0;
}

const super_ops g_tmpfs_super_ops = {
    tmpfs_alloc_inode,
    tmpfs_destroy_inode,
    tmpfs_statfs,
    tmpfs_put_super,
};

} // namespace

const super_ops* tmpfs_super_ops()
{
    return &g_tmpfs_super_ops;
}

/* ══════════════════════════════ 挂载 ════════════════════════════════ */

int vfs_mount_tmpfs(vfs_view_t* view, const char* mountpoint,
                    const tmpfs_mount_opts_t* opts, vfsmount_t** out)
{
    if (out) *out = nullptr;

    /* 显式参数：0 不是「无限」，一律拒（§3.2 / §10-Q2）。 */
    if (!view || !opts || opts->max_pages == 0 || opts->max_inodes == 0) {
        return -static_cast<int>(EINVAL_V);
    }

    tmpfs_sb_info_t* info = new tmpfs_sb_info_t{};
    if (!info) return -static_cast<int>(ENOMEM_V);
    info->ino_next     = 2;      /* root = 1，首次分配 = 2，挂载期内不回卷 */
    info->nr_inodes    = 0;
    info->nr_pages     = 0;
    info->max_pages    = opts->max_pages;
    info->max_inodes   = opts->max_inodes;
    info->mount_time_s = 0;      /* M2 不取时钟 */

    superblock_t* sb = vfs_sb_alloc(tmpfs_super_ops(), TMPFS_MAGIC,
                                    TMPFS_MAX_NAME_LEN);
    if (!sb) {
        delete info;
        return -static_cast<int>(ENOMEM_V);
    }
    sb->s_fs_info = info;        /* 释放归 tmpfs_put_super（vfs_sb_free 调用） */

    /* ── 根 inode ── */
    inode_t* root_ino = vfs_inode_alloc(sb);
    if (!root_ino) {
        vfs_sb_free(sb);         /* put_super 释放 info */
        return -static_cast<int>(ENOMEM_V);
    }
    root_ino->i_ino   = 1;
    root_ino->i_mode  = static_cast<uint32_t>(S_IFDIR) | 0755u;
    root_ino->i_nlink = 2;       /* 空目录 = 2（POSIX，§3.3 语义 4） */
    root_ino->i_op    = tmpfs_inode_ops();
    root_ino->i_fop   = tmpfs_file_ops();
    if (tmpfs_inode_init_dir(root_ino) != 0) {
        root_ino->i_nlink = 0;
        vfs_inode_put(root_ino);
        vfs_sb_free(sb);
        return -static_cast<int>(EINVAL_V);
    }
    inode_hash_add(root_ino);
    info->nr_inodes = 1;

    /* ── 根 dentry：这一份引用就是 sb 的钉引用（s_root 不进 LRU）。── */
    dentry_t* root = vfs_dentry_alloc(sb, nullptr, "/", 1);
    if (!root) {
        root_ino->i_nlink = 0;
        vfs_inode_put(root_ino); /* 先摘身份表，再销毁（vfs_inode_put 内部做） */
        vfs_sb_free(sb);
        return -static_cast<int>(ENOMEM_V);
    }
    d_add(root, root_ino);       /* inode 引用所有权转交 dentry */
    sb->s_root = root;

    int ret = vfs_mount(view, mountpoint, sb, out);
    if (ret != 0) {
        /* 回滚：根 dentry（连带根 inode 的引用）→ 身份表 → sb。 */
        sb->s_root = nullptr;
        root_ino->i_nlink = 0;
        dput(root);              /* count 1→0：摘链、vfs_inode_put、free */
        inode_hash_drain_sb(sb);
        vfs_sb_free(sb);
        return ret;
    }
    return 0;
}
