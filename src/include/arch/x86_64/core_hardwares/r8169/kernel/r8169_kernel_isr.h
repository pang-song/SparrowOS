#pragma once

// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本头只允许 kernel 专有层使用；共享核心 include 它会直接编译失败。
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel-only header included outside kernel layer"
#endif
/**
 * r8169_kernel_isr.h — 唯一中断向量的处理体（M2a：先 TX，后 RX）
 *
 * 两个事件源共用这一条向量：TX 完成与 RX 到达。TX 段无条件扫
 * `dirty..cur`；RX 段只敲门铃。顺序先 TX 后 RX（短活在前，且 RX 的
 * 门铃可能引起一次调度）。
 *
 * 为什么 ISR 里只做门铃、不做收包
 * -----------------------------
 *   收包会 `rx_ring::poll`（拷贝 + 归还描述符）并发布 L2，属于线程活；
 *   ISR 里不睡眠、不分配。RX 环的唯一所有者仍是 `rx_worker`，ISR 只
 *   `rx_doorbell_ring()`。
 *
 * 为什么先 TX 后 RX
 * ----------------
 *   TX 完成释放 entry、唤醒提交者，是一等公民；RX 会唤醒 worker（可能引起
 *   一次调度）。先做短活、后做长活，中断尾巴更短。
 *
 * 中断状态纪律
 * -----------
 *   · `IntrStatus` 是 W1C：读一次，处理完只回写**真正处理过**的位；
 *   · RX 位不掩（第一版）：`RxOK` 是 W1C 边沿，worker 每次 drain 整条环，
 *     一帧一个边沿天然合并成一批；加掩码反而要引入 `IntrMask` 影子字，
 *     还得防 worker 回写时把 TX 位一起关掉；
 *   · 没处理过的位只计数（`other`），不回写。
 */
#include <stdint.h>

#include "arch/x86_64/Interrupt_system/Interrupt.h"   /* interrupt_token_t */
#include "arch/x86_64/core_hardwares/r8169/r8169_defs.h"

namespace r8169 {
namespace kernel {

/// 本跳放开的芯片侧中断位（`IntrMask`）。
constexpr uint16_t kRxIntrMask =
    static_cast<uint16_t>(defs::RxOK | defs::RxErr |
                          defs::RxOverflow | defs::RxFIFOOver);

/// TX 完成组（M2a）。`TxErr` 只用于计数与诊断，不单独拿它做完成判据
/// （完成判据是描述符 OWN 清，见 `r8169_kernel_tx.cpp`）。
constexpr uint16_t kTxIntrMask =
    static_cast<uint16_t>(defs::TxOK | defs::TxErr);

/// ISR 观测计数（单写者 = 该向量的 CPU；kshell 只读快照）。
struct isr_stats {
    volatile uint64_t irqs;        ///< 读到非零 IntrStatus 并处理过的次数
    volatile uint64_t rx;          ///< RX 位命中次数（= rx_doorbell_ring 次数）
    volatile uint64_t tx;          ///< TX 位命中次数（= 完成中断次数）
    volatile uint64_t tx_err;      ///< 其中 IntrStatus.TxErr 置位的次数
    volatile uint64_t link;        ///< LinkChg 次数（位没使能，正常恒 0）
    volatile uint64_t other;       ///< 读到但没处理的位（诊断用）
    volatile uint64_t stray;       ///< 进来了但没有一个可处理位
    volatile uint64_t no_ctl;      ///< 控制器已不在（拆除竞态，正常恒 0）
    volatile uint64_t us_total;    ///< **入口到出口**累计墙钟微秒（含空转返回）
    volatile uint64_t us_max;      ///< 单次最长墙钟微秒
    volatile uint64_t us_entries;  ///< 计过时的次数（= 进入 ISR 的次数）
    volatile uint16_t last_status; ///< 最近一次读到的 IntrStatus
};

/**
 * MSI-X 表项 handler（中断上下文）。
 *
 * 约束：不分配、不睡眠、不碰画板；只碰静态对象（控制器/门铃/计数）。
 * 返回 `TOKEN_FLAG_MASK_TOKEN_SCHEDULE`：唤醒路径可能改了可运行队列，
 * 让 demux 在返回路径做一次调度判定（与 NVMe 同一约定）。
 */
uint64_t r8169_isr(interrupt_token_t* token);

/// 只读快照（命令层打印用）。
const isr_stats& isr_current();

/// 清计数（新一轮测试开始前调）。
void isr_reset();

}  // namespace kernel
}  // namespace r8169
