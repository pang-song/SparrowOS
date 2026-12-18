#pragma once
/**
 * init_time.h — init.elf 世界的墙钟（宏观 POSIX 秒 + 秒内纳秒）
 *
 * 定位：init.elf 世界**唯一**的墙钟，两个消费者共用同一份：
 *   · fullmemdump 的 `fmd_time_fn`（转储 note 的起止时间）；
 *   · RavenFS 平台的 `rfs::platform_time_now`（inode 的 mtime/ctime/atime）。
 * 与 kernel.elf 的
 * `ktime` 同构（RTC 锚定 + TSC 外推），但独立成 init 模块：kernel 的
 * `time.cpp` / `tsc.cpp` / `rtc.cpp` 只链进 kernel.elf，init.elf 不引它们，
 * 也不引 ktime 的 GS 槽位/HPET 定时器那整套。
 *
 * 环境探测决定 TSC 命运（与 kernel `tsc_regist()` 同一判据，**但缺能力只降级、
 * 绝不 panic**——init 是启动路径，停在这里等于整机白跑）：
 *   TCG        → TSC 不可信，亚秒精度改用 init 自己的 HPET（hpet_early）
 *   KVM / BARE → 先看 CPUID.80000007H:EDX[8]（invariant TSC，决定"速率恒定"
 *                这条语义是否成立）；能校准才用，否则退回 HPET：
 *                频率取 CPUID 0x15，没有则 HPET 校准；都失败 → 只有 RTC 秒
 *
 * 为什么必须查 invariant 位：TSC 到处都有，但"读数可当时间用"靠的是
 * EDX[8] 承诺的恒速。没有它，P-state 一变时间轴就弯，ns 级数字只是看着精细。
 * 该位缺失时本模块仍会给出频率（供"尽力而为"的用途），但 `trusted()` 为假，
 * 测量类消费者（rowhammer / r8169）必须据此拒绝出结论。
 *
 * 一次 `init_time_now()` 返回一个相干瞬间（同一平台时钟、同一调用），
 * 调用方不需要也不允许自己拼秒和纳秒。
 */
#include <stdint.h>
#include "util/wall_clock.h"   // wall_clock_point_t（秒 + 纳秒，跨子系统同源）

/**
 * 取当前时间点（懒初始化：首次调用完成环境探测 + RTC 锚定）。
 * 无墙钟（RTC 读失败）时 posix_s = 0；亚秒源不可用时 nanoseconds = 0。
 */
void init_time_now(wall_clock_point_t* out);

/* ────────────────────────────────────────────────────────────────
 * TSC 能力与标定（"tsc-invariant 驱动"的 init 侧）
 *
 * 与 kernel `tsc_regist()` 读同一组 CPUID 位，差别只有一条：kernel 缺能力
 * 就 panic（调度器没有时基没法活），init 缺能力只降级并如实记账。
 * ──────────────────────────────────────────────────────────────── */

/// 一次探测的结果快照（POD，打日志/落资产时整份带走）。
struct init_tsc_caps {
    uint8_t     env;           ///< 0=bare 1=KVM 2=TCG（与 exec_env_detect 同序）
    bool        invariant;     ///< CPUID.80000007H:EDX[8]：TSC 恒速（可当时间用）
    bool        tsc_deadline;  ///< CPUID.1H:ECX[24]：TSC-deadline 定时器（本世界未用）
    bool        usable;        ///< 非 TCG + invariant + 已标定 → 才能当时间用
    uint64_t    fs_per_tick;   ///< 实测标定（每 tick 飞秒）；usable=false 时仅供参考
    uint64_t    hz;            ///< TSC 频率（Hz，取整前）；0 = 未知
    const char* source;        ///< "cpuid15" / "hpet_cal" / "none"
};

/**
 * 探测 TSC 能力 + 标定，**幂等**；首次调用打一行 `[tsc] ...` 自述横幅
 * （env / invariant / deadline / 频率源 / fs_per_tick）。成功与否都不改变
 * 启动流程。
 *
 * 调用时机：HPET 之后（`init_hpet_early` 之后）—— 校准兜底要用它。
 * 早于 HPET 调用会把"HPET 不可用"钉死（锚定只做一次）。
 */
const init_tsc_caps& init_tsc_probe();

/**
 * TSC 能否当时间用：非 TCG + invariant + 已标定。
 * 测量类消费者（rowhammer / r8169 的采样循环）拿不到 trusted 时必须拒绝出结论，
 * 而不是"有个 ns 数字就往上写"。
 */
bool init_tsc_trusted();

/**
 * 当前处理器的 x2APIC ID（写进 dump note 的 executor_x2apic_id）。
 * x2APIC 已启用（IA32_APIC_BASE[10]）读 MSR 0x802；否则退 CPUID.1.EBX[31:24]。
 * 不碰 LAPIC MMIO——init 窗口只覆盖 DRAM，读未映射的 MMIO 会 #PF。
 */
uint32_t init_time_x2apic_id();

/* ────────────────────────────────────────────────────────────────
 * 原始 TSC 口径（高性能测量的唯一时基）
 *
 * 为什么导出：行锤一类的测量要连**原始 tick**一起落盘，宿主侧拿同一常量重演
 * 换算。只落一份"我算好的 ns"等于把换算过程藏进二进制，事后无法复核。
 *
 * 纪律：这三个接口不新建时基，全部复用本模块已有的那一份校准（CPUID 0x15
 * 优先、HPET 校准兜底；TCG 下 TSC 不可用 → fs_per_tick 返回 0）。谁都不许
 * 在别的模块里再写一次 rdtsc 校准。
 * ──────────────────────────────────────────────────────────────── */

/**
 * 原始 TSC 读数（不锚定、不换算）。可在任何时刻调用。
 * 定序：`lfence; rdtsc` + memory clobber —— 裸 rdtsc 会被编译器或 CPU 挪到
 * 被测的 MMIO 读之前，测量时间戳就成了假的（范式见
 * dev_tools/dram-probe/dram_probe.c:81/89）。开销是每条 lfence，可忽略。
 */
uint64_t init_tsc_now();

/**
 * 每 tick 多少飞秒（= 1e15 / TSC_Hz）；0 = 本环境 TSC 不可用（TCG，或
 * 既无 CPUID 0x15 又无 HPET 可校准）。
 * 会触发首次探测（幂等），所以**必须在 HPET 起来之后**调用。
 */
uint64_t init_tsc_fs_per_tick();

/**
 * ticks → 纳秒，用的就是 init_time_now 内部那一份换算（两段式，避免
 * __uint128_t 除法拖 __udivti3）。fs_per_tick==0 时返回 0。
 */
uint64_t init_tsc_to_ns(uint64_t ticks);
