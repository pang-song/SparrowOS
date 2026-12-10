#pragma once

// ============================================================================
// kernel_mmu.h — init.elf 侧页表管理（mmu_root / mmu_partition 新框架）
//
// 新框架：mmu_root / mmu_partition（三模板四实例）
//   设计依据：Docs/init_init/init_v4_mmu_root_partition_draft.md
//     · 3 roots：init_tmp_table(adopt) / kernel_tmp_table(create) /
//                panic_table(create)
//     · 4 partitions：init / init.clone / kernel / panic
//     · 1MB 高半单例只属于 kernel.elf；本文件不建模它。
// legacy kernel_mmu / kmmu_entry_t / vinterval 已随 E2 换表改造退场
//（历史见 git log，实现见 git show HEAD~ 之前的 src/init/kernel_mmu.cpp）。
//
// 约定：
//   · 错误：loc_code_t（0 = 成功；失败 = SRC_LOC()）；
//     构造函数带 loc_code_t* rc 出参，失败后对象为空壳，调用方不得使用。
//   · 文档冻结：Docs/init_init/init_v4_mmu_root_partition_draft.md 已冻结，
//     本头文件继续迭代；与 draft 冲突处**以头文件为准**，代码落地后统一回写。
//   · 页表页一律经 mmu_platform::pa_to_va 访问：init 世界由 loader 以非恒等
//     窗口交付（基址 = arg1），panic 世界的窗基址由 bbs 交接；PA 不可当指针
//     直接解引用。分配器/窗口全部收在平台回调里（见下方 mmu_platform）。
//   · 实现（src/init/kernel_mmu.cpp）平台中立，被 init.elf 与 panic.elf
//     各编一份；kernel.elf 侧仍用 KspacePageTable / AddressSpace，不 include。
//   · 生命周期：init 侧 root/partition 是构造期工具，放在 init_main 栈上
//     （节点走 init 堆），4.5-0 自裁后不得再解引用任何对象；panic 侧是
//     静态存储 + placement new（无全局构造），寿命 = 整机。
// ============================================================================

#include <stdint.h>
#include "abi/src_loc.h"
#include "memory/memory_base.h"
#include "lib/Ktemplats.h"

// ────────────────────────────────────────────────────────────
// 1. 新框架 — 全局窗口 + 三模板配方
// ────────────────────────────────────────────────────────────

// 运行期物理访问窗口：全局变量，不再按 world 配置。
//   init 世界自始至终 = arg1（loader 的 init_main_window vbase），**不改写**：
//   E2 是能力保留换表（P2 = P1 全量深拷贝，含窗口），init 窗口在 E2 之后依然
//   有效，`g_phy_window_vbase` 一次写定、终身不变。
//   ⚠ kernel 的物理窗口是另一份全局（kernel 自己的 main_window_vbase，P3 高半
//     的 Kspace_phyaddr_access_window）；init 不得改用它，它也不进本文件。
// 定义在 init 侧实现文件（M1 落地）。
extern vaddr_t g_phy_window_vbase;

// init 世界的 PHYACC_VA：PA → 窗口 VA。
// 与 kernel 侧 memory/main_phyaddr_access_window.h 的同名宏语义一致，但绑定
// init 自己的全局 g_phy_window_vbase；本头现在也被 panic.elf include。
// ⚠ 本宏**不属于** mmu_root / mmu_partition 的平台契约：两个类内部做物理页
//   访问一律走 mmu_platform::pa_to_va 回调，所以 panic.elf 复用本头时既不需要
//   g_phy_window_vbase，也不需要这条宏（它自己的窗基址是 g_pa_window_vbase）。
#define PHYACC_VA(addr) (g_phy_window_vbase + (uint64_t)(addr))

// ────────────────────────────────────────────────────────────
// 平台回调 —— mmu_root / mmu_partition 的平台中立边界
// ────────────────────────────────────────────────────────────
// 为什么要有它：同一套 mmu_root / mmu_partition 要被两个世界复用：
//   · init.elf  —— 页表页来自 page_allocator_v2，物理窗口 = g_phy_window_vbase；
//   · panic.elf —— 页表页来自 panic_pmem（mark=kernel_pgtable），
//                  物理窗口 = bbs->panic_img_paddr_access_window.vbase()；
// 把「分配/归还/PA→可写视角」三件事抽成回调后，两个类不再知道任何
// 分配器符号或窗口全局，源码可以原样编进两个二进制。
//
// 契约：
//   · alloc_page  —— 分配 **1 页 4K** 作页表页，返回物理基址；失败返回 0。
//                     记账（kernel_pgtable / panic 页状态）由平台实现负责。
//                     内容未定义，core 拿到后会自行清零整页。
//   · free_page   —— 归还页表页。平台可以选择"只翻账本"或"永不回收"。
//                     允许为 nullptr（= 永不回收，panic 世界即如此）。
//   · pa_to_va    —— 把任意页表页 PA 映射成可读写指针；必须覆盖平台
//                     alloc_page 返回的全部地址。core 只经它访问页表页。
//   · 对象生命周期：platform 必须比所有 root / partition 活得久
//     （实现上都是 static const 的编译期常量）。
struct mmu_platform {
    void*     ctx;
    phyaddr_t (*alloc_page)(void* ctx);
    void      (*free_page)(void* ctx, phyaddr_t pa);
    void*     (*pa_to_va)(void* ctx, phyaddr_t pa);
};

// 当前二进制的默认平台：init.elf / panic.elf 各自在平台适配文件里实现，
// 每个二进制只链接其中一个（init: src/init/kernel_mmu_platform_init.cpp，
// panic: src/panic/panic_mmu.cpp）。没有全局构造，静态常量就地初始化。
const mmu_platform* mmu_platform_current();

// ── 三个 root 模板（调用侧组合；root/partition 都是“构造即实例”）──
// T1 init_tmp_table:
//   mmu_root r(cr3, &rc);                        // pml4_pa != 0 → adopt
//   r.mark_foreign(0, 63);                      // loader 蹦床
//   r.mark_foreign(256, 511);                   // 高半必须空，防误 claim
//   mmu_partition P1(&r, 64, 255, &rc);
//   P1.set_arena(align_up(image_end, 2M), 128T);
//
// T2 kernel_tmp_table:
//   mmu_root r(0, &rc);                           // pml4_pa == 0 → 新建
//   mmu_partition P2(*P1, &r, &rc);           // 全量 clone，同名锚点区间
//   mmu_partition P3(&r, 256, 511, &rc);
//   // phase 3a: P3.set_arena(kernel_vaddr_top, 0x1_0000_0000_0000)
//
// T3 panic_table:
//   mmu_root r(0, &rc);
//   r.mark_foreign(256, 511);                   // 高半留空
//   mmu_partition P4(&r, panic_slot_lo, panic_slot_hi, &rc);
//
// 四个 partition 实例：
//   P1 init_partition       : init_tmp 的 [64..255]（adopt_entry + reserve）
//   P2 init_partition.clone : kernel_tmp 的 [64..255]（全量 clone）
//   P3 kernel_partition     : kernel_tmp 的 [256..511]（map 资产/窗口）
//   P4 panic_partition      : panic 的低半（预铺 image/stub/stack/恒等窗）
//
// ── root 实例表（2026-10-27 拍板：不搞查找系统，就三个指针）──
// root 全系统只有这三张，init.elf 用三个静态指针持有即可：
//     extern mmu_root* g_init_tmp_root;     // T1 adopt，E2 后 DFS 释放并置空
//     extern mmu_root* g_kernel_tmp_root;   // T2 create，E3 交给 kernel BFS
//     extern mmu_root* g_panic_root;        // T3 create，boot 预铺；未建 = nullptr
// 之所以可以这么朴素：没有任何“运行期新建 root”的路径（进程的 AddressSpace
// 归 kernel 侧管，不进本文件）。指针只在 4.5-0 自裁前取，自裁后不得再解引用。
//
// ────────────────────────────────────────────────────────────
// 2. mmu_root — PML4 根 + 槽位
// ────────────────────────────────────────────────────────────

constexpr uint16_t MMU_PML4_SLOT_COUNT = 512;

enum class slot_state : uint8_t {
    free          = 0,
    private_owned = 1,   // 由某个 partition 私有
    foreign       = 2,   // loader 蹦床等：不可分配、不可回收
};

/**
 * mmu_root 的职责边界：
 *   · **构造即根表实例**：pml4_pa == 0 → 分配并清零一张新 PML4 页；
 *     pml4_pa != 0 → adopt loader 现成根（不清零、不接管页的生命周期）。
 *   · 页表页（含 panic 表）一律记 kernel_pgtable——内存里都是页表，
 *     kernel.elf 的 BFS 也不会随意乱动页表页，不需要按世界分流状态
 *     （world_kind 概念已废弃）。
 *   · 只持有 PML4 PA、512 槽位状态；没有别的数据结构。
 *   · 不持有 mmu_partition*；槽位按区间 claim / release，partition 析构归还。
 *   · 不回收页表页：回收只经 unmap / 账本，不经过 root；析构什么都不 free。
 *   · root 必须比所有 partition 活得久。
 *   · 页表页经 mmu_platform::pa_to_va 访问——v4 的 init 世界是非恒等窗口
 *     （基址 = arg1），PA 不可当指针直接解引用；panic 世界同理（窗基址由
 *     bbs 交接）。窗口/分配器细节全部收在平台回调里，本类平台中立。
 *
 * 槽位是 per-root 的：不同 root 可以出现相同 PML4 槽号。
 * init.elf 全程 PCID = 0，CR3 直接装 pml4_pa。
 */
class mmu_root {
public:
    mmu_root(const mmu_root&) = delete;
    mmu_root& operator=(const mmu_root&) = delete;
    ~mmu_root();

    /**
     * 构造入口（默认平台 = mmu_platform_current()）。rc 必须非空；
     * 失败时 *rc = SRC_LOC()。
     *   · pml4_pa == 0：经平台 alloc_page 取 1 页 4K 并清零。
     *   · pml4_pa != 0（adopt）：校验 PML4[256..511] 全空（F2），
     *     不清零、不接管页的生命周期。
     * 失败后对象为空壳（pml4_pa_ == 0），调用方检查 rc 后不得使用。
     */
    mmu_root(phyaddr_t pml4_pa, loc_code_t* rc);

    // 显式注入平台（跨世界重建 / 宿主测试用）。plat 必须非空。
    mmu_root(phyaddr_t pml4_pa, const mmu_platform* plat, loc_code_t* rc);

    phyaddr_t get_root() const { return pml4_pa_; }
    const mmu_platform* platform() const { return platform_; }

    // ── 槽位（区间即所有权，没有 owner token）──
    // 把 [s,e] 标为 foreign：仅当当前全 free；adopt 后用于 [0..63] 与高半
    loc_code_t mark_foreign(uint16_t s, uint16_t e);
    // 把 [s,e] 收为 private_owned：仅当当前全 free；冲突返回 SRC_LOC()
    loc_code_t claim_slots(uint16_t s, uint16_t e);
    // 归还 [s,e]（partition 析构传自己的锚点区间）；幂等
    loc_code_t release_slots(uint16_t s, uint16_t e);
    // idx 必须 <512；越界返回 free（仅调试 / 断言用）
    slot_state slot_state_at(uint16_t idx) const;

    // ── CR3 ──
    // 只比较物理基址：屏蔽 bit63 no-flush；PCID 恒 0，仍防御性屏蔽低 12 位
    bool is_using_this_cpu() const;
    // 前置条件：调用点（切换指令 / 栈 / 下一条指令）在目标根里可译。
    loc_code_t load_on_this_cpu() const;

private:
    phyaddr_t  pml4_pa_ = 0;
    const mmu_platform* platform_ = nullptr;        // 分配/窗口的唯一出口
    slot_state slots_[MMU_PML4_SLOT_COUNT] = {};   // 0 == free
};

// ────────────────────────────────────────────────────────────
// 3. mmu_partition — 根内一段私有 PML4 槽 + 台账 + VA 分配
// ────────────────────────────────────────────────────────────

// 台账 = vm_interval 红黑树；比较函数复用 kernel 侧 kspace_vm_table 的
// VM_desc_cmp 约定（[start,end) 重叠即同键 → insert 自动拒绝重叠）。
// 这里是 vm_interval 的重载（定义在 kernel_mmu.cpp，M1 落地），
// 与 AddresSpace.h 的 kernel_vm_desc 版本同名同语义。
int VM_desc_cmp(const vm_interval& a, const vm_interval& b);

// 组合用法（kspace_vm_table 是私有继承 RBTree，这里只持一个成员）
using ledger_t = Ktemplats::RBTree<vm_interval, VM_desc_cmp>;

/**
 * mmu_partition 的职责边界：
 *   · **构造即占位**：claim root 的 [slot_lo..slot_hi] 私有槽；arena 默认
 *     = 锚点完整 VA 区间，调用方 set_arena() 收窄；
 *   · 台账是**组合**的 vm_interval 红黑树（VM_desc_cmp 约定），没有包装
 *     结构、没有 role/过滤器；
 *   · 只拥有锚点以下的私有页表页；v1 没有 shared PDPT view；
 *   · 不拥有 root；root 必须比 partition 活得久；
 *   · 析构 = 按锚点区间归还槽位 + 清台账；不 free 页表页。
 *     页表页的回收：unmap 显式回收；跨世界交给 kernel BFS；panic 永不回收。
 *   · 构造失败（rc 非 0）时锚点保持无效哨兵，析构不会误归还别人的槽。
 *
 * v1 约束：
 *   · 只支持 PGLV4；
 *   · 页表页经 mmu_platform（root 持有）访问；平台由 mmu_root 构造时定格；
 *   · unmap 只接受“台账区间起点、整段解除”；
 *   · 锚点必须是私有 PML4 槽区间，不跨共享 PDPT。
 */
class mmu_partition {
public:
    mmu_partition(const mmu_partition&) = delete;
    mmu_partition& operator=(const mmu_partition&) = delete;
    ~mmu_partition();

    /**
     * 新建私有分区：claim root 的 [slot_lo..slot_hi]。
     * rc 必须非空；失败时对象为空壳，调用方不得使用。
     */
    mmu_partition(mmu_root* root, uint16_t slot_lo, uint16_t slot_hi,
                  loc_code_t* rc);

    /**
     * 深拷贝构造：只有 init_partition 一个克隆场景，不搞过度设计的过滤。
     *   · 在 dst root 的**同名锚点区间**（src.slot_lo..slot_hi）上重铺；
     *   · 台账全量复制：真实映射逐条重铺页表（数据页共享，PTE 指向源的
     *     同一批物理页）；圈地条目（access 全零）原样登记；
     *   · 逐条目 map，绝不合并相邻条目（guard 洞必须保持 not-present）；
     *   · 失败回滚：已建页表页 + 台账 + 目标槽位全部释放。
     * rc 必须非空。
     */
    mmu_partition(const mmu_partition& src, mmu_root* dst, loc_code_t* rc);

    // ── 映射 ──
    // access 五位全零 = 圈地/不映射【契约语义】：map() 直接按圈地登记（只入
    // 台账、不建页表、返回 0），不报错——但纯圈地调用仍【应该】走 reserve()，
    // 本条分支只是契约语义的兜底（深拷贝路径另有专门分支，见拷贝构造）。
    // 真实映射：range 必须完整落在锚点 VA 区间内，可跨多个 PML4 槽
    //（实现按槽循环）；重叠、越界、非法 access 返回
    // SRC_LOC()。失败必须回收本次新建的页表页。
    // 新建页表页一律记 kernel_pgtable（含 panic 表，无按世界分流）。
    loc_code_t map(const vm_interval& entry);

    // T1 专用：登记 loader 已建好的映射；**不建页表、不分配**。
    // 只做锚点/重叠校验；debug 下可 walk 验证 VA→PA 与 entry 一致。
    // P1 的 image/window 走这里，不能用 map（那会重铺 loader 的表）。
    loc_code_t adopt_entry(const vm_interval& entry);

    // 只登记 VA（guard / 圈地），不建页表；size 必须 4K 对齐且非零。
    // 台账里以 access 全零的 vm_interval 入树——圈地/真实映射无需额外字段区分。
    loc_code_t reserve(vaddr_t base, uint64_t size);

    /**
     * 在分区 arena 内分配 VA 并映射。
     *   · req.vpn 必须为 0（哨兵），req.ppn/npages/access 必须有效；
     *   · 从 arena_base 起按台账做 gap search（跳过已映射/圈地区间），
     *     选 VA 时按 pbase 的 1GB/2MB 同余尽量对齐，以允许大页；
     *   · 成功时 *vbase_out = 选中的 VA，台账已入树；
     *   · vbase_out 必须非空。
     */
    loc_code_t vbase_alloc_map(const vm_interval& req, vaddr_t* vbase_out);

    // v1：base 必须等于台账区间的起点；整段解除。
    // 回收空 PT/PD（私有锚点也可回收 PDPT）；TLB 失效见 kernel_mmu.cpp。
    loc_code_t unmap(vaddr_t base);

    // ── 查询 ──
    // 返回包含 addr 的台账条目；无则 nullptr（含 guard 圈地）。
    // 返回指针在下次修改台账前有效。
    const vm_interval* lookup(vaddr_t addr) const;

    // 导出台账（VA 升序），用于跨世界重建：
    //   · out == nullptr 或 cap == 0 → 只返回总条数（容量探测）；
    //   · 否则最多写 cap 条，返回**总条数**（> cap 表示截断，调用方自行报错）。
    // panic.elf 用它在 init 建好的同一份台账上原样 adopt（不重铺页表）。
    uint64_t export_ledger(vm_interval* out, uint64_t cap) const;

    mmu_root* root() const { return root_; }
    uint16_t slot_lo() const { return slot_lo_; }
    uint16_t slot_hi() const { return slot_hi_; }   // 闭区间
    vaddr_t arena_base() const { return arena_base_; }
    vaddr_t arena_limit() const { return arena_limit_; }   // exclusive

    // arena 必须落在锚点 VA 区间内；base < limit；4K 对齐。
    //   P1→image_end..128T；P3→kernel_vaddr_top..2^48。
    loc_code_t set_arena(vaddr_t base, vaddr_t limit);

    // 封印后拒绝 map/adopt_entry/reserve/unmap/vbase_alloc_map。
    //   P1: E2 后；P2: E2 后；P3: E3 交接后；P4: 预铺完成后。
    void seal();
    bool sealed() const { return sealed_; }

    // PML4 槽号 → 锚点 VA 基址（处理高半 canonical 符号扩展）
    static vaddr_t pml4_idx_to_vbase(uint16_t idx) {
        vaddr_t v = static_cast<vaddr_t>(idx) << 39;
        if (idx >= 256) v |= 0xFFFF000000000000ULL;
        return v;
    }

private:
    // 仅构造失败回滚：逐条 unmap 已入账条目（会回收空 PT/PD）
    void rollback_mappings();

    mmu_root*  root_ = nullptr;
    uint16_t   slot_lo_ = MMU_PML4_SLOT_COUNT;   // 无效哨兵：构造失败 ⇒ 析构不归还
    uint16_t   slot_hi_ = 0;
    ledger_t   ledger_{};
    vaddr_t    arena_base_ = 0;
    vaddr_t    arena_limit_ = 0;
    bool       sealed_ = false;
};

// ────────────────────────────────────────────────────────────
// 外来槽恒等 4K 映射（panic 蹦床专用）
// ────────────────────────────────────────────────────────────
// kernel_tmp_table 的低半槽 [0..63] 不属于任何 partition，但 panic 蹦床必须
// 在那里有一条 va==pa 的 RX 映射（E4 起跳）。本函数只落叶子、不进台账；
// 目标叶子必须原本不存在（重复调用 = 失败）。调用方负责把该槽标 foreign。
// plat 只用于"缺级建页表页"；传 nullptr = mmu_platform_current()。
loc_code_t mmu_map_foreign_identity_4k(phyaddr_t pml4_pa, phyaddr_t pa,
                                       const pgaccess& acc,
                                       const mmu_platform* plat = nullptr);

// ────────────────────────────────────────────────────────────
// mmu_walk — VA 逐级走到叶子（跨世界验收原语）
// ────────────────────────────────────────────────────────────
// 语义：1GB / 2MB / 4KB 叶子都返回；*pa_out 是该叶子覆盖的 4K 页的物理基址
// （大页按 VA 的页内偏移折算），*page_size_out 给叶子粒度（可选）。
// 返回 false = 参数非法或任一级 not-present（不含"PA==0 的合法映射"歧义：
// 是否命中只看返回值，不看 pa）。
// 只读、不改页表；不占台账；平台无关（PA→指针仍走 plat）。
bool mmu_walk(phyaddr_t pml4_pa, vaddr_t va, phyaddr_t* pa_out,
              pgaccess* acc_out = nullptr, uint64_t* page_size_out = nullptr,
              const mmu_platform* plat = nullptr);
