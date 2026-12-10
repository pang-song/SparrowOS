# 用户线程终止 / 信号骨架设计草案（发送 / 权限 / 交付 / 结算 四层）

> 草案 — 2026-12-10
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，随时可被设计方一句话覆盖。
> 决策上下文在 git log；本文件只写「当前讨论到哪」。
>
> 关联：
> - `Docs/Sched/kthread_kill_draft.md`（kthread 斩杀 v1：远程置位 + 调度点自裁）
> - `Docs/SparrowOS_user_call/spawn_thread_process_draft.md`（线程创建 / exit 线程语义 / T1）
> - `Docs/SparrowOS_user_call/user_process_exit_reap_draft.md`（exit / reap 资源边界）
> - `Docs/SparrowOS_user_call/process_pcb_draft.md`（`process` / `u_ctx_t`）
> - `Docs/SparrowOS_user_call/futex_0_1_draft.md`（join / 阻塞入口）
> - `Docs/SparrowOS_user_call/libc_capability_0_1_draft.md`（能力模型方向）
> - `Docs/LockDiscipline.md`（`task_lock` / `threads_lock` 锁序）
>
> 本文回答三个问题：
> 1. 先做 `exit_group` 还是先做 `uthread_kill`；
> 2. 子线程能否「弑父」；
> 3. `exit_group` 与 `uthread_kill` 是不是独立的点。
>
> 结论：**机制同源、策略分层；先做 `exit_group`。** 本文把这套机制抽象成
> 「发送 / 权限 / 交付 / 结算」四层，`kill` 与 `exit_group` 只是同一 pending
> 骨架的两个授权特例——本质上就是 signal 系统的骨架。

---

## 0. 结论速览

| # | 结论 | 说明 |
|---|---|---|
| C1 | `exit_group` 与 `uthread_kill` **机制同源，策略独立** | 都是「置 pending → 受控点交付 → 执行动作」，差别只在授权与范围 |
| C2 | **先做 `exit_group`** | libc（musl `exit`→`exit_group`）真需要；授权退化为组资格，可先不拍权限策略就把机制做对 |
| C3 | 「子退全组」不是弑父 | 组终止语义，必须允许；与「定向杀父线程」是两个问题 |
| C4 | 定向 `uthread_kill` 授权用**能力/句柄**，不用 uid/parent | 父→子默认有、子→父默认无；同进程为 v1 硬外边界 |
| C5 | 复用 kthread 的**观察模式**，不复用它的 **`set_zombie` 动作** | user 命中后必须走 `do_thread_exit` 全结算，不能裸 `set_zombie` |
| C6 | 抢占不是交付点 | 恢复走 `sched()` 的 `atomic_load_from`→`iretq`，绕过 victim 自己的返回路径；需 resume 重定向 |
| C7 | 发送层是**动词**：置位 + 唤醒 | 只置位叫不醒阻塞的兄弟（`kthread_kill_draft.md` §六.1） |
| C8 | pending 位图**统一存 `task`**，不按 class 分两套（方案 A） | 共享存储与骨架，按 class 只分派**动作 / 交付点**；详见 §3.3 |
| C9 | `exit_group` = **class 1 SHADOW**；进程码由发起线程写，线程码各写各的 `uctx` | 进程码 wait 可见 = 发起者 status；兄弟线程码仅观测用（§7.2） |
| C10 | `task::kill_waiter`（单等待者，可选）；`exit_group` v1 **默认异步不等** | 发起线程可 opt-in 阻塞等兄弟死；双发起用 election 防互相等待死锁（§7.4） |
| C11 | 任一线程**致命 fault = 组终止**（与 exit_group 同源） | fault 是「权威终止者」：先锁进程级 `fault`，再向兄弟广播；最后一个只收尾不改因（§7.6） |

---

## 1. 定位：这就是 signal 骨架

内核里「一个执行实体让另一个执行实体退出」只有两条路：

1. **自我了断**（`exit` / `kthread_exit` / fault kill）——已有；
2. **外部请求 + victim 自裁**——本文。

第 2 条的最小形态已经在内核侧验证过（`Docs/Sched/kthread_kill_draft.md`）：远程
只置 `kill_pending`，**绝不远程 `set_zombie`**。用户侧完全同构，只是多了三样：

- **权限**（用户实体之间、用户与内核之间谁杀谁）；
- **结算**（user 线程退出要 `--thread_count` / AS `put_ref` / `clear_child_tid`）；
- **交付路径**（user 线程有「回用户态」这条 kthread 没有的路，且抢占会绕过它）。

把这三样从「置位」里剥出来，就得到与 Unix signal 同构的三段式：
**pending 置位 / 受控点交付 / 权限判定**。`kill` 只是「default action = terminate」
的那一个 pending；`exit_group` 是「组定向的 terminate」。

> 顺着这个抽象长，将来加真信号（掩码、排队、handler）不用重盖地基；但本稿
> **不承诺 POSIX 信号语义**，只借它的分层。

---

## 2. 四层模型

```
L1 发送层   send_pending(target, kind, status) [+ wake if blocked]
             ↑ 只置位 + 唤醒；绝不改 target 的调度状态
L2 权限层   allowed(sender, target, kind)   ← 只在 L1 调用前判一次
L3 交付层   在受控点观察 pending（观察 ≠ 结算）
L4 结算层   命中后执行动作：terminate → do_thread_exit（user） / set_zombie（kthread）
```

| 层 | 谁负责 | 关键约束 |
|---|---|---|
| L1 发送 | killer / exit_group 调用者 | 幂等；持 `target->task_lock` 置位；阻塞时连带唤醒 |
| L2 权限 | 发送前谓词 | **send-time only**，交付阶段绝不复查 |
| L3 交付 | victim 自己的核 / 调度器 | 只在「安全点」观察；提交帧里只 veto，不结算 |
| L4 结算 | victim | user 走 `do_thread_exit`；kthread 走 `set_zombie` |

> 原「发送层 / 自我执行层 / 权限层」三层里，「自我执行」把 **L3 观察** 与
> **L4 动作** 揉在一起——kthread 恰好能揉（`set_zombie` 就够），user 不能。
> 本稿把它拆开，是因为 user 的 L4 必须做全套结算。

---

## 3. L1 发送层

### 3.1 pending 携带「为什么」

不能只存一个 bit。至少：

```cpp
// 放 task（跟 kill_pending 同址；见 kthread_kill_draft.md §三）
uint32_t pending_signals = 0;      // 位图；v1 只开 SIGNAL_TERMINATE 一位
uint64_t pending_status  = 0;      // 退出码 / 信号号语义由 kind 定
uint8_t  pending_kind    = 0;      // termination_kind_t（exited / killed / ...）

// 可选等待者：killer 想「杀了等它死」时登记自己（单等待者，protected by task_lock）。
// victim 到 zombie 时唤醒它，并清空。v1 只给 exit_group / 未来 uthread_kill 用。
task*    kill_waiter     = nullptr;
```

- 结构上留**位图**，v1 只用一位 `TERMINATE`。
- 但 `status` / `kind` 必须同行，否则 `exit_group` 的组退出码、`128+sig`
  口径没处放（见 §7 / §8）。
- `kill_pending`（kthread v1）**已并入本字段**（2026-12-10，c1）：kernel 目标
  用 `SIGNAL_KILL` 位，user 组终止用 `SIGNAL_TERMINATE` 位；位图唯一定义在
  `src/include/Scheduler/pending_signal.h`。

### 3.2 发送是「置位 + 唤醒」

```
send_pending(target, kind, status):
  1) 持 target->task_lock:
       if target 已 zombie / dead / 正在退出 → no-op（幂等）
       target->pending_signals |= bit(kind)
       target->pending_status   = status
       target->pending_kind     = kind
  2) 若 target 阻塞在「该 kind 可打断」的等待上：
       从等待队列 / 定时器摘除并置 ready（wake）
  3) 绝不在此改 target 的 running/zombie
```

第 2 步不可省。`kthread_kill_draft.md` §六.1 的结论是「置位叫不醒永久阻塞者」，
那是 **kernel v1 的已知边界**；但 `exit_group` 若要有用，必须至少能打断
`nanosleep` / `futex_wait` / ring-full `write` 这三条可打断等待。仍到不了的点
（`cli` 自旋 / 不可中断）照旧记为诚实的边界。

> 发送层负责「让 victim 有机会到达交付点」，不负责让它立即死。

**当前落地范围（2026-12-10，c3b 之后）：** 只打断 `nanosleep`
（`user_task_sleep_hres` 挂的每核 deadline 定时节点）。实现用
`ktime::timer_cancel_sync` 在**锁外**同步摘节点（跨核时经 returnable IPI
由属主核摘除、等回调跑完），再按 `sched_owner_cpu()` 两段式入 ready；
`cancelled` 才由发送层唤醒，`already_fired` 交给到点回调，`failed` 不赌。
futex 尚未实现，`block_if_equal` 等队列等待不做取消，仍按 §7.5 边界处理。

**栈前提（2026-12-10 踩坑后写死）：** 该唤醒只能在 **priv shadow**（IF=1、
任务自己的 `priv_stack`）上执行。`int 227` 直通路径跑在每核 `TSS.rsp0` 共享栈、
IF=0；若在那里开中断被抢占，保存的内核帧 rsp 不在 `priv_stack`，会被
`kthread_common_save` 判 OOR 并 panic。因此 `exit_group` 也改为「先落 priv
shadow（与 fault 同一条跳板），再由 `group_terminate_main` 广播」，
`do_group_terminate` 不再从 syscall 直通栈调用。`timer_cancel_sync` 的 IF=1
断言保持开启，用于把未来的违规调用当场炸出来。

### 3.3 存储位置：统一存 `task`，不按 class 分两套（方案 A，已定 2026-12-10）

pending 位图有两种放法，本稿选 **A**、否 **B**：

| | A（采用） | B（否决） |
|---|---|---|
| 存储 | 唯一一份，放 `task` | user → `u_ctx`、kernel → `priv_ctx` 两套，按 `task_class` 选 |
| 语义范围 | 按 class 取子集 | 按 class 取子集 |
| 动作 / 交付点 | 按 class 分派 | 按 class 分派 |

**否 B 的两条理由：**

1. **结构洞**：`kthread_kill_draft.md` §二 已确立「用户实体可借用内核执行上下文，
   `uctx == nullptr`，身份仍是 `user`」。B 的 `task_class == user → 用 u_ctx 位图`
   在这类实体上**没有承载物**；退化到 `priv_ctx` 则 B 的映射当场不成立。
   A 把位图放 `task`，`uctx` 在不在都能读写，无此洞。
2. **存储跟着身份走 = 轴混淆**：§二 的原则是「存储/路由轴（`uctx`）与身份轴
   （`task_class`）正交」。B 让 `task_class` 决定去哪个结构取，正好把两轴重新
   绑死；且两份 pending 要两套 set/get、两份字段同步，是双份 bug 源。

**A 的边界（共享到哪、分派到哪）：**

| 部分 | 处理 |
|---|---|
| pending 位图 + `status` + `kind` | 共享，唯一一份，放 `task` |
| `send_pending`（置位 + 唤醒）、`pending_hit` | 共享，对 class 无感 |
| `deliver_pending(t)` 骨架 | 共享，内部按 `task_class` 分派**动作** |
| 交付点集合 | 按 class 分派：kthread = 阻塞入口 + `sched()` 候选；user = 返回用户态前 + 唤醒后 + resume 重定向 |
| 动作 | 按 class 分派：kthread `set_zombie`；user `do_thread_exit` 全结算 |
| 语义范围 | 按 class 取子集：kthread 仅 `TERMINATE` 一位，不背掩码 / handler / 排队 |
| 跨类位 | 权限层挡死：kernel 目标只收 kernel 位；user 位落到 kernel 目标 = 断言 bug |

一句话：**位图不用按 class 找，只有动作要按 class 选。** 共享存储与骨架，按 class
分派动作与交付点——不是按 class 分存储。

---

## 4. L2 权限层

### 4.1 成对谓词，send-time only

```
allowed(sender, target, kind) :=
     target != nullptr
  && target != sender
  && target->task_class != unset          // unset（idle 等）永不可杀
  && class_policy(sender->task_class, target->task_class)
  && scope_policy(sender, target, kind)
```

| sender → target | v1 |
|---|---|
| kernel → kernel | ✅（沿用 `kthread_kill_draft.md` §四.1） |
| user → user（同进程） | ✅（`exit_group` / 定向 kill） |
| user → user（跨进程） | ❌（无进程表 / `wait4`，暂不开） |
| **user → kernel** | ❌（`uthread` 不能杀 `kthread`） |
| kernel → user | 仅内核收尸 / 监督场景，另议（不随本稿开） |

**交付阶段绝不复查权限。** 同一 pending 在不同交付点若行为不同就是 bug。

### 4.2 `exit_group` 的授权退化为「组资格」

- `exit_group` 的授权不是「能力」，而是 **`sender->proc == target->proc`**。
- 它走同一个 `send_pending`，只是 `scope_policy` 换成「同 tgid 全体」。
- 因此组广播**绕过逐目标能力判定**，但仍**硬限组内**——它无法碰别的进程，
  也无法碰 `kthread`。

### 4.3 定向 `kill` 的授权（v1 暂缓，先做 `exit_group`）

**已定 2026-12-10：能力句柄现在不做，先把 `exit_group` 跑通。**
本轮只落 `exit_group` 这一条「组定向 terminate」，它把授权退化成组资格
（§4.2），不依赖句柄。通用 `uthread_kill` 的调用号**不开**（§8）。

将来开定向 kill 时的方向（记下，不提前实现）：

- 用**能力 / 句柄**，不用 uid / parent 关系——「父子」从**权限轴**降级为
  **默认句柄分配**（spawn 者默认拿到子线程的 kill 句柄；子杀父默认无，除非
  父显式交给子）；
- v1 之外以「同进程」为硬外边界，句柄表随进程表 / `wait4` 一起做；
- **禁止裸 tid 当权限**：否则猜 tid 就能杀别人。

> 这不是 Unix 的 same-uid-kill-any 模型（SparrowOS 没有 uid，也没有 fork 的
> 父子进程概念）。当前阶段该小节**只作存档**，不产生代码。

---

## 5. L3 交付层

### 5.1 交付点枚举

| 交付点 | victim 处于 | 能否结算（L4） |
|---|---|---|
| syscall 返回前（`atomic_load` 调用之前） | 自己内核栈 | ✅ `do_thread_exit` |
| fault 返回前（`ummu_fault_terminal` / `exceptions_handler` 的 atomic_load 前） | 自己内核栈 | ✅ |
| 阻塞原语唤醒后（`next_task_with_routine` 返回处） | 自己内核栈 | ✅（对应 kthread §5.1，模式可复用） |
| `sched()` 选到 user 候选、`set_running()` 之前 | 提交帧 | ❌ 只能 veto + **resume 重定向**（§6） |
| `int 227` asm 入口临界区 | IF=0、用户帧未存全 | ❌ 只做「是否走 trampoline」的分派决定 |

### 5.2 不要只放 `int 227`

`int 227` 只是「syscall 返回」的一条路径。真正要共享的是：

```cpp
// 所有「即将回用户态」的调用点统一走它；返回 = 已处理并切走（不返回），
// 或无需处理（继续 atomic_load）。
void user_deliver_pending(task* t);
```

- `user_syscall_shadow_main` / `user_syscall_shadow_try` / `ummu_fault_terminal` /
  `exceptions_handler` 的 `atomic_load()` 之前都插同一个 helper；
- asm 入口只负责把用户帧存全，不塞业务。

### 5.3 交付即结算（user）

命中 `TERMINATE` 时：

```
user_deliver_pending(t):
  if (t->pending_signals & SIGNAL_TERMINATE):
      status = t->pending_status;
      do_thread_exit(t, t->uctx->proc, /*frame=*/nullptr, status);   // 不返回
  else:
      return;   // 其余 pending 类型留给未来信号系统
```

`do_thread_exit` 已经做：写退出码 / `clear_child_tid` / `set_zombie` /
`thread_count` 递减 / AS `put_ref` / 切走。**user 不做裸 `set_zombie`。**

---

## 6. L4 结算层 + 抢占 resume 重定向

### 6.1 为什么 `sched()` 提交区不能直接结算 user

`do_thread_exit()` 结尾调 `next_task_with_routine()`（不返回）。而
`sched()` 在 `atomic_load_from(&area->frame)`（`per_processor_scheduler.cpp:583`）
之前的提交区里若调用它，等于在提交帧里递归换栈——和 `kthread_kill_draft.md`
§七 说「`atomic_load_from` 不能当自裁点」是同一个理由。

### 6.2 关键事实：抢占不是交付点

- 时钟抢占 → `set_ready` → 切走。**切走那一刻没机会结算。**
- 恢复走 `sched()` 的 `atomic_load_from` 直接 `iretq` 回用户态，**绕过 victim
  自己内核栈上的 C 返回路径**。
- 所以「被重新加载 / 返回时看位图」在**纯用户自旋线程**身上没有 C 代码可跑。

### 6.3 方案 A（推荐）：resume 重定向到 terminate trampoline

`sched()` 选到 user 候选后、`set_running()` 之前，若 `pending & TERMINATE` 命中：

```
① 不按原 choose iretq 回用户态；
② 把该 task 的恢复向量改到 priv_stack 上的 terminate trampoline
   （照 user_syscall_shadow_entry.asm 的既有模板：choose=priv、
     iret.rsp = priv_stack 顶、cs/ss = 内核段）；
③ trampoline 入参 = (task*, status)，在自己的内核栈上调 do_thread_exit()；
④ do_thread_exit 结算后 next_task_with_routine() 换碟。
```

- 好处：抢占路径也能安全结算，且不在提交帧里递归；
- 代价：多一条 asm trampoline + 在 `sched()` 选任务处多一次 pending 判定；
- 约束：trampoline 只做「进入 `do_thread_exit`」这一件事，不碰提交区字段。

### 6.4 方案 B（简化备选）：只在自己内核栈的点交付

不做重定向，只在 §5.1 前三个 ✅ 点交付。纯自旋用户线程要等它下一次
syscall / fault 才死。`exit_group` 若对自旋兄弟不能及时生效，需要方案 A。

> 本稿推荐 A；B 作为「先让 nanosleep/futex/write 场景跑通」的最小实现。

---

## 7. `exit_group` 的具体语义

### 7.1 广播流程（class 1 SHADOW）

`exit_group` 会分配、会阻塞原语，走 **class 1 SHADOW**（与 `thread_spawn`、
`futex` 一致）。

```
do_exit_group(t, p, frame, status):
  1) 持 threads_lock 做「发起者选举 + 进程码单写」：
       if (!p->group_exit_in_progress):
           p->group_exit_in_progress = true;   // 只允许一个发起者
           p->exit_status            = status; // 进程级码：发起者写（wait 可见）
           p->termination.kind       = exited;
           p->group_exit_locked      = true;   // 见 §7.2
           I_am_initiator = true;
       else:
           I_am_initiator = false;             // 已有人在退全组，我只当 victim
  2) if (I_am_initiator):
       遍历 p->threads（含 leader，排除自己）对每个 sibling：
         send_pending(kind=killed, status=128+TERMINATE_CODE)  // §7.2 / §8
         阻塞者按 §3.2 唤醒
       // 可选（§7.4）：登记 kill_waiter 并等待兄弟死；v1 默认不等
  3) do_thread_exit(t, p, frame, status)        // 自己结算；last 由 group flag 保护
```

要点：

- **进程码只有一个写者**：发起者。其余线程的 `do_thread_exit` 即使成为
  `thread_count==0` 的最后者，也因 `group_exit_locked` 不改进程码（§7.2）。
- **兄弟是 `killed` 不是 `exited`**：它们是被组终止的 victim，各自写自己
  `uctx` 的线程码（`128 + TERMINATE_CODE`），此码**不 wait 可见**（§7.2）。
- **选举解决双发起**：两个线程同时 `exit_group` 时，只有第一个是发起者
  广播 + 可等待；第二个直接当 victim，避免「互设 kill_waiter 互相等」死锁（§7.4）。

### 7.2 退出码：线程码各写各的，进程码发起者单写（已定 2026-12-10）

**两层码，别混：**

| 码 | 写者 | 落点 | wait 可见 |
|---|---|---|---|
| 线程码 | 每个线程自己的 `do_thread_exit` | `t->exit_status` / `t->priv_ctx.rdi` / `t->uctx->xtd_ctx.rdi` | ❌ 仅观测 |
| 进程码 | **发起者**在广播时写一次 | `p->exit_status` / `p->termination` | ✅ |

**现状冲突**：`do_thread_exit` 当前是「最后一个线程用自己的 `status` 写
`p->exit_status`」（`src/user/syscall.cpp:993-998`）；`exit_group` 下最后死的
兄弟会把进程码改掉。

**修正**：发起者广播时先在 `threads_lock` 下钉死进程码并置锁：

```
p->exit_status         = caller_status;
p->termination.kind    = exited;
p->group_exit_locked   = true;      // 新字段；与 termination 分工见下
```

`do_thread_exit` 的 last-writer 分支改为：

```
if (rem == 0) {
    if (!p->group_exit_locked) {   // 普通逐个 exit：仍用最后者
        p->exit_status      = status;
        p->termination.kind = exited;
    }
    p->zombie = true;              // process zombie 唯一宣布点不变
}
```

**`group_exit_locked` 与 `termination` 的分工**：

- `termination` 是**权威原因**（exited / fault / killed），进程级单值；
- `group_exit_locked` 只是一个**布尔闸**，表示「进程码已经被权威终止者钉死，
  后来者不许覆盖」；它不承载原因。
- 二者都由 `threads_lock` 保护；普通 `exit` 路径恒 false。
- **闸的复用（重要）**：`exit_group` 发起者与 **`fault` 处理器**都是权威终止者，
  共用同一把闸。建议把字段从 `group_exit_locked` 更名为 **`termination_locked`**
  （语义 = 进程码已由权威原因钉死），避免为 fault 再开第二个布尔字段；字段名
  待实现时定。谁先权威终止谁锁，之后任何人（含最后退出线程）只置 `p->zombie`。

**兄弟线程的线程码**：`kind=killed`，`status = 128 + TERMINATE_CODE`。
`TERMINATE_CODE = 65`（已定 2026-12-10）。65 在 Linux 信号表中是**空闲号**
（标准 1–31、实时 34–64 均已占满，65 未被使用），因此不会与真信号号混淆；
它只作「组终止」的内部伪信号号，只进各自 `uctx`，不进 `p->exit_status`。

- 语义对齐 `spawn_thread_process_draft.md` §7.2「exit_group 由调用者写入」；
- 单线程 `exit_group == exit` 时行为不变（`rem==0` 但 `group_exit_locked` 已真，
  写入值同发起者 status，无差异）。

### 7.3 与 `exit` 的边界

- 单个 `exit(60)`：只置自己，不改 `p->exit_status`（除非自己是最后一个）；
- `exit_group(231)`：广播 + 组退出码单写点；
- 两者共用 `do_thread_exit` 结算，`do_exit` 仍作兼容包装。

### 7.4 「一个个关停」的原理 + `kill_waiter`（已定 2026-12-10）

**发起者不是同步地逐个杀兄弟。** 它只做两件事：**广播 pending**，然后（可选）
**等待**。真正「关停」是异步的：

```
发起者 A ──send_pending(killed)──▶ B、C、D   （只置位 + 唤醒）
B ──到自己的交付点(§5.1/§6.3)──▶ do_thread_exit ──▶ zombie
C ──到自己的交付点──────────────▶ do_thread_exit ──▶ zombie
D ──(阻塞)被唤醒后到交付点──────▶ do_thread_exit ──▶ zombie
最后一个把 thread_count 减到 0 ──▶ p->zombie（进程码已由 A 钉死）
```

- 顺序**不确定**：谁先到交付点谁先死。这就是「自我执行层」的必然结果——
  不能远程 `set_zombie`（`kthread_kill_draft.md` §四.4）。
- A 无需逐个驱动；它 fan-out 完就可以自己走 `do_thread_exit`。

**`task::kill_waiter`（单等待者）**：给「想等目标死」的 killer 用。

```
// victim 到 zombie（do_thread_exit 内，持 task_lock）：
task* w = t->kill_waiter; t->kill_waiter = nullptr;
// 出锁后唤醒 w；w 被唤醒后重查谓词（目标 zombie？thread_count？）
```

- 唤醒必须在**锁外**（对齐 futex `bq_flush_pending` 两段式），锁序登记
  `Docs/LockDiscipline.md`。
- v1 **单等待者**：一个 task 只能有一个 killer 在上面等；够 `exit_group`（唯一
  发起者）与「kill 后 wait」用。多等待者要等进程表 / `wait4`。

**实施状态（2026-12-10，已落地）：**

- `task::kill_waiter` + `task::waiting_on`（反指）；API 在
  `src/include/Scheduler/kill_waiter.h`，实现 `src/scheduler/kill_waiter.cpp`。
- 等待入口是 kthread 调用号 11 `kthread_wait_task_dead(target)`：
  返回 0 = 登记后阻塞、被死亡唤醒；1 = 目标已 zombie/dead；2 = 已有等待者。
- victim 统一死亡出口 `kill_waiter_on_death(self)`：先持 `self->task_lock`
  取走等待者并清空，**出锁后**再唤醒（两把 `task_lock` 不嵌套）；等待方自己
  死亡时同一函数撤销 `waiting_on`，防止 victim 之后向已释放的 task 发唤醒。
- 唤醒复用 `wake_pending` 两段式：等待者尚未 blocked 时置位，由它即将进入的
  `sched_commit_publish` 补投。
- 验收：`kill_test wait` 场景（睡眠羔羊，先 `request_kill` 再阻塞等待），
  实测 TCG/KVM 均为 KILL_OK。
- `exit_group` 仍默认异步不等（下文理由不变）。

**双发起竞态（必须挡住）**：A、B 同时 `exit_group`，若都登记
`other->kill_waiter = self` 并互等 → 死锁。用 §7.1 的
`group_exit_in_progress` 选举：只有胜出者是发起者、可等待；败者直接当 victim
走 `do_thread_exit`，不登记 waiter。

**v1 默认异步不等**：`exit_group` 广播后发起者直接 `do_thread_exit`，不阻塞。
理由：

1. 进程码已由发起者钉死（§7.2），不依赖「发起者是最后一个」；
2. 避免与 §7.5「不可打断阻塞」边界耦合——若兄弟永远不到交付点，等待的发起者
   会连带整个进程永久挂起（不等则兄弟挂着、进程同样完不成，但发起者不必陪挂）；
3. `exit_group` 是 `[[noreturn]]`，ABI 没有「等等再退」的语义。

等待能力作为 **opt-in** 留给将来（例如测试要确定性顺序、或定向 kill 要
「kill 后 wait」），不进入 v1 的 `exit_group` 默认路径。

### 7.5 不可打断阻塞：只保证「醒来时发现已死」（已定）

v1 **不承诺**能立即杀掉卡在不可打断阻塞（如 `cli` 自旋、不可中断等待）的兄弟。
保证只有一条：**它一旦被唤醒、走到交付点，就发现 `pending` 并自裁**。

- 这是「到点自裁」语义的必然边界，与 `kthread_kill_draft.md` §六.1 一致；
- 后果：这类兄弟会延迟（甚至永远推迟）`thread_count` 归零，从而推迟
  进程 zombie；
- 要做「立即杀」，需在等待队列做取消 / 栈手术 / NMI 注入，**单列一版**，
  本稿不做（设计方 2026-12-10：改动有点大，先不碰）。

### 7.6 致命 fault = 组终止（2026-12-10 设计方提出）

**语义**：多线程进程里一条线程 ring3 致命异常（`#PF/#GP/#UD/#DE/...` 默认
动作），是**进程级事件**——同组所有线程必须一起终止（等价 `exit_group`）。
现状 `src/arch/x86_64/Interrupts/user_fault.cpp` 是**线程级**结算：只退当前
线程、兄弟继续跑；其头注把「任一线程 fault 即整组 fault」标为「属 T2」。
本稿把它提前：fault 处理器就是 terminate 骨架的**第二个权威终止者**（第一个
是 `exit_group` 发起者）。

**实现走「priv_ctx 影子落地 + 共享终止核心」，不在异常上下文里手写广播。**
理由：#PF handler 本身就是 priv_ctx 切换的范式
（`exceptions_handler.cpp:197-207`：存用户帧到 `uctx`、配 `priv_ctx`、
`atomic_load` 落到 `ummu_fault_entry_stub`）；而 `user_syscall_shadow_entry` /
`ummu_fault_entry_stub` 都是**通用函数指针跳板**（`rsi=handler`、`rdi=参数`、
业务 noreturn）。fault 组终止是低频操作，多一次 priv_ctx 落地完全可接受，
换来与 `exit_group` 的高度复用。

```
fault 入口（异常上下文，IF=0，faulting thread 的内核栈）:
  A) 最小捕获：vec/errcode/cr2/rip 存进 per-task fault 记录（#PF 已有 pf_ctx），
     用户 iret 帧存 uctx->xtd_ctx（#PF 已做）
  B) 配 priv_ctx（照 exceptions_handler.cpp:197-207）：
       rdi  = task*（或 &pf_ctx）
       rsi  = &fault_group_terminate_main
       iret.rip = 落地 stub（user_syscall_shadow_entry 或 ummu_fault_entry_stub）
       iret.rsp = priv_stack 顶 - 余量；cs/ss = 内核段；
       rflags   = INIT_DEFAULT_RFLAGS
     choose = priv; atomic_load();          // 不返回
fault_group_terminate_main(task* t)（priv_stack 上，IF=1，noreturn）:
  读 t 的 fault 记录 → 调共享核心：
     do_group_terminate(t, p, status=128+vec, kind=fault, record)
```

`do_group_terminate` 就是 `exit_group` 的核心（§7.1：权威锁进程码 + 快照
`p->threads` + 广播 `send_pending` + 唤醒 + `do_thread_exit`）。exit_group 与
fault 只是两个薄调用者：

- `exit_group`：`kind=exited`，`status=用户 rdi`；
- `fault`：`kind=fault`，`status=128+vec`，带 fault record。

要点与理由：

- **不是调用 `exit_group` 的 syscall 入口**（那会读用户 `rdi`、走 class 分派）；
  而是调用两者共享的内核函数 `do_group_terminate`。syscall 入口与 fault 落地
  都只是它的壳。
- **异常上下文只做最小捕获 + 配 priv_ctx**：不碰锁、不广播、不唤醒；这些全在
  priv_stack 落地后的 `do_group_terminate` 里做，天然复用 exit_group 的锁序与
  交付语义。
- **闸（`termination_locked`）是核心**：在 `do_group_terminate` 内统一处理；
  否则「先 fault、最后正常 exit」会被覆盖成 `exited`。fault 与 exit_group 谁
  先权威谁锁，最后一个只置 `p->zombie`。
- **`clear_child_tid` 自动补齐**：走 `do_thread_exit`，其「先写 0 再 futex wake」
  即生效（现 `settle_user_thread_fault` 漏了这条）。
- **fault 是广播，不是远程 `set_zombie`**：兄弟仍各自在交付点自裁（§5–§6）。
- **preempted 用户态兄弟**：仍需 c4 resume 重定向；它同样可复用这类 priv_ctx
  跳板——把「恢复向量」从「回用户态」改成「落到 `group_terminate_main`」。
- **kthread 不适用**：`task_class==kernel` 的 fault 仍是内核事故，不走本路径。

> 因此 fault 是验证「发送 / 权限 / 交付 / 结算」四层的**第一个真实驱动**：
> 它比 `exit_group` 更容易在测试里触发（一条线程故意解引用空指针即可），
> 且复用同一套 priv_ctx 跳板与 `do_group_terminate` 核心。

---

## 8. `uthread_kill` v1 定义（terminate；本轮不开用户调用号）

**已定 2026-12-10：本轮只攻 `exit_group`，`uthread_kill` 不给用户态开调用号，
只作为内核内部 terminate 骨架存在。** 理由：先让组终止这条主链路跑通，通用
互杀（权限 / 取消语义 / 句柄）留到后面单独一版。

- **v1 = terminate**：victim 直接死，不承诺 cleanup handler / TLS 析构 /
  cancel point / 可捕获。
- 授权：本轮无对外入口，故无授权面；将来见 §4.3（能力句柄 + 同进程）。
- 结算：命中后走 `do_thread_exit`；`termination.kind = killed`
  （`termination_kind_t` 增一档）。
- **`killed` 的 `exit_status` 口径已定：`128 + 信号号`**（设计方 2026-12-10）。
  组终止的兄弟线程用一个内部「组终止伪信号号」`TERMINATE_CODE`（值待定，§7.2）。
- 用户调用号 / 冻结时机：**不排期**，等 `exit_group` 稳定后再议。

---

## 9. 与现有代码的差异清单（落地必改）

| # | 现状 | 本稿要求 |
|---|---|---|
| 1 | `request_kill` 谓词写死 kernel/kernel（`kthread_interfaces.cpp:875-876`） | 拆成核心 `send_pending` + 策略包装；`request_kill` 保留为 kernel 版；`user` 走组 / 能力谓词 |
| 2 | `sched()` 选 user 候选命中后裸 `set_zombie()`（`per_processor_scheduler.cpp:487`） | **对 user 是雷**：漏 `thread_count--` / AS `put_ref`。改为 veto + resume 重定向（§6.3），或只对 kthread 走此路 |
| 3 | `do_thread_exit` 最后者写 `p->exit_status` | 加 `group_exit_locked` 分支（§7.2） |
| 4 | `do_exit_group` 只退调用线程 + NOTICE（`syscall.cpp:1033`） | 广播 + 组退出码单写点（§7） |
| 5 | 用户阻塞入口无 pending 检查 | `nanosleep` / `futex_wait` / ring-full `write` 入队前 + 唤醒后各查一次 |
| 6 | `kill_pending` bool 与未来位图两套 | ✅ 已合并（2026-12-10）：`pending_signals` 位图 + `pending_status/kind`；kernel 用 `SIGNAL_KILL`、user 用 `SIGNAL_TERMINATE` |
| 7 | `atomic_load` 各调用点分散 | 统一收口到 `user_deliver_pending(t)`（§5.2） |
| 8 | 无「等目标死」能力 | 新增 `task::kill_waiter`（单等待者）+ `do_thread_exit` 出锁唤醒（§7.4） |
| 9 | `do_exit_group` 无发起者选举 / 无进程码闸 | 加 `group_exit_in_progress` + `group_exit_locked`（§7.1/§7.2） |

---

## 10. commit 切片（拆改分离）

```
c1 纯重构：kill_pending 并入通用 pending（位图 + status/kind，含 kthread 的
           kill_pending）；request_kill 拆成 send_pending + 策略包装；
           抽出 pending_hit(t)。行为不变。
           ✅ 已落地（2026-12-10）：位图共用、读者改用 has_pending(SIGNAL_KILL)；
           request_kill 保留 kernel/kernel 谓词包装（uthread_kill 本轮不做，
           未把用户 kill 接进 send_pending）。
c2 机制  ：user 阻塞入口（nanosleep / ring-full write，futex 落地后补）加 pending 检查 +
           唤醒；用户回用户态路径接入 user_deliver_pending()。
           ✅ 已落地（nanosleep 唤醒 + hres 节点摘除，2026-12-10）。
c3 功能  ：exit_group（class 1 SHADOW）+ 发起者选举 + 进程码单写 + 广播 + 唤醒
           + kill_waiter opt-in「等目标死」；验收多线程含阻塞兄弟。
c3b 功能 ：fault 路由到组终止（§7.6）：异常上下文只做最小捕获 + 配 priv_ctx，
           落 地后调共享的 do_group_terminate(kind=fault)；复用现有
           user_syscall_shadow_entry / ummu_fault_entry_stub 跳板与 exit_group
           核心；可作为 c3 广播机制的首个端到端验收（一条线程空指针即可触发）。
           ✅ 已落地；ummu kill 出口由 ummu_kill.txt 覆盖（测试专用
           ummu_inject，见 §11 第 15 条）。
c4 功能  ：resume 重定向 trampoline（§6.3），使自旋兄弟也能及时交付。
c5 后续  ：uthread_kill 内核内部 terminate + termination_kind::killed + 128+sig；
           **不开用户调用号**，排在 exit_group 稳定之后。
```

- c1 是纯重构，单独 commit（§7.2 拆改分离）；kthread 的 `kill_pending` 在此
  一并并入 `pending_signals`（已定）。
- c3 的 opt-in 等待路径与广播同批落地（已定）：`kill_waiter` 字段及其使用
  同在 c3 引入，便于一眼看出 opt-in 路径（不进 c1 的纯重构）。
- c5 非 exit_group 主链路的阻塞项。

---

## 11. 验收判据

1. **exit_group 有阻塞兄弟**：线程 A `nanosleep(长)`，线程 B `exit_group` →
   A 被唤醒并退出、B 退出、`process->zombie` 成立；**进程码 = B 的 status**，
   A 的线程码 = `128+TERMINATE_CODE`（各自 `uctx` 可见）。
2. **exit_group 有自旋兄弟**（仅方案 A 必过）：线程 A 纯自旋（无 syscall），
   B `exit_group` → A 在有限时间内被 resume 重定向结算。
3. **单线程 exit_group == exit**：行为与 `exit` 一致（退出码、reap）。
4. **exit 不退全组**：A `exit`，B 继续跑；process 不变 zombie。
5. **权限**：user → kernel 置 pending 被拒；跨进程定向 kill 被拒。
6. **幂等**：对已 zombie 的目标 `send_pending` 是 no-op，不 panic。
7. **无泄漏**：任一交付路径后 `thread_count` 递减正确、AS refcount 归零才析构
   （KVM 双核压测）。
8. **锁序**：`threads_lock` / `task_lock` 无 ABBA；登记 `Docs/LockDiscipline.md`。
9. **双发起不死锁**：A、B 同时 `exit_group` → 一个当发起者、一个当 victim；
   无「互设 kill_waiter 互相等」，进程最终 `zombie`。
10. **进程码不被最后兄弟篡改**：兄弟线程后死也不改 `p->exit_status`（group 闸）。
11. **kill_waiter（随 c3 落地）**：killer 登记后被 victim 死亡唤醒；唤醒在
    锁外；对已死目标登记安全（幂等）。
12. **fault = 组终止**：3 线程进程里一条线程解引用空指针 → 其余线程全部退出；
    进程 `termination.kind=fault`、`exit_status=128+vec`、`zombie`；兄弟线程
    per-thread 码 `128+vec`；`threads total=N zombie=N`（逐线程 dump）。
13. **闸不被覆盖**：线程 A fault、线程 B 随后正常 exit → 进程终止因仍是
    `fault`（`termination_locked` 生效），退出码仍是 `128+vec`。
14. **fault 无泄漏**：fault 组终止后同会话再跑一次，第二跳 `reaped delta=0`。
15. **ummu kill 出口（from_uctx）**：`ummu_kill.txt` 用测试专用
    `ummu_inject <page>` 让指定 VMA 页的补页失败 → `ummu_fault_kill_current`
    → `user_fault_kill_from_uctx` → 组终止；判据是 `vec=14(PF)`、`status=142`、
    `termination.addr` 非 0（注入页）、全组 zombie。注入钩子默认关闭，只由
    该脚本开启/关闭，生产路径不受影响。

---

## 12. 已拍板 / 剩余待定

### 12.1 已拍板（2026-12-10）

| # | 项 | 结论 |
|---|---|---|
| 1 | 抢占交付方案 | **A**（resume 重定向 trampoline） |
| 3 | `uthread_kill` 用户调用号 | **不开**；先攻 `exit_group`，kill 骨架随后 |
| 4 | `killed` 的 `exit_status` | **`128 + 信号号`** |
| 5 | 能力句柄 | **暂不做**；本轮只落 `exit_group`（组资格授权） |
| 5b | `kill_waiter` | 采用：`task::kill_waiter`（单等待者）；`exit_group` v1 默认异步不等，等待为 opt-in（§7.4） |
| 6 | 退出码归属 | 线程码各写各的 `uctx`（`killed=128+TERMINATE_CODE`）；进程码由**发起者**单写（§7.2） |
| 7 | 不可打断阻塞 | **不承诺立即杀**；只保证「醒来后发现已死」；立即杀单列一版（§7.5） |

### 12.2 补充已定（2026-12-10，原「剩余待定」三项已关闭）

| # | 项 | 结论 |
|---|---|---|
| 1 | `TERMINATE_CODE` | **65**（Linux 未占用：标准 1–31、实时 34–64，65 空闲），见 §7.2 |
| 2 | `kill_pending` 合并时点 | **已合并（2026-12-10）**：kthread 的 `kill_pending` 并入 `pending_signals` 的 `SIGNAL_KILL` 位 |
| 3 | `kill_waiter` opt-in 路径 | **随 c3 一起落**：与广播同批，便于一眼看出 opt-in 路径 |

至此本轮 `exit_group` 主体拍板项全部关闭。fault 组终止（§7.6）是新增面，
仍有下列待定：

### 12.3 fault 组终止待定（2026-12-10 新增）

1. **进程终止闸字段名**：把 `group_exit_locked` 泛化为 `termination_locked`
   （exit_group 与 fault 共用），还是各留一个。
2. **兄弟线程 per-thread 码**：`128+vec`（建议，随故障）还是
   `128+TERMINATE_CODE`（随组终止）。
3. **`kind` 口径**：进程 `kind=fault`；兄弟线程无独立 kind 字段，是否需要在
   `task` 上补一个 per-thread 终止原因（当前只有 `exit_status`）。
4. **fault 是否也走 `send_pending` 的「阻塞唤醒」**：应当走（否则睡着的兄弟
   永远不醒）；落地在 priv_stack（IF=1）后的 `do_group_terminate` 内完成，
   不在异常上下文。
5. **复用哪个 priv_ctx 跳板**：`user_syscall_shadow_entry`（`rdi=task*`）还是
   `ummu_fault_entry_stub`（`rdi=&pf_ctx`）；两者仅差第 1 参，后续是否统一成
   一个通用 `kernel_shadow_entry`（`rdi/param`、`rsi=fn`）。
6. **preempted 用户态兄弟的 resume 重定向**是否与 fault 共用同一
   `group_terminate_main` 落地（建议共用，减少一条 trampoline）。
---

*本文件为 draft，拍板前随时可覆盖；历史与决策理由以 git commit 为准。*
