#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * vfs/kshell_view.h — kshell 会话级 view：根自动挂载的空 tmpfs（0.2.0.1）
 *
 * 口径（Docs/SparrowOS_user_call/vfs_0.2.0.1_vfs_usercall.md §0.2 / §1 / §4）：
 *   · 0.2.0.1 立 kshell 级 view，`uexec` 把它的引用按引用传给用户进程
 *     （**不深拷贝**，挂载表只有一份）；
 *   · 根在 kshell 启动时自动挂载一个空 tmpfs，不再要求「先 mount 再 uexec」；
 *   · `tmpfs_test` 的私有 view 与它完全隔离（互不影响）。
 *
 * 生命期：初始化成功后全局持 1 个引用（kshell 自己），永远不释放（内核不退场）；
 * 用户进程在收尸时归还自己的引用，refcount 回 1。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

struct vfs_view_t;

/* kshell 根 tmpfs 容量策略（初始化时计算，供 0.2.1 initramfs 溶解接管根）：
 *   initramfs_pages = ceil(initramfs_asset.size / 4096)
 *     （资产是 movable_file_entry_t，`.size` 为字节数；不假设页对齐，
 *      Stage A 是 ramfs_size，Phase B1 起改为真实 file_size）
 *   max_pages = max(initramfs_pages * 3, acclaim_max_pages)
 *   其中 acclaim_max_pages 取 boot.cfg 旋钮 `vfs.kshell.max_pages`
 *   （合法范围 [1, 1<<20]，单位 4 KiB 页；缺失/非法回退
 *     VFS_KSHELL_ACCLAIM_DEFAULT_PAGES = 64 MiB / 4 KiB = 16384 页）。
 *   旋钮是「保底/声张下限」，最终上限永远不低于 initramfs 数据页的 3 倍。
 *   `vfs.kshell.max_inodes` 行为不变（默认 VFS_KSHELL_ROOT_MAX_INODES）。 */
inline constexpr uint64_t VFS_KSHELL_PAGE_SIZE             = 4096;
inline constexpr uint64_t VFS_KSHELL_INITRAMFS_PAGE_FACTOR = 3;
inline constexpr uint64_t VFS_KSHELL_ACCLAIM_DEFAULT_BYTES = 64ull << 20;  // 64 MiB
inline constexpr uint64_t VFS_KSHELL_ACCLAIM_DEFAULT_PAGES =
    VFS_KSHELL_ACCLAIM_DEFAULT_BYTES / VFS_KSHELL_PAGE_SIZE;              // 16384
inline constexpr uint64_t VFS_KSHELL_ROOT_MAX_INODES       = 512;

/* 幂等：已初始化直接 0。
 * 创建 view（refcount=1，kshell 持有）+ vfs_mount_tmpfs(view, "/", opts)，
 * 随后幂等创建 `/stdin.txt`（空、只读）、`/stdout.txt`、`/stderr.txt`（写）。
 * 失败返回 -errno，且全局保持 nullptr（不阻止 kshell 启动）。 */
int vfs_kshell_view_init();

/* 0.2.0.x D-3：三个标准文件是否全部就绪（`/stdin.txt` / `/stdout.txt` /
 * `/stderr.txt` 都建成功）。未初始化 / 任一建失败 → false。
 * uexec 用它决定「收尸后 dump 输出文件」是否值得尝试；process_create
 * 用它区分「view 有但 stdio 缺」的内部错误。 */
bool vfs_kshell_view_stdio_ready();

/* 成功返回带 1 个引用的 view（调用者负责 vfs_view_put）；
 * 未初始化或 view->root == nullptr → nullptr。 */
vfs_view_t* vfs_kshell_view_acquire();

/* 调试用，不加引用；未初始化 → nullptr。 */
vfs_view_t* vfs_kshell_view_borrow();

/* 当前 kshell_view 根的上限（来自 boot.cfg 或编译期默认）。
 * 未初始化 / out 为 null → false。 */
bool vfs_kshell_view_limits(uint64_t* max_pages, uint64_t* max_inodes);
