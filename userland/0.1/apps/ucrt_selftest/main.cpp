/*
 * userland/0.1/apps/ucrt_selftest/main.cpp —— W4 统一 _start / 析构自检
 *
 * 单二进制，运行时按 argv[1] 选模式（旧三变体已合并）：
 *   mode 1（缺省/argv[1]="1"）: main 正常返回 -> u_exit(0)，跑析构
 *   mode 2（argv[1]="2"）     : main 调 u_exit(7)，跑析构且 exit=7
 *   mode 3（argv[1]="3"）     : main 调裸 user_exit(3)，不跑析构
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

/* 运行时模式：fini_array 在 _start 收尾阶段读取，故放文件级全局。 */
int g_ucrt_mode = 1;

int parse_mode(int argc, char** argv)
{
    if (argc < 2) return 1;
    const char* s = argv[1];
    if (s == nullptr) return 1;
    if (s[0] == '2' && s[1] == '\0') return 2;
    if (s[0] == '3' && s[1] == '\0') return 3;
    return 1;
}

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
    uprintf("[ucrt] UCRT_SELFTEST_OK mode=%d\n", g_ucrt_mode);
}

int main(int argc, char** argv)
{
    g_ucrt_mode = parse_mode(argc, argv);
    uprintf("[ucrt] main enter mode=%d\n", g_ucrt_mode);

    /* mode 3：裸退出——构造函数已跑，但不得执行任何析构/atexit/fini。 */
    if (g_ucrt_mode == 3) {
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

    if (g_ucrt_mode == 2) {
        uprintf("[ucrt] u_exit_7_begin mode=2\n");
        u_exit(7);
    }
    uprintf("[ucrt] main_return mode=1\n");
    return 0;
}
