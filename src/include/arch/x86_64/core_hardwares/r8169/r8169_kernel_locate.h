#pragma once
/**
 * r8169_kernel_locate.h — kernel.elf 侧的设备定位 + BAR 窗口
 *
 * 与 init 侧 r8169_locate.h 的职责对等，但**不复用**它：
 *   · init 的 locate 挂在 nvme::scan_pcie_class 上（UEFI 世界的扫描面）；
 *   · kernel 走 pcie_cfg（global_container 已映射的 ECAM）+ 共享的
 *     pcie_type0::probe（kernel/init 都能编）。
 * 两边最终都落到「第一个 valid && assigned 的内存 BAR」，选窗语义一处一份，
 * 不做跨世界抽象——扫描面的生命周期本来就不同。
 *
 * 本模块只做定位与开窗：不改 Command（probe 内部临时关解码后已恢复）、
 * 不 reset、不碰 PHY、不分配 DMA。身份校验由调用方按芯片范围决定。
 */
#include <stdint.h>

#include "abi/src_loc.h"
#include "arch/x86_64/PCIe/pcie_config.h"
#include "arch/x86_64/PCIe/pcie_type0_bars.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"

namespace r8169 {

struct kernel_device {
    pcie_cfg::bdf_t bdf{};

    // 配置空间身份（locate 时读一次）
    uint16_t vendor_id = 0;
    uint16_t device_id = 0;
    uint16_t subsys_vendor = 0;
    uint16_t subsys_device = 0;
    uint16_t command = 0;      // 探测前的 Command 原值（probe 已恢复）
    uint16_t status = 0;
    uint8_t  revision = 0;
    uint8_t  prog_if = 0;
    uint8_t  class_base = 0;
    uint8_t  class_sub = 0;

    // BAR 版面全量证据（含 mask / 高半槽）
    pcie_type0::result bars{};

    // 该 function 的 4 KiB ECAM 页（global_container 持有映射，本对象只借用）
    volatile uint8_t* config = nullptr;

    // 选中的寄存器窗口
    int      window_bar = -1;
    uint64_t window_pa = 0;
    uint64_t window_bytes = 0;
    volatile uint8_t* bar = nullptr;   // platform 持有的 UC 映射

    bool has_window() const { return bar != nullptr; }
};

/**
 * 定位 BDF 指向的 type-0 设备，探测 BAR 版面并映射第一个可用的内存 BAR。
 *
 * @return 0 = 成功（`out->has_window()` 为真）；非 0 = SRC_LOC()。
 *         失败时已通过 platform 打过原因，`out` 保留已探测到的证据。
 *
 * 失败分档（都返回非 0，不再细分错误树）：
 *   · 空指针 / 设备不存在 / ECAM 未映射；
 *   · 非 type-0 头；
 *   · 没有 valid && assigned 的内存 BAR（只有 I/O BAR 或未分配）；
 *   · 窗口映射失败。
 */
loc_code_t kernel_locate(platform& plat, const pcie_cfg::bdf_t& bdf,
                         kernel_device* out);

/// 解除窗口映射并清空窗口字段（幂等；不释放 ECAM，它归 global_container）。
void kernel_release(platform& plat, kernel_device* d);

}  // namespace r8169
