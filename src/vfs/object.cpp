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
#include "vfs/private_file.h"   /* S2：private_file_src_hooks / i_private_files */

#include "ummu/ummu.h"   /* ummu_content_tree_publish/unpublish */
#include "util/lock.h"
#include "boot/panic_v2.h"   /* vfs_inode_get 同域不变量 fail-fast */

/* wheels.asm 提供的 GPR-only memcpy（宿主测试链接到 libc 同名符号）。 */
extern "C" void* memcpy(void* dst, const void* src, size_t n);

/* ════════════════════════════ superblock ════════════════════════════ */

/* s_dev 全局发号（0.2.2.5 S2 从 mount.cpp 提升为 VFS 公共 hook）：
 * 伪 bdevfs sb 不挂载也需要稳定唯一的 st_dev；与 mount 共用同一单调序列
 * 避免与真实挂载 sb 撞号。0 永不发出。 */
uint64_t vfs_sb_dev_alloc()
{
    static uint64_t next = 0;
    uint64_t dev;
    do {
        dev = __atomic_add_fetch(&next, 1ull, __ATOMIC_RELAXED);
    } while (dev == 0);
    return dev;
}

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
    ino->i_count = 1;      /* 分配即带一个引用（VFS/UMMU 唯一权威计数） */
    ino->i_nlink = 0;      /* 由后端在建立目录条目时置位 */

    /* H-2：inode 作为 content_host 接线。host.window_size **不使用**（D10：
     * inode host 唯一范围权威是 i_size；保持 0，不在 inode 路径读写它）。
     * 9C-IV 根治法：host.refcount 指向 inode 自己的 i_count，VFS 与 UMMU
     * 共用同一计数，最后归零者唯一触发销毁。 */
    ino->host.klass = CONTENT_INODE;
    ino->host.refcount = &ino->i_count;
    ino->host.page_state = page_state_t::user_file;  /* swapin 帧口径（0.2.3 阶段2） */
    ino->host.ops   = vfs_inode_host_ops();
    ino->tree.klass = static_cast<uint8_t>(CONTENT_INODE);
    ino->tree.host  = &ino->host;   /* 内联树的非拥有反指 */
    /* 默认 RAM 背衬（tmpfs）→ swapout；文件背衬（RavenFS / bdev）在各自
     * 创建路径 publish 前显式覆盖为 writeback_drop（策略只在 publish 前写）。 */
    ino->tree.reclaim_policy = CONTENT_RECLAIM_SWAPOUT;
    return ino;
}

bool vfs_inode_try_get(inode_t* ino)
{
    if (!ino) return false;
    spinlock_interrupt_about_guard g(ino->i_lock);
    if ((ino->i_flags & I_FREEING) != 0) return false;
    __atomic_add_fetch(&ino->i_count, 1ull, __ATOMIC_ACQ_REL);
    return true;
}

void vfs_inode_get(inode_t* ino)
{
    if (!ino) return;
    spinlock_interrupt_about_guard g(ino->i_lock);
    if ((ino->i_flags & I_FREEING) != 0) {
        /* 同域调用方已持有效引用，I_FREEING 只可能在引用计数已归零并进入
         * 销毁 gate 后出现；此时再 get = 复活已销毁 inode（UAF 前兆）。
         * 按 inode 销毁公共不变量带诊断 fail-fast。 */
        panic_v2(nullptr,
                 "vfs_inode_get on I_FREEING inode: ino=%llu mode=0%o "
                 "i_count=%llu nlink=%u i_flags=0x%x host_ref=%llu dying=%u",
                 static_cast<unsigned long long>(ino->i_ino),
                 static_cast<unsigned>(ino->i_mode),
                 static_cast<unsigned long long>(
                     __atomic_load_n(&ino->i_count, __ATOMIC_ACQUIRE)),
                 static_cast<unsigned>(ino->i_nlink),
                 static_cast<unsigned>(ino->i_flags),
                 static_cast<unsigned long long>(host_refcount_load(&ino->host)),
                 static_cast<unsigned>(ino->host.dying));
    }
    __atomic_add_fetch(&ino->i_count, 1ull, __ATOMIC_ACQ_REL);
}

/* ── content_tree 发布/摘除（tmpfs 在 tmpfs_inode_new 字段填完后调用）── */
bool vfs_inode_publish(inode_t* ino)
{
    if (!ino) return false;
    return ummu_content_tree_publish(&ino->tree);
}

void vfs_inode_unpublish(inode_t* ino)
{
    if (!ino) return;
    /* 未发布树安全（注册表找不到即返回），故目录/设备 inode 也统一走这里。 */
    ummu_content_tree_unpublish(&ino->tree);
}

/* ── inode 唯一销毁出口（D8）──
 *
 * 锁序：i_lock > host.lock（LockDiscipline §3.2 VFS 行）。只在这两把短锁
 * 内重查销毁条件并置 I_FREEING；出锁后再摘 inode_hash / unpublish tree /
 * destroy_inode（后端析构可能释放页/取 sb 计数锁，不能持 i_lock/host.lock）。
 * release 回调由 ummu 在 host.lock 释放后调用，本函数不反向取 vm.lock，
 * 也不再调任何 host ops。 */
void vfs_inode_try_destroy(inode_t* ino)
{
    if (!ino) return;

    {
        spinlock_interrupt_about_guard g(ino->i_lock);
        if ((ino->i_flags & I_FREEING) != 0) return;
        /* 统一计数：i_count 同时是 host.refcount（指针绑定）。 */
        if (__atomic_load_n(&ino->i_count, __ATOMIC_ACQUIRE) != 0) return;
        if (ino->i_nlink != 0) return;
        /* S2 反指链防御：private_file_t 持源 inode 引用，正常情况下销毁时
         * 链必为空；非空属账目违约（漏摘链），拒绝销毁（不置 I_FREEING、
         * 不摘 hash/unpublish/delete，避免静默漏链或 UAF）。本 TU 无日志
         * 输出，按 pure_mem_release 防御风格静默拒绝并留此注释。 */
        if (!ino->i_private_files.empty()) return;
        {
            spinlock_interrupt_about_guard hg(ino->host.lock);
            /* 根治法不变量：inode host 必须把 refcount 绑到 &i_count。未绑定
             * 或绑错属宿主构造违约，fail-fast 带诊断。 */
            if (ino->host.refcount != &ino->i_count) {
                panic_v2(nullptr,
                         "vfs_inode_try_destroy: inode host.refcount unbound/"
                         "mismatch ino=%llu host_refptr=%p expected=%p",
                         static_cast<unsigned long long>(ino->i_ino),
                         static_cast<const void*>(ino->host.refcount),
                         static_cast<const void*>(&ino->i_count));
            }
            /* host_ref/host_unref 在同一 host.lock 下递增/递减该计数，故这里
             * 二次复核 *refcount==0 后置 dying，封死并发 host_ref 0→1 窗口。 */
            if (__atomic_load_n(ino->host.refcount, __ATOMIC_ACQUIRE) != 0)
                return;
            /* 销毁闸门：此后 host_ref/kswapd 快照拒绝 0→1，封死 unpublish
             * 之前的 INODE/BLOCK 回升窗口。 */
            ino->host.dying = 1;
        }
        ino->i_flags |= I_FREEING;
    }

    /* 销毁前先摘全局身份表（未挂也安全）：避免 destroy_inode 释放后仍留在
     * 桶链上，被 inode_hash_find 捞成悬垂指针。i_lock 已释放，不与
     * g_inode_hash.lock 嵌套（禁止 i_lock → hash.lock 反向边）。 */
    inode_hash_remove(ino);
    vfs_inode_unpublish(ino);

    superblock_t* sb = ino->i_sb;
    if (sb && sb->s_op && sb->s_op->destroy_inode) {
        sb->s_op->destroy_inode(ino);   /* 后端：先析构，再释放存储 */
    }
}

void vfs_inode_put(inode_t* ino)
{
    if (!ino) return;
    if (__atomic_sub_fetch(&ino->i_count, 1ull, __ATOMIC_ACQ_REL) != 0) return;
    /* 统一计数归零：i_nlink / i_private_files 仍可能非零，统一交给唯一
     * 销毁出口判定；若 host.unref 也竞争同一归零，原子减只会让一方看到 0。 */
    vfs_inode_try_destroy(ino);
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
