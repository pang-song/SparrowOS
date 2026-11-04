#pragma once
/**
 * r8169_tx_hello.h — 首帧 TX 冒烟：3 轮「bring-up → 发一帧 → 停」幂等
 *
 * 业务契约（沿用 e1000e_tx_hello 的既定口径，2026-11-02 设计方拍板）：
 *   · src = 本网卡 MAC0/MAC4 拼出的站址；
 *   · dst = ff:ff:ff:ff:ff:ff（广播）；
 *   · EtherType = 0x88B5（SpDB，见 Docs/ravenfs/spdb_roadmap.md）；
 *   · payload = "Hello,World"（11 字节，不含 NUL）；
 *   · 每轮都完整走一遍 setup → start → send → stop → reset → release。
 *
 * 为什么是 3 轮（而不是 1 轮）：
 *   发出去一帧只证明“第一次 bring-up 没写错”。连续三轮且每轮结束时
 *   DMA 分配 / MMIO 映射计数归零，才证明**生命周期是幂等的**——第二跳的
 *   复位实验已经证明复位不清环基址，所以“每轮自己重写环基址”这条路径
 *   必须被重复走通，否则第三轮会在别人的环上跑。
 *
 * 只验 TX；不建 RX 环、不解析回包、不碰中断（IntrMask 全 0，纯轮询）。
 *
 * 门禁：/boot.cfg `init.leave_with_log.r8169_tx_hello=1`，默认关。
 * 返回 true = 三轮全部发出且资源归零。
 */
class mmu_partition;

namespace r8169 {

bool tx_hello(mmu_partition& mmio_partition);

} // namespace r8169
