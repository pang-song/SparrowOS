/* ────────────────────────────────────────────────────────────────────────
 * vfs/kshell_view.cpp — kshell 会话级 view 的创建 / 自动挂根 / 取引用（0.2.0.1）
 *
 * 只做三件事：
 *   · vfs_kshell_view_init：vfs_view_create() + vfs_mount_tmpfs(view, "/")；
 *     refcount=1 归 kshell，永不释放；失败保留 nullptr，不阻止 kshell 启动；
 *   · vfs_kshell_view_acquire：取一个引用交给调用者（uexec / process）；
 *   · vfs_kshell_view_borrow：调试借用，不加引用。
 *
 * 全局指针是**运行期赋值**（不是全局 C++ 构造）：init 由 kshell 懒初始化路径
 * （register_builtin_commands 末尾）调用，此时调度器与堆已就绪。
 * ──────────────────────────────────────────────────────────────────────── */

#include "vfs/kshell_view.h"

#include "vfs/view.h"            /* vfs_view_t / vfs_view_create / get / put */
#include "vfs/mount.h"           /* vfsmount_t（view->root 的类型） */
#include "vfs/superblock.h"      /* superblock_t->s_dev */
#include "fs/tmpfs/tmpfs.h"     /* vfs_mount_tmpfs / tmpfs_mount_opts_t */
#include "abi/usercall_abi.h"    /* ENOMEM_V */

#include "log/printk.h"          /* pr_err */

namespace {

/* kshell 自己的引用：init 成功后恒定 1，内核运行期永不释放。 */
vfs_view_t* g_kshell_view = nullptr;

}  // namespace

/* ════════════════════════════════ init ══════════════════════════════════ */

int vfs_kshell_view_init()
{
    /* 幂等：重复调用（例如 ensure_ready 被再次触发）直接成功。 */
    if (g_kshell_view != nullptr) return 0;

    vfs_view_t* view = vfs_view_create();
    if (view == nullptr) {
        pr_err("[vfs] kshell_view: vfs_view_create failed\n");
        return -static_cast<int>(ENOMEM_V);
    }

    /* 挂载参数值初始化；0 会被 vfs_mount_tmpfs 当 -EINVAL，这里给固定默认。 */
    tmpfs_mount_opts_t opts{};
    opts.max_pages  = VFS_KSHELL_ROOT_MAX_PAGES;
    opts.max_inodes = VFS_KSHELL_ROOT_MAX_INODES;

    vfsmount_t* root = nullptr;
    const int rc = vfs_mount_tmpfs(view, "/", &opts, &root);
    if (rc != 0) {
        /* mount 失败时 view 上不应留下 mount；put 掉我们建的那份引用。 */
        pr_err("[vfs] kshell_view: root tmpfs mount failed rc=%d\n", rc);
        vfs_view_put(view);
        return rc;
    }

    g_kshell_view = view;
    pr_notice("[vfs] kshell_view ready id=%u dev=%llu\n",
              static_cast<unsigned>(view->view_id),
              static_cast<unsigned long long>(view->root->mnt_sb->s_dev));
    return 0;
}

/* ═══════════════════════════════ acquire / borrow ═══════════════════════ */

vfs_view_t* vfs_kshell_view_acquire()
{
    vfs_view_t* view = g_kshell_view;
    if (view == nullptr) return nullptr;
    /* acquire 的契约：返回时 root 非空，调用者可直接解引用 root。 */
    if (view->root == nullptr) return nullptr;

    vfs_view_get(view);
    return view;
}

vfs_view_t* vfs_kshell_view_borrow()
{
    return g_kshell_view;
}
