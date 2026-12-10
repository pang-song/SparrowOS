# init v4 — mmu_root / mmu_partition：三模板四实例（draft）

> 状态：**draft / 待设计方审核**。本文是当前设计结论的记录，不是契约；
> 只有过编译 + 测试 + 冷却后才升 `_spec.md`。所有条目以设计方最终拍板为准。
>
> 最后更新：2026-10-27（本轮：P2 改为 P1 的**全量深拷贝**（image + reserved +
> window + MMIO/arena），E2 因此是能力保留换表、`g_phy_window_vbase` 全程 =
> arg1 不切换；`init_image_pbase` / `init_pgt_pool` 字段方案作废 —— 破坏性
> 分段加载下映像 PA 只从 `vmintervals` 台账取（固定 6 条、严格名字匹配），
> 页表页改由“全部 loader 内存 = EfiBootServicesData + init 清洗后 DFS 从
> CR3 登记 + E2 换表后立即 DFS 旧根释放”这条闭环管；dram_top 补为 v2 头字段
> （loader 实测 + init 复核不变量）。
> 历史：2026-10-26（`panic_table` 高半留空 + 低半恒等蹦床；早期 5 实例模型
> 中的 `kernel_partition.view` 删除，收敛为 4 实例；`world_cfg` 抛弃
> `pgt_window` 概念——bootloader 目前是恒等映射加载，页表页直接按物理地址
> 访问；`phy_window_vbase` 降级为全局变量 `g_phy_window_vbase`）。
>
> 本文的“**三模板**”指三种 `mmu_root` 构造模板（adopt / create-kernel-tmp /
> create-panic）；“**四实例**”指四个 `mmu_partition` 实例（P1–P4）。
> 3 个 root 实例 + 4 个 partition 实例，对应 `Docs/abi/page_table_switch.drawio`
> 的 E1–E5。
>
> 输入：
> - `Docs/abi/page_table_switch.drawio`（顶层语义）
> - `Docs/init_init/init_v4_init_tmp_table.md`（窗口 / arg0 / arg1 / 高半单例）
> - `Docs/init_init/init_v4_init_tmp_table_decisions.md`（D0–D13）
> - `Docs/Panic/panic_postmortem_arch_draft.md` §2（原 `panic_elf_draft.md` 的 D4 / D8 / §4.2，该文已删除）
> - `src/include/init/kernel_mmu.h`（新类形状）
> - 老代码：`src/init/kernel_mmu.cpp`、`phase_3a.cpp`、`phase_3b.cpp`、
>   `init_init.cpp`、`src/memory/arch/x86_64/KspacMapMgr_pagediretct_operate.cpp`

---

## 〇、一句话结论

1. **3 个 root**：`init_tmp_table`（adopt loader CR3）、`kernel_tmp_table`（新建）、
   `panic_table`（新建）。
2. **4 个 partition**：P1 `init_partition`、P2 `init_partition.clone`、
   P3 `kernel_partition`、P4 `panic_partition`。
3. 原第 5 个 `kernel_partition.view`（panic 高半挂 kernel PDPT）**删除**：
   `panic_table` 高半留空，用**低半恒等蹦床**跳过去；panic.elf 起来后
   可选地 graft kernel 世界。详见 §六。
4. `kernel_tmp_table` 的高半是 **P3 私有** `PML4[256..511]`（init 用
   `page_allocator_v2` 按需建 PDPT/PD/PT），**不是** kernel 的 1MB 单例。
   E3 由 kernel.elf 自建自己的 root + 单例，并按资产重铺。
5. **1MB 高半单例只活在 kernel.elf 内部**（当前为 `.bss` 的
   `kspace_up_half[256*512]`）。init / panic 不参与它的布局、物理连续分配、
   挂载规则和生命周期；它是 kernel 自己的共享内核页表优化，不是跨映像 ABI。
6. 跨映像契约缩成：**assets + entry/stub + panic image + 一页 trampoline +
   可选 `kernel_world_handle`**。没有“256 页 PDPT”的强制依赖。

---

## 一、决策清单

| # | 决策 | 状态 |
|---|------|------|
| 1 | `mmu_root` 与 `mmu_partition` 解耦：root 管 PML4 + 槽位 + 世界配置；partition 管锚点 + 台账 + VA 分配 | **已定** |
| 2 | 槽位占用是 **per-root**：不同 root 可以出现相同 PML4 槽号（P1 与 P4 互不影响） | **已定** |
| 3 | 3 个 root：`init_tmp_table` / `kernel_tmp_table` / `panic_table` | **已定** |
| 4 | 4 个 partition：P1 / P2 / P3 / P4；第 5 个 `kernel_partition.view` 删除 | **已定** |
| 5 | `kernel_tmp_table` 高半 = P3 **私有** `PML4[256..511]`，不挂 kernel 单例 | **已定（按“单例不泄露”原则；若改为挂单例，见 §一 注）** |
| 6 | `panic_table` 高半**留空**（D8 v1 fail-closed），低半恒等蹦床跳转 | **已定** |
| 7 | panic.elf 运行时**可选** graft kernel 高半 PDPT（信任决策在 panic.elf） | **建议（v1.1 可选项）** |
| 8 | 1MB 单例留在 kernel.elf 内部；`decisions.md` C1/D5 的“init 产 1MB 资产、kernel 收养”**v1 不采用** | **建议** |
| 9 | **抛弃 `pgt_window` 概念**：当前 bootloader 恒等映射加载，页表页直接按物理地址访问（`mmu_root` 的坐标就是一个 `pml4_pa`）；未来改映射加载时窗口抽象回到 `mmu_root` 参数。运行期物理窗口降级为**全局变量** `g_phy_window_vbase`（boot 期 = arg1，phase 3b = `phyaddr_window` 高半 VA），不再按 world 配置 | **已定（本轮设计方拍板）** |
| 10 | 页表页统一记 `page_state_t::kernel_pgtable`（`memory_base.h:15`），不再用 `kernel_pinned`；panic 世界例外记 `kernel_persisit`（panic 永不回收） | **建议** |
| 11 | 新代码错误约定：`loc_code_t` / `SRC_LOC()`；不在此刻编 KURD 枚举 | **建议（按工程纪律）** |
| 12 | v1 只支持 PGLV4；PGLV5 的 PML5 层不在本模型内 | **建议** |
| 13 | `unmap(vaddr_t)` v1 只接受“台账区间起点、整段解除”；部分解除单独立项 | **建议** |

> 若否决 #5（即 `kernel_tmp` 仍挂 kernel 单例），模型退化为“P3 = shared view”，
> 3 模板 / 4 实例数量不变，但 1MB 单例重新进入 init 的物理分配与生命周期，
> 也就是本文要消掉的那笔设计债。本文按 #5 写。

---

## 二、三个 root 模板

### 2.1 总表

| root | 模板 | PML4[0..63] | PML4[64..255] | PML4[256..511] | 备注 |
|------|------|-------------|---------------|----------------|------|
| `init_tmp_table` | T1 adopt | loader 蹦床（foreign） | P1 私有 | **必须空**（F2） | loader 已建；init 只登记/校验 |
| `kernel_tmp_table` | T2 create | free | P2 私有（clone） | P3 私有 | E2 目标；高半是 init 私有 |
| `panic_table` | T3 create | P4 私有（低半，范围待定） | ↑（P4 可跨槽） | **空**（D8 v1） | boot 预铺；可选运行时 graft |

> P4 的具体槽范围由 panic.elf 的链接布局决定（`panic_elf_draft.md`（已删除） §4.1 的
> 64TB 自身段 + 低半恒等窗仍有重叠 BUG 待裁决）。槽号是 per-root 的，
> 所以 P4 即使落在 [64..] 也不与 P1 冲突。

### 2.2 T1 `adopt`：`init_tmp_table`

```cpp
// 2026-10-27 修订：init_image_pbase 已废（破坏性分段加载，映像 PA 只从
// 账本的 ppn 来）；台账源 = loader 交付的 vmintervals（固定 6 条）。
mmu_root* T1_adopt_init_tmp(phyaddr_t cr3, vaddr_t arg1_window,
                            const bootinfo_vminterval_t* ivs, uint32_t iv_n,
                            loc_code_t* rc);
```

- `owns_pml4_ = false`：PML4 页与低半页表页都是 loader 的，init 不释放根页。
  （释放另有一条路径，见 §八：E2 换表后立即 DFS 旧根释放。）
- `world.kind = init`、`pcid = 0`；`g_phy_window_vbase = arg1_window`
  （运行期物理窗口是**全局变量**，boot 期 = loader 恒等窗，不是 root 字段；
  **E2 之后也不切换** —— P2 是全量深拷贝，init 窗口一直在）。
- 台账校验（fail-closed，任一不过即拒绝 adopt）：
  1. `iv_n == BOOTINFO_IV_COUNT`（6 条），名字严格匹配
     `BOOTINFO_IV_NAME_*`，缺/多/重名/名字对不上即 halt；
  2. `init_main_window` 条目：`ppn == 0`、`vpn<<12 == arg1_window`、
     `npages<<12 == dram_top 字段`、vbase 1GB 对齐且落在 `[32T,128T)`；
  3. 5 条 image 条目：`vpn<<12` 都在活动区、彼此不重叠、与窗口不重叠；
  4. walk 校验：6 条都要能在 CR3 树上找到对应叶映射；`PML4[256..511]` 必须全空。
- P1 的 arena 是 **partition 级**：`P1->set_arena(
  align_up(INIT_BASE + __init_image_size, 0x200000), 128T)`。
  （不是 root 级：同一个根里 P2 低半、P3 高半的 arena 不同。）
  arena 只是搜索范围，window 已映射区间必须被 gap search 跳过。
- 槽位：`[0..63]` 标 `foreign`（loader 蹦床，不可再分配，不在台账内）；
  `[64..255]` 交给 P1；`[256..511]` 必须为空，若 loader 留了任何高半
  项 → 拒绝 adopt；成功 adopt 后把 `[256..511]` 也标 `foreign`，
  防止后续误 claim。
- P1 台账条目由 `adopt_entry` 登记（image 5 条 + window 1 条，不建页表、
  不重铺）；MMIO 与 arena 是 init 之后自己 `map` 的，走普通 `map` 路径。

### 2.3 T2 `create`：`kernel_tmp_table`

```cpp
loc_code_t T2_create_kernel_tmp(mmu_partition* P1, mmu_root** out);
```

顺序：

1. `mmu_root::create()`：`page_allocator_v2::free_ram_explore(1,12)` 取 PML4 页，
   置 `kernel_pgtable`，清零；`owns_pml4_ = true`。
2. `world.kind = kernel_boot`、`pcid = 0`。页表页经窗口访问
   （`g_phy_window_vbase`，全程 = arg1，E2 之后也不切换——init 窗口被 P2 带走了）。
   P3 的 arena 在 phase 3a 算完 `kernel_vaddr_top` 后
   `P3->set_arena(kernel_vaddr_top, 0x1000000000000)`（高半上限 2^48）；
   之前不得 map 依赖 arena 的东西。
3. `P2 = P1->clone(root, deep, {全部 role})` —— **2026-10-27 修订：全量深拷贝**。
   映像 5 段、guard 洞（reserved）、恒等窗口、init 自映射的 MMIO 段全部带走；
   `access_bits / cache_strategy` 原样重铺（P1 叶子就是按这组位铺的，不是 RWX 再收紧）。
   这样 E2 是【能力保留】换表：init 的窗口 / MMIO / 映像在 E2 之后都还能用，
   `page_allocator_v2` 依赖的窗口照常可用。老的
   `filtered_deep {image=true, 其余 false}` 方案作废。
4. `P3 = create_private(root, 256, 511)`。
5. phase 3a/3b 把 kernel 资产 map 进 P3；**不挂 kernel 单例**。
   kernel 窗口（`Kspace_phyaddr_access_window`）也在 P3，只给 kernel 用。
6. 槽位：`[64..255]` 归 P2，`[256..511]` 归 P3；`[0..63]` free。
7. `seal()`：E2 换表后 P2 不得再 `map/unmap`；init 之后一切访问都落在
   已建好的 P1 拷贝范围内。

> T2 可以在 phase 3a 之前调用：它只建立 root / P2 / P3 的骨架；
> phase 3a 负责“预扫描 → 算 `kernel_vaddr_top` → 填 arena → map 四段”，
> phase 3b 负责资产与 `phyaddr_window`。

> 注意：P3 的 PDPT 页是 **4KB 按需分配**，不要求 1MB 连续。
> 一个用到的 `PML4E[256+i]` 对应一张新 PDPT 页；没有用到的槽不分配。

### 2.4 T3 `create`：`panic_table`

```cpp
loc_code_t T3_create_panic(phyaddr_t panic_img_pbase, vaddr_t panic_img_vbase,
                              phyaddr_t trampoline_pa, mmu_root** out);
```

- 新建 PML4 页；`world.kind = panic`、不使用 PCID；页表页按物理地址
  直接访问（bootloader 恒等映射）。panic 运行期物理视图 = 自己的低半
  恒等窗，**不走**全局 `g_phy_window_vbase`。
- `P4 = create_private(root, panic_slot_start, panic_slot_end)`。
- 预铺 panic image / stub / stack / 低半恒等窗；**全部预分配**，
  运行期禁止 `map/unmap`。
- 高半 `[256..511]` 保持空，并 `mark_foreign` 防后续 claim。不挂任何 PDPT。
- 可选：把 `kernel_world_handle` 写进 bootinfo（§六），但 **panic_table
  本身不依赖它**。

---

## 三、四个 partition 实例

| id | 名称 | root | 锚点（v1 只有私有 PML4） | 页表页来源 | 克隆关系 | 内容 |
|----|------|------|--------------------------|------------|----------|------|
| P1 | `init_partition` | `init_tmp` | 私有 `PML4[64..255]` | loader 建（D4 池） | 源 | image 五段 + window + arena 已映射项 |
| P2 | `init_partition.clone` | `kernel_tmp` | 私有 `PML4[64..255]` | init 新建 | P1 的**全量深拷贝** | image + reserved + window + init 自映射 MMIO/arena（2026-10-27 修订） |
| P3 | `kernel_partition` | `kernel_tmp` | 私有 `PML4[256..511]` | init 新建（按需 4KB PDPT） | 无（首次创建） | kernel 四段 + gs + hdstacks + gop + hpet + phyaddr_window |
| P4 | `panic_partition` | `panic` | 私有（panic 链接布局） | init 预铺 | 无（独立） | panic image/stub/stack + 低半恒等窗 |

### 3.1 P1 `init_partition`

- 覆盖活动区 `[32T,128T)` 的 `PML4[64..255]`。
- 台账条目按 **role** 分类：
  - `image`：`text/stack/rodata/data/bss` 五段（`init_v4.ld` 的 5 个 PT_LOAD），
    `inherit=true`；
  - `window`：`init_main_window` `[0,dram_top)` at `arg1`，`inherit=true`
    （2026-10-27 修订：P2 全量深拷贝，窗口带走，init 窗口在 E2 之后仍有效）；
  - `arena` / MMIO：init 自己在活动区里的映射（FB 按 WC、HPET 按 UC），
    `inherit=true`；
  - `reserved`：`.text` 与 `.stack` 之间、`.stack` 与 `.rodata` 之间的
    两个 4K guard 洞，显式圈地（不建页表），防止 arena 分配器把洞当空闲。
- P1 的台账由 **`adopt_entry` 填充**（来源 = loader 的 vmintervals 6 条），
  guard 用 `reserve`；**不调用 `map`**——`map` 会重铺 loader 的表。
  `map` 只用于 init 自己新增的 arena / MMIO 映射。
- image 五段的 `ppn` **直接取台账条目**（`init_image_pbase` 已废：破坏性分段
  加载下映像物理不连续，没有任何单一 pbase 可言；`init_v4.ld` 的 p_paddr
  也不再当加载地址）。
- P1 的 arena：`set_arena(align_up(image_end, 2MB), 128T)`；
  `alloc_hint` 从 arena_base 起。arena 是 **partition 级**，不是 root 级。
- arena 只是**搜索范围**，不是整段空闲：`init_main_window` 是其中一段
  已映射区间，`vbase_alloc_map` 必须做 gap search 跳过它，不能假设
  `[image_end,128T)` 全空。窗口的 VA 也必须避开 image 五段
  （`adopt_entry` 的重叠检测兜底）。
- P1 的页表页是 loader 建的；账本【不携带】页表池，init 在 basic_allocator
  清洗之后 DFS 从 CR3 出发，把根页 + 全部下级页表页登记成 `kernel_pgtable`
  （处理 PS 位；`PML4[256..511]` 非空即拒绝 adopt）。

### 3.2 P2 `init_partition.clone`

- **全量深拷贝**（2026-10-27 修订，取代旧的 `filtered_deep`）：把 P1 台账里
  的 **所有 role** 都复制过去 —— `image` + `reserved` + `window` +
  init 自映射的 MMIO / arena。因此 E2 是【能力保留】换表：init 的窗口、
  MMIO、映像在 E2 之后都还能用，`page_allocator_v2` 依赖的窗口照常可用。
- 权限用台账的 `access_bits / cache_strategy` **原样**（P1 叶子就按这组位铺；不存在“先 RWX 再收紧”这一步）。
- **逐条目 map，绝不合并相邻条目**：`init_v4.ld` 的栈上下各有一个 4K
  guard 洞；合并成大页会把 guard 铺上。
- 新页表页记 `kernel_pgtable`；叶数据页与 P1 共享（同一批 image / DRAM 物理页）。
- `alloc_hint` 可复制或置 0；P2 在 E2 之后 `seal()`，不得再 `map/unmap`。
- 克隆失败必须回滚：释放已建页表页 + `m_tree.clear()` + `release_slots`。
- 窗口条目深拷贝时建议保留 loader 的大页形态（1GB/2MB），否则 clone 要为
  `[0,dram_top)` 建一批 4K PT 页，代价不可控。

### 3.3 P3 `kernel_partition`

- 私有 `PML4[256..511]`；PDPT 页按需分配，**不要求 1MB 连续**。
- arena：`set_arena(kernel_vaddr_top, 0x1000000000000)`（高半上限 2^48）。
- 内容 = phase 3a 的四段 + phase 3b 的 `gs_complexes` / `hdstacks` /
  `gop_framebuffer` / `hpet_mmio` / `phyaddr_window`。
- 与 kernel 的 1MB 单例 **没有任何页表共享**；E3 由 kernel.elf 自建
  root + 单例，`assets_remap` 按资产重铺一遍。
- E3 之后 P3 的页表页由 kernel BFS 回收（旧根高半整棵可回收，见 §八）。
- P3 的 `phyaddr_window` 是 kernel/panic 运行期的物理窗口；E2 之后
  init 不再经它访问物理地址。

### 3.4 P4 `panic_partition`

- 私有低半；内容 = panic image + 入口 stub + 栈 + **自己的低半恒等窗**
  `[0, MAXPHYADDR]`（WB/UC 按 `panic_elf_draft.md`（已删除） §4.3）。
- 全部预铺；`build_mode = preallocate_only`，panic 运行期禁止分配。
- 页表页记 `kernel_persisit`（或专门的 panic 状态），**永不回收**。
- 高半留空；不做 `kernel_partition.view`。panic.elf 如需 kernel VAs，
  走 §六的可选 graft。

---

## 四、类骨架

> 以下是**形状建议**，不是最终 API；按 `CONSTITUTION.md`，
> 新功能先用 `loc_code_t` / `SRC_LOC()`，不在此刻编 KURD。

```cpp
// 权威定义见 src/include/init/kernel_mmu.h；以下只是形状摘要。

enum class world_kind : uint8_t { init, kernel_boot, panic };

struct world_cfg {                 // root 级；不含 arena、不含窗口
    world_kind kind;
    uint16_t   pcid;
};

// 运行期物理访问窗口 = 全局变量（boot 期 = arg1；
// phase 3b 收尾 = phyaddr_window 资产的高半 VA）
extern vaddr_t g_phy_window_vbase;

enum class slot_state : uint8_t { free, private_owned, foreign };
using owner_id = uint32_t;         // 0 = invalid

class mmu_root {
    phyaddr_t  pml4_pa_;           // 页表世界的唯一坐标（恒等映射）
    bool       owns_pml4_;
    world_cfg  cfg_;
    slot_state slots_[512];
    owner_id   owners_[512];
    owner_id   next_owner_id_;
public:
    static mmu_root* adopt(phyaddr_t, const world_cfg&, loc_code_t*);
    static mmu_root* create(const world_cfg&, loc_code_t*);
    loc_code_t mark_foreign(uint16_t, uint16_t);
    owner_id   alloc_owner_id();
    loc_code_t claim_slots(owner_id, uint16_t, uint16_t);
    loc_code_t release_slots(owner_id);
    bool       is_using_this_cpu() const;    // 屏蔽 PCID/no-flush
    loc_code_t load_on_this_cpu() const;
};

enum class mapping_role : uint8_t { image, arena, window, asset, panic, reserved };

struct ledger_entry { vm_interval interval; mapping_role role; };

int ledger_entry_cmp(const ledger_entry&, const ledger_entry&);
using ledger_t = Ktemplats::RBTree<ledger_entry, ledger_entry_cmp>;

struct clone_filter {              // 按 role 决定继承
    bool image = false, arena = false, window = false,
         asset = false, panic = false, reserved = false;
    constexpr bool allows(mapping_role) const;
    // P1→P2 固定全开（2026-10-27：全量深拷贝，见 §3.2 / §5）
    static constexpr clone_filter all() { return {true,true,true,true,true,true}; }
};

struct anchor_t { uint16_t start_pml4_idx, end_pml4_idx; };

class mmu_partition {
    mmu_root*  root_;
    anchor_t   anchor_;
    ledger_t   ledger_;
    vaddr_t    alloc_hint_;
    vaddr_t    arena_base_;      // arena 是 partition 级
    vaddr_t    arena_limit_;
    owner_id   owner_id_;
    bool       sealed_;
public:
    static mmu_partition* create_private(mmu_root*, uint16_t, uint16_t, loc_code_t*);
    static mmu_partition* clone(const mmu_partition*, mmu_root*,
                                const clone_filter&, loc_code_t*);
    loc_code_t map(const vm_interval&, mapping_role);
    loc_code_t adopt_entry(const vm_interval&, mapping_role);  // T1：不建页表
    loc_code_t reserve(vaddr_t, uint64_t,
                       mapping_role = mapping_role::reserved);
    loc_code_t vbase_alloc_map(const vm_interval&, mapping_role, vaddr_t*);
    loc_code_t unmap(vaddr_t);
    const ledger_entry* lookup(vaddr_t) const;
    loc_code_t set_arena(vaddr_t, vaddr_t);
    loc_code_t set_alloc_hint(vaddr_t);
    void       seal();
    static vaddr_t pml4_idx_to_vbase(uint16_t);
};
```

### 4.1 台账比较器

不要再用 `kmmu_entry_name_cmp`（`kernel_mmu.h:88` 的类型也不匹配）。
用“重叠即相等”的比较器，语义与 `AddresSpace.h:238` 的 `VM_desc_cmp` 一致：

```cpp
static int cmp_intervals(const vm_interval& a, const vm_interval& b) {
    vaddr_t as = a.vbase(), ae = as + a.byte_cnt();
    vaddr_t bs = b.vbase(), be = bs + b.byte_cnt();
    if (as >= be) return 1;
    if (ae <= bs) return -1;
    return 0;   // 重叠 → insert 自动拒绝
}

int ledger_entry_cmp(const ledger_entry& a, const ledger_entry& b) {
    return cmp_intervals(a.interval, b.interval);
}
```

`ledger_entry` 的比较只看 VA 区间，不看 `role/ppn/access`；因此同一 VA
区间不会因为权限不同而重复入树。

好处：`map` 的重叠检测、`unmap(vaddr)` 的包含查找（构造 1 页
`ledger_entry` probe，`find(probe)`）都免费得到。

### 4.2 实现注意

- `Ktemplats::RBTree` **没有析构函数**；`mmu_partition` 析构必须先
  `ledger_.clear()`。
- `RBTree` 可浅拷贝；`mmu_partition` 必须 `= delete` 拷贝构造/赋值。
- 页表页按**物理地址直接解引用**（bootloader 恒等映射加载，PA 即指针）；
  这是 D1“构造窗口”在恒等映射下的退化形态。**未来 loader 改映射加载时**，
  窗口抽象必须回到 `mmu_root` 的参数上，而不是塞进 `world_cfg`。
- 运行期物理窗口是全局 `g_phy_window_vbase`（boot 期 = arg1；
  phase 3b 收尾 = `phyaddr_window` 的高半 VA），不再按 world 配置。
- 页表页状态：`page_state_t::kernel_pgtable`（panic 世界 → `kernel_persisit`）。
- `unmap` 回收空 PT/PD：自下而上；私有锚点可以回收 PDPT 页；
- `unmap` 的 TLB 失效：`is_using` 比较要屏蔽 PCID；PCID 标签条目在
  “不 active”时仍可能存在，不能拿 `!is_using` 当省失效的依据。
- **root 不存 `mmu_partition*`**：只存 `slot → owner_id`。分区由
  `mmu_partition::create_private()` 自己 claim 槽位；析构走
  `root_->release_slots(owner_id_)`。不再有 `inner_occupyt` / `out_regeist`。
- **arena 是 partition 级**：`kernel_tmp` 根里 P2 低半、P3 高半的 arena
  不同，不能放 root。root 只保留 `kind/pcid`（+ PML4 PA、槽位表）。
- **`pml4_idx_to_vbase` 必须处理高半 canonical**：`idx >= 256` 时
  `VA = 0xFFFF000000000000 | (idx << 39)`；不能直接 `idx << 39`。
- **`vbase_alloc_map` 用 out 参数交 VA**：`req.vpn == 0` 是哨兵，
  成功时 `*vbase_out` 才是可用的 VA；不能只返回状态。
- **`adopt_entry` 与 `map` 分开**：P1 用 `adopt_entry` 只登记 loader
  已有的 image/window 映射（不建页表、不重铺）；`map` 才建页表。
- **页大小分解用 `vm_interval::to_pages_info()` / `vm_interval_to_pages_info()`**
  （5 项足够：1GB 中段 + 2MB 头尾 + 4K 头尾）；不要复用旧
  `kernel_mmu.cpp` 的 `split_vinterval_to_pages`——它的 5 项合并逻辑
  在超长区间上会把剩余量硬塞进最后一项，页大小可能不匹配。
- **全量 clone（2026-10-27 修订，无 filter）**：P1→P2 复制 P1 台账里的全部
  role（image / reserved / window / MMIO / arena）；`clone_filter` 只为将来
  的选择性克隆保留，P1→P2 这条路径固定全开。`reserved` 必须带上，否则
  guard 洞在 P2 台账里变成“可分配空洞”。
- **`seal()`**：P1/P2 在 E2 后、P3 在 E3 交接后、P4 在预铺完成后调用；
  封印后拒绝 `map/reserve/unmap/vbase_alloc_map`。
- **`~mmu_partition` 不 free 页表页**：只释放槽位 + 清台账；页表页由
  `unmap` / kernel BFS / panic 永不回收 三种策略各自负责。
- 旧 `kernel_mmu` 保留为 legacy（phase 3a/3b 仍在用），新代码不要再用；
  新类形状的权威定义见 `src/include/init/kernel_mmu.h`。

---

## 五、深拷贝语义（P1 → P2）

1. **范围**：**全量**（2026-10-27 修订）。P1→P2 复制 `image + reserved +
   window + init 自映射 MMIO/arena`，即 P1 台账里的全部 role。
   `clone_filter {image=true, 其余 false}` 的旧方案作废——它会让 init 在 E2
   之后丢掉窗口，反过来逼着 init 去借用 kernel 窗口（那才是真正的耦合债）。
2. **不合并**：逐条目 `map`，guard 洞保持 not-present。`init_v4.ld` 的
   `.text | 4K洞 | .stack | 4K洞 | .rodata` 是硬约束。
3. **数据页共享**：P2 的 PTE 指向 P1 的同一批 image 物理页；只新建
   页表页。4.5 自裁把 image 页翻 free 后，P2 的映射仍指向它们，但 init
   不再写这些页（`ring_log` 对象页已圈出）。
4. **页表状态**：新页表页 `kernel_pgtable`；P2 的页表页在 E3 后由 kernel
   BFS 回收。
5. **原子性**：先在未发布的 root 上建；成功后再 `claim_slots`；失败按
   相反顺序释放页表页、清台账、释放槽位。
6. **源静止**：克隆要求源 partition 不在并发修改；当前单 BSP 阶段天然
   满足，代码里仍要写前置条件。
7. **不克隆的东西**：P3/P4 不是任何人的 clone。P3 由 phase 3a/3b 首次
   创建；P4 由 panic builder 独立创建。原“kernel_partition 深拷贝一份”
   随 panic 高半留空一并删除。

---

## 六、panic 跳转：高半留空 + 低半恒等蹦床

### 6.1 跳转序列

```
kernel 当前根（kernel_table / 任意 AddressSpace）
  1. cli（关可屏蔽中断）；NMI/IST 的窗口见 §6.4
  2. RIP 先跳到低半恒等窗里的 trampoline 页
     —— 该页在 kernel 当前根和 panic 根里都映射到同一物理页
  3. trampoline:
         mov panic_cr3, %cr3
         jmp panic_entry_low      ; 下一条指令仍在同一低半页
  4. panic.elf 低半：自己的 .text/.rodata/.data/.bss + 自己的物理窗口
```

关键：**`mov cr3` 必须从“两张根都可译的低半页”执行**。这样切表后的
下一条指令不依赖 kernel 高半，也就不需要 `panic_table` 挂 kernel PDPT。
`panic_elf_draft.md`（已删除） §4.2 已经写了这条约束。

### 6.2 `panic_table` 的高半

- **留空**（D8 v1 fail-closed）。不挂 `PDPT_high_half`，不复制 PDPT。
- 好处：
  - panic 的“可信基底”不被 kernel 的页表实现绑住；
  - 1MB 单例不进入 panic 映像；
  - 与 `panic_elf_draft.md`（已删除） D4“自建 CR3，不继承 kernel 页表”一致。

### 6.3 可选 graft（panic.elf 的运行时决策）

**由 kernel.elf 单向发布**一个不透明句柄（写进固定的 panic handoff 槽；
init 不生产它，因为单例是 kernel 内部 `.bss`/FPA，只有 kernel 知道 PA）：

```cpp
struct kernel_world_handle {
    uint64_t  magic;
    uint32_t  version;
    phyaddr_t pdpt_pa;        // 1MB 连续，256 页
    uint16_t  pdpt_pages;     // 256
    vaddr_t   kernel_vaddr_base;  // 0xFFFF800000000000
    vaddr_t   kernel_vaddr_top;   // 已用高水位
};
```

- 句柄由 kernel 在 E3 之后（或单例就绪时）发布；早于 E3 的 panic
  看到的是空句柄 → fail-closed。
- init 只负责给 panic.elf 一个“句柄槽”的物理位置（如果连这个都不想给，
  panic.elf 也可以在固定物理页/自有元数据里找；但不要回到 1MB 单例）。

panic.elf 起来后自行决定：

- 不信任 → 不碰句柄，用低半物理窗口打捞，fail-closed；
- 信任 → 校验 `magic/version/PA 范围`，然后在自己的 root 里
  `PML4E[256..511] ← PDPT 页`（只挂载，不复制），再访问 kernel VAs。

这条 graft **不是 boot 期分区**，不产生新页表页，也不在本文的 4 个
partition 实例里。它是 panic.elf 的 policy 层。

### 6.4 蹦床的映射纪律

- trampoline 页必须是低半恒等（VA=PA），且在所有可能触发 panic 的
  当前根里可译：`kernel_table` + 任何 `AddressSpace` 的低半保留页。
- `mov cr3` 后到新栈加载前，不得 `push/call`。
- **NMI/IST 窗口**：切表后到加载 panic 自己的 TSS/IDT 之前，当前 IDT 的
  IST 仍指向 kernel 高半 `hdstacks`；而 `panic_table` 高半为空 → NMI 会用
  未映射的 IST 栈。必须二选一：
  a) `panic_table` 低半预铺 panic 自己的 IST 栈，并在蹦床里尽快切 TSS/IDT；
  b) 在蹦床里先屏蔽 NMI（平台相关，写进契约）。
  不能默认 kernel 的 IST 栈在 `panic_table` 可译。
- **当前根**：E5 的“当前 = kernel_table”只在 kernel 上下文成立；若 panic
  可能发生在任意 `AddressSpace`（用户态陷入后），蹦床页必须在所有进程根
  可译，或 panic 路径先切回 kernel 根。见 §十。
- `panic_table` 的 P4 必须有能覆盖 trampoline 的恒等映射；如果
  trampoline 落在 P4 的恒等窗内，天然满足。

---

## 七、drawio 覆盖与需要的文档改动

| 图元素 | 本模型 | 文档改动 |
|--------|--------|----------|
| `uefi_identical_table` | 不承载（loader 私有） | 无 |
| E1 | `T1 adopt` + P1 | 无 |
| `init_tmp_table` | root(adopt) + P1；高半空 | 无 |
| E2 | `T2 create` + P2 + P3 | 无 |
| `kernel_tmp_table` | root(new) + P2 + P3 私有高半 | 高半标签改为“init 私有（pgallocator 现建）”，**不挂单例** |
| E3 | kernel 自建 root + 自己的单例 + `assets_remap` | 明确 init 不参与 kernel 单例的生命周期 |
| `any AddressSpace` | 不承载 | 无 |
| `panic_table` | root(new) + P4；高半空 | 删除“高半挂 PDPT” |
| E4 | panic from `kernel_tmp` → `panic_table` | 不变；依赖低半蹦床 |
| E5 | panic from `kernel_table` → `panic_table` | 同上 |
| 预铺（48 → 46） | P4 + 低半蹦床；高半空 | 删除高半挂载 |
| 47 → 44 | **删除** | kernel_tmp 不再挂单例 |
| 47 → 46 | **删除** | panic 不再挂单例 |
| `kernel_high_half_single_pgtable_partion` | 只连 kernel.elf 内部的 AddressSpace | 节点保留，边收敛到 kernel 世界内部 |

> ✅ 2026-10-27 已落到 `Docs/abi/page_table_switch.drawio`：删掉
> `kernel_high_half_single_pgtable_partion → panic_table` 那条虚线；
> “boot 期预铺”金色框的高半一行改为「高半空（panic 不挂单例）」；
> `kernel_tmp_table` 框加注「低半 = P2 全量深拷贝 P1 / 高半 = P3 私有（不挂单例）」；
> 图例里「各根的 PML4E[256..511] 都指向它」改为「只被 kernel 稳态根挂载」；
> 并补了一条 E2 语义（全量深拷贝 + 换表后 DFS 释放 P1）。

---

## 八、所有权与回收时间线

| 产物 | 生产者 | E1 后 | E2 后 | E3 后 | 谁回收 |
|------|--------|-------|-------|-------|--------|
| `init_tmp` PML4 + 低半表 | loader | init adopt | 退役 | — | init 在 E2 换表后【立即】DFS 旧根，把它全部页表页（含根页）`pages_set(free)`（P2 是新页表页，旧表无引用；kernel BFS 从 kernel_tmp 出发，看不到这棵树，不靠它） |
| P1 台账 | init | init | 退役 | — | init 堆（自裁前） |
| P2 clone 页表页 | init | — | init 使用 | 退役 | kernel BFS |
| P3 私有高半页表页 | init | — | init 使用 | 退役 | kernel BFS |
| P4 + panic 页表页 | init | 预铺 | 预铺 | 预铺 | 永不回收 |
| kernel 1MB 单例 | kernel `.bss` / FPA | — | — | kernel 自用 | kernel 内部（永不/按 kernel 策略） |
| 可选 `kernel_world_handle` | kernel（E3 后） | — | — | panic 读 | 无所有权转移；早于发布则 fail-closed |

### 8.1 BFS 简化

因为 `kernel_tmp` 的高半是 **P3 私有**（不是 kernel 单例），
`bfs_delete_old_pagetable` 可以回收**整个旧根**，包括 `PML4E[256..511]`
下的页表页；不需要“跳过高半”的特判。

- 只回收**页表页**；叶数据页归资产/FPA，BFS 不碰。
- kernel 自己的新 root + 单例是 BFS 的“新世界”，不在遍历范围内。
- 如果将来重新引入“旧根挂单例”，才需要恢复“跳过单例 PDPT 页”的规则。

**4.5-0 自裁的硬约束**：root / partition / ledger 对象都在 init 堆上；
`phase_45_finalize` 在 4.5-0 会把 init 堆翻 free。因此：

- 所有对象/台账的最后一笔修改（`seal()`、clone、map）必须在自裁前完成；
- `get_root()` 的 PA 必须在自裁前取到局部变量；
- 自裁后只允许用“已捕获的 PA + 已建好的页表”，不得再解引用任何
  `mmu_root*` / `mmu_partition*` / 台账节点。
- 现有代码在自裁后调用 `kmmu->get_root_table_base()` 是**逻辑上的
  use-after-free**（只是内存还没被踩）；新实现不要复制这个顺序。

**kernel 低半不在 init 的交付范围内**（2026-10-27 落地补记）：

- init 只加载 kernel 的 **4 个高半段**（phase_3a），低半
  `0x4000..0x7FFF`（ap_bootstrap / realmode / 低半 IDT 表）由 kernel.elf
  自己从 kimg 找到并装载（`mem_init::load_low_half_segments`，装载后在新根里
  建 `va==pa` 恒等映射）。
- 因此 kernel 里任何“补低半 IDT”的动作（`ap_init_patch_idt_pe`）必须放在
  `load_low_half_segments` 之后、`APs_bringup` 之前；不能放在 `_kernel_Init`
  ——v3 靠 init 的恒等分区侥幸能写，v4 的 `kernel_tmp_table` 低半不继承恒等
  映射，写了必 #PF（本次实测 CR2=0x6228）。
- init 的 P1/P2/P3 都不负责 low-half bridge；不要再往 vmintervals 里加
  “kernel 低半”条目——那会破坏“6 条账本”的契约。

### 8.2 页表页状态

| 页 | 状态 |
|----|------|
| loader 的 `init_tmp` 页表页 | `kernel_pgtable`（DFS 从 CR3 登记；E2 换表后立即释放） |
| P2/P3 新建页表页 | `kernel_pgtable` |
| P4/panic 页表页 | `kernel_persisit`（或 panic 专用） |
| kernel 单例 `.bss` | 属于 kernel 镜像，不需要单独状态 |

---

## 九、不变量（实现必须 assert）

1. 槽位占用是 **per-root**；相同槽号在不同 root 独立。
2. partition 只拥有 anchor 以下的私有页表页；v1 没有共享锚点。
3. P1 → P2 是**全量深拷贝**（image + reserved + window + MMIO/arena，2026-10-27
   修订）；guard 洞绝不被大页合并覆盖。
4. P3 是私有高半；不读写 kernel 单例；E3 前 init 可写，E3 后退役。
5. P4 高半为空；panic 跳转只依赖低半恒等蹦床。
6. panic 运行期禁止 `map/unmap/alloc`；P4 全预铺。
7. 1MB 单例不出现在 init / panic 的 boot ABI 里。
8. 页表页经窗口访问；运行期物理访问走全局 `g_phy_window_vbase`，
   **init 全程 = arg1，E2 之后也不切换**（P2 把 init 窗口带走了）；
   kernel 的窗口是另一份全局（kernel 自己的 `main_window_vbase`，P3 高半），
   init 不得改用它。panic 用自己的低半恒等窗。
9. `is_using` 比较屏蔽 PCID；PCID 残留条目不得靠“不 active”跳过失效。
10. 新代码错误走 `loc_code_t` / `SRC_LOC()`；不在此刻编 KURD。
11. v1 只支持 PGLV4；PGLV5 明确拒绝。
12. 深拷贝失败必须回滚（页表页 + 台账 + 槽位）。
13. P1 的 `init_main_window` 必须完整落在 P1 锚点 `[64..255]` 内；
    越界则 T1 失败，不能靠“反正 VA 大”蒙混。
14. P1 台账必须完整覆盖 loader 交给 init 的 6 条映射；init 启动时 walk 校验。
    **trampoline `[0,32T)` 是 loader 私有，不在台账内**，校验时显式排除
    （它归 `[0..63]` 的 foreign 槽位）。
15. 页表页回收不得越过 anchor：P3 的 PDPT 页、P4 的 panic 页表页
    都只能由各自 owner 释放，BFS 只回收旧根（kernel_tmp）的页表页。
16. init window 的 VA 区间必须避开 image 五段；arena 只是搜索范围，
    已映射的 window 必须被 gap search 跳过。

---

## 十、待定 / 风险

1. **P4 的槽范围**：由 panic.elf 的链接布局决定；`panic_elf_draft.md`（已删除） §4.1/§4.2
   的“64TB 自身段 vs 恒等窗重叠”BUG 仍未裁决。P4 的 `anchor` 需要等这个
   布局定稿。
2. ~~**P1 台账来源**~~ **已结案（2026-10-27）**：loader 给精确映射清单
   （`vmintervals` 固定 6 条，严格名字匹配），init adopt 时做 walk 校验；
   `init_image_pbase` / `init_pgt_pool` 两个字段方案作废（前者随破坏性分段
   加载破产，后者由“全 EfiBootServicesData + init DFS 从 CR3 登记”取代）。
   dram_top 补为字段，loader 实测 + init 复核不变量。
3. **graft 是否进 v1**：建议 v1 先留空 + 句柄，graft 放 v1.1；先把
   fail-closed 跑通。
4. **panic image 的来源/构建时机**：从 `initramfs.img` 解包？由 init 的
   哪一步加载？这决定 P4 的预铺顺序。
5. **`unmap` 部分解除**：v1 只做整段；部分解除要拆大页 + 精确 invlpg，
   单独立项。
6. **PCID / TLB 细则**：`is_using` 的 PCID 屏蔽、`INVPCID single-context`、
   SMP 广播（当前单 BSP 假设）。
7. **`kernel_mmu` 的退场**：新类落地后，旧 `kernel_mmu` 是保留兼容包装
   还是直接删除？`KMMU_ENTRY_FLAG_*`、`make_entry`、name 台账的去向要
   在迁移 commit 里写清。
8. **C1/D5 的去留**：本文建议 v1 不采用“init 产 1MB PDPT 资产、kernel
   收养”；若未来实测 1MB `.bss` 有压力，再以**版本化 handle** 的形式
   重新引入，而不是恢复 boot 期强制依赖。
9. **panic 当前根**：E5 的“当前 = kernel_table”只在 kernel 上下文成立；
   若 panic 可能发生在任意 `AddressSpace`（用户态陷入后），必须决定：
   a) 蹦床页在所有进程根的低半保留页里都映射；或
   b) panic 路径先切回 kernel 根，再走蹦床。
   这条影响 `AddressSpace::second_stage_init` 的低半保留页布局。
10. **NMI/IST 窗口**：见 §6.4；低半预铺 panic IST 栈 vs 蹦床里屏蔽 NMI，
    需要按平台能力拍板，并写进 panic 契约。

---

## 十一、落地顺序（每步可独立验证）

| 里程碑 | 内容 | 验收 |
|--------|------|------|
| M0 | 本文拍板；同步 `init_v4_init_tmp_table.md` / drawio / panic draft | 文档一致 |
| M1 | `mmu_root` / `mmu_partition` 骨架 + 比较器 + 槽位表 | 宿主单测；重叠/越界/回滚 |
| M2 | T1 adopt + P1 台账（loader 清单 + walk 校验） | init 能走到 Phase 3 |
| M3 | T2 + P2 filtered deep | E2 换表后 init 继续跑；guard 不映射 |
| M4 | P3 私有高半 + phase 3a/3b 改写 | kernel 资产在 E2 可译；无 1MB 连续要求 |
| M5 | P4 + 低半蹦床 + panic 预铺 | E4/E5 都能进 panic.elf；高半为空 |
| M6 | E3 kernel 自建 root + 单例 + `assets_remap` + BFS | BFS 回收旧根高半；无泄漏 |
| M7 | 可选 graft | panic.elf 信任/不信任两条路径都可跑 |

---

## 十二、与既有文档的关系

- `init_v4_init_tmp_table.md`：高半单例的“各根挂载”改为“kernel.elf 内部
  AddressSpace 挂载”；`kernel_tmp` 高半改为 init 私有；`panic_table` 高半留空。
- `init_v4_init_tmp_table_decisions.md`：
  - **D3**（双世界 / arena）由本文的 root/partition 模型落地；
  - **D5**（预铺 vs 重铺）简化为“init 私有高半 + E3 重铺”，不再有共享 PDPT
    的所有权纠缠；
  - **D8**（panic 高半）采纳 v1 fail-closed + 可选 graft；
  - C1/D5 的 1MB 收养建议 v1 不采用。
- `panic_elf_draft.md`（已删除）：D4“自建 CR3、不继承 kernel 页表”得到满足；
  D8 从“待定”收敛为“v1 留空 + 可选 graft”；§4.2 的低半蹦床成为
  跳转的正式路径。
- `Docs/abi/page_table_switch.drawio`：删除 47→44 / 47→46 两条高半挂载边；
  48→46 改为“panic 低半 + 蹦床，高半空”。

---

*本文为 draft。所有“已定”项以设计方最终确认和 git commit 记录为准；
未落地代码前，不承诺过编译、过测试。*
