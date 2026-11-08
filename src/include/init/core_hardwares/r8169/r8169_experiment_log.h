#pragma once
/**
 * r8169_experiment_log.h — 实验读数的落盘口径（W-E1 / W-E2 的实现）
 *
 * 为什么单独一个头（而不是散在实验的 cpp 里）：
 *   行为空白清单 §1.1 写死了一条判废纪律 —— 时基不可用时**拒绝出结论**，
 *   日志必须写"时基不可用，本实验不出结论"，不得把 0 当测量值。这条纪律
 *   一旦让每个实验各写一遍，第三个实验就会漏；所以收敛成两个 inline 入口，
 *   实验只负责"量"，渲染口径只有一份。
 *
 * 两个入口：
 *   log_timebase_banner() —— 每个实验开头打一行时基体检（W-E1）；
 *   log_ns_reading()      —— 单个数字的落盘，invalid → n/a + 判废（W-E2）。
 *
 * 边界：
 *   · 只依赖 `r8169::platform`（时间 + 日志）与零依赖的 `util/ns_timer.h`，
 *     不引 printk / 分配器 / 全局对象；
 *   · 横幅每实验一行，不随样本数增长（§1.4 日志预算）。
 */
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"
#include "util/ns_timer.h"

namespace r8169 {

/**
 * 时基横幅。降级时用 warn 级并把话说明白：
 * HPET 不可用 → `now_us()` 是假时钟、`delay_us()` 是忙等假循环，
 * 这一轮的任何延迟读数只能当"超时兜底是否触发"用，不得当测量值。
 */
inline void log_timebase_banner(platform& p, const char* scope)
{
    const timebase_health h = p.timebase();
    const char* tsc = h.tsc_calibrated ? "calibrated" : "unavailable";
    if (h.degraded()) {
        p.log(log_level::warn,
              "%s: timebase=%s tsc=%s (degraded: delay readings are "
              "timeout-only, never measurements)",
              scope, timebase_source_name(h.source), tsc);
        return;
    }
    p.log(log_level::info, "%s: timebase=%s tsc=%s",
          scope, timebase_source_name(h.source), tsc);
}

/**
 * 落一个 ns 读数。
 *
 * `timing::ns_timer::invalid`（未 start / 标定不可用 / 计数器回退）一律渲染成
 * `n/a` 并追加判废说明 —— TCG 下 `fs_per_tick()==0`，若原样打印就会变成
 * "dt_ns=0"，那是伪造的测量值。判据（W-E2）：日志里不得出现 `...=0 ns`
 * 形态的实验读数。
 */
inline void log_ns_reading(platform& p, const char* scope, const char* key,
                           uint64_t ns)
{
    if (ns == timing::ns_timer::invalid) {
        p.log(log_level::warn,
              "%s: %s=n/a (timebase unusable, this experiment yields no "
              "verdict)",
              scope, key);
        return;
    }
    p.log(log_level::info, "%s: %s=%lu ns", scope, key,
          static_cast<unsigned long>(ns));
}

} // namespace r8169
