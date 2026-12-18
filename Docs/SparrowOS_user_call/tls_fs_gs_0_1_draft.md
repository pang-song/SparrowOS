# 0.1 TLS：arch_prctl 与逐 task FS/GS base（草案）

> 草案 — 2026-12-09。**不是契约。** 已过编译 + TCG / KVM / LpVice 实机三组实测
> （A/B/C 三档 + 负例），未冷却，设计方一句话即可覆盖。
> 决策上下文进 git log，本文件只写「查到了什么、准备怎么做」。
>
> 上位文档：
> - `Docs/SparrowOS_user_call/libc_capability_0_1_draft.md` §3（TLS 缺口）
> - `Docs/SparrowOS_user_call/fpu_0_1_0_roadmap_draft.md`（0.1.0 已把 FPU 落地）
>
> 本文回答 0.1 世代的 TLS 部分：
> **`arch_prctl` 支持哪些 code、逐 task 的 FS/GS base 怎么保存恢复、
> FSGSBASE 开不开、选择子到底要不要 DPL3。**
>
> 硬件依据：本机 SDM 副本
> `~/Documents/05-硬件与OS规范/Intel/sdm_txt/by_chapter/`。
> 引用格式 `SDM Vol x §y`。

---

## 0. 一句话

TLS 的完整链路是「**两个 base 值（FS/GS）+ 两个 MSR（FS_BASE / KERNEL_GS_BASE）+ 一个
syscall（arch_prctl）+ 每次任务切换的保存恢复**」。选择子不是关键，**base 才是**；
而 GS 有一个 `swapgs` 造成的「内核态看到的用户 base 在 KERNEL_GS_BASE」的坑。

本文把这条链路拆成：

1. `arch_prctl`(158) 的 code 表与错误语义；
2. 逐 task 的 `fs_base / gs_base` 保存恢复；
3. `CR4.FSGSBASE` 的取舍与纪律；
4. 「选择子要不要 DPL3」的实验设计（本文不预设结论）；
5. 验收矩阵。

---

## 1. 代码现状（开工前核对 / 2026-12-09 已落地）

| 项 | 现状 | 锚点 |
|---|---|---|
| `u_ctx_t` 字段 | `fs_base` + `gs_base`（2026-12-09 加回 GS） | `src/include/Scheduler/task.h` |
| `user_task_init` | `fs_base = 0; gs_base = 0;` | `src/scheduler/user_task.cpp` |
| 任务切换 | `tls::switch_out/switch_in` 与 FPU 同址（`sched_commit_publish`） | `src/scheduler/tls_switch.cpp`、`per_processor_scheduler.cpp` |
| `arch_prctl` | 158 / class 0 FAST；FS/GS 四个 code；CPUID faulting → `-EINVAL` | `src/user/syscall.cpp` |
| MSR 常量 | 三个都有 | `src/include/arch/x86_64/abi/msr_offsets_definitions.h` |
| GDT/TSS 装载 | FS 选择子由编译期常量给定（A/B/C），**GS 选择子不装** | `gs_complex_load_gdt_tss.cpp`、`runtime_processor_regist.asm` |
| `CR4.FSGSBASE` | **关**（`processor_baseline.inc` 的 `CR4_BASE_CLR`）；kernel 读 GS base 走 `RDMSR IA32_GS_BASE` | `processor_baseline.inc`、`GS_complex.h` |
| 用户入口 | `int 227`，asm 侧 `swapgs`；**进入 ring3 前新增 swapgs**（此前缺失） | `Sysdef_exception_entries.asm`、`yield.asm` |
| 入口寄存器 | GPR 全清零（等价 `ELF_PLAT_INIT`） | `user_task.cpp` |
| 用户内存安全访问 | `user_mem::write_u64 / read_span`（只认已驻留 4K 页） | `src/user/user_mem.cpp` |
| SMAP / copy_from_user | 都没有 | 全仓无 `stac/clac` |

---

## 2. SDM 依据（先摆事实，再谈方案）

### 2.1 FS/GS base 在 64 位模式独立于选择子

- **SDM Vol 1 §3.4.2.1**：「In 64-bit mode: CS, DS, ES, SS are treated as if each segment
  base is 0 ... FS and GS are exceptions. Both segment registers may be used as additional
  base registers in linear address calculations.」
- 同节：「Limit checks for CS, DS, ES, SS, FS, and GS are disabled in 64-bit mode.」
- 同节还提醒：「segment register loads may cause the processor to perform segment access
  assists. During these activities, enabled processors will still perform most of the legacy
  checks on loaded values」——**检查发生在“装载选择子”时，不是每次访问**。

### 2.2 选择子的特权检查是 load-time

- **SDM Vol 3A §6.6**：「Before the processor loads a segment selector into a segment
  register, it performs a privilege check (see Figure 6-4) by comparing ... CPL, RPL, DPL.
  The processor loads the segment selector into the segment register if the DPL is numerically
  greater than or equal to both the CPL and the RPL. Otherwise, a general-protection fault is
  generated and the segment register is not loaded.」

即：`DPL >= max(CPL,RPL)` 是 **MOV/POP 装载时**的检查；loaded 之后，64 位模式访问不再做
limit 检查。

### 2.3 NULL 选择子在 64 位模式不检查

- **SDM Vol 3A §6.4.1.1**：「In 64-bit mode, the processor does not perform runtime checking
  on NULL segment selectors. The processor does not cause a #GP fault when an attempt is made
  to access memory where the referenced segment register has a NULL segment selector.」

因此 Linux x86-64 的 `start_thread_common` 用 `loadsegment(fs, 0)`，base 全靠 MSR。

### 2.4 `iretq` 不恢复 FS/GS

64 位模式下 `IRETQ` 只弹 `RIP / CS / RFLAGS / RSP / SS`。**FS/GS 选择子不在 iret 帧里**。
所以：

- 现有 `user_task.cpp` 的 iret 帧只能装 CS/SS，装不了 FS/GS；
- FS/GS 选择子要么 boot 时一次性装好（推荐），要么在入口/出口 asm 里 `mov fs/gs, ax`。

### 2.5 MSR 与指令

| 名称 | 地址 | 说明 |
|---|---|---|
| `IA32_FS_BASE` | `0xC0000100` | 用户 FS base；`swapgs` 不碰它 |
| `IA32_GS_BASE` | `0xC0000101` | **当前** GS base（内核态 = 内核每核 base） |
| `IA32_KERNEL_GS_BASE` | `0xC0000102` | `swapgs` 的另一半（内核态 = 用户 base） |
| `RDFSBASE/WRFSBASE` | 指令 | 只操作 `IA32_FS_BASE` |
| `RDGSBASE/WRGSBASE` | 指令 | 只操作 `IA32_GS_BASE`（**不是** KERNEL_GS_BASE） |
| `CR4.FSGSBASE` | bit 16 | 开启上述四条指令；`CPUID.07H.00H:EBX[0]` |

---

## 3. 关键结论：内核态下的“用户 GS base”在哪里

入口 `swapgs` 之后，内核运行期间：

```
IA32_GS_BASE        = 内核每核 base    （%gs 正常访问 GS 复合体）
IA32_KERNEL_GS_BASE = 当前用户任务的 GS base
```

因此：

| 操作 | 正确写法 | 错误写法与后果 |
|---|---|---|
| `ARCH_SET_GS` | `wrmsr(KERNEL_GS_BASE, x)` | 写 `GS_BASE` → 改掉内核每核 GS，下一次 `get_gs_base()` 崩 |
| `ARCH_GET_GS` | `rdmsr(KERNEL_GS_BASE)` | 读 `GS_BASE` → 返回内核 base |
| switch_out 存 GS | `rdmsr(KERNEL_GS_BASE)` | 同上 |
| switch_in 恢复 GS | `wrmsr(KERNEL_GS_BASE, t->gs_base)` | 同上 |

FS 没有 `swapgs`，内核态 `IA32_FS_BASE` 就是用户的，直接读写。

> **纪律**：内核里不能用 `RDGSBASE/WRGSBASE` 操作用户 GS base；它们只碰 `IA32_GS_BASE`。
> `CR4.FSGSBASE` 已关闭（§5），这些指令在用户态与内核态都会 `#UD`：用户 GS base 必须
> `RDMSR/WRMSR 0xC0000102`，FS base 必须 `RDMSR/WRMSR 0xC0000100`。

---

## 4. 选择子：先做实验，别预设 DPL3

### 4.1 现有文档的结论 vs SDM

`libc_capability_0_1_draft.md` §3.2 的论证是「FS/GS 仍是内核选择子（DPL0）→ `%fs:0` 仍
`#GP`」。按 §2 的 SDM 原文，这条**大概率是误读**：

- 特权检查是 load-time（§6.6），而 iretq 不装载 FS/GS（§2.4），所以返回 ring3 时不会触发该检查；
- 64 位模式 limit 检查全关（§3.4.2.1）；
- NULL 选择子访问不检查（§6.4.1.1）。

也就是说：**选择子 0（NULL）最稳，Linux 同款**；base 由 MSR 决定。DPL3 不是必要条件。

但这是**推理，不是实测**。落实现前用一个 0.1 测试程序把三个变体都跑一遍。

### 4.2 实验设计（三个变体 + 两个负例）

测试程序 `userland/0.1/apps/utls_sel`，`_start` 直接用 syscall：
`arch_prctl(SET_FS, block)`，然后 `mov (%fs:0), %rax` 读回魔数，用 exit code 表达结果。

| 变体 | FS 选择子（boot 装） | FS base | 期望 |
|---|---|---|---|
| A | `0x00`（NULL） | 非 0 用户页 | 读回魔数 → exit 7 |
| B | `0x23`（U_ds_ss_idx\|3） | 同上 | 读回魔数 → exit 7 |
| C | `0x10`（K_DS，DPL0，现状） | 同上 | 由实验定：若 SDM 推理成立，仍 exit 7 |
| N1 | 任意 | 不调 arch_prctl（base=0） | 访问 `%fs:0` → `#PF`/`#GP` 斩杀（证明 base 来自 MSR） |
| N2 | 任意 | 调 `SET_FS` 后 `GET_FS` | 读回等于写入值（证明 MSR 通路） |

`GS` 同法：`SET_GS` 写 `KERNEL_GS_BASE`，用户态 `mov (%gs:0)` 读回；跨一次 `nanosleep`
（可能迁移到另一核）再读一次，验证切换保存恢复。

> 判定：A/B/C 若是全 7，说明选择子不影响，**取 0（最少假设）**；
> 若只有 B 通过，说明厂商实现仍做访问检查，退回 DPL3 并记录。
> 实验数据（机器相关）进 `real_mechain_test`，本仓只留判据与结论。

### 4.3 实测（2026-12-09，KVM `-cpu host`，4 vCPU，SCRIPT 前端）

同一份用户程序 `utls_sel` 在三个 boot 变体下各跑一轮；退出码自报
`0x80 | fs_idx | (gs_idx << 4)`（idx = `选择子 >> 3 & 7`）：

| 变体 | boot 常量 | 用户态读到的 FS 选择子 | exit | 结论 |
|---|---|---|---|---|
| A | `0x00` | `0x00` | 128 | ✅ 全通 |
| B | `0x23` | `0x23`（idx=4） | 132 | ✅ 全通 |
| C | `0x10` | **`0x00`**（被清成 NULL） | 128 | ✅ 全通 |

负例 N1（同一镜像）：`utls_nofs` 直接碰 `%fs:0` →
`kind=fault vec=14(PF) err=0x4 addr=0x0`，进程被斩杀、无 PANIC。

程序末尾还自检 R5：`arch_prctl(GET_FS, 0)` 必须返回 `-EFAULT`（空指针 / 未映射
用户 VA 不得让内核在 ring0 触发 #PF）。实测通过（否则 `utls_sel` 会 exit=10）。

**结论：**

1. **选择子不参与 64 位模式的访问检查**（§2 的 SDM 推理成立）：A/B/C 三档
   `%fs:0` 都读回魔数，`GET_FS` 都等于写入值，跨 4 轮 `nanosleep` 不丢。
2. **C 变体多出一个事实**：boot 期把 `0x10`（DPL0）装进 FS 后，`iretq` 回到
   CPL3 时 CPU 按 SDM 远返回/IRET 的段寄存器收尾规则
   （"`DPL < CPL` 且是 data/non-conforming code ⇒ `SegmentSelector := 0`"）
   把它**清成 NULL**；用户态读到 0，访问照常成功。也就是说 DPL0 选择子
   连「运行期 #GP」都轮不到——它在 iret 边界就被硬件抹掉了。
3. 因此 **FS 选择子取 0**（Linux x86-64 同款，最少假设），固化为
   `tls_experiment.h` 的默认值；实验旋钮保留（改一行 + rebuild 可复现三档）。
4. GS 选择子本轮**不装载**（保持既有值）；用户 GS 访问只依赖 base MSR，
   实测 `%gs:0` 正常。`mov gs, ax` 是否按隐藏描述符改 GS base 未实测，
   不在本实验里冒险（见 `tls_experiment.h` 头注）。

**三组环境（TCG / KVM / LpVice 实机）结论一致：**

| 环境 | A(0x00) exit | B(0x23) exit | C(0x10) exit | N1 |
|---|---|---|---|---|
| QEMU/TCG `-cpu max` | 128 | 132 | 128（被清 0） | vec=14 err=0x4 addr=0 |
| QEMU/KVM `-cpu host` 4 vCPU | 128 | 132 | 128（被清 0） | 同上 |
| LpVice 实机（i5-1135G7，8 线程） | 128 | 132 | 128（被清 0） | 同上 |

> 注：这三轮实验时 `CR4.FSGSBASE` 实际是**开**的（`CR4=0x3706e8` 的 bit16 为 1，
> 早期草案把这一位误读成 0）。实验证明的是 **arch_prctl 路径本身**，与 FSGSBASE
> 是否开启无关；随后设计方拍板**统一关闭**（§5），代码已改，见 §5.5 的复核。

实机原始日志见 `real_mechain_test/logs/20261209_lpvice_tls_fsgs/`。

### 4.4 选择子装载位置（无论选 0 还是 0x23）

- 修改 `runtime_processor_regist.asm`：`mov fs, ax` 的 ax 改由调用方给；
  **不装 GS**（`tls_experiment.h` 头注：GS base 与选择子无关，且 MOV GS 的
  base 副作用未实测）；
- 0 或 0x23 都在 **boot / AP bring-up** 装一次即可，之后不再变
  （AP 走同一个 `gs_complex_load_gdt_tss`，全核一致由构造保证）；
- `user_task_init` 不负责选择子，只负责 base。

---

## 5. `CR4.FSGSBASE`：开不开

### 5.1 事实

- 硬件能力看 `CPUID.07H.00H:EBX[0]`；
- 开启 = BSP + 每个 AP 都置 `CR4.FSGSBASE`（bit 16）；
- 开了之后用户态可以 `WRFSBASE/WRGSBASE` 直接改 base，**不经过 syscall**。

### 5.2 取舍

| | 开 | 不开 |
|---|---|---|
| libc 成本 | `WRFSBASE` 免一次 syscall | 每次 `arch_prctl` |
| 内核 FS 切换 | 可用 `RDFSBASE/WRFSBASE`，省 MSR 写 | 只能 `RDMSR/WRMSR` |
| 纪律 | base 副本不能跨切换信任，switch_out 必须读活值 | 内核是唯一写者，缓存可信 |
| 风险 | 用户可静默改 base，调试时容易误判 | 无 |

### 5.3 决策（2026-12-09 设计方拍板）：**统一关闭**

理由：

1. FS/GS base 的设置是**低频操作**（进程启动、线程创建时各一次），不是性能敏感点；
2. 关掉之后用户态**只有 `arch_prctl` 一条写入路径**，内核可以在这里做统一校验
   （§6.3 的低地址约束），不必再考虑用户静默改 base 的各种边角；
3. 内核原本依赖的两处 `RDGSBASE`（`GS_complex.h::get_gs_base()`、
   `yield.asm::gs_offsetptr_dumper`）改成 `RDMSR IA32_GS_BASE`，两者读的是同一架构
   状态，语义等价、成本可忽略。

代价：用户态若要换 TLS，必须走一次 syscall。0.1 接受这个代价。

### 5.4 关闭后的必须动作（已落地）

| 项 | 处理 |
|---|---|
| CR4 基线 | `CR4_BASE_SET` 去掉 `CR4_FSGSBASE`，移入 `CR4_BASE_CLR`（BSP/AP 共用一个宏） |
| 内核读 GS base | `get_gs_base()` / `gs_offsetptr_dumper` 改 `rdmsr 0xC0000101` |
| 诊断 | kshell `cr 4` 增打 `FSGSBASE/PCIDE/OSXSAVE/UMIP/LA57`，避免再次误判 |
| 用户写入路径 | `arch_prctl` 的 `SET_FS/SET_GS` 只接受低规范半区地址（§6.3） |

### 5.5 复核结果（2026-12-09，TCG）

改动后重建并跑 `tls_fs_gs_0_1`：

- `cr 4` → `CR4 = 0x3606e8`，新打印行 `FSGSBASE=0 PCIDE=1 OSXSAVE=1 UMIP=0 LA57=0`；
- `utls_sel` → `exit=128`（`SET_FS/GET_FS` 与 `%fs:0` 正常，说明内核已不依赖 `RDGSBASE`）；
- `utls_nofs` → `kind=fault vec=14(PF) err=0x4 addr=0x0`，无 PANIC；
- 无 `#UD`（若内核还有 `rdgsbase` 残留，第一条 `get_gs_base()` 就会 #UD + PANIC）。

A/B/C 的选择子结论与 FSGSBASE 无关，沿用 §4.3。若将来重新开启，必须同时恢复
`get_gs_base()` 的 `RDGSBASE` 与 §5.3 的边界纪律，不能只改 CR4。

---

## 6. `arch_prctl`(158) 语义

### 6.1 code 表

| code | 值 | 动作 | 返回 |
|---|---|---|---|
| `ARCH_SET_GS` | `0x1001` | `wrmsr(KERNEL_GS_BASE, x)`；`uctx->gs_base = x` | 0 |
| `ARCH_SET_FS` | `0x1002` | `wrmsr(FS_BASE, x)`；`uctx->fs_base = x` | 0 |
| `ARCH_GET_FS` | `0x1003` | `rdmsr(FS_BASE)`，写用户指针 | 0 / `-EFAULT` |
| `ARCH_GET_GS` | `0x1004` | `rdmsr(KERNEL_GS_BASE)`，写用户指针 | 0 / `-EFAULT` |
| `ARCH_SET_CPUID` | `0x1011` | **不支持** | `-EINVAL` |
| 其余 | — | — | `-EINVAL` |

- class = `SPARROW_SC_FAST`（0），`SPARROW_NR_ARCH_PRCTL = 158`；
- 参数：`rdi = code`，`rsi = addr`（`SET_*` 是值，`GET_*` 是用户指针）；
- `ARCH_GET_*` 的指针写回必须走 §7 的安全拷贝；`addr` 为 0 时 `GET_*` 返回 `-EFAULT`。

### 6.2 为什么 `SET_FS` 也要写 `uctx->fs_base`

`arch_prctl` 与任务切换不在同一临界区，所以这里立刻同步字段，避免「刚设完就切走、
切回时用旧值」的窗口。`SET_GS` 同理。（FSGSBASE 已关，正常路径下 MSR 与 uctx 不会分叉；
同步字段是消除窗口，不是兜底用户态直写。）

### 6.3 边界：只接受低规范半区地址

CR4.FSGSBASE 关闭后，`arch_prctl` 是 base 的唯一写入路径，所以在这里把域收紧成
**低规范半区**：

```c
// bit47 == 0  ⇒  0x0000_0000_0000_0000 .. 0x0000_7FFF_FFFF_FFFF
inline bool is_user_low_addr(uint64_t v) { return (v >> 47) == 0; }
```

- 拒绝内核高半区（bit47=1）与所有非规范值 → `-EINVAL`；
  绝不让它们落到 ring0 的 `wrmsr` 去触发 `#GP`；
- `x = 0` 合法（清 TLS）；
- 0.1 单用户线程，但**任务切换与迁移必须保存恢复**（已由 `tls::switch_*` 实现）。

---

## 7. 前置：安全写用户内存

`ARCH_GET_FS/GS` 是内核第一批「写用户指针」的调用（`write` 是第一批读用户内存的）。
当前没有 `copy_to_user`，也没开 SMAP。用户传野指针 → 内核态 `#PF` → panic。

0.1 先落一个最小原语（与 `write` 共用，见 `console_ring_0_1_draft.md` §4）：

```
KURD_t user_mem::write_u64(process* p, uint64_t user_va, uint64_t value);   // 单 8 字节
KURD_t user_mem::read_span(process* p, uint64_t user_va, void* kdst, uint64_t n);
```

实现（`src/user/user_mem.cpp`）：检查 `va < USER_VA_ARENA_TOP`，按**本进程 AS 根**
显式走 4 级页表，要求 4 KiB 叶子 present；写另要求 `US=1 && RW=1`，然后经
PHYACC 直映射页内偏移写入。失败返回 KURD（`USER_KERNEL_ABI` / `COPY` / `EFAULT`）。
**2026-12-14 起 `read_span / write_span` 在 PTE 缺失时同步补页**（复用 #PF 取页
核心，见 `user_mem_faultin_draft.md`）；`read_u64 / write_u64` 仍只认已驻留页，
供 futex / 退出写等不可分配上下文。不认 2 MiB / 1 GiB 叶子；单次 u64 不跨页。
所有有界的「后续」都写在 `user_mem.h` 头注里。

---

## 8. 逐 task 保存恢复

### 8.1 字段

```c
// src/include/Scheduler/task.h
vaddr_t fs_base = 0;
vaddr_t gs_base = 0;   // 新增；同步删掉「用户 GS base 恒 0」的注释
```

### 8.2 切换

```
switch_out(t):
    if (t->uctx) {
        t->uctx->fs_base = rdmsr(IA32_FS_BASE);          // 或 rdfsbase
        t->uctx->gs_base = rdmsr(IA32_KERNEL_GS_BASE);   // 唯一正确来源
    }
    ... 现有 FPU save ...

switch_in(t):
    if (t->uctx) {
        wrmsr(IA32_FS_BASE, t->uctx->fs_base);
        wrmsr(IA32_KERNEL_GS_BASE, t->uctx->gs_base);
    }
    ... 现有 FPU restore ...
```

- 与 FPU 的 `TS/XSAVES/XRSTOR` 互不依赖，顺序可前可后；
- 必须在真正落地到该任务之前完成（与 WP3 交接点同一纪律）；
- 内核线程 `uctx == nullptr` → 全部跳过；
- 切换路径不得在 IF=0 临界区里做额外阻塞操作（MSR 读写不阻塞，安全）。

### 8.3 首次进入

`user_task_init`：`fs_base = 0; gs_base = 0;`。首次 switch_in 会把 0 写进
`KERNEL_GS_BASE`，这正是「用户 GS base 初始为 0」。
注意 **init 阶段 `init_init.cpp:405-406` 把 `GS_BASE` 和 `KERNEL_GS_BASE` 都设成了内核 base**；
第一次用户切换必须覆盖 `KERNEL_GS_BASE`，否则用户会继承内核 base（信息泄漏 + 访问越界）。
这是 §8.2 的 `switch_in` 必须无条件写的原因。

**2026-12-09 落地时发现的前提缺口**：本仓此前**进入 ring3 时没有 `swapgs`**
（`yield.asm` 的 `idt_style_load` 只有一行 TODO 注释，`sched_commit_and_iret`
也没有）。若只做 §8.2 而不补这一步，`switch_in` 写进 `KERNEL_GS_BASE` 的用户
base 会在用户态不可见；而用户第一次 `int 227` 入口的 `swapgs` 会把它换进
`IA32_GS_BASE`，内核反而带着用户 base 跑 GS 复合体 → 立刻崩。
所以 GS 落地的必要条件是**入口侧成对 swapgs**：

- `idt_style_load` / `fred_uctx_load`（新进入用户上下文）：按帧里 CS.RPL==3 才
  `swapgs`（帧偏移 `15*8+16`；用 `rax` 当 scratch，随后被 `pop rax` 覆盖）；
- `sched_commit_and_iret`：在 `iretq` 前同样按 CS.RPL 判断。该路径从 `cli()`
  一直保持到 `iretq`，swapgs 与 iretq 之间没有可投递中断的窗口（不会踩
  「swapgs 窗口内进中断、入口按内核 CS 不反向 swapgs」的经典坑）；
- 内核线程（CS.RPL==0）一律不 swapgs；内核态始终 `GS_BASE = 内核 base`。

FRED 分支（`fred_uctx_load`）按同样偏移加了 swapgs，但本实验矩阵（TCG/KVM
host 无 FRED）**未实测**，属待验证代码。

---

## 9. 提交拆分（bisect-safe）

1. `user: 新增用户内存安全读写原语`（§7，`arch_prctl` 与 `write` 的共同前置）
2. `arch: FS 选择子装载参数化（0.1 TLS 实验旋钮）`（§4.4；A/B/C 编译期常量）
3. `sched: u_ctx_t 恢复 gs_base + 切换保存/恢复 FS/GS + 用户入口 swapgs`（§8）
4. `usys: arch_prctl 支持 FS/GS（不含 CPUID faulting）`（§6）
5. `boot: 统一关闭 CR4.FSGSBASE + 内核 GS base 改走 RDMSR`（§5；替换原「可选开启」计划）
6. `userland: utls_sel / utls_nofs + tls_fs_gs_0_1 脚本与镜像条目`（§4.2）
7. `Docs: TLS/FS-GS 结论与实测`（本文）

每笔必须可编译；2、3、4 每笔后在 TCG 上跑对应脚本。
纯选择子实验可以先在实验分支做，结论回填本文再入主线。
> 本轮（2026-12-09）1–4、6、7 已落地，并在 **TCG / KVM / LpVice 实机**三组
> 各跑了 A/B/C 三档 + 负例（§4.3 / §10）。

---

## 10. 验收矩阵

| 项 | TCG | KVM | 裸机 | 判据 |
|---|---|---|---|---|
| `SET_FS` + `%fs:0` 读写 | ✅ | ✅ | ✅ | exit=128/132（C 也是 128，选择子被 iret 清 0）；跨 syscall/sleep 值不变 |
| `SET_GS` + `%gs:0` 读写 | ✅ | ✅ | ✅ | 同上（走 KERNEL_GS_BASE） |
| `GET_FS/GET_GS` | ✅ | ✅ | ✅ | 读回等于写入（GET 前后各一次，含 sleep 后） |
| 跨 `nanosleep` 迁移 | ✅ | ✅ | ✅ | 4 轮 5 ms；值不变（切出读活值） |
| 无 arch_prctl 负例 | ✅ | ✅ | ✅ | `kind=fault vec=14 addr=0`，不是 PANIC |
| `WRFSBASE`（用户态直写 base） | — | — | — | 设计方拍板关闭 FSGSBASE（§5），不做；用户态写 base 一律 `#UD` |
| AP 一致性 | ⚠️ | ⚠️ | ⚠️ | 选择子为编译期常量、全核同源；实机任务落到 cpu=0/3/7 均通过，但**未逐核取样** |
| musl 静态 `hello` | — | — | — | 需 `write`+`exit_group`，本轮未做 |

> 选择子实验（§4.2/§4.3）的原始数据进 `real_mechain_test`；本仓只记结论。
> 判据锚点：TCG/KVM 用串口 `##KSH_READY##` + 脚本终局（宪法 §8）；
> 实机无串口，用 SCRIPT 收尾的 `log flush` 落盘日志（三档均
> `status=OK` 等价证据：`utls_sel exit` + `log flush: ok state=READY`）。

---

## 11. 风险清单

| # | 风险 | 处置 |
|---|---|---|
| R1 | `SET_GS` 写错 MSR，改掉内核每核 GS | §3 的表写死；代码里只允许一个 helper 碰 `KERNEL_GS_BASE` |
| R2 | 首次切换没覆盖 `KERNEL_GS_BASE`，用户继承内核 base | §8.3；`switch_in` 无条件写 |
| R3 | 缓存 base 与 MSR 不一致 | switch_out 读 MSR 活值作为唯一事实来源（§5.4） |
| R4 | 用户传非规范/高半区 base → ring0 `#GP` | `arch_prctl` 只收低规范半区地址（§6.3） |
| R5 | `GET_*` 写野指针 → ring0 `#PF` | §7 原语；先做这一拍 |
| R6 | 选择子 DPL3 结论未经实验就固化 | §4.2 三变体实验先行 |
| R7 | iretq 装 FS/GS 的错觉 | §2.4；选择子在 boot/入口 asm 装 |
| R8 | 内核用 `rdgsbase` 读用户 base | §3；GS 只走 `0xC0000102` |

---

## 12. 开放问题（等设计方一句话）

1. ~~**FS/GS 选择子取 0 还是 0x23**？~~ 已实测（§4.3）：取 **0**，A/B/C 都不影响访问，
   且 C(0x10) 会在 iret 边界被硬件清成 NULL。默认值已固化；旋钮保留。
2. ~~**`CR4.FSGSBASE` 开不开**？~~ 设计方已拍板：**统一关闭**（§5.3）。
   内核 `RDGSBASE` 依赖已改为 `RDMSR`；用户态写 base 只剩 `arch_prctl` 一条路径，
   且只接受低规范半区地址（§6.3）。
3. ~~**`ARCH_SET_GS` 是否 0.1 就做全**？~~ 已做全（需同时补用户入口 swapgs，见 §8.3）。
4. ~~**`gs_base` 是否现在加进 `u_ctx_t`**~~ 已加。
5. **`ARCH_SET_CPUID`**：已定不支持，返回 `-EINVAL`，不再讨论。
6. ~~**`user_mem` 第一版边界**：只写**已驻留**的 4 KiB 用户页（不补页、不认大页、
   单次 u64 不跨页），返回 KURD（`USER_KERNEL_ABI` / `COPY` / `EFAULT`）。
   正式 copy_to_user 要不要在这里补缺页，等 `write` 落地时一并拍板。~~
   **已拍板（2026-12-14）**：`read_span` / `write_span` 在 PTE 缺失时**同步补页**
   （复用 #PF 的 `chunk_load_or_found → ummu_chunk_map`），补完重试一次 walk；
   真·未映射 / 不可缺页 VMA / 写只读页 / 分配失败 → `-EFAULT`，不 panic。
   `read_u64` / `write_u64` 保持 strict（futex / 退出写等不可分配上下文）。
   详见 `Docs/SparrowOS_user_call/user_mem_faultin_draft.md`（P1）。
7. **GS 选择子是否要装**：本轮故意不装（§4.4）。若将来要装，先做一次
   「MOV GS 是否按隐藏描述符改 base」的专项实测，再决定放哪个值。

---

## 14. 复现命令（三组环境）

```sh
# 变体切换：改 src/include/arch/x86_64/abi/tls_experiment.h 的
#           SPARROW_TLS_EXPERIMENT_FS_SELECTOR（0x00 / 0x23 / 0x10）后重建
OUT=/tmp/tls
scripts/build_image.sh --initramfs-config "$PWD/configs/initramfs_config.json" \
    --out-dir "$OUT"

# TCG
INITRAMFS="$OUT/initramfs.img" INIT_ELF="$OUT/init.elf" \
  dev_tools/kshell-ci/run-script.sh --mode tcg \
    --script /scripts/tls_fs_gs_0_1.txt --finish NONE --tag tls-tcg

# KVM
INITRAMFS="$OUT/initramfs.img" INIT_ELF="$OUT/init.elf" \
  dev_tools/kshell-ci/run-script.sh --mode kvm \
    --script /scripts/tls_fs_gs_0_1.txt --finish NONE --tag tls-kvm
```

实机（LpVice，机器 profile 管线，日志走 RavenFS kernel 卷）：

```sh
cd ../real_mechain_test
scripts/build_sparrow_image.sh lpvice --set kshell.script.path=/scripts/tls_fs_gs_0_1.txt
scripts/deploy_sparrow_esp.sh lpvice --apply
ssh agent_admin@<lpvice-ip> 'sudo efibootmgr --bootnext 0001'
ssh agent_admin@<lpvice-ip> 'sudo systemctl reboot'
# 机器自动复位回 Linux 后，取最新一份 TLS 日志：
ssh agent_admin@<lpvice-ip> \
  'L=$(sudo grep -l tls_fs_gs_0_1 /rfs-kernel/sparrowOS_logs/kshell_log_*.txt | xargs ls -t | head -1); sudo cat "$L"'
# 读数：utls_sel exit（128=A/C、132=B）；utls_nofs kind=fault vec=14 addr=0
```

判绿：TCG/KVM 看 `##SCRIPT_DONE## status=OK failed=0`；
实机看 `log flush: ok state=READY` 且日志里有上面的 exit/fault 行。

---

## 15. 参考

- SDM Vol 1 §3.4.2.1（Segment Registers in 64-Bit Mode）
- SDM Vol 3A §6.4.1.1（NULL Segment Checking in 64-bit Mode）
- SDM Vol 3A §6.6（Privilege Level Checking When Accessing Data Segments）
- SDM Vol 2B `RET`/`IRET` Operation（far return 对 ES/FS/GS/DS 的
  「DPL < CPL ⇒ selector := 0」收尾规则，§4.3 的 C 变体现象来源）
- SDM Vol 4（`IA32_FS_BASE` / `IA32_GS_BASE` / `IA32_KERNEL_GS_BASE`）
- SDM Vol 1 §13（`RDFSBASE`/`WRFSBASE`/`RDGSBASE`/`WRGSBASE`）
- 本项目：`libc_capability_0_1_draft.md` §3、
  `linux_static_exec_load_study_draft.md` §4.9、
  `initial_stack_auxv_study_draft.md` §2
