# panic 世界架构草案 —— 转储即取证

> 最终版 — 2026-11-01
> 取代（已删除，历史在 git）：`panic_elf_draft.md` / `panic_nvme_draft.md` /
> `panic_nvme_dram_dump_draft.md`
> 性质：**draft**。本文按当前代码逐文件重写，不代表契约；编译 + 测试 + 冷却后才谈 spec。
> 配套：`panic_time_base_draft.md`（只读时间源）、`panic_rfs_draft.md`（落点卷）、
> `fullmemdump_first_vmcore_forensics_draft.md`（首份转储考古）

---

## 0. 唯一目的：让事后分析能回答问题

panic 世界不是"重启服务"，也不是"再启动一次看看"。它只干一件事：

> **机器停下的那一刻，把能被离线回答的问题都留在盘上。**

离线要能回答的四个问题：

| 问题 | 靠什么回答 |
|------|-----------|
| **谁**停的 | bbs 的 `will` + `whistle_blowser_x2apic_id` + panic 槽位 |
| **在哪**停的 | 全量物理内存（每条线程栈、每张页表）+ `kintervals` 定位内核 |
| **为什么** | 栈回溯（返回地址链）+ 各核上下文/槽位 |
| **什么时候** | note 的 t0/t1 + 只读时间源（RTC/TSC/HPET） |

外加一条只有本系统有的证据：**每核 128 KiB 的 Intel PT 环**——崩溃前最后几百微秒的
逐指令流（见 §8 的实战）。

判据只有一条：**拿到 dump 之后，能不能在不着手改代码的前提下复现因果链**。
本文第 8 节就是这条判据的第一次实战通过记录。

---

## 1. 三个世界与一条交接链

```
init.elf（UEFI 世界，一次性）
  └─ Phase 3c: 预铺 panic 世界          ← 建表、装映像、填 bbs
        │  bbs_pa / panic_phyacc_vbase 随信息包交给 kernel
        ▼
kernel.elf（运行时）
  └─ panic_v2: 冻结现场 → 填 bbs 遗言 → 切 CR3 → jmp 蹦床
        │  arg0 = vbase + bbs_pa（自指）
        ▼
panic.elf（同一次开机，不重启）
  └─ stage1 小栈准备环境 → stage2 大栈取证 → 全量转储 → halt
```

三个世界共享同一份源码的位置（这是"三端一致"的落点，不是复制）：

| 共享件 | 路径 |
|---|---|
| 页表重建 | `src/init/kernel_mmu.cpp`（init / panic 同一份） |
| 堆算法 | `src/init/init_heap_v3.cpp`（同上） |
| 转储执行体 | `src/debug/fullmemdump.cpp`（init 启动期 / panic / 以后 kernel 按需） |
| NVMe 驱动与 PRP | `src/init/core_hardwares/nvme_*.cpp` |
| RavenFS 核心 | `src/init/ravenfs/rfs_*.cpp` |
| 格式化 | `src/log/vprintkv2.cpp`（零依赖，三世界唯一 formatter） |
| 文本前端 | `src/console/shell_screen.cpp` + `primitive_gop.cpp` |

**为什么必须"同一次开机"**：一旦重启，DRAM 会被固件重新训练、页表被重写、PT 环被覆盖，
"现场"就没了。所以 panic 世界是**原地接管**：切 CR3 后继续跑，不经过固件。

---

## 2. init.elf：预铺（`src/init/phase_4_panic_prepare.cpp`，Phase 3c）

顺序不可换，每一步都在为下一步提供前提：

| 步 | 动作 | 为什么必须在这一步 |
|---|---|---|
| A | `MAXPHYADDR` 闸门（>46 位 fail-closed） | 物理窗/页表位宽假设，错了后面全是野指针 |
| B | 从 kimg 按 section 名 `.panic_trampoline` 扫出蹦床页，拷到 **0x80000** | 三张根里都保证 VA==PA 的可执行页；切表瞬间只认它 |
| C | 建 `panic_table`（独立 CR3）+ 物理访问窗 | 不继承 kernel 页表：现场再烂，panic 的根必须是干净的 |
| D | 把 `/panic.elf` 的 PT_LOAD 装进 `panic_property` 页并映射到 64TB 区 | 映像必须已经在内存里——panic 时不能再读盘/再分配 |
| E | 建 bbs 4K 页并填静态字段 | 唯一交接面：一个页、版本化、自指寻址 |
| F | 给 `kernel_tmp_table` 低半槽 0 补蹦床恒等 | E4 起跳不赌 loader 残留 |

**物理窗的唯一口径**（bbs 字段 `panic_img_paddr_access_window`）：

- 物理侧 `[0, dram_top)`；虚拟侧 **`vbase()` 运行期选定，非 0、不做低端恒等**；
- 整个 panic 世界只有蹦床页 0x80000 是 VA==PA；
- 访问物理地址一律 `panic_img_paddr_access_window.vbase() + pa`。

**自指引导**（`panic/main.cpp` 入口）：

```
arg0 = vbase + bbs_pa
  → 直接当 bbs 的 VA 解引用（窗保证覆盖 bbs）
  → 从 bbs 读回 vbase
  → bbs_pa = arg0 - vbase（反向校验：必须在窗的物理区间内）
```

只有这一个参数，没有第二个"窗基址"参数——窗口描述只存在一份，避免两处口径打架。

**硬约束（编译期钉住）**：`offsetof(panic_bbs_t, panic_stack_top) == 208`，
`sizeof(panic_bbs_t) <= 0x1000`；蹦床 `mov rsp, [rdi+208]` 与之同源。

**bbs（`panic_bbs_t`，v12）承载什么**：

- 拓扑：`logical_processor_count`、`GS_complex_base`、`whistle_blowser_x2apic_id`
- 定位：`kernel_4_sges[4]`（kernel 的 .text/.data/.rodata/.bss 物理区间）
- 访问：物理窗、`dram_top`、纯物理视图（EFI 描述符逐条拷贝）
- 重建：`panic_partition_*` 台账 + FNV-1a 指纹（panic 侧重算比对）
- 交互：`will[512]`、屏幕/字库交接、COM1、HPET 基址
- 配置：`boot_cfg_pa` + `boot_cfg_size`（Phase 2.5 解包区；panic 自己解析文本）
- 镜像身份：`kernel_id`（v11，build_id + 四段源字节 FNV-1a + image_bytes；全零/
  `kernel_identity_is_usable()` 为假 = 未知）
- 启动盐：`boot_salt`（v12，panic 转储命名）

---

## 3. kernel.elf：发动（`src/arch/x86_64/boot/panic_v2.cpp`）

### 3.1 选举与门闩

- 每核一个槽（`panic_cpu_slot`），`g_panic_owner` 用 CAS 选唯一赢家；
- 装在所有中断/异常入口最前面的 `panic_gate()`：已 panic 且不是赢家 → 贴 GATED、`cli;hlt`；
- NMI 广播是唯一能停住 IF=0 自旋核的手段；固定 IPI 只是礼貌。

### 3.2 冻结证据（顺序即语义）

| 动作 | 位置 | 为什么在这 |
|---|---|---|
| 冻结本核 PT 环 | 赢家拿到 owner 后 / 败犬挂牌后 / 旁观核 `park_self_slot()` 顶部 | panic 自己的格式化与串口输出会覆盖崩溃前的历史 |
| 保存现场 | `ctx_is_plausible(ctx)` 才 `panic_frame()` | 坏栈不硬解引用 |
| 记录调用点 | 普通函数调用（arg0 不是内核指针）：`call_pc = [rbp+8]`、`call_rsp = rbp+8` 写进本核槽 | 没有异常帧时，调用点本身就是唯一现场；dump 之后可从这里回溯栈 |
| 写遗言 | `klog::vprintkv2` → `will[512]` | 外部第一眼看到"谁、为什么" |
| 记发动核 | `whistle_blowser_x2apic_id = query_x2apicid()` | 事后定位"哪颗核吹的哨" |

**PT 冻结用 `pt_blackbox_disable_pid(pid)`（pid 来自 `lookup_pid_no_gs`），不读 GS**：
GS 正是 panic 现场最容易坏的东西。

### 3.3 交接

```
CR3 切回 gKernelSpace（用户进程的低半没有蹦床映射）
  → rdi = bbs_pa + vbase
  → rax = bbs->panic_table_root
  → rcx = bbs->panic_img_entry_addr
  → jmp panic_trampoline（0x80000，VA==PA）
```

蹦床纪律（`panic_trampoline.asm`）：清 `CR4.PGE` → `mov cr3` 与下一条指令同页 → 立刻
从 bbs 装 panic 小栈栈顶 → 跳 64TB 入口。

### 3.4 不带上下文的 panic（`panic_v2(nullptr, ...)`）

`panic_v2(nullptr, ...)` 这类**不带异常帧**的发动（如 `broadcast_invalidate_tlb`），
槽里 `ctx` 全零。现在改为把**调用点本身**当作现场记下来：

- `panic_cpu_slot::call_pc` = `__builtin_return_address(0)` = `[rbp+8]`，
  即 `call panic_v2` 之后那条指令的 PC；
- `panic_cpu_slot::call_rsp` = `rbp+8` = 进入 `panic_v2` 时的 rsp，
  恰好指向保存 `call_pc` 的栈槽；
- `__builtin_frame_address(0)` 会强制 GCC 为 `panic_v2` 保留帧指针，
  Release `-O2` 也不会省掉，因此这两个值的推导不依赖构建配置；
- 赢家与败犬都写（各自写自己的核槽），但重入的第二次 panic 不会覆盖第一次
  的证据；`ctx` 合法时两字段保持 0。

全量内存转储之后，可以从 `call_rsp` 起读栈：调用者若保留帧指针，直接沿
`[rsp+8]` 的 saved rbp 走链；Release 无帧指针时按返回地址扫描或结合 DWARF
回溯。串口上对应行是 `[panic]   call_pc=... call_rsp=...`。

遗留：只记 PC/RSP 两个词，足够定位调用点与栈顶；更深的帧仍需 dump 里的
栈内容 + 符号/ DWARF，不在 panic 路径上做。

---

## 4. panic.elf：两段式执行官

### 4.1 stage1（起始小栈，16 KiB）

只做"没有它就没法分配/没法打印"的事，顺序固定：

```
IDT/GDT → bbs 自指校验 → 串口 → 页框账本 → 128 MiB 堆 → MMU 重建 → 申请大栈
```

- 页框账本：在 init 交接的 `pages_arr` 上重建（`panic_pmem`）；默认先把整份
  账本复制到私有页再分配，原始 `pages_arr` 保持只读（见
  `Docs/Panic/panic_ledger_copy_draft.md`），并做一次探针分配自证；
- 堆：128 MiB 数据面 + 位图，**必须早于 MMU**（`mmu_partition` 的 RBTree 走全局 `new`）；
- MMU：`adopt 根 → mark_foreign → claim 同名槽 → 逐条 adopt 台账 → set_arena → seal`，
  重建后重算 FNV-1a 与 bbs 指纹比对；
- 大栈：512 KiB 目标 / 64 KiB 下限，两端 guard 页；**切栈由 `entry.asm` 做**，语言层不碰 RSP。

### 4.2 stage2（大业务栈）

```
时间源（只读） → NVMe → RavenFS（挂载 + 写路径）→ 屏幕 → 摘要 → 全量转储
             → RavenFS 卸载手续 → halt
```

**降级矩阵**（任何一层失败都不 halt，只掉对应出口）：

| 失败点 | 后果 | 仍然可用 |
|---|---|---|
| 页框账本 | 不能分配页 | 串口/屏幕（不能建堆、不能转储） |
| 堆 | 不能 MMU 重建 | 串口/屏幕 |
| MMU | 无运行期映射 | 串口/屏幕（HPET 时间掉一层） |
| 大栈 | RavenFS 写路径不安全 | 串口/屏幕 + 时间 + PT（不转储） |
| NVMe | 无落盘信道 | 串口/屏幕 |
| RavenFS | 无落点 | 串口/屏幕 |

---

## 5. 转储执行体：`src/debug/fullmemdump.cpp`

### 5.0 转储闸门：`/boot.cfg` 的 `panic.dump`

**要不要转**由配置决定，**能不能转**才由运行期闸门决定。前者是业务策略，
后者是取证路径的降级条件，两者不混。

| 值 | 语义 |
|---|---|
| `0` | 不转储（编译期默认；panic 只走串口/屏幕出口） |
| `1` | 全量物理 DRAM 转储（当前唯一实现的档位） |
| `>1` | 预留：将来圈定专门转储范围时再定义；schema 目前直接判非法、保持默认 0 |

- 键登记：`src/include/boot/boot_cfg.h` 的 `BOOT_CFG_SCHEMA`，owner = PANIC；
- 解析/落地：`src/utils/boot_cfg_core.cpp` 的 `apply_entry`（三端共享）；
- 消费点：`src/panic/panic_boot_cfg.cpp` 暴露 `panic_boot_cfg_dump_mode()`，
  `panic_dump::run()` 的第一步判它；未开启时打 `panic_dump: off (panic.dump=0)`
  并直接返回，后面的大栈/物理视图/窗口/卷闸门一概不跑。
- `panic.dump=0` 时 `panic_rfs` 仍做挂载探测：它证明目标卷与文本 UUID 链路可用，
  是取证面的一部分，不属于"转储"本身。挂载/卸载会写卷生命周期收据（Primary SB），
  数据面不动（见 `panic_rfs_draft.md` §7）。

### 5.1 为什么是"物理视图 ELF core"

复刻 QEMU `dump-guest-memory(paging=false)` 的契约，下游工具零改动：
`vmcore-mkcore.py` 能直接吃，gdb 能直接看物理地址视图。

### 5.2 段白名单，不是黑名单

`pure_view` 是 EFI 描述符逐条拷贝，混着 MMIO/空洞/未接受页。**读 MMIO 可能有副作用**
（清中断、弹 FIFO、改 BAR），所以只收可 dump 的 RAM 类型：

```
收：freeSystemRam / loader / boot-services / runtime-services / ACPI_RECLAIM /
    ACPI_NVS / OS_KERNEL_* / OS_ALLOCATABLE / OS_PGTB_SEGS / OS_RESERVED
弃：MMIO / IO_PORT / UNACCEPTED / PAL / PERSISTENT / EFI_RESERVED /
    OS_MEMSEG_HOLE / OS_HARDWARE_GRAPHIC_BUFFER
```

低 1 MiB 属于 `OS_RESERVED`，会作为一段落盘（它是可读内存，不是设备）。

### 5.3 文件布局

```
[0,64)              Elf64_Ehdr
[64, 64+phnum*56)   Elf64_Phdr[phnum]
[note_off, data_off) PT_NOTE（调用方 notes ‖ SPARROW note）
[data_off, total)   PT_LOAD × N（物理升序、无洞、无对齐填充）
```

`p_vaddr = p_paddr = 段物理基址`，`p_align = 0`，无 section 表。

### 5.4 note 最后写 = "完成"的唯一判据

段数据全部落盘之后才写 note；中途失败留下的半形文件 note 区全零，外部工具看到
"无有效 note"就知道不算完成。**绝不谎报。**

### 5.5 落点与命名

- 目录 `/`（trimmed RavenFS 只有根目录）；
- 名字 `sparrowOS_full_mem_<14 hex>.vmcore`，盐 = XXH64{rdtsc, segs, data_bytes, top, attempt}。

---

## 6. note ABI（`src/include/abi/sparrowos_vmcore.h`，288 B；v1 = 176 B）

`descsz` 就是版本号：176 = v1（无身份字段），288 = v2（尾部追加 `kernel_id`）。
读取方对两个尺寸都要能吃；v1 读进来 `kernel_id` 全零 → 按"身份未知"降级。

| 字段 | 含义 |
|---|---|
| `dump_start_posix_s` + `start_dump_ns` | t0（数据段开写前） |
| `dump_end_posix_s` + `end_dump_ns` | t1（最后一段落盘后） |
| `all_dump_bytes_count` | Σ PT_LOAD `p_filesz`（与 phdr 对账） |
| `logical_processor_count` | 拓扑 |
| `executor_x2apic_id` | 执行转储的处理器（= 吹哨核，bbs 交接） |
| `GS_complex_base` | GS 复合体物理基址 |
| `kintervals[4]` | kernel .text/.data/.rodata/.bss 的 v↔p |
| `kernel_id`（v2） | `kernel_identity_t`：build_id + 四段源字节 FNV-1a + image_bytes |

`kernel_id` 的来源链是**一路原样搬运、从不重算**：
`phase_3a`（加载 kernel.elf 时从 kimg 读 PT_NOTE / 边拷段边算 FNV）
→ 资产 `kernel_build_id_struct blob 0x70` → `phase_4` 搬进 `panic_bbs_t.kernel_id`（bbs v11 起）
→ 转储时搬进 `note.kernel_id`。

为什么必须进 note：要读 `.bss` 的 `g_kernel_identity` 得先知道符号地址，也就得先有一份
kernel.elf——而"这份 elf 对不对"正是要回答的问题，**循环依赖**。身份进 note 之后，
离线工具不依赖任何符号就能拿到 build_id，再用它去校验候选 elf。

owner `"SPARROW"`、type `"SPMD"`（**不能写 1**：CORE 命名空间里 1 = NT_PRSTATUS，
gdb 会按寄存器结构解析并报错）。布局用 `static_assert` 双向钉死。

---

## 7. 离线取证链

> **边界**：本节只说明"生产者交出了什么、消费端大致怎么用"。
> **离线分析工具集**（阶段划分 / `facts.json` 契约 / 判据 / 报告骨架）的唯一权威是
> `Docs/Postmortem/postmortem_automation_draft.md`，本节不复制其内容。

| 步骤 | 工具 | 产出 |
|---|---|---|
| 1. 体检 | `dev_tools/vmcore-inspect/` | 是否完整/自洽、note 全字段、4 段是否 in_dump |
| 2. 虚拟视角 | `dev_tools/tcg-trace/vmcore-mkcore.py` | `.core`（`kspace_up_half` 走页表） |
| 3. 符号回忆 | `gdb kernel.elf <core>` | 全局量、槽位、栈 |
| 4. PT 解码 | （本轮临时工具，见 §8） | 每核指令流 |
| 5. 栈回溯 | 返回地址集合扫描 / 以后做 `dev_tools/panic-unwind/` | 调用链 |

**镜像必须对得上**：note v2 的 `kernel_id` 直接给出 `build_id` 与四段源字节 FNV-1a，
离线工具不依赖符号即可认领 kernel.elf（v1 老 dump 没有该字段，只能退化为
`.text` 首 64 B 字节比对）。判读矩阵见 `Docs/Postmortem/postmortem_automation_draft.md` §4。
注：身份指纹已经在运行时闭环——init Phase 3a 把 `NT_GNU_BUILD_ID` + 四段源字节
FNV 做成资产 `kernel_build_id_struct blob 0x70`（`abi/kernel_identity.h`），
kernel 认领到 `.bss` 的 `g_kernel_identity`；自 note v2（288 B）起，
`panic_dump` 也已把 bbs 交接的 `kernel_id` 原样写进 `note.kernel_id`，并在
转储串口报告 `build_id` 与 `usable=yes/NO`。v1 老 dump 没有该字段，仍按
"身份未知"降级。

---

## 8. 本案：2026-11-01 真机 TLB shootdown 超时

### 8.1 转储

| 项 | 值 |
|---|---|
| 文件 | `sparrowOS_full_mem_7c10e0bd5cfccc.vmcore`（34,039,923,508 B） |
| 完成 | `RESULT is_sparrowos_dump=YES complete=YES consistent=YES failed=0` |
| 时间 | 2026-10-31 17:33:38 → 17:34:31 UTC（53.675 s） |
| 拓扑 | 22 逻辑核；PT 全 22 环在线（`ctl=0x500e605`，停后 `status=0x03`） |
| 镜像 | 与源码根 `kernel.elf` 逐字节匹配（`.text` @ PA 0x1400000） |

### 8.2 栈（pid 3，赢家）

`panic_v2(nullptr, ...)` 没留 `rsp`，靠 `GS slots[3] → task → priv_stack_base`
找回 16 KiB 内核栈，扫返回地址得到：

```
allkthread_true_enter+0x1c
kthread_ymir+0x57
nvme_parallel_init_all+0x935
reap_threads+0xb4
release_kthread+0x207
__wrapped_pgs_vfree+0x2d1
spinlock_interrupt_about_guardD2Ev+0x3d
broadcast_invalidate_tlb+0x1d1
panic_v2+0x52e
```

业务含义：**NVMe 并行初始化在给死掉的 worker 收尸，释放 4 页内核栈**；拆映射必须
让全核失效 TLB，于是 `__wrapped_pgs_vfree` 走到 `broadcast_invalidate_tlb`。

### 8.3 PT（17/22 环可解）

- 只有 **cpu3** 的流里出现 `broadcast_invalidate_tlb`；
- 最后 30 条：`cmp now,deadline` → 未跳（真超时）→ 读取错误码原始值 → `panic_v2`；
- 可见窗口内 355 次 `get_microsecond_stamp` / 351 次 `cacheline_wait`（RPC 轮询）；
- 同一窗口，**cpu12/13/20 执行了 `ipi_start_sched → init_printk → PutChar → MoveUp`**；
- panic 瞬间 6 个核在 `RawFB_t::MoveUp / ksystemramcpy`（整屏滚动）。

### 8.4 因果链（数字对得上）

```
AP 收到 start_sched IPI（中断上下文，IF=0）
  → init_printk（文档自称"无锁、仅单 BSP"）
      ├─ 共享 dmesg 环：21 核并发无锁写
      ├─ UART 115200 忙等：86.8 µs/字符
      └─ GOP 满屏 → RawFB_t::MoveUp（整屏 memmove）
21 核 × ~55 字符 × 86.8 µs ≈ 100 ms          ← 正好是 RPC 单目标超时
pid 3 的 shootdown：5 个目标赶不上 → 500 ms 全局 deadline → panic
```

**结论：不是锁死，是"IF=0 的慢速控制台"导致的时序不耐烦。**
把那行 `init_printk` 注释掉，AP 立刻落 `common_idle` 的 `sti;hlt`，回执变微秒级。

### 8.5 从本案沉淀的三条纪律

1. **IPI/中断上下文禁止调用面向单 BSP 的 printk。** `init_printk` 的注释写了
   "无锁、仅 create_first_kthread 之前"，但没有任何运行期断言——补一条
   `if (fast_get_processor_id() != 0) return;` 或等价守卫。
2. **控制台路径不得在 IF=0 下阻塞。** UART 轮询与整屏滚动都要挪到可中断上下文，
   或者只落环、由 BSP 代打。
3. **panic 必须留 `rsp`。** 不带 ctx 的 panic 也要写 `rsp/rbp/返回地址`（见 §3.4）。

---

## 9. 已知边界与欠账（按优先级）

| # | 欠账 | 影响 |
|---|---|---|
| 1 | ~~无 ctx 的 panic 不存 `rsp`~~ | 已补 `call_pc` / `call_rsp`（§3.4）；更深帧仍靠 dump 里的栈 + 符号回溯 |
| 2 | PT 环 128 KiB ≈ 几百 µs；5/22 环无 PSB | 覆盖不到 500 ms 的等待过程；部分核无法冷同步 |
| 3 | ~~note 无 build-id~~ 已补（note v2 起） | 当前格式 `note.kernel_id` 给出 build_id + 四段源字节 FNV；v1 老 dump 无字段，仍退化为 `.text` 字节比对 |
| 4 | `init_printk` 无运行期上下文断言 | 本案直接诱因 |
| 5 | 转储期间（34 GB ≈ 54 s）机器不可用 | 与"快速重启"目标冲突，需接受 |
| 6 | ~~`panic_dump.cpp` 注释说 kernel 没填 whistle，实际已填~~ 已同步 | 现行注释已说明发起核由 kernel 交接；历史取证叙述保留原时间口径 |

---

## 10. 验收矩阵

| 档位 | 场景 | 判据 |
|---|---|---|
| TCG | `panic.mvp=1` + `panic.dump=1`（kernel_start） | 串口出现完整 panic.elf 摘要 + 转储 rc=0 |
| TCG | `panic.mvp=1` + `panic.dump=0` | `panic_dump: off (panic.dump=0)`，不调 fullmemdump、不写盘 |
| KVM | `panic.mvp=1/2/3/4` + `panic.dump=1` | 同上；`##KSH_READY##` 前 |
| 真机 | 实拍 | `vmcore-inspect` 判 complete=YES；`.core` 可 gdb；PT 环可解 |

---

## 11. 关联文档与代码索引

| 主题 | 位置 |
|---|---|
| 只读时间源 | `Docs/Panic/panic_time_base_draft.md` |
| 落点卷（RavenFS） | `Docs/Panic/panic_rfs_draft.md` |
| 首份转储考古 | `Docs/Panic/fullmemdump_first_vmcore_forensics_draft.md` |
| 屏幕交接 | `Docs/Panic/Panic_Memory_Broadcast.md` |
| bbs / 槽位 ABI | `src/include/abi/panic_v2.h` |
| note ABI | `src/include/abi/sparrowos_vmcore.h` |
| 预铺 | `src/init/phase_4_panic_prepare.cpp` |
| 发动 | `src/arch/x86_64/boot/panic_v2.cpp`、`panic_trampoline.asm` |
| 执行官 | `src/panic/main.cpp`（stage1/stage2）、`panic.ld`、`entry.asm` |
| 转储执行体 | `src/debug/fullmemdump.cpp` |
| 页框账本 / MMU / 堆 / 栈 | `src/panic/panic_pmem.cpp`、`panic_mmu.cpp`、`panic_heap.cpp`、`panic_stack.cpp` |
| 离线工具 | `dev_tools/vmcore-inspect/`、`dev_tools/tcg-trace/vmcore-mkcore.py` |
