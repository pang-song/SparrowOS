/*
 * userland/0.0/include/user_runtime.h —— v0.0.0 用户程序侧 runtime 接口
 *
 * 只声明「程序侧自己负责」的东西（user_program_profile_v0.0_draft.md §2）：
 *   - 入口 user_main()（由 runtime/runtime.cpp 的 _start 调用）；
 *   - exit / mmap / munmap / mprotect / brk 的裸系统调用 shim（int 227）；
 *   - v0.0.0.2 追加 mprotect(nr=10) / brk(nr=12)，均为 class 1 SHADOW。
 *
 * ABI 常量不在这里手抄：统一 include 内核契约头 `abi/usercall_abi.h`
 * （构建时 -I<repo>/src/include）。这样调用号 / class / errno / mmap 常量
 * 在内核与用户空间只有一份定义。
 */

#pragma once

#include "abi/usercall_abi.h"

/* 用户侧命名别名（保持既有测试程序可读；值全部来自 usercall_abi.h）。 */
inline constexpr uint64_t UABI_SYS_MMAP     = SPARROW_RAX_MMAP;
inline constexpr uint64_t UABI_SYS_MPROTECT = SPARROW_RAX_MPROTECT;
inline constexpr uint64_t UABI_SYS_MUNMAP   = SPARROW_RAX_MUNMAP;
inline constexpr uint64_t UABI_SYS_BRK      = SPARROW_RAX_BRK;
inline constexpr uint64_t UABI_SYS_NANOSLEEP = SPARROW_RAX_NANOSLEEP;
inline constexpr uint64_t UABI_SYS_WRITE  = SPARROW_RAX_WRITE;
inline constexpr uint64_t UABI_SYS_EXIT   = SPARROW_RAX_EXIT;
inline constexpr uint64_t UABI_SYS_EXIT_GROUP = SPARROW_RAX_EXIT_GROUP;

inline constexpr uint64_t UABI_PROT_NONE  = USER_PROT_NONE;
inline constexpr uint64_t UABI_PROT_READ  = USER_PROT_READ;
inline constexpr uint64_t UABI_PROT_WRITE = USER_PROT_WRITE;
inline constexpr uint64_t UABI_PROT_EXEC  = USER_PROT_EXEC;

inline constexpr uint64_t UABI_MAP_SHARED    = USER_MAP_SHARED;
inline constexpr uint64_t UABI_MAP_PRIVATE   = USER_MAP_PRIVATE;
inline constexpr uint64_t UABI_MAP_FIXED     = USER_MAP_FIXED;
inline constexpr uint64_t UABI_MAP_ANONYMOUS = USER_MAP_ANONYMOUS;

inline constexpr uint64_t UABI_PAGE_SIZE = SPARROW_PAGE_SIZE;

extern "C" {

/* 程序入口（每个测试程序自己实现）。 */
void user_main();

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

}  /* extern "C" */
