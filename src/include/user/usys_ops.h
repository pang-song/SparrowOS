#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * user/usys_ops.h — 系统调用业务实现（按域拆分的内部接口）
 *
 * 定位：src/user/syscall.cpp 只保留 x86 强相关入口（int 227 / arch_prctl /
 * 影子业务体）与私有分发表骨架；各 nr 的真实业务体按域落在：
 *   · usys_mm.cpp      —— mmap / mprotect / munmap / brk
 *   · usys_vfs.cpp     —— 路径、命名空间与 fd/VFS 读写类调用
 *   · usys_process.cpp —— exit / exit_group / nanosleep / thread_spawn
 * 本头是这三份实现与 syscall.cpp 入口表之间的唯一接口声明。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

#include "arch/x86_64/abi/pt_regs.h"

struct task;
struct process;

namespace usys_mm {

/* 参数从保存的用户帧（rdi/rsi/rdx/rcx/r8/r9）读取；成功返回值写 frame->rax。
 * 失败返回负 errno；契约见各自调用草案。 */
int64_t do_mmap(process* p, x64_standard_context_v2* frame);
int64_t do_mprotect(process* p, x64_standard_context_v2* frame);
int64_t do_munmap(process* p, x64_standard_context_v2* frame);
int64_t do_brk(process* p, x64_standard_context_v2* frame);

} // namespace usys_mm

namespace usys_vfs {

/* VFS 路径/文件类调用：参数从 frame 的 6 个 SysV 寄存器取，返回负 errno
 * 或非负结果；参数校验失败与后端 errno 一律在此层边界翻译。 */
int64_t do_openat(process* p, x64_standard_context_v2* frame);
int64_t do_mkdir(process* p, x64_standard_context_v2* frame);
int64_t do_mknod(process* p, x64_standard_context_v2* frame);
int64_t do_rmdir(process* p, x64_standard_context_v2* frame);
int64_t do_unlink(process* p, x64_standard_context_v2* frame);
int64_t do_rename(process* p, x64_standard_context_v2* frame);
int64_t do_link(process* p, x64_standard_context_v2* frame);
int64_t do_symlink(process* p, x64_standard_context_v2* frame);
int64_t do_readlink(process* p, x64_standard_context_v2* frame);
int64_t do_chdir(process* p, x64_standard_context_v2* frame);
int64_t do_getcwd(process* p, x64_standard_context_v2* frame);
int64_t do_read(process* p, x64_standard_context_v2* frame);
int64_t do_write(process* p, x64_standard_context_v2* frame);
int64_t do_close(process* p, x64_standard_context_v2* frame);
int64_t do_lseek(process* p, x64_standard_context_v2* frame);
int64_t do_fstat(process* p, x64_standard_context_v2* frame);
int64_t do_statfs(process* p, x64_standard_context_v2* frame);
int64_t do_newfstatat(process* p, x64_standard_context_v2* frame);
int64_t do_getdents64(process* p, x64_standard_context_v2* frame);
int64_t do_fsync(process* p, x64_standard_context_v2* frame);
int64_t do_ioctl(process* p, x64_standard_context_v2* frame);
int64_t do_msync(process* p, x64_standard_context_v2* frame);
int64_t do_truncate(process* p, x64_standard_context_v2* frame);
int64_t do_ftruncate(process* p, x64_standard_context_v2* frame);
int64_t do_fallocate(process* p, x64_standard_context_v2* frame);
int64_t do_pread(process* p, x64_standard_context_v2* frame);
int64_t do_pwrite(process* p, x64_standard_context_v2* frame);

} // namespace usys_vfs

namespace usys_proc {

int64_t do_nanosleep(task* t, x64_standard_context_v2* frame);
[[noreturn]] void do_exit(task* t, process* p, x64_standard_context_v2* frame,
                          uint64_t status);
[[noreturn]] void do_exit_group(task* t, process* p, x64_standard_context_v2* frame,
                                uint64_t status);
int64_t do_thread_spawn(task* cur, process* p, x64_standard_context_v2* frame);

} // namespace usys_proc
