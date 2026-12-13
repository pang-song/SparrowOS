/* ────────────────────────────────────────────────────────────────────────
 * vfs/object.cpp — VFS 对象存储与引用计数（M1-1 / 0.2.0）
 *
 * 只做四类对象的分配、引用计数、释放：
 *   superblock_t / inode_t / dentry_t / file_t。
 * 不做 dcache 哈希、inode_hash、view/mount、路径解析、后端 vtable 实现；
 * 那些属于 M1-2 / M1-3 / M2。
 *
 * 分配器：`new T{}` 走全局 operator new（内核 = kemalloc，宿主 = libstdc++）。
 * 一律值初始化 `{}`：先零化、再让成员构造函数跑，指针/侵入节点不会带垃圾；
 * 这不是「清零代替构造」——非平凡成员（spinlock / krwlock / content_tree /
 * ListIntrusive）的构造函数照常执行（宪法 §3.4.1）。
 * 本文件**没有任何 klog 输出**。
 * ──────────────────────────────────────────────────────────────────────── */

#include <new>   /* ::operator new / ::operator delete 声明（内核由 out_surfaces 提供） */

#include "vfs/vfs.h"

#include "util/lock.h"

/* wheels.asm 提供的 GPR-only memcpy（宿主测试链接到 libc 同名符号）。 */
extern "C" void* memcpy(void* dst, const void* src, size_t n);

/* ════════════════════════════ superblock ════════════════════════════ */

superblock_t* vfs_sb_alloc(const super_ops* op, uint64_t magic, uint32_t max_name_len)
{
    superblock_t* sb = new superblock_t{};
    sb->s_op           = op;
    sb->s_magic        = magic;
    sb->s_max_name_len = max_name_len;
    sb->s_dev          = 0;      /* mount 时才分配（全局单调，M1-3） */
    sb->s_flags        = 0;      /* 0.2.0 恒 0 */
    sb->s_mount_count  = 0;
    sb->s_root         = nullptr;
    sb->s_fs_info      = nullptr;
    return sb;
}

void vfs_sb_free(superblock_t* sb)
{
    /* 前置：s_mount_count == 0 且 s_dentries / s_inodes 为空（umount 路径保证）。 */
    if (!sb) return;

    /* s_fs_info 是后端私有存储，VFS 只会在挂载时原样保存；释放归后端。
     * 必须在 delete sb 之前调（钩子可能读 sb->s_fs_info）。 */
    if (sb->s_op && sb->s_op->put_super) sb->s_op->put_super(sb);

    delete sb;
}

/* ══════════════════════════════ inode ══════════════════════════════ */

inode_t* vfs_inode_alloc(superblock_t* sb)
{
    if (!sb || !sb->s_op || !sb->s_op->alloc_inode) return nullptr;

    /* 后端决定真实尺寸（如 tmpfs_inode_t 内嵌 inode_t），返回已构造、已清零的
     * inode。VFS 不 memset、不 new inode_t，只补 VFS 自己那部分字段。 */
    inode_t* ino = sb->s_op->alloc_inode(sb);
    if (!ino) return nullptr;

    ino->i_sb    = sb;
    ino->i_count = 1;      /* 分配即带一个引用 */
    ino->i_nlink = 0;      /* 由后端在建立目录条目时置位 */
    ino->host.klass = VFS_HOST_KLASS_INODE;
    ino->tree.host  = &ino->host;   /* 内联树的非拥有反指 */
    return ino;
}

void vfs_inode_get(inode_t* ino)
{
    if (!ino) return;
    __atomic_add_fetch(&ino->i_count, 1u, __ATOMIC_ACQ_REL);
}

void vfs_inode_put(inode_t* ino)
{
    if (!ino) return;
    if (__atomic_sub_fetch(&ino->i_count, 1u, __ATOMIC_ACQ_REL) != 0) return;
    /* 仍有名字挂着：inode 不销毁（orphan 状态的清理由 unlink 路径驱动）。 */
    if (ino->i_nlink != 0) return;

    /* 销毁前先摘全局身份表（未挂也安全）：避免 destroy_inode 释放后仍留在
     * 桶链上，被 inode_hash_find 捞成悬垂指针。 */
    inode_hash_remove(ino);

    superblock_t* sb = ino->i_sb;
    if (sb && sb->s_op && sb->s_op->destroy_inode) {
        sb->s_op->destroy_inode(ino);   /* 后端：先析构，再释放存储 */
    }
}

/* ═════════════════════════════════ dentry ══════════════════════════ */

dentry_t* vfs_dentry_alloc(superblock_t* sb, dentry_t* parent,
                           const char* name, uint16_t name_len)
{
    if (!sb || !name || name_len == 0) return nullptr;

    dentry_t* d = new dentry_t{};
    d->d_sb          = sb;
    d->d_parent      = parent;
    d->d_inode       = nullptr;   /* NEW 状态：尚未实例化 */
    d->d_flags       = static_cast<uint16_t>(DCACHE_NEW);
    d->d_count       = 1;         /* 调用者持有 */
    d->d_mount_count = 0;
    d->d_hash        = 0;         /* M1-2 入哈希时按 FNV-1a 计算 */
    d->d_name_len    = name_len;

    /* 名字副本归 dentry 自己（缓存层不借用后端内存）。 */
    d->d_name = new char[static_cast<size_t>(name_len) + 1u];
    memcpy(d->d_name, name, name_len);
    d->d_name[name_len] = '\0';

    /* 父是强引用：子持有父，保证路径可回溯。 */
    if (parent) vfs_dentry_get(parent);
    return d;
}

void vfs_dentry_get(dentry_t* d)
{
    if (!d) return;
    spinlock_interrupt_about_guard g(d->d_lock);
    ++d->d_count;
}

void vfs_dentry_free(dentry_t* d)
{
    /* 前置：d_count == 0，且已从哈希 / LRU / sb / 父 d_subdirs / inode 别名链
     * 全部摘下（摘链归 dcache.cpp 的 d_drop / dput / dcache_drain_sb）。
     * 这里只释放名字与对象存储，父引用统一走 dput——归零后由 dput 决定进 LRU
     * 还是释放，禁止在这里裸减 d_count（那会把「进 LRU」的规矩拆成两套）。 */
    if (!d) return;

    dentry_t* parent = d->d_parent;
    d->d_parent = nullptr;        /* 先摘父，避免 free 后仍有回溯路径 */

    delete[] d->d_name;
    d->d_name = nullptr;

    delete d;

    if (parent) dput(parent);
}

/* ══════════════════════════════════ file ═══════════════════════════ */

file_t* vfs_file_alloc(inode_t* inode, uint32_t flags, const file_ops* fop)
{
    if (!inode) return nullptr;   /* f_inode 禁止 null（§3.6） */

    file_t* f = new file_t{};
    f->f_handle  = 0;             /* handle 由 M3 的 handle 表分配 */
    f->f_count   = 1;
    f->f_flags   = flags;
    f->f_pos     = 0;
    f->f_inode   = inode;
    f->f_op      = fop;
    f->f_private = nullptr;

    vfs_inode_get(inode);         /* file 对 inode 的强引用 */
    return f;
}

void vfs_file_get(file_t* f)
{
    if (!f) return;
    __atomic_add_fetch(&f->f_count, 1u, __ATOMIC_ACQ_REL);
}

void vfs_file_put(file_t* f)
{
    if (!f) return;
    if (__atomic_sub_fetch(&f->f_count, 1u, __ATOMIC_ACQ_REL) != 0) return;

    vfs_inode_put(f->f_inode);    /* 先丢 inode 引用，再释放 file 自身 */
    delete f;
}
