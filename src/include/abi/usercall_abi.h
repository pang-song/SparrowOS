#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * abi/usercall_abi.h — SparrowOS usercall ABI 契约（v0.0.0）
 *
 * 这是**内核与用户空间之间唯一的 ABI 头**：
 *   · 内核侧：src/user/syscall.cpp / src/include/user/syscall.h 只从本文件取常量；
 *   · 用户侧：userland/0.0/ 的 runtime 只从本文件取常量；
 *   · 本文件必须保持 freestanding-safe：只依赖 <stdint.h>，不引任何内核头。
 *
 * 任何调用号 / class / errno / mmap 常量 / 结构体布局的变化，都先改本文件，
 * 再同步两端；版本语义见 Docs/SparrowOS_user_call/uabi_versioning_draft.md。
 *
 * rax 编码（int 227 入口）：
 *     bits[63:62] = class
 *     bits[61:0]  = nr
 * 参数：SysV 六寄存器 rdi/rsi/rdx/rcx/r8/r9；返回：rax（非负 / -errno）。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

/* ── rax 编码 ── */
inline constexpr uint32_t SPARROW_SYSCALL_CLASS_SHIFT = 62;
inline constexpr uint64_t SPARROW_SYSCALL_NR_MASK     = (1ull << 62) - 1;

inline constexpr uint64_t sparrow_syscall_class(uint64_t rax)
{
    return rax >> SPARROW_SYSCALL_CLASS_SHIFT;
}
inline constexpr uint64_t sparrow_syscall_nr(uint64_t rax)
{
    return rax & SPARROW_SYSCALL_NR_MASK;
}
inline constexpr uint64_t sparrow_syscall_enc(uint64_t cls, uint64_t nr)
{
    return (cls << SPARROW_SYSCALL_CLASS_SHIFT) | (nr & SPARROW_SYSCALL_NR_MASK);
}

/* ── class 取值（direct_syscall_abi_draft.md §1.1）── */
inline constexpr uint64_t SPARROW_SC_FAST   = 0;   // 特权上下文有界快路径
inline constexpr uint64_t SPARROW_SC_SHADOW = 1;   // 特权影子上下文（v0.0.0 暂不切）
inline constexpr uint64_t SPARROW_SC_BLOCK  = 2;   // 直接调度器操作（exit / yield / sleep）
inline constexpr uint64_t SPARROW_SC_RSVD   = 3;   // 保留 → -ENOSYS

/* ── 0.1 write（class 1 SHADOW，见
 *    Docs/SparrowOS_user_call/console_ring_0_1_draft.md）
 *
 * 参数：rdi = fd（1=stdout / 2=stderr），rsi = 用户缓冲 VA，rdx = 字节数。
 * 返回：接受的字节数（可能 < rdx = short write）/ -EBADF / -EFAULT。
 * 编号沿用 Linux x86_64（1）。 */
inline constexpr uint64_t SPARROW_NR_WRITE    = 1;  // class 1 SHADOW

/* ── v0.0.0 调用号（已实现；编号沿用 Linux x86_64）── */
inline constexpr uint64_t SPARROW_NR_MMAP     = 9;  // class 1 SHADOW
inline constexpr uint64_t SPARROW_NR_MPROTECT = 10; // class 1 SHADOW（0.0.2 预留）
inline constexpr uint64_t SPARROW_NR_MUNMAP   = 11; // class 1 SHADOW
inline constexpr uint64_t SPARROW_NR_BRK      = 12; // class 1 SHADOW（0.0.2 预留）
inline constexpr uint64_t SPARROW_NR_NANOSLEEP = 35; // class 2 BLOCK
inline constexpr uint64_t SPARROW_NR_EXIT     = 60; // class 2 BLOCK
/* ── 0.1 exit_group（class 2 BLOCK，见 console_ring_0_1_draft.md §8/§16）
 *
 * 单进程 / 单线程模型下与 exit(60) 语义相同：都复用 do_exit。
 * 编号沿用 Linux x86_64（231）；真实 musl 程序用它收尾。 */
inline constexpr uint64_t SPARROW_NR_EXIT_GROUP = 231; // class 2 BLOCK

/* ── 0.1 thread_spawn（class 1 SHADOW，nr 0x1020，见
 *    Docs/SparrowOS_user_call/spawn_thread_process_draft.md §2/§3）
 *
 * 参数：rdi = const struct sparrow_thread_ctx*，rsi = flags。
 * 返回：新线程 tid（>0）/ -errno。
 * FPU 不在结构里：新线程首次触碰 FPU 由内核交付「架构复位态」（§4）。 */
inline constexpr uint64_t SPARROW_NR_THREAD_SPAWN = 0x1020; // class 1 SHADOW
inline constexpr uint64_t SPARROW_RAX_THREAD_SPAWN =
    sparrow_syscall_enc(SPARROW_SC_SHADOW, SPARROW_NR_THREAD_SPAWN);

inline constexpr uint32_t SPARROW_SPAWN_DETACHED = 0x1u;
/* 0x2 = 入队后立刻启动：内核把新线程挂上目标核 ready_queue 之后，对那颗核补一发
 * 定向 resched IPI，让它从 idle/hlt 或长任务里立刻进调度器。
 * 缺省（0）= 只入队，等目标核下一个调度点认领 —— 与 0.1 之前的行为一致。
 * 与落点正交：线程仍发布到 launch_pid（当前恒为 CPU0），本标志只改"是否马上叫醒"。
 * 版本归属：patch 级增补（新 flag，既有语义不变）。 */
inline constexpr uint32_t SPARROW_SPAWN_IMMEDIATE = 0x2u;

/* ── futex 0.1（私有段，见 Docs/SparrowOS_user_call/futex_0_1_draft.md）──
 *
 * futex_wait（class 2 BLOCK，nr 0x1002）：
 *   rdi = uaddr（u64；必须 8 字节对齐）
 *   rsi = expected（u64；锁内与 *uaddr 比较）
 *   rdx = wake_off（相对微秒；0 = 无限阻塞）
 * futex_wake（class 1 SHADOW，nr 0x1003）：
 *   rdi = uaddr，rsi = n（~0ull = 全部）
 */
inline constexpr uint64_t SPARROW_NR_FUTEX_WAIT = 0x1002;  // class 2 BLOCK
inline constexpr uint64_t SPARROW_NR_FUTEX_WAKE = 0x1003;  // class 1 SHADOW
inline constexpr uint64_t SPARROW_RAX_FUTEX_WAIT =
    sparrow_syscall_enc(SPARROW_SC_BLOCK, SPARROW_NR_FUTEX_WAIT);
inline constexpr uint64_t SPARROW_RAX_FUTEX_WAKE =
    sparrow_syscall_enc(SPARROW_SC_SHADOW, SPARROW_NR_FUTEX_WAKE);

/* 线程创建上下文。字段只追加不改；reserved 必须为 0。
 * rflags 不在 ABI：入口恒为 0x202。
 * fs_base / gs_base：0 合法；非 0 必须在 user canonical 区。
 * clear_child_tid：0 = 无；v1 无 futex 时仅「退出时写 0」，不做唤醒。 */
struct sparrow_thread_ctx {
    uint64_t rip;
    uint64_t rsp;
    uint64_t fs_base;
    uint64_t gs_base;
    uint64_t clear_child_tid;
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint32_t flags;
    uint32_t reserved;
};
static_assert(sizeof(sparrow_thread_ctx) == 21 * sizeof(uint64_t),
              "sparrow_thread_ctx layout is ABI");

/* ── 0.1 TLS：arch_prctl（class 0 FAST，见
 *    Docs/SparrowOS_user_call/tls_fs_gs_0_1_draft.md §6）
 *
 * 参数：rdi = code，rsi = arg（SET_* 是 base 值；GET_* 是用户 u64 指针）。
 * 返回：0 / -EINVAL（code 不支持 / base 非规范）/ -EFAULT（GET_* 指针不可写）。
 * 编号沿用 Linux x86_64（158），但**只实现 FS/GS 四个 code**：
 * ARCH_SET_CPUID 明确不支持（-EINVAL），其余 code 一律 -EINVAL。 */
inline constexpr uint64_t SPARROW_NR_ARCH_PRCTL = 158; // class 0 FAST

inline constexpr uint64_t SPARROW_ARCH_SET_GS   = 0x1001;
inline constexpr uint64_t SPARROW_ARCH_SET_FS   = 0x1002;
inline constexpr uint64_t SPARROW_ARCH_GET_FS   = 0x1003;
inline constexpr uint64_t SPARROW_ARCH_GET_GS   = 0x1004;
inline constexpr uint64_t SPARROW_ARCH_SET_CPUID = 0x1011;  // 不支持 → -EINVAL

/* ── v0.0.0.1 nanosleep（class 2 BLOCK，见
 *    Docs/SparrowOS_user_call/nanosleep_v0.0.0.1_draft.md）
 *
 * 参数：rdi = **相对纳秒**（单个 64 位标量；不读用户内存，不传 timespec 指针）。
 * 返回：0 = 睡满醒来；-EINVAL = 超上限。
 * 上限 1 小时：v0.0.0.1 的 deadline 直接加在 uint64 µs 上，只是防呆，
 * 不是 POSIX 语义的一部分。 */
inline constexpr uint64_t SPARROW_NANOSLEEP_MAX_NS =
    3600ull * 1000ull * 1000ull * 1000ull;
inline constexpr uint64_t SPARROW_NS_PER_US = 1000ull;

/* ── errno（照抄 asm-generic/errno-base.h + errno.h）── */
inline constexpr int64_t EINVAL_V      = 22;
inline constexpr int64_t EFAULT_V      = 14;
inline constexpr int64_t EBADF_V       = 9;
inline constexpr int64_t EAGAIN_V      = 11;
inline constexpr int64_t ENOMEM_V      = 12;
inline constexpr int64_t EOPNOTSUPP_V  = 95;
inline constexpr int64_t ENOSYS_V      = 38;
inline constexpr int64_t ETIMEDOUT_V   = 110;

/* ── mmap 用户态常量（Linux 值）── */
inline constexpr uint64_t USER_PROT_NONE  = 0x0;
inline constexpr uint64_t USER_PROT_READ  = 0x1;
inline constexpr uint64_t USER_PROT_WRITE = 0x2;
inline constexpr uint64_t USER_PROT_EXEC  = 0x4;

inline constexpr uint64_t USER_MAP_SHARED    = 0x01;
inline constexpr uint64_t USER_MAP_PRIVATE   = 0x02;
inline constexpr uint64_t USER_MAP_FIXED     = 0x10;
inline constexpr uint64_t USER_MAP_ANONYMOUS = 0x20;

/* ── 基本页大小（v0.0.0 只用 4K）── */
inline constexpr uint64_t SPARROW_PAGE_SIZE = 4096ULL;
inline constexpr uint64_t SPARROW_PAGE_MASK = SPARROW_PAGE_SIZE - 1;

/* ── 编码后的入口 rax（用户 shim 直接用）── */
inline constexpr uint64_t SPARROW_RAX_WRITE =
    sparrow_syscall_enc(SPARROW_SC_SHADOW, SPARROW_NR_WRITE);
inline constexpr uint64_t SPARROW_RAX_MMAP =
    sparrow_syscall_enc(SPARROW_SC_SHADOW, SPARROW_NR_MMAP);
inline constexpr uint64_t SPARROW_RAX_MPROTECT =
    sparrow_syscall_enc(SPARROW_SC_SHADOW, SPARROW_NR_MPROTECT);
inline constexpr uint64_t SPARROW_RAX_MUNMAP =
    sparrow_syscall_enc(SPARROW_SC_SHADOW, SPARROW_NR_MUNMAP);
inline constexpr uint64_t SPARROW_RAX_BRK =
    sparrow_syscall_enc(SPARROW_SC_SHADOW, SPARROW_NR_BRK);
inline constexpr uint64_t SPARROW_RAX_NANOSLEEP =
    sparrow_syscall_enc(SPARROW_SC_BLOCK, SPARROW_NR_NANOSLEEP);
inline constexpr uint64_t SPARROW_RAX_EXIT =
    sparrow_syscall_enc(SPARROW_SC_BLOCK, SPARROW_NR_EXIT);
inline constexpr uint64_t SPARROW_RAX_EXIT_GROUP =
    sparrow_syscall_enc(SPARROW_SC_BLOCK, SPARROW_NR_EXIT_GROUP);
inline constexpr uint64_t SPARROW_RAX_ARCH_PRCTL =
    sparrow_syscall_enc(SPARROW_SC_FAST, SPARROW_NR_ARCH_PRCTL);
