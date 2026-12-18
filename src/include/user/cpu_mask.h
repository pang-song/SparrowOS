#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * user/cpu_mask.h — 创建期 CPU 亲和掩码纯逻辑（宿主可测）
 *
 * 语义与调度器 task::affinity / scheduler_valid_cpu_mask 完全一致：
 *   · 位 i = 允许 CPU i；
 *   · 0     = 不限制（随波逐流；不继承 leader 掩码）；
 *   · 只有 [0, logical_processor_count) 位有意义，高位为 1 → -EINVAL。
 *
 * pick_cpu 只负责「选一个合法初始落点」，之后调度器按 affinity 硬约束
 * 运行；调用方保证 mask 已经通过 mask_valid（或为 0）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

namespace usys_aff {

/* 掩码合法性：不允许落在 valid_mask 之外的高位（0 永远合法）。 */
inline bool mask_valid(uint64_t mask, uint64_t valid_mask)
{
    return (mask & ~valid_mask) == 0;
}

/* 在掩码内选一个初始落点：
 *   · mask == 0        → 返回 cur_cpu（调用方按各自旧行为决定是否改用 0）；
 *   · cur_cpu 在掩码内 → 返回 cur_cpu；
 *   · 否则             → 返回掩码最低置位核（__builtin_ctzll）。
 * 防御：mask 非 0 但掩码有效位为空（创建期已拒绝）时返回 cur_cpu。 */
inline uint32_t pick_cpu(uint64_t mask, uint32_t cur_cpu, uint64_t valid_mask)
{
    if (mask == 0) return cur_cpu;
    const uint64_t m = mask & valid_mask;
    if (m == 0) return cur_cpu;
    if (cur_cpu < 64 && (m & (1ull << cur_cpu)) != 0) return cur_cpu;
    return (uint32_t)__builtin_ctzll(m);
}

/* kshell run 掩码落点：mask==0 保持当前核；非 0 同 pick_cpu。 */
inline uint32_t pick_run_cpu(uint64_t mask, uint32_t cur_cpu,
                             uint64_t valid_mask)
{
    return pick_cpu(mask, cur_cpu, valid_mask);
}

/* thread_spawn 掩码落点：mask==0 保持旧行为 CPU0；非 0 同 pick_cpu。 */
inline uint32_t pick_thread_launch_cpu(uint64_t mask, uint32_t cur_cpu,
                                       uint64_t valid_mask)
{
    if (mask == 0) return 0;
    return pick_cpu(mask, cur_cpu, valid_mask);
}

}  // namespace usys_aff
