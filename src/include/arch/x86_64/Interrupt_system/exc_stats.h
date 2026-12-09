#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * arch/x86_64/Interrupt_system/exc_stats.h — 每 CPU 硬件异常计数
 *
 * 目的（v0.0.0.2）：
 *   · 给每个处理器、每个 IDT 架构异常向量（0..31）记一个发生次数，
 *     再单独记「其中来自 ring3」的次数 —— 用计数器变化实证用户态异常
 *     确实发生过，而不是只看一条日志；
 *   · 同时保留「最近一次用户态异常斩杀」的现场（tid / vec / errcode /
 *     rip / cr2），让「哪个线程因为什么异常被终止」有可查的落点。
 *
 * 存储：计数槽已溶解进每核 gs_complex_t::exc_stats（见 GS_complex.h），
 *       不再有独立的全局数组。写入只在异常入口（本核）写，per-CPU 无锁；
 *       读侧（kshell excstat）允许看到 64 位字段的半更新快照 —— 诊断用，
 *       不做事务语义。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

namespace excstats {

/* 架构异常向量：0..31（IDT 固定区）。32 以上属于软中断/IPI/外部中断，
 * 不计入「硬件异常」口径（硬件中断递送见 gs_complex_t::out_interrupt_count）。 */
inline constexpr uint32_t VECTOR_COUNT = 32;

/* 异常入口调用：vec 必须 < VECTOR_COUNT（越界静默丢弃，不 panic）。 */
void count(uint8_t vec, bool from_user);

/* 用户态异常斩杀：写 last_* 现场并自增 user_kills。 */
void record_user_kill(uint64_t tid, uint8_t vec, uint64_t errcode,
                      uint64_t rip, uint64_t cr2);

/* 向量号 → 短名（excstat 打印用；未知返回 "?"）。 */
const char* vector_name(uint8_t vec);

/* 清零全部 CPU 的异常计数（诊断用；并发异常可能丢一两条，可接受）。
 * 只清 gs_complex_t::exc_stats，不碰硬件中断计数 out_interrupt_count。 */
void reset();

}  // namespace excstats
