#pragma once

// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本头只允许 kernel 专有层使用；共享核心 include 它会直接编译失败。
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel-only header included outside kernel layer"
#endif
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
namespace kernel {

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

    // PCI Express capability 在 config space 里的偏移（0 = 没找到）。
    // rmon 取证要读/清 DevSta（RW1C），缓存在这里免得每次重走 cap 链。
    uint8_t pcie_cap = 0;

    // 该 function 的 4 KiB ECAM 页（global_container 持有映射，本对象只借用）
    volatile uint8_t* config = nullptr;

    // 本次 locate 是否临时打开了 Command.MEM（固件/PXE 可能留 0）。
    // 为真时 kernel_release 会写回 command（进入 locate 时的值）。
    bool opened_mse = false;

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
 * 若进入时 Command.MEM 为 0（固件/PXE 关了解码），本函数会临时置上并回读确认，
 * 否则 BAR 读全是 0xffffffff（真机首跑踩过）。该位的恢复由 `kernel_release`
 * 负责写回进入时的 `command`；命令层收尾仍会再写一次真正的 pci_cmd_orig。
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
/// 若 locate 临时打开过 Command.MEM，会写回进入 locate 时的 Command 值。
void kernel_release(platform& plat, kernel_device* d);

/**
 * 读一次 PCIe Device Status 并把它清掉（RW1C），返回**清除前**的值。
 *
 * 为什么需要：PCA（Correctable Error Detected）/ UR（Unsupported Request）等
 * 位是**粘滞**的，不清就一直显示"上电以来发生过"。TX 压测时若 UR 在涨，等于
 * 设备 DMA 读主机内存被拒绝 —— 那是"帧被中止"的直接证据，比 MAC 的 tally
 * 计数更靠底层（`tx_underrun` 为 0 也可能只是这颗芯片不记该项）。
 *
 * 边界：只碰 config space；cap = 0（locate 没找到 PCIe capability）时直接
 * 返回 0，不做任何读写。
 */
uint16_t pcie_devsta_read_clear(const pcie_cfg::bdf_t& bdf, uint8_t cap);

}  // namespace kernel
}  // namespace r8169
