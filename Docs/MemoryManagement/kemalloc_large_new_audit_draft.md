# kemalloc 大分配点审计（>8K 的 new / kalloc 清单）

> 日期：2026-12-11
> 工作树：`kernel_jemalloc/`（分支 `jemalloc-port-research`）
> 性质：**审计清单，非契约**。供另开 session 做「大 new 清理/迁移」的输入。
> 背景：kemalloc 提案——kemalloc 只做 ≤8K 小对象（size-class slab），
> >8K 走 FPA。本文件列出全仓可能触及这一边界的分配点。

---

## 0. 为什么要这份清单

提案（剪枝 kemalloc 大对象路线）落地时有两个硬事实：

1. **FPA 的 `free(base, size, exact)` 需要 size**；而 `operator delete(void*)`
   **不给 size**（`operator delete(void*, size_t)` 存在，但编译器不保证调用，
   不能依赖）。所以超过小对象边界的分配，**尺寸必须由分配器自己记账**
   （用户指针前的 header，或 `base→size` 侧表）——这是实现层要解决的，
   不是本清单的范围，但决定了「哪些点必须迁到显式 FPA API（调用方知道 size）
   vs 留在 kalloc（分配器记账）」。
2. `operator new` 是**全局泛型出口**，大量「按运行期数量」的数组分配走它，
   **无法逐点改成显式 FPA API**。这些点如果真能 >8K，就必须由 kalloc
   内部薄直通 FPA 兜住；反过来，能确认 ≤8K 的点可以继续走小对象路径。

**本清单只做一件事**：把「可能 >8K」的 new/kalloc 点找全、给出尺寸推算
和所属「世界」，供清理 session 决定每一点的处置（迁 FPA / 分块 / 确认安全）。

> **边界口径提醒**：当前草案 §4.11 定的是 `KEMALLOC_SMALL_MAX = 4 KiB`；
> 本次提案是 **8 KiB**。本文按 **8 KiB** 扫描。若最终取 4 KiB，
> 介于 4K~8K 的点也进入清单（第 4 节末尾单列）。

---

## 1. 三个堆世界（先分清，别混）

| 世界 | operator new 实现 | 底层 | 本清单覆盖 |
|---|---|---|---|
| **kernel.elf** | `src/memory/out_surfaces.cpp:767` → `kpoolmemmgr_t::kalloc` | kemalloc | ✅ 主体 |
| **init.elf** | `src/init/init_heap_new.cpp:23` | init 堆（2 MiB 级，`init_heap_v3`） | ⚠️ 第 6 节单列 |
| **panic.elf** | `src/panic/panic_heap.cpp:123` | panic 预留区 | ⚠️ 第 7 节单列 |
| 宿主测试 | `src/tests/*` 各自 `malloc` | libc | ❌ 忽略 |

> kernel.elf 的所有 `new` / `new[]` / `kalloc` 最终都进 kemalloc；
> init.elf / panic.elf 是**另外两套堆**，与 kemalloc 边界无关，但同样
> 存在「单次分配过大」的问题，清理时按各自世界单独处理。

---

## 1.5 启动时序与自举阶梯（**最先读，本审计的第一约束**）

> 2026-12-11 审核修正：前一版按「尺寸」排风险，**漏了时间维度**，导致把
> `asset_table` 等**早于 FPA 就绪**的分配误标成「显式 FPA」——那会制造
> **依赖环**。本节是修正，先于一切尺寸结论。

### 1.5.1 真实启动顺序（已按代码核实）

kernel.elf 从入口到 `multi_heap_enable` 之间，**所有 `new` 都落在
`first_linekd_heap`（BSS 静态 2 MiB）**，因为此时 per-CPU 堆、size-class、
FPA 直通都还没上线。逐阶段：

| 阶段 | 起点（file:line） | 可用后端 | 本阶段发生的堆分配 |
|---|---|---|---|
| **L0 静态首堆** | `kpoolmemmgr_t::Init()` `exec_env_prepare.cpp:54` | **仅 `first_linekd_heap`（2 MiB BSS）** | `phymem_segments[]`(:73)、`asset_table::create+pour`(:82-84，含 `asset_table_entry[]`、`data≤64KB`、`name[]`)、`page_frame_state_mgr::adopt` 的 `interval_t[]`(:124→`page_frame_state_mgr.cpp:46`)、`FreePagesAllocator::Init` 的 `interval_desc_t[]`(`page_frame_state_mgr.cpp:313`) 与 `BCB_plan_entry[]`(`FreePagesAllocator.cpp:244`) |
| **L1 物理页账本** | `page_frame_state_mgr::adopt` 返回后 `exec_env_prepare.cpp:124` | 账本 + `early_alloc`（裸物理页） | FPA 用 `early_alloc` 取 BCB 位图页 |
| **L2 物理页分配器** | `FreePagesAllocator::Init` 返回后 `mem_init.cpp:360` | FPA | —— |
| **L3 完整 kemalloc** | `multi_heap_enable` 返回后 `mem_init.cpp:366` | size-class slab + per-CPU + FPA 直通 | 运行期一切 |

**关键事实**：
- L0 覆盖了**整个自举前半程**；此窗口内所有堆分配**共享同一个 2 MiB 预算**。
- `phymem_segments[]`(:73) 与 `asset_table` 的 `pour`(:83) 发生在
  `page_frame_state_mgr::adopt`(:124) **之前** → 它们**连 L1 `early_alloc` 都不能用**，只有 L0。
- FPA 自身的元数据 `new`（`interval_desc_t[]` / `BCB_plan_entry[]`）发生在
  `FreePagesAllocator::Init` 内部、`multi_heap_enable` 之前 → 也在 **L0**。

### 1.5.2 若 kemalloc 早早把 >8K 直通 FPA，会出现的依赖环

| 环 | 触发链 | 后果 |
|---|---|---|
| **A（FPA 自举环）** | `FreePagesAllocator::Init` → `new interval_desc_t[]`/`new BCB_plan_entry[]`（>8K）→ kemalloc 大对象直通 → `FPA::alloc`（此时 BCBS/锁**正在构造中**） | 递归/未定义 |
| **B（资产 pour）** | `asset_table::pour` 的 `new uint8_t[dsz]`（≤64 KB，L0，**早于 adopt**）→ 大对象直通 → FPA 未初始化 | 无后端 → boot 停 |
| **C（账本收养）** | `page_frame_state_mgr::adopt` 的 `new interval_t[]`（L0，早于 FPA）→ 同上 | 同上 |
| **D（段表拷贝）** | `exec_env_prepare.cpp:73` `new phymem_segment[]`（L0，早于 adopt）→ 同上 | 同上（量小但同理） |

结论：**「>8K 一律走 FPA」在 L0/L1 阶段根本不成立**——那时没有 FPA。
kemalloc 的 FPA 直通只能在 **L3（`multi_heap_enable` 之后）** 才允许生效。

### 1.5.3 由此得出的硬规则（先于任何大分配清理）

1. **阶段 < L2 的任何分配，禁止走 kemalloc→FPA 直通**。kalloc 必须有
   「当前自举阶段」判定：L0/L1 下 >8K 请求一律 **fail-closed**（boot_halt /
   返回 KURD），而不是转 FPA。
2. **FPA 自己的初始化元数据不碰 kemalloc**：`interval_desc_t[]` /
   `BCB_plan_entry[]` 改用 **L1 `early_alloc` 直接取页**（与它取 BCB 位图页
   同一路径），从根上掐断环 A。
3. **`asset_table` 的大数据（L0、且早于 adopt）不能指望 FPA**。可选方向：
   - (a) 保证全部资产 payload 总量 ≤ L0 预算（2 MiB，需实测）；
   - (b) 把 `adopt` 提前到 `pour` 之前（重排启动顺序，需评估）；
   - (c) **不再深拷贝大资产**：继承包里的大 blob 本就已在内存，改「保留
     其物理页 + 注册物理描述符」，不走堆拷贝（推荐方向，顺带绕开预算）；
   - (d) 给 L0 增大静态保留区（改 BSS 首堆尺寸）。
4. **现实脆弱点先记下**：L0 只有 2 MiB，而单个资产 `data ≤64 KB`；几个大资产
   就能顶爆 L0 预算 → 今天的启动链**本就脆弱**，新方案不得加重，最好借
   (c) 一并缓解。

> 这条「自举阶梯契约」应作为大分配清理的 **P0 前置 WP** 最先落地（见 §8）。

---

## 2. 判定方法

```sh
# 全仓分配点（已排除 placement new 与注释）
grep -rnE '\bnew[[:space:]]+[A-Za-z_:]|operator new\s*\(|::operator new' \
  src --include=*.cpp --include=*.h | grep -vE '^\s*//|// '

# kalloc 直调
grep -rn 'kalloc\s*(' src --include=*.cpp
```

尺寸判定两级：
- **静态可推**：`sizeof(T) × 常数/已知上界`（第 3 节）。
- **运行期数量决定**：`sizeof(T) × 运行期 count`，**默认按 >8K 处理，
  除非能证明 count 上界 × sizeof ≤ 8K**（第 4 节）。
- 最终以真实分布为准：**建议在 `meminfo` 加 per-size-class 计数**跑一轮
  TCG/真机，用实测替代推算（这也正好是草案 §5 #2 想要的尺寸分布数据）。

---

## 3. kernel.elf — 确认或很可能 >8K（按尺寸风险排序）

> **尺寸风险 ≠ 处置相同**：每行的「时机」列给出了启动阶段，处置必须结合
> §1.5 的自举阶梯（L0/L1 阶段不能走 FPA）。

> 这几个是「几乎必然」或「很容易」超过 8K 的点，是清理重点。

| # | 位置 | 表达式 | 尺寸推算 | 时机 | 建议 |
|---|---|---|---|---|---|
| 1 | `src/utils/shell_screen.cpp:159` | `cell_matrix = new cell_t[n]` | `cell_t`=12 B；`n = cell_width×cell_height`。1920×1080、字体高 16 → `240×67≈16080` 格 ×12B ≈ **188 KB** | 运行期（kshell/panic 屏） | **必须处理**。显式 FPA 物理连续页；或改为静态上限/分段。panic 屏另有 `SHELL_SCREEN_CELL_BYTES_RESERVED` 预估，见第 7 节 |
| 2 | `src/arch/x86_64/boot/asset_table.cpp:144` | `new uint8_t[dsz]` | `dsz ≤ 0xFFFF`（**≤64 KB**，见 `:132`） | **L0**（资产 pour，早于 adopt/FPA） | 字体/logo 类资产必超 8K。**不能走 FPA**（FPA 未就绪，见 §1.5 环 B）；走 §1.5.3 (c) 保留物理页不深拷贝，或保证 L0 预算 |
| 3 | `src/arch/x86_64/core_hardwares/NVMe/NVMe_init_and_shutdown.cpp:551` | `new prp_root_t[slots]()` | `prp_root_t`=32 B；`slots = sq_count × 64`。sq_count=8 → 512×32 = **16 KB** | NVMe init | 显式 FPA（物理连续，本就要） |
| 4 | `src/block/kblk_gendisk_split.cpp:66` | `new piece[n]` | `piece`=16 B；`n = ceil(count/max_blocks)`。大 bio + 小 max → 可数千片 | 运行期 I/O | 显式 FPA，或复用 `b.single_` 之外的分片池 |
| 5 | `src/utils/bitmap.cpp:118` | `new uint64_t[u64_count]` | `u64_count = ceil(bit_count/64)`，即 **bit_count/8 字节**。大位图（如 4G 页 = 512 MB bit 级不可行，但 MB 级位图很常见）→ 易 >8K | 运行期 | 视调用方；大位图显式 FPA |
| 6 | `src/scheduler/sched_kshell_commands.cpp:131` | `new task_pool_snapshot_t[total]` | `task_pool_snapshot_t`=48 B；`total`=任务数。**>171 个任务 → >8K** | 运行期 kshell | 分块输出 / 显式 FPA / 限流 |
| 7 | `src/memory/page_frame_state_mgr.cpp:46` | `new interval_t[free_segs_count]` | `interval_t`=32 B × 空闲段数（常几十~几百） | **L0**（adopt，早于 FPA） | 若段数多则 >8K；**不能走 FPA**（见 §1.5 环 C）。用 L0 预算或 L1 `early_alloc` |
| 8 | `src/memory/page_frame_state_mgr.cpp:313` | `new interval_desc_t[intervals_count]` | `interval_desc_t`=24 B × 区间数 | **L0**（FPA Init 内部） | 同上；属 FPA 自举元数据，改走 L1 `early_alloc`（见 §1.5.3 第 2 条） |
| 9 | `src/memory/FreePagesAllocator.cpp:244` | `new BCB_plan_entry[plan_count]` | `BCB_plan_entry`=16 B × 候选块数 | **L0**（FPA Init 内部） | **自举环 A**：此处若 >8K 且直通 FPA，就在 FPA 构造中递归。必须 ≤8K 或改走 L1 `early_alloc` |
| 10 | `src/arch/x86_64/boot/asset_table.cpp:105` | `new asset_table_entry[n]` | `asset_table_entry`=24 B × 资产条数。**>341 条 → >8K** | **L0**（早于 adopt/FPA） | 同 #2：不能走 FPA，见 §1.5 环 B |
| 11 | `src/arch/x86_64/core_hardwares/NVMe/NVMe_init_and_shutdown.cpp:384` | `new NVMe_gendisk[nn]` | `sizeof(NVMe_gendisk)` 待核（含 `kblk::gendisk` 基类）× namespace 数 | NVMe init | 先核 `sizeof`；namespace 多则 >8K |

---

## 4. kernel.elf — 尺寸随运行期数量，需确认上界

> 这些点**是否超 8K 取决于 count 上界**。清理 session 需逐项给出
> `sizeof(T) × max_count` 的硬上界，超了就按第 3 节处理。

| 位置 | 表达式 | `sizeof`/元素 | count 来源 |
|---|---|---|---|
| `boot/exec_env_prepare.cpp:73` | `new phymem_segment[phymem_segments_count]` | 24 B | 内存段数（一般不超几百；>341 段才超 8K） |
| `boot/mem_init.cpp:62/68` | `new qent_t[q_cap]` / `[ncap]` | 16 B（`pa`+`level`） | 队列容量 |
| `boot/kinit.cpp:89/90` | `new volatile uint64_t[logical_processor_count]` | 8 B | ncpu（≤64）→ 512 B，安全 |
| `core_hardwares/x86_arch/DMAR.cpp:149` | `new driver*[drhd_count]` | 8 B/ptr | DMAR 单元数，安全 |
| `core_hardwares/x86_arch/DMAR.cpp:158` | `new special_location[scope_total]` | 待核（`pcie_location`+u32） | scope 总数，可能数百 |
| `Processor/APs_bringup.cpp:100` | `new gs_complex_t*[gs_array_size]` | 8 B/ptr | gs 数组规模，安全 |
| `core_hardwares/NVMe/NVMe_init_thread.cpp:146/211/212/243` | `new node[nvme_count]` 等 | node=24 B；arg/tid/bool 小 | 控制器数，安全 |
| `core_hardwares/NVMe/NVMe_init_thread.cpp:490-492/585-587` | `new ...[n]/[live]` | 小 | 同上，安全 |
| `core_hardwares/NVMe/NVMe_utils.cpp:195` | `new NVMe_Controller::node[count]` | 24 B | 控制器数，安全 |
| `memory/arch/x86_64/KspacMapMgr_pagediretct_operate.cpp:78` | `new KspacePageTableStatisitcs[ncpu]` | ~96 B | ncpu（≤64）→ ~6 KB，安全 |
| `arch/x86_64/core_hardwares/x86_arch/pt_blackbox.cpp:273` | `new pt_blackbox[ncpu]()` | ~48 B（不含环缓冲，环另分配） | ncpu，安全 |
| `memory/FreePagesAllocator.cpp:369/370` | `new fpa_stats[ncpu]` / `new uint64_t[ncpu]` | 小 | ncpu，安全 |
| `init/info_fill.cpp:137`（init 世界） | `new prop_plan_t[props_count]` | 16 B | 见 §6 |

> **4K 口径补充**：若最终 `SMALL_MAX = 4 KiB`，以上「安全」项里
> `KspacePageTableStatisitcs[ncpu]`（~6 KB@64 核）、`interval_t[段数]` 等
> 会越过 4K，需重新评估。

---

## 5. kernel.elf — 单对象 new，sizeof 待核（低优先）

> 单次分配一个对象，多数 <8K，但**必须核 `sizeof`**，防止某个类内嵌大数组。
> 逐项只需 `static_assert(sizeof(T) <= 8*1024)` 级别的核对。

- `boot/kinit.cpp:207/316/332`：`new APIC_table_analyzer` / `new ioapic_driver` / `new ecams_container_t`
- `boot/exec_env_prepare.cpp:184`：`new HPET_driver`
- `boot/mem_init.cpp:329`：`new AddressSpace`（已核：pml4 + 32 B TLB 位图 + 锁 ≈ 小）
- `user/process_create.cpp:60/86/99`：`new process` / `new AddressSpace` / `new process_vm_table`（pb 表：RBTree+锁，小）
- `user/syscall.cpp:1302` / `scheduler/user_task.cpp:67`：`new u_ctx_t{}`（≈ 上下文 + 指针，<1K）
- `scheduler/affinity_stress.cpp:392`：`new aff_stress_ctx{}`
- `ummu/ummu.cpp:259/630/818`：`new ummu_interval_t{}`（~80-120 B）/ `new proxy_node_t{}`（~100 B）
- `fs/.../rfs_trimmed_state.cpp:796/798`：placement new（非堆）
- `scheduler/task.cpp:101`：`new char[len+1]`（任务名，小）
- `utils/exec_log_slice.cpp:100`：`::operator new(sizeof(node)+stored)`，`stored ≤ LOG_LINE_MAX=1024` → ≈ ≤1 KB，**安全**
- `utils/kshell_v2_screen.cpp:379`：`new char*[HIST_MAX]`（指针数组，小）
- `utils/kshell_v2_screen.cpp:397`：`new char[n+1]`（编辑行，小）
- `utils/kshell_v2.cpp:279/280/288`：`new RBTree` / `new exec_log_slice` / `new DmesgRingBuffer_v2`（环缓冲**不在对象内**，另分配 → 对象小）
- `panic/...`：见 §7
- `Ktemplats.h:78/482`：`new node()` / `new Node(val)`（每节点小；量大是「多次小分配」不是「单次大分配」）

---

## 6. init.elf 世界（独立 init 堆，同样要查）

> init 堆本就有「2 MiB 必爆」的历史（`rfs_platform_init.cpp:259` 注释）。
> 这些点与 kemalloc 边界无关，但清理「大 new」时不能漏。

| 位置 | 表达式 | 备注 |
|---|---|---|
| `init/page_allocator_v2.cpp:144` | `new free_seg_descriptor_t[free_iv_count]` | 16 B × 空闲段数 |
| `init/info_fill.cpp:137` | `new prop_plan_t[props_count]` | 16 B × 资产条数 |
| `init/pages_alloc.cpp:463` | `new phymem_segment[pure_view_entry_count]` | 24 B × 纯视图段数 |
| `init/pages_alloc.cpp:81/131/218/432` | `new list_doubly<EFI_MEMORY_DESCRIPTORX64>` | 对象小，但 E820 描述符多时内部分配多 |
| `init/phase_3a.cpp:297/388`、`phase_3b.cpp:76/109/143/151/184/220/249/274/297/309` | `new vm_interval{...}` / `new movable_file_entry_t{...}` / `new DmesgRing_handoff{...}` / `new uint64_t(...)` | 单对象，小；但数量 = 资产条数 |
| `init/init_init.cpp:511/723` | `new init_asset_registry_t()` / `new GlobalBasicGraphicInfoType(*gfx)` | GOP 图形信息**单对象可能很大**（内含字体/像素描述）→ 重点核 |
| `init/core_hardwares/nvme_init_env.cpp:240` | `new controller()` | 单对象，核 sizeof |
| `init/ravenfs/rfs_platform_init.cpp` | （见文件内 new） | init 堆 2 MiB 边界敏感 |

---

## 7. panic.elf 世界（独立 panic 堆）

- `panic/panic_heap.cpp:123`：panic 专用 `operator new`，**预算极紧**。
- `panic/backend_screen.cpp:164/180`：`new RawFB_t`（placement，静态存储）/ `new shell_screen_t(cfg,...)`
  → `shell_screen_t` 内的 `cell_matrix` 在 panic 世界按
  `SHELL_SCREEN_CELL_BYTES_RESERVED=16` **预估容量**（见 `shell_screen.h:44/120`），
  这是 panic 侧对「大分配」的既有对策，清理时可作参考范式。
- `panic/panic_nvme.cpp:306`、`panic/panic_rfs.cpp:145`、`panic/panic_mmu.cpp:186/199/234`：
  多为 placement new 到静态存储（`g_*_storage`），非堆大分配。
- 结论：panic 世界主要风险是 `shell_screen_t` 的 `cell_matrix`，且已有
  `CELL_BYTES_RESERVED` 预估机制，单独核对容量即可。

---

## 8. 清理建议（按处置方式归类）

**P0（先于 A/B/C/D，独立 WP）：落地「自举阶梯契约」（§1.5.3）**
- 给 kalloc 加阶段判定：L0/L1 下 >8K **fail-closed**，禁止转 FPA。
- FPA 自身初始化元数据改走 L1 `early_alloc`，掐断环 A。
- 这是所有「大分配迁移」的前置条件；不做它，A 类迁移会在启动链上撞环。

**A. 迁显式 FPA（调用方知道 size，天然适配 FPA free）** —— **仅限 L2/L3 之后才发生的分配**
- `shell_screen` 的 `cell_matrix`（最大项）
- NVMe `prp_table`（本就要物理连续）
- `kblk` 的 `piece[n]`
- 大位图
> 注意：asset `data` blob 虽 ≤64 KB，但发生在 **L0、早于 adopt**，**不能**列入本类，
> 见 §1.5 环 B 与 §1.5.3 (c)。

**B. 分块 / 限流（避免单次大分配）**
- `task_pool_snapshot_t[total]`：按批输出，或栈上小块 + 逐批
- `interval_t/interval_desc_t`：boot 期若段数多，分批或专用早期区

**C. 保持 kalloc，由薄直通记账**（无需调用方改）
- 泛型 `operator new` 路径上、无法逐点迁移的（`Ktemplats` 节点除外——单节点小）
- 但前提：kalloc 的大对象薄直通**必须把 size 记在 header/侧表**里
  （FPA free 要 size，delete 不给）——这是实现层要补的第一件事。

**D. 确认安全（核 sizeof + static_assert）**
- 第 5 节全部单对象点
- 第 4 节的 ncpu 级数组（≤64）

**关键自举约束（务必先处理）**
- 详见 §1.5：`FreePagesAllocator::Init` 期间自己也要 `new`
  （`FreePagesAllocator.cpp:244`、`page_frame_state_mgr.cpp:313`）——此时
  kemalloc 的大对象薄直通**尚未就绪**（FPA 还没初始化完）。所以 FPA Init 路径上
  的分配**不能依赖 kemalloc→FPA 直通**，必须改走 L1 `early_alloc` 或钉死 ≤8K。

---

## 9. 附：sizeof 速查（本次已核）

| 类型 | sizeof | 出处 |
|---|---|---|
| `phymem_segment` | 24 B（8+8+4+pad） | `memory_base.h:286` |
| `free_seg_descriptor_t` | 16 B | `memory_base.h:20` |
| `qent_t` | 16 B（8+1+pad） | `mem_init.cpp:59` |
| `prp_root_t` | 32 B（8×3+4+4） | `PRPs.h:5` |
| `pt_blackbox` | ~48 B（不含环） | `intel_processor_trace.h:116` |
| `interval_t` | 32 B（4×u64） | `page_frame_state_mgr.h:46` |
| `interval_desc_t` | 24 B（3×u64） | `page_frame_state_mgr.h:88` |
| `task_pool_snapshot_t` | 48 B（8+4+1+1+32+pad） | `task_pool.h:24` |
| `cell_t` | 12 B | `shell_screen.h:115` |
| `NVMe::node` | 24 B | `NVMe_surface.h:82` |
| `KspacePageTableStatisitcs` | ~96 B | `AddresSpace.h:314` |
| `BCB_plan_entry` | 16 B（8+1+pad） | `FreePagesAllocator.cpp:95` |
| `piece` | 16 B（8+4+pad） | `kblk_gendisk_split.cpp` 用 |
| `asset_table_entry` | 24 B（8+8+4+2+1+pad） | `boot/asset_table.h:41` |
| `prop_plan_t` | 16 B | `init/info_fill.cpp:135` |
| `DmesgRing_handoff` | 0x20 = 32 B | `abi/kring_soul.h:41` |
| `exec_log_slice::node` | ≤ ~1 KB（含 body≤1024） | `utils/exec_log_slice.cpp:100` |
| `AddressSpace` | 小（pml4+32B TLB 位图+锁） | `AddresSpace.h:191` |
| `process_vm_table` | 小（RBTree+锁+计数） | `ummu/process_vm_table.h:43` |
| `u_ctx_t` | <1 KB | `Scheduler/task.h:37` |
| `ummu_interval_t` | ~80-120 B | `ummu/interval.h:26` |
| `proxy_node_t` | ~100 B | `ummu/proxy.h:30` |
| `MAX_PROCESSORS_COUNT` | 64 | `abi/base.h:3` |

> 以上 `sizeof` 中标注「~」的为按字段推算，清理 session 用
> `static_assert` / `sizeof` 实测替换后即可定论。

---

*本文件为审计清单，非契约；清理完成或被证伪后由后续 commit 更新/退役。*
