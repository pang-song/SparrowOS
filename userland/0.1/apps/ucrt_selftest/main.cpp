/*
 * userland/0.1/apps/ucrt_selftest/main.cpp —— W4 统一 _start / 析构自检
 *
 * 同一份源码编三个变体（CMake target_compile_definitions UCRT_MODE）：
 *   UCRT_MODE=1 ucrt_selftest       : user_main 正常返回 -> u_exit(0)，跑析构
 *   UCRT_MODE=2 ucrt_selftest_exit7 : user_main 调 u_exit(7)，跑析构且 exit=7
 *   UCRT_MODE=3 ucrt_selftest_raw3  : user_main 调裸 user_exit(3)，不跑析构
 *
 * 期望 marker 顺序（mode 1/2，跨 main.cpp + globals.cpp 两个 TU）：
 *   ctor MAIN, ctor A, ctor B,
 *   main enter, capacity ok,
 *   [mode1: main_return / mode2: u_exit_7_begin],
 *   callback cxa1, callback cb2, callback cb1,   ← atexit/__cxa_atexit LIFO
 *   dtor B, dtor A, dtor MAIN,                   ← C++ 全局对象逆序
 *   fini GLOBALS, fini MAIN,                     ← .fini_array 逆序
 *   UCRT_SELFTEST_OK mode=N
 * mode 3：仅 ctor* + main enter + raw_exit_begin，之后无任何析构 marker。
 */

#include "user_runtime.h"
#include "user_exit.h"
#include "user_printf.h"

#ifndef UCRT_MODE
#define UCRT_MODE 1
#endif

namespace {

struct UcrtProbe {
    const char* name;
    explicit UcrtProbe(const char* n) : name(n)
    {
        uprintf("[ucrt] ctor %s\n", name);
    }
    ~UcrtProbe()
    {
        uprintf("[ucrt] dtor %s\n", name);
    }
};

UcrtProbe g_main("MAIN");

void cb1()
{
    uprintf("[ucrt] callback cb1 arg=A\n");
}

void cb2()
{
    uprintf("[ucrt] callback cb2 arg=B\n");
}

void cxa1(void* arg)
{
    uprintf("[ucrt] callback cxa1 arg=%s\n",
            arg != nullptr ? static_cast<const char*>(arg) : "(null)");
}

void noop_arg(void*)
{
}

void noop_void()
{
}

}  /* namespace */

/* .fini_array 探针（放在 main.cpp，与 globals.cpp 的探针区分顺序）。 */
__attribute__((destructor)) void ucrt_fini_main()
{
    uprintf("[ucrt] fini MAIN\n");
    uprintf("[ucrt] UCRT_SELFTEST_OK mode=%d\n", UCRT_MODE);
}

extern "C" void user_main()
{
    uprintf("[ucrt] main enter mode=%d\n", UCRT_MODE);

    /* mode 3：裸退出——构造函数已跑，但不得执行任何析构/atexit/fini。 */
    if (UCRT_MODE == 3) {
        uprintf("[ucrt] raw_exit_begin mode=3\n");
        user_exit(3);
    }

    bool ok = true;
    if (atexit(cb1) != 0) ok = false;
    if (atexit(cb2) != 0) ok = false;
    if (__cxa_atexit(cxa1, (void*)"CXA", nullptr) != 0) ok = false;

    /* 容量边界：用空洞 noop 填满剩余槽位，满后返回非 0 且不崩；
     * 已注册的真实回调不受影响。 */
    int added = 0;
    bool full = false;
    for (int i = 0; i < 512; ++i) {
        if (__cxa_atexit(noop_arg, nullptr, nullptr) != 0) {
            full = true;
            break;
        }
        ++added;
    }
    const bool atexit_full_fail = (atexit(noop_void) != 0);
    if (!full || added <= 0 || !atexit_full_fail) ok = false;

    if (!ok) {
        ueprintf("[ucrt] FAIL setup ok=0 added=%d full=%d atexit_fail=%d\n",
                 added, full ? 1 : 0, atexit_full_fail ? 1 : 0);
        user_exit(1);
    }
    uprintf("[ucrt] capacity ok added=%d\n", added);

#if UCRT_MODE == 2
    uprintf("[ucrt] u_exit_7_begin mode=2\n");
    u_exit(7);
#else
    uprintf("[ucrt] main_return mode=1\n");
#endif
}
