// ============================================================================
// kernel_mmu.cpp — init.elf 侧 mmu_root / mmu_partition 实现
// ============================================================================
// 本文件是头文件 init/kernel_mmu.h 新框架的唯一实现（legacy kernel_mmu /
// kmmu_entry_t / vinterval 已整体退场，历史见 git log）。几条设计意图先摆在
// 最前面（对齐工程纪律"AI 思维可见性"，不只留结论不留理由）：
//
// 1. 页表页为什么经平台回调访问？
//    v4 下 init.elf 由 loader 以 init_tmp_table 交付：CR3 是非恒等窗口
//    （基址 = arg1，活动区 [32T,128T)），物理地址不能当指针直接解引用；
//    panic.elf 同样只有"物理访问窗"（bbs 交接的非恒等基址）。
//    所以本文件里一切"拿页表页 PA 读写"都走 platform->pa_to_va(ctx, pa)；
//    页表页的分配/归还也走 platform->alloc_page / free_page。
//    平台由 mmu_platform_current() 在各自二进制里提供（init / panic 各一份），
//    本文件因此**不含任何**分配器符号或窗口全局，可原样编进两个 ELF。
//
// 2. 台账为什么用"区间重叠即同键"比较（VM_desc_cmp）？
//    分区台账的唯一不变量是"条目两两不重叠"。把重叠定义成相等之后：
//      · insert 天然拒绝重叠（RBTree::bst_insert 遇 cmp==0 返回 nullptr），
//        重叠校验不必另写一遍；
//      · lookup/unmap 拿一个 4KB 探针区间就能命中"包含它的条目"，不需要第二索引。
//    前提是树内条目确实两两不重叠——否则比较器不是全序，BST 形状失去意义。
//    与 kernel 侧 AddresSpace.cpp 的 kernel_vm_desc 版本同名同语义，只是参数换成
//    vm_interval：这个重载由本文件提供。
//
// 3. 页表页回收三态（谁负责回收）：
//      · unmap   —— 显式回收：叶子清完后自下而上回收空 PT/PD；本分区私有锚点内
//                    连 PDPT 一起回收（PDPT 由 PML4 槽唯一决定，槽是分区私有的）。
//      · 跨世界 —— E2/E3 换表之后交 kernel.elf 的 BFS 整树回收
//                    （mem_init::bfs_delete_old_pagetable），init 侧不重复劳动。
//      · panic 世界 —— 预铺根永不回收（生命周期 = 整机）：清叶子但不 free 页。
//    根 PML4 永不由本文件回收：mmu_root 析构什么都不做；adopt 来的根更是根本不
//    接管页的生命周期。
//
// 4. 台账节点必须在析构里 clear()：Ktemplats::RBTree 没有析构函数，节点是
//    `new Node` 出来的（init 堆），不清就漏在堆上；而 4.5-0 自裁会把整块 init
//    堆翻回 free，漏掉的节点连"以后补回收"的机会都没有。
//
// 5. map 失败为什么"先预扫、后写入、再整段回滚"？
//    回滚 = 把 [vbase, vend) 内的 present 叶子全清掉。这条捷径成立的前提是
//    "区间内原有的叶子一定不存在"（台账重叠检查已保证账上无主），所以先做一次
//    预扫把"页表上也无主"显式验证掉；预扫通过后写进去的叶子必然 ⊆ 本区间，
//    失败时整段清理就绝不会误伤邻居的映射，也就不必逐条记录"建了哪些页表页"。
//
// 错误约定：一律 loc_code_t（0 = 成功；失败 = SRC_LOC()）。
// 工程纪律：业务代码不碰模块错误树——本文件不定义任何 KURD 枚举。
// ============================================================================

#include "init/kernel_mmu.h"
#include "arch/x86_64/abi/pgtable45.h"   // PageTableEntryUnion（x86-64 四级页表项）

// ─────────────────────────────────────────────────────────────
// PAT / PCD / PWT 索引换算 —— init 侧共享符号
// ─────────────────────────────────────────────────────────────
// 不能收进匿名命名空间：这是 init 页表落叶子（leaf_place）统一用的共享符号。
// kernel.elf 侧 KspacMapMgr 有同名实现，两个可执行文件各用各的，互不冲突。
//（v3 时代 init_gop::modify_access 也链接它；modify_access 已随恒等表退休。）
/**
 * @brief 把缓存策略转换为 PAT/PCD/PWT 索引
 *
 * 仿照 KspacMapMgr::cache_strategy_to_idx：在 PAT 配置表里查到策略对应的下标 i，
 * 再拆出低 3 位 bit0=PWT / bit1=PCD / bit2=PAT。查不到（i==8）按 UC 处理（i=0）。
 */
cache_table_idx_struct_t cache_strategy_to_idx(cache_strategy_t cache_strategy)
{
    uint8_t i = 0;
    for (; i < 8; i++) {
        if (cache_strategy == DEFAULT_PAT_CONFIG.mapped_entry[i]) {
            break;
        }
    }
    if (i >= 8) {
        i = 0;
    }
    cache_table_idx_struct_t result = {
        .PWT = (uint8_t)(i & 1),
        .PCD = (uint8_t)((i >> 1) & 1),
        .PAT = (uint8_t)((i >> 2) & 1)
    };
    return result;
}

// ─────────────────────────────────────────────────────────────
// 匿名命名空间：地址域 / 页表页原语
// ─────────────────────────────────────────────────────────────
namespace {

constexpr uint64_t VA48_MASK      = 0x0000FFFFFFFFFFFFULL;
constexpr uint64_t VA_HIGH_PREFIX = 0xFFFF000000000000ULL;
// CR3 读回时只留物理基址：屏蔽 bit63（no-flush，PCID 下才有意义）与低 12 位（PCID）
constexpr uint64_t CR3_BASE_MASK  = 0x000FFFFFFFFFF000ULL;

constexpr uint64_t PAGE_BYTES = 0x1000ULL;
constexpr uint64_t PM2MB      = 0x200000ULL;
constexpr uint64_t PM1GB      = 0x40000000ULL;

// PGLV4 canonical：bit63:48 必须是 bit47 的符号扩展
inline bool va_canonical(vaddr_t v)
{
    const uint64_t s = v >> 47;
    return s == 0 || s == 0x1FFFFULL;
}

// canonical VA → 48-bit 连续数值域 [0, 2^48)。
// 为什么需要：高半区 raw 是 0xFFFF8... 起的大数，直接拿 raw 与"2^48 形式的上界"
// 比较会全错（符号扩展后的地址空间不是单调整数）；mask 到 48 bit 后全域连续，
// 区间运算不会绕回。锚点/槽号/arena 的一切算术都在这个域里做。
inline uint64_t va_to48(vaddr_t v) { return v & VA48_MASK; }

// 48-bit 数值域 → canonical raw（bit47=1 时符号扩展回高半区）
inline vaddr_t va_from48(uint64_t n)
{
    return (n & (1ULL << 47)) ? (n | VA_HIGH_PREFIX) : n;
}

// exclusive 上界 → 48-bit 数值域。
// 设计约定允许 limit == 2^48（T2 模板里 P3.set_arena(top, 0x1_0000_0000_0000)），
// 它本身不是 canonical 地址（bit48=1 而 bit47=0），直接 va_to48 会截成 0，故单列。
inline bool va_limit_to48(vaddr_t limit, uint64_t* out)
{
    if (limit == (1ULL << 48)) { *out = 1ULL << 48; return true; }
    // 2^47（= 128T，低半/高半分界）同理：它本身不是 canonical 地址，但作为
    // exclusive 上界合法——P1 锚点 [64..255] 的上界正是它（set_arena(·, 128T)）。
    if (limit == (1ULL << 47)) { *out = 1ULL << 47; return true; }
    if (!va_canonical(limit)) return false;
    *out = va_to48(limit);
    return true;
}

// 区间 [base, +bytes) 是否完整落在 [slot_lo, slot_hi] 这组 PML4 槽内。
// 用槽号判定而不是裸字节比较——理由同 va_to48；另外顺手把
// "end48 撞到 2^48" 的病态区间挡掉：raw 端点会绕回 0，vm_interval::to_pages_info
// 会算出空结果（静默不映射却入账），v1 直接拒绝。
inline bool range_in_slots(uint16_t slot_lo, uint16_t slot_hi,
                           vaddr_t base, uint64_t bytes)
{
    if (bytes == 0) return false;
    if (!va_canonical(base)) return false;
    if ((base & (PAGE_BYTES - 1)) != 0) return false;
    const uint64_t lo48 = va_to48(base);
    const uint64_t end48 = lo48 + bytes;
    if (end48 >= (1ULL << 48)) return false;
    const uint16_t s = (uint16_t)((lo48 >> 39) & 0x1FF);
    const uint16_t e = (uint16_t)(((end48 - 1) >> 39) & 0x1FF);
    return s >= slot_lo && e <= slot_hi;
}

// access 能否作为"真实映射"入台账：
//   · 至少可读或可执行 —— access 全零是圈地语义，必须走 reserve()，否则台账
//     里圈地与真实映射无从区分（头文件约定：真实映射必有读或执行位）；
//   · 写 implies 读 —— x86 页表没有"只写不可读"，位域上这么写就是脏数据。
inline bool access_can_map(const pgaccess& a)
{
    if (!a.is_readable && !a.is_executable) return false;
    if (a.is_writeable && !a.is_readable) return false;
    return true;
}

// 圈地条目判定：access 五位（kernel/write/read/exec/global）全零。
// 【契约语义，不是实现细节】（裁决 B，2026-10-27）：access_bits 全 0 = 圈地 /
// 不映射 —— loader 交付的账本条目遵守同一套（全 0 表示该条目不铺页）；本侧
// reserve() 产生的 guard 圈地也是这个形态。cache_strategy 不参与判定：全零位
// 即圈地，哪怕条目里带着 WB/UC 残值也不该去建页表。
// ⚠ trampoline [0,32T) **不是**靠 access 全零表达的：它在 PML4[0..63]、被标
//   foreign、根本不在 P1 台账里——别为了"照顾"它把蹦床塞进台账。
inline bool access_is_reservation(const pgaccess& a)
{
    return !a.is_kernel && !a.is_writeable && !a.is_readable &&
           !a.is_executable && !a.is_global;
}

// plat 缺省 = 当前二进制的默认平台（init / panic 各一份）。
inline const mmu_platform* plat_or_current(const mmu_platform* plat)
{
    return (plat != nullptr) ? plat : mmu_platform_current();
}

inline PageTableEntryUnion* pt_at(const mmu_platform* plat, phyaddr_t pa)
{
    return reinterpret_cast<PageTableEntryUnion*>(plat->pa_to_va(plat->ctx, pa));
}

/**
 * 新建一张中间页表页：平台 alloc_page 取 1 页 4KB（记账由平台负责）→ 清零。
 *   · init 平台：free_ram_explore + pages_set(kernel_pgtable)；
 *   · panic 平台：panic_pmem_alloc(1, 12, kernel_pgtable)。
 * 两边都记 kernel_pgtable 是刻意的：内存里都是页表，kernel.elf 的 BFS 不会
 * 随意乱动页表页，不需要按世界分流状态（world_kind 已废弃）。
 * 失败返回 0（调用方按 SRC_LOC 上抛）。
 */
phyaddr_t pgtable_page_new(const mmu_platform* plat)
{
    if (plat == nullptr || plat->alloc_page == nullptr || plat->pa_to_va == nullptr)
        return 0;
    const phyaddr_t p = plat->alloc_page(plat->ctx);
    if (p == 0) return 0;
    uint64_t* e = reinterpret_cast<uint64_t*>(plat->pa_to_va(plat->ctx, p));
    if (e == nullptr) return 0;
    for (int i = 0; i < 512; i++) e[i] = 0;
    return p;
}

// 页表页回收：交给平台（只翻账本状态；数据物理页从来不归本模块管）。
// free_page == nullptr 表示"永不回收"（panic 世界）。
inline void pgtable_page_free(const mmu_platform* plat, phyaddr_t p)
{
    if (p == 0 || plat == nullptr || plat->free_page == nullptr) return;
    plat->free_page(plat->ctx, p);
}

// 一张页表页是否 512 项全空（自下而上回收的判据）
bool pt_page_empty(const PageTableEntryUnion* page)
{
    for (int i = 0; i < 512; i++) {
        if (page[i].raw != 0) return false;
    }
    return true;
}

// 单地址 TLB 失效。用 invlpg 而不是"重读 CR3 再写回"：后者打不掉 global 页
//（本工程的 kernel 资产映射 is_global=1），而 invlpg 连 global 项一起打掉；
// 目标根是否活动页表都无所谓——invlpg 打的是线性地址，不在 TLB 里就是空操作。
inline void tlb_invlpg(vaddr_t va)
{
    asm volatile("invlpg (%0)" :: "r"(va) : "memory");
}

/**
 * 单个叶子项落地：[va, va+psize)，psize ∈ {4K, 2M, 1G}，va/pa 同余由上层
 * （vm_interval::to_pages_info）保证。
 *
 * 缺哪级建哪级（PDPT/PD/PT 各 pgtable_page_new 一页）；"本该空的槽位已被占"
 * 说明台账与页表不一致（重叠检查与预扫都在它之前跑过）→ 返回 SRC_LOC()，
 * 由 map() 整段回滚。中间级恒 RW + US=1：最终权限由叶子的 US 位（逐级 AND）
 * 决定，与 legacy 实现一致。
 */
loc_code_t leaf_place(const mmu_platform* plat, phyaddr_t pml4_pa, vaddr_t va,
                      phyaddr_t pa, uint64_t psize, const pgaccess& acc)
{
    if (psize != PAGE_BYTES && psize != PM2MB && psize != PM1GB) return SRC_LOC();
    if (plat == nullptr) return SRC_LOC();
    const cache_table_idx_struct_t ci = cache_strategy_to_idx(acc.cache_strategy);

    PageTableEntryUnion* const pml4 = pt_at(plat, pml4_pa);
    if (pml4 == nullptr) return SRC_LOC();
    const uint32_t i4 = (uint32_t)((va >> 39) & 0x1FF);
    PageTableEntryUnion& pml4e = pml4[i4];
    if (!pml4e.pml4.present) {
        const phyaddr_t np = pgtable_page_new(plat);
        if (np == 0) return SRC_LOC();
        pml4e.raw = 0;
        pml4e.pml4.present   = 1;
        pml4e.pml4.RWbit     = 1;
        pml4e.pml4.KERNELbit = 1;
        pml4e.pml4.pdpte_addr = np >> 12;
    }
    PageTableEntryUnion* const pdpt = pt_at(plat, pml4e.pml4.pdpte_addr << 12);
    const uint32_t i3 = (uint32_t)((va >> 30) & 0x1FF);
    PageTableEntryUnion& pdpte = pdpt[i3];

    // ── 1GB 叶子：PDPTE 直接是叶子，不建 PD ──
    if (psize == PM1GB) {
        if (pdpte.raw != 0) return SRC_LOC();   // 1G 窗口已被占
        pdpte.raw = 0;
        pdpte.pdpte1GB.present   = 1;
        pdpte.pdpte1GB.RWbit     = 1;
        /* 叶子层的 U/S 必须跟随 acc：硬编码 1 = user，会让 SMEP/SMAP
         * 在内核自己的代码/数据大页上触发 #PF（2026-12-08 实测）。 */
        pdpte.pdpte1GB.KERNELbit = !acc.is_kernel;
        pdpte.pdpte1GB.large     = 1;
        pdpte.pdpte1GB.global    = acc.is_global;
        pdpte.pdpte1GB._1GB_Addr = (pa >> 30) & ((1ULL << 22) - 1);
        pdpte.pdpte1GB.EXECUTE_DENY = acc.is_executable ? 0 : 1;
        pdpte.pdpte1GB.PWT = ci.PWT;
        pdpte.pdpte1GB.PCD = ci.PCD;
        pdpte.pdpte1GB.PAT = ci.PAT;
        return 0;
    }

    // ── PDPT → PD ──
    if (!pdpte.pdpte.present) {
        const phyaddr_t np = pgtable_page_new(plat);
        if (np == 0) return SRC_LOC();
        pdpte.raw = 0;
        pdpte.pdpte.present   = 1;
        pdpte.pdpte.RWbit     = 1;
        pdpte.pdpte.KERNELbit = 1;
        pdpte.pdpte.PD_addr   = np >> 12;
    } else if (pdpte.pdpte.large) {
        return SRC_LOC();       // 撞上已有的 1GB 大页
    }
    PageTableEntryUnion* const pd = pt_at(plat, pdpte.pdpte.PD_addr << 12);
    const uint32_t i2 = (uint32_t)((va >> 21) & 0x1FF);
    PageTableEntryUnion& pde = pd[i2];

    // ── 2MB 叶子：PDE 直接是叶子，不建 PT ──
    if (psize == PM2MB) {
        if (pde.raw != 0) return SRC_LOC();     // 2M 窗口已被占
        pde.raw = 0;
        pde.pde2MB.present   = 1;
        pde.pde2MB.RWbit     = 1;
        /* 同上：2MB 叶子是真正生效的 U/S 位，必须跟随 acc.is_kernel。 */
        pde.pde2MB.KERNELbit = !acc.is_kernel;
        pde.pde2MB.large     = 1;
        pde.pde2MB.global    = acc.is_global;
        pde.pde2MB._2mb_Addr = (pa >> 21) & ((1ULL << 31) - 1);
        pde.pde2MB.EXECUTE_DENY = acc.is_executable ? 0 : 1;
        pde.pde2MB.PWT = ci.PWT;
        pde.pde2MB.PCD = ci.PCD;
        pde.pde2MB.PAT = ci.PAT;
        return 0;
    }

    // ── PD → PT → 4KB 叶子 ──
    if (!pde.pde.present) {
        const phyaddr_t np = pgtable_page_new(plat);
        if (np == 0) return SRC_LOC();
        pde.raw = 0;
        pde.pde.present   = 1;
        pde.pde.RWbit     = 1;
        pde.pde.KERNELbit = 1;
        pde.pde.pt_addr   = np >> 12;
    } else if (pde.pde2MB.large) {
        return SRC_LOC();       // 撞上已有的 2MB 大页
    }
    PageTableEntryUnion* const pt = pt_at(plat, pde.pde.pt_addr << 12);
    const uint32_t i1 = (uint32_t)((va >> 12) & 0x1FF);
    PageTableEntryUnion& pte = pt[i1];
    if (pte.raw != 0) return SRC_LOC();         // 该 4K 槽已被占
    pte.raw = 0;
    pte.pte.present   = 1;
    pte.pte.RWbit     = acc.is_writeable;
    pte.pte.KERNELbit = !acc.is_kernel;
    pte.pte.global    = acc.is_global;
    pte.pte.page_addr = pa >> 12;
    pte.pte.EXECUTE_DENY = acc.is_executable ? 0 : 1;
    pte.pte.PWT = ci.PWT;
    pte.pte.PCD = ci.PCD;
    pte.pte.PAT = ci.PAT;
    return 0;
}

/**
 * 遍历 [base, +bytes) 的叶子槽位（1GB/2MB/4KB 三级逐窗口收敛）。
 *   clear = false：只探测"是否存在 present 叶子"（map 的预扫），命中即返回 true；
 *   clear = true ：清掉 present 叶子（逐叶 invlpg），并自下而上回收变空的
 *                  PT/PD/PDPT。
 * 索引算术全部在 48-bit 数值域做（va_to48），invlpg 用还原后的 canonical 地址。
 *
 * 本函数是**纯机制**，不做任何 world 策略判断：曾按 "panic 世界只清不回收"
 * 在这里特判，是机制/策略倒挂，且会让 P4 构建失败回滚泄漏页表页——已删除。
 * world_kind 概念随后整体废弃：页表页一律 kernel_pgtable（含 panic 表），
 * panic 的"成品页表不回收"纪律只由 seal() 承载（封印后运行期走不到 unmap）；
 * 构建期回滚则必须回收空页表页，账本不留无主页。
 */
bool range_walk_leaves(const mmu_platform* plat, phyaddr_t pml4_pa, vaddr_t base,
                       uint64_t bytes, bool clear)
{
    if (bytes == 0 || plat == nullptr) return false;
    const uint64_t lo48 = va_to48(base);
    const uint64_t hi48 = lo48 + bytes;
    PageTableEntryUnion* const pml4 = pt_at(plat, pml4_pa);
    if (pml4 == nullptr) return false;

    const uint64_t w1g_lo = lo48 >> 30;
    const uint64_t w1g_hi = (hi48 - 1) >> 30;
    for (uint64_t w1g = w1g_lo; w1g <= w1g_hi; w1g++) {
        const uint64_t w1g_base = w1g << 30;
        const uint32_t i4 = (uint32_t)((w1g >> 9) & 0x1FF);
        PageTableEntryUnion& pml4e = pml4[i4];
        if (!pml4e.pml4.present) continue;
        PageTableEntryUnion* const pdpt = pt_at(plat, pml4e.pml4.pdpte_addr << 12);
        PageTableEntryUnion& pdpte = pdpt[(uint32_t)(w1g & 0x1FF)];
        // 非 present 的残留位不当叶子也不往下走（否则会拿垃圾地址当下级页表解引用）
        if (pdpte.raw != 0 && pdpte.pdpte.present) {
            if (pdpte.pdpte.large) {
                // 1GB 叶子。区间若与它相交就只有两种可能：预扫 → 冲突；
                // 清理 → 一定是本区间内本次写进去的（预扫已保证原先是空的）。
                if (!clear) return true;
                tlb_invlpg(va_from48(w1g_base));
                pdpte.raw = 0;
            } else {
                PageTableEntryUnion* const pd = pt_at(plat, pdpte.pdpte.PD_addr << 12);
                const uint64_t seg_lo = (lo48 > w1g_base) ? lo48 : w1g_base;
                const uint64_t seg_hi = (hi48 < w1g_base + PM1GB) ? hi48
                                                                  : w1g_base + PM1GB;
                const uint64_t w2m_lo = seg_lo >> 21;
                const uint64_t w2m_hi = (seg_hi - 1) >> 21;
                for (uint64_t w2m = w2m_lo; w2m <= w2m_hi; w2m++) {
                    const uint64_t w2m_base = w2m << 21;
                    PageTableEntryUnion& pde = pd[(uint32_t)(w2m & 0x1FF)];
                    if (pde.raw == 0 || !pde.pde.present) continue;
                    if (pde.pde2MB.large) {
                        if (!clear) return true;
                        tlb_invlpg(va_from48(w2m_base));
                        pde.raw = 0;
                        continue;
                    }
                    PageTableEntryUnion* const pt = pt_at(plat, pde.pde.pt_addr << 12);
                    const uint64_t pg_lo = (seg_lo > w2m_base) ? seg_lo : w2m_base;
                    const uint64_t pg_hi = (seg_hi < w2m_base + PM2MB) ? seg_hi
                                                                       : w2m_base + PM2MB;
                    for (uint64_t a = pg_lo; a < pg_hi; a += PAGE_BYTES) {
                        PageTableEntryUnion& pte = pt[(uint32_t)((a >> 12) & 0x1FF)];
                        if (!pte.pte.present) continue;
                        if (!clear) return true;
                        tlb_invlpg(va_from48(a));
                        pte.raw = 0;
                    }
                    // PT 变空 → 释放并清 PDE（自下而上回收第一步）。
                    // 注意先后顺序：必须先取出 PT 的物理地址，再清 PDE —— 反过来
                    // 就把地址读成 0 了（踩过一次的坑，别再改回去）。
                    if (clear && pt_page_empty(pt)) {
                        const phyaddr_t pt_pa = pde.pde.pt_addr << 12;
                        pde.raw = 0;
                        pgtable_page_free(plat, pt_pa);
                    }
                }
                // PD 变空 → 释放并清 PDPTE
                if (clear && pt_page_empty(pd)) {
                    const phyaddr_t pd_pa = pdpte.pdpte.PD_addr << 12;
                    pdpte.raw = 0;
                    pgtable_page_free(plat, pd_pa);
                }
            }
        }
        // PDPT 变空 → 释放并清 PML4E（私有锚点内 PDPT 一定归本分区；根 PML4 不回收）
        if (clear && pt_page_empty(pdpt)) {
            const phyaddr_t pdpt_pa = pml4e.pml4.pdpte_addr << 12;
            pml4e.raw = 0;
            pgtable_page_free(plat, pdpt_pa);
        }
    }
    return false;
}

} // namespace

// ════════════════════════════════════════════════════════════════════════════
// VM_desc_cmp — 台账红黑树比较器（vm_interval 重载）
// ════════════════════════════════════════════════════════════════════════════
// 语义照抄 kernel 侧 AddresSpace.cpp 的 VM_DESC 版本：
//   [start, end) 重叠 → 同键(0)；a 完全在 b 之后 → 1；否则 → -1。
// 区间端点用 vbase()/byte_cnt() 换算，并落到 48-bit canonical 数值域比较——
// 高半区 raw 是 0xFFFF8... 的大数，raw 直接比会把"低半条目 vs 高半条目"排错序。
int VM_desc_cmp(const vm_interval& a, const vm_interval& b)
{
    const uint64_t as = va_to48(a.vbase());
    const uint64_t ae = as + a.byte_cnt();
    const uint64_t bs = va_to48(b.vbase());
    const uint64_t be = bs + b.byte_cnt();
    if (as >= be) return 1;
    if (ae <= bs) return -1;
    return 0;
}

// ════════════════════════════════════════════════════════════════════════════
// mmu_root — PML4 根 + 512 槽位
// ════════════════════════════════════════════════════════════════════════════

mmu_root::~mmu_root()
{
    // 刻意什么都不 free：
    //   · create 来的根页 —— 跨世界后由 kernel BFS 回收；
    //   · adopt 来的根页 —— 从一开始就不接管生命周期；
    //   · 各级中间页表   —— 归 partition 的 unmap / kernel BFS 管。
}

mmu_root::mmu_root(phyaddr_t pml4_pa, loc_code_t* rc)
    : mmu_root(pml4_pa, mmu_platform_current(), rc)
{
}

mmu_root::mmu_root(phyaddr_t pml4_pa, const mmu_platform* plat, loc_code_t* rc)
{
    if (rc == nullptr) return;          // rc 是硬契约：没有出参就只能当空壳
    *rc = 0;
    if (plat == nullptr || plat->alloc_page == nullptr || plat->pa_to_va == nullptr) {
        *rc = SRC_LOC();
        return;
    }
    platform_ = plat;

    if (pml4_pa == 0) {
        // create：取一张 PML4 页（平台负责记账）→ 清零。失败保持空壳。
        const phyaddr_t p = pgtable_page_new(plat);
        if (p == 0) { *rc = SRC_LOC(); return; }
        pml4_pa_ = p;
        return;
    }

    // adopt：不清零、不接管页生命周期，只做 F2 校验 —— PML4[256..511] 必须全空。
    // 高半一旦非空，说明 loader 已经替我们铺过高半，claim 槽位会变成"口头授权"，
    // 之后任何 map 都可能踩到别人的页表；宁可现在就拒绝。
    PageTableEntryUnion* const pml4 = pt_at(plat, pml4_pa);
    if (pml4 == nullptr) { *rc = SRC_LOC(); return; }
    for (uint32_t i = 256; i < 512; i++) {
        if (pml4[i].raw != 0) { *rc = SRC_LOC(); return; }
    }
    pml4_pa_ = pml4_pa;
}

loc_code_t mmu_root::mark_foreign(uint16_t s, uint16_t e)
{
    if (s > e || e >= MMU_PML4_SLOT_COUNT) return SRC_LOC();
    for (uint32_t i = s; i <= e; i++) {
        if (slots_[i] != slot_state::free) return SRC_LOC();   // 只接受"当前全 free"
    }
    for (uint32_t i = s; i <= e; i++) slots_[i] = slot_state::foreign;
    return 0;
}

loc_code_t mmu_root::claim_slots(uint16_t s, uint16_t e)
{
    if (s > e || e >= MMU_PML4_SLOT_COUNT) return SRC_LOC();
    for (uint32_t i = s; i <= e; i++) {
        if (slots_[i] != slot_state::free) return SRC_LOC();   // 冲突即拒绝
    }
    for (uint32_t i = s; i <= e; i++) slots_[i] = slot_state::private_owned;
    return 0;
}

loc_code_t mmu_root::release_slots(uint16_t s, uint16_t e)
{
    if (s > e || e >= MMU_PML4_SLOT_COUNT) return SRC_LOC();
    // 幂等：已 free 的槽再释放一次不算错（partition 析构可能被重复调用）。
    // 但 foreign 槽（loader 蹦床等）不允许被"归还"成 free —— 那会让后来者 claim 到
    // loader 的地盘。先整体校验再统一写，避免"释放了一半才发现 foreign"。
    for (uint32_t i = s; i <= e; i++) {
        if (slots_[i] == slot_state::foreign) return SRC_LOC();
    }
    for (uint32_t i = s; i <= e; i++) slots_[i] = slot_state::free;
    return 0;
}

slot_state mmu_root::slot_state_at(uint16_t idx) const
{
    if (idx >= MMU_PML4_SLOT_COUNT) return slot_state::free;   // 越界只用于调试
    return slots_[idx];
}

bool mmu_root::is_using_this_cpu() const
{
    uint64_t cr3 = 0;
    asm volatile("mov %%cr3, %0" : "=r"(cr3) : : "memory");
    return (cr3 & CR3_BASE_MASK) == (pml4_pa_ & CR3_BASE_MASK);
}

loc_code_t mmu_root::load_on_this_cpu() const
{
    if (pml4_pa_ == 0) return SRC_LOC();
    // 前置条件（头文件）：切换指令/栈/下一条指令必须已在目标根里可译。
    // sfence 保证此前的页表写入在换根前全局可见。
    asm volatile("sfence" : : : "memory");
    asm volatile("mov %0, %%cr3" : : "r"(pml4_pa_) : "memory");
    return 0;
}

// ════════════════════════════════════════════════════════════════════════════
// mmu_partition — 根内一段私有 PML4 槽 + 台账 + VA 分配
// ════════════════════════════════════════════════════════════════════════════

mmu_partition::mmu_partition(mmu_root* root, uint16_t slot_lo, uint16_t slot_hi,
                             loc_code_t* rc)
{
    if (rc == nullptr) return;
    *rc = 0;
    if (!root || slot_lo > slot_hi || slot_hi >= MMU_PML4_SLOT_COUNT) {
        *rc = SRC_LOC();
        return;
    }
    if (root->claim_slots(slot_lo, slot_hi) != 0) {
        *rc = SRC_LOC();
        return;                       // 锚点保持哨兵，析构不会误归还别人的槽
    }
    root_     = root;
    slot_lo_  = slot_lo;
    slot_hi_  = slot_hi;
    // arena 默认 = 锚点完整 VA 区间，调用方 set_arena() 收窄。
    // 两个 exclusive 上界不是 canonical 地址，必须单列：
    //   · slot_hi+1 == 512 → 2^48（整个 4 级地址空间顶端）；
    //   · slot_hi+1 == 256 → 2^47（低半/高半分界；pml4_idx_to_vbase(256)
    //     会符号扩展成 0xFFFF800000000000，那是个地址不是边界，日志会看不懂）。
    arena_base_  = pml4_idx_to_vbase(slot_lo);
    if (slot_hi + 1 == MMU_PML4_SLOT_COUNT) {
        arena_limit_ = (vaddr_t)(1ULL << 48);
    } else if (slot_hi + 1 == 256) {
        arena_limit_ = (vaddr_t)(1ULL << 47);
    } else {
        arena_limit_ = pml4_idx_to_vbase((uint16_t)(slot_hi + 1));
    }
}

mmu_partition::mmu_partition(const mmu_partition& src, mmu_root* dst, loc_code_t* rc)
{
    if (rc == nullptr) return;
    *rc = 0;
    if (!dst || !src.root_ || src.slot_lo_ > src.slot_hi_) { *rc = SRC_LOC(); return; }
    // 在目标 root 的**同名锚点区间**上重铺（不是从 0 开始的任意区间）
    if (dst->claim_slots(src.slot_lo_, src.slot_hi_) != 0) { *rc = SRC_LOC(); return; }

    root_        = dst;
    slot_lo_     = src.slot_lo_;
    slot_hi_     = src.slot_hi_;
    arena_base_  = src.arena_base_;
    arena_limit_ = src.arena_limit_;
    sealed_      = false;             // 克隆期间必须可写，成功后再对齐 src 的封印

    // 台账全量复制（裁决 B）：圈地条目 = access 五位全零 =【契约语义"不映射"】
    //（loader 与本侧同一套；含 reserve 的 guard 洞、以及 loader 交付的全零账本
    // 条目）——原样入树、**跳过不建页表**；真实映射（access 非零）才逐条 map()
    // 重铺（数据页共享——PTE 指向源分区同一批物理页）。逐条 map，绝不合并相邻
    // 条目：guard 洞必须保持 not-present。
    bool ok = true;
    for (auto it = src.ledger_.cbegin(); ok && it != src.ledger_.cend(); ++it) {
        const vm_interval& e = *it;
        if (access_is_reservation(e.access)) {
            ok = !ledger_.contains(e) && ledger_.insert(e);
        } else {
            ok = (map(e) == 0);
        }
    }
    if (!ok) {
        // 失败回滚：逐条 unmap 已入账条目（会回收空 PT/PD）→ 清台账 → 归还槽位
        sealed_ = false;
        rollback_mappings();
        ledger_.clear();
        dst->release_slots(slot_lo_, slot_hi_);
        root_        = nullptr;
        slot_lo_     = MMU_PML4_SLOT_COUNT;   // 恢复无效哨兵：析构不再归还
        slot_hi_     = 0;
        arena_base_  = 0;
        arena_limit_ = 0;
        *rc          = SRC_LOC();
        return;
    }
    sealed_ = src.sealed_;                 // 克隆成功后才对齐源分区的封印状态
}

mmu_partition::~mmu_partition()
{
    // 顺序：先归还槽位再清台账（反之亦可；两者互不依赖）。
    // RBTree 没有析构函数 —— 不 clear() 的话节点全漏在 init 堆上。
    if (root_ && slot_lo_ <= slot_hi_ && slot_hi_ < MMU_PML4_SLOT_COUNT) {
        root_->release_slots(slot_lo_, slot_hi_);
    }
    ledger_.clear();
}

void mmu_partition::rollback_mappings()
{
    // 逐条处理：unmap 会改动台账，不能边迭代边删，故每轮都从头取第一条。
    // 兜底：即使 unmap 意外失败也把条目摘掉，保证循环一定前进（不留死循环）。
    while (!ledger_.empty()) {
        auto it = ledger_.begin();
        const vm_interval victim = *it;
        if (access_is_reservation(victim.access)) {
            ledger_.erase(victim);     // 圈地没有页表可清，只出台账
        } else if (unmap(victim.vbase()) != 0) {
            ledger_.erase(victim);
        }
    }
}

loc_code_t mmu_partition::map(const vm_interval& entry)
{
    if (sealed_ || root_ == nullptr) return SRC_LOC();
    if (entry.npages == 0) return SRC_LOC();

    const vaddr_t  vbase = entry.vbase();
    const uint64_t bytes = entry.byte_cnt();

    // ① 区间必须完整落在锚点 VA 区间内（可跨多个 PML4 槽，实现按窗口循环）
    if (!range_in_slots(slot_lo_, slot_hi_, vbase, bytes)) return SRC_LOC();
    // ② access 五位全零 = 圈地/不映射【契约语义】：登记台账、不建任何页表、
    //    继续（裁决 B——深拷贝 P1→P2 撞上 guard 圈地条目走的就是这条分支；
    //    旧实现若在这里把全零判成错误，会直接翻车）。cache 字段不参与判定。
    if (access_is_reservation(entry.access)) {
        if (ledger_.contains(entry)) return SRC_LOC();
        return ledger_.insert(entry) ? 0 : SRC_LOC();
    }
    // ③ access 合法性（至少可读或可执行；写 implies 读）
    if (!access_can_map(entry.access)) return SRC_LOC();
    // ④ 与台账重叠即拒绝（VM_desc_cmp 的插入语义免费提供）
    if (ledger_.contains(entry)) return SRC_LOC();

    const phyaddr_t pml4 = root_->get_root();
    if (pml4 == 0) return SRC_LOC();

    // ④ 预扫：账上无主 ⇒ 页表上也无主。失败在此时退出**不做回滚**——还没写过
    //    任何东西，返回错误不会留下半成品（这一步是⑤整段回滚正确性的前提）。
    if (range_walk_leaves(root_->platform(), pml4, vbase, bytes, false)) return SRC_LOC();

    // ⑤ 按同余等级落地（1GB 中段 + 2MB 头尾 + 4K 头尾，最多 5 段）
    const seg_to_pages_info_pakage_t pkg = entry.to_pages_info();
    for (int i = 0; i < 5; i++) {
        const auto& seg = pkg.entryies[i];
        if (seg.page_size_in_byte == 0 || seg.num_of_pages == 0) continue;
        const uint64_t psize = seg.page_size_in_byte;
        for (uint64_t j = 0; j < seg.num_of_pages; j++) {
            if (leaf_place(root_->platform(), pml4, seg.vbase + j * psize,
                           seg.phybase + j * psize, psize, entry.access) != 0) {
                // 失败回收本次新建的页表页：预扫已过，区间内 present 的叶子
                // 全是本次写的，整段清理不会误伤邻居。
                range_walk_leaves(root_->platform(), pml4, vbase, bytes, true);
                return SRC_LOC();
            }
        }
    }

    // ⑥ 页表落地成功 → 才入台账（前面已查重，insert 不应失败）
    if (!ledger_.insert(entry)) {
        range_walk_leaves(root_->platform(), pml4, vbase, bytes, true);
        return SRC_LOC();
    }
    // 新映射不需要失效 TLB：目标根此刻通常还不是活动页表；即便是，这些 VA
    // 先前也是 not-present（预扫保证），x86 不缓存 not-present 叶子项。
    return 0;
}

loc_code_t mmu_partition::adopt_entry(const vm_interval& entry)
{
    // T1 专用：loader 已经建好页表，这里**只登记不建表**——用 map 会把 loader 的
    // 表按自己的策略重铺一遍，等于换掉别人的东西。v1 只做锚点/重叠校验
    //（debug 下的 walk 验证留到有构建开关时再补）。
    if (sealed_ || root_ == nullptr) return SRC_LOC();
    if (entry.npages == 0) return SRC_LOC();
    if (!range_in_slots(slot_lo_, slot_hi_, entry.vbase(), entry.byte_cnt())) return SRC_LOC();
    if (ledger_.contains(entry)) return SRC_LOC();
    if (!ledger_.insert(entry)) return SRC_LOC();
    return 0;
}

loc_code_t mmu_partition::reserve(vaddr_t base, uint64_t size)
{
    if (sealed_ || root_ == nullptr) return SRC_LOC();
    if (size == 0 || (size & (PAGE_BYTES - 1)) != 0) return SRC_LOC();
    if (!range_in_slots(slot_lo_, slot_hi_, base, size)) return SRC_LOC();

    vm_interval e = {};
    e.vpn   = base >> 12;
    e.ppn   = 0;
    e.npages = size >> 12;
    e.access = pgaccess{};             // access 全零 = 圈地（台账里唯一的区分标记）
    if (ledger_.contains(e)) return SRC_LOC();
    if (!ledger_.insert(e)) return SRC_LOC();
    return 0;
}

loc_code_t mmu_partition::vbase_alloc_map(const vm_interval& req, vaddr_t* vbase_out)
{
    if (sealed_ || root_ == nullptr || vbase_out == nullptr) return SRC_LOC();
    if (req.vpn != 0) return SRC_LOC();        // vpn 必须是 0 哨兵：VA 由本函数挑
    if (req.npages == 0) return SRC_LOC();
    if (!access_can_map(req.access)) return SRC_LOC();

    const uint64_t need = req.npages << 12;
    const uint64_t pa48  = va_to48(req.pbase());
    uint64_t a_lo = 0, a_hi = 0;
    if (!va_canonical(arena_base_) || !va_limit_to48(arena_limit_, &a_hi)) return SRC_LOC();
    a_lo = va_to48(arena_base_);
    if (a_lo >= a_hi) return SRC_LOC();

    // gap search：按地址序扫台账，只在 arena 内找 [cur, 下一条目起点) 的空洞。
    // 台账条目两两不重叠 ⇒ 红黑树中序 == 地址升序，直接遍历即可。
    // 返回值走 out 参数而不是 0 哨兵：低段分区的 arena_base 就是 VA 0，
    // "选中 0 号地址"是合法结果，不能跟"没找到"混为一谈。
    uint64_t cur = a_lo;
    auto try_gap = [&](uint64_t glo, uint64_t ghi, vaddr_t* out) -> bool {
        *out = 0;
        if (glo >= ghi || need > ghi - glo) return false;
        // 同余档位从大到小试：1GB → 2MB → 4K。目标是让 va ≡ pa (mod A)——只对齐
        // 两端的"差值"而不是各自绝对对齐，这样 vm_interval::to_pages_info 才可能
        // 给出大页（与旧 va_alloc_up_off 的手法同源，这里改成通用实现）。
        const uint64_t aligns[3] = { PM1GB, PM2MB, PAGE_BYTES };
        for (uint64_t align : aligns) {
            const uint64_t m  = (pa48 - glo) & (align - 1);   // 首个 ≡ pa48 (mod align)
            const uint64_t va = glo + m;
            // 末尾另设一道 < 2^48：区间端点正好压到地址空间顶端时 raw 会绕回，
            // map() 那边也会拒（range_in_slots），这里提前把它判成"这个空洞装不下"。
            if (va + need <= ghi && va + need < (1ULL << 48)) { *out = va_from48(va); return true; }
        }
        return false;
    };

    for (auto it = ledger_.cbegin(); it != ledger_.cend(); ++it) {
        const uint64_t s = va_to48(it->vbase());
        const uint64_t t = s + it->byte_cnt();
        if (t <= cur) continue;                 // 整条在游标之前：跳过
        if (s >= a_hi) break;                   // 后面的条目全在 arena 之外
        const uint64_t ghi = (s < a_hi) ? s : a_hi;
        vaddr_t va = 0;
        if (ghi > cur && try_gap(cur, ghi, &va)) {
            vm_interval iv = req;
            iv.vpn = va >> 12;
            if (map(iv) != 0) return SRC_LOC();
            *vbase_out = va;
            return 0;
        }
        if (t > cur) cur = t;
        if (cur >= a_hi) break;
    }
    // arena 尾段
    if (cur < a_hi) {
        vaddr_t va = 0;
        if (try_gap(cur, a_hi, &va)) {
            vm_interval iv = req;
            iv.vpn = va >> 12;
            if (map(iv) != 0) return SRC_LOC();
            *vbase_out = va;
            return 0;
        }
    }
    return SRC_LOC();                           // 没有能装下的空洞
}

loc_code_t mmu_partition::unmap(vaddr_t base)
{
    // v1 只接受"台账区间起点、整段解除"：探针命中后必须正好是起点，
    // 否则说明调用方传了区间中段（半解除会让台账与页表脱钩）。
    if (sealed_ || root_ == nullptr) return SRC_LOC();
    if (!va_canonical(base) || (base & (PAGE_BYTES - 1)) != 0) return SRC_LOC();

    vm_interval probe = {};
    probe.vpn    = base >> 12;
    probe.npages = 1;                          // 4KB 探针：命中"包含该页的条目"
    const vm_interval* hit = ledger_.find(probe);
    if (hit == nullptr || hit->vbase() != base) return SRC_LOC();

    const vm_interval victim = *hit;           // 先拷出：erase 之后指针悬垂
    const phyaddr_t pml4 = root_->get_root();
    if (pml4 == 0) return SRC_LOC();

    range_walk_leaves(root_->platform(), pml4, victim.vbase(), victim.byte_cnt(), true);
    ledger_.erase(victim);
    // 逐叶 invlpg 已在 range_walk_leaves 里做完（含 global 页）；
    // 不重载 CR3 —— 目标根很可能根本不是活动页表，写 CR3 反而会误切换。
    return 0;
}

const vm_interval* mmu_partition::lookup(vaddr_t addr) const
{
    if (root_ == nullptr || !va_canonical(addr)) return nullptr;
    vm_interval probe = {};
    probe.vpn    = addr >> 12;                 // 页探针：vbase() 会把低 12 位抹平
    probe.npages = 1;
    return ledger_.find(probe);                // 含 guard/圈地条目（access 全零）
}

uint64_t mmu_partition::export_ledger(vm_interval* out, uint64_t cap) const
{
    // 中序 == VA 升序（台账两两不重叠 ⇒ 比较器是全序）。
    // 不排序、不压缩、不合并：跨世界重建必须逐条还原（guard 洞也要原样出现）。
    uint64_t n = 0;
    for (auto it = ledger_.cbegin(); it != ledger_.cend(); ++it) {
        if (out != nullptr && n < cap) out[n] = *it;
        ++n;
    }
    return n;
}

loc_code_t mmu_partition::set_arena(vaddr_t base, vaddr_t limit)
{
    if (root_ == nullptr) return SRC_LOC();
    if (!va_canonical(base) || (base & (PAGE_BYTES - 1)) != 0) return SRC_LOC();
    if ((limit & (PAGE_BYTES - 1)) != 0) return SRC_LOC();
    uint64_t hi48 = 0;
    if (!va_limit_to48(limit, &hi48)) return SRC_LOC();
    const uint64_t lo48 = va_to48(base);
    if (lo48 >= hi48) return SRC_LOC();

    // 锚点判定（base 与 limit-1 都要在锚点内）。
    // 这里刻意不复用 range_in_slots：limit 是 exclusive 上界，允许正好等于锚点
    // 上界 2^48；而 range_in_slots 把 end48 == 2^48 判非法，是因为【区间】端点
    // 那种情况下 raw 会绕回 0（vm_interval::to_pages_info 会算出空结果）——
    // exclusive 上界没有这个问题。
    const uint64_t anchor_lo = (uint64_t)slot_lo_ << 39;
    const uint64_t anchor_hi = (uint64_t)(slot_hi_ + 1) << 39;
    if (lo48 < anchor_lo || hi48 > anchor_hi) return SRC_LOC();

    arena_base_  = base;
    arena_limit_ = limit;
    return 0;
}

void mmu_partition::seal()
{
    sealed_ = true;                            // 封印后 map/adopt/reserve/unmap/vba 全拒
}

// ============================================================================
// mmu_map_foreign_identity_4k — 直落外来槽的恒等 4K 叶子（不进台账）
// ============================================================================
// 用途：kernel_tmp_table 的低半槽 [0..63] 不属于任何 partition（P2=64..255，
// P3=256..511），但 panic 蹦床必须在那里有一条 va==pa 的可执行映射（E4 起跳）。
// 语义刻意不经过 mmu_partition：
//   · 只写 PML4/PDPT/PD/PT，缺级自动新建（kernel_pgtable 记账）；
//   · 不登记台账——该槽由调用方标 foreign，任何 partition 都不会来查它；
//   · 目标叶子必须原本不存在（leaf_place 的既有前置条件），重复调用 = 失败，
//     不做事后修补（panic 铺路只允许一次成型）。
loc_code_t mmu_map_foreign_identity_4k(phyaddr_t pml4_pa, phyaddr_t pa,
                                       const pgaccess& acc,
                                       const mmu_platform* plat)
{
    if (pml4_pa == 0) return SRC_LOC();
    if ((pa & (PAGE_BYTES - 1)) != 0) return SRC_LOC();
    const mmu_platform* p = plat_or_current(plat);
    if (p == nullptr) return SRC_LOC();
    return leaf_place(p, pml4_pa, (vaddr_t)pa, pa, PAGE_BYTES, acc);
}

// ============================================================================
// mmu_walk — VA 逐级走到叶子（跨世界验收原语）
// ============================================================================
// 与 range_walk_leaves（区间批量）互补：这里回答单个 VA「译到哪个 PA、叶子
// 多大、权限/缓存是什么」。panic.elf 重建 partition 后用它逐段对账
// （台账条目 vs 页表真值），init/kernel 也能拿它做自检。
// 大页返回时把 VA 的页内偏移折进 PA，调用方不需要自己处理粒度。
bool mmu_walk(phyaddr_t pml4_pa, vaddr_t va, phyaddr_t* pa_out,
              pgaccess* acc_out, uint64_t* page_size_out,
              const mmu_platform* plat)
{
    if (pml4_pa == 0 || !va_canonical(va)) return false;
    const mmu_platform* p = plat_or_current(plat);
    if (p == nullptr) return false;

    PageTableEntryUnion* const pml4 = pt_at(p, pml4_pa);
    if (pml4 == nullptr) return false;
    const uint64_t lo48 = va_to48(va);
    const PageTableEntryUnion& pml4e = pml4[(uint32_t)((lo48 >> 39) & 0x1FF)];
    if (!pml4e.pml4.present) return false;

    PageTableEntryUnion* const pdpt = pt_at(p, pml4e.pml4.pdpte_addr << 12);
    if (pdpt == nullptr) return false;
    const PageTableEntryUnion& pdpte = pdpt[(uint32_t)((lo48 >> 30) & 0x1FF)];
    if (!pdpte.pdpte.present) return false;

    pgaccess acc = {};
    phyaddr_t pa = 0;
    uint64_t psize = 0;

    if (pdpte.pdpte.large) {
        pa = ((phyaddr_t)pdpte.pdpte1GB._1GB_Addr << 30) | (lo48 & (PM1GB - 1));
        psize = PM1GB;
        acc.is_kernel     = !pdpte.pdpte1GB.KERNELbit;
        acc.is_writeable  = pdpte.pdpte1GB.RWbit;
        acc.is_readable   = 1;
        acc.is_executable = !pdpte.pdpte1GB.EXECUTE_DENY;
        acc.is_global     = pdpte.pdpte1GB.global;
        // 缓存策略不由 walk 反推（PAT/PCD/PWT 三位要对着 IA32_PAT 查表），
        // 这里填 UC 只是"未采样"的占位；需要缓存属性的调用方看 PCD/PWT 原值。
        acc.cache_strategy = UC;
    } else {
        PageTableEntryUnion* const pd = pt_at(p, pdpte.pdpte.PD_addr << 12);
        if (pd == nullptr) return false;
        const PageTableEntryUnion& pde = pd[(uint32_t)((lo48 >> 21) & 0x1FF)];
        if (!pde.pde.present) return false;
        if (pde.pde2MB.large) {
            pa = ((phyaddr_t)pde.pde2MB._2mb_Addr << 21) | (lo48 & (PM2MB - 1));
            psize = PM2MB;
            acc.is_kernel     = !pde.pde2MB.KERNELbit;
            acc.is_writeable  = pde.pde2MB.RWbit;
            acc.is_readable   = 1;
            acc.is_executable = !pde.pde2MB.EXECUTE_DENY;
            acc.is_global     = pde.pde2MB.global;
            acc.cache_strategy = UC;
        } else {
            PageTableEntryUnion* const pt = pt_at(p, pde.pde.pt_addr << 12);
            if (pt == nullptr) return false;
            const PageTableEntryUnion& pte = pt[(uint32_t)((lo48 >> 12) & 0x1FF)];
            if (!pte.pte.present) return false;
            pa = ((phyaddr_t)pte.pte.page_addr << 12) | (lo48 & (PAGE_BYTES - 1));
            psize = PAGE_BYTES;
            acc.is_kernel     = !pte.pte.KERNELbit;
            acc.is_writeable  = pte.pte.RWbit;
            acc.is_readable   = 1;
            acc.is_executable = !pte.pte.EXECUTE_DENY;
            acc.is_global     = pte.pte.global;
            acc.cache_strategy = UC;
        }
    }

    if (pa_out != nullptr) *pa_out = pa;
    if (acc_out != nullptr) *acc_out = acc;
    if (page_size_out != nullptr) *page_size_out = psize;
    return true;
}
