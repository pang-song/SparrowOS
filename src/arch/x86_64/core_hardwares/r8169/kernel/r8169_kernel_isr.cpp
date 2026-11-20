/**
 * r8169_kernel_isr.cpp — 唯一中断向量的处理体（M2a：先 TX，后 RX）
 *
 * 形状照 NVMe 的 CQ 完成路径：锁内翻谓词 → 出锁 pop/flush。差别只在
 * "完成记录"的来源：NVMe 每个完成带一条 CQE 自带 CID；r8169 没有逐槽
 * 完成记录，一个 TxOK 可能覆盖多条完成，所以 TX 段**无条件扫**
 * `dirty..cur`，不能"一个中断处理一个槽"。
 *
 * 本文件只碰静态存储：
 *   · 控制器 → `online_controller()`（静态 placement-new 的对象）；
 *   · TX 环/entry → `tx_reap_isr()`（BSS）；
 *   · RX 门铃 → `rx_doorbell_ring()`（BSS 里的 seq + waitq）；
 *   · 计数 → 本文件的 `g_isr`。
 * 一个堆指针都不解引用 —— 画板可能已经被 `board_destroy()` 释放。
 */

#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_isr.h"

#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_online.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_rx.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_tx.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_controller.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_regs.h"
#include "ktime.h"                      /* get_microsecond_stamp：ISR 墙钟计时 */

namespace R = r8169::regs;
namespace D = r8169::defs;

namespace r8169 {
namespace kernel {

namespace {

isr_stats g_isr{};

}  // namespace

/// ISR 本体。拆出来只为让 `r8169_isr` 能在入口/出口各取一次时间戳，
/// 而不用在每个提前返回点都补一遍记账。
static uint64_t isr_body(interrupt_token_t*)
{
    controller* ctl = online_controller();
    if (ctl == nullptr) {
        // 拆除竞态：向量理论上在 msix_down 里已释放，走到这里说明有人没按序。
        // 不 panic（ISR 里 panic 会把整机带走），记账让命令层暴露。
        __atomic_add_fetch(&g_isr.no_ctl, 1ull, __ATOMIC_RELAXED);
        return 0;
    }

    const uint16_t st = ctl->r16(R::IntrStatus);
    __atomic_store_n(&g_isr.last_status, st, __ATOMIC_RELAXED);
    if (st == 0)
        return 0;

    uint16_t ack = 0;

    // ── ① TX 完成：**无条件**扫 dirty..cur ───────────────────────
    //    TxOK 是 W1C 单 bit：不能"只在 TxOK 置位时才扫"。一次边沿丢失
    //    （或同一次中断被 RX/别的源先 ack 掉）就会有一批完成没人唤醒。
    //    环空时这段只是几次比较，代价可忽略。
    tx_reap_isr();
    if ((st & kTxIntrMask) != 0) {
        __atomic_add_fetch(&g_isr.tx, 1ull, __ATOMIC_RELAXED);
        if ((st & D::TxErr) != 0)
            __atomic_add_fetch(&g_isr.tx_err, 1ull, __ATOMIC_RELAXED);
        ack |= static_cast<uint16_t>(st & kTxIntrMask);
    }

    // ── ② RX：只敲门铃，环仍归 rx_worker ─────────────────────
    const uint16_t rx = static_cast<uint16_t>(st & kRxIntrMask);
    if (rx != 0) {
        __atomic_add_fetch(&g_isr.rx, 1ull, __ATOMIC_RELAXED);
        rx_doorbell_ring();
        ack |= rx;
    }

    if ((st & D::LinkChg) != 0) {
        __atomic_add_fetch(&g_isr.link, 1ull, __ATOMIC_RELAXED);
        ack |= static_cast<uint16_t>(D::LinkChg);
    }

    if (ack == 0) {
        // 没有可处理位：只可能是掩码纪律漏了（或者位定义对不上）。
        __atomic_add_fetch(&g_isr.stray, 1ull, __ATOMIC_RELAXED);
        return TOKEN_FLAG_MASK_TOKEN_SCHEDULE;
    }

    const uint16_t unhandled = static_cast<uint16_t>(st & ~ack);
    if (unhandled != 0)
        __atomic_add_fetch(&g_isr.other, 1ull, __ATOMIC_RELAXED);

    // W1C：只回写处理过的位。没处理的位留着，下一轮还能在 last_status 里看到。
    ctl->w16(R::IntrStatus, ack);
    __atomic_add_fetch(&g_isr.irqs, 1ull, __ATOMIC_RELAXED);

    return TOKEN_FLAG_MASK_TOKEN_SCHEDULE;
}

/**
 * ISR 计时包装。
 *
 * 为什么要它（2026-11-21）：`memdump_1.5k_merge_r4` 上把「一批 64 帧只睡
 * 一次」改完（`send_burst` 倒序等）之后，吞吐**一点没变**（3,300 fps），
 * 而 9 KB 帧能跑到 11,171 fps。所以"每帧一次任务唤醒"不是瓶颈 —— 剩下的
 * 候选里最值得先量的是**中断处理体本身的墙钟时长**：
 *   · 若 `us_total / us_entries` ≈ 300 µs，那 3,300 次/秒就把一个核吃满，
 *     一切"再优化提交/等待"都是白费，方向要改成"让 ISR 变短"；
 *   · 若只有几微秒，中断就无罪，方向回到提交/等待/checkpoint 往返。
 *
 * 计时用 rdtsc 派生的微秒时钟（与 MMIO 轮询同一套），两次调用
 * 远小于被测对象本身，不会把结论测歪。
 */
uint64_t r8169_isr(interrupt_token_t* token)
{
    const uint64_t t0 = ktime::get_microsecond_stamp();
    const uint64_t ret = isr_body(token);
    const uint64_t dt = ktime::get_microsecond_stamp() - t0;

    __atomic_add_fetch(&g_isr.us_total, dt, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_isr.us_entries, 1ull, __ATOMIC_RELAXED);
    uint64_t cur = __atomic_load_n(&g_isr.us_max, __ATOMIC_RELAXED);
    while (dt > cur &&
           !__atomic_compare_exchange_n(&g_isr.us_max, &cur, dt, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
    return ret;
}

const isr_stats& isr_current()
{
    return g_isr;
}

void isr_reset()
{
    g_isr = isr_stats{};
}

}  // namespace kernel
}  // namespace r8169
