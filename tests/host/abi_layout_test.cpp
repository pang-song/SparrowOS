// abi_layout_test.cpp — VFS UABI（结构体布局 + 常量值）宿主验收
//
// 被测：../include/abi/usercall_abi.h —— 内核与用户空间之间唯一的 ABI 契约头。
//   · 结构体字节布局按 Linux x86_64 锚定（struct stat / statfs / linux_dirent64）；
//   · O_* / AT_* / S_IF* / DT_* / errno 取值；
//   · syscall rax 编码（class + nr）往返。
//
// 头文件里已经有 static_assert 把同一组数字钉死在编译期；本文件在**运行时**
// 再打印并复核一遍，理由有两个：
//   1) 编译期断言失败只有一句 "static assertion failed"，看不出实际偏移是多少；
//      这里的失败行会把实测值打出来，便于定位是哪台工具链/哪个字段漂移；
//   2) 用户态 runtime 与内核共用这个头，宿主侧跑一遍是最便宜的三端同源检查。
//
// 只依赖 abi/usercall_abi.h + <cstdio> + <cstddef>：不链任何内核目标代码。
#include "abi/usercall_abi.h"

#include <cstddef>
#include <cstdio>

static int g_fail = 0;
static int g_pass = 0;

static void check(bool ok, const char* what)
{
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##ABI_LAYOUT_FAIL## %s\n", what);
    }
}

// 数值项复核：通过时静默，失败时连实测值一起打出来。
static void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##ABI_LAYOUT_FAIL## %s: got=%llu want=%llu\n", what,
                    (unsigned long long)got, (unsigned long long)want);
    }
}

static void check_i64(int64_t got, int64_t want, const char* what)
{
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##ABI_LAYOUT_FAIL## %s: got=%lld want=%lld\n", what,
                    (long long)got, (long long)want);
    }
}

// ── 结构体布局 ──
static void test_stat_layout()
{
    std::printf("sizeof(sparrow_timespec)        = %zu\n", sizeof(sparrow_timespec));
    std::printf("sizeof(sparrow_stat)            = %zu\n", sizeof(sparrow_stat));
    std::printf("  st_dev     %2zu  st_ino     %2zu  st_nlink  %2zu\n",
                offsetof(sparrow_stat, st_dev), offsetof(sparrow_stat, st_ino),
                offsetof(sparrow_stat, st_nlink));
    std::printf("  st_mode    %2zu  st_uid     %2zu  st_gid    %2zu\n",
                offsetof(sparrow_stat, st_mode), offsetof(sparrow_stat, st_uid),
                offsetof(sparrow_stat, st_gid));
    std::printf("  st_rdev    %2zu  st_size    %2zu  st_blksize %2zu\n",
                offsetof(sparrow_stat, st_rdev), offsetof(sparrow_stat, st_size),
                offsetof(sparrow_stat, st_blksize));
    std::printf("  st_blocks  %2zu  st_atim    %2zu  st_mtim   %2zu  st_ctim %2zu\n",
                offsetof(sparrow_stat, st_blocks), offsetof(sparrow_stat, st_atim),
                offsetof(sparrow_stat, st_mtim), offsetof(sparrow_stat, st_ctim));

    check_u64(sizeof(sparrow_timespec), 16, "sizeof(sparrow_timespec)");
    check_u64(offsetof(sparrow_timespec, tv_sec), 0, "offsetof(timespec, tv_sec)");
    check_u64(offsetof(sparrow_timespec, tv_nsec), 8, "offsetof(timespec, tv_nsec)");

    check_u64(sizeof(sparrow_stat), 144, "sizeof(sparrow_stat)");
    check_u64(offsetof(sparrow_stat, st_dev),     0,   "offsetof(stat, st_dev)");
    check_u64(offsetof(sparrow_stat, st_ino),     8,   "offsetof(stat, st_ino)");
    check_u64(offsetof(sparrow_stat, st_nlink),   16,  "offsetof(stat, st_nlink)");
    check_u64(offsetof(sparrow_stat, st_mode),    24,  "offsetof(stat, st_mode)");
    check_u64(offsetof(sparrow_stat, st_uid),     28,  "offsetof(stat, st_uid)");
    check_u64(offsetof(sparrow_stat, st_gid),     32,  "offsetof(stat, st_gid)");
    check_u64(offsetof(sparrow_stat, __pad0),     36,  "offsetof(stat, __pad0)");
    check_u64(offsetof(sparrow_stat, st_rdev),    40,  "offsetof(stat, st_rdev)");
    check_u64(offsetof(sparrow_stat, st_size),    48,  "offsetof(stat, st_size)");
    check_u64(offsetof(sparrow_stat, st_blksize), 56,  "offsetof(stat, st_blksize)");
    check_u64(offsetof(sparrow_stat, st_blocks),  64,  "offsetof(stat, st_blocks)");
    check_u64(offsetof(sparrow_stat, st_atim),    72,  "offsetof(stat, st_atim)");
    check_u64(offsetof(sparrow_stat, st_mtim),    88,  "offsetof(stat, st_mtim)");
    check_u64(offsetof(sparrow_stat, st_ctim),    104, "offsetof(stat, st_ctim)");
    check_u64(offsetof(sparrow_stat, __unused),   120, "offsetof(stat, __unused)");
}

static void test_statfs_layout()
{
    std::printf("sizeof(sparrow_statfs)          = %zu\n", sizeof(sparrow_statfs));
    std::printf("  f_type   %2zu  f_bsize  %2zu  f_blocks %2zu  f_bfree  %2zu\n",
                offsetof(sparrow_statfs, f_type), offsetof(sparrow_statfs, f_bsize),
                offsetof(sparrow_statfs, f_blocks), offsetof(sparrow_statfs, f_bfree));
    std::printf("  f_bavail %2zu  f_files  %2zu  f_ffree  %2zu  f_fsid   %2zu\n",
                offsetof(sparrow_statfs, f_bavail), offsetof(sparrow_statfs, f_files),
                offsetof(sparrow_statfs, f_ffree), offsetof(sparrow_statfs, f_fsid));
    std::printf("  f_namelen %2zu f_frsize %2zu f_flags  %2zu  f_spare  %2zu\n",
                offsetof(sparrow_statfs, f_namelen), offsetof(sparrow_statfs, f_frsize),
                offsetof(sparrow_statfs, f_flags), offsetof(sparrow_statfs, f_spare));

    check_u64(sizeof(sparrow_statfs), 120, "sizeof(sparrow_statfs)");
    check_u64(offsetof(sparrow_statfs, f_type),    0,  "offsetof(statfs, f_type)");
    check_u64(offsetof(sparrow_statfs, f_bsize),   8,  "offsetof(statfs, f_bsize)");
    check_u64(offsetof(sparrow_statfs, f_blocks),  16, "offsetof(statfs, f_blocks)");
    check_u64(offsetof(sparrow_statfs, f_bfree),   24, "offsetof(statfs, f_bfree)");
    check_u64(offsetof(sparrow_statfs, f_bavail),  32, "offsetof(statfs, f_bavail)");
    check_u64(offsetof(sparrow_statfs, f_files),   40, "offsetof(statfs, f_files)");
    check_u64(offsetof(sparrow_statfs, f_ffree),   48, "offsetof(statfs, f_ffree)");
    check_u64(offsetof(sparrow_statfs, f_fsid),    56, "offsetof(statfs, f_fsid)");
    check_u64(offsetof(sparrow_statfs, f_namelen), 64, "offsetof(statfs, f_namelen)");
    check_u64(offsetof(sparrow_statfs, f_frsize),  72, "offsetof(statfs, f_frsize)");
    check_u64(offsetof(sparrow_statfs, f_flags),   80, "offsetof(statfs, f_flags)");
    check_u64(offsetof(sparrow_statfs, f_spare),   88, "offsetof(statfs, f_spare)");
    // f_fsid 是两个 int32，不是 int64
    check_u64(sizeof(sparrow_statfs{}.f_fsid), 8, "sizeof(statfs.f_fsid)");
    check_u64(sizeof(sparrow_statfs{}.f_fsid.val[0]), 4, "sizeof(statfs.f_fsid.val[0])");
}

static void test_dirent_layout()
{
    std::printf("sizeof(sparrow_linux_dirent64)  = %zu (d_name 偏移 %zu)\n",
                sizeof(sparrow_linux_dirent64),
                offsetof(sparrow_linux_dirent64, d_name));

    check_u64(offsetof(sparrow_linux_dirent64, d_ino),    0,  "offsetof(dirent64, d_ino)");
    check_u64(offsetof(sparrow_linux_dirent64, d_off),    8,  "offsetof(dirent64, d_off)");
    check_u64(offsetof(sparrow_linux_dirent64, d_reclen), 16, "offsetof(dirent64, d_reclen)");
    check_u64(offsetof(sparrow_linux_dirent64, d_type),   18, "offsetof(dirent64, d_type)");
    check_u64(offsetof(sparrow_linux_dirent64, d_name),   19, "offsetof(dirent64, d_name)");
    // 柔性尾数组只占位 1 字节，结构体按 8 字节对齐收到 24
    check_u64(sizeof(sparrow_linux_dirent64), 24, "sizeof(dirent64)");
}

// ── 0.1 thread_spawn ABI 结构：cpu_mask 追加在末尾（2026-12-15，176 B）──
static void test_thread_ctx_layout()
{
    std::printf("sizeof(sparrow_thread_ctx)      = %zu (cpu_mask 偏移 %zu)\n",
                sizeof(sparrow_thread_ctx),
                offsetof(sparrow_thread_ctx, cpu_mask));

    check_u64(sizeof(sparrow_thread_ctx), 176, "sizeof(sparrow_thread_ctx)");
    check_u64(offsetof(sparrow_thread_ctx, rip),             0,   "offsetof(thread_ctx, rip)");
    check_u64(offsetof(sparrow_thread_ctx, rsp),             8,   "offsetof(thread_ctx, rsp)");
    check_u64(offsetof(sparrow_thread_ctx, fs_base),         16,  "offsetof(thread_ctx, fs_base)");
    check_u64(offsetof(sparrow_thread_ctx, gs_base),         24,  "offsetof(thread_ctx, gs_base)");
    check_u64(offsetof(sparrow_thread_ctx, clear_child_tid), 32,  "offsetof(thread_ctx, clear_child_tid)");
    check_u64(offsetof(sparrow_thread_ctx, rax),             40,  "offsetof(thread_ctx, rax)");
    check_u64(offsetof(sparrow_thread_ctx, r15),             152, "offsetof(thread_ctx, r15)");
    check_u64(offsetof(sparrow_thread_ctx, flags),           160, "offsetof(thread_ctx, flags)");
    check_u64(offsetof(sparrow_thread_ctx, reserved),        164, "offsetof(thread_ctx, reserved)");
    check_u64(offsetof(sparrow_thread_ctx, cpu_mask),        168, "offsetof(thread_ctx, cpu_mask)");
    check_u64(SPARROW_SPAWN_DETACHED,  0x1u, "SPARROW_SPAWN_DETACHED");
    check_u64(SPARROW_SPAWN_IMMEDIATE, 0x2u, "SPARROW_SPAWN_IMMEDIATE");
}

// ── 常量取值（抽查 + 全量关键项）──
static void test_constants()
{
    // S_IF*：0o170000 家族
    check_u64(S_IFMT,   0040000u + 0130000u, "S_IFMT");
    check_u64(S_IFDIR,  0040000u, "S_IFDIR");
    check_u64(S_IFREG,  0100000u, "S_IFREG");
    check_u64(S_IFLNK,  0120000u, "S_IFLNK");
    check_u64(S_IFCHR,  0020000u, "S_IFCHR");
    check_u64(S_IFBLK,  0060000u, "S_IFBLK");
    check_u64(S_IFIFO,  0010000u, "S_IFIFO");
    check_u64(S_IFSOCK, 0140000u, "S_IFSOCK");

    // 权限位
    check_u64(S_ISUID, 0004000u, "S_ISUID");
    check_u64(S_ISGID, 0002000u, "S_ISGID");
    check_u64(S_ISVTX, 0001000u, "S_ISVTX");
    check_u64(S_IRWXU, 00700u, "S_IRWXU");
    check_u64(S_IRUSR, 00400u, "S_IRUSR");
    check_u64(S_IWUSR, 00200u, "S_IWUSR");
    check_u64(S_IXUSR, 00100u, "S_IXUSR");
    check_u64(S_IRWXG, 00070u, "S_IRWXG");
    check_u64(S_IRGRP, 00040u, "S_IRGRP");
    check_u64(S_IWGRP, 00020u, "S_IWGRP");
    check_u64(S_IXGRP, 00010u, "S_IXGRP");
    check_u64(S_IRWXO, 00007u, "S_IRWXO");
    check_u64(S_IROTH, 00004u, "S_IROTH");
    check_u64(S_IWOTH, 00002u, "S_IWOTH");
    check_u64(S_IXOTH, 00001u, "S_IXOTH");

    // 类型判据（inline 谓词）
    check(SPARROW_S_ISDIR(S_IFDIR | 0755), "SPARROW_S_ISDIR(dir|0755)");
    check(!SPARROW_S_ISDIR(S_IFREG | 0644), "!SPARROW_S_ISDIR(reg|0644)");
    check(SPARROW_S_ISREG(S_IFREG | 0644), "SPARROW_S_ISREG(reg|0644)");
    check(!SPARROW_S_ISREG(S_IFDIR), "!SPARROW_S_ISREG(dir)");
    check(SPARROW_S_ISLNK(S_IFLNK | 0777), "SPARROW_S_ISLNK(lnk|0777)");
    check(!SPARROW_S_ISLNK(S_IFREG), "!SPARROW_S_ISLNK(reg)");
    check(SPARROW_S_ISBLK(S_IFBLK | 0600), "SPARROW_S_ISBLK(blk|0600)");
    check(!SPARROW_S_ISBLK(S_IFCHR | 0600), "!SPARROW_S_ISBLK(chr)");

    // 0.2.2.5 常量（兼容增补，不动 major）
    check_u64(LINUX_NR_IOCTL, 16, "LINUX_NR_IOCTL");
    check_u64(LINUX_NR_MSYNC, 26, "LINUX_NR_MSYNC");
    check_u64(LINUX_NR_MKNOD, 133, "LINUX_NR_MKNOD");
    check_u64(USER_MAP_NORESERVE, 0x4000, "USER_MAP_NORESERVE");
    check_u64(MS_ASYNC, 1, "MS_ASYNC");
    check_u64(MS_INVALIDATE, 2, "MS_INVALIDATE");
    check_u64(MS_SYNC, 4, "MS_SYNC");
    check_u64(BLKSSZGET, 0x1268, "BLKSSZGET");
    check_u64(BLKGETSIZE64, 0x80081272, "BLKGETSIZE64");

    // open flags（x86_64）
    check_u64(O_ACCMODE,   0x3,     "O_ACCMODE");
    check_u64(O_RDONLY,    0x0,     "O_RDONLY");
    check_u64(O_WRONLY,    0x1,     "O_WRONLY");
    check_u64(O_RDWR,      0x2,     "O_RDWR");
    check_u64(O_CREAT,     0x40,    "O_CREAT");
    check_u64(O_EXCL,      0x80,    "O_EXCL");
    check_u64(O_NOCTTY,    0x100,   "O_NOCTTY");
    check_u64(O_TRUNC,     0x200,   "O_TRUNC");
    check_u64(O_APPEND,    0x400,   "O_APPEND");
    check_u64(O_NONBLOCK,  0x800,   "O_NONBLOCK");
    check_u64(O_DIRECT,    0x4000,  "O_DIRECT");
    check_u64(O_DIRECTORY, 0x10000, "O_DIRECTORY");
    check_u64(O_NOFOLLOW,  0x20000, "O_NOFOLLOW");
    check_u64(O_CLOEXEC,   0x80000, "O_CLOEXEC");
    check_u64(O_PATH,      0x200000, "O_PATH");
    // O_TMPFILE == __O_TMPFILE(0x400000) | O_DIRECTORY
    check_u64(O_TMPFILE,   0x400000 | O_DIRECTORY, "O_TMPFILE");

    // AT_*
    check_i64(AT_FDCWD, -100, "AT_FDCWD");
    check_u64(AT_SYMLINK_NOFOLLOW, 0x100,  "AT_SYMLINK_NOFOLLOW");
    check_u64(AT_REMOVEDIR,        0x200,  "AT_REMOVEDIR");
    check_u64(AT_NO_AUTOMOUNT,     0x800,  "AT_NO_AUTOMOUNT");
    check_u64(AT_EMPTY_PATH,       0x1000, "AT_EMPTY_PATH");

    // rename / fallocate / seek
    check_u64(RENAME_NOREPLACE, 1, "RENAME_NOREPLACE");
    check_u64(RENAME_EXCHANGE,  2, "RENAME_EXCHANGE");
    check_u64(RENAME_WHITEOUT,  4, "RENAME_WHITEOUT");
    check_u64(FALLOC_FL_KEEP_SIZE,      1,    "FALLOC_FL_KEEP_SIZE");
    check_u64(FALLOC_FL_PUNCH_HOLE,     2,    "FALLOC_FL_PUNCH_HOLE");
    check_u64(FALLOC_FL_COLLAPSE_RANGE, 8,    "FALLOC_FL_COLLAPSE_RANGE");
    check_u64(FALLOC_FL_ZERO_RANGE,     0x10, "FALLOC_FL_ZERO_RANGE");
    check_u64(FALLOC_FL_INSERT_RANGE,   0x20, "FALLOC_FL_INSERT_RANGE");
    check_i64(SEEK_SET, 0, "SEEK_SET");
    check_i64(SEEK_CUR, 1, "SEEK_CUR");
    check_i64(SEEK_END, 2, "SEEK_END");

    // d_type
    check_u64(DT_UNKNOWN, 0,  "DT_UNKNOWN");
    check_u64(DT_FIFO,    1,  "DT_FIFO");
    check_u64(DT_CHR,     2,  "DT_CHR");
    check_u64(DT_DIR,     4,  "DT_DIR");
    check_u64(DT_BLK,     6,  "DT_BLK");
    check_u64(DT_REG,     8,  "DT_REG");
    check_u64(DT_LNK,     10, "DT_LNK");
    check_u64(DT_SOCK,    12, "DT_SOCK");

    // VFS errno（与 asm-generic/errno*.h 对表）
    check_i64(EPERM_V,        1,  "EPERM_V");
    check_i64(ENOENT_V,       2,  "ENOENT_V");
    check_i64(EINTR_V,        4,  "EINTR_V");
    check_i64(EIO_V,          5,  "EIO_V");
    check_i64(ENXIO_V,        6,  "ENXIO_V");
    check_i64(ENOEXEC_V,      8,  "ENOEXEC_V");
    check_i64(EACCES_V,       13, "EACCES_V");
    check_i64(EBUSY_V,        16, "EBUSY_V");
    check_i64(EEXIST_V,       17, "EEXIST_V");
    check_i64(EXDEV_V,        18, "EXDEV_V");
    check_i64(ENODEV_V,       19, "ENODEV_V");
    check_i64(ENOTDIR_V,      20, "ENOTDIR_V");
    check_i64(EISDIR_V,       21, "EISDIR_V");
    check_i64(ENFILE_V,       23, "ENFILE_V");
    check_i64(EMFILE_V,       24, "EMFILE_V");
    check_i64(ENOTTY_V,       25, "ENOTTY_V");
    check_i64(EFBIG_V,        27, "EFBIG_V");
    check_i64(ENOSPC_V,       28, "ENOSPC_V");
    check_i64(EROFS_V,        30, "EROFS_V");
    check_i64(EMLINK_V,       31, "EMLINK_V");
    check_i64(EPIPE_V,        32, "EPIPE_V");
    check_i64(ERANGE_V,       34, "ERANGE_V");
    check_i64(ENAMETOOLONG_V, 36, "ENAMETOOLONG_V");
    check_i64(ENOTEMPTY_V,    39, "ENOTEMPTY_V");
    check_i64(ELOOP_V,        40, "ELOOP_V");
    check_i64(EOVERFLOW_V,    75, "EOVERFLOW_V");

    // 既有 errno 不得被覆盖（回归锚点）
    check_i64(EBADF_V,      9,   "EBADF_V");
    check_i64(EAGAIN_V,     11,  "EAGAIN_V");
    check_i64(ENOMEM_V,     12,  "ENOMEM_V");
    check_i64(EFAULT_V,     14,  "EFAULT_V");
    check_i64(EINVAL_V,     22,  "EINVAL_V");
    check_i64(ENOSYS_V,     38,  "ENOSYS_V");
    check_i64(EOPNOTSUPP_V, 95,  "EOPNOTSUPP_V");
    check_i64(ETIMEDOUT_V,  110, "ETIMEDOUT_V");
}

// ── 调用号去 class 位后的 rodata 调用类型表（2026-12-19 ABI 重整）──
static void test_syscall_class_table()
{
    std::printf("SPARROW_SYSCALL_CLASS_TABLE_SIZE = 0x%x (%u B)\n",
                (unsigned)SPARROW_SYSCALL_CLASS_TABLE_SIZE,
                (unsigned)SPARROW_SYSCALL_CLASS_TABLE_SIZE);
    check_u64(SPARROW_SYSCALL_CLASS_TABLE_SIZE, 0x2000u,
              "SPARROW_SYSCALL_CLASS_TABLE_SIZE == 8 KiB");

    // 每个已定义调用号绑死的 class（与 dispatcher/SHADOW 表逐项核对）。
    struct {
        uint64_t    nr;
        uint64_t    cls;
        const char* name;
    } const cases[] = {
        { LINUX_NR_READ,         SPARROW_SC_SHADOW, "class(READ)" },
        { LINUX_NR_WRITE,        SPARROW_SC_SHADOW, "class(WRITE)" },
        { LINUX_NR_CLOSE,        SPARROW_SC_SHADOW, "class(CLOSE)" },
        { LINUX_NR_FSTAT,        SPARROW_SC_SHADOW, "class(FSTAT)" },
        { LINUX_NR_LSEEK,        SPARROW_SC_SHADOW, "class(LSEEK)" },
        { LINUX_NR_MMAP,         SPARROW_SC_SHADOW, "class(MMAP)" },
        { LINUX_NR_MPROTECT,     SPARROW_SC_SHADOW, "class(MPROTECT)" },
        { LINUX_NR_MUNMAP,       SPARROW_SC_SHADOW, "class(MUNMAP)" },
        { LINUX_NR_BRK,          SPARROW_SC_SHADOW, "class(BRK)" },
        { LINUX_NR_IOCTL,        SPARROW_SC_SHADOW, "class(IOCTL)" },
        { LINUX_NR_PREAD,        SPARROW_SC_SHADOW, "class(PREAD)" },
        { LINUX_NR_PWRITE,       SPARROW_SC_SHADOW, "class(PWRITE)" },
        { LINUX_NR_MSYNC,        SPARROW_SC_SHADOW, "class(MSYNC)" },
        { LINUX_NR_FSYNC,        SPARROW_SC_SHADOW, "class(FSYNC)" },
        { LINUX_NR_TRUNCATE,     SPARROW_SC_SHADOW, "class(TRUNCATE)" },
        { LINUX_NR_FTRUNCATE,    SPARROW_SC_SHADOW, "class(FTRUNCATE)" },
        { LINUX_NR_GETCWD,       SPARROW_SC_SHADOW, "class(GETCWD)" },
        { LINUX_NR_CHDIR,        SPARROW_SC_SHADOW, "class(CHDIR)" },
        { LINUX_NR_RENAME,       SPARROW_SC_SHADOW, "class(RENAME)" },
        { LINUX_NR_MKDIR,        SPARROW_SC_SHADOW, "class(MKDIR)" },
        { LINUX_NR_MKNOD,        SPARROW_SC_SHADOW, "class(MKNOD)" },
        { LINUX_NR_RMDIR,        SPARROW_SC_SHADOW, "class(RMDIR)" },
        { LINUX_NR_LINK,         SPARROW_SC_SHADOW, "class(LINK)" },
        { LINUX_NR_UNLINK,       SPARROW_SC_SHADOW, "class(UNLINK)" },
        { LINUX_NR_SYMLINK,      SPARROW_SC_SHADOW, "class(SYMLINK)" },
        { LINUX_NR_READLINK,     SPARROW_SC_SHADOW, "class(READLINK)" },
        { LINUX_NR_STATFS,       SPARROW_SC_SHADOW, "class(STATFS)" },
        { LINUX_NR_GETDENTS64,   SPARROW_SC_SHADOW, "class(GETDENTS64)" },
        { LINUX_NR_OPENAT,       SPARROW_SC_SHADOW, "class(OPENAT)" },
        { LINUX_NR_NEWFSTATAT,   SPARROW_SC_SHADOW, "class(NEWFSTATAT)" },
        { LINUX_NR_FALLOCATE,    SPARROW_SC_SHADOW, "class(FALLOCATE)" },
        { LINUX_NR_ARCH_PRCTL,   SPARROW_SC_FAST,   "class(ARCH_PRCTL)" },
        { LINUX_NR_NANOSLEEP,    SPARROW_SC_BLOCK,  "class(NANOSLEEP)" },
        { LINUX_NR_EXIT,         SPARROW_SC_BLOCK,  "class(EXIT)" },
        { LINUX_NR_EXIT_GROUP,   SPARROW_SC_BLOCK,  "class(EXIT_GROUP)" },
        { SPARROW_NR_FUTEX_WAIT, SPARROW_SC_BLOCK,  "class(FUTEX_WAIT)" },
        { SPARROW_NR_FUTEX_WAKE, SPARROW_SC_SHADOW, "class(FUTEX_WAKE)" },
        { SPARROW_NR_THREAD_SPAWN, SPARROW_SC_SHADOW, "class(THREAD_SPAWN)" },
    };
    for (const auto& c : cases) {
        check_u64(c.nr < SPARROW_SYSCALL_CLASS_TABLE_SIZE, 1, c.name);
        check_u64(sparrow_syscall_class_of(c.nr), c.cls, c.name);
        check_u64(SPARROW_SYSCALL_CLASS_TABLE[c.nr], c.cls, c.name);
    }

    // 未使用槽位必须为保护值 3，不能是默认 0（FAST）；高 6 位保留全 0。
    for (uint64_t nr = 0; nr < SPARROW_SYSCALL_CLASS_TABLE_SIZE; ++nr) {
        const uint8_t e = SPARROW_SYSCALL_CLASS_TABLE[nr];
        if ((e & 0xFCu) != 0) {
            check(false, "class table bits[7:2] must stay zero");
            break;
        }
    }
    check_u64(SPARROW_SYSCALL_CLASS_TABLE[2], SPARROW_SC_RSVD, "unused nr 2 == RSVD");
    check_u64(SPARROW_SYSCALL_CLASS_TABLE[0x1000], SPARROW_SC_RSVD, "unused nr 0x1000 == RSVD");
    check_u64(SPARROW_SYSCALL_CLASS_TABLE[0x1FFF], SPARROW_SC_RSVD, "unused nr 0x1FFF == RSVD");
    check_u64(SPARROW_SYSCALL_CLASS_TABLE[SPARROW_NR_FUTEX_WAIT], SPARROW_SC_BLOCK,
              "FUTEX_WAIT slot == BLOCK");

    // 越界 nr 安全 fail-closed 为 RSVD（32/64 位任意值都不得越界读表）。
    check_u64(sparrow_syscall_class_table_entry(SPARROW_SYSCALL_CLASS_TABLE_SIZE),
              SPARROW_SC_RSVD, "entry(0x2000) == RSVD");
    check_u64(sparrow_syscall_class_of(SPARROW_SYSCALL_CLASS_TABLE_SIZE),
              SPARROW_SC_RSVD, "class_of(0x2000) == RSVD");
    check_u64(sparrow_syscall_class_of(0xFFFFFFFFFFFFFFFFull),
              SPARROW_SC_RSVD, "class_of(UINT64_MAX) == RSVD");
    // 旧编码（class 左移 62）现在是一个巨大的 nr → 越界 → ENOSYS。
    check_u64(sparrow_syscall_class_of(0x4000000000000001ull),
              SPARROW_SC_RSVD, "old enc(SHADOW,1) fails closed to RSVD");
}

int main()
{
    test_stat_layout();
    test_statfs_layout();
    test_dirent_layout();
    test_thread_ctx_layout();
    test_constants();
    test_syscall_class_table();

    if (g_fail == 0) {
        std::printf("abi_layout_test: pass=%d fail=0\n", g_pass);
        std::printf("##ABI_LAYOUT_PASS##\n");
        return 0;
    }

    std::printf("abi_layout_test: pass=%d fail=%d\n", g_pass, g_fail);
    std::printf("##ABI_LAYOUT_FAIL## %d check(s) failed\n", g_fail);
    return 1;
}
