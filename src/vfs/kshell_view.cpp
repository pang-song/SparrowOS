/* ────────────────────────────────────────────────────────────────────────
 * vfs/kshell_view.cpp — kshell 会话级 view 的创建 / 自动挂根 / 取引用（0.2.0.1）
 *
 * 0.2.1 Phase B2 起拆成两个幂等阶段：
 *   · vfs_kshell_view_root_init：vfs_view_create()（含 dcache/inode_hash 双桶）
 *     + vfs_mount_tmpfs(view, "/")，设置 g_kshell_view 与 limits；只建根、
 *     不建标准文件。kernel_start 在 BSP 单线程段早期调用（AP bring-up 前），
 *     B3 的 initramfs 溶解随后写进这棵根；
 *   · vfs_kshell_view_stdio_init：幂等建共享空桩 `/stdin.txt`（D1，
 *     2026-12-18：per-tid stdout/stderr 文件改由 process_create 按 tid
 *     O_CREAT 打开，根下不再预建全局模板）并置 g_stdio_ready；要求 root
 *     已就绪。B3 溶解完成后（或旧 kshell 懒初始化路径）调用；
 *   · vfs_kshell_view_init：两阶段组合入口（兼容旧调用方）；
 *   · vfs_kshell_view_acquire / borrow / stdio_ready / limits：语义不变。
 *
 * 全局指针是**运行期赋值**（不是全局 C++ 构造）。root 初始化前移后，
 * root 阶段在 kernel_start 中单线程运行（资产视图、FPA、堆均已就绪）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <cerrno>
#include "vfs/kshell_view.h"

#include "vfs/view.h"            /* vfs_view_t / vfs_view_create / get / put */
#include "vfs/mount.h"           /* vfsmount_t（view->root 的类型） */
#include "vfs/superblock.h"      /* superblock_t->s_dev */
#include "vfs/open.h"            /* vfs_open（标准文件创建） */
#include "vfs/file.h"            /* file_t / vfs_file_put */
#include "fs/tmpfs/tmpfs.h"     /* vfs_mount_tmpfs / tmpfs_mount_opts_t */
#include "abi/usercall_abi.h"    /* ENOMEM / O_* */
#include "boot/boot_cfg.h"        /* boot_cfg_view（kernel 侧只读视图） */
#include "boot/boot_cfg_view.h"   /* knob_int（去中心化取值） */
#include "boot/asset_view.h"      /* asset_find / asset_view_entry（initramfs 尺寸） */
#include "abi/asset_names.h"      /* asset_names::initramfs */
#include "abi/boot.h"             /* movable_file_entry_t */

#include "log/printk.h"          /* pr_err / pr_warn / pr_notice */

namespace {

/* kshell 自己的引用：init 成功后恒定 1，内核运行期永不释放。 */
vfs_view_t* g_kshell_view = nullptr;

/* 初始化时解析出的根上限，供 run 打印可检索证据（避免反查
 * tmpfs 私有 s_fs_info）。 */
uint64_t g_root_max_pages  = VFS_KSHELL_ACCLAIM_DEFAULT_PAGES;
uint64_t g_root_max_inodes = VFS_KSHELL_ROOT_MAX_INODES;

/* D1（2026-12-18）：共享 stdin 空桩（/stdin.txt）是否已建好（stdout/stderr
 * 改为 per-tid 文件，不再在根下预建）。false 时 wait/logs 不做输出 dump（避免
 * 每跳都刷一行 ENOENT）。 */
bool g_stdio_ready = false;

/* 建一个标准文件（幂等：O_CREAT 不带 O_TRUNC，已存在直接打开）。
 * 成功 0，并把 vfs_open 给的引用立刻放掉（这里只关心名字存在）；
 * 失败返回 -errno 并打一行 WARNING。 */
int ensure_std_file(vfs_view_t* view, const char* path, uint32_t flags)
{
    file_t* f = nullptr;
    const int rc = vfs_open(view, {nullptr, path}, {flags, 0644}, &f);
    if (rc != 0) {
        pr_warn("[vfs] kshell_view: create %s failed rc=%d\n", path, rc);
        return rc;
    }
    vfs_file_put(f);
    return 0;
}

/* 从 boot.cfg 读一个整数旋钮，缺失或非法都回退编译期默认。
 * 非法（键存在但值越界/语法错）额外打一行 WARNING，便于现场定位；
 * 键缺失保持静默（去中心化语义：默认值属于消费点）。 */
struct knob_bounds {
    int lo;
    int hi;
};

uint64_t read_knob(const char* key, uint64_t def, knob_bounds bounds,
                   bool* used_knob = nullptr)
{
    const blob_parser* cfg = boot_cfg_view();
    int v = 0;
    if (knob_int(cfg, key, bounds.lo, bounds.hi, &v)) {
        if (used_knob != nullptr) *used_knob = true;
        return static_cast<uint64_t>(v);
    }

    if (used_knob != nullptr) *used_knob = false;
    const char* val = nullptr;
    uint32_t len = 0;
    if (cfg != nullptr && cfg->find(key, &val, &len)) {
        pr_warn("[vfs] kshell_view: %s invalid -> fallback %llu\n",
                key, static_cast<unsigned long long>(def));
    }
    return def;
}

/* 读 initramfs movable 资产的字节数。
 * boot-only：只在 root_init 首次建根时调用（B4 释放原镜像之前）；root_init
 * 幂等短路后不会再读，B4 release 之后该资产悬垂（dangling after B4 release）。
 * 资产缺失/形状非法 → 返回 false 并打 WARNING，调用方按 0 页处理
 * （最终上限仍由 acclaim 保底，不阻止 kshell 起来）。 */
bool read_initramfs_bytes(uint64_t* out_bytes)
{
    *out_bytes = 0;
    const asset_view_entry* e = asset_find(asset_names::initramfs);
    if (e == nullptr || e->data == nullptr ||
        e->kind != ASSET_KIND_MOVABLE_FILE ||
        e->desc_size != sizeof(movable_file_entry_t)) {
        pr_warn("[vfs] kshell_view: initramfs asset missing/invalid\n");
        return false;
    }
    const movable_file_entry_t file =
        *static_cast<const movable_file_entry_t*>(e->data);
    *out_bytes = file.size;
    return true;
}

/* bytes → 4 KiB 页数，向上取整；溢出饱和到 ~0ull。 */
uint64_t bytes_to_pages_ceil(uint64_t bytes)
{
    const uint64_t pages = bytes / VFS_KSHELL_PAGE_SIZE;
    const uint64_t rem   = bytes % VFS_KSHELL_PAGE_SIZE;
    if (pages == ~0ull && rem != 0) return ~0ull;
    return pages + (rem != 0 ? 1 : 0);
}

/* pages * factor，溢出饱和到 ~0ull。 */
uint64_t pages_mul_sat(uint64_t pages, uint64_t factor)
{
    if (factor == 0) return 0;
    if (pages > ~0ull / factor) return ~0ull;
    return pages * factor;
}

}  // namespace

/* ════════════════════════════════ init ══════════════════════════════════ */

int vfs_kshell_view_root_init()
{
    /* 幂等：重复调用（kernel_start 早期 + kshell 组合入口）直接成功。 */
    if (g_kshell_view != nullptr) return 0;

    vfs_view_t* view = vfs_view_create();
    if (view == nullptr) {
        pr_err("[vfs] kshell_view: vfs_view_create failed\n");
        return -static_cast<int>(ENOMEM);
    }

    /* max_pages 策略：
     *   initramfs_pages = ceil(initramfs 资产字节数 / 4096)
     *   max_pages = max(initramfs_pages * 3, acclaim_max_pages)
     * 其中 acclaim_max_pages = boot.cfg `vfs.kshell.max_pages`（缺失/非法
     * 回退 64 MiB = 16384 页；范围 [1, 1<<20]，超出按非法处理）。
     * `vfs.kshell.max_inodes` 行为不变（缺失/非法回退 512）。 */
    constexpr int KNOB_HI = 1 << 20;
    bool acclaim_from_knob = false;
    const uint64_t acclaim_pages =
        read_knob("vfs.kshell.max_pages", VFS_KSHELL_ACCLAIM_DEFAULT_PAGES,
                  {1, KNOB_HI}, &acclaim_from_knob);

    uint64_t initramfs_bytes = 0;
    (void)read_initramfs_bytes(&initramfs_bytes);
    const uint64_t initramfs_pages = bytes_to_pages_ceil(initramfs_bytes);
    const uint64_t initramfs_budget =
        pages_mul_sat(initramfs_pages, VFS_KSHELL_INITRAMFS_PAGE_FACTOR);

    tmpfs_mount_opts_t opts{};
    opts.max_pages  = initramfs_budget > acclaim_pages
                          ? initramfs_budget : acclaim_pages;
    opts.max_inodes = read_knob("vfs.kshell.max_inodes",
                                VFS_KSHELL_ROOT_MAX_INODES, {1, KNOB_HI});

    pr_notice("[vfs] kshell_view: initramfs bytes=%llu pages=%llu "
              "acclaim_pages=%llu(%s) max_pages=%llu\n",
              static_cast<unsigned long long>(initramfs_bytes),
              static_cast<unsigned long long>(initramfs_pages),
              static_cast<unsigned long long>(acclaim_pages),
              acclaim_from_knob ? "knob" : "default",
              static_cast<unsigned long long>(opts.max_pages));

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
    pr_notice("[vfs] kshell_view root ready id=%u dev=%llu pages=%llu inodes=%llu\n",
              static_cast<unsigned>(view->view_id),
              static_cast<unsigned long long>(view->root->mnt_sb->s_dev),
              static_cast<unsigned long long>(opts.max_pages),
              static_cast<unsigned long long>(opts.max_inodes));
    return 0;
}

int vfs_kshell_view_stdio_init()
{
    /* 幂等：标准文件已全部就绪直接成功。 */
    if (vfs_kshell_view_stdio_ready()) return 0;

    /* root 尚未初始化：无从建标准文件，交给调用方决定语义。 */
    if (g_kshell_view == nullptr || g_kshell_view->root == nullptr) {
        pr_err("[vfs] kshell_view: stdio_init before root_init\n");
        return -static_cast<int>(EINVAL);
    }

    /* ── 标准输入空桩（D1）：只有 `/stdin.txt` 在根下预建 ──
     * 幂等建法（O_CREAT 不带 O_TRUNC）：已存在就只打开再放掉，不抹内容。
     * `/stdout.<tid>.txt` / `/stderr.<tid>.txt` 由 process_create 的
     * install_stdio_fds 按 tid 用 O_CREAT|O_TRUNC 现场建立（tid 唯一不复用）。
     * 失败 → g_stdio_ready=false（wait/logs 的 dump 跳过、process_create 的 fd
     * 安装会失败），但**不阻止 kshell 启动**——VFS 不可用不该连 shell 一起
     * 死掉，错误通过 WARNING + stdio_ready=false 暴露。 */
    const int sret = ensure_std_file(g_kshell_view, "/stdin.txt", O_RDONLY | O_CREAT);
    g_stdio_ready = (sret == 0);

    pr_notice("[vfs] kshell_view stdio %s (stdin.txt)\n",
              g_stdio_ready ? "ready" : "UNAVAILABLE");
    return sret;
}

int vfs_kshell_view_init()
{
    const int rret = vfs_kshell_view_root_init();
    if (rret != 0) return rret;
    /* 旧组合入口语义：stdio 失败只反映在 g_stdio_ready，不让 kshell 起不来。 */
    (void)vfs_kshell_view_stdio_init();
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

bool vfs_kshell_view_stdio_ready()
{
    return g_kshell_view != nullptr && g_stdio_ready;
}

bool vfs_kshell_view_limits(uint64_t* max_pages, uint64_t* max_inodes)
{
    if (g_kshell_view == nullptr || max_pages == nullptr || max_inodes == nullptr)
        return false;
    *max_pages  = g_root_max_pages;
    *max_inodes = g_root_max_inodes;
    return true;
}
