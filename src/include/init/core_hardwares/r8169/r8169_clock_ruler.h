#pragma once
/**
 * r8169_clock_ruler.h — 时基尺子的独立实体机实验（W-T1 + W-T4）
 *
 * 它回答的不是"网卡怎么工作"，而是"我们的尺子准不准"：
 *   W-T1  `delay_us(N)` 的绝对偏差与粒度 —— 同一窗口里 TSC 与 HPET 同时量，
 *         N = 1 µs / 100 µs / 1 ms / 10 ms / 100 ms / 1 s / 5 s；
 *   W-T4  轮询一圈要多久 —— 决定所有"首次看到某位"的上界误差。
 *
 * 为什么必须先做（行为空白清单 §1）：W-C1/W-C2/W-I2/W-P3/W-L3 的前置都是它。
 * 现在驱动里的耗时全用 `now_us()`（HPET，不可用时是 +1000 µs 的假时钟），
 * 而 PHY 里 1000 ms 实测 ≈1071 ms（~7%）。不先标定就量 `TxOK`，得到的
 * "100 ms"里混着尺子误差，四条候选机制永远排不掉。
 *
 * 实验编排（2026-11-04 设计方裁定）：W-T1 与 W-T4 **同一轮开机**顺序做，
 * 各自独立成段、独立落日志（`clock_ruler.delay` / `clock_ruler.poll`），
 * 结论分开记。两条都只量平台/CPU，不写设备状态、不依赖链路与对端。
 *
 * 副作用边界（必须知情）：
 *   · W-T1 只调 `delay_us()` 与读两个计数器，**不碰设备**；
 *   · W-T4 需要一块 UC 描述符页与寄存器窗口：会 locate 设备、开窗、分配一页
 *     DMA（不编程任何环、不置 BusMaster、不发帧，所以**不会产生 DMA 流量**），
 *     结束时页与窗口全部归还；没有 Realtek 的机器（例如 TCG）只打 SKIP；
 *   · 全程不动 `ChipCmd`/`IntrMask`，不发包，不改 PHY。
 *
 * 判废条件（照 §3 回填纪律）：`ns_timer.usable()==false` → 只打
 * "timebase unusable, no verdict"，**不落任何 0 读数**，返回 false。
 *
 * 门禁：/boot.cfg `init.leave_with_log.r8169_clock_ruler=1`，默认关。
 * 返回 true = 至少取得了一组可用读数（W-T1 成功）。
 */
class mmu_partition;

namespace r8169 {

bool clock_ruler(mmu_partition& mmio_partition);

} // namespace r8169
