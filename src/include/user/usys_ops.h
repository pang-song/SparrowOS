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

struct task;
struct process;

namespace usys_mm {

/* 普通类型化业务接口：参数由 syscall.cpp 的架构薄包装从用户帧解出；
 * 成功返回非负结果（mmap/brk 为地址），失败返回负 errno；契约见各自调用草案。 */
int64_t do_mmap(process* p, uint64_t addr, uint64_t length, uint64_t prot,
                uint64_t flags, uint64_t fd, uint64_t offset);
int64_t do_mprotect(process* p, uint64_t addr, uint64_t length, uint64_t prot);
int64_t do_munmap(process* p, uint64_t addr, uint64_t length);
int64_t do_brk(process* p, uint64_t addr);

} // namespace usys_mm

namespace usys_vfs {

/* VFS 路径/文件类调用：返回负 errno 或非负结果；参数校验失败与后端 errno
 * 一律在此层边界翻译。参数为普通标量/用户地址，不再接触架构上下文帧。 */
int64_t do_openat(process* p, int64_t dirfd, uint64_t path_uva,
                  uint32_t flags, uint32_t mode);
int64_t do_mkdir(process* p, uint64_t path_uva, uint32_t mode);
int64_t do_mknod(process* p, uint64_t path_uva, uint32_t mode, uint64_t dev);
int64_t do_rmdir(process* p, uint64_t path_uva);
int64_t do_unlink(process* p, uint64_t path_uva);
int64_t do_rename(process* p, uint64_t old_uva, uint64_t new_uva);
int64_t do_link(process* p, uint64_t old_uva, uint64_t new_uva);
int64_t do_symlink(process* p, uint64_t target_uva, uint64_t linkpath_uva);
int64_t do_readlink(process* p, uint64_t path_uva, uint64_t buf_uva,
                    uint64_t bufsiz);
int64_t do_chdir(process* p, uint64_t path_uva);
int64_t do_getcwd(process* p, uint64_t uva, uint64_t size);
int64_t do_read(process* p, uint64_t fd, uint64_t uva, uint64_t len);
int64_t do_write(process* p, uint64_t fd, uint64_t uva, uint64_t len);
int64_t do_close(process* p, uint64_t fd);
int64_t do_lseek(process* p, uint64_t fd, int64_t off, int whence);
int64_t do_fstat(process* p, uint64_t fd, uint64_t uva);
int64_t do_statfs(process* p, uint64_t path_uva, uint64_t buf_uva);
int64_t do_newfstatat(process* p, int64_t dirfd, uint64_t path_uva,
                      uint64_t buf_uva, uint32_t flags);
int64_t do_getdents64(process* p, uint64_t fd, uint64_t uva, uint64_t count);
int64_t do_fsync(process* p, uint64_t fd);
int64_t do_ioctl(process* p, uint64_t fd, uint32_t cmd, uint64_t arg);
int64_t do_msync(process* p, uint64_t addr, uint64_t len, uint64_t flags);
int64_t do_truncate(process* p, uint64_t path_uva, uint64_t len);
int64_t do_ftruncate(process* p, uint64_t fd, uint64_t len);
int64_t do_fallocate(process* p, uint64_t fd, uint32_t mode, int64_t off,
                     uint64_t len);
int64_t do_pread(process* p, uint64_t fd, uint64_t uva, uint64_t len,
                 int64_t off);
int64_t do_pwrite(process* p, uint64_t fd, uint64_t uva, uint64_t len,
                  int64_t off);

} // namespace usys_vfs

namespace usys_proc {

/* nanosleep 准备层：只校验 cap 并把 ns 向上取整成 µs 写入 *us_out，
 * 不阻塞、不切走。成功返回 0；超上限打告警并返回 -EINVAL。 */
int64_t nanosleep_prepare(task* t, uint64_t ns, uint64_t* us_out);

[[noreturn]] void do_exit(task* t, process* p, uint64_t status);
[[noreturn]] void do_exit_group(task* t, process* p, uint64_t status);
int64_t do_thread_spawn(task* cur, process* p, uint64_t ctx_uva,
                        uint64_t flags);

} // namespace usys_proc
