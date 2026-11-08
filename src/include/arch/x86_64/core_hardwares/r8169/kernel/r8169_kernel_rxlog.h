#pragma once

// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本头只允许 kernel 专有层使用；共享核心 include 它会直接编译失败。
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel-only header included outside kernel layer"
#endif
/**
 * r8169_kernel_rxlog.h — 四类订阅者的纯文本落盘（M1a 第 3 笔）
 *
 * 落点：kshell_log 同一卷、同一目录，四个兄弟文件
 *   r8169_<salt>_r<run>_rx<i>_<class>.txt
 * 内容：header（# 行）+ 每帧一行 + footer（# 行）。没有 footer = 不完整。
 *
 * 线程：**只在 kshell 线程调用**（sub start / stats / stop、offline）。
 * 订阅者线程只写自己的文本环；本模块负责把环搬进文件。
 */
#include <stdint.h>

#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"

namespace r8169 {
namespace kernel {

/**
 * 开始一轮落盘：查 kshell_log 卷 → 组四个文件名 → 写 header。
 * 日志卷不可用是正常降级（返回 false，不报错）；调用方继续跑测试。
 */
bool rxlog_begin(platform& plat);

/// 把四个文本环里已有的行搬到文件；`echo_samples` 时每类前 4 行也回显到
/// 当前命令输出（kshell_log）。
void rxlog_drain(platform& plat, bool echo_samples);

/**
 * 结束一轮：先 drain，再写 footer（只有 `ok=true` 才写；收尸失败保留
 * “无 footer = 不完整”的证据）。
 */
void rxlog_finish(platform& plat, bool ok);

/// 本轮是否已建立落盘通道（卷不可用时 false）。
bool rxlog_active();

/// 第 idx 类的文件路径；未建立/失败时返回空串。
const char* rxlog_path(uint32_t idx);

/// 本轮的 run 号（诊断用；未开始时 0）。
uint32_t rxlog_run();

}  // namespace kernel
}  // namespace r8169
