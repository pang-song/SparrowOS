#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * vfs/namei.h — 路径解析（0.2.0，M2-3a）
 *
 * 两个入口：
 *   · `vfs_path_walk`   从起点（view 根 或 base）解析整条路径，返回 (mnt, dentry)；
 *   · `vfs_path_parent` 解析父目录 + 分离最后一段名字（mkdir/unlink/create 用）。
 *
 * 语义契约（`Docs/SparrowOS_user_call/vfs_0_2_0_tmpfs_struct_draft.md`）：
 *   · §3.2 —— view/mount/`..`：绝对路径从 `view->root` 起；`..` 到某个 mount 的
 *     `mnt_root` 时，有 `mnt_parent` 就跨到 `mnt_mountpoint`，否则停在 view 根；
 *   · §3.5 —— dcache 语义：根 dentry 不入哈希；负项只是缓存，不是「不存在」证明；
 *   · §7.1 —— 逐段解析算法；§7.2 —— lookup 未命中时由 VFS 造候选再回填；
 *   · §5.2 —— 尾斜杠 / `O_DIRECTORY` / `O_CREAT` 的终局判定。
 *
 * 0.2.0 的边界：
 *   · **无 cwd**：相对路径的 base 由调用者给；base == nullptr 时按 view 根处理
 *     （0.2.0 没有进程 cwd，见冻结接口注释）；
 *   · **无符号链接**：M5 才有；`VFS_WALK_NOFOLLOW` 位先占住，M2 不改变行为；
 *   · **不取 `s_vfs_lock`**：M2 单线程；M2-3b / 后续统一加锁时再补；
 *   · 不打印、不读用户指针（路径串已由 syscall 层拷进内核）。
 *
 * 错误码口径：`0 / -errno`（`ENOENT/ENOTDIR/ENAMETOOLONG/EINVAL/ELOOP/ENOMEM/
 * EOPNOTSUPP`），不包 KURD。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

#include "vfs/path.h"

struct vfs_view_t;

/* ── walk flags ──
 * 只定义「消费者已在用」的位；未用的位不预留（台账纪律：不为以后留死字段）。 */
inline constexpr uint32_t VFS_WALK_DIRECTORY      = 1u << 0; /* 最终必须是目录 */
inline constexpr uint32_t VFS_WALK_ALLOW_NEGATIVE = 1u << 1; /* 允许最后一段是负项 */
inline constexpr uint32_t VFS_WALK_NOFOLLOW       = 1u << 2; /* 预留给 M5 符号链接，M2 无效果 */
inline constexpr uint32_t VFS_WALK_PARENT         = 1u << 3; /* 只解析父目录，最后一段不查 */

/* 成功：*out 带引用（mnt_count/d_count 各 +1），调用者 path_put。 */
int vfs_path_walk(vfs_view_t* view, const path_t* base, const char* path,
                  uint32_t flags, path_t* out);

/* 解析父目录 + 分离最后一段名字（mkdir/unlink/create 用）。
 * 成功：*out_parent 带引用；*out_name 指向 path 内部（只读，调用者立即用）；
 *       *out_len = 名字字节数。path 末尾斜杠 → -EINVAL；path 为空/全斜杠 → -EINVAL。 */
int vfs_path_parent(vfs_view_t* view, const path_t* base, const char* path,
                    path_t* out_parent, const char** out_name,
                    uint16_t* out_len);
