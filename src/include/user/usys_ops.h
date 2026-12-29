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

#include "abi/base_types.h"

struct task;
struct process;

namespace usys_mm {

/* 普通类型化业务接口：参数由 syscall.cpp 的架构薄包装从用户帧解出；
 * 成功返回非负结果（mmap/brk 为地址），失败返回负 errno；契约见各自调用草案。 */
i64 do_mmap(process* p, u64 addr, u64 length, u64 prot,
                u64 flags, u64 fd, u64 offset);
i64 do_mprotect(process* p, u64 addr, u64 length, u64 prot);
i64 do_munmap(process* p, u64 addr, u64 length);
i64 do_brk(process* p, u64 addr);

} // namespace usys_mm

namespace usys_vfs {

/* VFS 路径/文件类调用：返回负 errno 或非负结果；参数校验失败与后端 errno
 * 一律在此层边界翻译。参数为普通标量/用户地址，不再接触架构上下文帧。 */
i64 do_openat(process* p, i64 dirfd, u64 path_uva,
                  u32 flags, u32 mode);
i64 do_mkdir(process* p, u64 path_uva, u32 mode);
i64 do_mknod(process* p, u64 path_uva, u32 mode, u64 dev);
i64 do_rmdir(process* p, u64 path_uva);
i64 do_unlink(process* p, u64 path_uva);
i64 do_rename(process* p, u64 old_uva, u64 new_uva);
i64 do_link(process* p, u64 old_uva, u64 new_uva);
i64 do_symlink(process* p, u64 target_uva, u64 linkpath_uva);
i64 do_readlink(process* p, u64 path_uva, u64 buf_uva,
                    u64 bufsiz);
i64 do_chdir(process* p, u64 path_uva);
i64 do_getcwd(process* p, u64 uva, u64 size);
i64 do_read(process* p, u64 fd, u64 uva, u64 len);
i64 do_write(process* p, u64 fd, u64 uva, u64 len);
i64 do_close(process* p, u64 fd);
i64 do_lseek(process* p, u64 fd, i64 off, int whence);
i64 do_fstat(process* p, u64 fd, u64 uva);
i64 do_statfs(process* p, u64 path_uva, u64 buf_uva);
i64 do_newfstatat(process* p, i64 dirfd, u64 path_uva,
                      u64 buf_uva, u32 flags);
i64 do_getdents64(process* p, u64 fd, u64 uva, u64 count);
i64 do_fsync(process* p, u64 fd);
i64 do_ioctl(process* p, u64 fd, u32 cmd, u64 arg);
i64 do_msync(process* p, u64 addr, u64 len, u64 flags);
i64 do_truncate(process* p, u64 path_uva, u64 len);
i64 do_ftruncate(process* p, u64 fd, u64 len);
i64 do_fallocate(process* p, u64 fd, u32 mode, i64 off,
                     u64 len);
i64 do_pread(process* p, u64 fd, u64 uva, u64 len,
                 i64 off);
i64 do_pwrite(process* p, u64 fd, u64 uva, u64 len,
                  i64 off);

} // namespace usys_vfs

namespace usys_proc {

/* nanosleep 准备层：只校验 cap 并把 ns 向上取整成 µs 写入 *us_out，
 * 不阻塞、不切走。成功返回 0；超上限打告警并返回 -EINVAL。 */
i64 nanosleep_prepare(task* t, u64 ns, u64* us_out);

[[noreturn]] void do_exit(task* t, process* p, u64 status);
[[noreturn]] void do_exit_group(task* t, process* p, u64 status);
i64 do_thread_spawn(task* cur, process* p, u64 ctx_uva,
                        u64 flags);

} // namespace usys_proc
