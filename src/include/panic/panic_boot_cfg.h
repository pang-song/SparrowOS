#pragma once
#include <stdint.h>

#include "abi/panic_v2.h"
#include "boot/boot_cfg.h"

// ════════════════════════════════════════════════════════════════════
// panic_boot_cfg — panic.elf 从 bbs 交接的解包区读 /boot.cfg.blob
//
// v10 起 bbs 只交 boot_cfg_pa + boot_cfg_size（init Phase 2.5 按实际大小
// 解包出来的 boot_cfg_blob v1）；panic 不再接收任何预解析结果
// （如二进制卷 UUID）。校验/解析走 boot_blob_praser.cpp（init / kernel /
// panic 同一份）；具体旋钮由两个访问器现场从视图取（已去中心化）。
//
// 时序：bbs 自指校验 + vbase 定格之后、panic_rfs::probe() 之前。
// 失败一律 fail-safe：视图为空 / 访问器回默认，不 halt。
// ════════════════════════════════════════════════════════════════════

/// 解析结果已不再集中落地：具体旋钮由下面两个访问器现场从视图取。
/// （去中心化，见 Docs/boot_cfg_decentralize_draft.md）

/**
 * 从 bbs 的 boot_cfg_pa/size 读 blob 并构造已校验只读视图。
 *
 * @param bbs   已完成自指校验的 bbs
 * @param vbase panic 物理访问窗基址（pa_to_va(pa) = vbase + pa）
 * @return 1 = 视图已就绪（ok）；0 = 未配置 / 窗口不可用 / 解析失败。
 */
uint32_t panic_boot_cfg_load(const panic_bbs_t* bbs, uint64_t vbase);

// ── 去中心化只读视图（段②；见 Docs/boot_cfg_decentralize_draft.md）──
// panic_boot_cfg_load() 内构造并发布的已校验 blob_praser；未提供 / 窗口不可用 /
// 越界时返回 nullptr。构造后只读；panic.elf 是 BSP 独舞，多核并发本就不存在。
class blob_praser;
const blob_praser* panic_boot_cfg_view();

/**
 * 把 `panic.dump.target_volume_uuid` 文本解析成 16 字节二进制。
 * 未配置 / 解析失败返回 false，out 不动。
 */
bool panic_boot_cfg_target_uuid(uint8_t out[16]);

/// `panic.dump` 的转储档位（0 = 不转储；1 = 全量转储；>1 预留，当前不可能出现）。
uint8_t panic_boot_cfg_dump_mode();

/// `panic.finish` 的终局（缺省/非法/视图不可用 → HALT）。
panic_finish_t panic_boot_cfg_finish();
