# panic.elf 设计草案

> 状态：**draft / 加工中**（2026-09-24 细化第 1 轮）
> 溯源：`Docs/init_v2/initelf_world_measurement_and_handoff.md`（init.elf 定位与交接）、
> Linux `kexec`/`kdump`（crash kernel 对照）、`src/init/kernel_mmu.cpp`（KMMU 现状）。
>
<!-- 审慎不落地的记录。状态：draft，不承诺过编译、过测试。升级 spec 需过编译+测试+冷却。
     本节约定：每条决策标 [已定] / [待定] / [已否]；[待定] 项即设计方待拍。 -->

---

## 0. 原始动机（原文保留，勿改）

<!-- 以下是本轮细化前的原始段落，逐字保留，供溯源。 -->

panic.elf草案
为什么想出要panic.elf单干设计：在与网页端ds以“想到一个不良定义问题，话说操作系统内核触发了panic状态的时候如何圈定一个可信设施基底，很明显不能设计为什么都不可信，但是若什么都不可信，那么信息dump工作就没法开展了”的提示词提问的时候提出了TCB这个概念，遂让我意识到了kernel.elf发动panic一般都是说明内核不知道自己哪个地方可能出现了不可信的腐坏，比如内存元数据一致性违背/调度器的断言触发/内核态#PF,#GP,#DF，#UD等等等等，更何况x86_64这个ISA的MMU不可关闭性，而MMU的TCB后可能根本不可信，你检查也得通过PHYACC_VA的窗口，但是成疑，所以说不如直接架构上直接跳到一个panic.elf,跳出kenrel.elf的废墟
接下来申明的是init.elf的架构设计草案，首先是panic.elf是initramfs.img中被打包的，由init.elf加载的一个可执行文件。为什么给init.elf，很明显是因为init.elf是短的专用的加载器，复用很多加载kernel.elf的逻辑，其二是架构简单，出现腐坏概率小（不然在一个已经腐坏的kernel.elf上加载panic.elf想想就觉得可笑）
很明显init.elf已经把kmmu练得炉火纯青，kernel.elf都是解包开溶解加载的，panic.elf也不例外，由是我来设计init.elf给panic.elf准备的MMU规划，在x86_64 level4页表下，panic.elf从虚拟地址视角看，[0,MAX_PHYADDR]是恒等映射段，不过是要init.elf传给的空闲内存+acpi内存是WB,其它统统都是UC(你猜不到PCIe的解码空间会如何变态)（注意，这里完全靠页表的那三个位控制缓存策略，是用页表控制缓存策略，肯定不是1GB粗粒度）,64TB线性地址是一连串的panic.elf的.text/.data/.rodata/.bss四段,很明显是WB

---

## 1. 一句话

`panic.elf` = 当**内核执行环境不可信**时，**放弃 kernel.elf 的地址空间**，跳进一个由 init.elf **预建、冻结、可度量**的独立地址空间，
在那里用自己的 MMU / 栈 / 驱动完成**现场打捞与取证**的独立二进制。

**核心事实（架构成立的关键）**：x86_64 长模式 MMU 关不掉，但 **`mov cr3` 是纯加载——它不读页表**。
→ 所以不需要去"校验"那个可疑的 MMU TCB，**换掉它**即可。逃逸口廉价，且不依赖可疑的 MMU 元数据。

---

## 2. 决策记录

| # | 项 | 决策 | 状态 |
|---|----|------|------|
| D1 | 加载者 | **init.elf**（与 kernel.elf **平等加载**；panic.elf 打包进 `initramfs.img`） | [已定] |
| D2 | 交付时序 | init.elf 加载两者 → **执行流走 kernel.elf** → kernel 触发 panic 时**跳 panic.elf** | [已定] |
| D3 | 地址形态 | **固定地址（非 PIE）** | [待定] |
| D4 | 地址空间 | panic.elf 跑在**自建 CR3**（不继承 kernel 的页表） | [待定] |
| D5 | MMU 构建者 | **init.elf** 经 KMMU 预建 + boot 冻结 | [已定] |
| D6 | 缓存策略 | 空闲内存+ACPI = **WB**；其余 = **UC 兜底**；framebuffer = **WC** | [已定] |
| D7 | 页粒度 | 由 **KMMU 状态机自动融合** 1GB→2MB→4KB | [已定] |
| D8 | 高半用途 | 留空 → 校验 kernel MMU 后**嫁接 kernel 高半 PDPT** | [待定：Raven 建议 v1 砍掉，留空即 fail-closed] |
| D9 | MTRR | **不动它**（2026-09-24 决定） | [已定] |

### D3 说明（固定地址 vs PIE）

- panic 时**跑不了加载器** → PIE 必须 boot 期预重定位 → **在 init.elf 里塞重定位器**，与 D1 的理由（"短/专用/简单/低腐坏"）直接矛盾。固定地址**零重定位代码**。
- PIE 的"run anywhere"**非目标**：D4 有自建 CR3 时，VA→PA 完全自控。
- **宿主可测性不靠产物是 PIE**：另编一份 host 版跑测试台即可（存量先例：`kshell_v2_framework_test`、`init_bcb_juvenile_test`）。
- **反例（诚实记录）**：Linux `purgatory` 是 **PIC**（`arch/x86/purgatory/Makefile`：`-fpic -fvisibility=hidden -mcmodel=small`）+ 加载施加重定位（`arch_kexec_apply_relocations_add`）。**原因**：kexec 复用通用 bzImage、加载地址运行时才定。**SparrowOS 不同**（专用二进制 + 预留区 boot 时切定）→ 不需要。
- **`if`（记录）**：若将来 panic.elf 落点需 boot 时动态决定 → 须把 PIC + 重定位捡回来。

---

## 3. 为什么加载者必须是 init.elf

1. **init.elf 是短的专用加载器**，复用大量加载 kernel.elf 的逻辑。
2. **架构简单 ⇒ 腐坏概率小**。在已经腐坏的 kernel.elf 上加载 panic.elf = 荒唐。
3. **init.elf 在物理上不留长驻代码**（"临时测量员"：测量 → 打包 `init_to_kernel_header` → 自裁），
   其唯一使命就是准备世界 → **它天然是"预建 panic.elf 地址空间"的最佳位置**。
4. **交接通道已存在**：`init_to_kernel_header` 已有 `movable_file_entry_t`（`symtable_file`）、
   `pass_through_*`、`arch_specify` 等一等字段 → panic.elf 的资产描述**套同一 idiom 追加一段即可**，零新机制。

---

## 4. MMU 规范

### 4.1 地址空间布局（4 级页表）

```
低半（PML4E[0] 起）
  [0, MAX_PHYADDR]        恒等映射段
                          ├─ 空闲内存 + ACPI 内存   → WB
                          └─ 其余（含未知 PCIe 解码）→ UC 兜底
  [64TB, …)               panic.elf 自身四段 .text / .rodata / .data / .bss → WB
高半                      留空（D8：预留嫁接）
```

### 4.2 待定项（本轮审出）

- **[BUG] 恒等窗与自身段会撞**：`[0, MAX_PHYADDR]` 与自身段基址 `64TB` 在 MAXPHYADDR ≥ 47 时**重叠**
  （46 位时紧邻，擦边）。→ 建议：**自身四段搬去高半**（若 D8 砍掉嫁接，高半正好空出），
  低半纯恒等（物理视图）、高半放自身映像，零重叠且不再依赖 MAXPHYADDR。
  > 2026-10-24 补注：**"运行时算镜像 V" 与本文件 D3（固定地址/非 PIE）冲突**，
  > 该建议已撤回。镜像 V 必须是链接期常量；选址与"是否保留恒等窗"现挂在
  > `Docs/abi/pagetable_world_switch_contract_draft.md` §8.2 / §十-3 一并裁决。
- **trampoline 必须留在低半恒等窗内**：切 CR3 那一刻，kernel 的 CR3 **也**必须映射它（否则指令流断）。
- **MAXPHYADDR 应取自 `CPUID.80000008:EAX[7:0]`**，不要用 `pgtable45.h` 里假设的 `PHYS_ADDR_WIDTH = 52`。
  窗宽直接决定页表体积（见 4.5）。

### 4.3 缓存策略落点

| 区间 | 类型 | 依据 |
|------|------|------|
| 空闲 RAM / ACPI 内存 | **WB** | 打捞读取、DMA 一致性 |
| 未知区（PCIe 解码等） | **UC 兜底** | UC 对任意地址安全，WB 对非 RAM 是错的 |
| NVMe BAR（doorbell / 寄存器） | **UC** | 设备 MMIO |
| **GOP framebuffer** | **WC** | ⚠️ 不是 UC。UC 逐像素填充慢到不可用；WC 是 framebuffer 常规选择 |
| panic.elf 自身四段 | **WB** | 代码/数据 |

- **WC 可用**：`DEFAULT_PAT_CONFIG = 0x0407050600070106`（`src/include/memory/memory_base.h`），
  `IA32_PAT` 已在 `src/init/init_entry.asm:152`、`src/arch/x86_64/boot/kernel_entry.asm:156,216` 写入。
- **PAT 位位置已正确区分**：`pgtable45.h` → `PTE.PAT_BIT = 7`，`PDE/PDPTE.PAT_BIT = 12`（大页 bit12 / 4KB bit7）。

### 4.4 粒度融合

**KMMU 已内建**，勿重复造：

- `src/init/kernel_mmu.cpp` `vm_interval_to_pages_info` / `split_vinterval_to_pages`：
  状态机优先 **1GB → 2MB → 4KB**，门控 `(VA % size == 0 && PA % size == 0)`；1GB 跨 PDPT 有循环。
- 入口：`make_entry(pbase, vbase, size, pgaccess access, const char* name, flags)` → `map()`。
- `cache_strategy_t`（`memory_base.h`）→ `cache_strategy_to_idx()` → 该区间的 PWT/PCD/PAT 三位。

### 4.5 KMMU 使用约束（读码得出，务必遵守）

1. **分类由调用点给**：`pgaccess.cache_strategy` 是**输入**；KMMU 不决定"哪段 RAM / 哪段 MMIO"。
   → 区间清单仍需调用方提供（接 §4.6）。
2. **区间必须不重叠且预先分区**：
   - `map_4kb` 在 `pde.pde.present` 已真（如那里已是 2MB 大页）时**不拆分**，
     直接把大页的地址字段当 PT 基址 → **静默写进错误物理页**。
   - `unmap` **尺寸严格**（不匹配返回 `-7 页大小不匹配`；未映射返回 `-6`）。
   → **不能"先铺一整段 UC 大区间、再往里 map WB 岛"**；**先算分区、每段只 map 一次**。
   （好处：顺带消除"同物理页双映射 + 缓存类型冲突"隐患。）
3. **size 要给对**：1GB 页表体积 ∝ 窗宽。按 52 位（4PB）≈ **32MB 页表**；按真实 46 位 ≈ **528KB**。
4. **MTRR 不在 KMMU 管辖内**（D9：暂不动）。**已知缺口，记录在案**：
   固件 MTRR 的 UC 会**压过** PAT 的 WB，可能把 RAM 的 WB 悄悄变 UC / 把 MMIO 的 UC 变 WC。
   → 计划：**boot 期审计固件 MTRR 表**（只读，不改）。

### 4.6 区间清单的来源（建议）

init.elf **开机枚举 PCIe**（存量能力）→ 把 **BAR 窗口冻结成表** → 与冻结的 RAM/ACPI 地形一起，
逐条 `make_entry` 甩给 KMMU。→ "猜不到 PCIe 解码"被替换为"**枚举出来的真值**"，比 blanket 猜更硬。

---

## 5. 切换与交接

```
kernel TCB-0（四条指令量级）:
   填 handoff struct  →  mov cr3, <panic_cr3_pa>  →  mov rsp, <panic_stack_va>  →  jmp <entry_va>
```

必守细节：

1. **切 CR3 前清 `CR4.PGE`**：PGE 开着时 **global TLB 条目不随 CR3 重载刷新** → kernel 脏映射残留。
   Linux 实证：`arch/x86/kernel/relocate_kernel_64.S:103` `andq $~(X86_CR4_PGE | X86_CR4_LASS), %r12`。
2. **CR4 定态要留 `PAT`**（Linux 把 CR4 清到只剩 `PAE|LA57`，因为它只搬 RAM；
   panic.elf 要写 NVMe doorbell → **必须留 PAT**）。同时 `CR0.WP=1`（自身 RO 才生效）。
3. **PCID 的 no-flush 位（CR3 bit63）必须为 0**，否则 TLB 不刷。
4. **取指连续性**：`mov cr3` 后的下一条指令必须在**两套 CR3 里映射到同一 VA→PA** → trampoline 放恒等窗（§4.2）。
5. **入口自校验**：panic.elf 首条指令读回自身映像的 CRC / build_id，不符 → **退 kernel TCB-0（纯文本 + hlt）**。
   （对照：Linux purgatory 入口校验 SHA-256，不符即 `for(;;);`，`arch/x86/purgatory/purgatory.c`。）
6. **兜底**：kernel 内那条最小 panic 路径**要保留**，作为 handoff 失败的 fallback。
7. **panic.elf 自身 fault**：需自带 IDT/IST（否则一次 #PF 就死在它手里）；#MC / 硬件级故障 own-CR3 也救不了 → 归 TCB-0。

---

## 6. handoff struct（待定稿）

boot 期由 init.elf 建（结构定型），panic 时由 kernel 填（内容）。

```
magic / version
panic_seq / build_id            ← 可辨识、度量
kernel_final_state
CR3 (崩溃内核的)                ← 宿主离线做 VA→PA 翻译用（见 §7）
suspect_mask                    ← provenance
内存地形（冻结的 RAM/ACPI 区间）
MMIO 窗口表（BAR/ECAM）
dmesg ring 基址 + 长度
regs 快照（可选，也可只放 kernel TCB-0 能给的）
panic.elf 资产：{cr3_pa, entry_va, stack_va+size, image_crc}
```

参考：kdump 的 `elfcorehdr`（内存地形 + CPU 拓扑）+ `vmcoreinfo`（"如何解读我"的 schema），
**二者都在正常开机由健康的 first kernel 建好** → 对应"boot 冻结内存地形/描述符"。

---

## 7. 与 Linux kdump 的对照

| kdump 元素 | panic.elf 对应 |
|---|---|
| first kernel | kernel.elf |
| capture / crash kernel + initrd | **panic.elf**（init.elf 平等加载） |
| `crashkernel=` 预留区 | init.elf `probe_keep` 从最干净端切的保留物理区 |
| `elfcorehdr`（内存地形/CPU 拓扑） | handoff struct 的内存地形段 |
| `vmcoreinfo`（解读本内核的 schema） | handoff struct 的 build_id / 版本 / CR3 |
| `relocate_kernel`（新建恒等页表 + 切 CR3） | 自建 CR3 + 恒等窗（§4） |
| purgatory（SHA-256 自校验） | trampoline（入口 CRC 自校验） |
| `/proc/vmcore` + makedumpfile | panic.elf 的打捞出口 + 宿主解码链 |

**时点对照（关键）**：crash kernel 与描述符 = **正常开机时装载/建好**；vmcore 文件 = **崩溃后**由 capture kernel 生成。
→ panic.elf 与其资产也应在 **boot 期**准备完毕。

**VA→PA 翻译放宿主**：kdump 的 dump 含内存 + 崩溃内核 CR3，宿主离线翻译。
→ **panic.elf 保持纯物理访问，不做 VA 翻译**；这也是 D8 建议砍掉"高半嫁接"的理由。

---

## 8. TCB

分层 / 黑名单 / provenance 落点：`Docs/Panic/PANIC_TCB.md`（**待建**）。
panic.elf 的意义 = 把 kernel 的 TCB-1..5（dmesg/QR/NVMe/eth）**整体搬出 kernel 的怀疑域**。

---

## 9. 风险与开放问题

- [ ] **D3**：固定地址 vs PIE —— 待拍（Raven 建议固定地址）。
- [ ] **D4**：自建 CR3 的构建者 = init.elf（建议）还是 kernel 早期（须 boot 冻结 + 度量）。
- [ ] **D8**：高半嫁接 —— v1 砍掉？留空（fail-closed：kernel VA 解引用立刻 fault，不静默读垃圾）。
- [ ] **§4.2**：自身四段是否搬高半（消除与恒等窗的重叠）。
- [ ] **§4.5.2**：分区算法（不重叠）——谁算、在哪算、如何保证。
- [ ] **设备化规模** ⚠️：panic.elf 要装 **NVMe 轮询 + PRP 构造 + GOP 渲染 + i8042 轮询 +（将来）net_broadcast**
      → **它是一个 mini-OS**。**必须分阶段**：先 NVMe dump，后 net_broadcast。
- [ ] **MTRR**（D9 暂不动）：boot 期只读审计固件 MTRR 表。
- [ ] **panic.elf 自身 IDT/IST**：scope 与最小集。
- [ ] **策略树**：KVM/TCG 下是否像 `panic_qr_self_parse_draft.md` §6 那样直接禁用 panic.elf（serial/host gdb 接住）？

---

## 10. 关联文档

- `Docs/Panic/panic_nvme_dram_dump_draft.md` — panic.elf 的第一个重型消费者
- `Docs/Panic/panic_qr_dmesg_dump_draft.md` / `panic_qr_self_parse_draft.md` — 快信道与自解析
- `Docs/init_v2/initelf_world_measurement_and_handoff.md` — init.elf 定位与 `init_to_kernel_header`
- `src/init/kernel_mmu.cpp` — KMMU（自动融合；§4.5 约束来源）
- `src/include/arch/x86_64/abi/pgtable45.h` — 页表项位域（PAT_BIT 大页 bit12 / 4KB bit7）

---

## 11. 屏幕交接（2026-10-30 落地；TCG 三场景 + 截图已过）

panic.elf 在实体机上没有串口可看，**转储进度只能看屏幕** → 屏幕是 panic 世界的
一等出口，不是"锦上添花"。落地方针：**交接数据，不交接代码**。

### 11.1 bbs（版本 2）新增三字段

| 字段 | 语义 | 生产者 |
|---|---|---|
| `kernel_dot_matrix_width_base` | `unifont_width` 的 PA（1 bit/码点，8 KiB） | init phase 4 |
| `cell_matrix_arena` | `shell_screen_t::cell_matrix` 的空间（WB，恒等映射） | init phase 4 |
| （既有）`screen` / `gop` / `kernel_dot_matrix_base` | 几何 / 帧缓冲映射 / 字形位图 PA | init phase 4 |

### 11.2 字库：借 kernel.elf 的 .rodata，不拷贝、不加 blob

- 符号：`unifont_plane0`（2 MiB，32 B/码点）、`unifont_width`（8 KiB）。
- 定位链：kimg ELF 的 `.symtab`（带 `st_size`，可与 `unifont_embed.h` 常量对账）
  → **按段账本换算 PA**（kernel 四段是各自独立分配的，VA→PA 没有线性关系）
  → 恒等 WB 映射进 panic_table。
- 两块在 `.rodata` 里连排：plane0 的映射常已覆盖 width 的起始页，故 width 只补
  "没被盖住"的尾巴（KMMU 对重叠区间直接报错）。
- **不引入魔数头**：字库是既有符号，加头就得加一份新数据源；正确性改由
  panic.elf 的**结构探针**保证（空格全零 / 'A' 置位数像字 / 'A' 半角、'中' 全角）。

### 11.3 渲染：整块复用 shell_screen + RawFB_t

- `shell_screen.cpp` / `primitive_gop.cpp` **一行未改**编进 panic.elf
  （host 测试早已证明这条路可行）；适配只有三处垫片：
  `operator new` → `panic_heap`（16 MiB 堆，见 §14）、`RawFB_t::Info` 装配、
  `panic_log` sink。
- 版式：`head_line_idx = 2` —— 行 0 标题、行 1 常驻状态（转储进度），
  正文自第 2 行起滚。头部区永不滚，故不需要动 shell_screen 的滚动语义。
- 颜色：BGRA8888 dword；`pixelFormat == 0`（RGBR）时换 R/B 通道。
  只支持 0/1；BitMask(2)/BltOnly(3) 直接放弃——猜错掩码等于把整屏涂成噪点。

### 11.4 容量与降级

`cell_matrix` = `cols × rows × 12 B`（1080p ≈ 193 KB，4K ≈ 778 KB）。
cell_matrix 从 **panic 堆**（16 MiB 数据面，见 §14）出：构造前先按
`panic_heap_free_bytes()` 做预算闸门，装不下就整屏放弃（串口照旧）；
不再由 init 预分配块、也不在分配器里做容量探测。

### 11.5 验收入口

`Tools/tcg-trace/tcg-trace.sh --screendump`：停止判据命中时经 QMP
`stop → screendump → cont` 抓 `<tag>.ppm`（`-display none` 下可用）。
串口侧同时有 `screen: gop on <W>x<H> pitch=... fmt=...` 一行。

---

## 12. 页框级 MM 与物理窗口验收（2026-10-31 落地；TCG 已过）

### 12.1 分工：init 铺地址空间，panic 只消费

- **低半恒等窗由 init.elf 铺**（设计方 2026-10-31 拍板）：按
  `memory_base.h::mem_type_is_dumpable_ram()` 逐段映射 `[0, dram_top)`，
  WB/RW。`fullmemdump` 用**同一个判据**选 PT_LOAD；两处一分叉，dump 就会
  踩到未映射段 → panic-in-panic。
- 窗里只给 **framebuffer** 留洞：handover_screen 要用同一个窗口 VA 再映射一次
  WC，先 WB 铺上会被 KMMU 判 VA 重叠（WC 就位后仍可读）。**蹦床页不留洞**：
  低端 0x80000 的 RX 恒等是另一个 VA，窗里的同 PA 别名不冲突；留洞会让
  "窗覆盖全部可 dump RAM" 的契约失真，全量转储读到 PA 0x80000 直接 #PF
  （2026-11-01 修正，见 §19.2）。
- 字库 / cell_matrix arena / bbs 页不再单独 map——它们本来就在
  freeSystemRam 段里，整段窗已覆盖；单独 map 会与整段窗重叠（KMMU 直接
  拒绝）。改为 `window_covers()` 校验。
- panic.elf 的页框分配**原地改 init 交来的 mem_map**（设计方拍板），不拷贝
  账本；被偷页的原状态进 journal。

### 12.2 bbs v3 字段

| 字段 | 语义 |
|---|---|
| `pages_arr_entries` | mem_map **有效条目数** = 各 free 区间页数之和（不是 2MiB 缓冲向上取整的尺寸） |
| `segs_descriptor_off` / `pages_arr_segs_count` | `interval_t[]`（base / npages / baseidx_in_memmap / pure_idx） |
| `phymem_segments_off` / `_count` | 纯物理视图逐字拷贝（dump 的 pure_view） |
| `dram_top` | 可 dump RAM 物理上界 |
| `paddr_access_window` | 真正的恒等窗描述 `[0, dram_top)`（v2 里它只写了 bbs 一页） |
| `mem_view_flags` | `LOW_WINDOW` / `LEDGER` 两位，panic 侧据此决定能不能读账本 |

`interval_t` 的 base/npages 来自 `pure_view[pure_idx]`，baseidx 来自
`page_allocator_v2` 的 `free_seg_descriptor_t`（它就是 mem_map 的作者）。

### 12.3 页框分配策略（panic_pmem）

**禁止消费**：`panic_property` / `panic_bbs` / `kernel_pgtable` /
`kernel_persisit` / `kernel_pinned` —— 自我运行环境 + 现场证据。

**消费顺序**：

```
free → user_anonymous → user_file → dma → kernel_file_property
     → init_tmp_property → transfer_package → reserved
```

- `user_anonymous` 先于 `kernel_file_property`：后者含 kimg / ksymbols，
  是宿主符号化 dump 要用的材料，尽量晚动。
- `reserved` 最后：里面可能有 FPA 位图等内存元数据。
- 命中即标 `panic_property`（页表页 `kernel_pgtable`）；游标按状态类各一份、
  只前进不回落，重试不会把 2M 条目反复扫成 O(n²)。
- 失败返回 0，调用方降级，绝不 halt。

**堆的方向（下一轮）**：不在启动时抢一大块连续内存。先建页框级 MM，再由
页框分配器按需喂堆（init_heap_v3 的 OOM 行为须改成 panic 模式返 nullptr）。

### 12.4 验收：init 预铺窗口 + 蹦床 CR3 不变量

`panic_window_check()`（kernel_start，AP bring-up 之前）手动走 kernel 高半
页表，对 `.text` / `.rodata` / unifont 抽样：

```
VA --kernel页表--> PA
VA 处字节 == main_window_vbase + PA 处字节
PA 在 panic_table 里有 VA==PA 的 RW/WB 叶子
```

再检查蹦床页在 gKernelSpace 与 panic_table 都存在且可执行、mem_map 首末页
在 panic 恒等窗里可访问。失败只喊，不 halt（kernel 本身没坏）。

**CR3 不变量**：蹦床（VA=PA=0x80000）只在 gKernelSpace 的低半有映射。
用户 AddressSpace 下直接 `jmp` 蹦床 = #PF → nested panic。`mem_init` 把
gKernelSpace 根表 PA 定格进 `g_kernel_space_root_pa`；`panic_v2` 跳蹦床前
若 CR3 不是它，强制切回。

TCG 证据：

```
panic_mem: window segs=16 bytes=0x1fff7c000 top=0x280000000 fail=0
panic_ledger: entries=2096195 intervals=7 pure=23
panic_window: samples=3/3 cr3=ok tramp_k=1 tramp_p=1 ledger=1 dram_top=0x280000000 flags=0x3
mem: ledger on entries=2096195 intervals=7 ... free=... kfile=...
mem: probe ok pa=0x303000
```

---

## 13. panic 世界自建 MMU（2026-10-31 落地；TCG panic.mvp=1/2 已过）

### 13.1 复用 init.elf 的 mmu_root / mmu_partition，不复制实现

- `src/init/kernel_mmu.cpp` 现在是**平台中立 core**：只认 `mmu_platform`
  回调，不再 include `page_allocator_v2.h`、不再引用 `PHYACC_VA`。
  同一份 .cpp 同时编进 `init.elf` 与 `panic.elf`（CMake 两个 target 各列一次），
  从根上杜绝"两个世界两套页表代码"。
- 平台由 `mmu_platform_current()` 按二进制分开实现：
  - `src/init/kernel_mmu_platform_init.cpp`：`free_ram_explore` + `pages_set`
    （记 `kernel_pgtable`）+ `PHYACC_VA`；
  - `src/panic/panic_mmu.cpp`：`panic_pmem_alloc(1,12,kernel_pgtable)`
    （`kernel_pgtable` 同时是 panic_pmem 的禁止消费位）+ 不回收 + `vbase + pa`。
- `vm_interval::to_pages_info()` 从 `src/utils/util.cpp` 摘成独立 TU
  `src/utils/vm_interval_pages.cpp`（纯搬家）：panic.elf 不链接 util.cpp，
  但 `mmu_partition::map()` 必须能拆 1GB/2MB/4KB 同余区间。

### 13.2 bbs v6 新增（init 写 → panic 读）

| 字段 | 语义 |
|---|---|
| `panic_partition_slot_lo/_hi` | P4 锚点 PML4 槽区间（本机 = 0..128） |
| `panic_partition_arena_base/_limit` | P4 的 VA 分配区（映像末端 2MB 对齐 → 槽 128 结束） |
| `panic_partition_entries` / `_ledger_off` | 台账 `vm_interval[]`（bbs 页尾，VA 升序，逐字节） |
| `panic_partition_ledger_crc` | FNV-1a 64 台账指纹（两边逐字节一致才 MATCH） |
| `panic_partition_flags` | `PANIC_PARTITION_SEALED` |
| `mem_view_flags` 新位 `PANIC_MEM_VIEW_MMU` | 上述配方是否可用 |
| `hpet_mmio_pa`（v7） | HPET MMIO 物理基址（init 同一次 XSDT 解析；0 = 无表） |
| `xsdt_pa`（v8） | ACPI XSDT 物理基址（`g_init_xsdt_pbase`；0 = 无 ACPI 2.0）。panic 的 NVMe 找盘自己走 MCFG/DMAR，表根由 init 交接 |

台账放 bbs 页尾：`sizeof(panic_bbs_t)` → 纯物理视图 → interval 描述符 →
`vm_interval[]`。放不下 = fail-closed（只读取证，不交半份台账）。

### 13.3 重建配方（init 怎么建，panic 就怎么建）

```
init phase_4                              panic_mmu_rebuild
─────────────────────────────────────     ──────────────────────────────
mmu_root panic_root(0)                 →  adopt bbs->panic_table_root（F2 校验）
mark_foreign(256,511)                  →  同
mmu_partition P4(&root, 0, 128)        →  同（同名锚点槽）
P4.map(...) × N                        →  P4.adopt_entry(...) × N（只登记不重铺）
set_arena(image_end, 129<<39)          →  同（bbs 交值）
seal()                                 →  同（bbs 记 SEALED）
```

重建后用 `mmu_walk()`（新增于 kernel_mmu.h）抽样对账：每条台账的
首/末页 + 每 1GiB 一页，`VA --页表--> PA` 必须等于台账 `pbase + offset`。
`samples=51 mismatch=0`。

### 13.4 运行期分区：panic 真正"自己的 MMU"出口

P4 是冻结的证据模型（sealed），**不再接受新映射**。panic 新增映射走同根
空闲槽 `[129..255]`（init 把 0..128 claim 了、256..511 标了 foreign）：

```
panic_mmu_probe_map():
    panic_pmem_alloc(1)                  —— 数据页（panic_property）
    mmu_partition::vbase_alloc_map(req)  —— 页表页（kernel_pgtable）现取现建
    写读回环 "PANICMMU"                  —— 证明 leaf/CR3/窗访问全通
```

以后 NVMe BAR（UC）、临时缓冲都走这条分区，不再回头改 P4。

### 13.5 TCG 验收日志（panic.mvp=1 / =2 均通过）

init 侧：

```
panic_mmu: P4[0..128] arena=[0x400000200000,0x408000000000) entries=24 ledger_off=0x698 crc=0x8347f637961e85b2 sealed=1
panic_mmu: ledger[0] v=0x80000 p=0x80000 np=1 k=1 w=0 r=1 x=1 g=1
panic_mmu: ledger[1] v=0x3ffd80000000 p=0x0 np=128 k=1 w=1 r=1 x=0 g=1
...
panic_mmu: ledger[23] v=0x400000019000 p=0x2dc3000 np=3 k=1 w=1 r=1 x=0 g=1
```

panic 侧（同一格式，可逐行 diff）：

```
panic_mmu: rebuild P4[0..128] arena=[0x400000200000,0x408000000000) entries=24 crc=0x8347f637961e85b2 init=0x8347f637961e85b2 MATCH sealed=1
panic_mmu: ledger[0] ...（24 条与 init 逐字节一致）
panic_mmu: verify samples=51 mismatch=0
panic_mmu: runtime partition [129..255] arena=[0x408000000000,0x800000000000)
panic_mmu: probe map ok va=0x408000325000 pa=0x325000 np=1 rw=1 (page-table pages from panic_pmem)
```

验收判据：`crc` 两边相等（MATCH）+ `mismatch=0` + `probe map ok`。
（crc 不是固定常量：台账里含 panic.elf 映像各段的 npages，映像代码一长就会变；
所以验收口径是「同一次构建里 init 写的 = panic 重算的」，不是对某个历史数值。）

---

## 14. panic 世界的堆（2026-10-31 落地；TCG panic.mvp=1 已过）

### 14.1 为什么换掉 panic_arena

`panic_arena` 是「按调用方申报字节数要一块连续页 + bump」的临时方案：
没有 free、容量靠调用方精确申报、每次要更大的块就换新块。panic 世界现在
有 MMU 台账（几十个树节点）和屏幕矩阵（数十万字节）两个量级，后面还会有
NVMe BAR / dump 缓冲——继续堆 bump 块只会变成一堆"申报量算错就失败"的
定时炸弹。

### 14.2 直接复用 init.elf 的堆算法

- 算法本体 `init_heap`（`src/init/init_heap_v3.cpp`）**原样编进 panic.elf**：
  8B/bit 扁平位图、next-fit + scan_cache、8B data_meta、0xFF canary、
  `alloc/free/realloc` 语义与 init 完全同源，不复制第二套；
- 单例与 `operator new/delete` 按二进制分开接线（`operator new` 是每个
  二进制唯一的符号）：
  - init.elf → `src/init/init_heap_new.cpp`：`g_init_heap` + 链接期 `.heap`；
  - panic.elf → `src/panic/panic_heap.cpp`：`g_panic_heap` + 页框喂的 16 MiB。

### 14.3 数据面与位图：都走物理访问窗，不新增映射

```
panic_heap_init(vbase, dram_top):
    panic_pmem_alloc(4160 pages, 4K align, panic_property)
        ├── [pa, pa + 16 MiB)          数据面   → VA = vbase + pa
        └── [pa + 16 MiB, +256 KiB)    位图     （16MiB / 64，1 bit = 8B）
    g_panic_heap.linktime_init(data_va, 16MiB, bitmap_va)
```

- 一次分配拿到 16 MiB 数据面 + 256 KiB 位图（一条 journal 记录，取证时
  边界一眼可见）；两者都用 `vbase + pa` 直接读写——init 已把
  `[0, dram_top)` 整段铺进 panic_table，**堆不建任何新映射**；
- 页状态记 `panic_property`：panic_pmem 后续分配不会回抢堆页；
- 失败（没有 16 MiB 连续页 / 越过窗口）= 没有堆：MMU 重建与屏幕整块降级，
  串口照旧，绝不 halt。

### 14.4 时机：MM 就绪后的第一条动作

`mmu_partition` 的台账节点（`Ktemplates::RBTree`）走全局 `operator new`，
所以**建堆必须早于 MMU 重建**；而堆自身只需要页框（panic_pmem），不需要
页表。因此顺序固定为：

```
panic_pmem_init_from_bbs   →   panic_heap_init(16 MiB)   →   panic_mmu_rebuild
```

heap 起不来的话 MMU 重建直接跳过（否则台账节点无处安放）。

### 14.5 new/delete 语义

- `operator new/new[]` → `g_panic_heap.alloc`（16B 对齐）；
- `operator delete/delete[]` → `g_panic_heap.free`：**真正归还位图**可再复用
  （不再像 arena 那样 delete 是空操作）；
- OOM 在崩溃现场不可恢复：打一行 `panic_heap: OOM need=... size=... free=...`
  后停住，绝不返回 nullptr 让调用方踩空；
- 想优雅降级的调用方先用 `panic_heap_free_bytes()` 做预算闸门——屏幕矩阵
  是唯一这样的调用点（`cell_matrix` 装不下就只留串口）。

### 14.6 TCG 验收（panic.mvp=1，`/tmp/opencode/tcg/panic_heap.serial`）

```
mem: probe ok pa=0x303000
panic_heap: ready data=16MiB bitmap=256KiB pa=0x3400000 va=0x3ffd83400000 pages=4160
panic_heap: size=16777216 free=16777216 used=0
panic_mmu: rebuild ... entries=24 crc=0xf0737c921ff2a507 init=0xf0737c921ff2a507 MATCH sealed=1
panic_mmu: verify samples=51 mismatch=0
panic_mmu: probe map ok va=0x408004440000 pa=0x4440000 np=1 rw=1
mem: heap reserved=16777216 used=97656
screen: gop on  1280x800 pitch=1280 fmt=1
```

`used=97656` = 屏幕矩阵 8000 格 × 12B（96000）+ MMU 台账节点（约 1.6KB），
说明两块不同量级的分配确实落在同一个堆上；`free≈16.6 MiB` 留给后续
NVMe/转储缓冲。

---

## 15. panic 世界的时间源（2026-10-31 落地；见 `panic_time_base_draft.md`）

基调：**只解读，不写、不改变状态**（不写 HPET GEN_CONFIG、不写 RTC 数据端口、
不写任何 MSR——包括 KVM pvclock 的注册）。

三层分工：RTC 只做墙钟锚点（秒），TSC 是 KVM/实体机的微秒主力，
HPET 是 TCG 的微秒源 + TSC 频率的实测校准源。

TSC 频率走「三端解析」+ 环境三分派：

```
端1 CPUID.15H（晶体 × 倍率）   端2 CPUID.16H（标称基频）
端3 HPET 20ms 窗口实测（自证）   → 15H/实测互证（≤1%），不一致以实测为准
TCG → HPET 当微秒源；KVM/BARE → TSC；非 invariant TSC 且 HPET 可用 → 退回 HPET
```

bbs v7 只加一个字段 `hpet_mmio_pa`（init Phase 1 的 XSDT 解析结果，
Phase 4 原样交接；panic 不猜 0xFED00000）。HPET 的 UC 映射走 13.4 的
运行期分区（`panic_mmu_map_mmio`）——同一条路后面给 NVMe BAR 用。

TCG 验收：`panic_time: clock=hpet`、`tsc/measured -> 2960884691Hz`、
`rtc 2026-10-31 ...`、`now` 与 `anchor` 同步前进。

---

## 16. panic 世界的 NVMe（2026-11-01 落地；见 `panic_nvme_draft.md`）

驱动本体与找盘代码**一行都不抄第二份**：

```
nvme_controller.cpp / nvme_io.cpp / nvme_prp.cpp     ← 同步驱动（无中断/无锁）
nvme_pci_scan.cpp                                     ← DMAR 关闭 + MCFG→ECAM→BAR0
panic_nvme.cpp                                        ← 只做平台绑定 + 找盘 + 一台控制器
```

平台绑定表：

| 回调 | panic 实现 |
|---|---|
| `dma_alloc` | `panic_pmem_alloc`（mark = panic_property）+ 物理窗清零 |
| `dma_free` | 空（终态不回收，只打 debug） |
| `map_mmio` / `map_region` | `panic_mmu_map_mmio`（运行期分区 UC） |
| `now_us` / `delay_us` | `panic_time_now_us` / `panic_time_spin_us` |
| `ram_va`（ACPI 表） | `vbase + pa`，先用纯物理视图验"真的是 RAM" |
| `log` | `panic_log::printk` |

bbs v8 只加一个字段 `xsdt_pa`（`g_init_xsdt_pbase`）：panic 自己走 MCFG/DMAR，
不猜表根；PCIe 枚举与 init 共用同一份实现，所以"哪颗盘、BAR 多大"两边一致。

时序：`panic_mmu_rebuild` + `panic_time_init` 之后调 `panic_nvme::probe()`；
失败只降级（无 dump 信道，串口/屏幕照旧）。

验收（TCG/KVM 各一轮 panic.mvp=1）：`nvme0 ready ... ns=1 bs=512`、
`panic_nvme: ready bar0=0xc00000c000 devices=3 dmar_off=1`（KVM 上 BAR0 落在
`0x38000000c000`，验证 64-bit BAR 合成）；无 `PANIC-IN-PANIC`/`#PF`。

选盘策略（哪台控制器 / 哪个 namespace）与 dump 落点尚未拍板，
见 `panic_nvme_draft.md` §8。

---

## 17. panic 世界的 RavenFS（2026-10-31 落地；见 `panic_rfs_draft.md`）

全量内存转储的落点是 RavenFS 文件，所以 panic 要自己认盘、自己挂卷。
FS 核心 `src/init/ravenfs/*.cpp` 与 init.elf 共用同一份，panic 只换平台钩子：

| 钩子 | panic 实现 |
|---|---|
| `platform_dma_alloc` | `panic_pmem_alloc`（mark = panic_property）+ 物理窗清零 |
| `platform_dma_free` | 空（终态不回收） |
| `platform_log` | `panic_log::printk`（前缀 `rfs: `） |
| `platform_time_now` | `panic_time_now`（只读时间源，posix_s=0 表示无墙钟） |

卷身份交接（bbs v9）：`/boot.cfg` 新键 `panic.dump.target_volume_uuid`
（36 字符文本）→ init Phase 4 解析成 16 字节 → `panic_dump_volume_uuid[16]`。
panic 侧遍历 **裸 NVMe namespace**（无分区表），首块 SB 判
magic/version/uuid，第一个命中的挂载（`ravenfs_entity_t` 构造 = 挂载）。

**栈从 16 KiB 提到 64 KiB**：同一份 FS 核心在 init.elf 上跑 64 KiB 栈，
panic 用 16 KiB 时在 `mount::boot` 溢出到栈下 guard（#PF → #DF → 三重故障，
TCG 复现一次）。栈是 NOLOAD，加大不占文件体积。

只读纪律：`mount::boot` 全程只读；会写盘的是 entity 析构里的 sync()，
所以 panic 挂上之后从不析构，一路用到 halt。

验收：TCG + KVM（panic.mvp=1）都挂上 `nvme2n1`（bs=4096、8188607 块 ≈ 32 GiB、
root inode 是 DIR）；普通启动仍 `RESULT=KSHELL`。写路径与 dump 落点待下一阶段。

---

## 18. 两段栈：起始小栈 + 大业务栈（2026-10-31 落地；TCG + KVM 已过）

设计方定的架构：**panic 固有栈尽可能小**，环境准备（"打下洛阳"）跑完就换到
大业务栈；**切栈只在汇编上下文里做**，高级语言内部坚决不碰 RSP。

### 18.1 两段各自是什么

| 段 | 位置/来源 | 尺寸 | 承载 |
|---|---|---|---|
| 起始小栈 | `panic.ld` 的 `.stack`（NOLOAD） | 16 KiB + 上下各 4 KiB **地址空洞** | `panic_stage1`：IDT/GDT、bbs 自指引导、串口、页框账本、16 MiB 堆、MMU 重建/探针、大栈安装 |
| 大业务栈 | `panic_pmem` 物理连续页 + 运行期分区 WB 映射 | 512 KiB（阶梯 256/128/64 KiB） | `panic_stage2`：时间源、NVMe、RavenFS、屏幕、遗言 |

两个栈**上下都有 guard**：

- 小栈：链接脚本里 `[guard][.stack][guard]`，guard 是**地址空洞**（不属任何
  PT_LOAD，loader 不会铺），写进去直接 `#PF`。这个约定原来就写在 `panic.ld`
  里（"给 guard 建段 = 一铺页就把它铺上了"）。
- 大栈：`panic_mmu_map_guarded_ram()` 在数据区两端各 `reserve()` 一页 ——
  `mmu_partition::reserve()` 是"只入台账、不建页表"的圈地语义（与 init 的
  guard 洞同源），所以是**真正的 not-present 洞**，且不会被后续
  `vbase_alloc_map` 的 gap search 复用。

### 18.2 切栈点（entry.asm，唯一一处）

```asm
    mov rbx, rdi              ; bbs_va 跨两次 call 走 callee-saved rbx
    and rsp, -16
    call panic_stage1         ; ← 起始小栈：环境准备，返回大栈进入 RSP（0 = 无）
    test rax, rax
    jz   .no_big_stack
    mov  rsp, rax             ; ← 全程序唯一一次切栈
    xor  rbp, rbp             ;   栈底帧清零，展开器到此为止
.no_big_stack:
    mov rdi, rbx
    and rsp, -16
    call panic_stage2         ; ← [[noreturn]]：业务
```

写法借鉴 `kernel_entry.asm` 的 AP 启动：`call ap_bootstrap_init` 拿新 RSP、
`mov rsp, rax`。为什么必须在汇编：

1. C++ 帧、返回地址、异常帧（`panic_vec_common` 按当前 RSP 压 16 个 GPR）
   全都建立在"栈不变"的假设上；语言层改 RSP = 编译器对局部变量位置的所有
   假设同时失效。
2. 汇编切栈等价于一次全新的调用入口：stage1 已经 `ret` 回来（旧帧全弹），
   大栈上只有 stage2 的帧，`_panic_entry` 自己不再 `ret`（`[[noreturn]]`）。
3. 例外/中断不需要改 IST：panic 世界没有 TSS/IST，异常帧就落在当前栈上 ——
   切到大栈之后，异常帧自然有大栈可用（这本身是收益）。

### 18.3 大栈的选位与映射（panic_mmu_map_guarded_ram）

```
arena_limit ──► [ guard_hi 4K ][ data N 页 (WB, RW, NX) ][ guard_lo 4K ] ◄── arena 内
                 ↑ reserve()      ↑ map()                  ↑ reserve()
```

VA 固定在**运行期 arena 的顶部**（`arena_limit` 往下排）：

- `guard_hi` 之上就是 arena 之外 → 那里永远不会有别的映射；
- arena 的 bump/gap 分配从 `arena_base` 起，panic 运行期映射总量 < 1 MiB，
  永远够不到顶部 → 两个洞都不会被复用（"先 reserve 再 unmap"做不到这一点）。

缓存策略是 **WB + NX**（`KSPACE_RW_ACCESS`）：这是内存不是设备；
`map_mmio` 的 UC 只给 BAR/HPET。

### 18.4 溢出捕获验证（2026-10-31 TCG，临时探针，验证后已撤）

| 动作 | 结果 |
|---|---|
| 写 `span_lo + 8`（下洞） | `PANIC-IN-PANIC: vec=14 cr2=0x00007FFFFFF7E008` |
| 写 `span_hi - 4096 + 8`（上洞） | `PANIC-IN-PANIC: vec=14 cr2=0x00007FFFFFFFF008` |

两次都是干净的 `#PF`（不是三重故障）：说明洞是真 not-present，且异常帧
落在大栈上、IDT 桩与串口输出都还能工作。

### 18.5 实测尺寸（同一份构建，TCG 与 KVM 一致）

```
panic_stack: boot stack peak=2080 / 16384 bytes (16 KiB .stack)
panic_stack: big stack 512 KiB ok va=[0x7ffffff7e000,0x800000000000)
             data=0x7ffffff7f000 pa=0x4444000 guards=0x7ffffff7e000/0x7ffffffff000
...
panic_stack: big stack 512 KiB used=14768 span=[0x7ffffff7e000,0x800000000000)
```

- 环境准备只花 **2080 B**：16 KiB 小栈还有 8 倍余量（想更小可以降到 8 KiB，
  但 NOLOAD 不占文件体积，暂时不动）；
- 业务阶段（时间源 + NVMe + RavenFS 挂载 + 全部日志）高水位 **14768 B**，
  512 KiB 用了 2.8% —— 写路径（dump）上线后还剩一个数量级的空间。

### 18.6 降级

大栈建不起来（物理页不连续 / 映射失败）→ `panic_stage1` 返回 0，entry.asm
保持小栈，`panic_stage2` 里 `panic_stack_big_active()` 为假：

- 时间源 / NVMe / 屏幕照旧（它们本来就在 16 KiB 里跑过）；
- **RavenFS 显式跳过**（打 `panic_rfs: skipped (no big stack)`）—— 它的 8 KiB
  片缓冲是按大栈设计的，不赌"也许装得下"。

---

## 19. 全量内存转储：DRAM → 目标卷根目录的 `.vmcore`（2026-11-01）

这是 panic.elf 的核心业务。前面 §14–§18 的堆 / 时间 / NVMe / RavenFS / 两段栈
全是为这一步准备的信道与落点；现在把它们接上。

### 19.1 链路（谁负责什么）

```
bbs（init 交接）                          panic 世界
├─ phymem_segments_off/count ──┐          panic_dump::run()
├─ panic_img_paddr_access_window ┴──────► ① 闸门（大栈/视图/窗/卷）
├─ kimg_4_sges[4] ─────────────┐         ② 填 note 静态部分（CPU/GS/四段）
├─ GS_complex_base ────────────┘         ③ 组 fullmemdump_info_t
├─ panic_dump_volume_uuid ────────────►  ④ fullmemdump() ──► 卷根 .vmcore
└─ dram_top                              ⑤ report 一行判决
        panic_time_now ── rfs::platform_time_now ──┘（唯一墙钟）
```

执行体是 `src/utils/fullmemdump.cpp`（init 的 boot 期转储 / panic 的现场转储 /
以后的 kernel 侧转储共用同一份）。`src/panic/panic_dump.cpp` 只做"事实翻译"，
不重复 ELF 布局、段白名单、1 MiB 分片、note 落盘顺序中的任何一条。

### 19.2 物理访问窗的洞：蹦床页（KVM 实测踩到，已修）

§13 的窗交接承诺是 `PANIC_MEM_VIEW_LOW_WINDOW` = "窗覆盖全部可 dump RAM，
panic 可以按 `vbase + pa` 读任何 RAM 段（dump / 账本）"。第一版 `map_ram_window`
为蹦床页 `PANIC_TRAMPOLINE_PA(0x80000)` 留了一个 4 KiB 洞，理由是"同一 PA
双映射会让恒等只有一个页的契约变糊"——**这个洞打穿了转储**：

```
panic_dump: begin segs=23 top=0x280000000 ...
rfs: fullmemdump: seg[0] pa=0x0 len=0xa0000 type=os_reserved
rfs: rfs_file: tail-blocked ino=72 ... size=1212 -> extent
!!! PANIC-IN-PANIC: vec=14 cr2=0x00003FFD80080000   ← vbase + 0x80000
```

修正：窗里**只保留 GOP framebuffer 的洞**（handover_screen 会用同一个窗口 VA
再映射一次 WC，先 WB 覆盖会被 KMMU 判重叠；WC 就位后可读，不是 not-present）。
蹦床页不留洞 —— 低端 `VA 0x80000` 的 RX 恒等映射是另一个 VA，窗里的同 PA 别名
不冲突，而契约要求"全量可读"。

### 19.3 落点：panic 现场 open 创建（设计决定）

在两条路里选了**现场创建**，没有走"boot 期预置占位文件"：

| 方案 | 为什么不选 / 选 |
|---|---|
| boot 期 truncate 占位 | 正常启动（没 panic）也会在卷上留下空文件；占位大小要提前知道（转储尺寸依赖崩溃时刻的纯视图），而且 panic 仍要 open 同一个 inode —— 省不下任何一步 |
| **panic 现场 open 创建** | 走的就是 init sink 验证过的同一条 `open → truncate(0) → pwrite → close → sync` 路径；名字盐化，撞旧文件自动换盐（8 次） |

自动名：`sparrowOS_full_mem_<14 hex>.vmcore`，**恰好 40B**（`DENTRY_INLINE_NAME_MAX`，
写路径只支持 ≤40B 内联名；>`40B` 的名字面分配端还没移植）。

半形文件语义：SPARROW note 在**全部段数据落盘之后**才写（写前 note 区清零）。
所以"note 有效"= 完整；中途失败留下的是可判定为不完整的文件（phdr 的
`p_filesz` 之和 + 头长 ≠ 文件尺寸），绝不谎报。panic 世界不做 unlink（也做不到）。

### 19.4 闸门与降级（缺一样就说清原因，绝不 halt）

| 闸门 | 缺了怎么办 |
|---|---|
| 大业务栈（512 KiB） | `panic_dump: off (no big stack for the write path)` |
| bbs 纯物理视图（`phymem_segments_count`） | `off (bbs has no pure memory view)` |
| 物理访问窗（`LOW_WINDOW` + 非零 vbase） | `off (pa window not handed over)` |
| 已挂载目标卷（`panic_rfs::entity()`） | `off (no mounted ravenfs volume)` |

时间源不可用不影响转储（`time_fn` 仍给 `rfs::platform_time_now`，它内部
`posix_s = 0` 表示"时间未知"）；NVMe/RavenFS 失败时这四道闸门已经先把
dump 关掉。串口 / 屏幕出口永远先活着。

### 19.5 实测（KVM，6 vCPU / 8 GiB RAM / 32 GiB RavenFS 4Kn）

```
panic_dump: begin segs=23 top=0x280000000 vbase=0x3ffd80000000 cpus=6 apic=0 gs=0x2c7d000
rfs: fullmemdump: begin name=sparrowOS_full_mem_483278fe4cb736.vmcore keep=16 skip=7 data=8191 MiB top=0x280000000 phnum=17
rfs: fullmemdump: progress ... 8191/8191 MiB
rfs: fullmemdump: persisted name=... size=8589395132 segs=16 top=0x280000000
                   dump_start_s=1793461756 start_ns=195858839 end_ns=313961365 dump_end_s=1793461763
panic_dump: rc=0 name=... bytes=8589393920 segs=16 top=0x280000000 start_s=1793461756 end_s=1793461763
panic_stack: big stack 512 KiB used=14728
================ PANIC.ELF halted (MVP) =================
```

- 8.19 GiB 数据段，**7 秒**写完（含 RavenFS 的 extent 分配与 B+tree 更新）。
- 文件尺寸 = 1212（Ehdr 64 + 17×Phdr 56 + note 196）+ 8,589,393,920 = 8,589,395,132。
- `readelf -h -n` 接受：`ET_CORE / EM_X86_64 / e_phnum=17`，PT_NOTE owner
  `SPARROW`、type `0x53504D44`（gdb 会忽略这段私有 note，不影响加载）。
- note desc 逐字段核对：t0/t1 相干（`dump_start_s=…756` / `dump_end_s=…763`）、
  `all_dump_bytes_count == Σ p_filesz`、`cpus=6`、`gs=0x2c7d000`、
  `kintervals[0..3]` 四段齐全（text ppn=0x1400 / data 0x1602 / rodata 0x1604 / bss 0x2000）。
  `executor_x2apic_id=0` 是**如实记录**：kernel 发动 panic 时还没填
  `bbs->whistle_blowser_x2apic_id`（字段早已留好，属 kernel 侧待做），0 = 未知。
- 载荷内容抽查：按 phdr 算出 `bbs_pa=0x2E0B000` 在文件里的偏移，读回 4 KiB：
  magic `0x50414E4943424253`（"PANICBBS" 小端）与 kernel 写的遗言
  `panic.elf MVP smoke test: hello from kernel_start ...` 原样命中。
- 反向核对：`sparrowos_vmcore.h` 的 note **没有** digest/flags 字段（§"为什么没有
  magic/version/flags/digest"）；宿主 `rfs_admin vmcore --verify` 仍在按旧版带
  digest 的布局解析，会报 FAIL —— 那是工具未跟上 ABI，不是转储错。本次用
  内核头 + `readelf` + 逐字段解析核对（工具同步另立任务）。

### 19.6 TCG（同一份构建，`Tools/tcg-trace/tcg-trace.sh --timeout 2400`）

```
panic_dump: begin segs=23 top=0x280000000 vbase=0x3ffd80000000 cpus=6 apic=0 gs=0x2c7d000
rfs: fullmemdump: begin name=sparrowOS_full_mem_e075787253dd00.vmcore … data=8191 MiB phnum=17
rfs: fullmemdump: persisted … size=8589395132 segs=16
                   dump_start_s=1793461835 start_ns=288002050 end_ns=934892560 dump_end_s=1793461860
panic_dump: rc=0 … bytes=8589393920 segs=16
panic_stack: big stack 512 KiB used=14768
================ PANIC.ELF halted (MVP) =================
```

- 同一份数据量（8,589,393,920 B），TCG **25 秒**（~330 MiB/s）——QEMU 对
  `rep movsb` 的加速让"拷贝 8 GiB"没有想象中慢；瓶颈是 NVMe 命令与 RFS 元数据。
- 整轮（init 启动 + panic + 转储 + halted）32 秒，trace 28 MB（`-d in_asm`
  只记翻译，不随写入量线性膨胀）。
- 文件尺寸 / phdr / note 逐字段与 KVM 完全一致（只有时间与盐化名不同）；
  `bbs_pa=0x2E0B000` 的 4 KiB 抽查同样命中 `PANICBBS` 与 kernel 遗言。

### 19.7 真实 panic 现场（不是 MVP 烟测）：卷满时的降级

同一天的普通启动（`panic.mvp=0`）撞上了已知的 AP bringup #PF
（`Docs/Debug/BUG_ap_bringup_iret_race.md`），kernel 走的是**真实** panic 链。
panic.elf 照常起来，转储跑到了最后一刻：

```
will: kernel_context cause #PF(Page Fault)
panic_dump: begin segs=23 top=0x280000000 vbase=0x3ffd80000000 cpus=6 apic=3 gs=0x2c7d000
rfs: fullmemdump: begin name=sparrowOS_full_mem_f9e5167ff5d532.vmcore … data=8191 MiB phnum=17
rfs: fullmemdump: progress ... 7936/8191 MiB
rfs: fullmemdump: 段 pa=0x100000000 写失败 off=0x1f6d7c4bc
rfs: fullmemdump: 写段数据 失败 code=-11（文件保留，note 未写=不算完成）
panic_dump: rc=-11 name=... bytes=0 segs=16 top=0x280000000 start_s=0 end_s=0
panic_stack: big stack 512 KiB used=14768
================ PANIC.ELF halted (MVP) =================
```

这一轮同时证明了三件事：

1. 真实 panic 的 bbs 字段完整到达 panic 世界：遗言
   `kernel_context cause #PF(Page Fault)`、`apic=3`（发动核）、`gs=0x2c7d000`。
2. **卷满降级符合设计**：半形文件保留、note 未写、`rc=-11`，然后照常 halt；
   串口/屏幕出口没掉。`bytes=0 / start_s=0` 是 note 未写的自然结果
   （fullmemdump 只在 note 落盘时回填统计），不是统计丢失。
3. 写路径的失败点在第 15 段 `pa=0x100000000`（6 GiB 那段）的尾部，说明前
   7.86 GiB 数据确实按顺序写进去了。

**发现（RavenFS 核心，另立任务）**：失败写入后 close 提交的 inode 没有把已分配
的 extent 全部挂上 —— `rfs_admin rm` 这个半形文件只回收了目录项，**约 7.86 GiB
块泄漏**（`audit`: `疑似泄露: blk=2059762`）。panic 侧既看不到也修不了；测试卷
已用 `RAVENFS_NS_UUID=<固定> mk-ravenfs-ns.sh --force` 重置（UUID 不变）。
要修应落在 `rfs_file` 的写失败回滚 / close 提交点，不在 panic 世界。

> 测试卷重置说明：KVM / TCG 两份 8.19 GiB 转储在验证完成后随卷一起清掉
> （日志、note 解析、bbs 抽查证据都在本节与 `/tmp/opencode/tcg/{kvm_dump2,tcg_dump1}`）。
