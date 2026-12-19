#pragma once
#include <stdint.h>
#include "memory/memory_base.h"
#include "abi/src_loc.h"
#include "abi/boot.h"   // movable_file_entry_t（pages_arr movable 纯物理描述符）

// ════════════════════════════════════════════════════════════════
// page_frame_state_mgr — 页框状态管理器（原 all_pages_arr 重构）
//
// 持有数据（adopt 一次性落账，唯一权威结构）：
//   - pages_arr（page[] 状态数组，1B/页）：init 穿越的 mem_map；adopt 只把
//     init_tmp_use_mem 一次性回收为 free，其余状态收养即冻结不覆写
//   - free_segs（信息包内 free_seg_descriptors_table 只读指针）+ phymem_segments：
//     区间 base / 页数 / mem_map 下标按需解析，零拷贝、零分配
//   - early_alloc_closed：初始分配关闭控制位
//
// 空闲段（free runs）不持有：是区间 + mem_map 的投影。FPA 收养经
// interval_at() 逐条解析（零分配、不拷贝，无论状态），由 FPA 新初始化
// 自行分桶、从脏 order-0 向上折叠，无需预解析 run 表。
//
// 状态接口分两类：
//   - 物理地址型（state_set / state_query / kind_check）：经 intervals 定位，
//     kind_check / idx_base_kind_check 返回 bool（全找到且全匹配才 true）。
//   - 纯索引型（idx_base_*）：直接操作 pages_arr 内部条目下标，刻意不做
//     跨 interval 检查，只做越界校验。
//
// 错误约定（开发期）：SRC_LOC() 应急盖戳（见 abi/src_loc.h），不编排语义错误树。
//   adopt/state_set/state_query/idx_base_state_* → loc_code_t：0=成功，非0=SRC_LOC()。
//   early_alloc → phyaddr_t：成功=物理基址，失败=0。
// ════════════════════════════════════════════════════════════════

class page_frame_state_mgr {
public:
    // 空闲段瞬态结构（free_segs_get 返回类型；FPA 消费后释放）
    /*struct free_segs_t {
        uint64_t count;
        struct entry_t { phyaddr_t base; uint64_t size; };
        entry_t* entries;
    };*/
    //不需要
public:
    // 区间只读视图：每次按需从 free_segs_descriptors_table + phymem_segments
    // 解析，不复制、不占内存。scan 游标已删除（early_alloc 只在 FPA 构造期用
    // 个位数次，从区间头扫描足够）。
    struct interval_view_t {
        phyaddr_t base;               // 经全局 phymem_segments 解析的物理基址
        uint64_t  numof4kbpgs;
        uint64_t  baseidx_in_memmap;
    };

private:
    static page*    pages_arr;             // mem_map 状态数组（权威账本）
    static uint64_t pages_arr_entry_count; // = pages_arr 字节数（sizeof(page)==1）
    static bool     early_alloc_closed;    // 初始分配关闭控制位

    // 信息包内 free_seg_descriptors_table 的只读指针（transfer_package，
    // 终身有效）；区间随用随解析，不落副本。
    static const free_seg_descriptor_t* free_segs;
    static uint64_t                     intervals_count;

    // 二分定位：返回区间下标；未命中返回 intervals_count
    static uint64_t locate_interval_idx(phyaddr_t base);

public:
    // 按索引解析区间（FPA 逐条遍历用）：非法下标 / 越界返回 false。
    static bool interval_at(uint64_t idx, interval_view_t* out);
    // 收养（exec_env_prepare 早期，早于 FPA）：
    //   pages_arr_file — pages_arr movable 资产（纯物理描述符 base_ppn/size，无 KMMU
    //                     映射）。本模块经主窗口（PHYACC_VA）把物理基址重链成可访问
    //                     VA 作为 mem_map 线性基址——调用方必须先 PhyAddrAccessor::Init。
    //   free_segs/count — free_segs_descriptors_table（init 穿越，索引式）
    // 收养 = 构建 intervals + 记账 + 一次性回收 init_tmp_use_mem → free，
    // 其余 mem_map 状态不覆写。
    static loc_code_t adopt(const movable_file_entry_t* pages_arr_file,
                            const free_seg_descriptor_t* free_segs,
                            uint64_t free_segs_count);

    // ── 状态接口 ──
    static loc_code_t state_set(phyaddr_t phybase, uint64_t page_count, page_state_t state);
    static loc_code_t state_query(phyaddr_t phyaddr, page_state_t* out_state);
    // 区间页框种类校验：仅当全部页框在 pages_arr 内被找到且状态都 == expected 才返回 true，其它 false
    static bool kind_check(phyaddr_t phybase, uint64_t page_count, page_state_t expected);
    // 下面三个 idx_base 接口只基于 pages_arr 内部索引（mem_map 条目下标），
    // 刻意不做跨 interval 检查——只做越界（pages_arr_entry_count）校验。
    static loc_code_t idx_base_state_set(uint64_t base_idx, uint64_t page_count, page_state_t state);
    static loc_code_t idx_base_state_query(uint64_t base_idx, page_state_t* out_state);
    // 越界直接 false
    static bool idx_base_kind_check(uint64_t base_idx, uint64_t page_count, page_state_t expected);

    // ── 地址 / pages_arr 索引互转（只做合法性校验，不改状态）──
    // phyaddr → mem_map 条目下标；不在任何 interval 内 / 越界返回 SRC_LOC()
    static loc_code_t phyaddr_to_page_idx(phyaddr_t phyaddr, uint64_t* out_idx);
    // 下标 → 物理基址；下标越界/无归属区间返回 SRC_LOC()
    static loc_code_t page_idx_to_phyaddr(uint64_t idx, phyaddr_t* out_phyaddr);

    // ── 内部区间内存暴露（FPA 收养用，零拷贝）──
    static uint64_t intervals_count_get();   // 内部区间总数
    // 逐条解析：idx 越界或 free_seg 引用越界返回 false。
    //   FPA::Init 只读 base / numof4kbpgs，按状态/光标过滤由调用方自行决定。
    //   不复制、不分配；每次调用重新解析（区间数很小，boot 期一次遍历）。

    // ── 单地址 → 所属区间描述（批量读账本的入口）──
    // 与 intervals_view 的差别：只要落在某个区间内的一个物理地址，就把该
    // 区间的「物理基址 / 页数 / pages_arr 起始下标 / 该下标对应的 VA」一次性给出。
    // 调用方拿到 pages 指针后可直接线性读账本，不必逐页再做区间二分定位。
    // 约束：区间内页在 pages_arr 中连续，且 pages[i] 对应物理页 base + i*4096。
    // 返回非 0（SRC_LOC）当且仅当地址不在任何区间内或账本未就绪。
    struct region_desc_t {
        uint64_t   base;               // 所属区间物理基址
        uint64_t   numof4kbpgs;        // 区间总页数
        uint64_t   baseidx_in_memmap;  // 区间首页在 pages_arr 的下标
        const page* pages;             // = pages_arr + baseidx_in_memmap（区间首页 VA）
    };
    static loc_code_t region_of(phyaddr_t phyaddr, region_desc_t* out);

    // ── 初始时期接口 ──
    static phyaddr_t early_alloc(uint64_t page_count, uint8_t align_log2,
                                 page_state_t state = page_state_t::kernel_persisit);
    static void      early_alloc_close();   // 翻转控制位；翻转后 early_alloc 返回 0
    static bool      early_alloc_open();    // 控制位查询
        /*
    // ── 查询 ──
    // 即时扫描生成空闲段（堆上瞬态，调用方 delete[]；FPA 收养即用即删）
    static free_segs_t* free_segs_get();*/
    /*统一解释为什么废弃了free_segs_t相关，因为FPA现在进化为可以从脏的初始化状态开始向上折叠，不需要洁癖
    由是FPA初始化应该拿到的是空闲dram段，或者说page_frame_state_mgr里面的intervals数组（扣掉scan_base_idx）
    */
};

// ── 页级分配包装（迁移期保留于此；后续可归 FPA / out_surfaces）──
extern "C" {
    /* 契约同 memory/all_pages_arr.h：int rc + 出参，0 成功 / 负 errno。 */
    int __wrapped_pgs_valloc(void** out_va, uint64_t _4kbpgscount,
                             page_state_t TYPE, uint8_t alignment_log2,
                             const char* interval_name);
    int __wrapped_pgs_vfree(void* vbase, uint64_t _4kbpgscount);
    int stack_alloc(vaddr_t* out_base, uint64_t _4kbpgscount,
                    const char* interval_name);
}