#pragma once

#include <cerrno>

/* ────────────────────────────────────────────────────────────────────────
 * vfs/fd_table.h — 每进程 fd 表（0.2.0.1 立表，0.2.0.x D-3 正规化）
 *
 * 形状：`process::fds` = `rb_map<uint32_t, file_t*>`，键 = fd，值 = `file_t*`。
 * 节点存指针而不是内嵌 file_t，所以两个表项可以共享同一个 file_t（每个表项
 * 各持 1 个 f_count）；0.2.0.1 没有 dup，但结构从一开始就允许共享。
 *
 * **fd 数暂定无限（设计方 2026-12-14）**：不设每进程 fd 上限，只保留
 * 「fd 用 int 传递」这一物理边界（[0, 2^31)），且不因此产生 `-EMFILE` 语义
 * （编号耗尽不可达）。将来的每进程上限由 RLIMIT_NOFILE / 资源记账世代引入，
 * 不在这里加「够用就好」的假上限。
 *
 * **D12 已废止（2026-12-14，D-3）**：0/1/2 不再是 console 特例，而是普通
 * 表项——进程创建时依次装上共享 `/stdin.txt`（只读）、按 tid 命名的
 * `/stdout.<tid>.txt`、`/stderr.<tid>.txt`（写、O_CREAT|O_TRUNC；D1
 * 2026-12-18）。`read(0)` 读到空文件即 0（EOF），
 * `close(1)` 合法。`process::out[2]` 环不再服务用户输出（D-4 清理环代码）。
 *
 * 锁：`process::fd_lock`（`kmutex`，可睡眠，叶锁）。锁内只做树操作 +
 * `vfs_file_get`；`vfs_file_put` 可能触达 inode 锁，必须在锁外调用。
 * 锁序与登记见 Docs/LockDiscipline.md §3.2 / §五。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

struct process;
struct file_t;

inline constexpr uint32_t VFS_FD_FIRST = 0;    // D-3 起 0/1/2 也是普通表项

/* fd 编号空间的物理边界：内核 API 用 `int` 传 fd，所以最大 0x7FFFFFFF。
 * 这是**类型边界**，不是配额——不设每进程 fd 上限（2026-12-14 拍板）。 */
inline constexpr uint32_t VFS_FD_LIMIT = 0x80000000u;   // 合法 fd ∈ [0, 2^31)

/* 分配最小空位 fd（从 0 起）。
 * 成功：0，*out_fd = fd；表项**接管 file 的 1 个引用**（不额外 get）。
 * 失败：-EINVAL（file == nullptr）/ -ENOMEM（该 fd 的 rb 节点分配失败）/ 
 *       -EMFILE（fd 编号耗尽 2^31，不可达的理论路径）；
 *       失败不消费引用、不改表。
 * 每进程 fd 数暂定无限（2026-12-14 拍板），所以正常路径不存在「表满」。 */
int vfs_fd_alloc(process* p, file_t* file, int* out_fd);

/* 查 fd 并取一个**临时引用**（成功 = 0，*out 由调用者 vfs_file_put）。
 * fd 为负 / 超出 int 可表示范围，或表项不存在 → -EBADF。 */
int vfs_fd_get(process* p, int fd, file_t** out);

/* 关闭 fd：摘表项 → 放引用。非法 / 不存在 → -EBADF。 */
int vfs_fd_close(process* p, int fd);

/* 收尸：关闭全部 fd，返回关闭个数。必须把树完全排空
 * （RBTree 没有析构函数，残留节点会泄漏）。 */
uint32_t vfs_fd_close_all(process* p);
