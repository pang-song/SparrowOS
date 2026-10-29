#pragma once
/**
 * wall_clock.h — 墙钟时间点：宏观 POSIX 秒 + 秒内纳秒
 *
 * 定位：**一个**时间点定义，生产者与消费者都引这一份。
 *   · 生产者 = 各世界自己的时钟源（init.elf 的 `init_time_now`、kernel 的
 *     ktime / RTC、panic 的应急读法 …）；
 *   · 消费者 = fullmemdump 的 `fmd_time_fn`、RavenFS 平台的
 *     `rfs::platform_time_now`、以后任何要"秒 + 纳秒余数"的地方。
 * 不引这份就会重演"同一规格抄两遍然后悄悄分叉"——note 布局已经吃过一次亏，
 * 时间戳字段（inode 的 mtime/ctime/atime + *_ns_stamp）是同一个坑。
 *
 * 契约（所有生产者必须遵守）：
 *   · 一次取点调用返回**一个相干瞬间**：秒与纳秒来自同一平台时钟、同一次
 *     采样。实现内部允许"锚定 RTC + 单调源外推"，但不允许调用方自己拼
 *     两个来源的秒和纳秒。
 *   · `posix_s == 0` = 该世界没有墙钟（RTC 读失败 / 尚未锚定）。消费者按
 *     "时间未知"处理，不要当成 1970-01-01 的合法时间。
 *   · `nanoseconds == 0` = 亚秒源不可用（只有 RTC 秒级精度），不是"整秒"
 *     的承诺。
 *   · `nanoseconds ∈ [0, 1e9)`；越界即生产者 bug。
 *   · 纯值类型、可放栈上；调用方只读，不回写。
 *
 * 为什么不用 `time_t`：内核/init 世界没有 `<time.h>`，也不该为 8 字节整数
 * 拉一个宿主类型进 freestanding 构建；字段名里写死 POSIX 语义比类型名更硬。
 */
#include <stdint.h>

struct wall_clock_point_t {
    uint64_t posix_s;     ///< 宏观：POSIX epoch 秒（UTC）
    uint32_t nanoseconds; ///< 微观：秒内纳秒偏移 [0, 1e9)
};
