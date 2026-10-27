#include "init/phase_3.h"
#include "abi/asset_names.h"
#include "arch/x86_64/abi/GS_complex.h"
#include "arch/x86_64/core_hardwares/HPET.h"
#include "firmware/gSTResloveAPIs.h"
#include "init/page_allocator_v2.h"
#include "init/init_fatal.h"
#include "init/initramfs_lookup.h"
#include "init/util/printk.h"
#include "init/util/ring_log.h"          // ring_log 对象（转生凭证对象区真相源）
#include "abi/kring_soul.h"              // DmesgRing_handoff
#include "init/init_linker_symbols.h"    // __init_ringlog_start / _end
#include "init/init_xsdt.h"              // g_init_xsdt_pbase（Phase 1a 全局定格）
#include "init/init_v4_adopt.h"          // init_va_to_pa（映像 VA → PA 唯一来源）
#include "init/util/stack_trace.h"       // init_trace::bind_ksymbols（异常取证符号表）

// ============================================================================
// p3b_ctx — 生产函数共享上下文（.rodata 表驱动前先立类型）
// ============================================================================
// 结构上刻意保留 root：一致性自检要用（P3 必须挂在 kernel_tmp_table 上，
// 否则 E2 换表会漏掉它的映射）。
struct p3b_ctx {
    mmu_root*          kernel_root;
    mmu_partition*     kernel_partition;   // 高半槽 256..511：四段 + 资产 + 窗口
    const BootInfoHeader_v2* header;
    const ctx_early_mem* em;
    ctx_intervals*     iv;
};

// ============================================================================
// 高半 VA 分配 + 映射 —— Phase 3b 唯一入口
// ============================================================================
// 旧的 g_va_alloc_base 手动 bump 已退场：VA 真源 = kernel_partition 的台账，
// 分配 = 在 arena 内做 gap search（跳过已映射/圈地区间），并按物理基址的
// 1GB/2MB 同余尽量对齐，见 mmu_partition::vbase_alloc_map。
// 出参 va_out 接收最终 VA（4K 对齐、canonical、落在 arena 内）。
static loc_code_t kpart_map(p3b_ctx& ctx, const char* name, phyaddr_t pbase,
                            uint64_t size, const pgaccess& acc, vaddr_t* va_out) {
    if (!va_out || size == 0 || (size & 0xFFF)) {
        init_printk("Phase 3b: %s: bad size %lx", name, (unsigned long)size);
        return SRC_LOC();
    }
    const vm_interval req = { .vpn    = 0,              // 0 = VA 哨兵：由分区来挑
                              .ppn    = pbase >> 12,
                              .npages = size >> 12,
                              .access = acc };
    vaddr_t va = 0;
    const loc_code_t rc = ctx.kernel_partition->vbase_alloc_map(req, &va);
    if (rc != 0) {
        init_printk("Phase 3b: %s: vbase_alloc_map fail loc=%lx", name,
                    (unsigned long)rc);
        return rc;
    }
    *va_out = va;
    return 0;
}

// ============================================================================
// Phase 3b 资产生产：集中登记表（.rodata 全局 const）
// ============================================================================
// 每个资产一行：多arg 名 + 生产函数（分配/映射/写 iv/登记一次完成）。
//   - 顺序 = 数组顺序（与分区台账解耦，仅决定登记次序）
//   - 可选资产（ksymbols/initramfs/GOP/HPET）找不到时生产函数打警告返回 0 跳过
//   - 硬错误（OOM / 预置缺失 / 分区 map 失败）返回 SRC_LOC()，由 init_main halt

// ---- FPA_bitmaps（mem）：kernel FPA::Init 的位图雕刻池，纯预留穿越 ----
//      池预算 = 3bit × 总空闲页（与 BCB 时代同款），从 page_allocator_v2 挖取并
//      pages_set(kernel_persisit) 钉住（kernel 侧 free_segs 不包含池页，不会双分配），
//      再清零。此处只映射 + 塞入资产，kernel FPA 在池上自行规划/雕刻自己的位图。
static loc_code_t build_fpa_bitmaps(p3b_ctx& ctx, const char* name) {
    const uint64_t total_pages = page_allocator_v2::total_page_count();
    uint64_t sz  = align_up((total_pages * 3 + 7) >> 3, 0x1000);   // 3bit × 总空闲页
    if (sz == 0) { init_printk("Phase 3b: fpa pool size 0"); return SRC_LOC(); }
    uint64_t npg = sz >> 12;
    phyaddr_t p  = page_allocator_v2::free_ram_explore(npg, 12);
    if (!p) { init_printk("Phase 3b: fpa pool OOM"); return SRC_LOC(); }
    if (page_allocator_v2::pages_set({p, sz}, page_state_t::kernel_persisit) != 0) return SRC_LOC();
    ksetmem_8((void*)(uint64_t)PHYACC_VA(p), 0, sz);   // 纯预留池清零：kernel FPA 自行雕刻
    asset_reg_add(name, new movable_file_entry_t{.base_ppn=p>>12,.size=sz });
    init_printk("Phase 3b: FPA_bitmaps(pool): p=0x%lx sz=%p", (unsigned long)p, (void*)sz);
    return 0;
}

// ---- pages_arr（mem）：page_allocator_v2 的 mem_map 状态数组缓冲，整体穿越 ----
//      mem_map 是唯一物理内存账本（1B/页，语义态 = page_state_t）。init() 内已 self-mark
//      kernel_persisit；此处只映射 + 塞入资产，kernel 收养后按语义态自建分配器。
static loc_code_t build_pages_arr(p3b_ctx& ctx, const char* name) {
    phyaddr_t p  = page_allocator_v2::get_mem_map_pbase();
    uint64_t  sz = align_up(page_allocator_v2::total_page_count(), 0x1000);  // sizeof(page)==1
    if (!p || sz == 0) { init_printk("Phase 3b: pages_arr not ready"); return SRC_LOC(); }
    uint64_t npg = sz >> 12;
    
    asset_reg_add(name, new movable_file_entry_t{.base_ppn=p>>12,.size=sz });
    init_printk("Phase 3b: pages_arr: p=0x%lx sz=0x%lx", (unsigned long)p, (unsigned long)sz);
    return 0;
}

// ---- ring_log（blob）：日志环转生凭证——活体对象 + 缓冲双区 claim + 物理描述 ----
//   转生语义（abi/kring_soul.h DmesgRing_handoff）：环不拷贝内容，kernel 经
//   phyaddr 窗口重链后直接读【活体】对象（odometer 随内存存活）。init 侧两件事：
//     ① claim：缓冲段（.ringlog，在自裁区间之外）+ 对象页（.bss，在自裁区间之内）
//        均置 kernel_persisit，作为 kernel 财产穿越；
//     ② 描述：登记对象/缓冲物理基址——v4 下映像 VA 与 PA 不再同一，
//        必须经 init_va_to_pa（账本 5 段）换算，&symbol 本身不是 PA。
//   对象页的存活由 phase_4.5 自裁「圈出」保证（见 phase_45_finalize）。
static loc_code_t build_ring_log(p3b_ctx& ctx, const char* name) {
    (void)ctx;
    const phyaddr_t buff_p  = init_va_to_pa((vaddr_t)&__init_ringlog_start);
    const uint64_t  buff_sz = (uint64_t)&__init_ringlog_end - (uint64_t)&__init_ringlog_start;
    const phyaddr_t obj_p   = init_va_to_pa((vaddr_t)&ring_log);
    const uint64_t  obj_sz  = (uint64_t)sizeof(ring_log);
    if (buff_sz == 0 || buff_p == 0 || obj_p == 0) {
        init_printk("Phase 3b: ring_log VA→PA 失败（buff=%p obj=%p）",
                    (void*)buff_p, (void*)obj_p);
        return SRC_LOC();
    }

    // ① claim 缓冲段（.ringlog，页对齐；本身在自裁区间之外，claim 后不会被回收）
    if (page_allocator_v2::pages_set({align_down(buff_p, 0x1000), align_up(buff_sz, 0x1000)},
                                     page_state_t::kernel_persisit) != 0) return SRC_LOC();
    // ① claim 对象页（.bss；phase_4.5 自裁会圈出它，见 phase_45_finalize）
    if (page_allocator_v2::pages_set({align_down(obj_p, 0x1000), align_up(obj_sz, 0x1000)},
                                     page_state_t::kernel_persisit) != 0) return SRC_LOC();

    // ② 转生凭证：物理地址描述（不做内容拷贝）
    asset_reg_add(name, new DmesgRing_handoff{
        .obj_pbase  = (uint64_t)obj_p,
        .obj_bytes  = obj_sz,
        .buff_pbase = (uint64_t)buff_p,
        .buff_bytes = buff_sz,
    });
    init_printk("Phase 3b: ring_log: obj=0x%lx(%lu) buff=0x%lx(%lu)",
                (unsigned long)obj_p, (unsigned long)obj_sz,
                (unsigned long)buff_p, (unsigned long)buff_sz);
    return 0;
}

// ---- symtable_file（movable）：probe + initramfs_lookup，纯物理描述符不做页表映射 ----
static loc_code_t build_ksymbols(p3b_ctx& ctx, const char* name) {
    uint64_t sym_in_ramfs_va = 0; uint64_t sym_sz = 0;
    if (ctx.em->ramfs_base) {
        // v4：ramfs_base 是 PA，经 init 世界窗口访问；lookup 返回值与 rh 同址空间（VA）
        auto* rh = (const initramfs_header*)(uint64_t)PHYACC_VA(ctx.em->ramfs_base);
        sym_in_ramfs_va = initramfs_lookup(rh, "/ksymbols.bin", &sym_sz);
    }
    if (sym_in_ramfs_va == 0 || sym_sz == 0) {
        init_printk("Phase 3b: ksymbols.bin not found");
        return 0;   // 可选资产，跳过
    }
    uint64_t sz  = align_up(sym_sz, 4096);
    uint64_t npg = sz >> 12;
    phyaddr_t p  = page_allocator_v2::free_ram_explore(npg, 21);
    if (!p) { init_printk("Phase 3b: sym OOM"); return SRC_LOC(); }
    // ksymbols = 从 initramfs 解包出的文件 → kernel_file_property
    if (page_allocator_v2::pages_set({p, sz}, page_state_t::kernel_file_property) != 0) return SRC_LOC();
    ksystemramcpy((void*)(uint64_t)sym_in_ramfs_va, (void*)(uint64_t)PHYACC_VA(p), sym_sz);
    asset_reg_add(name, new movable_file_entry_t{ .base_ppn = p >> 12, .size = sym_sz });
    // 异常取证：解包后的 ksymbols 同时给 init 自己的栈回溯用（只记物理描述，
    // 查表走 PHYACC_VA 窗口）。phase 3b 之前异常只有裸地址，属预期降级。
    init_trace::bind_ksymbols((uint64_t)p, sym_sz);
    init_printk("Phase 3b: symtable: p=0x%lx size=%lu", (unsigned long)p, (unsigned long)sym_sz);
    return 0;
}

// ---- initramfs_file（movable）：原位引用 UEFI 加载位置，不做页表映射 ----
static loc_code_t build_initramfs(p3b_ctx& ctx, const char* name) {
    if (ctx.em->ramfs_base && ctx.em->ramfs_size) {
        asset_reg_add(name, new movable_file_entry_t{ .base_ppn = ctx.em->ramfs_base >> 12,
                                                      .size     = ctx.em->ramfs_size });
        init_printk("Phase 3b: initramfs: p=%p size=%lu", (void*)ctx.em->ramfs_base, (unsigned long)ctx.em->ramfs_size);
    }
    return 0;
}

// ---- GOP 帧缓冲（mem 资产）：pass_through 扫描 + WC 映射 ----
// gop_info 结构体资产（GlobalBasicGraphicInfoType）在 init_main 登记（见 init_init.cpp）。
// 帧缓冲 VA 由 kernel_partition 分配（同余对齐 → 可上 2MB 页），映射记 WC。
static loc_code_t build_gop(p3b_ctx& ctx, const char* name) {
    const pass_through_device_info* pts =
        (const pass_through_device_info*)((const uint8_t*)ctx.header +
                                          ctx.header->pass_through_devices);
    for (uint64_t i = 0; i < ctx.header->pass_through_device_info_count; i++) {
        if (pts[i].device_info != PASS_THROUGH_DEVICE_GRAPHICS_INFO) continue;
        // specify_data 是包内 PA：经窗口换算（包在 DRAM，窗口可达）
        auto* gfx = (GlobalBasicGraphicInfoType*)PHYACC_VA((uint64_t)pts[i].specify_data);
        if (!gfx || gfx->FrameBufferBase == 0 || gfx->FrameBufferSize == 0) break;
        if (((uint64_t)gfx->FrameBufferBase & 0xFFF) != 0) {
            // 可选资产：基址不良宁可不映射（InitGop::Init 有同样的一关）
            init_printk("Phase 3b: GOP fb not 4K aligned: %p",
                        (void*)(uint64_t)gfx->FrameBufferBase);
            break;
        }
        // 帧缓冲区间资产（mem）：WC 映射，kernel 重映射用
        uint64_t fb_sz  = align_up(gfx->FrameBufferSize, 4096);
        uint64_t fb_npg = fb_sz >> 12;
        phyaddr_t fb_p  = (phyaddr_t)gfx->FrameBufferBase;
        vaddr_t fb_v    = 0;
        if (kpart_map(ctx, name, fb_p, fb_sz, KSPACE_RW_WC_ACCESS, &fb_v) != 0)
            return SRC_LOC();
        ctx.iv->arch_info.Gop_vbase = fb_v;
        asset_reg_add(name, new vm_interval{ .vpn = fb_v >> 12, .ppn = fb_p >> 12,
                                             .npages = fb_npg, .access = KSPACE_RW_WC_ACCESS });
        init_printk("Phase 3b: GOP fb: p=0x%lx v=0x%lx", (unsigned long)fb_p, (unsigned long)fb_v);

        // 过渡：iv.arch_info.gop_info 仍保留（v1 kernel 消费路径未迁移）
        ksystemramcpy(gfx, &ctx.iv->arch_info.gop_info, sizeof(*gfx));
        break;
    }
    return 0;
}

// ---- HPET MMIO（mem）：XSDT 扫描 + UC 映射 ----
// VA 由 kernel_partition 分配（MMIO 用 UC，与 WB 的常规资产不冲突）。
static loc_code_t build_hpet(p3b_ctx& ctx, const char* name) {
    if (g_init_xsdt_pbase) {
        // v4：XSDT 是 DRAM PA，经窗口访问；HPET MMIO 的 PA 不走窗口，
        // kpart_map 只把它作为数字映射进 kernel_partition（P3）。
        auto* xsdt = (const XSDT_Table*)(uint64_t)PHYACC_VA(g_init_xsdt_pbase);
        uint64_t ec = (xsdt->Header.Length - sizeof(ACPI_Table_Header)) / sizeof(uint64_t);
        for (uint64_t i = 0; i < ec; i++) {
            auto* hdr = (const ACPI_Table_Header*)(uint64_t)PHYACC_VA(xsdt->Entry[i]);
            if (!hdr) continue;
            if (*(const uint32_t*)hdr->Signature == HPET_SIGNATURE_UINT32) {
                auto* ht = (const HPET_Table*)(uint64_t)PHYACC_VA(xsdt->Entry[i]);
                phyaddr_t hp = ht->Base_Address;
                if (hp && (hp & 0xFFF) != 0) {
                    // 可选资产：地址不良宁可不映射
                    init_printk("Phase 3b: HPET MMIO not 4K aligned: %p", (void*)(uint64_t)hp);
                    hp = 0;
                }
                if (hp) {
                    vaddr_t hv = 0;
                    if (kpart_map(ctx, name, hp, 0x1000, KSPACE_RW_UC_ACCESS, &hv) != 0)
                        return SRC_LOC();
                    ctx.iv->arch_info.hpet_mmio = {.vpn = hv >> 12, .ppn = hp >> 12,
                                                   .npages = 1, .access = KSPACE_RW_UC_ACCESS};
                    asset_reg_add(name, new vm_interval{ .vpn = hv >> 12, .ppn = hp >> 12,
                                                         .npages = 1, .access = KSPACE_RW_UC_ACCESS });
                    init_printk("Phase 3b: HPET MMIO: p=%p v=%p", (void*)hp, (void*)hv);
                }
                break;
            }
        }
    }
    return 0;
}

// ---- conjunc_GSs（mem）：每个处理器一块 gs_complex_t ----
static loc_code_t build_gs_complexes(p3b_ctx& ctx, const char* name) {
    uint64_t total_bytes    = ctx.header->logical_processor_count * GS_COMPLEX_STRIDE;
    uint64_t npg            = total_bytes >> 12;   // GS_COMPLEX_STRIDE 已页对齐
    if (npg == 0) { init_printk("Phase 3b: gs size 0"); return SRC_LOC(); }
    phyaddr_t pbase         = page_allocator_v2::free_ram_explore(npg, 12);
    if (!pbase) { init_printk("Phase 3b: gs OOM"); return SRC_LOC(); }
    if (page_allocator_v2::pages_set({pbase, total_bytes}, page_state_t::kernel_persisit) != 0) return SRC_LOC();
    ksetmem_8((void*)(uint64_t)PHYACC_VA(pbase), 0, total_bytes);
    vaddr_t  vbase          = 0;
    if (kpart_map(ctx, name, pbase, total_bytes, KSPACE_RW_ACCESS, &vbase) != 0)
        return SRC_LOC();
    ctx.iv->arch_info.conjunc_GSs = {
        .vpn    = vbase >> 12,
        .ppn    = pbase >> 12,
        .npages = npg,
        .access = KSPACE_RW_ACCESS
    };
    asset_reg_add(name, new vm_interval{ .vpn = vbase >> 12, .ppn = pbase >> 12,
                                         .npages = npg, .access = KSPACE_RW_ACCESS });
    init_printk("Phase 3b: conjunc_GSs: vaddr=%p paddr=%p size=0x%lx",
                (void*)(uint64_t)vbase, (void*)(uint64_t)pbase, (unsigned long)(npg << 12));
    return 0;
}

// ---- hardware stacks（mem）：物理区间穿越 + 高半 RW 粗映射 ----
//     整体按 RW 粗映射进 kernel_partition（与 gs_complexes 等 mem 资产一致）；
//     guard 页的不映射铁律由 kernel 侧精细映射阶段落实（先 kspace_vm_table
//     圈地再逐栈跳过 guard）——init 侧这张粗表只是过渡态。
static loc_code_t build_hdstacks(p3b_ctx& ctx, const char* name) {
    uint64_t stack_stride   = sizeof(per_processor_hardware_stack_t);  // 含 5 guard 页
    uint64_t total_phys     = ctx.header->logical_processor_count * stack_stride + 4096;  // + 尾 guard
    uint64_t hd_pages       = total_phys >> 12;
    phyaddr_t hd_pbase      = page_allocator_v2::free_ram_explore(hd_pages, 12);
    if (!hd_pbase) { init_printk("Phase 3b: hdstacks OOM"); return SRC_LOC(); }
    if (page_allocator_v2::pages_set({hd_pbase, hd_pages << 12}, page_state_t::kernel_persisit) != 0) return SRC_LOC();
    vaddr_t  hd_vbase       = 0;
    if (kpart_map(ctx, name, hd_pbase, total_phys, KSPACE_RW_ACCESS, &hd_vbase) != 0)
        return SRC_LOC();
    // 过渡：arch_info 字段同步（vbase 不再为 0，v1 kernel 的 hw_stacks 获得真实 VA）
    ctx.iv->arch_info.hdstacks_interval_pbase  = hd_pbase;
    ctx.iv->arch_info.hdstacks_4kbpgs_count    = hd_pages;
    ctx.iv->arch_info.hdstacks_interval_vbase  = hd_vbase;
    asset_reg_add(name, new vm_interval{ .vpn = hd_vbase >> 12, .ppn = hd_pbase >> 12,
                                         .npages = hd_pages, .access = KSPACE_RW_ACCESS });
    init_printk("Phase 3b: hdstacks: paddr=0x%lx vaddr=%p pages=%lx",
                (unsigned long)hd_pbase, (void*)(uint64_t)hd_vbase, (unsigned long)hd_pages);
    return 0;
}

// ---- high_window / Kspace_phyaddr_access_window（mem）：[0, dram_top) → 1GB 对齐高 VA ----
//     不是恒等映射！将整个物理地址区间映射到内核高位空间（1GB 对齐），
//     供 kernel.elf 的 PhyAddrAccessor / 页表重建时访问任意物理地址。
//     pbase = 0（窗口从物理 0 起），VA 由 kernel_partition 按 1GB 同余挑，
//     这样整段能吃到 1GB 大页。
//     ⚠ v4：这个窗口【只归 kernel 用】（kernel 入口的 arg1）；init 自己的
//     运行期窗口是 loader 交付的 init_main_window（g_phy_window_vbase = arg1，
//     init_main 第一句定格、全程不变），这里【不得】再改写全局。
static loc_code_t build_phyaddr_window(p3b_ctx& ctx, const char* name) {
    phyaddr_t top = ctx.em->dram_top;
    if (top == 0) { init_printk("Phase 3b: dram_top is 0"); return SRC_LOC(); }
    uint64_t  sz  = align_up(top, 0x40000000ULL);
    vaddr_t   v   = 0;
    if (kpart_map(ctx, name, 0, sz, KSPACE_RW_ACCESS, &v) != 0) return SRC_LOC();
    init_printk("Phase 3b: high_window(kern): [0,%p) at %p (init window=%p 不切换)",
                (void*)top, (void*)v, (void*)g_phy_window_vbase);
    asset_reg_add(name, new vm_interval{ .vpn = v >> 12, .ppn = 0,
                                         .npages = sz >> 12, .access = KSPACE_RW_ACCESS });
    return 0;
}

// ---- XSDT 基址（scalar）：XSDT 物理基址标量穿越 ----
// 架构标量资产，无区间/无映射。kernel.elf 侧在 mem_init::assets_remap 遍历到
// 时初始化 g_xsdt_base（gAcpiVaddrSapceMgr.Init / acpimgr 消费）。
// 全局 g_init_xsdt_pbase 可能为 0（ACPI 2.0 缺失，init_io_and_mmu 已打 WARN），
// 此时照常登记 0 值标量。
static loc_code_t build_xsdt(p3b_ctx& ctx, const char* name) {
    (void)ctx;   // 数据源是 Phase 1a 的全局，不再经 em 传递
    uint64_t* copy = new uint64_t(g_init_xsdt_pbase);
    if (!copy) return SRC_LOC();
    if (!asset_reg_add(name, copy)) {
        init_printk("Phase 3b: asset dup: xsdt_pbase");
        return SRC_LOC();
    }
    init_printk("Phase 3b: xsdt_pbase(scalar): 0x%lx", (unsigned long)g_init_xsdt_pbase);
    return 0;
}

// ---- 集中登记表（.rodata 全局 const）：注册顺序 = 数组顺序 ----
static const struct {
    const char* name;
    loc_code_t (*build)(p3b_ctx&, const char*);
} k_p3b_assets[] = {
    { asset_names::fpa_bitmaps,     build_fpa_bitmaps },
    { asset_names::pages_arr,       build_pages_arr },
    { asset_names::ring_log,        build_ring_log },
    { asset_names::ksymbols,        build_ksymbols },
    { asset_names::initramfs,       build_initramfs },
    { asset_names::gop_framebuffer, build_gop },
    { asset_names::hpet_mmio,       build_hpet },
    { asset_names::gs_complexes,    build_gs_complexes },
    { asset_names::hdstacks,        build_hdstacks },
    { asset_names::phyaddr_window,  build_phyaddr_window },
    { asset_names::xsdt_pbase,      build_xsdt },
};
static constexpr uint64_t k_p3b_asset_count =
    sizeof(k_p3b_assets) / sizeof(k_p3b_assets[0]);

// ============================================================================
// Phase 3b (串行): 高半资产（kernel_partition = P3）+ 架构信息收集 → 产出进资产容器
// ============================================================================
// v4：不再有 init_partition / 低段 transient 恒等映射——init 世界的窗口来自
// loader 的 init_tmp_table（P1），E2 由 P2 全量深拷贝带走（能力保留换表）。
// 返回 loc_code_t（0 成功）；内部失败 return SRC_LOC()，由 init_main init_fatal。
// ctx_intervals 经 out-param 输出（过渡；资产本体已在容器内，iv 供 info_fill/4.5 过渡用）。
loc_code_t phase_3b(mmu_root* kernel_root, mmu_partition* kernel_partition,
                    vaddr_t kernel_vaddr_top,
                    const BootInfoHeader_v2* header, const ctx_early_mem* em,
                    ctx_intervals* iv_out) {
    ctx_intervals iv = {};

    init_printk("Phase 3b: start...");

    // ---- 一致性自检：P3 必须挂在 kernel_tmp_table 上 ----
    // E2 只写一次 CR3（kernel_tmp_table 的根），P3 的映射挂错根会在换表后
    // 集体蒸发——这里把错误拦在建表期，不留给换表后的第一条指令。
    if (!kernel_root || !kernel_partition ||
        kernel_partition->root() != kernel_root) {
        init_printk("Phase 3b: mmu mismatch (P3 not on kernel_tmp_table)");
        return SRC_LOC();
    }

    // ---- P3 arena：[四段最高 VA(2MB 对齐), 2^48) ----
    // 高半 VA 分配此后全部走 vbase_alloc_map 的 gap search（真源 = 分区台账）。
    {
        const loc_code_t arc = kernel_partition->set_arena(kernel_vaddr_top,
                                                           (vaddr_t)(1ULL << 48));
        if (arc != 0) {
            init_printk("Phase 3b: set_arena fail loc=%lx top=%p",
                        (unsigned long)arc, (void*)kernel_vaddr_top);
            return arc;
        }
    }

    // XSDT 基址（架构标量；全局 g_init_xsdt_pbase 由 Phase 1a 定格，HPET 生产
    // 函数与 build_xsdt 都读它；标量资产由 build_xsdt 登记穿越，kernel 侧
    // mem_init::assets_remap 落账 g_xsdt_base）
    iv.arch_info.XSDT_base = g_init_xsdt_pbase;

    // ---- 集中注册：.rodata 表驱动，逐资产生产 + 登记 ----
    p3b_ctx ctx = { kernel_root, kernel_partition, header, em, &iv };
    for (uint64_t i = 0; i < k_p3b_asset_count; i++) {
        loc_code_t rc = k_p3b_assets[i].build(ctx, k_p3b_assets[i].name);
        if (rc != 0) return rc;
    }

    init_printk("Phase 3b: done (kernel window asset built; init window=%p 全程不变)",
                (void*)g_phy_window_vbase);
    *iv_out = iv;
    return 0;
}
