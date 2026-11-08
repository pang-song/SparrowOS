#pragma once

// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本头只允许 kernel 专有层使用；共享核心 include 它会直接编译失败。
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel-only header included outside kernel layer"
#endif
/**
 * r8169_kernel_rx_sub.h — 四个固定 RX 订阅者（M1a）
 *
 * 设计方 2026-11-08 拍板：按 EtherType 各订阅一类，刚好四个：
 *   rx0 ipv4 0x0800 / rx1 ipv6 0x86DD / rx2 arp 0x0806 / rx3 spdb 0x88B5
 *
 * 每个订阅者只做四件事：
 *   1. 在 `l2.waitq` 上等 `wake_seq` 变化；
 *   2. 按自己的 cursor 批量读 L2 事件；
 *   3. 只保留 EtherType 匹配自己的那些（四类互斥，所以每帧只进一个文件）；
 *   4. 用 `vprintkv2` 在栈上格式化成一行文本，写进自己的定长环。
 *
 * 线程里**不分配、不加锁、不碰 FS、不打印**；落盘由 kshell 线程在
 * `sub stats` / `sub stop` 里做。等待/唤醒协议与 i8042 订阅者同构：
 * 谓词是 `wake_seq`，唤醒侧「bump wake_seq → 锁内 pop_all → 出锁 flush」。
 *
 * 为什么 stop 也用 `wake_seq` 而不是伪造一条数据事件：
 *   `published` 只有 worker 一个写者；stop 若去改它就会变成第二个写者，
 *   还会在数据序列里留下没有槽的洞。`wake_seq` 是独立的原子 +1，
 *   worker 与 stop 都能安全推进。
 */
#include <stdint.h>

#include "abi/src_loc.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_rx_text.h"
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_l2_codec.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"

namespace r8169 {
namespace kernel {

constexpr uint32_t kRxSubCount = kL2ClassCount;   ///< 固定四个

/// 四个订阅者的过滤器（顺序 = rx0..rx3，与文件名/统计一致）。
inline constexpr uint16_t kRxSubEtherTypes[kRxSubCount] = {
    kEtherTypeIPv4, kEtherTypeIPv6, kEtherTypeARP, kEtherTypeSpDB,
};

/// 单个订阅者的观测槽（单写者：该订阅者线程；kshell 只读）。
struct rx_sub_state {
    volatile uint64_t tid = 0;       ///< 0 = 未启动
    volatile uint32_t ready = 0;     ///< 已把 cursor 对齐到当前 published
    volatile uint32_t alive = 0;     ///< 线程仍在循环里
    volatile uint64_t start_seq = 0; ///< 启动时对齐到的 published（之前的事件被跳过）
    volatile uint64_t cursor = 0;    ///< 已经读到的 published 位置（= 消费进度）
    volatile uint64_t matched = 0;   ///< EtherType 命中的事件数
    volatile uint64_t logged = 0;    ///< 成功写进文本环的行数
    volatile uint64_t lost = 0;      ///< L2 环被套圈跳过的条数
    volatile uint64_t torn = 0;      ///< stamp 复读不一致/槽被覆盖的次数
    volatile uint64_t bad = 0;       ///< 事件自检失败（应恒 0）
    volatile uint64_t truncated = 0; ///< 单行格式化被截断的次数（应恒 0）
    volatile uint64_t last_seq = 0;  ///< 最近一条命中的 L2 seq
    volatile uint64_t last_n = 0;    ///< 最近一条命中的本类序号
    volatile uint64_t max_block_us = 0; ///< 单次 block_if_equal 最长耗时
    volatile uint64_t last_wake_us = 0; ///< 最近一次醒来的 ktime
};

/// 类名（"ipv4"...）；越界返回 "?"。
const char* rx_sub_name(uint32_t idx);

/**
 * 起四个订阅者。
 *
 * 前置：board 已建立、`rx_worker` 已启动、设备已 online。
 * 失败时自己回滚（已 spawn 的先叫停再收尸），不留孤儿线程。
 *
 * @return 0 = 四个都 ready；非 0 = SRC_LOC()，原因已打日志。
 */
loc_code_t rx_sub_start(platform& plat);

/**
 * 叫停四个订阅者并收尸。
 *
 * 顺序：`sub_stop=1` → `l2_wake_all`（bump wake_seq + pop/flush）→
 * 每个 tid 1 s 预算 `zombie_observe` → `release_kthread`。
 * 未启动时是 no-op（幂等）。
 *
 * @return 0 = 全部已停；非 0 = 有线程没退出，**tid 保留**，调用方不得释放
 *         画板/环（草案 §9.2 的“保留现场”口径）。
 */
loc_code_t rx_sub_stop(platform& plat);

/// 是否有订阅者还活着（tid != 0）。
bool rx_sub_active();

/// 还活着的订阅者数（0..4）。
uint32_t rx_sub_active_count();

/// 模块内故障位（board 丢失 / spawn 失败等）；0 = 正常。
uint32_t rx_sub_faults();

}  // namespace kernel
}  // namespace r8169
