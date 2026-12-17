#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * userland/0.1/include/user_thread.h — 0.1 世代线程创建用户侧 shim 声明
 *
 * 为什么单开一个头而不是改 userland/0.0/include/user_runtime.h：
 *   0.0 的 runtime/ABI 层按世代纪律「一个字节都不改」，thread_spawn（nr
 *   0x1020）只属于 0.1。
 *
 * ABI 结构 / 调用号 / class 编码 / 打开标志全部来自内核契约头
 * abi/usercall_abi.h（构建时 -I<repo>/src/include），这里不手抄数值。
 * 结构体布局与 reserved 必须按 ABI 头为准，本次内核侧并行实现。
 * ──────────────────────────────────────────────────────────────────────── */

#include "user_runtime.h"        // 包含 0.1 自有 user_runtime.h（常量来自 abi/usercall_abi.h）

/* sparrow_thread_spawn（class 1 SHADOW，nr 0x1020）：
 *   ctx  = 指向用户态 const struct sparrow_thread_ctx（内核只读拷贝，176 B）；
 *          ctx.cpu_mask：创建期 CPU 亲和掩码（位 i = 允许 CPU i；0 = 不限制，
 *          不继承 leader 掩码；高位出 online 核 → 返回 -EINVAL）。
 *   flags= 0 / SPARROW_SPAWN_DETACHED(0x1) / SPARROW_SPAWN_IMMEDIATE(0x2)。
 * 返回：新线程 tid（>0）/ -errno（内部错误 / 参数坏）。
 * 入口 rflags 恒为 0x202；rsp/rip 必须落在已映射的用户区。 */
extern "C" long user_thread_spawn(const struct sparrow_thread_ctx* ctx,
                                   unsigned long flags);

/* ── W6 线程封装 u_thread（内部 API，结构布局允许演进）──────────────────
 *
 * 设计依据：Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md §5.3
 * （2026-12-17 设计方拍板，§8-6）。
 *
 * 裸 user_thread_spawn 保留不变；u_thread_create 在其上接管：
 *   · 分配用户栈与 TLS/GS 块（各自独立匿名 mmap，页对齐向上取整）；
 *   · 用 user_tls_init_block() 初始化 TLS 模板（.tdata/.tbss/TCB）得 TP，
 *     填 sparrow_thread_ctx：rip = 封装 trampoline、rsp 16 字节对齐
 *     （trampoline 入口再 andq $-16 后 call，满足 SysV 栈对齐，避免 -mavx2
 *     下对齐指令 #GP）、fs_base = TP、rdi = 控制槽指针、
 *     clear_child_tid = 控制槽内 8 字节对齐的完成标志、
 *     cpu_mask 透传、flags = SPARROW_SPAWN_IMMEDIATE；
 *   · trampoline：调 entry(arg) → user_tls_run_dtors()（跑本线程
 *     thread_local 析构）→ user_exit(0)（线程级 exit(60)，不是 exit_group）；
 *   · entry 正常返回才会跑 dtors；若 entry 自己调用裸 user_exit，由 entry
 *     自行负责先调 user_tls_run_dtors()。
 *
 * ── 尺寸语义 ────────────────────────────────────────────────────────────
 *   stack_size：调用方显式给出（字节）；传 0 → 默认 8 MiB。向上取整到页；
 *               必须 >= 4 KiB，否则返回 -EINVAL。
 *   gs_size   ：调用方显式给出（字节）；传 0 → 默认 64 KiB。必须
 *               >= user_tls_block_required()，过小返回 -EINVAL（不会静默
 *               截断或越界）；映射长度按页向上取整。
 *   cpu_mask  ：透传 sparrow_thread_ctx.cpu_mask；非法掩码由内核返 -EINVAL。
 *
 * ── 返回值 ──────────────────────────────────────────────────────────────
 *   u_thread_create：成功返回新线程 tid（>0）；失败返回负 errno（-EINVAL
 *     参数/TLS 过小、-ENOMEM 缺页或控制槽表满、或内核 spawn 返回的 -errno）。
 *     失败不留下已映射内存/控制槽占用。
 *   u_thread_join  ：返回 0 或负 errno。等待用 clear_child_tid + futex
 *     （不忙转；-EAGAIN 重查，无超时无限等）。成功后 munmap 栈与 TLS 块并
 *     释放控制槽；重复 join / join 已 detach 线程 / 未创建对象 → -EINVAL。
 *   u_thread_detach：返回 0 或负 errno（重复 detach / 已 join / 未创建 →
 *     -EINVAL；回收表满 → -ENOMEM）。成功后调用方可立即丢弃/覆盖 u_thread
 *     对象，内核 clear_child_tid 写的是运行时静态控制槽，不指向调用方结构。
 *
 * ── detach 回收策略（容量/语义限制，必须知悉）──────────────────────────
 *   栈不能在自身仍运行时 munmap；detach 线程的资源登记到运行时静态回收表
 *   （固定 64 槽，BSS，不分配），槽内 clear_child_tid 标志在退出时被内核
 *   清 0。后续任意 u_thread_create / u_thread_join / u_thread_detach 调用
 *   会顺带 sweep 回收已退出 detached 线程的栈与 TLS 并释放槽位。
 *   因此：若程序 detach 后**再也不调用**任何 u_thread_* API，这些映射要等
 *   进程退出由内核回收（不会悬垂，但期间占用 VA）；连续未回收的 detached
 *   线程 + 未 join 的 joinable 线程总数超过 64 时，新的 create/detach 返回
 *   -ENOMEM（join 或下一次 create sweep 后可恢复）。
 * ──────────────────────────────────────────────────────────────────────── */

struct u_thread_slot;

typedef struct u_thread {
    unsigned long magic;        /* 运行时就绪标记（内部使用） */
    long tid;                   /* >0：创建成功后的线程 tid */
    unsigned long state;        /* 内部状态：joinable / detached / joined */
    struct u_thread_slot* slot; /* 内部静态控制槽指针（detach/join 后为 0） */
    unsigned long stack_base;
    unsigned long stack_size;
    unsigned long tls_base;
    unsigned long tls_size;
} u_thread;

#ifdef __cplusplus
extern "C" {
#endif

long u_thread_create(u_thread* th, void (*entry)(void*), void* arg,
                     unsigned long stack_size, unsigned long gs_size,
                     unsigned long cpu_mask);
int u_thread_join(u_thread* th);
int u_thread_detach(u_thread* th);

#ifdef __cplusplus
}
#endif
