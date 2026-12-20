# futex 0.1 设计草案（WAIT / WAKE，复用侵入式等待队列）

> 草案 — 2026-12-10
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，随时可被设计方一句话覆盖。
> 决策上下文在 git log；本文件只写「当前结论 + 后续能力代」。
>
> 关联：
> - `Docs/SparrowOS_user_call/direct_syscall_abi_draft.md`（class 契约）
> - `Docs/SparrowOS_user_call/spawn_thread_process_draft.md`（T1 线程 / `clear_child_tid` join）
> - `Docs/SparrowOS_user_call/user_terminate_signal_draft.md`（阻塞中击杀）
> - `Docs/LockDiscipline.md`（锁序总表，**落地时必须同步**）
> - `src/include/Scheduler/wait_queue.h`（`task_wait_queue`，本稿复用的侵入式器官）
> - `src/include/Scheduler/kthread_abi.h`（7/8/9 号谓词版）
> - `src/include/ktime.h`（每核 deadline 红黑树，超时复用）
>
> **实现更新（2026-12-21）**：当前实现按 wrapper 契约，`futex_wait` 快路径 wrapper 把负 errno 写 `frame->rax` 返回；慢路径在 `task_lock` 内先 `frame->rax = 0` 再 `kthread_common_save(frame)` 保存整帧，不再保存后补写；超时 ISR 在 ready 前写 `uctx->xtd_ctx.rax = -ETIMEDOUT`；正常 wake 沿用 `0`；`bq_flush_pending` 的 `priv_ctx.rax=1` 只服务 `choose==priv` 内核续体，不写 class 2 uctx。正文旧章节保留为历史记录。

---

## 0. 范围与已拍板的结论

**做（0.1）：**

- `futex_wait` / `futex_wake` 两个**私有 nr** 调用；
- 等待者复用**已有的侵入式等待队列器官**（`task_wait_queue` / `task::wait_node` /
  `ListIntrusive`），**不新增节点类型、不分配任何节点**；
- 超时复用每核 `ktime` deadline 红黑树（与 nanosleep 同一个 `timer_node`）；
- 线程共享 `AddressSpace` 时天然共享 futex 等待表（T1 join 用）。

**本稿已按设计方拍板定死：**

| 项 | 决定 |
|---|---|
| `futex_wait` 参数 1 | `expected`（期望值，用于「锁内比较 + 入队」防丢唤醒） |
| `futex_wait` 参数 2 | `wake_off`（**偏移微秒**，相对当前时刻；`0` = 无限阻塞） |
| `futex_wait` class | **class 2**（设计方断言：逻辑 = nanosleep + block_if_equal） |
| `futex_wake` class | **class 1 SHADOW**（需要同步 cancel 定时器，必须 IF=1） |
| futex 字宽 | **64 位**、8 字节对齐（SparrowOS 原生，非 Linux 32 位字） |
| `futex_wake` 的 `n` | u64 的“最多 n 个”；`~0ull` = 全部 |
| 私有 nr | `futex_wait = 0x1002`、`futex_wake = 0x1003` |
| 桶数 | **256**（占满了再说，不再提前调） |
| 键/状态位置 | `task` 本体（不放 `task_sched_links`） |
| 等待者容器 | 复用 `task_wait_queue`，不另造侵入式节点 |

**不做（后续能力代）：**

- `FUTEX_REQUEUE` / `CMP_REQUEUE`；
- PI（优先级继承）系列；
- bitset 系列（`*_BITSET`）；
- `FUTEX_SHARED` 跨进程键（将来键从「AS + uaddr」换成「物理页 + 页内偏移」）；
- Linux 原生 `futex(202)` 的六参数形状（本代先上 SparrowOS 私有形状，兼容层后做）。

---

## 1. 调用形状

### 1.1 `futex_wait` — class 2（BLOCK）

```c
// nr = 0x1002（私有段，已定）
// rax = enc(class 2, 0x1002)
// rdi = uaddr     (u64；SparrowOS 惯例 u64 地址，不是 Linux 的 u32*)
// rsi = expected  (u64；期望值，锁内与 *uaddr 比较；**64 位字**)
// rdx = wake_off  (u64；偏移微秒；0 = 无限阻塞)
// 返回：0 = 被唤醒 / -EAGAIN = 谓词不符未睡 / -EFAULT = 用户页不可读 /
//       -ETIMEDOUT = 超时 / -EINVAL = 对齐/参数非法（含 wake_off 溢出）
long futex_wait(uint64_t uaddr, uint64_t expected, uint64_t wake_off);
```

- **futex 字宽 = 64 位**：`*uaddr` 按 `uint64_t` 做单次对齐 8 字节读，`uaddr`
  必须 **8 字节对齐**，否则 `-EINVAL`。这是 SparrowOS 原生形状，不是 Linux 的
  32 位字；将来做 Linux 兼容层时由 shim 自己适配（拆成 32 位语义）。
- `wake_off` 是**相对微秒**，内核内部换算为绝对 µs：
  `deadline = ktime::get_microsecond_stamp() + wake_off`（`wake_off == 0` 不武装）。
- **溢出校验**：`now + wake_off` 超过 u64 可表示范围（或 `wake_off` 超出内核
  支持的等待上限）时判为不支持，返回 `-EINVAL`，**不静默降级**成无限等待或立即超时。
- class 2 的理由（设计方定）：`futex_wait` 不做任何「等别的内核线程」的等待，
  它是「自己入一条队列 + 自己按时醒来」的直接调度器操作，与 nanosleep 同型；
  入队后的唤醒由对端完成，**不在唤醒后恢复内核续体**（见 §3.2 的硬约束）。

### 1.2 `futex_wake` — class 1（SHADOW）

```c
// nr = 0x1003（私有段，已定）
// rax = enc(class 1, 0x1003)
// rdi = uaddr  (u64)
// rsi = n      (u64；最多唤醒 n 个同键等待者；~0ull = 全部)
// 返回：实际唤醒数
long futex_wake(uint64_t uaddr, uint64_t n);
```

- 归 class 1 的唯一硬理由：唤醒侧要 `ktime::timer_cancel_sync()` 同步取消 victim
  的 deadline 节点，而该函数跨核 IPI / 等回调结束，要求 **IF=1 任务上下文**。
  class 0 的「纯内存操作」假设不成立，**放弃 class 0**。
- `futex_wake` 不修改用户字；用户态自己用原子写改值。
- `n == 0` 唤醒 0 个；**`n == ~0ull` = 唤醒全部同键等待者**（不做 `INT_MAX`
  截断，`n` 就是 u64 的“最多 n 个”）。

### 1.3 私有 nr 段

`direct_syscall_abi_draft.md` §6 / 宪法 §9：私有调用进 `> 0x1000`（`nr <= 0x1000`
属 Linux 兼容区）。既有私有规划含 `0x1020`（thread_spawn）/ `0x1021`（process_spawn）；
本稿取 **`0x1002` / `0x1003`（已定）**。

---

## 2. 复用的侵入式器官

### 2.1 器官本体（已存在于仓库）

等待队列已经改成侵入式了，futex **直接拿这套**，不再新建节点类型：

- `src/include/Scheduler/wait_queue.h`：`struct task_wait_queue { task_wait_list_t inner; spinlock_cpp_t lock; };`
- `src/include/Scheduler/task.h`：`task_sched_links` 里内嵌两个独立节点
  `ready_node` / `wait_node`，互斥不复用；
- `src/include/lib/Ktemplats.h:276-355`：`ListIntrusiveNode { prev, next, linked }`
  与 `ListIntrusive<T, Hooks>`，`push_back/erase/pop_front` 全部零分配；
- `src/include/Scheduler/bq_system.h`：`bq_pop_head_n` / `bq_flush_pending` 两段式。

约束（沿用现有纪律）：**一个 task 同一时刻最多挂在一条等待队列上**
（`task::on_blockers_queue_bit` 的隐含契约）。futex 一个线程一次只等一个地址，
天然满足。

### 2.2 桶 = `task_wait_queue` + 每 task 的键/状态

```cpp
struct futex_bucket {
    task_wait_queue q;      // 复用：侵入式等待链 + 自旋锁
};

// 表挂在 AddressSpace 上（线程共享 AS ⇒ 天然共享；等待者持 AS ref ⇒ 表不会先死）
constexpr uint32_t FUTEX_BUCKETS = 256;   // 2 的幂
struct AddressSpace { /* ... */ futex_bucket futex_table[FUTEX_BUCKETS]; };
```

`task_wait_queue` 的链只认 `task`，节点本身不带地址键。futex 桶是哈希桶，
一个桶里可能有多把不同的 futex 字，所以**键与状态存 `task` 本体**（已定，不放
`task_sched_links`；只在排队期间有效）：

```cpp
// task 本体（public 字段，事后分析可按 offsetof 读；与 task_sched_links 分开）
AddressSpace* futex_as     = nullptr;   // 键的一半
uint64_t      futex_uaddr  = 0;         // 键的另一半
uint64_t      futex_expect = 0;         // 入队时的 expected（诊断用）
futex_bucket* futex_home   = nullptr;   // 非空 ⇔ 在 futex 桶里；killer 靠它找桶
uint8_t       futex_claim  = 0;         // 0=none 1=queued 2=claimed_wake 3=claimed_timeout
```

- `futex_home` 是「在不在 futex 队列」的权威判据，**不要**用 `wait_node.linked` 判，
  因为 `wait_node` 也被睡眠锁复用（`on_blockers_queue_bit` 同理）。
- 精确匹配靠 `futex_as + futex_uaddr`：旧 `locked_list<task*>` 方案无法区分同桶
  不同地址，只能接受伪唤醒；复用侵入式器官后可以在桶内精确筛选，做成**精确唤醒**。
- 键 = `(AddressSpace*, uaddr)`，**不能只用 uaddr**：0.1 已多进程、每进程独立 AS，
  同一 VA 在不同进程里是不同 futex 字，裸 uaddr 哈希会跨进程误唤醒。
- 哈希：`(((uaddr >> 2) ^ (uintptr_t)as) & (FUTEX_BUCKETS - 1))`。
  桶数 256 已拍板；占满再说。

### 2.3 拷贝纪律

`task_pool::commit()` 把 `task` 拷贝进 RBTree、`get_by_tid()` 在栈上构造
（`src/scheduler/task_pool.cpp:20-56`）⇒ `wait_node.linked` 与 `futex_*` 会跟着
memcpy。现有拷贝源都是默认构造、未入链的临时量，所以当前语义正确；若将来出现
「已入链状态被拷贝」，必须对副本清 `wait_node.linked` 与 `futex_home`
（与 `task::timer_node` 的拷贝纪律同款，见 `task.h:24-27`）。

---

## 3. 等待 / 唤醒 / 超时协议

### 3.1 `futex_wait`（class 2 直接路径）

```
futex_wait(uaddr, expected, wake_off):
  1) 锁外 fault-in / 页表校验：确保 uaddr 可读（失败 → -EFAULT）
  2) as = 当前 task 的 AddressSpace（uctx->as）；bucket = hash(as, uaddr)
  3) 取 bucket.q.lock（irq-save）
  4) 锁内做一次「不睡眠」的用户字读
       读失败（munmap 竞态）→ 放锁，返回 -EFAULT
       值 != expected      → 放锁，返回 -EAGAIN
  5) 值符合：填 futex_{as,uaddr,expect,home,claim=queued}
            q.inner.push_back(*t)         // 零分配
            set_blocked
     // 第 4、5 步同一临界区，防丢唤醒
  6) wake_off != 0：武装 timer_node（deadline = now + wake_off）
     // 定时器插入必须与入桶同处 bucket.q.lock 临界区（可在 task_lock 之后）：
     // 否则 futex_wake 可能先摘走节点、再 cancel 一个尚未插入的 timer，
     // 等 waiter 随后插入就永远没人再来摘。arm_if_needed 可放在两个锁释放之后。
  7) 把返回帧的 rax 写成 0（写到 uctx 的用户帧，不是 priv_ctx）
  8) 放锁 → 切走（不回内核续体，见 §3.2）
```

**丢唤醒论证**（`expected` 与 `*uaddr` 在桶锁内比较）：

- 用户态改字发生在第 4 步之前 ⇒ 第 4 步读到新值 → `-EAGAIN`，不睡；
- 改字发生在第 4 步之后 ⇒ `futex_wake` 必须取同一把 `bucket.q.lock`，而等待者
  已在第 5 步入桶，因此一定能被认领。

两者之间没有窗口。

### 3.2 class 2 的硬约束（不踩 TSS.rsp0 的老坑）

class 2 在 int-227 直通栈（每核 TSS.rsp0）上跑、IF=0。`futex_wait` 挂进等待队列后
**不能指望回到自己这片内核栈**——同一个核随后会复用它。因此：

- 入队、比较、`set_blocked` 之后，**必须走 nanosleep 同款的「保存用户帧 + 切走」**，
  即 `user_task_sleep_hres` 那条路径的变体（帧进 `uctx`，`choose = u_ctx`）；
- **不得 `sti`、不得在直通栈上做可抢占工作**（2026-12-10 TCG 间歇 panic 的根因就是
  在 int-227 栈上开中断被抢占，`kthread_common_save` 因 rsp 不在 priv_stack 而 OOR）；
- 唤醒后**不恢复内核续体**：节点摘链、返回值写入都由唤醒方/超时回调完成，
  任务直接由调度器从 `uctx` iret 回用户态；
- 因此返回值必须写到 `t->uctx->xtd_ctx.rax`。`bq_flush_pending` 的**调度部分可以复用**
  （set_ready + 跨核入就绪队列 + deferred wake），但它只写 `priv_ctx.rax = 1`，
  对 class 2 的 `u_ctx` 返回帧无效；正确做法是**在调用 flush 之前**把
  `uctx->xtd_ctx.rax` 写成 0（正常唤醒）或 `-ETIMEDOUT`（超时），再让
  `bq_flush_pending` 只负责搬运。

> 这条也意味着：`direct_syscall_abi_draft.md` §4.3「class 2 不得使用等待队列」
> 的文字需要随本稿一起改写为「class 2 可以拥有**自己的**等待队列，但不得在唤醒后
> 恢复内核续体；凡需要恢复内核续体的排队等待仍归 class 1」。见 §8。

### 3.3 `futex_wake`（class 1，单认领）

```
futex_wake(uaddr, n):
  1) as = 当前进程 AS；bucket = hash(as, uaddr)
  2) 取 bucket.q.lock；桶空 → 放锁，返回 0
  3) 沿 inner 从头遍历，只认领精确匹配 (as,uaddr) 且 claim==queued 的节点：
       claim = claimed_wake
       futex_home = nullptr
       q.inner.erase(*t)          // 侵入式 O(1) 摘链
       放进栈上 clamp
     // clamp 容量是 64（blocked_tasks_clamps_t）。n==~0ull 时按批处理：
     // 每批认领至多 64 个，出锁 flush 完再回去认领下一批，直到桶里没有匹配项。
     // 不要把 ~0ull 直接塞给 bq_pop_head_n（形参是 uint32_t，会截断）。
  4) 放锁
  5) 对 clamp 里每个 victim：
       ktime::timer_cancel_sync(&victim->timer_node)   // 必须在桶锁外
       set_ready + 跨核入就绪队列（blocked → ready）
  6) 返回实际认领数
```

- **单认领状态机**：`claim` 从 `queued` 只会被一方改成 `claimed_wake`
  或 `claimed_timeout`（都在 `bucket.q.lock` 内）。谁先改谁负责唤醒，另一方看到
  非 `queued` 就跳过。这样 `timer_cancel_sync` 返回 `already_fired` 也不会造成
  「超时回调已跑但因为节点已被摘而没唤醒、唤醒侧又以为它已醒」的双不管。
- `timer_cancel_sync` **必须在桶锁释放之后**调用：它跨核 IPI 并等待属主核执行，
  持桶锁调用会与属主核时钟 ISR 抢同一把锁 → 互等。
- 锁内只做「匹配 + 改 claim + 摘链」；唤醒的重活在锁外做（`bq_system.h` 的两段式）。

### 3.4 超时回调（ISR）

```
timer 到期（本核时钟 ISR，IF=0）:
  1) t = ctx
  2) 取 t->futex_home 对应桶的 lock
  3) 若 t->futex_claim != queued → 放锁，返回（已被 wake/kill 认领）
  4) claim = claimed_timeout；futex_home = nullptr；inner.erase(*t)
  5) 放锁
  6) uctx->xtd_ctx.rax = -ETIMEDOUT；set_ready；请求切换
```

- ISR 需要拿桶锁，锁序仍为 `bucket.q.lock > task_lock > sched_lock`；
  回调内不取 `timer_cancel_sync`、不睡眠、不分配。
- `futex_home == nullptr` 表示已被别的路径认领，直接返回。

### 3.5 用户字读取宽度与对齐（已定：64 位）

- futex 字宽 = **64 位**：`uaddr` 必须 **8 字节对齐**，桶锁内用单次对齐 8 字节
  load（`uint64_t`），与 `expected` 按 u64 全宽比较，不做零扩展/截断。
- 对齐不满足 → `-EINVAL`。
- 这是 SparrowOS 原生形状；Linux 的 32 位字由未来兼容层 shim 适配，内核不为兼容
  提前改宽度。
- 用户页读取走「不睡眠读」（页表校验 + GPR load），失败 `-EFAULT`，不 panic、
  不在桶锁内触发缺页。读取前第 1 步已做 fault-in。

---

## 4. 与 task / 击杀 / 退出的接法

### 4.1 task 字段

`futex_*` 与 `task_sched_links::wait_node` 合起来描述「当前在等哪个 futex」。
`wait_node` 本身不新增，key/state 是新增的几字节（§2.2）。

### 4.2 击杀 / 组终止（必须同批做）

现有 `src/user/group_terminate.cpp:54-97` 的 `wake_hres_sleeper` 只处理
`timer_node`，注释明确「futex 尚未实现，不做」。上 futex 后必须补对称路径：

- `send_pending` 发现目标 `blocked` 且 `futex_home != nullptr`：
  1. 拿 `futex_home->q.lock`，确认 `claim == queued`，改成 `claimed_kill`，
     摘链、清 `futex_home`；已被 wake/timeout 认领则跳过；
  2. 放桶锁后 `timer_cancel_sync`（任务上下文，IF=1）；
  3. 走与 `wake_hres_sleeper` 相同的两段式：`sched_owner_cpu >= 0` 时只置
     `wake_pending`；否则 `set_ready` + 入就绪队列 + 跨核 IPI；
  4. 落地后由 `pending_signals` 重定向自裁。
- 否则「一处犯错全部击杀」会留下挂在桶里的等待者，并拖住 AS ref。
- `send_pending` 当前是在 `task_lock` 释放后进 `wake_hres_sleeper`；futex 路径同样
  **不得持 task_lock 调 `timer_cancel_sync`**，且桶锁与 task_lock 的取用顺序按 §5。

### 4.3 `clear_child_tid` join

- 线程退出：先写 0，再 `futex_wake(clear_child_tid, 1)`（顺序反了即丢唤醒）；
- joiner：`futex_wait(clear_child_tid, 旧值, 0)`；
- `clear_child_tid` 的地址校验仍在 spawn 时做（非 0 必须在用户区）。

---

## 5. 锁序与临界区

```
futex_bucket.q.lock  >  task_lock  >  sched_lock
```

- 桶锁是叶锁；锁内只做：用户字读、claim 状态迁移、`ListIntrusive` 摘/插。
  **不睡眠、不 fault、不做 I/O、不调 `timer_cancel_sync`**。
- 唤醒侧两段式：锁内认领 + 摘链，出锁后再 cancel timer / 状态迁移 / 入就绪队列。
- 时钟 ISR 回调取桶锁 → 不取 `timer_cancel_sync`；唤醒侧先放桶锁再 cancel，
  因此不会形成环。
- 桶锁与既有 `task_wait_queue::lock` 同层同语义；落地时必须同步
  `Docs/LockDiscipline.md`（新增锁实体 + 锁序 + 登记表），否则视为未完成
  （宪法 §3.3）。

---

## 6. 与既有原语的关系 / 编号

- **不修改** 7/8/9 号 `block_if_equal*`：它们服务 `write`、四个驱动、三种睡眠锁，
  签名与调用上下文都不一样。
- futex 复用它们的**等待队列器官**（`task_wait_queue` / `wait_node` / `ListIntrusive`），
  但走 class 2 的「入队即切走、不恢复内核续体」路径，因此不是调用 7 号 trap。
- 本代**不需要新增 kthread trap**。若将来内核线程要复用 futex，再追加编号——
  注意 `src/include/Scheduler/scheduler_types.h:207-209` 的 **11 号已被
  `wait_task_dead` 占用**，下一个空闲是 **12 号**；旧稿「`block_if_equal_u32 = 11`」
  已过期，不得沿用。
- 超时复用 `ktime::timer_register` / `timer_cancel_sync`，不新增第二套定时器。

---

## 7. 验收

1. 两个线程：A `futex_wait`，B `futex_wake` → A 返回 0。
2. 值已变：B 先改字再 wake，A `wait` 返回 `-EAGAIN`（不睡）。
3. 多等待者：3 个线程等同地址，`wake(1)` 只醒 1 个，`wake(~0ull)` 醒其余。
4. 同桶不同地址：精确匹配，互不误伤。
5. `clear_child_tid` join：线程退出 → joiner 被唤醒。
6. 超时：`wake_off` 到点返回 `-ETIMEDOUT`，节点已离桶。
7. 超时 vs 唤醒并发：单认领，不发生双重 set_ready，也不两不管。
8. 击杀：阻塞在 futex 的线程被组终止 → 节点离链、AS ref 正常释放。
9. `munmap` 竞态：等待期间 unmap 该页，`wait` 返回 `-EFAULT`，不 panic。
10. 对齐非法 → `-EINVAL`；锁序：KVM 双核压测无 ABBA / 自死锁。
11. class 2 回归：`futex_wait` 触发的纳秒级睡眠/唤醒不踩 TSS.rsp0 OOR。
12. 既有回归：`nanosleep` / `write` / 睡眠锁 / ready_queue 不受影响。

---

## 8. 拍板记录与后续

### 8.1 本代已拍板

1. **futex 字宽 = 64 位**，`uaddr` 8 字节对齐，`expected` 按 u64 全宽比较。
2. **私有 nr = `0x1002` / `0x1003`**。
3. **class 2 边界改写**：`direct_syscall_abi_draft.md` §4.3 同批改为
   「class 2 可拥有自己的等待队列，但唤醒后不恢复内核续体；凡需要恢复内核续体的
   排队等待仍归 class 1」。
4. **`wake_off` 溢出**：内部校验发现超范围 → 不支持，返回 `-EINVAL`，
   不降级成无限/立即超时。
5. **`futex_wake` 的 `n`**：u64 的“最多 n 个”；**`n == ~0ull` = 全部**。
6. **键/状态存 `task` 本体**，不放 `task_sched_links`。

### 8.2 后续能力代（不提前设计）

- **跨进程 `FUTEX_SHARED` 的键**（物理页 + 页内偏移）及其与 VFS 页缓存的交界。
  属于已知边界条件，但本代不做，等真出现跨进程共享 futex 需求再单开草案；
  现在不为它预留字段或分支。
- `FUTEX_REQUEUE` / `CMP_REQUEUE`、PI、bitset 系列，同属后续能力代。
