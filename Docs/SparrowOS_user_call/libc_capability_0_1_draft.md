# 0.1「libc 能力代」需求调研（草案）

> 草案 — 2026-12-08。**调研结论，不是契约。** 未过编译 / 未过测试 / 未冷却，
> 设计方一句话即可覆盖。决策上下文进 git log，本文件只写「查到了什么」。
>
> 定位：回答 `uabi_versioning_draft.md` §6 待拍板第 2 条——
> 「0.1 的完整调用清单（TLS / 启动期到底需要哪些）」。
>
> 硬件依据：Intel SDM 325462-091（Combined Vol 1/2A-D/3A-D/4）。
> 本机已转换出可检索副本：`/home/PS/Documents/05-硬件与OS规范/Intel/sdm_txt/`
> （`INDEX.md` 为章节索引，`by_chapter/vol*/ch*.plain.txt` 按章切分）。
> 下文引用格式 `SDM Vol x ch y`，具体行号指向该副本。

---

## 0. 一句话结论

0.1 不是「FPU 代」，而是让**静态链接的 musl 程序**把 `_start → main → exit` 走完。
拆开只有四件事：

1. **FPU/SSE 状态可用且不串味**（每任务 512 B FXSAVE 区，开关已在 boot 打开）；
2. **TLS**：`arch_prctl(ARCH_SET_FS)` + `IA32_FS_BASE` + **FS/GS 选择子必须是 DPL3**；
3. **初始栈与 auxv**（已有研究草案，见 §5，本文件不重复）；
4. **补齐 libc 真正会发的 syscall**：`write`、`exit_group` 是硬缺口。

其中 1、2 的内核脚手架**已经在代码里预留但被刻意置空**，0.1 主要是「解禁 + 接线」。

---

## 1. FPU / SSE 状态

### 1.1 SDM 契约（Vol 1 ch 13，Vol 3A ch 2.5）

| 项 | 值 / 位置 | 说明 |
|---|---|---|
| `CR0.MP` | bit 1 | 必须 1；否则 `WAIT/FWAIT` 与 TS 交互不对 |
| `CR0.EM` | bit 2 | 必须 0（有 FPU） |
| `CR0.TS` | bit 3 | 1 = 首次 FPU 指令触发 `#NM`（懒切换用）；0 = 直接可用 |
| `CR0.NE` | bit 5 | 1 = 用原生 `#MF` 报 x87 错，不走 `FERR#` |
| `CR4.OSFXSR` | bit 9 | 1 才允许 `FXSAVE/FXRSTOR` 保存 XMM/MXCSR；用户态 SSE 指令才不 `#UD` |
| `CR4.OSXMMEXCPT` | bit 10 | 1 = 未屏蔽 SIMD 异常走 `#XM`(19) |
| `FXSAVE` 区 | 512 B，**16 B 对齐** | legacy 区 = x87 + XMM + MXCSR |
| `#MF` | vector 16 | x87 未屏蔽异常 |
| `#XM` | vector 19 | SIMD 浮点异常 |
| 初始值 | x87 CW = `0x037F`，MXCSR = `0x1F80` | 新进程必须给这个初始态，不能继承上个进程 |

`FXSAVE` 区只要 16 B 对齐就够；跨页不影响（SDM 明确允许非页对齐以外的任意 16 B 对齐地址）。

### 1.2 现状（代码锚点）

- boot 侧已自证并打开：`init_entry.asm` + `bsp_identity.cpp` 打印 `CR0.TS/EM`、
  `CR4.OSFXSR/OSXMMEXCPT`；`init.elf` 自身允许 `-msse2`。**不需要重做**。
- `kernel.elf` 与所有 OBJECT 库带 `-mgeneral-regs-only`，内核 C++ 不碰 XMM；
  `wheels.asm` 的 `memcpy/memset` 是 GPR-only。**用户态 XMM 在 syscall/IRQ 期间不会被内核改写**。
- `u_ctx_t` 已预留：`xcr0_mask / cr4_mask / drs[8] / gs_base / fs_base / xsave_area / xsave_size`
  （`src/include/Scheduler/task.h` 的 `struct u_ctx_t`），并在 `user_task_init` 里显式置 0，
  注释写明「0.1 起再解禁」。**字段名与语义已定，不需要新增结构体。**

### 1.3 缺口

1. **没有每任务 FPU 保存/恢复**。0.0.x 单用户进程顺序跑，进程 B 会继承进程 A 的
   x87/MXCSR 残留——既是正确性问题（`printf` 的浮点行为随前一个进程变化），
   也是信息泄漏。最低要求：任务创建时写入「FNINIT 后的 512 B 快照」，
   切换时 `FXSAVE` 旧任务 / `FXRSTOR` 新任务。
2. **IDT 缺 `#MF`（16）**。现有 IDT 有 `#XM(19)`、`#MC(18)`，没有 `#MF`。
   打开 FPU 后，x87 未屏蔽异常会落到空门 → `#DF`。0.1 必须补一个
   「按用户态异常斩杀」的入口（与 `#XM` 同一套 `user_fault_kill` 路径）。
3. **`#NM`（7）也没有入口**。若采用懒切换（`CR0.TS=1`），必须先有 `#NM` 处理。
4. **启动横幅的 `cr4.avx` 读错了地方**：`bsp_identity.cpp` 打的是 CR4 bit 27
   （保留位，恒 0），AVX 可用性是 `XCR0.AVX`（bit 2），要 `XGETBV` 才读得到
   （且需 `CR4.OSXSAVE=1`）。这是诊断误报，不影响功能，接 0.1 时顺手修。

### 1.4 建议

**已被 `fpu_xstate_storage_draft.md` 取代**：设计方定的是「全量能力释放」，
所以不用 `FXSAVE`（它会丢 ZMM/opmask/PKRU），改用
**`XSAVES` 压缩格式 + 懒分配 + owner 跟踪**。
不用 FPU 的任务 0 字节 0 周期；只有两个用 FPU 的执行流真正交替时才付
~110 cycles/切换。详见该文件 §5。

---

## 2. XSAVE / AVX（0.1 建议**不开**）

| 项 | 值 |
|---|---|
| `CR4.OSXSAVE` | bit 18；置 1 后 `XGETBV/XSETBV` 可用 |
| `XCR0.X87` | bit 0，**必须为 1**，写 0 → `#GP` |
| `XCR0.SSE` | bit 1 |
| `XCR0.AVX` | bit 2；清 SSE 同时置 AVX → `#GP` |
| XSAVE 区布局 | legacy 0–511，header 512–575（`XSTATE_BV` 在 header 偏移 0），extended 从 **576** 起 |
| 区域大小 | `CPUID.0DH.00H:EBX` = 当前 XCR0 启用状态下标准格式所需字节数 |
| 标准 vs 紧凑 | header `XCOMP_BV[63]`：0 = 标准格式（固定偏移） |

- 0.1 只需要 x87+SSE，**`FXSAVE`（512 B）与 `XSAVE` 的 legacy 区完全兼容**
  （SDM Vol 1 ch 16「Interoperability of the XSAVE Feature Set and FXSAVE/FXRSTOR」）。
- 开 AVX 的额外成本：`XCR0=0x7`、区域 `576 + 256 = 832 B`、用户态切出 AVX 前要
  `VZEROUPPER`（否则后续 SSE 有过渡惩罚，且 `XRSTOR` 语义有坑）。
- 结论（2026-12-08 二次修正）：设计方定「FPU 能力全量释放」——
  **`XCR0` = `CPUID.0DH.0` 用户位 ∩ FPU 掩码 `{0,1,2,5,6,7}`**；
  PKRU / MPX / AMX 剪枝（`CR4.PKE=0`，`WRPKRU` → `#UD`），
  `FXSAVE` 不能作主路径（丢 ZMM/opmask）。存储方案、档位尺寸与切换成本见
  `fpu_xstate_storage_draft.md`。

---

## 3. TLS：FS base 与选择子

### 3.1 SDM 契约

| 项 | 值 | 备注 |
|---|---|---|
| `IA32_FS_BASE` | MSR `0xC0000100` | Vol 4；可用性看 `CPUID.80000001H:EDX[29]` |
| `IA32_GS_BASE` | `0xC0000101` | 用户 GS base（当前恒 0） |
| `IA32_KERNEL_GS_BASE` | `0xC0000102` | `swapgs` 的另一半 |
| `CR4.FSGSBASE` | bit 16 | 开 `RDFSBASE/WRFSBASE/RDGSBASE/WRGSBASE`（`CPUID.07H.00H:EBX[0]`） |
| 64 位模式 | FS/GS **base 只来自 MSR**；装选择子不重装 base | 但**选择子的 DPL 仍参与访问检查** |
| `swapgs` | 只换 GS，不碰 FS | 内核入口已用 |

### 3.2 关键坑：选择子必须 DPL3

长模式下 FS/GS 的 base 与选择子解耦，但数据访问仍做 `max(CPL,RPL) <= DPL` 检查。
当前 ring3 的 iret 帧只装 `CS=0x1b / SS=0x23`，**FS/GS 仍是内核选择子（DPL0）**：

```
src/scheduler/user_task.cpp: u->xtd_ctx.core_ctx.idtctx.iret.{cs,ss}
src/arch/x86_64/Interrupts/*.asm: 用户入口不加载 FS/GS
```

于是即使 `arch_prctl(ARCH_SET_FS)` 把 MSR 写对了，用户态第一条 `%fs:0` 访问仍是 `#GP`。
0.1 必须在进入 ring3 前把 `FS`、`GS` 都装成 `U_ds_ss_idx`（`0x20 | 3 = 0x23`，
`src/include/arch/x86_64/Interrupt_system/loacl_processor.h`）。

### 3.3 `arch_prctl` 语义（Linux 同构）

| code | 值 | 动作 |
|---|---|---|
| `ARCH_SET_GS` | `0x1001` | 写 `IA32_GS_BASE`（0.1 可返回 `-EINVAL`） |
| `ARCH_SET_FS` | `0x1002` | 写 `IA32_FS_BASE` + 记入 `u_ctx_t::fs_base` |
| `ARCH_GET_FS` | `0x1003` | 读回 FS base |
| `ARCH_GET_GS` | `0x1004` | 读回 GS base |

- 0.1 单用户线程，`fs_base` 写进 MSR 后不会有人覆盖；但**任务切换必须保存/恢复**
  （写进 `u_ctx_t::fs_base` 即可，切出时读 MSR、切入时写 MSR）。
- `ARCH_SET_CPUID`（`0x1011`）不需要：默认 `CR4.UMIP=0`，CPL3 可用 `CPUID`。
- FSGSBASE 指令位**不必须**：走 MSR 已够。**2026-12-09 设计方拍板统一关闭**
  （`CR4.FSGSBASE=0`）：用户态写 base 只剩 `arch_prctl` 一条路径，只接受低规范
  半区地址；内核读 GS base 走 `RDMSR IA32_GS_BASE`。详见
  `tls_fs_gs_0_1_draft.md` §5/§6.3。

> **勘误（2026-12-09 实测）**：上面 §3.2「选择子必须 DPL3，否则 `%fs:0` 仍 #GP」
> 的推理不成立。三组环境（TCG/KVM/实机）的 A/B/C 实验证明：64 位模式访问不做
> 选择子 DPL 检查，NULL 选择子（0）即可，base 全由 MSR 决定；DPL0 选择子反而会在
> `iret` 回 CPL3 时被硬件清成 NULL。结论以 `tls_fs_gs_0_1_draft.md` §4.3 为准。

---

## 4. 初始栈与 auxv

已由 `linux_static_exec_load_study_draft.md` §4.9 / §4.10 研究过，本文件只确认结论：

- 布局：`argc, argv[], NULL, envp[], NULL, auxv[], AT_NULL`，`sp` 16 B 对齐；
- musl 静态启动必需：`AT_PAGESZ / AT_PHDR / AT_PHENT / AT_PHNUM / AT_ENTRY / AT_RANDOM /
  AT_UID / AT_EUID / AT_GID / AT_EGID / AT_SECURE / AT_EXECFN`；`AT_HWCAP` 可给 0；
- 现状：`process_map_stack` 只给 `stack_top`，**没有压 argc/argv/auxv**（全仓 grep 无 `auxv`）；
- `AT_PHDR` 要求 ELF 头 + 程序头落在某个已映射段内；没有覆盖时置 0，用户态不能依赖。

**这部分的缺口是独立的一跳**，与 FPU/TLS 不耦合，可以并行开工。

---

## 5. 0.1 syscall 最小面

SparrowOS 的 nr 空间与 Linux 对齐（`int 227` + class 位，见 `direct_syscall_abi_draft.md`），
已实现 6 个：`9 mmap / 10 mprotect / 11 munmap / 12 brk / 35 nanosleep / 60 exit`。

按「静态 musl 程序跑通 `_start → main → exit`」反推，按必要性分三档：

### 5.1 硬缺口（不做就跑不完）

| nr | 调用 | 谁在用 | 最小语义 |
|---|---|---|---|
| 231 | `exit_group` | `exit()` 的最终出口（musl 走 `exit_group` 不走 60） | 与 `exit` 同处理即可 |
| 158 | `arch_prctl` | `__init_tls` 设置 FS base | 只支持 `SET_FS/GET_FS`，其余 `-EINVAL` |
| 1 | `write` | `printf` / `puts` 落到 stdout | 0.1 可只支持 fd 1/2 → 串口或屏幕；见 §7 待拍板 |
| 0 / 2 / 3 | `read/open/close` | 一般不用；`open` 留给 0.2 | **不做**（`-ENOSYS`） |

### 5.2 软缺口（启动路径可能碰、给了更稳）

| nr | 调用 | 说明 | 建议行为 |
|---|---|---|---|
| 218 | `set_tid_address` | musl 主线程通常不调；为 rseq / `clear_child_tid` 预留 | 记 tid，返回 tid |
| 273 | `set_robust_list` | pthread 初始化路径可能调 | 记指针，返回 0 |
| 334 | `rseq` | musl 1.2.4+ 会尝试注册 | **返回 `-ENOSYS` 即可**，libc 会降级 |
| 14 | `rt_sigprocmask` | 部分 libc 启动会调 | no-op 返回 0（0.1 无信号） |
| 13 | `rt_sigaction` | 同上 | 返回 0 或 `-ENOSYS`，需实测 |
| 39 | `getpid` | `tmpfile` 等惰性路径 | 返回 pid |
| 102/107/104/108 | `getuid/euid/gid/egid` | 可由 auxv 满足，但直接给更省事 | 全返回 0 |
| 228 | `clock_gettime` | 时间函数 / `nanosleep` 校验 | 需 TSC→ns 或 HPET 现状 |
| 318 | `getrandom` | 仅在 libc 需要额外熵时 | 可 `-ENOSYS`（`AT_RANDOM` 已给种子） |

> 判断依据是「静态 musl 的 `__init_libc / __init_tls / __init_ssp` + `printf` + `exit`」。
> 具体哪个版本调了哪个，**必须用真实 musl 产物跑一遍实测**，不能只靠清单推断。

### 5.3 明确不做（保持 0.2 边界）

`openat/read/close/lseek/fstat`、file-backed `mmap`、`futex`、`clone`、`wait4`、任何信号投递。

---

## 6. ELF 侧前置

- 加载器已支持非页对齐段首（0.0.x 已放宽 ABI，`check_elf.sh` 通过）；
- `ET_EXEC` 与 `ET_DYN`（static PIE）都应能吃，`AT_BASE=0`；
- `PT_TLS` **不需要内核处理**：musl 靠 `AT_PHDR` 自己解析并 `mmap` TLS 块，
  所以「ELF 头/程序头所在段必须保留映射」是硬前提；
- `p_memsz > p_filesz` 的 bss 尾巴已由 anon 绑定支撑（现状复用）。

---

## 7. 待拍板

1. **FPU 切换策略**：见 `fpu_xstate_storage_draft.md` §8（已定全量能力，
   剩 `XSAVES`/`XSAVEOPT` 优先级、懒分配时机、SMP `XCR0` 一致性等）。
2. ~~`XCR0` 是否启用 AVX~~ —— 已拍板：FPU 能力全量释放，
   `XCR0` 取 `CPUID.0DH.0` 用户位 ∩ `{0,1,2,5,6,7}`；PKRU/MPX/AMX 剪枝。
3. **`write` 放不放 0.1**：不放则「能跑」只能用 exit code 判；放则要定「fd 1/2 去串口还是 GOP」，
   且暗示一个最小 fd 表（与 0.2 的 VFS 边界需要划清）。
4. **`#MF` / `#NM` 入口**：`#MF` 无论哪种策略都必须补；`#NM` 只在 B 方案需要。
5. **`AT_RANDOM` 熵源**：`RDRAND` / `RDSEED`（需 `CPUID.07H.00H:EBX[18]`）/ TSC 混合。
   安全等级由设计方定；0.1 单用户可先接受弱熵，但要写明。
6. **FPU 状态区的分配方式**：512 B 从 FPA 单独取页，还是随 `u_ctx_t` 一起 `new` 一块
   对齐内存（需保证 16 B 对齐；FPA 页天然满足）。
7. ~~**是否顺带开 FSGSBASE**~~：已定 **不开**（§3.3，2026-12-09 拍板）。

---

## 8. 验收设想（供后续拆跳）

| 测试 | 判据 |
|---|---|
| `x87/SSE 自检` | 手写 asm：`FNINIT` 后算 `1.0/3.0`，与预期位模式比对；`movaps` 页内对齐访问 |
| `TLS 自检` | `arch_prctl(SET_FS)` 后 `%fs:0` 读写；跨两次 syscall 值不变 |
| `进程间 FPU 隔离` | 进程 A 把 MXCSR 改成非默认值后退出；进程 B 启动读到 `0x1F80` |
| `FPU 异常` | 未屏蔽 x87 除零 → `#MF` 斩杀（不是 `#DF`） |
| `musl hello` | 静态 musl `puts("hi")`；exit code 0；无 `#PF`/`PANIC` |
| `TLS 负例` | 不实现 FS 选择子时 `%fs` 访问必须 `#GP`（证明这个坑真实存在） |

验证载体（2026-12-08 修正）：**TCG 验 P2 + 兜底链，LpVice 实体机 + SPDB 验 P3 + `XSAVES`**；
不在 LpVice 上部署 KVM。矩阵与判据见 `fpu_xstate_storage_draft.md` §6.1。

---

## 9. SDM 检索对照（本机副本）

| 主题 | 文件 | 关键锚点 |
|---|---|---|
| `CR0/CR4` 位定义 | `by_chapter/vol3A/ch2.plain.txt` | `CR4.OSXSAVE` / `FSGSBASE` / `OSFXSR` / `OSXMMEXCPT` |
| `XCR0` 位与写规则 | 同上 | Figure 2-8 XCR0；`#GP` 条件 |
| XSAVE 区布局 | `by_chapter/vol1/ch13.plain.txt` | §13.4、header 512–575、extended 576 |
| XSAVE 启用顺序 | `by_chapter/vol3A/ch16.plain.txt` | `CPUID.0DH`、`XSTATE_BV`、FXSAVE 互操作 |
| `FXSAVE/FXRSTOR` | `by_chapter/vol1/ch10.plain.txt`、`vol2A/ch3` | 512 B、16 B 对齐 |
| `IA32_FS_BASE` 等 MSR | `by_chapter/vol4/ch2.plain.txt` | `C0000100H/0101H/0102H`、`CPUID.80000001H:EDX[29]` |
| `SWAPGS` | `by_chapter/vol3A/ch2.plain.txt` | 与 `IA32_KERNEL_GS_BASE` 交换 |
| 栈/auxv | 本项目 `linux_static_exec_load_study_draft.md` | SDM 不定义，走 SysV ABI |
