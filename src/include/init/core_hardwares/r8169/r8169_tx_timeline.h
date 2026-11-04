#pragma once
/**
 * r8169_tx_timeline.h — 完成语义的独立实体机实验（W-C1 + W-W1）
 *
 * 它回答两个问题，同一轮开机、两段日志：
 *
 *   W-C1 `tx_timeline.*`：一帧从门铃到"四个完成信号"各自什么时候出现？
 *        同帧观测 `IntrStatus.TxOK` / 描述符 `DescOwn` 清 / `MCU.TX_EMPTY` /
 *        `TxConfig.TXCFG_EMPTY`，逐帧落一行，再出分布（min/median/max）。
 *        判据（文档原文）：四者同刻 = MAC 内部节拍/排队；只有 TxOK 滞后 =
 *        状态位更新策略；只有 OWN 滞后 = DMA 写回；只有 TX_EMPTY 滞后 =
 *        FIFO 排空。分布恒定 vs 随负荷漂移，区分"固定节拍"与"水位"。
 *
 *   W-W1 `tx_timeline.rmon`：设备自己怎么记账？把一块 DMA 页挂到
 *        `CounterAddr`，发帧前后各 dump 一次，对账"我们发了 N 帧 / 设备记了 M 帧"。
 *        这条把"线上事实"从外部机器搬回设备内部，是后续所有结论的独立复核点。
 *
 * ── 为什么不用 controller::send_frame ────────────────────────────────
 * 它带两段式恢复（W1C 挂起位 / 关开 TxEnb），恢复动作会**改写**被观测的时间线：
 * 我们要看的是"自然状态下四个信号谁先谁后"，不能一边自救一边计时。所以本实验
 * 自己做最朴素的"写描述符 → 敲门铃 → 只读轮询"，与 send_frame 的**正常路径**
 * 同构，但不含任何恢复分支；真卡住就以 timeout 收尾并把现场打出来。
 *
 * ── 安全边界 ──────────────────────────────────────────────────────
 *   · 会真发帧（12 帧，60 B 广播 0x88B5），需 Command.MEM|BM；
 *   · 会写 `CounterAddr` 并触发 tally dump；若芯片要求 `CmdRxEnb` 才肯 dump
 *     （Linux 注释明说部分芯片如此），本实验会走一条**受控回退**：把
 *     `RxDescAddr` 指向一块全零 DMA 页（OWN=0 ⇒ 设备不会取描述符）、
 *     `RxConfig=0`、临时置 `CmdRxEnb`，dump 完立刻清掉。全程不发生 RX DMA。
 *   · 不做 link settle：本轮只看设备侧完成语义，不看对端能否收到（对端抓包
 *     属于 W-W3，另一条实验）。日志里会明写"未 settle"。
 *   · 结束前归还全部 DMA 页、关窗、解除 ECAM；`live_dma/live_mmio` 必须归零。
 *
 * 门禁：/boot.cfg `init.leave_with_log.r8169_tx_timeline=1`，默认关。
 * 返回 true = 至少一帧完成了完整时间线且资源归零。
 */
class mmu_partition;

namespace r8169 {

bool tx_timeline(mmu_partition& mmio_partition);

} // namespace r8169
