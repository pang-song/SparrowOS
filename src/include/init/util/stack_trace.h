#pragma once
/**
 * init.elf 栈回溯（异常取证用）—— 独立实现，与 kernel 侧无关。
 * （kernel 的 RBP 回溯单元已于 2026-12-06 拆除：panic 急停 + 用户态全量
 *   内存转储是首选取证；init 阶段还没有 panic.elf/转储链路，故保留。）
 *
 * 沿 RBP 链逐帧取返回地址，只打印裸地址（不查符号表）。
 *
 * 设计边界（init 阶段的特殊约束，与 kernel 不同）：
 *   · 帧指针只信 [__init_stack_start, __init_stack_end) 内的值。init 阶段
 *     异常一律发生在 init 自己的 .stack 段；一次异常可能发生在 loader 交栈
 *     的极早期窗口（_init_entry 尚未 lea rsp, __init_stack_end），那种情况下
 *     栈外指针直接判为不可信、停止回溯 —— 绝不去读未映射页（避免异常套异常）。
 *   · 帧指针必须 8 字节对齐、严格单调上行，深度有上限，防环。
 *   · 符号化已停用：initramfs 只装 kernel-only 的 ksym v2 表
 *     （abi/ksym_file.h），init 地址不在其中，phase 3b 也不再 bind。
 *     要恢复符号化，按 v2 重新实现。
 */
#include <stdint.h>

namespace init_trace {

// 从 rbp 起回溯并逐个 init_printk。culprit_rip 只用于首行标注肇事地址。
void dump(uint64_t rbp, uint64_t culprit_rip);

}  // namespace init_trace
