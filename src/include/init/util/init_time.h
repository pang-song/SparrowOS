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
 * 环境探测决定 TSC 命运（照搬 kernel `tsc_regist()` 的判据）：
 *   TCG        → TSC 不可信，亚秒精度改用 init 自己的 HPET（hpet_early）
 *   KVM / BARE → CPUID 0x15 频率；没有则 HPET 校准；都失败 → 只有 RTC 秒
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
 * 原始 TSC 读数（不锚定、不换算）。可以在任何时刻调用，纯 rdtsc。
 */
uint64_t init_tsc_now();

/**
 * 每 tick 多少飞秒（= 1e15 / TSC_Hz）；0 = 本环境 TSC 不可信（TCG）。
 * 会触发首次锚定（幂等），所以**必须在 HPET 起来之后**调用：锚定只做一次，
 * 早于 init_hpet_early 调用会把"HPET 不可用"这个结论钉死。
 */
uint64_t init_tsc_fs_per_tick();

/**
 * ticks → 纳秒，用的就是 init_time_now 内部那一份换算（两段式，避免
 * __uint128_t 除法拖 __udivti3）。fs_per_tick==0 时返回 0。
 */
uint64_t init_tsc_to_ns(uint64_t ticks);
