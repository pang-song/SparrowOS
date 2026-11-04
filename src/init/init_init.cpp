#include "abi/boot.h"
#include "abi/asset_names.h"
#include "init/init_asset_registry.h"
#include "init/page_allocator_v2.h"
#include "init/occupied_property_table.h"
#include "init/pages_alloc.h"
#include "init/util/textConsole.h"
#include "init/util/printk.h"
#include "init/util/bsp_identity.h"
#include "init/util/ring_log.h"
#include "init/util/init_boot_cfg.h"
#include "init/rowhammer/rh_config.h"
#include "init/util/leave_with_log.h"
#include "init/util/smbios_scan.h"      // Phase 1a：SMBIOS → 平台事实资产
#include "init/util/hpet_early.h"
#include "init/util/init_time.h"        // init_tsc_probe（TSC invariant/标定横幅）
#include "initramfs/fs_format.h"
#include "arch/x86_64/core_hardwares/serial_port.h"   // 三端共用轮询串口（基址/初始化）
#include "init/init_fatal.h"
#include "init/init_linker_symbols.h"
#include "16x32AsciiCharacterBitmapSet.h"
#include "init/core_hardwares/init_gop.h"
#include "init/init_v4_adopt.h"          // T1 adopt / init_va_to_pa / 旧根释放
#include "efi.h"                         // EFI_SYSTEM_TABLE / EFI_CONFIGURATION_TABLE（GOP 透传取值）
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/abi/GS_complex.h"
#include "arch/x86_64/abi/msr_offsets_definitions.h"
#include "arch/x86_64/cpuid_intel.h"
#include "arch/x86_64/abi/pt_regs.h"
#include "arch/x86_64/boot.h"          // x86_specify_init_to_kernel_info
#include "firmware/gSTResloveAPIs.h"   // RSDP_struct, ACPI_20_TABLE_GUID
#include "init/init_xsdt.h"            // g_init_xsdt_pbase（Phase 1a 全局定格）
#include "memory/memory_base.h"
#include "init/init_phase_ctx.h"
#include "init/phase_3.h"
#include "init/panic_prepare.h"
#include "init/init_heap_v3.h"
void wrmsr_func(uint32_t offset, uint64_t value)
{
    uint32_t value_high=(value>>32)&0xffffffff, value_low=value&0xffffffff; 
    asm volatile("wrmsr"
                 :
                 : "c" (offset),
                   "a" (value_low),
                   "d" (value_high));
}
extern "C" void init_jump_to_kernel(x64_standard_context_v2* ctx);
// ============================================================================
// 前向声明 & 常量
// ============================================================================
#define OS_INVALID_PARAMETER (-5)
#define OS_ACPI_NOT_FOUNED   (-6)
#define OS_OUT_OF_MEMORY     (-7)
#define OS_SUCCESS           0

// 入口在 gs_complex_load_gdt_tss + iretq 中实现（替代 shift_kernel）
// 初始 RFLAGS（与 create_kthread 一致）：IF=1, IOPL=0, 保留位 1
static constexpr uint64_t KERNEL_INIT_RFLAGS = 0x002;

// 全局 magic
static constexpr uint64_t INIT_TO_KERNEL_MAGIC = 0x494E494B524E4C48ULL; // "INIKRNLH"

// ============================================================================
// 运行期物理访问窗口（声明见 init/kernel_mmu.h；PHYACC_VA(pa) = 它 + pa）
// ============================================================================
// v4：init_main 第一句把 E1 的 arg1（loader 建好的 init_main_window vbase）写进
// 这里，此后【全程不再切换】——E2 是能力保留换表（kernel_tmp_table 的低半 P2 =
// P1 全量深拷贝，窗口 / MMIO / 映像都带走）。kernel 的窗口是另一份全局
// （P3 高半的 Kspace_phyaddr_access_window 资产），本变量绝不改指向它。
// 放在文件级全局是刻意的：全局裸指针零动态初始化，不违反"禁止全局 C++ 构造"纪律。
vaddr_t g_phy_window_vbase = 0;
uint64_t g_initramfs_pa = 0;   // initramfs 物理基址（Phase 2.5 定格）

// ── BSS: 堆位图 ──
// flat bitmap: 1 bit = 8B，2MB 堆 → 2MB/8 = 262144 bits = 32KB
static constexpr uint64_t HEAP_BITMAP_BITS  = 1ull << 18;   // 262144
static constexpr uint64_t HEAP_BITMAP_BYTES = HEAP_BITMAP_BITS / 8;
alignas(64) static uint8_t s_heap_bitmap[HEAP_BITMAP_BYTES];

// XSDT 物理基址：boot 期单次解析、跨阶段只读（声明与理由见 init/init_xsdt.h）
phyaddr_t g_init_xsdt_pbase = 0;

// UART 基址的 handoff 描述：init_main 入口把 loader 包字段定格进 g_uart_base_port，
// 这里保存同一值的 8B 形态（"scalar" 路由要求 desc = uint64_t），供 Phase 4 序列化。
// 文件级静态：生命周期覆盖 Phase 4，且不落 init 栈（asset_reg_add 会检查栈区间）。
static uint64_t s_uart_base_desc = 0;

// ============================================================================
// Phase 1a: XSDT 打捞（摸黑段，整机生命周期内只解析一次）
// ============================================================================
// 原 init_memory_early 里真正属于"打捞"的只有这一段：从 gST 的 ConfigurationTable
// 取出 ACPI 2.0 RSDP，再拿到 XSDT 物理基址。结果落全局 g_init_xsdt_pbase。
//
// v4 非恒等窗口下的访问纪律：gST_ptr / ConfigurationTable / VendorTable / XSDT
// 本身都是 DRAM 里的地址（PA），一律经窗口 PHYACC_VA 换算后解引用。打捞一次、
// 定格成 PA，后续消费者（hpet_early / phase 3b / 穿越给 kernel 的标量资产）
// 只读这个 PA，不再重复爬表。
static void XSDT_prase(const BootInfoHeader_v2* header) {
    g_init_xsdt_pbase = 0;
    if (!header || !header->gST_ptr) {
        init_printk("XSDT: gST unavailable");
        return;
    }

    auto* st = (EFI_SYSTEM_TABLE*)PHYACC_VA(header->gST_ptr);
    // UEFI 恒等世界里的裸指针（= PA）：ct 与 VendorTable 同样要过窗口
    auto* ct  = (EFI_CONFIGURATION_TABLE*)PHYACC_VA((uint64_t)st->ConfigurationTable);
    UINTN n   = st->NumberOfTableEntries;
    const EFI_GUID acpi20 = ACPI_20_TABLE_GUID;
    const uint8_t* g1 = (const uint8_t*)&acpi20;
    for (uint64_t i = 0; i < n; i++) {
        const uint8_t* g2 = (const uint8_t*)&ct[i].VendorGuid;
        bool match = true;
        for (size_t b = 0; b < sizeof(EFI_GUID); b++)
            if (g1[b] != g2[b]) { match = false; break; }
        if (match) {
            auto* rsdp = (RSDP_struct*)PHYACC_VA((uint64_t)ct[i].VendorTable);
            if (rsdp && rsdp->Revision >= 2) {
                g_init_xsdt_pbase = rsdp->XsdtAddress;
                break;
            }
        }
    }

    if (g_init_xsdt_pbase)
        init_printk("XSDT at phys 0x%lx", (unsigned long)g_init_xsdt_pbase);
    else
        init_printk("ACPI 2.0 XSDT not found");
}

// ============================================================================
// Phase 1b: 物理内存底座 + T1 adopt（顺序不可变，且在此之前不得发任何页）
// ============================================================================
// 只做"物理事实表 + 收养 loader 页表世界"：
//   basic_allocator::Init（清洗）→ dram_top 对账 → 账本校验 + walk + DFS →
//   occ 四类登记 → pages_set_from_table → page_allocator_v2::init。
// 不碰任何 MMIO / 输出设备（那在 T1 实例化之后的 init_main 里做）。
static ctx_early_mem init_memory_base(const BootInfoHeader_v2* header) {
    ctx_early_mem em = {};

    // 2b. basic_allocator 自举：包内 48B 规范化描述符数组（offset 相对包头，
    //     arg0 直读）→ 冻结 pure view（唯一物理事实表）
    const EFI_MEMORY_DESCRIPTORX64* mm =
        (const EFI_MEMORY_DESCRIPTORX64*)((const uint8_t*)header + header->memory_map_ptr);
    int r = basic_allocator::Init(const_cast<EFI_MEMORY_DESCRIPTORX64*>(mm),
                                  header->memory_map_entry_count);
    if (r != 0) { init_printk("basic_allocator::Init failed: %x", (unsigned)r); init_fatal::halt(SRC_LOC()); }

    // 2c. T1 adopt 第一步：账本 6 条校验（名字 / 三条硬约束 / 活动区 / 重叠）。
    //     只读包与页表，不发页——放在 dram_top 对账之前，让对账能带上窗口口径。
    if (init_ledger_adopt(header) != 0) init_fatal::halt(SRC_LOC());

    // 2d. dram_top 对账：清洗后复算 vs 包字段（loader ↔ init 交叉校验，不等 halt；
    //     窗口 npages<<12 == dram_top 已在 adopt 里验过）
    uint64_t segcnt = 0;
    phymem_segment* view = basic_allocator::get_pure_memory_view(&segcnt);
    if (!view || segcnt == 0) {
        init_printk("get_pure_memory_view failed"); init_fatal::halt(SRC_LOC());
    }
    em.dram_top = 0;
    for (uint64_t i = 0; i < segcnt; i++) {
        if (view[i].type != PHY_MEM_TYPE::freeSystemRam) continue;
        uint64_t end = view[i].start + view[i].size;
        if (end > em.dram_top) em.dram_top = end;
    }
    if (em.dram_top != header->dram_top) {
        init_printk("dram_top 对账失败: 包字段=0x%lx init 复算=0x%lx —— halt",
                    (unsigned long)header->dram_top, (unsigned long)em.dram_top);
        init_fatal::halt(SRC_LOC());
    }
    init_printk("dram_top: 包字段=0x%lx 复算=0x%lx MATCH (window=0x%lx)",
                (unsigned long)header->dram_top, (unsigned long)em.dram_top,
                (unsigned long)g_init_ledger.window.byte_cnt());

    // 2e. T1 adopt 第二步：walk 校验 + DFS 页表页（含根页，PS 叶子不下降）。
    //     DFS 发现的页表页直接落进占用声明单（kernel_pgtable）——
    //     否则清洗后它们在 init 眼里是空闲页，随时会被发出去（D4 的坑）。
    occupied_property_table occ;
    init_pgtable_dfs_info_t dfs = {};
    if (init_tmptable_walk_check_and_dfs(&dfs, &occ) != 0) init_fatal::halt(SRC_LOC());

    // 2f. occ 四类登记（顺序不可变：先声明 → 回灌 EFI 链表 → 挖缓冲并物化）
    //     语义态：init 的临时财产（不穿越，4.5 归还 free）→ init_tmp_property；
    //     页表页已由 DFS 登记为 kernel_pgtable（见上）。
    //     ① 账本 5 段的 ppn（映像物理不连续——破坏性分段加载，逐段登记）
    for (int s = 0; s < 5; s++) {
        const vm_interval& v = g_init_ledger.image[s];
        if (occ.regist(v.pbase(), v.byte_cnt(), page_state_t::init_tmp_property) != 0) {
            init_printk("occ: 映像段[%d] pa=0x%lx +0x%lx 登记失败",
                        s, (unsigned long)v.pbase(), (unsigned long)v.byte_cnt());
            init_fatal::halt(SRC_LOC());
        }
    }
    //     ② loader 包本体（pa = arg0 - arg1；[align_down(pa), align_up(pa+total_size))）
    const uint64_t pkg_pa = (uint64_t)header - g_phy_window_vbase;
    const uint64_t pkg_lo = align_down(pkg_pa, 4096);
    const uint64_t pkg_hi = align_up(pkg_pa + header->total_size, 4096);
    if (pkg_pa + header->total_size > header->dram_top) {
        init_printk("occ: 包 [0x%lx,+%u) 超出 init_main_window [0,0x%lx)",
                    (unsigned long)pkg_pa, (unsigned)header->total_size,
                    (unsigned long)header->dram_top);
        init_fatal::halt(SRC_LOC());
    }
    if (occ.regist(pkg_lo, pkg_hi - pkg_lo, page_state_t::init_tmp_property) != 0) {
        init_printk("occ: bootinfo 包 [0x%lx,0x%lx) 登记失败",
                    (unsigned long)pkg_lo, (unsigned long)pkg_hi);
        init_fatal::halt(SRC_LOC());
    }
    //     ③ loaded files（跳过 ELF_REAL_LOAD——那是按图索骥，不连续驻留）
    uint64_t lf_reg = 0;
    {
        const loaded_file_entry* files =
            (const loaded_file_entry*)((const uint8_t*)header + header->loaded_files);
        for (uint64_t i = 0; i < header->loaded_file_count; i++) {
            if (files[i].file_type == LOADED_FILE_ENTRY_TYPE_ELF_REAL_LOAD) continue;
            const uint64_t raw = (uint64_t)files[i].raw_data;
            if (raw == 0) {
                // 契约：BINARY / ELF_NO_LOAD 必须携带连续物理基址；NULL 只允许
                // 出现在 ELF_REAL_LOAD（已在上一行跳过）——出现即 loader 违约。
                init_printk("occ: loaded_file[%lu] (%s) raw_data==0 但类型非 REAL_LOAD",
                            (unsigned long)i, files[i].file_name);
                init_fatal::halt(SRC_LOC());
            }
            const uint64_t lo  = align_down(raw, 4096);
            const uint64_t hi  = align_up(raw + files[i].file_size, 4096);
            if (occ.regist(lo, hi - lo, page_state_t::init_tmp_property) != 0) {
                init_printk("occ: loaded_file[%lu] [0x%lx,0x%lx) 登记失败",
                            (unsigned long)i, (unsigned long)lo, (unsigned long)hi);
                init_fatal::halt(SRC_LOC());
            }
            lf_reg++;
        }
    }
    //     ④ 页表页（DFS 已登记）——低 1MB 不登记：硬件事实，已在冻结 pure view
    //        之前落成 OS_RESERVED_MEMORY，mem_map 根本不覆盖那些页。
    init_printk("occ: 映像段=5(0x%lx pages) 包=%lu pages loaded_files=%lu 页表页=%lu",
                (unsigned long)(g_init_ledger.image[0].npages +
                                g_init_ledger.image[1].npages +
                                g_init_ledger.image[2].npages +
                                g_init_ledger.image[3].npages +
                                g_init_ledger.image[4].npages),
                (unsigned long)((pkg_hi - pkg_lo) >> 12),
                (unsigned long)lf_reg, (unsigned long)dfs.page_count);

    // 2g. 回灌 EFI 链表：唯一目的是让 pages_alloc 别把 mem_map 缓冲挖进上述区间。
    //     basic_allocator 不转生，只认"占位"，故统一 OS_KERNEL_DATA 即可。
    if (basic_allocator::pages_set_from_table(occ) != 0) {
        init_printk("pages_set_from_table failed"); init_fatal::halt(SRC_LOC());
    }

    // 2h. page_allocator_v2 —— 可穿越页级分配器（分配职责唯一来源）
    //     init(occ) 内部：挖缓冲（经窗口访问）→ 补登缓冲自身 → 按声明单物化 mem_map。
    if (page_allocator_v2::init(occ) != 0) {
        init_printk("page_allocator_v2::init failed"); init_fatal::halt(SRC_LOC());
    }
    init_printk("page_allocator_v2 up: managed=%lx free=%lx mem_map@0x%lx",
                (unsigned long)page_allocator_v2::total_page_count(),
                (unsigned long)page_allocator_v2::free_page_count(),
                (unsigned long)page_allocator_v2::get_mem_map_pbase());

    init_printk("Phase 1b: memory base ready, free pages=%lu",
                (unsigned long)page_allocator_v2::free_page_count());
    return em;
}

// ============================================================================
// Phase 2.5: initramfs 原位锚定（不再高位搬迁）
// ============================================================================
// 旧版 relocate_initramfs 把 initramfs 从 UEFI 加载处搬到 BCB 新分配区。
// 现改为直接引用 UEFI 加载位置 + mark_used 钉住：loaded 文件已在 Phase 1b 的
// 声明单里登记为 init_tmp_property，此处把 initramfs 升格为 kernel_file_property
// （状态演化，不是重复声明——声明单在 Phase 1b 结束就析构了，这里是 mem_map 上的
// 状态覆盖）。
static void initramfs_mark_used(const BootInfoHeader_v2* header, ctx_early_mem* em) {
    const loaded_file_entry* files =
        (const loaded_file_entry*)((const uint8_t*)header + header->loaded_files);
    const loaded_file_entry* ramfs = nullptr;
    for (uint64_t i = 0; i < header->loaded_file_count; i++) {
        if (strcmp_in_kernel(files[i].file_name, "\\initramfs.img") == 0) {
            ramfs = &files[i];
            break;
        }
    }
    if (!ramfs || ramfs->raw_data == 0) {
        init_printk("initramfs not loaded");
        em->ramfs_base = 0;
        em->ramfs_size = 0;
        return;
    }

    em->ramfs_base = (uint64_t)ramfs->raw_data;   // PA
    em->ramfs_size = align_up(ramfs->file_size, 4096);
    g_initramfs_pa = em->ramfs_base;              // 供晚到的业务入口按路径取文件

    // 语义态提交：initramfs = kernel_file_property（VFS 消化后可转 user_file）。
    // 防御性页对齐（raw_data 起点/大小不保证 4K 对齐），对齐后覆盖区间 ⊇ 资产区间。
    const phyaddr_t ramfs_lo = em->ramfs_base & ~0xFFFull;
    const phyaddr_t ramfs_hi = (em->ramfs_base + em->ramfs_size + 0xFFFull) & ~0xFFFull;
    if (page_allocator_v2::pages_set({ramfs_lo, ramfs_hi - ramfs_lo},
                                     page_state_t::kernel_file_property) != 0) {
        init_printk("initramfs pages_set failed");
        em->ramfs_base = 0;
        em->ramfs_size = 0;
        return;
    }
    init_printk("initramfs in-place: base=0x%lx size=0x%lx",
                (unsigned long)em->ramfs_base, (unsigned long)em->ramfs_size);
}

// ============================================================================
// Phase 4 (串行): 构建 init_to_kernel_header_v2（extern，定义在 info_fill.cpp）
// ============================================================================
// 签名：分区台账 / iv 已移除（v2 不需要——一等字段只剩 phymem_segments /
// properties_table / free_segs_descriptors_table，其余全部走资产注册表）。
extern phyaddr_t build_init_to_kernel_header(
    phyaddr_t                pkt_pbase,
    uint64_t                 pkt_pages,
    const BootInfoHeader_v2* header,
    phymem_segment*          seg_view,
    uint64_t                 seg_count);

// ============================================================================
// Phase 4.5 (自裁 → E2 换表 → 释放旧根 → gs_complex_load_gdt_tss → iretq)
// ============================================================================
// kernel_root_pa：kernel_tmp_table 的根表物理基址。init_root_pa：被换下的
// init_tmp_table 根（换表后立即 DFS 释放）。两者都刻意按值传入而不是传对象指针
// ——对象是构造期工具，4.5-0 自裁会把 init 堆翻回 free；根 PA 必须在自裁**之前**
// 取到调用点的局部变量再交进来（旧写法在自裁后才取根 PA，属 use-after-free）。
static void phase_45_finalize(phyaddr_t kernel_root_pa, phyaddr_t init_root_pa,
                              phyaddr_t info_pbase, const ctx_intervals* iv,
                              uint64_t entry_vaddr, const BootInfoHeader_v2* header) {
    // ── E2 换乘参数：arg0 / arg1（D2 拍板，见
    //    Docs/init_v2/init_v4_init_tmp_table.md「补充：换乘参数 —— arg0 / arg1」）──
    //   arg0 = 包在 kernel 世界页表下的 VA = kernel_window_vbase + info_pbase
    //   arg1 = kernel 世界窗口基址（kernel 自己的 Kspace_phyaddr_access_window，
    //          phase_3b 建进 P3 高半）——kernel 入口的唯一窗口来源。
    // 注意 kernel 窗口与 init 窗口（g_phy_window_vbase = arg1_of_E1，P2 已带走）
    // 是两份互不相干的全局，各用各的。
    const asset_entry_t* win = g_asset_registry->read(asset_names::phyaddr_window);
    if (!win || !win->data) init_fatal::halt(SRC_LOC());
    const uint64_t kernel_window_vbase = ((const vm_interval*)win->data)->vbase();
    if (kernel_window_vbase == 0) init_fatal::halt(SRC_LOC());
    const uint64_t pkt_va = kernel_window_vbase + (uint64_t)info_pbase;
    init_printk("Phase 4.5: E2 handoff args: arg0(pkt_va)=%p arg1(window_vbase)=%p"
                " (pkt_pa=%p)",
                (void*)pkt_va, (void*)kernel_window_vbase, (void*)(uint64_t)info_pbase);

    // 4.5-0: 自裁——init.elf 的财产不穿越。
    //   移交资产（注册表 + pages_arr 账本）不含 init.elf 自身信息，kernel 无从
    //   回收 init 镜像与 bootinfo 包；故 init 在移交账本里抹除这两个区域，
    //   归还为可用页。归还 = pages_set(_, free) 翻状态，不改映射——init 仍在其上
    //   执行直至跳转完成。
    //   v4：映像物理不连续（账本 5 段），自裁按【账本 PA 区间 ∩ 自裁 VA 区间】
    //   逐段换算；ring_log 对象页用 init_va_to_pa 换算后圈出，保持 kernel_persisit。
    {
        const phyaddr_t ring_pa = init_va_to_pa((vaddr_t)&ring_log);
        const phyaddr_t keep_lo = align_down(ring_pa, 0x1000);
        const phyaddr_t keep_hi = align_up(ring_pa + sizeof(ring_log), 0x1000);

        auto erase_pa_range = [keep_lo, keep_hi](phyaddr_t lo, phyaddr_t hi) -> uint64_t {
            uint64_t erased = 0;
            for (phyaddr_t p = lo; p < hi; p += 0x1000) {
                if (p >= keep_lo && p < keep_hi) continue;   // 圈出：ring_log 对象页保活
                if (page_allocator_v2::pages_set({p, 0x1000}, page_state_t::free) == 0)
                    erased++;
            }
            return erased;
        };

        uint64_t erased = 0;
        // ① 映像 5 段：与自裁 VA 区间 [text_start, heap_end) 相交的部分。
        //    ringlog 缓冲段（heap_end 之外）不在此列——phase_3b 已置 kernel_persisit。
        const vaddr_t kill_lo = (vaddr_t)&__init_text_start;
        const vaddr_t kill_hi = (vaddr_t)&__init_heap_end;
        for (int s = 0; s < 5; s++) {
            const vm_interval v = g_init_ledger.image[s];   // 逐段取局部拷贝
            const vaddr_t lo = v.vbase();
            const vaddr_t hi = lo + v.byte_cnt();
            const vaddr_t klo = (lo > kill_lo) ? lo : kill_lo;
            const vaddr_t khi = (hi < kill_hi) ? hi : kill_hi;
            if (klo >= khi) continue;
            erased += erase_pa_range(v.pbase() + (klo - lo), v.pbase() + (khi - lo));
        }
        // ② loader bootinfo 包本体
        const uint64_t pkg_pa = (uint64_t)header - g_phy_window_vbase;
        erased += erase_pa_range(align_down(pkg_pa, 0x1000),
                                 align_up(pkg_pa + header->total_size, 0x1000));
        init_printk("Phase 4.5: self-eliminated: image runs + bootinfo pkg erased "
                    "(%lu pages; ring_log object page fenced)", erased);
    }

    // 4.5-1: E2 换表（能力保留）：kernel_tmp_table 的低半 P2 = P1 的全量深拷贝，
    // init 的窗口 / MMIO / 映像在换表后依然有效，g_phy_window_vbase 不切换。
    const phyaddr_t root = kernel_root_pa;
    init_printk("Phase 4.5: E2: CR3 <- 0x%lx (init window=%p 保留)",
                (unsigned long)root, (void*)g_phy_window_vbase);
    asm volatile("sfence");
    asm volatile("mov %0, %%cr3" :: "r"(root) : "memory");

    // 换表【立即】DFS 旧根 init_tmp_table 并释放其全部页表页（含根页）：
    // P2 是新页表页，旧表已无引用；kernel 的 BFS 从 kernel_tmp_table 出发，
    // 看不到这棵树——不在这里释放就是永久泄漏。
    init_tmptable_release(init_root_pa);

    // 4.5-2: 构建所有处理器的 GDT/TSS 到 GS 复合体
    {
        vaddr_t gs_base  = iv->arch_info.conjunc_GSs.vbase();
        vaddr_t hdstack_base_vaddr= iv->arch_info.hdstacks_interval_vbase;
        wrmsr_func(msr::syscall::IA32_GS_BASE,gs_base);//提前给bsp加载好gs
        wrmsr_func(msr::syscall::IA32_KERNEL_GS_BASE,gs_base);//提前给bsp加载好gs
        // kernel 包只能经 kernel 窗口的 VA（arg0）访问——不能拿 info_pbase 当指针
        //（init 自己的窗口虽仍在，但 kernel 入口只认 arg0/arg1）。
        uint32_t  pcount   = ((init_to_kernel_header_v2*)pkt_va)->logical_processor_count;
        constexpr TSSDescriptorEntry ktss = {
            .limit = sizeof(TSSentry), .base0 = 0, .base1 = 0,
            .type = 0x9, .zero = 0, .dpl = 0, .p = 1,
            .limit1 = (sizeof(TSSentry) - 1) >> 16,
            .avl = 0, .reserved = 0, .g = 0, .base2 = 0, .base3 = 0, .reserved2 = 0
        };
        for (uint32_t p = 0; p < pcount; p++) {
            gs_complex_t* cx = (gs_complex_t*)(uint64_t)(gs_base + p * GS_COMPLEX_STRIDE);
            per_processor_hardware_stack_t* st = (per_processor_hardware_stack_t*)(hdstack_base_vaddr+p*sizeof(per_processor_hardware_stack_t));
            cx->stacks_ptr=st;
            vaddr_t st_va=reinterpret_cast<vaddr_t>(st);
            cx->slots[PROCESSOR_ID_GS_INDEX]=p;
            // GDT 条目
            cx->gdt[K_cs_idx]    = kspace_CS_entry;
            cx->gdt[K_ds_ss_idx] = kspace_DS_SS_entry;
            cx->gdt[U_cs_idx]    = userspace_CS_entry;
            cx->gdt[U_ds_ss_idx] = userspace_DS_SS_entry;
            // TSS 描述符 + 基址 → kernel 高半 VA
            vaddr_t tss_va = reinterpret_cast<vaddr_t>(&cx->tss);
            cx->tss_descriptor = ktss;
            cx->tss_descriptor.base0 = (uint32_t)tss_va & 0xFFFF;
            cx->tss_descriptor.base1 = (tss_va >> 16) & 0xFF;
            cx->tss_descriptor.base2 = (tss_va >> 24) & 0xFF;
            cx->tss_descriptor.base3 = tss_va >> 32;
            // TSS 栈指针 → hdstacks 内嵌栈顶部
            cx->tss.rsp0   = st_va+RSP0_BOTTOM_OFF;
            cx->tss.ist[0] = 0;
            cx->tss.ist[1] = st_va+IST1_BOTTOM_OFF;
            cx->tss.ist[2] = st_va+IST2_BOTTOM_OFF;
            cx->tss.ist[3] = st_va+IST3_BOTTOM_OFF;
            // stacks_ptr + slot[0]
            cx->stacks_ptr = st;
            cx->slots[PROCESSOR_RSP0_STACK_BTM_IDX] = cx->tss.rsp0 ;
        }
        init_printk("Phase 4.5: prepare %u GS complexes", (unsigned)pcount);
    }
    // 4.5-3: 加载 BSP 的 GDT + TSS（上一步已完全构建，此步仅 LGDT+LTR）
    {
        gs_complex_t* bsp_cx = (gs_complex_t*)(uint64_t)(iv->arch_info.conjunc_GSs.vbase());
        init_printk("Phase 4.5: LGDT+LTR: complex @ 0x%lx", (unsigned long)(uint64_t)bsp_cx);
        gs_complex_load_gdt_tss(bsp_cx);
    }
    
    // 4.5-4: init_jump_to_kernel — 用 BSP 的 rsp0 栈构建 x64_standard_context 后跳入 kernel.elf
    {
        // entry_vaddr：phase_3a out-param 直出（init 内部消费，不进资产注册表/handoff 包）

        // kernel_entry_stack 已废弃，改用 BSP GS 复合体内嵌的 rsp0 栈
        gs_complex_t* bsp = (gs_complex_t*)(uint64_t)iv->arch_info.conjunc_GSs.vbase();
        vaddr_t bsp_rsp0  = bsp->tss.rsp0;
        // 与 create_kthread 同款帧，区别：RDI=arg0(包 VA)、RSI=arg1(kernel 世界
        // 窗口基址)、RFLAGS=KERNEL_INIT_RFLAGS。两个参数的分工与消费纪律见
        // Docs/init_v2/init_v4_init_tmp_table.md「补充：换乘参数 —— arg0 / arg1」。
        x64_standard_context_v2 ctx = {};
        ctx.rdi                     = pkt_va;
        ctx.rsi                     = kernel_window_vbase;
        ctx.core_ctx.idtctx.iret.rip        = entry_vaddr;
        ctx.core_ctx.idtctx.iret.cs         = K_cs_idx << 3;
        ctx.core_ctx.idtctx.iret.rflags     = KERNEL_INIT_RFLAGS;
        ctx.core_ctx.idtctx.iret.rsp        = bsp_rsp0;
        ctx.core_ctx.idtctx.iret.ss         = K_ds_ss_idx << 3;
        init_printk("Phase 4.5: init_jump_to_kernel: entry=%p rsp=%p arg0=%p arg1=%p",
                    (void*)(uint64_t)entry_vaddr, (void*)(uint64_t)bsp_rsp0,
                    (void*)pkt_va, (void*)kernel_window_vbase);
        init_jump_to_kernel(&ctx);
    }
}

// ============================================================================
// init_main — 主入口（E1：rdi = arg0 包 VA，rsi = arg1 init 窗口 vbase）
// ============================================================================
extern "C" void init_main(uint64_t header_va, uint64_t window_vbase) {
    // ── E1 契约第一句：定格运行期物理窗口（arg1）。此后全程不再切换——
    //    E2 是能力保留换表（P2 = P1 全量深拷贝，init 窗口 / MMIO / 映像都带走）。
    g_phy_window_vbase = window_vbase;
    const BootInfoHeader_v2* header = (const BootInfoHeader_v2*)header_va;

    // ── 裁决 C：uart_base_port 是权威值（固件可设置），必须在第一次串口输出
    //    之前定格。校验口径收口在串口模块（serial_set_base_port）：0 或
    //    1..0xFFFF 合法，其余一律按"无串口"处理（与全局 0 哨兵一致：PC 上
    //    不存在合法 UART@0，宁可不写也绝不去轮询不存在端口的 LSR 位）。
    serial_set_base_port(header->uart_base_port);

    // ── Phase 0（摸黑段）：堆 → UART → 日志环 → XSDT 打捞。
    //    堆必须最先：basic_allocator / 占用声明单 / 页表台账节点都 new 在堆上。
    //    内存底座失败则在 init_memory_base 内部 halt；
    //    XSDT 找不到 = ACPI 2.0 缺失，属正常（全局保持 0），不 halt。
    uint64_t heap_sz = (uint64_t)&__init_heap_end - (uint64_t)&__init_heap_start;
    g_init_heap.linktime_init((vaddr_t)&__init_heap_start,
                              (uint32_t)heap_sz,
                              (vaddr_t)s_heap_bitmap);
    serial_port_init();   // 无串口（全局==0）时函数内部直接跳过
    init_ring_bind((void*)&__init_ringlog_start,
                   (uint64_t)&__init_ringlog_end - (uint64_t)&__init_ringlog_start);

    // ── 资产树（handoff 清单）在 Phase 0 出生 ──
    //   只依赖 init 堆（链接期 arena，上面刚 linktime_init），不依赖页表/分区，
    //   所以技术上可以在这一步构造。为什么必须提前：
    //   Phase 1b 的 init_memory_base 会回收 UEFI 的 BootServices / 运行时内存，
    //   而 SMBIOS 一类的固件事实就住在那里（UEFI 2.9 §2.3）。打捞窗口在回收之前，
    //   打捞完就想就地登记成资产——否则只能"先暂存 .bss、后补登"，多一层拷贝。
    g_asset_registry = new init_asset_registry_t();

    init_printk("======== init_v4 E1: arg0(pkg_va)=%p arg1(window_vbase)=%p ========",
                (void*)header_va, (void*)window_vbase);
    if (g_uart_base_port)
        init_printk("uart: base=0x%x（包字段权威值）", (unsigned)g_uart_base_port);
    else
        init_printk("uart: 无串口（包字段=0x%x），日志只剩环+屏",
                    (unsigned)header->uart_base_port);

    // ── BSP 身份（日志第一屏）──
    //    init 只跑一个核，但那颗核是**固件选出来的**：两次启动可能落在不同的
    //    APIC ID 上（P 核/E 核）。后续所有与吞吐相关的实验（行锤）都要拿这次
    //    的身份做比对基线，所以它必须早于任何测量出现。只看 CPUID，不做校准。
    bsp_identity_report(header->logical_processor_count);

    XSDT_prase(header);

    // ── Phase 1a：SMBIOS 打捞（与 XSDT 同一个窗口）──
    //   必须早于下面的 Phase 1b：init_memory_base 会回收 UEFI 的 BootServices /
    //   运行时内存，而 SMBIOS 表就可能在那些类型里（UEFI 2.9 §2.3）。
    //   解析结果逐字段登记成资产（machine_* / board_* / dram_*），
    //   Phase 4 由 info_fill 序列化进包，kernel 启动时认领。
    //   失败不 halt：平台事实缺失只影响可观测性，不配拖垮启动。
    smbios_facts_publish(header);

    // ── Phase 1b：内存底座 + T1 adopt（登记顺序不可变，此前不发任何页）──
    init_printk("======== Phase 1b: memory base + T1 adopt ========");
    ctx_early_mem em = init_memory_base(header);

    // ── T1 实例化：init_tmp_root（adopt CR3 根）+ P1[64..255] ──
    //    对象住 init_main 栈上（构造期工具，用到 phase_4.5 换表为止）；
    //    台账节点走 init 堆（已就绪）。
    loc_code_t mmu_rc = 0;
    const phyaddr_t init_root_pa = read_cr3_pa();
    mmu_root init_tmp_root(init_root_pa, &mmu_rc);   // adopt：内部校验 PML4[256..511] 全空
    if (mmu_rc != 0) {
        init_printk("T1: init_tmp_root adopt fail loc=%lx (cr3=0x%lx)",
                    (unsigned long)mmu_rc, (unsigned long)init_root_pa);
        init_fatal::halt(SRC_LOC());
    }
    // [0..63] loader 蹦床（foreign）、[256..511] 高半必须空（F2，ctor 已验）——
    // adopt 成功后同样标 foreign，防后续误 claim
    if (init_tmp_root.mark_foreign(0, 63) != 0 ||
        init_tmp_root.mark_foreign(256, 511) != 0) {
        init_printk("T1: mark_foreign fail");
        init_fatal::halt(SRC_LOC());
    }
    mmu_partition P1(&init_tmp_root, 64, 255, &mmu_rc);
    if (mmu_rc != 0) {
        init_printk("T1: P1 claim fail loc=%lx", (unsigned long)mmu_rc);
        init_fatal::halt(SRC_LOC());
    }
    // 台账 = adopt_entry（只登记不建表——loader 的表已在）：映像 5 段 + 窗口；
    // guard 洞走 reserve（地址空洞没有页表，台账显式占位防被当空闲）。
    for (int s = 0; s < 5; s++) {
        if (P1.adopt_entry(g_init_ledger.image[s]) != 0) {
            init_printk("T1: P1 adopt_entry image[%d] fail", s);
            init_fatal::halt(SRC_LOC());
        }
    }
    if (P1.reserve((vaddr_t)&__init_stack_guard_lo_start, 0x1000) != 0 ||
        P1.reserve((vaddr_t)&__init_stack_guard_hi_start, 0x1000) != 0) {
        init_printk("T1: guard reserve fail");
        init_fatal::halt(SRC_LOC());
    }
    if (P1.adopt_entry(g_init_ledger.window) != 0) {
        init_printk("T1: P1 adopt_entry window fail");
        init_fatal::halt(SRC_LOC());
    }
    // arena = [align_up(映像末端, 2MB), 128T)；窗口是其中一段已映射区间，
    // vbase_alloc_map 的 gap search 会跳过它。
    const vaddr_t p1_arena_base = align_up(g_init_ledger.image_end, 0x200000ULL);
    if (P1.set_arena(p1_arena_base, (vaddr_t)(128ULL << 40)) != 0) {
        init_printk("T1: P1 set_arena fail [%p,128T)", (void*)p1_arena_base);
        init_fatal::halt(SRC_LOC());
    }
    init_printk("T1: root=0x%lx P1[64..255] adopted (5 image + 2 guards + window)"
                " arena=[%p,%p)",
                (unsigned long)init_root_pa, (void*)p1_arena_base,
                (void*)(128ULL << 40));

    // ── MMIO 自映射（D6：FB 按 WC、HPET 按 UC）：认领 P1 之后、GOP 之前 ──
    GlobalBasicGraphicInfoType* gfx = nullptr;
    vaddr_t fb_va = 0, hpet_va = 0;
    {
        const pass_through_device_info* pts =
            (const pass_through_device_info*)((const uint8_t*)header +
                                              header->pass_through_devices);
        for (uint64_t i = 0; i < header->pass_through_device_info_count; i++) {
            if (pts[i].device_info != PASS_THROUGH_DEVICE_GRAPHICS_INFO)
                continue;
            // specify_data 是包内 PA（包在 DRAM，窗口可达）；FrameBufferBase 是 MMIO PA，
            // 禁止 arg1 + pa——单独映射后再用。
            gfx = (GlobalBasicGraphicInfoType*)PHYACC_VA((uint64_t)pts[i].specify_data);
            if (gfx && gfx->FrameBufferBase && gfx->FrameBufferSize &&
                (gfx->FrameBufferBase & 0xFFF) == 0) {
                const vm_interval req = { .vpn    = 0,          // 0 = VA 哨兵：由分区来挑
                                          .ppn    = gfx->FrameBufferBase >> 12,
                                          .npages = align_up((uint64_t)gfx->FrameBufferSize, 0x1000) >> 12,
                                          .access = KSPACE_RW_WC_ACCESS };
                if (P1.vbase_alloc_map(req, &fb_va) != 0) {
                    init_printk("MMIO selfmap: FB vbase_alloc_map fail");
                    init_fatal::halt(SRC_LOC());
                }
                init_printk("MMIO selfmap: FB p=0x%lx sz=0x%lx -> v=%p (WC)",
                            (unsigned long)gfx->FrameBufferBase,
                            (unsigned long)gfx->FrameBufferSize, (void*)fb_va);
            }
            break;
        }
    }
    const phyaddr_t hpet_pa = init_hpet_discover_pa();   // XSDT 经窗口爬，PA 出参
    if (hpet_pa && (hpet_pa & 0xFFF) != 0) {
        init_printk("MMIO selfmap: HPET PA 0x%lx 非 4K 对齐，放弃映射（无时基）",
                    (unsigned long)hpet_pa);
    }
    if (hpet_pa && (hpet_pa & 0xFFF) == 0) {
        const vm_interval req = { .vpn = 0, .ppn = hpet_pa >> 12, .npages = 1,
                                  .access = KSPACE_RW_UC_ACCESS };
        if (P1.vbase_alloc_map(req, &hpet_va) != 0) {
            init_printk("MMIO selfmap: HPET vbase_alloc_map fail");
            init_fatal::halt(SRC_LOC());
        }
        init_printk("MMIO selfmap: HPET p=0x%lx -> v=%p (UC)",
                    (unsigned long)hpet_pa, (void*)hpet_va);
    }

    // ── 输出设备 / 时基（全部使用自映射 VA；没有 rebind——D8 已结案，
    //    E2 换表后 P1 的映射被 P2 全量带走，输出链前后同一套指针）──
    if (gfx) InitGop::Init(gfx, fb_va);
    init_textconsole::Init(
        (const unsigned char*)ter16x32_data, {16, 32}, 0xFFFFFFFF, 0xFF000000);
    init_hpet_early(hpet_va);   // hpet_va == 0 → 静默跳过
    init_printk("Phase 1: I/O ready (GOP fb=%p HPET=%p)",
                (void*)fb_va, (void*)hpet_va);

    // ── TSC 能力探测（invariant / TSC-deadline / 频率源）：一行自述横幅 ──
    //    位置纪律：必须在 init_hpet_early 之后（校准兜底要用 HPET），
    //    在一切测量/落盘之前（rowhammer 与 r8169 都用它；sink 落盘时
    //    这行已经在环里，于是「这份日志的时基是什么」可自证）。
    //    缺能力只降级记账，不 halt —— 见 init_time.h 的头注释。
    (void)init_tsc_probe();

    // ── Phase 2.5：initramfs 原位 mark_used（升格 kernel_file_property）──
    initramfs_mark_used(header, &em);

    // /boot.cfg：复用 kernel.elf 的 boot/boot_cfg.h 线格式（键名/id 不复制）。
    // 只落地 init 消费的 init.leave_with_log*；失败保持默认，不影响启动。
    if (em.ramfs_base != 0) {
        init_boot_cfg_load(
            (const initramfs_header*)PHYACC_VA(em.ramfs_base));

        // 行锤实验**自己的**参数文件（/raw_hampper_reasearch.cfg）：
        // 与 boot_cfg 同时机读、但语义完全不同 —— boot_cfg 是启动期契约，
        // 这份是实验旋钮（网多大/打多久/用哪个变体）。解析成 POD 存起来，
        // 不保留指向 initramfs 窗口的指针（那块内存的寿命不归我们管）。
        // 只在 boot_cfg 的总闸为 1 时才可能被真正用到，但读它本身零成本，
        // 而且"这次启动的参数是什么"越早落定越好。
        rh_cfg_load((const initramfs_header*)PHYACC_VA(em.ramfs_base));
    }

    // ── T2：kernel_tmp_table（新根）+ P2（P1 全量深拷贝）+ P3（私有高半）──
    //    三对象都在 init_main 栈上；4.5-0 自裁后不得再解引用（根 PA 提前取出）。
    init_printk("======== T2: kernel_tmp_table + P2 clone ========");
    const uint64_t free_before_clone = page_allocator_v2::free_page_count();
    mmu_root kernel_tmp_table(0, &mmu_rc);          // create：自建 PML4（kernel_pgtable）
    if (mmu_rc != 0) {
        init_printk("T2: kernel_tmp_table create fail loc=%lx", (unsigned long)mmu_rc);
        init_fatal::halt(SRC_LOC());
    }
    // P2 = P1 的全量深拷贝（image + reserved + window + MMIO，逐条目 map，
    // guard 洞保持 not-present，绝不合并相邻条目）——E2 是能力保留换表的前提。
    mmu_partition P2(P1, &kernel_tmp_table, &mmu_rc);
    if (mmu_rc != 0) {
        init_printk("T2: P2 clone fail loc=%lx", (unsigned long)mmu_rc);
        init_fatal::halt(SRC_LOC());
    }
    // P1 暂不封印：leave_with_log 在 Phase 4 之后还要用 P1 临时映射 NVMe MMIO
    // （当前 CR3 = init_tmp_table；P2/P3 在 kernel_tmp_table 里，E2 之前不可见）。
    // 临时映射全部 unmap 后再 P1.seal()，见 Phase 4 之后。
    P2.seal();   // P2 在 E2 之后不得再 map/unmap——它永不再改，提前封印
    init_printk("T2: P2 clone done (8 entries: image5+window+2 guards)"
                " new_pgtable_pages=%lu (free %lu -> %lu)",
                (unsigned long)(free_before_clone - page_allocator_v2::free_page_count()),
                (unsigned long)free_before_clone,
                (unsigned long)page_allocator_v2::free_page_count());
    mmu_partition P3(&kernel_tmp_table, 256, 511, &mmu_rc);   // kernel 私有高半
    if (mmu_rc != 0) {
        init_printk("T2: P3 claim fail loc=%lx", (unsigned long)mmu_rc);
        init_fatal::halt(SRC_LOC());
    }
    init_printk("T2: kernel_tmp=0x%lx P2[64..255] P3[256..511]",
                (unsigned long)kernel_tmp_table.get_root());

    // ── 资产树已在 Phase 0 构造（见 init_main 开头），此处不再构造 ──

    // UART 基址 → "uart_base scalar" 资产（0 = 无串口）。
    // kernel 不允许写死 COM1：它在 exec_env_prepare 的资产表 pour 之后立即认领
    // 本资产，再据此初始化/打印串口。值在 init_main 入口已由 loader 包字段定格。
    {
        s_uart_base_desc = (uint64_t)g_uart_base_port;
        if (!asset_reg_add(asset_names::uart_base, &s_uart_base_desc)) {
            init_printk("asset dup: uart_base");
            init_fatal::halt(SRC_LOC());
        }
    }

    // BootInfoHeader 的 GOP 元信息 → 资产表（gop_info 结构体，通用 blob：尺寸随名字
    // 携带 0x20 = sizeof(GlobalBasicGraphicInfoType)）。纯 boot 信息提取，不依赖
    // 分区/iv，注册表就绪即可登记。
    if (gfx) {
        GlobalBasicGraphicInfoType* gop_copy = new GlobalBasicGraphicInfoType(*gfx);
        if (!asset_reg_add(asset_names::gop_info, gop_copy)) {
            init_printk("asset dup: gop_info");
            init_fatal::halt(SRC_LOC());
        }
    }

    uint64_t entry_vaddr = 0;
    vaddr_t  kernel_vaddr_top = 0;   // phase_3a 产出 → phase_3b 的 P3 arena 起点
    init_printk("======== Phase 3a: load kernel.elf ========");
    if (phase_3a_load_kernel(&P3, &em, header, &entry_vaddr,
                             &kernel_vaddr_top) != 0) init_fatal::halt(SRC_LOC());
    ctx_intervals iv;
    if (phase_3b(&kernel_tmp_table, &P3, kernel_vaddr_top, header, &em, &iv) != 0)
        init_fatal::halt(SRC_LOC());

    // ── Phase 3c：panic 世界预铺（MVP）──
    //   必须在 Phase 4 建包之前：bbs PA / panic 窗口基址是 packet 一等字段。
    //   必须在 E2 之前：panic_table / kernel_tmp 低位蹦床映射 / 映像装载都要
    //   在 init 世界还有分配能力时完成。
    init_printk("======== Phase 3c: prepare panic world ========");
    if (phase_4_panic_prepare(&kernel_tmp_table, &em, header) != 0)
        init_fatal::halt(SRC_LOC());


    // Phase 4: 构建 v2 信息包
    // 包物理页由 page_allocator_v2 分配（free_ram_explore + pages_set 提交），
    // 语义态 transfer_package 入账穿越——kernel 收养 mem_map 后即知这些页被占用，
    // 且状态语义明确指向"交接信息包"（与普通持久元数据区分）。
    init_printk("======== Phase 4: build info package ========");
    uint64_t segcnt = 0;
    phymem_segment* pure_view = basic_allocator::get_pure_memory_view(&segcnt);
    constexpr uint64_t PKT_PAGES = 8;   // v2 含 free_segs_descriptors_table，8 页预算
    phyaddr_t pkt = page_allocator_v2::free_ram_explore(PKT_PAGES, 12);
    if (!pkt) { init_printk("pkt OOM"); init_fatal::halt(SRC_LOC()); }
    if (page_allocator_v2::pages_set({pkt, PKT_PAGES * 4096},
                                     page_state_t::transfer_package) != 0) {
        init_printk("pkt pages_set failed"); init_fatal::halt(SRC_LOC());
    }
    ksetmem_8((void*)PHYACC_VA(pkt), 0, PKT_PAGES * 4096);   // 包缓冲经窗口清零

    if (!build_init_to_kernel_header(pkt, PKT_PAGES, header, pure_view, segcnt)) {
        init_printk("build_init_to_kernel_header failed"); init_fatal::halt(SRC_LOC());
    }

    init_printk("Phase 4: info_pkt: paddr=%p pages=%u phymem_segments=%lu processors=%u",
                (void*)(uint64_t)pkt, (unsigned)PKT_PAGES, (unsigned long)segcnt,
                (unsigned)header->logical_processor_count);

    // init.leave_with_log=1 时，把 ring_log 复制一份到目标 RavenFS volume。
    // 必须发生在 self-eliminate / E2 之前：ring_log 活体与 P1 MMIO 能力此刻都还有效。
    // init_leave_with_log 内部会关 DMAR、枚举/初始化全部 NVMe，返回前全部关机。
    init_leave_with_log(P1, header->logical_processor_count);

    // NVMe 临时 MMIO 映射已全部解除；P1 台账到此冻结（E2 后随旧根退役）。
    P1.seal();

    // Phase 4.5
    // 根 PA 必须在 4.5-0 自裁（发生在 phase_45_finalize 内部）**之前**取出：
    // 那之后对象/堆都不允许再解引用（旧写法在自裁后才取根 PA，是 use-after-free）。
    init_printk("======== Phase 4.5: self-eliminate + E2 switch ========");
    const phyaddr_t kernel_root_pa = kernel_tmp_table.get_root();
    const phyaddr_t init_root_pa2  = init_tmp_root.get_root();
    if (kernel_root_pa == 0 || init_root_pa2 == 0) {
        init_printk("root PA lost (kernel=0x%lx init=0x%lx)",
                    (unsigned long)kernel_root_pa, (unsigned long)init_root_pa2);
        init_fatal::halt(SRC_LOC());
    }
    phase_45_finalize(kernel_root_pa, init_root_pa2, pkt, &iv, entry_vaddr, header);
    init_fatal::halt(SRC_LOC());
}
