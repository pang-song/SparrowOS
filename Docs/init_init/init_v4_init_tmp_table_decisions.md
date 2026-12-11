# init_tmp_table 落地决策清单（v4）

> 状态：**draft / 待设计方拍板**。本文是 AI 的代码考古 + 提案，不是契约。
> 输入：
> - `Docs/abi/page_table_switch.drawio`（图，语义定稿；E1–E5 边标签是权威）
> - `Docs/init_init/init_v4_init_tmp_table.md`（草案，六行留白）
> - `Docs/init_init/Init_v4_mmu_abi_draft.md`（已删除；多数语义被 page_table_switch.drawio 沿用）
> - 老代码现态（下文全部标 `file:line`）
> 目的：把两件事分开说清楚 ——
> 1. **新标准 → 老代码**：哪些行必须改、改成什么形状；
> 2. **新标准留白**：哪些语义根本没有定义，老代码因此无法判定怎么改（这些是决策点，不是实现细节）。

---

## 〇、先给结论

1. 图与草案**有一处硬冲突**：图说 `kernel_lt_table` = **PDPT_high_half（256 页 / 1MB 物理连续，不是 PML4 根）**，草案表格却把它画成"一张含低半继承的完整 PML4"。两者不能同时成立，落地前必须二选一（见 D0）。
2. 草案里的 `V_IMAGE_BASE = 0x4000`、`I6 空指针洞 [0,16K)`、`§6 步骤 3d` 已被你最新的 **32 TiB 映像基址**决策作废；`init_v4.ld` 已经按 32T 落地。草案这些数字要同步（见 D13）。
3. 老代码里 **init 侧必须改的是 B1–B12 + B14/B15（十四项）**，前提是 **D1 选"init 的 DRAM 窗口 = 恒等（vbase=0，[0x1000,dram_top)）"**；此时 B13（`kernel_mmu` 页表页指针）、B16（kernel.elf 读取）、B17（`mem_map` 缓冲）**一行都不用动**。
   一旦 D1 选"任意基址"，这三类"物理指针直接解引用"全都要改（30+ 处），`kernel_mmu` 整个类也要加窗口参数。**所以 D1 是第一个必须拍的**。
4. 新标准**完全没写**、但老代码一定会撞上的洞，按危险程度排：
   - **D2** 内核入口怎么摸到信息包（E2 丢掉 identity 后，`exec_env_prepare(pkg)` 直接解引用 PA 必炸）；
   - **D4** loader 建的 `init_tmp_table` 页表页**没有记账**（会被 init 当空闲页发出去）；
   - **D5** `kernel_lt_table` 预铺与 kernel `assets_remap` 重铺的**所有权与回收**（否则泄漏或被 BFS 误伤）；
   - **D6** Phase 1 的屏幕/时基（framebuffer、HPET 是 MMIO，**不在 DRAM 窗口内**）；
   - **D7** bootinfo 内所有指针字段的 **PA/VA 语义矩阵**（一处含糊，全链翻车）。

---

## 一、已定事实（我只记录图/决策里明确的）

| # | 事实 | 来源 |
|---|------|------|
| F1 | E1：loader 在 `uefi_identical_table` 上建好 `init_tmp_table`，EBS 之后 `mov cr3` + `jmp e_entry` | 图 E1 边 |
| F2 | `init_tmp_table` 只用 PML4[0..255]；PML4[256..511] 必须全空 | 草案 §二 |
| F3 | E2：`phase_45_finalize` 的 `mov cr3` → `kernel_tmp_table`；低半**只**重映射活动区里的映像本体，**刻意不映射 init 的 identical_window** | 图 E2 + 草案 §一.E2 |
| F4 | `kernel_lt_table` = PDPT_high_half，**256 页 PDPT / 1MB 物理连续**；各根（kernel_tmp、任意 AddressSpace、panic）都把 `PML4E[256..511]` 挂到它 | 图 |
| F5 | E3 = **新建重构**：kernel 自建 PML4 根 + 重挂同一份 PDPT + 低半后建；**不是"收养"** | 图 |
| F6 | E4/E5：早期 panic 用 `kernel_tmp_table`，稳态 panic 用稳态根；两者都挂同一份 PDPT；未赢 panic 的 CPU 不切表 | 图 |
| F7 | init 映像基址 = **32 TiB**（`0x200000000000`），五段 `.text/.stack/.rodata/.data/.bss`，栈 512K 上下各 4K 不映射 | 你的最新决策 + `init_v4.ld` |
| F8 | 内核侧 ABI 不变：资产 VA 仍在内核高半；`x86_specify_init_to_kernel_info` 的 vbase 语义不动 | 草案 §〇 补充决策 1 |

---

## 一·五、2026-10-27 落地状态（大跳 `fade20a` 后回填）

> 这一节是“回填”，不改上面的原始分析；状态以**已落地代码**为准。
> 记号：✅ 已落地 / 🔁 被新方案取代（原条目作废） / ⏳ 仍未决。

| 组 | 状态 | 落地形态 |
|----|------|----------|
| B1 | ✅ | `_init_entry` 删自建 CR3；CR3 由 loader 交 |
| B2 | ✅ | `_low_4gb_pte_arr/pd_arr/pdpte_arr/root_table` 全删（.data 8MB 退场） |
| B3 | ✅ | `modify_access` + `arch/x86_64/init/page_table.h` 删除；FB/HPET 由 init 自映射 |
| B4 | 🔁 | `init_image_pbase` 作废；映像 PA 改查 vmintervals 账本（`init_va_to_pa`） |
| B5 | ✅ | `page_allocator_v2` 的 mem_map 走 `PHYACC_VA`；自检 3c 改按账本 5 段 PA |
| B6 | ✅ | `DmesgRing_handoff` 的 obj/buff 走 `init_va_to_pa` |
| B7 | ✅ | phase_3b 的 transient identity_map 删除 |
| B8 | 🔁 | 不再“新建根 + 拷低半”；T2 用 `mmu_partition` 深拷贝构造 |
| B9 | ✅ | `logical_processor_count` 在换表前读入局部量 |
| B10/B12 | 🔁 | D8 结案：P2 全量深拷贝带走 FB/HPET，**无 rebind** |
| B11 | ✅ | MMIO 在认领 P1 后、GOP 前自映射（FB WC / HPET UC） |
| B13 | ✅ | `mmu_root`/`mmu_partition` 页表页一律经 `PHYACC_VA` |
| B14/B15 | ✅ | 新类 `mmu_root`/`mmu_partition`；P3 私有高半、按需 PDPT |
| B16/B17 | ✅ | ramfs/kimg/mem_map 均经窗口 |
| B18 | ✅ | `INIT_BASE` 仅链接布局；loader 按 phdr 实际跨度分配 |
| C1 | 🔁 | 不收养 1MB 单例；P3 私有高半（draft #5） |
| C2 | ✅ | kernel 入口走 arg0/arg1（`exec_env_prepare` 先写 `main_window_vbase`） |
| C3 | ✅ | BFS 只负责 kernel_tmp（P2/P3）；P1 已由 init 在 E2 后释放 |
| C4 | ✅ | `assets_remap` 重铺的是 P3 私有高半，不与 init 共享 |
| C5 | ✅ | `old_cr3` = kernel_tmp_table（P2/P3） |
| C6 | ⏳ | panic_table 仍未落地（另一条线） |
| C7 | ✅ | kernel 低半由 kernel 自己从 kimg 装载（`load_low_half_segments`） |
| D1 | 🔁 | 不是“恒等 vbase=0”，是 pbase=0 的偏移保持窗口，vbase=arg1（1GB 对齐） |
| D2 | ✅ | arg0/arg1 |
| D3 | ✅ | arena 是 partition 级；init 窗口全局全程 = arg1 |
| D4 | 🔁 | 不再有 pgt_pool 字段：全 `EfiBootServicesData` + init DFS 登记 |
| D5 | ⏳ | 预铺/重铺所有权仍待收口（本轮未动） |
| D6 | ✅ | MMIO 由 init 自映射（FB WC / HPET UC） |
| D7 | ✅ | 字段级 PA/VA 矩阵已写进 ABI 头顶部 |
| D8 | 🔁 | 结案：全量深拷贝 → 无 rebind 窗口 |
| D9 | ✅ | 新根 + 深拷贝构造；P1 由 init 在 E2 后释放 |
| D10 | ✅ | E3 后只经资产/窗口回读，不碰 init 映像 |
| D11 | ✅ | loader 每段一次 AllocateAnyPages 整段取 |
| D12 | ✅ | guard 洞不分配（洞的物理页所有权问题自然消解） |
| D13 | ✅ | 草案数字已随 32T / 5 段 / 6 账本同步 |

**本轮新增拍板**（已进 ABI 头，记录在此防漂移）：

- `dram_top` 口径 = **7 类**（Conventional ∪ Loader/BootServices ∪ RuntimeServices 的 Code/Data）；
- `uart_base_port` 权威值：`0 < port <= 0xFFFF` 合法；`0` 或 `>= 0x10000` = 无串口；
- UART 基址生产/消费链（2026-10-27 续）：loader 先查 UEFI 配置表 → ACPI SPCR
  （SystemIO + 16550 兼容），失败再探测 `0x3F8/0x2F8/0x3E8/0x2E8`（LSR 非浮空
  且 THRE=1），全失败写 0；init 定格后以 `uart_base scalar` 资产交给 kernel，
  kernel 在 `exec_env_prepare` 的 asset_view_init 之后立即认领。两侧均禁止写死 COM1。
- walk **全量逐叶子**验收（归属/覆盖/guard/偏移/RWX+is_kernel+is_global），不接受抽样；
- P1 叶子权限 = 账本 access_bits（**不是** RWX 后再收紧）；
- access_bits 全零 = 圈地，深拷贝跳过；
- `seal()` 时机 = 克隆完成即 seal；
- kernel 低半自载；`ap_init_patch_idt_pe` 移到 `APs_bringup` 之前。

---

## 二、老代码改动点

> 标记：`[必改]` 与新标准直接冲突；`[待决]` 取决于 §三 决策点；`[可删]` 新世界下成为死代码。

### A. uefi_loader（`../edk2/PlayOSLoaderPkg`，基本是新建）

| ID | 位置 | 现态 | v4 应改 |
|----|------|------|---------|
| A1 | `Kernelaffairs.c:114-152` `LoadKernelOnlyForStatic` | `DestinationAddress = p_paddr` + `AllocatePages(AllocateAddress, …, EFI_SIZE_TO_PAGES(p_memsz))`；`SetMem` + `Read(p_filesz)` | `AllocateAnyPages` 取**整段连续物理跨度** P；`p_paddr` 一律忽略（见 D5）。按 phdr 落内容，`memsz > filesz` 清零。**guard 洞必须按 4K 粒度跳过**，不能"整段一次铺" |
| A2 | 新增 | 无页表构造代码（现状完全依赖 UEFI 恒等映射） | 建 `init_tmp_table`：根 4K + 映像段按 phdr 权限（RX/R/RW/NOLOAD→RW 零页）+ DRAM 窗口 + bootinfo 页；MMIO 见 D6 |
| A3 | `main.c:215-236` | EBS 后直接 `kernel_start(transfer)`（identity 下等于 VA=PA） | E1：`mov cr3, init_tmp_table_pa` → `jmp e_entry`（用 `e_entry`，别用常量；当前构建是 `INIT_BASE+0x25`）；**loader 自身剩余指令必须落在新表可译范围内**（见 D1：恒等窗口顺带就是蹦床） |
| A4 | `main.c:202-210` `PrepareBootInfoSnapshot` | 快照内所有指针 = 物理地址 | 新增字段（`init_image_pbase` / `phy_window_*` / `init_arena_base` / `pgt_pool`），并**冻结指针语义矩阵**（D7） |
| A5 | — | — | 必须保证映像物理跨度 P 落在**单一 `freeSystemRam` 描述符**内。否则 init Phase 2 `page_allocator_v2::init()`（`page_allocator_v2.cpp:131-134`）的映像自标记 `pages_set` 返回 -1 → init halt（见 D11） |
| A6 | `Kernelaffairs.c:349-352` | `*KernelEntryPoint = ehdr->e_entry` | 不变（e_entry 现在是 32T+text_off，正是要 jmp 的目标） |

### B. init.elf

| ID | 位置 | 现态 | v4 应改 | 依赖 |
|----|------|------|---------|------|
| B1 | `init_entry.asm:144-148` | `_init_entry` 自己 `mov cr3, root_table` | **删**。CR3 由 loader 交（E1），entry 只做 GDT/IDT/MSR/栈 + `call init_main` | — |
| B2 | `init_entry.asm:27-66` | `_low_4gb_pte_arr`(8MB) + `_low_4gb_pd_arr` + `pdpte_arr` + `root_table` 全在 `.data` | **删**。`.data` 从 8.1MB 回落到 ~40KB，映像跨度 12.7MB→约 4.6MB | D1 |
| B3 | `init_gop.cpp:12` `modify_access` + `arch/x86_64/init/page_table.h` | 改 `pdpte_arr` / `_low_4gb_pte_arr` 的 4K/1G 项属性 | **退休**。缓存策略改由 loader 建表时直接带上（帧缓冲 WC、HPET UC） | D6 |
| B4 | `init_init.cpp:144-148`、`:288-290` | `&__init_text_start` 当**物理地址**做 `pages_set` / `erase_pages` | `init_image_pbase + (va - INIT_BASE)`；抽一个 `init_va_to_pa()`。`init_img_sz`（相减）本身仍对 | D1 |
| B5 | `page_allocator_v2.cpp:125-128` | `mem_map_intervals` 是 **init 堆上的 VA**，被当 PA 标记 | 同上换算。注意 `mem_map` 缓冲（`:77-80`）是 `basic_allocator` 给的**真 PA**，两者别混 | D1 |
| B6 | `phase_3b.cpp:89-91` | `&__init_ringlog_start`、`&ring_log` 当 PA 登记给 kernel（`DmesgRing_handoff`） | 同上换算；`DmesgRing_handoff.obj_pbase/buff_pbase` 是**物理**语义，必须真 PA | D1 |
| B7 | `phase_3b.cpp:311-321` | 往 kmmu 里塞 `identity_map [0x1000,dram_top) TRANSIENT` | **删**。恒等窗口由 loader 的 `identical_window` 提供；E2 之后不存在 | D1 |
| B8 | `init_init.cpp:298-301` | `mov cr3, kmmu->get_root_table_base()`（kmmu 根里恰好含 identity，所以 init 切完还能跑） | 改为 **I2 合成**：新 PML4（`page_allocator_v2` 分配，便于将来 BFS 回收）+ 低半 256 项继承 `init_tmp_table` + 高半 256 项挂 PDPT_high_half | D9/D10 |
| B9 | `init_init.cpp:309` | `mov cr3` **之后**才读 `((init_to_kernel_header_v2*)info_pbase)->logical_processor_count` | 必须**提前**到切换前读进局部变量。E2 之后 `info_pbase` 不可解引用 | D1/D2 |
| B10 | `init_init.cpp:263-372` 全段 | 切换后继续 `init_printk`：serial(PIO) 与 ringlog(映像内) 没事，**framebuffer 与 HPET 是 identity PA** | **无需 rebind**（D8 已结案）：FB/HPET 是 init 在 P1 里自己映射的低半 VA，被 P2 全量带走，E2 前后输出链用同一套指针 | D6/D8 |
| B11 | `init_init.cpp:77-105` Phase 1 | GOP/HPET 在 Phase 1 就写屏/读表，靠恒等映射 | MMIO 不在 DRAM 窗口 → **init 认领 P1/分区之后、初始化 GOP 之前自己映射**（现状顺序已按此收敛），不需要 loader 预映射 | D6 |
| B12 | `init_gop.cpp:104` `s_info.fb_vaddr = metainf->FrameBufferBase`（identity） | `fb_vaddr` = init 自己映射出来的 VA（不再直接用 `FrameBufferBase` 原值）；**没有 rebind** | D6/D8 |
| B13 | `kernel_mmu.cpp:129-155 / 342-408 / 78-98 / 105-113` | 页表页物理地址**当指针**用（`root_table`、`pdpt_base`、`pd_base`、`page_table_page_empty`、pgallocator free） | D1=恒等 ⇒ **一行不用改**，但要在契约里写死"恒等窗口必须覆盖所有 DRAM 页表页"；D1=任意 ⇒ 全类加 `window_vbase` 并逐处 `PHYACC_VA` | D1 |
| B14 | `kernel_mmu.cpp:141` + `phase_3a:220` | 单一 `kernel_mmu` + 全局 `g_va_alloc_base`（= `kernel_vaddr_top`，高半） | 拆 **两个实例 + 两套 arena**：`init_world`（adopt `read_cr3()` 根，只写 PML4[0..255]，I3 拒绝 ≥`0x8000_0000_0000`）/ `kernel_world`（写高半，PDPT 指向待产出的 PDPT_high_half） | D3 |
| B15 | `kernel_mmu::map()` 各级 | 高半 PDPT 由 `pgallocator` 懒分配 | kernel_world 的 `pml4_index ≥ 256` 必须**改用 PDPT_high_half 的对应页**，不许再新分配——这是"预铺"成立的技术前提 | D5 |
| B16 | `phase_3a.cpp:41-63、172-180` | `em->ramfs_base`、`kimg_pbase` 当指针；`owner->p_paddr = pa` | D1=恒等 ⇒ 不变。若要更卫生，可改 `virt_to_phys()`，但非必须 | D1 |
| B17 | `page_allocator_v2.cpp:75-80` | `mem_map = (page*)buf_phys` | D1=恒等 ⇒ 不变 | D1 |
| B18 | `init_linker_symbols.h` / `init.ld` | `INIT_BASE` 曾是加载地址 | 语义降级为**链接布局**；loader 不得拿 `INIT_IMAGE_SIZE` 当分配长度（用 phdr 实际跨度）；`base_kernel_address` 已改 canonical 分界（`init_v4.ld:55`） | D12 |

### C. kernel.elf

| ID | 位置 | 现态 | v4 应改 | 依赖 |
|----|------|------|---------|------|
| C1 | `KspacMapMgr_pagediretct_operate.cpp:45-46,72-80` | `kspace_up_half[256*512]` 在 `.bss`（1MB），`Init()` 用 `get_phyaddr_for_Kbss` 自取 | **收养 init 产出的 1MB PDPT**：`kspace_uppdpt_phyaddr` ← 资产；`kspaceUPpdpt` ← `(PageTableEntryUnion*)PHYACC_VA(pa)`；`.bss` 省 1MB | D5 |
| C2 | `exec_env_prepare.cpp:35-40` + `info_pkg_link.cpp` | `exec_env_prepare(pkg)` 直接 `pkg->magic` / `base + off` 解引用 **PA** | E2 之后 PA 不可解引用 → 见 D2（三种方案） | D2 |
| C3 | `mem_init.cpp:49-118` `bfs_delete_old_pagetable` | 从旧 CR3 BFS 整棵树，每页 `state_set(free)` | 挂载语义下必须**跳过 PML4E[256..511]**（I5）；且只回收"本进程账本里有主的页"，loader 建的页要先进账本（见 D4） | D4/D5 |
| C4 | `mem_init.cpp:275-322` `assets_remap` | 对每个 mem 资产 `Kspace_phyaddr_direct_map` 新建映射 | E3 后重挂的是**同一份 PDPT**：init 预铺过的条目会被再铺一次。必须定义"幂等复用 or 替换并回收"（D5） | D5 |
| C5 | `mem_init.cpp:334-349` | `old_cr3` 取自切换前 CR3 | 若 `kernel_tmp_table` 根是 init 新分配的页（建议），BFS 可回收它；若复用 loader 的根页，见 D9 | D9 |
| C6 | panic（`E4/E5`） | 无 `panic_table` 预铺代码 | 图里已有，代码零进度。本文**只登记不展开**（另一条线）；但 `kernel_lt_table` 的生产方式必须同时满足 panic 挂载 | D5 |
| C7 | `load_low_half_segments`（mem_init.cpp ~203-260） | 从 kernel 自身 phdr 取 ap_bootstrap 装低半 | E3 之后 kernel 低半自建；init 映像随之失映射。要确认 mem_init 之后不再有任何"回读 init 世界"的路径 | D10 |

---

## 三、新标准留白（决策点）

> 每条给：现象 → 后果 → 选项 → AI 建议。**建议不是结论**，等你拍板。

### D0　`kernel_lt_table` 到底是 PML4 还是 PDPT？

- 图：**PDPT_high_half**，256 页 / 1MB 物理连续，不是根。
- 草案 §一表格/§二 ASCII：把它画成一张**完整 PML4**（低半继承 init_tmp、高半长期）。
- 后果：形态不同，生产、挂载、BFS 跳过、panic 复用的代码全不同。
- 建议：**以图为准**（时间更晚、语义更细）。草案 §二 ASCII 改成"PDPT 挂载"视图。这条不定，C1/B15 无法动手。

### D1　init 的 DRAM 窗口：恒等（vbase=0）还是任意基址？

- 草案 `init_v4_init_tmp_table.md:6` 写 "identical_window：恒等映射窗口，基址 1GB 对齐，尺寸 dram_top"；
  但 `Init_v4_mmu_abi_draft.md` §五又说 "窗口 vbase 由 loader 选，经 bootinfo 传给 init"，并给了 `virt_to_phys` / `PHYACC_VA` 的通用形态。**两种说法并存**。
- 后果（决定性）：

  | 选恒等（vbase=0，[0x1000,dram_top)） | 选任意基址 |
  |---|---|
  | init 现有"物理指针直接解引用"**全部继续有效**（memory_map、loaded_files、gST/RSDP/XSDT、GOP、initramfs、mem_map 缓冲） | 这 30+ 处全部要 `PHYACC_VA` |
  | `kernel_mmu` 页表页指针**不用改** | `kernel_mmu` 全类要加窗口 |
  | 只需改 B1–B12/B14/B15（`&__init_*` 当 PA 的几处 + 4.5 的时序 + 双世界拆分） | 需要一场系统性的 PA/VA 清洗 |
  | 蹦床与窗口合一（loader 自身代码天然可译） | loader 还要额外为自己铺蹦床 |

- 建议：**选恒等**（保 `[0x1000, ...)` 的 null 洞，与 `phase_3b.cpp:318` 现状一致）。代价是"窗口基址运行时可变"这条 ABI 自由度放弃——但当前没有任何代码需要它。
- 若选恒等，请在契约里写死：**init_tmp_table 必须恒等映射 [0x1000, dram_top)，覆盖全部页表页与 bootinfo**。

### D2　内核入口怎么摸到信息包？（E2 一笔勾销后）

- 现象：`kernel_entry.asm:235-237` → `exec_env_prepare(rdi=pkg_pa)` → `link_init_to_kernel_header(pkg)` 直接解引用；`PhyAddrAccessor::Init`（`PhyAddrAccessor.cpp:19-21`）**要等读完 `phyaddr_window` 资产才有窗口基址**。而 E2 把 identity 从 `kernel_tmp_table` 删了 → pkg 不可解引用。
- 这是**鸡生蛋**：读包需要窗口基址，窗口基址在包里。
- 选项（本质只有两类：**多给一个寄存器** 或 **留一小块 identity**）：
  1. **RSI 传包 VA（窗口别名）**：init 在 4.5 里用 kernel_world 的窗口算 `pkt_va = phyaddr_window.vbase() + pkt_pa`，`iretq` 时放 RSI（RDI 保持 PA，兼容旧 ABI）。kernel 用 RSI 读包，读完不再需要任何 identity。改动最小。
  2. **RSI 传包 VA（映像别名）+ 包搬进映像**：给 `init_v4.ld` 加 `.pkt` NOLOAD 槽（32K），包在映像里，E2 保留映像映射 ⇒ `pkt_va` 天然可译，不依赖 `phyaddr_window` 资产的就绪顺序。代价：包的生命周期与"映像自裁"纠缠（自裁要圈出 `.pkt`）。
  3. **只给包的 8 页留 identity**：`kernel_tmp_table` 低半额外映射 `[pkt_pa, pkt_pa+32K)`，kernel 读完即弃。不动 ABI，但违反 E2 字面（"只映射映像本体"）。
- 建议：**选项 1**（最小改动；窗口别名在 E2 之后由共享 PDPT 保证有效）。若你想让入口对"资产顺序"零依赖，选 2。3 只在"坚决不改 ABI"时用。

### D3　两套世界与 arena：`g_va_alloc_base` 怎么分？

- 现状：一个 `kernel_mmu`、一个全局 `g_va_alloc_base`（`phase_3a:220` 设成 `kernel_vaddr_top`），GOP/HPET/GS/hdstacks/窗口**全都**在这一个 arena 里（高半）。
- 问题的两面：
  - init 自己的 MMIO 别名（Phase 1 之后的屏幕/时基）**不能**放高半（`init_tmp_table` PML4[256..511] 全空，I3 也禁止 init 写高半）。
  - kernel 资产映射**必须**放高半（`kernel_lt_table`）。
- 建议：`kernel_mmu` 加 `arena{base,limit,cursor,grow}` 与 `window_vbase`；实例化两个：`init_world`（adopt `read_cr3()` 根，arena = `[INIT_BASE+img, 32T+128T)` 之类，以 `init_arena_base` 起）、`kernel_world`（根自建，arena 从 `kernel_vaddr_top` 起）。这条同时把草案"待定④（`init_arena_base` 谁给）"逼出来：**建议 loader 给**（推导要扫三样东西，容易漏）。

### D4　loader 建的页表页没有账本（高危）

- 现象：`init_tmp_table` 的 PML4/PDPT/PD/PT 页由 loader `AllocatePages` 得到。`basic_allocator` 的 `reclaim_loader_and_boot_services()`（`pages_alloc.cpp:106-126`）会把 `EfiLoaderCode/Data` 全部翻成 `freeSystemRam`；而 `page_allocator_v2::init()` 只用 `freeSystemRam` 建账本 → **这些页在 init 眼里是空闲的**，随时可能被发出去当数据页，而 CR3 还指着它们。
- 现状为什么没事：v3 的根表与页表都在映像 `.data` 里，映像被自标记。
- 后果：随机页表破坏（而且是低概率、难复现的那种）。
- 选项：
  1. loader 在 bootinfo 里给 `init_pgt_pool{pbase,pages}`（它自己从一块连续区切），init Phase 2 立刻 `pages_set(init_tmp_property)`；
  2. init 从 `read_cr3()` 出发 BFS 走一遍自己的 init_tmp_table，把遇到的页表页标掉；
  3. loader 把这块内存留在 `EfiReservedMemoryType`（改类型不可靠，不推荐）。
- 建议：**1（显式）**，顺带解决 C3 里 BFS 回收"无主页表页"的记账前提。

### D5　预铺 vs 重铺：`kernel_lt_table` 与其下 PD/PT 的归属

- 现象：E2 之后 kernel 要靠 PDPT_high_half 里**已经铺好**的内核映像映射才能跑；而 `mem_init` 的 `assets_remap()` 会把同一批资产**再铺一遍**（`Kspace_phyaddr_direct_map`）。同一份 PDPT，两任主人。
- 连带问题：
  - kernel 重铺时若覆盖 PDPTE/PDTE，init 铺的 PD/PT 页**失去引用但仍被标 `kernel_pinned`** → 永久泄漏；
  - `bfs_delete_old_pagetable` 若只跳过 PML4E[256..511]，这些页也回收不到。
- 选项：
  1. **预铺只保证"跳得过去"**：init 只铺 kernel 的 4 个核心段（text/rodata/data/bss）+ GS/hdstacks 栈；kernel `assets_remap` 时对已存在条目做"校验并复用"，对精细 remap（hdstacks guard）做"替换 + 立刻回收旧页"。
  2. **init 全铺 + 移交页表池**：把"PDPT 下所有页表页"作为资产（区间清单）交 kernel，kernel 重铺时先 free 旧的。
  3. **init 只给 1MB PDPT 空块**（不铺内容），kernel 自己铺全部 —— **不可行**：E2 那一刻 kernel 入口就不可译。
- 建议：**1**，并写死一条纪律：*任何替换页表项的代码，必须负责把被替换掉的下级表页归还账本*。

### D6　Phase 1 的屏幕与时基：MMIO 不在 DRAM 窗口内

- 现象：GOP 帧缓冲与 HPET 是 MMIO（`EFI_MEMORY_MAPPED_IO`），**不在 `[0, dram_top)`**。loader 若只铺 DRAM 窗口，`init_gop.cpp`/`hpet_early.cpp` 第一条写屏/读表就 #PF。
- 两个子问题要分开拍：
  - **D6a 帧缓冲**：loader 手里已有 `GlobalBasicGraphicInfo`（它就是在传这个），顺手把 FB 按 WC 铺进 `init_tmp_table` 最自然。
  - **D6b HPET**：loader 只知道 gST/ACPI（EBS 前完全可读），要么它自己爬 XSDT 找 HPET 并按 UC 铺，要么 init 放弃 Phase 1 时基（Phase 2.5 再补）。
- 建议：D6a 由 loader 铺（恒等别名，`[FB, FB+size)`，WC）；D6b **也给 loader**（爬一次 RSDP→XSDT→"HPET" 表，逻辑与 `hpet_early.cpp:27-63` 一样，代码可平移）。这样 `modify_access` 彻底退休，B3 成立；同时 B11/B12 只剩"切换后 rebind"。
- 若不想让 loader 碰 ACPI：退路是 Phase 1 只开串口，屏幕与时间戳延后到 Phase 2.5，用 `init_world` 自己映射——但"从第一条 log 起不中断"的目标要打折。

### D7　bootinfo 指针语义矩阵（PA / VA）

- 现象：草案 §6 只加了 5 个新字段，**完全没说**既有指针字段在 v4 是 PA 还是 VA：
  `memory_map_ptr`、`loaded_files`、`loaded_files[].raw_data`、`pass_through_devices`、`pass_through_devices[].specify_data`、`gST_ptr`，以及 GOP 结构里的 `FrameBufferBase`、`RSDP->XsdtAddress`、`XSDT->Entry[]`。
- 现有消费点全部当 PA（`init_init.cpp:114-155`、`hpet_early.cpp:27-63`、`phase_3a.cpp:41`、`phase_3b.cpp:150-200`）。
- 若 D1=恒等 ⇒ 这些**保持 PA** 即可，但必须写成契约（否则下一版 loader 改成 VA 就炸）；若 D1=非恒等 ⇒ 逐个决定由谁转换。
- 建议：D1=恒等 + 契约表：

  | 字段 | 语义 | 由谁转换 |
  |------|------|----------|
  | `memory_map_ptr` / `loaded_files` / `pass_through_devices` | 包内 PA | init（恒等窗口直用） |
  | `loaded_files[].raw_data` | PA | init |
  | `pass_through_devices[].specify_data` / `gST_ptr` | PA | init |
  | `FrameBufferBase` / `XsdtAddress` / `XSDT entries` | PA | init（loader 已按 PA 写死） |
  | 新增 `init_image_pbase` | PA | loader |
  | 新增 `init_image_vbase` | VA（=32T） | loader（常量） |
  | 新增 `phy_window_vbase` | VA | loader |
  | 新增 `init_pgt_pool` | PA 区间 | loader（D4） |

  另外 `gST_ptr` 的定位值得一问：`init_protocal_v2_initelf_specification.md:168-169,219` 已计划"phase 4 之后移除"。既然 loader 在 EBS 前什么都能读，**建议 loader 直接把 `xsdt_pbase` + `hpet_pbase` 算好放进 bootinfo，`gST_ptr` 在 v4 彻底删除**——init 侧 `hpet_early` 与 Phase 2a 的爬表代码一起删。

### D8　4.5 之后的输出链（rebind 时序窗口）——【已结案：不复存在】

> 2026-10-27 拍板。本条的前提“E2 之后 init 的窗口 / MMIO 映射消失”随
> “P2 = P1 全量深拷贝”作废：init 自己在 P1 里按 WC / UC 映射的 FB / HPET
> 被 P2 一并带走，`init_printk` 的帧缓冲后端与 `now_ts_us()` 的 HPET 指针
> 在 E2 之后仍然有效。于是：
>   · **不需要** `InitGop::rebind()` / `hpet_rebind()`（B10 / B12 作废）；
>   · **不需要** `g_post_switch_locked` 那个“切换后到 rebind 之间禁止输出”的
>     时序窗口——没有窗口，就没有要拦的东西；
>   · 4.5-2/3/4 的日志照常打，不做任何静默期。
> kernel 侧 console / HPET 用的是 P3 高半里 kernel 自己的那份映射
> （`gop_framebuffer` / `hpet_mmio` 资产），与 init 的低半映射互不相干，
> 两边各用各的，不需要“对齐”。
> 原始提案（保留备查，已不执行）：
- 这不是"要不要改"的问题，是**必须有一个明确的时序**：
  1. 切换前：把 `logical_processor_count` 等要用的包字段读完（B9）；
  2. `mov cr3`；
  3. **第一件事**：`InitGop::rebind(iv.arch_info.Gop_vbase)` + `hpet_rebind(iv.arch_info.hpet_mmio.vbase())`；
  4. 之后才允许 `init_printk`。
- 建议：在 `init_fatal`/`init_printk` 里加一个 `g_post_switch_locked` 断言，切换后到 rebind 之间任何输出 = halt（把时序错误变成可诊断错误，而不是随机 #PF）。

### D9　`kernel_tmp_table` 根页归谁？

- 草案遗留"待定②：复用 `init_tmp_table` 根 or 新建 PML4 拷贝低半"。
- 【2026-10-27 结案】新建一页 PML4（`page_allocator_v2` 分配，`kernel_pgtable`
  记账），低半不再“拷 256 项”，而是由 `mmu_partition(P2 = *P1, &root, &rc)`
  这个深拷贝构造**按台账逐条重铺**（`kernel_mmu.h:192`），高半是 P3 私有。
- 旧的 loader 根页与低半页表页由 **DFS** 登记（D4 已结案，不再有 pgt_pool
  字段），init 在 E2 换表后【立即】DFS 旧根并 `pages_set(free)` —— 不是“等
  kernel BFS 一并回收”（kernel 的 BFS 从 kernel_tmp_table 出发，看不到
  init_tmp_table 那棵树）。
- 顺带：I2 的“256 次 store”作废，改由深拷贝构造承担。

### D10　E3 前对 init 世界的依赖清单要冻结

- 现象：E3 换到 kernel 自建根后，init 映像（32T）在整个系统里**不再有任何映射**。目前 mem_init 之后仍有 `PHYACC_VA(old_cr3)` 走读旧表（这是走物理窗口，没问题），但任何"回读 init 映像里的对象"都会炸。
- 已知 init 映像里的对象：`ring_log`（对象在 `.bss`，但已经有 `DmesgRing_handoff` 把 object **物理地址**交给 kernel，kernel 经窗口读活体——所以不能直接用 `&ring_log`，必须走 handoff。这条现状已经做对了）；`s_heap_bitmap`（不穿越）；资产注册表（已序列化进包）。
- 建议：写一张"init 映像内对象 → 穿越方式"清单，凡未登记的，E3 后一律视为不可达。顺带确认 `assets_remap` 里没有用 `INIT_BASE` 相关符号。

### D11　映像物理跨度必须落在单一描述符内？

- 现象：`page_allocator_v2::pages_set` 要求区间被 `freeSystemRam` 段**完整覆盖**，否则 `-1`（`page_allocator_v2.cpp:227-243`）；映像自标记是把整段 `[text, heap_end)` 一次性标（`:131-134`）。
- v4 的 loader 用 `AllocateAnyPages` 取整段连续物理：UEFI 保证一次分配不跨描述符，所以通常成立；但如果 loader 改成"分多次分配再拼"，就会跨段 → init Phase 2 halt。
- 建议：契约里写死"**一次 AllocateAnyPages 取整段**"，并在 init 侧把 `pages_set` 失败从"halt"降级为"按描述符分段标记"（更稳，但要小心空洞）。

### D12　`INIT_BASE` / `INIT_IMAGE_SIZE` 的 ABI 地位

- 现象：`INIT_BASE` 现在是 32T 链接基址；`INIT_IMAGE_SIZE`=16M 是**活动区预留上限**，不是加载长度。
- 建议：在 `init_linker_symbols.h` 与 `init_v4.ld` 注释里写死"仅链接布局，loader 不得据此分配"；loader 用 phdr 实际跨度。另：映像里还有 8K 的 guard 洞（物理页由 loader 分配、永不映射），它们的所有权/回收要跟映像一起交给 init（B4 的 `erase_pages` 顺带 free，属自然结果，但要确认 `pages_set` 覆盖）。

### D13　草案数字同步（低成本但会让下一读者踩坑）

- 需改：`init_v4_init_tmp_table.md` 的 `V_IMAGE_BASE=0x4000`、`I6 [0,16K) 不映射`（已随 32T 作废；若要保留 null 洞，应改为"窗口从 0x1000 起"）、`Kernel_lt_table` 形态（D0）、`§6 步骤 3d`。
- 建议：把我这份清单里**已拍板**的条目回写到该草案，未拍板的留在本文。

---

## 四、建议的落地顺序（每步都可独立验证）

| 里程碑 | 内容 | 验收 |
|--------|------|------|
| M0 | 拍 D0/D1/D7/D12（纯决策，无代码） | 本文勾选 |
| M1 | `init_v4.ld` 已在（32T/五段/guard） | `readelf -lW`：5 个 PT_LOAD，guard 各 4K 洞 |
| M2 | loader：A1/A2/A3 + D4 的 pgt pool + D6a/D6b 预映射 | 构造侧可自检：`readelf -lW init_v2.elf` 的段表与 loader 打印的落位/映射区间逐段对得上；**还不能启动**（见下注） |
| M3 | init：B1/B2/B4/B5/B6/B7（删恒等表 + 映像 PA 换算） | init 能走到 Phase 4；日志无 #PF；自裁区间正确 |
| M4 | init：B14/B15/B8/B9/B10（双世界 + I2 合成 + 4.5 时序） | `mov cr3` 后还能打印（rebind 生效）；Phase 4.5 全段日志 |
| M5 | kernel：C1/C2/C3/C4/D5 | `mem_init` 过；`bfs` 回收数合理；无泄漏（同态重启两次对比 `free_pages`） |
| M6 | panic（C6） | 预铺 `panic_table`，E4/E5 两态都能起 |

> M2 与 M3 之间系统**不可启动**（loader 期望 32T、init 仍要 identity）——这中间态不要合入主干；建议 M2+M3 同一个 commit。

---

## 五、要我下一步做什么（供你点菜）

1. 把 D0/D1/D7 的**建议方案**写成 `init_v4_init_tmp_table.md` 的更新版（draft），只写已拍板项；
2. 按 M2 写出 loader 侧 `init_tmp_table` 构造函数骨架（EDK2 代码，先不接构建）；
3. 按 M3 出 init 侧 B1/B2/B4/B5/B6/B7 的逐文件 diff（不动语义，只换算）；
4. 先写一个"页表记账自检"的 init 断言（D4 的兜底）：walk `read_cr3()`，若遇到的页表页在 `page_allocator_v2` 里状态为 free，直接 halt 并打印 PA——这个能立刻验证 D4 是否真的会炸。
