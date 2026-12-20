/* ════════════════════════════════════════════════════════════════════════
 * user/usys_vfs.cpp — 路径 / 命名空间 / fd 文件类系统调用业务体
 *
 * 从 syscall.cpp 拆出：VFS 系统调用适配层（用户指针拷贝、路径解析、fd 表
 * 与 VFS 调用），不含入口/分发表/其他域。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>
#include <cerrno>

#include "abi/usercall_abi.h"
#include "arch/x86_64/abi/pt_regs.h"
#include "log/printk.h"
#include "util/lock.h"
#include "Scheduler/task.h"
#include "Scheduler/process.h"
#include "memory/AddresSpace.h"
#include "user/user_mem.h"
#include "user/msync_validate.h"
#include "user/usys_ops.h"
#include "vfs/fd_table.h"
#include "vfs/file.h"
#include "vfs/inode.h"
#include "vfs/open.h"
#include "vfs/writeback.h"
#include "fs/bdev/bdev.h"
#include "vfs/readdir.h"
#include "vfs/cwd.h"
#include "vfs/namespace.h"
#include "Scheduler/sleep_sync.h"

namespace usys_vfs {

constexpr uint64_t PAGE_MASK_4K = 0xfffull;

/* ════════════════════════════════════════════════════════════════════════
 * 0.2.0.1 VFS 接线（M3-3）：openat / read / close / lseek / fstat
 *                          + write 全 fd 走 VFS（0.2.0.x D-3 起）
 *
 * 契约：Docs/vfs/vfs_0.2.0.1_vfs_usercall.md §3（语义与错误码）、
 *       §2（fd 表）、§6（明确不做）；WBS M3-3 / §13 D-3。
 *
 * 三条共同边界：
 *   · **fd 全走 VFS 表**（D-3 起 D12 废止；fd 数暂定无限，2026-12-14）：
 *     0/1/2 是进程创建时装上的普通 tmpfs 文件，`read(0)` 读到 EOF 返回 0、
 *     `close(1)` 合法，编号非法或表项不存在 → -EBADF。
 *   · **没有 view 就没有路径**：`p->view == nullptr` 时 openat → -ENOENT，
 *     不偷偷落到某个 default view（Q16 口径）。
 *   · **用户指针只经 user_mem**：坏页 / 非驻留 / 不可写 → -EFAULT，绝不在
 *     内核里替用户触发缺页（内核态 #PF 会 panic）。
 *
 * 为什么这些调用必须是 class 1 SHADOW（不能像 mmap 那样走 IF=0 直通）：
 * VFS 路径会拿 `kmutex`（fd_lock）、`krwlock`、`i_rwsem`，IF=0 下睡眠非法。
 * 它们只在 `user_syscall_shadow_main`（priv_stack、IF=1）里执行；
 * 统一入口按 class 表分流，class 1 一律切影子，没有 IF=0 直通分支。
 * ════════════════════════════════════════════════════════════════════════ */

/* 用户可见路径上限（含结尾 NUL）：openat 的 path 超过 1024 B 无 NUL →
 * -ENAMETOOLONG。 */
constexpr uint64_t USYS_PATH_MAX  = 1024;
/* read / write 每次搬进/搬出内核缓冲的块大小（栈上，无堆分配）。 */
constexpr uint64_t USYS_VFS_CHUNK = 1024;

/* fd 参数是否落在用户可见的 VFS 编号空间 [0, VFS_FD_LIMIT)。
 * 先在这里挡一次：uint64 → int 的窄化转换对巨值会截断成「像是个小 fd」，
 * 不能把截断后的值交给 vfs_fd_get 判。每进程 fd 数暂定无限（2026-12-14），
 * 这里只挡 int 表达不了的值与负数语义（rdi 是 uint64，负 fd 会变成巨值）。 */
inline bool vfs_fd_arg_ok(uint64_t fd)
{
    return fd < (uint64_t)VFS_FD_LIMIT;
}

/* 从用户 VA 拷 NUL 结尾路径到内核 dst（cap 字节，含 NUL）。
 *
 * 为什么按**页边界**分块而不是一次 `read_span(uva, cap)`：
 * 短路径常落在页尾（如 "/a" 后紧跟未映射页），一次性读满 cap 会把
 * 「NUL 之后的字节」也当必须可读，从而误报 -EFAULT。这里只读到
 * 「本页末尾」或「NUL」为止，两者取先到者。
 *
 * 返回：0 = 已拷入且 NUL 结尾；-EFAULT = 坏指针/坏页；-ENAMETOOLONG = cap 内无 NUL。 */
int copy_cstr_from_user(process* p, uint64_t uva, char* dst, uint64_t cap)
{
    if (p == nullptr || dst == nullptr || cap == 0) return -EFAULT;

    uint64_t done = 0;
    while (done < cap) {
        uint64_t chunk = 0x1000ull - ((uva + done) & PAGE_MASK_4K);
        if (chunk > cap - done) chunk = cap - done;

        const int k = user_mem::read_span(p, uva + done, dst + done, chunk);
        if (k < 0) return -EFAULT;

        for (uint64_t i = 0; i < chunk; ++i) {
            if (dst[done + i] == '\0') return 0;
        }
        done += chunk;
    }
    return -ENAMETOOLONG;
}

/* usys_path_base 的 view 守卫落点。两个调用点的检查顺序不同，这里显式保留：
 *   · chdir 先看 view，再拷路径（`before_copy`）；
 *   · openat 先拷路径、先打相对 cwd 的告警，再看 view（`after_copy`）。
 * 顺序不同 = 同一个坏指针 + 无 view 时先报哪一个错误；行为/错误码逐字不变。 */
enum class usys_view_gate {
    before_copy,
    after_copy,
};

/* usys_path_base — 「用户路径拷入 + 相对路径 cwd 快照 + view 守卫」的唯一实现。
 *
 * 返回 0：dst 已 NUL 结尾；相对路径时 *snap 已 path_get、*base 指向 *snap、
 *         *have_snap = true；绝对路径时 *base = nullptr、*have_snap = false
 *         （绝对路径绝不碰 cwd）。
 * 返回 <0：已按 tag 打过对应告警，调用者直接返回该 -errno。
 *
 * 锁口径（R2）：cwd_lock 内只做 path_get 快照，walk 在锁外；调用方在 walk
 * 结束、无论成败都要对 *have_snap 的 *snap 做 path_put。
 *
 * rel_log：相对路径且 cwd 为空时是否先打一条告警。openat 打（历史行为），
 * chdir 不打（其快照失败静默返回 -ENOENT）。 */
int usys_path_base(process* p, uint64_t path_uva, const char* tag,
                   char* dst, uint64_t cap, path_t* snap,
                   const path_t** base, bool* have_snap,
                   usys_view_gate gate, bool rel_log)
{
    if (gate == usys_view_gate::before_copy && p->view == nullptr) {
        pr_warn("[usys] %s: process has no view -> ENOENT\n", tag);
        return -ENOENT;
    }

    const int ck = copy_cstr_from_user(p, path_uva, dst, cap);
    if (ck < 0) {
        pr_warn("[usys] %s: bad path ptr 0x%llx -> %s\n", tag,
                (unsigned long long)path_uva,
                (ck == -EFAULT) ? "EFAULT" : "ENAMETOOLONG");
        return ck;
    }

    if (rel_log && dst[0] != '/' && p->cwd.dentry == nullptr) {
        pr_warn("[usys] %s: relative path without cwd -> ENOENT\n", tag);
        return -ENOENT;
    }

    if (gate == usys_view_gate::after_copy && p->view == nullptr) {
        pr_warn("[usys] %s: process has no view -> ENOENT\n", tag);
        return -ENOENT;
    }

    *base     = nullptr;
    *have_snap = false;
    if (dst[0] != '/') {
        /* 相对路径必须拿 cwd 的快照：另一个线程 chdir 会把旧 cwd 的引用放掉，
         * 直接传 &p->cwd 会与替换竞争（walk 中途 dentry 归零）。 */
        {
            spinlock_interrupt_about_guard g(p->cwd_lock);
            if (p->cwd.dentry != nullptr) {
                *snap = p->cwd;
                path_get(*snap);
                *have_snap = true;
            }
        }
        if (!*have_snap) return -ENOENT;
        *base = snap;
    }
    return 0;
}

/* 用户路径首字节探测：newfstatat / statfs 的「空 path」分支只看这一个字节
 * （AT_EMPTY_PATH / -ENOENT），不必把整串拷进来。返回 0 时 *empty 已填；
 * <0 = -EFAULT（坏指针/坏页，与 copy_cstr_from_user 同口径）。 */
int usys_path_is_empty(process* p, uint64_t path_uva, bool* empty)
{
    char c = 0;
    const int k = user_mem::read_span(p, path_uva, &c, 1);
    if (k < 0) return -EFAULT;
    *empty = (c == '\0');
    return 0;
}

/* ── 双路径基座（J3：rename / link / symlink）─────────────────────────
 *
 * 两个用户串各自拷进内核、各自按需取 cwd 快照。`old_is_path` / `new_is_path`
 * 为 false 的槽是「用户串但不是路径」——只有 symlink 的 target：
 *   · 不做 cwd 解析（链接内容相对**链接自身所在目录**，不是相对 cwd，
 *     见 vfs_symlink 的 target 契约）；
 *   · 不看 cwd 是否为空（无 cwd 也能建符号链接）；
 *   · view 守卫由另一槽的 `usys_path_base` 承担，这里只按同口径报坏指针/超长。
 *
 * 释放纪律（§8 R2）：两份快照都带引用，**两个出口都要放**；顺序固定
 * 「先 new 后 old」（与获取顺序相反），且调用点一律在 walk 之后、锁外调用
 * `usys_dual_release`——`cwd_lock` 内绝不 `path_put`。
 */
struct usys_dual_base {
    char          path_old[USYS_PATH_MAX];
    char          path_new[USYS_PATH_MAX];
    path_t        snap_old{};
    path_t        snap_new{};
    const path_t* base_old = nullptr;
    const path_t* base_new = nullptr;
    bool          have_old = false;
    bool          have_new = false;
};

int usys_dual_path_base(process* p, uint64_t old_uva, const char* old_tag,
                        bool old_is_path, uint64_t new_uva, const char* new_tag,
                        bool new_is_path, usys_dual_base* d)
{
    /* old 先拷：两个指针都坏时先报 oldpath，与取参顺序一致。 */
    if (old_is_path) {
        const int ck = usys_path_base(p, old_uva, old_tag, d->path_old,
                                      sizeof d->path_old, &d->snap_old,
                                      &d->base_old, &d->have_old,
                                      usys_view_gate::after_copy, true);
        if (ck < 0) return ck;
    } else {
        const int ck = copy_cstr_from_user(p, old_uva, d->path_old,
                                           sizeof d->path_old);
        if (ck < 0) {
            pr_warn("[usys] %s: bad ptr 0x%llx -> %s\n", old_tag,
                    (unsigned long long)old_uva,
                    (ck == -EFAULT) ? "EFAULT" : "ENAMETOOLONG");
            return ck;
        }
    }

    int ck;
    if (new_is_path) {
        ck = usys_path_base(p, new_uva, new_tag, d->path_new, sizeof d->path_new,
                            &d->snap_new, &d->base_new, &d->have_new,
                            usys_view_gate::after_copy, true);
    } else {
        ck = copy_cstr_from_user(p, new_uva, d->path_new, sizeof d->path_new);
        if (ck < 0) {
            pr_warn("[usys] %s: bad ptr 0x%llx -> %s\n", new_tag,
                    (unsigned long long)new_uva,
                    (ck == -EFAULT) ? "EFAULT" : "ENAMETOOLONG");
        }
    }
    if (ck < 0) {
        /* 失败出口：old 若已拿到快照，在这里放掉（锁外，单份释放）。 */
        if (d->have_old) {
            path_put(d->snap_old);
            d->have_old = false;
        }
        return ck;
    }
    return 0;
}

/* 双路径快照的统一释放点（先 new 后 old，§8 R2）。幂等：放过即清标志。 */
void usys_dual_release(usys_dual_base* d)
{
    if (d->have_new) {
        path_put(d->snap_new);
        d->have_new = false;
    }
    if (d->have_old) {
        path_put(d->snap_old);
        d->have_old = false;
    }
}

/* ── openat(2)：rdi=dirfd, rsi=用户路径, rdx=flags, rcx=mode ──
 * dirfd 只认 AT_FDCWD（真 dirfd 语义未做）；绝对路径直接 walk，
 * 相对路径从 process::cwd 解析（D14）。成功返回 fd（最小空位；0/1/2 已被
 * 标准文件占住，所以通常是 3 起）；失败 -errno。 */
int64_t do_openat(process* p, x64_standard_context_v2* frame)
{
    const int64_t  dirfd    = (int64_t)frame->rdi;
    const uint64_t path_uva = frame->rsi;
    const uint32_t flags    = (uint32_t)frame->rdx;
    const uint32_t mode     = (uint32_t)frame->rcx;

    if (dirfd != AT_FDCWD) {
        pr_warn("[usys] openat: dirfd=%lld (only AT_FDCWD) -> EINVAL\n",
                (long long)dirfd);
        return -EINVAL;
    }

    char path[USYS_PATH_MAX];
    path_t cwd_snap{};
    const path_t* base = nullptr;
    bool have_snap = false;
    const int ck = usys_path_base(p, path_uva, "openat", path, sizeof path,
                                  &cwd_snap, &base, &have_snap,
                                  usys_view_gate::after_copy, true);
    if (ck < 0) return ck;

    file_t* f = nullptr;
    const int oret = vfs_open(p->view, {base, path}, {flags, mode}, &f);
    if (have_snap) path_put(cwd_snap);
    if (oret < 0) return oret;

    /* vfs_open 给的这 1 个引用在 alloc 成功时由表项接管；
     * alloc 失败则必须由我们放掉，否则 file/inode 泄漏。 */
    int fd = -1;
    const int aret = vfs_fd_alloc(p, f, &fd);
    if (aret < 0) {
        pr_warn("[usys] openat: fd alloc failed (%d) -> release file\n", aret);
        vfs_file_put(f);
        return aret;
    }
    return fd;
}

/* ── mkdir(2)：rdi=用户路径, rsi=mode ──
 * mode 只落进 inode 权限位，**不做任何权限判定**（0.2.0.2 D-a allow-all）。
 * 绝对路径直接 walk；相对路径从 process::cwd 解析（与 openat 同口径）。
 * 成功 0，失败直接透传 vfs_mkdir 的 -errno。 */
int64_t do_mkdir(process* p, x64_standard_context_v2* frame)
{
    const uint64_t path_uva = frame->rdi;
    const uint32_t mode     = (uint32_t)frame->rsi;

    char path[USYS_PATH_MAX];
    path_t cwd_snap{};
    const path_t* base = nullptr;
    bool have_snap = false;
    const int ck = usys_path_base(p, path_uva, "mkdir", path, sizeof path,
                                  &cwd_snap, &base, &have_snap,
                                  usys_view_gate::after_copy, true);
    if (ck < 0) return ck;

    const int ret = vfs_mkdir(p->view, base, path, mode);
    if (have_snap) path_put(cwd_snap);
    return ret;
}

/* ── mknod(133)：rdi=用户路径, rsi=mode, rdx=dev（0.2.2.5 S3）──
 * 路径复制/相对 cwd/view 守卫与 mkdir 同款；dev 截/验 32-bit（超范围
 * -EINVAL），按 new_encode_dev 风格原样落 i_rdev；vfs_mknod 只建节点
 * inode（S_IFBLK 不 publish content_tree），真正的设备解析在 open。 */
int64_t do_mknod(process* p, x64_standard_context_v2* frame)
{
    const uint64_t path_uva = frame->rdi;
    const uint32_t mode     = (uint32_t)frame->rsi;
    const uint64_t dev      = frame->rdx;

    if (dev > 0xffffffffull) {
        pr_warn("[usys] mknod: dev=0x%llx > 32-bit -> EINVAL\n",
                (unsigned long long)dev);
        return -EINVAL;
    }

    char path[USYS_PATH_MAX];
    path_t cwd_snap{};
    const path_t* base = nullptr;
    bool have_snap = false;
    const int ck = usys_path_base(p, path_uva, "mknod", path, sizeof path,
                                  &cwd_snap, &base, &have_snap,
                                  usys_view_gate::after_copy, true);
    if (ck < 0) return ck;

    const int ret = vfs_mknod(p->view, {base, path}, mode, (uint32_t)dev);
    if (have_snap) path_put(cwd_snap);
    return ret;
}

/* ── rmdir(2)：rdi=用户路径 ──
 * 非目录 → -ENOTDIR、非空 → -ENOTEMPTY、名字 "." / ".." → -EINVAL（VFS 口径）。
 * 成功 0，失败直接透传 -errno。 */
int64_t do_rmdir(process* p, x64_standard_context_v2* frame)
{
    const uint64_t path_uva = frame->rdi;

    char path[USYS_PATH_MAX];
    path_t cwd_snap{};
    const path_t* base = nullptr;
    bool have_snap = false;
    const int ck = usys_path_base(p, path_uva, "rmdir", path, sizeof path,
                                  &cwd_snap, &base, &have_snap,
                                  usys_view_gate::after_copy, true);
    if (ck < 0) return ck;

    const int ret = vfs_rmdir(p->view, base, path);
    if (have_snap) path_put(cwd_snap);
    return ret;
}

/* ── unlink(2)：rdi=用户路径 ──
 * 对目录 → -EISDIR、名字 "." / ".." → -EINVAL（VFS 口径）。
 * 成功 0，失败直接透传 -errno。 */
int64_t do_unlink(process* p, x64_standard_context_v2* frame)
{
    const uint64_t path_uva = frame->rdi;

    char path[USYS_PATH_MAX];
    path_t cwd_snap{};
    const path_t* base = nullptr;
    bool have_snap = false;
    const int ck = usys_path_base(p, path_uva, "unlink", path, sizeof path,
                                  &cwd_snap, &base, &have_snap,
                                  usys_view_gate::after_copy, true);
    if (ck < 0) return ck;

    const int ret = vfs_unlink(p->view, base, path);
    if (have_snap) path_put(cwd_snap);
    return ret;
}

/* ── rename(2)：rdi=oldpath, rsi=newpath ──
 * rename(82) 没有 flags 参数，`RENAME_NOREPLACE` / `renameat2(316)` 不在本版
 * 面上（草案 §2 非目标），这里恒定传 0。跨 sb → -EXDEV 等语义全在 VFS 层。
 * 成功 0，失败直接透传 -errno。 */
int64_t do_rename(process* p, x64_standard_context_v2* frame)
{
    const uint64_t old_uva = frame->rdi;
    const uint64_t new_uva = frame->rsi;

    usys_dual_base d;
    const int ck = usys_dual_path_base(p, old_uva, "rename", true,
                                       new_uva, "rename", true, &d);
    if (ck < 0) return ck;

    /* 两个 base 各自独立：old 相对 old 的 cwd 快照，new 相对 new 的。
     * 同一 cwd 时就是两份等价快照，不做「同 cwd 只取一份」的优化（D-d 口径：
     * 没有测量数据不加复杂度；两份快照各 2 次原子加，可忽略）。 */
    const int ret = vfs_rename(p->view, {d.base_old, d.path_old},
                               {d.base_new, d.path_new}, 0);
    usys_dual_release(&d);
    return ret;
}

/* ── link(2)：rdi=oldpath, rsi=newpath ──
 * 源必须是已存在的非目录正项；目标最后一段必须不存在（VFS 口径）。
 * 成功 0，失败 -errno（ENOENT/EEXIST/EPERM/EMLINK/EXDEV/EINVAL/ENOMEM）。 */
int64_t do_link(process* p, x64_standard_context_v2* frame)
{
    const uint64_t old_uva = frame->rdi;
    const uint64_t new_uva = frame->rsi;

    usys_dual_base d;
    const int ck = usys_dual_path_base(p, old_uva, "link", true,
                                       new_uva, "link", true, &d);
    if (ck < 0) return ck;

    const int ret = vfs_link(p->view, {d.base_old, d.path_old},
                             {d.base_new, d.path_new});
    usys_dual_release(&d);
    return ret;
}

/* ── symlink(2)：rdi=target, rsi=linkpath（顺序与 Linux 一致）──
 * target 是**链接内容**，只拷入、不按 cwd 解析（相对 target 的基准是链接自身
 * 所在目录，由 walk 时拼）；target 不要求存在（悬空符号链接合法）。
 * linkpath 才是路径：绝对直接 walk，相对从 process::cwd 解析。
 * 成功 0，失败 -errno（EEXIST/EINVAL/ENOENT/ENAMETOOLONG/ENOMEM）。 */
int64_t do_symlink(process* p, x64_standard_context_v2* frame)
{
    const uint64_t target_uva   = frame->rdi;
    const uint64_t linkpath_uva = frame->rsi;

    usys_dual_base d;
    const int ck = usys_dual_path_base(p, target_uva, "symlink target", false,
                                       linkpath_uva, "symlink", true, &d);
    if (ck < 0) return ck;

    const int ret = vfs_symlink(p->view, d.base_new, d.path_new, d.path_old);
    usys_dual_release(&d);
    return ret;
}

/* ── readlink(2)：rdi=path, rsi=用户 buf, rdx=bufsiz ──
 * 不跟随最终符号链接；**不追加 NUL**；返回实际拷贝字节数。
 *   · bufsiz == 0 → -EINVAL（与 vfs_readlink 同口径）；
 *   · 目标超过 syscall 层上限（USYS_PATH_MAX）→ -ENAMETOOLONG，
 *     不把被截断的字节当成功交给用户（草案 §3.2「不要静默截断」）；
 *   · 用户缓冲更小时按用户自己的 bufsiz 截（Linux 口径，调用方自选的容量）；
 *   · 坏用户缓冲 → -EFAULT（内核只写已驻留页）。 */
int64_t do_readlink(process* p, x64_standard_context_v2* frame)
{
    const uint64_t path_uva = frame->rdi;
    const uint64_t buf_uva  = frame->rsi;
    const uint64_t bufsiz   = frame->rdx;

    if (bufsiz == 0) {
        pr_warn("[usys] readlink: bufsiz=0 -> EINVAL\n");
        return -EINVAL;
    }

    char path[USYS_PATH_MAX];
    path_t cwd_snap{};
    const path_t* base = nullptr;
    bool have_snap = false;
    const int ck = usys_path_base(p, path_uva, "readlink", path, sizeof path,
                                  &cwd_snap, &base, &have_snap,
                                  usys_view_gate::after_copy, true);
    if (ck < 0) return ck;

    /* 内核 staging 与 symlink target 同界（USYS_PATH_MAX）：正常的链接目标
     * 在 symlink 创建时就被同一上限卡住，这里不会撞上；撞上说明目标来自
     * 内核侧更长的链接，宁可报 -ENAMETOOLONG 也不交半截字节。 */
    char kbuf[USYS_PATH_MAX];
    const uint64_t cap =
        (bufsiz < (uint64_t)sizeof kbuf) ? bufsiz : (uint64_t)sizeof kbuf;

    const int n = vfs_readlink(p->view, {base, path}, kbuf, (uint32_t)cap);
    if (have_snap) path_put(cwd_snap);
    if (n < 0) {
        pr_warn("[usys] readlink: vfs_readlink(%s) failed (%d)\n", path, n);
        return n;
    }

    if ((uint64_t)n == cap && bufsiz > cap) {
        pr_warn("[usys] readlink: target exceeds %llu B -> ENAMETOOLONG\n",
                (unsigned long long)cap);
        return -ENAMETOOLONG;
    }

    const int k = user_mem::write_span(p, buf_uva, kbuf, (uint64_t)n);
    if (k < 0) {
        pr_warn("[usys] readlink: bad user buf 0x%llx len=%d -> EFAULT\n",
                (unsigned long long)buf_uva, n);
        return -EFAULT;
    }
    return n;
}

/* ── chdir(80)：rdi=用户路径 VA（绝对或相对 cwd）──
 * 语义：walk（相对 base = p->cwd）且必须是目录；成功后 cwd_lock 内换出旧
 * cwd，出锁 path_put(旧)。walk / path_get / path_put 全在锁外。 */
int64_t do_chdir(process* p, x64_standard_context_v2* frame)
{
    const uint64_t path_uva = frame->rdi;

    char path[USYS_PATH_MAX];
    path_t base_snap{};
    const path_t* base = nullptr;
    bool have_snap = false;
    const int ck = usys_path_base(p, path_uva, "chdir", path, sizeof path,
                                  &base_snap, &base, &have_snap,
                                  usys_view_gate::before_copy, false);
    if (ck < 0) return ck;

    path_t newcwd{};
    const int cret = vfs_chdir(p->view, base, path, &newcwd);
    if (have_snap) path_put(base_snap);
    if (cret < 0) return cret;

    /* 锁内只做结构体换出；newcwd 已经带好引用，直接转移给 process::cwd。 */
    path_t old{};
    {
        spinlock_interrupt_about_guard g(p->cwd_lock);
        old    = p->cwd;
        p->cwd = newcwd;
    }
    path_put(old);
    return 0;
}

/* ── getcwd(79)：rdi=用户 buf VA, rsi=size ──
 * 锁内只 path_get 快照；拼路径在锁外（vfs_getcwd），拷出后 path_put 快照。
 * 成功返回含结尾 NUL 的字节数（Linux getcwd 口径）。 */
int64_t do_getcwd(process* p, x64_standard_context_v2* frame)
{
    const uint64_t uva  = frame->rdi;
    const uint64_t size = frame->rsi;

    if (p->view == nullptr) {
        pr_warn("[usys] getcwd: process has no view -> ENOENT\n");
        return -ENOENT;
    }
    if (size == 0) return -ERANGE;

    path_t snap{};
    {
        spinlock_interrupt_about_guard g(p->cwd_lock);
        if (p->cwd.dentry != nullptr) {
            snap = p->cwd;
            path_get(snap);
        }
    }
    if (snap.dentry == nullptr) return -ENOENT;

    char kbuf[1024];
    const uint64_t cap = (size < sizeof kbuf) ? size : sizeof kbuf;
    uint64_t len = 0;
    vfs_path_buf cbuf{kbuf, cap, 0};
    const int gret = vfs_getcwd(p->view, snap, &cbuf);
    len = cbuf.len;
    path_put(snap);
    if (gret < 0) {
        pr_warn("[usys] getcwd: build path failed (%d) size=%llu\n",
                gret, (unsigned long long)size);
        return gret;
    }

    const int k = user_mem::write_span(p, uva, kbuf, len);
    if (k < 0) {
        pr_warn("[usys] getcwd: bad user buf 0x%llx len=%llu -> EFAULT\n",
                (unsigned long long)uva, (unsigned long long)len);
        return -EFAULT;
    }
    return (int64_t)len;
}

/* ── read(2)：rdi=fd, rsi=用户 buf, rdx=len ──
 * 1 KiB 内核块循环「vfs_read → write_span」；返回累计字节数。
 * 任何一步失败：已读 >0 按 short read 返回已读；否则返回该步的 -errno。
 * 0 = EOF（不是错误）。 */
int64_t do_read(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd  = frame->rdi;
    const uint64_t uva = frame->rsi;
    const uint64_t len = frame->rdx;

    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] read: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    int64_t total = 0;
    if (len == 0) {                       /* read(fd, buf, 0) → 0，不碰用户指针 */
        vfs_file_put(f);
        return 0;
    }

    uint8_t kbuf[USYS_VFS_CHUNK];
    while ((uint64_t)total < len) {
        uint64_t want = len - (uint64_t)total;
        if (want > USYS_VFS_CHUNK) want = USYS_VFS_CHUNK;

        const int64_t got = vfs_read(f, kbuf, want);
        if (got < 0) {
            if (total > 0) break;         /* short read：已交付的字节优先 */
            total = got;
            break;
        }
        if (got == 0) break;              /* EOF */

        const int k = user_mem::write_span(p, uva + (uint64_t)total, kbuf,
                                        (uint64_t)got);
        if (k < 0) {
            if (total > 0) break;         /* 已拷出的字节保留 */
            pr_warn("[usys] read: bad user buf 0x%llx len=%lld -> EFAULT\n",
                    (unsigned long long)(uva + (uint64_t)total), (long long)got);
            total = -EFAULT;
            break;
        }

        total += got;
        if ((uint64_t)got < want) break;  /* 后端短读：EOF 或页洞边界 */
    }

    vfs_file_put(f);
    return total;
}

/* ── write(2)：rdi=fd, rsi=用户 buf, rdx=len ──
 * 与读路径同形（分块 + 已写优先的 short write），两侧都是 VFS；
 * D-3 起 0/1/2 也是普通文件，所以这里不再有「console 环」分支。 */
int64_t do_write_vfs(process* p, uint64_t fd, uint64_t uva, uint64_t len)
{
    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] write: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    int64_t total = 0;
    if (len == 0) {
        vfs_file_put(f);
        return 0;
    }

    uint8_t kbuf[USYS_VFS_CHUNK];
    while ((uint64_t)total < len) {
        uint64_t want = len - (uint64_t)total;
        if (want > USYS_VFS_CHUNK) want = USYS_VFS_CHUNK;

        const int k = user_mem::read_span(p, uva + (uint64_t)total, kbuf, want);
        if (k < 0) {
            if (total > 0) break;
            pr_warn("[usys] write: bad user buf 0x%llx len=%llu -> EFAULT\n",
                    (unsigned long long)(uva + (uint64_t)total),
                    (unsigned long long)want);
            total = -EFAULT;
            break;
        }

        const int64_t put = vfs_write(f, kbuf, want);
        if (put < 0) {
            if (total > 0) break;
            total = put;
            break;
        }
        total += put;
        if ((uint64_t)put < want) break;  /* 后端短写：ENOSPC 等，返回已写部分 */
    }

    vfs_file_put(f);
    return total;
}

/* ── close(2)：rdi=fd ── */
int64_t do_close(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd = frame->rdi;
    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] close: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }
    return vfs_fd_close(p, (int)fd);
}

/* ── lseek(2)：rdi=fd, rsi=off（有符号）, rdx=whence ── */
int64_t do_lseek(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd     = frame->rdi;
    const int64_t  off    = (int64_t)frame->rsi;
    const int      whence = (int)frame->rdx;

    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] lseek: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    const int64_t ret = vfs_lseek(f, off, whence);
    vfs_file_put(f);
    return ret;
}

/* ── fstat(2)：rdi=fd, rsi=用户 sparrow_stat* ──
 * 结构体在内核栈上组好（144 B，ABI 冻结布局），一次 write_span 拷出。 */
int64_t do_fstat(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd  = frame->rdi;
    const uint64_t uva = frame->rsi;

    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] fstat: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    sparrow_stat st;
    const int sret = vfs_fstat(f, &st);
    if (sret < 0) {
        vfs_file_put(f);
        return sret;
    }

    const int k = user_mem::write_span(p, uva, &st, sizeof st);
    vfs_file_put(f);
    if (k < 0) {
        pr_warn("[usys] fstat: bad user ptr 0x%llx -> EFAULT\n",
                (unsigned long long)uva);
        return -EFAULT;
    }
    return 0;
}

/* ── statfs(137)：rdi=路径 VA, rsi=用户 sparrow_statfs*（120 B）──
 * 空路径按 Linux → -ENOENT（**不**沿用 vfs_statfs 的「空串=view 根」特例：
 * syscall 层的空 path 是用户错误，不是「查根」）。非空走 usys_path_base
 * （绝对/相对 + cwd 快照 + view 守卫），vfs_statfs 填内核结构后一次拷出。 */
int64_t do_statfs(process* p, x64_standard_context_v2* frame)
{
    const uint64_t path_uva = frame->rdi;
    const uint64_t buf_uva  = frame->rsi;

    bool empty = false;
    const int eck = usys_path_is_empty(p, path_uva, &empty);
    if (eck < 0) {
        pr_warn("[usys] statfs: bad path ptr 0x%llx -> EFAULT\n",
                (unsigned long long)path_uva);
        return eck;
    }
    if (empty) {
        pr_warn("[usys] statfs: empty path -> ENOENT\n");
        return -ENOENT;
    }

    char path[USYS_PATH_MAX];
    path_t cwd_snap{};
    const path_t* base = nullptr;
    bool have_snap = false;
    const int ck = usys_path_base(p, path_uva, "statfs", path, sizeof path,
                                  &cwd_snap, &base, &have_snap,
                                  usys_view_gate::after_copy, true);
    if (ck < 0) return ck;

    sparrow_statfs st;
    const int sret = vfs_statfs(p->view, base, path, &st);
    if (have_snap) path_put(cwd_snap);
    if (sret < 0) {
        pr_warn("[usys] statfs: vfs_statfs(%s) failed (%d)\n", path, sret);
        return sret;
    }

    const int k = user_mem::write_span(p, buf_uva, &st, sizeof st);
    if (k < 0) {
        pr_warn("[usys] statfs: bad user buf 0x%llx -> EFAULT\n",
                (unsigned long long)buf_uva);
        return -EFAULT;
    }
    return 0;
}

/* ── newfstatat(262)：rdi=dirfd, rsi=path, rdx=用户 sparrow_stat*, rcx=flags ──
 *
 * flags 白名单（§0 D-f）= AT_EMPTY_PATH | AT_NO_AUTOMOUNT | AT_SYMLINK_NOFOLLOW；
 * 白名单外（如 AT_REMOVEDIR）→ -EINVAL + 一条 warn（§8 R8：不静默吞）。
 *
 * path 空：不带 AT_EMPTY_PATH → -ENOENT；带则
 *   · dirfd == AT_FDCWD → cwd 快照（cwd_lock 内只 path_get）→ vfs_stat 空路径；
 *   · dirfd 是有效 fd   → vfs_fstat（与 do_fstat 同一条路）；越界/缺失 → -EBADF。
 * path 非空：dirfd 只认 AT_FDCWD（真 dirfd 语义 0.2 未做，与 openat 同口径）；
 *   其余 → -EINVAL + warn。路径/base 由 usys_path_base 负责。
 * 所有出口一次 write_span；坏用户缓冲 → -EFAULT。 */
int64_t do_newfstatat(process* p, x64_standard_context_v2* frame)
{
    const int64_t  dirfd    = (int64_t)frame->rdi;
    const uint64_t path_uva = frame->rsi;
    const uint64_t buf_uva  = frame->rdx;
    const uint32_t flags    = (uint32_t)frame->rcx;

    constexpr uint32_t kFlagsAllowed =
        AT_EMPTY_PATH | AT_NO_AUTOMOUNT | AT_SYMLINK_NOFOLLOW;
    if (flags & ~kFlagsAllowed) {
        pr_warn("[usys] newfstatat: unsupported flags=0x%x -> EINVAL\n",
                (unsigned)flags);
        return -EINVAL;
    }

    bool empty = false;
    const int eck = usys_path_is_empty(p, path_uva, &empty);
    if (eck < 0) {
        pr_warn("[usys] newfstatat: bad path ptr 0x%llx -> EFAULT\n",
                (unsigned long long)path_uva);
        return eck;
    }

    sparrow_stat st;
    int ret = 0;

    if (empty) {
        if ((flags & AT_EMPTY_PATH) == 0) {
            pr_warn("[usys] newfstatat: empty path without AT_EMPTY_PATH -> ENOENT\n");
            return -ENOENT;
        }

        if (dirfd == AT_FDCWD) {
            /* 空 path 在 usys_path_base 里按相对路径处理：view 守卫 + cwd
             * 快照（无 cwd → -ENOENT），正是 D-f 的 cwd 分支。 */
            char path[USYS_PATH_MAX];
            path_t snap{};
            const path_t* base = nullptr;
            bool have_snap = false;
            const int ck = usys_path_base(p, path_uva, "newfstatat", path,
                                          sizeof path, &snap, &base, &have_snap,
                                          usys_view_gate::after_copy, true);
            if (ck < 0) return ck;
            ret = vfs_stat(p->view, {base, ""}, flags, &st);
            if (have_snap) path_put(snap);
        } else {
            if (!vfs_fd_arg_ok((uint64_t)dirfd)) {
                pr_warn("[usys] newfstatat: bad dirfd=%lld -> EBADF\n",
                        (long long)dirfd);
                return -EBADF;
            }
            file_t* f = nullptr;
            const int gret = vfs_fd_get(p, (int)dirfd, &f);
            if (gret < 0) return gret;
            ret = vfs_fstat(f, &st);
            vfs_file_put(f);
        }
    } else {
        if (dirfd != AT_FDCWD) {
            pr_warn("[usys] newfstatat: dirfd=%lld (only AT_FDCWD) -> EINVAL\n",
                    (long long)dirfd);
            return -EINVAL;
        }

        char path[USYS_PATH_MAX];
        path_t snap{};
        const path_t* base = nullptr;
        bool have_snap = false;
        const int ck = usys_path_base(p, path_uva, "newfstatat", path,
                                      sizeof path, &snap, &base, &have_snap,
                                      usys_view_gate::after_copy, true);
        if (ck < 0) return ck;
        ret = vfs_stat(p->view, {base, path}, flags, &st);
        if (have_snap) path_put(snap);
    }

    if (ret < 0) {
        pr_warn("[usys] newfstatat: stat failed (%d)\n", ret);
        return ret;
    }

    const int k = user_mem::write_span(p, buf_uva, &st, sizeof st);
    if (k < 0) {
        pr_warn("[usys] newfstatat: bad user buf 0x%llx -> EFAULT\n",
                (unsigned long long)buf_uva);
        return -EFAULT;
    }
    return 0;
}

/* ── getdents64(217)：rdi=fd, rsi=用户 buf, rdx=count ──
 *
 * count < 一条 linux_dirent64 的头（19 B = offsetof(d_name)）→ -EINVAL，
 * **先于任何用户指针访问**。之后 1 KiB staging 循环 vfs_getdents：
 *   · n < 0：已交付字节 >0 → short 返回；否则返回该 -errno；
 *   · n == 0：EOF；
 *   · write_span 失败：已交付 >0 → 返回已拷字节，否则 -EFAULT；
 *   · n < want：后端缓冲放不下下一条 → 结束；下一调用靠 f_pos cookie 续读。
 * f_pos 由 vfs_getdents 推进（本层不自己改）。 */
int64_t do_getdents64(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd    = frame->rdi;
    const uint64_t uva   = frame->rsi;
    const uint64_t count = frame->rdx;

    constexpr uint64_t kDirentHdr =
        __builtin_offsetof(sparrow_linux_dirent64, d_name);   /* 19 */
    if (count < kDirentHdr) {
        pr_warn("[usys] getdents64: count=%llu < dirent header (%llu) -> EINVAL\n",
                (unsigned long long)count, (unsigned long long)kDirentHdr);
        return -EINVAL;
    }
    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] getdents64: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    int64_t total = 0;
    uint8_t kbuf[USYS_VFS_CHUNK];
    while ((uint64_t)total < count) {
        uint64_t want = count - (uint64_t)total;
        if (want > USYS_VFS_CHUNK) want = USYS_VFS_CHUNK;

        const int n = vfs_getdents(f, kbuf, (uint32_t)want);
        if (n < 0) {
            if (total > 0) break;         /* short：已交付的条目优先 */
            total = n;
            break;
        }
        if (n == 0) break;                /* EOF */

        const int k = user_mem::write_span(p, uva + (uint64_t)total, kbuf,
                                        (uint64_t)n);
        if (k < 0) {
            if (total > 0) break;         /* 已拷出的条目保留 */
            pr_warn("[usys] getdents64: bad user buf 0x%llx len=%d -> EFAULT\n",
                    (unsigned long long)(uva + (uint64_t)total), n);
            total = -EFAULT;
            break;
        }

        total += n;
        /* 后端在 want 内放不下下一条：本次到此为止，cookie 已由 vfs_getdents
         * 推到最后一条交付项，下一次调用从那里续读。 */
        if ((uint64_t)n < want) break;
    }

    vfs_file_put(f);
    return total;
}

/* ── fsync(74)：rdi=fd ──
 * tmpfs 没有 f_op->fsync → vfs_fsync 恒 0；有后端时透传返回值。 */
int64_t do_fsync(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd = frame->rdi;
    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] fsync: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    const int ret = vfs_fsync(f);
    vfs_file_put(f);
    return ret;
}

/* ── ioctl(16)：rdi=fd, rsi=cmd（低 32 位）, rdx=arg（用户指针）──
 * 0.2.2.5 S3：class 1 SHADOW；VFS 只做 f_op->ioctl 分派，用户内存拷贝在本层。
 * 白名单命令（BLKSSZGET 4B / BLKGETSIZE64 8B）均为输出型；用 8B 内核 staging
 * 走 vfs_ioctl_kbuf，成功按 out_len write_span 写回用户（坏指针 -EFAULT）。
 * 无回调/未知 cmd 由 VFS/f_op 返回 -ENOTTY，不触碰用户缓冲。 */
int64_t do_ioctl(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd  = frame->rdi;
    const uint32_t cmd = (uint32_t)frame->rsi;
    const uint64_t arg = frame->rdx;

    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] ioctl: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    uint8_t kbuf[8];
    __builtin_memset(kbuf, 0, sizeof kbuf);
    uint32_t klen = sizeof kbuf;
    if (cmd == BLKSSZGET) klen = 4;
    else if (cmd == BLKGETSIZE64) klen = 8;

    uint32_t out_len = 0;
    const vfs_ioctl_buf ib{kbuf, klen, &out_len};
    const int ret = vfs_ioctl_kbuf(f, cmd, &ib);
    vfs_file_put(f);
    if (ret < 0) return ret;
    if (out_len > klen) out_len = klen;
    if (out_len > 0) {
        const int k = user_mem::write_span(p, arg, kbuf, out_len);
        if (k < 0) {
            pr_warn("[usys] ioctl: bad user buf 0x%llx len=%u -> EFAULT\n",
                    (unsigned long long)arg, (unsigned)out_len);
            return -EFAULT;
        }
    }
    return 0;
}

/* ── msync(26)：rdi=addr, rsi=length, rdx=flags（0.2.2.5 S3）──
 * 参数：addr 页对齐、length>0、flags 白名单且必须含 MS_SYNC/MS_ASYNC
 * （MS_INVALIDATE 可组合），否则 -EINVAL；溢出/越界 -ENOMEM；整段须被已知
 * VMA 覆盖到页粒度（跨多个 VMA 合法），否则 -ENOMEM。
 * 逐 binding 处理：bdev shared host（CONTENT_BLOCK）取 inode i_rwsem 写独占
 * 后 vfs_host_msync_range（先 PTE D 扫描再回写；MS_INVALIDATE 同步成功后
 * 清 PTE + evict 干净页）；CONTENT_INODE/CONTENT_PRIVATE_FILE/CONTENT_ANON
 * 无回写 no-op。MS_ASYNC 本跳按同步完成返回 0；bdev 统计 note_msync。 */
struct msync_bdev_desc {
    inode_t* ino = nullptr;
    uint64_t host_lo = 0;
    uint64_t host_hi = 0;
};

int64_t do_msync(process* p, x64_standard_context_v2* frame)
{
    const uint64_t addr  = frame->rdi;
    const uint64_t len   = frame->rsi;
    const uint64_t flags = frame->rdx;

    if (p == nullptr || p->vm == nullptr || p->as == nullptr) {
        pr_err("[usys] msync: process has no vm/as\n");
        return -EINVAL;
    }

    uint64_t bytes = 0;
    const int64_t vret = usys_msync::validate_args(addr, len, flags, &bytes);
    if (vret < 0) {
        pr_warn("[usys] msync: bad args addr=0x%llx len=%llu flags=0x%llx -> %lld\n",
                (unsigned long long)addr, (unsigned long long)len,
                (unsigned long long)flags, (long long)vret);
        return vret;
    }
    const uint64_t end = addr + bytes;

    /* 第一遍：整段覆盖性校验 + 统计命中 bdev binding 条数（不分配/不改状态）。 */
    uint32_t need = 0;
    {
        spinrwlock_interrupt_about_read_guard g(p->vm->lock);
        if (!usys_msync::range_covered(p->vm, addr, bytes)) {
            pr_warn("[usys] msync: range 0x%llx..0x%llx not fully mapped -> ENOMEM\n",
                    (unsigned long long)addr, (unsigned long long)end);
            return -ENOMEM;
        }
        uint64_t cur = addr;
        while (cur < end) {
            ummu_interval_t* iv = p->vm->find_by_vaddr(cur);
            if (iv == nullptr) return -ENOMEM;
            const uint64_t seg_end = (iv->vend < end) ? iv->vend : end;
            for (auto it = iv->bindings.begin(); it != iv->bindings.end(); ++it) {
                binding_t& b = *it;
                if (b.host == nullptr ||
                    b.host->klass != CONTENT_BLOCK) continue;
                if (b.bytes == 0) continue;
                const uint64_t b_end = b.vbase + b.bytes;
                const uint64_t lo = (b.vbase > cur) ? b.vbase : cur;
                const uint64_t hi = (b_end < seg_end) ? b_end : seg_end;
                if (hi > lo) {
                    if (need == UINT32_MAX) return -ENOMEM;
                    ++need;
                }
            }
            cur = seg_end;
        }
    }
    if (need == 0) return 0;   /* tmpfs / private / anon：no-op 成功 */

    msync_bdev_desc* descs = new msync_bdev_desc[need];
    if (descs == nullptr) return -ENOMEM;
    uint32_t nd = 0;

    /* 第二遍：vm 读锁内快照 binding 几何并取 inode 引用保活；放锁后再处理。 */
    {
        spinrwlock_interrupt_about_read_guard g(p->vm->lock);
        uint64_t cur = addr;
        bool over = false;
        while (cur < end && !over) {
            ummu_interval_t* iv = p->vm->find_by_vaddr(cur);
            if (iv == nullptr) { over = true; break; }
            const uint64_t seg_end = (iv->vend < end) ? iv->vend : end;
            for (auto it = iv->bindings.begin();
                 it != iv->bindings.end() && !over; ++it) {
                binding_t& b = *it;
                if (b.host == nullptr ||
                    b.host->klass != CONTENT_BLOCK) continue;
                if (b.bytes == 0) continue;
                const uint64_t b_end = b.vbase + b.bytes;
                const uint64_t lo = (b.vbase > cur) ? b.vbase : cur;
                const uint64_t hi = (b_end < seg_end) ? b_end : seg_end;
                if (hi <= lo) continue;
                if (nd >= need) { over = true; break; }
                inode_t* ino = reinterpret_cast<inode_t*>(b.host);
                vfs_inode_get(ino);
                descs[nd].ino = ino;
                descs[nd].host_lo = b.host_off + (lo - b.vbase);
                descs[nd].host_hi = b.host_off + (hi - b.vbase);
                ++nd;
            }
            cur = seg_end;
        }
    }
    if (nd != need) {
        for (uint32_t i = 0; i < nd; ++i) vfs_inode_put(descs[i].ino);
        delete[] descs;
        return -ENOMEM;
    }

    int64_t ret = 0;
    const bool invalidate = (flags & MS_INVALIDATE) != 0;
    for (uint32_t i = 0; i < nd; ++i) {
        inode_t* ino = descs[i].ino;
        if (ino != nullptr && ino->host.klass == CONTENT_BLOCK) {
            krwlock_unique_guard wg(ino->i_rwsem);
            const int r = vfs_host_msync_range(&ino->host,
                                               descs[i].host_lo,
                                               descs[i].host_hi,
                                               invalidate);
            bdev_stats_note_msync();
            if (r < 0 && ret == 0) ret = r;
        }
    }
    for (uint32_t i = 0; i < nd; ++i) vfs_inode_put(descs[i].ino);
    delete[] descs;
    return ret;
}

/* ── truncate(76)：rdi=path, rsi=len ──
 * 路径解析与 mkdir/unlink 同口径（绝对 / 相对 cwd + view 守卫）；类型与
 * 后端能力判定全在 vfs_truncate（目录 -EISDIR / 非 REG -EINVAL）。 */
int64_t do_truncate(process* p, x64_standard_context_v2* frame)
{
    const uint64_t path_uva = frame->rdi;
    const uint64_t len      = frame->rsi;

    char path[USYS_PATH_MAX];
    path_t cwd_snap{};
    const path_t* base = nullptr;
    bool have_snap = false;
    const int ck = usys_path_base(p, path_uva, "truncate", path, sizeof path,
                                  &cwd_snap, &base, &have_snap,
                                  usys_view_gate::after_copy, true);
    if (ck < 0) return ck;

    const int ret = vfs_truncate(p->view, base, path, len);
    if (have_snap) path_put(cwd_snap);
    return ret;
}

/* ── ftruncate(77)：rdi=fd, rsi=len ──
 * fd → file → inode，校验与 truncate 共享 truncate_inode（J5 refactor）。 */
int64_t do_ftruncate(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd  = frame->rdi;
    const uint64_t len = frame->rsi;

    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] ftruncate: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    const int ret = vfs_ftruncate(f, len);
    vfs_file_put(f);
    return ret;
}

/* ── fallocate(285)：rdi=fd, rsi=mode, rdx=off(int64), rcx=len ──
 * off 按有符号看：负偏移 → -EINVAL（与 lseek / pread / pwrite 同口径）。
 * mode 白名单与 off+len 溢出检查在 vfs_fallocate_at（与路径版共享）。 */
int64_t do_fallocate(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd   = frame->rdi;
    const uint32_t mode = (uint32_t)frame->rsi;
    const int64_t  off  = (int64_t)frame->rdx;
    const uint64_t len  = frame->rcx;

    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] fallocate: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }
    if (off < 0) {
        pr_warn("[usys] fallocate: negative off=%lld -> EINVAL\n",
                (long long)off);
        return -EINVAL;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    const int ret = vfs_fallocate_at(f, mode, (uint64_t)off, len);
    vfs_file_put(f);
    return ret;
}

/* ── pread(17)：rdi=fd, rsi=用户 buf, rdx=len, rcx=off(int64) ──
 * 与 do_read 同形的 1 KiB 分块 + 已交付优先的 short 返回；区别只在偏移：
 * vfs_pread 用临时 file 快照，真实 f_pos 不推进（§0 D-e / §8 R3）。
 * off < 0 → -EINVAL；off+total 越过 int64 正半区 → 已交付优先，否则 -EFBIG。 */
int64_t do_pread(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd  = frame->rdi;
    const uint64_t uva = frame->rsi;
    const uint64_t len = frame->rdx;
    const int64_t  off = (int64_t)frame->rcx;

    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] pread: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }
    if (off < 0) {
        pr_warn("[usys] pread: negative off=%lld -> EINVAL\n", (long long)off);
        return -EINVAL;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    int64_t total = 0;
    if (len == 0) {                       /* 不碰用户指针，等价于空读 */
        vfs_file_put(f);
        return 0;
    }

    uint8_t kbuf[USYS_VFS_CHUNK];
    while ((uint64_t)total < len) {
        uint64_t want = len - (uint64_t)total;
        if (want > USYS_VFS_CHUNK) want = USYS_VFS_CHUNK;

        /* off 已 >=0；位置不得越过 int64 正半区（否则 vfs_pread 会按负偏移拒）。 */
        if ((uint64_t)off > (uint64_t)INT64_MAX - (uint64_t)total) {
            if (total > 0) break;
            total = -EFBIG;
            break;
        }
        const uint64_t pos = (uint64_t)off + (uint64_t)total;

        const int64_t got = vfs_pread(f, kbuf, want, pos);
        if (got < 0) {
            if (total > 0) break;         /* short read：已交付的字节优先 */
            total = got;
            break;
        }
        if (got == 0) break;              /* EOF */

        const int k = user_mem::write_span(p, uva + (uint64_t)total, kbuf,
                                        (uint64_t)got);
        if (k < 0) {
            if (total > 0) break;         /* 已拷出的字节保留 */
            pr_warn("[usys] pread: bad user buf 0x%llx len=%lld -> EFAULT\n",
                    (unsigned long long)(uva + (uint64_t)total), (long long)got);
            total = -EFAULT;
            break;
        }

        total += got;
        if ((uint64_t)got < want) break;  /* 后端短读：EOF 或页洞边界 */
    }

    vfs_file_put(f);
    return total;
}

/* ── pwrite(18)：rdi=fd, rsi=用户 buf, rdx=len, rcx=off(int64) ──
 * 与 do_write_vfs 同形的 1 KiB 分块 + 已写优先的 short 返回；位置只由 off
 * 决定（D-g：快照清 O_APPEND，不看 f_pos / i_size），真实 f_pos 不推进。
 * off < 0 → -EINVAL；off+total 越过 int64 正半区 → 已交付优先，否则 -EFBIG。 */
int64_t do_pwrite(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd  = frame->rdi;
    const uint64_t uva = frame->rsi;
    const uint64_t len = frame->rdx;
    const int64_t  off = (int64_t)frame->rcx;

    if (!vfs_fd_arg_ok(fd)) {
        pr_warn("[usys] pwrite: bad fd=%llu (not in fd table) -> EBADF\n",
                (unsigned long long)fd);
        return -EBADF;
    }
    if (off < 0) {
        pr_warn("[usys] pwrite: negative off=%lld -> EINVAL\n", (long long)off);
        return -EINVAL;
    }

    file_t* f = nullptr;
    const int gret = vfs_fd_get(p, (int)fd, &f);
    if (gret < 0) return gret;

    int64_t total = 0;
    if (len == 0) {
        vfs_file_put(f);
        return 0;
    }

    uint8_t kbuf[USYS_VFS_CHUNK];
    while ((uint64_t)total < len) {
        uint64_t want = len - (uint64_t)total;
        if (want > USYS_VFS_CHUNK) want = USYS_VFS_CHUNK;

        if ((uint64_t)off > (uint64_t)INT64_MAX - (uint64_t)total) {
            if (total > 0) break;
            total = -EFBIG;
            break;
        }
        const uint64_t pos = (uint64_t)off + (uint64_t)total;

        const int k = user_mem::read_span(p, uva + (uint64_t)total, kbuf, want);
        if (k < 0) {
            if (total > 0) break;
            pr_warn("[usys] pwrite: bad user buf 0x%llx len=%llu -> EFAULT\n",
                    (unsigned long long)(uva + (uint64_t)total),
                    (unsigned long long)want);
            total = -EFAULT;
            break;
        }

        const int64_t put = vfs_pwrite(f, kbuf, want, pos);
        if (put < 0) {
            if (total > 0) break;
            total = put;
            break;
        }
        total += put;
        if ((uint64_t)put < want) break;  /* 后端短写：ENOSPC 等 */
    }

    vfs_file_put(f);
    return total;
}

/* ════════════════════════════════════════════════════════════════════════
 * write — nr=1 / class=1（0.2.0.x D-3：全 fd 走 VFS）
 *
 * 参数：rdi=fd、rsi=用户 buf VA、rdx=len。
 * 返回：实际写入的字节数（可能 short write）；fd 越界或不存在 → -EBADF；
 *       buf 坏页 / 不可读 → -EFAULT。
 *
 * **0.2.0.x D-3 / D1（2026-12-18）起 fd1/2 是普通 tmpfs 文件**：进程创建
 * 时按 leader tid 装上 `/stdout.<tid>.txt` / `/stderr.<tid>.txt`
 * （O_WRONLY|O_CREAT|O_TRUNC）。用户可见输出由 wait/logs 从这两个文件
 * dump 到 kshell 切片（见 user/proc_report.cpp）；
 * 0.1 的 out_ring 已随 0.2.0.x 补票整体删除。
 * ════════════════════════════════════════════════════════════════════════ */
int64_t do_write(process* p, x64_standard_context_v2* frame)
{
    const uint64_t fd  = frame->rdi;
    const uint64_t uva = frame->rsi;
    const uint64_t len = frame->rdx;

    return do_write_vfs(p, fd, uva, len);
}


} // namespace usys_vfs
