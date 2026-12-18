// ════════════════════════════════════════════════════════════════
// vprintkv2_test.cpp — 核心格式化引擎的【用户态】验收
//
// 目标（本轮）：在宿主把 vprintkv2 测穿，输出全部走 glibc puts，
//   缓冲区栈上分配 —— 不碰任何内核设施。
//
// 验收两条线：
//   1) check()         —— 与手写期望串比对（覆盖扩展/标记等偏离 C 语义处）
//   2) check_oracle()  —— 与 glibc vsnprintf 比对（覆盖标准转换，独立 oracle）
//   另外单独验收返回码：实际字节数 [0:31] 与溢出位 bit63。
// ════════════════════════════════════════════════════════════════
#include "log/vprintkv2.h"   // 只依赖 freestanding 核心，不拖 kernel 面层/锁

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

// ── 引擎的外部符号桩（本测试只用 vprintkv2，但整目标文件需链接自洽）──
// 时基给真时钟（能真实就不造假；vprintkv2 本身不取时基）
#include <ctime>
extern "C" uint64_t now_ts_us()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}
extern "C" uint32_t fast_get_processor_id()  { return 0; }

static int   g_pass = 0;
static int   g_fail = 0;
static FILE* g_file = 0;   // 落盘句柄（输出到文件）

// 一条结果同时进【文件】（主产物）与 stdout（终端观察）。
static void out_line(const char* s)
{
    if (g_file) { fputs(s, g_file); fputc('\n', g_file); }
    (void)!puts(s);
}

static const char* verdict(bool ok)
{
    return ok ? "ok  " : "FAIL";
}

// ── 线 1：与手写期望串比对 ──
static void check(const char* label, const char* expect, const char* fmt, ...)
{
    char buf[klog::LOG_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    uint64_t r = klog::vprintkv2(fmt, ap, buf, (uint32_t)sizeof(buf));
    va_end(ap);

    uint32_t n   = (uint32_t)(r & 0xFFFFFFFFu);
    bool     ovf = (r >> 63) & 1u;

    bool ok = (std::strcmp(buf, expect) == 0)
           && ((uint64_t)n == std::strlen(buf))
           && (!ovf);   // 本组用例均在容量内，不应置溢出位

    char line[512];
    std::snprintf(line, sizeof(line), "[%s] %-22s -> \"%s\"%s",
                  verdict(ok), label, buf,
                  ok ? "" : "   <<< expected mismatch");
    out_line(line);
    if (!ok) {
        std::snprintf(line, sizeof(line), "        expect=\"%s\" gotLen=%u ovf=%d",
                      expect, n, (int)ovf);
        out_line(line);
        ++g_fail;
    } else {
        ++g_pass;
    }
}

// ── 线 2：与 glibc vsnprintf 独立比对（标准转换）──
static void check_oracle(const char* label, const char* fmt, ...)
{
    char mine[klog::LOG_LINE_MAX];
    char ref[klog::LOG_LINE_MAX];

    va_list ap1, ap2;
    va_start(ap1, fmt);
    uint64_t r = klog::vprintkv2(fmt, ap1, mine, (uint32_t)sizeof(mine));
    va_end(ap1);

    va_start(ap2, fmt);
    (void)vsnprintf(ref, sizeof(ref), fmt, ap2);
    va_end(ap2);

    uint32_t n   = (uint32_t)(r & 0xFFFFFFFFu);
    bool     ovf = (r >> 63) & 1u;
    bool     ok  = (std::strcmp(mine, ref) == 0) && ((uint64_t)n == std::strlen(mine)) && !ovf;

    char line[512];
    std::snprintf(line, sizeof(line), "[%s] %-22s -> \"%s\"%s",
                  verdict(ok), label, mine,
                  ok ? "" : "   <<< differs from vsnprintf");
    out_line(line);
    if (!ok) {
        std::snprintf(line, sizeof(line), "        glibc=\"%s\"  gotLen=%u ovf=%d", ref, n, (int)ovf);
        out_line(line);
        ++g_fail;
    } else {
        ++g_pass;
    }
}

// ── 返回码专项：截断应置 bit63，且 [0:31] 为实际写入字节数 ──
static void check_truncation(const char* fmt, ...)
{
    char small[8];                       // 容量 8 → 最多写 7 字节 + NUL
    va_list ap;
    va_start(ap, fmt);
    uint64_t r = klog::vprintkv2(fmt, ap, small, (uint32_t)sizeof(small));
    va_end(ap);

    uint32_t n   = (uint32_t)(r & 0xFFFFFFFFu);
    bool     ovf = (r >> 63) & 1u;

    bool ok = (n == 7) && ovf && (std::strcmp(small, "hello w") == 0)
           && (std::strlen(small) == 7);

    char line[512];
    std::snprintf(line, sizeof(line),
                  "[%s] %-22s -> \"%s\"  len=%u ovf=%d",
                  verdict(ok), "truncate(cap=8)", small, n, (int)ovf);
    out_line(line);
    ok ? ++g_pass : ++g_fail;
}

int main(int argc, char** argv)
{
    const char* out_path = (argc > 1) ? argv[1] : "vprintkv2_test.out.txt";
    g_file = fopen(out_path, "w");
    if (!g_file) { (void)!puts("cannot open output file"); return 2; }

    out_line("===== vprintkv2 用户态验收（output via glibc puts / stack buffer）=====");

    out_line("-- 线 1：手写期望（扩展与非 C 语义）--");
    check("bin %b",        "101",        "%b",     5u);
    check("bin %#b",       "0b101",      "%#b",    5u);
    check("unknown %q",    "<%q? unknown>",   "%q", 0);
    check("float %f",      "<%f? unsupported>","%f", 0.0);
    check("float %lg",     "<%lg? unsupported>","%lg", 0.0);
    check("null %s",       "(null)",     "%s",     (const char*)0);
    check("null %p",       "0x0",        "%p",     (void*)0);
    check("literal %",     "100%",       "100%%");

    out_line("-- 线 2：glibc vsnprintf oracle（标准转换）--");
    check_oracle("int %d",          "%d",       42);
    check_oracle("neg %d",          "%d",       -42);
    check_oracle("plus %+d",        "%+d",      42);
    check_oracle("space % d",       "% d",      42);
    check_oracle("zero %05d",       "%05d",     42);
    check_oracle("left %-5d|",      "%-5d|",    42);
    check_oracle("width %5d|",      "%5d|",     42);
    check_oracle("prec %.3d",       "%.3d",     5);
    check_oracle("width.prec %8.3d","%8.3d",    5);
    check_oracle("hex %x",          "%x",       0xDEADBEEFu);
    check_oracle("HEX %X",          "%X",       0xDEADBEEFu);
    check_oracle("alt %#x",         "%#x",      0xABCDu);
    check_oracle("alt %#o",         "%#o",      64u);
    check_oracle("unsigned %u",     "%u",       4000000000u);
    check_oracle("octal %o",        "%o",       0755u);
    check_oracle("long %lld",       "%lld",     123456789012345LL);
    check_oracle("min64 %lld",      "%lld",     (long long)INT64_MIN);
    check_oracle("size %zu",        "%zu",      (size_t)12345);
    check_oracle("char %c",         "%c",       'A');
    check_oracle("padchar %5c|",    "%5c|",     'A');
    check_oracle("str %s",          "%s",       "sparrow");
    check_oracle("precstr %.3s",    "%.3s",     "hello");
    check_oracle("padstr %8s|",     "%8s|",     "hi");
    check_oracle("lpadstr %-8s|",   "%-8s|",    "hi");
    check_oracle("ptr %p",          "%p",       (void*)0x1234);
    check_oracle("mix",             "cpu%d: %s=0x%04x (%3d%%)",
                  3, "temp", 0x1Fu, 7);

    out_line("-- 返回码专项 --");
    check_truncation("hello world");

    char line[256];
    std::snprintf(line, sizeof(line), "===== PASS=%d  FAIL=%d =====", g_pass, g_fail);
    out_line(line);

    fclose(g_file);
    g_file = 0;
    return g_fail ? 1 : 0;
}
