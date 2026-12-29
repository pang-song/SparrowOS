#pragma once
#include "abi/base_types.h"
#include "abi/platform_facts.h"
#include "abi/boot_salt.h"

/* ═══════════════════════════════════════════════════════════════════════════
 * platform_facts — kernel.elf 侧的固件平台事实缓存（boot 期认领一次）
 *
 * 生产者：init.elf 在 Phase 1a 把 SMBIOS 解析成 24 条资产（见
 *         init/util/smbios_scan.h 与 abi/asset_names.h 的 machine_* / board_* /
 *         dram_* 段）。
 * 消费者：本模块。boot 期无条件执行一次，把 24 条资产拷进 kernel 自己的 .bss。
 *
 * 为什么还要拷一份：
 *   资产视图本身指向常驻包页（只读、无 deal），但 kernel 需要长期知道
 *   "这台机器是谁"。拷进 .bss 后消费方不必散落持有包内指针，也让内容在
 *   逻辑上完全脱离资产系统；asset_view 不再提供 deal/pending 生命周期。
 *
 * 纪律：
 *   · 无 gate、不看 boot_cfg：这是机器身份的事实记录，不是可选功能；
 *   · 打印走 init_printk（继承环），因此必须在其 bringup 之后调用；
 *   · 缺 SMBIOS 不 halt：只打一行说明，其余消费者查到全空即可。
 * ═══════════════════════════════════════════════════════════════════════════ */

struct platform_facts_cache_t {
    platform_facts_t facts;
    u64         smbios_version;   // (major<<16)|(minor<<8)|docrev
    u64         smbios_flags;     // SMBIOS_FLAG_*
    u8          ready;            // 1 = 已从资产表认领过
    u8          reserved[7];
};

/**
 * boot 期一次性：从资产表认领全部平台事实 → 缓存进 .bss → 逐条打印。
 * 幂等（ready 置位后直接返回）。
 */
void platform_facts_report();

/** 缓存只读视图；未 report 过时全零（ready = 0）。 */
const platform_facts_cache_t* platform_facts();

/**
 * 本次启动的冻结盐（init 生成，随同一批资产在 boot 期认领进 kernel .bss）。
 * 未认领 / 结构不可用 → nullptr（调用方自行退回旧的时间盐）。
 *
 * 为什么挂在 platform_facts 的认领批次里：boot 盐是启动期一次性事实，
 * 与平台事实同一批拷进 .bss，后续消费方无需再碰资产视图。
 */
const boot_salt_t* boot_salt_kernel();
