#pragma once
/**
 * r8169_jumbo.h — 9K 巨帧收发（W-J1）
 *
 * 为什么值得单独一格
 * ------------------
 * 环与缓冲当初就按 "9K 巨帧在这颗芯片上免费" 备的（256 × 16383 B，
 * `RxMaxSize=16384`），但**免费只是静态推断**：`rtl_jumbo_max()` 对 VER_46
 * 返回 JUMBO_9K，`rtl_jumbo_config()` 对 VER_46 什么都不配。W-R1/W-R2 都只
 * 跑过 60/1514 B，巨帧一次没碰过。这条实验把 TX 与 RX 两条路径都走一遍。
 *
 * 上限取小：PSLaptop 的 I219 max_hw_frame_size = 9022 ⇒ MTU 上限 **9000**
 * （e1000e ich8lan.c），比 RTL8168H 的 9194 小。所以本实验固定
 * MTU 9000 / 线上 9014 B（不含 FCS），SUT 侧应读到 **9018**（含 4 B FCS）。
 * 想跑 9194 得换对端网卡，不是这边改代码能解决的。
 *
 * 一次开机的顺序
 * --------------
 *   1. RX 窗口：对端 `--classes BLJ` 持续发，收 B(64)/L(1518)/J(9018)；
 *   2. TX：先发 1 帧 60 B（对照组），再发 3 帧 9014 B（巨帧）；
 *   3. 用 RMON `tx_packets` 增量对账（应 ≈4），`tx_errors` 为 0。
 *
 * 对端收没收到由 `spdb_rx.py` 的日志人肉确认（内核看不见对端），这部分
 * 不进 verdict —— 与 W-W3 同一口径。
 *
 * 门禁：/boot.cfg `init.leave_with_log.r8169_jumbo=1`（默认关）。
 * 被动 + 主动混合：仍需先起对端（`--classes BLJ --count 0`），并先把
 * 对端 MTU 抬到 9000。
 */
#include <stdint.h>

class mmu_partition;

namespace r8169 {

bool jumbo(mmu_partition& mmio_partition);

} // namespace r8169
