/*
 * userland/0.1/runtime/syscall_abi.cpp —— 0.1 自建 runtime 的 ABI 锚点与 syscall shim
 *
 * 2026-12-17 W1（Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md §4.3）：
 * 0.0 完全抛弃，0.1 不再编译 userland/0.0/runtime/runtime.cpp。本文件承接
 * 其中全部 user_* 裸系统调用 shim、syscall6 搬运层与 uabi_rw_anchor；
 * 内存原语迁入 string.cpp，入口迁入 crt0.cpp。
 *
 * 契约不变：int $227，参数 SysV 六寄存器 rdi/rsi/rdx/rcx/r8/r9，rax 进 rax 出；
 * 成功非负、失败 -errno（调用方按有符号 long/int 判定）。
 * 调用号 / ABI 常量来自 abi/usercall_abi.h（rax 只传纯 nr，不编码 class）。
 */

#include "user_runtime.h"

using u8 = unsigned char;
using u64 = unsigned long;

/* 0. ABI 锚点：保证 RW PT_LOAD 的 MemSiz 恒 > 0                        */
/* ------------------------------------------------------------------ */
/* user_std.ld 的 data LOAD 只收 .data / .got / .bss。纯 .rodata 程序可能
 * 一个字节都不落 RW 段，ld 于是产出 memsz=0 的 PT_LOAD（加载器与
 * check_elf.sh 都按「空段拒绝」处理）。这里的 1 字节 .bss 哨兵把 RW 段
 * 钉成恒非空——它是 runtime 的 ABI 锚点，不是业务数据。
 * （ucongruent / ucompat 用宽松脚本，也共享同一 runtime，同样受益。） */
extern "C" __attribute__((used)) char uabi_rw_anchor = 0;

/* ------------------------------------------------------------------ */
/* 2. 系统调用 shim（int $227）                                         */
/* ------------------------------------------------------------------ */
namespace {

/* 六个参数全用：rax[63:0] 就是完整调用号 nr（调用类型由内核 rodata 表按 nr
 * 绑定，用户侧不再编码 class）。用显式寄存器变量，防止编译器把 rcx/r8/r9
 * 挪走（它们同时是参数寄存器和潜在的临时寄存器）。 */
long syscall6(u64 nr, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5)
{
    register u64 r_rax asm("rax") = nr;
    register u64 r_rdi asm("rdi") = a0;
    register u64 r_rsi asm("rsi") = a1;
    register u64 r_rdx asm("rdx") = a2;
    register u64 r_rcx asm("rcx") = a3;
    register u64 r_r8  asm("r8")  = a4;
    register u64 r_r9  asm("r9")  = a5;

    asm volatile("int $227"
                 : "+r"(r_rax)
                 : "r"(r_rdi), "r"(r_rsi), "r"(r_rdx),
                   "r"(r_rcx), "r"(r_r8),  "r"(r_r9)
                 : "memory", "cc");
    return (long)r_rax;
}

}  /* namespace */

/* ── 用户串不再需要驻地化（2026-12-14 设计方拍板 P1）────────────────
 *
 * 内核 `user_mem::read_span / write_span` 已在 PTE 缺失时同步补页
 * （ummu_ensure_page，复用 #PF 取页核心）。ELF PT_LOAD 虽然是懒映射，
 * 但 copy_cstr 读路径第一次碰到未驻留页时由内核补上，不再要求用户态先
 * 逐字节 touch。历史兜底 `uabi_touch_cstr` 已删除；数据缓冲也不再需要
 * pre_touch。见 Docs/SparrowOS_user_call/user_mem_faultin_draft.md。 */

extern "C" long user_mmap(void* addr, unsigned long length, unsigned long prot,
                          unsigned long flags, long fd, unsigned long offset)
{
    return syscall6(UABI_SYS_MMAP, (u64)addr, (u64)length, (u64)prot,
                    (u64)flags, (u64)fd, (u64)offset);
}

extern "C" long user_munmap(void* addr, unsigned long length)
{
    return syscall6(UABI_SYS_MUNMAP, (u64)addr, (u64)length, 0, 0, 0, 0);
}

extern "C" int user_mprotect(void* addr, unsigned long length, unsigned long prot)
{
    return (int)syscall6(UABI_SYS_MPROTECT, (u64)addr, (u64)length, (u64)prot,
                         0, 0, 0);
}

extern "C" void* user_brk(void* addr)
{
    /* rax 出参按指针宽度原样透传：成功是新 break，失败是 -errno 位型。 */
    return (void*)syscall6(UABI_SYS_BRK, (u64)addr, 0, 0, 0, 0, 0);
}

extern "C" long user_nanosleep(unsigned long ns)
{
    return syscall6(UABI_SYS_NANOSLEEP, (u64)ns, 0, 0, 0, 0, 0);
}

/* v0.1 write（class 1 SHADOW）：rdi=fd rsi=buf rdx=len。
 * 返回被接受的字节数（可能 short write）或 -errno。 */
extern "C" long user_write(int fd, const void* buf, unsigned long len)
{
    return syscall6(UABI_SYS_WRITE, (u64)(long)fd, (u64)buf, (u64)len,
                    0, 0, 0);
}

extern "C" [[noreturn]] void user_exit(int status)
{
    (void)syscall6(UABI_SYS_EXIT, (u64)(long)status, 0, 0, 0, 0, 0);
    /* exit 永不返回；真回来了说明内核 dispatcher 坏了，直接 ud2 留现场。 */
    __builtin_unreachable();
}

/* v0.1 exit_group（class 2 BLOCK，nr=231）：单进程模型下与 exit 同义，
 * 复用内核 do_exit。真实 musl 程序用它收尾。 */
extern "C" [[noreturn]] void user_exit_group(int status)
{
    (void)syscall6(UABI_SYS_EXIT_GROUP, (u64)(long)status, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}

/* ------------------------------------------------------------------ */
/* 2b. VFS shim（0.2.0.1，class 1 SHADOW，第六参恒 0）                  */
/* ------------------------------------------------------------------ */

/* openat(257)：rdi=dirfd rsi=path rdx=flags rcx=mode。
 * dirfd 按有符号 int 收（AT_FDCWD = -100），送内核前转 (u64)(long)，
 * 保持位型而不是把负数变成巨大的无符号值差一。 */
extern "C" long user_openat(int dirfd, const char* path,
                            unsigned long flags, unsigned long mode)
{
    return syscall6(UABI_SYS_OPENAT, (u64)(long)dirfd, (u64)path,
                    (u64)flags, (u64)mode, 0, 0);
}

extern "C" long user_read(int fd, void* buf, unsigned long n)
{
    return syscall6(UABI_SYS_READ, (u64)(long)fd, (u64)buf, (u64)n, 0, 0, 0);
}

extern "C" long user_close(int fd)
{
    return syscall6(UABI_SYS_CLOSE, (u64)(long)fd, 0, 0, 0, 0, 0);
}

/* lseek(8)：rdi=fd rsi=off(int64 有符号) rdx=whence。 */
extern "C" long user_lseek(int fd, long off, int whence)
{
    return syscall6(UABI_SYS_LSEEK, (u64)(long)fd, (u64)off,
                    (u64)(long)whence, 0, 0, 0);
}

/* fstat(5)：rdi=fd rsi=用户 sparrow_stat*。内核按 144 B 契约布局拷出。 */
extern "C" long user_fstat(int fd, struct sparrow_stat* st)
{
    return syscall6(UABI_SYS_FSTAT, (u64)(long)fd, (u64)st, 0, 0, 0, 0);
}

/* chdir(80)：rdi=path。成功 0；失败 -errno。 */
extern "C" long user_chdir(const char* path)
{
    return syscall6(UABI_SYS_CHDIR, (u64)path, 0, 0, 0, 0, 0);
}

/* getcwd(79)：rdi=buf rsi=size。成功返回含 NUL 的字节数。 */
extern "C" long user_getcwd(char* buf, unsigned long size)
{
    return syscall6(UABI_SYS_GETCWD, (u64)buf, (u64)size, 0, 0, 0, 0);
}

/* ------------------------------------------------------------------ */
/* 2c. 0.2.0.2 单路径命名空间（class 1 SHADOW，第六参恒 0）             */
/* ------------------------------------------------------------------ */

/* mkdir(83)：rdi=path rsi=mode。mode 只落字段，不做权限判定（D-a）。 */
extern "C" int user_mkdir(const char* path, unsigned long mode)
{
    return (int)syscall6(UABI_SYS_MKDIR, (u64)path, (u64)mode, 0, 0, 0, 0);
}

/* mknod(133)：rdi=path rsi=mode rdx=dev。dev 超 32-bit 由内核判 -EINVAL。 */
extern "C" int user_mknod(const char* path, unsigned long mode, unsigned long dev)
{
    return (int)syscall6(UABI_SYS_MKNOD, (u64)path, (u64)mode, (u64)dev, 0, 0, 0);
}

/* rmdir(84)：rdi=path。成功 0，失败 -errno。 */
extern "C" int user_rmdir(const char* path)
{
    return (int)syscall6(UABI_SYS_RMDIR, (u64)path, 0, 0, 0, 0, 0);
}

/* unlink(87)：rdi=path。成功 0，失败 -errno。 */
extern "C" int user_unlink(const char* path)
{
    return (int)syscall6(UABI_SYS_UNLINK, (u64)path, 0, 0, 0, 0, 0);
}

/* ------------------------------------------------------------------ */
/* 2d. 0.2.0.2 双路径（class 1 SHADOW，第六参恒 0）                     */
/* ------------------------------------------------------------------ */

/* rename(82)：rdi=oldpath rsi=newpath。rename(82) 无 flags 参数，
 * 内核侧 flags 恒 0（不扩 renameat2）。成功 0，失败 -errno。 */
extern "C" int user_rename(const char* oldpath, const char* newpath)
{
    return (int)syscall6(UABI_SYS_RENAME, (u64)oldpath, (u64)newpath, 0, 0, 0, 0);
}

/* link(86)：rdi=oldpath rsi=newpath。成功 0，失败 -errno。 */
extern "C" int user_link(const char* oldpath, const char* newpath)
{
    return (int)syscall6(UABI_SYS_LINK, (u64)oldpath, (u64)newpath, 0, 0, 0, 0);
}

/* symlink(88)：rdi=target rsi=linkpath（顺序与 Linux 一致）。
 * target 是链接内容（不要求存在）；linkpath 相对 cwd 解析。 */
extern "C" int user_symlink(const char* target, const char* linkpath)
{
    return (int)syscall6(UABI_SYS_SYMLINK, (u64)target, (u64)linkpath, 0, 0, 0, 0);
}

/* readlink(89)：rdi=path rsi=buf rdx=bufsiz。
 * 返回实际拷贝字节数（**不追加 NUL**），失败 -errno。 */
extern "C" long user_readlink(const char* path, char* buf, unsigned long bufsiz)
{
    return syscall6(UABI_SYS_READLINK, (u64)path, (u64)buf, (u64)bufsiz, 0, 0, 0);
}

/* ------------------------------------------------------------------ */
/* 2e. 0.2.0.2 只读与信息（class 1 SHADOW，第六参恒 0）                 */
/* ------------------------------------------------------------------ */

/* statfs(137)：rdi=path rsi=用户 sparrow_statfs*。空 path 内核按 -ENOENT。 */
extern "C" int user_statfs(const char* path, struct sparrow_statfs* st)
{
    return (int)syscall6(UABI_SYS_STATFS, (u64)path, (u64)st, 0, 0, 0, 0);
}

/* getdents64(217)：rdi=fd rsi=buf rdx=count。返回写入字节数（可能 short），
 * EOF 返回 0，失败 -errno。count < 19 由内核判 -EINVAL。 */
extern "C" long user_getdents64(int fd, void* buf, unsigned long count)
{
    return syscall6(UABI_SYS_GETDENTS64, (u64)(long)fd, (u64)buf, (u64)count,
                    0, 0, 0);
}

/* newfstatat(262)：rdi=dirfd rsi=path rdx=用户 sparrow_stat* rcx=flags。
 * dirfd 为 AT_FDCWD 或有效 fd；flags 白名单见草案 §0 D-f（AT_EMPTY_PATH /
 * AT_NO_AUTOMOUNT / AT_SYMLINK_NOFOLLOW，其余 -EINVAL）。 */
extern "C" int user_newfstatat(int dirfd, const char* path,
                               struct sparrow_stat* st, unsigned long flags)
{
    return (int)syscall6(UABI_SYS_NEWFSTATAT, (u64)(long)dirfd, (u64)path,
                         (u64)st, (u64)flags, 0, 0);
}

/* fsync(74)：rdi=fd。tmpfs 恒 0；失败 -errno。 */
extern "C" int user_fsync(int fd)
{
    return (int)syscall6(UABI_SYS_FSYNC, (u64)(long)fd, 0, 0, 0, 0, 0);
}

/* ioctl(16)：rdi=fd rsi=cmd rdx=arg（用户指针）。cmd 低 32 位进内核；
 * 白名单外/无回调返回 -ENOTTY；坏用户缓冲 -EFAULT。 */
extern "C" int user_ioctl(int fd, unsigned long cmd, unsigned long arg)
{
    return (int)syscall6(UABI_SYS_IOCTL, (u64)(long)fd, (u64)cmd, (u64)arg,
                         0, 0, 0);
}

/* msync(26)：rdi=addr rsi=length rdx=flags（MS_SYNC/MS_ASYNC/MS_INVALIDATE）。 */
extern "C" int user_msync(void* addr, unsigned long length, unsigned long flags)
{
    return (int)syscall6(UABI_SYS_MSYNC, (u64)addr, (u64)length, (u64)flags,
                         0, 0, 0);
}

/* ------------------------------------------------------------------ */
/* 2f. 0.2.0.2 尺寸与偏移（class 1 SHADOW；off 有符号按声明透传）        */
/* ------------------------------------------------------------------ */

/* truncate(76)：rdi=path rsi=len。成功 0，失败 -errno。 */
extern "C" int user_truncate(const char* path, unsigned long len)
{
    return (int)syscall6(UABI_SYS_TRUNCATE, (u64)path, (u64)len, 0, 0, 0, 0);
}

/* ftruncate(77)：rdi=fd rsi=len。成功 0，失败 -errno。 */
extern "C" int user_ftruncate(int fd, unsigned long len)
{
    return (int)syscall6(UABI_SYS_FTRUNCATE, (u64)(long)fd, (u64)len,
                         0, 0, 0, 0);
}

/* fallocate(285)：rdi=fd rsi=mode rdx=off(int64) rcx=len。
 * off 按有符号看待（负值内核判 -EINVAL）。成功 0，失败 -errno。 */
extern "C" int user_fallocate(int fd, unsigned long mode, long off,
                              unsigned long len)
{
    return (int)syscall6(UABI_SYS_FALLOCATE, (u64)(long)fd, (u64)mode,
                         (u64)off, (u64)len, 0, 0);
}

/* pread(17)：rdi=fd rsi=buf rdx=n rcx=off(int64)。
 * 显式偏移、不推进 f_pos；返回读到的字节数（可能 short）或 -errno。 */
extern "C" long user_pread(int fd, void* buf, unsigned long n, long off)
{
    return syscall6(UABI_SYS_PREAD, (u64)(long)fd, (u64)buf, (u64)n,
                    (u64)off, 0, 0);
}

/* pwrite(18)：rdi=fd rsi=buf rdx=n rcx=off(int64)。
 * 位置只由 off 决定（忽略 O_APPEND，D-g），不推进 f_pos。 */
extern "C" long user_pwrite(int fd, const void* buf, unsigned long n, long off)
{
    return syscall6(UABI_SYS_PWRITE, (u64)(long)fd, (u64)buf, (u64)n,
                    (u64)off, 0, 0);
}

