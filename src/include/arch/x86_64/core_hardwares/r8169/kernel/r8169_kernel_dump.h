#pragma once

// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel-only header included outside kernel layer"
#endif
/**
 * r8169_kernel_dump.h — kshell 侧的全量内存转储入口（M2c）
 *
 * 形状（设计方 2026-11-08）：独立命令 + 一个 dump 线程，引擎本身单线程；
 * TX 用 M2a 的零拷贝异步通道（`tx_submit` + `tx_wait`），RX 的 ACK 从 L2
 * 事件环里读（rx_worker 是唯一的生产者）。
 *
 * 与 kshell 的关系：
 *   · `dump_start` **立即返回**（只负责 spawn），不等待传输；
 *   · 进度写在画板 `board()->dump`，`r8169 dump stats` 随时只读快照；
 *   · 命令层不做超时/失败判定 —— 进度不涨是给人看的，不是给 shell 判死的。
 *
 * 与 offline 的关系：`offline` 会先 `dump_stop`（线程要退出后环才能释放）。
 */
#include <stdint.h>

#include "abi/src_loc.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"

namespace r8169 {
namespace kernel {

/**
 * 起一轮全量转储。
 *
 * 前置：`online` 完全体就绪（board / rx_worker / msix armed / tx ready）。
 *
 * @param dst_mac       接收端 MAC
 * @param burst         每批帧数（0 = 16；上限 16）
 * @param limit_bytes   0 = 全部可 dump RAM；非 0 = 只发前 N 字节（调试）
 */
loc_code_t dump_start(platform& plat, const uint8_t dst_mac[6],
                      uint32_t burst, uint64_t limit_bytes);

/// 叫停并收尸（幂等）。未启动时返回 0。
loc_code_t dump_stop(platform& plat);

/// 是否有 dump 线程（含已结束但未收尸的）。
bool dump_active();

uint64_t dump_tid();

}  // namespace kernel
}  // namespace r8169
