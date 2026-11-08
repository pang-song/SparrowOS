#pragma once
/**
 * r8169_rmon.h — RMON 硬件计数器快照（W-W1 的共享基建）
 *
 * 为什么单独抽出来
 * ----------------
 * `CounterAddr` 的 dump 是一条**协议**，不是一次读内存：写高 32 位 → 读一个
 * 寄存器做 PCI commit → 写低 32 位 → 再写低 32 位并把 `CounterDump`(BIT3)
 * 置起 → 轮询 `CounterReset|CounterDump` 两位自清。它还带两个已知的坑：
 *
 *   · 部分芯片在 `CmdRxEnb=0` 时不肯 dump（Linux 注释原话），需要受控回退；
 *   · 采样窗口的时序（先 dump 确认、再读那块 DMA）必须显式加内存屏障。
 *
 * 这套东西第一版写在 `r8169_tx_timeline.cpp` 里。W-W3 要做"我们发了 N /
 * 设备记了 M / 对端收了 K"的三方对账，必须用**同一份**计数代码 —— 否则
 * 两处 dump 逻辑各自漂移时，"M"到底代表什么就说不清了（同 Q7 的教训：
 * 顺序/协议抄第二份就是第二个漂移点）。
 *
 * 本模块只做三件事：dump、把块解析成结构、把结构打一行。**不含任何策略**
 * （要不要重试、要不要临时开 RxEnb 由调用方决定）。
 *
 * 计数器布局来源：linux-7.2.10 `drivers/net/ethernet/realtek/r8169_main.c`
 * 的 `struct rtl8169_counters`（8168 段；8125 新增字段在 0x40 之后，本芯片
 * 不消费）。
 */
#include "arch/x86_64/core_hardwares/r8169/r8169_controller.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"

namespace r8169 {

/// 一帧都不发也要能读到的几个字段（其余字段留在 DMA 块里，按需再加）。
struct rmon_snapshot {
    uint64_t tx_packets = 0;     ///< 0x00 u64
    uint64_t rx_packets = 0;     ///< 0x08 u64
    uint64_t tx_errors = 0;      ///< 0x10 u64
    uint32_t rx_errors = 0;      ///< 0x18 u32
    uint16_t rx_missed = 0;      ///< 0x1c u16
    uint16_t align_errors = 0;   ///< 0x1e u16
    uint16_t tx_aborted = 0;     ///< 0x3c u16
    uint16_t tx_underrun = 0;    ///< 0x3e u16
};

/// 从一块（dump 过的）DMA 页解析出快照。调用方必须先确认 dump 已完成。
rmon_snapshot rmon_read(const volatile uint8_t* base);

/**
 * 触发一次 tally dump 并等它自清。
 *
 * @param who 日志前缀（如 "tx_timeline"），最终形如 "tx_timeline.rmon: ..."
 * @param tag 本次 dump 的名字（"before" / "after" / ...），只用于日志与诊断
 * @return true = dump 完成（`CounterAddrLow & 0x9` 已清零），块内容可信
 */
bool rmon_dump(platform& host, controller& ctl, const dma_buffer& block,
               const char* who, const char* tag);

/// 把快照打一行（只打与 TX 判据相关的项，RX 侧留少量上下文）。
void rmon_log(platform& host, const char* who, const char* tag,
              const rmon_snapshot& s);

} // namespace r8169
