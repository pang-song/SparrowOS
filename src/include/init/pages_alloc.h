#pragma once
#include "lib/Ktemplats.h"
#include "abi/boot.h"
#include <stdint.h>


struct mem_interval {
    uint64_t start;
    uint64_t size;
};
using phyaddr_t = uint64_t;

// phase 2 的占用声明单（init/occupied_property_table.h）。
// 只以引用形式出现，前向声明足够——不把树/容器依赖带进本头。
class occupied_property_table;
/**
 * @brief 基础内存分配器
 * 
 * 负责处理 UEFI 传递的内存描述符表，完成以下核心任务:
 * 1. 按物理地址排序所有内存段
 * 2. 检测并填充内存段之间的空隙
 * 3. 将 Loader 和 Boot Services 相关内存标记为可用 RAM
 */

class basic_allocator { 
private:
    static Ktemplats::list_doubly<EFI_MEMORY_DESCRIPTORX64>* memory_map;
    static phymem_segment*pure_mem_view;
    static uint64_t pure_view_entry_count;
    /**
     * @brief 按物理地址升序排序 (冒泡排序)
     */
    static void sort_by_physical_address();
    
    /**
     * @brief 检测并填充内存空洞
     * 
     * 在相邻内存段之间插入 EFI_RESERVED_MEMORY_TYPE 类型的描述符
     */
    static void fill_memory_holes();
    
    /**
     * @brief 回收 Loader 和 Boot Services 内存
     * 
     * 将以下类型转换为 freeSystemRam:
     * - EFI_LOADER_CODE
     * - EFI_LOADER_DATA
     * - EFI_BOOT_SERVICES_CODE
     * - EFI_BOOT_SERVICES_DATA
     * 
     * 并在转换后合并所有相邻的空闲内存段。
     */
    static void reclaim_loader_and_boot_services();
    
public:
    static uint64_t privious_alloc_end; 
    /**
     * @brief 初始化内存分配器
     * 
     * @param memory_map_ptr UEFI 提供的内存描述符表指针
     * @param entry_count 描述符条目数量
     * @return int 成功返回 0，失败返回负值错误码
     *         - 0: 成功
     *         - -1: 参数错误 (空指针或 entry_count=0)
     *         - -2: 内存分配失败
     */
    static int Init(EFI_MEMORY_DESCRIPTORX64* memory_map_ptr, uint64_t entry_count);
    static int pages_set(mem_interval interval, PHY_MEM_TYPE type);
    static phyaddr_t pages_alloc(uint64_t size,uint8_t align_log2=12);
    
    /**
     * @brief 获取纯净内存视图数组
     * 
     * 返回经过初始化处理后的内存描述符数组视图，包含所有可用 RAM 段。
     * 该视图已按物理地址排序，填充了内存空洞，并回收了 Loader/Boot Services 内存。
     * 
     * @param entry_count_ptr 输出参数，返回视图条目数量
     * @return phymem_segment* 纯净内存视图数组指针，失败返回 nullptr
     */
    static  void print_now_segs();
    static phymem_segment* get_pure_memory_view(uint64_t* entry_count_ptr);

    // ════════════════════════════════════════════════════════════════════
    // 消费接口：占用声明单 → EFI 链表（basic_allocator 侧的唯一读者）
    // ════════════════════════════════════════════════════════════════════
    /**
     * @brief 把表里每个已声明占用的区间，以 OS_KERNEL_DATA 占位回灌进 EFI 链表。
     *
     * 为什么需要：mem_map 缓冲要用 pages_alloc 挖，而挖的时候 mem_map 还不存在。
     * 树的声明必须先落到 EFI 链表上，pages_alloc 才不会把缓冲挖进 init 映像 /
     * header / loaded files。这是本类"不转生"的唯一剩余用途——所以只需要表达
     * "占位"，不需要区分语义，统一 OS_KERNEL_DATA 即可。
     *
     * 契约：
     *   · 必须在 Init() 之后、page_allocator_v2::init() 之前调用（后者要挖缓冲）。
     *   · 只读表：不修改表、不新增声明。
     *   · 只回灌"链表里当前仍是 freeSystemRam"的区间；已是非 free 的跳过——
     *     否则会把固件声明的 ACPI/MMIO/Runtime 类型覆盖成 OS_KERNEL_DATA，
     *     那是把物理事实改写成了 OS 语义，属于本表明确要消灭的混淆。
     *   · 空表合法（0 = 无占用声明）。
     *
     * @return int 0 成功；负值 = 未 Init / 区间未对齐 / 落进空洞导致 pages_set 失败
     */
    static int pages_set_from_table(const occupied_property_table& occ);
};
