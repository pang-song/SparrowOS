#include "boot/exec_env_prepare.h"
#include "abi/asset_names.h"
#include "boot/info_pkg_link.h"
#include "boot/asset_view.h"
#include "memory/kpoolmemmgr.h"
#include "memory/page_frame_state_mgr.h"
#include "memory/FreePagesAllocator.h"
#include "memory/phyaddr_accessor.h"
#include "memory/main_phyaddr_access_window.h"   // main_window_vbase / PHYACC_VA
#include "exec_env_detect.h"
#include "panic.h"
#include "arch/x86_64/mem_init.h"
#include "kcirclebufflogMgr.h"
#include "arch/x86_64/core_hardwares/primitive_gop.h"
#include "arch/x86_64/core_hardwares/PortDriver.h"
#include "unifont_embed.h"              // unifont_plane0（textConsole 内联字体）
#include "console/textConsole.h"
#include "util/OS_utils.h"
#include "debug/kptrace.h"
#include "log/init_printk.h"          // kernel 启动期日志面层（kio::kout 接替者）
#include "boot/boot_cfg.h"           // 启动期 override 字典
#include "boot/panic_v2.h"           // SMP panic 证据槽（per-CPU）
#include "arch/x86_64/core_hardwares/HPET.h"
#include "KImage_Introspection.h"

// ════════════════════════════════════════════════════════════════
// exec_env_prepare 实现
//
// 特殊约束（本文件独享，见 boot/exec_env_prepare.h）：
//   无 kout / 无输出子系统，失败一律 boot_halt 裸停机。
// ════════════════════════════════════════════════════════════════

static void boot_halt(loc_code_t loc);
static void init_panic_early_support(void);
static void init_output_subsystem(void);

// arg1 的本地快照：PhyAddrAccessor::Init 会把 main_window_vbase 重算成
// vbase - pbase（见 PhyAddrAccessor.cpp），之后无法再与入口交来的原始 arg1
// 逐字比对。init_panic_early_support 里要用它做「资产窗口 == arg1」硬校验。
static uint64_t s_handoff_window_vbase_arg1 = 0;

extern "C" void exec_env_prepare(init_to_kernel_header_v2* pkg_va, uint64_t window_vbase)
{
    // ── 消费侧纪律第 1 条（Docs/init_init/init_v4_init_tmp_table.md
    //    「补充：换乘参数 —— arg0 / arg1」）：入口第一件事就是落账 arg0/arg1。
    // E2 换表后 init 的 identical_window 已随低半消失，kernel 侧唯一可用的
    // 物理访问通道就是 arg1 给的这个高半窗口；所以在读包、读任何资产之前
    // 必须先让 PHYACC_VA 可用（main_window_vbase = arg1），否则后面一切
    // 「窗口 + PA」的换算都会算到非法地址上。
    s_handoff_window_vbase_arg1 = window_vbase;
    main_window_vbase = window_vbase;

    // ── 信息包：一次校验 + 只读视图，不依赖第一堆 ──
    // 与旧 link_init_to_kernel_header（原地把 offset 改写成指针）不同：
    // 只校验、不改写包内容；资产视图直接指向包内。
    // 包页状态是 page_state_t::transfer_package（不是 free），FPA 永不再
    // 分配，因此 name/data 指针在整机生命周期内有效，无需深拷贝。
    // 放在 kpoolmemmgr Init 之前：资产消费不再被"第一堆是否就绪"绑架。
    info_pkg_view pkg{};
    if (!info_pkg_validate(pkg_va, &pkg))
        boot_halt(SRC_LOC());
    if (!asset_view_init(&pkg))
        boot_halt(SRC_LOC());

    g_env = probe_env();
    GlobalKernelStatus = kernel_state::EARLY_BOOT;
    kpoolmemmgr_t::Init();

    // 一等字段：phymem_segments 复制到堆（该字段归 FPA 使用，不属于资产视图）
    logical_processor_count = pkg.hdr->logical_processor_count;
    phymem_segments_count = pkg.hdr->phymem_segment_count;

    // ── SMP panic 证据槽：堆 + 核数两件事一齐就绪的第一时刻 ──
    // 早于 APs_bringup，早于任何走 panic_v2 的路径；分配失败 fail-closed。
    if (logical_processor_count == 0) boot_halt(SRC_LOC());
    if (!panic_slots_init(logical_processor_count)) boot_halt(SRC_LOC());

    // 一等字段：phymem_segments 直接指向信息包内的表（transfer_package 页
    // 终身有效），零拷贝、零分配。包页只读纪律：本指针在 kernel 侧只读。
    phymem_segments = const_cast<phymem_segment*>(pkg.phymem_segments());
    if (phymem_segments_count != 0 && phymem_segments == nullptr)
        boot_halt(SRC_LOC());

    // 一等字段：free_segs_descriptors_table 由 page_frame_state_mgr::adopt 拷贝
    //           （索引式，无需堆中转；adopt 内部已解析进 intervals[]）

    // UART 基址：认领 init 交接的 "uart_base scalar"（0 = 无串口）。
    // 必须紧贴资产视图建立：serial_init_stage1 / init_printk 的 UART 后端 /
    // init_fatal 的裸写都读 g_uart_base_port，晚一步就可能对着错误端口轮询 LSR。
    // 校验口径收口在串口模块（serial_set_base_port）：0 或 1..0xFFFF 合法，
    // 其余按"无串口"fail-safe。
    {
        const asset_view_entry* e = asset_find(asset_names::uart_base);
        if (!e || e->kind != ASSET_KIND_SCALAR || e->desc_size != sizeof(uint64_t))
            boot_halt(SRC_LOC());     // 交接清单不完整 = 生产者/消费者分叉
        serial_set_base_port((uint32_t)*(const uint64_t*)e->data);
    }

    // 早期 panic 支撑：phyaddr_window / ksymmanager / HPET（先于输出子系统就绪，
    // 保证第一条可能崩溃即可调符号表 + 时间戳）
    init_panic_early_support();

    // /boot.cfg.blob：构造并发布已校验只读视图（fail-safe：缺失/损坏 → 视图为空，
    // 消费点回编译期默认）。时序：必须晚于 init_panic_early_support()
    // （PhyAddrAccessor 主窗口就绪）；构造静默（此时输出后端尚未上线）。
    boot_cfg_load();

    // 输出子系统初始化（资产 read/deal + 输出链路），统一收敛到独立函数
    init_output_subsystem();

    // 页框状态管理器收养：接管 init 穿越的 pages_arr 账本（mem_map）+ free_segs
    // 描述符。收养后本模块即持有权威物理页账本（state_set / state_query /
    // kind_check / idx_base_* / early_alloc 可用）；FPA 后续重建基于它
    // （intervals_view 全量区间只读视图，自行分桶折叠），不再有 BCB 位图交接。
    {
        const asset_view_entry* e = asset_find("pages_arr movable");
        if (!e) boot_halt(SRC_LOC());
        movable_file_entry_t pages_arr_file = *(const movable_file_entry_t*)e->data;
        // pages_arr 已改纯物理描述符（phase_3b 不再 KMMU 映射）：本模块内部
        // （page_frame_state_mgr::adopt）经主窗口把物理基址重链成 mem_map VA。
        // PhyAddrAccessor::Init 已在 init_panic_early_support 完成，窗口就绪。
        if (page_frame_state_mgr::adopt(&pages_arr_file,
                                        pkg.free_segs(),
                                        pkg.hdr->free_segs_count) != 0)
            boot_halt(SRC_LOC());
        init_printk("[exec_env_prepare] page_frame_state_mgr adopted: %lu free_segs descriptors",
                    (unsigned long)pkg.hdr->free_segs_count);
    }

    // ── 内存分配权杖交接：账本就绪 → FPA 接管物理页 → kpool 多堆上线 ──
    // 顺序不可换：
    //   1) FPA::Init 以 page_frame_state_mgr 账本为唯一真相，构造 BCB；
    //      结尾 early_alloc_close() 冻结账本快照（BCB 位图与账本从此同步推进）。
    //   2) multi_heap_enable 依赖 FPA 取 HCB 数组 / pbase→idx 表。
    // 两者都只经 PHYACC_VA 访问主窗口，不依赖 KMMU 重建；因此可以先把
    // 「完全内存分配之力」解锁，再让 mem_init 专心重建页表。
    {
        KURD_t mk = FreePagesAllocator::Init(FreePagesAllocator::BEST_FIT);
        if (error_kurd(mk)) boot_halt(SRC_LOC());
        mk = kpoolmemmgr_t::multi_heap_enable();
        if (error_kurd(mk)) boot_halt(SRC_LOC());
        init_printk("[exec_env_prepare] FPA + per-processor heaps online");
    }
    self_introspection_init();
}
// 早期 panic 支撑的对象存储：全局 C++ 构造被禁 → .bss + placement new。
//   - HPET_driver：readonly_timer（multi_heap_enable 之前就要可用，不能 new）
//   - RawFB：主 UEFI GOP framebuffer 包装
alignas(HPET_driver) static uint8_t g_hpet_driver_storage[sizeof(HPET_driver)];
alignas(RawFB_t) static uint8_t g_primary_rawfb_storage[sizeof(RawFB_t)];

// 早期 panic 支撑：phyaddr_window / ksymmanager / HPET
//   ① "phyaddr_window mem" → Kspace_phyaddr_access_window 全局落账（[0,dram_top)→高 VA
//      窗口）。它是二级重链的钥匙：包外纯物理资产（movable 等）经它把 phys 重链成内核
//      VA（见 Init_v3_string_tag_container.md §三.2），后续 PhyAddrAccessor 也依赖它。
//   ② "ksymbols movable" → movable_file_entry_t（纯物理描述符，init.elf 不做 KMMU 映射）。
//      应急：经 phyaddr_window 重链成 vm_interval 后 Init——panic 最早的符号表可得。
//   ③ "hpet_mmio mem" → readonly_timer（HPET）：kout 时间戳（now）与 ktime 依赖它。
// 本函数仍处摸黑阶段，失败一律 boot_halt 裸停机。
static void init_panic_early_support(void)
{
    // ① 二级重链基础：phyaddr_window 必须先于一切 phys→VA 换算落账
    {
        const asset_view_entry* e = asset_find("phyaddr_window mem");
        if (!e) boot_halt(SRC_LOC());
        Kspace_phyaddr_access_window = *(const vm_interval*)e->data;
        // 硬校验：资产算出的窗口基址必须等于换乘时交来的 arg1。
        // 为什么值得一条 boot_halt：arg1 是 kernel 侧一切「窗口 + PA」换算的
        // 唯一来源；若它与资产（init 实际建进高半的那个窗口）不一致，说明
        // 生产者/消费者对窗口的理解已经分叉，后面每一条物理访问都会歪到
        // 不相干的页上——早点裸停远比在别处以 #PF 现形好查。
        if (Kspace_phyaddr_access_window.vbase() != s_handoff_window_vbase_arg1)
            boot_halt(SRC_LOC());
        // 物理地址访问器：窗口从资产表落账后立即初始化主窗口直映射基址
        // （main_window_vbase / BASIC_interval）。pages_arr / log_buffer
        // 已改 movable（纯物理描述符，无 KMMU 映射），后续一切
        // phys→VA 均经窗口重链（含 page_frame_state_mgr 收养），必须先行。
        PhyAddrAccessor::Init(Kspace_phyaddr_access_window);
    }
    // ② ksymmanager：ksymbols 应急经 phyaddr_window 重链访问
    {
        const asset_view_entry* e = asset_find("ksymbols movable");
        if (!e) boot_halt(SRC_LOC());
        movable_file_entry_t sym = *(const movable_file_entry_t*)e->data;

        phyaddr_t sym_pbase = sym.base_ppn << 12;
        uint64_t  sym_bytes = align_up(sym.size, 4096);
        vm_interval ksym_iv = {
            .vpn    = (Kspace_phyaddr_access_window.vbase() + sym_pbase) >> 12,
            .ppn    = sym.base_ppn,
            .npages = sym_bytes >> 12,
            .access = KSPACE_RW_ACCESS,
        };
        if (ksymmanager::Init(&ksym_iv, sym.size) != 0)
            boot_halt(SRC_LOC());
    }
    // ③ readonly_timer：HPET MMIO 已由 init.elf KMMU 映射（vm_interval 含真实 VA）
    {
        const asset_view_entry* e = asset_find("hpet_mmio mem");
        if (!e) boot_halt(SRC_LOC());
        vm_interval hpet_iv = *(const vm_interval*)e->data;
        readonly_timer = new (g_hpet_driver_storage) HPET_driver();
        if (error_kurd(readonly_timer->Init(&hpet_iv)))
            boot_halt(SRC_LOC());
    }
}

// 输出子系统初始化：
//   ① 读取三个必需资产：ring_log / gop_framebuffer / gop_info
//     模式：asset_find 直读 → 调用方自拷（只读视图，无 deal 生命周期）
//   ② 输出链路：RawFB 就位 → textconsole → serial → kout
// 本函数仍处摸黑阶段，失败一律 boot_halt 裸停机。

// 主 RawFB 的对象存储与 HPET_driver 存储已在上方（init_panic_early_support 之前）
// 声明，确保早期 panic 路径先于 multi_heap_enable 可用。

static void init_output_subsystem(void)
{
    // 环转生：认领继承自 init.elf 的 ring_log blob，以本窗口 VA 重绑同一条 v2 环。
    // 真正的认领/重绑在 init_printk_bringup()（三后端就绪后、函数尾调用）。
    {
        const asset_view_entry* e = asset_find("gop_framebuffer mem");
        if (!e) boot_halt(SRC_LOC());
        vm_interval gop_fb = *(const vm_interval*)e->data;
        GlobalBasicGraphicInfoType gop_info = {};
        e = asset_find(asset_names::gop_info);   // "gop_info blob 0x20"
        if (!e) boot_halt(SRC_LOC());
        gop_info = *(const GlobalBasicGraphicInfoType*)e->data;

        // 把 UEFI 铺好的路接上：填 RawFB_t::Info → placement new 出主 FB。
        // 约束：此后任何 UEFI_inherited_gop_fb 使用者（textconsole 等）才可用。
        RawFB_t::Info fb_info = {};
        fb_info.width        = gop_info.horizentalResolution;
        fb_info.height       = gop_info.verticalResolution;
        fb_info.pitch_pixels = gop_info.PixelsPerScanLine;
        fb_info.format       = gop_info.pixelFormat;
        fb_info.fb_paddr     = gop_info.FrameBufferBase;
        fb_info.fb_vaddr     = gop_fb.vbase();
        if (fb_info.fb_vaddr == 0 || fb_info.width == 0 || fb_info.height == 0)
            boot_halt(SRC_LOC());
        UEFI_inherited_gop_fb = new (g_primary_rawfb_storage) RawFB_t(&fb_info);
    }

    {
        Vec2i font_vec = {.x = 8, .y = 16};   // unifont 半角格（内联 unifont，0~0x7F；2026-09-24 换装）
        if (error_kurd(textconsole_GoP::Init((const unsigned char*)unifont_plane0,
                                             font_vec, 0x00ffffffff, 0)))
            boot_halt(SRC_LOC());
        textconsole_GoP::Clear();
        serial_init_stage1();
    }

    // 三后端（环 / UART / GOP）就绪 → kernel.elf::init_printk 上位。
    // 此后启动期（入口 → create_first_kthread）一律走 init_printk（kio::kout 下线）。
    init_printk_bringup();
    init_printk("[uart] base=0x%lx (from uart_base asset)", (unsigned long)g_uart_base_port);
}

// 早期失败停机：exec_env_prepare 阶段无 kout，只能裸停机
static void boot_halt(loc_code_t loc) {
    (void)loc;
    asm volatile("cli; hlt");
    for (;;) asm volatile("hlt");
}
