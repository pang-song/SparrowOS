/*
 * userland/0.1/include/user_runtime.h —— 0.1 世代用户程序侧 runtime 接口
 *
 * 2026-12-17 W1：0.0 完全抛弃，本头是 0.1 自有版本（内容承接原 ABI 声明，
 * 路径历史见 Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md）。
 *   - 入口 user_main()（由 0.1 runtime/crt0.cpp 的 _start 调用）；
 *   - exit / mmap / munmap / mprotect / brk 等全部 user_* 裸系统调用 shim
 *     （int 227，成功非负、失败 -errno；由 runtime/syscall_abi.cpp 实现）。
 *
 * ABI 常量不在这里手抄：统一 include 内核契约头 `abi/usercall_abi.h`
 * （构建时 -I<repo>/src/include）。这样调用号 / class / errno / mmap 常量
 * 在内核与用户空间只有一份定义。
 */

#pragma once

#include "abi/usercall_abi.h"

/* 用户侧命名别名（保持既有测试程序可读；值全部来自 usercall_abi.h）。 */
inline constexpr uint64_t UABI_SYS_MMAP     = LINUX_NR_MMAP;
inline constexpr uint64_t UABI_SYS_MPROTECT = LINUX_NR_MPROTECT;
inline constexpr uint64_t UABI_SYS_MUNMAP   = LINUX_NR_MUNMAP;
inline constexpr uint64_t UABI_SYS_BRK      = LINUX_NR_BRK;
inline constexpr uint64_t UABI_SYS_NANOSLEEP = LINUX_NR_NANOSLEEP;
inline constexpr uint64_t UABI_SYS_WRITE  = LINUX_NR_WRITE;
inline constexpr uint64_t UABI_SYS_EXIT   = LINUX_NR_EXIT;
inline constexpr uint64_t UABI_SYS_EXIT_GROUP = LINUX_NR_EXIT_GROUP;

/* 0.2.0.1 VFS 六个最小调用（全部 class 1 SHADOW；契约见
 * Docs/vfs/vfs_0.2.0.1_vfs_usercall.md §3）。 */
inline constexpr uint64_t UABI_SYS_READ   = LINUX_NR_READ;
inline constexpr uint64_t UABI_SYS_CLOSE  = LINUX_NR_CLOSE;
inline constexpr uint64_t UABI_SYS_FSTAT  = LINUX_NR_FSTAT;
inline constexpr uint64_t UABI_SYS_LSEEK  = LINUX_NR_LSEEK;
inline constexpr uint64_t UABI_SYS_OPENAT = LINUX_NR_OPENAT;
inline constexpr uint64_t UABI_SYS_CHDIR  = LINUX_NR_CHDIR;
inline constexpr uint64_t UABI_SYS_GETCWD = LINUX_NR_GETCWD;
inline constexpr uint64_t UABI_SYS_IOCTL  = LINUX_NR_IOCTL;

/* 0.2.2.5 兼容增补（S3）：mknod(133) / msync(26) 均为 class 1 SHADOW。 */
inline constexpr uint64_t UABI_SYS_MKNOD  = LINUX_NR_MKNOD;
inline constexpr uint64_t UABI_SYS_MSYNC  = LINUX_NR_MSYNC;

/* 0.2.0.2 VFS 16 个调用（全部 class 1 SHADOW；契约见
 * Docs/vfs/vfs_0.2.0.2_usercall_draft.md §3/§4）。
 * 本版一律 allow-all（D-a）：mode/uid/gid 不参与权限判定。 */
inline constexpr uint64_t UABI_SYS_PREAD      = LINUX_NR_PREAD;
inline constexpr uint64_t UABI_SYS_PWRITE     = LINUX_NR_PWRITE;
inline constexpr uint64_t UABI_SYS_FSYNC      = LINUX_NR_FSYNC;
inline constexpr uint64_t UABI_SYS_TRUNCATE   = LINUX_NR_TRUNCATE;
inline constexpr uint64_t UABI_SYS_FTRUNCATE  = LINUX_NR_FTRUNCATE;
inline constexpr uint64_t UABI_SYS_RENAME     = LINUX_NR_RENAME;
inline constexpr uint64_t UABI_SYS_MKDIR      = LINUX_NR_MKDIR;
inline constexpr uint64_t UABI_SYS_RMDIR      = LINUX_NR_RMDIR;
inline constexpr uint64_t UABI_SYS_LINK       = LINUX_NR_LINK;
inline constexpr uint64_t UABI_SYS_UNLINK     = LINUX_NR_UNLINK;
inline constexpr uint64_t UABI_SYS_SYMLINK    = LINUX_NR_SYMLINK;
inline constexpr uint64_t UABI_SYS_READLINK   = LINUX_NR_READLINK;
inline constexpr uint64_t UABI_SYS_STATFS     = LINUX_NR_STATFS;
inline constexpr uint64_t UABI_SYS_GETDENTS64 = LINUX_NR_GETDENTS64;
inline constexpr uint64_t UABI_SYS_FALLOCATE  = LINUX_NR_FALLOCATE;
inline constexpr uint64_t UABI_SYS_NEWFSTATAT = LINUX_NR_NEWFSTATAT;

inline constexpr uint64_t UABI_PROT_NONE  = USER_PROT_NONE;
inline constexpr uint64_t UABI_PROT_READ  = USER_PROT_READ;
inline constexpr uint64_t UABI_PROT_WRITE = USER_PROT_WRITE;
inline constexpr uint64_t UABI_PROT_EXEC  = USER_PROT_EXEC;

inline constexpr uint64_t UABI_MAP_SHARED    = USER_MAP_SHARED;
inline constexpr uint64_t UABI_MAP_PRIVATE   = USER_MAP_PRIVATE;
inline constexpr uint64_t UABI_MAP_FIXED     = USER_MAP_FIXED;
inline constexpr uint64_t UABI_MAP_ANONYMOUS = USER_MAP_ANONYMOUS;
inline constexpr uint64_t UABI_MAP_NORESERVE = USER_MAP_NORESERVE;

inline constexpr uint64_t UABI_PAGE_SIZE = SPARROW_PAGE_SIZE;

extern "C" {

/* 程序入口（每个测试程序自己实现）。 */
void user_main();

/* 入口初始栈 argc/argv 读取（0.1 runtime，非冻结 UABI）：
 *   · user_argc()     返回入口 argc（无/损坏返回 0）；
 *   · user_argv(i)    返回 argv[i]（越界返回 nullptr）。
 * 内核按 Linux x86_64 契约把 argv/envp/auxv 压入初始栈；本接口只读。 */
extern "C" int user_argc(void);
extern "C" const char* user_argv(int index);

/* 裸系统调用 shim：成功返回非负（mmap = 页对齐地址，munmap = 0），
 * 失败返回 -errno（调用方按有符号 long 看）。 */
long user_mmap(void* addr, unsigned long length, unsigned long prot,
               unsigned long flags, long fd, unsigned long offset);
long user_munmap(void* addr, unsigned long length);

/* v0.0.0.2 mprotect（nr=10，class 1 SHADOW）：rdi=addr rsi=len rdx=prot。
 * 成功返回 0，失败返回 -errno（EINVAL / ENOMEM / EACCES…）。
 * 返回 int 而非 long：本调用只有 0 / 负 errno 两种结果，不会出现指针宽度。
 * 失败由调用方决定怎么处理（本 shim 不代跑 user_exit）。 */
int user_mprotect(void* addr, unsigned long length, unsigned long prot);

/* v0.0.0.2 brk（nr=12，class 1 SHADOW）：rdi=addr。
 *   addr == 0 → 查询当前 break（纯读，不改堆）；
 *   否则 → 把 break 精确设到 addr（页内偏移也接受），返回新的 break。
 * 成功返回新 break（指针宽度），失败返回 (void*)-errno。
 * 调用方必须按有符号 long 判负后再转指针，不能直接和 nullptr 比较。 */
void* user_brk(void* addr);

/* v0.0.0.1：相对纳秒睡眠（class 2 BLOCK）。rdi 直接传纳秒标量，不传
 * timespec 指针（见 Docs/SparrowOS_user_call/nanosleep_v0.0.0.1_draft.md）。
 * 返回 0 = 睡满醒来；负 = -errno（当前只有超上限的 -EINVAL）。 */
long user_nanosleep(unsigned long ns);

/* v0.1 write（nr=1，class 1 SHADOW）：fd 1=stdout / 2=stderr，
 * buf 为用户缓冲 VA，n 为字节数（见 console_ring_0_1_draft.md §12）。
 * 返回被接受的字节数（可能 < n = short write）或 -errno（-EBADF / -EFAULT）。 */
long user_write(int fd, const void* buf, unsigned long n);

/* 永不返回：内核把 rdi 记成退出码，任务进 zombie 等收尸。 */
[[noreturn]] void user_exit(int status);

/* 永不返回：exit_group(231)，单进程模型下与 user_exit 同义（复用 do_exit）。 */
[[noreturn]] void user_exit_group(int status);

/* ── 0.2.0.1 VFS shim（全部成功非负、失败 -errno）─────────────────
 * openat：dirfd 只认 AT_FDCWD（=-100）；path 为绝对路径或相对进程 cwd；
 *         成功返回 fd>=3，失败 -errno。mode 只在 O_CREAT 时有意义。
 * read  ：全 fd 走 VFS；fd0 = 空 /stdin.txt（读到 EOF=0）；坏 fd → -EBADF。
 * write ：全 fd 走 VFS；进程启动时 fd1/fd2 已装 /stdout.txt、/stderr.txt。
 * close / lseek / fstat：fd>=3 有效；fstat 结构体是 sparrow_stat
 *         （来自 abi/usercall_abi.h，144 B 冻结布局）。 */
long user_openat(int dirfd, const char* path, unsigned long flags, unsigned long mode);
long user_read(int fd, void* buf, unsigned long n);
long user_close(int fd);
long user_lseek(int fd, long off, int whence);
long user_fstat(int fd, struct sparrow_stat* st);

/* ── 0.2.0.x D-1：cwd ──
 * chdir：path 绝对或相对当前 cwd；成功 0，失败 -errno。
 * getcwd：成功返回含结尾 NUL 的字节数（Linux 口径），失败 -errno。 */
long user_chdir(const char* path);
long user_getcwd(char* buf, unsigned long size);

/* ── 0.2.0.2 VFS shim（全部 class 1 SHADOW；成功非负、失败 -errno）──
 * J2–J5 已实现，契约见 Docs/vfs/vfs_0.2.0.2_usercall_draft.md §3。
 * 签名按草案 §3：
 *   · 返回 long 的是字节计数（pread/pwrite/readlink/getdents64）；其余
 *     成功返回 0 的用 int。
 *   · pread/pwrite/fallocate 的 off 是显式偏移（不推进 f_pos；pwrite
 *     忽略 O_APPEND，D-g）；负偏移由内核判 -EINVAL。
 *   · newfstatat 的 dirfd 为 AT_FDCWD 或有效 fd，flags 按 D-f 白名单。
 *
 * 用户缓冲纪律（2026-12-14 设计方拍板 P1 起）：
 * 内核 read_span/write_span 在 PTE 缺失时同步补页，路径串与数据缓冲都
 * 不再需要用户态预 touch（历史 uabi_touch_cstr / pre_touch 已删除）。
 * strict 原语（read_u64/write_u64）仅用于 futex 读取、clear_child_tid
 * 退出写等不可分配上下文，不暴露给普通程序。 */
long user_pread(int fd, void* buf, unsigned long n, long off);
long user_pwrite(int fd, const void* buf, unsigned long n, long off);
int  user_fsync(int fd);
int  user_truncate(const char* path, unsigned long len);
int  user_ftruncate(int fd, unsigned long len);
int  user_rename(const char* oldpath, const char* newpath);
int  user_mkdir(const char* path, unsigned long mode);
int  user_rmdir(const char* path);
int  user_link(const char* oldpath, const char* newpath);
int  user_unlink(const char* path);
int  user_symlink(const char* target, const char* linkpath);
long user_readlink(const char* path, char* buf, unsigned long bufsiz);
int  user_statfs(const char* path, struct sparrow_statfs* st);
long user_getdents64(int fd, void* buf, unsigned long count);
int  user_fallocate(int fd, unsigned long mode, long off, unsigned long len);
int  user_newfstatat(int dirfd, const char* path, struct sparrow_stat* st,
                     unsigned long flags);

/* ── 0.2.2.5 S3 兼容增补（全部 class 1 SHADOW；成功非负、失败 -errno）──
 * mknod(133)：path + mode + dev（32-bit；超范围 -EINVAL）；只建节点 inode。
 * ioctl(16)：fd + cmd（低 32 位）+ arg（用户指针）；仅块设备 BLKSSZGET /
 *             BLKGETSIZE64（输出型，见 abi/usercall_abi.h 常量）。
 * msync(26)：addr 页对齐 + length + flags（MS_SYNC/MS_ASYNC 至少一个，
 *             MS_INVALIDATE 可组合）；bdev shared 回写，tmpfs/private/anon no-op。 */
int  user_mknod(const char* path, unsigned long mode, unsigned long dev);
int  user_ioctl(int fd, unsigned long cmd, unsigned long arg);
int  user_msync(void* addr, unsigned long length, unsigned long flags);

}  /* extern "C" */

/* W4：把 u_exit/u_exit_group、atexit/__cxa_atexit/__cxa_finalize 声明暴露给
 * 所有 0.1 app（user_exit.h 只依赖本头，宏/原型见该文件）。 */
#include "user_exit.h"
