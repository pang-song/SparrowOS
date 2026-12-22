/* ────────────────────────────────────────────────────────────────────────
 * vfs/cwd.cpp — 进程工作目录助手（0.2.0.x，D-1）
 *
 * vfs_chdir = 带「必须是目录」约束的 vfs_path_walk。相对路径的 base 由调用方
 * 传（syscall 层传 `&process::cwd` 的 path_get 快照；nullptr = view 根）。
 *
 * vfs_getcwd = 从 (mnt, dentry) 反向走到 view 根，按「从尾向前」写缓冲：
 *   1) 先量长度（count 个分量 + 每个名字 + 分隔符 + 根 '/' + NUL）；
 *   2) size 不足 → -ERANGE，*out_len 写所需字节数（含 NUL）；
 *   3) 再从尾向前填名字与 '/'，天然得到正向顺序。
 *
 * 跨子挂载：dentry 走到 `mnt->mnt_root` 时，若 `mnt_parent` / `mnt_mountpoint`
 * 都在，就切到父挂载的挂载点继续——挂载点名字在下一轮作为普通分量写入，与
 * namei 的 `..` 语义一致（§3.2）。
 *
 * 并发：本层只读 (mnt, dentry) 与 dentry 名字；调用方必须先 path_get 快照，
 * 保证走链期间引用不归零。`vfs_chdir` 的 walk 持目标 sb 的 `s_vfs_lock(shared)`
 * （与 namespace 写事务串行，防止 d_drop/tmpfs_dir_del 摘链竞态）；本层不取
 * `cwd_lock`。`vfs_path_to_string`/`vfs_getcwd` 的 d_name 反向拼串仍不取
 * `s_vfs_lock`（其调用方持有 path 引用；rename 并发改名的已知竞态留后续）。
 *
 * 错误码：`0 / -errno`；本文件无 klog 输出。
 * ──────────────────────────────────────────────────────────────────────── */

#include <cerrno>
#include "vfs/vfs.h"
#include "vfs/cwd.h"
#include "abi/usercall_abi.h"

/* wheels.asm 提供的 GPR 版 memcpy（同 object.cpp；不链 libc）。 */
extern "C" void* memcpy(void* dst, const void* src, size_t n);

namespace {

inline int vfs_err(int64_t code) { return -static_cast<int>(code); }

/* 防御性上界：正常路径不可能这么深；超过即视为父链成环（损坏）。 */
constexpr uint32_t kMaxSteps = 4096;

struct cwd_cursor {
    vfsmount_t* mnt;
    dentry_t*   dentry;
};

/* 把游标推进到「下一个待输出的分量」或根。
 * 返回 true = 当前 dentry 是一个待输出分量；false = 已到 view 根。
 * 跨挂载（dentry == mnt_root 且 mountpoint 非空）只移动游标，不输出分量。 */
bool cursor_next(cwd_cursor& c)
{
    for (uint32_t i = 0; i < kMaxSteps; ++i) {
        if (c.dentry == c.mnt->mnt_root) {
            if (c.mnt->mnt_parent != nullptr && c.mnt->mnt_mountpoint != nullptr) {
                /* 先取出子挂载的 mnt_mountpoint，再改 c.mnt：顺序反了就会读到
                 * 父挂载自己的 mnt_mountpoint（根挂载为 null），把游标清空。 */
                vfsmount_t* parent = c.mnt->mnt_parent;
                dentry_t*   mp     = c.mnt->mnt_mountpoint;
                c.mnt    = parent;
                c.dentry = mp;
                continue;
            }
            return false;            /* view 根：不输出分量 */
        }
        return true;
    }
    return false;                    /* 上界到达：当作根，长度由调用方另判 */
}

/* 与 open.cpp 的 open_target_sb 同口径：绝对路径/无 base 挂 view 根 sb，
 * 相对路径挂 base 的挂载 sb（单 sb 取锁，不嵌套，无 ABBA）。 */
superblock_t* cwd_target_sb(vfs_view_t* view, const path_t* base,
                            const char* path)
{
    if (path[0] == '/' || base == nullptr) {
        if (!view->root) return nullptr;
        return view->root->mnt_sb;
    }
    if (!base->mnt) return nullptr;
    return base->mnt->mnt_sb;
}

} // namespace

/* ═══════════════════════════════════ chdir ══════════════════════════════ */

int vfs_chdir(vfs_view_t* view, const path_t* base, const char* path, path_t* out)
{
    if (out) {
        out->mnt    = nullptr;
        out->dentry = nullptr;
    }
    if (!view || !path || !out) return vfs_err(EINVAL);

    /* 相对路径的 base 必须属于本 view；否则 cwd 是别的命名空间的东西
     * （进程 view 被换掉 / 调用方传错），按「不存在」处理，防跨 view 走。 */
    if (path[0] != '/' && base != nullptr) {
        if (base->mnt == nullptr || base->dentry == nullptr) return vfs_err(ENOENT);
        if (base->mnt->mnt_view != view) return vfs_err(ENOENT);
    }

    superblock_t* sb = cwd_target_sb(view, base, path);
    if (!sb) return vfs_err(ENOENT);

    /* VFS_WALK_DIRECTORY：终局非目录 → -ENOTDIR；空路径 → -ENOENT；
     * 成功时 *out 已带引用，所有权转交调用者。walk 持 s_vfs_lock(shared)
     * 与 unlink/rmdir/rename 的写事务串行。 */
    krwlock_shared_guard g(sb->s_vfs_lock);
    return vfs_path_walk(view, {base, path}, VFS_WALK_DIRECTORY, out);
}

/* ══════════════════════════════════ getcwd ══════════════════════════════ */

int vfs_path_to_string(const vfs_view_t* view, const path_t& p,
                       vfs_path_buf* out)
{
    if (out == nullptr) return vfs_err(EINVAL);
    out->len = 0;
    char* const buf = out->data;
    const uint64_t size = out->size;

    if (!view || !buf) return vfs_err(EINVAL);
    if (p.mnt == nullptr || p.dentry == nullptr) return vfs_err(ENOENT);
    if (p.mnt->mnt_view != view) return vfs_err(ENOENT);

    /* ── 第一遍：量长度 ──
     * 绝对路径 = "/" + 分量用 '/' 连接。n 个分量时长度 = Σlen + max(n,1)；
     * 加 NUL 即 bytes_needed。 */
    cwd_cursor c{p.mnt, p.dentry};
    uint64_t total = 0;
    uint64_t count = 0;

    for (;;) {
        if (!cursor_next(c)) break;
        if (c.dentry->d_name == nullptr || c.dentry->d_name_len == 0) {
            return vfs_err(EINVAL);
        }
        total += c.dentry->d_name_len;
        ++count;

        c.dentry = c.dentry->d_parent;
        if (c.dentry == nullptr) return vfs_err(ELOOP);
    }

    total += (count == 0) ? 1 : count;
    const uint64_t bytes_needed = total + 1;   /* 含结尾 NUL */

    out->len = bytes_needed;
    if (size < bytes_needed) return vfs_err(ERANGE);

    /* ── 第二遍：从尾向前填 ──
     * 游标从 cwd 向上走，正好是路径的逆序；把每个名字写进 pos 之前，再补
     * 一个 '/'。走完 pos 必须归 0（根 '/' 已由最后一个分量补上）。 */
    c.mnt    = p.mnt;
    c.dentry = p.dentry;
    uint64_t pos = total;
    buf[pos] = '\0';

    for (;;) {
        if (!cursor_next(c)) break;

        const uint64_t len = c.dentry->d_name_len;
        pos -= len;
        memcpy(buf + pos, c.dentry->d_name, len);
        pos -= 1;
        buf[pos] = '/';

        c.dentry = c.dentry->d_parent;
    }

    /* 无分量 = view 根："/" + NUL（pos 仍是 1）。 */
    if (count == 0) {
        buf[0] = '/';
        buf[1] = '\0';
        pos = 0;
    }

    if (pos != 0) return vfs_err(EINVAL);   /* 内部不变量破裂：不是合法路径 */
    return 0;
}

int vfs_getcwd(const vfs_view_t* view, const path_t& cwd,
               vfs_path_buf* out)
{
    return vfs_path_to_string(view, cwd, out);
}
