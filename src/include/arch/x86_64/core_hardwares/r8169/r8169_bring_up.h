#pragma once
/**
 * r8169_bring_up.h — 共享 bring-up 顺序（复位 → 固件 → 自协商 → 环启动）
 *
 * 为什么要有这一个函数
 * --------------------
 * `poll_test` 与 kernel 的 `online()` 必须走**同一份**顺序。顺序不是"实现
 * 细节"，它是会出事的契约：
 *   · `CmdTxEnb` 必须在 PHY bring-up 之后置（Q7 事故：顺序错了门铃被完全
 *     忽略，四个信号一个都不来）；
 *   · `rx.start` 与 `tx_program` 末尾都会动 `IntrMask/IntrStatus`，所以
 *     "ARM 中断"只能在两者都完成之后做一次；
 *   · `Cfg9346` 是全局解锁窗口，TX/RX 的 init 必须串行。
 * 抄第二份 = 多一个漂移点。这里只做**搬运**，不含任何策略（环容量、profile、
 * 超时、日志前缀都由调用方给）。
 *
 * 边界（Docs/r8169/interrupt_test_draft.md §12.5）
 * ----------------------------------------------
 *   · 只依赖 r8169::platform（时间 + 日志）与已映射的寄存器窗口；
 *   · 不分配堆、不碰中断控制器、不 spawn 线程、不加锁；
 *   · 因此 init.elf / panic.elf / kernel.elf 三世界编的是同一份源码。
 *
 * 调用前提（调用方负责，本函数不重复检查）
 * --------------------------------------
 *   1. BAR 已映射（`controller::usable()`）；
 *   2. PCI 中断源已关（INTx disable + MSI/MSI-X enable 位清零）；
 *   3. PHY 固件字节已就位（本函数不认文件系统/initramfs）。
 */

#include <stdint.h>

#include "arch/x86_64/core_hardwares/r8169/r8169_controller.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_phy.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_rx.h"

namespace r8169 {

/**
 * 芯片身份闸门：读 `TxConfig` 取 XID，与接受表比对（**无副作用**）。
 *
 * 为什么单独一个函数：`poll_test` 的顺序是「身份校验 → 固件预检 → 碰硬件」，
 * 固件预检必须赶在 reset/DMA 之前（fail-fast）。把身份校验塞进 bring_up 会
 * 把这两步的顺序颠倒。
 *
 * @return true = 芯片被接受；false = 已打 error 日志，调用方应停止。
 */
bool bring_up_check(platform& plat, controller& ctl, uint16_t device_id,
                    const char* tag);

/// bring_up 的输入。全部由调用方给，核心不持有任何策略常量。
struct bring_up_params {
    const uint8_t*    fw_data = nullptr;   ///< PHY 固件字节（可为空 → 直接失败）
    uint32_t          fw_bytes = 0;
    const rx_config*  rx_cfg = nullptr;    ///< RX profile；nullptr → 直接失败
    const char*       rx_name = "base";    ///< 只用于日志（与 rx_cfg 对应）
    uint32_t          link_timeout_ms = 0; ///< 自协商等链路的预算
    const char*       tag = "bring_up";    ///< 日志前缀（poll_test / online）

    /// false = 不分配 16 KiB bounce 帧缓冲（kernel 零拷贝路径）。见
    /// `controller::tx_setup(bool)`。
    bool              tx_frame_buffer = true;
};

/**
 * bring_up 的结果。`ok` 之后调用方还要看 `link`（链路没起时 MAC 会攥住
 * 描述符，继续只会产出假失败）与 `fw_ok`（固件播放是否成功）。
 */
struct bring_up_result {
    bool ok = false;       ///< 整条链是否走完且每步成功
    bool link = false;     ///< PHY 自协商后链路是否 up
    bool fw_ok = false;    ///< PHY 固件是否播放成功
    bool touched = false;  ///< 是否已 reset / 碰过 PHY —— 决定 teardown 要不要做
};

/**
 * 执行 bring-up 顺序（纯搬运，语义 = poll_test 原来的 ④..⑩）：
 *
 *   bus_master_enable → tx_setup → rx.setup
 *     → hw_reset #1（清掉固件/PXE 留下的别人的环）
 *     → PHY 固件播放 → 自协商 + 等链路
 *     → hw_reset #2（使能位必须在 PHY 之后置）
 *     → rx.start(profile) → 固定 CPlusCmd（清 RxVlan） → tx_start
 *
 * 失败即停：任一步失败后不再执行后续步骤，已打日志（含读值与期望值）。
 * **不做 teardown** —— 收尾归调用方（三世界的收尾策略不同）。
 */
bring_up_result bring_up(platform& plat, controller& ctl, rx_ring& rx, phy& p,
                         const bring_up_params& params);

}  // namespace r8169
