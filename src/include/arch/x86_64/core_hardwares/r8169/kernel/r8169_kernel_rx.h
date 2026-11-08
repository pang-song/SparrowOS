#pragma once

// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本头只允许 kernel 专有层使用；共享核心 include 它会直接编译失败。
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel-only header included outside kernel layer"
#endif
/**
 * r8169_kernel_rx.h — `rx_worker` 骨架（M0.4：**软件踢，无中断**）
 *
 * 本跳只证明"线程能起来、能等、能被叫醒、能收尸"，**不接中断**：
 *   · 唤醒由 `rx_worker_kick()`（kshell 手工）触发，不是 ISR；
 *   · worker 每轮 drain 一次 RX 环，把摘要写进画板日志环；
 *   · 环里有没有帧都算通过 —— 有帧说明 ring/poll 路径也顺带验了，
 *     没帧说明"空环也不卡"。
 *
 * 等待/唤醒协议（照抄 i8042 订阅者的成熟写法）
 * -----------------------------------------
 *   · 谓词：`board->wake_seq`（单调序号）。等待者记下自己看到的 `seen`；
 *   · `block_if_equal(&board->rx_waitq, (uint64_t*)&wake_seq, seen, wait_other)`
 *     —— 判谓词与入队在 `q->lock` 同一个临界区内完成；
 *   · 唤醒者：`wake_seq++` → **锁内** `bq_pop_all` → **出锁** `bq_flush_pending`。
 *     先 pop 后 flush 是硬纪律（`bq_flush_pending` 要拿 task_lock/sched_lock）；
 *   · 本原语**没有超时兜底**：丢一次唤醒 = worker 永久挂起。所以停止路径
 *     也必须走同一套唤醒，不能"设个标志就算停了"。
 *
 * 为什么 worker 单独一个线程而不是在 ISR 里干活
 * -----------------------------------------
 *   ISR 里不能睡眠、不能分配、不能碰锁以外的东西；drain 会调用
 *   `rx_ring::poll`（拷贝 + 归还描述符）。M1 的 ISR 只做门铃。
 *
 * 调度器事实（M0.4 已确认，别再写依赖它的判据）
 * -----------------------------------------
 *   没有提供绑核能力：`creat_kthread` 不接受 CPU 参数，`belonged_processor_id`
 *   是每次调度时被**写**的，不是可设的亲和性。所以 `worker_cpu` 只是观测值，
 *   判据里不出现"必须绑到 X 核"。
 */
#include <stdint.h>

#include "abi/src_loc.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"

namespace r8169 {
namespace kernel {

/**
 * 起 `rx_worker`。
 *
 * 前置：画板已建立（`board_create()`）、设备已 `online()`。
 * 失败时自己回滚（已 spawn 的线程会先停再释放），不会留下孤儿线程。
 *
 * @return 0 = 成功；非 0 = SRC_LOC()，原因已打日志。
 */
loc_code_t rx_worker_start(platform& plat);

/**
 * 叫停 `rx_worker` 并收尸。
 *
 * 顺序：`stop=1` → 唤醒 → 按预算 `zombie_observe` → `release_kthread`。
 * 未启动时是 no-op（幂等）。
 *
 * @return 0 = 已停止（或本来就没起）；非 0 = 超预算没退出，**线程仍在**，
 *         调用方必须按"收尸失败"处理（不要释放环，见草案 §9.2）。
 */
loc_code_t rx_worker_stop(platform& plat);

/// 手工踢一次（M0.4 用它代替 ISR 门铃）。
loc_code_t rx_worker_kick(platform& plat);

/// 模块内故障位（board 丢失等）。0 = 无异常。不占用 KURD 拓扑。
uint32_t rx_worker_faults();

bool     rx_worker_active();
uint64_t rx_worker_tid();

}  // namespace kernel
}  // namespace r8169
