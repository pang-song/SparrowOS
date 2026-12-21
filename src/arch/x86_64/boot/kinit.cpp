#include "arch/x86_64/core_hardwares/PortDriver.h"
#include "efi.h"                 // EFI_TIME（RTC 读取）
#include "arch/x86_64/mem_init.h"
#include "memory/kemalloc/kemalloc.h"
#include "log/debug_tmp_ring_buff.h"   // interrupt_log_ring（IRQ-safe 断言/日志环）
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"
#include "memory/FreePagesAllocator.h"            // FreePagesAllocator::alloc（4MiB 环内存）
#include "memory/main_phyaddr_access_window.h"    // PHYACC_VA（主窗口直映射重链）
#include "arch/x86_64/cpuid_intel.h"
#include "arch/x86_64/msr_report.h"
#include "arch/x86_64/abi/msr_offsets_definitions.h"
#include "console/textConsole.h"
#include "log/init_printk.h"   // 启动期日志（kio::kout 接替者）
#include "boot/kthread_ymir.h"
#include "arch/x86_64/Interrupt_system/AP_Init_error_observing_protocol.h"
#include "Scheduler/per_processor_scheduler.h"   // get_self_scheduler
#include "Scheduler/kthread_abi.h"      // kthread_creating_package / creat_kthread
#include "Scheduler/sched_handoff.h"   // [FIX-F3/F4/F5] 每核运行任务登记 / 调度门 初始化
#include "Scheduler/each_cpu_sched_cmplx.h"   // 收归跳 1：每核调度域结构体（GS 槽 6）
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/abi/GS_complex.h"
#include "arch/x86_64/core_hardwares/fpu_xstate.h"   // FPU 解禁 boot 地基（WP1）
#include "arch/x86_64/core_hardwares/ioapic.h"
#include "boot/boot_cfg.h"        // knob_int / knob_bool（硬性启动要求）
#include "boot/boot_cfg_view.h"
#include "boot/platform_facts.h"  // 固件平台事实（SMBIOS 快照）boot 期打印
#include "boot/panic_v2.h"        // panic.elf MVP 冒烟触发
#include "boot/panic_window_check.h"  // init 预铺物理窗口的 boot 期验收
#include "init/init_fatal.h"     // boot 阶段收尸（区别于 Panic）
#include "abi/src_loc.h"         // SRC_LOC()
#include "arch/x86_64/intel_processor_trace.h"  // PT 黑匣子 bring-up
#include "arch/x86_64/PCIe/parsed.h"
#include "Scheduler/task_pool.h"
#include "kernel_boot_functions.h"
#include "ktime.h"   // tsc_fs_per_cycle / fs_per_ns（AP 唤醒时延观测：TSC→ns 换算）
#include "log/printk.h"
#include "ummu/ummu.h"            // ummu_tree_registry_init（存活链提前分桶）
#include "memory/vm_pressure.h"   // R4 水位配置（boot 一次，供 kswapd/观测）
#include "vfs/kshell_view.h"      // vfs_kshell_view_root_init/stdio_init（0.2.1 B2）
#include "vfs/initramfs_dissolve.h"  // initramfs_dissolve（0.2.1 B3：v2 镜像→tmpfs 根）


#undef __stack_chk_fail
extern  void __wrap___stack_chk_fail(void);
// 定义C++运行时需要的符号
 extern "C" {
    // DSO句柄，对于静态链接的内核，可以简单定义为空
    void* __dso_handle = 0;
    
    // 用于注册析构函数的函数，这里提供一个空实现
    int __cxa_atexit(void (*func)(void*), void* arg, void* dso) {
        (void)func;
        (void)arg;
        (void)dso;
        return 0;
    }
}
extern "C" void delay(unsigned int milliseconds) {
    for (unsigned int i = 0; i < milliseconds * 10000; ++i) {
        // 空循环，占用 CPU
        asm volatile("nop"); // 防止编译器优化（可选）
    }
}
EFI_TIME global_time;
uint32_t efi_map_ver;

// ── AP 唤醒时延观测（create_first_kthread 一次性的 bring-up 记录）──
// BSP：每次 fly_ipi_send 之前，把本核 TSC 写入 send_tsc[pid]（发动戳）；
// AP ：ipi_start_sched 入口处，把本核 TSC 写入 arrive_tsc[self_pid]（到岗戳）；
// BSP：创建完 kthread_ymir 后、进调度器前，把两戳换算成 ns 打印，然后释放。
// 槽位 0 = 尚未写入；数组生命周期只覆盖 bring-up 窗口，打印完即 delete[]。
static volatile uint64_t* g_wake_send_tsc   = nullptr;
static volatile uint64_t* g_wake_arrive_tsc = nullptr;

void ipi_start_sched(x64_standard_context_v2* ctx){
    (void)ctx;
    uint32_t self_processor_id=fast_get_processor_id();
    //pr_info("processor id %u start scheduling\n", self_processor_id);
    // 唤醒时延观测：到岗戳按 processor_id 落槽（代替上面注释掉的 printk）
    if (g_wake_arrive_tsc)
        g_wake_arrive_tsc[self_processor_id] = rdtsc();
    get_self_scheduler()->next_task_with_routine();
}

extern "C" x2apicid_t x2apic_core_init();


void create_first_kthread(){
    GlobalKernelStatus=SCHEDUL_READY;

    // ── AP 唤醒时延观测：两个 TSC 槽数组（堆上，仅 bring-up 窗口存活）──
    // send_tsc[pid]   = BSP 调 fly_ipi_send 之前的 TSC（发动戳）
    // arrive_tsc[pid] = AP 进入 ipi_start_sched 的 TSC（到岗戳，AP 侧写）
    g_wake_send_tsc   = new volatile uint64_t[logical_processor_count]();
    g_wake_arrive_tsc = new volatile uint64_t[logical_processor_count]();

    /** */
    // 逐 AP 发送跑飞型 IPI 启动调度器（串行，任意超时即失败）
    for (uint32_t pid = 1; pid < logical_processor_count; pid++) {
        ipi_package_t ipi;
        ipi.arg        = nullptr;
        ipi.func       = (uint64_t)ipi_start_sched;
        ipi.id         = pid;
        ipi.is_apicid  = false;
        ipi.is_returnable = false;

        g_wake_send_tsc[pid] = rdtsc();   // 发动戳：紧贴 fly_ipi_send 之前
        uint64_t rc = fly_ipi_send(&ipi);
        if (rc != 1) {
            panic_v2(nullptr,
                     "create_first_kthread: AP start failed rc=%llu",
                     (unsigned long long)rc);
        }
    }
    
    kthread_creating_package pkg{};
    pkg.func_raw = (uint64_t)kthread_ymir;
    pkg.args[0] = 0;
    pkg.args[1] = 0;
    pkg.args[2] = 0;
    pkg.args[3] = 0;
    pkg.args[4] = 0;
    pkg.launch_pid = fast_get_processor_id();
    pkg.name = "kthread_ymir";
    int spawn_rc = 0;
    uint64_t kthread_ymir_tid = creat_kthread(&pkg, &spawn_rc);
    if (spawn_rc < 0) {
        init_printk("[FATAL] create kthread_ymir failed rc=%d", spawn_rc);
        init_fatal::halt(SRC_LOC());
    }
    (void)kthread_ymir_tid;

    // ── AP 唤醒时延汇报：等到岗戳齐（每 AP 限时 5s），换算 ns 打印后释放 ──
    // tsc_fs_per_cycle = fs/cycle；fs_per_ns = 1e6 fs/ns。
    for (uint32_t pid = 1; pid < logical_processor_count; pid++) {
        uint32_t waited_us = 0;
        while (g_wake_arrive_tsc[pid] == 0 && waited_us < 5000000u) {
            ktime::microsecond_polling(10);   // 10us 一查，5s 兜底防 AP 死在半路
            waited_us += 10;
        }
        uint64_t send_t   = g_wake_send_tsc[pid];
        uint64_t arrive_t = g_wake_arrive_tsc[pid];
        if (arrive_t == 0 || arrive_t < send_t) {
            init_printk("[AP wake] AP%u: no valid arrival stamp (send_tsc=0x%lx)",
                        pid, (unsigned long)send_t);
            continue;
        }
        uint64_t send_ns   = (uint64_t)(((__uint128_t)send_t   * tsc_fs_per_cycle) / fs_per_ns);
        uint64_t arrive_ns = (uint64_t)(((__uint128_t)arrive_t * tsc_fs_per_cycle) / fs_per_ns);
        init_printk("[AP wake] AP%u: send=%lu ns arrival=%lu ns latency=%lu ns",
                    pid,
                    (unsigned long)send_ns, (unsigned long)arrive_ns,
                    (unsigned long)(arrive_ns - send_ns));
    }
    delete[] const_cast<uint64_t*>(g_wake_send_tsc);
    delete[] const_cast<uint64_t*>(g_wake_arrive_tsc);
    g_wake_send_tsc   = nullptr;
    g_wake_arrive_tsc = nullptr;

    get_self_scheduler()->next_task_with_routine();
}

loaded_VM_interval* VM_intervals;
GlobalBasicGraphicInfoType gop_info;
XSDT_Table *XSDT;

// interrupt_log_ring 的对象本体：.bss 对齐存储。
// 全局 C++ 构造函数被禁 ⇒ 由 kernel_start 运行时 placement new 出生。
alignas(debug_tmp_ring_buff) static uint8_t g_interrupt_log_ring_obj[sizeof(debug_tmp_ring_buff)];

extern "C" void fred_enable(gs_complex_t*gs_complex);
extern "C" void ap_init_patch_idt_pe();


extern "C" void kernel_start() 
{   
    int  Status=0;
    gAcpiVaddrSapceMgr.Init(g_xsdt_base);
    if(fred_support_catch_bit){
        fred_enable((gs_complex_t*)rdmsr(msr::syscall::IA32_GS_BASE));
    }
    x2apic_core_init();
    ktime::heart_beat_alarm::processor_regist();
    init_printk("BSP online");

    // ── 固件平台事实（SMBIOS 快照）硬编码无条件打印 ──
    //   刻意放在这里：既是 init_printk 能用的第一行之后，又在 panic_window_check /
    //   panic.mvp 等任何一个可能 halt 的分支之前——"无论所有路径"都要留下这台
    //   机器是谁的证据。数据来自 init 在 Phase 1a 打捞的 24 条资产，本调用会
    //   把它们拷进 kernel 自己的 .bss 并 deal 掉条目。
    platform_facts_report();

    // 地址空间验收：必须早于任何 panic.mvp 触发点，也早于 AP bring-up。
    panic_window_check();

    // ── Intel PT 黑匣子：能力探测 + 全核环预分配 + 本核开录 ──
    //   放在这里（APs_bringup 之前、单 BSP）有三个理由：
    //   ① CPUID.07H/14H 是「处理器能力」，同封装内只会子能力分化，BSP 一次
    //      探测即代表全体（结论见 g_pt_capable 注释）；
    //   ② 环必须由 BSP 预分配：AP 起来后各自向 FPA 要几十 MiB 会在 bring-up
    //      高峰期抢锁，而 AP 侧分配失败没有"收尸"路径（这里是 boot fatal）；
    //   ③ 位置在 panic_window_check 之后：那一步是地址空间验收，先塞大块 VA
    //      进去可能把它的判据顶歪；而它之后的三个 panic.mvp 定点全都覆盖到了。
    pt_bringup_at_kernel_start();

    gAnalyzer = new APIC_table_analyzer((MADT_Table*)gAcpiVaddrSapceMgr.get_acpi_table("APIC"));

    // task_pool 必须先于每核 idle 任务构造：Init 会把 tid 发号器清零，
    // 之后 idle 依次占 0..N-1，create_first_kthread 的 spawn 再从 N 接着发号。
    // 顺序颠倒（历史版本）会让 idle 先取 0..N-1、Init 又清零、池内任务重号，
    // 破坏 "tid 全局唯一" 这一 ps / get_by_tid 的前提。
    Status = task_pool::Init();
    if (Status) {
        init_printk("task_pool::Init Failed"); return;
    }

    // ── UMMU content_tree 存活链：提前分桶 ────────────────────────────
    //   桶数组 + 每桶锁在单线程 BSP 段一次 new[] 分配，.bss 只留发布指针；
    //   分片数取 boot.cfg `ummu.tree.shards`（缺省 64，1..4096，向上取 2 的幂）。
    //   放在 AP bring-up / 用户进程之前：此后宿主创建只把内联树挂链。
    {
        int tree_shards = 64;
        (void)knob_int(boot_cfg_view(), "ummu.tree.shards", 1, 4096, &tree_shards);
        const int reg_rc = ummu_tree_registry_init(
            static_cast<uint32_t>(tree_shards));
        if (reg_rc < 0) {
            init_printk("[FATAL] ummu tree registry init failed rc=%d", reg_rc);
            init_fatal::halt(SRC_LOC());
        }
        init_printk("ummu tree registry online: shards=%u (requested=%d)",
                    (unsigned)ummu_tree_registry_shards(), tree_shards);
    }

    // ── 0.2.3 阶段 7：FPA 低/高水位配置（R4）──
    //   boot 一次读取 boot.cfg `vm.watermark.low_pct/high_pct`（缺省 10/20，
    //   low>=high/非法回退默认），只算固定页数；低水位唤醒等待点由同模块
    //   在 kswapd 启动时/此处构造。此处位于调度器就绪前、单线程 BSP。
    vm_pressure_init();
    {
        struct vm_watermark_config wm{};
        vm_pressure_get(&wm);
        init_printk("vm watermarks: low=%lu high=%lu total=%lu (pct %u/%u)",
                    (unsigned long)wm.low_pages,
                    (unsigned long)wm.high_pages,
                    (unsigned long)wm.total_pages,
                    (unsigned)wm.low_pct, (unsigned)wm.high_pct);
    }

    // 每核调度域（含 per_processor_scheduler sched —— 收归跳 2 已把原每核
    // 调度器数组溶进结构体）必须在 AP 启动前就绪（AP 在 ap_init 中写 GS slot 5/6）。
    // 分配（FPA 精确页 + 主窗口 PHYACC_VA，语义与 NVMe DMA 数组一致）、
    // 逐核 placement new + placed_init、提交栈领地全部收在 sched_handoff_init() 里。
    // [FIX-F3/F4/F5] 同时初始化「每核当前运行任务」登记 / 每核调度门（必须在首次调度前）。
    sched_handoff_init();
    // 收归跳 1：每核调度域结构体的本核快指针（commit/running/leaving/in_sched 热路径）。
    // 全内核只有两处写这个槽：这里（BSP）与 ap_init（AP 自己落地时）。
    // 跳 2 起槽 6 必须先于槽 5：槽 5 的值经 each_cpu_self()（读槽 6）取得。
    gs_u64_write(EACH_CPU_SCHED_CMPLX_GS_INDEX,
                 (uint64_t)&each_cpu_at(fast_get_processor_id()));
    // 槽 5 语义不变（仍是 per_processor_scheduler*，取证工具读 GS[5] 找调度器），
    // 只是值改为每核结构体里的 sched 成员 —— 同一对象，两个视图。
    gs_u64_write(PROCESSOR_SCHEDULER_GS_INDEX, (uint64_t)&each_cpu_self().sched);

    // 每核时钟事件队列实例：与每核调度域同法（FPA 精确页 + placement new）。
    // 必须早于第一次 sched()：sched() 出口要按队首武装硬件。
    if (!ktime::timer_base_init(logical_processor_count)) {
        init_printk("[FATAL] per-cpu timer base alloc failed");
        init_fatal::halt(SRC_LOC());
    }

    // ── IRQ-safe 断言 / 日志环：AP bring-up 前就绪 ──
    // AP 起来后所有核都会写它（断言 / 中断），故必须早于 ap_init_one_by_one。
    {
        constexpr uint64_t IRQ_LOG_RING_BYTES = 4ull << 20;   // 4 MiB
        phyaddr_t ring_pbase = 0;
        int ring_rc = FreePagesAllocator::alloc(
            IRQ_LOG_RING_BYTES, BUDDY_ALLOC_DEFAULT_FLAG,
            page_state_t::kernel_pinned, &ring_pbase);
        if (ring_rc < 0 || ring_pbase == 0) {
            init_printk("[FATAL] interrupt_log_ring: FPA alloc failed rc=%d", ring_rc);
            init_fatal::halt(SRC_LOC());
        }
        // 基址是物理地址 → 经主窗口（恒等窗口，pbase=0）换算成本 ELF 可访问 VA。
        DmesgRingBuffer_soul ring_soul = {
            (void*)PHYACC_VA(ring_pbase), IRQ_LOG_RING_BYTES, 0, 0
        };
        interrupt_log_ring = new (g_interrupt_log_ring_obj) debug_tmp_ring_buff(&ring_soul);
        init_printk("interrupt_log_ring online: pbase=0x%lx va=0x%lx bytes=%lu",
                    (unsigned long)ring_pbase,
                    (unsigned long)(uint64_t)interrupt_log_ring->get_soul()->buff,
                    (unsigned long)IRQ_LOG_RING_BYTES);
    }

    // ── panic.elf MVP 冒烟：APs_bringup 之前发动（场景 1：BSP 独舞）──
    //   boot.cfg panic.mvp=1 时直接跳 panic.elf（E5：当前 CR3 = kernel_table，
    //   蹦床已由 mem_init::load_low_half_segments 装好并映射）。默认 0 = 不触发。
    //   刻意用 ==1 而不是「非 0」：2/3/4 是别的场景的定点，不能被这里抢先消费。
    int panic_mvp = 0;
    (void)knob_int(boot_cfg_view(), "panic.mvp", 0, 4, &panic_mvp);
    if (panic_mvp == 1) {
        init_printk("[panic.mvp] triggering panic_v2 before APs_bringup");
        panic_v2(nullptr,
                 "panic.elf MVP smoke test: hello from kernel_start "
                 "(bsp_x2apic_id=%u will_cap=%u)",
                 (unsigned)query_x2apicid(), 512u);
    }

    // ── VFS kshell_view 根：BSP 单线程段提前建好（0.2.1 B2）──
    //   位置：panic.mvp=1 冒烟之后（冒烟路径不变）、AP bring-up 之前。
    //   此时 init 资产视图（initramfs movable）、FPA、kpool/kemalloc 均已就绪，
    //   且仍是单 BSP、无调度器；vfs_view_create 的 dcache/inode_hash 双桶在此
    //   分配。B3 的 initramfs 溶解紧接在这里调用（写进同一棵 tmpfs 根），
    //   溶解完成后再由 vfs_kshell_view_stdio_init 建共享 `/stdin.txt` 空桩
    //   （D1：per-tid stdout/stderr 由 process_create 现场 O_CREAT），避免与
    //   镜像内同名文件冲突；在此之前 stdio_ready=false（wait/logs 据此跳过 dump）。
    //   fail-closed：根建不出来或溶解失败都不能带着空根/半棵树进入 kshell，
    //   直接 boot fatal；stdio 建失败保持 B2 语义（只置 stdio_ready=false，
    //   不阻止 kshell 启动）。
    {
        const int vfs_rc = vfs_kshell_view_root_init();
        if (vfs_rc != 0) {
            init_printk("[FATAL] vfs kshell_view root_init failed rc=%d",
                        vfs_rc);
            init_fatal::halt(SRC_LOC());
        }

        /* B3：v2 initramfs 溶解进 tmpfs 根（硬编码跳过 /boot.cfg.blob 与
         * /ksym_kernel.ksym；校验/预算/建树全在溶解器内，失败已打印原因）。 */
        vfs_view_t* kshell_view = vfs_kshell_view_borrow();
        if (kshell_view == nullptr) {
            init_printk("[FATAL] vfs kshell_view borrow null after root_init");
            init_fatal::halt(SRC_LOC());
        }
        const int dissolve_rc = initramfs_dissolve(kshell_view);
        if (dissolve_rc != 0) {
            init_printk("[FATAL] initramfs dissolve failed rc=%d", dissolve_rc);
            init_fatal::halt(SRC_LOC());
        }

        /* B4：原始镜像的所有 boot 期消费者（Phase 3a / Phase 4 / ksym_private_init
         * 已在 mem_init 后完成 / kshell_view max_pages 计算 / B3 溶解）均已结束；
         * 此时归还原始 initramfs 物理页（经 FPA BCB + 账本同步）。此后的合法
         * 运行期消费者只走 VFS 根；initramfs movable 资产静态条目变为
         * boot-only / dangling，不得再被读取。失败 fail-closed。 */
        const int release_rc = initramfs_release();
        if (release_rc != 0) {
            init_printk("[FATAL] initramfs release failed rc=%d", release_rc);
            init_fatal::halt(SRC_LOC());
        }

        /* 溶解之后再建共享 `/stdin.txt` 空桩（幂等；同名镜像文件已存在时
         * 只打开不截断；per-tid stdout/stderr 由 process_create 现场建）。
         * 失败保持既有语义：不 fatal。 */
        const int stdio_rc = vfs_kshell_view_stdio_init();
        if (stdio_rc != 0) {
            init_printk("[WARN] vfs kshell_view stdio_init failed rc=%d "
                        "(stdio_ready=false)", stdio_rc);
        }
    }

    // ── AP 低半 IDT 必须在 APs_bringup 之前补好 ──
    // ap_init_patch_idt_pe 写的是低半 .ap_bootstrap_data 里的 idt_table_pe
    // （AP real→pe 切换时用），内容由 init Phase 3a 拷到固定物理地址、再由
    // mem_init::load_low_half_segments 按 kernel_low_segments 正式资产映射。
    // 此前它被放在 _kernel_Init 里，v3 靠 init 的恒等映射侥幸能写；v4 的
    // kernel_tmp_table 低半不继承恒等映射，那里写必 #PF。
    // 契约：init Phase 3a 负责高半四段 + 低半段/trampoline 落位与描述资产；
    // kernel 只做映射（load_low_half_segments），不再持有 kernel.elf 文件。
    ap_init_patch_idt_pe();

    // ── BSP 自己的电源类 MSR 快照（boot.cfg: cpu.msr_report.bsp）──
    //   放在 AP bring-up 之前：日志顺序就是「BSP 先报自己的，再逐个 AP 报」，
    //   对照起来最直观。MSR 是 per-logical-processor，BSP 这一份只代表 BSP。
    bool msr_bsp = false;
    knob_bool(boot_cfg_view(), "cpu.msr_report.bsp", &msr_bsp);
    if (msr_bsp) msr_report_emit("bsp");

    // ── FPU 解禁 boot 地基：CPUID 门槛 + XCR0 剪枝 + 全局模板 ──────────
    //   必须在 ap_init_one_by_one 之前：AP 的 fpu::boot_load_ap() 直接读
    //   这里 release 发布的 g_fpu.xcr0，读到 0 即 boot fatal（roadmap R5）。
    //   模板放 .bss 静态区，不依赖 FPA，所以放在 task/sched 初始化之后只是
    //   为了让日志顺序落在「内核基础设施已就绪」这一段。
    fpu::boot_probe_bsp();

    int ap_rc = ap_init_one_by_one();
    if (ap_rc < 0) {
        init_printk("x86_smp_processors_container::AP_Init_one_by_one Failed maybe code bug rc=%d",
                    ap_rc);
    }

    // ── panic.mvp=2：AP 已全部落地（此刻 AP 全在 ap_final_work 的 sti;hlt 里），
    //    BSP 尚未置 SCHEDUL_READY、还没发启动调度的 IPI。这是「窗口三」的定点。
    if (panic_mvp == 2) {
        init_printk("[panic.mvp] triggering panic_v2 after APs landed, before SCHED_READY");
        panic_v2(nullptr, "panic.mvp=2: BSP panic after ALL APs landed, before SCHED_READY");
    }

    asm volatile("sti");
    //中断接管工作
    dmar::Init((dmar::acpi::DMAR_head*)gAcpiVaddrSapceMgr.get_acpi_table("DMAR"));
    main_router=new ioapic_driver(gAnalyzer->io_apic_list->front());
    // i8042 业务初始化已后移为 kthread，由 ymir 在调度器就绪后 spawn（见 kthread_ymir.cpp）。
    global_container=new ecams_container_t((MCFG_Table*)gAcpiVaddrSapceMgr.get_acpi_table("MCFG"));
    create_first_kthread();
}
extern "C" void ap_final_work();
check_point init_finish_checkpoint;
extern void apply_umwait_control(void);
extern "C" void ap_init()
{   
    asm volatile("sfence");
    apply_umwait_control();
    ktime::heart_beat_alarm::processor_regist();
    if(fred_support_catch_bit){
        fred_enable((gs_complex_t*)rdmsr(msr::syscall::IA32_GS_BASE));
    }
    // ── 消费 BSP 预分配的环，开本核 PT（能力位未置则空操作）──
    // 位置：pid/GS 可用之后、进调度器之前。环的物理页由 BSP 一次性分配，
    // 这里只写 MSR，不再向 FPA 要内存（AP 侧分配失败没有可用的收尸路径）。
    pt_blackbox_enable_self();
    // 收归跳 2：槽 6 先落（与 BSP 侧同法；数组由 BSP 预分配，这里只写槽），
    // 槽 5 的值经 each_cpu_self()（读槽 6）取得；槽 5 语义不变。
    gs_u64_write(EACH_CPU_SCHED_CMPLX_GS_INDEX,
                 (uint64_t)&each_cpu_at(fast_get_processor_id()));
    gs_u64_write(PROCESSOR_SCHEDULER_GS_INDEX, (uint64_t)&each_cpu_self().sched);
    // AP 的 per-CPU cache：GS/pid 已可用、FPA 已在线、未进调度器。
    // 失败不影响正确性（未挂载 CPU 走慢路径），只记录。
    {
        kemalloc::status cs = kemalloc::per_cpu_init(fast_get_processor_id());
        if (cs != kemalloc::status::ok)
            init_printk("[kemalloc] AP per_cpu_init failed pid=%u (%s)",
                        (unsigned)fast_get_processor_id(), kemalloc::status_name(cs));
    }
    init_finish_checkpoint.success_word=~query_x2apicid();
    asm volatile("sfence");
    ap_final_work();
}



