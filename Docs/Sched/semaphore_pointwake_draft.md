# 信号量 / 点唤醒 —— BQ 之上的同步基元设计草案

> 状态：**draft（未实现，仅供后续展开）**
> 起点：2026-09-21 晚。由「操作系统教科书」启发，讨论「BQ system 之上除 `block_if_equal` 外，经典信号量是否值得搞」。
> 结论一句话：**值得搞，但目标不是「加一个 semaphore 类」，而是补齐 BQ 缺的「点唤醒 + 原子判取」，让广播条件队列升级为能支撑睡眠锁的基元底座。**
> 相关：`Docs/Sched/block_queue_spec.md`、`Docs/Sched/block_queue归一化.md`

---

## 一、动机

用户在学操作系统课，联想到：现有 BQ（block queue）system 之上只有 `block_if_equal` 一种阻塞原语，是否值得补上经典信号量（P/V）。

判断：**这不是教科书练习，而是主线级改进** —— 它顺带能收掉 NVMe 现在存在的「广播 + 重判」惊群（NVMe 是**伪唤醒**；i8042 的广播**不是**，见附录 E）。

---

## 二、现状剖析（决定信号量是否"白搞"）

现有 BQ 本质是 **广播条件队列（broadcast condition queue）**，不是睡眠锁：

- **等待侧**：`block_if_equal(qid, &checker, token)` —— 在 `qlock` 下测值，`*checker==token` 则睡，否则返回。
  等价于**穷人的 futex**：`FUTEX_WAIT` 语义（值==期望则睡）。
- **唤醒侧**：生产者改完状态 → `pop_all(&clamp)` + `bq_flush_pending(clamp, false)` —— **广播整条队列**。
- **`block_queue::pop_head()` 存在但全仓零调用**（死代码）→ 现网根本没有「只唤醒一个」的原语在使用。

### 两个洞（正是经典信号量要补的）

1. **唤醒粒度**：信号量 / mutex / condvar 要的是 **点唤醒**（V 只叫醒一个等待者）。现在只有 broadcast。
2. **原子「判-取」**：P 的语义是「`count>0` 则取走一个，否则睡」，**"判"与"取"必须原子**。
   `block_if_equal` 只能「测值不合则睡」，**不能原子地消耗一个许可** → 两个并发 P 双双看到 `count==1`、双双减 → 下溢。

### 惊群实证（现网症状）

NVMe `cq_interrupt_handler` 用 `pop_all()` 广播唤醒整条 CQ 等待队列，不区分 cid：

> 多笔在飞时，一笔完成会**伪唤醒**其余等待者；旧写法醒来不重判，直接读 `block_tokens[cid]` 当成功返回 → 被迫写 `do{…}while(!(res&2) && …)` 重判循环。
> —— 见 `src/arch/x86_64/core_hardwares/NVMe/NVMe_interrupts.cpp:77` 附近注释

> ⚠️ 更正（22:56）：i8042 **不属于**此列。它是**发布-广播-订阅（pub-sub）**模型，广播**刻意且正确**（见附录 E）。NVMe 的广播是「缺点名能力」的补救 → 伪唤醒；i8042 的广播是「一→多通知」的本体 → 必须全醒。两者语义相反，别混。

> 一句话锚点：**BQ 已经是 futex 底座了，缺的只是 `FUTEX_WAKE(n=1)`。**

---

## 三、建模路线

### 路线 A —— handoff（交接）模型  ← **推荐**

`sem = { int count; bq_id_t waiters; }`

- `P()`：持锁，`count>0` → `count--`，返回；否则入队 + 阻塞。
- `V()`：持锁，等待队列非空 → `pop_head` 一个、flush 唤醒它（**直接交接一个 permit**）；否则 `count++`。

每个被唤醒者**保证拿到 permit** → 天然无重判、无惊群。心智模型与已有 `task handoff / wake_pending`（F4 跨核延迟唤醒）一致，落地顺。

### 路线 B —— futex 式 CAS 重试

把 `block_if_equal` 泛化为带原子操作、或留给用户态 CAS 循环。更通用，但要碰用户态 futex 复杂度。**先不做。**

### 备选写法 —— 扩展单原语

若坚持从 `block_if_equal` 扩展，加 `block_if_eq_and_sub(qid, &count, 0)`：
`qlock` 下「等于 0 则睡，否则原子减一」。等于把「测值」升格为「测值 + 动作」，也干净、贴合现有风格。与路线 A 等价。

---

## 四、必须先直面的语义坑（否则埋正确性 bug）

1. **`block_if_equal` 自带 5s 超时**：`min_wakeup_stamp = now + 5000000`，`bq_timeout_sweeper` 5s 扫一次。
   经典信号量无超时 → **P 必须显式处理 `res&2`（超时伪唤醒）并继续 loop**，绝不能把超时当「拿到 permit」。
   （NVMe 调用点已踩过此坑，用 `do-while` 重判规避。）
2. **用户态可达性**：经典信号量还要能 ring3 用。`block_if_equal` 走软中断（int 226），需确认 ring3 可调、且 `checker` 指向用户地址可写 —— 现在跑的全是内核指针。
   **第一版明确标注「内核专用」**，别顺手做成通用 IPC。
3. **事件类型**：`task::event_type_t` 已有 `wait_mutex` 未被使用。sem 的等待正好标它，复用 `accumulates_time_bank` 做统计 / 排障。

---

## 五、成本 / 收益

**成本：小。** 三样核心 + 自测：

1. `bq_system` 加 `bq_wake_one(qid)`（`pop_head` 路径**必须复用 F4-safe 的 flush**，不能裸 `set_ready` + `insert_ready_task`）。
2. 一个原子「判-取」原语（路线 A 的临界区，或 `block_if_eq_and_sub`）。
3. sem 薄层（P/V）。
4. 并发自测。

百行量级。

**收益：**

- 干掉 NVMe CQ 的「广播 + 重判」，换成点唤醒（**可量化**）。i8042 **不动**（其广播是对的）。
- 以后 mutex / condvar / 生产者-消费者共用同一底座。
- **逼清一笔技术债**：`complete_commands_bank` 里把 `cmd_spcify` 64bit 复用当 `block_token`（MEMORY 记为「败笔设计」）。信号量需要干净的 state/token 模型，正好对齐、解耦。

**风险（明确禁止的姿势）：** 没有真实消费者，先把 condvar + RWlock + Barrier 全家桶铺开。
→ **只做 semaphore，签一个真实消费者。**

---

## 六、建议落地顺序

1. `bq_system` 加 `bq_wake_one(qid)`（复用现成 clamp/flush，F4-safe）。
2. 加 sem + P/V（走 handoff 模型）。
3. 先在 `tests/host/multithread_test.cpp`（已有 ring buffer 测试床）跑并发自测。
4. 拿 **NVMe CQ 等待**做第一个真实消费者 —— 惊群最明显、超时语义现成，改完直接看 `do-while` 重判消失。
5. （可选）把 i8042 的 pub-sub 从「手搓 3~4 份」抽成可复用的 **event_channel**（publish(seq) + 订阅），语义不变——纯 DRY，非信号量。

---

## 七、代码坐标（便于下次直接接上）

| 项 | 位置 |
|---|---|
| BQ 头 | `src/include/Scheduler/bq_system.h` |
| BQ 实现 | `src/scheduler/bq_system.cpp` |
| `block_queue::pop_head`（死代码） | `src/scheduler/bq_system.cpp:158` |
| `pop_all` / `bq_flush_pending` | `src/scheduler/bq_system.cpp:188` / `:206` |
| 超时扫描 `bq_timeout_sweeper` | `src/scheduler/bq_system.cpp`（5s 轮） |
| `block_if_equal_cppenter` | `src/scheduler/kthread_interfaces.cpp:408` |
| `wakeup_thread` | `src/scheduler/kthread_interfaces.cpp:342` |
| ABI 声明 | `src/include/Scheduler/kthread_abi.h` |
| F4 跨核延迟唤醒 | `task::wake_pending` / `per_processor_scheduler::sched` |
| 惊群实证（NVMe） | `src/arch/x86_64/core_hardwares/NVMe/NVMe_interrupts.cpp:77` |
| 测试床 | `tests/host/multithread_test.cpp`（ring buffer） |

---

## 八、待定决策（下次开做前先拍）

- [ ] 模型：**handoff（A）** vs 原子判-取原语 vs futex-CAS
- [ ] 唤醒 API 形态：`bq_wake_one(qid)` 是否要 `wake_n`
- [ ] sem 是否暴露超时版 `P_timeout`，还是对上层透明重试
- [ ] 是否只做内核专用（ring3 可达性留 TODO）
- [ ] 第一个真实消费者选 NVMe 还是先纯自测

---

## 附录 A — NVMe 完成路径专题（2026-09-21 追问）

### A.1 结论：这是 per-slot 完成量，不是 per-CQ 计数信号量

`cmd_submit_and_process` 是 P/V 形状，但**粒度是「每命令槽（cid）一颗二值信号量/完成量」**，不是「每 CQ 一颗计数信号量」。计数信号量回答「**有几笔**完成」，不回答「**是谁**的完成」；同步等待者要的是后者。
**计数信号量只在全异步模型里成立**（blk-mq 那套：没人等具体某笔，一个处理流 `P(sem)` 捞 CQ 环、按 cid 回调）。

### A.2 「哪个命令」由硬件回答，不是 block_token

```cpp
uint16_t cmd_id = entry.fields.cmd_id;   // CQE DW3[15:0]，硬件回填 submit 时给的 cid
sqs[sq_id].complete_commands_bank[cmd_id] = entry;
sqs[sq_id].block_tokens[cmd_id] = 0;     // 谓词翻面
```

- 「哪个命令」= **`entry.fields.cmd_id`**（SQ 内 cid 唯一，提交时 `sq_ring[cid].fiedls.cid = cid`）。**自识别**。
- `block_tokens[]` **不是**「哪个」的来源，它只是 `block_if_equal` 需要的一块「可轮询内存」当谓词 → 用「按 cid 索引的谓词数组 + 广播」**模拟** per-cid 完成量。
- 剥开两个职责：① 「是不是我的完成了」（谓词，重判循环）——**是对的**（条件变量语义）；② 「该叫醒谁」——用 `pop_all` **广播**——**罪魁（惊群）**。**重判不是 bug，广播才是。**

### A.3 资源账（为什么不能 per-cid 一颗 bq）

- SQ 深 256 / CQ 深 1024；bq **已经是每 CQ 一颗**（`cqs[qid].block_queue_id = bq_alloc(...)`，1:1）。→ 便宜的方向是**更少/更轻的 bq**。
- 若 per-cid 一颗 bq：256 × 每核一条 SQ × 16 核 ≈ **几千颗 bq**，每颗带 spinlock + rb 节点 + 队列对象。红黑树只省查找、不省创建。→ **否决。**
- 计数信号量资源形状：**空闲 = 一个 int**；只有真有人 P 阻塞才挂等待链。→ **每 CQ 一颗即可**，不是每 entry 一颗。

### A.4 三形态对照

| 形态 | bq 资源 | 点唤醒 | 重判 | 「哪笔」 | 代价 |
|---|---|---|---|---|---|
| 现状：1 bq/CQ + 广播 | 1/CQ ✅ | ❌ | ✅ 必需 | 靠 token | 惊群 |
| 同步 + per-cid 完成量 | N ❌ | ✅ | 免 | 槽内自明 | 资源多 |
| 异步 + 1 计数 sem/CQ | 1/CQ，空闲=int ✅ | 不需要 | 不需要 | 环里 cid 解复用 | 改提交/等待调用结构 |

**约束提醒**：`wakeup_thread` 对 `on_blockers_queue_bit==true`（正躺在 bq 里）的任务直接失败（`TASK_ON_BLOCK_QUEUE`）→ 「点名唤醒 bq 内某任务」要么给 `block_queue` 加「摘指定任务 + flush」，要么走异步让根本没人躺在 bq 里。**后者更干净。**

### A.5 「当初设计得懒」= 给两条路都留了接口（正面评价）

现有结构已有异步需要的一切：
- `complete_commands_bank[cid]` = **异步解复用的 demux 表**（按 cid 落 payload）；
- 每 CQ 共享 `wait_queue` = **完成等待点**；
- cid 连续分配（`cid = sq.tail_idx; tail_idx++`）= **批量区间天然可登记**。

唯一「低配」处**只有**：唤醒用 `pop_all` 广播 + 重判。换掉这一处，其余零件原样复用。**没有把等待模型焊死在「一命令一等待」上——好架构，不是债。**

---

## 附录 B — 批量提交 / 融合中断 / 批量原语（2026-09-21 追问）

### B.1 V 对的是「完成数」，不是「中断数」

```cpp
// IRQ 扫完 CQ 环，数出 M 笔完成：
sem_up_n(cq.sem, M);      // count += M，单次原子加
```

- 融合只省中断条数（开销），**不省许可数**。每笔完成必须给出一张许可。
- **一拍 V(1) 才是 bug**：M>1 时丢 M-1 张许可 → 等待者永远 P 不到 N，卡死。

### B.2 正数无害：不变式

```
有等待者  ⟹  count == 0      // 两者互斥
```

- count>0 = 「没人等，货先到」= **缓冲**。生产者（中断）跑在消费者前 ⇒ 正数正常。
- 真正要防的只有 **V 多 P 少（许可泄漏）** → count 无界增长 = 丢了完成。

### B.3 fungible 陷阱 + 分层解

N 笔批量提交时，全局计数 sem 不认得「我的这批」：n 笔要全等完就 **P(N)**（或 N×P，一次 P 只代表「至少一笔到」）。

| 需求 | 用什么 |
|---|---|
| 异步「有活儿来了」 | 全局计数 sem（每 CQ 一颗），`V(M)` / `P`，fungible |
| 「我**这批** N 笔全好」 | **per-batch 完成计数**（栈上对象，注册在那批的 **连续 cid 区间**上；IRQ 每完成一笔减一，归零唤醒）|

SQ 是 tail 连续分配 → 一批 = 一段连续 cid 区间 → 无需 per-cid 对象，只要「区间 + 一个计数」。

### B.4 「批量原语」的真相（Linux 参考）

- **Linux `struct semaphore` 严格只有 ±1**（`down/up`，无 `down(n)`）；`sema_init(sem, n)` 只是初始值可为 n。
  - `down`：`if (count>0) count--; else __down`；`up`：`if (list_empty(wait)) count++; else __up`（handoff）。**锁内原子判-取，n=1 特例。**
- **批量在更低层**：
  - `atomic_t`：`atomic_add(n)/atomic_sub(n)/atomic_sub_and_test(n)/atomic_add_return(n)` —— 任意 n；
  - 条件等待 `wait_event(wq, atomic_read(&c) >= n)` + `atomic_sub(n)` —— Linux 里 **P(N) 的惯用写法（条件 + 原子）**；
  - 唤醒批量：`wake_up` / `wake_up_nr(wq, n)` / `wake_up_all`。
- **`struct completion`** = 计数器 + 等待队列；`complete()` = V(1)+醒一个，`complete_all()` = V(大数)+广播（= `pop_all`）；配套 `wait_for_completion{,_timeout}`。

### B.5 落到本内核

`block_if_equal` 是**等值谓词**（`block_while(addr == token)`），不是不等式：

- **`V(M)`**：锁内 `count += M`，再按许可唤醒至多 M 个（`__up` handoff 的多许可版）。可做。
- **`P(N)`**：要 `block_while(count < N)` → 等值原语表达不了 `<`。两条路：
  1. 新增 `block_if_less(qid, &count, N)`；
  2. 把 `block_if_eq_and_sub` 推广成 **`block_if_ge_and_sub(qid, &count, N)`**（qlock 内 `count>=N` 则 `count-=N` 返回，否则入队阻塞）。**推荐，更贴 Linux 形状。**

---

## 附录 C — 「先不做信号量」时的最小擦屁股清单（2026-09-21，静态读码，非复现）

保留现状（1 bq/CQ + 广播 + 重判）完全可行。以下是读码时看到的、与内部纪律不一致的地方，建议顺手清：

1. **[正确性] `block_if_equal_cppenter` qid 未命中分支是空的**：`if(q==nullptr){/*rax里面放错误码*/}` 之后**无条件 `waite_queue=*q;`** → 无效 qid 直接空指针解引用。需补错误码 + 返回/panic 分支。（`src/scheduler/kthread_interfaces.cpp:408` 附近）
2. **[纪律] `cq_interrupt_handler` 持 `wait_queue.qlock` 期间调 `bq_flush_pending`**：跨核 `set_ready`/`insert_ready_task` + 取 `sched_lock` 都在 qlock 内，与 clamp 纪律（锁内只 pop、锁外 flush）自相矛盾；锁外那次 flush 与锁内最后一次还可能重复。应改为：锁内只 pop 进 clamp，出锁后统一 flush。（`src/arch/x86_64/core_hardwares/NVMe/NVMe_interrupts.cpp` IRQ 尾部）
3. **[哨兵冲突] `bq_alloc` 失败返回 0**，而 `next_will_alloc_qid` 从 0 起 → 0 既是首个合法 id 又是失败哨兵。要么从 1 起分配，要么统一用 `BQ_ID_INVALID`。（`src/scheduler/bq_system.cpp:77`）
4. **[假设固化] 谓词/载荷写入依赖 x86 TSO store-store 有序**（IRQ 先写 `complete_commands_bank` 再翻 `block_tokens`）——已有代码注释，建议提到文档级（影响跨 arch 可移植）。
5. **[魔法值] `block_if_equal` 的 5s 超时**（`now+5000000`）与 `res&2` 契约应集中定义 + 文档化，免得每个调用点各写一份重判。

---

## 附录 D — 候选：以「内核互斥锁（mutex）」作为第一消费者（2026-09-21，待定）

倾向：**mutex 比 NVMe 更适合当 `bq_wake_one` 的第一个真实消费者。**

- 教科书 `sem(1)` ≡ 互斥锁；但真内核需 **`mutex` = 二值 + owner + handoff**，不能拿裸 `sem(1)` 凑：无 owner ⇒ 无所有权校验 / 无优先级继承 / 无死锁检测。Linux 将 `struct mutex` 与 `struct semaphore` 分家即此因。
- 形状：`kmutex { bq_id_t q; task* owner; }`。`lock`：空闲→占有 / 自有→递归处理(或 panic) / 否则入队阻塞；`unlock`：有等待者→pop 一个、`owner=它`、唤醒（**handoff，防插队**）/ 否则置空。
- 关系：**`sem` = 计数无 owner 的一般情形；`mutex` = count=1 有 owner 的特例**，共用同一 bq + `bq_wake_one`。
- 成本在纪律不在代码：IRQ 上下文禁用（中断只能用 spinlock）；新增锁类/锁序（现为 `bq_lock > task_lock > sched_lock`）；优先级反转先挂账。
- 选锁：IRQ/极短临界区 → `spinlock_interrupt_about_*`；线程态/临界区可能阻塞 → `kmutex`；线程↔IRQ 共享 → 只能 spinlock。
- 顺序建议改为：**先 mutex（验证点唤醒）→ 再计数 sem 喂 NVMe 异步**。
- 相关：`task::event_type_t::wait_mutex` 已存在未用，正好作 mutex 的阻塞事件。

---

## 附录 E — i8042 不是惊群：pub-sub 广播是正解（2026-09-21 更正）

**结论：i8042 不适合信号量；它现在的广播是刻意且正确的。**

- 模型：单生产者（IRQ）→ 环形缓冲 + 单调 `publish_seq` → N 个订阅者各自持游标 → **广播唤醒**。
  - 发布：`publish_event()` 写环 → `publish_seq += 1`(release) → `block_token = old_seq+1` → `pop_all()` + `bq_flush_pending()`（广播该 topic 全体订阅者）。
  - 等待：`i8042_*_wait_event(last_seq)` → `block_if_equal(qid, &block_token, last_seq)`（block while token==我上次见过的 seq）。
  - 自取：`i8042_read_event_by_seq(seq, &ev)` 按 seq 从环里读自己的视图。
- 这是标准的**条件变量 / 事件通道**：*唤醒 → 重判谓词 → 自取 → 再阻塞*。**广播是本体，不是 bug。**
- **为什么信号量在这里是错的**：信号量「一张许可一个消费者」，若把广播换成 `wake_one`，每次发布只醒**一个**订阅者 → 其余订阅者饿死/滞后。i8042 是**一→多通知**，必须全醒。
  - 唯一例外：订阅者**只为一个**且需独占消费 → 那才轮到 sem/mutex；i8042 不是。
- **补充：广播+seq 甚至比计数信号量更省**：慢订阅者只读一次「最新 seq」就把多次发布**合并**成一次重判；用计数信号量则 N 次发布要 N 次唤醒。
- 三原语对照（按语义选，不按「唤醒粒度」）：

  | 语义 | 原语 | 唤醒 |
  |---|---|---|
  | 互斥（1 持有者） | mutex | 点名 handoff 给下一个 |
  | 计数资源（每 permit 1 消费者） | semaphore | 醒 1 / 醒 M |
  | 事件通知（1→N 自取） | 条件变量 / event channel（= 现有广播 BQ） | 广播（全醒） |

- 可做的（非语义）：把 i8042 手搓的多份 pub-sub（led / char / text_input / analyzed_buffer）抽成一个可复用 **event_channel**（publish(seq) + subscribe + 广播），纯 DRY。

---

## 附录 F — 定时器中断（HPET）的同步选型（2026-09-21）

**结论：HPET 中断不是信号量的场景。** 定时器中断是「事件源 / 到期广播」语义，不是「计数资源 / 互斥」语义。

HPET ISR 里的活与各自原语：

| 活 | 原语 |
|---|---|
| 时间维护（jiffies/墙上时间对齐） | 无（纯 ISR 工作） |
| 到期唤醒（sleep_queue / timer wheel） | **到期扫描/广播**（pop 到期前缀 + 唤醒）= 条件变量族，**非 sem** |
| comparator 重编程（共享 next-deadline：线程 arm ↔ ISR re-arm） | **IRQ-safe spinlock**（现 `sched_lock` 保护 `sleep_queue`）；sem 非法且语义错 |
| 若走 bottom-half：ISR → 时间服务线程 | 可用 sem/completion（ISR 非阻塞 up、线程 down），但要**计数/seq** 非二值 |

硬规则：
- **信号量会睡眠 ⇒ ISR 内不能 P**；ISR 内只允许非阻塞的 `up`/`complete`。
- 二值 sem 会**合并丢 tick**；「有多少到期待处理」要用计数/seq。

对上本内核现状：
- TSC = 细粒度时钟 / deadline 比较基准（已硬编码给调度器+线程 deadline）；HPET = 事件源（固定频率、“到点”通知）。两者互补：**比 deadline 用 TSC，到点通知用 HPET**。
- `sleep_tasks_wake()` 现挂在调度点（`per_processor_scheduler.cpp:460`）懒扫到期；HPET tick 只是把它**变时间驱动**（降唤醒延迟 + 支撑抢占），**原语不变**（仍是 spinlock 下扫 `sleep_queue` 前缀）。
- 与 i8042 **同构**：HPET 中断 ≈ 「推进单调计数（jiffies/tick-seq）+ 唤醒到期者」= pub-sub / 事件通道，**不是 sem**。
- one-shot 模式（编程到下个 deadline）的经典竞态（线程把 deadline 提前 vs 比较器已触发）用 **spinlock + 再判/armed 代际**守卫，不是 sem。
