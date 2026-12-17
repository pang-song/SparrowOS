/*
 * userland/0.1/runtime/exit.cpp —— 0.1 退出清理（atexit 注册表 + .fini_array）
 *
 * 设计依据：Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md §4
 * （2026-12-17 设计方拍板，§8-2 双轨退出）。
 *
 * 退出顺序（u_exit / u_exit_group）：
 *   1) __cxa_finalize(NULL)：按注册表 LIFO 执行 atexit/__cxa_atexit 回调；
 *      C++ 全局对象析构由 .init_array 初始化函数经 __cxa_atexit 注册在此；
 *   2) .fini_array 逆序：__attribute__((destructor)) 等（链接脚本按 priority
 *      排好正序，这里从 __fini_array_end 往 start 走）；
 *   3) 裸 syscall user_exit / user_exit_group。
 * 与 GCC/glibc 约定对齐：C++ 全局 dtors 属于 atexit 链，先于 .fini_array。
 * 裸 user_exit/user_exit_group 不走本文件，保持「不跑析构」的 _exit 语义。
 *
 * 零全局构造：表是静态 BSS，count=0 由 BSS 清零保证，可在 _start 最早期
 * （甚至 .init_array 注册期间）安全使用；不依赖堆。
 */

#include "user_exit.h"
#include "user_tls_runtime.h"

namespace {

/* 固定容量：128 项（64 B 对齐的静态 BSS，约 4 KiB）。 */
constexpr unsigned long kAtexitCapacity = 128;

struct AtexitEntry {
    void (*fn)(void*);
    void* arg;
    void* dso;
    unsigned char active;
};

AtexitEntry g_entries[kAtexitCapacity];
unsigned long g_count;

}  /* namespace */

/* 每个可执行体一个空符号；GCC 用它的地址作为 dso 参数。 */
extern "C" void* __dso_handle = &__dso_handle;

extern "C" int __cxa_atexit(void (*fn)(void*), void* arg, void* dso)
{
    if (fn == nullptr || g_count >= kAtexitCapacity) return -1;
    AtexitEntry& e = g_entries[g_count++];
    e.fn = fn;
    e.arg = arg;
    e.dso = dso;
    e.active = 1;
    return 0;
}

extern "C" int atexit(void (*fn)(void))
{
    if (fn == nullptr) return -1;
    /* x86_64 SysV 下无参回调可安全套用 void(*)(void*) 签名（arg 传 NULL）。 */
    return __cxa_atexit(reinterpret_cast<void (*)(void*)>(fn), nullptr,
                        &__dso_handle);
}

extern "C" void __cxa_finalize(void* dso)
{
    /* 从最新注册项往旧走（LIFO）。调用前先清 active：若回调重入
     * __cxa_finalize 或再次 u_exit，已执行项不会重复跑。 */
    for (unsigned long i = g_count; i > 0; --i) {
        AtexitEntry& e = g_entries[i - 1];
        if (!e.active) continue;
        if (dso != nullptr && e.dso != dso) continue;
        e.active = 0;
        void (*fn)(void*) = e.fn;
        void* arg = e.arg;
        fn(arg);
    }
}

extern "C" void (*__fini_array_start[])();
extern "C" void (*__fini_array_end[])();

namespace {

[[noreturn]] void run_exit_cleanup(int status, bool group)
{
    /* W5：先跑当前线程 thread_local 析构（LIFO），再跑全局 atexit 链与
     * .fini_array；worker 线程退出由调用方/W6 trampoline 调
     * user_tls_run_dtors()（裸 user_exit 不自动跑，保持 _exit 语义）。 */
    user_tls_run_dtors();
    __cxa_finalize(nullptr);
    for (void (**fn)() = __fini_array_end; fn != __fini_array_start;) {
        --fn;
        (*fn)();
    }
    if (group) user_exit_group(status);
    user_exit(status);
}

}  /* namespace */

extern "C" [[noreturn]] void u_exit(int status)
{
    run_exit_cleanup(status, false);
}

extern "C" [[noreturn]] void u_exit_group(int status)
{
    run_exit_cleanup(status, true);
}
