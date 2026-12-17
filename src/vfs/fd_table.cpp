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

/* fd 是否落在合法编号空间 [VFS_FD_FIRST, VFS_FD_LIMIT)。
 * VFS_FD_LIMIT = 2^31（int 能表达的全部非负值），所以对 `int` 入参实际只挡负值；
 * 保留上限比较是为了「上限一旦收紧，这里自动生效」，不写死成 `fd >= 0`。 */
inline bool fd_in_range(int fd)
{
    return fd >= static_cast<int>(VFS_FD_FIRST) &&
           static_cast<uint32_t>(fd) < VFS_FD_LIMIT;
}

}  // namespace

/* 分配最小空位 fd。
 *
 * 每进程 fd 数暂定无限（设计方 2026-12-14），因此这里**没有表满判定**：
 * 常规路径只会因 rb 节点分配失败返回 -ENOMEM。`-EMFILE` 只剩「编号耗尽
 * 2^31」这一条不可达的理论路径，保留是为了不把「无上限」偷换成「无错误码」。
 *
 * 最小空位靠 rb_map 的中序遍历（键升序）一次扫描得到：第 i 个键不等于 i
 * 时，i 就是最小空位；全是 0..n-1 时下一个空位是 n。O(open_fds) 一次，
 * 暂不引入 next_fd 提示字段——没有测量数据证明这是热点（同 D-d 的口径）。 */
int vfs_fd_alloc(process* p, file_t* file, int* out_fd)
{
    if (p == nullptr || file == nullptr || out_fd == nullptr)
        return fd_errno(EINVAL_V);

    uint32_t fd = VFS_FD_FIRST;
    {
        kmutex_guard g(p->fd_lock);
        for (auto it = p->fds.begin(); it != p->fds.end(); ++it) {
            if (it->key != fd) break;       /* 出现空位：fd 就是最小的那个 */
            ++fd;
            if (fd >= VFS_FD_LIMIT) break;  /* 编号耗尽（理论路径） */
        }
        /* 表空时循环不进；键恰为 0..n-1 时循环走完后 fd = n。 */
        if (fd >= VFS_FD_LIMIT) return fd_errno(EMFILE_V);
        /* 已经确认 fd 空位：失败只可能是节点分配失败 → ENOMEM。 */
        if (!p->fds.insert(fd, file)) return fd_errno(ENOMEM_V);
    }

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

    /* 0.2.2.5 S3：仅在 f_count 完全归 1（本表项是最后引用）时调用可选
     * f_op->release（bdev 回写脏页 + flush）；dup/共享引用未归零不刷盘。
     * 必须在放掉 fd_lock 之后、vfs_file_put 之前调用（file 强引用仍有效，
     * release 可睡眠做块 I/O）；错误作为 close 返回值透传。 */
    int release_ret = 0;
    if (__atomic_load_n(&file->f_count, __ATOMIC_ACQUIRE) == 1u &&
        file->f_op != nullptr && file->f_op->release != nullptr) {
        release_ret = file->f_op->release(file);
    }

    vfs_file_put(file);    /* 出锁 put：可能触达 inode 锁；不做睡眠回写 */
    return release_ret;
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

        /* 收尸路径 best-effort：最后引用先 release（bdev 回写 + flush）；
         * 错误不改变关闭个数（无日志设施，失败仅体现为设备未刷盘）。 */
        if (__atomic_load_n(&file->f_count, __ATOMIC_ACQUIRE) == 1u &&
            file->f_op != nullptr && file->f_op->release != nullptr) {
            (void)file->f_op->release(file);
        }
        vfs_file_put(file);   /* 出锁 put */
        ++closed;
    }
    return closed;
}
