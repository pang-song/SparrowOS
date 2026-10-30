#include "panic/panic_printk.h"
#include "log/vprintkv2.h"        // klog::vprintkv2 / klog::LOG_LINE_MAX

// ============================================================================
// panic_printk.cpp — panic.elf 的格式化 + 后端分发核心
//
// 职责边界（刻意窄）：
//   本文件只做两件事：调 klog::vprintkv2 把 fmt+va_list 变成一行字节，
//   然后把这段字节按注册顺序交给各后端 sink。它不知道"串口""屏幕"存在。
//
// 上下文假设（panic 世界全部成立）：
//   · 单 CPU 主动调用：发动方已在 kernel 侧 cli，其余 CPU 被门在 panic 世界外；
//   · 无锁：本层没有可竞争对象；sink 也不得回调本层（防递归踩栈）；
//   · 无堆：缓冲在栈上，容量取 vprintkv2 约定的单行上限。
// ============================================================================

namespace panic_log {
namespace {

sink_t   g_sinks[MAX_SINKS] = {};
uint32_t g_sink_count       = 0;

}  // namespace

bool attach(sink_t sink)
{
    if (sink == nullptr) return false;
    for (uint32_t i = 0; i < g_sink_count; ++i) {
        if (g_sinks[i] == sink) return true;          // 幂等
    }
    if (g_sink_count >= MAX_SINKS) return false;      // 满员：拒绝，不覆盖
    g_sinks[g_sink_count++] = sink;
    return true;
}

bool detach(sink_t sink)
{
    for (uint32_t i = 0; i < g_sink_count; ++i) {
        if (g_sinks[i] != sink) continue;
        // 顺序无关紧要（输出顺序在注册时定），用尾元素填洞，保持紧凑
        g_sinks[i] = g_sinks[--g_sink_count];
        g_sinks[g_sink_count] = nullptr;
        return true;
    }
    return false;
}

uint64_t vprintk(const char* fmt, va_list ap)
{
    if (g_sink_count == 0) return 0;                  // 没后端：不白格式化

    // 栈缓冲，容量 = vprintkv2 头文件约定的"调用侧惯用容量"（1024，含 NUL）。
    char line[klog::LOG_LINE_MAX];

    const uint64_t packed =
        klog::vprintkv2(fmt, ap, line, (uint32_t)sizeof(line));
    const uint64_t len = packed & 0xFFFFFFFFull;
    if (len == 0) return packed;                      // 空串：不惊动后端

    for (uint32_t i = 0; i < g_sink_count; ++i) {
        if (g_sinks[i] != nullptr) g_sinks[i](line, len);
    }
    return packed;
}

uint64_t printk(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const uint64_t packed = vprintk(fmt, ap);
    va_end(ap);
    return packed;
}

}  // namespace panic_log
