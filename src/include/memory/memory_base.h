#pragma once
#include  <stdint.h>
#include <abi/os_error_definitions.h>
#include <util/lock.h>
enum class page_state_t : uint8_t { 
    free = 0, 
    kernel_persisit =1,//内核初始化的时候分配的那些持久元数据，比如pages_arr/fpa_bitsmap/GS_complex以及kernel.elf的那四大核心段（.text .rodata .data .bss）
    kernel_file_property=2,//主要是用于init.elf分配的initramfs.img以及中间解包出的文件，在init.elf那些文件的内存标记为这个类型，后续vfs消化后可以变成user_file
    user_file = 3, 
    user_anonymous = 4, 
    dma = 5,
    init_tmp_property=6,
    transfer_package=7,//特别指init.elf移交给kernel.elf的那个信息包，地位特殊值得单开一个类型
    kernel_pinned = 10,
    kernel_pgtable = 11,
    panic_bbs = 12,//那个专门的一页值得出一个类型
    panic_property=13,//panic.elf的所有资产都是这个类型
    reserved = 255
};
struct free_seg_descriptor_t{
    uint64_t in_pure_memview_idx;//纯洁内存视角里面的对应freeSystemRam型内存的位置
    uint64_t baseidx_in_memmap; // 区间起始页在 mem_map 中的条目下标
};
struct page{
    page_state_t state;
};
typedef enum :uint32_t{
    EFI_RESERVED_MEMORY_TYPE,
    EFI_LOADER_CODE,
    EFI_LOADER_DATA,
    EFI_BOOT_SERVICES_CODE,
    EFI_BOOT_SERVICES_DATA,
    EFI_RUNTIME_SERVICES_CODE,
    EFI_RUNTIME_SERVICES_DATA,
    freeSystemRam,
    EFI_UNUSABLE_MEMORY,
    EFI_ACPI_RECLAIM_MEMORY,
    EFI_ACPI_MEMORY_NVS,
    EFI_MEMORY_MAPPED_IO,
    EFI_MEMORY_MAPPED_IO_PORT_SPACE,
    EFI_PAL_CODE,
    EFI_PERSISTENT_MEMORY,
    EFI_UNACCEPTED_MEMORY_TYPE,
    EFI_MAX_MEMORY_TYPE,
    OS_KERNEL_DATA,
    OS_KERNEL_CODE,
    OS_KERNEL_STACK,
    OS_HARDWARE_GRAPHIC_BUFFER,
    ERROR_FAIL_TO_FIND,
    OS_ALLOCATABLE_MEMORY,
    OS_RESERVED_MEMORY,
    OS_PGTB_SEGS,
    OS_MEMSEG_HOLE,
    MEMORY_TYPE_OEM_RESERVED_MIN = 0x70000000,
  MEMORY_TYPE_OEM_RESERVED_MAX = 0x7FFFFFFF,
  MEMORY_TYPE_OS_RESERVED_MIN  = 0x80000000,
  MEMORY_TYPE_OS_RESERVED_MAX  = 0xFFFFFFFF
} PHY_MEM_TYPE;

// ── 纯物理视图：哪些段按“RAM”对待（全量内存 dump 与 panic 恒等窗共用）──
// 这份判据必须**只有一处**：
//   · init/panic_prepare 用它决定低半恒等窗映射哪些段；
//   · fullmemdump 用它决定产物里写哪些 PT_LOAD；
// 两处一旦分叉，dump 就会踩到未映射段 → panic-in-panic。
// 排除项：MMIO / IO port / PAL / PERSISTENT / UNACCEPTED / MAX / ERROR / HOLE。
inline constexpr bool mem_type_is_dumpable_ram(PHY_MEM_TYPE t)
{
    switch (t) {
    case freeSystemRam:
    case EFI_LOADER_CODE:
    case EFI_LOADER_DATA:
    case EFI_BOOT_SERVICES_CODE:
    case EFI_BOOT_SERVICES_DATA:
    case EFI_RUNTIME_SERVICES_CODE:
    case EFI_RUNTIME_SERVICES_DATA:
    case EFI_ACPI_RECLAIM_MEMORY:
    case EFI_ACPI_MEMORY_NVS:
    case OS_KERNEL_DATA:
    case OS_KERNEL_CODE:
    case OS_KERNEL_STACK:
    case OS_ALLOCATABLE_MEMORY:
    case OS_PGTB_SEGS:
    case OS_RESERVED_MEMORY:
        return true;
    default:
        return false;
    }
}
constexpr uint64_t MAX_PHYADDR_1GB_PGS_COUNT=1ull<<21;
typedef uint64_t phyaddr_t;
typedef uint64_t vaddr_t;
enum cache_strategy_t:uint8_t
{
    UC=0,
    WC=1,
    WT=4,
    WP=5,
    WB=6,
    UC_minus=7
};
struct cache_table_idx_struct_t
{
    uint8_t PWT:1;
    uint8_t PCD:1;
    uint8_t PAT:1;
};
enum vinterval_base_same_congruence_level{
    congruence_level_4kb,
    congruence_level_2mb,
    congruence_level_1gb
};
struct seg_to_pages_info_pakage_t{
   vinterval_base_same_congruence_level congruence_level;
        struct pages_info_t{
           vaddr_t vbase;
            phyaddr_t phybase;
           uint64_t page_size_in_byte;
           uint64_t num_of_pages;
    };
    pages_info_t entryies[5];//里面的地址顺序是无序的
    
    /**
     * 清空所有条目数据
     */
    void clear() {
        congruence_level = congruence_level_4kb;
        for (uint32_t i = 0; i < 5; i++) {
            entryies[i].vbase = 0;
            entryies[i].phybase = 0;
            entryies[i].page_size_in_byte = 0;
            entryies[i].num_of_pages = 0;
        }
    }
};
struct shared_inval_VMentry_info_t{
    seg_to_pages_info_pakage_t info_package;
    bool is_package_valid;
    u32ka completed_processors_count;
};
union ia32_pat_t
{
   uint64_t value;
   cache_strategy_t  mapped_entry[8];
};
constexpr ia32_pat_t DEFAULT_PAT_CONFIG={
    .value=0x0407050600070106
};
struct pgaccess
{
    uint8_t is_kernel:1;
    uint8_t is_writeable:1;
    uint8_t is_readable:1;
    uint8_t is_executable:1;
    uint8_t is_global:1;
    cache_strategy_t cache_strategy;
};
constexpr pgaccess KSPACE_RW_ACCESS={
    .is_kernel=1,
    .is_writeable=1,
    .is_readable=1,
    .is_executable=0,
    .is_global=1,
    .cache_strategy=WB
};
constexpr pgaccess KSPACE_RWX_ACCESS={
    .is_kernel=1,
    .is_writeable=1,
    .is_readable=1,
    .is_executable=1,
    .is_global=1,
    .cache_strategy=WB
};
constexpr pgaccess KSPACE_RW_UC_ACCESS={
    .is_kernel=1,
    .is_writeable=1,
    .is_readable=1,
    .is_executable=0,
    .is_global=1,
    .cache_strategy=UC
};

// 内核可读可执行（代码段）
constexpr pgaccess KSPACE_RX_ACCESS={
    .is_kernel=1,
    .is_writeable=0,
    .is_readable=1,
    .is_executable=1,
    .is_global=1,
    .cache_strategy=WB
};

// 内核只读（rodata）
constexpr pgaccess KSPACE_R_ACCESS={
    .is_kernel=1,
    .is_writeable=0,
    .is_readable=1,
    .is_executable=0,
    .is_global=1,
    .cache_strategy=WB
};

// 内核读写执行（身份映射），非全局 — boot 过渡期使用
constexpr pgaccess KSPACE_RWX_NG_ACCESS={
    .is_kernel=1,
    .is_writeable=1,
    .is_readable=1,
    .is_executable=1,
    .is_global=0,
    .cache_strategy=WB
};

// 内核读写写结合（帧缓冲）
constexpr pgaccess KSPACE_RW_WC_ACCESS={
    .is_kernel=1,
    .is_writeable=1,
    .is_readable=1,
    .is_executable=0,
    .is_global=1,
    .cache_strategy=WC
};

// v2.1: 恢复 align_require_log2 (v3 砍掉的)
struct alloc_flags_t{
    uint8_t force_first_linekd_heap:1;    // 强制使用 first_linekd_heap
    uint8_t is_when_realloc_force_new_addr:1;// realloc 强制新分配
    uint8_t align_require_log2:6;         // 对齐要求 (2^n), 默认 3=8B
};
constexpr alloc_flags_t default_flags={
    .force_first_linekd_heap=false,
    .is_when_realloc_force_new_addr=false,
    .align_require_log2=3,
};

/**
 * @brief 
 * 对于分配参数的设计优先看位域控制，遵循以下的依赖
 * 1.force_first_bcb为1时强制只使用first_BCB，其它参数统统无效
 * 2.当force_first_bcb为0时，no_up_limit_bit，try_lock_always_try，no_addr_constrain_bit
 * 这三个位是三个独立的位
 * 2.1try_lock_always_try:为1只有确定所有所有BCB都不满足分配条件时才失败，在到达这个之前无限重试,为0时重试次数有上限
 * 2.2no_up_limit_bit:为0时等价于[0,up_phyaddr_limit)的地址限制
 * 2.3no_addr_constrain_bit:为0时等价于[constrain_base,constrain_base+constrain_interval_size)的地址限制]
 * 2.2和2.3若同时为0则区间取交集
 */
struct buddy_alloc_params{
    uint64_t numa;//不支持，暂时
    uint64_t try_lock_always_try:1;//多BCB的架构下，会尝试多次获取锁，失败次数过高会失败返回繁忙重试，这个标志位为1则永远尝试直到成功获取锁
    uint64_t must_down_4gb:1;
    // 1 = 精确页分配（BCB allocate_exact_pages）：按需求页数 N 只占头部，
    //     尾部 [N, 2^order) 保持空闲；
    // 0 = 整块分配（BCB allocate_buddy_way）：整块 2^order 占用。
    // 选择精确分配后，释放必须调 FreePagesAllocator::free(base, size, true)，
    // 两种占用形态不可交叉释放。
    uint64_t exact_alloc:1;
    uint8_t align_log2;
};
constexpr buddy_alloc_params BUDDY_ALLOC_DEFAULT_FLAG{
    .numa = 0,
    .try_lock_always_try = 0,
    .must_down_4gb = 0,
    .exact_alloc = 0,
    .align_log2 = 12
};
constexpr buddy_alloc_params BUDDY_ALLOC_ALWAYS_TRY{
    .numa = 0,
    .try_lock_always_try = 1,
    .must_down_4gb = 0,
    .exact_alloc = 0,
    .align_log2 = 12
};
constexpr buddy_alloc_params BUDDY_ALLOC_DOWN_4GB{
    .numa = 0,
    .try_lock_always_try = 0,
    .must_down_4gb = 1,
    .exact_alloc = 0,
    .align_log2 = 12
};
// 精确页分配 + 默认锁重试/不限 4GB；需要其它组合时在副本上改字段。
constexpr buddy_alloc_params BUDDY_ALLOC_EXACT{
    .numa = 0,
    .try_lock_always_try = 0,
    .must_down_4gb = 0,
    .exact_alloc = 1,
    .align_log2 = 12
};
struct phymem_segment {
    phyaddr_t start;
    uint64_t size;
    PHY_MEM_TYPE type;
};
struct loaded_VM_interval {

    phyaddr_t pbase;
    vaddr_t vbase;
    uint64_t size;
    uint32_t VM_interval_specifyid;
    pgaccess access;
};
struct vm_interval{
    uint64_t vpn;   // Virtual Page Number: (vaddr >> 12)，低 52bit 为页框号，高 12bit 可做 tag
    uint64_t ppn;   // Physical Page Number: (paddr >> 12)，低 52bit 为页框号，高 12bit 可做 tag
    uint64_t npages;// Number of 4KB pages in this interval
    pgaccess access;

    // 右对齐提取低 52bit 后左移还原为字节地址
    vaddr_t   vbase()    const { return static_cast<vaddr_t>((vpn & 0x000FFFFFFFFFFFFFULL) << 12); }
    phyaddr_t pbase()    const { return static_cast<phyaddr_t>((ppn & 0x000FFFFFFFFFFFFFULL) << 12); }
    uint64_t  byte_cnt() const { return npages << 12; }

    bool is_kernel_address() const {
        extern bool is_addr_kernel_address(void* addr);
        vaddr_t s = vbase();
        vaddr_t e = s + byte_cnt();
        return e > s &&
               is_addr_kernel_address(reinterpret_cast<void*>(s)) &&
               is_addr_kernel_address(reinterpret_cast<void*>(e - 1));
    }

    bool vaddr_belong(vaddr_t addr) const {
        vaddr_t s = vbase();
        return addr >= s && addr < s + byte_cnt();
    }

    bool paddr_belong(phyaddr_t addr) const {
        phyaddr_t s = pbase();
        return addr >= s && addr < s + byte_cnt();
    }

    /**
     * @brief 根据 vaddr()+byte_cnt() 虚拟区间与 paddr()+byte_cnt() 物理区间的同余等级，
     *        拆分为 seg_to_pages_info_pakage_t（含 1GB/2MB/4KB 分块），
     *        供 enable_VMentry/disable_VMentry 内部 TLB 自适应拆分使用。
     */
    seg_to_pages_info_pakage_t to_pages_info() const;
};
struct kernel_vm_desc{
    // 物理区间是否已真正落地（原 MAP_PHYSICAL）。false = 只圈 VA、暂不建 V->P
    // 映射（原 MAP_NONE：堆的数据域/位图域等占位区间）。MAP_FILE / MAP_ANON
    // 当前无人使用，随旧枚举一并淘汰。
    bool is_pinterval_alloced;
    // 物理页是否完全已经分配（lazy allocation 用）。
    bool committed_full;
    vm_interval core_map;
    // 内核区间每一个区间都应该有自己的名字，方便被 kshell 查看，以及方便
    // kernel_panic 时刻转储时更容易有人机讨论焦点。允许为空；后续单独维护。
    const char* interval_name;
};

// 生成 "<prefix><十进制 id>" 形式的区间名（供 stack/commit 栈等按 tid/CPU 命名）。
// out 至少 64 字节；超长截断并保证 NUL 结尾。返回写入长度（不含 NUL）。
inline uint32_t interval_name_with_id(char* out, uint32_t cap,
                                      const char* prefix, uint64_t id)
{
    if (out == nullptr || cap == 0) return 0;
    uint32_t n = 0;
    if (prefix) {
        while (prefix[n] && n + 1 < cap) {
            out[n] = prefix[n];
            ++n;
        }
    }
    char digits[20];
    uint32_t d = 0;
    if (id == 0) {
        digits[d++] = '0';
    } else {
        while (id != 0 && d < sizeof(digits)) {
            digits[d++] = static_cast<char>('0' + (id % 10));
            id /= 10;
        }
    }
    while (d != 0 && n + 1 < cap) {
        out[n++] = digits[--d];
    }
    out[n] = '\0';
    return n;
}
struct vm_interval_payload{
    vm_interval interval;
    uint64_t is_fixed_property:1;
};
struct p_interval{//默认4k页
    uint64_t ppn;
    uint64_t pages_count;
};
int vm_interval_to_pages_info(seg_to_pages_info_pakage_t &result, vm_interval interval);
extern loaded_VM_interval* VM_intervals;
extern uint64_t VM_intervals_count;
extern phymem_segment *phymem_segments;
extern uint64_t phymem_segments_count; 