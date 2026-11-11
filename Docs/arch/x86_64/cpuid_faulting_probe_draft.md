# CPUID faulting（`MSR 140H` bit0）行为探测 —— draft

> 状态：**draft / 行为探测方案**（不是 spec；本文件不落代码，随时可改可删）
> 建立：2026-11-04
> 事由：设计方裁定 —— **ring3 引爆 panic 这次可以接受**。panic 已能产出全量内存
> 转储，转储直接交给 AI 事后分析，所以「以崩溃为探针」是当前最便宜的取数手段。
> 本轮只做**行为探测**：不做 CPUID 模拟器、不做用户态 ABI、不做 #GP 语义。
> 边界（§7.8）：本文件只写机制 / 方法 / 判据；转储文件名与哈希、机器型号与序列号、
> 串口原始行一律进 `real_mechain_test`。
> 上游依据：`Docs/arch/x86_64/` 无同类文档；机制外部依据为 Intel SDM 325462-091
> Vol.4 Table 2-53 / 2-56 / 2-57 / 2-61（同号不同义，见 §3）。

---

## 0. 一句话

用一个一次性 CPL3 蹦床 + 一条 gate 化的 #GP 分支，把「这颗 CPU 到底有没有
CPUID faulting、触发时现场长什么样」压成**一次可归因的 panic**，读数从转储里取。

---

## 1. 为什么这次允许 panic（并把 panic 当仪器）

正常纪律下「ring3 能把内核搞崩」是红线。本次例外成立必须同时满足以下四条，
少一条就不许开这个实验：

1. **只活在实验开机档**：`/boot.cfg` 的 gate 关着时，代码路径与今天逐字节一致；
   默认启动链不得携带 `bit0=1`（否则任何用户态 `cpuid` 都会打转，见 §4）。
2. **一次开机只回答一个问题**（行为空白纪律 §1.5）：本文件所有 P-x 一次只开一条。
3. **期望值先落串口，再引爆**：转储是「事后证据」，不是「唯一证据」。蹦床进入
   前必须先打出期望 RIP / CPUID leaf / 当前 MSR 值，否则 dump 里看到的东西
   无法与"我以为我干了什么"对齐。
4. **结论只写"该机型表现"**，不升格成"架构保证"。

顺带收益：这次也是**异常路径上 panic → panic.elf → 全量转储 → RavenFS 落盘**
链条的第一次实战检验（此前验证过的是 init 的 `leave_with_log` 主动转储）。

---

## 2. 观测仪器盘点（现有能力，零新增）

| 部件 | 位置 | 对本次探测的用处 |
|---|---|---|
| `panic_v2()` / `panic_gate()` | `src/arch/x86_64/boot/panic_v2.cpp:220` | 现场冻结 + SMP 停核；本实验的"按下快门" |
| BBS v9 `panic_context::x64_context ctx` | `src/include/abi/panic_v2.h:56` | 异常帧随 BBS 页留在 RAM 里 → **本身就在转储内** |
| `panic_dump` / `fullmemdump` | `src/include/panic/panic_dump.h` | 同一次开机接管（不重启、DRAM 不清），note 最后写 = 完成语义 |
| 帧留证 `wraith::log_exc_frame()` | `src/include/debug/wraith_probe.h:83` | 一行写尽 `cs / lo / rip / irsp / rfl / err`，落 `interrupt_log_ring`（在 RAM → 也在转储内） |
| 串口 | `polling_putc` | 唯一能在 CPL3 崩溃前留下"我打算做什么"的通道 |

**关键认知**：转储本体只有物理内存载荷，异常帧不在 ELF note 里（首份 vmcore 的
note 是 `flags regs=0`）。帧的获取有三条互相独立的冗余路径：
串口行 → 黑匣子环 → BBS 页（后两者都在转储的内存里）。

---

## 3. 被测对象（只留探测相关的事实）

| 事实 | 内容 |
|---|---|
| 寄存器 | `MSR 140H`（`MSR_FEATURE_ENABLES` / 旧名 `MISC_FEATURES_ENABLES`），**Thread scope** |
| 位 | bit0 = `CPUID_GP_ON_CPL_GT_0`："Causes CPUID to #GP if CPL greater than 0 and not in SMM." |
| 级别 | **非体系结构**：不在 Vol.4 Table 2-2；只出现在 per-model 附加表（Core Ultra 7 = 2-53、Xeon 6 P/E = 2-56/2-57，Xeon Phi 2-61 该位 Reserved） |
| 枚举 | **没有**。无 CPUID 位；`MSR_PLATFORM_INFO(0CEH)` bit31 在本版所有型号表里都被标 Reserved（Linux 头仍留旧定义 = 历史遗留） |
| 豁免 | CPL=0 不触发；**SMM 内不触发** |
| 复位 | RESET 清零；不随任务切换变化 |
| TCG | QEMU 11.1.3 无 `cpuid-fault` flag、二进制内无 `MISC_FEATURES` 字符串 → 见 §7 |

推论（要写进结论的措辞里）：**没有合法探测路径**，只能"写 → 回读 → 实跑"三步自证；
"回读为 1"不等于"真的会 trap"，必须让 ring3 亲自跑一次 `cpuid` 才算数。

---

## 4. 阻塞项 P-0：今天这么做只会挂死，不会 panic

这是本次实验能否成立的第一道门，必须先说清楚。

现状（`src/arch/x86_64/Interrupts/exceptions_handler.cpp`）：

```cpp
// :36
static void general_protection_handler(x64_standard_context_v2* frame, uint64_t errcode) {
    const uint64_t cs = IDT_CS(frame);
    const uint8_t  lo = (uint8_t)(cs & 0x3);
    if (lo == 0x3) {
        // 用户态,根据错误码处理
        // TODO: 实现用户态 GPF 处理      // :39-42 ← 空分支，直接 return
    } else { ... panic_v2(...); }
}
```

返回后汇编尾部是 `iretq`（`Sysdef_exception_entries.asm:199`，宏
`EXCEPTION_ENTRY_WITH_ERRCODE` 的尾部），于是：**CPL3 的 CPUID → #GP → 处理完
iretq 回原指令 → 再 #GP → …** 形成死循环。后果：

- 拿不到 panic，拿不到转储，只拿到一台"看起来卡住"的机器；
- `panic_gate()`（入口在 `Sysdef_exception_entries.asm:166`）在无 owner 时直接
  返回，不会替我们兜住；
- 其它 CPL3 分支同样是死路：`#PF` 空分支（`:20-23`）、`#BP` 直接无限
  `cli; hlt`（`:89-97`，无条件、不分 CPL）。

**P-0 要求（草案，不在此落代码）**：在 `general_protection_handler` 的 `lo == 0x3`
分支加一个**默认关闭**的探测门：

```
if (probe::ring3_gp_panic) { wraith::log_exc_frame("GP-user-probe", frame, errcode, 0);
                             panic_v2(frame, "ring3 #GP probe"); }
```

- 只需要改**这一处**：#GP 是本次唯一需要的向量（见 §5.0 的双 RIP 设计），
  FRED 路由（`:209`）调用的是同一个 handler，IDT / FRED 两条入口自动覆盖。
- gate 关着时行为与今天完全一致 —— 这条是硬要求，不能借机"顺手把用户态 #GP
  做成 panic"，那是另一个议题。
- 不许改 `breakpoint` / `page_fault` 的现有分支来迁就本实验。

---

## 5. 探测设计

### 5.0 蹦床（一次性 CPL3 载体）

用户态 ABI 的排期在 11 月（见 `Docs/用户态展望…（扩写版）.md`），本实验**不依赖**它：
用 kernel 内部的极小蹦床 —— U=1 的代码页 + U=1 的栈页，`iretq`（或 FRED 使能时的
`eretu`）装帧到 CPL3。

**核心技巧：不实现"从 CPL3 返回"。** 蹦床里两条指令串起来，两种结局都是 #GP，
用 **RIP 区分**，因此只需要一个向量、一个 gate：

```
A:  cpuid                     ; 期望 RIP == A → 被 trap
B:  wrmsr / mov %cr0,%rax     ; 期望 RIP == B → cpuid 存活，落到了这条必 #GP 的指令
```

判读：

| dump 里的 RIP | 结论 |
|---|---|
| `== A` | CPUID 在 CPL3 被 trap（bit0 生效） |
| `== B` | CPUID 正常执行完（bit0 无效 / 未生效） |
| 其它 | 蹦床或装帧有问题 → 判废（§7），不是 CPU 结论 |

冗余面包屑（写进用户栈页，转储里看得见，且不依赖寄存器解析）：

```
[0]  = "PRE\0"   在 cpuid 之前写
[8]  = cpuid 的 EAX/EBX/ECX/EDX（16 B）
[32] = "POST"    在 cpuid 之后写
```

- `PRE` 有、`POST` 无 → 卡在 `cpuid`；
- 两者都有 → `cpuid` 跑完了；
- 连 `PRE` 都没有 → 根本没进蹦床。

约束：stub **不碰 GS/FS**（入口已按 `cs&3` 做 swapgs 判定，别自己再动）；
代码页 U=1 且不可写，栈页 U=1；一次开机只跑一次，跑完即崩，不回收。

### 5.1 P-1 存在性与可写性（CPL0，不碰 ring3）

- **已知**：无枚举位（§3）。
- **空白**：这颗 CPU 上 `140H` 是否存在、bit0 是否可写、写入是否被吞。
- **实验**：`rdmsr 140H` → 记录原值 → `wrmsr(原值|1)` → `rdmsr` 回读 → 记录 →
  `wrmsr(原值)` 恢复。
- **判据**：
  - `wrmsr` 直接 #GP → 内核态 panic，dump 里 vector=13 / RIP=wrmsr / CPL0 →
    **不支持**，整个系列终止（这是一次"正常"的 kernel panic，顺带验证 CPL0 侧链路）；
  - 回读 bit0==0（写被吞）→ 记为不支持（或需额外条件），终止；
  - 回读 bit0==1 → 进 P-2。
- **前置**：无。

### 5.2 P-2 内核态 CPUID 不受影响（反面对照）

- **空白**：开了 bit0 之后，CPL0 的 `cpuid` 是否仍自由（SDM 说豁免）。
- **实验**：bit0=1 状态下，在 kernel 里执行一次 `cpuid` 并与 bit0=0 的结果比对。
- **判据**：不 panic 且结果一致 → 豁免成立，可以放心让 panic.elf 继续用 CPUID；
  触发 #GP → 与 SDM 矛盾，**立刻停止**全部后续（说明我对这颗 CPU 的理解是错的）。
- **前置**：P-1。

### 5.3 P-3 对照 A：蹦床自证（bit0=0）

- **空白**：CPL3 帧能不能被 `panic_v2` 正常消化（含 GS/栈/黑匣子）。
- **实验**：bit0=0，蹦床只做 `wrmsr`（一条必 #GP 的指令）。
- **判据**：dump 出现 vector=13、`cs&3==3`、RIP==B、errcode 记录在案，
  且 panic.elf 摘要/落盘 `rc=0` → 全链路（蹦床 → #GP → gate → panic → 转储）通，
  后续两条才有意义。
- **前置**：P-0。

### 5.4 P-4 对照 B：bit0=0 时 ring3 `cpuid` 不 trap（基线）

- **空白**：`cpuid` 本身在 CPL3 是否默认就 #GP（应当不会）。
- **实验**：bit0=0，完整蹦床（`cpuid` + 面包屑 + `wrmsr`）。
- **判据**：RIP==B、`POST` 存在、`[8]` 里是可信的 CPUID 结果 → 基线成立。
  若 RIP==A → 说明**不开这个位也会 trap**（那是别的机制，如 hypervisor），
  本机不具备裸金属条件，判废。
- **前置**：P-3。

### 5.5 P-5 实验 C：bit0=1 时 ring3 `cpuid`

- **空白**：全部未知 —— 这是本文件唯一的真正问题。
- **实验**：P-1 置 bit0=1 → 同一份蹦床 → 观察。
- **判据**：
  - RIP==A、`POST` 缺失、vector=13、`cs&3==3` → **支持**。同时记录 errcode
    （预期 0；非 0 则要解释是哪一段 selector 的问题）与当时的 `rax/rcx`
    （CPUID 的 leaf/subleaf，是"确实是 CPUID 而不是别的东西"的最强证据）。
  - RIP==B、`POST` 存在 → 回读骗人，**不支持**（记为"MSR 可写但不生效"）。
  - 其它 → 判废。
- **前置**：P-1、P-3、P-4。
- **额外自证**：从 dump 里取 RIP 处的字节，应当恰好是 `0F A2`（CPUID 的编码）；
  P-3 的那份则是 `0F 30`（WRMSR）。这条把"RIP 对上了"升级成"指令字节对上了"。

### 5.6 P-6 每核与 SMT 兄弟（Thread scope）

- **空白**：只在 BSP 上置位时，AP 的 ring3 `cpuid` 会不会也被 trap。
- **实验**：P-5 通过后，把同一蹦床搬到 AP 上再跑一次（跑之前**不**在 AP 上写 MSR）。
- **判据**：AP 上 RIP==B（存活）→ 确认 per-thread，全系统一致必须逐核写；
  AP 上 RIP==A → 与 scope 描述矛盾，记录并查 FRED/GS 侧是否有别的东西在兜。
- **前置**：P-5；且需要"在指定核上跑一次性 CPL3 代码"的调度支持（当前未就绪，
  归第二波）。

### 5.7 P-7 清位恢复

- **空白**：`wrmsr bit0=0` 后能否回到基线（实验态可退出）。
- **实验**：P-5 之后不重启，写回 0，再跑一次蹦床。
- **判据**：RIP==B、`POST` 存在 → 这一位就是开关本身，实验可逆。
  若仍是 RIP==A → 位不可清（或存在锁存），必须记为"一次性、需重启"，
  这会直接决定将来能不能把它做成运行时特性。

---

## 6. 判据矩阵（一表速查）

| 观测组合 | 含义 | 动作 |
|---|---|---|
| vector=13, RIP=A, POST 缺, `0FA2` | CPUID faulting 生效 | 记「支持」，进 P-6/P-7 |
| vector=13, RIP=B, POST 在 | 位无效/被吞 | 记「不支持（可写不生效）」 |
| vector=13, RIP=B, POST 在，但 bit0 回读=1 | 同上，且 SRAM 回读不可信 | 写进结论：回读不能当判据 |
| vector≠13 或 RIP 不在 A/B | 蹦床/装帧/其它机制 | 判废，不加解释地重做 |
| 无 dump（只见挂死） | P-0 没生效或走了别的 CPL3 分支 | 先修 P-0，不许读串口猜结论 |

---

## 7. 判废条件与红线

1. **TCG 一律不可测**。QEMU 11.1.3 无该 flag、二进制无相应字符串，`wrmsr 140H`
   大概率直接 #GP。TCG 上 P-1 就炸时只能记「环境不可测」，**禁止**记成「CPU 不支持」。
2. **virtualized guest 不算**。VMX 会把 CPUID 变成 VM exit，结论与裸金属无关。
3. **热重启残留**：读 vmcore 先看 note 元数据再读载荷 —— 首份转储 94.8% 是上一轮
   Linux 的脏页（`Docs/Panic/fullmemdump_first_vmcore_forensics_draft.md`）。
4. **转储不完整**：note 是最后写的，note 无效 = 半形文件，不得当证据。
5. **只信一次开机一个变量**：P-3/P-4/P-5 必须各自独立开机（或至少独立段落 +
   独立落日志），否则 RIP 的归因会被上一条残留的 MSR 状态污染。
6. **不许为了"看起来完整"把 bit0 留在默认启动路径上**。

---

## 8. 代价与开机档

- 每次实验 = 一次启动 + 一次全量转储（首份量级 34,039,923,396 B / 9 段；
  1 GiB 级写入空档实测秒级，整份是数十秒到分钟级），必须留足时间。
- 建议 gate（草案，命名待设计方定）：
  `probe.cpuid_fault = 0 | p1 | p3 | p4 | p5 | p6 | p7`，一次只选一档；
  缺省 `0` = 不进探测代码、不写 `140H`、不建蹦床页。
- 蹦床页建议用固定物理页（便于在 dump 里直接定位），并在串口打它的 PA。

---

## 9. 交付物

1. 一句话结论：`支持 / 不支持 / 环境不可测`，并附机型（`real_mechain_test` 侧）。
2. 转储内证据清单：vector、errcode、RIP、CS、RAX/RCX、RIP 处指令字节、面包屑。
3. 回填纪律：机制结论进本文件 §3 与 §6（条目降级为一行「已刻画」）；
   原始读数、转储文件名与哈希一律进 `real_mechain_test`。

---

## 10. 明确不做

| 不做 | 理由 |
|---|---|
| CPUID 模拟器 / #GP 处理语义 | 本轮只要"有没有" |
| 用户态 #GP 上报（信号 / 杀进程） | 属用户态 ABI，11 月议题 |
| SMM 内 CPUID 探测 | 无法可靠构造 SMM 现场，登记为域外 |
| 把 bit0 变成运行时特性 | 先有 P-7 的可逆性结论再谈 |
| 性能评估（每次 cpuid 一次 #GP 的代价） | 属启用后的第二层问题 |

---

## 附：与其它文档的关系

| 文档 | 角色 |
|---|---|
| 本文件 | **行为探测方案**（怎么用一次 panic 问清一个问题） |
| `Docs/Panic/panic_postmortem_arch_draft.md` | panic.elf 接管与转储的架构依据 |
| `Docs/Panic/fullmemdump_first_vmcore_forensics_draft.md` | 转储解读的教训（先看 note，再看载荷） |
| `Docs/Debug/WRAITH/`、`src/include/debug/wraith_probe.h` | 异常帧留证原语 |
| `real_mechain_test/` | 机器事实与实验报告（本文件不复述读数） |
| `_spec.md`（暂缺） | 编译 + 测试 + 冷却后的冻结契约 |
