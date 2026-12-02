#pragma once
/**
 * r8169_kshell_internal.hpp — kshell `r8169` 命令面的**私有**跨 TU 声明
 *
 * 只给本目录的 `r8169_kshell_*.cpp` 用，不进 `src/include/`：
 *   · `r8169_kshell_commands.cpp` 持有设备对象 `g_dev` 与生命周期命令；
 *   · `r8169_kshell_job.cpp` 持有后台 TX 作业状态机与作业体。
 *
 * 为什么拆作业：命令处理函数**不允许任何无界等待**
 * （`Docs/kshell_v2/SCRIPT_FRONTEND_DRAFT.md` §2.5）。`tx_wait_on` 是无超时
 * 阻塞原语；3000 帧的阻塞压测若放在 handler 里，一挂就把 kshell 线程一起
 * 带走，脚本再也无法继续取证。作业体的纪律是：
 *   · 无界的阻塞动作只跑在独立 kthread；
 *   · shell 不是甩手异步：`tx burst` 按 1 Gbps 线速算出等待预算后
 *     `kthread_sleep` 分片等，等到就收尸、等不到就宣告失败；
 *   · 作业体接受 kshell 传来的**日志打印器引用**，行落进本次命令的
 *     `exec_log_slice`，命令一返回由 kshell 核心统一 commit —— 不自建
 *     静态文本环（不复造 e1000e 那个轮子）。
 */

#include <stdint.h>

#include "arch/x86_64/core_hardwares/r8169/r8169_device_v1.hpp"
#include "log/exec_log_slice.h"
#include "shell/kshell_commands.h"

namespace r8169_shell {

using r8169_v1 = r8169_device_v1_t;

/// 命令面持有的设备对象（未 online 时为 nullptr）。定义在 commands.cpp。
r8169_v1* device();

/// 作业状态机（定义在 job.cpp）。
bool job_busy();

/// `r8169 tx burst <len> <n> [wait_ms]` —— 启动后台阻塞压测，并在**本条
/// 命令内**按预算睡着等它收尾（等不到就判失败并打现场）。
KURD_t do_tx_burst(const line_t& line, exec_log_slice& out);

/// `r8169 tx batch <len> <wire_s> [wait_ms]` —— 批量提交压测：帧数按 1 Gbps
/// 线速算出「在线上占满 wire_s 秒」，每轮灌满环后阻塞在批尾描述符上等唤醒。
KURD_t do_tx_batch(const line_t& line, exec_log_slice& out);

/// `r8169 tx job` —— 只读快照（作业日志由 `tx burst` 自己带回）。
KURD_t do_tx_job(exec_log_slice& out);

/// `r8169 rx <ms>` —— D0：纯轮询收包窗口（不接中断、不建槽环）。
/// D2 收口后本命令删除（设计方 2026-12-02 口径）。
KURD_t do_rx(const line_t& line, exec_log_slice& out);

/// `r8169 rx_d1 <limit> <len> <tester_mac> [window_ms]` —— D1：ISR 收帧 →
/// SpDB 槽环 → 睡眠轮询消费者 + seq 位图。
KURD_t do_rx_d1(const line_t& line, exec_log_slice& out);

/// `r8169 rx_d2 <limit> <len> <tester_mac> [window_ms]` —— D2：同一套环与位图，
/// 消费者阻塞在槽环上、由 ISR 唤醒（`block_if_equal_slot` 单槽语义）。
KURD_t do_rx_d2(const line_t& line, exec_log_slice& out);

/// `r8169 rx_slot` —— 槽环实时快照（armed/head/tail/enq/drop/waits/irqs）。
KURD_t do_rx_slot(exec_log_slice& out);

/// 把「还有作业在跑吗」登记到脚本前端（模块无关接口）。
void register_job_frontend();

}  // namespace r8169_shell
