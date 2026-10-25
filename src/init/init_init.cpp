#include "abi/boot.h"
#include "abi/asset_names.h"
#include "init/load_kernel.h"
#include "init/init_asset_registry.h"
#include "init/page_allocator_v2.h"
#include "init/occupied_property_table.h"
#include "init/pages_alloc.h"
#include "init/util/textConsole.h"
#include "init/util/printk.h"
#include "init/util/ring_log.h"
#include "init/util/hpet_early.h"
#include "init/core_hardwares/PortDriver.h"
#include "init/init_fatal.h"
#include "init/init_linker_symbols.h"
#include "16x32AsciiCharacterBitmapSet.h"
#include "init/core_hardwares/init_gop.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/abi/GS_complex.h"
#include "arch/x86_64/abi/msr_offsets_definitions.h"
#include "arch/x86_64/cpuid_intel.h"
#include "arch/x86_64/abi/pt_regs.h"
#include "arch/x86_64/boot.h"          // x86_specify_init_to_kernel_info
#include "firmware/gSTResloveAPIs.h"   // RSDP_struct, ACPI_20_TABLE_GUID
#include "arch/x86_64/init/page_table.h"// modify_access
#include "memory/memory_base.h"
#include "init/init_phase_ctx.h"
#include "init/phase_3.h"
#include "init/init_heap_v3.h"
#include "sys/io.h"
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
// VA 分配器状态（唯一保留的文件级全局）
// ============================================================================
// g_va_alloc_base 定义见下方（Phase 3b 注释块前），声明在 init/phase_3.h

// ── BSS: 堆位图 ──
// flat bitmap: 1 bit = 8B，2MB 堆 → 2MB/8 = 262144 bits = 32KB
static constexpr uint64_t HEAP_BITMAP_BITS  = 1ull << 18;   // 262144
static constexpr uint64_t HEAP_BITMAP_BYTES = HEAP_BITMAP_BITS / 8;
alignas(64) static uint8_t s_heap_bitmap[HEAP_BITMAP_BYTES];
uint64_t va_alloc(uint64_t size,uint8_t align_log2){
    if (align_log2 < 12) {
        align_log2 = 12;
    }
    if(g_va_alloc_base==0)return 0;
    uint64_t alignment = 1ULL << align_log2;
    uint64_t res=align_down(g_va_alloc_base, alignment);
    g_va_alloc_base += size;
    return res;
}
// ============================================================================
// Phase 1: 输出器 + 堆
// ============================================================================
static loc_code_t init_io_and_heap(BootInfoHeader* header) {
    // 初始化 V3 伴侣堆 (BCB-based, 单线程, 无锁)
    uint64_t heap_sz = (uint64_t)&__init_heap_end - (uint64_t)&__init_heap_start;
    g_init_heap.linktime_init((vaddr_t)&__init_heap_start,
                              (uint32_t)heap_sz,
                              (vaddr_t)s_heap_bitmap);
    // pass-through: 初始化 GOP
    for (uint64_t i = 0; i < header->pass_through_device_info_count; i++) {
        if (header->pass_through_devices[i].device_info == PASS_THROUGH_DEVICE_GRAPHICS_INFO) {
            auto* gfx = (GlobalBasicGraphicInfoType*)header->pass_through_devices[i].specify_data;
            InitGop::Init(gfx);
            break;
        }
    }
    init_textconsole::Init(
        (const unsigned char*)ter16x32_data, {16, 32}, 0xFFFFFFFF, 0xFF000000);
    serial_init_stage1();

    // 摸黑时基：HPET（phase1 已在恒等映射下，直接爬 ACPI + 编程；失败静默）
    init_hpet_early(header);
    // 日志环：.ringlog 段（2M）绑定后背靠 DmesgRingBuffer_v2
    // 长度用【段符号相减】算——INIT_RING_SIZE 是链接器符号，当 C 值用会误读该地址内容
    init_ring_bind((void*)&__init_ringlog_start,
                   (uint64_t)&__init_ringlog_end - (uint64_t)&__init_ringlog_start);

    // 日志：init_printk 全面接管（bsp_kout 已不再用于输出）
    init_printk("Phase 1: I/O + heap ready");
    return 0;
}

// ============================================================================
// Phase 2: 内存准备 → 返回 ctx_early_mem
// ============================================================================
static ctx_early_mem init_memory_early(BootInfoHeader* header) {
    ctx_early_mem em = {};

    // 2a. 解析 XSDT (UEFI memory 尚可访问)
    if (header->gST_ptr) {
        auto* st = (EFI_SYSTEM_TABLE*)header->gST_ptr;
        auto* ct  = st->ConfigurationTable;
        UINTN n   = st->NumberOfTableEntries;
        const EFI_GUID acpi20 = ACPI_20_TABLE_GUID;
        const uint8_t* g1 = (const uint8_t*)&acpi20;
        for (uint64_t i = 0; i < n; i++) {
            const uint8_t* g2 = (const uint8_t*)&ct[i].VendorGuid;
            bool match = true;
            for (size_t b = 0; b < sizeof(EFI_GUID); b++)
                if (g1[b] != g2[b]) { match = false; break; }
            if (match) {
                auto* rsdp = (RSDP_struct*)ct[i].VendorTable;
                if (rsdp && rsdp->Revision >= 2) {
                    em.xsdt_base = rsdp->XsdtAddress;
                    break;
                }
            }
        }
    }
    if (em.xsdt_base)
        init_printk("XSDT at phys 0x%lx", (unsigned long)em.xsdt_base);
    else
        init_printk("ACPI 2.0 XSDT not found");

    // 2b. basic_allocator 自举：EFI 描述符 → 冻结的 pure view（唯一物理事实表）
    int r = basic_allocator::Init(header->memory_map_ptr, header->memory_map_entry_count);
    if (r != 0) { init_printk("basic_allocator::Init failed: %x", (unsigned)r); init_fatal::halt(SRC_LOC()); }

    // 2c. 占用声明单 —— phase 2 里"谁占了什么、什么语义"的唯一一份声明。
    //     顺序不可变：先声明 → 回灌 EFI 链表（给 pages_alloc 导航）→ 挖缓冲并物化。
    //     重构前这三处是 raw pages_set 各写一遍（2c/2d/init() 内部），本表把它们收成一份。
    //     语义态：init 的临时财产（不穿越，4.5 归还 free）→ init_tmp_property。
    occupied_property_table occ;

    // 2c-1 init 自身映像（含 .heap —— page_allocator_v2 的区间数组就 new 在那里）。
    //      口径统一到页边界：旧 2c 用未对齐的 heap_end-text_start，init() 用
    //      align_down/align_up，两套口径本身就是漂移源。
    {
        const uint64_t img_lo = align_down((uint64_t)&__init_text_start, 4096);
        const uint64_t img_hi = align_up((uint64_t)&__init_heap_end, 4096);
        if (occ.regist(img_lo, img_hi - img_lo, page_state_t::init_tmp_property) != 0) {
            init_printk("decl: init image failed"); init_fatal::halt(SRC_LOC());
        }
    }

    // 2c-2 BootInfoHeader 整体（total_pages_count 含内存影射表与 loaded files 描述）。
    {
        const uint64_t lo = align_down((uint64_t)header, 4096);
        const uint64_t hi = align_up((uint64_t)header + (uint64_t)header->total_pages_count * 4096, 4096);
        if (occ.regist(lo, hi - lo, page_state_t::init_tmp_property) != 0) {
            init_printk("decl: BootInfoHeader failed"); init_fatal::halt(SRC_LOC());
        }
    }

    // 2c-3 loaded files（ELF_REAL_LOAD 跳过：那是按图索骥，不连续驻留）
    for (uint64_t i = 0; i < header->loaded_file_count; i++) {
        if (header->loaded_files[i].file_type == LOADED_FILE_ENTRY_TYPE_ELF_REAL_LOAD) continue;
        const uint64_t raw = (uint64_t)header->loaded_files[i].raw_data;
        const uint64_t lo  = align_down(raw, 4096);
        const uint64_t hi  = align_up(raw + header->loaded_files[i].file_size, 4096);
        if (occ.regist(lo, hi - lo, page_state_t::init_tmp_property) != 0) {
            init_printk("decl: loaded_file[%lu] failed", (unsigned long)i);
            init_fatal::halt(SRC_LOC());
        }
    }

    // 2c-4 低 1MB（IVT/BDA/EBDA/VGA ROM/BIOS）不在这里登记：
    //      它是硬件事实，已在 basic_allocator::Init 冻结 pure view 之前置为
    //      OS_RESERVED_MEMORY —— mem_map 只覆盖 freeSystemRam，那之后根本不包含
    //      这些页。用声明单登记反而会和落在低 1MB 的 header / loaded files 重叠，
    //      在 append-only 的表上把正常机器判成错误。

    // 2d. 回灌 EFI 链表：唯一目的是让 pages_alloc 别把 mem_map 缓冲挖进上述区间。
    //     basic_allocator 不转生，只认"占位"，故统一 OS_KERNEL_DATA 即可。
    if (basic_allocator::pages_set_from_table(occ) != 0) {
        init_printk("pages_set_from_table failed"); init_fatal::halt(SRC_LOC());
    }

    // 2e. page_allocator_v2 顶替 init_bcb_juvenile —— 可穿越页级分配器（分配职责唯一来源）
    //     纯洁视图 → mem_map 状态数组（1B/页）；mem_map 终态整体作为 pages_arr 资产穿越，
    //     kernel 收养后按语义态（kernel_persisit/kernel_file_property/free...）自建分配器。
    //     与 BCB 路线的根本区别：穿越的是"每页物理事实"，不是分配器拓扑。
    //     init(occ) 内部：挖缓冲 → 补登缓冲自身 → 按声明单物化 mem_map。
    {
        uint64_t segcnt = 0;
        phymem_segment* view = basic_allocator::get_pure_memory_view(&segcnt);
        if (!view || segcnt == 0) {
            init_printk("get_pure_memory_view failed"); init_fatal::halt(SRC_LOC());
        }

        // DRAM 物理上界：freeSystemRam 最高末尾（纯视图快照，替代 page_allocator::dram_top）
        em.dram_top = 0;
        for (uint64_t i = 0; i < segcnt; i++) {
            if (view[i].type != PHY_MEM_TYPE::freeSystemRam) continue;
            uint64_t end = view[i].start + view[i].size;
            if (end > em.dram_top) em.dram_top = end;
        }

        if (page_allocator_v2::init(occ) != 0) {
            init_printk("page_allocator_v2::init failed"); init_fatal::halt(SRC_LOC());
        }
        init_printk("page_allocator_v2 up: managed=%lx free=%lx mem_map@0x%lx",
                    (unsigned long)page_allocator_v2::total_page_count(),
                    (unsigned long)page_allocator_v2::free_page_count(),
                    (unsigned long)page_allocator_v2::get_mem_map_pbase());
    }
    // occ 在此析构：此后占用事实只存在于 mem_map，EFI 类型只存在于 pure view。

    init_printk("Phase 2: memory ready, free pages=%lu", (unsigned long)page_allocator_v2::free_page_count());
    return em;
}

// ============================================================================
// Phase 2.5: initramfs 原位锚定（不再高位搬迁）
// ============================================================================
// 旧版 relocate_initramfs 把 initramfs 从 UEFI 加载处搬到 BCB 新分配区。
// 现改为直接引用 UEFI 加载位置 + mark_used 钉住：loaded 文件已在 phase 2 的
// 声明单里登记为 init_tmp_property，此处把 initramfs 升格为 kernel_file_property
// （状态演化，不是重复声明——声明单在 phase 2 结束就析构了，这里是 mem_map 上的
// 状态覆盖）。
static void initramfs_mark_used(BootInfoHeader* header, ctx_early_mem* em) {
    loaded_file_entry* ramfs = nullptr;
    for (uint64_t i = 0; i < header->loaded_file_count; i++) {
        if (strcmp_in_kernel(header->loaded_files[i].file_name, "\\initramfs.img") == 0) {
            ramfs = &header->loaded_files[i];
            break;
        }
    }
    if (!ramfs || ramfs->raw_data == 0) {
        init_printk("initramfs not loaded");
        em->ramfs_base = 0;
        em->ramfs_size = 0;
        return;
    }

    em->ramfs_base = (uint64_t)ramfs->raw_data;
    em->ramfs_size = align_up(ramfs->file_size, 4096);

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
uint64_t g_va_alloc_base=0;

// ============================================================================
// Phase 4 (串行): 构建 init_to_kernel_header_v2（extern，定义在 info_fill.cpp）
// ============================================================================
// 签名：kmmu / iv 已移除（v2 不需要——一等字段只剩 phymem_segments /
// properties_table / free_segs_descriptors_table，其余全部走资产注册表）。
extern phyaddr_t build_init_to_kernel_header(
    phyaddr_t                pkt_pbase,
    uint64_t                 pkt_pages,
    BootInfoHeader*          header,
    phymem_segment*          seg_view,
    uint64_t                 seg_count);

// ============================================================================
// Phase 4.5 (自裁 → CR3 切换 → gs_complex_load_gdt_tss → iretq)
// ============================================================================
static void phase_45_finalize(kernel_mmu* kmmu, phyaddr_t info_pbase,
                              const ctx_intervals* iv, uint64_t entry_vaddr,
                              BootInfoHeader* header) {
    // ── E2 换乘参数：arg0 / arg1（D2 拍板，见
    //    Docs/init_v2/init_v4_init_tmp_table.md「补充：换乘参数 —— arg0 / arg1」）──
    // E2 换到 kernel_tmp_table 后，低半只留 init 映像本体：init 自己的
    // identical_window 随之消失，「包在哪」不能再用 info_pbase 当指针直接摸
    // （那正是本次要消灭的写法）。故换乘必须交两个值：
    //   arg0 = 包在 kernel 世界页表下的 VA = kernel_window_vbase + info_pbase
    //   arg1 = kernel 世界窗口基址（identical_window 的 vbase）——由生产者显式
    //          交付，禁止内核入口自行猜窗口（走 CR3 / 扫表 / 按经验偏移都不行）
    // kernel 窗口即 phase_3b 的 build_phyaddr_window 资产：把 [0, dram_top)
    // 以 pbase=0 的偏移保持形态映射进 kernel 高半（1GB 对齐），经
    // kernel_high_half_single_pgtable_partion 续命，E2 之后依然有效。
    // 该资产以 vm_interval* 登记（phase_3b: new vm_interval{...}），取 vbase()。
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
    //   回收 init 镜像与 BootInfoHeader；故 init 在移交账本里抹除这两个区域，
    //   归还为可用页。归还 = pages_set(_, free) 翻状态，不改映射——init 仍在其上
    //   执行直至跳转完成（替代旧 init_bcb_juvenile::free）。
    {
        // 圈出区：ring_log 对象在 .bss（落在 [text_start,heap_end) 自裁区间内），
        // 但它的活体 soul（odometer / record_count）必须穿越给 kernel.elf
        // （见 build_ring_log 与 abi/kring_soul.h DmesgRing_handoff）——故自裁
        // 归还时把它所在页「圈出」，保持 phase_3b 里置好的 kernel_persisit。
        const phyaddr_t keep_lo = align_down((uint64_t)&ring_log, 0x1000);
        const phyaddr_t keep_hi = align_up((uint64_t)&ring_log + sizeof(ring_log), 0x1000);

        auto erase_pages = [keep_lo, keep_hi](phyaddr_t base, uint64_t byte_size) {
            if (base == 0 || byte_size == 0) return;
            const phyaddr_t lo = base & ~0xFFFull;
            const phyaddr_t hi = (base + byte_size + 0xFFFull) & ~0xFFFull;
            for (phyaddr_t p = lo; p < hi; p += 0x1000) {
                if (p >= keep_lo && p < keep_hi) continue;   // 圈出：ring_log 对象页保活
                page_allocator_v2::pages_set({p, 0x1000}, page_state_t::free);
            }
        };
        const uint64_t init_img_sz = (uint64_t)&__init_heap_end - (uint64_t)&__init_text_start;
        erase_pages((uint64_t)&__init_text_start, align_up(init_img_sz, 4096));
        erase_pages((uint64_t)header, (uint64_t)header->total_pages_count * 4096);
        init_printk("Phase 4.5: self-eliminated: init image + BootInfoHeader erased from BCB"
                    " (ring_log object page fenced)");
    }

    // 4.5-1: CR3
    // 回收职能由 mem_map 账本（page_allocator_v2 状态数组，pages_arr mem 资产）接替，
    // kernel 收养账本后按每页状态正常回收。
    phyaddr_t root = kmmu->get_root_table_base();
    init_printk("Phase 4.5: CR3 <- 0x%lx", (unsigned long)root);
    asm volatile("sfence");
    asm volatile("mov %0, %%cr3" :: "r"(root) : "memory");
    
    // 4.5-2: 构建所有处理器的 GDT/TSS 到 GS 复合体
    {
        vaddr_t gs_base  = iv->arch_info.conjunc_GSs.vbase();
        vaddr_t hdstack_base_vaddr= iv->arch_info.hdstacks_interval_vbase;
        wrmsr_func(msr::syscall::IA32_GS_BASE,gs_base);//提前给bsp加载好gs
        wrmsr_func(msr::syscall::IA32_KERNEL_GS_BASE,gs_base);//提前给bsp加载好gs
        // E2 之后 init 窗口已随 kernel_tmp_table 消失，包只能经 kernel 窗口的
        // VA（arg0）访问——不能再拿 info_pbase 当指针。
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
            // TSS 描述符 + 基址 → 恒等映射下 &cx->tss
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
// init — 主入口
// ============================================================================
extern "C" void init_main(BootInfoHeader* header) {
    if (init_io_and_heap(header) != 0) init_fatal::halt(SRC_LOC());    
    auto em = init_memory_early(header);
    if (!em.xsdt_base && /* memory early 出错检测 */ 0) init_fatal::halt(SRC_LOC());
    // 注意: init_memory_early 返回空 struct 时 xsdt_base=0 属于正常（ACPI 找不到），
    // 不 halt。只有 basic_allocator/page_allocator 失败才会内部 halt。

    // Phase 2.5：initramfs 不再高位搬迁——原位 mark_used 钉住，直接引用 UEFI 加载位置
    initramfs_mark_used(header, &em);

    // Phase 3a + 3b 共享同一 KMMU，由 Phase 3a 初始化，Phase 3b 使用
    kernel_mmu* kmmu = new kernel_mmu(arch_enums::x86_64_PGLV4);

    // 资产树（handoff 清单）显式构造——全局裸指针零动态初始化
    g_asset_registry = new init_asset_registry_t();

    // BootInfoHeader 的 GOP 元信息 → 资产表（gop_info 结构体，通用 blob：尺寸随名字
    // 携带 0x20 = sizeof(GlobalBasicGraphicInfoType)）。纯 boot 信息提取，不依赖
    // kmmu/iv，注册表就绪即可登记。
    for (uint64_t i = 0; i < header->pass_through_device_info_count; i++) {
        if (header->pass_through_devices[i].device_info != PASS_THROUGH_DEVICE_GRAPHICS_INFO) continue;
        auto* gfx = (GlobalBasicGraphicInfoType*)header->pass_through_devices[i].specify_data;
        if (!gfx) break;
        GlobalBasicGraphicInfoType* gop_copy = new GlobalBasicGraphicInfoType(*gfx);
        if (!asset_reg_add(asset_names::gop_info, gop_copy)) {
            init_printk("asset dup: gop_info");
            init_fatal::halt(SRC_LOC());
        }
        break;
    }

    uint64_t entry_vaddr = 0;
    if (phase_3a_load_kernel(kmmu, &em, header, &entry_vaddr) != 0) init_fatal::halt(SRC_LOC());
    ctx_intervals iv;
    if (phase_3b(kmmu, header, &em, &iv) != 0) init_fatal::halt(SRC_LOC());
    
    // Phase 4: 构造 v2 信息包
    // 包物理页由 page_allocator_v2 分配（free_ram_explore + pages_set 提交），
    // 语义态 transfer_package 入账穿越——kernel 收养 mem_map 后即知这些页被占用，
    // 且状态语义明确指向"交接信息包"（与普通持久元数据区分）。
    uint64_t segcnt = 0;
    phymem_segment* pure_view = basic_allocator::get_pure_memory_view(&segcnt);
    constexpr uint64_t PKT_PAGES = 8;   // v2 含 free_segs_descriptors_table，8 页预算
    phyaddr_t pkt = page_allocator_v2::free_ram_explore(PKT_PAGES, 12);
    if (!pkt) { init_printk("pkt OOM"); init_fatal::halt(SRC_LOC()); }
    if (page_allocator_v2::pages_set({pkt, PKT_PAGES * 4096},
                                     page_state_t::transfer_package) != 0) {
        init_printk("pkt pages_set failed"); init_fatal::halt(SRC_LOC());
    }
    ksetmem_8((void*)(uint64_t)pkt, 0, PKT_PAGES * 4096);

    if (!build_init_to_kernel_header(pkt, PKT_PAGES, header, pure_view, segcnt)) {
        init_printk("build_init_to_kernel_header failed"); init_fatal::halt(SRC_LOC());
    }

    init_printk("Phase 4: info_pkt: paddr=%p pages=%u phymem_segments=%lu processors=%u",
                (void*)(uint64_t)pkt, (unsigned)PKT_PAGES, (unsigned long)segcnt,
                (unsigned)header->logical_processor_count);

    // Phase 4.5
    phase_45_finalize(kmmu, pkt, &iv, entry_vaddr, header);
    init_fatal::halt(SRC_LOC());
}
