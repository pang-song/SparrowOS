#pragma once
#include <stdint.h>

#include "abi/panic_v2.h"
#include "boot/boot_cfg.h"

// ════════════════════════════════════════════════════════════════════
// panic_boot_cfg — panic.elf 从 bbs 交接的解包区读 /boot.cfg.blob
//
// v10 起 bbs 只交 boot_cfg_pa + boot_cfg_size（init Phase 2.5 按实际大小
// 解包出来的 boot_cfg_blob v1）；panic 不再接收任何预解析结果
// （如二进制卷 UUID）。校验/解析与落地走 boot_blob_praser +
// src/utils/boot_cfg_core.cpp（init / kernel / panic 同一份）。
//
// 时序：bbs 自指校验 + vbase 定格之后、panic_rfs::probe() 之前。
// 失败一律 fail-safe：g_panic_boot_cfg == BOOT_CFG_DEFAULT，不 halt。
// ════════════════════════════════════════════════════════════════════

/// 解析结果（常量初始化；load 前 == BOOT_CFG_DEFAULT）。
extern boot_cfg_t g_panic_boot_cfg;

/**
 * 从 bbs 的 boot_cfg_pa/size 读 blob 并解析（owner = PANIC）。
 *
 * @param bbs   已完成自指校验的 bbs
 * @param vbase panic 物理访问窗基址（pa_to_va(pa) = vbase + pa）
 * @return 实际生效键数；0 = 未配置 / 窗口不可用 / 解析失败。
 */
uint32_t panic_boot_cfg_load(const panic_bbs_t* bbs, uint64_t vbase);

// ── 去中心化只读视图（段②；见 Docs/boot_cfg_decentralize_draft.md）──
// panic_boot_cfg_load() 内构造并发布的已校验 blob_praser；未提供 / 窗口不可用 /
// 越界时返回 nullptr。构造后只读；panic.elf 是 BSP 独舞，多核并发本就不存在。
class blob_praser;
const blob_praser* panic_boot_cfg_view();

/// 最近一次 load 的统计（未 load 时为零值 + status=empty）。
const boot_cfg_stat* panic_boot_cfg_stat();

/**
 * 把 `panic.dump.target_volume_uuid` 文本解析成 16 字节二进制。
 * 未配置 / 解析失败返回 false，out 不动。
 */
bool panic_boot_cfg_target_uuid(uint8_t out[16]);

/// `panic.dump` 的转储档位（0 = 不转储；1 = 全量转储；>1 预留，当前不可能出现）。
uint8_t panic_boot_cfg_dump_mode();
