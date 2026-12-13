#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * vfs/fd_table.h — 每进程 fd 表（0.2.0.1，D11/D12）
 *
 * 形状：`process::fds` = `rb_map<uint32_t, file_t*>`，键 = fd（>=3），
 * 值 = `file_t*`。节点存指针而不是内嵌 file_t，所以两个表项可以共享同一个
 * file_t（每个表项各持 1 个 f_count）；0.2.0.1 没有 dup，但结构从一开始
 * 就允许共享。
 *
 * fd 0/1/2 不在这张表里：1/2 仍走 `process::out[2]` 环（D12），本版
 * `read(0)` / `close(1|2)` 一律 -EBADF。
 *
 * 锁：`process::fd_lock`（`kmutex`，可睡眠，叶锁）。锁内只做树操作 +
 * `vfs_file_get`；`vfs_file_put` 可能触达 inode 锁，必须在锁外调用。
 * 锁序与登记见 Docs/LockDiscipline.md §3.2 / §五。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

struct process;
struct file_t;

inline constexpr uint32_t VFS_FD_FIRST = 3;    // 0/1/2 保留给 console
inline constexpr uint32_t VFS_FD_MAX   = 256;  // 合法 fd 范围 [3, 256)

/* 分配最小空位 fd（>=3）。
 * 成功：0，*out_fd = fd；表项**接管 file 的 1 个引用**（不额外 get）。
 * 失败：-EINVAL（file == nullptr）/ -EMFILE（无空位）/ -ENOMEM（该 fd 的 rb 节点分配失败）；
 *       失败不消费引用、不改表。 */
int vfs_fd_alloc(process* p, file_t* file, int* out_fd);

/* 查 fd 并取一个**临时引用**（成功 = 0，*out 由调用者 vfs_file_put）。
 * fd < 3 或表项不存在 → -EBADF。 */
int vfs_fd_get(process* p, int fd, file_t** out);

/* 关闭 fd：摘表项 → 放引用。fd < 3 / 不存在 → -EBADF。 */
int vfs_fd_close(process* p, int fd);

/* 收尸：关闭全部 fd，返回关闭个数。必须把树完全排空
 * （RBTree 没有析构函数，残留节点会泄漏）。 */
uint32_t vfs_fd_close_all(process* p);
