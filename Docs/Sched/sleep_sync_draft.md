# 睡眠同步原语（kmutex / krwlock / ksemaphore）— 设计草案

> 最新版 — 2026-11-15
> **草案**：设计方一句话即可覆盖，不视为契约；升 `_spec.md` 需过编译 + 测试 + 冷却。
> 本文只写「当前落地结论」；每一跳的决策上下文在 git log。

---

## 1. 定位

线程态、临界区可能较长（含内核堆分配 / STL 节点）的同步原语。**不替代**自旋锁：
IRQ / IF=0 临界区仍只能用 `util/lock.h` 的 spinlock。

与 2026-11-06 句柄系统退役同一条纪律：**等待谓词与等待队列必须同属一个结构、
共用同一把锁**。每个原语自己持有 `Ktemplats::locked_list<task*>`，状态字段就在
旁边，`block_if_equal_tagged` 在同一个 `q.lock` 临界区内完成「判谓词 + set_blocked
+ 入队」。

---

## 2. 底座

| 组件 | 作用 |
|------|------|
| `bq_pop_head` / `bq_pop_head_n` | 锁内只弹队首，出锁 `bq_flush_pending`；FIFO 点唤醒 |
| `bq_pop_all` | 保持广播语义，i8042 / NVMe / r8169 继续用 |
| `task::wait_kind` | `none/generic/reader/writer`；入队时写、出队 flush 清零、排队期间冻结 |
| `block_if_equal_tagged`（调用号 8） | 参数同 7，第 5 参 `r8 = wait_kind`；trap 内写标签 |
| `block_if_equal`（7） | 既有驱动不变，标签固定 `generic` |

`bq_flush_pending` 在 `task_lock` 内清 `wait_kind`（普通分支与 F4 `wake_pending`
分支都清）。等待者出队后不再带标签。

---

## 3. 原语

### 3.1 kmutex

```
lock:   state==0 → 取；否则 block_if_equal_tagged(&state, 1, generic)
unlock: 队首存在 → pop_head + owner=队首（state 保持 1，严格交接）
        否则 state=0 / owner=null
try_lock: state!=0 → false（不排队、不惊群、交接中抢不走）
```

`owner` 用于所有权校验 / 递归 panic；不支持优先级继承。`try_lock` 是 RavenFS
分片路由「忙则换片」的非阻塞探针。

### 3.2 krwlock

单队列 + 标签，FIFO：

```
lock_shared: !writer_active && inner.empty() → ++readers；否则 seq 快照后入队(reader)
lock:        !writer_active && readers==0 && inner.empty() → writer_active/owner；
             否则 seq 快照后入队(writer)
unlock_shared: --readers；归零 → ++seq + grant
unlock:       writer_active=false + ++seq + grant
grant:        队首 reader → 连读的一段全部 ++readers 并 pop；队首 writer → pop 一个
              writer_active/owner；其余继续睡（不 pop_all）
```

`seq` 只是入队门闩：状态在「判完、入队前」变化时 `block_if_equal_tagged` 返回 0，
调用方回环重判；入队后释放侧一定看到它。

### 3.3 ksemaphore

```
wait: count>0 → --count；否则 block_if_equal_tagged(&count, 0, generic)
post: pop_head_n 至多 n 个，每弹一个直接把 permit 交给它；没人等才 count += n
```

`post` 可在 IRQ（只搬队列）；`wait` 只能线程态。

---

## 4. 纪律

- 禁止 IRQ / IF=0 内 `lock` / `wait` / `lock_shared`；`sleep_sync.cpp` 有硬断言。
- 睡眠锁之间按子系统总序拿；RavenFS 预期：`fr > extent`、`fr > slice`，反序禁止。
- 不支持递归、读锁升级写锁、优先级继承。
- 无超时兜底：丢唤醒 = 永久挂起，CI 必须有 blocked 存活断言。
- 对象生命周期长于所有等待者；析构前必须 `inner.empty()`。

---

## 5. 验收入口

`boot_cfg.ymir.mode = 4`（TEST_SYNC）→ `kthread_ymir` 调 `sleep_sync_selftest()`：

- kmutex FIFO：按 turn 排队后，解锁必须按队列顺序交接；
- kmutex try_lock：持锁 false / 释放后 true；
- krwlock FIFO：`R R W R W R`，连续读者批、写者单个交接；
- ksemaphore FIFO：N 个等待者排齐后逐个 post；
- 压力：mutex 计数 / rw 读写不重叠 / sem 计数守恒。

串口直写 `##SYNC_READY##` / `##SYNC_PASS##` / `##SYNC_FAIL:<reason>##`
（`polling_puts`，不依赖内核日志后端）。TCG 与 KVM SMP6 都过才算验收。
