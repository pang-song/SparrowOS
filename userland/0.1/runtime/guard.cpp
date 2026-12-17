/*
 * userland/0.1/runtime/guard.cpp —— C++ 函数内静态局部对象 guard（Itanium ABI）
 *
 * 设计依据：Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md §5.3
 * （2026-12-17 设计方拍板 §8-7：本轮解禁 -fthreadsafe-statics）。
 *
 * GCC 16.2.1 产物校准（-std=c++23 -ffreestanding -O0/-O2，真实链接样例）：
 *   · 每个函数内 static 对象配一个 8 字节对齐的 8 字节 guard 字：
 *       .comm _ZGVZ...,8,8  → 链接后地址 % 8 == 0（futex 8B 对齐要求满足）；
 *   · 快路径 movzbl guard(%rip),%eax; test %al,%al; 非 0 即已初始化；
 *   · 慢路径 call __cxa_guard_acquire(&guard)；返回非 0 → 构造对象 →
 *     call __cxa_guard_release(&guard)；异常路径（本仓 -fno-exceptions，
 *     但 ABI 仍约定）call __cxa_guard_abort(&guard)。
 *   · 本工具链不生成 in-progress 字节预写，锁协议完全由 acquire/release 负责。
 *
 * 实现：把 guard 字当 8 字节对齐 u64 futex 字：
 *   0x0        = 未初始化
 *   0x100      = 正在构造（in-progress，done 字节仍为 0，编译器快路径仍走慢路径）
 *   0x1        = 已初始化（低字节非 0，编译器快路径直接放行）
 * acquire：done 位已置 → 0；否则 CAS 0→0x100，赢者返回 1 拥有构造权；
 *          输者 futex_wait(&guard, 当前值) 睡眠，醒来重查（无丢唤醒/无死锁）。
 * release：release 存 0x1，futex_wake 全部（多等待者在同一字上）。
 * abort  ：release 存 0x0 并 futex_wake 全部 → 下一个等待者 CAS 成功重试。
 * 对齐兜底：正常 .comm 8,8 必对齐；若真遇未对齐（futex 返 -EINVAL），
 *         循环里加短 nanosleep 退避重试，保持活性。
 */

#include "user_futex.h"
#include "user_runtime.h"
#include "user_errno.h"

using u64 = unsigned long;

namespace {

constexpr u64 kDone = 0x1UL;
constexpr u64 kBusy = 0x100UL;

}  // namespace

extern "C" int __cxa_guard_acquire(long long* g)
{
    u64* guard = (u64*)g;
    for (;;) {
        const u64 v = __atomic_load_n(guard, __ATOMIC_ACQUIRE);
        if ((v & kDone) != 0) return 0;
        if (v == 0) {
            u64 expected = 0;
            if (__atomic_compare_exchange_n(guard, &expected, kBusy, false,
                                            __ATOMIC_ACQUIRE,
                                            __ATOMIC_RELAXED))
                return 1;
            continue;
        }
        /* 其他线程正在构造（或带 in-progress 标记的非零态）：睡眠等变化。 */
        const long r = user_futex_wait((u64)guard, v, 0);
        if (r == -EINVAL) {
            (void)user_nanosleep(1000000UL);  /* 1 ms 退避兜底（正常不会走） */
            continue;
        }
        /* 0 / -EAGAIN / -EINTR 及偶发错误均重查谓词。 */
    }
}

extern "C" void __cxa_guard_release(long long* g)
{
    u64* guard = (u64*)g;
    __atomic_store_n(guard, kDone, __ATOMIC_RELEASE);
    (void)user_futex_wake((u64)guard, ~0UL);
}

extern "C" void __cxa_guard_abort(long long* g)
{
    u64* guard = (u64*)g;
    __atomic_store_n(guard, 0, __ATOMIC_RELEASE);
    (void)user_futex_wake((u64)guard, ~0UL);
}
