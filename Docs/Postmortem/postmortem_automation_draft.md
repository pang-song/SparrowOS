# 转储事后分析自动化（工具集设计草案）

> **状态**：draft（编译 + TCG 首验已过，尚未在真机多份转储上冷却）
> **日期**：2026-11-09
> **性质**：本目录的**唯一权威**——工具集规格、阶段划分、机器可读契约都写在这里。
> `Tools/postmortem/` 只放实现与薄壳 README，**不复述**判据。
> **纪律：改工具 ⇒ 同一回合改本文**；两处冲突以本文为准并立刻修正薄壳。
> **配套代码**：`Tools/postmortem/`（待建）、`Tools/vmcore-inspect/`、
> `Tools/tcg-trace/vmcore-mkcore.py`、`Tools/wraith/`、`Tools/tcg-trace/ring-dump.py`。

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

由此推出两条硬约束，贯穿全部阶段：

1. **工具只产出"事实 + 指纹"，不产出因果结论。**
   结论区在报告里留空由人填。工具一旦替你下结论，错了也不会有人发现。
2. **每个阶段都要能独立失败。**
   退出码三态：`ok` / `partial` / `unavailable(reason)`。一个阶段挂了不许拖垮整份
   报告——`unavailable` 本身就是证据（"这项没法回答，因为……"）。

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
Tools/postmortem/
  run.sh             唯一入口：run.sh <dump> [--stage 0,2] [--all] [--elf K] [--allow-mismatch]
  pm-dump.cpp        stage 0/2/3 的读取器（由 Tools/vmcore-inspect 升格；
                     直接 include src/include/abi/*.h）→ facts.json
  pm-mkcore.py       vmcore-mkcore.py 的 --from-note 封装（见 §10 欠账 2）
  pm-pt.cpp          libipt 封装：triage + 单环全解
  stage_*.py         各阶段判定（吃 facts.json，各写自己的小 JSON）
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
  stages/*.json      各阶段结论（ok / partial / unavailable + reason）
  report.md          骨架 + 事实 + 判据；结论区留空
```

**纪律**：`facts.json` 只增不改——新增字段尾部追加，`schema_version` 自增；
渲染器遇到未知字段必须忽略而不是报错。

---

## 3. 五阶段 DAG

顺序按"每步都能独立出结论"排，不按代码依赖排。

| # | 阶段 | 输入 | 输出 | 失败模式 |
|---|---|---|---|---|
| 0 | **自证** | dump | `facts.json`：note 全字段、PT_LOAD 对账、镜像身份三判据 | 截断/note 全零 → 直接判"未完成"，后面全停 |
| 2 | **遗言与槽位** | facts | `stages/who.json`：真吹哨核、各核状态、败犬 | `g_panic_slots == nullptr`（早期 panic）→ 退化为单源 |
| 1 | **虚拟视角** | facts + kernel.elf | `core.virtual` | 页表可疑/镜像不符 → gate B 拒跑 |
| 3 | **线程与栈** | facts + core | `stages/threads.json`：阶段判据、三路枚举、体检、CFI 帧链（断链处退化为候选帧链 + 置信度） | 无 CFI → 只能给"候选帧链 + 置信度" |
| 5 | **时间线合成** | facts + 外部日志 | `stages/timeline.json` | 缺外部日志 → 只画 dump 自带的 t0/t1 |
| 4 | **PT** | facts + libipt | `stages/pt.json` + `pt/*.tsv` | PT 未开 / 环无 PSB → 判死，写明理由 |

编号沿用"先做 0/2，再做 1/3，最后 4；5 可与 3 并行"。**执行顺序 ≠ 编号**，
`run.sh --all` 按 0 → 2 → 1 → 3 → 5 → 4 跑。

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

### 3.2 stage 1：虚拟视角

- 根 = `kspace_up_half`（扁平 PDPTE，17 位索引，1 GiB 粒度）。**这是硬件正在用的
  那张表**，是唯一的翻译权威。
- `kspace_vm_table`（`RBTree<VM_DESC>`）只用来给区间**贴名字**，绝不拿来翻译：
  树节点在堆里，panic 现场堆最可能已坏。两者**不一致本身就是发现**。
- 健全性闸（已有）：页表项解析出的物理帧不在 dump 的 RAM 段内 → 只报告不落盘。
- **多根不做**：用户态线程的栈在各自 CR3 里，本阶段如实写"未支持"，
  不许拿内核根的翻译结果冒充。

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

### 3.4 stage 5：时间线合成

这是"交叉印证"的落点，也是唯一需要外部输入的一步：

```
note.t0 / t1                 dump 自己知道的两端
bbs 里的只读时间源            HPET / RTC 采样
PT 的内核 TSC                粗粒度，仅用于核间排序
外部日志（--event-file）      接收端逐秒窗口、init 日志的 µs 里程……
```

输出一条统一时间轴，自动标注：**最后一个已知事件** / **dump 开始** / **dump 结束**。
这条能一句话回答"停流到 dump 之间机器到底活了多久"——而这往往是定性
"先挂死后 panic"还是"panic 直接打下来"的关键。

### 3.5 stage 4：PT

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

**必须写死的预期**：128 KiB 环 ≈ 几百 µs（真机实测）。它能回答
"panic 是被哪条指令序列打出来的"，**不能**回答"几分钟前就停了的流为什么停"。
不写这句，下一轮还会有人拿 PT 去解分钟级的问题。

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
- ❌ 拿串口文本当 V→P 权威（见 §10 欠账 2 的现场事故）。
- ❌ 对全部线程做全量栈内容分析。
- ❌ 默认对全部 PT 环做全解。
- ❌ 把机器事实（MAC / IP / 序列号 / 某次实验的原始读数）写进 kernel 仓
  （宪法 §七.8）。

---

## 6. 欠账（按"挡不挡事"排序）

| # | 欠账 | 影响 | 出路 |
|---|---|---|---|
| ~~1~~ | ~~note desc 只有 176 B，没有身份字段~~ **（2026-11-09 已修）** | 已消除：真机 dump 可直接读 `build_id`，`gate A` 不再依赖符号 | note v2：desc 176 → **288**，尾部追加 `kernel_identity_t`；`descsz` 即版本号，v1 老 dump 仍可解析并按"身份未知"降级。链路：phase_3a 资产 → `panic_bbs_t.kernel_id`（bbs v11）→ `note.kernel_id`，全程原样搬运不重算 |
| 1b | 网络 dump 的 `spdb::md::note` 仍是 176 B 的 v1 子集 | r8169 网络转储拿不到身份，只剩四段与拓扑 | 线格式扩展成 v2（payload 176→288），与 `SparrowOS_note_struct_t` 同步——**独立一笔**（协议载荷尺寸变化，不与本笔混） |
| 2 | `vmcore-mkcore.py` 的 V→P 取自串口 `[assets_remap]` 行 | 多条资产区间重叠时"第一个命中"会选错段：实测把 `kspace_up_half` 解到错误 PA，产出的 core 是**空的**（`LOAD=0`） | (a) 取"覆盖该地址的最小段"（一行）；(b) 加 `--from-note` 走 `kintervals`（治本，也是真机唯一可行路径） |
| 3 | `kernel.elf` 无 `.eh_frame` | 做不了真 unwind | 放回 `.eh_frame` 或开 `-fno-omit-frame-pointer`（需拍板） |
| 4 | 用户态多根未支持 | 用户线程栈不可读 | 按 task 的 CR3 各自建根（成本高，先判死） |
| 5 | PT 环 128 KiB ≈ 几百 µs | 覆盖不到分钟级等待 | 抬 `pt.ring_shift`（内存代价）或接受"只解 panic 路径" |
| 6 | `panic_cpu_slot` 无时间戳 | 核间先后只能靠逻辑顺序 | panic 瞬间加一个 `rdtsc` 快照 |

---

## 7. 验收矩阵

| 档 | 场景 | 判据 |
|---|---|---|
| 宿主单测 | `facts.json` 解析 / 2×2 判读 / 时间线合并 | `src/tests/` 全绿 |
| TCG | `--dump-always --mkcore` 抓一份 KSHELL 态 dump | stage 0/1/2/3/5 全 `ok`；gdb 能读 `.bss` 全局 |
| TCG | 启动日志（前日志时代） | 三处 `kernel identity` 行的 `build_id` 与 `readelf -n kernel.elf` 逐字节一致：`Phase 3a`（init 加载时）、`panic_prepare ... handed=yes`（bbs 交接）、`[self_introspection]`（kernel.elf 自述） |
| TCG | 故意把 `--elf` 换成另一份 kernel.elf | gate B 拒跑；`--allow-mismatch` 出报告且带水印 |
| 构建产物 | 每份 kernel.elf 自带 CFI 与 DWARF | `readelf -SW` 里 `.debug_frame` / `.debug_info` / `.debug_line` / `.symtab` 四段齐全；`gdb -batch -ex "maintenance info sections"` 能看到 `.debug_frame`；`.init_array` / `.tdata` / `.gcc_except_table` 一个都不许有（`kld.ld` 的 `/DISCARD/`） |
| 真机 | 一份真 panic dump | stage 0 三判据全绿；stage 2 三源对上；报告能让第二个人复核 |
| 真机 | 老 dump（note 176 B，无身份字段） | 不报错，走"降级：身份未知"路径 |

---

## 8. 落地顺序（每步都能独立出结论）

1. **stage 0 + 2**（遗言/槽位/吹哨核/身份）——半天量级，且当场就能出结论。
2. **stage 1**（`--from-note` 的 mkcore）+ gdb 自证（先 `x/10i $pc` 证明能按虚拟地址读）。
3. **stage 3**（阶段判据 + 三路枚举 + 体检 + 候选帧链）。
4. **stage 5**（时间线，可与 3 并行）。
5. **stage 4**（PT triage → 按需全解）。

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
| 现有工具 | `Tools/vmcore-inspect/`、`Tools/tcg-trace/`、`Tools/wraith/`、`Tools/pt-capability/` |
