/* ────────────────────────────────────────────────────────────────────────
 * fs/tmpfs/symlink.cpp — tmpfs 符号链接后端（0.2.0，M5-1）
 *
 * 两个 `inode_ops` 回调（签名逐字按 vfs/vfs_types.h / §3.8）：
 *   · `tmpfs_symlink(dir, new_dentry, target, out_inode)` —— 建 LNK inode，
 *     把目标字节写进 `inode.tree`（与普通文件同一页真相，Q9 不做 inline
 *     fast path），再向父目录插入条目；
 *   · `tmpfs_readlink(dentry, buf, bufsiz)` —— 从 `inode.tree` 读回目标，
 *     拷贝 `min(i_size, bufsiz)` 字节，**不追加 NUL**。
 *
 * 目标即内容：`i_size = 目标长度`由 `tmpfs_pages_write` 维护（它是 i_size
 * 的唯一写入点之一），因此读侧不需要另存一份长度或另开字段。
 *
 * 引用纪律（与 namei.cpp 的 create/mkdir 同口径）：
 *   · `tmpfs_inode_new` 成功 → 调用者持 1 个引用；
 *   · `tmpfs_pages_write` 失败 → `i_nlink=0` + `vfs_inode_put`（销毁时
 *     `destroy_inode` 会释放已分配的页，不留半截数据面）；
 *   · `tmpfs_dir_add` 成功 → 目录条目另持 1 个引用；失败同样回滚新 inode。
 *
 * 不打印、不取 `s_vfs_lock`（VFS 事务层持有），不碰 dentry 状态。
 * ──────────────────────────────────────────────────────────────────────── */

#include "fs/tmpfs/tmpfs.h"
#include "fs/tmpfs/tmpfs_inode.h"
#include "fs/tmpfs/tmpfs_dir.h"
#include "fs/tmpfs/tmpfs_pages.h"

#include "vfs/vfs.h"            /* inode_t / dentry_t / vfs_inode_put */
#include "abi/usercall_abi.h"   /* EINVAL_V / ENOTDIR_V / EEXIST_V / ENAMETOOLONG_V */
#include "util/lock.h"          /* spinlock_interrupt_about_guard（i_lock） */

namespace {

/* 名字载体校验：与 namei.cpp 的 tmpfs_name_check 同判据（该函数是 TU 内
 * static，不复用；这里只差一行，独立写比导出内部符号更干净）。 */
int symlink_name_check(inode_t* dir, const char* name, uint16_t name_len)
{
    if (!dir || !dir->i_sb) return -static_cast<int>(EINVAL_V);
    if (!name || name_len == 0) return -static_cast<int>(EINVAL_V);
    if (name_len > dir->i_sb->s_max_name_len) {
        return -static_cast<int>(ENAMETOOLONG_V);
    }
    return 0;
}

} // namespace

/* ════════════════════════════════ symlink ═══════════════════════════════ */

int tmpfs_symlink(inode_t* dir, dentry_t* new_dentry, const char* target,
                  inode_t** out_inode)
{
    if (out_inode) *out_inode = nullptr;
    if (!dir || !new_dentry || !out_inode || !target) {
        return -static_cast<int>(EINVAL_V);
    }
    if (!SPARROW_S_ISDIR(dir->i_mode)) return -static_cast<int>(ENOTDIR_V);

    const char*    name     = new_dentry->d_name;
    const uint16_t name_len = new_dentry->d_name_len;

    int ret = symlink_name_check(dir, name, name_len);
    if (ret != 0) return ret;

    /* 目标长度：VFS 已按 `0 → -ENOENT`、`> VFS_PATH_MAX-1 → -ENAMETOOLONG`
     * 把关；后端再挡一次是防御（直达后端的宿主测试 / 未来调用点）。 */
    uint32_t tlen = 0;
    while (target[tlen] != '\0') ++tlen;
    if (tlen == 0) return -static_cast<int>(EINVAL_V);
    if (tlen > VFS_PATH_MAX - 1) return -static_cast<int>(ENAMETOOLONG_V);

    /* 判重在分配之前：命中就不消耗 ino 号、不建条目。 */
    if (tmpfs_dir_find(dir, name, name_len) != nullptr) {
        return -static_cast<int>(EEXIST_V);
    }

    inode_t* ino = nullptr;
    ret = tmpfs_inode_new(dir->i_sb,
                          static_cast<uint32_t>(S_IFLNK) | 0777u, &ino);
    if (ret != 0) return ret;   /* *out_inode 保持 nullptr */

    /* 目标字节 = 文件内容：写进页树，i_size 由 pages_write 推进。 */
    const int64_t wn = tmpfs_pages_write(ino, 0, target, tlen);
    if (wn < 0 || static_cast<uint32_t>(wn) != tlen) {
        ino->i_nlink = 0;       /* 尚无名字挂着：置 0 后 put 触发销毁 */
        vfs_inode_put(ino);
        return (wn < 0) ? static_cast<int>(wn) : -static_cast<int>(EINVAL_V);
    }

    /* 目录条目接管 target 的一个引用；失败则回滚刚建的 inode（含页）。 */
    ret = tmpfs_dir_add(dir, ino, name, name_len, nullptr);
    if (ret != 0) {
        ino->i_nlink = 0;
        vfs_inode_put(ino);
        return ret;
    }

    *out_inode = ino;   /* 所有权转交 VFS（仍是分配时的那个引用） */
    return 0;
}

/* ═══════════════════════════════ readlink ═══════════════════════════════ */

int tmpfs_readlink(dentry_t* dentry, char* buf, uint32_t bufsiz)
{
    if (!dentry || !dentry->d_inode || !buf) return -static_cast<int>(EINVAL_V);

    inode_t* ino = dentry->d_inode;
    if (!SPARROW_S_ISLNK(ino->i_mode)) return -static_cast<int>(EINVAL_V);
    if (bufsiz == 0) return -static_cast<int>(EINVAL_V);
    /* 返回类型是 int：上限压到 INT_MAX，避免巨大 bufsiz 与短目标比较时溢出。 */
    if (bufsiz > 0x7FFFFFFFu) bufsiz = 0x7FFFFFFFu;

    uint64_t size = 0;
    {
        spinlock_interrupt_about_guard g(ino->i_lock);
        size = ino->i_size;
    }

    uint32_t len = (size < bufsiz) ? static_cast<uint32_t>(size) : bufsiz;
    if (len == 0) return 0;        /* 空目标：成功拷贝 0 字节 */

    const int64_t n = tmpfs_pages_read(ino, 0, buf, len);
    if (n < 0) return static_cast<int>(n);
    return static_cast<int>(n);
}
