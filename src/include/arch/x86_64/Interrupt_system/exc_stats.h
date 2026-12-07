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
 * 分配：GCC 静态数组，落 kernel.elf 的 .bss（不占文件体积、无构造函数）。
 * 写入：只在异常入口（本核）写，per-CPU 无锁；读侧（kshell excstat）
 *       允许看到 64 位字段的半更新快照 —— 诊断用，不做事务语义。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

#include "arch/x86_64/abi/base.h"   // MAX_PROCESSORS_COUNT

namespace excstats {

/* 架构异常向量：0..31（IDT 固定区）。32 以上属于软中断/IPI/外部中断，
 * 不计入「硬件异常」口径。 */
inline constexpr uint32_t VECTOR_COUNT = 32;

struct cpu_stats_t {
    uint64_t count[VECTOR_COUNT];       // 进入该向量的次数（任意 CPL）
    uint64_t user_count[VECTOR_COUNT];  // 其中 CS.RPL == 3
    uint64_t user_kills;                // 用户态异常触发斩杀的总次数

    // 最近一次用户态斩杀（写者 = 发生核；读者 = 任意核）
    uint64_t last_tid;                  // task*（内核 VA）
    uint64_t last_vector;               // 向量号
    uint64_t last_errcode;              // 硬件错误码（无错误码向量为 0）
    uint64_t last_rip;                  // 故障指令 RIP
    uint64_t last_cr2;                  // #PF 的 CR2；其余为 0
};

/* kernel.elf 内分配：per-CPU 槽，索引 = fast_get_processor_id()。 */
extern cpu_stats_t g_cpu[MAX_PROCESSORS_COUNT];

/* 异常入口调用：vec 必须 < VECTOR_COUNT（越界静默丢弃，不 panic）。 */
void count(uint8_t vec, bool from_user);

/* 用户态异常斩杀：写 last_* 现场并自增 user_kills。 */
void record_user_kill(uint64_t tid, uint8_t vec, uint64_t errcode,
                      uint64_t rip, uint64_t cr2);

/* 向量号 → 短名（excstat 打印用；未知返回 "?"）。 */
const char* vector_name(uint8_t vec);

/* 清零全部 CPU 的计数（诊断用；并发异常可能丢一两条，可接受）。 */
void reset();

}  // namespace excstats
