#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * userland/0.1/include/user_errno.h — 0.1 线程私有 errno
 *
 * 2026-12-17 设计方拍板（userland_runtime_wheels_draft.md §5.2 / §8-5）：
 *   · errno 走 `__errno_location()` 宏展开：`#define errno (*__errno_location())`；
 *   · 实现是 TLS 里的线程私有 int（初始 0），
 *     `__errno_location()` 返回其地址；
 *   · **不改变**既有 user_* 裸 shim 的「成功非负 / 失败 -errno」契约
 *     （调用方仍直接比较 -EINVAL_V 等）；POSIX 风格 errno 留给后续 VFS/stdio
 *     薄封装。工具轮子（如 strtol 溢出）按 POSIX 置 errno。
 *   · 常量名直接暴露 ABI 头的 *_V 值，避免 app 写 _V 后缀。
 * ──────────────────────────────────────────────────────────────────────── */

#include "user_runtime.h"        /* ABI 常量（ERRNO_*_V）来自 abi/usercall_abi.h */

#ifdef __cplusplus
extern "C" {
#endif

/* 当前线程 errno 的地址（永不为空，指向已初始化 TLS 中的 int）。 */
int* __errno_location(void);

#ifdef __cplusplus
}
#endif

#define errno (*__errno_location())

/* 常用 errno 名（值来自 abi/usercall_abi.h，避免重复手抄）。 */
#define EPERM        EPERM_V
#define ENOENT       ENOENT_V
#define EINTR        EINTR_V
#define EIO          EIO_V
#define ENXIO        ENXIO_V
#define ENOEXEC      ENOEXEC_V
#define EBADF        EBADF_V
#define EAGAIN       EAGAIN_V
#define ENOMEM       ENOMEM_V
#define EACCES       EACCES_V
#define EFAULT       EFAULT_V
#define EBUSY        EBUSY_V
#define EEXIST       EEXIST_V
#define EXDEV        EXDEV_V
#define ENODEV       ENODEV_V
#define ENOTDIR      ENOTDIR_V
#define EISDIR       EISDIR_V
#define EINVAL       EINVAL_V
#define ENFILE       ENFILE_V
#define EMFILE       EMFILE_V
#define ENOTTY       ENOTTY_V
#define EFBIG        EFBIG_V
#define ENOSPC       ENOSPC_V
#define EROFS        EROFS_V
#define EMLINK       EMLINK_V
#define EPIPE        EPIPE_V
#define ERANGE       ERANGE_V
#define ENAMETOOLONG ENAMETOOLONG_V
#define ENOSYS       ENOSYS_V
#define ENOTEMPTY    ENOTEMPTY_V
#define ELOOP        ELOOP_V
#define EOVERFLOW    EOVERFLOW_V
#define EOPNOTSUPP   EOPNOTSUPP_V
#define ETIMEDOUT    ETIMEDOUT_V
