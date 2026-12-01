#pragma once

// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// TX 压测作业是 kernel 专有层：它起 kthread、等完成中断、登记 kshell 作业。
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel tx stress header included outside kernel layer"
#endif
/**
 * r8169_kernel_tx_stress.h — `r8169 tx burst <len> <n>` 的作业面（H1）
 *
 * 设计正本：`Docs/r8169/tx_rx_stress_draft.md` §3。
 *
 * 为什么单独一条命令而不是继续用 `dump mem`
 * ------------------------------------------
 *   fullmem_dump 同时压 TX / RX / SpDB 协议，失败无法归因；TX 单压只回答
 *   「提交 → 门铃 → ISR 回收 → 唤醒」这条链。压测照 e1000e burst 的骨架：
 *   · 后台 kthread，命令立即返回（顺序脚本引擎才有东西可等）；
 *   · 分块现场取 `tx_free_slots()`，只等块尾一张 cookie；
 *   · 每帧独立物理地址 + 偏移 14..17 大端 seq，丢帧可归因；
 *   · 有界进度 + 固定字段汇总行。
 *
 * 与 kshell 的关系
 * ---------------
 *   · `tx_burst_launch()` 只 spawn，不等待；
 *   · `tx_burst_register_job()` 在命令注册期调用一次，把 pending/result
 *     交给 `kshell_v2_job_register`，顺序脚本前端每行前自动等它；
 *   · `tx_burst_current()` 是只读快照，`r8169 tx job` 用。
 *
 * 生命周期：作业正在跑时 `offline` 必须拒绝（环被它踩在脚下）。
 */
#include <stdint.h>

#include "abi/src_loc.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"

namespace r8169 {
namespace kernel {

/// 单条 burst 的合法帧长（不含 FCS）：60 = 最小以太帧，9014 = 9000 MTU。
constexpr uint32_t kTxBurstMinLen = 60;
constexpr uint32_t kTxBurstMaxLen =
    9000u + 14u;   // 与 r8169::rxprobe::kJumboWire 同口径，不引 RX 头

/// 单条命令的帧数上限。总量靠脚本多行拼，不与环容量绑定。
constexpr uint32_t kTxBurstMaxN = 65535;

struct tx_burst_params {
    uint32_t len = 0;
    uint32_t n = 0;
    bool     merge = true;      ///< true = 整块一次门铃（默认）
    uint8_t  dst_mac[6] = {};   ///< 默认广播由命令层填
};

enum class tx_burst_state : uint32_t {
    idle    = 0,
    pending = 1,
    done    = 2,
    failed  = 3,
};

/// 只读快照（命令层打印用；作业线程是唯一写者）。
struct tx_burst_snapshot {
    tx_burst_state state = tx_burst_state::idle;
    uint32_t id = 0;
    uint32_t len = 0;
    uint32_t n = 0;
    uint32_t done = 0;
    uint32_t blocks = 0;
    uint8_t  merge = 0;
    uint8_t  dst_mac[6] = {};
    uint64_t rc = 0;             ///< 0 = 成功；非 0 = 失败点（loc_code_t）
    uint64_t elapsed_us = 0;
    uint64_t launched_us = 0;
};

/**
 * 起一轮 TX burst。命令上下文调用，**立即返回**。
 *
 * 前置：`online` 完全体就绪（TX ready + MSI-X armed）。
 * 若上一轮作业的 kthread 还没被收尸，先做有界等待；仍不退出则失败返回。
 *
 * @return 0 = 已 spawn；非 0 = 参数/状态错误，失败点已打日志。
 */
loc_code_t tx_burst_launch(platform& plat, const tx_burst_params& params);

/// 作业是否在跑（只读 `phase == pending`，非阻塞）。
bool tx_burst_pending();

/// 已结束但 kthread 还没收尸（pending 为 false 时仍可能为 true）。
bool tx_burst_thread_alive();

/// 收尸上一轮 kthread（有界等待 + release）。未启动/已收尸返回 0。
loc_code_t tx_burst_reap(platform& plat);

/// 0 = 成功；非 0 = 失败（仅在 `!pending` 时有意义）。
int tx_burst_result();

/// 只读快照。
tx_burst_snapshot tx_burst_current();

/// 把本作业登记进 kshell 作业表（`register_r8169_kshell_v2_commands` 调一次）。
void tx_burst_register_job();

}  // namespace kernel
}  // namespace r8169
