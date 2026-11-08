#pragma once

// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本头只允许 kernel 专有层使用；共享核心 include 它会直接编译失败。
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel-only header included outside kernel layer"
#endif
/**
 * r8169_kernel_msix.h — MSI-X 管线的建立与拆除（M0.3：**不接事件源**）
 *
 * 本跳只证明"管线通"：cap 解析 → 表映射 → entry 编程 → 向量申请 → enable，
 * 反向再干净拆掉。**一个事件源都不放开**：
 *   · 芯片侧 `IntrMask = 0`（online 的 ARM 已经写过）；
 *   · MSI-X 侧 `Function Mask = 1`，且每个表项 `Vector Control.Mask = 1`。
 * 所以 `isr_count` 必须恒为 0；一旦不为 0，说明掩码纪律漏了，是 bug 警报。
 *
 * 为什么单列一跳（草案 §13.3）
 * -------------------------
 *   MSI-X 的失败形态全是"当时看着没事、后面莫名其妙"：表映射到错的 BAR、
 *   entry 地址少写一半、向量申请了没释放、enable 置了但 function mask 没管。
 *   把它从 ISR/worker 里拆出来单独验，失败时不用猜是哪一层。
 *
 * 前置条件
 * ------
 *   · 设备已 `online()`（BAR 已映射、`kernel_device.bars` 已探测、IntrMask=0）；
 *   · 配置空间同一时刻只有一个写者（kshell 单线程天然满足）。
 *
 * 资源记账
 * ------
 *   表映射走 `platform::map_mmio`，向量走 `out_interrupt_vec_alloc/free`，
 *   两者都计入 `kernel_platform::resources()`；`msix_down()` 之后
 *   `dma_live/mmio_live` 必须回到 0。这是 M0.3 的主验收项。
 */
#include <stdint.h>

#include "abi/src_loc.h"
#include "arch/x86_64/PCIe/pcie_config.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_locate.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_msix_decode.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"

namespace r8169 {
namespace kernel {

/// 管线当前的持有物（拆除时按这里逐项归还）。
struct msix_state {
    bool        active = false;
    msix_layout layout{};

    /// 建立时记下的 BDF：拆除要写 Message Control，必须自己带地址，
    /// 不能反查"当前在线设备"（两者可能在异常路径上不一致）。
    pcie_cfg::bdf_t bdf{};

    uint8_t     vector = 0xFF;        ///< IDT 向量号；0xFF = 未分配
    uint32_t    processor_id = 0;
    uint32_t    x2apic_id = 0;

    uint64_t    table_pa = 0;         ///< 表在物理地址空间的位置
    uint64_t    table_bytes = 0;      ///< vectors × 16
    uint64_t    map_pa = 0;           ///< map_mmio 的入参（原样保存，成对解映射）
    uint64_t    map_bytes = 0;
    volatile void* map_va = nullptr;  ///< map_mmio 的返回值

    uint64_t    stray_irqs = 0;       ///< 不该出现的中断计数（M0.3 必须为 0）
};

/**
 * 建立 MSI-X 管线（无事件源）。
 *
 * 顺序：配置空间快照 → `msix_decode()` → 校验表所在 BAR → 映射表 →
 * 全表项置 Mask → 申请向量 → 编程 entry 0（保持 Mask）→
 * `Function Mask=1 + Enable=1`。
 *
 * 失败时自己回滚（已映射的表解映射、已申请的向量释放），不会留下半套；
 * 返回非 0 之后 `msix_active()` 仍是 false。
 *
 * @return 0 = 成功；非 0 = SRC_LOC()，失败点已打日志。
 */
loc_code_t msix_up(platform& plat, const kernel_device& dev);

/**
 * 拆除 MSI-X 管线：`Enable=0 + Function Mask=1` → 全表项 Mask →
 * 释放向量 → 解映射表。未建立时调用**幂等**（返回 0）。
 */
loc_code_t msix_down(platform& plat);

bool msix_active();

/// 当前状态只读视图（未建立时 `active=false`）。
const msix_state& msix_current();

}  // namespace kernel
}  // namespace r8169
