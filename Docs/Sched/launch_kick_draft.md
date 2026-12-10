# 任务启动策略：落点与唤醒分离（草案）

> 草案 — 2026-12-10
> **这是 draft，不是契约。** 未过 KVM / 未冷却，随时可被设计方一句话覆盖。
> 决策上下文在 git log（`4480d29` / `682dffc` / `44d9148`）；本文件只写"为什么这么分"。

---

## 一、审计现状（2026-12-10 之前）

| 问题 | 事实 |
|---|---|
| 创建时选核 | `creat_kthread` 直接照抄 `p->launch_pid`；`task_pick_cpu` 只在**唤醒**路径用，且语义是"掩码里沿用上次核 / 否则最低置位核"，与空闲无关 |
| "某核空闲" | 不可判：`per_processor_scheduler::is_idle` 是**声明了从未读写的死字段** |
| 入队后是否踢核 | 不踢。`insert_ready_task` 只 `push_back`；只有 `bq_flush_pending`（阻塞唤醒）会 `send_resched_ipi` |
| 首发延迟 | 目标核若正 `sti; hlt` 在 `common_idle`（`src/scheduler/yield.asm`），要等下一个时钟 tick 或任意中断 |
| 代码复用 | `task_launch` 与 `user_task_launch` 是逐行复制的同构代码；掩码高位校验在 `creat_kthread` / `creat_user_process` 各写一份 |

---

## 二、设计方拍板（2026-12-10）

**不引入"创建时优先挑空闲核"。** 理由（设计方原话要点）：

1. 探测哪个核空闲完全可以外部探测 —— 属于**不严格的投机优化**；
2. 跨核扫描到的"空闲"在入队前就可能失效（竞态），收益不可证；
3. 更关键：会破坏 `launch_pid` 的**强语义**。调用方明确指定落点时，不该被"优化"挪走。

**改为分离策略：落点归落点，唤醒归唤醒。** 给两个显式控制位：

| 位置 | 字段 | 位 |
|---|---|---|
| 内核 kthread | `kthread_creating_package::launch_flags` | `Scheduler::LAUNCH_PREEMPT`（bit0） |
| 内核 uprocess | `user_process_creating_package::launch_flags` | 同上 |
| 用户线程 | `thread_ctx::flags` / syscall `rsi` | `SPARROW_SPAWN_IMMEDIATE`（0x2） |

- **缺省 0 = 只入队**，与本次改动之前的行为逐字节一致；
- 置位 = 入队**成功之后**对目标核补一发 `send_resched_ipi`；
- **同核不投**：调用者就在这颗核上，返回路径迟早经过调度点；
- 未定义位一律拒绝（`LAUNCH_FLAGS_INVALID`），不静默裁掉 —— 拼错的策略位被忽略，
  调用方会误以为"立刻启动"生效了。

---

## 三、实现锚点

| 职责 | 落点 |
|---|---|
| 公共提交尾段（状态迁移 + 入队 + 可选踢核） | `task_publish_ready`（`src/scheduler/kthread_interfaces.cpp`） |
| 声明 | `src/include/Scheduler/per_processor_scheduler.h` |
| 策略位常量 | `src/include/Scheduler/scheduler_types.h`（`Scheduler::LAUNCH_PREEMPT`） |
| 用户 ABI 位 | `src/include/abi/usercall_abi.h`（`SPARROW_SPAWN_IMMEDIATE`） |
| 已有使用点 | `kill_test if0`（跨核首发）、`uthreads_smoke` worker1（结构内 flags 路径） |

为什么 IPI 必须发在入队之后：目标核收到 IPI 会立刻进 `sched()`；若此刻
`ready_queue` 里还没有它，目标核选空、回去 `hlt`，首发性反而拖到下一个 tick。
顺序即正确性。IPI 同时放在两把锁之外（`send_resched_ipi` 只写 ICR 不等待，
没必要在 `task_lock`/`sched_lock` 里做 MMIO，同 `bq_flush_pending` 纪律）。

---

## 四、与既有原语的关系

`send_resched_ipi` 已在两处承担同一职责，本跳只是把第三个入口补齐：

- `bq_flush_pending`：阻塞唤醒后跨核入队 → 投 IPI；
- `request_kill`：目标正 `running` → 投 IPI（斩杀生效点从"下一个时间片"压到"立刻"）；
- `task_publish_ready`：首发入队 + `LAUNCH_PREEMPT` → 投 IPI。

三者都依赖 `IPI_RESCHED` 处理体即 `resched()`，且自带"正在调度"门，重复投递幂等。

---

## 五、明确不做 / 边界

1. **不做空闲探测**（§二）。将来若要负载均衡，走独立机制（迁移 / 负载采样），
   不塞进创建路径。
2. **不改 `launch_pid` 语义**：它永远是"首发目标核"，不做"提示 / 偏好"降级。
3. **不做延迟定量验收**：本跳只保证语义与不回归。IPI 原语已被 bq / 斩杀两条
   路径验证，重复测同一个原语没有信息量。
4. **同核不发 IPI** 是刻意省掉，不是漏掉。
5. `kthread_creating_package` 是内核内部结构（非 ABI）；用户可见契约只有
   `SPARROW_SPAWN_IMMEDIATE`，按 patch 级增补登记（`spawn_thread_process_draft.md` §8.3）。

---

## 六、验证记录（2026-12-10，TCG）

| 用例 | 结果 |
|---|---|
| `kill_test`（spin / sleep） | `KILL_OK`；`##SCRIPT_DONE## status=OK failed=0`；PANIC=0 |
| `kill_test_queue`（e1000e） | `KILL_OK`，`blocks=1`；PANIC=0 |
| `kill_test_if0`（跨核首发 + PREEMPT） | 仍按预期 `KILL_TIMEOUT`、`failed=1`；`ps` 显示羔羊在 cpu1、kshell 在 cpu3 |
| `uthreads_smoke`（worker1 走 `SPAWN_IMMEDIATE`） | 三 worker 顺序 / zombie / reap 全符合判据；PANIC=0、USER-FAULT=0 |

待办：KVM 复跑一轮（冷却期数据），再考虑升 `_spec.md`。
