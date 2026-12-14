/*
 * userland/0.0/runtime/runtime.cpp —— v0.0.0 freestanding C++ runtime（程序侧）
 *
 * 提供（见 user_program_profile_v0.0_draft.md §2）：
 *   1. _start：16 字节对齐栈 → 跑 .init_array → user_main() → exit(0)
 *      （user_main 自己调用 user_exit 时走不到 exit(0)）
 *   2. memcpy / memset / memmove / memcmp 的 GPR 版
 *      —— 不链接内核实现，也不用 libc/libgcc；-mgeneral-regs-only 下
 *         编译器不会生成 SSE 版本，这里再显式用 rep movs/stos 钉死。
 *   3. syscall shim：int $227，参数按 SysV 六寄存器
 *      rdi/rsi/rdx/rcx/r8/r9，rax 进 rax 出。
 *      v0.0.0.2 追加 mprotect / brk（class 1 SHADOW）。
 *
 * 注意：加载器不代跑 .init_array；有全局构造就必须走这里。
 */

#include "user_runtime.h"

/* ------------------------------------------------------------------ */
/* 类型：不用任何标准头，全部用内建类型                                 */
/* ------------------------------------------------------------------ */
using u8 = unsigned char;
using u64 = unsigned long;

/* ------------------------------------------------------------------ */
/* 1. 内存原语（GPR only）                                             */
/* ------------------------------------------------------------------ */
extern "C" void* memcpy(void* dst, const void* src, u64 n)
{
    void* ret = dst;
    /* DF 契约：用户态入口 RFLAGS.DF=0；这里显式 cld 保证不依赖上一手。 */
    asm volatile("cld; rep movsb"
                 : "+D"(dst), "+S"(src), "+c"(n)
                 :
                 : "memory");
    return ret;
}

extern "C" void* memset(void* dst, int c, u64 n)
{
    void* ret = dst;
    asm volatile("cld; rep stosb"
                 : "+D"(dst), "+c"(n)
                 : "a"(c)
                 : "memory");
    return ret;
}

extern "C" void* memmove(void* dst, const void* src, u64 n)
{
    if (dst == src || n == 0)
        return dst;

    u64 d = (u64)dst;
    u64 s = (u64)src;

    /* 不重叠 / 目标在源之前：正着拷。 */
    if (d < s || d >= s + n)
        return memcpy(dst, src, n);

    /* 重叠且目标在后：从尾往头拷，DF=1 窗口内完成后立刻 cld。 */
    u8* dp = (u8*)dst + n;
    const u8* sp = (const u8*)src + n;
    asm volatile("std; rep movsb; cld"
                 : "+D"(dp), "+S"(sp), "+c"(n)
                 :
                 : "memory");
    return dst;
}

extern "C" int memcmp(const void* a, const void* b, u64 n)
{
    const u8* p = (const u8*)a;
    const u8* q = (const u8*)b;
    while (n-- != 0)
    {
        if (*p != *q)
            return (int)*p - (int)*q;
        ++p;
        ++q;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 2. 系统调用 shim（int $227）                                         */
/* ------------------------------------------------------------------ */
namespace {

/* 六个参数全用：rax 编码里 class 在 [63:62]、nr 在 [61:0]。
 * 用显式寄存器变量，防止编译器把 rcx/r8/r9 挪走（它们同时是
 * 参数寄存器和潜在的临时寄存器）。 */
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

/* ── 用户串驻地化（VFS shim 的统一兜底）──────────────────────────────
 *
 * 内核 `copy_cstr_from_user` 走 `user_mem::read_span`，它只读**已驻留**的
 * 用户页，不替用户触发缺页（见 vfs_0.2.0.2_usercall_draft.md §9 遗留口径 e）。
 * 而 ELF 的 PT_LOAD 是懒映射：一个程序的 .text/.rodata 一旦超过一页，
 * 路径字面量就可能落在还没被用户态碰过的第二页上 —— 运行时第一次访问它
 * 恰好发生在 syscall 里，内核直接返回 -EFAULT。
 *
 * 修法放在共享 runtime：凡是把 **cstring**（路径 / symlink target）交给内核
 * 的 shim，入口先在用户态逐字节读到 NUL，让承载该串的页落地。这样调用方
 * 不必为每个字面量手写 touch_str（uvfs_ns 那种写法仍是显式纪律，见
 * `userland/0.1/apps/uvfs_ns/main.cpp` 文件头），而 `uvfs` / `uvfs_check`
 * 这类 0.2.0.1 老程序也不会因为 runtime 变长而静默 -EFAULT。
 *
 * 边界（有意不做）：
 *   · 只碰 cstring，不碰 read/write/getdents 的数据缓冲 —— 那些长度由调用
 *     方声明，调用方本来就要 pre_touch（内核同样不补页），替它扫一遍会
 *     掩盖调用方的真实缺陷。
 *   · 上限 4096（内核 VFS_PATH_MAX）：串在 4 KiB 内没有 NUL 就停手，让内核
 *     按原口径返回 -ENAMETOOLONG，不在用户态死循环。
 *   · nullptr 直接跳过：坏指针仍由内核判 -EFAULT，语义不变。 */
namespace {

/* 单实例、不内联：13 个路径类 shim 各长几百字节会把共享
 * user_relaxed.ld 的两页 .text 预算顶穿（.data 钉在 0x403180），
 * 一个 out-of-line 助手只让每个 shim 多一条 call。 */
__attribute__((noinline)) void uabi_touch_cstr(const char* s)
{
    if (s == nullptr) return;
    constexpr unsigned long kCap = 4096;
    const volatile char* p = s;
    for (unsigned long i = 0; i < kCap; ++i) {
        if (p[i] == '\0') return;
    }
}

}  /* namespace */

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
    uabi_touch_cstr(path);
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
    uabi_touch_cstr(path);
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
    uabi_touch_cstr(path);
    return (int)syscall6(UABI_SYS_MKDIR, (u64)path, (u64)mode, 0, 0, 0, 0);
}

/* rmdir(84)：rdi=path。成功 0，失败 -errno。 */
extern "C" int user_rmdir(const char* path)
{
    uabi_touch_cstr(path);
    return (int)syscall6(UABI_SYS_RMDIR, (u64)path, 0, 0, 0, 0, 0);
}

/* unlink(87)：rdi=path。成功 0，失败 -errno。 */
extern "C" int user_unlink(const char* path)
{
    uabi_touch_cstr(path);
    return (int)syscall6(UABI_SYS_UNLINK, (u64)path, 0, 0, 0, 0, 0);
}

/* ------------------------------------------------------------------ */
/* 2d. 0.2.0.2 双路径（class 1 SHADOW，第六参恒 0）                     */
/* ------------------------------------------------------------------ */

/* rename(82)：rdi=oldpath rsi=newpath。rename(82) 无 flags 参数，
 * 内核侧 flags 恒 0（不扩 renameat2）。成功 0，失败 -errno。 */
extern "C" int user_rename(const char* oldpath, const char* newpath)
{
    uabi_touch_cstr(oldpath);
    uabi_touch_cstr(newpath);
    return (int)syscall6(UABI_SYS_RENAME, (u64)oldpath, (u64)newpath, 0, 0, 0, 0);
}

/* link(86)：rdi=oldpath rsi=newpath。成功 0，失败 -errno。 */
extern "C" int user_link(const char* oldpath, const char* newpath)
{
    uabi_touch_cstr(oldpath);
    uabi_touch_cstr(newpath);
    return (int)syscall6(UABI_SYS_LINK, (u64)oldpath, (u64)newpath, 0, 0, 0, 0);
}

/* symlink(88)：rdi=target rsi=linkpath（顺序与 Linux 一致）。
 * target 是链接内容（不要求存在）；linkpath 相对 cwd 解析。 */
extern "C" int user_symlink(const char* target, const char* linkpath)
{
    uabi_touch_cstr(target);
    uabi_touch_cstr(linkpath);
    return (int)syscall6(UABI_SYS_SYMLINK, (u64)target, (u64)linkpath, 0, 0, 0, 0);
}

/* readlink(89)：rdi=path rsi=buf rdx=bufsiz。
 * 返回实际拷贝字节数（**不追加 NUL**），失败 -errno。 */
extern "C" long user_readlink(const char* path, char* buf, unsigned long bufsiz)
{
    uabi_touch_cstr(path);
    return syscall6(UABI_SYS_READLINK, (u64)path, (u64)buf, (u64)bufsiz, 0, 0, 0);
}

/* ------------------------------------------------------------------ */
/* 2e. 0.2.0.2 只读与信息（class 1 SHADOW，第六参恒 0）                 */
/* ------------------------------------------------------------------ */

/* statfs(137)：rdi=path rsi=用户 sparrow_statfs*。空 path 内核按 -ENOENT。 */
extern "C" int user_statfs(const char* path, struct sparrow_statfs* st)
{
    uabi_touch_cstr(path);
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
    uabi_touch_cstr(path);
    return (int)syscall6(UABI_SYS_NEWFSTATAT, (u64)(long)dirfd, (u64)path,
                         (u64)st, (u64)flags, 0, 0);
}

/* fsync(74)：rdi=fd。tmpfs 恒 0；失败 -errno。 */
extern "C" int user_fsync(int fd)
{
    return (int)syscall6(UABI_SYS_FSYNC, (u64)(long)fd, 0, 0, 0, 0, 0);
}

/* ------------------------------------------------------------------ */
/* 2f. 0.2.0.2 尺寸与偏移（class 1 SHADOW；off 有符号按声明透传）        */
/* ------------------------------------------------------------------ */

/* truncate(76)：rdi=path rsi=len。成功 0，失败 -errno。 */
extern "C" int user_truncate(const char* path, unsigned long len)
{
    uabi_touch_cstr(path);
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

/* ------------------------------------------------------------------ */
/* 3. 入口                                                             */
/* ------------------------------------------------------------------ */
extern "C" void (*__init_array_start[])();
extern "C" void (*__init_array_end[])();

extern "C" void __user_start()
{
    for (void (**fn)() = __init_array_start; fn != __init_array_end; ++fn)
        (*fn)();

    user_main();

    /* user_main 正常返回 = 成功；测试程序自己 exit(N) 时走不到这里。 */
    user_exit(0);
}

/*
 * _start 只做三件事：对齐栈、调 __user_start、兜底 ud2。
 * 入口契约（user_elf_abi §2.5）：初始 RSP = stack_vbase + 16K - 16，
 * 已是 16 对齐；这里再 andq 一次，保证 SysV 调用约定成立
 * （call 之后被调方看到 rsp % 16 == 8）。
 */
asm(
    ".section .text.start,\"ax\",@progbits\n"
    ".globl _start\n"
    ".type  _start,@function\n"
    "_start:\n"
    "    andq $-16, %rsp\n"
    "    xorl %ebp, %ebp\n"
    "    call __user_start\n"
    "    ud2\n"
    ".size _start, . - _start\n"
    ".text\n");
