#pragma once
#include "stdint.h"
#include "memory/memory_base.h"
#include "arch/x86_64/abi/pgtable45.h"
#include "arch/x86_64/abi/base.h"
#include <util/lock.h>
#include "lib/Ktemplats.h"
#include <cerrno>
namespace PAGE_TBALE_LV{
    constexpr bool LV_4=true;
    constexpr bool LV_5=false;
}
constexpr uint16_t KERNEL_SPACE_PCID=0;
extern bool pglv_4_or_5;//true代表4级页表，false代表5级页表,在KspacMapMgr.cpp存在

int VM_vaddr_cmp(kernel_vm_desc* a,kernel_vm_desc* b);
/**
 * 此类的职责就是创建虚拟地址空间，管理虚拟地址空间，
 * 此类的职责有且仅一个功能，就是管理相应的低一般虚拟地址空间，
 * 本类接口不接受低于64k的虚拟地址空间
 * 此类的职责只有映射虚拟地址空间，不提供虚拟地址空间管理功能
 * 若使用此类请自行实现虚拟地址空间的管理
 * 最多提供一个打印实际映射表的接口
 */
/* ── enable 侧实际写入统计（可选出参；nullptr = 不统计）──
 *
 * 口径（S4 起与 map_count 的「PTE 覆盖」对齐）：**原 PTE 不存在、或物理
 * 页地址变化才计对应覆盖的 4K 页数**；仅权限位原位刷新（RO→RW 等）不重
 * 复计 map_count。缺页可能在同一 chunk 上二次进入（PD 边界裁剪后剩余页），
 * 从 chunk 基址重新映射时会重复写已存在的 PTE，只有本统计能区分。
 *
 * 4 KiB PTE 计 1；2 MiB PDE 计 512；1 GiB PDPTE 计 512*512。也就是说
 * pte_new 恒为「新覆盖的 4K 页数」，与 chunk->map_count 的口径一致，
 * 不随页表层级变化。 */
struct vm_map_stats_t {
    uint64_t pte_new = 0;   /* 新覆盖的 4 KiB 页数（大页按覆盖页数折算） */
};

/* ── disable 侧实际清除统计（可选出参；nullptr = 不统计）──
 *
 * 口径：**实际从页表里清掉的 present 4K PTE 数**（本就为空的槽不算；
 * 4 KiB PTE 计 1；2 MiB PDE 计 512；1 GiB PDPTE 计 512*512）。供
 * chunk.map_count 对称扣减（R-05）使用；中途一致性失败时已清部分仍保留
 * 在计数里。 */
inline constexpr uint32_t VM_UNMAP_DEFERRED_PT_MAX = 8;

struct vm_unmap_stats_t {
    uint64_t pte_cleared = 0;   /* 实际清除的 4 KiB PTE 数（大页按覆盖页数折算） */
    /* 本次 disable 中变空、已清父项但尚未释放的页表页（PT/PD/PDPT）。
     * 调用方必须在对应的 invalidate_low_half_range 返回（全部 CPU ACK 后）
     * 调用 release_deferred_pt_pages 再归还 FPA——否则硬件页表
     * 行走/其他核旧引用仍可能读到被复用页表页，造成静默错误映射。
     * 容量 8 覆盖「单次 disable ≤ 512 页（一个 PT）」级联释放的上限 3 页
     * （PT+PD+PDPT）；调用方必须按该粒度切段并传非空 stats。 */
    uint64_t deferred_pt_free[VM_UNMAP_DEFERRED_PT_MAX] = {};
    uint32_t deferred_pt_free_count = 0;
};

/* PTE A/D 收割结果位掩码（AddressSpace::scan_clear_pte_ad / ummu_harvest_pte_ad，R3.3） */
inline constexpr uint8_t PTE_AD_ACCESSED = 1u << 0;
inline constexpr uint8_t PTE_AD_DIRTY    = 1u << 1;

/* 只读页表 walk 快照（kshell `ummu peek` 诊断用）：
 *   · 一次 AddressSpace 读锁内取出低半 VA 四级原始项与命中页尺寸；
 *   · 不写 PTE、不做 TLB 失效、不修改占用账目；
 *   · have_* 表示该级表项实际被读到；present/large/page_size_log2/paddr
 *     仅描述最终叶子；paddr 在 present 时带页内偏移，否则为 0。 */
/* 物理地址区间是否落在既有 phymem_segments 的 RAM 段内（只读、无锁、纯遍历）。
 * 判据复用 mem_type_is_dumpable_ram（与 fullmemdump/panic 恒等窗同源），
 * 仅对真实 RAM/固件 RAM/内核 RAM 放行；MMIO/设备窗口/洞一律拒绝。
 * 返回 false 时调用方不得解引用该物理地址。 */
inline bool phys_range_is_dumpable_ram(phyaddr_t pa, uint64_t bytes)
{
    if (bytes == 0 || phymem_segments == nullptr || phymem_segments_count == 0)
        return false;
    if (pa > ~0ull - bytes) return false;
    const phyaddr_t end = pa + bytes;
    for (uint64_t i = 0; i < phymem_segments_count; ++i) {
        const phymem_segment& s = phymem_segments[i];
        if (s.size == 0 || !mem_type_is_dumpable_ram(s.type)) continue;
        if (s.start > ~0ull - s.size) continue;
        const phyaddr_t send = s.start + s.size;
        if (pa >= s.start && end <= send) return true;
    }
    return false;
}
struct vm_peek_result_t {
    uint64_t pml4e = 0;
    uint64_t pdpte = 0;
    uint64_t pde   = 0;
    uint64_t pte   = 0;
    uint8_t  have_pml4e = 0;
    uint8_t  have_pdpte = 0;
    uint8_t  have_pde   = 0;
    uint8_t  have_pte   = 0;
    uint8_t  present    = 0;
    uint8_t  large      = 0;
    uint8_t  page_size_log2 = 0;
    uint8_t  bad_table  = 0;   /* 下级页表 Phys 地址不在主窗口，停止 walk */
    uint64_t paddr      = 0;
};

class AddressSpace//到时候进程管理器可以用这个类创建，但是内核空间还是受内核空间管理器管理
{   
    private:
    phyaddr_t pml4_phybase;
    uint64_t occupyied_size;
    uint64_t tlb_holding_bitmap[(MAX_PROCESSORS_COUNT+63)/64];
    /* per-AS TLB 失效 epoch：每次范围失效（PTE 修改后、发 IPI 前）递增。
     * 加载侧用「先置位图（seq_cst）→ 读 epoch（seq_cst）」与失效侧
     * 「先递增 epoch（seq_cst）→ 快照位图（seq_cst）」形成全序：
     * 要么被点名（在位图快照内），要么看到新 epoch 在切回前本地刷新。
     * 只在持 AddressSpace::lock 时递增/快照（见 tlb_invalidate_prepare）。 */
    uint64_t tlb_epoch = 0;
    constexpr static uint64_t PAGE_LV4_USERSPACE_SIZE=0x00007FFFFFFFFFFF+1;
    constexpr static uint64_t PAGE_LV5_USERSPACE_SIZE=0x00FFFFFFFFFFFFFF+1;
    static constexpr uint32_t _4KB_SIZE=0x1000;
    static constexpr uint32_t _2MB_SIZE=1ULL<<21;
    static constexpr uint32_t _1GB_SIZE=1ULL<<30;
    static constexpr uint32_t ADDR_VM_BOTTOM=4*_4KB_SIZE;
    spinrwlock_cpp_t lock;
    /* 引用计数（0.1 线程共享 AS）：每个用户线程持一份；进程 PCB 不单独持有。
     * 初值 0；leader 在 user_task_init 成功时 add_ref（=1），新线程再 add_ref。
     * 线程退出 put_ref；归零只表示「可以析构」，真正的 delete 仍由 reaper
     * （process_release_resources）在确认 refcount==0 后做——先退出的线程绝
     * 不能把别的核还在跑的 AS 析构掉。gKernelSpace 从不 add/put，恒 0。 */
    uint32_t refcount = 0;
    /* ── 0.2.3 阶段6 R1：回收路径保活引用（与线程 refcount 分开）──
     * reclaim_state 打包：bit63 = reclaim_dying，低 63 位 = reclaim_refs。
     * as_try_get_reclaim 单原子 CAS 同时检查 !dying 并 ++refs（零锁）；
     * as_begin_destroy 置 dying 后不再有新引用；teardown 必须在 purge/delete
     * AS 之前线程态 drain reclaim_refs == 0。保护对象：AS 对象本身（及它锚住
     * 的 process_vm_table），不是页表锁；不建立任何锁序边。 */
    static constexpr uint64_t kReclaimDyingBit = 1ull << 63;
    uint64_t reclaim_state = 0;
    static constexpr uint32_t TLB_CPU_MASK_WORDS =
        (MAX_PROCESSORS_COUNT + 63) / 64;
    /* 失效两阶段（调用方持 AddressSpace::lock 写锁时调 prepare，随后
     * 出锁再调 execute；execute 内才做本地刷新 + returnable IPI/Wait ACK，
     * 绝不持 AS 锁发阻塞 IPI）。 */
    uint64_t tlb_invalidate_prepare(uint64_t* target_mask_out);
    void tlb_invalidate_execute(uint64_t vpn, uint64_t npages, uint64_t epoch,
                                const uint64_t* target_mask);
    public:
    AddressSpace();
    /*
     * 低半区（用户 VA）建立映射（4K/2M/1G 自适应分块）。
     * 返回：
     *   0            成功；低于 ADDR_VM_BOTTOM 的前缀会被裁剪（副作用见下）
     *   -EINVAL      区间非法/未对齐/跨越用户地址空间上界/物理基址非法
     *   -EOPNOTSUPP  5 级页表未支持或命中 1G/2M 大页无法作为子表继续拆分
     *   -EIO         页表项/页表页结构一致性失败
     *   -ENOMEM      页表页分配失败
     * 失败副作用：可能已写入部分页表项（stats.pte_new 保留已覆盖计数），
     *             occupied_size 仅在全部成功后更新（与旧实现一致）。
     */
    int enable_low_half_vm_interval(vm_interval interval,
                                    vm_map_stats_t* stats = nullptr);
    /*
     * 低半区撤销映射并回收空页表页。
     * 返回：
     *   0            成功（未映射槽位按 no-op 跳过）
     *   -EINVAL      区间非法/未对齐/物理基址过小
     *   -EOPNOTSUPP  5 级页表未支持或命中大页无法拆分
     *   -EIO         页表项内容与预期不一致（一致性违例）
     * 失败副作用：可能已清掉部分 PTE（stats.pte_cleared 保留已清计数）。
     * 活页表回收：变空页已清父项并记入 stats.deferred_pt_free（调用方须在
     * invalidate_low_half_range 等全部 ACK 后调 release_deferred_pt_pages）；
     * stats==nullptr 为遗留路径，会立即归还空页表页，不得用于并发回收。
     */
    int disable_low_half_vm_interval(vm_interval interval,
                                     vm_unmap_stats_t* stats = nullptr);

    /* 释放 disable_low_half_vm_interval 记入 stats 的 deferred 页表页。
     * 前置：对应范围的 invalidate_low_half_range 已完成（全部目标核 ACK）。
     * 页表页被释放前先做一次「整 PCID」TLB + paging-structure cache 失效
     * （范围 INVLPG/INVPCID type0 只清该地址，同 2MiB 区其它 VA 可能仍缓存
     * 指向该 PT 页的上一级项 → 复用后静默错映射）；然后才归还 FPA。
     * 可在任意线程态调用；不持 AS 锁；host 桩实现为只清计数。 */
    void release_deferred_pt_pages(vm_unmap_stats_t* stats);

    /* 失效 [vpn, vpn+npages) 的 TLB（2026-12-15）：持 AS 写锁递增 epoch +
     * 快照 PCID 缓存持有位图，出锁后本核精确刷新 + 定向 returnable IPI 到
     * 其余持有核并等全部 ACK；大范围退化为整 PCID 失效，无 INVPCID 目标核
     * 单核 all-context 兜底。只做 TLB 失效，不改页表、不动占用账目。 */
    /*
     * 失效 [vpn, vpn+npages) 的 TLB。返回：
     *   0 成功（npages==0 为 no-op）；-EOPNOTSUPP 5 级页表；-EINVAL 参数溢出/越界。
     * 失败副作用：无（不改页表/占用账目）。
     */
    int invalidate_low_half_range(uint64_t vpn, uint64_t npages);

    /* 按范围改写「已存在」的 4KB PTE 的 access / cache 位，保留 ppn。
     * 不分配页、不动上级页表、不改 VMA；未映射（或大页）页跳过/报错见实现。
     * PTE 改写在 AS 写锁内完成并发布 epoch，出锁后执行同上的本地精确刷新 +
     * 定向跨核 shootdown（等全部目标 ACK 才返回）；供 mprotect 权限刷新使用。 */
    /*
     * 原位改写已映射 4K PTE 的权限/缓存位（保留 ppn；未映射页跳过）。
     * 返回：
     *   0            成功（npages==0 为 no-op）
     *   -EINVAL      参数溢出或越出用户区
     *   -EOPNOTSUPP  5 级页表，或范围内命中 1G/2M 大页无法拆分
     * 失败副作用：大页命中发生在首次写 PTE 之前，无修改。
     */
    int protect_low_half_range(uint64_t vpn, uint64_t npages, pgaccess access);

    /* 扫描 [vpn, vpn+npages) 的 4K present 叶子 PTE 的 dirty 位（0.2.2.5 D0-1）：
     *   · 只处理 present 的 4K 叶子 PTE；上级表项不存在 → 未映射跳过；
     *   · 命中 1GB/2MB 大页 → 返回 FAIL（BAD_VMENTRY_CANT_SPLIT）；已清部分仍
     *     会写回 out_vpns 并做 TLB 失效；
     *   · PTE.dirty==1：在 AS 写锁内清 D 位写回 PTE，并记录该 vpn 到
     *     out_vpns（最多 cap 条）；写锁内只做页表读写，不分配、不改
     *     present/ppn/权限/占用账目；
     *   · cap 满时停在下一条仍为 dirty 的 vpn 并写进 *cursor（不清它，留待
     *     下一批）；扫到范围尾时 *cursor = vpn+npages。输入 *cursor 为扫描
     *     起点（经 clamp 到 [vpn, vpn+npages]）；
     *   · 出 AS 写锁后对已清 D 的连续区间调用 invalidate_low_half_range
     *     （两阶段：本地刷新 + 跨核 shootdown；绝不在 AS 锁内发 IPI/等待）；
     *   · 返回 OUT 实际记录数（*out_count），返回成功除非边界/大页/TLB 错误。
     * 调用方必须是线程态 IF=1、不得持任何 IF=0 自旋锁（含 host.lock）。 */
    /*
     * 扫描并清除范围内 present 4K PTE 的 dirty 位。
     * 返回：
     *   0            成功；*cursor / *out_count 给出扫描进度与实际清位数
     *   -EINVAL      输出指针为空/cap==0/参数溢出或越界
     *   -EOPNOTSUPP  5 级页表，或命中 1G/2M 大页（已清部分仍记入 out_vpns）
     *   -EIO         TLB 失效失败（已清位保留，调用方须视为部分生效）
     * 失败副作用：命中大页时此前已清位/已记录仍生效。
     */
    int scan_clear_pte_dirty(uint64_t vpn, uint64_t npages,
                             uint64_t* out_vpns, uint32_t cap,
                             uint64_t* cursor, uint32_t* out_count);

    /* 扫描 [vpn, vpn+npages) 的 present 4K PTE 并清除 A 和 D 位（R3.3）：
     *   · 只处理 4 级页表、低半用户区、present 4K 叶子 PTE；上级表项缺页 =
     *     未映射跳过；命中 1GB/2MB 大页返回 -EOPNOTSUPP（已处理部分仍记录
     *     并做 TLB 失效）；
     *   · 对 A/D 非零的 PTE，在 AS 写锁内用原子 CAS 循环写回 raw & ~(A|D)；
     *     若硬件并发置 A/D 导致 CAS 失败，重读并合并进 out_bits（不丢位）；
     *   · out_vpns 升序返回被清位 vpn，out_bits[i] 为 PTE_AD_ACCESSED |
     *     PTE_AD_DIRTY 组合；cap 满停在「下一条 A 或 D 非零且尚未清位」的
     *     PTE 上（不清它），cursor 指向该 vpn 供下一批继续；
     *   · *cursor 输入为起始 vpn（clamp 到 [vpn, vpn+npages]），输出下一次
     *     起点；*out_count 返回本批记录条数；npages==0 为成功 no-op；
     *   · 出 AS 写锁后对已清位的连续 vpn 段调用 invalidate_low_half_range
     *     （本地刷新 + 定向跨核 shootdown 等 ACK；绝不在 AS 锁内发 IPI）；
     *   · 调用方必须线程态 IF=1、不得持任何 IF=0 自旋锁（含 host.lock）；
     *   · 零堆分配；大页/TLB 失败返回负 errno，已清位/已记录部分仍生效。
     * 返回：
     *   0            成功
     *   -EINVAL      参数空/cap==0/范围越界或溢出
     *   -EOPNOTSUPP  5 级页表，或命中 1G/2M 大页（已处理部分仍有效）
     *   -EIO         TLB 失效失败（已清位保留，部分完成） */
    int scan_clear_pte_ad(uint64_t vpn, uint64_t npages,
                          uint64_t* out_vpns, uint8_t* out_bits,
                          uint32_t cap, uint64_t* cursor,
                          uint32_t* out_count);
    struct tlb_invalidate_flags{
        uint64_t hardware_addresspace_id;
        uint16_t if_not_currunt_space:1;
        uint16_t if_hardware_addresspace_id_valid:1;
    };
    /*
     * 对 VM 描述覆盖范围逐页失效 TLB。
     * 返回：0 成功；-EINVAL 区间拆解失败；-EIO 遇到非法页大小（内部错误）。
     */
    int invalidate_tlb_of_VM_desc(kernel_vm_desc desc,tlb_invalidate_flags flags);
    /*
     * 新建根页表并填高半共享项（new 完后立即调用）。
     * 返回：0 成功；-ENOMEM 根页表页分配失败；-EIO 底层账本失败。
     * 失败副作用：pml4_phybase 保持 0。
     */
    int second_stage_init();
    uint64_t get_occupyied_size(){
        return occupyied_size;
    }
    /*
     * 翻译低半用户虚拟地址（只读页表，不改变映射）。
     * 返回：
     *   0         成功，*out_paddr 为带页内偏移的物理地址
     *   -EINVAL   参数空或命中内核高半地址
     *   -ENOENT   任一级页表项不存在
     *   -EOPNOTSUPP 5 级页表未支持
     * 失败副作用：无（*out_paddr 置 0）。
     */
    int vaddr_to_paddr(vaddr_t vaddr, phyaddr_t* out_paddr);
    /* 只读快照四级页表项（诊断；不改 PTE/TLB/占用账目，不分配）：
     * 持 AS 读锁遍历低半 VA；返回 0（含中间项缺失/large leaf，如实写 out），
     * -EINVAL 参数非法/高半地址，-EOPNOTSUPP 5 级页表。 */
    int peek_low_half_va(vaddr_t vaddr, vm_peek_result_t* out);
    phyaddr_t get_root_table_phybase(){
        return pml4_phybase;
    }
    void unsafe_load_pml4_to_cr3(uint16_t pcid);//这个接口会直接把当前页表加载到cr3寄存器
    
    bool tlb_on_set();
    bool tlb_on_clear();
    uint64_t tlb_epoch_read() const {
        return __atomic_load_n(&tlb_epoch, __ATOMIC_SEQ_CST);
    }
    uint64_t* get_tlb_hoding_bitmap(){
        return tlb_holding_bitmap;
    }
    /* AS 销毁前置（2026-12-15）：对本 AS 缓存/在线所在 CPU 做定向清理，
     * 清空各核 pcid_complex.entries[1..5] 中指向本 AS 的指针并失效对应
     * PCID 的 TLB，然后清零 tlb_holding_bitmap。必须在所有用户任务离核、
     * refcount==0 之后、delete AS 之前调用（thread IF=1；内部用 returnable
     * IPI 等全部目标 ACK，避免后续 LRU 逐出踩已释放的 victim_as）。 */
    void purge_pcid_caches_before_destroy();
    /* 线程共享 AS 的引用计数（原子）。add_ref 恒成功；put_ref 返回递减后的值，
     * 0 = 最后一个持有者已释放，允许析构（但析构仍由 reaper 执行）。 */
    void add_ref();
    uint32_t put_ref();
    uint32_t ref_count();
    /* ── 0.2.3 阶段6 R1：回收保活引用（零锁原子，见 reclaim_state 注释）──
     *   as_try_get_reclaim：dying 后失败；成功时 reclaim_refs+1（调用方配对
     *     as_put_reclaim）；不得在持任何 IF=0 自旋锁的临界区内睡眠/发 IPI。
     *   as_begin_destroy：置 dying（幂等）；此后新引用失败。
     *   as_put_reclaim：归还一个回收引用（原子--）。
     *   as_reclaim_refs / as_reclaim_dying：只读观测（teardown drain）。 */
    bool as_try_get_reclaim();
    void as_put_reclaim();
    void as_begin_destroy();
    uint32_t as_reclaim_refs() const;
    bool as_reclaim_dying() const;
    ~AddressSpace();//如果cr3还装载这这个页表，删除会在堆里释放根表，虽然不会马上报错但是极度危险，最好别这么干
};
extern AddressSpace*gKernelSpace;

cache_table_idx_struct_t cache_strategy_to_idx(cache_strategy_t cache_strategy);
int VM_desc_cmp(const kernel_vm_desc& a,const kernel_vm_desc& b);
class kpoolmemmgr_t;
class kspace_vm_table_t:Ktemplats::RBTree<kernel_vm_desc,VM_desc_cmp>
{
public:
    using Node = Ktemplats::RBTree<kernel_vm_desc,VM_desc_cmp>::Node;
// v3: 精简 alloc_flags_t（链接堆已删除，不再有强制首堆的位）
static constexpr alloc_flags_t specify_alloc_flag={
    .is_when_realloc_force_new_addr=false,
    .align_require_log2=3
};
protected:
    Node* allocate_node(const kernel_vm_desc& val) override;
    void deallocate_node(Node* node) override;
private:
    vaddr_t last_alloc_end=0;  // 缓存上次分配的虚拟地址结尾，用于优化连续分配场景
    // 表锁：所有成员一律用 spinlock_interrupt_about_guard 取用（先关中断再上锁），
    // 不再出现裸 lock() —— 本树会被 IF=0 的按需映射路径增删，裸 lock() 的
    // 「持锁但 IF=1」窗口是同核重入自死锁的入口。
    spinlock_cpp_t lock;
    public:
    void all_node_print();
    kspace_vm_table_t();
    // 锁内定位并【值拷贝】命中区间：vaddr 落在某区间 [vbase, vbase+byte_cnt())
    // 时返回 true，*out 为锁内快照。
    // 为什么不返回 Node*：旧接口解锁后交付节点指针，调用方在锁外读 data，
    // 一旦并发 remove，erase 会 free 节点和字符串 —— 悬空引用。
    // 副本的 interval_name 一律置空：字符串所有权仍归节点，解锁后就可能被释放；
    // 需要名字的调试路径用 snapshot_after / all_node_print（它们自己做了拷贝）。
    bool search(vaddr_t vaddr, kernel_vm_desc* out);
    // 三段拷贝 + 节点/字符串内部分配：
    //   · 外部传入的 interval_name 只在本调用期间有效；insert 在堆上复制一份，
    //     节点被 erase/clear 时由 deallocate_node 确定性释放；
    //   · 任一步分配失败 → false，树不变、已复制的字符串立即归还；
    //   · 重复区间/等键 → false（同样归还字符串）。
    bool insert(bool is_pinterval_alloced, bool committed_full,
                const vm_interval& core_map, const char* interval_name);
    int remove(vaddr_t vaddr);//删除区间若vaddr落在其 [core_map.vbase(), +byte_cnt())
    vaddr_t alloc_available_space(uint64_t size,uint32_t target_vaddroffset);
    // ── 快照式枚举（供 kshell 等调试打印；勿在临界区内做任何堆分配/I-O）──
    // 在【关中断 + 表锁】的小临界区内，把按 start 升序、start > after_start 起的最多
    // max_count 个 kernel_vm_desc 拷进 out，返回实际拷贝数（0 = 已到末尾）。first=true 时忽略
    // after_start，从最小节点开始。
    // 为什么这么拧：
    //   · 树上 insert/remove 可能来自 IF=0 路径（缺页/IRQ 的按需映射）→ 取锁必须关中断，
    //     否则本核被中断抢占后重入 lock.lock() 自旋到死。
    //   · 出临界区后调用方才可 out.print（输出切片每条 operator new）= 持副本离场。
    //   · 断点用 after_start = 上批最后一条的 start（严格 >），保证不断进/不死循环；
    //     并发增删可能漏掉 start 已越过断点的新节点 —— 调试视图可接受。
    uint32_t snapshot_after(vaddr_t after_start, bool first, kernel_vm_desc* out, uint32_t max_count);
};
extern kspace_vm_table_t*kspace_vm_table;
/**
 * 这个类的职责有且仅有一个功能，就是管理内核空间，
 * 通过kspacePML4暴露给AddressSpace::sharing_kernel_space()强制复制高一半pml4e
 * 以及类内的kspaceUPpdpt同步所有进程空间的内核结构
 * 此类全局唯一，只管理高128tb虚拟地址空间
 */
struct KspacePageTableStatisitcs
{
    uint64_t enable_vmentry_count;
    uint64_t disable_vmentry_count;
    uint64_t invalidate_tlb_count;
    uint64_t broadcast_invalidate_tlb_count;
    uint64_t tran_to_phy_entry_count;
    struct pages_set_stistics
    {
        uint64_t no_leaf_entry_set;
        union{
        struct{
            uint64_t PDPTE_HUGE_set_count;
            uint64_t PDE_HUGE_set_count;
            uint64_t PTE_set_count;
        }x86_64;
    }specific;
    } pages_set;
    struct pages_clear_stistics
    {
        uint64_t no_leaf_entry_clear;
        union{
        struct{
            uint64_t PDPTE_HUGE_set_count;
            uint64_t PDE_HUGE_set_count;
            uint64_t PTE_set_count;
        }x86_64;
    }specific;
    } pages_clear;
};
extern KspacePageTableStatisitcs*kspace_pagetable_statistics;
class KspacePageTable//使用上面的位域结构体，在初始化函数中直接用，但在后续正式外部暴露接口中对页表项必须用原子操作函数
{
    public: 
static constexpr PageTableEntryUnion high_half_template={
    .pml4={
        .present=1,
        .RWbit=1,
        .KERNELbit=0,
        .PWT=0,
        .PCD=0,
        .accessed=0,
        .reserved=0,
        .pdpte_addr=0,
        .reserved2=0,
        .EXECUTE_DENY=0
    }
};

private://后面五级页表的时候考虑选择编译
friend AddressSpace;
static PageTableEntryUnion *kspaceUPpdpt;
static phyaddr_t kspace_uppdpt_phyaddr;
static constexpr uint64_t PAGELV4_KSPACE_BASE=0xFFFF800000000000;
static constexpr uint64_t PAGELV5_KSPACE_BASE=0xFF00000000000000;
static constexpr uint64_t PAGELV4_KSPACE_SIZE=1ULL<<(48-1);
static constexpr uint64_t PAGELV5_KSPACE_SIZE=1ULL<<(57-1);

static constexpr uint32_t _4KB_SIZE=0x1000;
static constexpr uint32_t _2MB_SIZE=1ULL<<21;
static constexpr uint32_t _1GB_SIZE=1ULL<<30;
//这个数组按照虚拟地址从小到大排序,规定虚拟地址是主键
static spinlock_cpp_t GMlock;
friend AddressSpace::AddressSpace();
/* 4 级页表 setter/clear：0 成功；-EINVAL 参数/对齐非法；-ERANGE 越界跨边界；
 * -ENOMEM 页表页分配失败；-EIO 命中大页/子表缺失等一致性错误。 */
static int _4lv_pdpte_1GB_entries_set(phyaddr_t phybase,vaddr_t vaddr_base,uint16_t count,pgaccess access);//这里要求的是不能跨父页表项指针边界

static int _4lv_pde_2MB_entries_set(phyaddr_t phybase,vaddr_t vaddr_base,uint16_t count,pgaccess access);//这里要求的是不能跨页目录指针边界

static int _4lv_pte_4KB_entries_set(phyaddr_t phybase,vaddr_t vaddr_base,uint16_t count,pgaccess access);//这里要求的是不能跨页目录边界

static void invalidate_seg();
/**
 * 删除对应1个pde下对应的pte项，如果检测到全部pte项被删除则回收对应的pde项
 */
static int _4lv_pte_4KB_entries_clear(vaddr_t vaddr_base,uint16_t count);//这里要求的是不能跨页目录边界

static int _4lv_pde_2MB_entries_clear(vaddr_t vaddr_base,uint16_t count);//这里要求的是不能跨页目录指针边界

static int _4lv_pdpte_1GB_entries_clear(vaddr_t vaddr_base,uint16_t count);//这里要求的是不能跨父页表项指针边界
/* 页表 walk 取原始项 + 页尺寸。返回：0 成功；-EOPNOTSUPP 5 级；-ENOENT 表项不存在；-EIO 内部错误。 */
static int v_to_phyaddrtraslation_entry(vaddr_t vaddr,PageTableEntryUnion& result,uint32_t&page_size);
public:
/*
 * 在内核高半建立映射。
 * 返回：0 成功；-EINVAL 区间非法/对齐非法；-ERANGE 切块越界；
 *       -ENOMEM 页表页分配失败；-EIO 页表结构一致性失败。
 * 失败副作用：可能已写入部分页表项（与旧实现一致）。
 */
static int enable_VMentry(const vm_interval& interval);
/*
 * 撤销映射并输出被清区间描述，同时填充 shared_inval_kspace_VMentry_info。
 * 返回：
 *   0        成功，*out_pkg 为待 TLB 失效区间描述（out_pkg 必非空）
 *   -EINVAL  out_pkg 空 / 区间非法
 *   -ERANGE  切块越界
 *   -EIO     页表结构/清理一致性失败
 * 失败副作用：可能已清掉部分 PTE。
 */
static int disable_VMentry(const vm_interval& interval, seg_to_pages_info_pakage_t* out_pkg);
static constexpr pgaccess PG_RW={1,1,1,0,1,WB};
static constexpr pgaccess PG_RWX ={1,1,1,1,1,WB};
static constexpr pgaccess PG_R ={1,0,1,0,1,WB};
/* 初始化内核空间页表管理器（一次性）。返回：0 成功。 */
static int Init();
/* 翻译高半内核 VA。返回：0 成功且 result 为页基址；-EOPNOTSUPP 5 级；
 * -ENOENT 表项不存在；-EIO 内部错误。 */
static int v_to_phyaddrtraslation(vaddr_t vaddr,phyaddr_t& result);
/**
 * 同一次 walk，但返回**带页内偏移**的完整物理地址，并回传命中页的尺寸。
 *
 * 为什么不能直接拿 v_to_phyaddrtraslation 的结果加 `vaddr & 0xFFF`：
 * 它只回页基址。2 MiB / 1 GiB 大页下页内偏移分别是 `& 0x1FFFFF` /
 * `& 0x3FFFFFFF`，用 4 KiB 的偏移去补会整段差一个页内偏移量，
 * 连续性判定于是把每一页都判成“断点”。
 *
 * 另外补查 4 KiB 分支的 present 位：底层 walker 对 PTE 只看原始值、
 * 不查存在位，未映射页也会“成功”返回一个垃圾页框。
 */
/* 同 v_to_phyaddrtraslation，但 result 带页内偏移且回传 page_size。
 * 返回：0 成功；-EOPNOTSUPP 5 级；-ENOENT 未映射；-EIO 内部错误。 */
static int v_to_phyaddrtraslation_full(vaddr_t vaddr, phyaddr_t& result,
                                       uint32_t& page_size);
};
extern "C" void shift_addresSpace(AddressSpace* new_address_space);

/* 用户态 AS 定向 TLB shootdown 生产观测（kshell tlbstat 消费）。
 * per-CPU handled/miss 来自 gs_complex_t 专用槽（非 out_interrupt_count）；
 * 全局 last_* 由写者持叶锁 + seqlock 发布，读侧无撕裂快照。 */
struct utlb_stats_snapshot_t {
    uint32_t cpu_count;
    uint64_t shootdown_total;
    uint64_t last_target_mask;   /* 最近一次定向远端目标掩码（不含本核） */
    uint64_t last_range_pages;
    uint64_t last_epoch;
    uint64_t ipi_handled[MAX_PROCESSORS_COUNT];
    uint64_t ipi_miss[MAX_PROCESSORS_COUNT];
};
void utlb_stats_snapshot(utlb_stats_snapshot_t* out);
void utlb_stats_reset();
/* 架构 TLB 刷新原语（AddresSpace_lowhalf.cpp；带 CPUID 能力门，绝不 #UD） */
bool x86_cpu_has_invpcid();
void x86_flush_local_pcid(uint16_t pcid);
void x86_flush_local_all_tlb();
void x86_invpcid_invalidate_addr(uint16_t pcid, uint64_t vaddr);
/* 用户态 AddressSpace 精准点名 TLB shootdown 请求包（栈上，调用期间有效；
 * 发送方等全部目标 ACK 后才返回/允许上层释放帧）。vpn/npages 为 4K 页范围。 */
struct uspace_tlb_shutdown_infopak
{
    AddressSpace* target_space;
    uint64_t vpn;
    uint64_t npages;
    uint64_t epoch;
};
/* 远端 IPI handler（目标核 IF=0 叶子执行）：返回 1=命中并失效，0=脱靶空操作 */
extern "C" uint64_t utlb_invalidate(uspace_tlb_shutdown_infopak* pak);
extern spinlock_cpp_t kspace_pagetable_modify_lock;//此锁的用途在于保证“修改vm区间红黑树+修改页表结构”的原子性
extern "C" int userspace_compatible_phymem_direct_map_enable();
/* Kspace_pinterval_alloc_and_map：自动分配内核 VA 并映射物理页。
 * 返回：0 成功（*out_vbase 为映射基址，非 0）；-EINVAL 参数/out 非法；
 * -ENOMEM VA 分配或区间登记失败；-EIO 页表映射失败（已回滚登记）。 */
extern "C" int Kspace_pinterval_alloc_and_map(vm_interval interval, vaddr_t* out_vbase, const char* interval_name);
/* Kspace_phyaddr_direct_map：指定内核 VA 建立映射。
 * 返回：0 成功；-EINVAL 区间非法；-ENOMEM 区间登记失败；-EIO 页表映射失败
 * （已回滚登记）。 */
extern "C" int Kspace_phyaddr_direct_map(vm_interval interval, const char* interval_name);
/* Kspace_phyaddr_direct_unmap：撤销指定映射并广播 TLB 失效。
 * 返回：0 成功；-EINVAL 区间非法；-ENOENT 映射不存在；-EIO 撤销失败。 */
extern "C" int Kspace_phyaddr_direct_unmap(vm_interval interval);
/* broadcast_invalidate_tlb：广播 TLB 失效；超时直接 panic。
 * 返回：0 成功（pak 空为 no-op）。 */
extern "C" int broadcast_invalidate_tlb(seg_to_pages_info_pakage_t* pak);
extern "C" int userspace_compatible_phymem_direct_map_disable();

/**
 * kernel_va_to_phys_contiguous — 高半内核 VA 区间 → 物理地址（要求物理连续）。
 *
 * 第一版边界（2026-11-08 设计方裁定）：
 *   · 只认高半内核地址（`is_addr_kernel_address`）；低半/用户地址 → false；
 *   · 整段落在 `Kspace_phyaddr_access_window`（[0, dram_top) 的直映射窗）内：
 *     **免检**，`pa = pbase + (va - vbase)` —— 窗口按定义就是恒等映射；
 *   · 窗口外：从 va 到 va+len-1 逐 **4 KiB 边界**取样翻译，要求
 *     `(pa_i - va_i)` 恒定；任一页未映射、或出现断点 → false；
 *   · **不兜底、不拷贝**：false 就是 false，调用方自己决定报错还是降级。
 *
 * 为什么只采页边界：同一页内部天然连续，断点只可能出现在页边界上。
 *
 * 语境：线程上下文（读页表，不睡眠）。本函数不保证并发 unmap 下的稳定性——
 * 调用方必须保证这块内存在用完之后才释放/重映射。
 */
extern "C" bool kernel_va_to_phys_contiguous(vaddr_t va, uint64_t len,
                                             phyaddr_t* out_pa);
