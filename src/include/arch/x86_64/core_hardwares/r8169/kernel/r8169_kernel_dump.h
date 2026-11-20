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
 * @param burst         每批帧数（0 = 引擎窗口；合法 1..`dump_max_burst()`）
 * @param limit_bytes   0 = 全部可 dump RAM；非 0 = 只发前 N 字节（调试）
 * @param l2_propose    提议的数据帧 L2 载荷（不含 14 B 以太头；**必填**）。
 *                      实际帧长由接收端在 probe_ack 里点头，引擎按
 *                      "64 对齐(l2 - 28)" 切帧；这里只校验协议区间。
 * @param merge         true = 合并发送路径（整批一个 burst 只敲一次门铃，
 *                      见 `r8169_kernel_tx.h` 的 `tx_submit_many`）；
 *                      false = 逐帧门铃，与旧版逐位相同。
 *                      两条路径同一镜像里并存，A/B 只看这一个开关；
 *                      起跑后会打 `dump: spawned ... merge=0/1` 落档。
 */
loc_code_t dump_start(platform& plat, const uint8_t dst_mac[6],
                      uint32_t burst, uint64_t limit_bytes,
                      uint32_t l2_propose, bool merge);

/// burst 的合法上界 = 引擎窗口 `spdb_md_window`（协议侧是 SACK 的 64 位）。
/// 由实现文件从 `util/spdb_memdump.h` 取，命令层不再抄第二处硬编码。
uint32_t dump_max_burst();

/// 叫停并收尸（幂等）。未启动时返回 0。
loc_code_t dump_stop(platform& plat);

/// 是否有 dump 线程（含已结束但未收尸的）。
bool dump_active();

/// 立即采一次 tally 计数器（TxOk/TxER/TxAbt/TxUndrn）并**格式化到调用方缓冲**。
///
/// 供 `r8169 dump stats` 用：引擎卡死或失败之后逐秒采样会随 `tx_post` 一起
/// 停，而"这一轮究竟欠载了多少"正是跑完之后最需要的那个数。计数器是
/// **非破坏性**的（`CounterDump`，不是 `CounterReset`），随时读都不影响后续采样。
///
/// @param buf 输出缓冲；@param cap 总容量（含结尾 NUL），< 64 直接拒绝
/// @return 写入长度（不含 NUL）；0 = 没采到，`buf` 里写着原因
uint32_t dump_tally_report(char* buf, uint32_t cap);

/// 把引擎线程的日志环里**还没吐过**的行按时间顺序吐出来（供 `r8169 dump log`）。
///
/// 为什么需要单独一个口子：`kernel_platform::log` 的 sink 只在命令执行期间
/// 绑定（`sink_scope`），dump 线程里打的日志落的是全局环，**到不了** kshell
/// 日志卷。所以引擎的逐秒进度行只能先存进本模块的文本环，再由命令上下文
/// 打印一遍才算落盘。
///
/// 带读游标：同一轮里敲几次 `dump log` 不会重复吐同一行（重复会让趋势分析
/// 把同一秒算两遍）。
///
/// @param fn      每行回调（line 是 NUL 结尾的 C 串）
/// @param skipped 非空时写回「因为环被覆盖而永久丢失」的行数（0 = 没丢）
/// @return 本次吐出的行数
uint32_t dump_log_drain(void (*fn)(void* ctx, const char* line), void* ctx,
                        uint32_t* skipped);

/// 清空日志环（`dump_start` 会调，游标一并归零；命令层一般不需要自己调）。
void dump_log_reset();

uint64_t dump_tid();

}  // namespace kernel
}  // namespace r8169
