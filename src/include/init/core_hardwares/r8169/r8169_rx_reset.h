#pragma once
/**
 * r8169_rx_reset.h — 同轮开机内多次复位后仍能收（W-R3）
 *
 * 它要回答的问题
 * --------------
 * 一颗已经被我们驱动起来、正在收包的 RTL8168，被**同一次开机内的复位**
 * 打掉之后，能不能就地重新武装、继续收？复位之后哪些寄存器会被芯片自己
 * 恢复、哪些必须由软件重写？软件游标与 MAC 读指针会不会错位？
 *
 * 为什么这条有真实用途（不是为实验而实验）
 * ----------------------------------------
 * panic 路径的既定设计是：kernel 正在用网卡 → 崩溃 → panic.elf **强制复位
 * 网卡** → 用同一块已经分配好的 DMA 环把 panic 转储广播出去。panic 现场
 * **不能再分配内存**，所以重新武装必须是"复用现有环、零分配"；也不能重跑
 * 整套 PHY bring-up（那是秒级的事）。W-R3 就是这条路径的机制验证。
 *
 * 同时也补上 W-R2 留下的一个明确空白：`RxConfig` / `MISC.rxdvgate` / `MAR0`
 * 在 `CmdReset` 之后会不会被芯片重新置上 —— 当时正是因为"没验过"，才把
 * 变体消融做成六次独立开机。这次直接读回来看。
 *
 * 三个周期（一次开机内，逐步加深）
 * --------------------------------
 *   cycle 0  control     什么都不做（证明"同一个环连续收"本身没问题）
 *   cycle 1  soft        `CmdRxEnb=0` → rearm → start（只动 RX 使能）
 *   cycle 2  mac_reset   `CmdReset` → rearm → start（panic 的"强制复位"最小路径）
 *   cycle 3  reinit      `CmdReset` → rearm → start → tx_start → 真发 3 帧广播
 *                        （panic 转储广播的真实形状：复位后既要收也要能发）
 *
 * 每周期都做：读寄存器快照（复位后 / 重编程后）、开固定窗口收帧、前后各
 * 取一次 RMON。判据见 .cpp 的 `cycle_ok`。
 *
 * 门禁：/boot.cfg `init.leave_with_log.r8169_rx_reset=1`（默认关）。
 * 被动实验：仍需先起对端 `spdb_tx.py --matrix --count 0`。
 */
#include <stdint.h>

class mmu_partition;

namespace r8169 {

bool rx_reset(mmu_partition& mmio_partition);

} // namespace r8169
