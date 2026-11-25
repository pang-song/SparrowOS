#pragma once
#include "shell/kshell_v2.h"   // kshell_v2_frontend

// ════════════════════════════════════════════════════════════════
// kshell_v2_frontends —— shell 前端选择（boot_cfg ⊕ 能力门）
//
// boot_cfg 键 `kshell.frontend` 的值域即本枚举；编译期默认见 BOOT_CFG_DEFAULT。
// 选择链：编译期默认 ⊕ /boot.cfg 覆盖（fail-safe）⊕ 【运行时能力门】。
//   · 能力门：目标是 ci_magicbp 但当前环境无魔法断点能力（实体机 / 未打补丁 QEMU）
//     → 降级回编译期默认，绝不把内核带进"等不到 host 的停机"。
// ════════════════════════════════════════════════════════════════

enum class kshell_v2_frontend_id_t : uint8_t
{
    NONE       = 0,   // 不起 kshell_v2（迁移期走老 kshell 兜底）
    SCREEN     = 1,   // 键鼠 + 屏幕（尚未落地）
    SPDB_NET   = 2,   // 以太网 SpDB kshell 流（尚未落地）
    CI_MAGICBP = 3,   // 魔法断点 + gdb（宿主 CI；需补丁 QEMU）
    SCRIPT     = 4,   // initramfs 顺序脚本（无人值守；KVM/TCG 首选）
};

// 解析出【生效】前端 id（已在内部套用能力门）。
kshell_v2_frontend_id_t kshell_v2_frontend_select();

// id → 前端对象；尚未落地的前端返回 nullptr。
const kshell_v2_frontend* kshell_v2_frontend_for(kshell_v2_frontend_id_t id);
