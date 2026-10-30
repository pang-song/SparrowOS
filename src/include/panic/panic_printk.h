#pragma once
#include <cstdarg>
#include <stdint.h>

// ════════════════════════════════════════════════════════════════
// panic_printk — panic.elf 的变参数日志面（本世界唯一的格式化入口）
//
// 三条纪律：
//  1) 格式化只有一条路：klog::vprintkv2（三世界共用的唯一 formatter）。
//     panic.elf 不写第二份 %x/%s 解析器——两种解析器 = 两种行为，panic 现场
//     恰恰是最不能出现"另一份实现"的地方。
//  2) 本层只管「格式化 + 分发给后端」；「字节怎么送到介质」归后端
//     （串口要 CRLF、GOP 要字模、pstore 要分块落盘，各自由后端适配）。
//     调用点只认 panic_log::printk，后端增/删/换不动调用点。
//  3) panic 上下文没有锁、没有堆、没有时基：本层不分配、不睡眠、不自旋，
//     sink 拿到的是一整段已格式化字节。
//
// 与 init_printk / kernel init_printk 的关系：三者共用 vprintkv2，各自保留
// 自己的「环 + 后端」策略。panic.elf 没有环（没有第二个世界来读它），只有
// 后端分发。
// ════════════════════════════════════════════════════════════════

namespace panic_log {

// 后端 sink：buf **不是** NUL 结尾（长度显式给出），生命周期仅限本次调用。
// 契约：不得分配 / 不得睡眠 / 不得回调 panic_log（防递归）/ 不得改 buf。
using sink_t = void (*)(const char* buf, uint64_t len);

// 后端槽位上限。满员时新后端被拒绝（panic 路径不做"顶掉一个试试"）。
constexpr uint32_t MAX_SINKS = 4;

// 注册 / 注销后端：幂等（同一函数指针重复注册被忽略）；注册顺序 = 输出顺序。
bool attach(sink_t sink);
bool detach(sink_t sink);

// 核心：vprintkv2 格式化到栈缓冲（klog::LOG_LINE_MAX）→ 依次喂给所有 sink。
// 返回 vprintkv2 的打包码：[0:31] 实际字节数，bit63 = 发生截断；
// 无后端 / 空串时返回 0（此时不做格式化，省 panic 上下文的时间）。
//
// 支持的转换：%c %s %d %i %u %o %x %X %b %p %% + flags(- + 空格 # 0) /
// width / precision / length。**不支持浮点**（不碰 XMM/FPU）。
// 注意：%b 是本内核 formatter 的扩展，开了 __attribute__((format(printf)))
// 后编译器可能对 %b 报 -Wformat 警告——用不用自己权衡。
uint64_t printk(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

// va_list 转发版（给"一次格式化、多个消费者"的调用方，如未来的转储器）。
uint64_t vprintk(const char* fmt, va_list ap);

}  // namespace panic_log
