#pragma once
#include "abi/boot_salt.h"

/**
 * boot_salt — init.elf 侧启动盐（生产端）
 *
 * 时点：Phase 1a，SMBIOS 事实冻结之后（smbios_facts_publish 末尾）。
 *   RTC（init_time_now）、TSC（init_tsc_now）、HPET 微秒（now_ts_us）与
 *   SMBIOS 机器身份此刻都已可用。
 *
 * 冻结语义：本 boot 只生成一次；同一 boot 内 init 日志、kernel 日志、
 *   panic 转储全部使用同一个 text，绝不各自再算。
 */

struct platform_facts_t;

/**
 * 生成并冻结本 boot 的盐，登记为资产 `boot_salt blob 0x30`。
 * 幂等：重复调用直接返回。
 *
 * @param facts SMBIOS 平台事实（可为 null → 机器身份字段按全零参与；
 *              盐仍会生成，只是退化为纯时间熵）
 */
void boot_salt_publish(const platform_facts_t* facts);

/// 已冻结的盐；未 publish 过返回 nullptr。
const boot_salt_t* boot_salt_current();
