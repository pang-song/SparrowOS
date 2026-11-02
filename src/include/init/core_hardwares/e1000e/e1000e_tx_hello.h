#pragma once
/**
 * e1000e_tx_hello.h — 第一帧 TX 冒烟入口（init.elf / QEMU TCG）
 *
 * 业务契约（2026-11-02 设计方拍板，2026-11-03 加生命周期循环）：
 *   · src = 本网卡 RAR0 里的 MAC；
 *   · dst = ff:ff:ff:ff:ff:ff（广播）；
 *   · EtherType = 0x88B5（SpDB，见 Docs/ravenfs/spdb_roadmap.md）；
 *   · payload = "Hello,World"（11 字节，不含 NUL）。
 *
 * 只负责“找设备 → 3 轮 (init controller → 组一帧 → send_frame → shutdown)
 * → 校验 DMA/MMIO 资源归零”；不解析/不接收回包。
 * 由 init.leave_with_log.e1000e_tx_hello 总闸控制。
 */
class mmu_partition;

namespace e1000e {

/// 返回 true = 控制器 ready 且 send_frame 成功（描述符已 DD）。
bool e1000e_tx_hello(mmu_partition& mmio_partition);

} // namespace e1000e
