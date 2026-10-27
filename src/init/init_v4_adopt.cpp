// ============================================================================
// init_v4_adopt.cpp — T1 adopt 契约层实现（账本校验 / walk / DFS / 旧根释放）
// ============================================================================
// 设计依据与职责边界见 init/init_v4_adopt.h。几条实现决策：
//
// 1. 一切页表页访问经 PHYACC_VA(pa)：v4 的 init 世界是 loader 交付的非恒等
//    窗口（基址 = arg1），PA 不可当指针。窗口覆盖 [0, dram_top)，页表页 /
//    包 / loaded files 都是 DRAM 页，天然可达；MMIO 不走窗口（各自单映射）。
//
// 2. walk 校验为什么是【全量逐叶子验收】（裁决 E，2026-10-27 设计方拍板推翻
//    了首版"每条账本抽首/中/尾 3 探针"的折中——"全部验收，再谨慎也不为过"）：
//    页表树本来就要 DFS 一遍（收集页表页），枚举每片 present 叶子顺手可得，
//    不走第二遍树。验收 6 项：归属（叶子必须完整落在 6 条账本内）/ 覆盖
//    （每条账本字节级无洞）/ guard 洞（4K 空洞内不得有叶子）/ 偏移保持
//    （PA = 账本 ppn + 页内偏移）/ RWX+is_kernel+is_global 对账（halt）/
//    cache 对账（只打印不 halt——loader 可能用 PCD/PWT 近似 UC/WC）。
//    范围只在活动区槽 [64..255]：[0..63] 是 loader 蹦床（foreign，只收集其
//    页表页、不验收叶子）；[256..511] 必须全空（F2，本函数第一道门就查）。
//    规模预期：映像段 ≤~1.2K 片叶子（4K 粒度上界）；窗口若按 1GB 大页铺
//    （vbase 1GB 对齐 + pbase=0 天然同余）只有个位数，最坏（loader 全 4K 铺
//    10GB 窗口）≈2.6M 片——属 loader 侧选页异常，届时按数量级回报裁决。
//
// 3. DFS 不做去重：loader 建的是一棵树（每个页表页只有一个父引用），不存在
//    共享 / 环。防御性只留两道：页数上限（防病态表跑飞）与 PA < dram_top
//    （防把非 DRAM 地址塞进窗口去解引用）。
//
// 4. init_tmptable_release 在"翻状态"的同时还在 walk 旧树——pages_set(free)
//    只改 mem_map 状态位，不擦内容、不解映射，所以边走边 free 是安全的；
//    期间没有任何分配路径会真的把页发出去。
// ============================================================================

#include "init/init_v4_adopt.h"
#include "arch/x86_64/abi/pgtable45.h"     // PageTableEntryUnion（x86-64 四级页表项）
#include "init/occupied_property_table.h"  // DFS 发现的页表页直接落声明单
#include "init/init_linker_symbols.h"      // guard 洞 VA 符号（全量 walk 的洞校验）
#include "init/page_allocator_v2.h"   // 旧根释放：pages_set(free)
#include "init/util/printk.h"
#include "util/OS_utils.h"        // strcmp_in_kernel / align_up

// PAT/PCD/PWT 索引换算：init 侧定义在 kernel_mmu.cpp（与 kernel 侧
// KspacMapMgr 同名同语义，两个可执行文件各用各的）。此处只作函数声明。
cache_table_idx_struct_t cache_strategy_to_idx(cache_strategy_t cache_strategy);

// g_init_ledger —— adopt 成功后定格的 6 条账本（init_va_to_pa / 自裁 / arena 共用）。
// 文件级全局、零动态初始化（纪律：禁全局 C++ 构造）。
init_ledger_t g_init_ledger = {};

namespace {

constexpr uint64_t ACTIVE_ZONE_LO = 32ULL << 40;    // 32 TiB（活动区起点）
constexpr uint64_t ACTIVE_ZONE_HI = 128ULL << 40;   // 128 TiB（活动区终点）
constexpr uint64_t CR3_BASE_MASK  = 0x000FFFFFFFFFF000ULL;
constexpr uint64_t DFS_PAGE_CAP   = 65536;          // 页表页数上限（防病态树）

// 账本槽位索引（名字宏序）；窗口单列
enum : int { SLOT_TEXT = 0, SLOT_STACK, SLOT_RODATA, SLOT_DATA, SLOT_BSS,
             SLOT_WINDOW, SLOT_COUNT_6 };

const char* const k_iv_names[SLOT_COUNT_6] = {
    BOOTINFO_IV_NAME_TEXT,
    BOOTINFO_IV_NAME_STACK,
    BOOTINFO_IV_NAME_RODATA,
    BOOTINFO_IV_NAME_DATA,
    BOOTINFO_IV_NAME_BSS,
    BOOTINFO_IV_NAME_INIT_MAIN_WINDOW,
};

inline PageTableEntryUnion* pte_page(phyaddr_t pa)
{
    return reinterpret_cast<PageTableEntryUnion*>(PHYACC_VA(pa));
}

// bootinfo 的 32B 区间镜像 → init 侧 vm_interval（访问位域展开）
vm_interval to_vm_interval(const bootinfo_vm_interval_t& b)
{
    vm_interval v{};
    v.vpn   = b.vpn;
    v.ppn   = b.ppn;
    v.npages = b.npages;
    v.access.is_kernel     = (b.access_bits & BOOTINFO_PG_IS_KERNEL)     ? 1 : 0;
    v.access.is_writeable  = (b.access_bits & BOOTINFO_PG_IS_WRITEABLE)  ? 1 : 0;
    v.access.is_readable   = (b.access_bits & BOOTINFO_PG_IS_READABLE)   ? 1 : 0;
    v.access.is_executable = (b.access_bits & BOOTINFO_PG_IS_EXECUTABLE) ? 1 : 0;
    v.access.is_global     = (b.access_bits & BOOTINFO_PG_IS_GLOBAL)     ? 1 : 0;
    v.access.cache_strategy = static_cast<cache_strategy_t>(b.cache_strategy);
    return v;
}

// 账本逐条日志：name / VA / PA / npages / access / cache
void log_ledger_entry(int slot, const vm_interval& v)
{
    const pgaccess& a = v.access;
    init_printk("ledger[%d] %-16s va=%p pa=%p npages=%lx acc=%c%c%c%c%c cache=%u",
                slot, k_iv_names[slot],
                (void*)v.vbase(), (void*)v.pbase(), (unsigned long)v.npages,
                a.is_readable   ? 'R' : '-',
                a.is_writeable  ? 'W' : '-',
                a.is_executable ? 'X' : '-',
                a.is_kernel     ? 'K' : '-',
                a.is_global     ? 'G' : '-',
                (unsigned)a.cache_strategy);
}

// ── 叶子公共位域（从 raw 直接抽，1GB / 2MB / 4K 三种叶子同一套语义）──
// 注意 PAT 位：4K 叶子在 bit7，2MB/1GB 叶子在 bit12（架构如此，见 pgtable45.h）。
struct leaf_bits_t {
    bool rw;        // RWbit：可写
    bool xd;        // bit63：1 = 禁止执行
    bool user;      // bit2（本工程位名 KERNELbit）：0 = supervisor，1 = user
    bool global;    // bit8
    bool pwt;       // bit3
    bool pcd;       // bit4
    bool pat;       // 见上
};

// ── 全量叶子验收上下文（裁决 E：逐叶子校验 + 每条账本按字节累计覆盖）──
struct leaf_check_ctx_t {
    const vm_interval* ent[6];   // 6 条账本（5 映像 + 窗口），归属判定用
    uint64_t leaf_count;
    uint64_t covered[6];         // 每条账本已被 present 叶子覆盖的字节数
    uint64_t cache_mismatch;     // cache 位不一致叶子数（只打印不 halt）
    vaddr_t  cache_first_va;
    bool     cache_first_seen;
    bool     failed;             // 首个硬失败已打印 → 遍历立即中止
};

/**
 * 逐叶子验收（裁决 E 的 6 项，任一不过 fail-closed；⑥ cache 只统计不 halt）。
 * leaf_pa = 叶子的物理基址（大页对其到页大小）；va = 叶子虚拟基址。
 */
void validate_leaf(leaf_check_ctx_t* lc, vaddr_t va, uint64_t psize,
                   phyaddr_t leaf_pa, const leaf_bits_t& b)
{
    // ③ guard 洞（栈上下两个 4K 空洞）：区间内不得存在任何 present 叶子
    const vaddr_t guards[2] = { (vaddr_t)&__init_stack_guard_lo_start,
                                (vaddr_t)&__init_stack_guard_hi_start };
    for (int g = 0; g < 2; g++) {
        if (va < guards[g] + 0x1000 && guards[g] < va + psize) {
            init_printk("walk: guard 洞内存在 present 叶子 va=%p psize=0x%lx pa=%p guard=0x%lx",
                        (void*)va, (unsigned long)psize, (void*)leaf_pa,
                        (unsigned long)guards[g]);
            lc->failed = true;
            return;
        }
    }

    // ① 归属：叶子 [va, va+psize) 必须完整落在 6 条账本某一条内（否则 = 未登记映射）
    int idx = -1;
    for (int i = 0; i < 6; i++) {
        const vm_interval& e = *lc->ent[i];
        if (va >= e.vbase() && va + psize <= e.vbase() + e.byte_cnt()) { idx = i; break; }
    }
    if (idx < 0) {
        init_printk("walk: 未登记映射（不在任何账本条目内）va=%p psize=0x%lx pa=%p",
                    (void*)va, (unsigned long)psize, (void*)leaf_pa);
        lc->failed = true;
        return;
    }

    // ④ 偏移保持：leaf_pa - leaf_va == (entry.ppn<<12) - (entry.vpn<<12)
    const vm_interval& e = *lc->ent[idx];
    const phyaddr_t expect_pa = e.pbase() + (va - e.vbase());
    if (leaf_pa != expect_pa) {
        init_printk("walk: 偏移不保持 %s va=%p pa=%p 期望 pa=%p",
                    k_iv_names[idx], (void*)va, (void*)leaf_pa, (void*)expect_pa);
        lc->failed = true;
        return;
    }

    // ⑤ RWX + is_kernel + is_global 对账（硬件位 ↔ 账本 access_bits）。
    //    readable 单列：x86 supervisor 页没有"读禁位"，叶子必然可读——
    //    硬件无法表达 is_readable=0，所以只能在账本侧拒绝（见下）。
    const pgaccess& a = e.access;
    if (b.rw != (bool)a.is_writeable) {
        init_printk("walk: writable 不一致 %s va=%p leaf=%d 账本=%d",
                    k_iv_names[idx], (void*)va, (int)b.rw, (int)a.is_writeable);
        lc->failed = true;
        return;
    }
    if (b.xd != !a.is_executable) {
        init_printk("walk: executable 不一致 %s va=%p leaf_xd=%d 账本 x=%d",
                    k_iv_names[idx], (void*)va, (int)b.xd, (int)a.is_executable);
        lc->failed = true;
        return;
    }
    if (b.user != !a.is_kernel) {
        init_printk("walk: is_kernel 不一致 %s va=%p leaf_user=%d 账本 k=%d",
                    k_iv_names[idx], (void*)va, (int)b.user, (int)a.is_kernel);
        lc->failed = true;
        return;
    }
    if (b.global != (bool)a.is_global) {
        init_printk("walk: is_global 不一致 %s va=%p leaf=%d 账本=%d",
                    k_iv_names[idx], (void*)va, (int)b.global, (int)a.is_global);
        lc->failed = true;
        return;
    }
    if (!a.is_readable) {
        // 账本侧拒绝：硬件位恒为"可读"，账本说不可读 = 两边永远对不上
        init_printk("walk: 账本 %s is_readable=0（x86 supervisor 无读禁位，硬件必然可读）",
                    k_iv_names[idx]);
        lc->failed = true;
        return;
    }

    // ⑥ cache：只累计不 halt（loader 可能用 PCD/PWT 近似 UC/WC）
    const cache_table_idx_struct_t exp = cache_strategy_to_idx(a.cache_strategy);
    if (b.pwt != (bool)exp.PWT || b.pcd != (bool)exp.PCD || b.pat != (bool)exp.PAT) {
        lc->cache_mismatch++;
        if (!lc->cache_first_seen) {
            lc->cache_first_seen = true;
            lc->cache_first_va   = va;
        }
    }

    lc->covered[idx] += psize;
    lc->leaf_count++;
}

// ── 单次遍历：DFS 收集全部页表页（含根页，PS 叶子不下降）+ 活动区逐叶子验收 ──
// 两件事同树同趟（裁决 E"不要走第二遍树"）。lc == nullptr 表示"只收集页表页、
// 不验收叶子"——蹦床 [0,32T)（PML4 槽 0..63）走这条路。
struct walk_ctx_t {
    occupied_property_table* occ;   // 非空：页表页逐页登记 kernel_pgtable
    uint64_t  count;
    phyaddr_t min_pa;
    phyaddr_t max_pa;        // exclusive
    uint64_t  limit_pa;      // 窗口上界（dram_top）：页表页必须在窗口内才可走
    bool      overflow;      // 页数超上限
    bool      bad_pa;        // 页表页 PA 越界 / 未对齐
    bool      reg_fail;      // occ 登记失败（重叠 / 未对齐等）
    bool      contract_fail; // F2：PML4[256..511] 非空等契约违背（已打印）
};

void walk_tree(phyaddr_t table_pa, int level, vaddr_t va_base,
               walk_ctx_t* c, leaf_check_ctx_t* lc)
{
    if (c->overflow || c->bad_pa || c->reg_fail || c->contract_fail) return;
    if (lc && lc->failed) return;

    // ── 收集页表页（level 3=PML4 … 0=PT；含根页）──
    c->count++;
    if (table_pa < c->min_pa) c->min_pa = table_pa;
    if (table_pa + 0x1000 > c->max_pa) c->max_pa = table_pa + 0x1000;
    if (c->count > DFS_PAGE_CAP) { c->overflow = true; return; }
    if ((table_pa & 0xFFF) != 0 || table_pa + 0x1000 > c->limit_pa) {
        c->bad_pa = true;
        return;
    }
    if (c->occ && c->occ->regist(table_pa, 0x1000, page_state_t::kernel_pgtable) != 0) {
        init_printk("T1 DFS: 页表页 0x%lx 登记占用单失败（重叠/未对齐）",
                    (unsigned long)table_pa);
        c->reg_fail = true;
        return;
    }

    // ── 逐条目下钻 / 叶子验收 ──
    // va_base = 本表覆盖的 VA 起点；条目 i 的 VA = va_base + i << shift。
    const int shift = 12 + 9 * level;   // 3→39, 2→30, 1→21, 0→12
    PageTableEntryUnion* const tab = pte_page(table_pa);
    for (uint32_t i = 0; i < 512; i++) {
        const uint64_t raw = tab[i].raw;
        if ((raw & 1) == 0) continue;                    // 非 present（含 guard 残留位）
        const vaddr_t eva = va_base + ((uint64_t)i << shift);

        // F2：高半 [256..511] 必须全空。walk 是最早的一道门
        //（mmu_root adopt ctor 的同款检查要到 init_main 才跑，这里先拦）。
        if (level == 3 && i >= 256) {
            init_printk("walk: F2 violated —— PML4[%u] 非空 va=%p（高半必须空）",
                        (unsigned)i, (void*)eva);
            c->contract_fail = true;
            return;
        }
        // 蹦床 [0,32T)：foreign，只收集页表页，叶子不验收（裁决 E 范围规定）
        leaf_check_ctx_t* sub_lc = (level == 3 && i < 64) ? nullptr : lc;

        if (level == 0) {
            // 4K 叶子
            if (sub_lc) {
                leaf_bits_t b = {
                    .rw = ((raw >> 1) & 1) != 0,
                    .xd = ((raw >> 63) & 1) != 0,
                    .user = ((raw >> 2) & 1) != 0,
                    .global = ((raw >> 8) & 1) != 0,
                    .pwt = ((raw >> 3) & 1) != 0,
                    .pcd = ((raw >> 4) & 1) != 0,
                    .pat = ((raw >> 7) & 1) != 0,          // PTE: PAT 在 bit7
                };
                validate_leaf(sub_lc, eva, 0x1000,
                              raw & 0x000FFFFFFFFFF000ULL, b);
                if (sub_lc->failed) return;
            }
            continue;
        }
        if (level >= 1 && level <= 2 && (raw & (1ULL << 7))) {
            // 2MB（PD 层）/ 1GB（PDPT 层）大页叶子：不再下降
            if (sub_lc) {
                const uint64_t psize = (level == 2) ? (1ULL << 30) : (1ULL << 21);
                const phyaddr_t pa_base =
                    (raw & 0x000FFFFFFFFFF000ULL) & ~(psize - 1);
                leaf_bits_t b = {
                    .rw = ((raw >> 1) & 1) != 0,
                    .xd = ((raw >> 63) & 1) != 0,
                    .user = ((raw >> 2) & 1) != 0,
                    .global = ((raw >> 8) & 1) != 0,
                    .pwt = ((raw >> 3) & 1) != 0,
                    .pcd = ((raw >> 4) & 1) != 0,
                    .pat = ((raw >> 12) & 1) != 0,         // 2MB/1GB: PAT 在 bit12
                };
                validate_leaf(sub_lc, eva, psize, pa_base, b);
                if (sub_lc->failed) return;
            }
            continue;
        }
        const phyaddr_t child = raw & 0x000FFFFFFFFFF000ULL;
        walk_tree(child, level - 1, eva, c, sub_lc);
        if (c->overflow || c->bad_pa || c->reg_fail || c->contract_fail) return;
        if (lc && lc->failed) return;
    }
}

} // namespace

// ════════════════════════════════════════════════════════════════════════════
// read_cr3_pa
// ════════════════════════════════════════════════════════════════════════════
phyaddr_t read_cr3_pa(void)
{
    uint64_t cr3 = 0;
    asm volatile("mov %%cr3, %0" : "=r"(cr3) : : "memory");
    return cr3 & CR3_BASE_MASK;
}

// ════════════════════════════════════════════════════════════════════════════
// init_ledger_adopt — 账本 6 条解析 + 校验（不做 walk、不建表、不发页）
// ════════════════════════════════════════════════════════════════════════════
loc_code_t init_ledger_adopt(const BootInfoHeader_v2* hdr)
{
    if (!hdr) return SRC_LOC();

    // ── 包头三关 ──
    if (hdr->signature != BOOTINFO_SIGNATURE_V2 ||
        hdr->version != BOOTINFO_VERSION_V2) {
        init_printk("T1 adopt: bad pkg sig=0x%lx ver=%u (want 0x%lx/%u)",
                    (unsigned long)hdr->signature, (unsigned)hdr->version,
                    (unsigned long)BOOTINFO_SIGNATURE_V2,
                    (unsigned)BOOTINFO_VERSION_V2);
        return SRC_LOC();
    }
    if (hdr->total_size < sizeof(BootInfoHeader_v2)) {
        init_printk("T1 adopt: total_size %u < header", (unsigned)hdr->total_size);
        return SRC_LOC();
    }

    // ── 账本条数与数组边界 ──
    if (hdr->vmintervals_count != BOOTINFO_IV_COUNT || hdr->vmintervals_array == 0) {
        init_printk("T1 adopt: vmintervals_count=%u (want %u) off=0x%lx",
                    (unsigned)hdr->vmintervals_count, (unsigned)BOOTINFO_IV_COUNT,
                    (unsigned long)hdr->vmintervals_array);
        return SRC_LOC();
    }
    const uint64_t iv_bytes = (uint64_t)BOOTINFO_IV_COUNT * sizeof(bootinfo_vminterval_t);
    if (hdr->vmintervals_array + iv_bytes > hdr->total_size) {
        init_printk("T1 adopt: vmintervals out of package");
        return SRC_LOC();
    }
    const bootinfo_vminterval_t* ivs =
        (const bootinfo_vminterval_t*)((const uint8_t*)hdr + hdr->vmintervals_array);

    // ── 逐条：名字严格匹配（缺 / 多 / 重名 / 未知 → 拒绝）──
    init_ledger_t led = {};
    bool seen[SLOT_COUNT_6] = {};
    for (uint64_t i = 0; i < BOOTINFO_IV_COUNT; i++) {
        if (ivs[i].name == 0 || ivs[i].name >= hdr->total_size) {
            init_printk("T1 adopt: iv[%lu] name offset 0x%lx 越界",
                        (unsigned long)i, (unsigned long)ivs[i].name);
            return SRC_LOC();
        }
        const char* nm = (const char*)((const uint8_t*)hdr + ivs[i].name);
        int slot = -1;
        for (int s = 0; s < SLOT_COUNT_6; s++) {
            if (strcmp_in_kernel(nm, k_iv_names[s]) == 0) { slot = s; break; }
        }
        if (slot < 0) {
            init_printk("T1 adopt: iv[%lu] 未知名字 '%s'", (unsigned long)i, nm);
            return SRC_LOC();
        }
        if (seen[slot]) {
            init_printk("T1 adopt: 重名 '%s'", k_iv_names[slot]);
            return SRC_LOC();
        }
        seen[slot] = true;

        // 高 12bit tag 位交接时必须为 0
        if ((ivs[i].interval.vpn >> 52) != 0 || (ivs[i].interval.ppn >> 52) != 0) {
            init_printk("T1 adopt: %s tag bits nonzero", k_iv_names[slot]);
            return SRC_LOC();
        }
        vm_interval v = to_vm_interval(ivs[i].interval);
        if (v.npages == 0) {
            init_printk("T1 adopt: %s npages==0", k_iv_names[slot]);
            return SRC_LOC();
        }
        if (slot == SLOT_WINDOW) led.window = v;
        else                     led.image[slot] = v;
    }
    for (int s = 0; s < SLOT_COUNT_6; s++) {
        if (!seen[s]) {
            init_printk("T1 adopt: 缺条 '%s'", k_iv_names[s]);
            return SRC_LOC();
        }
    }

    // ── init_main_window 三条硬约束 + 1GB 对齐 + 活动区 ──
    const vm_interval& win = led.window;
    if (win.ppn != 0) {
        init_printk("T1 adopt: init_main_window ppn=%lx != 0", (unsigned long)win.ppn);
        return SRC_LOC();
    }
    if (win.vbase() != g_phy_window_vbase) {
        init_printk("T1 adopt: window vbase=%p != arg1=%p",
                    (void*)win.vbase(), (void*)g_phy_window_vbase);
        return SRC_LOC();
    }
    if (win.byte_cnt() != hdr->dram_top) {
        init_printk("T1 adopt: window size=0x%lx != dram_top=0x%lx",
                    (unsigned long)win.byte_cnt(), (unsigned long)hdr->dram_top);
        return SRC_LOC();
    }
    if (hdr->dram_top == 0 || (win.vbase() & ((1ULL << 30) - 1)) != 0) {
        init_printk("T1 adopt: dram_top=0 或 window vbase 非 1GB 对齐");
        return SRC_LOC();
    }
    if (win.vbase() < ACTIVE_ZONE_LO ||
        win.vbase() + win.byte_cnt() > ACTIVE_ZONE_HI) {
        init_printk("T1 adopt: window [0x%lx,+0x%lx) 不在活动区 [32T,128T)",
                    (unsigned long)win.vbase(), (unsigned long)win.byte_cnt());
        return SRC_LOC();
    }

    // ── 5 条映像条目：活动区 + 彼此 / 与窗口不重叠 ──
    vaddr_t image_end = 0;
    for (int s = 0; s <= SLOT_BSS; s++) {
        const vm_interval& v = led.image[s];
        const vaddr_t lo = v.vbase();
        const vaddr_t hi = lo + v.byte_cnt();
        if (lo < ACTIVE_ZONE_LO || hi > ACTIVE_ZONE_HI || hi <= lo) {
            init_printk("T1 adopt: %s [0x%lx,+0x%lx) 不在活动区",
                        k_iv_names[s], (unsigned long)lo, (unsigned long)v.byte_cnt());
            return SRC_LOC();
        }
        if (hi > image_end) image_end = hi;
    }
    for (int a = 0; a <= SLOT_BSS; a++) {
        for (int b = a + 1; b <= SLOT_BSS; b++) {
            const vm_interval& va_ = led.image[a];
            const vm_interval& vb_ = led.image[b];
            if (va_.vbase() < vb_.vbase() + vb_.byte_cnt() &&
                vb_.vbase() < va_.vbase() + va_.byte_cnt()) {
                init_printk("T1 adopt: %s 与 %s VA 重叠",
                            k_iv_names[a], k_iv_names[b]);
                return SRC_LOC();
            }
        }
        const vm_interval& v = led.image[a];
        if (v.vbase() < win.vbase() + win.byte_cnt() &&
            win.vbase() < v.vbase() + v.byte_cnt()) {
            init_printk("T1 adopt: %s 与 init_main_window VA 重叠", k_iv_names[a]);
            return SRC_LOC();
        }
    }

    // ── access_bits 契约常量（裁决 E-5 配套：设计方已定 is_kernel=true、
    //    is_global=false；is_readable 必为 1 —— x86 supervisor 无读禁位，
    //    硬件叶子必然可读，账本说不可读则两边永远对不上）──
    for (int s = 0; s < SLOT_COUNT_6; s++) {
        const pgaccess& a = (s == SLOT_WINDOW) ? led.window.access : led.image[s].access;
        if (!a.is_kernel || a.is_global || !a.is_readable) {
            init_printk("T1 adopt: %s access_bits 违约：is_kernel=%u is_global=%u "
                        "is_readable=%u（契约要求 1/0/1）",
                        k_iv_names[s], (unsigned)a.is_kernel, (unsigned)a.is_global,
                        (unsigned)a.is_readable);
            return SRC_LOC();
        }
    }

    // ── 定格 + 逐条日志（name / VA / PA / npages / access / cache）──
    led.image_end = image_end;
    g_init_ledger = led;
    for (int s = 0; s <= SLOT_BSS; s++) log_ledger_entry(s, g_init_ledger.image[s]);
    log_ledger_entry(SLOT_WINDOW, g_init_ledger.window);
    init_printk("T1 adopt: ledger OK (6 entries, 严格名字匹配, 区间两两不重叠)");
    return 0;
}

// ════════════════════════════════════════════════════════════════════════════
// init_tmptable_walk_check_and_dfs — walk 校验 + DFS 页表页清点
// ════════════════════════════════════════════════════════════════════════════
loc_code_t init_tmptable_walk_check_and_dfs(init_pgtable_dfs_info_t* out,
                                            occupied_property_table* occ)
{
    if (!out) return SRC_LOC();
    const phyaddr_t root_pa = read_cr3_pa();
    if (root_pa == 0) return SRC_LOC();

    // ① 单趟全量遍历：DFS 收集页表页（全 512 槽——蹦床的页表页也是 loader 的
    //    财产，不登记就会被当空闲页发出去）+ 活动区 [64..255] 逐叶子验收。
    leaf_check_ctx_t lc = {};
    lc.ent[0] = &g_init_ledger.image[0];
    lc.ent[1] = &g_init_ledger.image[1];
    lc.ent[2] = &g_init_ledger.image[2];
    lc.ent[3] = &g_init_ledger.image[3];
    lc.ent[4] = &g_init_ledger.image[4];
    lc.ent[5] = &g_init_ledger.window;

    walk_ctx_t c = {};
    c.count    = 0;
    c.min_pa   = ~0ull;
    c.max_pa   = 0;
    c.limit_pa = g_init_ledger.window.byte_cnt();   // = dram_top：窗口上界
    c.occ      = occ;
    walk_tree(root_pa, 3, 0, &c, &lc);

    if (c.contract_fail) return SRC_LOC();          // F2 违背（已打印）
    if (lc.failed) return SRC_LOC();                // 叶子验收失败（已打印）
    if (c.overflow) {
        init_printk("T1 DFS: 页表页数超上限(%lu)，疑似病态表", (unsigned long)c.count);
        return SRC_LOC();
    }
    if (c.bad_pa) {
        init_printk("T1 DFS: 遇到窗口不可达 / 未对齐的页表页 PA（第 %lu 页）",
                    (unsigned long)c.count);
        return SRC_LOC();
    }
    if (c.reg_fail) return SRC_LOC();

    // ② 覆盖检查（裁决 E ②）：每条账本必须被叶子完全覆盖，按字节无洞
    uint64_t total_expected = 0;
    uint64_t total_covered  = 0;
    for (int i = 0; i < 6; i++) {
        const uint64_t want = lc.ent[i]->byte_cnt();
        const uint64_t got  = lc.covered[i];
        total_expected += want;
        total_covered  += got;
        if (got != want) {
            init_printk("walk: 覆盖有洞 %s covered=0x%lx expected=0x%lx（缺 0x%lx 字节）",
                        k_iv_names[i], (unsigned long)got, (unsigned long)want,
                        (unsigned long)(want - got));
            return SRC_LOC();
        }
        init_printk("walk: cover[%d] %-16s covered=0x%lx / 0x%lx OK",
                    i, k_iv_names[i], (unsigned long)got, (unsigned long)want);
    }
    if (total_covered != total_expected) return SRC_LOC();   // 保底

    // ③ 汇总日志（cache 差异只报数，不 halt）
    if (lc.cache_mismatch) {
        init_printk("walk: cache 位与账本不一致的叶子=%lu（首个 va=%p）——"
                    "loader 可能用 PCD/PWT 近似 UC/WC，按裁决只报不拦",
                    (unsigned long)lc.cache_mismatch, (void*)lc.cache_first_va);
    }
    init_printk("walk: full check: leaves checked=%lu bytes covered=0x%lx MATCH",
                (unsigned long)lc.leaf_count, (unsigned long)total_covered);
    init_printk("T1 DFS: init_tmp_table 页表页=%lu pa=[0x%lx,0x%lx) root=0x%lx",
                (unsigned long)c.count, (unsigned long)c.min_pa,
                (unsigned long)c.max_pa, (unsigned long)root_pa);

    out->page_count = c.count;
    out->pa_min     = c.min_pa;
    out->pa_max     = c.max_pa;
    return 0;
}

// ════════════════════════════════════════════════════════════════════════════
// init_va_to_pa — 映像 VA → PA（账本 5 条映像区间；0 = 不在映像内）
// ════════════════════════════════════════════════════════════════════════════
phyaddr_t init_va_to_pa(vaddr_t va)
{
    for (int s = 0; s <= SLOT_BSS; s++) {
        const vm_interval& v = g_init_ledger.image[s];
        if (va >= v.vbase() && va < v.vbase() + v.byte_cnt())
            return v.pbase() + (va - v.vbase());
    }
    return 0;
}

// ════════════════════════════════════════════════════════════════════════════
// init_tmptable_release — E2 换表后立即 DFS 旧根并翻 free（含根页）
// ════════════════════════════════════════════════════════════════════════════
namespace {

// 与 walk_tree 同构，但只翻状态（pages_set 只改 mem_map 状态位，不动内容、
// 不解映射——边走边 free 安全）。leaf/occ 恒空：释放阶段不再做叶子验收。
uint64_t dfs_release_table(phyaddr_t table_pa, int level, walk_ctx_t* c)
{
    if (c->overflow || c->bad_pa) return 0;
    uint64_t freed = 0;
    c->count++;
    if (table_pa < c->min_pa) c->min_pa = table_pa;
    if (table_pa + 0x1000 > c->max_pa) c->max_pa = table_pa + 0x1000;
    if (c->count > DFS_PAGE_CAP) { c->overflow = true; return 0; }
    if ((table_pa & 0xFFF) != 0 || table_pa + 0x1000 > c->limit_pa) {
        c->bad_pa = true;
        return 0;
    }
    // 先取下级地址再翻状态：页表页自身翻 free 不擦内容，walk 仍可继续读
    PageTableEntryUnion* const tab = pte_page(table_pa);
    phyaddr_t children[512];
    uint32_t  child_n = 0;
    for (uint32_t i = 0; i < 512; i++) {
        const uint64_t raw = tab[i].raw;
        if ((raw & 1) == 0) continue;
        if (level == 0) continue;
        if (level >= 1 && level <= 2 && (raw & (1ULL << 7))) continue;
        if (child_n < 512) children[child_n++] = raw & 0x000FFFFFFFFFF000ULL;
    }
    for (uint32_t i = 0; i < child_n; i++)
        freed += dfs_release_table(children[i], level - 1, c);
    if (page_allocator_v2::pages_set({table_pa, 0x1000}, page_state_t::free) == 0)
        freed++;
    return freed;
}

} // namespace

uint64_t init_tmptable_release(phyaddr_t old_root_pa)
{
    if (old_root_pa == 0) return 0;
    walk_ctx_t c = {};
    c.min_pa   = ~0ull;
    c.limit_pa = g_init_ledger.window.byte_cnt();
    const uint64_t freed = dfs_release_table(old_root_pa, 3, &c);
    if (c.overflow || c.bad_pa) {
        init_printk("E2 release: 旧根 0x%lx DFS 异常（count=%lu overflow=%d bad_pa=%d），"
                    "已释放 %lu 页——请停机排查",
                    (unsigned long)old_root_pa, (unsigned long)c.count,
                    (int)c.overflow, (int)c.bad_pa, (unsigned long)freed);
        return freed;
    }
    init_printk("E2 release: 旧根 init_tmp_table 页表页 %lu 个已翻 free "
                "(pa=[0x%lx,0x%lx))",
                (unsigned long)freed, (unsigned long)c.min_pa, (unsigned long)c.max_pa);
    return freed;
}
