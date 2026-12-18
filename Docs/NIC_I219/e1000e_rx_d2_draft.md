# e1000e RX D2 — 单消费者阻塞唤醒 draft

> 状态：**草案（draft）**。2026-11-30 建立；QEMU（TCG + e1000e 82574L）已过，
> 实机未跑。随时可改。
>
> 输入：
> - `e1000e_rx_d1_draft.md`（D1：ISR → 槽环 → 睡眠轮询消费者）；
> - `e1000e_rx_stream_draft.md` §3.2 / §9.3（D1/D2 分界）；
> - `var/e1000e_rx_d1_and_d2_fake_code.txt`（设计方伪代码：D1/D2 只差
>   `receive_frames` 的等待方式）。
>
> 设计方口径（2026-11-30）：
> 1. D2 的 `SUT_thread` **阻塞在 `spdb_buff` 的单消费者环上，被 ISR 唤醒**；
> 2. 单消费者，所以等待位用 **`task*` 单槽 + `block_if_equal_slot`（调用号 9）**，
>    不建等待队列、不用链表；
> 3. **只靠 ISR 唤醒**——本轮不加心跳线程、不做轮询兜底（见 §5 的代价）；
> 4. 命令面新增 `e1000e rx_d2`，与 `rx_d1` 并列（A/B 对照、可回退）。

---

## 0. 一句话

**D2 = D1 的同一套 arm / ISR / 槽环 / 位图，只把消费者的「睡眠轮询」换成
「在槽环上真阻塞，ISR 入槽时唤醒」。** 槽环的写路径一行不变，D2 多的是
一个 `task*` 等待槽和一次 `bq_flush_pending`。

对应 `e1000e_rx_stream_draft.md` §9.3 的 R4，但**心跳 deadline 不在本轮**：
设计方选择只在 ISR 唤醒，`window_ms` 退化成软 deadline（§5）。

---

## 1. 范围

### 1.1 做

| # | 内容 |
|---|---|
| 1 | `rx_slot_ring_t` 增加 `task* consumer`（单消费者等待槽） |
| 2 | `head/tail` 从 `uint32_t` 升为 `uint64_t`（`block_if_equal_slot` 的谓词是 `uint64_t*`，且单调游标不担心回绕） |
| 3 | `rx_slot_wait()`：锁内判空 → `block_if_equal_slot(&lock, &consumer, &head, tail, wait_other)` |
| 4 | `rx_drain()`：入槽成功时在**同一把锁**内取走 `consumer`，出锁后 `bq_flush_pending` |
| 5 | ISR：`rx_drain` 报告「唤醒了消费者」→ 返回调度 token（与 TXDW 回收同路径） |
| 6 | `rx_disarm()`：摘环时若还有等待者，取走并唤醒（防御性，正常路径无） |
| 7 | 新命令 `e1000e rx_d2` + 作业 kind `rx_d2`；报告行与 D1 同构 |
| 8 | `e1000e status` 增加 `rx_slot:` 实时快照（pending 时也能看卡在 block 还是 ISR） |

### 1.2 不做

- ❌ 心跳线程 / 周期性唤醒（设计方 2026-11-30 拍板：只靠 ISR）；
- ❌ `deadline` 的强制出口：`window_ms` 只在「已经被唤醒」之后检查一次；
- ❌ 多消费者、每槽一个等待者、等待队列（SPSC 不变）；
- ❌ 字节级全帧比对（仍只判 12 B 头 + seq 位图）。

---

## 2. 数据模型

```cpp
struct rx_slot_ring_t {
    // … D1 的 meta[] / buf[] / depth / stride / 计数 …
    uint64_t head;        // 生产者（ISR）单调游标
    uint64_t tail;        // 消费者（作业线程）单调游标
    task*    consumer;    // D2：唯一等待者；D1 恒 nullptr
    spinlock_cpp_t lock;  // 保护槽内容 + head/tail + 计数 + consumer
};
```

- `head - tail >= depth` 仍是「满」判据；`slot = head % depth`。
- 单消费者 = 只有一个 `task*` 槽。第二个等待者落进同一个槽会在
  `block_if_equal_slot` 的 trap 内 panic（记账错误，不是可恢复错误）。
- `consumer`、`wait_calls/wait_wakes/wake_calls` 在 `rx_arm()` 里清零；
  disarm 不负责清计数（报告在 disarm 前采样）。

---

## 3. 时序

### 3.1 消费者

```cpp
for (;;) {
    拷空槽环（rx_slot_take）+ 位图置位;
    if (received >= limit) break;          // 完成判定
    if (now >= deadline) break;            // 软 deadline（只在被唤醒后检查）
    g_dev->rx_slot_wait();                 // 睡在槽环上
}
```

`rx_slot_wait()`：

```
锁内：if (head != tail) return;            // 帧在 take 与 wait 之间到达
      token = tail;
解锁;
block_if_equal_slot(&lock, &consumer, &head, token, wait_other);
// 谓词 = head == token（空环）；落槽与判谓词在同一临界区
```

醒来只代表「谓词可能翻了 / 被叫醒」；**判定权威永远是 head/tail 本身**，
所以外层循环回到 `rx_slot_take` 重判，不把「醒来」当「收到一帧」。

### 3.2 ISR（`rx_drain`）

```
扫 DD → 校验/分类 → 锁内:
    if (满) dropped++
    else {
        写槽; ++head; ++enqueued;
        if (本次 drain 还没取到等待者) {
            wake_consumer = consumer; consumer = nullptr;
        }
    }
解锁
… 清 DD / 推 RDT …
if (wake_consumer) { clamp = {wake_consumer}; bq_flush_pending(&clamp); }
```

两条硬约束：

1. **锁内只取槽，出锁才 `bq_flush_pending`**（内部要取 `task_lock → sched_lock`），
   与 TX `reclaim_core` / NVMe 完成路径同一套两段式；
2. **一次 drain 只能取一次等待者**：`wake_consumer` 若被第二次入槽覆盖成
   `nullptr`，任务就永远睡着。2026-11-30 QEMU 首跑就是这个 bug：
   `head` 已经推到 1000、消费者停在 tail=279、`wake_calls=0`。
   修法：只在 `wake_consumer == nullptr` 时取槽。

ISR 出口：`rx_drain(0, &rx_woke)`；`rx_woke == true` 时把
`TOKEN_FLAG_MASK_TOKEN_SCHEDULE` 并进返回值，让 EOI 后立刻调度被唤醒者
（与 TXDW 回收的 `woke` 合并）。

### 3.3 disarm

`rx_disarm()` 摘 `buf/meta` 时顺带取走 `consumer` 并 `bq_flush_pending`。
正常路径不会命中（disarm 由消费者线程自己在循环结束后调用）；这是防
「另一路径提前 disarm」的兜底。

---

## 4. 为什么不会丢唤醒

- 等待侧：`rx_slot_wait` 先锁内判一次空；真正的「判谓词 → set_blocked →
  落槽」由 `block_if_equal_slot` 在**同一把 `rx_slots_.lock`** 内完成；
- 唤醒侧：ISR 入槽（`head++`）与取 `consumer` 在**同一把锁**内；
- 因此不存在「消费者读到空、ISR 却看不到等待者」的窗口：
  - ISR 先入槽 → 消费者再判谓词，看到 `head != token`，直接返回不睡；
  - 消费者先落槽 → ISR 入槽必然取到它，出锁 flush；
  - ISR 正好在消费者「放锁后、再取锁前」入槽 → 谓词已翻，消费者不睡。
- ISR 在 `consumer` 槽里拿到 `task*` 后立即置空；消费者被唤醒后可以立刻
  重新落槽，不会触发「槽已占用」panic。

---

## 5. 已知代价：没有超时出口

`block_if_equal_slot` **只有「被唤醒」一条路**（`Scheduler/kthread_abi.h`）。
D2 按设计方口径只让 ISR 唤醒，所以：

1. **对端停发时消费者永久阻塞**，`rx_d2` 作业保持 `pending`，`e1000e status`
   会报 `job still pending`；恢复只能复位。
2. `window_ms` 是**软 deadline**：只有在收到帧、被 ISR 唤醒后才检查一次。
   持续有帧时它仍然有效；完全没有帧时它不会触发。
3. 因此 D2 的实验前提是：**tester 必须发满 `limit` 且槽环不能丢帧**。
   一旦 `dropped > 0`，缺掉的 seq 不会重发，消费者等不到 `received == limit`
   就会一直睡下去。D2 的首轮脚本把 `limit` 控制在消费者跟得住的量级
   （1000 帧），高包速/溢出实验仍归 D1 的 E3。
4. 若将来要给 D2 加 deadline，按 stream draft §9.3 的「心跳线程」另立一笔：
   每 N ms 拿同一把锁、取走 `consumer`、出锁 flush；**不要**把
   `block_if_equal_slot` 改回轮询。

---

## 6. 命令面与报告

```
e1000e rx_d2 <limit> <len> <tester_mac> [window_ms]
```

参数与 `rx_d1` 完全一致（§6.1 of D1 draft）；`kSpdb*` 控制帧、位图、
槽环规格都不变。

报告行与 D1 同构，前缀换成 `rx_d2`；`disarm` 行多两个字段：

```
[e1000e] rx_d2: disarm rc=... rctl_en=... ims=0x... wait_blocks=N wait_wakes=M
```

`wait_blocks` = 真正睡下去的等待次数；`wait_wakes` = 从 block 返回次数。
正常闭环要求 `wait_blocks == wait_wakes` 且二者 > 0（至少睡过、被叫醒过）。
D1 恒为 0/0。

`e1000e status` 新增实时快照（pending 时也能读）：

```
[e1000e] rx_slot: irqs=... head=... tail=... enq=... cons=... drop=...
                  waits=... wakes=... wake_calls=... armed=0|1
```

- `head > tail` 且 `waits == wakes`：消费者在跑，只是还没追平；
- `waits > wakes` 且 `irqs` 不再增长：卡在 block 且没有新中断；
- `wake_calls == 0` 而 `head > tail`：ISR 没取到等待者（§3.2 第 2 条那类 bug）。

---

## 7. QEMU 验证（2026-11-30，TCG + e1000e 82574L）

脚本：`/tmp` 临时脚本（`online` → `rx_d2 1000 1514 …` → `status`）。
tester：`dev_tools/e1000e-d1/qemu_tester.py`（同一份，收 `rx_req` 后发 1000 帧）。

```
rx_d2: done expected=1000 received=1000 missing=0 duplicate=0
       out_of_range=0 bad_len=0 hdr_mismatch=0 disconnect=0
rx_d2: stats drained=1000 consumed=1000 enqueued=1000 dropped=0
       non_eop=0 bad_frame=0 runt=0 irqs=7 elapsed_ms=83
rx_d2: disarm rc=0 rctl_en=0 ims=0x1 wait_blocks=3 wait_wakes=3
```

连跑三次全部 `received=1000`、`wait_blocks == wait_wakes`（3~131 次不等，
取决于 ISR 与消费者谁先跑）。D1 同路径回归仍为 `received=1000`。

首跑曾出现「head 推到 1000、tail 停在 279、wake_calls=0」——根因是
`wake_consumer` 被同一次 drain 的后续入槽覆盖成空指针，已在 §3.2 修正。

---

## 8. 落地 / 后续

| 跳 | 内容 | 状态 |
|---|---|---|
| R4a | 槽环 `uint64 head/tail` + `consumer` + `rx_slot_wait` | ✅ 本次 |
| R4b | ISR 唤醒 + `woke` 调度 token + disarm 兜底唤醒 | ✅ 本次 |
| R4c | `e1000e rx_d2` + 报告 + `rx_slot:` 快照 | ✅ 本次 |
| R4d | 实机 E1（1514×1000、9014×1000） | ⬜ 未跑 |
| R4e | 心跳 deadline（若设计方要） | ⬜ 未立项 |

实机脚本：`scripts/kshell/e1000e_rx_d2.txt`（两窗，1514 与 9014 各 1000 帧）。
tester 复用 `real_mechain_test` 的 D1 tester（`rx_req` → 背靠背发 `seq`）。

> 与 D1 的判据差异：D1 判「ISR 能起来、槽满与 RDT 解耦」；D2 判
> **「消费者真的睡下去、由 ISR 叫醒，且没有丢唤醒」**——
> 证据是 `wait_blocks == wait_wakes > 0`，加上 `received == limit`。

---

## 9. 实机基础验证与压测脚本（2026-11-30）

### 9.1 实机 E1（`e1000e_rx_d2.txt`）

两窗（1514×1000、9014×1000）在 PSLaptop 上通过：

| 窗口 | received | missing | duplicate | drained | irqs | wait_blocks | wait_wakes |
|---|---:|---:|---:|---:|---:|---:|---:|
| 1514 B | 1000 | 0 | 0 | 1001 | 981 | 476 | 476 |
| 9014 B | 1000 | 0 | 0 | 1004 | 1003 | 1002 | 1002 |

`dropped=0 / non_eop=0 / bad_frame=0 / mpc=rnbc=0`，`hdr_mismatch=1/4`
（非本次数据帧的 0x88B5 杂帧，量级与 D1 一致）。
`wait_blocks == wait_wakes` 说明消费者真的睡下去、且每次都被 ISR 叫醒。

### 9.2 压测脚本 `e1000e_rx_d2_stress.txt`

照 D1 压测的帧数与 15 s 窗口（9K 165965、1.5K 975292、64B 17045454）。

**关键前提：tester 必须 linger。** D2 没有超时出口；tester 按 count 停手后，
只要少收几帧，消费者就永远不会再被唤醒。压测侧用：

```sh
cd ../real_mechain_test
D1_LINGER=1 scripts/d1_lpvice_stress.sh start
```

发送器在发满 `limit` 后继续发重复 `seq` 直到窗口末（`STOP=linger-timeout`）。
重复 seq 只计 `duplicate`，不污染位图；ISR 持续唤醒消费者，软 deadline
（`window_ms=15 s`）到点后消费者退出，脚本不会卡死。

判读：

- `received == limit && dropped == 0`：D2 完整闭环（`wait_blocks == wait_wakes`）；
- `received < limit`：deadline 生效，属于缺帧观测；`status` 判 FAIL 但不阻塞下一组；
- 64 B 组预期 `dropped` 很大（D1 实测 93.6%），重点看 `consumed` 持续增长；
- 任何窗口 `wait_blocks != wait_wakes` 都说明丢唤醒，按 §3.2 排查。

---

## 10. 2026-11-30 压测事故：`wake_pending` 丢唤醒（已修）

三组 D2 压测（tester 带 linger）第一组 9K 正常收口，第二组 1.5K 在
`e1000e status` 处卡死：

```
rx_slot: irqs=1413732 head=668496 tail=667472 enq=668496 cons=667472
         drop=553374 waits=645445 wakes=645444 wake_calls=643126 armed=1
job: state=pending id=4 kind=rx_d2
```

`waits - wakes == 1`、`head - tail == 1024`（槽环满）、`consumer` 已不在
等待槽里（ISR 取走过），但消费者没有被调度回来。之后的入槽全部因为
槽环满而只记 `dropped`，而“槽满”路径不唤醒 → 永久停摆。

### 10.1 根因：交接窗口里的 `wake_pending`

`bq_flush_pending` 在 `task_lock` 内判断“任务是否还在某个核上”
（`sched_owner_cpu`，同时看 `g_cpu_running[]` 与 `g_cpu_leaving[]`）：

- 还在核上 → 只置 `wake_pending`，由该核的 `sched()` 交接点补投；
- 已离开 → 直接 `set_ready` + 入 ready 队列。

`per_processor_scheduler.cpp::sched_commit_publish` 原来的顺序是：

```
锁 prev->task_lock:
    g_cpu_running[cpu] = to_run
    if (prev->wake_pending) { … 补投 … }
解锁
…
g_cpu_leaving[cpu] = nullptr      // ← 在锁外
g_cpu_in_sched[cpu] = 0
```

唤醒若落在“check `wake_pending` 之后、清 `g_cpu_leaving` 之前”：

1. `g_cpu_running` 已换人，但 `g_cpu_leaving[cpu]` 仍是 prev；
2. `bq_flush_pending` 看到 `sched_owner_cpu(prev) >= 0` → 置 `wake_pending`；
3. 本次交接的检查**已经做过**，之后再没人看 `wake_pending`；
4. prev 永久 `blocked`，且不在任何 ready 队列里。

D2 消费者每秒 block/wake 数万次（1.5K 组 645k 次），撞上这个窗口的概率
足够高。9K 组 block 次数少（~197k）没撞上。

### 10.2 修复

`g_cpu_leaving/g_cpu_in_sched` 的清零移进 **同一把 `prev->task_lock`**：

```
锁 prev->task_lock:
    g_cpu_running[cpu] = to_run
    if (prev->wake_pending) { … 补投 … }
    g_cpu_leaving[cpu] = nullptr
    g_cpu_in_sched[cpu] = 0
解锁
```

这样 `bq_flush_pending` 与交接点的判断被同一把锁串行化：

- 抢在交接前 → 看到 `g_cpu_running/leaving`，置 `wake_pending`，交接必然补投；
- 抢在交接后 → 两者都已清，走 `set_ready + insert_ready_task`。

`task_lock` 的锁序不变（仍是 `task_lock > sched_lock`，且清 leaving 不接触
sched_lock）；`sched_commit_publish` 已在每核提交栈上运行，清 `g_cpu_leaving`
不会让别的核访问 prev 的旧栈。

### 10.3 D2 侧的安全网（防御性）

`rx_drain` 末尾增加一次检查：若本次 drain 没从入槽路径取到等待者，但
`consumer != nullptr && head != tail` 同时成立，则补取 + flush，并计入
`rx_slot.wake_safety`。它覆盖“等待者仍留在槽里、但入槽路径没取到”这一类
（正常不应发生），**不能**覆盖 10.1 那种“槽已被取走、任务没被调度”的
形态——那个必须靠调度器修复。

`e1000e status` 的 `rx_slot:` 行新增 `safety=` 与 `consumer=0|1`，
下一次压测可直接判：`consumer=0` 且 `waits-wakes=1` 就是 10.1 复发。

### 10.4 待重跑

调度器修复后需重跑 `e1000e_rx_d2_stress.txt`（tester 仍带 linger）。
判据新增：整轮结束 `wake_safety` 应为 0（或极少），且三个窗口都能收口
（`received==limit` 或软 deadline 退出），不再出现 `job still pending`。

---

## 11. 跨核唤醒补 `IPI_RESCHED`（2026-11-30）

`bq_flush_pending` 只把任务 `set_ready + insert_ready_task` 到目标核的
ready 队列，**不会主动踢目标核**。目标核如果在 `common_idle` 的
`sti; hlt` 里，或正在跑别的长任务，要等下一个定时器心跳（~20 ms）或
别的中断才会重排。对 D2 这种「ISR 唤醒消费者、消费者负责把槽腾空」的
链路，20 ms 足以让 1024 槽在高速率下溢出。

修复放在**公共唤醒原语**里（不是只改 e1000e）：`bq_flush_pending` 在
`insert_ready_task` 之后，若任务的 `belonged_processor_id` 不是当前核，
调用 `send_resched_ipi()`（`x86_vecs_deliver_mgr.cpp`，向量 251
`IPI_RESCHED`）：

```
insert_ready_task(t)      // 目标核 ready 队列
出 sched_lock
if (t->belonged_processor_id != self)
    send_resched_ipi(t->belonged_processor_id)
```

边界：

- 同核唤醒不发 IPI——中断返回路径的 `TOKEN_FLAG_MASK_TOKEN_SCHEDULE`
  已经负责调度；线程上下文的同核唤醒沿用原语义。
- `IPI_RESCHED` 的处理体就是 `resched()`，自带「正在调度」门，
  重复投递幂等；目标核已醒/已调度也不出错。
- 只写 x2APIC ICR，不等待结果，可在中断上下文（IF=0）调用。
- 收益是通用的：RX / TX / NVMe / 未来以太网前端的跨核唤醒都走这一条，
  不会每个驱动各写一份。

QEMU（`-smp 4`）D1/D2 1000 帧回归通过，无 `no handler for vec 251`、
无 panic。跨核延迟的实测收益需要实机多核压测（同一份 D2 压测脚本）
再对比 64B 的 `dropped` 与 `consumed`。

---

## 12. KVM 先行验证（2026-11-30）

按「先 KVM、再实机」的顺序，KVM 入口固定在
`dev_tools/e1000e-d1/run-d1-qemu.sh --accel kvm`（`-smp 4`）。

**KVM 启动前提**：QEMU 11 的 `-cpu host` 默认把
`CPUID.80000007H:EDX[8]`（invariant TSC）掩成 0，内核 `tsc_regist()`
会直接 `[PANIC] TSC registration failed`。这是 QEMU 模型默认值，不是
内核问题；harness 已改为 `-cpu host,+x2apic,+invtsc`。（显式 `+invtsc`
可用 `query-cpu-model-expansion` 验证：默认 False，加 `+invtsc` 后 True。）

KVM 结果（同一份 `rx_d1` / `rx_d2` 脚本，1000 帧 × 1514）：

| 路径 | received | dropped | wait_blocks / wakes | safety / consumer |
|---|---:|---:|---:|---:|
| D2 (`rx_d2`) | 1000 | 0 | 484 / 484 | 0 / 0 |
| D1 (`rx_d1`) | 1000 | 0 | —（轮询） | — |

D2 在 KVM 上真实阻塞 484 次（TCG 只有 3 次，时序差异），
`wait_blocks == wait_wakes`、`safety=0`、`consumer=0`，
说明「跨核唤醒 + resched IPI」和调度器交接修复都在真实调度下走通了。
无 `vec 251` 未处理、无 panic。

实机仍需按同一份 `e1000e_rx_d2_stress.txt` 重跑后，才能把
`dropped / consumed` 的收益写成结论。
