# 每核时钟事件队列（timer_node / deadline_queue）— 设计草案

> 最新版 — 2026-12-06
> **草案**：设计方一句话即可覆盖，不视为契约；升 `_spec.md` 需过编译 + 测试 + 冷却。
> 决策上下文在 git log（一跳一 commit），本文件只写「当前最新结论」。
> 参考实现：`/mnt/huge_data/custom-kernel/linux-vfio/src/linux-7.3.5/`
> （`kernel/time/hrtimer.c`、`include/linux/timerqueue.h`、`include/linux/rbtree.h`、
> `kernel/sched/core.c` 的 `hrtick`、`kernel/time/sleep_timeout.c`）。

---

## 一、结论（当前最新）

1. 睡眠超时 / 时间片截止 / 将来的通用定时器，统一进**每核按 deadline 排序的侵入式红黑树**。
   轮子复用 `Ktemplats::RBTreeIntrusive`（`src/include/lib/Ktemplats.h:896`），**零分配、零释放**。
2. `ktime::heart_beat_alarm` 保持为**纯硬件层**（只认绝对时刻的武装/解除），
   不再由调度器直接调用。武装决策收敛到 `ktime::per_cpu_timer_base`。
3. 节点内嵌在属主里：
   - `task::timer_node sleep_node`（取代今天的 `sleep_queue` 指针节点）
   - `per_processor_scheduler::timer_node slice_node`（时间片，可再生槽位）
   - 通用注册者自备（栈 / 内嵌 / 池），`deadline_queue` 不碰其生命周期
4. **先迎新后辞旧**（设计方 2026-12-06）：本系列先**新增**一条独立的高精度睡眠路径
   （专用调用号，编号待定），老 `kthread_sleep` / `sleep_queue` / `min_wakeup_stamp`
   **原样保留**；等新路径在 KVM/TCG 上验证通过、调用号定下来之后，再单独一笔退役老路径。
   ⇒ 本系列**不出现**「删掉老 sleep 之后没有可用的 sleep」的中间态。
5. 取消 = **按节点摘除**（`erase_node`，不查键）；节点「在不在树里」由哨兵
   `parent == &node`（对齐 Linux `RB_EMPTY_NODE`）唯一判定，不用额外 `cancelled` 位。
6. 第一版时间片 renew = **erase + insert**；原地改键（`hrtimer_can_update_in_place` 的对应物）
   等第一版测试通过后再做（设计方 2026-12-06 决策）。
7. ISR 消费：摘链 → 回调 → **不释放**（节点归属主）；回调期间节点已离开树。

---

## 二、不变量（A/B 每一跳都必须守住）

1. **队列 CPU-local**。只允许属主核的上下文读写队列：本核任务上下文（持 `cli`/自旋锁）
   与本核 ISR（IF=0）天然互斥。跨核只允许写「事实」（如 `task` 状态、
   节点上的懒标记），**不允许碰别的核的队列，更不允许写别的核的 LAPIC timer MSR**。
   （Linux 同款：`hrtimer.c:1209` `remove_hrtimer` 的 `reprogram = base->cpu_base == this_cpu_ptr()`。）
2. **节点生命周期归属主**。`deadline_queue` 不分配、不释放、也不得调用任何分配器；
   `pop` 只摘链。
3. **排序键 `(ddline_us, seq)` 唯一**。`seq` 由 `per_cpu_timer_base` 单调递增发放。
   `insert` 返回 false 只可能是「同一节点重复插入」——按 panic 处理，不做兜底。
4. **`is_queued(node) == (node.parent != &node)`** 是节点在不在树里的唯一权威。
   对不在树中的节点调用 `erase_node` 必须安全返回 false。
5. **回调契约**：O(1)、不睡眠、不分配、不取会被任务跨调度持有的锁、不调
   `resched()/sched()`。返回值 `TOKEN_FLAG_MASK_TOKEN_SCHEDULE` = 请求切换。
6. **一次调度最多武装一次硬件**：`sched()` 中间只记账，出口统一 `arm_if_needed()`。
   （对齐 `kernel/sched/core.c:970 hrtick_start` 的 `HRTICK_SCHED_START` 延迟。）
7. **武装参数**（对齐 Linux，全部写死在 `per_cpu_timer_base` 里）：
   - 下限 **10 µs**（`hrtick_start`：`max_t(s64, delay, 10000LL)`，防 timer DoS）
   - 重编程死区 **5 µs**（`hrtick_needs_rearm`：`abs(...) > 5000`）
   - ISR 内重试 **3 次**后判 `hang_detected`，武装推迟 `min(100 ms, max_hang_time)`
     （`hrtimer_interrupt` / `hrtimer_rearm`）
   - 队列空 → `cancel_clock()`，不用 `0` 冒充「立即」（写 0 = 解除武装）
8. **`per_processor_scheduler::sched()` 全程 IF=0**（设计方 2026-12-06 决策）：
   函数**第一条**指令 `cli`（在 `WRAITH_TRACE` 之前），函数内不再 `sti`；真正的
   `iretq` 出口用**新任务帧里的 RFLAGS** 恢复 IF。由此定时器 ISR 不可能落在
   `sched()` 内部，`resched()` 的调度门不会在「已选完 `to_run`」之后吞掉抢占请求，
   因此**不需要**每核 `g_cpu_need_resched` 标志。代价与三条前提见 §十.2。
9. **时间片无条件武装**：每次 `sched()` 出口都把 20 ms 截止线写进时间片槽位，
   **包括 `to_run == idle`**（设计方 2026-12-06 决策）。即：保留教科书式周期兜底 tick，
   宁可每 20 ms 被叫醒一次去做哄抢式调度，也不要任何「可能永久没人来叫」的状态。
   由此 **不做** `idle` 特判、也 **不做** `runnable_count() <= 1` 特判。
   收益与代价见 §十.3。

---

## 三、数据结构

### 3.1 `RBIntrusiveNode` 增哨兵（A 笔）

```cpp
struct RBIntrusiveNode {
    RBIntrusiveNode* left;
    RBIntrusiveNode* right;
    RBIntrusiveNode* parent;   // parent == this ⇒ 不在任何树中
    bool             is_red;
};
```

- `insert` 照旧覆盖三个指针；`erase_node` 摘链后 `node.parent = &node`；
- `clear()` 改为 O(n) 遍历把每个节点打哨兵（今天只置 `root_ = nullptr`，
  会让 `is_queued` 说谎）；
- `check()` 增验：所有可达节点 `parent != &node`、`leftmost_ == subtree_min(root_)`。

### 3.2 `timer_node`（B 笔，放 `src/include/ktime.h`）

```cpp
struct timer_node {
    Ktemplats::RBIntrusiveNode rb;   // 32 B
    uint64_t ddline_us;              // 排序主键（绝对 µs；0 只用于「未武装」的槽位）
    uint64_t seq;                    // 排序次键（同 ddline 的 FIFO）
    uint64_t (*func)(void*);         // 到点动作；nullptr = 占位（时间片槽位未武装）
    void*    ctx;                    // token
    uint8_t  kind;                   // wake_task / timeslice / generic
    timer_node* next_due;            // 仅「已离树、尚未归还属主」期间有效（ISR 快照链）
};
```

`ctx` 是显式版 `container_of`：内嵌节点时填属主指针，通用注册时填用户 token。

### 3.3 `deadline_queue`（B 笔，放 `ktime.h`）

```cpp
class deadline_queue : private Ktemplats::RBTreeIntrusive<timer_node, timer_hooks, timer_cmp> {
public:
    using base_t::empty;
    using base_t::size;
    bool insert(timer_node& n);        // false = 重复插入（同一节点）
    bool erase_node(timer_node& n);    // false = 本来就不在树里
    timer_node* earliest();            // first()，A2 之后 O(1)
};
```

`timer_hooks` / `timer_cmp` 照 `rfs_fr_size_hooks`（`rfs_alloc_core.h:289`）写；
`timer_cmp` 必须定义在 `.cpp`（模板非类型参数要求外部链接）。

### 3.4 `per_cpu_timer_base`（C 笔，放 `ktime.h`）

```cpp
struct per_cpu_timer_base {
    deadline_queue  q;
    timer_node*     slice;        // 时间片槽位（不参与 q 的 kind 判断时可为 nullptr）
    uint64_t        armed_us;     // 软件镜像（TSC-deadline MSR 架构上不可回读）
    uint64_t        seq_next;
    // 以下为 hang 检测
    uint32_t        nr_retries;
    uint32_t        max_hang_us;
};

per_cpu_timer_base& timer_base();          // 按 fast_get_processor_id() 取本核
```

**分层**：`ktime` 不认识调度器。`wake_task` 的回调函数指针由调度侧在 insert 时填进节点
（函数本体住在 `scheduler/*.cpp`），`ktime` 只负责 `n->func(n->ctx)`。
因此 `per_cpu_timer_base` 用 `ktime.cpp` 内的静态数组按 CPU 号索引，
不挂到 `per_processor_scheduler` 上、也不新增 GS 槽。

### 3.5 拷贝纪律（必须写进 `task.h`）

`task_pool::spawn()` 把 `task` 拷贝进树节点、`get_by_tid()` 在栈上构造 ——
`timer_node.rb` 的三个指针**不能跟着拷贝**。拷贝/构造后一律 `RB_CLEAR_NODE`。
（与 `task::affinity` 的「裸字段被复制成两份语义」是同一条纪律，见 `task.h:58`。）

---

## 四、A 笔接口（容器改造，行为不变）

| 项 | 签名 | 说明 |
|---|---|---|
| 哨兵 | `void RB_CLEAR_NODE(Node&)` / `bool RB_EMPTY_NODE(const Node&)` | 对齐 Linux `rbtree.h:27` |
| 按节点删除 | `bool erase_node(Node&)` **public** | 不查键；未入树返 false |
| 查询 | `bool is_queued(const Node&) const` | 哨兵判定 |
| 最小缓存 | `Node* leftmost_` 私有 | `first()` O(1)；insert/erase/clear 维护 |
| 自检 | `check()` 增验哨兵 + 缓存 | 只在调试/单测调 |

宿主单测（`src/tests/rbtree_intrusive_test.cpp`）新增用例：

1. 重复 `erase_node` → 第二次返回 false，树不坏；
2. 对「从未插入」的节点 `erase_node` → false；
3. `clear()` 后所有节点 `is_queued == false`；
4. 等键（cmp 返回 0）插入仍 false（键唯一契约不动）；
5. 百万级混沌里随机混入 `erase_node`，末态 `check()`。

判据：`rbtree_intrusive_test` 全绿；`scripts/build_image.sh` 零错误（头文件改动可能触发
部分 TU 重编）。

---

## 五、B 笔接口（队列落地；**不动老 sleep**）

> 「先迎新后辞旧」：本笔只**新增**节点与队列，以及一条新的高精度睡眠入口。
> 老 `sleep_queue` / `min_wakeup_stamp` / `kthread_sleep` 一行不动，
> 退役落在 **B2 笔**（新入口验证通过、调用号定稿之后）。

### 5.1 新增（不改老路径）

| 位置 | 改动 |
|---|---|
| `src/include/ktime.h` | 新增 `timer_node` / `deadline_queue` / `per_cpu_timer_base` 声明 |
| `src/include/Scheduler/task.h` | 新增 `ktime::timer_node timer_node;`（**新增字段**，不动 `min_wakeup_stamp`） |
| `scheduler/*.cpp` | 新增 `sched_timer_wake_task()`（节点回调本体） |
| `scheduler_types.h` | 新增调用号枚举（**编号待设计方定**），对应新的高精度 sleep |

### 5.2 B2 笔（辞旧）——等新入口验证通过后再做

| 位置 | 现状 | 改动 |
|---|---|---|
| `src/include/Scheduler/task.h:63` | `miusecond_time_stamp_t min_wakeup_stamp` | 删除（键已在 `timer_node.ddline_us`） |
| `src/include/Scheduler/per_processor_scheduler.h:23-34` | `class sleep_queue_t : list_doubly<task*>` + `sleep_queue` | 整体删除；由 `ktime::timer_base()` 取代 |
| `src/scheduler/per_processor_scheduler.cpp:35-88` | `sleep_queue_t::insert`（分配节点、按戳插序） | 删除 |
| `src/scheduler/per_processor_scheduler.cpp:135-230` | `sleep_tasks_wake` 扫 `front()->min_wakeup_stamp` | 改扫 `q.earliest()->ddline_us` |
| `src/scheduler/kthread_interfaces.cpp:393` | `min_wakeup_stamp = now + ctx->rdi` | 改走新调用号 + `timer_node.ddline_us` |
| `Docs/SparrowOS_user_call/user_syscall_v1_draft.md`（已删除） | 曾提到 `min_wakeup_stamp` | 不追溯（源文档已删除） |
| `Docs/Debug/WRAITH/*`、`Docs/Debug/sched_handoff_stack_race_static_review.md:354` | 历史现场记录 | **不改**（§7.8：历史文档不追溯） |

### 5.3 插入路径（任务上下文，持 `sched_lock`）

```cpp
auto& base = ktime::timer_base();
ktime::timer_node& n = sleeper_task->timer_node;
n.ddline_us = ktime::get_microsecond_stamp() + offset;
n.seq       = base.next_seq();
n.kind      = ktime::node_kind::wake_task;
n.func      = &sched_timer_wake_task;   // 本体在 scheduler/*.cpp
n.ctx       = sleeper_task;
if (!base.q.insert(n)) panic(/* 同一节点重复插入 */);
base.arm_if_needed();                   // B 笔只做「记录 + 判更早」，C 笔才真打硬件
```

新路径不经过 `sleep_queue_t::insert`，所以那个「分配失败被忽略 = 任务永久挂起」
的既有隐患（`kthread_interfaces.cpp:400`）在新路径上直接不存在；老路径要等
B2 退役时一并消失。

---

## 六、C 笔：ISR 点火流程

```cpp
uint64_t ktime::timer_isr(void* ctx)          // 注册到 local_tok.func
{
    per_cpu_timer_base& b = timer_base();
    const uint64_t now = get_microsecond_stamp();

    // ① 快照摘链：全部到期节点先离开树（回调期间树一致；回调可自由 insert）
    timer_node* due = nullptr;
    while (timer_node* n = b.q.earliest()) {
        if (n->ddline_us > now) break;
        b.q.erase_node(*n);
        n->next_due = due;
        due = n;
    }
    b.armed_us = 0;

    // ② 回调（节点已不在树里）
    bool need_resched = false;
    for (timer_node* n = due; n; ) {
        timer_node* nx = n->next_due;
        if (n->kind == node_kind::timeslice) need_resched = true;
        else if (n->func && (n->func(n->ctx) & TOKEN_FLAG_MASK_TOKEN_SCHEDULE))
            need_resched = true;
        n = nx;                            // 不释放：节点归属主
    }

    // ③ 重新武装 + 重试/hang 兜底
    const uint64_t now2 = get_microsecond_stamp();
    uint64_t next = b.next_deadline();     // min(slice->ddline_us, earliest->ddline_us)
    if (next == 0)                        { b.cancel(); return need_resched ? SCHED : 0; }
    if (next < now2 + 10) next = now2 + 10;              // 下限
    b.arm_if_needed(next, now2);                         // 5 µs 死区
    return need_resched ? TOKEN_FLAG_MASK_TOKEN_SCHEDULE : 0;
}
```

- 重试语义由 `sched()`/`next_task_with_routine()` 在返回 `SCHED` 时的下一次调度承接；
  真正的 `hang_detected`（重试 3 次仍被越过）在 C 笔里以 `nr_retries` 计数实现，
  表现是武装推迟 `min(100 ms, max_hang_us)`。
- 返回 0 时不触发 `resched()`，避免空回调也白跑一遍调度。

---

## 七、D 笔：`sched()` 不再直接写硬件

`src/scheduler/per_processor_scheduler.cpp:577`：

```cpp
- ktime::heart_beat_alarm::set_clock_by_offset(20000);
+ pending_slice_ddl = ktime::get_microsecond_stamp() + DEFALUT_TIMER_SPAN_MIUS; // 出口统一武装
```

出口位置（**修正**：仍在今天 `:577` 处，即 `if (area->need_publish)` **之前**）：

```cpp
// 不能放到 need_publish 分支之后：那个分支里的 sched_commit_and_iret() 是 [[noreturn]]，
// 真正会换任务的路径永远走不到分支后面的代码 ⇒ renew 会被整个跳过。
renew_timeslice(ktime::get_microsecond_stamp() + DEFALUT_TIMER_SPAN_MIUS);  // 无条件，含 idle（§二.9）
ktime::timer_base().arm_if_needed();                                        // 5 µs 死区
```

第二版在同一位置改为原地改键（不再 erase + insert）。`renew_timeslice` 的语义
= 「把槽位设成这个绝对时刻」（覆盖写），槽位的 erase/insert 是实现细节。


`renew_timeslice` 的第一版实现 = 若 `slice` 在树里先 `erase_node`，再 `insert`；
`ddline_us == 0` 表示置为未武装。**原地改键留到第二版**（唯一会用到它的就是这里）。

---

## 八、提交计划（已全部落地）

| 笔 | 内容 | 落地 |
|---|---|---|
| **A** | `RBIntrusiveNode` 哨兵 + public `erase_node` + `is_queued` + `leftmost_` 缓存 + `check()` 扩充 + 单测 | `1764cbc` |
| **B1** | `ktime.h`：`timer_node` / `deadline_queue` / `per_cpu_timer_base`（纯数据结构，不接运行时） | `4492ae2` |
| **C+D** | 武装策略（10 µs / 5 µs / 3 次重试 / 100 ms 退避）+ `timer_tick` 点火 + `sched()` 出口续期 + 入口全程 IF=0 | `f1214f0` |
| **1** | 调用号 10 `sleep_hres` + `task::timer_node` + 到点唤醒回调 + kshell 时延探针 | `ba44b88` |
| **E** | 通用定时事件 `timer_register` / `timer_cancel_sync`（跨核取消走 returnable IPI）+ `timer_selftest` | `1083e9a` |
| **F** | `key_fits_in_place` 判据 + 时间片续期改走原地改键（不再每次 erase+insert） | `954b7e3` |
| **B2** | 辞旧：1 号 `sleep` / `sleep_queue` / `sleep_tasks_wake` / `min_wakeup_stamp` 全部删除，44 处调用点迁到 `kthread_sleep_hres` | `49f3804` |

### 实测（同一台机器，KVM / TCG，`timer_probe` 脚本）

| 场景 | KVM | TCG |
|---|---|---|
| 1 ms 睡眠 avg 超时（老 1 号，B2 前） | 16 977 µs | 16 105 µs |
| 1 ms 睡眠 avg 超时（10 号） | **11 µs**（max 21） | 134 µs（max 494） |
| 5 ms 睡眠 avg 超时（10 号） | 18 µs（max 33） | 191 µs（max 236） |
| `timer_selftest` | PASS | PASS |

「老 1 号」的 17 ms 不是抖动，是时间片兜底的粒度：它只在调度点被扫到。

## 九、已定 / 未决

已定（设计方 2026-12-06）：

1. `timer_node::kind` 只保留 `wake_task` / `timeslice` / `generic` 三个。
2. `per_cpu_timer_base` 与 `global_schedulers` 同命运：per-CPU **精确 FPA::alloc**，
   定义在 `ktime.cpp`，经 `ktime::timer_base()` 取本核实例。不挂
   `per_processor_scheduler`，不新增 GS 槽。
3. `renew_timeslice` 在 `sched()` 的 **`need_publish` 分叉之后**执行；
   第二版在同一位置改为原地改键（不再 erase + insert）。
4. 时间片到期与 `resched()` 调度门的竞态 → 见 §十。
5. **`sched()` 入口 `cli`、全程 IF=0**（设计方 2026-12-06）：消除 §十.2 的请求丢失，
   省掉每核 `g_cpu_need_resched` 标志。
6. **时间片无条件 20 ms 武装，含 idle**（设计方 2026-12-06）：保留周期兜底 tick 与
   哄抢式调度；不做 idle / 单任务特判。收益与代价见 §十.3。

仍未决：

1. §十.3「可选的收敛手段」：第一版原样保留（推荐）还是要先加上计数再观察。
2. `renew_timeslice` 的最终落点确认为 `:577` 处（`need_publish` 之前）——
   `need_publish` 之后那条路因 `sched_commit_and_iret()` 不返回而覆盖不到。

---

## 十、时间片到期 × `resched()` 调度门：三个必须处理的后果

### 10.1 前提：`sched()` 内部原本存在 IF=1 窗口

- `next_task_with_routine()`（`per_processor_scheduler.cpp:695`）先置
  `g_cpu_in_sched[cpu]=1`（:701），再 `sleep_tasks_wake()`（:708）→ `sched()`（:711）。
- `spinlock_interrupt_about_guard`（`util/lock.h:46` / `lock.cpp:61`）只在自身作用域内
  `cli`（构造关、析构按**进入时的真实 IF** 恢复）；**guard 与 guard 之间 IF=1**。
  例如 `try_take` 的 guard 退出后、`to_run->task_lock` 的 guard 进入前。
- ⇒ 改之前，定时器 ISR 可以在「本核已在调度中」的任意 IF=1 窗口打进来。

### 10.2 推演 A：请求被调度门吃掉 → 由 `sched()` 入口 `cli` 消除

改之前的危险时间线（CPU0 上任务 A 在跑，slice 截止 T）：

| 时刻 | 事件 | `g_cpu_in_sched[0]` |
|---|---|---|
| T0 | A 运行，slice 已武装 | 0 |
| T1 | A 进 `sched()`，`try_take` 的 guard 已退出（IF=1），尚未选完 | 1 |
| T2 | T 到 → 中断门 `cli` → `timer_isr` | 1 |
| T3 | 弹出 slice 节点；`need_resched`（**局部变量**）= true；重新武装 | 1 |
| T4 | demux（`x86_vecs_deliver_mgr.cpp:552`）：`write_eoi()` → `if (res & SCHED) resched(frame)` | 1 |
| T5 | `resched()` 见门（`kthread_interfaces.cpp:233`）→ `R2 resched-skip` → return | 1 |
| T6 | ISR 栈帧销毁，`need_resched` 随之消失 | 1 |
| T7 | A 的 `sched()` 继续：切到 B；出口续 slice 到 now+20ms | 0 → B |

危险点：**真丢的是同一 ISR 里被唤醒的任务 W 的即时性**——W 已进 `ready_queue`，但
`sched()` 在 T1 已选好 `to_run`，T7 又把 slice 续到 20 ms 后 ⇒ W 最多被推迟 20 ms。

**`sched()` 入口 `cli` 之后**，`timer_isr` 只能在整条 `sched()` 之前或之后进入：

- **之前**：`sched()` 尚未选 `to_run` ⇒ 被唤醒的 W 一定被本次 `sched()` 看到，零延迟；
- **之后**：`sched()` 已 `iretq` 到新任务、`g_cpu_in_sched[cpu]` 已清 ⇒ `resched()` 正常执行。

⇒ 每核 `g_cpu_need_resched` 标志**不需要**，整套「门不消费 / 出口带上限消费」的接口作废。

**仍剩一段 IF=1 窗口**：`next_task_with_routine()` 置门（:701）→ `sleep_tasks_wake()`
（:708）→ `sched()` 入口 `cli`。ISR 落在这里时 `resched()` 会被门挡住，但此时
`to_run` 尚未选出 ⇒ 无损失。顺手加注释说明即可，不需要额外机制。

**三条前提（缺一不可）**：

1. `cli` 必须是 `sched()` 的**第一条**指令，在 `WRAITH_TRACE` 之前；
2. `sched()` 内的 `spinlock_interrupt_about_guard` 必须支持「进入时已 IF=0」——
   已确认：`lock.cpp:61` 保存真实 IF，`restore_interrupts` 在 flag=false 时执行 `cli`，
   不会误开中断；
3. `sched()` 的所有 `iretq` 出口（`sched_commit_and_iret` / 就地落地路径）都靠
   **新任务帧里的 RFLAGS** 恢复 IF，函数内不得有 `sti`。

**代价（写进纪律，不能装作没有）**：

- 最大关中断时长从「单个 guard 作用域」变成「整条 `sched()`」，其中包含
  `insert_ready_task` → `ready_queue.push_back` → `allocate_node` 的分配（分配器全程
  关中断已是既有事实，这里只是把 guard 之间的空隙也关上），以及跨核 `try_take(other)`
  的自旋——每次只持一把 `sched_lock`，**不引入新锁序/死锁**，但可能等到对方
  `sched()` 跑完；
- `WRAITH_TRACE` / `kout` 串口写现在全程 IF=0，慢速串口会直接拉长关中断时间 ⇒
  热路径不许新增打印，日志只留异常路径。

### 10.3 推演 B：idle 兜底 tick —— **已接受为设计选择**（不是缺陷）

设计方 2026-12-06 决策：**idle 也照常武装 20 ms**，用它当兜底。

```
T0  ready 空 → sched() 选出 idle → 出口 renew(slice)=now+20ms → 武装
T1  idle: hlt
T2  +20ms：timer_isr → 弹 slice → need_resched=true → resched → sched → 还是 idle → renew → 武装
T3  → 回到 T1，永久循环（这是期望行为）
```

### 它真正买到的东西（鲁棒性）

- **丢唤醒兜底**：任何被 `resched()` 门吃掉、被 `wake_pending` 交接窗口漏掉、或目标核
  没收到 IPI 的唤醒，都会在 ≤20 ms 内被本核的兜底 tick 重新扫一遍 ready 队列捞回来。
  （`bq_system.cpp:119-123` 的 `send_resched_ipi` 是主路径，这个 tick 是它的保险。）
- **调度器持续自证**：`resched → next_task_with_routine → sleep_tasks_wake → sched`
  这条 WRAITH 反复爆过的链，从此每核每 20 ms 必跑一次。带病状态会更早暴露，
  而不是「安静地挂着直到某个用例触发」。

### 代价（按「更关心快不快」的口径）

1. **每核 50 次/秒的全核 ready 扫描**。`sched()` 的选人逻辑是
   `try_take(this)` → 失败则 `for i in 0..cpu_count: try_take(other)`，
   每一次 `try_take(other)` 都要拿**对方核的 `sched_lock`**。
   于是 idle 兜底 tick 在 L 核上的代价是 `L × (L-1) × 50` 次锁获取/秒，
   且现在已经全程 IF=0。8 核 ≈ 2800/s（无所谓），64 核 ≈ 20 万/s（会明显抢 cache line）。
2. 每次兜底 tick 都走一遍完整 `sched()`（含 `insert_ready_task` 可能的节点分配），
   在 idle 且无任务时这些工作全是纯开销。
3. 时钟中断路径每核 50 次/秒，**热路径不许加 `WRAITH_TRACE` / `kout`**
   （`interrupt_log_ring` 取锁 + 串口写都在 IF=0 下）。

### 可选的收敛手段（不改变「兜底 tick」语义，只削成本）

| 手段 | 说明 |
|---|---|
| idle tick 只扫本核 | `try_take(this)` 失败就直接回 idle，不做跨核哄抢。跨核唤醒本来就该由 IPI 负责，tick 只是保险 —— 但这就放弃了「哄抢」 |
| 跨核哄抢降频 | 兜底 tick 仍 20 ms 一次，但跨核扫描每 N 次（如每 5 次 = 100 ms）做一次 |
| 原样保留 | 先按最鲁棒的来，等 KVM/真机上量到实际开销再收敛 |

**建议**：第一版原样保留（符合设计方意图），但在 `dts_gantt` / 计数里记录
「兜底 tick 次数」与「跨核扫描命中次数」——有数据之后再决定要不要降频。
（原 §二.9 的「idle 不武装 / 单任务不武装」两条特判**作废**。）

### 10.4 推演 C：ISR 已弹走 slice、`sched()` 出口又 erase —— **这是常态路径**

`sched()` 入口 `cli` 并没有消除它，反而让它变成必然：

```
T0  定时器到点 → ISR（在 sched() 之外）弹出 slice 节点 → need_resched → resched
T1  resched → next_task_with_routine → sched()
T2  sched() 选出 to_run，出口 renew_timeslice
T3  renew 第一步 erase_node(slice) —— 该节点在 T0 已被 ISR 弹走，此刻不在树里
```

- 没有 `is_queued` 哨兵：`erase_node` 会对不在树里的节点做 `transplant` ⇒ **毁树**。
- 有哨兵（A 笔）：`erase_node` 返回 false ⇒ 直接走 insert，安全。

另一支：slice 未到期（被 IO 抢占 / 主动让出）时节点仍在树里，erase 正常。
**两种情况必须在同一个 API 下都正确**——这就是 `erase_node` 返回 bool 的理由。

⇒ A 笔哨兵是「每一条时间片到期路径」的必要条件，不是只为某个窄竞态窗口。

### 10.5 由此确立的契约（已并入 §二 第 8、9 条）

1. `sched()` 入口 `cli`、全程 IF=0、出口靠新任务 RFLAGS 恢复 IF（不再需要每核
   `need_resched` 标志）。
2. 时间片**无条件**每 20 ms 武装一次（含 idle），作为丢唤醒与「没人来叫」的兜底；
   不做 idle / 单任务特判。
3. 「对不在树里的节点 erase」必须安全：ISR 弹走的 slice 与 `sched()` 出口的 renew
   会先后作用于同一个节点，且这是常态。
