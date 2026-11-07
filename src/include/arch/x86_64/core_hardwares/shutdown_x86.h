#pragma once
/**
 * shutdown_x86.h — 关机收尾的「最后一屏 + 复位」原语（M4）
 *
 * 为什么要有这一层：`shutdown` 一旦把日志卷收尾（drain/commit/umount），就
 * **绝不能再回到 kshell** —— 卷已经卸载，继续跑命令只会对着空气输出。所以
 * 最后的提示不能走 kshell 前端/切片（那套要求命令返回），必须直接抢屏。
 *
 * 两个入口刻意拆开：
 *   · banner：直接从屏幕最左上角画字（RawFB_t + 内嵌 unifont），不依赖
 *     kshell 前端是否就绪、不依赖 textConsole 的滚动状态；
 *   · reset ：按「x86 最大公约数」顺序尝试复位，失败就永久 cli/hlt。
 *     顺序 = PCI 0xCF9 → i8042 0xFE → 三重故障。三重故障是最后兜底：
 *     不依赖任何芯片组寄存器，真机与 TCG 都会复位。
 *
 * 本层不碰日志状态、不碰卷、不返回错误：它只负责「让操作者看到提示」和
 * 「让机器离开」。
 */
#include <stdint.h>

/// 从屏幕左上角开始画 count 行（UTF-8；全/半角按内嵌宽度位图推进），
/// scale = 每像素放大倍数（1 或 2）。GOP 未就绪时静默跳过。
void shutdown_x86_banner(const char* const* lines, uint32_t count,
                         uint32_t scale);

/// 尝试复位，**永不返回**。先 0xCF9，再 i8042 0xFE，最后三重故障；
/// 全部失败时停在 cli/hlt 循环（不会回到调用方）。
[[noreturn]] void shutdown_x86_reset();
