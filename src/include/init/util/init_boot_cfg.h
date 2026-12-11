#pragma once
/**
 * init_boot_cfg.h — init.elf 侧的 /boot.cfg.blob 落地（复用 kernel 的共享契约）
 *
 * 键名 / schema / blob 布局 / magic 的【唯一来源】仍是
 * boot/boot_cfg.h + abi/boot_cfg_blob.h：init.elf 只 include 它们，
 * 不复制任何键表或线格式定义。
 *
 * 与 kernel.elf 的 g_boot_cfg 关系：
 *   · 同一个 boot_cfg_t 类型，落在各自的 .bss（同名不同实例）；
 *   · 常量初始化（BOOT_CFG_DEFAULT），无全局构造；
 *   · init 只消费自己关心的键（leave_with_log + target uuid + dump_full_ram
 *     + row_hammer 总闸），
 *     其余键保持默认——kernel 的世界选择/日志开关不在这里生效。
 *
 * 载入时机：initramfs 原位锚定（Phase 2.5）之后、函数退出之前。
 * 载入失败一律 fail-safe：保持编译期默认，不 halt。
 */
#include <stdint.h>
#include "boot/boot_cfg.h"

struct initramfs_header;

/// init.elf 的 boot_cfg 活体（常量初始化；boot_cfg_load 前 == BOOT_CFG_DEFAULT）
extern boot_cfg_t g_init_boot_cfg;

/// Phase 2.5 解包出来的专属物理区（三端唯一事实源）；0 = 未提供。
extern uint64_t g_init_boot_cfg_pa;
/// 解包区的实际字节数（来自 initramfs_lookup，不是页大小）。
extern uint32_t g_init_boot_cfg_size;

/**
 * 从 initramfs 里查 "/boot.cfg.blob"，按实际大小解包到专属物理页，再解析。
 *
 * 解包的目的：initramfs 内文件首尾相接，运行时三端不能拿一个固定上限
 * 从原地读（会越过文件边界）。解包后 init / kernel / panic 都只认这一段，
 * bbs 只交接 PA + 实际字节数（blob 形态，不再是裸文本）。
 *
 * @param ramfs_va initramfs 头的【窗口 VA】（不是 PA；PHYACC_VA(em.ramfs_base)）
 * @return 实际生效的键数；0 = 无文件 / 损坏 / 丢弃 / 没有 init 关心的键。
 */
uint32_t init_boot_cfg_load(const initramfs_header* ramfs_va);

// ── 去中心化只读视图（段②；见 Docs/boot_cfg_decentralize_draft.md）──
// init_boot_cfg_load() 内构造并发布的已校验 blob_praser；未提供 / 越界 /
// 尚未加载时返回 nullptr。构造后只读，多核并发安全（init 实际单线程）。
class blob_praser;
const blob_praser* init_boot_cfg_view();
