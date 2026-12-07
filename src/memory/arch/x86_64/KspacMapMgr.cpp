#include "memory/AddresSpace.h"
#include "memory/memory_base.h"
#include "memory/kpoolmemmgr.h"
#include "memory/all_pages_arr.h"
#include "abi/os_error_definitions.h"
#include "linker_symbols.h"
#include "util/OS_utils.h"
#include "log/printk.h"
#include "arch/x86_64/core_hardwares/lapic.h"
#include "arch/x86_64/Interrupt_system/Interrupt.h"
#include "panic.h"
#include "arch/x86_64/cpuid_intel.h"
#include "arch/x86_64/mem_init.h"      /* Kspace_phyaddr_access_window（直映射窗边界） */
#include "ktime.h"
spinlock_cpp_t kspace_pagetable_modify_lock;
int VM_vaddr_cmp(kernel_vm_desc *a, kernel_vm_desc *b)
{
    vaddr_t as = a->core_map.vbase(), ae = as + a->core_map.byte_cnt();
    vaddr_t bs = b->core_map.vbase(), be = bs + b->core_map.byte_cnt();
    if(as < bs && ae <= bs)return -1;
    if(as > bs && as >= be)return 1;
    return 0;
}
// 定义KspaceMapMgr的静态成员变量
spinlock_cpp_t KspacePageTable::GMlock = spinlock_cpp_t();
phyaddr_t KspacePageTable::kspace_uppdpt_phyaddr = 0;
kspace_vm_table_t*kspace_vm_table;
namespace {
static inline KspacePageTableStatisitcs* kpt_stat_for_current_cpu()
{
    if (kspace_pagetable_statistics == nullptr || logical_processor_count == 0) {
        return nullptr;
    }
    uint32_t pid = fast_get_processor_id();
    if (pid >= logical_processor_count) {
        pid = pid % logical_processor_count;
    }
    return &kspace_pagetable_statistics[pid];
}
}
using namespace MEMMODULE_LOCATIONS::KSPACE_MAPPER_EVENTS;
bool pglv_4_or_5=PAGE_TBALE_LV::LV_4;//true代表4级页表，false代表5级页表
cache_table_idx_struct_t cache_strategy_to_idx(cache_strategy_t cache_strategy)
{   
    uint8_t i=0;
    for(;i<8;i++){
        if(cache_strategy==DEFAULT_PAT_CONFIG.mapped_entry[i])break;
    }
    cache_table_idx_struct_t result={
        .PWT=(uint8_t)(i&1),
        .PCD=(uint8_t)((i>>1)&1),
        .PAT=(uint8_t)((i>>2)&1)
    };
    return result;
}
constexpr uint32_t _1GB_SIZE=0x40000000;
constexpr uint32_t _4KB_SIZE=0x1000;
constexpr uint32_t _2MB_SIZE=0x200000;
kspace_vm_table_t::kspace_vm_table_t() = default;

namespace {
    using KspaceNode = kspace_vm_table_t::Node;

    KspaceNode* subtree_min(KspaceNode* node)
    {
        KspaceNode* cur = node;
        while (cur && cur->left) cur = cur->left;
        return cur;
    }

    KspaceNode* subtree_max(KspaceNode* node)
    {
        KspaceNode* cur = node;
        while (cur && cur->right) cur = cur->right;
        return cur;
    }

    KspaceNode* successor(KspaceNode* node)
    {
        if (!node) return nullptr;
        if (node->right) {
            KspaceNode* cur = node->right;
            while (cur->left) cur = cur->left;
            return cur;
        }
        KspaceNode* p = node->parent;
        while (p && node == p->right) {
            node = p;
            p = p->parent;
        }
        return p;
    }

    /* 首个 start > after_start 的节点（BST 下降；与 snapshot_after 同一前进规则）。 */
    KspaceNode* first_node_after(KspaceNode* root, vaddr_t after_start)
    {
        KspaceNode* found = nullptr;
        for (KspaceNode* n = root; n; ) {
            if (n->data.core_map.vbase() > after_start) { found = n; n = n->left; }
            else                                        { n = n->right; }
        }
        return found;
    }
}

void kspace_vm_table_t::all_node_print()
{
    /* 调试打印：锁内只做拷贝，pr_info 全部搬到锁外。
     *
     * 为什么必须搬：本表在 IF=0 的按需映射路径也会被增删，锁内 printk 既拉长
     * 临界区，又把「表锁 → 环锁」这条边塞进调试路径。区间名一并拷进栈上小批，
     * 否则解锁后 interval_name 可能指向已被 erase 释放的节点 —— 悬空读。
     *
     * 分批不变量：每批按 start 升序，下一批断点 = 上一批最后一条的 vbase
     * （严格 >，与 snapshot_after 同一套规则）；并发增删可能漏掉 start 已越过
     * 断点的新节点，调试视图可接受。名字超过 39 字节截断（调试够用）。 */
    struct row_t {
        kernel_vm_desc desc;
        bool           is_red;
        char           name[40];
    };
    constexpr uint32_t kBatch = 8;
    row_t rows[kBatch];

    pr_info("[KSPACE_VM_TABLE] inorder traversal:\n");

    vaddr_t after_start = 0;
    bool first = true;
    for (;;) {
        uint32_t n = 0;
        {
            spinlock_interrupt_about_guard g(lock);
            Node* cur = first ? subtree_min(root)
                              : first_node_after(root, after_start);
            for (; cur && n < kBatch; cur = successor(cur)) {
                row_t& r = rows[n++];
                r.desc   = cur->data;          // 值拷贝（含 interval_name 指针，下面另存名）
                r.is_red = cur->is_red;
                uint32_t k = 0;
                if (cur->data.interval_name) {
                    for (; cur->data.interval_name[k] && k + 1 < sizeof r.name; ++k)
                        r.name[k] = cur->data.interval_name[k];
                }
                r.name[k] = '\0';
            }
        }
        for (uint32_t i = 0; i < n; ++i) {
            const kernel_vm_desc& d = rows[i].desc;
            vaddr_t d_start = d.core_map.vbase();
            vaddr_t d_end   = d_start + d.core_map.byte_cnt();
            pr_info("  node: start=0x%llx, end=0x%llx, phys=0x%llx, name=%s, "
                    "palloc=%u, committed=%u, "
                    "access(k=%u, w=%u, r=%u, x=%u, g=%u, cache=%u), color=%s\n",
                    (unsigned long long)d_start,
                    (unsigned long long)d_end,
                    (unsigned long long)d.core_map.pbase(),
                    rows[i].name[0] ? rows[i].name : "-",
                    static_cast<uint32_t>(d.is_pinterval_alloced),
                    static_cast<uint32_t>(d.committed_full),
                    static_cast<uint32_t>(d.core_map.access.is_kernel),
                    static_cast<uint32_t>(d.core_map.access.is_writeable),
                    static_cast<uint32_t>(d.core_map.access.is_readable),
                    static_cast<uint32_t>(d.core_map.access.is_executable),
                    static_cast<uint32_t>(d.core_map.access.is_global),
                    static_cast<uint32_t>(d.core_map.access.cache_strategy),
                    rows[i].is_red ? "R" : "B");
        }
        if (n < kBatch) break;
        after_start = rows[n - 1].desc.core_map.vbase();
        first = false;
    }
}

// 快照式枚举（供 kshell 调试打印）：见 AddresSpace.h 的契约注释。
// 关键：关中断 + 表锁的小临界区内【只拷贝】，绝不换出/堆分配；副本出临界区再打印。
uint32_t kspace_vm_table_t::snapshot_after(vaddr_t after_start, bool first,
                                          kernel_vm_desc* out, uint32_t max_count)
{
    if (out == nullptr || max_count == 0) return 0;
    spinlock_interrupt_about_guard g(lock);      // 关中断 + 树锁（IF=0 的按需映射路径也会增删此树）

    Node* cur = nullptr;
    if (first) {
        cur = subtree_min(root);
    } else {
        // BST 下降，记首个 start > after_start 的节点（严格 >，保证前进、不回退不重复）
        Node* n = root;
        while (n) {
            if (n->data.core_map.vbase() > after_start) { cur = n; n = n->left; }
            else                                           { n = n->right; }
        }
    }

    uint32_t count = 0;
    while (cur && count < max_count) {
        out[count++] = cur->data;
        cur = successor(cur);
    }
    return count;
}

bool kspace_vm_table_t::search(vaddr_t vaddr, kernel_vm_desc* out)
{
    if (out == nullptr) return false;
    /* 关中断 + 表锁：缺页/IRQ 的按需映射路径也会增删此树。锁内只做值拷贝，
     * 解锁后交付的是副本，不携带节点指针（节点随时可能被 erase 释放）。 */
    spinlock_interrupt_about_guard g(lock);
    Node* cur = root;
    while (cur) {
        vaddr_t s = cur->data.core_map.vbase();
        vaddr_t e = s + cur->data.core_map.byte_cnt();
        if (vaddr < s) {
            cur = cur->left;
        } else if (vaddr >= e) {
            cur = cur->right;
        } else {
            *out = cur->data;
            /* 字符串所有权归节点：副本不转交指针，解锁后它可能已被释放。
             * 需要名字的调用方用 snapshot_after / all_node_print。 */
            out->interval_name = nullptr;
            return true;
        }
    }
    return false;
}

kspace_vm_table_t::Node* kspace_vm_table_t::allocate_node(const kernel_vm_desc& val)
{
#ifdef KERNEL_MODE
    return new (specify_alloc_flag) Node(val);
#else
    (void)val;
    return nullptr;
#endif
}

void kspace_vm_table_t::deallocate_node(Node* node)
{
    // interval_name 的唯一所有者是节点：insert 在堆上复制，节点销毁时归还。
    // erase 的 transplant 只搬节点指针、不交换 data，所以这里拿到的就是
    // 当初为这条区间分配的字符串。
    if (node->data.interval_name)
        __wrapped_heap_free(const_cast<char*>(node->data.interval_name));
    delete node;
}

bool kspace_vm_table_t::insert(bool is_pinterval_alloced, bool committed_full,
                               const vm_interval& core_map, const char* interval_name)
{
    // 先在树锁外复制字符串：分配可能进 kpool 的 hcb_lock，不在表锁内叠加。
    char* name_copy = nullptr;
    if (interval_name) {
        uint64_t len = 0;
        while (interval_name[len]) ++len;
        KURD_t kurd;
        name_copy = static_cast<char*>(
            __wrapped_heap_alloc(len + 1, &kurd, default_flags));
        if (name_copy == nullptr || error_kurd(kurd))
            return false;
        for (uint64_t i = 0; i <= len; ++i)
            name_copy[i] = interval_name[i];
    }

    kernel_vm_desc data = {
        .is_pinterval_alloced = is_pinterval_alloced,
        .committed_full       = committed_full,
        .core_map             = core_map,
        .interval_name        = name_copy,
    };

    /* 表锁临界区：只有「节点挂接 + 旋转」。节点自身的分配仍在锁内（RBTree 的
     * allocate_node 钩子），属 LockDiscipline.md §3.4 登记的受控例外——前提是
     * 调用方入口 IF=0（本 guard 保证），且分配路径不睡眠/不触发缺页/不再回头
     * 取本锁。字符串已提前到锁外复制，不在这里叠加第二次分配。 */
    bool ret;
    {
        spinlock_interrupt_about_guard g(lock);
        ret = Ktemplats::RBTree<kernel_vm_desc,VM_desc_cmp>::insert(data);
    }

    // 失败（重复/等键/节点分配失败）→ 树未接管字符串，立即归还。
    if (!ret && name_copy)
        __wrapped_heap_free(name_copy);
    return ret;
}

int kspace_vm_table_t::remove(vaddr_t vaddr) {
    spinlock_interrupt_about_guard g(lock);
    Node* cur = root;
    while (cur) {
        vaddr_t s = cur->data.core_map.vbase();
        vaddr_t e = s + cur->data.core_map.byte_cnt();
        if (vaddr < s) {
            cur = cur->left;
        } else if (vaddr >= e) {
            cur = cur->right;
        } else {
            break;
        }
    }
    if (!cur) {
        return -1;
    }
    /* erase 会经 deallocate_node 归还节点与字符串，即在锁内进一次 hcb_lock ——
     * 与 insert 同属 §3.4 的受控例外（理由见 insert 处注释）。 */
    return Ktemplats::RBTree<kernel_vm_desc,VM_desc_cmp>::erase(cur->data) ? 0 : -1;
}
KURD_t KspacePageTable::enable_VMentry(const vm_interval& interval)
{
    KspacePageTableStatisitcs* stat = kpt_stat_for_current_cpu();
    if (stat) {
        stat->enable_vmentry_count++;
    }
    KURD_t success = default_success();
    KURD_t fail = default_failure();
    KURD_t fatal = default_fatal();
    success.event_code = EVENT_CODE_ENABLE_VMENTRY;
    fail.event_code = EVENT_CODE_ENABLE_VMENTRY;
    fatal.event_code = EVENT_CODE_ENABLE_VMENTRY;
    
    if (interval.npages == 0) {
        fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY;
        return fail;
    }
    spinlock_interrupt_about_guard l(GMlock);
    // 1) Split segment into page-sized runs
    seg_to_pages_info_pakage_t pkg;
    vm_interval_to_pages_info(pkg, interval);
    // ------------------------------------------------------------------
    // 4K 条目 run 的切块辅助（1GB / 2MB / 4KB 三个分支共用同一份实现）
    //
    // 为什么必须要切块：
    //   vm_interval_to_pages_info()（src/utils/util.cpp）的 1GB/2MB 同余分支
    //   在「没有完整的大页中段」时（_1gb_begin >= _1gb_end、_2mb_begin >=
    //   _2mb_end），if guard 不成立 → [[fallthrough]] 落到 congruence_level_4kb
    //   分支，把整个区间打包成 **一个** 4K 条目，而 pkg.congruence_level 仍然
    //   报 1GB/2MB。这是分解器的有意设计（1GB/2MB 级无大页中段时整体按 4K
    //   打包），消费端负责切块。
    //   这样一个 4K run 可以横跨多个 PT（2MB）边界，而
    //   _4lv_pte_4KB_entries_set() 的前置条件是「不能跨页目录边界」
    //   （pte_index + count <= 512，只写一张 PT）。
    //   历史上 1GB/2MB 分支直接整段调 setter：越界尾块被写到这张 PT 页的
    //   物理邻页上并返回 success，正确页表里表现为尾块整块缺失的 #PF
    //   （gs_complexes 从 0x2be7000 起 30 页、跨 0x2c00000 边界，尾块 5 页）。
    // 这里与 congruence_level_4kb 分支同法：按 PT 边界切成 <= 512 页的块。
    // ------------------------------------------------------------------
    auto set_4k_run = [&](seg_to_pages_info_pakage_t::pages_info_t& e) -> KURD_t {
        uint64_t remaining = e.num_of_pages;
        uint64_t vaddr = e.vbase;
        uint64_t phyaddr = e.phybase;
        while (remaining > 0) {
            // 每个 PT 覆盖 2MB（512 个 PTE），在 PT 边界处切割
            uint64_t pt_end = (vaddr / _2MB_SIZE + 1) * _2MB_SIZE;
            uint64_t max_pages_in_chunk = (pt_end - vaddr) / _4KB_SIZE;
            uint64_t chunk = (remaining < max_pages_in_chunk) ? remaining : max_pages_in_chunk;
            KURD_t rc = _4lv_pte_4KB_entries_set(phyaddr, vaddr, (uint16_t)chunk, interval.access);
            if (rc.result != result_code::SUCCESS) return rc;
            vaddr += chunk * _4KB_SIZE;
            phyaddr += chunk * _4KB_SIZE;
            remaining -= chunk;
        }
        return default_success();
    };
    // Helper lambda: given page size (p), call the appropriate setter in chunks
    KURD_t rc=KURD_t();
    // 2) Iterate over pkg.entryies and dispatch
    switch(pkg.congruence_level)
    case congruence_level_1gb:{
    for (int i = 0; i < 5; ++i) {
        auto &e = pkg.entryies[i];
        if (e.num_of_pages == 0) continue;

        uint64_t psize = e.page_size_in_byte;
        // sanity check: vbase and base should be aligned to page size
        if ((e.vbase % psize) != 0 || (e.phybase % psize) != 0) {
            fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY;
            return fail;
        }

        switch(e.page_size_in_byte) {
            case _1GB_SIZE: {
                uint64_t count = e.num_of_pages;
                rc = _4lv_pdpte_1GB_entries_set(e.phybase, e.vbase, count, interval.access);
                break;
            }
            case _2MB_SIZE: {
                uint16_t count = static_cast<uint16_t>(e.num_of_pages);
                rc = _4lv_pde_2MB_entries_set(e.phybase, e.vbase, count, interval.access);
                break;
            }
            case _4KB_SIZE: {
                // 见 set_4k_run 的注释：1GB/2MB 同余但无大页中段时，分解器
                // 已把整个区间 fallthrough 成单个（可跨 PT 的）4K run，
                // 必须在这里按 PT 边界切块后才能交给 setter。
                rc = set_4k_run(e);
                break;
            }
            default:
                fatal.reason = COMMON_FATAL_REASONS::REASON_CODE_INVALIDE_PAGES_SIZE;
                return fatal; // unknown page size
        }
        if (rc.result != result_code::SUCCESS) {
            
            return rc;
        }
    }
    break;
    case congruence_level_2mb:{ 
        for (int i = 0; i < 5; ++i) {
        auto &e = pkg.entryies[i];
        if (e.num_of_pages == 0) continue;

        uint64_t psize = e.page_size_in_byte;
        // sanity check: vbase and base should be aligned to page size
        if ((e.vbase % psize) != 0 || (e.phybase % psize) != 0) {
            fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY;
            /* 不手工 GMlock.unlock()：guard 析构会解锁。此前「手工解锁 +
             * guard 再解锁」= 双重解锁，两次之间若有别的核抢到 GMlock，
             * 第二次 unlock 会清掉它的持锁状态 → 两核同时改页表。 */
            return fail;
        }

        switch(e.page_size_in_byte) {
            case _2MB_SIZE: {
                uint64_t remaining = e.num_of_pages;
                uint64_t vaddr = e.vbase;
                uint64_t phyaddr = e.phybase;
                while (remaining > 0) {
                    // 每个 PD 覆盖 1GB（512 个 2MB 大页），在 PD 边界处切割
                    uint64_t pd_end = (vaddr / _1GB_SIZE + 1) * _1GB_SIZE;
                    uint64_t max_pages_in_chunk = (pd_end - vaddr) / _2MB_SIZE;
                    uint64_t chunk = (remaining < max_pages_in_chunk) ? remaining : max_pages_in_chunk;
                    rc = _4lv_pde_2MB_entries_set(phyaddr, vaddr, (uint16_t)chunk, interval.access);
                    if(rc.result != result_code::SUCCESS) return rc;
                    vaddr  += chunk * _2MB_SIZE;
                    phyaddr += chunk * _2MB_SIZE;
                    remaining -= chunk;
                }
                break;
            }
            case _4KB_SIZE: {
                // 见 set_4k_run 的注释：1GB/2MB 同余但无大页中段时，分解器
                // 已把整个区间 fallthrough 成单个（可跨 PT 的）4K run，
                // 必须在这里按 PT 边界切块后才能交给 setter。
                rc = set_4k_run(e);
                break;
            }
            default:
                fatal.reason = COMMON_FATAL_REASONS::REASON_CODE_INVALIDE_PAGES_SIZE;
                
                return fatal; // unknown page size
        }
        if (rc.result != result_code::SUCCESS) {
            
            return rc;
        }
    }
        break;
    }
    case congruence_level_4kb:{
        for(int i = 0; i < 5; ++i){
            auto &e = pkg.entryies[i];
            if(e.page_size_in_byte != _4KB_SIZE) continue;
            // 纯 4K 同余的区间本身也可能超过 512 页（>2MB），同样要切块；
            // 与 1GB/2MB 分支共用 set_4k_run，保证切块规则只有一份实现。
            rc = set_4k_run(e);
            if(rc.result != result_code::SUCCESS) return rc;
        }
        break;
    }
    }
    
    return success;
}



seg_to_pages_info_pakage_t KspacePageTable::disable_VMentry(const vm_interval& interval,KURD_t&kurd)
{
    using namespace disable_vmentry_results;
   KspacePageTableStatisitcs* stat = kpt_stat_for_current_cpu();
   if (stat) {
       stat->disable_vmentry_count++;
   }
   seg_to_pages_info_pakage_t pkg;
   KURD_t success = default_success();
   KURD_t fail = default_failure();
   KURD_t fatal = default_fatal();
    success.event_code = EVENT_CODE_DISABLE_VMENTRY;
    fail.event_code = EVENT_CODE_DISABLE_VMENTRY;
    fatal.event_code = EVENT_CODE_DISABLE_VMENTRY;

   if (interval.npages == 0) {
        fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY;
       kurd=fail;
       return pkg;
    }
    spinlock_interrupt_about_guard guard(GMlock);
    // 1) Split segment into page-sized runs
    
    vm_interval_to_pages_info(pkg, interval);
    // ------------------------------------------------------------------
    // 4K 条目 run 的切块辅助（1GB / 2MB 分支共用）
    //
    // 与 enable_VMentry 里的 set_4k_run 同源问题：分解器对「1GB/2MB 同余但
    // 无大页中段」的区间会 fallthrough 成一个可跨多个 PT（2MB）边界的 4K
    // run，而 _4lv_pte_4KB_entries_clear() 的前置条件同样是「不能跨页目录
    // 边界」（pte_index + count <= 512），越界部分会清到这张 PT 页的物理
    // 邻页上去 —— 清飞别人的页表项且不报错。
    // 因此这里与 congruence_level_4kb 分支同法，按 PT 边界切块后再调 clear。
    // ------------------------------------------------------------------
    auto clear_4k_run = [&](seg_to_pages_info_pakage_t::pages_info_t& e, KURD_t& out) -> bool {
        uint64_t remaining = e.num_of_pages;
        uint64_t vaddr = e.vbase;
        while (remaining > 0) {
            // 每个 PT 覆盖 2MB（512 个 PTE），在 PT 边界处切割
            uint64_t pt_end = (vaddr / _2MB_SIZE + 1) * _2MB_SIZE;
            uint64_t max_pages_in_chunk = (pt_end - vaddr) / _4KB_SIZE;
            uint64_t chunk = (remaining < max_pages_in_chunk) ? remaining : max_pages_in_chunk;
            out = _4lv_pte_4KB_entries_clear(vaddr, (uint16_t)chunk);
            if (out.result != result_code::SUCCESS) return false;
            vaddr += chunk * _4KB_SIZE;
            remaining -= chunk;
        }
        return true;
    };
    
    // 2) Iterate over pkg.entryies and dispatch based on congruence level
   KURD_t rc=KURD_t();
    switch(pkg.congruence_level) {
        case congruence_level_1gb: {
            for (int i = 0; i < 5; ++i) {
                auto &e = pkg.entryies[i];
               if (e.num_of_pages == 0) continue;

               uint64_t psize = e.page_size_in_byte;
                // sanity check: vbase and base should be aligned to page size
               if ((e.vbase % psize) != 0 || (e.phybase % psize) != 0) {
                    fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY;
                   kurd=fail;
       return pkg;
                }

                switch(e.page_size_in_byte) {
                    case _1GB_SIZE: {
                       uint64_t count = e.num_of_pages;
                        rc = _4lv_pdpte_1GB_entries_clear(e.vbase, static_cast<uint16_t>(count));
                        break;
                    }
                    case _2MB_SIZE: {
                       uint16_t count = static_cast<uint16_t>(e.num_of_pages);
                        rc = _4lv_pde_2MB_entries_clear(e.vbase, count);
                        break;
                    }
                    case _4KB_SIZE: {   // 修复：原为 `case_4KB_SIZE:`（漏空格→被当作 goto 标签）
                        // 见 clear_4k_run 的注释：此处的 4K run 可能是分解器
                        // fallthrough 出来的跨 PT run，必须切块后再清。
                        if (!clear_4k_run(e, rc)) {
                            kurd = rc;
                            return pkg;
                        }
                        break;
                    }
                    default:
                        fatal.reason = COMMON_FATAL_REASONS::REASON_CODE_INVALIDE_PAGES_SIZE;
                       kurd=fatal;
       return pkg;
                }
               if (rc.result != result_code::SUCCESS) {
                   kurd=rc;
                   return pkg;
                }
            }
            break;
        }
        case congruence_level_2mb: {
            for (int i = 0; i < 5; ++i) {
                auto &e = pkg.entryies[i];
               if (e.num_of_pages == 0) continue;

               uint64_t psize = e.page_size_in_byte;
                // sanity check: vbase and base should be aligned to page size
               if ((e.vbase % psize) != 0 || (e.phybase % psize) != 0) {
                    fail.reason = COMMON_FAIL_REASONS::REASON_CODE_BAD_VMENTRY;
                   kurd=fail;
       return pkg;
                }

                switch(e.page_size_in_byte) {
                    case _2MB_SIZE: {
                       uint64_t count = e.num_of_pages;
                        for(uint64_t j=0; j<count; j++){
                            rc = _4lv_pde_2MB_entries_clear(e.vbase+j*_2MB_SIZE, 1);
                           if(rc.result != result_code::SUCCESS){
                               kurd=rc;
                               return pkg;
                            }
                        }
                        break;
                    }
                    case _4KB_SIZE: {
                        // 见 clear_4k_run 的注释：2MB 同余但无 2MB 中段时，
                        // 分解器把整段 fallthrough 成一个可跨 PT 的 4K run。
                        if (!clear_4k_run(e, rc)) {
                            kurd = rc;
                            return pkg;
                        }
                        break;
                    }
                    default:
                        fatal.reason = COMMON_FATAL_REASONS::REASON_CODE_INVALIDE_PAGES_SIZE;
                       kurd=fatal;
       return pkg;
                }
               if (rc.result != result_code::SUCCESS) {
                   kurd=rc;
                   return pkg;
                }
            }
            break;
        }
        case congruence_level_4kb: {
            for(int i = 0; i < 5; ++i){
                auto &e = pkg.entryies[i];
               if(e.page_size_in_byte != _4KB_SIZE){
                    continue;
                } else {
                    for(uint64_t j=0; j<e.num_of_pages; j++){
                        rc = _4lv_pte_4KB_entries_clear(e.vbase+j*_4KB_SIZE, 1);
                       if(rc.result != result_code::SUCCESS){
                           kurd=rc;
                           return pkg;
                        }
                    }
                }
            }
            break;
        }
        default:
            fatal.reason= FATAL_REASONS::REASON_CODE_INVALID_CONGRUENCE_LEVEL;
           kurd=fatal;
           return pkg;
    }
   kurd=success;
    return pkg;
}
KURD_t KspacePageTable::v_to_phyaddrtraslation(vaddr_t vaddr, phyaddr_t &result)
{
    KspacePageTableStatisitcs* stat = kpt_stat_for_current_cpu();
    if (stat) {
        stat->tran_to_phy_entry_count++;
    }
    PageTableEntryUnion badentry={0};
    PageTableEntryUnion& result_entry=badentry;
    uint32_t page_size;
    KURD_t status = v_to_phyaddrtraslation_entry(vaddr, result_entry, page_size);
    if(status.result != result_code::SUCCESS)return status;
    switch (page_size)
    {
        case _4KB_SIZE:
            {
                result=result_entry.pte.page_addr<<12;
                return default_success();
            }
        case _2MB_SIZE:
            {
                result=result_entry.pde2MB._2mb_Addr<<21;
                return default_success();
            }
        case _1GB_SIZE:
            {
                result=result_entry.pdpte1GB._1GB_Addr<<30;
                return default_success();
            }
    }
    // page_size 只可能来自页表 PS 位（4K/2M/1G）；走到这里是页表项损坏。
    KURD_t fatal = default_fatal();
    fatal.event_code = EVENT_CODE_TRAN_TO_PHY_ENTRY;
    fatal.reason = tran_to_phy_entry_results::FATAL_REASONS::REASON_CODE_UNREACHABLE_CODE;
    return fatal;
}

KURD_t KspacePageTable::v_to_phyaddrtraslation_full(vaddr_t vaddr,
                                                   phyaddr_t& result,
                                                   uint32_t& page_size)
{
    PageTableEntryUnion entry = {0};
    uint32_t ps = 0;
    KURD_t st = v_to_phyaddrtraslation_entry(vaddr, entry, ps);
    if (st.result != result_code::SUCCESS) return st;

    switch (ps) {
    case _4KB_SIZE:
        // 4K 分支的 walker 只看 PTE 原始值、不查 present：未映射页也会
        // “成功”返回一个垃圾页框。这里必须补查，否则连续性判定会把
        // 没映射的页当成合法物理页（后果是往里做 DMA，或者读坏页表邻页）。
        if (entry.pte.present != ENTRY_PRESENT) return default_failure();
        result = (static_cast<phyaddr_t>(entry.pte.page_addr) << 12) |
                 (vaddr & (_4KB_SIZE - 1));
        break;
    case _2MB_SIZE:
        result = (static_cast<phyaddr_t>(entry.pde2MB._2mb_Addr) << 21) |
                 (vaddr & (_2MB_SIZE - 1));
        break;
    case _1GB_SIZE:
        result = (static_cast<phyaddr_t>(entry.pdpte1GB._1GB_Addr) << 30) |
                 (vaddr & (_1GB_SIZE - 1));
        break;
    default:
        return default_failure();
    }

    page_size = ps;
    return default_success();
}

/**
 * kernel_va_to_phys_contiguous — 高半内核 VA 区间 → 物理地址（要求连续）。
 * 契约见 AddresSpace.h 的声明处；这里只写判定口径。
 */
extern "C" bool kernel_va_to_phys_contiguous(vaddr_t va, uint64_t len,
                                             phyaddr_t* out_pa)
{
    if (out_pa == nullptr || len == 0) return false;
    // 第一版只认高半内核地址：低半走用户 AddressSpace，语义不是这个函数。
    if (!is_addr_kernel_address(reinterpret_cast<void*>(va))) return false;
    if (len > ~0ull - va) return false;                    // va+len 溢出

    // ① 直映射窗内免检：[0, dram_top) 按定义恒等，窗口 VA 连续 ⇔ PA 连续。
    const vaddr_t wbase = Kspace_phyaddr_access_window.vbase();
    const uint64_t wbytes = Kspace_phyaddr_access_window.byte_cnt();
    if (wbytes != 0 && va >= wbase && (va - wbase) <= wbytes &&
        len <= wbytes - (va - wbase)) {
        *out_pa = Kspace_phyaddr_access_window.pbase() + (va - wbase);
        return true;
    }

    // ② 窗外逐 4 KiB 边界取样。只采边界：一页内部天然连续，断点只可能
    //    落在页边界上；采满整段既慢又证明不了更多。
    phyaddr_t base = 0;
    uint32_t ps = 0;
    if (KspacePageTable::v_to_phyaddrtraslation_full(va, base, ps).result
            != result_code::SUCCESS)
        return false;

    const uint64_t delta = base - va;          // 期望的「PA - VA」常量
    const vaddr_t end = va + len;
    for (vaddr_t v = (va & ~0xFFFull) + 0x1000; v < end; v += 0x1000) {
        phyaddr_t p = 0;
        uint32_t ps_i = 0;
        if (KspacePageTable::v_to_phyaddrtraslation_full(v, p, ps_i).result
                != result_code::SUCCESS)
            return false;
        if ((p - v) != delta) return false;
    }

    *out_pa = base;
    return true;
}

/**
 * @brief 虚拟地址比较函数
 * 如果地址段有重复，则返回0,
 * a.start < b.start, 且 a.end <= b.start, 返回负值
 * a.start > b.start, 且 a.start >= b.end, 返回正值
 */

/**
 * 这个接口有大问题，至少需要传入一个参数表示原有物理地址余1GB的偏移，虚拟地址必须与这个偏移对应
 *选取起始虚拟地址也有讲究，不能一刀切必须与物理地址1gb同余，这样要造成虚拟地址浪费
 *根据穿来的物理地址便宜和大小判断应该采取分配虚拟地址策略，如果对应物理段合并了2mb大页，那么虚拟地址，物理地址要2mb同余
*如果对应物理段合并了1gb大页，那么虚拟地址，物理地址要1gb同余
    *没有合并则最简单
 */
/**
 * 所以需要把起始虚拟地址向上调整操作，鉴定物理段使用的大页操作这些拿出来做成函数
 */
vaddr_t kspace_vm_table_t::alloc_available_space(uint64_t size,uint32_t target_vaddroffset)
{
    /* 参数校验只读形参，放到锁外：既缩短临界区，也避免「guard 已上锁 →
     * 手工 unlock → guard 析构再 unlock」的双重解锁。 */
    if(size==0||size%_4KB_SIZE||target_vaddroffset>=_1GB_SIZE||target_vaddroffset%_4KB_SIZE){
        return 0;
    }
    spinlock_interrupt_about_guard guard(lock);
    auto search_no_lock = [&](vaddr_t vaddr) -> Node* {
        Node* cur = root;
        while (cur) {
            vaddr_t s = cur->data.core_map.vbase();
            vaddr_t e = s + cur->data.core_map.byte_cnt();
            if (vaddr < s) {
                cur = cur->left;
            } else if (vaddr >= e) {
                cur = cur->right;
            } else {
                return cur;
            }
        }
        return nullptr;
    };
    enum PHY_SEG_MAX_PAGE:uint8_t{
        PHY_SEG_MAX_PAGE_4KB=0,
        PHY_SEG_MAX_PAGE_2MB,
        PHY_SEG_MAX_PAGE_1GB
    };
    auto max_type_identifier=[size,target_vaddroffset]()->PHY_SEG_MAX_PAGE{
        phyaddr_t phybase=target_vaddroffset;
        phyaddr_t phyend=phybase+size;

       uint64_t base_1GB=align_up(phybase,_1GB_SIZE);
       uint64_t end_1GB=align_down(phyend,_1GB_SIZE);
        if(base_1GB<end_1GB){
            return PHY_SEG_MAX_PAGE_1GB;
        }
       uint64_t base_2MB=align_up(phybase,_2MB_SIZE);
       uint64_t end_2MB=align_down(phyend,_2MB_SIZE);
        if(base_2MB<end_2MB){
            return PHY_SEG_MAX_PAGE_2MB;
        }
        return PHY_SEG_MAX_PAGE_4KB;
    };
    PHY_SEG_MAX_PAGE max_page_type=max_type_identifier();
    auto base_addr_modifier=[max_page_type,target_vaddroffset](vaddr_t base)->vaddr_t{ 
        switch (max_page_type)
        {
            case PHY_SEG_MAX_PAGE_4KB:
                return base;
            case PHY_SEG_MAX_PAGE_2MB:
                {
                   uint32_t lower_offset=base%_2MB_SIZE;
                   uint64_t basebase=base-lower_offset;
                   uint32_t upper_offset=target_vaddroffset%_2MB_SIZE;
                    if(upper_offset<lower_offset)return basebase+upper_offset+_2MB_SIZE;
                    else return basebase+upper_offset;
                }
            case PHY_SEG_MAX_PAGE_1GB:
                {
                   uint32_t lower_offset=base%_1GB_SIZE;
                   uint64_t basebase=base-lower_offset;
                   uint32_t upper_offset=target_vaddroffset%_1GB_SIZE;
                    if(upper_offset<lower_offset)return basebase+upper_offset+_1GB_SIZE;
                    else return basebase+upper_offset;
                }
            default:
                    return 0;
        }
    };
    
    // 优化：优先尝试从上次分配的结尾位置开始分配（缓存命中）
    if(this->last_alloc_end!=0){
       vaddr_t cache_start=base_addr_modifier(this->last_alloc_end);
        // 检查缓存位置是否可用（不与任何已分配区间重叠）
        Node*node=search_no_lock(cache_start);
        if(node==nullptr){  // 缓存位置未被占用
            // 验证从缓存位置开始的连续空间是否足够
          vaddr_t test_end=cache_start+size;
            Node*test_node=search_no_lock(test_end-1);
            if(test_node==nullptr){  // 整个区间都未被占用
                this->last_alloc_end=test_end;  // 更新缓存

                return cache_start;
            }
        }
    }
    
    // 缓存未命中或空间不足，尝试从最高地址之后分配
    kspace_vm_table_t::Node* maxnode=subtree_max(this->root);
    if(maxnode!=nullptr){
        kernel_vm_desc* maxentry=&maxnode->data;
        vaddr_t max_end = maxentry->core_map.vbase() + maxentry->core_map.byte_cnt();
      vaddr_t upper_alloc_base=base_addr_modifier(max_end);
      uint64_t upper_top_avaliable=~upper_alloc_base+1;
        if(upper_top_avaliable>size){
            this->last_alloc_end=upper_alloc_base+size;  // 更新缓存

            return upper_alloc_base;
        }
    }
    
    // 在红黑树的空隙中查找可用空间
    kspace_vm_table_t::Node* minnode=subtree_min(this->root);
    if(minnode==nullptr){  // 树为空，从头开始
       vaddr_t first_alloc=base_addr_modifier(0);
        this->last_alloc_end=first_alloc+size;  // 更新缓存

        return first_alloc;
    }
    
    /* 空隙扫描：只在【相邻两节点之间】找洞，从 minnode 一路走到最右节点。
     *
     * 旧实现是 do/while (front_node != maxnode)，两处必崩：
     *   · 单节点树 → successor(min) == nullptr，首轮就 front_node->data 解引用；
     *   · 多节点树 → 遍历到 maxnode 的那轮之后 front_node 变 nullptr，
     *     条件 nullptr != maxnode 仍成立，下一轮继续解引用 nullptr。
     * 现在以「后继为空」为终止条件：边界就是树的终点，不再假设 maxnode 一定
     * 会被 successor 命中。maxnode 之后的空间由上面的 upper 分支负责，这里不重复。 */
    KspaceNode* backnode = minnode;
    KspaceNode* front_node = successor(minnode);
    while (front_node != nullptr) {
        vaddr_t gap_start = base_addr_modifier(backnode->data.core_map.vbase()
                                               + backnode->data.core_map.byte_cnt());
        vaddr_t gap_end = front_node->data.core_map.vbase();
        if (gap_end > gap_start && (gap_end - gap_start) >= size) {
            this->last_alloc_end = gap_start + size;  // 更新缓存
            return gap_start;
        }
        backnode = front_node;
        front_node = successor(front_node);
    }

    return 0;  // 未找到足够的连续空间
}
