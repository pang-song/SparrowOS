# NVMe 提交/完成路径巡检 — 2026-09-20

> **锚点**：`NVMe 巡检 0920`
> **范围**：`cmd_submit_and_process` / `asynchronized_cmd_submit` / `release_cmd` / `cq_interrupt_handler`
> ＋ 底层原语 `block_if_equal`（`src/scheduler/bq_system.cpp`）
> **方法**：以「**管程（monitor）**」模型为透镜 —— 条件变量 + `while(!pred) wait(cv)` **对比**
> 真实实现 `pop_all()` **广播唤醒** + `if`-式**单次等待**。缺口恰在两处之差。
> **结论**：**1 个静默数据损坏级 bug（已修 `8576106`）＋ 2 个隐患（未修）＋ 若干观察**。
> **状态**：部分修复。
> ⚠️ **待办（下一次会话务必尽快）**：修复 §2/§3，并**构造复现实验**（见 §5）。

---

## 0. 巡检视角：为什么用「管程」当透镜

把这条路径读成管程：

| 管程要素 | 本路径实体 |
|---|---|
| 共享变量 | `sq_ring` / `flying_slots` / `tail_idx` / `complete_commands_bank[]` / `cq_ring` / `head_idx` |
| **谓词** | `bank[cid].cmd_spcify != entry_block_token`（初值 `~0ull`，完成时被中断改写） |
| 条件变量 | `cq.wait_queue`（一个 `block_queue`） |
| `wait(cv)` | `block_if_equal(qid, &bank[cid].cmd_spcify, TOKEN)`（原子：查谓词+入队+阻塞） |
| `signal(cv)` | `pop_all()` + `bq_flush_pending()` |
| 管程锁 | `wait_queue.qlock`(cq_wq_lock) ＋ `sq_lock`（手工两把，定序 cq_wq_lock > sq_lock） |

**管程的正确形态是 `while(!pred) wait(cv)`（醒来重判）；真实实现是 `if(!pred) block`（只判一次）。**
本巡检的 bug 全在这个差值上。

---

## 1. 【已修 · `8576106`】伪唤醒未重判谓词 —— 静默数据损坏 【高】

### 根因
- `cq_interrupt_handler` 完成若干条后 `pop_all()`，**广播唤醒整条 CQ 等待队列，不区分 cid**。
- `cmd_submit_and_process` 从 `block_if_equal` 返回后**只判一次 `res&2`（超时）**，**不重判本 cid 谓词**。
- `block_if_equal` 返回的 **bit0 把「被广播唤醒」与「真完成」编码成同一个值** → 调用方无法区分。

### 时序（同 CQ 两笔在飞）
```
T1: submit cid1 → bank[1]=TOKEN → block_if_equal → 阻塞、让出 CPU
T2: (同核) submit cid2 → bank[2]=TOKEN → block_if_equal → 阻塞
中断: 只完成 cid1 → bank[1]=entry → pop_all() ── 唤醒 T1 **和 T2**
T2 醒来: res&2==0 → else 分支 → 读 bank[2]（**仍是 TOKEN**）→ 当成功返回
                                              ↑ 返回垃圾 CQE（cmd_spcify=~0, status 全 1）
```

### 可达性（非理论边缘）
- `qid = cpu_id + 1` —— **同核共享一个队列**：T1 阻塞让出 CPU 后，同核 T2 即可提交到同一队列。
- admin 队列 `qid = 0` 由 `queue_mgmt_cmd` / `get_set_features` 等多方共享。
- **单笔在飞时「广播」退化为点对点、恰好唤醒本 cid → 一切正常 —— 这正是它至今未复现的原因。**

### 修法（已落地）
谓词**重判循环**，退出条件 = 超时 或 谓词已变：
```cpp
uint64_t res;
do {
    res = block_if_equal(cq.block_queue_id,
                         &sq.complete_commands_bank[cid].fields.cmd_spcify,
                         NVMe::entry_block_token);
} while (!(res & 2) &&
         sq.complete_commands_bank[cid].fields.cmd_spcify == NVMe::entry_block_token);
```
**与全仓 idiom 一致**：`i8042` 的 `publish_seq` / subscriber（见 §4 对照组）用的就是这套
「外层循环 + 重读谓词」。即 **i8042 对、NVMe 漏**，NVMe 才是异类。

### 验证
按 `build/compile_commands.json` 原样 `clang++` 命令单编该 TU：**EXIT=0**，仅既有 warning，零新增。
真机/VM A/B 复现**另议**（用户已明确延后）。

---

## 2. 【未修 · 高】超时路径不回收 slot ＋ queue-full 静默覆盖

- `cmd_submit_and_process` 的 `res&2`（超时）分支**只设 `result_type`，不调 `release_cmd`**
  → `flying_slots[cid]` **永久为真**。（头注释称「超时后保留 slot 用于排查」——**是有意的**。）
- 而 `asynchronized_cmd_submit` 撞到 `if (sq.flying_slots[sq.tail_idx])` 时是
  `// TODO: queue full handling` ——**直接覆盖在飞项**。
- **叠加后果**：反复超时会耗尽 256 slot，随后提交**静默覆盖**仍在飞的命令 → **数据损坏**。
- 修法建议（二选一，倾向 a）：
  - **(a)** 超时仍 `release_cmd`，把 error/调试信息另存字段（保排查能力，不泄漏 slot）；
  - **(b)** 保留 slot，但 queue-full 必须**报错/等待**，绝不静默覆盖。

---

## 3. 【未修 · 低】出锁后二次无锁读 `bank[cid]`

`block_if_equal` 已在 `qlock` 内确认过谓词为真，随后 `ksystemramcpy(&bank[cid], &r, 16)`
**在 `qlock` 之外**重读同一 16 字节。正常路径无并发写者（该 cid 归本命令独占），
故仅为**冗余 + 一丝无锁读**。建议：让 `block_if_equal` 把结果一并带出，或合并为一次读。

---

## 4. 观察（非缺陷，供决策）

- **广播唤醒的惊群**：正确性修复后仍在——一笔完成唤醒整队。**点对点唤醒**（按 cid 队列）可消，
  但需结构改动；当前不值得为性能引入风险。
- **超时粒度**：`block_if_equal` 硬编码 `min_wakeup_stamp = now + 5s`，sweeper 亦 5s；且**本次修复的重判
  循环每次重睡会刷新 `min_wakeup_stamp`** → 完成风暴下超时可能被推迟。建议**超时基准首睡时定死**（后续细化）。
- **clamp 双重 flush**（锁内 `while` ＋ 锁外 `if`）：`bq_flush_pending` 幂等（非 blocked 即跳过）→ 无害。
- **对照组（正确实现）**：`i8042` 的 `i8042_event_publish_seq` / `i8042_led_publish_seq` +
  subscriber 的 `while{ if(seen==cur){ block_if_equal(...); continue; } }` —— **带重判的正确形态**。

---

## 5. 待办（下一次会话：**必须尽快修复 + 构造实验**）

- [ ] **修 §2**：超时路径释放 slot（或至少禁止 queue-full 静默覆盖）。
- [ ] **修 §3**：合并/带出结果，去掉出锁后的二次无锁读。
- [ ] **构造复现实验**：制造「同一 CQ 多笔在飞」（同核两 kthread 并发 I/O，或 admin `qid=0` 多路），
      证明 **pre-fix 命中伪唤醒垃圾结果 / post-fix 0**（沿用 WRAITH 的 A/B 配方）。
- [ ] 纳入 CI / 巡检清单。

---

## 6. 关联

- 修复提交：`8576106`（`src/arch/x86_64/core_hardwares/NVMe/NVMe_interrupts.cpp`，+15/-1）
- 规则依据：`Docs/Drivers/NVMe/command_result_discipline.md`（`command_result_t` 三态语义）
- 下层原语：`src/scheduler/bq_system.cpp`（`block_if_equal` / `pop_all` / `bq_flush_pending`）
- 透镜来源：本次会话「假想管程」讨论
