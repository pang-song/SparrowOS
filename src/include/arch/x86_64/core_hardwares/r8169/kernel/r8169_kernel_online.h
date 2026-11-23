#pragma once

// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本头只允许 kernel 专有层使用；共享核心 include 它会直接编译失败。
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel-only header included outside kernel layer"
#endif
/**
 * r8169_kernel_online.h — 驱动生命周期 `online` / `offline`
 *
 * 位置（Docs/r8169/interrupt_test_draft.md §2.1）：
 *   `online/offline` **在 kshell 线程执行**，且 bring-up 不受 kshell 的
 *   超时保护管辖 —— 设备初始化本身的失败有驱动自己的判据（每一步都打
 *   读值与期望值），套一层外超时只会把「芯片不响应」伪装成「shell 超时」。
 *
 * M0.2 的阶段边界
 * ---------------
 *   本跳只有 `offline → online_poll` 两态：**没有中断、没有线程、没有 MSI-X**。
 *   `online(init_interrupts=true)` 返回明确错误而不是静默降级 —— 静默降级
 *   会让调用方以为中断已就绪，到 M1 排查时线索全断。
 *
 * 状态持有方式
 * -----------
 *   controller / rx_ring / phy 与 kernel_platform 全部落静态存储
 *   （`alignas` + placement new，禁止全局 C++ 构造函数），因为它们的生存期
 *   必须跨越多条 kshell 命令：
 *
 *       r8169 online 3:00.0     ← 构造 + bring_up
 *       ...（别的命令）...
 *       r8169 offline           ← teardown
 *
 *   日志切片（`exec_log_slice`）是 handler 的栈对象，**不能跨命令持有**：
 *   命令入口 `rebind_sink(&out)`，出口必须 `rebind_sink(nullptr)`。
 *   所以对外只暴露 `active_platform()` 单例，不接受调用方传进来的平台对象
 *   —— 传栈对象进来，controller 里存的就是悬垂引用。
 *
 * 资源自检
 * -------
 *   `kernel_platform::resources()` 的计数随单例**单调累加**，`live()` 是
 *   allocs-frees。所以「跑过 N 轮 online/offline 之后 live==0」是比单轮
 *   相等更强的证据：多轮漏放的资源会累积，不会被一轮的巧合抹平。
 */
#include <stdint.h>

#include "abi/src_loc.h"
#include "arch/x86_64/PCIe/pcie_config.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_env.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_locate.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_rx.h"

namespace r8169 {
namespace kernel {

/// 驱动生命周期状态机。M1 会在 `online_poll` 之后加 `online_intr`。
enum class driver_state : uint8_t {
    offline = 0,
    online_poll = 1,
};

struct online_opts {
    /// true ⇒ 初始化中断并 spawn `rx_worker`。**M0.2 未实现**，调用即失败。
    bool init_interrupts = false;
};

/// 模块持有的平台单例（懒构造，sink 初始为 nullptr ⇒ 走 printk）。
/// 命令入口必须 `rebind_sink(&out)`，出口 `rebind_sink(nullptr)`。
kernel_platform& active_platform();

/**
 * 关掉这个 function 的三类中断源（PCI 层）：INTx（Command.InterruptDisable）
 * + MSI enable + MSI-X enable。
 *
 * 为什么必须在任何 DMA 使能之前：一旦环在跑而中断源还开着，ISR 可能在
 * 「向量表还没编好」的时刻进来。M0.2 没有 ISR，所以这一步只是把状态做成
 * 与 M1 一致（M1 在这里之后才去编 MSI-X 表）。
 */
void quiet_interrupts(platform& plat, const pcie_cfg::bdf_t& bdf,
                      uint16_t cmd_orig);

/**
 * 设备上线（M0.2：轮询态）。
 *
 * 顺序：身份校验 → quiet_interrupts → locate → bring_up（共享核心，与
 * `poll_test` 同一份）→ ARM（`IntrMask=0` + `IntrStatus=0xFFFF`）。
 *
 * 失败时**自己回滚**到 offline：已分配的 DMA/映射全部归还，Command 写回
 * 进入时的原值。调用方拿到非 0 之后不需要再调 `offline()`。
 *
 * @return 0 = 成功；非 0 = SRC_LOC()，失败点已打日志。
 */
loc_code_t online(const pcie_cfg::bdf_t& bdf, const online_opts& opts);

/**
 * 设备下线：停 PHY → 停 MAC → 复位 → 关中断掩码 → 归还环/映射 →
 * 写回 Command 原值 → 打 clean 计数。
 *
 * 离线状态下调用是**幂等**的（返回 0 并说明本来就没上线）。
 */
loc_code_t offline();

driver_state state();

/// 当前状态对应的 BDF（offline 时为 nullptr）。
const pcie_cfg::bdf_t* current_bdf();

/// 当前在线设备的定位结果（offline 时为 nullptr）。
/// MSI-X 需要 `bars` 里的 BAR4 基址，所以必须暴露定位结论而不是只暴露 BDF。
const kernel_device* online_device();

/// 当前在线设备的 RX 环（offline 时为 nullptr）。
/// rx_worker 要 drain 它，所以环对象必须能被同层模块取到；所有权仍在 online。
rx_ring* online_rx();

/// 当前在线设备的控制器（offline / 拆除中为 nullptr）。
///
/// **ISR 安全**：只返回静态对象的指针，不解引用堆。判据用 `build_stage`，
/// 所以在 teardown 的最后一步（对象析构）之前一直有效。
controller* online_controller();

/**
 * 实验旋钮：`MaxTxPacketSize`(0xec) 的覆盖值（0 = 用驱动默认）。
 *
 * 为什么要在 online 之前设：controller 是 online 时才构造的，而这个值
 * 决定 `tx_program()` 写 0xec 的内容。存于 kernel 层、构造后灌进 controller。
 *
 * 9K 帧的取值约束（2026-11-23 真机两轮实测）：
 *   · 阈值必须 > "帧长 − FIFO"，否则开火后取不完 → 欠载 → 坏 FCS
 *     （`0x27`=4992 B 实测：接收端 CRC 错约一半）；
 *   · 阈值不能要求整帧驻留 FIFO，否则帧比 FIFO 大 → 死锁
 *     （`0x3f`="no early" 实测：16 个描述符永不完成）；
 *   · 所以正确方向是**贴着 FIFO 容量开**（`0x3e`=7936 B）。
 */
uint8_t maxpkt_override();
void set_maxpkt_override(uint8_t v);

/**
 * 完全体 bring-up（M2a）：`online` + 画板 + rx_worker + 四个订阅者 +
 * MSI-X 管线 + arm（RX|TX 两组位）。
 *
 * 为什么单独一个函数：M1b 的实机节拍是六条命令（online / board on /
 * worker start / sub start / msix on / msix arm），顺序错一步就是
 * "中断没来 / 订阅者不追溯 / 消息被表项丢掉"这类难查的假象。把顺序
 * 钉进一个函数，命令面只暴露 `r8169 online <BDF>`，调试时才用
 * `r8169 online <BDF> bare` 退回单步。
 *
 * 失败时**整体回滚**：已建的管线先拆、线程先停、画板先释放、设备
 * offline，返回时状态与调用前一致（offline）。
 *
 * @return 0 = 全链路就绪；非 0 = SRC_LOC()，失败点已打日志。
 */
loc_code_t full_up(const pcie_cfg::bdf_t& bdf);

}  // namespace kernel
}  // namespace r8169
