/* ────────────────────────────────────────────────────────────────────────
 * fs/tmpfs/inode.cpp — tmpfs inode 容器与后端能力表（M2-1 / 0.2.0）
 *
 * 只做四件事：
 *   1) tmpfs_inode_t 的构造 / 析构（union 按 kind 真构造、真析构）；
 *   2) s_op->alloc_inode / destroy_inode 的真实尺寸分配；
 *   3) tmpfs_inode_new —— 带 ino 号 / 身份表 / 计数的 inode 工厂（M2-2a）；
 *   4) tmpfs_inode_ops / tmpfs_file_ops 两张 vtable（M2-2a 填名字操作五槽，
 *      M2-2b 填 file_ops.read/write + inode_ops.truncate；lseek/fsync 归 M2-3）。
 *   5) destroy_inode 对非目录 inode 先跑 tmpfs_pages_release_all（M2-2b）。
 *
 * 计数的成对关系：`tmpfs_inode_new` 在 `s_lock` 内取号并 `nr_inodes++`；
 * `destroy_inode` 在销毁时 `nr_inodes--`。中间任何失败路径都走
 * `nlink=0 + vfs_inode_put` → destroy_inode，所以两边永远配平。
 *
 * 不打印、不睡眠、不取 sb->s_vfs_lock（M2-3 再加）。
 * 分配器走全局 operator new（内核 = kemalloc / 宿主 = libstdc++）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <cerrno>
#include <new>   /* placement new（u.dir 的显式构造） */

#include "fs/tmpfs/tmpfs_inode.h"
#include "fs/tmpfs/tmpfs_pages.h"   /* M2-2b：页数据面 + tmpfs_truncate */

#include "vfs/vfs.h"            /* inode_hash_add / superblock_t::s_lock */
#include "abi/usercall_abi.h"   /* EINVAL / ENOSPC / S_IFDIR */
#include "boot/panic_v2.h"      /* inode 销毁不变量 fail-fast（panic_v2） */
#include "util/lock.h"          /* spinlock_interrupt_about_guard（s_lock / i_lock） */

/* namei.cpp 提供的 inode_ops 回调（本 TU 只登记函数指针，不实现）。 */
int tmpfs_lookup(inode_t* dir, dentry_t* candidate, inode_t** out_inode);
int tmpfs_create(inode_t* dir, dentry_t* new_dentry, uint32_t mode,
                 inode_t** out_inode);
int tmpfs_mknod(inode_t* dir, dentry_t* new_dentry, uint32_t mode,
                uint32_t rdev, inode_t** out_inode);
int tmpfs_mkdir(inode_t* dir, dentry_t* new_dentry, uint32_t mode,
                inode_t** out_inode);
int tmpfs_unlink(inode_t* dir, dentry_t* dentry);
int tmpfs_rmdir(inode_t* dir, dentry_t* dentry);
int tmpfs_rename(inode_t* old_dir, dentry_t* old_dentry,
                 inode_t* new_dir, dentry_t* new_dentry, uint32_t flags);
int tmpfs_link(dentry_t* old_dentry, inode_t* new_dir, dentry_t* new_dentry);
/* M5-1：symlink.cpp 提供的符号链接回调。 */
int tmpfs_symlink(inode_t* dir, dentry_t* new_dentry, const char* target,
                  inode_t** out_inode);
int tmpfs_readlink(dentry_t* dentry, char* buf, uint32_t bufsiz);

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
    if (!ino) return -static_cast<int>(EINVAL);

    tmpfs_inode_t* t = tmpfs_i(ino);
    if (t->k != tmpfs_inode_t::kind::none) return -static_cast<int>(EINVAL);

    /* placement new 真构造：树/链的构造函数必须跑；随后显式置初值。 */
    new (&t->u.dir) tmpfs_dir_t();
    t->u.dir.next_off   = 3;   /* 1 / 2 留给 . 和 ..（M5-2 getdents 合成） */
    t->u.dir.nr_entries = 0;
    /* `..` 的 d_ino 初值：根目录就是自己；子目录由 mkdir / rename 覆盖。 */
    t->u.dir.parent_ino = ino->i_ino;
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
     * 不随 u.dir 的析构自动释放（析构只清树/链头）。
     * 非目录（REG / LNK）先释放页数据面：chunk 记录与 4K 帧都不随
     * content_tree 析构自动归还（帧归 FPA、记录独立 new、nr_pages 要回落）。 */
    tmpfs_inode_t* t = tmpfs_i(ino);
    int rel_rc = 0;
    uint64_t rel_remaining = 0;
    if (t->k == tmpfs_inode_t::kind::dir) {
        tmpfs_dir_destroy_all(ino);
    } else {
        rel_rc = tmpfs_pages_release_all(ino, &rel_remaining);
    }

    /* inode 销毁公共不变量（vfs_types.h §inode 销毁公共不变量）：进入
     * destroy_inode 后 tree.pages 必须收口为空，不得残留 pin/borrow/busy。
     * 违反 = 内核不变量破坏：带诊断 fail-fast，绝不静默 delete inode 或
     * 丢弃 SWAPPED 槽。 */
    uint64_t entries = 0, pin_res = 0, borrow_res = 0, busy_res = 0;
    {
        spinlock_interrupt_about_guard g(ino->host.lock);
        ino->tree.pages.for_each([&](uint64_t, chunk& c) {
            ++entries;
            if (c.pin_count != 0) ++pin_res;
            if (c.borrow_count != 0) ++borrow_res;
            if (chunk_is_busy(c)) ++busy_res;
            return true;
        });
    }
    if (rel_rc != 0 || rel_remaining != 0 || entries != 0 ||
        pin_res != 0 || borrow_res != 0 || busy_res != 0) {
        panic_v2(nullptr,
                 "tmpfs_destroy_inode invariant violated: ino=%llu mode=0%o "
                 "nlink=%u i_count=%llu i_flags=0x%x host_ref=%llu dying=%u "
                 "private_files=%llu entries=%llu remaining=%llu rc=%d "
                 "pin=%llu borrow=%llu busy=%llu",
                 static_cast<unsigned long long>(ino->i_ino),
                 static_cast<unsigned>(ino->i_mode),
                 static_cast<unsigned>(ino->i_nlink),
                 static_cast<unsigned long long>(
                     __atomic_load_n(&ino->i_count, __ATOMIC_ACQUIRE)),
                 static_cast<unsigned>(ino->i_flags),
                 static_cast<unsigned long long>(host_refcount_load(&ino->host)),
                 static_cast<unsigned>(ino->host.dying),
                 static_cast<unsigned long long>(ino->i_private_files.size()),
                 static_cast<unsigned long long>(entries),
                 static_cast<unsigned long long>(rel_remaining),
                 rel_rc,
                 static_cast<unsigned long long>(pin_res),
                 static_cast<unsigned long long>(borrow_res),
                 static_cast<unsigned long long>(busy_res));
    }

    /* 计数配对：tmpfs_inode_new 在 s_lock 内 nr_inodes++，这里销毁时回落。
     * 取锁只改计数；s_fs_info 在 vfs_sb_free 之前仍然有效（umount 顺序）。 */
    if (ino->i_sb && ino->i_sb->s_fs_info) {
        tmpfs_sb_info_t* info = ino->i_sb->s_fs_info;
        spinlock_interrupt_about_guard g(ino->i_sb->s_lock);
        if (info->nr_inodes > 0) --info->nr_inodes;
    }

    delete t;   /* ~tmpfs_inode_t 负责 union，operator delete 归还存储 */
}

/* ═════════════════════════════ inode 工厂 ════════════════════════════ */

/* 分配一个已入 inode_hash 的新 inode；mode = S_IF*|perm（不含类型推导）。
 * 成功：*out 带 1 个引用（所有权转交调用者），返回 0；
 * 失败：*out=nullptr，返回 -ENOSPC（超 max_inodes）/ -ENOMEM / -EINVAL。
 *
 * 号源与计数都在 `sb->s_lock` 内改写（单写者、不睡眠）；分配本身在锁外，
 * 避免持自旋锁调 operator new。取号失败不回卷（§3.2：ino 单调不复用）。 */
int tmpfs_inode_new(superblock_t* sb, uint32_t mode, inode_t** out)
{
    if (out) *out = nullptr;
    if (!sb || !sb->s_fs_info || !out) return -static_cast<int>(EINVAL);

    tmpfs_sb_info_t* info = sb->s_fs_info;

    uint64_t ino_no = 0;
    {
        spinlock_interrupt_about_guard g(sb->s_lock);
        if (info->nr_inodes >= info->max_inodes) {
            return -static_cast<int>(ENOSPC);
        }
        ino_no = info->ino_next++;   /* 取出即前进，之后失败也不复用 */
    }

    inode_t* ino = vfs_inode_alloc(sb);
    if (!ino) return -static_cast<int>(ENOMEM);

    const bool is_dir = SPARROW_S_ISDIR(mode);

    ino->i_ino   = ino_no;
    ino->i_mode  = mode;
    ino->i_nlink = is_dir ? 2u : 1u;   /* DIR=2+子目录数；REG/LNK=名字数 */
    ino->i_size  = 0;
    ino->i_op    = tmpfs_inode_ops();
    ino->i_fop   = tmpfs_file_ops();
    ino->i_flags = 0;
    /* 时间戳：M2 不取时钟，显式清零（vfs_inode_alloc 已值初始化，这里写死口径）。 */
    ino->i_atime_s = 0; ino->i_atime_ns = 0;
    ino->i_mtime_s = 0; ino->i_mtime_ns = 0;
    ino->i_ctime_s = 0; ino->i_ctime_ns = 0;

    /* 目录：placement-new u.dir（next_off=3 / nr_entries=0）。 */
    if (is_dir && tmpfs_inode_init_dir(ino) != 0) {
        ino->i_nlink = 0;
        vfs_inode_put(ino);
        return -static_cast<int>(EINVAL);
    }

    inode_hash_add(ino);   /* 只登记身份，不取引用 */

    {
        spinlock_interrupt_about_guard g(sb->s_lock);
        ++info->nr_inodes;
    }

    /* H-2：仅 REG/LNK（确有页缓存）在全部字段设置完成后 publish 树；
     * 目录 / CHR / BLK 不 publish。发布失败按错误路径清理（此时已计数，
     * 正常 vfs_inode_put → try_destroy → destroy_inode 会配平 nr_inodes）。 */
    const uint32_t type = mode & static_cast<uint32_t>(S_IFMT);
    const bool has_page_cache = (type == static_cast<uint32_t>(S_IFREG) ||
                                 type == static_cast<uint32_t>(S_IFLNK));
    /* tmpfs 是 RAM 背衬 → swapout；publish 前定值。 */
    if (has_page_cache) {
        ino->tree.reclaim_policy = CONTENT_RECLAIM_SWAPOUT;
    }
    if (has_page_cache && !vfs_inode_publish(ino)) {
        inode_hash_remove(ino);
        ino->i_nlink = 0;
        vfs_inode_put(ino);
        return -static_cast<int>(ENOMEM);
    }

    *out = ino;
    return 0;
}

/* ══════════════════════════════ 能力表 ═══════════════════════════════ */

/* ── file_ops 的 read / write（M2-2b）──
 * 签名逐字按 vfs_types.h：只收内核 staging 块，不碰用户指针、不推进 f_pos
 * （f_pos 只由 syscall 层推进，M2-3）。偏移取 f_pos 的**快照**：f_lock 取完
 * 即放，不与 host.lock 嵌套（§3.9「读写分层与锁持有」）。
 * 页查找/分配/pin/拷页全部下沉到 tmpfs_pages_*。 */
static int64_t tmpfs_fop_read(file_t* file, void* kbuf, uint64_t len)
{
    if (!file || !file->f_inode) return -EINVAL;

    uint64_t off;
    {
        spinlock_interrupt_about_guard g(file->f_lock);
        off = file->f_pos;
    }
    return tmpfs_pages_read(file->f_inode, off, kbuf, len);
}

static int64_t tmpfs_fop_write(file_t* file, const void* kbuf, uint64_t len)
{
    if (!file || !file->f_inode) return -EINVAL;

    uint64_t off;
    {
        spinlock_interrupt_about_guard g(file->f_lock);
        off = file->f_pos;
    }
    return tmpfs_pages_write(file->f_inode, off, kbuf, len);
}

/* M2-2a 填名字操作五槽；M4-4 补 link；M5-1 补 symlink / readlink；M5-2 补
 * getdents；M6-1 补 fallocate；M6-3 补 mknod（0.2.0 空桩，只建 inode）；
 * stat 仍为空（空 = 不支持，VFS 翻 -EOPNOTSUPP）。truncate 归 M2-2b。表指针恒非空。 */
static const inode_ops g_tmpfs_inode_ops = {
    .lookup    = tmpfs_lookup,
    .create    = tmpfs_create,
    .mkdir     = tmpfs_mkdir,
    .mknod     = tmpfs_mknod,
    .symlink   = tmpfs_symlink,
    .unlink    = tmpfs_unlink,
    .rmdir     = tmpfs_rmdir,
    .rename    = tmpfs_rename,
    .link      = tmpfs_link,
    .readlink  = tmpfs_readlink,
    .truncate  = tmpfs_truncate,
    .fallocate = tmpfs_fallocate,
    .getdents  = tmpfs_getdents,
    .stat      = nullptr,
    .read_kernel = tmpfs_read_kernel,
    .page_miss_alloc = tmpfs_page_miss_alloc,
};

/* M2-2b 填 read / write；lseek / fsync 归 M2-3（syscall 层）。 */
static const file_ops g_tmpfs_file_ops = {
    .read  = tmpfs_fop_read,
    .write = tmpfs_fop_write,
    .lseek = nullptr,
    .fsync = nullptr,
};

const inode_ops* tmpfs_inode_ops()
{
    return &g_tmpfs_inode_ops;
}

const file_ops* tmpfs_file_ops()
{
    return &g_tmpfs_file_ops;
}
