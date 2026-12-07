/*
 * sparrowOS_user_space/include/user_runtime.h —— v0.0.0 用户程序侧 runtime 接口
 *
 * 只声明「程序侧自己负责」的东西（user_program_profile_v0.0_draft.md §2）：
 *   - 入口 user_main()（由 runtime/runtime.cpp 的 _start 调用）；
 *   - exit / mmap / munmap 的裸系统调用 shim（int 227）；
 *   - v0.0.0 只暴露三个调用。
 *
 * ABI 常量不在这里手抄：统一 include 内核契约头 `abi/usercall_abi.h`
 * （构建时 -I<repo>/src/include）。这样调用号 / class / errno / mmap 常量
 * 在内核与用户空间只有一份定义。
 */

#pragma once

#include "abi/usercall_abi.h"

/* 用户侧命名别名（保持既有测试程序可读；值全部来自 usercall_abi.h）。 */
inline constexpr uint64_t UABI_SYS_MMAP   = SPARROW_RAX_MMAP;
inline constexpr uint64_t UABI_SYS_MUNMAP = SPARROW_RAX_MUNMAP;
inline constexpr uint64_t UABI_SYS_NANOSLEEP = SPARROW_RAX_NANOSLEEP;
inline constexpr uint64_t UABI_SYS_EXIT   = SPARROW_RAX_EXIT;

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

/* v0.0.0.1：相对纳秒睡眠（class 2 BLOCK）。rdi 直接传纳秒标量，不传
 * timespec 指针（见 Docs/SparrowOS_user_call/nanosleep_v0.0.0.1_draft.md）。
 * 返回 0 = 睡满醒来；负 = -errno（当前只有超上限的 -EINVAL）。 */
long user_nanosleep(unsigned long ns);

/* 永不返回：内核把 rdi 记成退出码，任务进 zombie 等收尸。 */
[[noreturn]] void user_exit(int status);

}  /* extern "C" */
