#pragma once
/**
 * init_boot_cfg.h — init.elf 侧的 /boot.cfg.blob 落地（复用 kernel 的共享契约）
 *
 * 键名 / schema / blob 布局 / magic 的【唯一来源】仍是
 * boot/boot_cfg.h + abi/boot_cfg_blob.h：init.elf 只 include 它们，
 * 不复制任何键表或线格式定义。
 *
 * 与 kernel.elf 的关系：
 *   · 同一份线格式 / 同一个 blob_praser；各自在 .bss 里持有已校验只读视图
 *     （init_boot_cfg_view vs kernel boot_cfg_view，同名不同实例）；
 *   · init 只消费自己关心的键（leave_with_log + target uuid + dump_full_ram
 *     + row_hammer 总闸 + init.uart / init.log.gop），各消费点现场取值。
 *
 * 载入时机：initramfs 原位锚定（Phase 2.5）之后、函数退出之前。
 * 载入失败一律 fail-safe：视图为空 / 保持编译期默认，不 halt。
 */
#include <stdint.h>
#include "boot/boot_cfg.h"

struct initramfs_header;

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
 * @param ramfs_va initramfs 头的【窗口 VA】（不是 PA；PHYACC_VA(em.ramfs_base)）；
 *                 仅作为 initramfs_lookup 的 magic/version 入口，不直接读 v0/v2
 *                 结构体字段（镜像格式由 lookup 按 header.version 分流）。
 * @return 实际生效的键数；0 = 无文件 / 损坏 / 丢弃 / 没有 init 关心的键。
 */
uint32_t init_boot_cfg_load(const initramfs_header* ramfs_va);

// ── 去中心化只读视图（段②；见 Docs/boot_cfg_decentralize_draft.md）──
// init_boot_cfg_load() 内构造并发布的已校验 blob_praser；未提供 / 越界 /
// 尚未加载时返回 nullptr。构造后只读，多核并发安全（init 实际单线程）。
class blob_praser;
const blob_praser* init_boot_cfg_view();
