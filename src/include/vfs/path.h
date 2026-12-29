#pragma once
#include "abi/base_types.h"

#include <cerrno>

/* ────────────────────────────────────────────────────────────────────────
 * vfs/path.h — path_t：栈上临时路径值（0.2.0，M1-3）
 *
 * `(mount, dentry)` 的组合，不额外存 view：`mnt->mnt_view` 就是它所属的
 * view（调用者保证 view 在自己的生命周期内不被销毁）。
 *
 * 持有时必须对 `mnt` 与 `dentry` **各持一个引用**：`path_get` / `path_put`
 * 成对出现，每个出口都要 put。`path_put` 把句柄清空（mnt/dentry 置 null），
 * 防止同一个 path_t 被重复 put 造成计数错乱。
 *
 * 引用释放细节：
 *   · dentry —— 走 `dput`（归零后按 dcache 规则进 LRU 或释放）；
 *   · mount  —— 只减 `mnt_count`，**归零不释放 mount**：mount 的生命期归
 *     `vfs_umount`，path 永远不是 mount 的最后一个拥有者（view 才是）。
 * ──────────────────────────────────────────────────────────────────────── */

#include "vfs/mount.h"

/* ── 路径长度上限（[冻]，M5-1）──
 *
 * `VFS_PATH_MAX` 是**路径 / 符号链接目标**的最大字节数（不含结尾 NUL）。
 * syscall 层拷用户路径、symlink 目标、readlink 缓冲都按它设界；
 * 解析过程中「链接目标 + 剩余路径」拼接后的总长也受同一上限约束。
 *
 * `VFS_MAXSYMLINKS` 是一次路径解析允许展开的符号链接数上限（Linux = 40）：
 * 展开次数达到上限还要再展开 → `-ELOOP`。 */
inline constexpr u32 VFS_PATH_MAX    = 4096;
inline constexpr u32 VFS_MAXSYMLINKS = 40;

struct path_t {
    struct vfsmount_t* mnt;    /* [冻] */
    struct dentry_t*   dentry; /* [冻] */
};

/* 路径解析入参：base == nullptr = view 根；path 非空 NUL 结尾串。
 * 仅用于本轮参数收敛的公共接口，不迫使既有合规接口改签名。 */
struct vfs_path_at_t {
    const path_t* base;   /* nullptr = view 根 */
    const char*   path;   /* 非空路径串；语义同各 API 原 path 参数 */
};

/* path_get：mnt_count++（view->lock 内）与 d_count++（d_lock 内）各一次，
 * 两把锁先后取、不嵌套。path_put：各 -1（dentry 走 dput）。 */
void path_get(const path_t& p);
void path_put(path_t& p);
