#pragma once
/**
 * r8169_rx_window.h — 轮询收包闭环（W-R1）
 *
 * 它要回答的问题
 * --------------
 * 纯轮询（无中断、无 NAPI）下能不能稳定收到帧？判据可靠不可靠？帧长到底
 * 含不含 FCS？这是第三跳（RX）的第一格，也是 W-R2 消融矩阵的地基。
 *
 * 实验设计（被动实验，依赖对端先开口）
 * ------------------------------------
 * 本实验**不产生流量** —— 帧由观察位（PSLaptop）的
 * `real_mechain_test/tools/spdb_tx.py --matrix --count 0` 持续循环打过来。
 * 所以触发顺序是硬前提：
 *
 *   1. 先在对端起 `spdb_tx.py`（独占一个标签页，`--count 0` 无限发）；
 *   2. 再点火 SUT（`run_experiment.sh ... --set init.leave_with_log.r8169_rx_window=1`）。
 *
 * 本实验对"对端到底有没有在发"不做假设，而是**显式等待**：
 *   · 链路 up 之后先等 `kPeerForwardSettleMs`（W-W3 的转发窗口，见 r8169_link.h）；
 *   · 然后等**第一帧**，最多 `kStimulusTimeoutMs`；等不到就判
 *     `no_stimulus`（对端没发 / 链路没通 / RX 坏了 —— 用 RMON 计数器区分，
 *     见下），**不挂死**。
 *   · 拿到第一帧后开一个 `kWindowMs` 的固定窗口计数。
 *
 * 判据（W-R1，只对 `base` 变体成立）
 * ----------------------------------
 *   · 广播(B) / 单播(U) / 异 EtherType(X) / 长帧(L) 四类都必须收到；
 *   · **帧长含 FCS**：60 B 类必须读到 **64**，L 类必须读到 **1518** ——
 *     这是硬判据（设计方 2026-11-04 定），不是参考值；
 *   · 错误位（RxRES/RxRUNT/RxCRC/RxRWT）在正常帧上必须为 0；
 *   · 组播(M) 与 runt(R) 只作信息：base 配置下 M 预期能进；R 大概率被网卡
 *     补 pad 成 60 B（见 spdb_tx.py 的免责），两种结果都不判失败。
 *
 * 为什么"等第一帧"而不是"开机就开始数"
 * ------------------------------------
 * 对端是人手动起的，与 SUT 的点火时刻没有对齐关系。若开机就数固定窗口，
 * 对端起得早/晚会让"收到了几帧"变成对端启动时刻的函数，而这个数不是我们
 * 要测的东西。等第一帧把"对端已经在发"变成前提，窗口内的计数才有意义。
 *
 * 门禁：/boot.cfg `init.leave_with_log.r8169_rx_window=1`（默认关）+
 *       `init.leave_with_log.r8169_rx_variant=<变体名>`（默认 "base"）。
 * 返回 true = 判据全部成立。
 */
#include <stdint.h>

class mmu_partition;

namespace r8169 {

bool rx_window(mmu_partition& mmio_partition, const char* variant,
               uint32_t variant_len);

} // namespace r8169
