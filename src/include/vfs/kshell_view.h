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

/* 0.2.0.1 的 kshell 根：空 tmpfs，自动挂载。实验默认值，先写死。 */
inline constexpr uint64_t VFS_KSHELL_ROOT_MAX_PAGES  = 4096;  // 16 MiB
inline constexpr uint64_t VFS_KSHELL_ROOT_MAX_INODES = 512;

/* 幂等：已初始化直接 0。
 * 创建 view（refcount=1，kshell 持有）+ vfs_mount_tmpfs(view, "/", opts)。
 * 失败返回 -errno，且全局保持 nullptr（不阻止 kshell 启动）。 */
int vfs_kshell_view_init();

/* 成功返回带 1 个引用的 view（调用者负责 vfs_view_put）；
 * 未初始化或 view->root == nullptr → nullptr。 */
vfs_view_t* vfs_kshell_view_acquire();

/* 调试用，不加引用；未初始化 → nullptr。 */
vfs_view_t* vfs_kshell_view_borrow();

/* 当前 kshell_view 根的上限（来自 boot.cfg 或编译期默认）。
 * 未初始化 / out 为 null → false。 */
bool vfs_kshell_view_limits(uint64_t* max_pages, uint64_t* max_inodes);
