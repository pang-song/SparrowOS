// ════════════════════════════════════════════════════════════════
// kthread_ymir.cpp — 内核线程初始化（始祖线程 YMIR 及其派生线程）
//
// 从 kinit.cpp 拆出（2026-09-18）：kinit 只留「内存成熟 → 跳入线程运行时」的
// 引导胶水；凡由 kthread_ymir 派生/管理的线程初始化集中于此。
// 接口与符号声明见 src/include/boot/kthread_ymir.h。
//
// 2026-09-18：本文件恢复为「仅业务初始化」——原 MMU/WRAITH 压测分支已摘除
// （代码在 git 历史里兜底；设计/实测记录见 Docs/Memory/MMU压测落地设计.md）。
// ════════════════════════════════════════════════════════════════
#include "boot/kthread_ymir.h"

#include "abi/os_error_definitions.h"
#include "log/kout.h"                                      // bsp_kout / kendl
#include "shell/kshell.h"                                    // 老 kshell（迁移期兜底）
#include "shell/kshell_v2.h"                                 // kshell_v2 / main_loop
#include "shell/kshell_v2_frontends.h"                       // 前端选择（boot_cfg ⊕ 能力门）
#include "arch/x86_64/core_hardwares/i8042.h"               // i8042_char_subscriber_init
#include "arch/x86_64/core_hardwares/NVMe/NVMe_surface.h"   // nvme_parallel_init_all
#include "Scheduler/kthread_abi.h"                          // creat_kthread / kthread_creating_package / kthread_sleep
#include "boot/boot_cfg.h"                                   // g_boot_cfg（ymir 世界选择）

// ── 运行模式开关 ──────────────────────────────────────────────
// 是否派生 BQ 超时扫描线程（“兜底计时器”）。
// （世界选择已上收为启动期 boot_cfg.ymir，见 boot/boot_cfg.h。）
bool if_bq_sweeper = true;

// ────────────────────────────────────────────────────────────────
// 始祖线程
// ────────────────────────────────────────────────────────────────

// 派生 BQ 超时扫描线程。
static void spawn_bq_sweeper() {
    kthread_creating_package pkg = {};
    pkg.func_raw   = (uint64_t)bq_timeout_sweeper;
    pkg.args[0]    = (uint64_t)nullptr;
    pkg.launch_pid = 0;
    KURD_t kurd2{};
    uint64_t tid = creat_kthread(&pkg, &kurd2);
    if (error_kurd(kurd2)) {
        bsp_kout << "[BQ] sweeper thread spawn failed" << kendl;
    } else {
        bsp_kout << "[BQ] sweeper thread tid=" << tid << kendl;
    }
}

void*kthread_ymir(void*null){//所有内核线程的始祖之"尤米尔线程"（出自进击的巨人）
    (void)null;
    KURD_t kurd = KURD_t();

    if (g_boot_cfg.ymir == ymir_mode_t::NORMAL) {
        // ── 业务初始化 ──
        if (if_bq_sweeper) spawn_bq_sweeper();
        i8042_post_sched_init();   // 二级启动：控制器成功才起订阅/LED worker（需调度器就绪）
        //pcie_text_praser();
        // 并行初始化所有 NVMe 控制器（每控制器一线程，共享 u64 汇报画板，≤5s 轮询提前退出）
        nvme_parallel_init_all();
        //text_input_subscriber_init();

        // ── Shell 世界（迁移期）：boot_cfg.kshell.frontend ⊕ 能力门 选前端 ──
        //   SCREEN：工厂 kshell_v2_screen_frontend() 【自带一次性组装】
        //     （ShellScreen 构造于主 FB → head=5 → read_seq 对齐 publish → 静态前端填充），
        //     本处只负责 spawn；顺序天然满足——i8042_post_sched_init / NVMe init 在此之前，
        //     主 FB（UEFI_inherited_gop_fb）在 exec_env_prepare 即就绪。
        //     ⚠ SCREEN 生效时【不要经 kout 打日志】（kout 绕过去等架空；textConsole
        //       还活着会碾屏）——只在 spawn 失败（无 shell 可护）时才落 kout。
        //   ci_magicbp：能力门（补丁 QEMU）；不满足 / 前端未落地 → 老 kshell 兜底。
        {
            kshell_v2_frontend_id_t fid = kshell_v2_frontend_select();
            const kshell_v2_frontend* fe = kshell_v2_frontend_for(fid);
            if (fe) {
                kthread_creating_package kp = {};
                kp.func_raw   = (uint64_t)kshell_v2::main_loop;
                kp.args[0]    = (uint64_t)fe;              // 仅用 arg0：前端结构体指针
                kp.launch_pid = 0;
                KURD_t k2{};
                uint64_t tid = creat_kthread(&kp, &k2);
                (void)tid;
                if (error_kurd(k2))
                    bsp_kout << "[KSHELL-V2] frontend spawn failed" << kendl;
                else if (fid != kshell_v2_frontend_id_t::SCREEN)
                    bsp_kout << "[KSHELL-V2] spawned, frontend=" << fe->name << kendl;
                // SCREEN：静默（屏幕自会说话；kout 不入此局）
            } else {
                kurd = kshell_framework_t::Init();
                if (error_kurd(kurd)) {
                    bsp_kout << "[KSHELL] Failed to initialize framework!" << kendl;
                } else {
                    bsp_kout << "[KSHELL] Framework initialized, ready for commands" << kendl;
                }
            }
        }
    } else {
        // 测试分支（TEST_MMU / TEST_WRAITH）：代码由 git 历史兜底（见 kthread_ymir.h），
        // 当前仅跳过业务初始化，作为后续测试场景的落点。
        bsp_kout << "[YMIR] mode=" << (uint32_t)g_boot_cfg.ymir
                 << " (test branch reserved; business init skipped)" << kendl;
    }

    while (true)
    {
        kthread_sleep(1000000);
    }

    return nullptr;
}
