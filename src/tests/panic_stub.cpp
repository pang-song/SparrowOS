#include "boot/panic_v2.h"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>

extern "C" [[noreturn]] void panic_v2(x64_standard_context_v2*, const char* fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    std::fputc('\n', stderr);
    va_end(ap);
    std::abort();
}
