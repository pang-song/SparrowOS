/* ════════════════════════════════════════════════════════════════════════
 * user/syscall.cpp — int 227 直接系统调用入口骨架 + x86 强相关实现
 *
 * 入口：int 227（IDT DPL=3）→ vec_demux → user_abi_cpp_enter_v2()：本文件。
 * ABI：见 src/include/user/syscall.h 与
 *      Docs/SparrowOS_user_call/{direct_syscall_abi,mmap_munmap_exit_v0.0.0}_draft.md
 *
 * 本文件只保留：
 *   · x86 强相关：int 227 入口、class 1 影子落地体、arch_prctl(FS/GS MSR)；
 *   · 主干分发骨架：私有 rodata class 表 + 8K 系统调用入口表 + x64_sys_* 薄包装。
 * 各系统调用的真实业务体按域拆到：
 *   · src/user/usys_mm.cpp      —— mmap / mprotect / munmap / brk
 *   · src/user/usys_vfs.cpp     —— 路径 / 命名空间 / fd 文件类调用
 *   · src/user/usys_process.cpp —— exit / exit_group / nanosleep / thread_spawn
 *
 * 统一入口从 TSS.rsp0 进入，IF=0。按私有 class 表三路分流：
 *   · class 0 FAST   → 传 rsp0 帧，当前特权上下文直通返回；
 *   · class 1 SHADOW → 保存 uctx 后切 priv_stack（IF=1）跑影子业务体，wrapper 传 nullptr；
 *   · class 2 BLOCK  → 与 FAST 同形传 rsp0 帧；快路径直返，慢路径由 wrapper 保存现场并切走。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user/syscall.h"

#include <stdint.h>
#include <cerrno>

#include "user/group_terminate.h"             // user_deliver_pending（影子返回前）
#include "user/user_obs.h"                    // 每任务 syscall 观测账本
#include "user/user_mem.h"                    // ARCH_GET_* 写用户指针（0.1）
#include "user/usys_ops.h"                    // 各域系统调用业务体声明
#include "log/printk.h"
#include "boot/panic_v2.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/abi/msr_offsets_definitions.h"  // IA32_FS_BASE / KERNEL_GS_BASE
#include "arch/x86_64/cpuid_intel.h"          // read_gs_u64 / rdmsr / wrmsr_func
#include "arch/x86_64/Interrupt_system/loacl_processor.h"  // K_cs_idx / K_ds_ss_idx
#include "Scheduler/task.h"                   // task / u_ctx_t / task_lock
#include "Scheduler/process.h"                // process PCB
#include "Scheduler/kthread_abi.h"            // user_task_sleep_hres
#include "Scheduler/futex.h"                  // futex_wait / futex_wake（薄包装转接）
#include "Scheduler/scheduler_types.h"        // INIT_DEFAULT_RFLAGS
#include "util/lock.h"                        // interrupt_guard

namespace {

/* ════════════════════════════════════════════════════════════════════════
 * 内核私有 rodata 调用类型表（唯一数据结构，仅本文件 dispatcher/shadow 门消费）
 *
 * 契约：Docs/SparrowOS_user_call/syscall_nr_class_table_draft.md
 *   · 索引 = 调用号 nr（不做偏移/压缩）；表长固定 8 KiB（0x2000 项，0..0x1FFF）；
 *     越界 nr 一律 -ENOSYS（查询 helper 返回 RSVD，不越界读表）。
 *   · 表项 uint8_t：bits[1:0] = class（SPARROW_SC_*）；bits[7:2] 保留，当前恒 0。
 *   · 未使用槽位填 SPARROW_SC_RSVD(3) 保护性哨兵（不能落成默认 0 FAST）。
 *   · 表不在 abi/usercall_abi.h 暴露；用户侧只使用纯 nr 常量，不查表。
 * ════════════════════════════════════════════════════════════════════════ */
inline constexpr uint32_t SPARROW_SYSCALL_CLASS_TABLE_SIZE = 0x2000;  /* 8 KiB */

/* GCC 的 C++ 前端不允许 constexpr lambda 直接返回局部数组，用只含数组的
 * 平凡结构包一层；内存布局仍是 rodata 里 0x2000 字节数组。 */
struct sparrow_syscall_class_table_t {
    uint8_t entry[SPARROW_SYSCALL_CLASS_TABLE_SIZE];
    constexpr uint8_t operator[](uint64_t nr) const { return entry[nr]; }
};

inline constexpr sparrow_syscall_class_table_t SPARROW_SYSCALL_CLASS_TABLE = [] {
    sparrow_syscall_class_table_t t{};
    for (uint32_t i = 0; i < SPARROW_SYSCALL_CLASS_TABLE_SIZE; ++i)
        t.entry[i] = static_cast<uint8_t>(SPARROW_SC_RSVD);   /* 未使用槽位保护性哨兵 */

    /* Linux x86_64 兼容区 [0, 0x1000] */
    t.entry[LINUX_NR_READ]         = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_WRITE]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_CLOSE]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_FSTAT]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_LSEEK]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_MMAP]         = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_MPROTECT]     = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_MUNMAP]       = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_BRK]          = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_IOCTL]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_PREAD]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_PWRITE]       = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_MSYNC]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_FSYNC]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_TRUNCATE]     = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_FTRUNCATE]    = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_GETCWD]       = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_CHDIR]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_RENAME]       = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_MKDIR]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_MKNOD]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_RMDIR]        = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_LINK]         = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_UNLINK]       = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_SYMLINK]      = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_READLINK]     = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_STATFS]       = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_GETDENTS64]   = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_OPENAT]       = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_NEWFSTATAT]   = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_FALLOCATE]    = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[LINUX_NR_ARCH_PRCTL]   = static_cast<uint8_t>(SPARROW_SC_FAST);
    t.entry[LINUX_NR_NANOSLEEP]    = static_cast<uint8_t>(SPARROW_SC_BLOCK);
    t.entry[LINUX_NR_EXIT]         = static_cast<uint8_t>(SPARROW_SC_BLOCK);
    t.entry[LINUX_NR_EXIT_GROUP]   = static_cast<uint8_t>(SPARROW_SC_BLOCK);

    /* SparrowOS 私有区 (0x1000, 0x1FFF] */
    t.entry[SPARROW_NR_FUTEX_WAIT]   = static_cast<uint8_t>(SPARROW_SC_BLOCK);
    t.entry[SPARROW_NR_FUTEX_WAKE]   = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    t.entry[SPARROW_NR_THREAD_SPAWN] = static_cast<uint8_t>(SPARROW_SC_SHADOW);
    return t;
}();

/* 仅本文件消费：越界 nr 安全 fail-closed 为 RSVD，不做越界读表。 */
inline constexpr uint64_t syscall_class_of(uint64_t nr)
{
    if (nr >= SPARROW_SYSCALL_CLASS_TABLE_SIZE) return SPARROW_SC_RSVD;
    return static_cast<uint64_t>(SPARROW_SYSCALL_CLASS_TABLE[nr] & 0x3u);
}

/* 保留位 [7:2] 当前必须全 0（编译期强制）。 */
constexpr bool sparrow_syscall_class_table_reserved_zero()
{
    for (uint32_t i = 0; i < SPARROW_SYSCALL_CLASS_TABLE_SIZE; ++i) {
        if ((SPARROW_SYSCALL_CLASS_TABLE[i] & 0xFCu) != 0) return false;
    }
    return true;
}
static_assert(sparrow_syscall_class_table_reserved_zero(),
              "syscall class table bits[7:2] must stay zero");
using syscall_entry_fn_t = void (*)(x64_standard_context_v2* uf);

struct syscall_entry_t {
    /* 表对象本身 constexpr（落 .rodata）；成员不写 const 以便 constexpr lambda
     * 先整体填空洞再逐项覆盖。direct_fun_entry 编译期写死为架构级 wrapper，
     * 统一签名 syscall_entry_fn_t，由编译器检查表项签名一致。 */
    syscall_entry_fn_t direct_fun_entry;
    const char* name;
};

/* ════════════════════════════════════════════════════════════════════════
 * 当前用户上下文解析（fail-loud）
 *
 * 统一规则：
 *   · uf != nullptr → 直接使用该指针作为用户帧（class 0/2 的 rsp0 原始帧）；
 *   · uf == nullptr → GS 取当前 task，使用 &task->uctx->xtd_ctx（class 1 影子）；
 *   · GS 取不到 task、task->uctx == nullptr、或需要 process 时 proc == nullptr
 *     一律 panic_v2 立即停住，绝不返回错误码/静默兜底。
 * ════════════════════════════════════════════════════════════════════════ */
inline task* x64_current_task_from_gs(x64_standard_context_v2* diag)
{
    const uint64_t raw = read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);
    task* t = reinterpret_cast<task*>(raw);
    if (t == nullptr) {
        panic_v2(diag, "x64 syscall wrapper: GS current task is null");
    }
    return t;
}

inline task* x64_current_user_task(x64_standard_context_v2* diag)
{
    task* t = x64_current_task_from_gs(diag);
    if (t->uctx == nullptr) {
        panic_v2(diag, "x64 syscall wrapper: task tid=%llx has null uctx",
                 (unsigned long long)t->get_tid());
    }
    return t;
}

inline process* x64_process_of(task* t, x64_standard_context_v2* diag)
{
    if (t->uctx == nullptr) {
        panic_v2(diag, "x64 syscall wrapper: task tid=%llx has null uctx",
                 (unsigned long long)t->get_tid());
    }
    process* p = t->uctx->proc;
    if (p == nullptr) {
        panic_v2(diag, "x64 syscall wrapper: task tid=%llx has null proc",
                 (unsigned long long)t->get_tid());
    }
    return p;
}

inline process* x64_current_process(x64_standard_context_v2* diag)
{
    return x64_process_of(x64_current_task_from_gs(diag), diag);
}

inline x64_standard_context_v2* x64_current_uctx_frame()
{
    task* t = x64_current_task_from_gs(nullptr);
    if (t->uctx == nullptr) {
        panic_v2(nullptr, "x64_current_uctx_frame: task tid=%llx has null uctx",
                 (unsigned long long)t->get_tid());
    }
    return &t->uctx->xtd_ctx;
}

/* class 0/2 传 rsp0 帧；class 1 影子传 nullptr 走 GS 取 uctx->xtd_ctx。 */
inline x64_standard_context_v2* x64_wrapper_frame(x64_standard_context_v2* uf)
{
    return uf != nullptr ? uf : x64_current_uctx_frame();
}

/* ════════════════════════════════════════════════════════════════════════
 * x64 syscall wrapper（统一签名 void (*)(x64_standard_context_v2* uf)）
 *
 * wrapper 从 GS 取当前 task/process、从用户帧解参调用类型化业务函数，
 * 把结果写回 f->rax（位模式与旧 int64_t 返回值一致）。真正的 nr→入口映射
 * 统一落在下方 SPARROW_SYSCALL_TABLE，门与 main 都只查那张表。
 * ════════════════════════════════════════════════════════════════════════ */
void x64_sys_write(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(usys_vfs::do_write(p, f->rdi, f->rsi, f->rdx));
}
void x64_sys_mmap(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    /* 0.2.2：文件背衬 MAP_PRIVATE 需经 vfs_fd_get 取 fd_lock（kmutex，可睡眠），
     * 不能留在 IF=0 直通路径，故 mmap 进系统调用表并归 class 1 SHADOW（priv_stack、IF=1）。 */
    f->rax = static_cast<uint64_t>(
        usys_mm::do_mmap(p, f->rdi, f->rsi, f->rdx, f->rcx, f->r8, f->r9));
}
void x64_sys_futex_wake(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    task* t = x64_current_user_task(f);
    process* p = x64_process_of(t, f);
    f->rax = static_cast<uint64_t>(do_futex_wake(t, p, f->rdi, f->rsi));
}
void x64_sys_mprotect(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    /* mprotect 刷新 PTE 后需跨核 TLB shootdown（returnable IPI 要求线程态
     * IF=1、不持 IF=0 临界区），故迁入系统调用表（priv_stack、IF=1）。 */
    f->rax = static_cast<uint64_t>(
        usys_mm::do_mprotect(p, f->rdi, f->rsi, f->rdx));
}
void x64_sys_munmap(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    /* 同 mprotect：撤 PTE 后跨核失效必须在线程态 IF=1 发 IPI/等 ACK，
     * 不能留在 int 227 的 IF=0 直通路径。 */
    f->rax = static_cast<uint64_t>(usys_mm::do_munmap(p, f->rdi, f->rsi));
}
void x64_sys_brk(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(usys_mm::do_brk(p, f->rdi));
}
void x64_sys_thread_spawn(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    task* t = x64_current_user_task(f);
    process* p = x64_process_of(t, f);
    f->rax = static_cast<uint64_t>(
        usys_proc::do_thread_spawn(t, p, f->rdi, f->rsi));
}
void x64_sys_read(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(usys_vfs::do_read(p, f->rdi, f->rsi, f->rdx));
}
void x64_sys_close(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(usys_vfs::do_close(p, f->rdi));
}
void x64_sys_lseek(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(
        usys_vfs::do_lseek(p, f->rdi, (int64_t)f->rsi, (int)f->rdx));
}
void x64_sys_fstat(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(usys_vfs::do_fstat(p, f->rdi, f->rsi));
}
void x64_sys_openat(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(
        usys_vfs::do_openat(p, (int64_t)f->rdi, f->rsi,
                            (uint32_t)f->rdx, (uint32_t)f->rcx));
}
void x64_sys_chdir(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(usys_vfs::do_chdir(p, f->rdi));
}
void x64_sys_getcwd(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(usys_vfs::do_getcwd(p, f->rdi, f->rsi));
}
void x64_sys_mkdir(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(
        usys_vfs::do_mkdir(p, f->rdi, (uint32_t)f->rsi));
}
void x64_sys_rmdir(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(usys_vfs::do_rmdir(p, f->rdi));
}
void x64_sys_unlink(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(usys_vfs::do_unlink(p, f->rdi));
}
void x64_sys_rename(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(usys_vfs::do_rename(p, f->rdi, f->rsi));
}
void x64_sys_link(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(usys_vfs::do_link(p, f->rdi, f->rsi));
}
void x64_sys_symlink(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(usys_vfs::do_symlink(p, f->rdi, f->rsi));
}
void x64_sys_readlink(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(
        usys_vfs::do_readlink(p, f->rdi, f->rsi, f->rdx));
}
void x64_sys_statfs(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(usys_vfs::do_statfs(p, f->rdi, f->rsi));
}
void x64_sys_getdents64(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(
        usys_vfs::do_getdents64(p, f->rdi, f->rsi, f->rdx));
}
void x64_sys_newfstatat(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(
        usys_vfs::do_newfstatat(p, (int64_t)f->rdi, f->rsi,
                                f->rdx, (uint32_t)f->rcx));
}
void x64_sys_fsync(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(usys_vfs::do_fsync(p, f->rdi));
}
void x64_sys_mknod(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(
        usys_vfs::do_mknod(p, f->rdi, (uint32_t)f->rsi, f->rdx));
}
void x64_sys_ioctl(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(
        usys_vfs::do_ioctl(p, f->rdi, (uint32_t)f->rsi, f->rdx));
}
void x64_sys_msync(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(usys_vfs::do_msync(p, f->rdi, f->rsi, f->rdx));
}
void x64_sys_truncate(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(usys_vfs::do_truncate(p, f->rdi, f->rsi));
}
void x64_sys_ftruncate(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(usys_vfs::do_ftruncate(p, f->rdi, f->rsi));
}
void x64_sys_fallocate(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(
        usys_vfs::do_fallocate(p, f->rdi, (uint32_t)f->rsi,
                               (int64_t)f->rdx, f->rcx));
}
void x64_sys_pread(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(
        usys_vfs::do_pread(p, f->rdi, f->rsi, f->rdx, (int64_t)f->rcx));
}
void x64_sys_pwrite(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    process* p = x64_current_process(f);
    f->rax = static_cast<uint64_t>(
        usys_vfs::do_pwrite(p, f->rdi, f->rsi, f->rdx, (int64_t)f->rcx));
}

/* ── 系统调用入口表（rodata 静态平铺，8 KiB 项，与 class 表同下标）────────
 *
 * 设计：每个已绑定 nr 在 SPARROW_SYSCALL_CLASS_TABLE 里有唯一 class，在本表
 * 里有唯一架构 wrapper 入口与诊断名；未使用槽位 direct_fun_entry=nullptr/
 * name=nullptr。不再用按 nr 的 switch-case 分派，查表后直接以
 * syscall_entry_fn_t 调用。
 *
 * 表是私有的，仅本文件消费。
 * ════════════════════════════════════════════════════════════════════════ */
int64_t do_arch_prctl(task* t, uint64_t code, uint64_t arg);   // 定义在下方 arch_prctl 段

void x64_sys_arch_prctl(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    task* t = x64_current_user_task(f);
    (void)x64_process_of(t, f);   // 需要 process 时 proc 必须非空
    f->rax = static_cast<uint64_t>(do_arch_prctl(t, f->rdi, f->rsi));
}

void x64_sys_nanosleep(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    task* t = x64_current_user_task(f);
    uint64_t us = 0;
    const int64_t prep = usys_proc::nanosleep_prepare(t, f->rdi, &us);
    if (prep < 0) {
        f->rax = static_cast<uint64_t>(prep);
        return;
    }
    f->rax = 0;                           // 睡满醒来看到的返回值
    user_task_sleep_hres(t, f, us);       // 成功路径永不返回
    panic_v2(f, "nanosleep wrapper returned without switching (tid=%llx)",
             (unsigned long long)t->get_tid());
}
void x64_sys_exit(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    task* t = x64_current_user_task(f);
    process* p = x64_process_of(t, f);
    usys_proc::do_exit(t, p, f->rdi);     // [[noreturn]]
    panic_v2(f, "exit wrapper returned without exit (tid=%llx)",
             (unsigned long long)t->get_tid());
}
void x64_sys_exit_group(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    task* t = x64_current_user_task(f);
    process* p = x64_process_of(t, f);
    usys_proc::do_exit_group(t, p, f->rdi);   // [[noreturn]]
    panic_v2(f, "exit_group wrapper returned without exit (tid=%llx)",
             (unsigned long long)t->get_tid());
}
void x64_sys_futex_wait(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = x64_wrapper_frame(uf);
    task* t = x64_current_user_task(f);
    f->rax = static_cast<uint64_t>(
        do_futex_wait(t, f, f->rdi, f->rsi, f->rdx));
}

struct sparrow_syscall_table_t {
    syscall_entry_t entry[SPARROW_SYSCALL_CLASS_TABLE_SIZE];
    constexpr const syscall_entry_t& operator[](uint64_t nr) const { return entry[nr]; }
};

#define SPARROW_SYS_ENTRY(nr, fn, nm) \
    t.entry[(nr)] = syscall_entry_t{ &(fn), (nm) }

/* GCC -mcmodel=kernel 会把 >64 KiB 的 const 对象放进 .lrodata 孤儿段（当前
 * kld.ld 不收集），显式压回 .rodata 输出段；表仍是静态只读数据。 */
inline constexpr sparrow_syscall_table_t SPARROW_SYSCALL_TABLE
    __attribute__((section(".rodata"))) = [] {
    sparrow_syscall_table_t t{};
    for (uint32_t i = 0; i < SPARROW_SYSCALL_CLASS_TABLE_SIZE; ++i) {
        t.entry[i].direct_fun_entry = nullptr;
        t.entry[i].name = nullptr;
    }

    /* Linux x86_64 兼容区 [0, 0x1000] */
    SPARROW_SYS_ENTRY(LINUX_NR_READ,         x64_sys_read,         "read");
    SPARROW_SYS_ENTRY(LINUX_NR_WRITE,        x64_sys_write,        "write");
    SPARROW_SYS_ENTRY(LINUX_NR_CLOSE,        x64_sys_close,        "close");
    SPARROW_SYS_ENTRY(LINUX_NR_FSTAT,        x64_sys_fstat,        "fstat");
    SPARROW_SYS_ENTRY(LINUX_NR_LSEEK,        x64_sys_lseek,        "lseek");
    SPARROW_SYS_ENTRY(LINUX_NR_MMAP,         x64_sys_mmap,         "mmap");
    SPARROW_SYS_ENTRY(LINUX_NR_MPROTECT,     x64_sys_mprotect,     "mprotect");
    SPARROW_SYS_ENTRY(LINUX_NR_MUNMAP,       x64_sys_munmap,       "munmap");
    SPARROW_SYS_ENTRY(LINUX_NR_BRK,          x64_sys_brk,          "brk");
    SPARROW_SYS_ENTRY(LINUX_NR_IOCTL,        x64_sys_ioctl,        "ioctl");
    SPARROW_SYS_ENTRY(LINUX_NR_PREAD,        x64_sys_pread,        "pread");
    SPARROW_SYS_ENTRY(LINUX_NR_PWRITE,       x64_sys_pwrite,       "pwrite");
    SPARROW_SYS_ENTRY(LINUX_NR_MSYNC,        x64_sys_msync,        "msync");
    SPARROW_SYS_ENTRY(LINUX_NR_FSYNC,        x64_sys_fsync,        "fsync");
    SPARROW_SYS_ENTRY(LINUX_NR_TRUNCATE,     x64_sys_truncate,     "truncate");
    SPARROW_SYS_ENTRY(LINUX_NR_FTRUNCATE,    x64_sys_ftruncate,    "ftruncate");
    SPARROW_SYS_ENTRY(LINUX_NR_GETCWD,       x64_sys_getcwd,       "getcwd");
    SPARROW_SYS_ENTRY(LINUX_NR_CHDIR,        x64_sys_chdir,        "chdir");
    SPARROW_SYS_ENTRY(LINUX_NR_RENAME,       x64_sys_rename,       "rename");
    SPARROW_SYS_ENTRY(LINUX_NR_MKDIR,        x64_sys_mkdir,        "mkdir");
    SPARROW_SYS_ENTRY(LINUX_NR_MKNOD,        x64_sys_mknod,        "mknod");
    SPARROW_SYS_ENTRY(LINUX_NR_RMDIR,        x64_sys_rmdir,        "rmdir");
    SPARROW_SYS_ENTRY(LINUX_NR_LINK,         x64_sys_link,         "link");
    SPARROW_SYS_ENTRY(LINUX_NR_UNLINK,       x64_sys_unlink,       "unlink");
    SPARROW_SYS_ENTRY(LINUX_NR_SYMLINK,      x64_sys_symlink,      "symlink");
    SPARROW_SYS_ENTRY(LINUX_NR_READLINK,     x64_sys_readlink,     "readlink");
    SPARROW_SYS_ENTRY(LINUX_NR_STATFS,       x64_sys_statfs,       "statfs");
    SPARROW_SYS_ENTRY(LINUX_NR_GETDENTS64,   x64_sys_getdents64,   "getdents64");
    SPARROW_SYS_ENTRY(LINUX_NR_OPENAT,       x64_sys_openat,       "openat");
    SPARROW_SYS_ENTRY(LINUX_NR_NEWFSTATAT,   x64_sys_newfstatat,   "newfstatat");
    SPARROW_SYS_ENTRY(LINUX_NR_FALLOCATE,    x64_sys_fallocate,    "fallocate");
    SPARROW_SYS_ENTRY(LINUX_NR_ARCH_PRCTL,   x64_sys_arch_prctl,   "arch_prctl");
    SPARROW_SYS_ENTRY(LINUX_NR_NANOSLEEP,    x64_sys_nanosleep,    "nanosleep");
    SPARROW_SYS_ENTRY(LINUX_NR_EXIT,         x64_sys_exit,         "exit");
    SPARROW_SYS_ENTRY(LINUX_NR_EXIT_GROUP,   x64_sys_exit_group,   "exit_group");

    /* SparrowOS 私有区 (0x1000, 0x1FFF] */
    SPARROW_SYS_ENTRY(SPARROW_NR_FUTEX_WAIT,   x64_sys_futex_wait,   "futex_wait");
    SPARROW_SYS_ENTRY(SPARROW_NR_FUTEX_WAKE,   x64_sys_futex_wake,   "futex_wake");
    SPARROW_SYS_ENTRY(SPARROW_NR_THREAD_SPAWN, x64_sys_thread_spawn, "thread_spawn");
    return t;
}();

#undef SPARROW_SYS_ENTRY

inline const syscall_entry_t* syscall_entry_of(uint64_t nr)
{
    if (nr >= SPARROW_SYSCALL_CLASS_TABLE_SIZE) return nullptr;
    return &SPARROW_SYSCALL_TABLE[nr];
}

inline syscall_entry_fn_t syscall_entry_fn_of(uint64_t nr)
{
    const syscall_entry_t* e = syscall_entry_of(nr);
    if (e == nullptr || e->direct_fun_entry == nullptr) return nullptr;
    return e->direct_fun_entry;
}

inline bool shadow_nr_handled(uint64_t nr)
{
    return syscall_class_of(nr) == SPARROW_SC_SHADOW && syscall_entry_fn_of(nr) != nullptr;
}

constexpr bool sparrow_syscall_tables_consistent()
{
    for (uint32_t i = 0; i < SPARROW_SYSCALL_CLASS_TABLE_SIZE; ++i) {
        const uint8_t cls = SPARROW_SYSCALL_CLASS_TABLE[i] & 0x3u;
        const bool has_fn   = SPARROW_SYSCALL_TABLE[i].direct_fun_entry != nullptr;
        const bool has_name = SPARROW_SYSCALL_TABLE[i].name != nullptr;
        if (cls == SPARROW_SC_RSVD) {
            if (has_fn || has_name) return false;
        } else {
            if (!has_fn || !has_name) return false;
        }
    }
    return true;
}
static_assert(sparrow_syscall_tables_consistent(),
              "syscall class table and entry table drifted");

/* ════════════════════════════════════════════════════════════════════════
 * user_syscall_shadow_main — class 1 SHADOW 影子业务体（priv_stack 上，IF=1）
 *
 * 由 user_abi_cpp_enter_v2 的 class 1 分支直接 iret 到这里：rdi = task*，
 * 契约 noreturn。入口 rsp 按 SysV 函数入口对齐为 %16 == 8（无 call 压入的
 * 返回地址）；rflags = INIT_DEFAULT_RFLAGS(0x202) 保证 DF=0，因此无需 asm
 * 胶水的第一拍 cld。
 * 用户现场唯一副本在 t->uctx->xtd_ctx（入口已在 IF=0 临界区存好），
 * 这里只读它、最后写回 rax，绝不重新保存内核影子帧。
 *
 * M3.0 只接管 write；M3.1 放开全部 class 1；M3-3 起再加 VFS 五个
 * （read / close / lseek / fstat / openat）；D-3 起 write 全 fd 走 VFS。
 * ════════════════════════════════════════════════════════════════════════ */
[[noreturn]] void user_syscall_shadow_main(task* t)
{
    if (t == nullptr || t->uctx == nullptr) {
        panic_v2(nullptr, "shadow main: null task/uctx");
    }

    process* p = t->uctx->proc;
    if (p == nullptr) {
        panic_v2(nullptr, "shadow main: null proc (tid=%llx)",
                 (unsigned long long)t->get_tid());
    }

    x64_standard_context_v2* uf = &t->uctx->xtd_ctx;
    const uint64_t nr = uf->rax;
    obs_note_syscall(t, nr);

    const syscall_entry_fn_t fn =
        (syscall_class_of(nr) == SPARROW_SC_SHADOW) ? syscall_entry_fn_of(nr) : nullptr;
    if (fn != nullptr) {
        fn(nullptr);   // class 1：wrapper 经 GS 解析 &t->uctx->xtd_ctx 并写 uf->rax
    } else {
        /* 不应到达：门只放表里的 nr 进来。到达即说明入口门漏了，属内核 bug 线索。 */
        pr_warn("[usys-shadow] unexpected nr=%llu tid=%llu -> ENOSYS\n",
                (unsigned long long)nr, (unsigned long long)t->get_tid());
        uf->rax = static_cast<uint64_t>(static_cast<int64_t>(-ENOSYS));
    }

    /* syscall 返回用户前安全点：wrapper 已返回、其内部锁守卫全部释放。
     * 若 victim 在 shadow 内核路径中被抢占期间收到 SIGNAL_TERMINATE，sched
     * 选主不会在 choose=priv 时抽走内核栈（per_processor_scheduler 安全点门），
     * 这里补上交付：pending 时走组终止自裁，否则立即返回。 */
    user_deliver_pending(t);
    // [核弹雨修复] 进入 u_ctx 切栈前必须 IF=0：idt_style_load 会把 RSP 指向
    // u_ctx_t 槽，IF=1 时到来的 IRQ/IPI 会踩坏相邻 uctx/proc/as。iret 恢复 IF。
    interrupt_guard g;
    t->choose = task::ctx_choose::u_ctx;
    t->atomic_load();   // u_ctx 分支：shift_addresSpace(user AS) + iret，不返回

    panic_v2(nullptr, "shadow main atomic_load returned (tid=%llx nr=%llu)",
             (unsigned long long)t->get_tid(), (unsigned long long)nr);
}


} // namespace

/* ════════════════════════════════════════════════════════════════════════
 * arch_prctl — nr=158 / class=0 FAST（0.1 TLS）
 *
 * 只实现 FS/GS 四个 code；ARCH_SET_CPUID 与其余一切 code → -EINVAL。
 * 关键语义（见 tls_fs_gs_0_1_draft.md §3）：
 *   · FS：内核态 IA32_FS_BASE 就是用户的，直接 rd/wrmsr；
 *   · GS：内核态 swapgs 之后 IA32_KERNEL_GS_BASE 才是用户 base，
 *         **绝不能**碰 IA32_GS_BASE（那是内核每核 base，写坏即崩）。
 *   · SET_* 只接受低规范半区地址（bit47=0，< 0x0000800000000000）：
 *     CR4.FSGSBASE 关闭后 base 写入只有这一条内核路径，索性把用户
 *     FS/GS base 钉死在低半区，内核侧不必再考虑 base 落在内核 VA 的情形。
 * SET_* 同步 uctx 字段：任务切换不在本临界区内，立即同步可避免
 * 「刚设完就切走、切回时用旧值」的窗口（§6.2）。
 * ════════════════════════════════════════════════════════════════════════ */
namespace {

/* 用户 FS/GS base 的合法域：4 级分页低规范半区。
 *   · bit47 == 0  ⇒ 地址落在 0x0000_0000_0000_0000 – 0x0000_7FFF_FFFF_FFFF；
 *   · 同时排除非规范值（bit47=1 但 bit63:47 不全 1）与内核高半区；
 *   · 写 MSR 前挡掉，避免 ring0 里因为非规范值吃 #GP（§6.3 / R4）。 */
inline bool is_user_low_addr(uint64_t v)
{
    return (v >> 47) == 0;
}

int64_t do_arch_prctl(task* t, uint64_t code, uint64_t arg)
{
    u_ctx_t* u = t->uctx;
    process* p = u->proc;

    int64_t ret = 0;
    switch (code) {
    case SPARROW_ARCH_SET_FS:
        if (!is_user_low_addr(arg)) {
            pr_warn("[usys] arch_prctl SET_FS: not a low user addr 0x%llx -> EINVAL\n",
                    (unsigned long long)arg);
            ret = -EINVAL;
            break;
        }
        wrmsr_func(msr::syscall::IA32_FS_BASE, arg);
        u->fs_base = arg;                 // 切换恢复源（§6.2）
        break;

    case SPARROW_ARCH_SET_GS:
        if (!is_user_low_addr(arg)) {
            pr_warn("[usys] arch_prctl SET_GS: not a low user addr 0x%llx -> EINVAL\n",
                    (unsigned long long)arg);
            ret = -EINVAL;
            break;
        }
        // swapgs 之后，用户 GS base 只存在于 KERNEL_GS_BASE（§3 / R1）。
        wrmsr_func(msr::syscall::IA32_KERNEL_GS_BASE, arg);
        u->gs_base = arg;
        break;

    case SPARROW_ARCH_GET_FS: {
        const uint64_t v = rdmsr(msr::syscall::IA32_FS_BASE);
        const int k = user_mem::write_u64(p, arg, v);
        if (k < 0) {
            pr_warn("[usys] arch_prctl GET_FS: bad user ptr 0x%llx -> EFAULT\n",
                    (unsigned long long)arg);
            ret = -EFAULT;
        }
        break;
    }

    case SPARROW_ARCH_GET_GS: {
        const uint64_t v = rdmsr(msr::syscall::IA32_KERNEL_GS_BASE);
        const int k = user_mem::write_u64(p, arg, v);
        if (k < 0) {
            pr_warn("[usys] arch_prctl GET_GS: bad user ptr 0x%llx -> EFAULT\n",
                    (unsigned long long)arg);
            ret = -EFAULT;
        }
        break;
    }

    default:
        pr_warn("[usys] arch_prctl code=0x%llx unsupported -> EINVAL\n",
                (unsigned long long)code);
        ret = -EINVAL;
        break;
    }

    pr_notice("[usys] arch_prctl tid=%llu code=0x%llx arg=0x%llx ret=%lld\n",
              (unsigned long long)t->get_tid(), (unsigned long long)code,
              (unsigned long long)arg, (long long)ret);
    return ret;
}

} // namespace

extern "C" void user_abi_cpp_enter_v2(x64_standard_context_v2 *frame)
{
    // int 227 直接系统调用唯一入口（v2）。frame 是 rsp0 上的真实用户态上下文：
    // class 0/2 wrapper 直接改它、正常返回由 asm iret；class 1 保存到 uctx 后
    // 切 priv_stack 影子，wrapper 以 nullptr 进入、从 uctx 取权威帧。
    // 入口 IF=0；interrupt_guard 保持整个入口临界区 IF=0，正常返回时由
    // asm iret 用用户帧 RFLAGS 恢复用户 IF；切走路径不返回，析构不执行。
    interrupt_guard g;

    // 只允许 ring3 发 int 227；CS.RPL 非 3 说明内核自己调了 uabi，属内核 bug。
    if ((frame->core_ctx.idtctx.iret.cs & 3ull) != 3ull) {
        panic_v2(frame, "kernel call a uabi");
    }

    const uint64_t nr = frame->rax;
    const uint8_t  sc_t = static_cast<uint8_t>(syscall_class_of(nr));

    if (sc_t == SPARROW_SC_RSVD) {
        pr_warn("[usys-v2] ENOSYS nr=0x%llx (out-of-range or unused slot)\n",
                (unsigned long long)nr);
        const int64_t ret = -ENOSYS;
        frame->rax = (uint64_t)ret;
        return;
    }

    const uint64_t t_raw = read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);
    task* t = reinterpret_cast<task*>(t_raw);
    if (t == nullptr || t->uctx == nullptr || t->uctx->proc == nullptr) {
        pr_err("[usys-v2] int227 without user context rax=0x%llx nr=%llu class=%u\n",
               (unsigned long long)frame->rax, (unsigned long long)nr,
               (unsigned)sc_t);
        panic_v2(frame,
                 "int227 without user context (task=0x%llx uctx=0x%llx proc=0x%llx "
                 "rax=0x%llx nr=%llu class=%u)",
                 (unsigned long long)t_raw,
                 (unsigned long long)(t != nullptr && t->uctx != nullptr
                                          ? reinterpret_cast<uint64_t>(t->uctx)
                                          : 0ULL),
                 (unsigned long long)(t != nullptr && t->uctx != nullptr &&
                                              t->uctx->proc != nullptr
                                          ? reinterpret_cast<uint64_t>(t->uctx->proc)
                                          : 0ULL),
                 (unsigned long long)frame->rax, (unsigned long long)nr,
                 (unsigned)sc_t);
    }

    switch (sc_t) {
    case SPARROW_SC_FAST: {
        // class 0：直接在当前特权上下文调用并返回；不保存 uctx、不切影子。
        const syscall_entry_fn_t fn = syscall_entry_fn_of(nr);
        if (fn == nullptr) {
            pr_warn("[usys-v2] FAST nr=%llu missing entry -> ENOSYS\n",
                    (unsigned long long)nr);
            frame->rax = static_cast<uint64_t>(static_cast<int64_t>(-ENOSYS));
            return;
        }
        const uint64_t obs_tsc0 = obs_rdtsc();
        obs_note_syscall(t, nr);
        fn(frame);
        obs_note_syscall_cycles(t, obs_rdtsc() - obs_tsc0);
        return;
    }

    case SPARROW_SC_SHADOW: {
        // class 1：先保存用户现场为唯一副本，再按 nr 配好 priv_ctx，
        // 无脑 iret 落到 priv_stack 上的影子业务体（IF=1 可抢占）。
        if (!shadow_nr_handled(nr)) {
            pr_warn("[usys-v2] SHADOW nr=%llu has no shadow handler -> ENOSYS\n",
                    (unsigned long long)nr);
            const int64_t ret = -ENOSYS;
            frame->rax = (uint64_t)ret;
            return;
        }
        if (t->priv_stack_base == 0 || t->priv_stack_pages == 0) {
            panic_v2(frame, "SHADOW syscall without priv_stack (tid=%llx nr=%llu)",
                     (unsigned long long)t->get_tid(),
                     (unsigned long long)nr);
        }

        asm volatile("cli" ::: "memory");   // 临界区/切栈期间不接中断
        t->uctx->xtd_ctx = *frame;          // 用户 GPR + iret 帧的唯一副本
        t->choose = task::ctx_choose::u_ctx;
        ++t->obs.shadow_count;

        __builtin_memset(&t->priv_ctx, 0, sizeof t->priv_ctx);
        t->priv_ctx.rdi = (uint64_t)t;                          // 第 1 参：task*
        t->priv_ctx.core_ctx.idtctx.iret.rip =
            (uint64_t)&user_syscall_shadow_main;                // 直接落到 C 业务体
        /* 直接 iret 到 C 函数没有 call 压入的返回地址，必须手工满足 SysV
         * 函数入口对齐：入口 rsp % 16 == 8。priv_stack 顶页对齐（%16==0），
         * top - 72 既满足 %16==8，又低于 kthread_common_save 的栈界
         * top - 64（否则 entry 头几条指令若被中断命中，保存检查会判 OOR）；
         * 函数 noreturn，不读返回地址。 */
        t->priv_ctx.core_ctx.idtctx.iret.rsp =
            t->priv_stack_base + ((uint64_t)t->priv_stack_pages << 12) - 72;
        t->priv_ctx.core_ctx.idtctx.iret.cs = (uint64_t)(K_cs_idx << 3);
        t->priv_ctx.core_ctx.idtctx.iret.ss = (uint64_t)(K_ds_ss_idx << 3);
        /* IF=1 可抢占；DF=0 由帧 RFLAGS 在 iret 时装载，无需 cld 胶水。 */
        t->priv_ctx.core_ctx.idtctx.iret.rflags = INIT_DEFAULT_RFLAGS;

        static bool evidence_logged = false;
        if (!evidence_logged) {
            evidence_logged = true;
            pr_notice("[usys-shadow] syscall entered priv_stack tid=%llu nr=%llu\n",
                      (unsigned long long)t->get_tid(),
                      (unsigned long long)nr);
        }

        asm volatile("cli" ::: "memory");   // 切栈前关中断（加载桩内亦有 cli 兜底）
        t->choose = task::ctx_choose::priv;
        t->atomic_load();   // 不返回；priv 分支 iret 到 user_syscall_shadow_main

        panic_v2(frame, "shadow atomic_load returned (tid=%llx nr=%llu)",
                 (unsigned long long)t->get_tid(), (unsigned long long)nr);
    }

    case SPARROW_SC_BLOCK: {
        // class 2：与 FAST 同形，直接传 rsp0 帧；不写 uctx、不改 choose。
        // wrapper 快路径写 frame->rax 后返回；慢路径由 wrapper 自己保存现场并切走。
        const syscall_entry_fn_t fn = syscall_entry_fn_of(nr);
        if (fn == nullptr) {
            pr_warn("[usys-v2] BLOCK nr=%llu missing entry -> ENOSYS\n",
                    (unsigned long long)nr);
            frame->rax = static_cast<uint64_t>(static_cast<int64_t>(-ENOSYS));
            return;
        }
        const uint64_t obs_tsc0 = obs_rdtsc();
        obs_note_syscall(t, nr);
        fn(frame);
        obs_note_syscall_cycles(t, obs_rdtsc() - obs_tsc0);
        return;
    }

    default: {
        frame->rax = (uint64_t)(int64_t)-ENOSYS;
        return;
    }
    }
}
