#pragma once

// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本头只允许 kernel 专有层使用；共享核心 include 它会直接编译失败。
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel-only header included outside kernel layer"
#endif
/**
 * r8169_kernel_rx.h — `rx_worker` + RX 门铃（M1b：只由 ISR 敲铃，无手工 kick）
 *
 * 门铃（worker 唤醒）**在静态存储里**，不在画板：
 *   · 谓词：`gate.seq`（单调序号）。等待者记下自己看到的 `seen`；
 *   · `block_if_equal(&gate.waitq, (uint64_t*)&gate.seq, seen, wait_other)`
 *     —— 判谓词与入队在 `q->lock` 同一个临界区内完成；
 *   · 唤醒者：`seq++` → **锁内** `bq_pop_all` → **出锁** `bq_flush_pending`。
 *     先 pop 后 flush 是硬纪律（`bq_flush_pending` 要拿 task_lock/sched_lock）；
 *   · 本原语**没有超时兜底**：丢一次唤醒 = worker 永久挂起。所以停止路径
 *     也必须走同一套唤醒，不能"设个标志就算停了"。
 *
 * 为什么门铃不能放画板（堆）：
 *   M1b 起敲铃的是 ISR。画板在 `board_destroy()` 之后可能已经释放，ISR 解引用
 *   堆指针就是 UAF；而静态对象的生命周期 = 内核，且零初始化、无构造函数。
 *   画板只留 `l2` / worker 统计这些**只有线程**碰的东西。
 *
 * 两个敲铃者，同一个函数：
 *   · ISR（`r8169_kernel_isr.cpp`）：正常路径，M1b 起 RX 只由它敲；
 *   · `rx_worker_stop()`：停止请求本身也要走一次门铃（否则等待者永远不醒）。
 *   不是两条路径 —— 只是同一个 `rx_doorbell_ring()` 的两个调用者。
 *
 * 为什么 worker 单独一个线程而不是在 ISR 里干活
 * -----------------------------------------
 *   ISR 里不能睡眠、不能分配；drain 会调用
 *   `rx_ring::poll`（拷贝 + 归还描述符）并发布 L2。ISR 只做门铃。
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

/**
 * 敲 RX 门铃：`seq++` → 锁内 `bq_pop_all` → 出锁 `bq_flush_pending`。
 *
 * **ISR 安全**：不分配、不打日志、不碰画板；只碰静态的 seq/waitq。
 * 没有 worker 在等也是 no-op（seq 照加，下一次 worker 起来会立刻看到变化）。
 */
void rx_doorbell_ring();

/**
 * bring-up 时显式构造门铃状态（board_create 调用一次）。
 *
 * 门铃对象在 BSS（生命周期 = 内核，ISR 打铃时画板可能已销毁），但
 * `locked_list<task*> waitq` 自 f3885a9 起是多态类型：BSS 的零初始化
 * **不写 vptr**，全局 C++ 构造函数在本项目也不执行。不显式构造就直接
 * block_if_equal → push_back 会经 vptr=0 跳飞（#PF cr2=0）。
 */
void rx_doorbell_construct();

/// 门铃序号快照（诊断用；只读）。
uint64_t rx_doorbell_seq();

/// 模块内故障位（board 丢失等）。0 = 无异常。不占用 KURD 拓扑。
uint32_t rx_worker_faults();

bool     rx_worker_active();
uint64_t rx_worker_tid();

}  // namespace kernel
}  // namespace r8169
