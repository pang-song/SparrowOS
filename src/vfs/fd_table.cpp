/* ────────────────────────────────────────────────────────────────────────
 * vfs/fd_table.cpp — 每进程 fd 红黑树（0.2.0.1，M3-1；0.2.0.x D-3 正规化）
 *
 * 表形与语义见 src/include/vfs/fd_table.h；这里只记录实现侧的三条边界：
 *
 * 1) 锁范围：`process::fd_lock`（kmutex，可睡眠，叶锁）内只做
 *    find / contains / insert / remove 与 `vfs_file_get`。任何
 *    `vfs_file_put`（可能归零 file → 丢 inode 引用 → 触达 i_lock /
 *    destroy_inode）都在**出锁之后**做，避免睡眠叶锁与 inode 锁嵌套。
 *
 * 2) 引用所有权：alloc 成功时表项**接管调用方手里的那 1 个引用**（不额外
 *    get）；失败路径不消费引用、不改表。get 额外取一个临时引用，由调用方
 *    put 归还。close / close_all 摘表后放掉表项自己的那一份。
 *
 * 3) 失败归类：先 contains 再 insert，所以 insert 返回 false 只可能是
 *    rb 节点分配失败 → -ENOMEM（不是 key 已存在）。
 * ──────────────────────────────────────────────────────────────────────── */

#include "vfs/fd_table.h"

#include "Scheduler/process.h"
#include "vfs/file.h"

#include "abi/usercall_abi.h"   /* EINVAL_V / EBADF_V / EMFILE_V / ENOMEM_V */

namespace {

inline int fd_errno(int64_t e) { return -static_cast<int>(e); }

/* fd 是否落在用户可见的合法范围 [VFS_FD_FIRST, VFS_FD_MAX)。
 * D-3 起 FIRST = 0，所以这里只挡负值与 >= 256 的巨值。 */
inline bool fd_in_range(int fd)
{
    return fd >= static_cast<int>(VFS_FD_FIRST) &&
           static_cast<uint32_t>(fd) < VFS_FD_MAX;
}

}  // namespace

int vfs_fd_alloc(process* p, file_t* file, int* out_fd)
{
    if (p == nullptr || file == nullptr || out_fd == nullptr)
        return fd_errno(EINVAL_V);

    uint32_t fd = VFS_FD_FIRST;
    {
        kmutex_guard g(p->fd_lock);
        for (; fd < VFS_FD_MAX; ++fd) {
            if (p->fds.contains(fd)) continue;
            /* 已经 contains 过：失败只可能是节点分配失败（/EMFILE 之前先判满）。 */
            if (!p->fds.insert(fd, file)) return fd_errno(ENOMEM_V);
            break;
        }
    }

    if (fd >= VFS_FD_MAX) return fd_errno(EMFILE_V);

    *out_fd = static_cast<int>(fd);
    return 0;
}

int vfs_fd_get(process* p, int fd, file_t** out)
{
    if (p == nullptr || out == nullptr) return fd_errno(EINVAL_V);
    if (!fd_in_range(fd)) return fd_errno(EBADF_V);

    kmutex_guard g(p->fd_lock);
    file_t** slot = p->fds.find(static_cast<uint32_t>(fd));
    if (slot == nullptr || *slot == nullptr) return fd_errno(EBADF_V);

    vfs_file_get(*slot);   /* 锁内只取引用，不 put、不做 I/O */
    *out = *slot;
    return 0;
}

int vfs_fd_close(process* p, int fd)
{
    if (p == nullptr) return fd_errno(EINVAL_V);
    if (!fd_in_range(fd)) return fd_errno(EBADF_V);

    file_t* file = nullptr;
    {
        kmutex_guard g(p->fd_lock);
        file_t** slot = p->fds.find(static_cast<uint32_t>(fd));
        if (slot == nullptr || *slot == nullptr) return fd_errno(EBADF_V);

        file = *slot;
        if (!p->fds.remove(static_cast<uint32_t>(fd))) return fd_errno(EBADF_V);
    }

    vfs_file_put(file);    /* 出锁 put：可能触达 inode 锁 */
    return 0;
}

uint32_t vfs_fd_close_all(process* p)
{
    if (p == nullptr) return 0;

    uint32_t closed = 0;
    for (;;) {
        file_t* file = nullptr;
        {
            kmutex_guard g(p->fd_lock);
            auto it = p->fds.begin();
            if (it == p->fds.end()) break;

            const uint32_t fd = it->key;
            file = it->value;
            /* 树必须被完全排空：RBTree 没有析构函数，残留节点 = 泄漏。 */
            if (!p->fds.remove(fd)) break;
        }

        vfs_file_put(file);   /* 出锁 put */
        ++closed;
    }
    return closed;
}
