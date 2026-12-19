#pragma once

#include <cerrno>

/* ────────────────────────────────────────────────────────────────────────
 * vfs/namei.h — 路径解析（0.2.0，M2-3a）
 *
 * 两个入口：
 *   · `vfs_path_walk`   从起点（view 根 或 base）解析整条路径，返回 (mnt, dentry)；
 *   · `vfs_path_parent` 解析父目录 + 分离最后一段名字（mkdir/unlink/create 用）。
 *
 * 语义契约（`Docs/vfs/vfs_0_2_0_tmpfs_struct_draft.md`）：
 *   · §3.2 —— view/mount/`..`：绝对路径从 `view->root` 起；`..` 到某个 mount 的
 *     `mnt_root` 时，有 `mnt_parent` 就跨到 `mnt_mountpoint`，否则停在 view 根；
 *   · §3.5 —— dcache 语义：根 dentry 不入哈希；负项只是缓存，不是「不存在」证明；
 *   · §7.1 —— 逐段解析算法；§7.2 —— lookup 未命中时由 VFS 造候选再回填；
 *   · §5.2 —— 尾斜杠 / `O_DIRECTORY` / `O_CREAT` 的终局判定。
 *
 * 0.2.0 的边界：
 *   · **无 cwd**：相对路径的 base 由调用者给；base == nullptr 时按 view 根处理
 *     （0.2.0 没有进程 cwd，见冻结接口注释）；
 *   · **符号链接（M5-1）**：中间段一律展开；最终段按 `VFS_WALK_NOFOLLOW`
 *     决定是否展开（见下方 flag 说明）；展开次数上限 `VFS_MAXSYMLINKS`；
 *   · **不取 `s_vfs_lock`**：锁由调用方（open/namespace）按事务口径持有；
 *   · 不打印、不读用户指针（路径串已由 syscall 层拷进内核）。
 *
 * 错误码口径：`0 / -errno`（`ENOENT/ENOTDIR/ENAMETOOLONG/EINVAL/ELOOP/ENOMEM/
 * EOPNOTSUPP`）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

#include "vfs/path.h"

struct vfs_view_t;

/* ── walk flags ──
 * 只定义「消费者已在用」的位；未用的位不预留（台账纪律：不为以后留死字段）。 */
inline constexpr uint32_t VFS_WALK_DIRECTORY      = 1u << 0; /* 最终必须是目录 */
inline constexpr uint32_t VFS_WALK_ALLOW_NEGATIVE = 1u << 1; /* 允许最后一段是负项 */
inline constexpr uint32_t VFS_WALK_PARENT         = 1u << 3; /* 只解析父目录，最后一段不查 */

/* VFS_WALK_NOFOLLOW（M5-1 语义）：**只作用在最终段**——最后一段是符号链接时
 * 不展开，原样返回 LNK 正项 dentry；中间段的符号链接一律照常展开。
 *
 * 为什么 walk 不直接回 -ELOOP：`vfs_readlink` 也需要「不跟随最终项」，
 * 但它的合法结果是 LNK dentry 而不是错误；若 walk 自己把 NOFOLLOW 翻译成
 * ELOOP，readlink 就得再引入第二个「不跟随」flag，两 flag 语义重叠。
 * 故把 ELOOP 留给消费者：`vfs_open` 拿到 LNK 正项后按 O_NOFOLLOW 回 -ELOOP。
 *
 * 尾斜杠优先于本 flag：`/link/` 是对「目录」的引用，即使带 NOFOLLOW 也按
 * 目录跟随（随后由终局判定回 -ENOTDIR）。 */
inline constexpr uint32_t VFS_WALK_NOFOLLOW       = 1u << 2;

/* 父目录 + 名字分离结果（mkdir/unlink/create 用）。 */
struct vfs_parent_result {
    path_t      parent;    /* 成功带引用（mnt_count/d_count 各 +1） */
    const char* name;      /* 指向 at.path 内部，不拷贝 */
    uint16_t    name_len;
};

/* 成功：0 且 *out 带引用（mnt_count/d_count 各 +1），调用者 path_put。
 * 失败：负 errno（-EINVAL 参数/基不合法 / -ENOENT 无根或不存在 /
 *       -ENOTDIR 中间段非目录 / -ENAMETOOLONG 名字超限 /
 *       -ELOOP 符号链接过多 / -ENOMEM 分配失败 / -EOPNOTSUPP 后端无 lookup
 *       及后端透传）；*out 清空、不持任何引用；不可重试需修正路径。 */
int vfs_path_walk(vfs_view_t* view, const vfs_path_at_t& at, uint32_t flags,
                  path_t* out);

/* 解析父目录 + 分离最后一段名字（mkdir/unlink/create 用）。
 * 成功：0；out->parent 带引用；out->name 指向 at.path 内部（只读，调用者
 *       立即用）；out->name_len = 名字字节数。
 * 失败：负 errno（处理同 vfs_path_walk，另加 at.path 为空/末尾斜杠 →
 *       -EINVAL、父是负项/不存在 → -ENOENT、父非目录 → -ENOTDIR、
 *       名字超长 → -ENAMETOOLONG、out 空 → -EINVAL）；out 清零且不持引用；
 *       不可重试需修正路径。 */
int vfs_path_parent(vfs_view_t* view, const vfs_path_at_t& at,
                    vfs_parent_result* out);
