/* ────────────────────────────────────────────────────────────────────────
 * fs/tmpfs/inode.cpp — tmpfs inode 容器与后端能力表（M2-1 / 0.2.0）
 *
 * 只做三件事：
 *   1) tmpfs_inode_t 的构造 / 析构（union 按 kind 真构造、真析构）；
 *   2) s_op->alloc_inode / destroy_inode 的真实尺寸分配；
 *   3) tmpfs_inode_ops / tmpfs_file_ops 两张 vtable（M2-1 全成员为空，
 *      lookup / create / read / write 等在 M2-2 填）。
 *
 * 不打印、不睡眠、不取 sb->s_vfs_lock（M2-3 再加）。
 * 分配器走全局 operator new（内核 = kemalloc / 宿主 = libstdc++）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <new>   /* placement new（u.dir 的显式构造） */

#include "fs/tmpfs/tmpfs_inode.h"

#include "abi/usercall_abi.h"   /* EINVAL_V */

/* ══════════════════════════ 容器构造 / 析构 ══════════════════════════ */

tmpfs_inode_t::tmpfs_inode_t()
    : inode{},                /* host/tree/lock/侵入链全部由各自构造函数跑一遍 */
      k(kind::none),
      u{}                     /* u_t 的空构造：不构造 u.dir */
{
}

tmpfs_inode_t::~tmpfs_inode_t()
{
    /* union 的析构必须与构造配对：只有 k == dir 才真的构造过 u.dir。 */
    if (k == kind::dir) u.dir.~tmpfs_dir_t();
}

int tmpfs_inode_init_dir(inode_t* ino)
{
    if (!ino) return -static_cast<int>(EINVAL_V);

    tmpfs_inode_t* t = tmpfs_i(ino);
    if (t->k != tmpfs_inode_t::kind::none) return -static_cast<int>(EINVAL_V);

    /* placement new 真构造：树/链的构造函数必须跑；随后显式置初值。 */
    new (&t->u.dir) tmpfs_dir_t();
    t->u.dir.next_off   = 3;   /* 1 / 2 留给 . 和 ..（M5 getdents 合成） */
    t->u.dir.nr_entries = 0;
    t->k = tmpfs_inode_t::kind::dir;
    return 0;
}

/* ══════════════════════════ inode 分配 / 析构 ════════════════════════ */

/* VFS 经 sb->s_op 回调：后端决定真实尺寸，返回已构造对象的首成员地址。
 * i_sb / i_count / host.klass / tree.host 由 vfs_inode_alloc 统一补。 */
inode_t* tmpfs_alloc_inode(superblock_t* sb)
{
    (void)sb;
    tmpfs_inode_t* t = new tmpfs_inode_t{};
    if (!t) return nullptr;
    return &t->inode;
}

void tmpfs_destroy_inode(inode_t* ino)
{
    if (!ino) return;

    /* 目录型 inode 必须先把条目清空：tmpfs_dirent 是后端独立分配的对象，
     * 不随 u.dir 的析构自动释放（析构只清树/链头）。 */
    tmpfs_inode_t* t = tmpfs_i(ino);
    if (t->k == tmpfs_inode_t::kind::dir) tmpfs_dir_destroy_all(ino);

    delete t;   /* ~tmpfs_inode_t 负责 union，operator delete 归还存储 */
}

/* ══════════════════════════════ 能力表 ═══════════════════════════════ */

/* M2-1 只交付对象与目录真相：所有成员留空（空 = 不支持，VFS 翻 -EOPNOTSUPP）。
 * lookup / create / mkdir / unlink / rmdir / rename / link / getdents / stat
 * 在 M2-2 填；表指针恒非空。 */
static const inode_ops g_tmpfs_inode_ops{};

/* M2-2 填 read / write / lseek / fsync。 */
static const file_ops g_tmpfs_file_ops{};

const inode_ops* tmpfs_inode_ops()
{
    return &g_tmpfs_inode_ops;
}

const file_ops* tmpfs_file_ops()
{
    return &g_tmpfs_file_ops;
}
