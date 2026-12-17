#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * userland/0.1/include/user_tls_runtime.h — x86_64 TLS Variant II 运行时契约
 *
 * 设计依据：Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md §5.2
 *           与 Docs/SparrowOS_user_call/tls_fs_gs_0_1_draft.md（内核契约）。
 *
 * ── 布局（用真实 GCC 16.2.1 / GNU ld 2.47 产物校准，见 link/user_std.ld）──
 *   · 静态可执行体一律 Local-Exec：编译器生成
 *       %fs: tpoff
 *     其中 tpoff = (符号 TLS 偏移) - align_up(__tls_size, __tls_align)。
 *   · 线程块从 block_base（对齐到 __tls_align，mmap 页对齐天然满足）开始：
 *       [block_base, block_base + __tls_size)   = TLS 模板副本（tdata + tbss）
 *       TP = block_base + align_up(__tls_size, __tls_align)
 *       [TP, TP + USER_TLS_TCB_SIZE)            = TCB（self 指针 + 保留）
 *     .tdata 位于 TP 负偏移、.tbss 紧随其后；TCB 在 TP 处。
 *   · 调用方必须提供至少 user_tls_block_required() 字节的块；主线程按页
 *     向上取整 mmap。未使用的尾部空间留给调用方/后续 TSD（W6 u_thread
 *     默认 gs_size=64 KiB 足够）。
 *
 * ── 线程约定 ────────────────────────────────────────────────────────────
 *   · 主线程：_start 在 .preinit_array/.init_array 之前调用
 *     user_tls_init_main()（早期 mmap + 拷贝 tdata + 清零 tbss +
 *     arch_prctl(ARCH_SET_FS, TP)）；失败写 fd2 并退出 127，不静默继续。
 *   · worker：调用方 mmap TLS 块（或 W6 按 gs_size 分配）→
 *       unsigned long tp = user_tls_init_block(base, size);
 *     校验返回非 0；裸 user_thread_spawn 填 ctx.fs_base = tp；
 *     若在 worker 内部设 base，则同样 arch_prctl(USER_ARCH_SET_FS, tp)。
 *   · 线程退出前调用 user_tls_run_dtors() 跑本线程 thread_local 析构
 *     （u_exit 对主线程已自动调用；W6 的线程 trampoline 退出前调用）。
 * ──────────────────────────────────────────────────────────────────────── */

#include "user_runtime.h"

/* TCB 放在 TP 处：第一个 u64 是 TP 自身（方便 %fs:0 取回），其余保留清零。 */
inline constexpr unsigned long USER_TLS_TCB_SIZE = 16;

#ifdef __cplusplus
extern "C" {
#endif

/* 主线程早期 TLS 初始化：mmap 块 → 初始化模板 → arch_prctl(SET_FS)。
 * 必须在任何 .preinit_array/.init_array 之前调用；失败写 fd2 + exit(127)。 */
void user_tls_init_main(void);

/* 返回链接脚本给出的 TLS 对齐（>= 8）与运行时所需最小字节数
 * （align_up(__tls_size, __tls_align) + USER_TLS_TCB_SIZE，尚未按页取整）。 */
unsigned long user_tls_block_align(void);
unsigned long user_tls_block_required(void);

/* 初始化「调用方已映射」的 TLS 块：
 *   base 必须对齐到 user_tls_block_align()（页对齐 mmap 满足），
 *   size 必须 >= user_tls_block_required()。
 * 成功：清零整块 + 拷贝 .tdata + 写 TCB.self，返回 TP（非 0，可直接填
 *       sparrow_thread_ctx.fs_base 或传给 ARCH_SET_FS）。
 * 失败（参数/尺寸/对齐非法）：返回 0，不修改可观察状态之外的内容。 */
unsigned long user_tls_init_block(void* base, unsigned long size);

/* 逆序执行当前线程通过 __cxa_thread_atexit 注册的 thread_local 析构。
 * 可重入安全（执行前清计数）；无线程析构项时为空操作。 */
void user_tls_run_dtors(void);

/* 预留栈保护槽（定义在 runtime/tls.cpp 的 .tdata，每线程独立副本/可写）。
 * 本轮编译保持 -fno-stack-protector，后续打开 -fstack-protector 时直接用。 */
extern __thread unsigned long __stack_chk_guard;

#ifdef __cplusplus
}
#endif
