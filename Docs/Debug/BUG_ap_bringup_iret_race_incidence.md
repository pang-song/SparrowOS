# AP bringup / 调度器 iret 竞态 —— 发病率测量（TCG / KVM / 绑核扰动 / 去 trace 对照）

> 状态：**测量记录**（2026-11-05）；根因仍见
> `Docs/Debug/sched_handoff_stack_race_static_review.md`（publish-before-iret），本文只回答
> **「这个 bug 在各执行环境下多常发作、怎么判、样本在哪」**。
> 表象与历史批次见 `Docs/Debug/BUG_ap_bringup_iret_race.md`（本文是它的 KVM 对照与量化补章）。
> 数据与脚本：台账 `$SPARROW_DEBUG_STORE/incidence/*.tsv`（缺省
> `/mnt/huge_data/sparrowos_debug/incidence`）· 战役脚本 **`dev_tools/incidence/`**（已入仓
> `852d3a3`，战役当时的一次性副本与 TSV 副本留在 `/tmp/opencode/iret_camp/`）·
> 样本落 `/mnt/huge_data/sparrowos_debug/traces/{tcr,tno,kvr,kvb,kvp}NNN.*`。

---

## 0. 结论（一段）

同一工作树、同一镜像、同一 `boot.cfg`、SMP=6，四个臂共 700 轮：

| 臂 | 命中 / 轮 | 发病率 | Wilson95% |
|---|---|---|---|
| TCG 默认档（`-d in_asm,…`） | 71 / 100 | **71.0%** | [61.5, 79.0] |
| TCG 去 `in_asm` 档（`D_CATS=int`） | **2 / 100** | **2.0%** | [0.6, 7.0] |
| KVM 基线（`kvr`+`kvb`） | 0 / 400 | **0%** | [0, 0.95] |
| KVM 绑 2 核扰动 | 0 / 100 | **0%** | [0, 3.7] |

三条读得住的结论：

1. **放大器是 QEMU 的 trace 落盘，不是宿主核数**。同一 TCG 档位、同一镜像，只把
   `-d in_asm` 摘掉（30.6 MB/轮 → 2.0 MB/轮），命中率从 71% 掉到 2%
   （Fisher 精确检验 p ≈ 2.1e-27）；而 KVM 下人为把 6 个 vCPU 挤到 2 个物理核制造持续抢占
   仍是 0/100。**「宿主把旧核换下」既不充分（§4），也不是主因（§5）**。
2. **两种失败形态对观测的敏感度不同**。默认档 71 起里 70 起是**交接段读半截栈**
   （`atomic_load_from` 50 / `idt_style_load`·`block_if_equal`·`common_idle` 20），
   去档后这 70 起**归零**；剩下的 2 起是**撕裂 iret 帧后跳野栈地址**
   （`RIP==CR2` 落在 `0xffff80031c6…` 栈区），这一族在默认档本来就只有 1/100 ——
   即 2% 与 1% 无统计差异。⇒ 被 trace I/O 放大的，是"慢读者"那一族。
3. KVM 与实体机同档位（真并行、纳秒级窗口），与「真机上几乎见不到」的既往观察一致；
   真机批量验证待 LpVice 回归（§7 口径）。

---

## 1. 测量对象与环境

| 项 | 值 |
|---|---|
| 工作树 | `master` @ `4861fe4`（含当日未提交改动：`kinit.cpp` 注释调整、`boot.cfg` 关掉 log sink / e1000e / r8169 探针） |
| 构建 | `make kernel_resources` 全绿；`kernel.elf` 11-05 16:42、`initramfs.img` 11-05 17:05（含新 `boot.cfg`） |
| QEMU | `~/PS_git/qemu/build/qemu-system-x86_64`（ioport80 魔法断点补丁），TCG / KVM 两侧 `--selfcheck` 均 **PASS** |
| 加速器 | TCG 默认档：`-cpu max,+x2apic` + `-D -d in_asm,int,guest_errors,unimp,cpu_reset,pcall`；<br>TCG 去档：同参数但 `D_CATS=int`（只砍 `in_asm`，`check_exception` 的 dump 属 `CPU_LOG_INT`，取证不残，见 §5）；<br>KVM：`-cpu host,+invtsc`（硬编码，不落 trace） |
| 资源 | `-smp 6 -m 8192`，宿主 22 核 / 30 GiB；镜像 `VMresources/{efi_partion.img, arch-root.qcow2, ravenfs-data.img}` |
| 每轮 | TCG ~8 s（卡死轮 45 s 超时上限）；KVM ~2–3 s（同 45 s 上限） |

**为什么用当前 `boot.cfg` 而不是复现文档里的配置**：本轮测的是「现在的 master 到底多常发作」，
不是复刻 10-28 那批；`init.leave_with_log=0` 让 init **更短**，命中率却更高 —— 见 §3.3。

---

## 2. 方法

### 2.1 判据锚点：`##KSH_READY##`，不是 `kshell>`

`kshell>` 提示符只画 GOP 屏幕（`src/kshell_v2/kshell_v2_screen.cpp`），**不入串口**；
到达 kshell 的唯一串口锚点是 `src/kshell_v2/kshell_v2.cpp` 硬编码直写 COM1 的
`##KSH_READY##`（commit `0465950`）。战役里 **GREEN = 串口出现该标记**，KVM 侧还用
容撕裂匹配（KVM 运行时串口是 UDP 式、多核交错，标记中间可能夹杂其它核的字符）——
最终判定一律以**精确子串**回验（100/100 精确命中，见 §2.4）。

### 2.2 绕开 `kvm-run.sh` 的两个判据坑

| 坑 | 后果 | 战役的处理 |
|---|---|---|
| KSHELL 分类用 `grep 'kshell>'` | 绿轮被降级成 `OTHER` | 分类不看工具的 `RESULT=`，自己按锚点重判 |
| 默认 `--stop-on` 不含 `##KSH_READY##` | 绿轮白等满 timeout 被记 `HANG` | 显式传 `--stop-on '##KSH_READY##\|#TB#\|#WF#\|PANIC'` |

### 2.3 分类器（`classify.py` v2）

优先级：`GREEN` → `BUG_*` → `OTHER_*` / `HANG`。**候选 IP = trace 的全部异常入口 ∪
panic 打印的各核 rip**，先看命中面、再看野地址：

| 类 | 判据 |
|---|---|
| `GREEN` | 串口有 `##KSH_READY##` |
| `BUG_wf_freeze` | 串口有 `#WF#`（异常入口取证钩子：打印 → `outb(0x80,0xDB)` → `cli;hlt`） |
| `BUG_atomic_load` | 某候选 IP 落在 `task::atomic_load_from` / `kthread_common_save` 等 |
| `BUG_sched_other` | 某候选 IP 落在 `src/scheduler/`（`idt_style_load` / `block_if_equal` / `common_idle` / `kthread_sleep`）或含 `task.cpp` / `context` |
| `BUG_wild_rip` | 异常入口 IP 非规范 / 指向栈或无符号数据（撕裂 iret 帧的典型产物） |
| `OTHER_*` | 有异常但完全不在命中面（**本轮 0 例**，全部复核过） |

**异常 IP 提取踩过的坑**（写在这里防复用踩坑）：`-D` 文件是 6 个 vCPU 共写，dump 布局有三种
——紧跟 `check_exception` 的 `NNN: v=.. IP=0008:..`、`IP=` 行打在 `check_exception`
**之前**而 IP 要从后面的 `RIP=..` 寄存器行取、以及交错导致 dump 隔了几百行；另外
`-d int` 的中断注入日志同款 `v=xx ... IP=0008:` 格式（如 `v=21`）会骗过全文通配。
v2 的做法：只认 `check_exception` 块，块内前 300 行找 `^RIP=` 或 `IP=0008:`，碰到下一个
`check_exception` 就止步。**panic rip 也要参与判定**：多核同时崩时首个异常可能是连带损伤
（如 `kpoolmemmgr bitmap_scan_from`），而 panic 打印里另一核正停在 `atomic_load_from`。

回验：文档已知样本 `cal0`（#GP @ `atomic_load_from`）、`sp42_6`（野 RIP `0x0200…`）、
`sp42_2..5`（绿对照）全部判对；`w5r6`、`repro3/reprov4` 同族命中。

### 2.4 KVM 侧的反证体检（防假绿）

| 检查 | 结果 |
|---|---|
| 精确 `##KSH_READY##`（非模糊） | **100/100** |
| `[AP wake] AP5`（同一竞态窗口已走完） | **100/100** |
| `#WF#` / `PANIC` / 串口 `kernel_context cause` | **0 / 0 / 0** |
| 单轮串口结构 | 均 368 行，逐轮一致 |

---

## 3. 结果

### 3.1 发病率总表

| 加速器 | 命中 / 轮数 | 发病率 | Wilson 95% | 耗时 | 判定入口 |
|---|---|---|---|---|---|
| TCG（`tcr001..100`） | **71 / 100** | **71.0%** | [61.5, 79.0] | 13.3 min | trace 异常入口 + panic rip |
| TCG 去 `in_asm`（`tno001..100`） | **2 / 100** | **2.0%** | [0.6, 7.0] | 9.5 min | 同上（`D_CATS=int`；体检：AP5 100/100、`#WF#` 0、仅 2 轮非绿即那 2 起命中） |
| KVM 基线（`kvr001..100`） | **0 / 100** | **0%** | [0, 3.7] | 3.6 min | 串口锚点 + panic rip（无 trace） |
| KVM 基线扩样（`kvb001..300`） | **0 / 300** | **0%** | [0, 1.3] | 10.9 min | 同上（体检：300/300 精确锚点 + AP5，零 `#WF#`/零 `PANIC`） |
| **KVM 合计（`kvr`+`kvb`）** | **0 / 400** | **0%** | [0, 0.95] | 14.5 min | 同上 |
| KVM 绑 2 核扰动（`kvp001..100`） | **0 / 100** | **0%** | [0, 3.7] | 3.7 min | 同上；`taskset -c 0,1` 全程生效（见 §4） |

### 3.2 TCG 命中现场分布（100 轮）

| 类 | 轮数 | 典型现场 |
|---|---|---|
| `BUG_atomic_load` | 50 | #GP/#PF @ `task::atomic_load_from`（`task.cpp:132`），`RDI/RAX` 为垃圾 ctx 指针 |
| `BUG_sched_other` | 20 | `idt_style_load@yield.asm:31`（iret 帧落地点）、`block_if_equal@yield.asm:91`、`common_idle.loop_idle@yield.asm:138-142`、`kthread_sleep` |
| `BUG_wild_rip` | 1 | 执行到栈地址 `0xffff80031c604970` |
| `GREEN` | 29 | 正常到 `##KSH_READY##` |
| `OTHER` / 无关故障 | **0** | — |

同轮附带的连带损伤（不单独计数）：`kpoolmemmgr HCB_v2::bitmap_scan_from`、
`ring_copy`、`spinlock_cpp_t::unlock`、`wraith::gdtr_now`、NVMe `io_queue_init`。
工具 `RESULT=` 口径：PANIC 69 / KSHELL 29 / **HANG 2** —— 那 2 个「超时且无 panic、无 `#WF#`」
的静默跑飞轮，v2 复核首异常也都在 `src/scheduler/`，归入命中面。

### 3.3 与历史批次对比（说明「时长不是因果变量」）

| 批次 | 配置 | 命中率 | 出处 |
|---|---|---|---|
| master 基线 `a386ced` | W1 挂载探针 sink | 1/6 ≈ 17% | `BUG_ap_bringup_iret_race.md` §3 |
| 分支 W5 全量 | dentry/entity/inline 写 + 回读 | 6/11 ≈ 55% | 同上 |
| 分支静默期 | 跳过 W5 段（init 更短） | 0/6 | 同上 |
| repro 批次 | rfs-port worktree | 2/7 ≈ 29% | `sched_handoff_stack_race_static_review.md` §2.2 |
| **本轮 TCG 默认档** | **master + init 更短（sink 关）** | **71/100 = 71%** | 本文 |
| **本轮 TCG 去档** | 同上 + 摘掉 `-d in_asm` | **2/100 = 2%** | 本文 §5 |

⇒ 发病率对**观测/落盘状态**的敏感度（71% ↔ 2%）远大于对 init 虚拟时长的敏感度
（历史批次 0–55%）。这不是「init 越长越容易中」，而是「窗口被谁、被拉多长」的问题。
默认档 71% 的绝对值里，绝大部分是**测量装置自己贡献的**——这一点在 §5 被同镜像对照直接量出。

---

## 4. 绑核扰动实验（根因验证）

**设计**：KVM 下 `taskset -c 0,1` 把 QEMU 进程（含全部 6 个 vCPU 线程）钉死在 2 个物理核上，
制造**持续 vCPU 抢占**（6 个可运行线程挤 2 核），用来检验根因审查的假设——
「宿主把旧核在几十条指令的交接窗口内换下」——是否是**充分**条件。
参数：`KMO=30 taskset -c 0,1 ./run_camp.sh kvm 100 kvp`；逐轮用 `taskset -pc`
核对 QEMU 亲和力确为 `0,1`（抽验 PID 147014 = `0,1`，全程生效）。

**结果：0 / 100 全绿**（Wilson95% [0, 3.7]）——精确 `##KSH_READY##` 100/100、
`[AP wake] AP5` 100/100、零 `#WF#`、零 `PANIC`、零 `kernel_context cause`；单轮仍是 2–3 s
（启动以 BSP 单线程为主，绑核没把它拖慢，故不存在"没跑到窗口就超时"的假绿）。

**如实记录的解读（不做过度推断）**：

- **单纯的 vCPU 抢占不是充分条件**：抢占确实被制造出来了（持续的上下文切换压力），
  却 100 轮一次都没踩中窗口。
- 目前**无法用本臂区分**的两个解释：
  1. **并发度被反向改动**：竞态要求「两个相关核**同时**在各自指令流里」，
     6 vCPU 钉到 2 核后两个相关 vCPU 反而很少同时在跑（时间片互相错开）——
     抢占变多的同时，真正并行的机会变少；
  2. **TCG 特有停顿才是放大器**：同一段交接窗口在 TCG 下按墙钟被拉长几十倍
     （软件执行 + `-d in_asm` 翻译即记、落盘），KVM 下窗口只有纳秒量级，
     无论抢不抢占都难撞上。
- **已按第 2 条去做分离实验**（TCG 同启动、摘掉 `-d in_asm` 再测 100 轮，须先给
  `tcg-trace.sh` 加可覆盖的 `D_CATS` 入口，工具改动已随 `e25a006` 入仓）——
  结果 **71% → 2%**，见 §5。也就是说：本臂的阴性不是"抢占无用"，而是"抢占不是
  TCG 那个量级的放大器"；同一个窗口在 KVM 下从来没有被拉长到可撞的宽度，
  所以再怎么抢也撞不上。

---

## 5. 去 trace 对照 —— 分离「软件模拟时序」与「trace 落盘停顿」

### 5.1 设计：只改一个变量

| 项 | 默认档（`tcr001..100`） | 去档（`tno001..100`） |
|---|---|---|
| 日志档位 | `-d in_asm,int,guest_errors,unimp,cpu_reset,pcall` | `D_CATS=int`（只留 `int`） |
| 单轮 trace 体积 | 30.6 MB / 轮（100 轮共 2.96 GB） | 2.0 MB / 轮（100 轮共 197 MB） |
| 单轮 TB dump 段（`----------------` 分隔） | 85 509 | **0** |
| 镜像 / `boot.cfg` / SMP=6 / QEMU 二进制 / 分类器 | — | **完全同**（`tcg-trace.sh` 的 `D_CATS` 环境变量，`e25a006`） |

**去档没有砍掉判据**：`check_exception` 与 `v=.. IP=0008:..`、`RIP=` 寄存器 dump 都挂在
`CPU_LOG_INT` 上（`target/i386/tcg/excp_helper.c:53`），实测一个绿轮仍有 1233 条
`IP=0008:` / 1452 条 `RIP=` 行；砍掉的只有 43 万行 `in_asm` 汇编。`classify.py` 一字未改
（因此不需要 `reclass.py`）。

### 5.2 结果：71.0% → 2.0%

| 类 | 默认档 | 去档 |
|---|---|---|
| `BUG_atomic_load`（`task::atomic_load_from` 读半截 ctx） | 50 | **0** |
| `BUG_sched_other`（`idt_style_load`/`block_if_equal`/`common_idle`） | 20 | **0** |
| `BUG_wild_rip`（跳野栈地址，`RIP==CR2`） | 1 | **2** |
| `GREEN` | 29 | 98 |
| HANG（工具口径，已复核归入命中面） | 2 | 0 |
| **合计命中** | **71.0%** [61.5, 79.0] | **2.0%** [0.6, 7.0] |

统计（Fisher 精确检验）：

- 总命中 71/100 vs 2/100：**p ≈ 2.1e-27**；
- 交接段「慢读者」族 70/100 vs 0/100：**p ≈ 5.8e-30**；
- `wild_rip` 族 1/100 vs 2/100：**p = 1.00**（两个 Wilson 区间也重叠）。

体检：去档 100 轮 `[AP wake] AP5` **100/100**、`#WF#` **0**；98 轮精确
`##KSH_READY##`（非绿的 2 轮就是那 2 起命中，串口 361 行结构与默认档绿轮同构）。

### 5.3 残留的 2 起是同一族

| 轮 | panic 行 | trace |
|---|---|---|
| `tno028` | `[panic] cpu=0 … rip=0xffff80031c626d70 cr2=0xffff80031c626d70`，`cause #PF` | 仅 1 个 `check_exception old: 0xffffffff new 0xe` |
| `tno049` | `[panic] cpu=0 … rip=0xffff80031c621d70 cr2=0xffff80031c621d70`，`cause #PF` | 同上 |

`RIP == CR2` 且落在 `0xffff80031c…` ⇒ 取指故障，即**撕裂 iret 帧后把野值当代码跳**。
该区间是 kthread 栈页区（静态审查已定位 CPU5 的 runtime stack 为
`[0xffff80031c623000, 0xffff80031c627000)`，见
`sched_handoff_stack_race_static_review.md` §2.3）。默认档那唯一 1 起 `wild_rip` 也是同族
（`0xffff80031c604970`，`reprov4` 系）。所以去档**没有引入新失败形态**，只是让「慢读者」
那一族消失、留下与观测无关的基线形态。

### 5.4 机制：哪一半能查到源码，哪一半仍是推断

**查到源码的部分**（可复核）：

1. `in_asm` 转储发生在 **TB 翻译期、vCPU 线程内**：`accel/tcg/translator.c:231`
   在 `translator_loop()` 里 `qemu_log_trylock()` → `target_disas()` → `qemu_log_unlock()`；
2. `qemu_log_trylock()` 取的是**全局日志文件锁**（`qemu_flockfile`），
   `qemu_log_unlock()` 在放锁前 **`fflush(logfile)`**（`util/log.c:90-170`、`173-184`）。

⇒ 默认档下，每轮有 **85 509 次**「vCPU 线程持全局锁 + 写 ~30 MB + flush」；6 个 vCPU 的
翻译动作被同一把锁串行化，且每次都要等 I/O。这就是「窗口在墙钟上被拉长」的具体来源：
一个核在交接窗口里读 `ctx` 时被钉在锁上/等 flush，另一个核继续把栈写下去。

**仍是推断的部分**（写在这里防当结论用）：

- 「`wild_rip` 族 = TCG 自身 TB 边界切换的基线率，与 in_asm 无关」这句只有 1/100 vs 2/100
  两个点，**不足以定量**；
- 验证办法：再跑一臂 `-d exec`（每 TB 一行，写盘量为 in_asm 的 1/30）与一臂干脆不传 `-D`，
  若两者都停在 1–3% 且都以 `wild_rip` 为主，则本条成立；若 `-d exec` 又冲到几十 %，
  则放大器是「日志次数」而不是「日志字节」。

### 5.5 对结论的改变

- **71% 是「带 `in_asm` 的 TCG」这个装置的读数，不是 bug 的固有发病率**。报这个 bug 的
  发病率必须同时报 `D_CATS`，不同档位的数字不可横向比较（已回写 `TCG_TRACE_ARSENAL.md` §9）。
- 与 §4 拼起来：**宿主抢占不是主因**（绑 2 核 0/100），**「窗口内被拉长」才是**（去档 71%→2%）。
  KVM 下窗口只有纳秒量级且没有大 I/O 停顿，故 0/400；实体机同档位，与「真机上几乎见不到」吻合。
- 对复现工作的方法论含义：**用默认档复现这个 bug（71%）远比用去档（2%）容易**，
  但两者都能复现同一族现场 —— 调试该用默认档，定量该报去档。

---

## 6. 局限与后续

1. **KVM/TCG 都不是实体机**：真机与 KVM 同为「真并行、不被宿主抢占」档位，推断不复现率同样低，
   但**未实测**（LpVice 暂不在手）。回归时按 §7 的口径跑 N 轮即可。
2. **2% 这个数只钉到「<7%」**（100 轮的 Wilson 上界）。要区分 1% 与 2%、或证明
   `wild_rip` 族与 in_asm 无关（§5.4），得上千轮或换 `-d exec` / 无 `-D` 两臂。
3. TCG 的 71% **不能外推成「真机 71%」**——它是「窗口被软件执行 + trace 落盘拉长」的上界读数，
   §5 已用同镜像对照把其中大部分归给测量装置。
4. 分类器只看首个/末次异常与 panic rip，**不做 vmcore 级根因确认**；本轮 `OTHER=0`
   说明命中面判定没有漏判，但反过来「命中面内的异常一定由本 bug 引起」依赖
   `sched_handoff_stack_race_static_review.md` 的既有取证。
5. 去档臂与绑核臂各 100 轮是**一次性截面**，未做宿主负载的重复采样；两臂都在同一宿主、
   同一时段跑完，宿主机其它负载差异未受控（但两臂交替时段、单轮耗时相近，无系统性偏斜迹象）。

---

## 7. 复现命令（回归口径）

```sh
cd ~/PS_git/OS_pj_uefi/kernel
QEMU_BIN=~/PS_git/qemu/build/qemu-system-x86_64 dev_tools/tcg-trace/tcg-trace.sh --selfcheck
QEMU_BIN=~/PS_git/qemu/build/qemu-system-x86_64 dev_tools/kvm-run/kvm-run.sh   --selfcheck

# 批量战役 + 逐轮分类（工具已入仓 dev_tools/incidence/；台账落 $SPARROW_DEBUG_STORE/incidence）
dev_tools/incidence/run_camp.sh tcg 100 tcr               # TCG 默认档（in_asm,int,...）
dev_tools/incidence/run_camp.sh kvm 100 kvr               # KVM 基线（脚本内已补 ##KSH_READY## stop-on）
D_CATS=int dev_tools/incidence/run_camp.sh tcg 100 tno    # TCG 去 in_asm 对照档（ARSENAL §3.1/§9）
taskset -c 0,1 dev_tools/incidence/run_camp.sh kvm 100 kvp  # 绑 2 核扰动（实测 0/100，见 §4）

dev_tools/incidence/summarize.py "$SPARROW_DEBUG_STORE/incidence/"*.tsv   # 计数 + Wilson95%
dev_tools/incidence/reclass.py old.tsv new.tsv                            # 判据修订后整表重判
```

**判据红线**（改之前先读报告 §2）：GREEN 只认串口硬编码 `##KSH_READY##`（`kshell>` 提示符
不入串口）；KVM 侧不信 `kvm-run.sh` 的 `RESULT=`；分类器判据修订必须 `reclass.py` 重判整表。

## 附：样本索引

| 内容 | 位置 |
|---|---|
| 逐轮台账（TCG 默认档） | `$SPARROW_DEBUG_STORE/incidence/tcg_tcr.tsv`（原始）/ `tcg_tcr_v2.tsv`（v2 重分类） |
| 逐轮台账（TCG 去档对照） | `$SPARROW_DEBUG_STORE/incidence/` 内 `tcg_tno.tsv` |
| 逐轮台账（KVM 三臂） | 同目录 `kvm_kvr.tsv`（100）· `kvm_kvb.tsv`（300）· `kvm_kvp.tsv`（绑核 100） |
| 战役驱动 / 分类器 / 汇总 | **`dev_tools/incidence/`**（入仓 `852d3a3`）；战役当时的一次性副本在 `/tmp/opencode/iret_camp/` |
| 样本串口与 trace | `/mnt/huge_data/sparrowos_debug/traces/{tcr,tno}NNN.*`、`{kvr,kvb,kvp}NNN.serial` |
| 本轮之前的历史样本 | 同目录（11-05 清理后保留文档点名件：`reprov4` / `apdbg302` / `w5r*` / `sp42_*` / `mbase*` / `diag*` / `repro*`；当轮删掉 44G 无引用大件，删除清单 `keep.txt`/`del.txt` 留 `/tmp/opencode/iret_camp/`） |
