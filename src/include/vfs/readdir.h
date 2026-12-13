#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * vfs/readdir.h — 读目录（getdents64 的 VFS 语义层，0.2.0 / M5-2）
 *
 * 契约：Docs/SparrowOS_user_call/vfs_0_2_0_tmpfs_struct_draft.md
 *   §5.2「getdents64」、§7.4「getdents 遍历」、§3.4（by_off / d_off）、
 *   §6.2（s_vfs_lock 共享 vs 目录变更的写锁）。
 *
 * 分层：
 *   syscall 层        校验用户缓冲、把 kbuf 拷回用户（不在本层）
 *     ↓
 *   vfs_getdents      只允许目录 fd；取 s_vfs_lock(shared) 后调后端；
 *                     成功后把 file->f_pos 推进到最后一个条目的 d_off
 *     ↓
 *   后端 getdents     只填内核 staging 块，不碰用户指针、不写 f_pos
 *
 * 锁：`sb->s_vfs_lock` 取**共享**（目录变更走写锁，天然与遍历互斥）；
 * 不取 `i_rwsem`（目录数据面由 s_vfs_lock 串行化）。
 * `f_pos` 的推进在 `f_lock` 内完成，是叶锁，不与 s_vfs_lock 嵌套释放顺序冲突。
 *
 * 错误码口径：返回写入字节数（≥ 0）/ -errno，不包 KURD。
 *   · file / f_inode 为空 → -EINVAL；非目录 → -ENOTDIR；
 *   · 后端没有 getdents → -EOPNOTSUPP；
 *   · 缓冲不足一个条目 → -EINVAL；已写部分条目后不足 → 返回已写字节；
 *   · EOF（没有更多条目可填）→ 0，且 **不动 f_pos**。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

struct file_t;

/* `kbuf` 是内核 staging（调用者分配并保活整个调用）；不碰用户指针。
 * 成功且 n > 0 时由本层把 `file->f_pos` 推进到最后一个 linux_dirent64 的
 * d_off；后端不写 f_pos。n == 0 时 f_pos 保持不变。 */
int vfs_getdents(file_t* file, void* kbuf, uint32_t cap);
