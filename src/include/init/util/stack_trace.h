#pragma once
/**
 * init.elf 栈回溯（异常取证用）—— 独立实现，与 kernel 侧无关。
 * （kernel 的 RBP 回溯单元已于 2026-12-06 拆除：panic 急停 + 用户态全量
 *   内存转储是首选取证；init 阶段还没有 panic.elf/转储链路，故保留。）
 *
 * 沿 RBP 链逐帧取返回地址，能查到符号就带符号，查不到只打裸地址。
 *
 * 设计边界（init 阶段的特殊约束，与 kernel 不同）：
 *   · 帧指针只信 [__init_stack_start, __init_stack_end) 内的值。init 阶段
 *     异常一律发生在 init 自己的 .stack 段；一次异常可能发生在 loader 交栈
 *     的极早期窗口（_init_entry 尚未 lea rsp, __init_stack_end），那种情况下
 *     栈外指针直接判为不可信、停止回溯 —— 绝不去读未映射页（避免异常套异常）。
 *   · 帧指针必须 8 字节对齐、严格单调上行，深度有上限，防环。
 *   · 符号表来自 initramfs 的 ksymbols.bin（kernel.elf + init.elf 合并、按地址
 *     升序）。phase 3b 解包后 bind 物理基址；未 bind 时只打裸地址。
 *     查表经主物理窗口 PHYACC_VA 线性读，不在异常现场建映射、不拷贝。
 *
 * 为什么可以符号化 init.elf：ksymbols.bin 的地址就是链接地址，而 v4 下
 * init 以 INIT_BASE(32TiB) 为活动基址执行，异常帧里的 RIP 与表内地址同空间。
 */
#include <stdint.h>

namespace init_trace {

// phase 3b：ksymbols.bin 已解包到物理页 pbase（共 bytes 字节）后登记。
// 只记物理描述，不拷贝、不映射。pbase == 0 时清空（回溯退化为裸地址）。
void bind_ksymbols(uint64_t pbase, uint64_t bytes);

// 单个地址的符号还原：命中时写 "name+0x<off>" 到 out（NUL 结尾）并返回 true。
bool symbolize(uint64_t addr, char* out, uint32_t cap);

// 从 rbp 起回溯并逐个 init_printk。culprit_rip 只用于首行标注肇事地址。
void dump(uint64_t rbp, uint64_t culprit_rip);

}  // namespace init_trace
