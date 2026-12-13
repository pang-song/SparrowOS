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
#include "boot/boot_cfg.h"        /* boot_cfg_view（kernel 侧只读视图） */
#include "boot/boot_cfg_view.h"   /* knob_int（去中心化取值） */

#include "log/printk.h"          /* pr_err / pr_warn / pr_notice */

namespace {

/* kshell 自己的引用：init 成功后恒定 1，内核运行期永不释放。 */
vfs_view_t* g_kshell_view = nullptr;

/* 初始化时解析出的根上限，供 uexec 打印可检索证据（避免 uexec 反查
 * tmpfs 私有 s_fs_info）。 */
uint64_t g_root_max_pages  = VFS_KSHELL_ROOT_MAX_PAGES;
uint64_t g_root_max_inodes = VFS_KSHELL_ROOT_MAX_INODES;

/* 从 boot.cfg 读一个整数旋钮，缺失或非法都回退编译期默认。
 * 非法（键存在但值越界/语法错）额外打一行 WARNING，便于现场定位；
 * 键缺失保持静默（去中心化语义：默认值属于消费点）。 */
uint64_t read_knob(const char* key, uint64_t def, int lo, int hi)
{
    const blob_praser* cfg = boot_cfg_view();
    int v = 0;
    if (knob_int(cfg, key, lo, hi, &v)) return static_cast<uint64_t>(v);

    const char* val = nullptr;
    uint32_t len = 0;
    if (cfg != nullptr && cfg->find(key, &val, &len)) {
        pr_warn("[vfs] kshell_view: %s invalid -> fallback %llu\n",
                key, static_cast<unsigned long long>(def));
    }
    return def;
}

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

    /* 上限来自 boot.cfg（D16）：vfs.kshell.max_pages / max_inodes。
     * 缺失或非法都回退 kshell_view.h 的编译期默认；范围 [1, 1<<20]
     * （页 = 4 KiB，1<<20 页 = 4 GiB，足够 0.2.x；超出按非法处理）。 */
    constexpr int KNOB_HI = 1 << 20;
    tmpfs_mount_opts_t opts{};
    opts.max_pages  = read_knob("vfs.kshell.max_pages",
                                VFS_KSHELL_ROOT_MAX_PAGES, 1, KNOB_HI);
    opts.max_inodes = read_knob("vfs.kshell.max_inodes",
                                VFS_KSHELL_ROOT_MAX_INODES, 1, KNOB_HI);

    vfsmount_t* root = nullptr;
    const int rc = vfs_mount_tmpfs(view, "/", &opts, &root);
    if (rc != 0) {
        /* mount 失败时 view 上不应留下 mount；put 掉我们建的那份引用。 */
        pr_err("[vfs] kshell_view: root tmpfs mount failed rc=%d\n", rc);
        vfs_view_put(view);
        return rc;
    }

    g_kshell_view = view;
    g_root_max_pages  = opts.max_pages;
    g_root_max_inodes = opts.max_inodes;
    pr_notice("[vfs] kshell_view ready id=%u dev=%llu pages=%llu inodes=%llu\n",
              static_cast<unsigned>(view->view_id),
              static_cast<unsigned long long>(view->root->mnt_sb->s_dev),
              static_cast<unsigned long long>(opts.max_pages),
              static_cast<unsigned long long>(opts.max_inodes));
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

bool vfs_kshell_view_limits(uint64_t* max_pages, uint64_t* max_inodes)
{
    if (g_kshell_view == nullptr || max_pages == nullptr || max_inodes == nullptr)
        return false;
    *max_pages  = g_root_max_pages;
    *max_inodes = g_root_max_inodes;
    return true;
}
