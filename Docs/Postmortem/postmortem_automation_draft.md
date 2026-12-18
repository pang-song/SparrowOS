# 转储事后分析自动化（工具集设计草案）

> **状态**：draft（编译 + TCG 首验已过，尚未在真机多份转储上冷却）
> **日期**：2026-11-09
> **性质**：本目录的**唯一权威**——工具集规格、阶段划分、机器可读契约都写在这里。
> `dev_tools/postmortem/` 只放实现与薄壳 README，**不复述**判据。
> **纪律：改工具 ⇒ 同一回合改本文**；两处冲突以本文为准并立刻修正薄壳。
> **配套代码**：`dev_tools/postmortem/`（stage 0/1/2/3 已落地，4 为 triage）、`dev_tools/vmcore-inspect/`、
> `dev_tools/tcg-trace/vmcore-mkcore.py`、`dev_tools/wraith/`、`dev_tools/tcg-trace/ring-dump.py`。

---

## 0. 这个目录为什么单独存在（MECE 边界）

转储取证天然分两半，**边界是"跑在谁身上"**，不是"和内存在不在打交道"：

| 目录 | 管什么 | 判据（一句话） |
|---|---|---|
| `Docs/Panic/` | **生产者**：panic 世界怎么把现场留在盘上（bbs / note ABI / PT 冻结 / 落盘卷 / 时间源） | 跑在 **guest** 上，且是"临死时" |
| `Docs/Debug/` | **抓样本**：TCG trace、WRAITH 截停、故障注入、kvm-run——在线/半在线取证 | 跑在 **guest 或 QEMU** 上，且是"活着或刚冻结时" |
| **`Docs/Postmortem/`（本目录）** | **消费者**：拿到 `.vmcore` / `.core` / `.serial` 之后，怎么把事实挖出来并写成可复核的报告 | 跑在 **host** 上，输入是**一份静态文件** |

交接物就是三个文件：`.vmcore`（物理视角）、`.core`（虚拟视角）、`.serial`（旁证）。
谁产出的不重要——真机 panic、TCG 截停、KVM 冻结，分析侧吃的是同一种东西。
这条边界让本文可以**完全不提**某个具体 bug，也让 `TCG_TRACE_ARSENAL.md` 不必
长出一节"拿到 dump 之后怎么办"。

---

## 1. 唯一判据

> **拿到一份转储，能不能在不着手改代码、不重跑机器、不依赖上次会话记忆的前提下，
> 复现出因果链，并让第二个人只靠报告里的原始值就能复核。**

由此推出三条硬约束，贯穿全部阶段：

1. **工具只产出"事实 + 指纹"，不产出因果结论。**
   结论区在报告里留空由人填。工具一旦替你下结论，错了也不会有人发现。
2. **每个阶段都要能独立失败。**
   退出码三态：`ok` / `partial` / `unavailable(reason)`。一个阶段挂了不许拖垮整份
   报告——`unavailable` 本身就是证据（"这项没法回答，因为……"）。
3. **业务面只给骨架，不给内容。**
   事件源、日志载体、字段含义随业务变（r8169 战役就是活例，见 §3.5）。契约只能钉
   "事件长什么样、什么情况下不许合并"，钉不住"这次该去读哪份日志"。

---

## 2. 形态取舍：不做一个大程序，也不做一堆散脚本

**结论：一份契约 + 一条 DAG + 单一入口 + 各阶段独立可跑。**

理由（按重要性）：

1. **依赖面完全不重叠**：读 dump 要 C++（直接 include `abi/` 头，布局漂移编译期炸）、
   走页表在 8 GiB 上 Python 太慢；PT 解码要 libipt（C++）；栈要 gdb。
   捆成一个程序 = "只想看遗言"也得装 libipt。
2. **可复跑**：每阶段的命令与输出都要能原样贴进报告（用户点名的要求）。
3. **可降级**：阶段之间只通过 JSON 通信，失败就少一块，不影响别的。

反面：散脚本没有 schema、没有统一入口，三个月后没人维护。所以必须有
`facts.json` 契约和 `run.sh`。

```
dev_tools/postmortem/
  run.sh             唯一入口：run.sh <dump> [--stage 0,2] [--all] [--elf K]
                     [--allow-mismatch] [--events <dir>]
  pm-dump.cpp        stage 0/2/3 的读取器（由 dev_tools/vmcore-inspect 升格；
                     直接 include src/include/abi/*.h）→ facts.json
  pm-mkcore.py       vmcore-mkcore.py 的 --from-note 封装（见 §6 欠账 2）
  pm-pt.cpp          libipt 封装：单环全解（**等宿主装 libipt**；triage 不需要
                     libipt，已在 pm-dump 里 —— 它只是读内存）
  pm-timeline.py     时间线合并骨架：只认事件形状，不认业务（见 §3.5，未落地）
  stage_0..4.py      各阶段判定（吃 facts.json，各写自己的小 JSON）
  selftest.py        宿主自测：用真实 kernel.elf 合成一份匹配转储，跑全链路并断言
  events/            业务自定的事件源适配器（**不在契约内**；附 README 约定）
  render.py          facts.json + stages/*.json → report.md
  facts.schema.json  facts.json 的机器可读契约（schema_version 在此）
```

**产物布局（每份 dump 一个目录，可 diff、可复跑）**：

```
out/<dump-stem>/
  meta.json          输入 sha256、kernel.elf 指纹、工具版本、完整命令行
  facts.json         唯一机器可读事实源（stage 0/2/3 的读取结果）
  core.virtual       stage 1 产物（稀疏；gdb 用）
  stk/*.txt          gdb 批处理**原始输出**（原样保留，不加工）
  pt/cpuNN.tsv       PT 解码结果
  timeline/*.tsv     各时钟域的原始事件 + 合并结果（仅当接了适配器才有；见 §3.5）
  stages/*.json      各阶段结论（ok / partial / unavailable + reason）
  report.md          骨架 + 事实 + 判据；结论区留空
```

**纪律**：`facts.json` 只增不改——新增字段尾部追加，`schema_version` 自增；
渲染器遇到未知字段必须忽略而不是报错。

---

## 3. 五阶段 DAG + 一个开放性扩展

顺序按"每步都能独立出结论"排，不按代码依赖排。

| # | 阶段 | 输入 | 输出 | 失败模式 |
|---|---|---|---|---|
| 0 | **自证** | dump | `facts.json`：note 全字段、PT_LOAD 对账、镜像身份三判据 | 截断/note 全零 → 直接判"未完成"，后面全停 |
| 2 | **遗言与槽位** | facts | `stages/who.json`：真吹哨核、各核状态、败犬 | `g_panic_slots == nullptr`（早期 panic）→ 退化为单源 |
| 1 | **虚拟视角** | facts + kernel.elf | `core.virtual` | 页表可疑/镜像不符 → gate B 拒跑 |
| 3 | **线程与栈** | facts + core | `stages/threads.json`：阶段判据、三路枚举、体检、CFI 帧链（断链处退化为候选帧链 + 置信度） | 无 CFI → 只能给"候选帧链 + 置信度" |
| 4 | **PT** | facts + libipt | `stages/pt.json` + `pt/*.tsv` | PT 未开 / 环无 PSB → 判死，写明理由 |

编号沿用"先做 0/2，再做 1/3，最后 4"。**执行顺序 ≠ 编号**，`run.sh --all` 按
0 → 2 → 1 → 3 → 4 跑。

**原编号 5「时间线合成」已剪枝**（2026-11-09 设计方裁定）：它的输入是业务日志，
载体随业务变，写进 DAG 就等于写一份明年一定过期的清单。但它仍是排查 bug 的重要
仪式，所以降为**开放式扩展点**（§3.5）——剪掉的是"固定阶段"这个身份，不是这件事。
DAG 只剩 0/2/1/3/4，标题里的"五阶段"到这次才真的对得上（此前把 5 也算进去，是六个）。

### 3.0 stage 0：自证

- `vmcore-inspect` 已有的检查全部保留：`is_sparrowos_dump` / `complete` /
  `consistent` / phdr ↔ `all_dump_bytes_count` 对账 / `kintervals` 是否 in_dump。
- 新增：**镜像身份**（§4）。这是本阶段唯一的"新增"，也是最重要的一条。
- 产物里必须写清 `descsz`（note 版本）与 `bbs.version`：布局漂移的第一现场。

### 3.1 stage 2：谁吹过哨

三条**独立**证据链，互相对上才算数：

```
bbs.will                        最后一个写遗言的人
bbs.whistle_blowser_x2apic_id   发起核
g_panic_owner                   胜负源（原子，值 = 赢家 pid + 1）
g_panic_slots[i].flags          HALTED / FILLED / GATED（单调 OR）
```

判读：

| 观察 | 含义 |
|---|---|
| 恰好一个 `FILLED` | 正常：那就是吹哨核 |
| `FILLED` 有多个 | 布局/竞态异常 → 单独一节，别硬选一个 |
| `HALTED` 且无 `FILLED`、无 `GATED` | **败犬**：写遗言途中二次异常。是证据，不是噪音 |
| `GATED` | 被叫停的旁观核（IPI_HALT/NMI 快捷路也走同一原语） |
| `g_panic_slots == nullptr` | 早期 panic：槽未分配，退化为只信 `bbs.will` |

`flags` 是单调 OR 的位掩码，`HALTED` 是"安全"判据、`FILLED` 是"可读"判据，
**两者不可混用**（见 `src/include/boot/panic_v2.h`）。

**槽位数组在堆里，不在四段里**（2026-11-09 实测）：`g_panic_slots = new
panic_cpu_slot[ncpu]`，所以"按 note 的 kintervals 贴图"读不到它 —— 必须先按
`kspace_up_half` 走一次页表。`pm-dump` 现在两种都试：先四段（快、不用页表），
再逐页走表；走表失败就如实 `unavailable`，不猜、不跨段拼。

### 3.2 stage 1：虚拟视角

- 根 = `kspace_up_half`（扁平 PDPTE，17 位索引，1 GiB 粒度）。**这是硬件正在用的
  那张表**，是唯一的翻译权威。
- `kspace_vm_table`（`RBTree<VM_DESC>`）只用来给区间**贴名字**，绝不拿来翻译：
  树节点在堆里，panic 现场堆最可能已坏。两者**不一致本身就是发现**。
- 健全性闸（已有）：页表项解析出的物理帧不在 dump 的 RAM 段内 → 只报告不落盘。
- **多根不做**：用户态线程的栈在各自 CR3 里，本阶段如实写"未支持"，
  不许拿内核根的翻译结果冒充。
- **真机没有串口**：旧入口 `vmcore-mkcore.py` 从 `[assets_remap]` 取 V→P，
  真机 dump 拿回来时串口日志不在身边。`--from-note` 改取 note 的 kintervals
  （四段就够定位 `kspace_up_half`，它在 `.bss`）；代价是没有物理段类型表，
  非 RAM 映射只能记 `UNKNOWN`，不冒充"合法 MMIO"。
- 物理窗口那 10 GB 级恒等别名默认跳过：有符号时读
  `Kspace_phyaddr_access_window` 自述的范围；符号对不上时退回"常数 `v-p`
  偏移 + `p==0` 起头"的规则（实测踩过：符号错位读出的垃圾窗口会把整张内核
  映射全跳过，产出一份 `LOAD=0` 的空 core）。

### 3.3 stage 3：线程世代与栈

**"是否进入线程世代"不是布尔，是一张判据表**，每条给原始值：

```
g_panic_ncpu != 0 | g_cpu_running[] 非空 | task_pool 树根存在
| kspace_vm_table 非空 | g_pt_capable
→ 产出引导阶段：EARLY / AP_BRINGUP / SCHED_UP
```

**枚举三路，缺一不可**：

| 路 | 来源 | 回答什么 |
|---|---|---|
| A | `g_cpu_running[MAX_PROCESSORS_COUNT]` | 每核**正在跑**的 task |
| B | `task_pool` 的 RB 树 | **全部** task（含阻塞的） |
| C | `gs_complex[].stacks_ptr` → `per_processor_hardware_stack_t` | 每核 rsp0 / IST1 / IST2 / IST3 / idle 栈 + guard 页 |

C 路是判"AP 卡在 bring-up"的**唯一可靠入口**，不依赖调度器是否健康。

**落地状态（2026-12-06 更新）**：A 路与 C 路已落地（`stage_3.py`）：
- 阶段判据用两个布尔就能切开，不需要猜：`g_panic_ncpu == 0` → `EARLY`；
  `!g_panic_aps_launched` → `AP_BRINGUP`；其余 → `SCHED_UP`；
- A 路读 `g_cpu_running[pid]` → `task`，只取 public 字段（`belonged_processor_id`
  / `priv_stack_base` / `priv_stack_pages` / `priv_ctx` 的 iret 三元组）；
  `tid`/`current_event` 是 private，目前读不到；
- **线程名锚点（2026-12-06）**：`task::name` 改为 public 的 `char*`（独占堆字符串），
  pm-dump 按 `offsetof(task, name)` 取指针，再经页表把堆字符串读回 `threads.cores[].name`。
  stage 3 对读不出的名字单独记 `task[pid].name`（warn），不影响栈体检结论。
- 体检先做能做的：`rsp` 是否落在登记栈内 / 是否越过栈底（guard）、栈顶 256 B
  里有没有非规范地址。**过滤而不是全扫** —— 只体检正在跑的核。
- **B 路未支持**：`task_pool` 的 RB 树是 `Ktemplats` 内部布局，没有稳定 ABI
  快照；硬读等于把实现细节写成契约。报告里如实标 `unavailable`。

**VM 区间名锚点（2026-12-06）**：`kernel_vm_desc.interval_name` 同样是人机讨论焦点。
pm-dump 现在从 `kspace_vm_table` 符号出发：先读 `RBTree::root`（只需 RBTree 基类里
root 的字节偏移，用一个同源派生探针取得），再沿节点 `left/right` 遍历；每个节点读出
`core_map` 与 `interval_name` 指针，经页表把名字读回 `vm_intervals.intervals[].name`。
读名字的字符串循环按“页内剩余长度”切块，绝不跨页请求（名字贴页尾时不会假失败）。
树节点在堆里，panic 现场堆可能已坏：读不到就 `available=false + why`，**只贴名字，
不拿这棵树做地址翻译**；上限 8192 节点，超限记 `truncated`。

**CFI 已就位（2026-11-09）**：`-fno-asynchronous-unwind-tables` 让 gcc 把 CFI 写进
**`.debug_frame`**（`SHF_ALLOC=0`：只进文件、不进映像），`kld.ld` 显式列举该段保住段名，
gdb 直接认——当前 `kernel.elf` 里 2823 条 FDE，`gdb` 的 `maintenance info sections`
能看到 `.debug_frame`。

为什么是 `.debug_frame` 而不是 `.eh_frame`：`.eh_frame` 带 `SHF_ALLOC`，必须挂进某个
PT_LOAD 才有合法地址，而 init 只搬 `.text/.data/.rodata/.bss` 四个命名段。两条路都是坑：
折进 `.rodata` → 段名丢了，gdb 按段名找 CFI，等于一份都没有（这就是 2026-11-09 之前
的真实状态，"没有 `.eh_frame`"只是表象）；独立成 alloc 段 → 那截 VA 没人搬、没人映射，
PT_LOAD 描述的映射范围与事实不符。`.debug_frame` 绕开整个问题。

代价：**没有内存内的 CFI**，内核自己不能 unwind。将来要让 panic 现场自己 unwind，
得把 `.eh_frame` 独立成段 + 让 init 多搬一段，属契约级改动，单独一笔。

已知边界：15 个 NASM `.asm` 没有 CFI（nasm 不产），回溯到上下文切换 / 中断入口
（`yield.asm` 的 `block_if_equal`、异常入口）会断在那儿。C++ 侧帧完整。
候选帧链那套启发式（8 B 对齐、`call` 尾字节、置信度）仍然保留，作为 CFI 断链后的兜底。

**体检项比"栈内容"值钱**（按性价比排序）：

1. `task.event_type_t`（`run` / `wait_io` / `sleep` / …）——"卡在等什么"的第一现场；
2. `rsp` 是否落在登记的 `[base, base + pages*4K)` 内；
3. guard 页是否被踩；
4. 栈内是否出现非规范地址（显然越界/损坏）；
5. 任务树自洽（键序、父子指针）。

**过滤而不是全扫**：只分析"正在跑的 + 体检异常的 + 栈里出现 panic 路径地址的"。
在 8 GiB 里对所有线程做全量内容分析没有意义。

### 3.4 stage 4：PT

**两段式，默认只做 triage。**

triage（便宜，且可能一票否决）：

- `g_pt_capable` / `global_pt_blackboxes[]`（`ring_interval` / `ctl` / `tail_offset` / `state`）
- **先回答"这次开机到底开没开 PT"**：没开就整段判死，省掉后面所有工作。
- `ctl` 直接给出 `TraceEn` / `OS` / `CR3Filter` / `MTC` / `TSC` 是否使能。

全解（按需，只对 triage 异常的 3–5 个环做）：

1. 环是**环形**的：`tail_offset` 是硬件 OutputOffset，不是"数据尾"，
   必须从 tail 处切两段拼接。
2. 无 PSB 的环要 `ptseg` 冷同步，不能直接判死。
3. `pt_image` 的指令字节用**从 dump 里挖出来的 `.text`**（不是 `kernel.elf` 的段），
   符号化用 `kernel.elf`。两者不一致本身就是镜像身份的第四条证据。
4. 时间戳：MTC/TSC 只给粗粒度，换算 POSIX 要 CPUID 15H 比值 + `note.t0`。
5. 产物 `cpu, tsc, ip, func+off, file:line, packet_kind`，行号用 `addr2line -f`
   （快）；**不要把 inline 展开当调用栈**。

**triage 已落地（2026-11-09）**：`stage_4.py` 读 `g_pt_capable` /
`global_pt_blackboxes` / `g_pt_blackbox_count`，逐环给出 state、CTL 位
（TraceEn / OS / CR3Filter / MTC / TSC）、环区间与 tail。没开 PT 就整段判死。

**包级全解已落地（2026-11-10）**：`pm-pt` 用 libipt 解每个环的包流 →
`pt/<ring>.tsv` + `pt/summary.json` + `pt/symbols.tsv`（addr2line 批量，
带 `file:line`）。范围边界写死：

- **包级，不做指令级重建**。指令级要 x86 解码器（libipt 的 insn_decoder +
  `pt_image`），本工具不碰。包级能回答"panic 附近在哪些地址之间跳、当时 TSC/CR3
  是多少"，不能回答"从入口到 panic 走了哪条指令序列"。
- 环的拼接按 `tail_offset`（硬件 OutputOffset = 下一个写入点）从 tail 处切两段，
  直接从 0 解会把一半旧数据当新数据。
- IP 压缩还原（update_16/32/48 取或、sext_48 符号扩展）自己实现，不 include
  libipt 的私有头 `pt_last_ip.h`；**对账**：真机环上与 `ptdump --lastip` 逐包比，
  18978 个 IP 包 0 处不一致。
- libipt 不在发行版里（pacman / AUR 都没有），要自己构建，用
  `-DLIBIPT_ROOT=<libipt 构建目录>` 或环境变量 `LIBIPT_ROOT` 指过去。
  **该绝对路径是机器事实，不进本仓**（宪法 §7.8）；没给就不构建 pm-pt，
  stage 4 退回 triage-only 并写明原因。

**必须写死的预期**：128 KiB 环 ≈ 几百 µs（真机实测）。它能回答
"panic 是被哪条指令序列打出来的"，**不能**回答"几分钟前就停了的流为什么停"。
不写这句，下一轮还会有人拿 PT 去解分钟级的问题。

### 3.5 时间线合成（开放式扩展，不在 DAG 内）

> 原 stage 5，2026-11-09 设计方裁定**从固定阶段里剪掉**。剪掉的是"固定阶段"这个
> 身份，不是"把几条线摊在一条轴上"这件事——它仍然是排查 bug 的重要仪式。

**载体为什么不能枚举**。业务时间线的记录载体**不确定、多变**，它随业务走、不随
dump 走。r8169 战役是活例：每条实验有自己的门禁键
（`init.leave_with_log.r8169_clock_ruler` / `r8169_rx_window` / `r8169_rx_variant`）、
自己的标签（`experiment=clock_ruler.delay`）、自己的行格式（"一行装下时间戳 + 若干
寄存器值"），还受 dmesg ring 预算纪律约束——逐样本落日志会把真正有用的行挤掉
（`Docs/r8169/behavior_blanks_draft.md` §1.4）。下一场战役换一批键、换一套字段，
几乎是必然。把这些写进契约，等于每年回来改一次，而且改之前所有人都在按过期清单
找日志。

内核侧唯一**线格式稳定**的载体是 `kglog`：`[88 B header][原始环]`，环内每条记录带
`{ts_us, record_seq, level}`（复用 `dev_tools/logtext/logtext.py`；
`Docs/ravenfs/kernel_rfs_logging_requirements_draft.md` §4.2 / P5）。所以本文只肯
把它写成**示例适配器**，其余一律不猜。

而且"有内存副本、带时间戳"不等于"能对齐"：`ts_us` 来自 `now_ts_us()`——有 HPET
时是"HPET 自使能以来"的微秒，没有 HPET 时**直接返回 0**（`src/init/util/hpet_early.cpp`
的 `now_ts_us`）——所以这一列可能整列是 0，此时只剩 `record_seq` 能定序。同时
`leave_with_log_header` 里**没有墙钟锚点**，只有 magic / version / payload / records /
mileage / buff_size / target_uuid。结论：kglog 天然只能做 boot 内相对排序；要跟 note
的 POSIX `t0` 对齐，必须另找锚点，找不到就得如实写"仅相对序"。这就是 §1 第 3 条
硬约束的具体样子。

**固定部分（工具必须做，与业务无关）**

1. **事件形状**：`(clock_domain, ts, source_id, seq, core?, text, kv?)`，
   `clock_domain ∈ {tsc, hpet_us, posix, host_arrival}` 由适配器**显式声明**。
   `ts` 落**原始 tick / 原始 µs**，换算参数另列——只落"我算好的 ns"等于把换算藏进
   二进制，事后无法复核（同 r8169 §1.1 的纪律）。
2. **合并诚实性**：跨时钟域必须给锚点；没锚点 → **不许交错排序**，按域分轨并标
   `partial`。宁可在报告里写"这两条线无法对齐"，也不要给一条看起来连续的假时间线。
3. **dump 自带骨架**：`note.t0/t1`、bbs 的只读时间源（`hpet_mmio_pa`）、PT 的逐核
   TSC 由 stage 0 / 4 直接进 `facts.json`，**不依赖任何适配器**。它永远能回答
   "停流到 dump 之间机器活了多久"——而这往往是定性"先挂死后 panic"还是"panic
   直接打下来"的关键。
4. **三处标注**：最后一个已知事件 / dump 开始 / dump 结束。

**不定部分（业务自己写）**：抓什么算"事件"、从哪个载体读、字段怎么解释。适配器
就是普通脚本——读自己的日志，按上面第 1 条的形状吐 JSON，放 `events/` 下。约定
只有一条：**适配器失败不拖垮核心阶段**（§1 第 2 条），缺它时退回"只有 dump 骨架"，
那不算失败。

入口：`run.sh --events <dir>`。`--all` **不包含**它——零适配器也必须能跑完全部
固定阶段。

---

## 4. 判据①：镜像身份（stage 0 的核心）

离线工具的第一件事是"给它配一个 kernel.elf"。配错 = 每个地址都解成一个像模像样的
错函数，**比没有结论更有害**。

### 4.1 两种指纹各管一件事

| 指纹 | 证的命题 | 失效场景 |
|---|---|---|
| `build_id`（`NT_GNU_BUILD_ID`） | 是**同一份文件** | dump 在、ELF 丢了 |
| `seg_fnv64[4]`（四段**源字节** FNV-1a） | init 真的把**这些字节**搬进了内存 | 对"重编只改调试信息"不误杀 |
| `image_bytes` | 与 initramfs 条目长度对账（可能含尾部对齐填充，**不作硬判据**） | — |

来源：`kernel_identity_t`（`src/include/abi/kernel_identity.h`）。init Phase 3a
在加载 kernel.elf 时从 kimg 抄出（PT_NOTE 里的 build-id + 边拷段边算的四段源字节
FNV-1a），登记为资产 `"kernel_build_id_struct blob 0x70"`；Phase 4 原样搬进
`panic_bbs_t.kernel_id`（bbs v11）；转储时原样搬进 note 的 `kernel_id` 字段
（note v2，descsz 288）。

**不再存在循环依赖**：早先身份只在 `.bss` 的 `g_kernel_identity` 里，`gate A` 要读它
就得先有符号、先有一份 kernel.elf——而"这份 elf 对不对"正是要回答的问题。身份进 note
之后，`gate A` 完全不依赖符号。v1 老 dump（descsz 176）没有该字段，如实降级为
"身份未知"，不许拿 `.text` 前 64 B 猜出来的结果冒充。

### 4.2 判读矩阵（不要压成一个布尔）

| build_id | seg_fnv64 | 含义 | 动作 |
|---|---|---|---|
| ✓ | ✓ | 完全一致 | 全绿 |
| ✗ | ✓ | 同一份代码、不同构建产物 | 可分析，标注"文件不同、内容等价" |
| ✓ | ✗ | 同一文件但内存字节被改 | **严重**，单列一节 |
| ✗ | ✗ | 不是它 | gate B 拒跑 |

### 4.3 两层 gate

| gate | 覆盖 | 镜像不符时 |
|---|---|---|
| A（不依赖符号） | 遗言、槽位、吹哨核、note 字段、页表与物理布局、身份字段本身 | **照跑**，报告顶部标"镜像未验明" |
| B（依赖符号） | `.core` + gdb 栈、PT 符号化、行号 | 默认**拒跑**；`--allow-mismatch` 才跑，每条结论打水印 |

"dump 在、ELF 丢了"恰恰是最需要 A 的时刻，所以 gate A 永不拒跑。

---

## 5. 不做清单（负面判据）

- ❌ 工具自动下因果结论。
- ❌ 分析过程中改 dump（全程只读；core 用稀疏副本）。
- ❌ 用"扫 magic + 硬编码偏移"找结构体（`panic_bbs_t.will` 在 v10 里**不在**偏移
  20，这就是教训）。一律 include `abi/` 头用 `offsetof`。
- ❌ 拿串口文本当 V→P 权威（见 §6 欠账 2 的现场事故）。
- ❌ 对全部线程做全量栈内容分析。
- ❌ 默认对全部 PT 环做全解。
- ❌ 内置业务日志解析器。载体随业务变（§3.5）；工具只认适配器吐出的事件形状，
  唯一例外是线格式稳定的 `kglog`，且只以示例适配器身份出现。
- ❌ 无时钟锚点时把不同时钟域的事件交错排序（§3.5）。
- ❌ 把机器事实（MAC / IP / 序列号 / 某次实验的原始读数）写进 kernel 仓
  （宪法 §七.8）。

---

## 6. 欠账（按"挡不挡事"排序）

| # | 欠账 | 影响 | 出路 |
|---|---|---|---|
| ~~1~~ | ~~note desc 只有 176 B，没有身份字段~~ **（2026-11-09 已修）** | 已消除：真机 dump 可直接读 `build_id`，`gate A` 不再依赖符号 | note v2：desc 176 → **288**，尾部追加 `kernel_identity_t`；`descsz` 即版本号，v1 老 dump 仍可解析并按"身份未知"降级。链路：phase_3a 资产 → `panic_bbs_t.kernel_id`（bbs v11）→ `note.kernel_id`，全程原样搬运不重算 |
| 1b | 网络 dump 的 `spdb::md::note` 仍是 176 B 的 v1 子集 | r8169 网络转储拿不到身份，只剩四段与拓扑 | 线格式扩展成 v2（payload 176→288），与 `SparrowOS_note_struct_t` 同步——**独立一笔**（协议载荷尺寸变化，不与本笔混） |
| 2 | `vmcore-mkcore.py` 的 V→P 取自串口 `[assets_remap]` 行 | 多条资产区间重叠时"第一个命中"会选错段：实测把 `kspace_up_half` 解到错误 PA，产出的 core 是**空的**（`LOAD=0`） | (a) 取"覆盖该地址的最小段"（一行）；(b) 加 `--from-note` 走 `kintervals`（治本，也是真机唯一可行路径） |
| 3 | ~~`kernel.elf` 无 `.eh_frame`~~ **（2026-11-09 已修）** | gdb 真 unwind 可用 | 改走 `.debug_frame`（`-fno-asynchronous-unwind-tables`，commit `8a29b18`）。剩余空白只剩**内核内 unwind**（panic 现场自己走 CFI）：需 `.eh_frame` 独立成段 + init 多搬一段，契约级，单独一笔 |
| 4 | 用户态多根未支持 | 用户线程栈不可读 | 按 task 的 CR3 各自建根（成本高，先判死） |
| 5 | PT 环 128 KiB ≈ 几百 µs | 覆盖不到分钟级等待 | 抬 `pt.ring_shift`（内存代价）或接受"只解 panic 路径" |
| 6 | `panic_cpu_slot` 无时间戳 | 核间先后只能靠逻辑顺序 | panic 瞬间加一个 `rdtsc` 快照 |
| 7 | `task_pool` 的 RB 树未支持（B 路） | 只能看"正在跑的"，看不到阻塞/睡眠任务 | 给树节点一份导出布局（或加一个 snapshot 接口），再读；不硬读内部结构 |
| 8b | PT 环的定位靠符号（`global_pt_blackboxes`） | 镜像不符时连环在哪都读不到，包级全解跑不了 | 像找 bbs 那样按 PSB 模式（`02 82`×8，**16 B 对齐**）扫转储兜底；注意 `02 83` 是 ext-stop，不是 PSB |
| ~~8~~ | ~~宿主没有 libipt~~ **（2026-11-10 已解决）** | 已消除：包级全解可用 | libipt 不在 pacman / AUR，自己构建；`-DLIBIPT_ROOT=<构建目录>`（路径不进仓）。剩余空白：**指令级重建**未做（要 insn_decoder + `pt_image`），以及 PMI 侧边信息没有 |
| 9 | 时间线扩展只有契约、无实现（`pm-timeline.py` / `events/` 未落） | 交叉印证此刻仍靠手工；不挡固定阶段 | 先写合并骨架 + `kglog` 示例适配器，其余适配器跟着战役写（§3.5） |

---

## 7. 验收矩阵

| 档 | 场景 | 判据 |
|---|---|---|
| 宿主单测 | `facts.json` 解析 / 2×2 判读 / 事件 schema 与"无锚点分轨" | `tests/host/` 全绿 |
| TCG | `--dump-always --mkcore` 抓一份 KSHELL 态 dump | stage 0/1/2/3 全 `ok`；gdb 能读 `.bss` 全局；不接适配器时时间线只给 dump 骨架（不算失败） |
| TCG | 启动日志（前日志时代） | 三处 `kernel identity` 行的 `build_id` 与 `readelf -n kernel.elf` 逐字节一致：`Phase 3a`（init 加载时）、`panic_prepare ... handed=yes`（bbs 交接）、`[self_introspection]`（kernel.elf 自述） |
| TCG | 故意把 `--elf` 换成另一份 kernel.elf | gate B 拒跑；`--allow-mismatch` 出报告且带水印 |
| 构建产物 | 每份 kernel.elf 自带 CFI 与 DWARF | `readelf -SW` 里 `.debug_frame` / `.debug_info` / `.debug_line` / `.symtab` 四段齐全；`gdb -batch -ex "maintenance info sections"` 能看到 `.debug_frame`；`.init_array` / `.tdata` / `.gcc_except_table` 一个都不许有（`kld.ld` 的 `/DISCARD/`） |
| 宿主单测 | 两个时钟域、只给其中一个锚点 | 分轨输出 + `stages/timeline.json` = `partial`，不出现交错排序 |
| 真机 | 一份真 panic dump | stage 0 三判据全绿；stage 2 三源对上；报告能让第二个人复核 |
| 真机 | 老 dump（note 176 B，无身份字段） | 不报错，走"降级：身份未知"路径 |
| TCG/真机 | PT 环包级全解 | `pt/<ring>.tsv` 有 PSB 同步点、`tsc/mtc` 列非空、IP 能被 addr2line 解出 `file:line`；与 `ptdump --lastip` 的 IP 序列逐包一致（真机环 18978 包 0 差异） |

---

## 8. 落地顺序（每步都能独立出结论）

1. **stage 0 + 2**（遗言/槽位/吹哨核/身份）——半天量级，且当场就能出结论。
   （2026-11-09：stage 0/2 已落地 —— `pm-dump` 出 `facts.json`，`stage_0.py` 判读
   身份与 gate，`stage_2.py` 判"谁吹的哨"，`render.py` 出报告骨架。首批样本：
   一份 note v1 的真机 panic dump（走"身份未知 + bbs 单源"降级），以及
   `selftest.py` 用真实 kernel.elf 合成的匹配转储（验证符号路径、槽位位掩码与
   `g_panic_owner` 判读）。）
2. **stage 1**（`--from-note` 的 mkcore）+ gdb 自证（先 `x/10i $pc` 证明能按虚拟地址读）。
   （2026-11-09 已落地：`pm-mkcore.py` + `stage_1.py`。四段虚拟地址覆盖检查通过；
   真机样本在 `--allow-mismatch` 下产出 79 个 LOAD / 47 MB 数据，gdb 能反汇编
   `.text` 并按符号读 `.bss`。寄存器仍缺 —— 见 §6 欠账。）
3. **stage 3**（阶段判据 + 三路枚举 + 体检 + 候选帧链）。
   （2026-11-09：阶段判据 + A/C 两路 + 栈体检已落地；B 路与 CFI 帧链待做。）
4. **时间线扩展**（可选，不占 DAG 位置）：工具只交付事件 schema + 合并骨架
   （`pm-timeline.py` + `events/README.md`）；适配器跟着具体战役写，不进本仓契约。
5. **stage 4**（PT triage → 按需全解）。
   （2026-11-09 triage 落地；2026-11-10 包级全解落地 —— `pm-pt`，libipt 自建。）

成熟度：本文是 draft。跑过**三份**真机 dump（含一份 note 176 B 的老 dump）
再谈 `_spec.md`。

---

## 9. 关联文档与代码索引

| 主题 | 位置 |
|---|---|
| panic 世界怎么产出转储（生产者） | `Docs/Panic/panic_postmortem_arch_draft.md` |
| 首份转储考古 | `Docs/Panic/fullmemdump_first_vmcore_forensics_draft.md` |
| 抓样本（TCG / WRAITH / KVM） | `Docs/Debug/TCG_TRACE_ARSENAL.md`、`Docs/Debug/WRAITH/` |
| note ABI | `src/include/abi/sparrowos_vmcore.h` |
| bbs / 槽位 ABI | `src/include/abi/panic_v2.h`、`src/include/boot/panic_v2.h` |
| 镜像身份 ABI | `src/include/abi/kernel_identity.h`（提交 `8e5cf4a`） |
| GS 复合体 / 每核硬件栈 | `src/include/arch/x86_64/abi/GS_complex.h` |
| PT 黑匣子与 MSR 常量 | `src/include/arch/x86_64/intel_processor_trace.h` |
| 现有工具 | `dev_tools/vmcore-inspect/`、`dev_tools/tcg-trace/`、`dev_tools/wraith/`、`dev_tools/pt-capability/` |
