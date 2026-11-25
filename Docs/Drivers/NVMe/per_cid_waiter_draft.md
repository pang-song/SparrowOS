# NVMe 每 cid 单槽等待位 — 设计草案

> 最新版 — 2026-11-25
> **草案**：设计方一句话即可覆盖，不视为契约；升 `_spec.md` 需过编译 + 测试 + 冷却。
> 决策上下文在 git log（一跳一 commit），本文件只写「当前最新结论」。
> 前序：`Docs/Sched/block_if_equal_pointer_draft.md`（指针版队列，第 1~4 跳）、
> `Docs/Drivers/NVMe/completion_word_draft.md`（完成字/注入协议，未落地）。

---

## 一、设计方指令（2026-11-25）

> 「B，并且参数调整，DEFAULT_IO_SQ_ENTRY_COUNT 下调到 64，
>   DEFAULT_IO_CQ_ENTRY_COUNT 下调到 256，并且上 CI 的 tcg/kvm 测试」

「B」= 相对方案 A（保留每 SQ 一条队列、唤醒时按 cid 过滤）而言更彻底的一档：
**每 entry 一个单槽等待位**，无链表、无每 entry 独立锁。

## 二、结论（当前最新）

1. `sq_complex_t::wait_queue`（`Ktemplats::locked_list<task*>`，每 SQ 一条）**删除**，
   改为 `task* waiters[DEFAULT_IO_SQ_ENTRY_COUNT]`：每 cid 一个 8 字节等待位。
2. 新增调度器原语 **调用号 9 `block_if_equal_slot`**（见 `Docs/LockDiscipline.md` §七.10）：
   - arg0 = 保护「谓词 + 等待位」的锁（NVMe 传 `&sq.sq_lock`）
   - arg1 = `task**` 单槽，arg2 = 谓词，arg3 = 哨兵，arg4 = `wait_type`
   - 无节点分配、无队列锁；「读谓词 → set_blocked → 落槽」在同一临界区。
3. 唤醒侧（`cq_interrupt_handler` 段 2）不再 `bq_pop_all`：持 `sq_lock` 扫描本 SQ
   全部等待位，收集非空槽 → 出锁 `bq_flush_pending`。
4. 语义收益：**完成哪条只唤醒等那条的任务**。第 3 跳的「广播 + 重判」伪唤醒归零；
   同一条 SQ 多笔在飞时互不惊扰。
5. 内存：每 SQ 等待位从「一条 `locked_list`（链表 + spinlock）」降为
   `8 B × 深度`；深度下调后（§七）每 SQ 仅 512 B。
6. 锁：**不新增锁实体**。等待位复用 `sq_lock`——中断段 1 翻谓词本来就在
   `sq_lock` 内，取槽同锁，因此「翻谓词」与「看见等待者」不可能错序。

## 三、数据结构

```cpp
struct alignas(64) sq_complex_t {
    ...
    alignas(64) spinlock_cpp_t sq_lock;      // 环位图 / tail / 谓词 / 等待位 / bank
    alignas(64) uint64_t block_tokens[DEFAULT_IO_SQ_ENTRY_COUNT];   // 完成谓词（每 cid）
    alignas(64) NVMe::command::complete_command_common
        complete_commands_bank[DEFAULT_IO_SQ_ENTRY_COUNT];          // CQE payload（每 cid）
    alignas(64) task* waiters[DEFAULT_IO_SQ_ENTRY_COUNT];           // 等待位（每 cid）
};
```

不变式：`waiters[cid] != nullptr ⇒ block_tokens[cid]` 已翻（≠ 哨兵）。

## 四、协议与无丢唤醒推理

等待侧（`cmd_submit_and_process` / `NVMe_gendisk::wait_one`）：

```
while (block_tokens[cid] == entry_block_token)
    block_if_equal_slot(&sq_lock, &waiters[cid], &block_tokens[cid],
                        entry_block_token, wait_io);
```

`block_if_equal_slot` 在 `sq_lock` 内：读谓词 → 若仍是哨兵则
`set_blocked` + `waiters[cid] = self` → 出锁 → 调度走。

唤醒侧（中断段 2）：持 `sq_lock` 把 `waiters[cid]` 取走并清空 → 出锁 `bq_flush_pending`。

无丢唤醒：谓词翻转与取槽都在 `sq_lock` 内。等待者只有两种状态——

- 已落槽：槽在段 2 扫描范围内，必被取走；
- 未落槽：它下次读谓词必然看到已翻，直接返回不阻塞。

本原语无超时兜底（与调用号 7/8 一致），这条互斥推理是唯一正确性依据。

槽位非空时再落第二个等待者 → trap 内 panic。同一 cid 只可能有一个等待者：

- cid 在 `release_cmd` 之前不会复用，一个在飞命令只有一个提交线程；
- 若未来出现多等待者需求，必须改成队列而不是覆盖槽。

## 五、锁纪律

```
cq_lock > sq_lock > task_lock(出锁后 bq_flush_pending 才拿)
```

- 提交/清理路径只碰 `sq_lock`；
- 中断路径：`cq_lock` 内嵌 `sq_lock`，但**取槽与唤醒都不在 cq_lock 内**：
  段 2 在 `cq_lock` 释放后执行；
- 不再存在 `wait_queue.lock`（NVMe 已从 `locked_list` 登记表退出）。

## 六、中断两段式（cq_interrupt_handler）

1. 段 1（持 `cq_lock`）：扫 CQ ring；每条完成持目标 SQ 的 `sq_lock` 写
   `complete_commands_bank[cid]` → `block_tokens[cid] = 0` → `processed_count++`；
   扫完推进 `head_idx` / phase / doorbell。
2. 段 2（不持 `cq_lock`）：对本 CQ 隶属的每条 SQ，持 `sq_lock` 收集所有非空
   `waiters[cid]` 到栈上 clamp（64 一波，满了先出锁 flush 再续扫），
   出锁后 `bq_flush_pending`。

## 七、队列深度

| 常量 | 旧值 | 新值 | 理由 |
|------|------|------|------|
| `DEFAULT_IO_SQ_ENTRY_COUNT` | 256 | **64** | 每 SQ 内嵌 `block_tokens` / bank / `waiters` 三份定长数组；深度 64 对当前无块设备消费者的内核足够，且 slot 位图/PRP 表同比例缩小 |
| `DEFAULT_IO_CQ_ENTRY_COUNT` | 1024 | **256** | 规范要求 CQ ≥ 映射到它的最大 SQ（64），256 留 4× 余量；CQ 环 16 B/项 |

管理员队列 `DEFAULT_ADMIN_QUEUE_ENTRIES = 64` 不变，且必须
`≤ DEFAULT_IO_SQ_ENTRY_COUNT`（内嵌数组按后者定长）；本次调整后两者相等，
上限约束由 `DEFAULT_IO_SQ_ENTRY_COUNT` 兜底。

## 八、边界 / 未覆盖

- **I/O SQ 运行期仍零提交**：内核暂无块设备消费者，`waiters[]` 的「精准唤醒」
  目前只有结构证据；本轮 CI 覆盖的是 admin 队列（`qid=0` 同步命令）等待路径。
- `offline` / `shutdown` 仍未断言各 SQ 等待位已空就释放 `sqs[]`（旧缺口，非本次回归）。
  真要有「有关键 IO 时关机」，需先排空。
- 单槽 = 单等待者；若未来同一 cid 需要多人等（例如多读者共享一次读），
  必须回到队列方案，不许多任务挤一个槽。

## 九、验证记录

### 2026-11-25（等待位下放，深度仍 256/1024）

- 构建：`make kernel_resources` 零错误（g++）；`readelf -SW kernel.elf` 无 `.ltext`。
- TCG：`tcg-trace.sh --tag slot1` → `RESULT=KSHELL REASON=MATCH`（5 s，
  串口含 `##KSH_READY##`）。admin 同步命令仍走阻塞等待：3 个控制器各
  Identify / Set Features / Create SQ/CQ 全部完成，无滞留。
- KVM：`kvm-run.sh --tag slotkvm --stop-on '##KSH_READY##|PANIC|#WF#'` →
  `RESULT=OTHER REASON=MATCH`，串口含 `##KSH_READY##`（KVM 脚本只在串口出现
  `kshell>` 时判 `KSHELL`，而该提示符只画到 GOP 屏幕，故 `OTHER+MATCH+锚点` 即通过）。
- 未覆盖：I/O SQ（sqid 1..6）运行期零提交，「精准唤醒」只有结构证据。

### 2026-11-25（深度下调到 SQ=64 / CQ=256）

- 构建：`make kernel_resources` 零错误（g++）；`readelf -SW` 无 `.ltext`。
- TCG：5 轮 `tcg-trace`，4 轮 `RESULT=KSHELL REASON=MATCH`；1 轮 `RESULT=PANIC`
  （`depth64`）。该 panic 与本次改动无关：`build_id=3517ee52…` 的同一镜像，
  panic 现场 `cpu=5`、`cause #GP`、`rip=0xffff80000006ba53` 落在
  `sched_commit_and_iret`（`[0x6ba24,0x6ba55)`）、`cr2=0` —— 与
  `Docs/Debug/BUG_ap_bringup_iret_race_incidence.md` 记录的 AP bringup iret 竞态
  同一族（TCG 默认 trace 档是放大器）。按该文档口径判为已知噪声，不算本改动回归。
- KVM：`kvm-run --tag depth64kvm --stop-on '##KSH_READY##|PANIC|#WF#'` →
  `RESULT=OTHER REASON=MATCH`，串口 `##KSH_READY##` 命中 1 次。
- kshell 脚本前端 CI（stock QEMU，判据 `##SCRIPT_DONE##`）：
  - `run-script.sh --mode tcg --tag ci_tcg` → `RESULT=OK`，
    `status=OK lines=16 cmds=7 failed=0 unknown=0 parse_err=0`
  - `run-script.sh --mode kvm --tag ci_kvm` → `RESULT=OK`，同上计数
- `sizeof(sq_complex_t)`：0x18C0（6336 B）→ 2176 B（gdb `ptype /o`），
  每 SQ 等待结构 + 三份定长数组随之缩小。
- admin 队列深度（64）与新 `DEFAULT_IO_SQ_ENTRY_COUNT`（64）相等，内嵌数组
  （`block_tokens` / `complete_commands_bank` / `waiters`）不越界；
  `IO_SQ_ENTRY_COUNT = min(64, MQES)` 与既有协商路径一致。
