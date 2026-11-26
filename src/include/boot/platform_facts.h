#pragma once
#include "abi/platform_facts.h"
#include "abi/boot_salt.h"

/* ═══════════════════════════════════════════════════════════════════════════
 * platform_facts — kernel.elf 侧的固件平台事实缓存（boot 期认领一次）
 *
 * 生产者：init.elf 在 Phase 1a 把 SMBIOS 解析成 24 条资产（见
 *         init/util/smbios_scan.h 与 abi/asset_names.h 的 machine_* / board_* /
 *         dram_* 段）。
 * 消费者：本模块。boot 期无条件执行一次，把 24 条资产拷进 kernel 自己的 .bss，
 *         然后 deal 掉条目（资产的 name/data 是堆拷贝，deal 只回收元数据）。
 *
 * 为什么先拷再 deal：
 *   资产表的语义是 consume-and-dispose——条目在读完后就必须认领销毁，否则
 *   pending 账永远清不掉。而 kernel 需要长期知道"这台机器是谁"，所以先拷进
 *   .bss 再放行条目。拷进来的内容此后与资产系统无关。
 *
 * 纪律：
 *   · 无 gate、不看 boot_cfg：这是机器身份的事实记录，不是可选功能；
 *   · 打印走 init_printk（继承环），因此必须在其 bringup 之后调用；
 *   · 缺 SMBIOS 不 halt：只打一行说明，其余消费者查到全空即可。
 * ═══════════════════════════════════════════════════════════════════════════ */

struct platform_facts_cache_t {
    platform_facts_t facts;
    uint64_t         smbios_version;   // (major<<16)|(minor<<8)|docrev
    uint64_t         smbios_flags;     // SMBIOS_FLAG_*
    uint8_t          ready;            // 1 = 已从资产表认领过
    uint8_t          reserved[7];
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
 * 为什么挂在 platform_facts 的认领批次里：资产表是 consume-and-dispose，
 * kshell 起来时它早就拆了；所有 boot 期资产必须在这里一次性拷进 .bss。
 */
const boot_salt_t* boot_salt_kernel();
