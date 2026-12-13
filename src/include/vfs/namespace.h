#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * vfs/namespace.h — 命名空间语义层：rename / link（0.2.0，M4-3/M4-4）
 *
 * 本层负责把「两个路径」变成「两个目录 + 两个名字」，在同一把
 * `sb->s_vfs_lock(write)` 内完成校验、后端改名与 dcache 迁移。后端只改
 * 目录真相（tmpfs_dir），dentry 的 d_parent / d_name / 哈希重插由 VFS 的
 * `d_move` 统一完成（§3.8 的 dentry 所有权契约）。
 *
 * 契约来源：Docs/SparrowOS_user_call/vfs_0_2_0_tmpfs_struct_draft.md §5.2
 *
 * 语义（0.2.0）：
 *   · flags 白名单 = 0 | RENAME_NOREPLACE；`RENAME_EXCHANGE` /
 *     `RENAME_WHITEOUT` 等 → -EOPNOTSUPP；
 *   · 最后一段为 "." / ".." → -EINVAL；
 *   · 两个名字的父目录跨 sb → -EXDEV；
 *   · 源必须是已存在的正项；源/目标同 dentry（同父同名）→ 0；
 *   · 目标正项：NOREPLACE → -EEXIST；同一 inode 的硬链接 → 0；
 *     挂载点（parent 侧 d_mount_count > 0）→ -EBUSY（源挂载点同样）；
 *     目录 ↔ 非目录 → -ENOTDIR / -EISDIR；目标目录非空由后端 -ENOTEMPTY；
 *   · 目录改名到自己的后代（含 new_dir == old dentry）→ -EINVAL；
 *   · 后端成功后才 `d_drop(目标 dentry)` + `d_move(源 dentry)`；失败时
 *     dentry 状态不变。
 *
 * 错误码口径：0 / -errno（EINVAL/ENOENT/EEXIST/EXDEV/EBUSY/ENOTDIR/
 * EISDIR/EOPNOTSUPP/ENOMEM），不包 KURD。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

#include "vfs/path.h"

struct vfs_view_t;

/* old_path 相对 old_base、new_path 相对 new_base（base == nullptr = view 根）。
 * 成功 0；失败 -errno。 */
int vfs_rename(vfs_view_t* view, const path_t* old_base, const char* old_path,
               const path_t* new_base, const char* new_path, uint32_t flags);

/* ── 硬链接（M4-4）──
 * old_path 必须是已存在的**非目录正项**；new_path 的最后一段必须不存在。
 * 成功 0；失败 -errno（ENOENT/EEXIST/EPERM/EMLINK/EXDEV/EINVAL/ENOMEM）。
 *
 * 语义（0.2.0）：
 *   · 最后一段为 "." / ".." → -EINVAL；
 *   · 两个名字的父目录跨 sb → -EXDEV（不产生跨文件系统链接）；
 *   · 源不存在 / 路径中间段缺失 → -ENOENT；源是目录 → -EPERM；
 *   · 源的 `i_nlink == UINT32_MAX` → -EMLINK（不占用再一个名字）；
 *   · 目标已存在（含同一 dentry，即 link /f /f）→ -EEXIST；
 *   · 后端成功后才实例化目标 dentry：它接管源 inode 的一个**额外引用**
 *     （目录条目自己那份引用仍由后端持有）；后端失败时负项保持原样。
 * 错误码口径：0 / -errno，不包 KURD。 */
int vfs_link(vfs_view_t* view, const path_t* old_base, const char* old_path,
             const path_t* new_base, const char* new_path);

/* ── 符号链接（M5-1）──
 * 契约来源：结构草案 §5.2「symlink / readlink」、§3.4（目标存页树，Q9）。 */

/* 创建符号链接（path 的最后一段；target 是已拷进内核的 NUL 结尾串）。
 *
 * 语义：
 *   · 目标长度 0 → -ENOENT（Linux 行为）；`> VFS_PATH_MAX - 1` → -ENAMETOOLONG；
 *   · 目标不要求存在（悬空符号链接合法），不做目标可达性校验；
 *   · 名字为 "." / ".." 或路径带尾斜杠 → -EINVAL（同 mkdir）；
 *   · 父必须是已存在的目录；名字已存在 → -EEXIST；
 *   · 后端分配 LNK inode，目标字节写进 `inode.tree`（与普通文件同一页真相，
 *     `i_size` = 目标长度），成功后由 VFS `d_add` 实例化 dentry。
 * 成功 0；失败 -errno（不包 KURD）。 */
int vfs_symlink(vfs_view_t* view, const path_t* base, const char* path,
                const char* target);

/* 读符号链接目标（不跟随最终符号链接）。
 *
 * 语义：
 *   · 最终不是 LNK（含不存在 / 目录 / 普通文件）→ -EINVAL；
 *   · `bufsiz == 0` → -EINVAL；
 *   · 拷贝 `min(i_size, bufsiz)` 字节，**不追加 NUL**；
 *   · 成功返回拷贝字节数（≥ 0），失败 -errno（ENOENT/EINVAL/EOPNOTSUPP）。 */
int vfs_readlink(vfs_view_t* view, const path_t* base, const char* path,
                 char* buf, uint32_t bufsiz);
