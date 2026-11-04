#pragma once
/**
 * r8169_reset_experiment.h — 复位判据的**独立实体机实验**入口
 *
 * 为什么是独立实验而不是驱动里的自检（设计方 2026-11-04 第二节裁定）：
 *   驱动的复位原语只负责“把芯片复位干净”（r8169_controller::hw_reset）。
 *   “复位到底清掉了什么”属于**一次性取证**——它要写假的环基址、把芯片
 *   真复位一次、再把固件/上一任驱动的残值读回来。这种破坏性取证不该长期
 *   活在 TX 路径里（每发一帧都跑一遍），也不该让驱动带着实验语义。
 *
 * 实验流程（一次，单轮）：
 *   定位设备 → 开窗 → 记基线（环基址/MAR0/MAC/ChipCmd/IntrStatus/Cfg9346）
 *   → 往环基址寄存器写**哨兵值**（canary；不指向任何真实内存，且 TX 未使能，
 *     不会有任何 DMA 发生）→ 读回确认写通道有效 → `hw_reset()`
 *   → 再读一遍，结论分两类：
 *       PASS/FAIL = 契约项（复位在预算内自清、写通道有效、资源归零）
 *       OBSERVE   = 事实项（环基址是否被清、MAC 是否幸存），只记录不判负
 *                   —— 真机上“清掉/没清掉”都是有效数据，写进实验报告即可。
 *
 * 副作用（必须知情）：改 `ChipCmd` 并复位芯片。芯片复位后处于未初始化状态，
 * 后续驱动必须自己重新 bring-up。实验结束不复原（复位就是终点状态）。
 *
 * 门禁：/boot.cfg `init.leave_with_log.r8169_reset_experiment=1`，默认关。
 * 返回 true = 契约项全 PASS。
 */
class mmu_partition;

namespace r8169 {

bool reset_experiment(mmu_partition& mmio_partition);

} // namespace r8169
