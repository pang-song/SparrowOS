/*
 * ucrt_selftest/globals.cpp —— 第二翻译单元的全局对象 + .fini_array 探针
 *
 * 与 main.cpp 一起编译进 ucrt_selftest / _exit7 / _raw3：
 *   · A、B 两个全局对象构造时打印 ctor、析构由 GCC 的 __cxa_atexit 注册；
 *   · ucrt_fini_globals 进 .fini_array（__attribute__((destructor))），
 *     在 __cxa_finalize 之后由 u_exit 逆序调用。
 */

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

UcrtProbe g_a("A");
UcrtProbe g_b("B");

}  /* namespace */

__attribute__((destructor)) void ucrt_fini_globals()
{
    uprintf("[ucrt] fini GLOBALS\n");
}
