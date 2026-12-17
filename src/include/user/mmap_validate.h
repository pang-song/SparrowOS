#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * user/mmap_validate.h — mmap 纯参数 / 文件访问模式校验（宿主可测）
 *
 * 从 user/syscall.cpp 的 mmap_check 抽出，只依赖 abi/usercall_abi.h，
 * 不碰进程 / fd 表 / 内核锁；这样宿主单测可以直接覆盖 flags/prot/offset/
 * fd 边界与文件模式规则，syscall.cpp 只保留 fd 表解析和安装编排。
 *
 * 校验顺序（0.2.2 第二阶段收口，Linux 习惯 + 本内核 errno 矩阵）：
 *   1) length==0 → EINVAL；length / 页数溢出 → ENOMEM；
 *   2) prot 白名单（R/W/X，未知位 EINVAL）；
 *   3) flags 白名单（SHARED/PRIVATE/FIXED/ANONYMOUS/NORESERVE，未知位 EINVAL）；
 *   4) PRIVATE / SHARED 必须恰好一个（同时有/都没有 → EINVAL）；
 *   5) offset 必须页对齐（EINVAL）；
 *   6) anon：fd 必须 -1 且 offset==0（EINVAL）；file：fd 必须落在 int 合法
 *      编号空间（负值 / 越界 → EBADF）；
 *   7) MAP_FIXED → EOPNOTSUPP；MAP_SHARED|MAP_ANONYMOUS → EOPNOTSUPP；
 *      文件 MAP_SHARED 允许（0.2.2 第四阶段，绑 inode host 页缓存）；
 *   8) hint addr：非页对齐 → EINVAL，越用户低半区 → ENOMEM。
 * 文件 fd 表解析（坏 fd → EBADF）与 inode 类型/打开模式检查在 syscall 侧
 * 拿到 file_t 后调用 usys_mmap_check_file（本头纯函数，可宿主测）：
 *   · REG / BLK 允许（0.2.2.5 S3 放开块设备）；DIR → EINVAL；其余特殊 → ENODEV；
 *   · PROT_READ 需要 fd 可读（O_RDONLY/O_RDWR），否则 EACCES；
 *   · MAP_SHARED+PROT_WRITE 需要 fd 可写（O_WRONLY/O_RDWR），否则 EACCES；
 *     MAP_PRIVATE+PROT_WRITE 按 Linux 不要求 fd 可写（写只进私有副本）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

#include "abi/usercall_abi.h"
#include "ummu/process_vm_table.h"   /* USER_VA_ARENA_TOP（用户低半区上界） */

namespace usys_mmap {

inline constexpr uint64_t kPageSize = SPARROW_PAGE_SIZE;
inline constexpr uint64_t kPageMask = SPARROW_PAGE_MASK;
inline constexpr uint64_t kFdLimit  = 0x80000000ull;

struct args {
    uint64_t addr   = 0;
    uint64_t length = 0;
    uint64_t prot   = 0;
    uint64_t flags  = 0;
    uint64_t fd     = 0;
    uint64_t offset = 0;
};

struct plan {
    uint64_t npages      = 0;
    uint64_t bytes       = 0;
    uint64_t prot_bits   = 0;
    uint64_t offset      = 0;
    int      fd          = -1;
    bool     file_backed = false;
    bool     shared      = false;
};

/* 纯参数校验：成功返回 0 并填 plan；失败返回负 errno（不写日志）。 */
inline int64_t validate_args(const args& a, plan* out)
{
    if (out == nullptr) return -EINVAL_V;
    *out = plan{};

    if (a.length == 0) return -EINVAL_V;
    if (a.length > UINT64_MAX - kPageMask) return -ENOMEM_V;
    const uint64_t npages = (a.length + kPageMask) >> 12;
    if (npages == 0 || npages > (UINT64_MAX >> 12)) return -ENOMEM_V;
    const uint64_t bytes = npages << 12;

    if (a.prot & ~(USER_PROT_READ | USER_PROT_WRITE | USER_PROT_EXEC))
        return -EINVAL_V;

    const uint64_t known_flags = USER_MAP_SHARED | USER_MAP_PRIVATE |
                                 USER_MAP_FIXED | USER_MAP_ANONYMOUS |
                                 USER_MAP_NORESERVE;
    if (a.flags & ~known_flags) return -EINVAL_V;

    const bool want_private = (a.flags & USER_MAP_PRIVATE) != 0;
    const bool want_shared  = (a.flags & USER_MAP_SHARED) != 0;
    if (want_private == want_shared) return -EINVAL_V;

    if ((a.offset & kPageMask) != 0) return -EINVAL_V;

    const bool is_anon = (a.flags & USER_MAP_ANONYMOUS) != 0;
    if (is_anon) {
        if (static_cast<int64_t>(a.fd) != -1 || a.offset != 0)
            return -EINVAL_V;
    } else {
        /* 文件映射：fd 必须是 int 可表示的非负号（-1/负数/越界 → EBADF）。 */
        if (static_cast<int64_t>(a.fd) < 0 || a.fd >= kFdLimit)
            return -EBADF_V;
    }

    if (a.flags & USER_MAP_FIXED) return -EOPNOTSUPP_V;
    /* anon shared 仍不支持；文件 MAP_SHARED 已开放（绑 inode 页缓存）。 */
    if (want_shared && is_anon) return -EOPNOTSUPP_V;

    if (a.addr != 0) {
        if ((a.addr & kPageMask) != 0) return -EINVAL_V;
        if (a.addr >= USER_VA_ARENA_TOP ||
            bytes > USER_VA_ARENA_TOP - a.addr)
            return -ENOMEM_V;
    }

    out->npages      = npages;
    out->bytes       = bytes;
    out->prot_bits   = a.prot;
    out->offset      = a.offset;
    out->fd          = is_anon ? -1 : static_cast<int>(a.fd);
    out->file_backed = !is_anon;
    out->shared      = want_shared;
    return 0;
}

/* 已解析 file 的 inode 类型 + 打开模式校验（Linux access mode 口径；
 * 不涉及 uid/gid 权限补课）。成功返回 0，失败返回负 errno。 */
inline int64_t check_file(uint32_t i_mode, uint32_t f_flags,
                          uint64_t map_flags, uint64_t prot_bits)
{
    if (!SPARROW_S_ISREG(i_mode) && !SPARROW_S_ISBLK(i_mode)) {
        if (SPARROW_S_ISDIR(i_mode)) return -EINVAL_V;
        return -ENODEV_V;
    }

    const uint32_t accmode = f_flags & O_ACCMODE;
    const bool readable = (accmode == O_RDONLY) || (accmode == O_RDWR);
    const bool writable = (accmode == O_WRONLY) || (accmode == O_RDWR);

    if ((prot_bits & USER_PROT_READ) && !readable) return -EACCES_V;
    if ((map_flags & USER_MAP_SHARED) && (prot_bits & USER_PROT_WRITE) &&
        !writable)
        return -EACCES_V;
    return 0;
}

}  // namespace usys_mmap
