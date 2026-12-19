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
#include "log/printk.h"                                      // printk / pr_*
#include "shell/kshell_v2.h"                                 // kshell_v2 / main_loop
#include "shell/kshell_v2_frontends.h"                       // 前端选择（boot_cfg ⊕ 能力门）
#include "shell/kshell_v2_screen.h"                          // 缺键盘霸屏停机
#include "arch/x86_64/core_hardwares/i8042.h"               // i8042_spawn_bringup / i8042_wait_bringup
#include "arch/x86_64/core_hardwares/NVMe/NVMe_surface.h"   // nvme_parallel_init_all
#include "fs/bdev/bdev.h"                                    // bdev_create_dev_nodes（S4 /dev 夹具）
#include "Scheduler/kthread_abi.h"                          // creat_kthread / kthread_creating_package / kthread_sleep_hres
#include "boot/boot_cfg.h"                                   // ymir_mode_t / knob_*
#include "boot/boot_cfg_view.h"
#include "boot/memdump_boot.h"                               // TEST_MEMDUMP 启动期转储
#include "Scheduler/sleep_sync_selftest.h"                   // TEST_SYNC 合成回归
#include "arch/x86_64/mem_init.h"                            // logical_processor_count（panic 探针选核）
#include "memory/kemalloc/sweeper.h"                          // kemalloc sweeper（M2b）
#ifdef KERNEL_MODE
#  include "arch/x86_64/core_hardwares/serial_port.h"        // polling_puts（无 shell 探针）
#endif

// ── 运行模式开关 ──────────────────────────────────────────────
// 世界选择已上收为启动期 boot_cfg.ymir，见 boot/boot_cfg.h。
// （旧的 `if_bq_sweeper` 开关与其 sweeper 线程已随句柄系统在 2026-11-06 第 4 跳删除。）

// ────────────────────────────────────────────────────────────────
// 始祖线程
// ────────────────────────────────────────────────────────────────

// ── panic 冒烟探针：故意踩空指针，制造一次真正的内核 #PF ──
// 走 page_fault_handler → panic_v2 → SMP 路径（不是在 asm 桩里冻住）。
// 先睡 200ms：等 AP 都已经进 idle/调度，才制造「真线程运行时」的现场。
static void* panic_probe_thread(void*)
{
    kthread_sleep_hres(200000);                       // 200ms（该接口单位 µs）
    volatile uint64_t* p = (volatile uint64_t*)0;
    *p = 0xdeadbeef;                             // 写地址 0 → #PF，errcode 存在
    return nullptr;
}

/// Shell 世界（迁移期）：boot_cfg.kshell.frontend ⊕ 能力门 选前端。
/// NORMAL 与 TEST_MEMDUMP 收尾都会走这里，故单独成函数。
static void spawn_kshell_frontend()
{
    //   SCREEN：工厂 kshell_v2_screen_frontend() 【自带一次性组装】
    //     （ShellScreen 构造于主 FB → head=5 → read_seq 对齐 publish → 静态前端填充），
    //     本处只负责 spawn；顺序天然满足——i8042 bring-up / NVMe init 在此之前，
    //     主 FB（UEFI_inherited_gop_fb）在 exec_env_prepare 即就绪。
    //     ⚠ SCREEN 生效时【不要经 kout 打日志】（kout 绕过去等架空；textConsole
    //       还活着会碾屏）——只在 spawn 失败（无 shell 可护）时才落 kout。
    //   ci_magicbp：能力门（补丁 QEMU）；不满足 / 前端未落地 → 无 shell（v1 已下线）。
    kshell_v2_frontend_id_t fid = kshell_v2_frontend_select();
    // 实体机缺 i8042 且本应落 SCREEN：霸屏提示并停机，绝不继续走 CI_MAGICBP/NONE。
    // （TCG/KVM 不会返回该 sentinel；无 GOP 时保持原降级链。）
    if (fid == kshell_v2_frontend_id_t::SCREEN_NO_KEYBOARD)
        kshell_v2_screen_no_keyboard_halt();   // [[noreturn]]
    const kshell_v2_frontend* fe = kshell_v2_frontend_for(fid);
    if (fe) {
        kthread_creating_package kp = {};
        kp.func_raw   = (uint64_t)kshell_v2::main_loop;
        kp.args[0]    = (uint64_t)fe;              // 仅用 arg0：前端结构体指针
        kp.launch_pid = 0;
        // 任务名表达的是「kshell 主体引擎」：它自己按 boot_cfg 选前端并跑主循环，
        // 不是某个具体前端（SCREEN/SCRIPT/SPDB 只是它的输入输出手法）。
        kp.name       = "kshell_engine";
        // 注意：kshell 曾因 RavenFS 把 8K inode 片放在栈上而临时把私有栈
        // 加到 64 KiB（commit eded5bd）。根因修在 ravenfs 侧（rfs_mount.cpp
        // 的 piece_mem：8K 片走堆、退出即还），此处回到默认 4 页 16 KiB。
        // 将来若再遇到栈触底，先查是不是新代码把大缓冲放回了栈上，
        // 不要先用“加大栈”掩盖。
        int spawn_rc = 0;
        uint64_t tid = creat_kthread(&kp, &spawn_rc);
        (void)tid;
        if (spawn_rc < 0)
            pr_err("[KSHELL-V2] frontend spawn failed rc=%d\n", spawn_rc);
        else if (fid != kshell_v2_frontend_id_t::SCREEN)
            pr_info("[KSHELL-V2] spawned, frontend=%s\n", fe->name);
        // SCREEN：静默（屏幕自会说话；kout 不入此局）
    } else {
        // kshell_v1 已下线：无可用 kshell_v2 前端时不再兜底旧 shell。
        // （正常路径由 boot_cfg.kshell.frontend 选 SCREEN / CI_MAGICBP。）
        // 直写 COM1 的启动完成锚点（与 ##KSH_READY## 同路径）：
        // kshell.frontend=0 的 TCG 取证路径不启用 shell，但正常跑完 boot 时
        // 仍需可判定的"非挂死"终点，供 scripts/run/tcg-trace.sh 停机。
#ifdef KERNEL_MODE
        static constexpr char kAbsentMagic[] = "##KSH_ABSENT##\r\n";
        polling_puts(kAbsentMagic, sizeof(kAbsentMagic) - 1);
#endif
        pr_warn("[KSHELL-V2] no frontend available; shell disabled\n");
    }
}


void*kthread_ymir(void*null){//所有内核线程的始祖之"尤米尔线程"（出自进击的巨人）
    (void)null;

    // 配置就地取值（读一次，非热路径）：ymir.mode 默认 NORMAL，panic.mvp 默认 0。
    int ymir_i = 0;
    (void)knob_int(boot_cfg_view(), "ymir.mode", 0, 4, &ymir_i);
    const ymir_mode_t mode = (ymir_mode_t)ymir_i;
    int panic_mvp = 0;
    (void)knob_int(boot_cfg_view(), "panic.mvp", 0, 4, &panic_mvp);

    if (mode == ymir_mode_t::NORMAL) {
        // ── 业务初始化 ──
        // i8042 业务初始化后移为一次性 kthread：与 NVMe 并行，zombie 后收尸再起 shell。
        // 失败只降级（[i8042] bringup failed; degraded），不 fatal。
        uint64_t i8042_tid = i8042_spawn_bringup();
        // 并行初始化所有 NVMe 控制器（每控制器一线程，共享 u64 汇报画板，≤5s 轮询提前退出）
        nvme_parallel_init_all();
        i8042_wait_bringup(i8042_tid);
        // S4：静态 /dev 块设备节点夹具（所有已就绪 NVMe NS + GPT 分区）。
        // 只在 NORMAL 路径调用；无 NVMe/无分区时安全 no-op，错误仅打日志。
        bdev_create_dev_nodes();

        // kemalloc sweeper：定案 A，事件阻塞（无周期、无超时）。
        // 调度器已起，os::thread_start 内部的 creat_kthread 可用。
        {
            kemalloc::status ss = kemalloc::sweeper::start_background();
            if (ss != kemalloc::status::ok)
                pr_err("[kemalloc] sweeper start failed (%s)\n",
                       kemalloc::status_name(ss));
            else
                pr_info("[kemalloc] sweeper online (event-driven)\n");
        }

        spawn_kshell_frontend();

        // ── panic 冒烟探针按场景 spawn（3=线程中 / 4=AP 线程中）──
        if (panic_mvp >= 3) {
            kthread_creating_package kp = {};
            kp.func_raw   = (uint64_t)panic_probe_thread;
            kp.launch_pid = (panic_mvp == 4 && logical_processor_count > 1) ? 1 : 0;
            kp.name       = "panic_probe";
            int probe_rc = 0;
            uint64_t probe_tid = creat_kthread(&kp, &probe_rc);
            if (probe_rc < 0)
                pr_err("[panic.mvp] probe thread spawn failed rc=%d\n", probe_rc);
            else
                pr_info("[panic.mvp] probe thread tid=%llu launch_pid=%u\n",
                        (unsigned long long)probe_tid, (unsigned)kp.launch_pid);
        }
    } else if (mode == ymir_mode_t::TEST_MEMDUMP) {
        // ── TCG 启动期整卷转储 ──
        // 先让 NVMe 就绪（dump 需要块设备）；目标卷来自 boot.cfg 的
        // panic.dump.target_volume_uuid，与日志卷硬隔离（见 memdump_boot_test）。
        pr_info("[YMIR] mode=TEST_MEMDUMP (boot-time full-RAM dump)\n");
        uint64_t i8042_tid = i8042_spawn_bringup();
        nvme_parallel_init_all();
        i8042_wait_bringup(i8042_tid);
        memdump_boot_test();
        // 不 spawn shell：本模式的唯一目的是串口取证；跑完让 ymir 睡死，
        // 现场（卷已挂载、dump 文件已提交）留给 QEMU/gdb 或宿主 rfs_admin。
    } else if (mode == ymir_mode_t::TEST_SYNC) {
        // ── 睡眠同步原语合成回归（kmutex / krwlock / ksemaphore）──
        // 只验原语：FIFO 交接 / try_lock / 读者批唤醒 / 计数守恒。
        // 串口标记：##SYNC_READY## / ##SYNC_PASS## / ##SYNC_FAIL:<reason>##。
        pr_info("[YMIR] mode=TEST_SYNC\n");
        sleep_sync_selftest();
        // 跑完不 spawn shell：本模式唯一目的是串口取证，留给 QEMU/gdb。
    } else {
        // 测试分支（TEST_MMU / TEST_WRAITH）：代码由 git 历史兜底（见 kthread_ymir.h），
        // 当前仅跳过业务初始化，作为后续测试场景的落点。
        pr_info("[YMIR] mode=%u (test branch reserved; business init skipped)\n",
                (uint32_t)mode);
    }

    while (true)
    {
        kthread_sleep_hres(1000000);
    }

    return nullptr;
}
