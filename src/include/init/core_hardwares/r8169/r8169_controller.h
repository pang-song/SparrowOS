#pragma once
/**
 * r8169_controller.h — 轮询式 r8169 控制器核心（第二跳，init.elf）
 *
 * 本轮只落地**复位契约**。为什么先复位：
 *   第一跳的实机基线证明固件可能给这颗芯片建过 DMA 环（PXE 开时
 *   TxDescStartAddr/RxDescAddr 非 0）。在别人的环上跑 DMA 不是“不干净”，
 *   是**真会写坏内存**。所以 TX 之前必须先拿到一个确定的“芯片在复位后
 *   从零开始”的契约。
 *
 * 复位时序（2026-11-04 设计方拍板：粒度 100 次 × 100 µs）
 * ------------------------------------------------------
 *   Linux `rtl8169_hw_reset()` 的写法：写 `ChipCmd = CmdReset` → udelay →
 *   `rtl_loop_wait_low(&rtl_chipcmd_cond, 100, 100)`（100 次、每次间隔 100 µs，
 *   等 `ChipCmd.CmdReset` 自清）。本实现照抄这个粒度：
 *     1. `r8(ChipCmd)` 记下复位前值（日志用，不参与判定）；
 *     2. `w8(ChipCmd, CmdReset)` —— 整写，不保留其它位（与 Linux 一致）；
 *     3. `delay_us(100)`；
 *     4. 最多 100 轮：读 `ChipCmd`，bit4 清 → 成功；否则 `delay_us(100)`；
 *     5. 超时 → 打一行“读值/轮数/预算”后 `return SRC_LOC();`，**不重试**。
 *        重试会把“芯片不响应”伪装成“慢”，而慢正是要暴露的现象。
 *
 * 错误模型（沿用设计方 2026-11-04 §8.1 裁定）：
 *   设备专属驱动一律 `loc_code_t` + `SRC_LOC()`，不编排 KURD。
 *   失败点先 `init_printk` 打人话（含读值与期望值），再返回。
 *
 * 平台边界：只碰 `r8169::platform`（时间 + 日志）+ 已映射的寄存器窗口。
 *   不分配 DMA、不碰中断、不碰 PHY 间接访问（第二跳仍然封禁）。
 *
 * 真机取证结论（2026-11-04，独立实验 r8169_reset_experiment；报告在
 * `real_mechain_test/logs/20261104-132504_lpvice_run.md`）
 * --------------------------------------------------------------
 *   1. **复位不清环形基址**：`ChipCmd.CmdReset` 自清后 `TxDescStartAddr` /
 *      `RxDescAddr` 仍是我们写进去的值。所以「复位 → 读回 0」这种自证判据
 *      不成立，TX 前必须**自己写环基址并回读确认**，再置 `CmdTxEnb`。
 *      （第一轮报告里"复位后应回 0"的预期已被这次实验证伪：那两份 0 是
 *      固件根本没初始化，不是复位清出来的。）
 *   2. **MAC 跨复位幸存**（`MAC0/MAC4` 不变）：复位后不需重写站址。但别把
 *      这条推广到所有 8168 变体——实验里仍按 OBS 继续观察。
 *   3. **自清很快**：settle 100 µs 后第一轮就读到复位位为 0。10 ms 预算对
 *      真机是宽的，第三跳的生命周期循环不必加大超时。
 *   4. 无法从日志区分「复位完成得很快」与「写被忽略」。写通道本身已由
 *      环基址哨兵证明有效（同一窗口、不同寄存器）；要更强证据需要另加一个
 *      **已知随复位变化**的寄存器做交叉判据（待设计方定）。
 */
#include <stdint.h>

#include "abi/src_loc.h"

namespace r8169 {

class platform;

class controller {
public:
    /**
     * @param plat  平台服务（时间/日志），必须比 controller 活得久。
     * @param bar   已映射的寄存器窗口起点（UC）。
     * @param bytes 窗口尺寸；必须覆盖 0x00..0xff 才接受。
     */
    controller(platform& plat, volatile uint8_t* bar, uint64_t bytes);

    /// 窗口尺寸是否够用（basic space 0x00..0xff）。构造后先查它。
    bool usable() const { return bar_ != nullptr && bytes_ >= 0x100; }

    /**
     * 硬复位：`ChipCmd = CmdReset` → 等自清（100 × 100 µs）。
     * 成功 = 复位位在预算内自清。**不做任何重试**。
     * @return 0 = 成功；非 0 = SRC_LOC()（已打日志）。
     */
    loc_code_t hw_reset();

    /// 复位轮询实际用掉的次数（成功时 < 100；超时 = 100）。
    uint32_t reset_polls_used() const { return reset_polls_; }

    /// 复位等待预算（次数 × 间隔），供日志/实验打印。
    static uint32_t reset_poll_budget() { return kResetPollCount; }
    static uint32_t reset_poll_interval_us() { return kResetPollIntervalUs; }

    // ── 寄存器访问（供实验/后续 TX 路径用；宽度按自然宽度）──────────
    uint8_t  r8(uint32_t off) const;
    uint16_t r16(uint32_t off) const;
    uint32_t r32(uint32_t off) const;
    void     w8(uint32_t off, uint8_t v);
    void     w16(uint32_t off, uint16_t v);
    void     w32(uint32_t off, uint32_t v);

private:
    // 复位等待预算：Linux rtl_loop_wait_low(&rtl_chipcmd_cond, 100, 100)。
    // 2026-11-04 设计方拍板：粒度与次数照这个来（100 × 100 µs ≈ 10 ms）。
    static constexpr uint32_t kResetPollCount = 100;
    static constexpr uint32_t kResetPollIntervalUs = 100;
    // Linux 在复位位置位后先 udelay(100) 再进轮询。
    static constexpr uint32_t kResetSettleUs = 100;

    platform& plat_;
    volatile uint8_t* bar_;
    uint64_t bytes_;
    uint32_t reset_polls_ = 0;
};

} // namespace r8169
