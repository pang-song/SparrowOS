// ════════════════════════════════════════════════════════════════
// kshell_v2_frontends.cpp — shell 前端选择实现
//
// 见 include/util/kshell_v2_frontends.h。
// ════════════════════════════════════════════════════════════════
#include "abi/base_types.h"
#include "shell/kshell_v2_frontends.h"
#include "shell/kshell_v2_ci.h"                 // kshell_v2_ci_frontend()
#include "shell/kshell_v2_screen.h"             // kshell_v2_screen_frontend()
#include "shell/kshell_v2_script.h"             // kshell_v2_script_frontend()
#include "boot/boot_cfg.h"                     // boot_cfg_view()
#include "boot/boot_cfg_view.h"                // knob_int
#include "arch/x86_64/abi/debug_cap.h"         // debug_cap_magicbp_supported()
#include "exec_env_detect.h"                   // g_env（SPDB 失败时的降级分叉）
#include "arch/x86_64/core_hardwares/i8042.h"  // i8042_present（缺键盘门）
#include "arch/x86_64/core_hardwares/primitive_gop.h" // UEFI_inherited_gop_fb（有无屏可霸占）
#include "net/spdb/spdb_frontend.h"            // kshell_v2_spdb_frontend()

// 实体机缺 i8042 且本应落 SCREEN 的判断：只有这三条同时成立，才选择霸屏停机；
// 无 GOP 时没有屏幕可霸占，保持现有降级链。
static bool screen_blocked_bare_metal()
{
    return g_env == ENV_BARE_METAL &&
           !i8042_present &&
           UEFI_inherited_gop_fb != nullptr;
}


kshell_v2_frontend_id_t kshell_v2_frontend_select()
{
    // ① 配置就地取值：kshell.frontend 默认 4（script），knob_int 已限 0..4。
    //    空脚本时下面的选择链会降级 SCREEN（见 ②b）。
    int fe = 4;
    (void)knob_int(boot_cfg_view(), "kshell.frontend", 0, 4, &fe);
    u8 v = (u8)fe;

    kshell_v2_frontend_id_t id = (kshell_v2_frontend_id_t)v;
    // ② 运行时能力门：ci_magicbp 需要补丁 QEMU；不满足 → 退 NONE（老 kshell 兜底）。
    if (id == kshell_v2_frontend_id_t::CI_MAGICBP && !debug_cap_magicbp_supported())
        id = kshell_v2_frontend_id_t::NONE;

    const bool screen_blocked = screen_blocked_bare_metal();

    // ②b SCRIPT 不可用（空脚本 / 路径缺失 / initramfs 里没有）→ 优先落 SCREEN。
    //    语义：默认脚本是"只有注释"的空文件，用来表达"这次启动不跑脚本"；
    //    真机与普通 VM 应当回到可交互的 SCREEN，而不是去要 magic-bp
    //    （那需要补丁 QEMU，实机上根本不可能）。
    if (id == kshell_v2_frontend_id_t::SCRIPT &&
        kshell_v2_frontend_for(id) == nullptr) {
        if (kshell_v2_frontend_for(kshell_v2_frontend_id_t::SCREEN) != nullptr)
            id = kshell_v2_frontend_id_t::SCREEN;
        else if (screen_blocked)
            return kshell_v2_frontend_id_t::SCREEN_NO_KEYBOARD;
    }

    // ②c SPDB_NET 失败按运行环境降级，**不走 CI_MAGICBP**：
    //     · 实体机：用户要的是能敲键盘 → SCREEN（magic-bp 能力门必不满足，
    //       老逻辑会把机器变成无声砖头）；
    //     · KVM/TCG：自动化环境，先 SCRIPT（脚本路径缺失再退 SCREEN）→ NONE。
    if (id == kshell_v2_frontend_id_t::SPDB_NET &&
        kshell_v2_frontend_for(id) == nullptr) {
        if (g_env == ENV_BARE_METAL) {
            if (kshell_v2_frontend_for(kshell_v2_frontend_id_t::SCREEN) != nullptr)
                return kshell_v2_frontend_id_t::SCREEN;
            if (screen_blocked)
                return kshell_v2_frontend_id_t::SCREEN_NO_KEYBOARD;
            return kshell_v2_frontend_id_t::NONE;
        }
        if (kshell_v2_frontend_for(kshell_v2_frontend_id_t::SCRIPT) != nullptr)
            return kshell_v2_frontend_id_t::SCRIPT;
        if (kshell_v2_frontend_for(kshell_v2_frontend_id_t::SCREEN) != nullptr)
            return kshell_v2_frontend_id_t::SCREEN;
        return kshell_v2_frontend_id_t::NONE;
    }

    // ②d 显式 kshell.frontend=SCREEN，但工厂因缺键盘失败 → 实体机霸屏停机。
    //    无 GOP / 非实体机不触发，保持原降级链。
    if (id == kshell_v2_frontend_id_t::SCREEN &&
        kshell_v2_frontend_for(id) == nullptr &&
        screen_blocked)
        return kshell_v2_frontend_id_t::SCREEN_NO_KEYBOARD;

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
            // （选择链会降级到 SCREEN / NONE）。
            return kshell_v2_script_frontend();
        case kshell_v2_frontend_id_t::SPDB_NET:
            // 一次性工厂（成功/失败都缓存）；失败时选择链按环境降级。
            return kshell_v2_spdb_frontend();
        default:
            return nullptr;   // NONE / 尚未落地 → 由调用方走老 kshell 兜底
    }
}
