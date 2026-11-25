// ════════════════════════════════════════════════════════════════
// kshell_v2_frontends.cpp — shell 前端选择实现
//
// 见 include/util/kshell_v2_frontends.h。
// ════════════════════════════════════════════════════════════════
#include "shell/kshell_v2_frontends.h"
#include "shell/kshell_v2_ci.h"                 // kshell_v2_ci_frontend()
#include "shell/kshell_v2_screen.h"             // kshell_v2_screen_frontend()
#include "shell/kshell_v2_script.h"             // kshell_v2_script_frontend()
#include "boot/boot_cfg.h"                     // g_boot_cfg / BOOT_CFG_DEFAULT
#include "arch/x86_64/abi/debug_cap.h"         // debug_cap_magicbp_supported()

kshell_v2_frontend_id_t kshell_v2_frontend_select()
{
    // ① boot_cfg 覆盖（apply_record 已校验范围；此处再兜一层，防内存被写坏）
    uint8_t v = g_boot_cfg.kshell_frontend;
    if (v > (uint8_t)kshell_v2_frontend_id_t::SCRIPT)
        v = (uint8_t)BOOT_CFG_DEFAULT.kshell_frontend;   // 越界 → 编译期默认

    kshell_v2_frontend_id_t id = (kshell_v2_frontend_id_t)v;

    // ② 运行时能力门：ci_magicbp 需要补丁 QEMU；不满足 → 退 NONE（老 kshell 兜底）。
    if (id == kshell_v2_frontend_id_t::CI_MAGICBP && !debug_cap_magicbp_supported())
        id = kshell_v2_frontend_id_t::NONE;

    // ②b SCRIPT 不可用（空脚本 / 路径缺失 / initramfs 里没有）→ 优先落 SCREEN。
    //    语义：默认脚本是"只有注释"的空文件，用来表达"这次启动不跑脚本"；
    //    真机与普通 VM 应当回到可交互的 SCREEN，而不是去要 magic-bp
    //    （那需要补丁 QEMU，实机上根本不可能）。
    if (id == kshell_v2_frontend_id_t::SCRIPT &&
        kshell_v2_frontend_for(id) == nullptr) {
        if (kshell_v2_frontend_for(kshell_v2_frontend_id_t::SCREEN) != nullptr)
            id = kshell_v2_frontend_id_t::SCREEN;
    }

    // ③ 未落地前端（screen / spdb_net 等）→ 暂降级到 magic_port；
    //    能力也不在时再退 NONE。
    if (id != kshell_v2_frontend_id_t::NONE &&
        kshell_v2_frontend_for(id) == nullptr) {
        id = kshell_v2_frontend_id_t::CI_MAGICBP;
        if (!debug_cap_magicbp_supported())
            id = kshell_v2_frontend_id_t::NONE;
    }

    return id;
}

const kshell_v2_frontend* kshell_v2_frontend_for(kshell_v2_frontend_id_t id)
{
    switch (id)
    {
        case kshell_v2_frontend_id_t::CI_MAGICBP:
            return kshell_v2_ci_frontend();
        case kshell_v2_frontend_id_t::SCREEN:
            return kshell_v2_screen_frontend();   // 工厂自带一次性组装；能力不济返 nullptr
        case kshell_v2_frontend_id_t::SCRIPT:
            // 工厂自带 initramfs 查找；路径空 / 文件缺失 / 资产未就绪 → nullptr
            // （选择链会降级到 magic-bp 或 NONE）。
            return kshell_v2_script_frontend();
        // case kshell_v2_frontend_id_t::SPDB_NET: return kshell_v2_spdb_frontend();    // TODO
        default:
            return nullptr;   // NONE / 尚未落地 → 由调用方走老 kshell 兜底
    }
}
