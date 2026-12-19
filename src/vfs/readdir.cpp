/* ────────────────────────────────────────────────────────────────────────
 * vfs/readdir.cpp — getdents64 的 VFS 语义层（0.2.0 / M5-2）
 *
 * 只做三件事：
 *   1) fd 对象校验：只允许目录 fd（file / f_inode 空 → -EINVAL，
 *      非目录 → -ENOTDIR，后端无 getdents → -EOPNOTSUPP）；
 *   2) 取 `sb->s_vfs_lock` **共享**后调后端（目录变更走写锁，同一把锁
 *      天然把「遍历 vs 改名/删除」串行化）；
 *   3) n > 0 时扫描 staging 里的 `sparrow_linux_dirent64`（按 d_reclen），
 *      取最后一条 d_off，在 `f_lock` 内写 `file->f_pos`。
 *
 * 为什么 f_pos 在本层推进（不归后端）：§3.9「f_pos 只在一个地方推进」。
 * 后端只读快照、只填缓冲；这样「返回给用户的最后一个条目」与「下次从哪里
 * 续读」永远同一个值，短缓冲续读不会错位。
 *
 * 不取 `i_rwsem`：目录数据面由 s_vfs_lock 串行化（§6.2）。
 * 不打印、不分配、不碰用户指针。
 * ──────────────────────────────────────────────────────────────────────── */

#include <cerrno>
#include "vfs/readdir.h"

#include <stddef.h>                    /* offsetof */

#include "vfs/vfs.h"
#include "abi/usercall_abi.h"          /* EINVAL / ENOTDIR / EOPNOTSUPP /
                                        * SPARROW_S_ISDIR / sparrow_linux_dirent64 */
#include "Scheduler/sleep_sync.h"      /* krwlock_shared_guard */
#include "util/lock.h"                 /* spinlock_interrupt_about_guard（f_lock） */

namespace {

inline int vfs_err(int64_t code) { return -static_cast<int>(code); }

/* 扫描 staging 的 dirent 记录，取最后一个 d_off。
 * n 是本层刚拿到的字节数，记录由后端按 d_reclen 连续排布：
 *   · d_reclen == 0 → 记录链损坏，停止扫描（防御；不越界）；
 *   · off + d_reclen 超过 n → 同上（不读半条）。 */
bool last_dirent_off(const void* kbuf, int n, int64_t* out)
{
    const uint8_t* base = static_cast<const uint8_t*>(kbuf);
    int  off  = 0;
    bool seen = false;

    while (off + static_cast<int>(offsetof(sparrow_linux_dirent64, d_name)) <= n) {
        const sparrow_linux_dirent64* de =
            reinterpret_cast<const sparrow_linux_dirent64*>(base + off);
        const uint16_t reclen = de->d_reclen;
        if (reclen == 0 || off + static_cast<int>(reclen) > n) break;

        *out = de->d_off;
        seen = true;
        off += static_cast<int>(reclen);
    }
    return seen;
}

} // namespace

int vfs_getdents(file_t* file, void* kbuf, uint32_t cap)
{
    if (!file || !file->f_inode) return vfs_err(EINVAL);

    inode_t* ino = file->f_inode;
    if (!SPARROW_S_ISDIR(ino->i_mode)) return vfs_err(ENOTDIR);

    const inode_ops* iop = ino->i_op;
    if (!iop || !iop->getdents) return vfs_err(EOPNOTSUPP);

    superblock_t* sb = ino->i_sb;
    if (!sb) return vfs_err(EINVAL);

    /* 目录真相在 s_vfs_lock(shared) 下读取；改名/删除/创建持写锁。 */
    int n;
    {
        krwlock_shared_guard g(sb->s_vfs_lock);
        n = iop->getdents(ino, file, kbuf, cap);
    }
    if (n <= 0) return n;   /* 0 = EOF（f_pos 不动）/ < 0 = -errno 透传 */

    /* 推进 f_pos 到最后一个已交付条目的 d_off（cookie 语义，§5.2）。 */
    int64_t last = 0;
    if (last_dirent_off(kbuf, n, &last)) {
        spinlock_interrupt_about_guard g(file->f_lock);
        file->f_pos = static_cast<uint64_t>(last);
    }
    return n;
}
