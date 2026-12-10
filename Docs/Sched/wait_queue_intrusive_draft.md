# 等待队列（block_queue）侵入式改造 设计草案

> 状态：draft（2026-12-10，承接 `ready_queue_intrusive_draft.md`）
> 范围：`block_if_equal` 的等待队列载体，即原 `Ktemplats::locked_list<task*>`。

---

## 1. 结论

等待队列从 `Ktemplats::locked_list<task*>`（`list_doubly<task*>` + spinlock，
容器拥有节点）换成 `task_wait_queue`（`ListIntrusive<task, task_wait_hooks>` +
spinlock，节点内嵌在 `task::wait_node`）。

`util/locked_list.h` 删除；新头 `Scheduler/wait_queue.h` 承接（util 层不再依赖
task 类型，保持纯容器/锁分离）。

## 2. 节点布局

`task_sched_links`（标准布局基类）现在有两个独立节点：

```cpp
struct task_sched_links {
    Ktemplats::ListIntrusiveNode ready_node{};   // ready_queue（上一跳）
    Ktemplats::ListIntrusiveNode wait_node{};    // 至多一条等待队列
};
```

**互斥不复用**：一个 task 同一时刻要么在 ready 链、要么在至多一条等待队列上。
两个节点分开存，避免「当前挂在哪条链」变成隐式状态。

## 3. 行为契约变化

| 项 | 旧 `locked_list<task*>` | 新 `task_wait_queue` |
|---|---|---|
| 入队失败 | 节点分配失败 → panic（`waiter node alloc failed`） | 仅「重复 link」→ panic（`waiter already linked`） |
| 入队/出队 | new / delete 节点 | 仅 link / unlink，零分配零释放 |
| `inner.front()` | `task**` | `task*` |
| 出队 | `pop_front_value()` | `pop_front()`（返回 `task*`，不释放） |
| ISR 内出队 | `bq_pop_all` → `operator delete` → `kfree` | 只摘链，**不碰堆** |

`bq_pop_all` / `bq_pop_head` / `bq_pop_head_n` / `bq_flush_pending` 的语义与
两段式纪律不变，仅签名 `locked_list<task*>*` → `task_wait_queue*`。

## 4. 锁纪律

锁类型、锁序、保护对象语义不变：

```
task_wait_queue::lock  >  task_lock  >  sched_lock
```

`Docs/LockDiscipline.md` 已同步：实体名由 `locked_list::lock` 改为
`task_wait_queue::lock`（`src/include/Scheduler/wait_queue.h`）；「中断内不碰堆」
那条结构性欠账因本次改造消除（ISR 出队不再 `operator delete`）。

## 5. 拷贝纪律

同 ready 节点：`task` 被 `task_pool::spawn/commit/get_by_tid` memcpy 时，
`wait_node` 的 `prev/next/linked` 会跟着复制；现有拷贝源都是默认构造、未入链的
临时量，副本也未入链。若将来在已入链状态下拷贝，必须先清副本的 `linked`。

## 6. 验收

- `scripts/build_image.sh` 零错误；
- TCG `RESULT=KSHELL REASON=MATCH`；
- KVM 4 核：`ymir.mode=4`（sleep_sync 自检）`##SYNC_PASS##`；
  `console_ring_0_1_block` `writes=300` 无 PANIC；
  `uthreads_smoke_5x` 5 趟全 `zombie=3` / `reaped` / FPA `delta=0`。
