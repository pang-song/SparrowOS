/* ────────────────────────────────────────────────────────────────────────
 * vfs/mount.cpp — vfs_mount / vfs_umount / vfs_view_find_mount + path_get/put
 *                （M1-3 / 0.2.0）
 *
 * 两种挂载形态（M2-4a 起）：
 *   · 根挂载：`mountpoint == nullptr || "/"`，把 sb 挂成 view 的 `/`；
 *   · 子挂载：其它绝对路径，先在本 view 内解析出挂载点 dentry，再建 mount
 *     插进 `view->mounts`（`mnt_parent` / `mnt_mountpoint` 记录父挂载与挂载点）。
 * 非绝对路径（首字节不是 `/`）→ -EINVAL：0.2.0 没有 cwd，挂载点只能写全路径。
 * 0.2.0 **不建全局根**：空 view 是合法状态，`view->root == nullptr` 时所有路径
 * 操作由调用方自己按「no-root」处理。
 *
 * 错误码：VFS 内部统一 `0 / -errno`（不包 KURD），errno 数值取
 * `abi/usercall_abi.h`（Linux x86_64 原值）。
 *
 * 锁：
 *   · 根挂载只取 `view->lock`（短持有，只做 mounts 链 / root 的读写）；
 *   · 子挂载的正式锁序是 `sb_mount->s_vfs_lock(write) → view->lock`：
 *     `s_vfs_lock` 覆盖「解析挂载点 + 建 mount + 插链」，持 view 锁只做链
 *     操作、不睡眠；
 *   · 禁止持 `view->lock` 时 dput / delete（锁序 `view->lock > d_lock`
 *     只在确实需要时嵌套）；`d_mount_count` 的增减只进 `d_lock`，`path_put` /
 *     `dput` 全在锁外。
 *
 * 本文件**没有任何 klog 输出**。
 * ──────────────────────────────────────────────────────────────────────── */

#include <new>   /* ::operator new / ::operator delete 声明 */

#include "vfs/vfs.h"
#include "abi/usercall_abi.h"   /* EINVAL_V / EBUSY_V / ENOENT_V / ENOMEM_V */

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

/* 根挂载判据：nullptr 或恰好 "/"（空串不算——那是「当前目录」语义，
 * 归路径解析）。不用 strcmp：VFS 不链 OS_utils，且这里只比两个字节。 */
bool mountpoint_is_root(const char* mountpoint)
{
    if (!mountpoint) return true;
    return mountpoint[0] == '/' && mountpoint[1] == '\0';
}

} // namespace

/* ════════════════════════════════ mount ═════════════════════════════ */

namespace {

/* 挂载点是否已被本 view 占用（§6.1 I17：按 view 判，不看全局 dentry 标志）。
 *
 * 路径解析会**跨过**已有子挂载，所以「已挂载点」有两种命中形态：
 *   1) 直接命中：路径最后一段还没被挂过 → `p.dentry` 就是挂载点 dentry，
 *      `vfs_view_find_mount` 直接查到（也是并发插链的防御性复查）；
 *   2) 跨挂载后命中：路径最后一段已经是挂载点 → walk 已切进那个子挂载，
 *      `p` 落在该挂载的根上（`p.mnt != view->root && p.dentry == mnt_root`）。
 *      此时再挂就是「覆盖挂载」，0.2.0 按 -EBUSY 拒绝。 */
bool mountpoint_occupied(vfs_view_t* view, const path_t& p)
{
    if (vfs_view_find_mount(view, p.dentry) != nullptr) return true;
    return p.mnt != view->root && p.dentry != nullptr &&
           p.dentry == p.mnt->mnt_root;
}

/* 子挂载：mountpoint 必须是绝对路径，在 view 内解析成目录 dentry 后建 mount。
 *
 * 锁序（§6.2）：`sb_mount->s_vfs_lock(write) → view->lock`。`s_vfs_lock` 覆盖
 * 「解析 + 建 mount + 插链」整段：挂载点解析与插链必须是同一个临界区，否则
 * 两个并发 mount 会各自看到「还不是挂载点」而挂到同一 dentry。
 * `path_put` / `dput` / delete 都在锁外（失败回滚也放锁外）。 */
int mount_subtree(vfs_view_t* view, const char* mountpoint, superblock_t* sb,
                  vfsmount_t** out)
{
    /* 绝对路径的起点 sb = view 根挂载的 sb。没有根就没有可解析的命名空间，
     * 与 vfs_path_walk 的 no-root 口径一致（-ENOENT）。 */
    if (view->root == nullptr) return -static_cast<int>(ENOENT_V);
    superblock_t* sb_mount = view->root->mnt_sb;

    /* dev 在挂载时分配：stat.st_dev 透传用，同一 sb 多 view 挂载时保持不变。 */
    if (sb->s_dev == 0) sb->s_dev = alloc_dev();

    path_t      p{};
    vfsmount_t* mnt = nullptr;
    int         ret = 0;

    {
        krwlock_unique_guard g(sb_mount->s_vfs_lock);

        /* 挂载点必须已存在且是目录（ENOENT / ENOTDIR 由 walk 给出）。
         * `VFS_WALK_DIRECTORY` 同时拦住「挂到普通文件上」。 */
        ret = vfs_path_walk(view, nullptr, mountpoint, VFS_WALK_DIRECTORY, &p);
        if (ret != 0) return ret;      /* walk 失败时 p 已被清空，无引用 */

        /* 已经是本 view 的挂载点 → EBUSY（挂载点按 view 判，§6.1 I17）。
         * 根挂载的 mnt_mountpoint 为 null，天然不会误命中。 */
        if (mountpoint_occupied(view, p)) {
            ret = -static_cast<int>(EBUSY_V);
        } else {
            mnt = new vfsmount_t{};
            if (!mnt) {
                ret = -static_cast<int>(ENOMEM_V);
            } else {
                mnt->mnt_root       = sb->s_root;
                mnt->mnt_sb         = sb;
                mnt->mnt_view       = view;
                mnt->mnt_parent     = p.mnt;        /* 挂载点所在的父挂载 */
                mnt->mnt_mountpoint = p.dentry;     /* 父挂载里的挂载点 */
                mnt->mnt_count      = 1;            /* view 持有 */
                mnt->mnt_flags      = 0;            /* 0.2.0 恒 0 */

                /* 两处独立引用：mount 的根 dentry + mount 的挂载点 dentry。
                 * 挂载点多持一个引用（dget）才不会被 dcache 回收（§6.1 I11），
                 * 因此 d_mount_count 与 d_count 必须同增同减。 */
                dget(mnt->mnt_root);
                dget(mnt->mnt_mountpoint);
                ++sb->s_mount_count;
                {
                    spinlock_interrupt_about_guard dg(p.dentry->d_lock);
                    ++p.dentry->d_mount_count;
                }

                bool linked = false;
                {
                    spinlock_interrupt_about_guard vg(view->lock);
                    linked = view->mounts.push_back(*mnt);
                }
                /* 不改 view->root：子挂载只扩大 mounts 表。 */
                if (!linked) ret = -static_cast<int>(EBUSY_V);
            }
        }
    }   /* 放 s_vfs_lock：回滚/释放全在锁外 */

    if (ret == 0) {
        path_put(p);       /* 走完的 path 引用归调用者语义：这里用完即还 */
        *out = mnt;
        return 0;
    }

    /* ── 失败回滚：按「与构造相反的顺序」退回已建立的挂载关系 ── */
    if (mnt) {
        /* 走到这里说明 push_back 失败，mnt 未入链：退 sb / 挂载点计数与引用。
         * 挂载点计数与 sb 计数都是「确实增过才减」，避免下溢。 */
        if (mnt->mnt_mountpoint) {
            {
                spinlock_interrupt_about_guard dg(mnt->mnt_mountpoint->d_lock);
                if (mnt->mnt_mountpoint->d_mount_count > 0) {
                    --mnt->mnt_mountpoint->d_mount_count;
                }
            }
            dput(mnt->mnt_mountpoint);
            mnt->mnt_mountpoint = nullptr;
        }
        if (sb->s_mount_count > 0) --sb->s_mount_count;
        dentry_t* root = mnt->mnt_root;
        mnt->mnt_root = nullptr;
        delete mnt;
        if (root) dput(root);
    }
    path_put(p);           /* walk 成功时才持有引用；失败时是空操作 */
    return ret;
}

} // namespace

int vfs_mount(vfs_view_t* view, const char* mountpoint,
              superblock_t* sb, vfsmount_t** out)
{
    if (out) *out = nullptr;
    if (!view || !sb || !sb->s_root) return -static_cast<int>(EINVAL_V);

    /* 非根挂载点：只认绝对路径（0.2.0 无 cwd，相对路径没有解析起点）。 */
    if (!mountpoint_is_root(mountpoint)) {
        if (mountpoint[0] != '/') return -static_cast<int>(EINVAL_V);
        return mount_subtree(view, mountpoint, sb, out);
    }

    /* ── 根挂载（行为与 M1-3 一致）── */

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
        /* 根挂载只有最后一个才允许卸（§5.2 / §6.3）：还有子挂载时先卸子。 */
        if (view->root == mnt && view->mounts.size() > 1) {
            return -static_cast<int>(EBUSY_V);
        }
        view->mounts.erase(*mnt);
        if (view->root == mnt) view->root = nullptr;
    }

    superblock_t* sb      = mnt->mnt_sb;
    dentry_t*     mnt_root = mnt->mnt_root;
    dentry_t*     mnt_mp   = mnt->mnt_mountpoint;   /* 子挂载非空，根挂载为 null */
    dentry_t*     sb_root  = sb->s_root;
    if (sb->s_mount_count > 0) --sb->s_mount_count;

    delete mnt;   /* 已摘链、无外部引用 */

    /* 释放顺序是硬约束（§3.2）：**先放根 dentry 的引用，再 drain**。
     * 反过来的话根 dentry 仍有 mnt_root/s_root 引用，dcache_drain_sb 会
     * 把它当「有活动引用」跳过，留下已释放 sb 的 dentry。 */
    dput(mnt_root);

    /* 子挂载：挂载点 dentry 在父挂载的 sb 里，与 mnt_root 分属不同 sb。
     * `d_mount_count` 是「跨 view 的挂载点数」，只有确实减了本 view 的挂载
     * 关系才减；守护 >0 避免与上层释放顺序错位时下溢。计数在 d_lock 内改，
     * dput 在锁外（可能级联回收 / 进 LRU）。 */
    if (mnt_mp) {
        {
            spinlock_interrupt_about_guard dg(mnt_mp->d_lock);
            if (mnt_mp->d_mount_count > 0) --mnt_mp->d_mount_count;
        }
        dput(mnt_mp);
    }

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
