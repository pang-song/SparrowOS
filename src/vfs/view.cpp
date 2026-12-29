/* ────────────────────────────────────────────────────────────────────────
 * vfs/view.cpp — vfs_view_t 生命期（M1-3 / 0.2.0）
 *
 * 只做 view 的创建 / 引用计数 / 销毁：
 *   · view 是挂载表的归属单位，本身不持任何 mount 引用（mounts 链是
 *     **拥有链**：链上有 = view 拥有它；摘链由 vfs_umount 完成）；
 *   · 全局 dcache / inode_hash 是单例缓存（不随 view 复制），create 时
 *     顺手保证它们已初始化（两者幂等）。
 *
 * 分配器：`new vfs_view_t{}` 走全局 operator new（内核 = kemalloc，宿主 =
 * libstdc++）。值初始化后成员的构造函数（ListIntrusive / spinlock）正常
 * 执行，不依赖「清零代替构造」（宪法 §3.4.1）。
 * 本文件**没有任何 klog 输出**，也不取任何锁（除 put 时查 mounts 是否空）。
 * ──────────────────────────────────────────────────────────────────────── */

#include "abi/base_types.h"
#include <new>   /* ::operator new / ::operator delete 声明（内核由 out_surfaces 提供） */

#include "vfs/vfs.h"

namespace {

/* view_id：全局单调，只用于调试/日志；原子自增避免多核下重号。
 * 0 保留（未初始化哨兵），从 1 起发。 */
u32 g_view_id_next = 0;

} // namespace

/* ════════════════════════════════ create ════════════════════════════ */

vfs_view_t* vfs_view_create()
{
    /* 两表幂等：首次调用建 256 桶，之后只返回。必须发生在任何 mount 之前，
     * 否则 d_add / inode_hash_add 会因为 bucket_count==0 而静默丢弃条目。 */
    dcache_init(256);
    inode_hash_init(256);

    vfs_view_t* view = new vfs_view_t{};
    if (!view) return nullptr;

    view->root     = nullptr;
    view->refcount = 1;       /* 创建即带一个引用，调用方拥有 */
    view->flags    = 0;       /* 0.2.0 恒 0 */
    view->view_id  = __atomic_add_fetch(&g_view_id_next, 1u, __ATOMIC_RELAXED);
    return view;
}

/* ════════════════════════════════ get / put ═════════════════════════ */

void vfs_view_get(vfs_view_t* view)
{
    if (!view) return;
    __atomic_add_fetch(&view->refcount, 1u, __ATOMIC_ACQ_REL);
}

void vfs_view_put(vfs_view_t* view)
{
    if (!view) return;

    /* 防下溢：违约路径可能把 refcount 已经放到 0 却因 mounts 非空保留对象，
     * 之后若再 put 一次，直接 return 比 unsigned 回绕成 4G 引用安全。 */
    if (__atomic_load_n(&view->refcount, __ATOMIC_ACQUIRE) == 0) return;
    if (__atomic_sub_fetch(&view->refcount, 1u, __ATOMIC_ACQ_REL) != 0) return;

    /* 归零后先确认 mounts 空：view 拥有 mount，禁止「view 已销毁、mount 还在」。
     * 查链只持 view->lock 做 O(1) 判空，链表节点/root 都不在这里摘。 */
    bool mounts_empty;
    {
        spinlock_interrupt_about_guard g(view->lock);
        mounts_empty = view->mounts.empty();
    }

    if (!mounts_empty) {
        /* 调用方违约：还有 mount 挂在 view 上。这里**保留对象**（不 delete），
         * 因为每个 mount 的 mnt_view 仍指回来，umount 还要用这把锁与这条链。
         * 对象泄漏由测试的计数发现，不能靠 free 把违约变成悬垂指针。 */
        return;
    }

    delete view;
}
