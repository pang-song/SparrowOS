# Init v4 — MMU / 页表 ABI 契约（draft）

> 状态：draft（设计讨论记录，随设计方决策可覆盖；落地以代码为准，不承诺过编译、过测试）
> 日期：2026-10-24
> 关联：`Init_v3_string_tag_container.md`（资产以名字为锚）、
> `Docs/Panic/panic_elf_draft.md`（panic.elf 地址空间）、
> `src/include/init/core_hardwares/nvme/nvme_platform.h`（平台契约）

---

## 缘起：两条独立需求，汇到同一个动作

### 线 1 — NVMe 移植把"VA/PA 必须分开"写进了平台契约

`nvme_platform.h` 的 `platform` 只暴露三件事，且明确写了"驱动不碰页表内部结构"：

| 接口 | 对平台的隐含要求 |
|------|------------------|
| `dma_alloc(bytes, align)` | 物理连续 + 全零 + CPU 可解引用，且要同时给出 `va` 和 `pa` |
| `va_to_pa(va, &pa)` | 允许"平台自己决定 VA 与 PA 的关系"，恒等只是其中一种实现 |
| `map_mmio(pa, bytes)` | 必须能把任意 BAR 映射成**独立 VA**（UC），并配对 `unmap_mmio` |

现态满足不了第三条：init 只有恒等映射（VA == PA），外加一张 8 MB 的静态页表
（`src/init/init_entry.asm:27`，占 `.data` 的 99.99%），`modify_access()`
（`src/init/core_hardwares/init_gop.cpp:12`）只能改 4K 页属性，
**给不出"另起一个 VA 的 MMIO 映射"**。也就是说平台契约只能被绑成"永远恒等"——
这正是设计方说的"小白脸"形态。NVMe 一来，这条路走不下去。

### 线 2 — panic.elf 规划要求"预建、冻结、可嫁接"

`Docs/Panic/panic_elf_draft.md` 已定：

- **D5**：panic 的 MMU 由 init.elf 经 KMMU **预建 + boot 冻结**（panic 时不能再分配）；
- **D8**：panic 高半**嫁接 kernel 高半 PDPT**；
- §4.1：panic 视角下 `[0, MAX_PHYADDR]` 是恒等段（WB/UC 按 memmap 分），
  64 TB 线性区放 panic 自己的四段。

一旦 `panic_table` 需要和 kernel 高半拼在一起，"内核高半必须是**单例**、
且与其它表的低半**不相交**"就从"实现细节"升级为硬约束。四张表必须提前命名、划定归属，
合成动作必须降到 PML4 粒度——这就是本文要声明的东西。

### 背景触发 — 固定加载地址已经付过一次代价

```
ad02f23  init.ld: INIT_BASE 0x100000000 → 0x101000000
         设计方反馈：固件更新后 0x100000000~0x100ffffff 被固件占用，为实体机过测试调整。
```

loader 用的是 `AllocatePages(AllocateAddress, p_paddr)`，撞上保留区只能失败、不会自己挪窝。
固定物理地址这条路已经证明不可持续，必须走物理活加载。

### 结论

两需求 + 一次踩坑，指向同一个动作：

> **init 的页表由 uefi_loader 从 UEFI memmap 现场构造（`init_tmp_table`）；
> init 自己只保留低半私有世界；内核高半做成单例（`kernel_lt_table`）；
> 两者在 4.5 靠 256 个 PML4E 合成 `kernel_tmp_table`。**

---

## 〇、设计方决策原文

> v4 时代的 init.elf 不但要加载 kernel.elf，而且得加载 panic.elf，在 x86_64 上就会有多个页表树，
> 在此我们先提前命名好相应的页表。
>
> - `init_tmp_table`：由 uefi_loader 准备的给 init.elf 使用的页表，直到 phase_45_finalize
>   里面那个专用的 cr3 shift 到 `kernel_tmp_table` 页表
> - `kernel_tmp_table`：是 init.elf 里面准备的 kmmu，也就是 phase_45_finalize 切换到的那个页表
> - `panic_table`：给 panic.elf 跳转准备的页表
> - `kernel_lt_table`：内核高一半页表单例
>
> 本文则是要声明 `init_tmp_table` 的契约：首先是构造全权交由 uefi_bootloader；
> 根据 x86_64 的契约，我决定 init.ld 的基址改成 16K 的现行基址开始，
> `[0,16K)` 刻意不映射作为空指针空洞。

补充决策（同日）：

1. **kernel.elf 侧 ABI 不变，依旧是高一半。**（跨生命周期的资产 VA 仍在内核高半；
   `x86_specify_init_to_kernel_info` 的 vbase 语义不动）
2. **`kernel_mmu` 是实例类，不是静态类。** 因此 `g_va_alloc_base` 变成成员变量，
   VA arena 随实例走；几张表可以由不同实例各自管理自己的 arena。
3. **窗口只要一个 DRAM WB 窗口。** 不建常驻 MMIO 大窗口；
   MMIO 映射由使用方适时 `map` 构建、用完 `unmap` 销毁。

> 命名统一说明：上一版草稿里的 `init_init` → `init_tmp_table`，
> `kernel_init` → `kernel_tmp_table`，`kernel_high_half_signle` → `kernel_lt_table`。

---

## 一、四张表的归属

| 表 | 生产者 | 使用者 | 字节空间 | 生命周期 | 可变性 |
|----|--------|--------|----------|----------|--------|
| `init_tmp_table` | **uefi_loader** | init.elf | 仅低半 PML4[0..255] | 入口 → 4.5 `mov cr3` | 只追加（`INIT_ARENA`） |
| `kernel_lt_table` | init（`kernel_mmu` 高半实例） | kernel.elf | 仅高半 PML4[256..511] | 入口 → 永久 | kernel 长期 CRUD |
| `kernel_tmp_table` | init（4.5 合成） | kernel.elf 早期 | 低半 ∪ 高半 | 4.5 → `mem_init` 建 `gKernelSpace` | 只读（发射台） |
| `panic_table` | init（故障前预冻结） | panic.elf | 低半（panic 镜像）+ 高半（复用单例） | panic 启动 → 结束 | 冻结 |

`kernel_lt_table` 的形态不是新发明：它就是现有 `KspacePageTable`
（`src/memory/arch/x86_64/KspacMapMgr_pagediretct_operate.cpp:45`，
`kspacePML4` 的 256 个 PML4E + `kspace_up_half[256*512]` 共享 PDPT 数组）
在 v4 里前移到 init 侧生产。**它本来就是"高半单例"：各进程地址空间靠复制这 256 个 PML4E 共享它**
（`AddresSpace.h:285` 的 `sharing_kernel_space()`）。v4 只是让同一机制多服务两个消费者：
`kernel_tmp_table` 和 `panic_table`。

---

## 二、结构关系

```
                       +-------------------------------+
                       |  PML4 (4 KiB)                 |
   init_tmp_table  --> |   [0..255]   init 自己的世界   |  loader 建；init 只追加
   (低半, 16K 起)      |   [256..511] 全空（必须）      |
                       +-------------------------------+
                                     |
                                     | 4.5: 拷入 256 个 PML4E（I2）
                                     v
   kernel_lt_table --> +-------------------------------+
   (高半, 单例)        |   [0..255]   继承 init_tmp     |  = kernel_tmp_table
                       |   [256..511] 内核长期高半     |
                       +-------------------------------+
                                     ^
                                     | 256 个 PML4E（同一单例）
                                     |
                       +-------------------------------+
   panic_table     --> |   [0..255]   panic 镜像 + UC 窗 |
                       |   [256..511] 同一内核高半单例   |
                       +-------------------------------+
```

`kernel_tmp_table` 与 `panic_table` 都不是"另一棵完整的树"，而是
**同一张 PML4 页 + 两个不相交的半区**：低半各自私有，高半都指向 `kernel_lt_table`。
于是合成动作永远是"拷 256 个 PML4E"，不是树拷贝，也不存在两棵树共享 PDPT 的归属歧义。

---

## 三、不变量

> 这几条是 v4 的硬契约，落地时要有对应的断言/编译期检查，不能只靠注释。

```
I1  低半归属：VA < 0x0000800000000000  ⇔  PML4[0..255]  ⇔  init/panic 私有世界
    高半归属：VA ≥ 0xFFFF800000000000  ⇔  PML4[256..511] ⇔  kernel_lt_table 独占

I2  合成：kernel_tmp_table.PML4[256..511] := kernel_lt_table.PML4[256..511]
    即 256 次 store；禁止在任何一张表里"重建/重映射"内核高半。

I3  区段纪律：init 侧通用 mapper（kmmu / arena / map_mmio）一律拒绝
    vaddr ≥ 0x0000800000000000。内核高半只能由 kernel_lt_table 实例写。

I4  无恒等：init 不以 VA==PA 为前提。所有物理访问经唯一的 DRAM WB 窗口，
    所有 PA↔VA 换算经 virt_to_phys()/phys_to_virt()。

I5  回收作用域：`bfs_delete_old_pagetable()` 只回收 PML4[0..255] 子树 + 根页；
    PML4[256..511] 属 kernel_lt_table，永不随"旧表"回收。
    （今天 `src/arch/x86_64/boot/mem_init.cpp:349` 是整棵树删除，必须改）

I6  空指针洞：[0, 16K) 在任何一张表里都不映射；init.ld 的 V_IMAGE_BASE = 0x4000。
```

`I1` 里唯一的"常量"是 bit47 的 canonical 分界——它不是设计选择，是 x86_64 的架构事实。
窗口基址、arena 基址、镜像物理基址全部运行时决定，不写进 ABI。

---

## 四、kernel_mmu 实例化与 VA arena

`kernel_mmu` 已经是实例类（`root_table` / `pgallocator` / `map()` / `unmap()` 都是成员），
只是 VA 分配还挂在全局：

```cpp
// src/init/init_init.cpp:64   va_alloc()
// src/init/phase_3b.cpp:17    va_alloc_up() / va_alloc_up_off()
extern uint64_t g_va_alloc_base;              // <- 变成员
// src/init/phase_3a.cpp:220   g_va_alloc_base = align_up(kernel_vaddr_top, 0x200000);
```

改为：

```cpp
struct va_arena_t {
    vaddr_t base  = 0;      // 由构造方决定（loader 传 / align_up(kernel_vaddr_top)）
    vaddr_t limit = 0;      // 低半 = 0x0000800000000000；高半 = 0x0001000000000000
    vaddr_t cursor = 0;
    bool    grow_up = true;
};

class kernel_mmu {
    va_arena_t arena;       // 每实例一套
    ...
    vaddr_t alloc_up  (uint64_t size, uint8_t align_log2);
    vaddr_t alloc_down(uint64_t size, uint8_t align_log2);
    vaddr_t alloc_off (uint64_t size, uint8_t align_log2, uint64_t pa_off); // GOP 别名
};
```

实例划分：

| 实例 | root | arena | 用途 |
|------|------|-------|------|
| `init_world` | `init_tmp_table`（`read_cr3()` 自取，零 ABI） | 低半，`base` 由 loader 在 bootinfo 里给 | init 自己的窗口 / MMIO / 临时映射 |
| `kernel_world` | `kernel_lt_table` 的 PML4 | 高半，`base = align_up(kernel_vaddr_top, 2M)` | 内核段 / GS / hdstacks / 内核窗口 / MMIO |
| `panic_world` | `panic_table` 的 PML4 | 低半 | panic 镜像 / UC 窗 / 预留 DMA |

> `read_cr3()` 自取根表：不需要 loader 传表地址，也不需要新 ABI。

---

## 五、物理访问窗口契约

**一个世界 = 一个 DRAM WB 窗口**，覆盖 `[0, dram_top)`，`pbase = 0`：

```cpp
extern vaddr_t main_window_vbase;                      // 沿用既有命名，改为实例/世界级
#define PHYACC_VA(pa)   (main_window_vbase + (uint64_t)(pa))
uint64_t virt_to_phys(const void* va);                 // = NVMe platform::va_to_pa
void*    phys_to_virt(uint64_t pa);                    // = PHYACC_VA
```

- **init 的窗口**：由 loader 建在 `init_tmp_table` 的低半，vbase 由 loader 选，
  经 bootinfo 传给 init。init 拿到后填入 `main_window_vbase`。
  这样"窗口基址"从第一天起就是运行时值，不是 ABI 常量。
- **kernel 的窗口**：沿用 `Kspace_phyaddr_access_window`（`src/init/phase_3b.cpp:250`），
  由 `kernel_world` 实例在高半分配，ABI 不变。
- **MMIO 不建常驻大窗口**：`map_mmio(pa, bytes)` = `arena.alloc_up()` + `map(UC)`，
  返回真 VA；`unmap_mmio()` = `unmap()` + 归还 arena。
  `modify_access()`（`src/init/core_hardwares/init_gop.cpp:12`）、
  `_low_4gb_pte_arr` / `pdpte_arr`（`src/init/init_entry.asm:27`）随之整体退休。
- **GOP framebuffer**：走 `map_mmio`（WC），不再靠 8MB 恒等表的 per-4K 改属性。
- **HPET**：同上，`map_mmio` 返回 UC VA，`hpet_early.cpp` 的裸 PA 解引用改为窗口/映射解引用。

`virt_to_phys` 同时服务三件事，所以它必须在 phase 1 之前就可用：

```cpp
if (in_image(va))  return init_image_pbase + (va - V_IMAGE_BASE);   // bootinfo 字段
if (in_window(va)) return va - main_window_vbase;                   // 窗口 pbase = 0
return 0;                                                           // 不可翻译
```

它替掉现在 ~10 处"`&__init_*` 当物理地址用"的隐式前提：
`init_init.cpp:144/145/288/289`、`page_allocator_v2.cpp:131/132`、`phase_3b.cpp:89`。

---

## 六、uefi_loader 契约（`init_tmp_table`）

构造顺序（全部在 `ExitBootServices` **之前**完成，否则 `AllocatePages` 不可用）：

```
1. 解析 init.elf 的 PT_LOAD → 选一块连续的任意物理区间 P（AllocateAnyPages）
   （不再 AllocateAddress，彻底摆脱 0x101000000 这类固定值）
2. 从 gBS 取内存描述符 → 求 dram_top
3. 建 init_tmp_table（只用 PML4[0..255]）：
   a. [0x4000, 0x4000 + image_size) → P            WB，按段 RX / RW
   b. [0, dram_top)                 → loader 选的 VA  WB   ← DRAM WB 窗口
   c. bootinfo 页                    → loader 选的 VA  WB
   d. [0, 0x4000)                   → 不映射（I6）
4. 填 bootinfo 新字段（见下），rdi = bootinfo 的 **VA**（不再是 PA）
5. ExitBootServices
6. mov cr3, init_tmp_table.root_pa；jmp e_entry（V=0x4000 起）
```

`BootInfoHeader` 新增（或并入既有 `parameter_area`，二选一，见待定）：

| 字段 | 语义 |
|------|------|
| `init_image_pbase` | init 镜像实际物理基址 P |
| `init_image_vbase` | 镜像链接基址（0x4000） |
| `phy_window_vbase` | loader 为 init 选的 DRAM WB 窗口 VA |
| `phy_window_pbase` | 0（恒为 0，保留字段明确语义） |
| `phy_window_size` | `align_up(dram_top, 2M)` |
| `init_arena_base` | init 低半 arena 的起点（loader 用过的最高 VA 之后） |

> 注：`INIT_BASE`/`INIT_IMAGE_SIZE`（`init.ld`）从"加载地址"降级为"链接布局"，
> 并且 `init.ld:6` 的 `base_kernel_address = INIT_BASE` 必须改掉——
> `util.cpp:144` 的 `is_addr_kernel_address()` 是 `addr >= &base_kernel_address`，
> V 改成 16K 之后这个判据会把一切都判成内核地址。应改为 canonical 分界 `0x0000800000000000`。

---

## 七、4.5 合成与回收作用域

```cpp
// phase_45_finalize
phyaddr_t klt_pml4_pa = kernel_lt_table.pml4_pa();        // 高半单例
PageTableEntryUnion* tmp = (PageTableEntryUnion*)PHYACC_VA(kernel_tmp_table_pa);
PageTableEntryUnion* klt = (PageTableEntryUnion*)PHYACC_VA(klt_pml4_pa);
for (int i = 256; i < 512; ++i) tmp[i] = klt[i];          // I2：256 次 store
asm volatile("mov %0, %%cr3" :: "r"(kernel_tmp_table_pa));
```

`kernel_tmp_table_pa` 有两种实现（见待定 ①）：直接复用 `init_tmp_table` 的根页，
或新分配一张 PML4 页拷贝低半 256 项。两种都满足 `I2`，差别在根页归属。

回收（`I5`）：

```
mem_init 切到 gKernelSpace 后：
  只 BFS 回收 kernel_tmp_table 的 PML4[0..255] 子树 + 根页（若根页属 init）
  PML4[256..511] 一律跳过（kernel_lt_table 长期存活）
```

---

## 八、panic_table

合成机制与 `kernel_tmp_table` 完全一致（`I2`）：

```
panic_table = panic_image（低半）∪ kernel_lt_table（高半）
```

区别在**时机构造**：panic 路径不能分配内存，所以 `panic_table`
必须在故障发生前预冻结。NVMe 平台的 `map_mmio(UC)` 与 DMA 预留区
（`nvme_platform.h` 注释里的 "预冻结的 UC 恒等窗 + 预留 DMA 区"）
也在这时写死进表里。

若 panic 保留 UC **恒等**窗，则 panic 镜像的 V 必须避开该恒等区间
（建议放在 `dram_top` 之上的低半空档，运行时算，不写死）；否则低半的
`[0,dram_top)` 会被"镜像映射"和"恒等映射"两个含义争用同一个 VA。

---

## 九、待定（需设计方拍板）

1. **`kernel_lt_table` 的 backing 谁分配？**
   方案 A（推荐）：init 用 `kernel_world` 实例产出（root + 1MB 共享 PDPT 数组都从
   `page_allocator_v2` 拿），作为持久资产交给 kernel；`KspacePageTable::Init`
   改为"收养"（`kspace_up_half` 从静态 `.bss` 变成收养指针，顺带省掉 kernel.elf 1MB .bss）。
   方案 B：kernel 自建（现状），那 `kernel_tmp_table` 的高半在 4.5 后必须整体移交/回收，
   多一次全树所有权转移。

2. **`kernel_tmp_table` 的根页复用还是新建？**
   复用（`read_cr3()` 那张）→ 少一页、无共享；新页 → 归属更单纯，但低半子树被两张表共享，
   回收时序要写清。

3. **bootinfo 新字段 vs `parameter_area[512]`。**
   正式字段 + version bump 更可读；`parameter_area` 不动 ABI。倾向前者。

4. **`init_arena_base` 由 loader 给还是 init 自己推导？**
   推导 = `max(image_end, window_end, bootinfo_end)`，少一个字段；
   loader 给 = 显式，且 loader 以后若多映射了什么也不会踩。

5. **panic 是否保留 UC 恒等窗**（影响 panic 镜像 VA 的选址策略）。

---

## 十、与现有代码的差异清单（落地时逐条改）

| 位置 | 现状 | v4 |
|------|------|----|
| `src/init/init_entry.asm:27` | 8MB 静态页表 + `mov cr3, root_table` | 删；CR3 由 loader 建 |
| `src/init/init_entry.asm:144` | `_init_entry` 自建 CR3/GDT/IDT | 只做 GDT/IDT（V 上已可寻址） |
| `init.ld:3` | `INIT_BASE = 0x101000000` | `0x4000`，`[0,16K)` 不映射 |
| `init.ld:6` | `base_kernel_address = INIT_BASE` | canonical 分界 |
| `init/kernel_mmu.cpp:141` | 构造时自建根表 + 全量 identity | 收养 loader 根表；不再铺 identity |
| `init/phase_3a.cpp:220` | `g_va_alloc_base = kernel_vaddr_top` | `kernel_world.arena.base` |
| `init/phase_3b.cpp:250` | 高半窗口 | 保留（kernel 世界） |
| `init/core_hardwares/init_gop.cpp:12` | `modify_access` 改 4K PTE | `map_mmio` + `unmap_mmio` |
| `init/util/hpet_early.cpp` | PA 直接解引用 | 窗口 + `map_mmio` |
| `page_allocator_v2.cpp:131` 等 | `&__init_*` 当 PA | `virt_to_phys()` |
| `arch/x86_64/boot/mem_init.cpp:349` | 整棵树 BFS 回收 | 只回收低半 + 根页（I5） |
