# 调度器交接窗口静态竞态审查 —— publish-before-iret / 同一任务栈被两核同时使用

> **状态**：静态审查 + 已复现样本取证（2026-10-28）。**不是修复方案定稿**，是给设计方
> 排期修复用的完整问题档案。
> **2026-11-05 更新**：方案 B 已按本文 §7 落地并过 TCG/KVM 各 100 轮验证，见
> `Docs/Debug/sched_handoff_commit_fix_draft.md`（本文保持为“问题档案”，不改成 spec）。
> **审查对象**：`master` @ `a386ced`（scheduler 最后改动 `a901e9a`，与
> `init/trimmed-ravenfs` 分支的 scheduler 同源）。
> **样本**：`reprov4`（#GP 野 RIP，含 vmcore）· `repro3`（#PF @ `atomic_load_from`）。
> **关联**：`Docs/Debug/BUG_ap_bringup_iret_race.md`（表象记录）·
> `Docs/Debug/WRAITH/WRAITH_static_review.md`（2026-09-17 候选表 A/B）·
> `Docs/Sched/调度器待测清单.md` S-71 · `Docs/Debug/WRAITH/WRAITH.md` F2/MS-6。
> **证据等级**：本文所有“已确认”项都有 vmcore/环日志地址级证据；推断项单独标注。

---

## 0. 结论（一段）

**根因不是 init 逻辑，也不是 FS，而是调度器交接段的一个语义错误：
“把 prev 从 `g_cpu_running[]` 摘掉 / 把 prev 补投进 ready 队列”发生在
`iretq` 真正离开 prev 的栈之前。** 代码把这个时刻当作“prev 已切离本栈”，
但此时本核仍在使用 prev 的栈（更致命的是：待恢复的 iret 帧 `snap` 就放在这片栈上）。
于是另一个核可以合法地偷走 prev，在**同一片栈**上 iret 进去开跑；新属主的压栈会覆盖
旧核还没消费的 `snap`。旧核随后 `iretq` 的目标 RIP/RSP 就是新属主栈上的数据 —— 野 RIP、
garbage ctx 指针、`#WF#` 冻结都是这一件事的不同落点。

**init 侧执行时长不是因果变量**：内核调度只用相对时间差，对整体时间平移不敏感；
init 变长改变的是宿主 TCG 的 vCPU 线程调度历史/设备模型相位，即“旧核会不会恰好在这个
几十条指令的窗口里被宿主换下”的概率。基线本身 1/6 就中，已说明竞态一直存在。

---

## 1. 术语与不变量

**发布（publish）**：把“某任务不再由本核独占”这件事写成其它核可读的状态。
本文里具体指：

- `g_cpu_running[self_cpu] = to_run`（`per_processor_scheduler.cpp:319/337`）——把 prev 的所有权清掉；
- `prev->set_ready()` + `insert_ready_task(prev)`（`:320-334`）——把 prev 变成可被任何核 `try_take` 的队列项；
- 更早的 yield/resched 路径：`insert_ready_task(prev)` 先于 `sched()`（`kthread_interfaces.cpp:235/314`）。

**离开栈（left stack）**：本核执行完 `iretq`，**不再读写** prev 那片内核栈。
`iretq` 之前的最后一条指令都算“还在栈上”。

**交接窗口（handoff window）**：从“发布 prev”到“`iretq` 完成”之间的指令区间。
当前实现里这是 `sched()` 的最后 ~几十条指令（`:319 → :341`）。

**本报告要钉死的不变量**：

| ID | 内容 | 当前状态 |
|---|---|---|
| INV-B | `g_cpu_running[c]==t` ⟺ t 正占用核 c 的栈（允许 F4 单步瞬态） | **被破坏**：登记在，栈可能已不归属；或反之 |
| INV-C | 释放任务栈前，该任务不在任何核登记中 | **不充分**：登记被提前清掉 ≠ 已离开栈（见 §3.6） |
| INV-E | `g_cpu_in_sched[c]` 置位必达清位 | 清位过早（`:340`），不覆盖 iret |

---

## 2. 复现与现场

### 2.1 环境

- 工作树：`/home/PS/PS_git/OS_pj_uefi/kernel-rfs-port`（只读使用其**已编译产物**；
  该树另有 subagent 在改代码，本次审查未写入该树）。
- QEMU：`/home/PS/PS_git/qemu/build/qemu-system-x86_64`（含 ioport80 魔法断点补丁）。
  系统 `libnfs` 已升到 7.0.2，该构建需要 6.0.2 的 soname，用：
  `LD_LIBRARY_PATH=/tmp/qemu-libs/usr/lib`（从 pacman 缓存解包）。`--selfcheck` PASS。
- 镜像：`VMresources/ravenfs-data-rfsport.img`（`RAVENFS_NS=` 传入）。
- 工具：`Tools/tcg-trace/tcg-trace.sh --timeout 300 --repeat N --dump-fault-only --dump-vmcore`。

### 2.2 结果

| 批次 | 结果 |
|---|---|
| `repro1..3`（无 vmcore） | KSHELL / KSHELL / **FAULT** |
| `reprov1..4`（fault 才 dump） | KSHELL / KSHELL / KSHELL / **FAULT**（vmcore 8.1G） |

同一二进制两批 2/7 ≈ 29% 冻结。产物：
`/mnt/huge_data/sparrowos_debug/traces/{repro3,reprov4}.{serial,trace,vmcore}`。

- `repro3`：#PF @ `task::atomic_load_from`，`RDI=0`、`CR2=0xf0`（`this` 为 0）。
- `reprov4`：#GP，`IP=0200000000000000`、`SP=ffff80031c6267a0`、`GS=ffff800002c41000`（CPU1）；
  `CS=0008`、`error=0`，与“IRET 目标 RIP 非规范”一致。

### 2.3 reprov4 冻结现场（vmcore 物理地址解析 + 页表走查）

> 内核镜像不是恒等映射：`.text` 段 VA→PA 偏移 `0x1400000`，`.bss` 段偏移 `0x1800000`
> （串口 `Phase 3a` / `assets_remap` 行可查）。vmcore 是 physical dump，符号 VA 需自行走表。

| CPU | 现场 |
|---|---|
| CPU1（故障） | GS `0xffff800002c41000`；停在 `#WF#` 钩子（IST 栈 `0xffff800000eabf80`）；故障帧 `RIP=0x0200000000000000`、`RSP=0xffff80031c6267a0` |
| CPU5 | GS `0xffff800002c55000`；`RIP=0xffff80000001dd7c`（`BCB_fnd_DeepFirst::order_occupy_try`）；`RSP=0xffff80031c626a38`；`GS5.now_running=0xffff80030a2010e0` |

- 任务 `0xffff80030a2010e0`：tid=6，state=`running`，栈
  `[0xffff80031c623000, 0xffff80031c627000)`（4 页）、`belonged_processor_id=5`。
- `g_cpu_running[1] = 0xffff80030c512200`（CPU1 的 idle），`g_cpu_running[5] = task10e0`。
- **CPU1 的故障 RSP 与 CPU5 的当前 RSP 落在同一片 4 页栈里**（`0x...6267a0` / `0x...626a38`）。
  这不是相邻任务栈，是同一个 `priv_stack_base`。

### 2.4 环日志（`interrupt_log_ring`，4MiB）最后一段

```
...
W0 sleep_wake pid=5 ... rsp=ffff80031c6215f0 tsk=ffff80030a200ef8
W0 sleep_wake pid=1 ... rsp=ffff80031c626480
S0 sched     pid=1 ... rsp=ffff80031c6265f0 tsk=ffff80030a2010e0   ← CPU1 以 task10e0 为 prev 进入 sched
W0 sleep_wake pid=5 ... rsp=ffff80031c626480
S0 sched     pid=5 ... rsp=ffff80031c6265f0 tsk=ffff80030a2010e0   ← CPU5 随后也在同一片栈上跑 task10e0
...
```

- CPU1 最后一次 `S0` 的 prev 是 task10e0，之后没有 `D0/R0` —— 说明它是**主动调度**
  （sleep/block/yield），不是被定时器中断打断。
- CPU5 同一时段在跑 task10e0，并在冻结时仍在跑它。
- **结论（已确认）**：task10e0 的栈被 CPU1 与 CPU5 同时使用。

### 2.5 `snap` 被覆盖的直接证据

`reprov4` 中 CPU1 那次 `sched()` 的 `S0` 记录 `rsp=0xffff80031c6265f0`，故：

- `rbp_sched = rsp + 0x160 = 0xffff80031c626750`
- `snap = rbp - 0x110 = 0xffff80031c626640`（反汇编 `lea -0x110(%rbp)` 与
  `atomic_load_from(&snap)` 一致）

**更强的一点**：环日志里 CPU5 也有一条
`S0 sched pid=5 ... rsp=ffff80031c6265f0 tsk=0xffff80030a2010e0` ——
和 CPU1 那次的 `rsp` **完全相同**。也就是说两个核的 `sched()` 帧落在同一组栈地址上，
`snap` 槽（`rbp-0x110`）自然也相同，覆盖不是巧合。

该地址在冻结时的内容（节选）：

```
+0x00 = 0xffff80030a2010f4    ← task10e0.task_lock（prev 的锁）
+0x10 = 0xffff80030c512a14    ← idle5.task_lock（CPU5 sched 的 to_run 锁）
+0x38 = 0x13a2
+0x40 = 0xffff80031c6266c0    ← 已是 DFS 帧的 saved-rbp
+0x48 = 0xffff80000001b81c    ← BCB_fnd_DeepFirst 调用链返回址
+0x80 = 0xffff80031c626700    ← iret.rip 位置（应为 0xffff8000000539a2）
+0x88 = 0xffff80000001d2ed    ← iret.cs 位置（应为 0x8）
```

而 **idle1 的源 `priv_ctx` 本身是好的**（`0xffff80030c512200+0x20`）：
GPR 全 0，`iret.rip=0xffff8000000539a2`、`cs=0x8`、`rflags=0x10202`、
`rsp=0xffff800000eb4fc0`、`ss=0x10`。

⇒ **坏的不是 idle 的上下文，是栈上的副本**；副本被 CPU5 的 `sched`/DFS 帧覆盖。
`0x30c512a14` 这个“idle5 的锁”指纹说明覆盖者就是 CPU5 的 `sched()`。

### 2.6 repro3 变体

`#PF @ atomic_load_from`、`RDI=0`、`CR2=0xf0`。同一类“栈帧被另一路执行上下文改写”：
`sched()` 的 `to_run`/`snap`/返回地址槽被新属主的压栈覆盖，`to_run` 局部量被写成 0。
（w5r6 的 `RDI=0x3500...` 是同一族的另一落点。）

---

## 3. 代码级审查

### 3.1 `sched()` 交接段原文（`src/scheduler/per_processor_scheduler.cpp`）

```cpp
228 void per_processor_scheduler::sched()
...
284     x64_standard_context_v2 snap;              // ← 切换帧在【即将被抛弃的栈】上
285     {
286     spinlock_interrupt_about_guard g1(to_run->task_lock);
287     if (!to_run->set_running()) ...
290     gs_u64_write(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX,(uint64_t)to_run);
294     snap = to_run->priv_ctx;                   // F2：锁内快照【源】不撕裂
...
308     }                                          // 释放 to_run->task_lock，IF 恢复
314     ktime::heart_beat_alarm::set_clock_by_offset(20000);
315     if (prev && prev != to_run && self_cpu < MAX_PROCESSORS_COUNT) {
316         bool enqueue = false;
317         {
318             spinlock_interrupt_about_guard gp(prev->task_lock);
319             g_cpu_running[self_cpu] = to_run;   // ← 发布：prev 所有权被清
320             if (prev->wake_pending) {
321                 prev->wake_pending = false;
322                 if (prev->get_state() == task_state_t::blocked) {
323                     prev->priv_ctx.rax = prev->wake_pending_rax;
324                     if (!prev->set_ready())
...
326                     enqueue = true;
327                 }
328             }
329         }
330         if (enqueue) {
331             spinlock_interrupt_about_guard gs2(this->sched_lock);
332             KURD_t k = this->insert_ready_task(prev, false);  // ← 发布：prev 可被偷
...
334         }
335     } else if (...) {
337         g_cpu_running[self_cpu] = to_run;
338     }
340     if (self_cpu < MAX_PROCESSORS_COUNT) g_cpu_in_sched[self_cpu] = 0;  // ← 门也提前清
341     to_run->atomic_load_from(&snap);           // ← 从这里才真正 iret 离开旧栈
342 }
```

`atomic_load_from` → `idt_style_load`（`src/scheduler/yield.asm:12-31`）：

```asm
mov rsp, rdi        ; rsp = &snap（旧栈上的帧）
pop rax ... pop rbp ; 15 个
add rsp, 8
iretq
```

**关键事实**：`iretq` 读的帧在 `snap`，而 `snap` 位于 `prev` 的栈上（`sched` 是被
prev 的代码路径调用的）。发布之后，任何在 prev 栈上的写入都可能改掉这个帧。

### 3.2 三条把 prev 变成“可被偷”的 feeder

| # | 路径 | 代码 | 发布时刻 |
|---|---|---|---|
| F-a | `kthread_yield` | `kthread_interfaces.cpp:221-237`：`save` → `set_ready` → `insert_ready_task(yield_task)` 后**才** `next_task_with_routine()` | 入队时 prev 仍在 `g_cpu_running`，`try_take` 会跳过；`sched()` 若选了别的任务，交接点 `:319` 把所有权清掉，而 prev **仍留在队列里** → 立即可偷 |
| F-b | `resched`（定时器/设备中断） | `kthread_interfaces.cpp:239-316`：`kthread_common_save` → `set_ready` → `insert_ready_task(interrupted_task)` → `next_task_with_routine()` | 同 F-a |
| F-c | `wake_pending` 补投 | `wakeup_thread`（`:342-386`）在 owner≥0 时只置 pending；`sched()` 交接点 `:320-334` 才 `set_ready`+入队 | **补投动作本身就在窗口内**：发布与“变成可偷”是同一段代码 |

所有主动阻塞路径（`kthread_sleep_cppenter:388-406`、`kthread_self_blocked_cppenter`、
`block_if_equal_cppenter:408-450`、`kthread_exit_cppenter:318-328`）最终都走
`next_task_with_routine()` → 同一段交接代码；exit 还额外把任务置 zombie。

### 3.3 `try_take` / `g_cpu_running` 为什么挡不住

`try_take`（`:240-262`）在 `s->sched_lock` 下弹出候选，然后：

```cpp
if (popped && sched_running_off_cpu(popped, self_cpu)) {
    s->ready_queue.push_back(popped);   // 延后
    continue;
}
return popped;
```

`g_cpu_running` 的写侧在 `prev->task_lock` 下（`:318-319`），读侧在 `s->sched_lock` 下。
**锁不是问题；语义是问题**：

- 检查的含义被当成“t 是否还占着别核的栈”；
- 实际含义只是“t 是否还登记在 `g_cpu_running[]`”；
- 交接点 `:319` 在 `iretq`（`:341`）之前就清登记，于是“登记已清”被当成“已离开栈”，
  但栈还在用。

更具体地说，窗口内不存在任何互斥能救：

```
CPU1 (owner)                              CPU5 (thief)
----------------------------------------  ---------------------------------
:319  g_cpu_running[1] = idle1
:320  wake_pending 补投 / 或 prev 已在
      ready 队列（yield/resched）
:332  insert_ready_task(prev)
                                          try_take: 弹出 prev
                                          sched_running_off_cpu(prev,5)
                                            → g_cpu_running[1]==idle1 → false
                                          set_running(prev) / 读 prev->priv_ctx
                                          iret 进 prev（同一片栈）
      :340 g_cpu_in_sched[1]=0
      :341 call atomic_load_from(&snap)   ← prev 的栈开始被新属主覆盖
      iretq 读 snap（已被覆盖）
```

### 3.4 栈上快照 + 发布后的 call

`sched` 的 `call atomic_load_from` 在**发布之后**执行，`call` 本身会往旧栈压 8 字节
返回地址；即使 `snap` 搬到每核静态区，这个写仍然与“新属主正在用同一片栈”竞争。
所以正确的约束不是“快照别撕裂”，而是：

> **发布之后，旧核不得再对旧栈做任何读写，包括 call/中断/异常帧。**

### 3.5 同核路径：`g_cpu_in_sched` 提前清零 + IF 已恢复

- `next_task_with_routine` 在入口置门（`:457`），`resched` 见到门会跳过（`kthread_interfaces.cpp:248-255`）。
- 但 `sched()` 在 `:340` 就把门清了，而 `iretq` 在 `:341` 之后才发生；且 `:308` 起
  各 guard 退出时 IF 已恢复（主动调度路径入口 IF=1）。
- 于是**同一个核**的定时器中断可以落在 `:340→iretq` 之间：`resched` 见门=0 →
  在**旧栈**上再完整跑一次 `sched()`。此时 `GS.now_running` 已经被写成 `to_run`
  （`:290`），但栈还是 `prev` 的；`kthread_common_save(frame, true, to_run)` 会把
  prev 栈上的帧存进 `to_run->priv_ctx`（状态 `running`，能过状态检查），
  之后 `to_run` 恢复时就跳到 prev 的代码路径/栈上。
- 这条路径也能解释 `repro3` 的 `this=0`/garbage ctx：嵌套 sched 的帧与旧 sched 的
  `snap`/局部量互相覆盖。
- 在本样本 `reprov4` 里，环日志在 CPU1 的 `S0` 之后没有 `D0/R0`，**没有同核中断的证据**；
  该样本走的是跨核偷取。但这条同核路径是**同一处提前发布**的另一个出口，修复时必须一起关掉。

### 3.6 F5 的 `release_kthread` 等待也被同一错误绕过

`release_kthread`（`kthread_interfaces.cpp:519-556`）用
`sched_owner_cpu(t) >= 0` 作为“还在栈上”的判据，然后才 `__wrapped_pgs_vfree(栈)`（`:553`）。

但 `sched_owner_cpu` 读的正是 `g_cpu_running[]`，而退出者的登记在交接点 `:319`
就被清掉。于是：

```
exit CPU: set_zombie → next_task → sched
          :319 g_cpu_running[exit_cpu]=to_run   ← 回收者此刻看到 owner<0
reaper:   vfree(exit_task->priv_stack_base)      ← 栈被释放/可被重分配
exit CPU: :340/:341 仍在用这片栈做 iret
```

**这是与主竞态同根的栈 UAF**，而且不需要另一个核偷任务，只需回收线程在窗口内跑。
当前 2,000,000 次 `pause` 的有界自旋只能等登记，等不到真正的“离开栈”。

### 3.7 次要放大项（不是本次根因，但会在窗口内提高命中率）

| 项 | 位置 | 作用 |
|---|---|---|
| 交接前重挂 20ms 心跳 | `per_processor_scheduler.cpp:314` | 在窗口前一刻武装 LAPIC 定时器，提高窗口内 IRQ 概率 |
| 环日志自身持锁 | `per_processor_scheduler.cpp:231`（`WRAITH_TRACE`） | 只在 `probe_verbose=1` 时；不改变根因，但影响时序 |
| DFS 递归无上界 | `src/utils/BCB_fnd_DeepFirst.cpp:89-117`；`heap_idx_order` 在 `idx > (1<<max_order)` 时 `max_order - floor(log2(idx))` 下溢为巨大 uint8，且 `BCB_ORDER0_TEST(idx)` 用巨大 idx 索引 | 会让栈上出现 `0x0200...` 一类越界 idx 帧；**本次样本只把它当“覆盖者数据”，未证明它是首爆**。建议单独审：`dfs_find_free` 入口应校验 `idx < (1<<max_order)`，并对 `idx==0` 做保护 |

---

## 4. 复现时间线（reprov4）

| # | CPU1 | CPU5 |
|---|---|---|
| 1 | 跑 task10e0（DFS/分配路径） | 跑 task10e0 或别的任务 |
| 2 | 主动调度（sleep/block/yield）进入 `next_task_with_routine→sched` | — |
| 3 | `snap = idle1->priv_ctx` 写到 task10e0 栈 `0x...626640` | — |
| 4 | `:319` 清 `g_cpu_running[1]`；`:320-334` 把 task10e0 补投/保留为可偷 | — |
| 5 | 尚未执行 `:341` | `try_take` 偷到 task10e0，`iret` 进 task10e0 的同一片栈 |
| 6 | — | 继续 DFS，压栈覆盖 `0x...626640` 起的 `snap` |
| 7 | `atomic_load_from(&snap)` → `iretq` 读到被覆盖的帧 | — |
| 8 | `#GP`（RIP 非规范）→ `#WF#` 冻结 | 仍在 DFS（冻结时 RIP=`order_occupy_try`） |

> 第 5 步“CPU5 在 CPU1 执行完 `:341` 之前完成偷取+iret+DFS 压栈”需要旧核被**拉长**在窗口里。
> 本样本没有同核中断记录，最可能是 **MTTCG 宿主把 CPU1 的 vCPU 线程在窗口内换下**。
> 这条是**强推断**，不是直接证据；§8 给出可确定复现的注入方法。

---

## 5. 与既有 F1–F5 修复的关系

| 修复 | 原本假设 | 本报告结论 |
|---|---|---|
| F2/MS-6（锁内快照 `priv_ctx`） | 防止**源** `priv_ctx` 被 `kthread_common_save` 撕裂 | 成立，但本文的撕裂发生在**目的栈槽**（`snap`），F2 覆盖不到 |
| F3/MS-2/14（`g_cpu_in_sched` 门） | “sched 提交前 resched 不重入” | 门在 iret **前**清（`:340`），不覆盖最后一段 |
| F4/MS-1/2/4/5（`g_cpu_running` + `wake_pending`） | “登记清掉 = 已切离栈” | **这个假设是错的**；登记清掉只代表“不再拥有”，不代表“已离开” |
| F5/MS-3（`release_kthread` 有界等待） | 等到 `sched_owner_cpu<0` 即可释放栈 | 同一个错误假设 → 栈 UAF 窗口仍在 |
| S-71（`atomic_load_from` iret 帧完整性） | 🟡 待验证 | 本报告给出确定的破坏路径；S-71 仍应保留为验收项 |

**一句话**：F1–F5 把“跨核同时跑同一任务”的**稳态**堵住了，但没有堵住
“发布之后、iret 之前”的**瞬态**；而瞬态恰好是 iret 帧所在的地方。

---

## 6. 为什么 init 时长 / 宿主负载会相关

### 6.1 guest 侧没有绝对时间依赖

- `sched()` 的选择只依赖队列顺序与 `g_cpu_running`；`sleep_tasks_wake` 只比较
  `min_wakeup_stamp <= now`（相对量）；`set_clock_by_offset(20000)` 是相对偏移。
- 对整个时间轴做平移（init 多跑 160ms/764ms），guest 的**决策序列不变**；
  变的只是绝对 HPET/TSC 数值。
- 实测故障轮与正常轮的核内相对时间线几乎一致：
  `BSP online` 0.55–0.61s、`AP wake AP5` 0.82–0.94s。

### 6.2 真正的变量是“窗口被拉长”

窗口只有几十条指令（发布→iret）。要让新属主覆盖 `snap`，旧核必须在窗口里停足够久。
可拉长它的因素：

1. **宿主 vCPU 线程被抢占/迁移**（MTTCG 默认一 vCPU 一宿主线程；`-d in_asm` 的宿主 I/O 也会放大）；
2. 同核中断在 `:340` 后落下（§3.5）；
3. 设备/固件侧事件相位（init 期间 NVMe 命令完成、固件定时器等）改变“哪个任务在 AP 唤醒时正好被唤醒”。

所以：**init 时长是概率旋钮，不是原因**。基线 1/6 已经证明不依赖 FS/长 init。
这也解释了“KVM 可能不复现”：不是因为 KVM 没有这个 bug，而是 KVM 的宿主调度窗口更短/更规整。

> 修复验收**不要**用“init 跑多久”当复现手段；用 §8 的确定性注入。

---

## 7. 修复候选（供设计方拍板）

> 约束：**发布之后，旧核不得再读写旧栈**。只加锁/只改登记顺序都做不到这一点，
> 因为“离开栈”是一个**执行事实**，不是一把锁能表达的状态。

### 方案 A：切换帧搬出旧栈 + 关中断到 iret（最小改动）

1. 每核静态 `x64_standard_context_v2 g_switch_frame[MAX_CPUS]`，在 `to_run->task_lock` 内拷入；
2. 发布前 `cli`，一直保持到 iret（iret 帧的 RFLAGS 恢复 IF）；
3. 最后一段**内联** iret（不要再 `call atomic_load_from`，否则 call 会写旧栈）；
4. `g_cpu_in_sched` 的清除挪到新栈侧（可用一个极小的 iret 目标 stub，见 B）。

- 能修：主崩溃、同核嵌套 sched（因为 cli 挡住可屏蔽中断）。
- 不能修：`release_kthread` 仍把“登记清掉”当“离开栈”；需要把 F5 的判据改成“commit 完成”。
- 风险：内联 iret 要保留 `choose` 分支；NMI/#MC 走 IST，不依赖 cli，但仍要保证它们不写旧栈（当前 NMI ist=3、#MC ist=2）。

### 方案 B：iret 到新栈上的 trampoline，在那里提交“已离开栈”（语义正确）

1. `sched()` 只准备 `to_run` 的上下文与一个待提交记录（prev、wake_pending、enqueue 意图），**不发布**；
2. `iret` 到每核的 `sched_commit_stub`，栈用 `to_run` 的栈；
3. stub 在新栈上调用 C 助手：`g_cpu_running[cpu]=to_run`；补投 prev；清 `g_cpu_in_sched`；
4. 恢复 `to_run` 的 GPR/iret 帧，跳进真正入口。

- 能修：主竞态、同核嵌套、F5（回收者可以等 commit 标志）。
- 代价：一段新 asm + 保存/恢复所有寄存器；`to_run` 首次进入和恢复进入要统一。
- 这是**推荐的最终形态**：把“发布”与“离开栈”绑定成同一个动作。

### 方案 C：两阶段所有权（leaving / left）

- 增加 `g_cpu_leaving[cpu]`（=prev）与 `g_cpu_switch_seq[cpu]`；
- `sched_owner_cpu` / `sched_running_off_cpu` / `release_kthread` 同时看
  `g_cpu_running` 与 `g_cpu_leaving`；
- leaving 只能由“新栈上的 commit”清除（所以仍需要 B 的 stub）或由下一次本核调度
  的入口清除（较宽松，会延迟一秒级的回收，但简单）。

### 各方案对照

| | 修主崩溃 | 修同核嵌套 | 修 F5 栈回收 | 侵入性 | 备注 |
|---|---|---|---|---|---|
| A | ✅ | ✅（cli） | ❌ | 小 | 可先落，作为 containment |
| B | ✅ | ✅ | ✅ | 中 | 推荐终态 |
| C | ✅（配合 B） | ✅ | ✅ | 中 | C 单独不解决“何时算 left” |

**不建议**：只把 `g_cpu_running` 的写挪到 `:341` 之后（不可能，iret 后不返回）；
或只给 `try_take` 加更多检查（检查的还是同一个错误状态）。

---

## 8. 验证与回归

### 8.1 确定性复现（修复前必须先做出来）

在 `sched()` 的发布之后、最终 iret 之前加一个**仅调试构建**的窗口放大钩子：

```cpp
#ifdef SCHED_HANDOFF_TEST_WIDEN
// 发布已完成；本核仍在旧栈上。cli 下忙等，宿主无法用中断救场，
// 另一核必然有机会偷走 prev 并在同一片栈上开跑。
for (volatile uint64_t i = 0; i < SCHED_HANDOFF_TEST_WIDEN; ++i) asm volatile("pause");
#endif
```

- 用 `--fwcfg` 或编译宏打开；期望**每次启动都 #WF#/野 RIP**（修复前）。
- 修复后同参数跑 N 轮（TCG + KVM）必须 0 次；且 `snap` 金丝雀不被改写。

### 8.2 金丝雀

- 在 `snap` 前后放 magic（或每核静态帧加 magic+seq）；
- iret 前校验；不匹配就 `WRAITH_LOG + panic`，把“静默野跳”变成“首爆留证”。
- 这比依赖 `#WF#` 更早，且能在不崩溃的轮次里发现“已经踩了但没炸”的瞬态。

### 8.3 不变量断言（WRAITH 环）

- 任一时刻同一非 idle task 不得同时出现在两个 `g_cpu_running[]`；
- ready 队列里的任务不得同时是另一核的 `g_cpu_leaving`；
- `release_kthread` 释放前必须看到 commit 完成（不是 owner<0）；
- `sched()` 提交点记录 `C0 commit pid prev to_run pending`（补投是否发生），供后续 bisect。

### 8.4 验收口径

1. S-71：iret RIP 非 0、RSP 落在任务栈内、GS↔state 一致；
2. §8.1 注入在 TCG/KVM 各 10 轮均不炸；
3. 不注入的普通启动 TCG 20 轮、KVM 20 轮 0 FAULT；
4. `release_kthread` 在注入窗口下不发生栈 UAF（可用“释放后填毒 + 恢复时校验”验证）；
5. 业务侧（trimmed RavenFS）不再需要“多轮取 KSHELL”的验收口径。

---

## 9. 未决问题（需要设计方拍板）

1. **是否允许 AP 在 bringup 窗口跨核偷任务**？如果允许，就必须有 commit 语义；
   如果不允许，可以给 bringup 阶段加“禁止跨核偷取”的临时门（治标，但能先保 FS 验收）。
2. **yield 路径的“先入队再 sched”是否保留**？保留则需要 C 的两阶段；
   改成“sched 内部决定是否重拾 prev”可以少一个 feeder，但影响 yield 语义。
3. **`snap` 放每核静态区还是按任务放**？每核静态最简单，但要保证嵌套 sched 不覆盖
   （修复同核嵌套后就不需要嵌套）。
4. **F5 的回收判据**：改成 commit 标志后，`release_kthread` 的有界自旋上限是否保留？
5. **DFS 递归上界**（§3.7）是否另开一单？它与本竞态独立，但 4 页任务栈 + 无界递归是
   下一个“栈溢出型野 RIP”的候选。

---

## 附录 A：复现命令（本次实际使用）

```sh
# 1) QEMU 依赖（系统 libnfs 已升级；补丁构建需要 6.0.2 的 libnfs.so.16.2.0）
mkdir -p /tmp/qemu-libs && cd /tmp/qemu-libs
bsdtar xf /var/cache/pacman/pkg/libnfs-6.0.2-5-x86_64.pkg.tar.zst usr/lib/

# 2) 自检魔法断点
cd /home/PS/PS_git/OS_pj_uefi/kernel-rfs-port
LD_LIBRARY_PATH=/tmp/qemu-libs/usr/lib \
QEMU_BIN=/home/PS/PS_git/qemu/build/qemu-system-x86_64 \
  Tools/tcg-trace/tcg-trace.sh --selfcheck

# 3) 连跑，故障时 dump vmcore（不改任何源码；stage_esp 会刷新共享 ESP 镜像）
LD_LIBRARY_PATH=/tmp/qemu-libs/usr/lib \
QEMU_BIN=/home/PS/PS_git/qemu/build/qemu-system-x86_64 \
RAVENFS_NS=/home/PS/PS_git/OS_pj_uefi/VMresources/ravenfs-data-rfsport.img \
  Tools/tcg-trace/tcg-trace.sh --timeout 300 --tag myrepro \
    --repeat 6 --dump-fault-only --dump-vmcore
```

vmcore 解析要点：physical dump（`paging=False`），符号 VA 不能直接当物理地址；
按 `.text`/`.bss` 段的 `assets_remap` 偏移或直接走 CR3 四级页表换算。
页表注意：PD 层 `PS=1` 是 2MB（不是 1GB），PDPT 层 `PS=1` 才是 1GB。

## 附录 B：本报告没有做的事

- 没有修改任何内核源码（尤其没有写 `kernel-rfs-port`，该树有并发 subagent）。
- 没有在 KVM 下复现；KVM 对照仍待做（建议修复后用 §8.1 注入跑）。
- 没有证明 `reprov4` 的 feeder 是 yield 还是 wake_pending——两者走同一段窗口，
  修复必须同时覆盖。
- 没有把 DFS 递归上界问题并入根因；它只是覆盖者栈上的数据来源之一（§3.7）。

---

*本文是问题档案，不是契约；修复方案落地后按 `_spec.md` 生命周期另行冻结。*
