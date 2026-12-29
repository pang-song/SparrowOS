#pragma once
/**
 * device_v1_internal.hpp — e1000e 设备对象实现的**私有**共用片段
 *
 * 为什么有它：`device_v1.cpp` 按职责拆成 lifecycle / mmio / phy / tx / rx /
 * isr 六个 TU 之后，同一份「有界等待上界」被 TX 与 RX 两边的 offline 路径
 * 共用。在各自的匿名命名空间里各写一份，迟早会漂移成两个不同的数字，
 * 所以收进这个头。
 *
 * 它不是对外契约，也不进 `src/include/`：只有本目录的 `device_v1_*.cpp`
 * 包含它。硬件契约（寄存器偏移 / 位 / 描述符布局）仍在
 * `src/include/arch/x86_64/core_hardwares/e1000e/` 下的 csr/desc/device 头里，
 * 不要把数值搬到这里来。
 */

#include "abi/base_types.h"

namespace e1000e_v1_detail {

/// 有界等待（只是上界，不是定时器）：offline 时等在飞 DMA 停
/// （TX 侧等 TDH 追上 TDT，RX 侧等已经启动的写回落地）。
constexpr u64 kDrainTimeoutUs = 10'000;

}  // namespace e1000e_v1_detail
