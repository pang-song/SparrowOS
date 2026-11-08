#pragma once

// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本头只允许 kernel 专有层使用；共享核心 include 它会直接编译失败。
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel-only header included outside kernel layer"
#endif
/**
 * r8169_board.h — 驱动与 kshell 之间的共享画板（堆对象 + 静态指针）
 *
 * 为什么是堆，不是整块静态 BSS（设计方 2026-11-08 拍板）
 * --------------------------------------------------
 *   1. **跨轮不残留**：上一轮崩在 `phase=running`，下一轮不复位就会把旧状态
 *      当新状态读。堆对象天然零初始化，这个问题自动消失 —— 不依赖"记得调
 *      board_reset()"这种人工纪律。
 *   2. **事后仍可寻址**：ELF 里 `g_board` 是固定符号；vmcore 读到指针值再
 *      解引用即可。整块放 BSS 只是少一次解引用，不带来额外能力。
 *   3. **大小可调**：日志环容量将来要跟 L0/L1/L2 级别与压测时长挂钩，
 *      不必在编译期钉死。
 *
 * 代价与纪律
 * ---------
 *   · `kpoolmemmgr::kalloc` 要拿 HCB 锁 ⇒ **ISR 里绝不能分配或触碰本对象**。
 *     M1 的 ISR 只做门铃，只碰 BSS 里的谓词/计数，不碰画板。
 *   · `board_destroy()` 之后 `g_board` 必须为 nullptr —— 指针为空是"没有画板"
 *     的唯一判据，避免"free 完还在读"的 UAF。
 *   · 分配发生在**碰设备之前**；失败就 fail-fast，不留半套状态。
 *
 * 谁写谁读
 * -------
 *   · `phase / stop / fatal`：kshell 写 → 线程读；`fatal` 反向。
 *   · `worker_*`：worker 单写，kshell 只读 —— 单写者，不需要锁。
 *   · 日志环：多个 worker 都可能写 ⇒ `log_lock` 保护，锁内只 memcpy。
 *   · RX 门铃（worker 唤醒）**已搬出画板**，见 `r8169_kernel_rx.h`：
 *     M1b 起敲铃的是 ISR，而画板在 `board_destroy()` 之后可能已经释放，
 *     ISR 解引用堆指针就是 UAF。门铃必须落在静态存储里。
 */
#include <stdint.h>

#include "util/lock.h"
#include "util/locked_list.h"
#include "util/spdb_memdump.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_l2.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_rx_sub.h"

class task;

namespace r8169 {
namespace kernel {

/// 日志环容量（行数）与单行正文上限。
/// 64 × 152 ≈ 9.5 KiB —— 够放一轮测试的全部 L0 摘要，又不至于把堆压出大块。
constexpr uint32_t kBoardLogCapacity = 64;
constexpr uint32_t kBoardLineBytes   = 152;
constexpr uint32_t kBoardLineStride  = 160;   ///< 实际槽宽（16 B 对齐，便于取值）

enum class board_phase : uint64_t {
    idle     = 0,
    running  = 1,
    stopping = 2,
    done     = 3,
    failed   = 4,
};

struct board_line {
    uint64_t ktime_us = 0;   ///< **采样瞬间**的时刻（搬运时补 = 伪造）
    uint16_t len = 0;
    char     text[kBoardLineBytes] = {};
};

struct r8169_board {
    // ── 状态字 ────────────────────────────────────────────
    volatile uint64_t phase = 0;      ///< board_phase
    volatile uint64_t stop = 0;       ///< 非 0 ⇒ 线程应退出
    volatile uint64_t fatal = 0;      ///< 非 0 ⇒ 有线程报不可继续

    // ── worker 观测槽（单写者）────────────────────────────
    volatile uint64_t worker_tid = 0;
    volatile uint64_t worker_cpu = 0;      ///< 仅观测：调度器不支持绑核
    volatile uint64_t worker_rounds = 0;
    volatile uint64_t worker_frames = 0;
    volatile uint64_t worker_hb_us = 0;

    // ── 日志环 ────────────────────────────────────────────
    spinlock_cpp_t    log_lock;
    volatile uint64_t log_head = 0;
    volatile uint64_t log_tail = 0;
    volatile uint64_t log_dropped = 0;
    board_line        lines[kBoardLogCapacity];

    // ── L2 事件环（M1a：worker 单写，订阅者各持 cursor）────
    rx_l2_ring l2;

    // ── 四个 RX 订阅者（M1a）──────────────────────────────
    volatile uint64_t sub_stop = 0;      ///< 非 0 ⇒ 订阅者退出
    volatile uint32_t sub_started = 0;   ///< 已 spawn 的位图（诊断用）
    rx_sub_state      subs[kRxSubCount];
    rx_text_ring      rx_text[kRxSubCount];

    // ── 全量内存转储（M2c）────────────────────────────────
    // dump 线程是唯一写者；kshell 只读。相位/序号/字节数都在这里，
    // 命令层**不设超时、不做失败判定**——进度不涨就是进度不涨，由人判断。
    spdb_md_progress  dump;
    volatile uint64_t dump_stop = 0;     ///< 非 0 ⇒ dump 线程尽快退出
    volatile uint64_t dump_tid = 0;      ///< 0 = 没有线程；INVALID_TID 语义见 dump_active()
    uint8_t           dump_dst_mac[6] = {};
    uint32_t          dump_burst = 0;
};

/**
 * 建立画板（堆分配 + 零初始化）。
 *
 * @return true = 成功，`board()` 之后可用；false = 已经存在或分配失败。
 *         两种情况都不改现有画板（已存在时原样保留）。
 */
bool board_create();

/// 释放画板并把 `board()` 置 nullptr；未建立时是 no-op（幂等）。
void board_destroy();

/// 当前画板；nullptr = 没有。
r8169_board* board();

/// 生产一行日志：`text` 拷进环，满了丢**新**的一行并计数（不覆盖旧行）。
/// `ktime_us` 由调用方在采样瞬间取好传进来，本函数不补时间戳。
void board_log_at(uint64_t ktime_us, const char* text, uint32_t len);

/// 消费一行：返回 false = 环里暂时没有新行。
bool board_pop(board_line* out);

/// 堆用量快照（给命令层证明"建/拆一轮不泄漏"用）。
struct board_heap_usage {
    uint64_t used_bytes = 0;
    uint64_t stat_alloc = 0;
    uint64_t stat_free = 0;
};
board_heap_usage heap_usage();

}  // namespace kernel
}  // namespace r8169
