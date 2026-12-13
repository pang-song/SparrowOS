#pragma once
#include <stdint.h>

// ════════════════════════════════════════════════════════════════
// boot_cfg — 启动期 override 配置的**类型词汇表 + 视图入口**
//
// 线格式（64B 头 / 偏移表 / 两个 FNV-1a 64）见 abi/boot_cfg_blob.h；
// 只读解析器见 boot_blob_praser.hpp；取值助手见 boot/boot_cfg_view.h。
//
// 去中心化现状（2026-12-11，Docs/boot_cfg_decentralize_draft.md）：
//   · 已拆除集中式 boot_cfg_t / BOOT_CFG_SCHEMA / apply_entry / report。
//   · 每个消费点现场用 boot_cfg_view() + knob_* 拿字符串值、自己解析、
//     自己兜默认值。本头只保留三端共用的**类型与常量**（枚举值域、
//     文本上限），以及 kernel 侧的视图/加载入口。
//   · 新增一个键 = 只在消费点写一行查询（键名 + 默认值 + 范围），
//     不再登记任何中心表。
// ════════════════════════════════════════════════════════════════

// kthread_ymir 世界选择（ymir.mode）
enum class ymir_mode_t : uint8_t {
    NORMAL        = 0,   // 业务初始化（默认）
    TEST_MMU      = 1,   // 预留：MMU 压测分支
    TEST_WRAITH   = 2,   // 预留：WRAITH 验收分支
    TEST_MEMDUMP  = 3,   // 启动期整卷转储（目标卷 = panic.dump.target_volume_uuid）
    TEST_SYNC     = 4,   // 睡眠同步原语合成回归（##SYNC_PASS## / ##SYNC_FAIL##）
};

// kshell_v2 SCRIPT 前端的可见性端口（kshell.script.echo / review）。
// 单选，不是位图：设计方拍板"只选一个输出端口，不做多路转发"。
enum class kshell_script_sink_t : uint8_t {
    NONE   = 0,   // 不打印（只入内存仓 + 落盘）
    UART   = 1,   // COM1（polling_puts，与 ##KSH_READY## 同一条路径）
    SCREEN = 2,   // GOP 主屏（借用 SCREEN 前端的 emit_one_run）
    DBGCON = 3,   // QEMU isa-debugcon（outb 0xE9）
};

// kshell.script.finish：log flush 之后的终局行为。
// `log flush` 本身是两种终局的公共步骤（设计方：最核心的是看到日志）。
enum class kshell_script_finish_t : uint8_t {
    RESET = 0,   // flush 之后走全局复位（drain+commit+释放租约+umount+x86 reset）
    NONE  = 1,   // flush 之后退出 kshell 线程（不释放卷租约；仅 VM/CI）
};

// panic.finish：panic.elf dump/卸载完成后的终局。
enum class panic_finish_t : uint8_t {
    HALT  = 0,   // 永久 cli/hlt（默认，保持现有语义）
    RESET = 1,   // 走 shutdown_x86_reset()，自动回到固件/OS
};

// 文本值上限（消费点做有界拷贝时用）。
// RavenFS volume UUID 的规范文本形态：8-4-4-4-12 = 36 字符（+ NUL）。
// 普通有界文本键（驱动名 / MAC）复用同一宽度：36 字符足够装下两者。
constexpr uint32_t BOOT_CFG_UUID_STR_MAX = 36;
constexpr uint32_t BOOT_CFG_TEXT_STR_MAX = 36;
// initramfs 内文件路径（如 "/firmware/rtl8168h-2.fw"）的上限（+ NUL）。
constexpr uint32_t BOOT_CFG_PATH_STR_MAX = 96;

// ── 去中心化只读视图（kernel 侧）─────────────────────────────────
// 已校验的 blob_praser 实例在 boot_cfg_load() 内构造并发布；未提供 / 损坏 /
// 越界时返回 nullptr（消费点各自回编译期默认）。构造后只读，多核并发安全。
// 消费点用 boot/boot_cfg_view.h 的 knob_bool / knob_int / knob_token / knob_text。
class blob_praser;
const blob_praser* boot_cfg_view();

// kernel 侧加载入口：bbs boot_cfg_pa/size → PHYACC_VA → 构造并发布视图。
// 调用点：exec_env_prepare 内、init_panic_early_support() 之后。
// 返回 1 = 视图已就绪（ok）；0 = 无文件 / 损坏 / 越界（此时视图为 nullptr）。
uint32_t boot_cfg_load();
