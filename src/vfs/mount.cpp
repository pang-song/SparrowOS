/* ────────────────────────────────────────────────────────────────────────
 * vfs/mount.cpp — vfs_mount / vfs_umount / vfs_view_find_mount + path_get/put
 *                （M1-3 / 0.2.0）
 *
 * M1 只做**根挂载**：`vfs_mount(view, "/", sb, &mnt)` 把 sb 挂成 view 的 `/`。
 * 子挂载（mountpoint 是普通路径）要等 M2 的路径解析落地后再补，本文件对
 * 非根路径返回 -EOPNOTSUPP。0.2.0 **不建全局根**：空 view 是合法状态，
 * `view->root == nullptr` 时所有路径操作由调用方自己按「no-root」处理。
 *
 * 错误码：VFS 内部统一 `0 / -errno`（不包 KURD），errno 数值取
 * `abi/usercall_abi.h`（Linux x86_64 原值）。
 *
 * 锁：
 *   · `view->lock` 短持有，只做 mounts 链 / root / mnt_count 的读写；
 *   · 本包**不取** `sb->s_vfs_lock`（根挂载无路径解析，无命名空间竞争）；
 *     M2 补子挂载/路径解析时的正式锁序是
 *     `s_vfs_lock(write) → view->lock`，且持 view 锁只做链操作、不睡眠；
 *   · 禁止持 `view->lock` 时 dput / delete（锁序 `view->lock > d_lock`
 *     只在确实需要时嵌套；本文件的 dput 全在锁外）。
 *
 * 本文件**没有任何 klog 输出**。
 * ──────────────────────────────────────────────────────────────────────── */

#include <new>   /* ::operator new / ::operator delete 声明 */

#include "vfs/vfs.h"
#include "abi/usercall_abi.h"   /* EINVAL_V / EBUSY_V / EOPNOTSUPP_V / ENOMEM_V */

namespace {

/* s_dev：全局单调。0 = 未分配（见 superblock.h），发号时跳过 0。
 * M1 单核 mount/umount 串行；decrement 侧从不回流，故只用原子自增。 */
uint64_t g_s_dev_next = 0;

uint64_t alloc_dev()
{
    uint64_t dev;
    do {
        dev = __atomic_add_fetch(&g_s_dev_next, 1ull, __ATOMIC_RELAXED);
    } while (dev == 0);   /* 仅回绕时会发生；仍保持「0 永不发出」 */
    return dev;
}

/* M1 的根挂载判据：nullptr 或恰好 "/"（空串不算——那是「当前目录」语义，
 * 归路径解析）。不用 strcmp：VFS 不链 OS_utils，且这里只比两个字节。 */
bool mountpoint_is_root(const char* mountpoint)
{
    if (!mountpoint) return true;
    return mountpoint[0] == '/' && mountpoint[1] == '\0';
}

} // namespace

/* ════════════════════════════════ mount ═════════════════════════════ */

int vfs_mount(vfs_view_t* view, const char* mountpoint,
              superblock_t* sb, vfsmount_t** out)
{
    if (out) *out = nullptr;
    if (!view || !sb || !sb->s_root) return -static_cast<int>(EINVAL_V);
    if (!mountpoint_is_root(mountpoint)) return -static_cast<int>(EOPNOTSUPP_V);

    /* 快速失败（锁外只是预检，权威判定在下面 view->lock 内重做）。 */
    {
        spinlock_interrupt_about_guard g(view->lock);
        if (view->root != nullptr) return -static_cast<int>(EBUSY_V);
    }

    /* dev 在挂载时分配：stat.st_dev 透传用，同一 sb 多 view 挂载时保持不变。 */
    if (sb->s_dev == 0) sb->s_dev = alloc_dev();

    vfsmount_t* mnt = new vfsmount_t{};
    if (!mnt) return -static_cast<int>(ENOMEM_V);

    mnt->mnt_root       = sb->s_root;
    mnt->mnt_sb         = sb;
    mnt->mnt_view       = view;
    mnt->mnt_parent     = nullptr;   /* 根挂载没有父挂载 */
    mnt->mnt_mountpoint = nullptr;   /* 根挂载没有挂载点 dentry */
    mnt->mnt_count      = 1;         /* view 持有 */
    mnt->mnt_flags      = 0;         /* 0.2.0 恒 0 */

    /* mount 自己那一份根 dentry 引用（与 sb->s_root 的钉引用是两个）。 */
    dget(mnt->mnt_root);
    /* 接管 sb 的一个引用：s_mount_count 归零才销毁 sb。失败路径不消费。 */
    ++sb->s_mount_count;

    bool won = false;
    {
        spinlock_interrupt_about_guard g(view->lock);
        /* 重做 EBUSY 判定：并发 mount 的赢家已经写好了 root。 */
        if (view->root == nullptr && view->mounts.push_back(*mnt)) {
            view->root = mnt;
            won = true;
        }
    }

    if (!won) {
        /* 输掉竞争（或节点异常已 linked）：把预取的引用原样退回。 */
        if (sb->s_mount_count > 0) --sb->s_mount_count;
        dentry_t* root = mnt->mnt_root;
        delete mnt;
        dput(root);
        return -static_cast<int>(EBUSY_V);
    }

    *out = mnt;
    return 0;
}

/* ════════════════════════════════ umount ════════════════════════════ */

int vfs_umount(vfs_view_t* view, vfsmount_t* mnt)
{
    if (!view || !mnt || mnt->mnt_view != view) return -static_cast<int>(EINVAL_V);

    /* 已摘链 = 该 mount 已被 umount 过。注意：成功 umount 会 delete mnt，
     * 调用方**不得复用这个裸指针**（那是 UB）；linked 检查只防御「已摘链但
     * 对象仍活」的过渡态（当前实现不产生该状态），以及误传同 view 的其他
     * 已摘 mount。 */
    if (!mnt->mnt_view_node.linked) return -static_cast<int>(EINVAL_V);

    /* 还有 path / cwd 引用 → 不能卸：先让持有者 path_put。 */
    if (__atomic_load_n(&mnt->mnt_count, __ATOMIC_ACQUIRE) != 1u) {
        return -static_cast<int>(EBUSY_V);
    }

    {
        spinlock_interrupt_about_guard g(view->lock);
        view->mounts.erase(*mnt);
        if (view->root == mnt) view->root = nullptr;
    }

    superblock_t* sb      = mnt->mnt_sb;
    dentry_t*     mnt_root = mnt->mnt_root;
    dentry_t*     sb_root  = sb->s_root;
    if (sb->s_mount_count > 0) --sb->s_mount_count;

    delete mnt;   /* 已摘链、无外部引用 */

    /* 释放顺序是硬约束（§3.2）：**先放根 dentry 的引用，再 drain**。
     * 反过来的话根 dentry 仍有 mnt_root/s_root 引用，dcache_drain_sb 会
     * 把它当「有活动引用」跳过，留下已释放 sb 的 dentry。 */
    dput(mnt_root);
    if (sb->s_mount_count != 0) return 0;   /* 还有别的 mount 引用本 sb */

    /* 最后一个 mount 走了：放 sb 的根钉引用 → 两张全局表清空本 sb 的条目
     * → 释放 sb（vfs_sb_free 前置条件由上面两步保证）。 */
    if (sb_root) dput(sb_root);
    dcache_drain_sb(sb);
    inode_hash_drain_sb(sb);
    vfs_sb_free(sb);
    return 0;
}

/* ═════════════════════════════ find_mount ═══════════════════════════ */

vfsmount_t* vfs_view_find_mount(vfs_view_t* view, dentry_t* mountpoint)
{
    if (!view) return nullptr;

    spinlock_interrupt_about_guard g(view->lock);
    for (vfsmount_t* m = view->mounts.front(); m; m = view->mounts.next_of(*m)) {
        if (m->mnt_mountpoint == mountpoint) return m;   /* 命中不取引用 */
    }
    return nullptr;
}

/* ════════════════════════════════ path ══════════════════════════════ */

void path_get(const path_t& p)
{
    vfsmount_t* mnt = p.mnt;
    if (mnt) {
        /* mnt_count 归 view->lock 的口径（LockDiscipline 登记）；mnt_view 为
         * null 只可能是「未挂载的临时 mount」，直接原子加。 */
        if (mnt->mnt_view) {
            spinlock_interrupt_about_guard g(mnt->mnt_view->lock);
            __atomic_add_fetch(&mnt->mnt_count, 1u, __ATOMIC_ACQ_REL);
        } else {
            __atomic_add_fetch(&mnt->mnt_count, 1u, __ATOMIC_ACQ_REL);
        }
    }

    /* dentry 引用在 mnt 之后单独取（d_lock 是内层锁，不嵌套外层）。 */
    if (p.dentry) dget(p.dentry);
}

void path_put(path_t& p)
{
    vfsmount_t* mnt = p.mnt;
    dentry_t*   d   = p.dentry;

    /* 句柄先清空：同一个 path_t 重复 put 会立刻变成空操作，而不是多减一次。 */
    p.mnt    = nullptr;
    p.dentry = nullptr;

    if (mnt) {
        if (mnt->mnt_view) {
            spinlock_interrupt_about_guard g(mnt->mnt_view->lock);
            if (mnt->mnt_count > 0) __atomic_sub_fetch(&mnt->mnt_count, 1u, __ATOMIC_ACQ_REL);
        } else if (mnt->mnt_count > 0) {
            __atomic_sub_fetch(&mnt->mnt_count, 1u, __ATOMIC_ACQ_REL);
        }
        /* 归零不释放 mount：生命期归 vfs_umount（正常路径不会到 0，
         * 真到 0 也只保持 0，不在这里 delete）。 */
    }

    if (d) dput(d);   /* 锁外释放：dput 可能级联 free / 进 LRU */
}
