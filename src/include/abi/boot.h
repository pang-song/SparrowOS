#pragma once
#include "stdint.h"
#include "memory/memory_base.h"
#define INIT_INCLUDE_PATH "../init/include/"
// 【2026-10-27 v4 接线】loader ↔ init 交接契约的 v1 重复定义（v1 BootInfoHeader /
// loaded_file_entry / pass_through_device_info / EFI_MEMORY_DESCRIPTORX64 及配套宏）
// 已从本文件整体删除，改由唯一事实源 src/include/abi/bl_to_init_abi.h 提供（v2）。
// 本文件只保留 kernel 侧信息包 / 资产描述类型（init_to_kernel_header_v2 /
// movable_file_entry_t / VM_ID_* 常量）。
#include "abi/bl_to_init_abi.h"
// ============================================
// 内存类型枚举与常量定义 (与 kernel.elf 保持一致)
// ============================================
constexpr uint32_t VM_ID_architecture_agnostic_base = 0x1000;
// 第一堆：4MB, 对齐 2MB(2^21)
constexpr uint32_t VM_ID_FIRST_HEAP = 0x1003;
constexpr uint64_t FIRST_HEAP_SIZE_CONST = 4 * 1024 * 1024;   // 4MB
constexpr uint8_t FIRST_HEAP_ALIGN_LOG2 = 21;     
// 第一堆位图：FIRST_HEAP_SIZE/128, 对齐 4KB(2^12)
// FIRST_HEAP_SIZE 在 init_linker_symbols.h 中定义为 2MB，所以位图大小 = 2MB/128 = 16KB
constexpr uint32_t VM_ID_FIRST_HEAP_BITMAP = 0x1002;
constexpr uint64_t FIRST_HEAP_BITMAP_SIZE = FIRST_HEAP_SIZE_CONST/128;        // 16KB
constexpr uint8_t FIRST_HEAP_BITMAP_ALIGN_LOG2 = 12;          // 4KB 对齐

            // 2MB 对齐

// 日志缓冲区：2MB, 对齐 2MB(2^21)
// 注：v1 VM_ID 体系遗留（v2 走资产树 "ring_log blob"，不再用本常量）；保留仅为
//     兼容引用旧 ID 的旁路代码。尺寸真源 = init_v4.ld 的 INIT_RING_SIZE。
constexpr uint32_t VM_ID_LOGBUFFER = 0x1004;
constexpr uint64_t LOGBUFFER_SIZE = 2 * 1024 * 1024;          // 2MB（旧注释误写 4MB）
constexpr uint8_t LOGBUFFER_ALIGN_LOG2 = 21;                  // 2MB 对齐

constexpr uint32_t VM_ID_KSYMBOLS = 0x1006;
constexpr uint32_t VM_ID_MEM_MAP = 0x1007;
constexpr uint32_t VM_ID_BCBS_BITMAPS = 0x1008;
constexpr uint32_t MEM_MAP_ALIGN_LOG2 = 21;
// 上层内核空间页目录指针表：1MB, 对齐 4KB(2^12)
//0x2000~0x2fff是x86_64_PGLV4的架构锁死的传递的VM
constexpr uint32_t VM_ID_UP_KSPACE_PDPT = 0x2001;
constexpr uint32_t VM_ID_GRAPHIC_BUFFER = 0x2002;
constexpr uint64_t UP_KSPACE_PDPT_SIZE = 1 * 1024 * 1024;     // 1MB
constexpr uint8_t UP_KSPACE_PDPT_ALIGN_LOG2 = 12;             // 4KB 对齐
constexpr uint32_t VM_ID_HPET_MMIO = 0x2003;

struct movable_file_entry_t{
    uint64_t base_ppn;//基址物理页框号，默认页4k,并且是偏移量为0的地方开始就是文件内容
    uint64_t size;//文件真正的大小，向上取整到4k就是实际占用的页框数目
};

// ════════════════════════════════════════════════════════════════
// kernel_low_segments — Phase 3a 低半段装载结果的正式交接描述
//   asset name: "kernel_low_segments blob 0x108"
// 生产方：init Phase 3a（从借用 kernel.elf 的 PT_LOAD 直接拷到固定物理地址：
//   0x4000..0x7fff 的四个 .ap_bootstrap_* 段 + 0x80000 的 .panic_trampoline）。
// 消费方：kernel mem_init::load_low_half_segments —— 只按本描述逐条映射，
//   不再读 ELF 文件，也不做任何拷贝。
// flags 数值与 ELF PF_X/PF_W/PF_R 一致，映射到 pgaccess 时逐位解出。
// ════════════════════════════════════════════════════════════════
constexpr uint32_t KERNEL_LOW_SEG_FLAG_X = 1u << 0;   // == PF_X
constexpr uint32_t KERNEL_LOW_SEG_FLAG_W = 1u << 1;   // == PF_W
constexpr uint32_t KERNEL_LOW_SEG_FLAG_R = 1u << 2;   // == PF_R
constexpr uint32_t KERNEL_LOW_MAX_SEGS   = 8;

struct kernel_low_segment_desc {
    uint64_t vaddr;
    uint64_t paddr;
    uint64_t npages;
    uint32_t flags;
    uint32_t reserved;
};
struct kernel_low_segments {
    uint32_t count;
    uint32_t reserved;
    kernel_low_segment_desc segs[KERNEL_LOW_MAX_SEGS];
};
static_assert(sizeof(kernel_low_segment_desc) == 32,
              "kernel_low_segment_desc 必须 32B");
static_assert(sizeof(kernel_low_segments) == 0x108,
              "kernel_low_segments 必须 0x108B（asset name 里写死了 blob 0x108）");

// ════════════════════════════════════════════════════════════════
// kernel_font_meta — Phase 3a 从借用 kernel.elf 的 .symtab 提取的字库元数据
//   asset name: "kernel_font_meta blob 0x28"
// 为什么 PA 在 Phase 3a 就算好：借用缓冲在 Phase 3a 结束前归还，Phase 4 手里
// 没有 ELF 文件了；当时四段高半段的映射账本就在手边，PA 换算一次定死。
// valid=0 表示提取失败（不 halt：屏幕文字不可用，串口/panic 本体照旧），
// reason 让 Phase 4 打印与旧 handover_font 等价的失败日志。
// ════════════════════════════════════════════════════════════════
enum kernel_font_meta_reason : uint32_t {
    KERNEL_FONT_META_OK                  = 0,
    KERNEL_FONT_META_SYMTAB_MISSING      = 1,  // 无 .symtab / 符号缺失（stripped kernel）
    KERNEL_FONT_META_PLANE_SIZE_MISMATCH = 2,  // unifont_plane0 st_size != 契约
    KERNEL_FONT_META_WIDTH_SIZE_MISMATCH = 3,  // unifont_width st_size != 契约
    KERNEL_FONT_META_OUTSIDE_SEGMENTS    = 4,  // 符号 VA 不在已加载四段内
};

struct kernel_font_meta {
    uint64_t plane_pa;
    uint64_t plane_bytes;
    uint64_t width_pa;
    uint64_t width_bytes;
    uint32_t valid;     // 1 = 字段可用；0 = reason 说明失败原因
    uint32_t reason;    // kernel_font_meta_reason
};
static_assert(sizeof(kernel_font_meta) == 0x28,
              "kernel_font_meta 必须 0x28B（asset name 里写死了 blob 0x28）");
struct init_to_kernel_header {//这个信息包的头也应该是使用available_meminterval_probe分配的
    uint64_t magic;
    uint64_t self_pages_count;
    phymem_segment kmmu_interval;
    uint64_t phymem_segment_count;
    uint64_t memory_map_offset;//相较于头的偏移量
    uint64_t loaded_VM_interval_count;
    uint64_t loaded_VM_intervals_offset;//相较于头的偏移量
    uint64_t pass_through_device_info_count;
    uint64_t pass_through_devices_offset;//相较于头的偏移量
    uint32_t logical_processor_count;
    vm_interval kIMG_self_window;//内核自身连续物理地址需要被映射，使用available_meminterval_probe_keep
    uint64_t kIMG_self_size;//内核自身大小,内核映像必然是从kIMG_self_window的0pbase开始的
    vm_interval kBSS_interval;//内核唯一的bss区连续，使用available_meminterval_probe_keep
    vm_interval pages_arr;//直接用pages_allocator里面的页框数组但是清0,复用不转生
    vm_interval FPA_bitmaps;//从phymem_segment* memory_map;解析可分配内存数目上限，一个页框2bit数据，使用available_meminterval_probe_keep
    vm_interval log_buffer;//日志缓冲区，使用available_meminterval_probe
    vm_interval kernel_entry_stack;//BSP初始化栈，使用available_meminterval_probe
    movable_file_entry_t symtable_file;//符号表文件，使用available_meminterval_probe
    movable_file_entry_t initramfs_file;//initramfs文件，使用available_meminterval_probe
    vm_interval Kspace_phyaddr_access_window;  // [0,dram_top) → Kspace VA 窗口
    uint64_t arch_specify_offset;//相较于头的偏移量
};

/**
 *  init_to_kernel_info信息包规范：init.elf传递给kernel.elf的信息包唯一一个物理地址
 * 其指向的是一个连续的物理地址区间，规定这个物理地址区间的头部必然是init_to_kernel_header结构体。
 * 设物理基址为p,显然（init_to_kernel_header*）head=p；获得信息包基址。
 * 其中的_offset变量是相对于p的偏移量，比如loaded_VM_interval*physegs_arr=(loaded_VM_interval*)(p+head->loaded_VM_intervals_offset)
 * 由是，若将相应的物理地址区间映射到一个虚拟地址区间，且虚拟地址区间基址为v时，则可以更换基址却照样可以映射
 */
using info_offset_t=uint64_t;
//新的类型名设计，在init_to_kernel_header_v2里面用了这个的字段，
//则是通过一个地址重计算工作，在消费端的kernel.elf里面通过arg1传来的信息包基址自加上去算出实际可访问的线性地址
struct init_to_kernel_header_v2{
    uint64_t magic;
    uint64_t self_pages_count;
    uint64_t phymem_segment_count;
    info_offset_t phymem_segments;//相较于头的偏移量
    uint64_t properties_count;
    info_offset_t properties_table;
    uint64_t free_segs_count;
    info_offset_t free_segs_descriptors_table;
    uint32_t logical_processor_count;
    // ── panic 引导（一等字段，不走资产表）──
    // 消费点是 kernel 入口的 panic 早初始化（lidt 之前）——那一刻 link/pour/
    // asset_table 都还没建立，资产机制根本不存在；且这两个值生命周期 = 整机。
    // bbs 本体自描述（entry/root/window），packet 只穿 bbs 物理地址 + panic
    // 世界物理访问窗口基址两个标量。
    phyaddr_t panic_bbs_pa;          // panic_bbs_t 物理地址（4K 页）
    vaddr_t   panic_phyacc_vbase;    // 窗口 VA 基址副本（= bbs->..._access_window.vbase()；
                                     // panic.elf 只收 bbs_pa，此字段供 kernel 侧对账）
};
