#pragma once
#include "stdint.h"
#include "memory/memory_base.h"
#include "arch/x86_64/abi/pgtable45.h"
#include "arch/x86_64/abi/base.h"
#include <util/lock.h>
#include "lib/Ktemplats.h"
#include "memmodule_err_definitions.h"
namespace PAGE_TBALE_LV{
    constexpr bool LV_4=true;
    constexpr bool LV_5=false;
}
constexpr uint16_t KERNEL_SPACE_PCID=0;
extern bool pglv_4_or_5;//true代表4级页表，false代表5级页表,在KspacMapMgr.cpp存在

int VM_vaddr_cmp(kernel_vm_desc* a,kernel_vm_desc* b);
namespace MEMMODULE_LOCATIONS{
    namespace ADDRESSPACE_EVENTS{
        constexpr uint8_t EVENT_CODE_INIT=0x00;
        constexpr uint8_t EVENT_CODE_ENABLE_VMENTRY=0x01;
        constexpr uint8_t EVENT_CODE_DISABLE_VMENTRY=0x02;
        constexpr uint8_t EVENT_CODE_TRAN_TO_PHY=0x03;
        constexpr uint8_t EVENT_CODE_INVALIDATE_TLB=0x04;
        constexpr uint8_t EVENT_CODE_BUILD_INDENTITY_MAP_ONLY_ON_gKERNELSPACE=0x05;
        constexpr uint8_t EVENT_CODE_UNREGIST=0xFF;

        // 公共原因 [0x00, 0x100)
        namespace COMMON_FAIL_REASONS {
            constexpr uint16_t REASON_CODE_BAD_VMENTRY                 = 0x00;
            constexpr uint16_t REASON_CODE_BAD_VMENTRY_CANT_SPLIT      = 0x01;
            constexpr uint16_t REASON_CODE_NOT_SUPPORT_LV5_PAGING      = 0x02;
        }
        namespace COMMON_FATAL_REASONS {
            constexpr uint16_t REASON_CODE_TRY_TO_GET_SUB_PAGE_IN_ATOM_PAGE = 0x00;
            constexpr uint16_t REASON_CODE_PAGES_SET_FALT              = 0x01;
            constexpr uint16_t REASON_CODE_INVALID_PAGE_SIZE           = 0x02;
        }

        namespace enable_vmentry_results {
            namespace FAIL_REASONS {
                constexpr uint16_t REASON_CODE_VMENTRY_congruence_vlidation = 0x100;
            }
            namespace FATAL_REASONS {
                // 公共 FATAL 原因由 COMMON_FATAL_REASONS 提供
            }
            namespace SUCCESS_BUT_SIDE_AFFECTS {
                constexpr uint16_t REASON_CODE_MAP_LOW_16K             = 0x100;
            }
        }
        namespace disable_vmentry_results {
            namespace FAIL_REASONS {
                constexpr uint16_t REASON_CODE_INVALID_PAGETABLE_ENTRY            = 0x100;
                constexpr uint16_t REASON_CODE_BAD_VMENTRY_TRY_TO_MAP_LOW_MEM_WHO_NOT_gKernelSpace = 0x101;
            }
            namespace FATAL_REASONS {
                constexpr uint16_t REASON_CODE_TRY_TO_GET_SUB_PAGE_OF_NOT_PRESENT_PAGE = 0x100;
                constexpr uint16_t REASON_CODE_TRY_TO_CLEAR_UNPRESENT_PAGE        = 0x101;
                constexpr uint16_t REASON_CODE_CONSISTENCY_VIOLATION_WHEN_CLEAR_PAGE_TABLE_ENTRY = 0x102;
                constexpr uint16_t REASON_CODE_OTHER_PAGES_SET_FATAL              = 0x103;
            }
        }
        namespace tran_to_phy_results {
            namespace FAIL_REASONS {
                constexpr uint16_t REASON_CODE_NOT_ALLOW_KSPACE_VA     = 0x100;
                constexpr uint16_t REASON_CODE_NOT_PRESENT_ENTRY       = 0x101;
            }
        }
        namespace invalidate_tlb_results {
            namespace FAIL_REASONS {
                constexpr uint16_t REASON_CODE_BAD_VM_ENTRY            = 0x100;
            }
            namespace FATAL_REASONS {
                // 公共 FATAL 原因由 COMMON_FATAL_REASONS 提供
            }
        }
        namespace build_indentity_map_only_on_gKERNELSPACE_results {
            namespace FAIL_REASONS {
                constexpr uint16_t REASON_CODE_NOT_gKERNELSPACE        = 0x100;
            }
        }
    }

    constexpr uint8_t LOCATION_CODE_KSPACE_MAP_MGR_VMENTRY_RBTREE = 17;
    namespace KSPACE_MAPPER_EVENTS{
        constexpr uint8_t EVENT_CODE_INIT=0x00;
        constexpr uint8_t EVENT_CODE_ENABLE_VMENTRY=0x01;
        constexpr uint8_t EVENT_CODE_DISABLE_VMENTRY=0x02;
        constexpr uint8_t EVENT_CODE_TRAN_TO_PHY_ENTRY=0x03;
        constexpr uint8_t EVENT_CODE_INVALIDATE_TLB=0x04;
        constexpr uint8_t EVENT_CODE_UNREGIST=0xFF;
        constexpr uint8_t EVENT_CODE_PAGES_SET=0x05;
        constexpr uint8_t EVENT_CODE_PAGES_CLEAR=0x06;
        constexpr uint8_t EVENT_CODE_SEG_TO_INFO_PACKAGE=0x07;
        constexpr uint8_t EVENT_CODE_VM_SEARCH_BY_ADDR=0x08;

        // 公共原因 [0x00, 0x100)
        namespace COMMON_FAIL_REASONS {
            constexpr uint16_t REASON_CODE_BAD_VMENTRY                 = 0x00;
            constexpr uint16_t REASON_CODE_NOT_SUPPORT_LV5_PAGING      = 0x01;
            constexpr uint16_t REASON_CODE_BAD_COUNT                   = 0x02;
            constexpr uint16_t REASON_CODE_COUNT_AND_BASEINDEX_OUT_OF_RANGE = 0x03;
            constexpr uint16_t REASON_CODE_BASE_NOT_ALIGNED            = 0x04;
        }
        namespace COMMON_FATAL_REASONS {
            constexpr uint16_t REASON_CODE_INVALIDE_PAGES_SIZE         = 0x00;
        }

        namespace init_results {
            namespace FAIL_REASONS {
                constexpr uint16_t USER_TEST_KERNEL_IMAGE_SET_FAIL     = 0x100;
                constexpr uint16_t USER_TEST_KERNEL_IMAGE_BAD_ELF_MAGIC = 0x101;
            }
        }
        namespace enable_vmentry_results {
            namespace FAIL_REASONS {
                constexpr uint16_t REASON_CODE_VMENTRY_congruence_vlidation = 0x100;
            }
            namespace FATAL_REASONS {
                // 公共 FATAL 原因由 COMMON_FATAL_REASONS 提供
            }
        }
        namespace disable_vmentry_results {
            namespace FAIL_REASONS {
                // 公共 FAIL 原因由 COMMON_FAIL_REASONS 提供
            }
            namespace FATAL_REASONS {
                constexpr uint16_t REASON_CODE_BROADCAST_TLB_SHUTDOWN_TIMEOUT = 0x100;
                constexpr uint16_t REASON_CODE_INVALID_CONGRUENCE_LEVEL       = 0x101;
            }
        }
        namespace tran_to_phy_entry_results {
            namespace FAIL_REASONS {
                constexpr uint16_t REASON_CODE_NOT_PRESENT_ENTRY       = 0x100;
            }
            namespace FATAL_REASONS {
                constexpr uint16_t REASON_CODE_UNREACHABLE_CODE        = 0x100;
            }
        }
        namespace invalidate_tlb_results {
            namespace FAIL_REASONS {
                constexpr uint16_t SHARED_INFO_PACKAGE_NOT_INITILAIZED = 0x100;
                constexpr uint16_t REASON_CODE_BAD_VM_ENTRY            = 0x101;
            }
            namespace FATAL_REASONS {
                constexpr uint16_t REASON_CODE_INVALID_PAGE_SIZE       = 0x100;
            }
        }
        namespace build_indentity_map_only_on_gKERNELSPACE_results {
            namespace FAIL_REASONS {
                constexpr uint16_t REASON_CODE_NOT_gKERNELSPACE        = 0x100;
            }
        }
        namespace pages_set_results {
            namespace FAIL_REASONS {
                // 公共 FAIL 原因由 COMMON_FAIL_REASONS 提供
            }
            namespace FATAL_REASONS {
                constexpr uint16_t REASON_CODE_HUGE_PDPTE_WHEN_GET_SUB = 0x100;
                constexpr uint16_t REASON_CODE_HUGE_PDE_WHEN_GET_SUB  = 0x101;
            }
        }
        namespace pages_clear_results {
            namespace FAIL_REASONS {
                // 公共 FAIL 原因由 COMMON_FAIL_REASONS 提供
            }
            namespace FATAL_REASONS {
                constexpr uint16_t REASON_CODE_HUGE_PDPTE_SUBTABLE_NOT_EXIST = 0x100;
                constexpr uint16_t REASON_CODE_HUGE_PDE_SUBTABLE_NOT_EXIST  = 0x101;
                constexpr uint16_t REASON_CODE_HUGE_PDPTE_UNTIMELY           = 0x102;
                constexpr uint16_t REASON_CODE_HUGE_PDPTE_NOT_EXIST          = 0x103;
                constexpr uint16_t REASON_CODE_HUGE_PDE_UNTIMELY             = 0x104;
                constexpr uint16_t REASON_CODE_HUGE_PDE_NOT_EXIST            = 0x105;
            }
        }
        namespace vm_search_by_addr_results {
            namespace FAIL_REASONS {
                constexpr uint16_t REASON_CODE_NOT_FOUND               = 0x100;
            }
        }
    }
    constexpr uint8_t LOCATION_CODE_KSPACE_MAP_MGR_PGS_PAGE_TABLE=18;
};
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
struct vm_unmap_stats_t {
    uint64_t pte_cleared = 0;   /* 实际清除的 4 KiB PTE 数（大页按覆盖页数折算） */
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
    static constexpr uint32_t TLB_CPU_MASK_WORDS =
        (MAX_PROCESSORS_COUNT + 63) / 64;
    /* 失效两阶段（调用方持 AddressSpace::lock 写锁时调 prepare，随后
     * 出锁再调 execute；execute 内才做本地刷新 + returnable IPI/Wait ACK，
     * 绝不持 AS 锁发阻塞 IPI）。 */
    uint64_t tlb_invalidate_prepare(uint64_t* target_mask_out);
    void tlb_invalidate_execute(uint64_t vpn, uint64_t npages, uint64_t epoch,
                                const uint64_t* target_mask);
    KURD_t   default_kurd();
    KURD_t   default_success();
    KURD_t   default_fail();
    KURD_t   default_fatal();
    public:
    AddressSpace();
    KURD_t enable_low_half_vm_interval(vm_interval interval,
                                       vm_map_stats_t* stats = nullptr);
    KURD_t disable_low_half_vm_interval(vm_interval interval,
                                        vm_unmap_stats_t* stats = nullptr);

    /* 失效 [vpn, vpn+npages) 的 TLB（2026-12-15）：持 AS 写锁递增 epoch +
     * 快照 PCID 缓存持有位图，出锁后本核精确刷新 + 定向 returnable IPI 到
     * 其余持有核并等全部 ACK；大范围退化为整 PCID 失效，无 INVPCID 目标核
     * 单核 all-context 兜底。只做 TLB 失效，不改页表、不动占用账目。 */
    KURD_t invalidate_low_half_range(uint64_t vpn, uint64_t npages);

    /* 按范围改写「已存在」的 4KB PTE 的 access / cache 位，保留 ppn。
     * 不分配页、不动上级页表、不改 VMA；未映射（或大页）页跳过/报错见实现。
     * PTE 改写在 AS 写锁内完成并发布 epoch，出锁后执行同上的本地精确刷新 +
     * 定向跨核 shootdown（等全部目标 ACK 才返回）；供 mprotect 权限刷新使用。 */
    KURD_t protect_low_half_range(uint64_t vpn, uint64_t npages, pgaccess access);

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
    KURD_t scan_clear_pte_dirty(uint64_t vpn, uint64_t npages,
                                uint64_t* out_vpns, uint32_t cap,
                                uint64_t* cursor, uint32_t* out_count);
    struct tlb_invalidate_flags{
        uint64_t hardware_addresspace_id;
        uint16_t if_not_currunt_space:1;
        uint16_t if_hardware_addresspace_id_valid:1;
    };
    KURD_t invalidate_tlb_of_VM_desc(kernel_vm_desc desc,tlb_invalidate_flags flags);
    KURD_t second_stage_init();//new完之后马上最快的速度调用此接口，并且接受返回值进行分析
    uint64_t get_occupyied_size(){
        return occupyied_size;
    }
    phyaddr_t vaddr_to_paddr(vaddr_t vaddr,KURD_t&kurd);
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
static KURD_t default_kurd();
static KURD_t default_success();
static KURD_t default_failure();
static KURD_t default_fatal();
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
static KURD_t _4lv_pdpte_1GB_entries_set(phyaddr_t phybase,vaddr_t vaddr_base,uint16_t count,pgaccess access);//这里要求的是不能跨父页表项指针边界

static KURD_t _4lv_pde_2MB_entries_set(phyaddr_t phybase,vaddr_t vaddr_base,uint16_t count,pgaccess access);//这里要求的是不能跨页目录指针边界

static KURD_t _4lv_pte_4KB_entries_set(phyaddr_t phybase,vaddr_t vaddr_base,uint16_t count,pgaccess access);//这里要求的是不能跨页目录边界

static void invalidate_seg();
/**
 * 删除对应1个pde下对应的pte项，如果检测到全部pte项被删除则回收对应的pde项
 */
static KURD_t _4lv_pte_4KB_entries_clear(vaddr_t vaddr_base,uint16_t count);//这里要求的是不能跨页目录边界

static KURD_t _4lv_pde_2MB_entries_clear(vaddr_t vaddr_base,uint16_t count);//这里要求的是不能跨页目录指针边界

static KURD_t _4lv_pdpte_1GB_entries_clear(vaddr_t vaddr_base,uint16_t count);//这里要求的是不能跨父页表项指针边界
static KURD_t v_to_phyaddrtraslation_entry(vaddr_t vaddr,PageTableEntryUnion& result,uint32_t&page_size);
public:
static KURD_t enable_VMentry(const vm_interval& interval);
//这个函数的职责是根据vmentry的内容撤销对应的页表项映射，只对对应的页表结构进行操作
//失效对应tlb项目在函数外部完成
//以及顺便使用共享信息包填充shared_inval_kspace_VMentry_info
static seg_to_pages_info_pakage_t disable_VMentry(const vm_interval& interval,KURD_t&kurd);
static constexpr pgaccess PG_RW={1,1,1,0,1,WB};
static constexpr pgaccess PG_RWX ={1,1,1,1,1,WB};
static constexpr pgaccess PG_R ={1,0,1,0,1,WB};
static KURD_t Init();
static KURD_t v_to_phyaddrtraslation(vaddr_t vaddr,phyaddr_t& result);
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
static KURD_t v_to_phyaddrtraslation_full(vaddr_t vaddr, phyaddr_t& result,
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
extern "C" vaddr_t Kspace_pinterval_alloc_and_map(vm_interval interval, KURD_t* kurd, const char* interval_name);
extern "C" KURD_t Kspace_phyaddr_direct_map(vm_interval interval, const char* interval_name);
extern "C" KURD_t Kspace_phyaddr_direct_unmap(vm_interval interval);
extern "C" KURD_t broadcast_invalidate_tlb(seg_to_pages_info_pakage_t* pak);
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
