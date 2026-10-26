#include "abi/boot.h"
#include "abi/asset_names.h"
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
#include "init/init_xsdt.h"            // g_init_xsdt_pbase（Phase 1a 全局定格）
#include "memory/memory_base.h"
#include "init/init_phase_ctx.h"
#include "init/phase_3.h"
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
// 运行期物理访问窗口（声明见 init/kernel_mmu.h）
// ============================================================================
// boot 期 = loader 恒等窗的语义（本文件不起作用）；phase_3b 建好 phyaddr_window
// 资产后把它改写为该资产的高半 VA。放在文件级全局是刻意的：
// 全局裸指针零动态初始化，不违反"禁止全局 C++ 构造"纪律。
vaddr_t g_phy_window_vbase = 0;

// ── BSS: 堆位图 ──
// flat bitmap: 1 bit = 8B，2MB 堆 → 2MB/8 = 262144 bits = 32KB
static constexpr uint64_t HEAP_BITMAP_BITS  = 1ull << 18;   // 262144
static constexpr uint64_t HEAP_BITMAP_BYTES = HEAP_BITMAP_BITS / 8;
alignas(64) static uint8_t s_heap_bitmap[HEAP_BITMAP_BYTES];

// XSDT 物理基址：boot 期单次解析、跨阶段只读（声明与理由见 init/init_xsdt.h）
phyaddr_t g_init_xsdt_pbase = 0;

// ============================================================================
// Phase 1a: XSDT 打捞（摸黑段，整机生命周期内只解析一次）
// ============================================================================
// 原 init_memory_early 里真正属于"打捞"的只有这一段：在 UEFI 运行时服务 /
// 恒等映射仍然可用时，从 gST 的 ConfigurationTable 取出 ACPI 2.0 RSDP，再拿到
// XSDT 物理基址。结果落全局 g_init_xsdt_pbase（声明见 init/init_xsdt.h）。
//
// 为什么必须在 GOP/HPET 之前：v4 改成非恒等映射后，RSDP 的 VendorTable 与
// XSDT 本身都不再是"PA 可直接当 VA 解引用"的对象；只有在 init 世界窗口
// （当前是 loader 建的全物理恒等映射）仍然有效时才能安全打捞。打捞一次、
// 定格成 PA，后续消费者（hpet_early / phase 3b / 穿越给 kernel 的标量资产）
// 只读这个 PA，不再重复爬表。
static void XSDT_prase(BootInfoHeader* header) {
    g_init_xsdt_pbase = 0;
    if (!header || !header->gST_ptr) {
        init_printk("XSDT: gST unavailable");
        return;
    }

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
// Phase 1b: 物理内存底座（原 Phase 2 的 2b~2e）→ 返回 ctx_early_mem
// ============================================================================
// 只做"物理事实表"三件事：EFI 描述符 → 冻结 pure view → 占用声明单 →
// page_allocator_v2。不碰任何 MMIO / 输出设备。
// 为什么必须排在 GOP/HPET 之前：这两者的物理区间（帧缓冲 / HPET MMIO）在 v4
// 下要先经 init 世界页表映射，而页表页要从本函数产出的 allocator 里拿；当前
// 恒等映射下不需要映射，但顺序已按 v4 收敛。
static ctx_early_mem init_memory_base(BootInfoHeader* header) {
    ctx_early_mem em = {};

    // XSDT 已在 Phase 1a 打捞进全局，本函数只负责物理内存事实表。

    // 2b. basic_allocator 自举：EFI 描述符 → 冻结的 pure view（唯一物理事实表）
    int r = basic_allocator::Init(header->memory_map_ptr, header->memory_map_entry_count);
    if (r != 0) { init_printk("basic_allocator::Init failed: %x", (unsigned)r); init_fatal::halt(SRC_LOC()); }

    // 2c. 占用声明单 —— Phase 1b 里"谁占了什么、什么语义"的唯一一份声明。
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

    init_printk("Phase 1b: memory base ready, free pages=%lu",
                (unsigned long)page_allocator_v2::free_page_count());
    return em;
}

// ============================================================================
// Phase 1: I/O + MMU（编排：摸黑段 → 输出设备 / 时基）
// ============================================================================
// 函数名里的 "mmu" 是 v4 的目标形态：非恒等映射后，GOP 帧缓冲与 HPET MMIO
// 都必须先经 init 世界页表映射，而页表页来自 Phase 1b 的内存底座。当前
// init.ld + 全物理恒等映射下，建立映射还不是必需步骤，但执行顺序已按 v4 收敛：
//
//   堆 → UART（端口 I/O，不依赖页表）→ 日志环 → XSDT 打捞 → 内存底座
//      → GOP / 文本控制台 → HPET 摸黑时基
//
// "摸黑"指 GOP / HPET 时基尚未就绪：此段日志只靠 UART + 日志环。
static ctx_early_mem init_io_and_mmu(BootInfoHeader* header) {
    // 1. V3 伴侣堆（BCB-based，单线程，无锁）：内存底座里 page_allocator_v2
    //    的区间数组就 new 在这里，必须先立。
    uint64_t heap_sz = (uint64_t)&__init_heap_end - (uint64_t)&__init_heap_start;
    g_init_heap.linktime_init((vaddr_t)&__init_heap_start,
                              (uint32_t)heap_sz,
                              (vaddr_t)s_heap_bitmap);

    // 2. UART：纯端口 I/O，不依赖页表/分配器。先立它，摸黑段才有可读日志。
    serial_init_stage1();

    // 3. 日志环：.ringlog 段（2M）绑定后背靠 DmesgRingBuffer_v2。
    //    长度用【段符号相减】算——INIT_RING_SIZE 是链接器符号，当 C 值用会误读该地址内容。
    init_ring_bind((void*)&__init_ringlog_start,
                   (uint64_t)&__init_ringlog_end - (uint64_t)&__init_ringlog_start);

    // 4. 摸黑段：XSDT 打捞 + 物理内存底座。两者都必须在任何 MMIO 设备
    //    （GOP 帧缓冲 / HPET）之前完成。
    XSDT_prase(header);
    ctx_early_mem em = init_memory_base(header);

    // 5. 内存底座就绪后，才允许碰 MMIO / 输出设备。
    //    pass-through: 初始化 GOP
    for (uint64_t i = 0; i < header->pass_through_device_info_count; i++) {
        if (header->pass_through_devices[i].device_info == PASS_THROUGH_DEVICE_GRAPHICS_INFO) {
            auto* gfx = (GlobalBasicGraphicInfoType*)header->pass_through_devices[i].specify_data;
            InitGop::Init(gfx);
            break;
        }
    }
    init_textconsole::Init(
        (const unsigned char*)ter16x32_data, {16, 32}, 0xFFFFFFFF, 0xFF000000);

    // 摸黑时基：HPET。当前恒等映射下可按 PA 直接访问 ACPI 表与 MMIO；
    // v4 非恒等后，这里要先经 init 世界页表映射 HPET 页。
    // XSDT 由 Phase 1a 全局定格，hpet_early 不再重复爬 gST。
    init_hpet_early();

    // 日志：init_printk 全面接管（bsp_kout 已不再用于输出）
    init_printk("Phase 1: I/O + MMU ready (memory base + GOP + HPET)");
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

// ============================================================================
// Phase 4 (串行): 构建 init_to_kernel_header_v2（extern，定义在 info_fill.cpp）
// ============================================================================
// 签名：分区台账 / iv 已移除（v2 不需要——一等字段只剩 phymem_segments /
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
// kernel_root_pa：kernel_tmp_table 的根表物理基址。刻意按值传入而不是传对象指针
// ——对象是构造期工具，4.5-0 自裁会把 init 堆翻回 free；根 PA 必须在自裁**之前**
// 取到调用点的局部变量再交进来（旧写法在自裁后才 kmmu->get_root_table_base()，
// 属于 use-after-free，本次一并修正）。
static void phase_45_finalize(phyaddr_t kernel_root_pa, phyaddr_t info_pbase,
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
    // 根 PA 来源已换成 init_main 在自裁前取出的局部量（对象此时已不可解引用）。
    const phyaddr_t root = kernel_root_pa;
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
    // Phase 1：摸黑段（XSDT + 物理内存底座）→ I/O（UART/GOP/HPET）。
    // XSDT 找不到 = ACPI 2.0 缺失，属正常（全局保持 0），不 halt；
    // 内存底座失败则在 init_memory_base 内部 init_fatal::halt。
    auto em = init_io_and_mmu(header);

    // Phase 2.5：initramfs 不再高位搬迁——原位 mark_used 钉住，直接引用 UEFI 加载位置
    initramfs_mark_used(header, &em);

    // ── 新框架三件套：一个 root + 两块私有分区（E2 换表的全部页表资产）──
    // 三个对象都住在 init_main 的栈上：它们是"构造期工具"，用到 phase_4.5 换表为止；
    // 4.5-0 自裁会把 init 堆翻回 free，此后任何对象都不得再被解引用（根 PA 会提前
    // 取到局部量）。分配器必须已就绪 —— 放在 Phase 1b 之后正是这个原因。
    //
    //   kernel_tmp_table : 新的 boot 根（T2 模板），pml4_pa==0 → 构造内自建 PML4
    //   init_partition   : 槽 [0..63]（VA [0,32T)）—— 低段恒等 RWX 的暂时性替代品，
    //                      让 init 在 E2 换 CR3 后继续靠 VA==PA 跑到 kernel 入口
    //   kernel_partition : 槽 [256..511]（高半 [0xFFFF800000000000, 2^48)）——
    //                      kernel.elf 四段 + 高半资产的精细映射
    //   槽 [64..255] 保持 free：将来 E2 的 P1→P2 精确克隆区（本次不做克隆、不做 P1）
    loc_code_t mmu_rc = 0;
    mmu_root kernel_tmp_table(0, &mmu_rc);
    if (mmu_rc != 0) {
        init_printk("kernel_tmp_table create fail loc=%lx", (unsigned long)mmu_rc);
        init_fatal::halt(SRC_LOC());
    }
    mmu_partition init_partition(&kernel_tmp_table, 0, 63, &mmu_rc);
    if (mmu_rc != 0) {
        init_printk("init_partition claim fail loc=%lx", (unsigned long)mmu_rc);
        init_fatal::halt(SRC_LOC());
    }
    mmu_partition kernel_partition(&kernel_tmp_table, 256, 511, &mmu_rc);
    if (mmu_rc != 0) {
        init_printk("kernel_partition claim fail loc=%lx", (unsigned long)mmu_rc);
        init_fatal::halt(SRC_LOC());
    }
    init_printk("MMU: root=0x%lx init[0..63] kernel[256..511]",
                (unsigned long)kernel_tmp_table.get_root());

    // 资产树（handoff 清单）显式构造——全局裸指针零动态初始化
    g_asset_registry = new init_asset_registry_t();

    // BootInfoHeader 的 GOP 元信息 → 资产表（gop_info 结构体，通用 blob：尺寸随名字
    // 携带 0x20 = sizeof(GlobalBasicGraphicInfoType)）。纯 boot 信息提取，不依赖
    // 分区/iv，注册表就绪即可登记。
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
    vaddr_t  kernel_vaddr_top = 0;   // phase_3a 产出 → phase_3b 的 P3 arena 起点
    if (phase_3a_load_kernel(&kernel_partition, &em, header, &entry_vaddr,
                             &kernel_vaddr_top) != 0) init_fatal::halt(SRC_LOC());
    ctx_intervals iv;
    if (phase_3b(&kernel_tmp_table, &kernel_partition, &init_partition,
                 kernel_vaddr_top, header, &em, &iv) != 0) init_fatal::halt(SRC_LOC());
    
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
    // 根 PA 必须在 4.5-0 自裁（发生在 phase_45_finalize 内部）**之前**取出：
    // 那之后对象/堆都不允许再解引用（旧写法在自裁后才取根 PA，是 use-after-free）。
    const phyaddr_t kernel_root_pa = kernel_tmp_table.get_root();
    if (kernel_root_pa == 0) { init_printk("kernel root PA lost"); init_fatal::halt(SRC_LOC()); }
    phase_45_finalize(kernel_root_pa, pkt, &iv, entry_vaddr, header);
    init_fatal::halt(SRC_LOC());
}
