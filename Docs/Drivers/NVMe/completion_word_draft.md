# NVMe SQ 完成谓词字（completion_word）设计草案

> **状态**：草案 / 位布局、SRC 位宽（4 bit）、哨兵（全 1）已由设计方确认；
> SRC 具体数值编排（0/1/2/3、DEVICE 放在 1）为本草案建议，待设计方拍板。代码未落地
> **日期**：2026-11-07
> **范围**：kernel.elf `NVMe_Controller::sq_complex_t` 的完成发布路径。
> init.elf / panic.elf 的驱动是**轮询 CQ ring** 完成（不经过本谓词），不在范围内。
> **规范依据**：NVM Express Base 2.2 §4.2（Completion Queue Entry / Phase Tag）、§3.6.1；
> 相关设计：`Docs/Drivers/NVMe/ctrl_lifecycle_draft.md` §3.3（关闸与封口）、§4（排空判据）、§4.2（强制下）
> **相关代码**：`src/include/arch/x86_64/core_hardwares/NVMe/NVMe_surface.h`（`sq_complex_t`）、
> `NVMe_interrupts.cpp`、`nvme_gendisk_queue.cpp`、`nvme_gendisk_reap.cpp`

---

## 0. 要解决的问题

1. **谓词只承载"到没到"，结果码另走一条路。**
   现在 `sq.block_tokens[cid]` 只有两个值：提交写 `entry_block_token (~0)`，中断写 `0`。
   15 位 status 只能从 `sq.complete_commands_bank[cid]` 拷 16 字节取得。
   对**不使用 DW0/DW1 的命令**（Identify、Read、Write、Flush、Compare、Delete I/O SQ/CQ 等，
   依据 Base 2.2 §4.2 "unused field(s) are reserved" 逐条核对），这次 16 字节拷贝与中断侧 16 字节 store 是纯浪费。

2. **排空超时没有可用的强制唤醒协议。**
   `cmd_submit_and_process` / `wait_one` 都是**无超时阻塞**，只能被中断唤醒；
   即使被唤醒，醒来也无法区分"设备完成"与"被拆除流程赶出去"。
   这就是 `ctrl_lifecycle_draft.md` A5 悬空的原因。

3. **完成值没有合法性判据。**
   `ksetmem` 清零、`sqs[qid] = sq_complex_t{}` 回滚都会留下 `0`；
   在"全 1 = 在飞"的语义下，`0` 会被任何 `!= 哨兵` 的读者当成"已完成"。

本草案把谓词字升级为**主机侧的完成字**：一次 8 字节发布同时携带"已发布 / 谁发布的 / 结果码"。

---

## 1. 冻结的决策

| # | 决策 | 说明 |
|---|------|------|
| 1 | `block_tokens[]` 升级为 `completion_word[]`，仍是 `uint64_t` | 语义变了，名字跟着变；容量/对齐不变 |
| 2 | **哨兵保持全 1**（`NVMe::entry_block_token = ~0ull`） | 提交写哨兵、完成写非哨兵；`block_if_equal` 与所有现有比较一行不改 |
| 3 | `SRC` **4 位**，位于 `[18:15]` | 预留 16 个取值；当前只定义 0~3，常量放 `NVMe_surface.h`（kernel 侧；`base.h` 被 init/panic 共用，不放这里） |
| 4 | `STATUS` 15 位原样，位于 `[14:0]` | 等于 CQE DW3[31:17]，与现在的 `p.detail` 完全一致，不做二次编码 |
| 5 | `[63:19]` 保留，写者恒写 0 | 保证任何合法完成字 `< 0x0008_0000`，永远取不到全 1 |
| 6 | 只有**中断 handler** 与**排干注入者**可以写非哨兵值 | 写者唯一化；提交方只写哨兵 |
| 7 | `status` 的权威**只在完成字**；`cqe_spcify` 只存 DW0/DW1 | 消除双份 status 漂移，见 §5 |
| 8 | `SRC != DEVICE` 时 `STATUS` **不解释**；消费者也不读 `cqe_spcify` | 设备根本没回的完成，没有设备数据可看 |
| 9 | 注入合成完成**必须在设备已停止之后** | 见 §7 前置条件；这是唯一的正确性支点，不是优化 |
| 10 | 本草案不动 `block_if_equal` / 调度器 ABI / `flying_slots` | 谓词仍是"与哨兵等值比较"，改动纯增量 |
| 11 | 消费者**忠实透传** SRC | `command_result_t` 增加 `src:4` 与 `result_type::host_abort`；不许把"被赶走"折叠成设备错误/超时，见 §9 |
| 12 | 块层结果码追加 `status::aborted` | "被拆除流程中止" ≠ "设备报错"；`piece::detail` 用 bit15 标记 synthetic，见 §9.3 |
| 13 | 闸门只作用于 **qid != 0**，管理命令不设闸门 | 不引入 `submit_ctx_t`；初始化/拆除线程可自由提交 admin，见 §9.6 |
| 14 | 旧 BlockDevice 同步路径**整条删除** | 不补判据；与完成字改动分成两笔 commit，见 §9.5 / §11 |

---

## 2. 字布局

```
 63                19 18  15 14                    0
┌────────────────────┬──────┬───────────────────────┐
│   reserved（恒 0）  │ SRC  │        STATUS         │
└────────────────────┴──────┴───────────────────────┘
                     4 bit          15 bit
```

| 字段 | 位 | 语义 |
|---|---|---|
| `STATUS` | `[14:0]` | CQE DW3[31:17] 原样 15 位（DNR / More / CRD / SCT / SC）。仅 `SRC == DEVICE` 时有效 |
| `SRC` | `[18:15]` | 完成来源，见 §3。0 = 非法值，永不写出 |
| reserved | `[63:19]` | 保留，写者恒写 0；读者应忽略（但不得用来推断任何东西） |

**取值域（构造性保证）：**

- 哨兵 `0xFFFF_FFFF_FFFF_FFFF`（全 1）= **未完成 / 在飞**；
- 合法完成字 ∈ `[0x0000_8000, 0x0007_FFFF]`，即 `SRC != 0` 且 `[63:19] == 0`；
- 因此"合法完成字 ≠ 哨兵" **不需要论证**，由位布局直接成立；
- 反过来，`0` 是"清零内存 / 从未发布"的自然值，**不在合法完成字集合内**（SRC=0 非法）——
  任何读者拿到 0 只能说明"这个槽位没有发布过完成"，可以直接 assert，而不是解码成"设备成功"。

> 为什么不用"全 0 = 在飞、bit63 = 完成"的版本：那需要引入 DONE 位与（可选）epoch；
> 而 `flying_slots` 已经承载了"槽位归属"，谓词只需要"这笔到没到"。
> 把 0 留给 INVALID、把全 1 留给在飞，能同时拿到 fail-safe 与最小改动。

---

## 3. SRC 编码

| 值 | 名称 | 谁写 | 含义 |
|---:|---|---|---|
| 0 | `INVALID` | 无人 | 清零/未发布。消费者见到即视为编程错误 |
| 1 | `DEVICE` | 中断 handler | 设备真实完成；`STATUS` 有效 |
| 2 | `HOST_ABORT_OFFLINE` | 排干注入者 | 优雅清场（offline / shutdown）时被赶出；设备未回 |
| 3 | `HOST_ABORT_TIMEOUT` | 排干注入者 | 排空超时后强制带走（`ctrl_lifecycle_draft.md` §4.2 强制下） |
| 4~15 | 预留 | — | 后续语义由设计方编排；未定义期间消费者按"非设备完成"处理并记录 |

常量落点（建议）：

```cpp
// NVMe_surface.h —— kernel.elf 专有；init/panic 的轮询驱动不需要
namespace NVMe::src {
    constexpr uint8_t INVALID              = 0;
    constexpr uint8_t DEVICE               = 1;
    constexpr uint8_t HOST_ABORT_OFFLINE   = 2;
    constexpr uint8_t HOST_ABORT_TIMEOUT   = 3;
}
```

约定：

- `DEVICE` 放在 1：0 永远是非法值，1 是正常路径，2 之后全部是主机侧原因；
- 新增来源只允许**追加**，不允许改动既有值（否则历史日志与 CI 判据全部失效）；
- 4 位就是留给后续膨胀的：当前 0~3，剩下 12 个取值不要再切碎给"子原因"，按需整值追加；`[63:19]` 不要在近期动。

---

## 4. 写者与读者

### 4.1 写者表

| 时机 | 写者 | 写入值 |
|---|---|---|
| `try_cmd_submit` 成功（`sq_lock` 内） | 提交方 | `entry_block_token`（全 1） |
| CQE 被 `cq_interrupt_handler` 收下 | 中断 handler | `SRC=DEVICE \| STATUS` |
| 排干注入（设备已停止后） | offline / shutdown 线程 | `SRC=HOST_ABORT_*`，`STATUS=0` |
| `release_cmd` | 无 | **不写**（完成字保持，诊断可见） |
| `sqs[qid] = sq_complex_t{}`（删队列/回滚） | 结构体清零 | 0 → 非法值，任何残留读者应该 assert |

### 4.2 提交侧时序（`try_cmd_submit`）

```cpp
spinlock_interrupt_about_guard l(sq.sq_lock);
if (sq.flying_slots[sq.tail_idx]) return false;     // 队列满
sq.flying_slots[cid] = true;                        // 归属权威
sq.completion_word[cid] = NVMe::entry_block_token;  // 与写 SQE 的先后无所谓
sq_ring[cid] = cmd;
sq_ring[cid].fiedls.cid = cid;
sq.tail_idx = ...;
sq_dorbell_write(qid, new_tail);                    // 门铃必须在复位之后，且在 sq_lock 内
```

顺序理由：**唯一的分界线是门铃**。设备在门铃之前不可能完成，所以"复完成字"与"写 SQE"
谁先谁后都不影响正确性（现有代码是 SQE 先、谓词后，可以保持，减少 diff）；
门铃必须最后，保证设备看到的任何 SQE 都对应一个已经复位的完成字。

**doorbell 必须与 tail 分配同处 `sq_lock` 临界区（2026-12-24 9B-1 修复）**：若锁内取好
tail 后出锁才写 MMIO，同 SQ 的并发提交者可能把较小 tail 晚写到 doorbell（真实 MMIO
顺序回退）；控制器会重放陈旧 SQ 条目并产生旧 CID 的重复 completion，进而把已复用/释放的
槽、帧、PRP 页重新写入。锁内顺序为 SQ/谓词/tail 更新 → 编译屏障 → doorbell store → mfence，
锁序不变（`sq_lock` 仍为 `cq_lock` 内层、短叶锁）。

### 4.3 中断侧（`cq_interrupt_handler`）

```cpp
// 持 cq_lock，逐条处理 CQE
if (cmd_id >= AER_base_cid) {
    // AER 不经过本字：直接读 entry.fields.cmd_spcify 解码（现状保持）
} else {
    spinlock_interrupt_about_guard g(sqs[sq_id].sq_lock);
    if (sqs[sq_id].cqe_needed_bit(cmd_id))                    // 阶段 2 才有，见 §5
        sqs[sq_id].cqe_spcify[cmd_id] = entry.fields.cmd_spcify;
    __atomic_store_n(&sqs[sq_id].completion_word[cmd_id],
                     ((uint64_t)NVMe::src::DEVICE << 15) | entry.fields.status,
                     __ATOMIC_RELEASE);                       // 最后一步发布
    sqs[sq_id].accumulated_processed_cmds_count++;
}
```

- 完成字是**主机侧的 Phase Tag**：若以后要分多次写（先 `cqe_spcify` 再完成字），
  完成字必须最后一次写。这条与 Base 2.2 §4.2 对 CQE 的要求同构。
- `cq_lock > sq_lock` 的既有嵌套不变；等待位（`sq_complex_t::waiters[cid]` 单槽）
  也在 `sq_lock` 下，不再有独立的 `wait_queue.lock`。

### 4.4 读侧解码

三个消费点，判据完全一致：**先比哨兵，再解 SRC，SRC 是设备才看 STATUS**。

```cpp
// 通用
inline bool completed(uint64_t w)      { return w != NVMe::entry_block_token; }
inline uint8_t  src_of(uint64_t w)     { return (uint8_t)((w >> 15) & 0xF); }
inline uint16_t status_of(uint64_t w)  { return (uint16_t)(w & 0x7FFF); }
```

`cmd_submit_and_process`：

```cpp
while (!completed(__atomic_load_n(&sq.completion_word[cid], __ATOMIC_ACQUIRE)))
    block_if_equal_slot(&sq.sq_lock, &sq.waiters[cid],
                        &sq.completion_word[cid],
                        NVMe::entry_block_token, task::event_type_t::wait_io);

uint64_t w = __atomic_load_n(&sq.completion_word[cid], __ATOMIC_ACQUIRE);
NVMe::command_result_t r{};
r.fields.result_type = NVMe::command_result_types::command_executed;
r.fields.src         = src_of(w);                 // 忠实透传，见 §9.2
if (src_of(w) == NVMe::src::DEVICE) {
    r.fields.status     = status_of(w);
    r.fields.cmd_spcify = sq.cqe_spcify[cid];     // 只有声明需要 DW0 的命令才读，§5
} else {
    r.fields.result_type = NVMe::command_result_types::host_abort;
    r.fields.status      = 0;
    r.fields.cmd_spcify  = 0;
}
release_cmd(qid, cid);
```

`NVMe_gendisk::try_reap`（热路径）：只读完成字，按 `SRC` 决定 `p.st`；
`SRC != DEVICE` 时 `p.detail` 写 `0x8000 | SRC`（见 §9.3）。
Read / Write / Flush 从此**完全不碰** `cqe_spcify`。

`NVMe_gendisk::wait_one`：判据不变，仍是"等这个槽位不再是哨兵"。

---

## 5. 与 `cqe_spcify` 的分工

| 内容 | 存放位置 | 谁需要 |
|---|---|---|
| 完成状态（15 位） | `completion_word` | 所有人 |
| 完成来源（SRC） | `completion_word` | 所有人 |
| DW0 / DW1（命令专用） | `cqe_spcify[cid]` | 只有声明需要的命令 |

**需要 DW0/DW1 的命令（当前驱动词汇内）**：Get Features、Set Features 各 FID、
Abort、AER（不走本表）、Write Zeroes（LBACZ）、Copy（失败源区间索引）、
Firmware Commit（MUD）；其余（Identify、Read、Write、Compare、Flush、
Create/Delete I/O SQ/CQ、Keep Alive、Get Log Page）一律不需要。

落地分两跳：

- **阶段 1**：`complete_commands_bank` 原样保留（16 字节照写），只是 status 改从完成字取。
  收益：等待侧去掉 `ksystemramcpy`、`try_reap` 不再拷 16 字节。
  风险最低，可与 `block_if_equal` 完全无关地独立编译。
- **阶段 2**：`complete_commands_bank` 收窄成 `cqe_spcify[256]`（8 字节），
  加 `cqe_needed_raw_map[4]`（256 bit 位图，带 `cqe_needed_bit(cid)` / `set` / `clear` 三个内联），
  中断侧按需落盘。
  收益：中断侧对多数命令从"2~3 次 store"降到 1 次 store。

> `cqe_needed` 的 opcode 判据必须是**白名单**（需要才置位），不是黑名单——
> 新命令默认不落盘，漏标只会丢命令专用数据（可观测），不会污染 status。

---

## 6. 内存序与并发

1. **归属权威是 `flying_slots`，不是完成字。**
   任何"这个槽位是否在飞/归谁"的判断必须先看 `flying_slots`（或 `num_of_entries` / `sq_ring`）；
   完成字只回答"这笔到没到"。
2. **单写者 + 单次 8 字节原子写。**
   完成字 8 字节对齐（`uint64_t` 数组），x86-64 上单 store 原子；
   写侧用 `__ATOMIC_RELEASE`，读侧（含 `try_reap` 的轮询）用 `__ATOMIC_ACQUIRE`，
   把"先 cqe_spcify、后完成字"的顺序写进原子语义，不依赖 TSO 的隐式推断。
3. **`sq_lock` 仍然是提交/发布的一致性锁**：置 `flying_slots`、写 SQE、复位完成字、
   落 `cqe_spcify`、发布完成字，全部在同一临界区内。
4. **不改锁序**：`cq_lock > sq_lock`，等待位在 `sq_lock` 下（无独立队列锁），
   与 `Docs/LockDiscipline.md` 现状一致；本草案不新增锁，故该档案无需同步，
   但**协议本身**要写进 `NVMe_surface.h` 的 `sq_complex_t` 头注。

---

## 7. 注入协议（对应 `ctrl_lifecycle_draft.md` A5）

### 7.1 前置条件（不满足就不许注入）

设备必须**已经不可能再为该 SQ 写 CQE**：

| 路径 | 停止判据 |
|---|---|
| offline / shutdown 正常路径 | `Delete I/O SQ` 成功返回（规范：该命令完成意味着此前提交的命令都已结束或被 abort） |
| offline 强制路径（排空超时） | `CC.EN=0` 且 `CSTS.RDY=0`（Controller Reset 完成） |
| Admin 队列（qid 0，无 Delete） | 只能走 `CC.EN=0 && RDY=0` |

违反这条的后果是**静默数据错乱**（迟到的 CQE 写进已被复用槽位的新命令），
所以注入点必须有一处显式断言，不能只写在文档里。

### 7.2 序列

```
1. 关闸（CAS → OFFLINING，逐 SQ 封口）
2. Delete 所有 I/O SQ（失败/超时 → 走 3'）
3. 对每个 sqs[qid]：持 `sq_lock`，遍历 `flying_slots[i] == true` 且完成字仍是哨兵的槽位
      → 写 SRC = HOST_ABORT_OFFLINE | STATUS=0（release）
     （持锁的理由：与中断 handler 互斥，避免"注入后又被一笔迟到 CQE 覆盖"；
       同时必须在锁内复查 `flying_slots[i]`，等待者可能刚好收尸）
4. 对本 SQ 的等待位表：持 `sq_lock` 摘掉所有非空 `waiters[]` → 出锁 `bq_flush_pending`
   （与中断段 2 同型：锁内只取槽，唤醒在锁外）
5. 等待 `flying_slots` 全部清零（即 `ctrl_lifecycle_draft.md` 的 `host_inflight == 0`）
6. 释放 ring / sqs / cqs / gendisks / NSs / prp_table
```

强制路径（`ctrl_lifecycle_draft.md` §4.2）把 2 换成 `CC.EN=0 → RDY=0`，
把 3 的 SRC 换成 `HOST_ABORT_TIMEOUT`，其余相同。

### 7.3 可见性

- 被赶走的命令在 `command_result_t` 里表现为**非设备完成**（§9 待定 `result_type`）；
  块层表现为 `kblk::status::io_error`，`piece::detail` 填 SRC；
- 这样 `blk` / kshell / CI 能区分"设备报错"与"拆除时被主机中止"，
  这正是今天 `submit_command/tail_increas_fail_dueto_unrelased_cmd` 混用所缺的信息。

---

## 8. 不变量（可抄进头注释）

1. **提交**：`sq_lock` 内先置 `flying_slots`，在门铃之前复位完成字为哨兵；门铃是唯一的分界线。
2. **完成**：只有中断 handler（`SRC=DEVICE`）与注入者（`SRC=HOST_ABORT_*`）写非哨兵值；
   `SRC=0` 永不写出，`[63:19]` 恒 0。
3. **消费**：`w == 哨兵` = 未完成；否则先看 SRC，`SRC != DEVICE` 时不解释 STATUS、不读 `cqe_spcify`；
   `w == 0` 视为编程错误。
4. **注入**：只在 §7.1 的停止判据之后执行；完成字最后写。

---

## 9. 消费者契约（忠实透传 SRC）

生产者按 §4 写；消费者**不许把"被赶走"折叠成"设备报错"或"超时"**。
SRC 是驱动内部语言，必须原样带到两个消费面：`command_result_t`（内核命令路径）
与 `piece::st/detail`（块层路径）。

### 9.1 `command_result_t` 扩展

现有布局（`base.h`）：

```
cmd_spcify [63:0] / result_type [67:64] / reserved [68:112] / status [113:127]
```

扩展后：

| 字段 | 位 | 说明 |
|---|---|---|
| `cmd_spcify` | `[63:0]` | 不变 |
| `result_type` | `[67:64]` | 追加 `host_abort = 3`（0=executed / 1=timeout / 2=not_success_errno） |
| `src` | `[71:68]` | **新增 4 位**：SRC 原文（0=INVALID / 1=DEVICE / 2=OFFLINE / 3=TIMEOUT） |
| `reserved` | `[112:72]` | 41 位 |
| `status` | `[127:113]` | 不变（15 位；仅 `src == DEVICE` 或 `result_type == command_executed` 时有效） |

**为什么 `src` 单独一段，不塞进 `result_type`**：`result_type` 回答"这张结果单属于哪一类"，
`src` 回答"谁终结了这笔命令"，两者正交——将来若出现 `SRC=FAULT_INJECT`，它仍然是
`result_type=host_abort`，不会因为新增来源而再改一次枚举。忠实透传 = 上游拿到什么就回什么。

> `src` 落在 `[71:68]`，对应 CQE DW2 的 `[7:4]`（SQ Head Pointer 高 4 位）。驱动从未使用
> SQHD，写入 `src` 只覆盖这一小段，不影响 DW2 的 SQID/低 12 位 SQHD。

> 落地时同一 commit 修正 `Docs/Drivers/NVMe/command_result_discipline.md` 的字段表：
> 该文现写 `status [126:112]`，与实际位段 `[127:113]` 差 1；本草案按实际代码为准。

### 9.2 映射表（`cmd_submit_and_process`）

| 完成字 | `result_type` | `src` | `status` | `cmd_spcify` |
|---|---|---|---|---|
| `SRC=DEVICE` | `command_executed` | `DEVICE` | CQE DW3[31:17] | 按 §5 白名单决定是否填 |
| `SRC=HOST_ABORT_*` | `host_abort` | SRC 原文 | 0（不解释） | 0 |
| 本地未提交 | `not_success_errno` | `INVALID` | 0 | `err_fields.err` 负 errno |

调用方判据仍只有一条：`result_type != command_executed` 即失败；
需要知道"为什么"时再读 `src`。**不允许**用 `status` 区分主机中止（它没有意义）。

### 9.3 块层映射（`NVMe_gendisk::try_reap`）

`piece::detail` 是 `uint16_t`，而设备 status 只有 15 位——bit15 天然空着，用它区分来源：

| `detail` | 含义 |
|---|---|
| `bit15 = 0` | 设备原生 15 位 status（与现在完全一致，零语义变化） |
| `bit15 = 1` | 主机注入：`[3:0] = SRC`，其余位 0 |

`p.st` 的映射：

| 完成字 | `p.st` |
|---|---|
| `SRC=DEVICE` | `NVMe::status::is_error(status) ? io_error : ok` |
| `SRC=HOST_ABORT_*` | `kblk::status::aborted`（新增枚举值，追加在末尾） |
| `SRC=INVALID` | `io_error`（编程错误；`detail = 0x8000`，日志能一眼看出） |

`kblk::status` 追加 `aborted`，同步 `src/block/kblk_status.cpp` 的 `status_name`。
语义 = **"被控制器拆除流程中止，不是设备报错"**。这样 `bio::wait()` 的返回值
（`b.result_`，首错保留）本身就能带出"成功 / 设备失败 / 被中止"三态，
不需要调用方再扫 `piece[]`。

### 9.4 `wait_one` 的基类签名（建议不改，待拍板）

现状：`virtual void wait_one(bio&, uint32_t cid) = 0;`。

**建议保持 `void`。** 证据在泵循环（`src/block/kblk_gendisk_pump.cpp:28-49`）：

```
每轮顶部：对全部片 try_reap → p.st/detail → b.result_（首错保留）
wait_one 只负责"睡到至少一片结案"，醒来后必定回到同一套全量 try_reap
```

因此状态永远由 `try_reap` 收，`wait_one` 即便返回状态也只是一份冗余副本：

- 注入唤醒 → `try_reap` 读 `SRC` → `p.st = aborted` → 进 `b.result_`；
- 伪唤醒 → 本轮 `try_reap` 全 false → 重判继续睡（返回值本来就无意义）；
- 队列已删 → `try_reap` 走 `num_of_entries == 0` 分支直接结案 `io_error`，不会卡住。

**若设计方仍要求返回值**，最小改法与其代价：

| 项 | 内容 |
|---|---|
| 签名 | `virtual kblk::status wait_one(bio&, uint32_t cid) = 0;` |
| 语义 | 只能是"本次唤醒观测到的该片结果"，且**必须与随后 `try_reap` 一致**，否则出现第二个状态源 |
| 波及 | `block_device.hpp` 契约、`nvme_gendisk.h/.cpp`、`tests/host/kblk_fake_disk.h`、pump 两个调用点 |
| 收益 | 0（pump 仍必须全量 reap 才能 `release_cmd`、释放驱动槽位） |

真正的例外不是签名，而是**等待本身可能不该发生**：`wait_one` 进入前可以检查
`ctrl_->state`（UNINIT/SHUTDOWN 直接返回），防止控制器已被拆掉时还去解引用 `sqs`。
这是驱动内部实现，不需要改基类。

### 9.5 旧 BlockDevice 同步路径：整条删除，不是补判据

`cmd_submit_and_process` 的旧消费者（`io_rwc.cpp` / `io_fdw.cpp` 的 static
read/write/flush/discard/write_zero/compare，以及 `NSs[]` + `BlockDeviceOps`）
**整体连根拔起**，不作为"补结果判据"的对象。依据：

- `get_namespaces()` 全仓零调用；唯一活着的块路径是 `kblk::gendisk`（kshell `blk`、
  gpt、swap 都走它）；
- 旧路径本来就丢弃返回值（`io_rwc.cpp:116/210/270`、`io_fdw.cpp:49`），
  且 `io_fdw.cpp` 里 `fdw_result_rc()` 去读一个永远不会拿到的 CQE——
  它已经是死代码，不是"待修的消费者"；
- 留着它只会让"忠实透传 SRC"多出四个必然写错的点。

删除面（同一 refactor commit，与完成字改动分离）：

| 文件 | 删除内容 |
|---|---|
| `io_rwc.cpp` | `read` / `write` / `compare` + 三个 `*_param_error` helper |
| `io_fdw.cpp` | `flush` / `write_zero` / `discard` + helper（整文件） |
| `NVMe_init_and_shutdown.cpp` | `nvme_read_op/write_op/flush_op/discard_op` 包装、`NSs` 分配/填充/释放 |
| `NVMe_surface.h` | static `read/write/flush/discard/write_zero/compare` 声明、`get_namespaces()`、`NSs` |
| `base.h` | `NVMe_device_private_v2` |
| `NVMe_interrupts.cpp` / `NVMe_surface.h` | `asynchronized_cmd_submit()`（全仓零调用，旧同步路径的遗留薄壳） |
| `src/include/block_device.h` | 只剩 `NVMe_surface.h` 引用；删完即成孤儿文件（`pbuf_t` / `LBA_interval_t` / `BlockDeviceOps` 一并消失） |

保留：`NS_count`（`blk list` 用它枚举 gendisk，语义改成"gendisk 数量"）。

**接受的代价**：`discard / write_zeroes / compare` 在新 gendisk 路径实现之前没有驱动实现。
今天 gendisk 路径对这三者本来就返回 `rejected`，所以线上能力零变化；
只是"已实现但不可达"的代码归零。

剩下两处仍忽略返回值的 admin 调用点——`NVMe_init_and_shutdown.cpp:206`（HMB disable）与
`io_queue_cmd.cpp:155/182`（Delete I/O SQ/CQ）——**不靠闸门解决**：它们本来就要在
OFFLINING/SHUTTING_DOWN 里跑。要做的是把失败汇总进 offline 的返回码（`ctrl_lifecycle_draft.md` §5 / §10 所述旧 reason 已退役），属于 lifecycle 的账。

### 9.6 闸门只作用于 I/O 队列（qid != 0）

管理命令**不设闸门**。用队列号而不是 `submit_ctx_t` 表达这条规则：

```cpp
spinlock_interrupt_about_guard l(sq.sq_lock);
if (qid >= sq_count) return false;                       // 不存在/未创建的队列
if (qid != 0 && load_state(&state) != NVMe::CTRL_READY)
    return false;                                        // 外部 I/O 闸门
```

理由：

- 需要防的是**多线程外部 I/O 与拆除并发**（块层提交者），而它只走 qid ≥ 1；
- qid 0 的调用者天然只有两类：初始化/拆除线程（ENABLING / OFFLINING / SHUTTING_DOWN 的
  lifecycle 命令）与 kshell 诊断。管理队列本身就是"阻塞提交 + 每 SQ 等待队列"的串行资源，
  并发管理命令不会破坏队列结构；
- 用 qid 判定就不必把 ctx 参数穿过 `io_queue_free → delete_io_sq/delete_io_cq →
  cmd_submit_and_process` 整条链，签名零改动；
- `ENABLING` 因此天然满足"管理命令放行"（对应状态机里的 `external ✗ / lifecycle ✓`）。

删除旧路径（§9.5）之后结构更干净：**`cmd_submit_and_process` 只剩 qid 0 的调用者**
（Identify / Create-Delete Queue / Set Features / HMB），I/O 一律走
`try_cmd_submit` + 每 SQ 等待队列。于是闸门就是 `try_cmd_submit` 里的一个分支，
`cmd_submit_and_process` 甚至可以加一条 `qid == 0` 断言，防止将来有人拿它绕闸门。

要写死的不变量：**非 READY 状态下只允许初始化/拆除线程提交管理命令**；
外部管理诊断（kshell）与拆除的串行化由命令层保证（单线程 console + offline 同步阻塞），
驱动不代偿。若将来出现并发管理诊断，再在诊断入口加状态检查，不动 `try_cmd_submit`。

---

## 10. 未决项

1. **§9.4 `wait_one` 是否加返回值**：建议保持 `void`（证据见该节）；若设计方要求，按该表执行。
2. 阶段 2 是否真的收窄 `complete_commands_bank`（先跑阶段 1，用 CI 的完成计数验证收益再决定）。
3. `SRC` 4~15 的语义编排（后续命令/路径需要时由设计方追加）。
4. **不引入 epoch / seq**：当前槽位归属由 `flying_slots` 唯一确定，
   且提交时复位完成字发生在门铃之前，因此"上一 incarnation 的完成字被误读"不成立；
   若将来出现"槽位在等待者收尸前被复用"的新路径，再补 epoch（追加在 `[63:19]` 即可，向后兼容）。

---

## 11. 建议的 commit 序列

1. `nvme: 删除旧 BlockDevice 同步路径（io_rwc / io_fdw / NSs / block_device.h）`
   （纯删除，不改行为：活路径只剩 kblk::gendisk；`discard/wz/compare` 线上本来就 rejected）
2. `nvme: SQ 完成字携带 status/SRC，读侧改为从完成字解码`（阶段 1；`cqe_spcify` 照旧 16 字节写入）
3. `nvme: command_result_t 增加 src/host_abort，块层增加 status::aborted`
   （同 commit 修 `command_result_discipline.md` 的字段表）
4. `nvme: cqe_spcify 按 opcode 白名单落盘`（阶段 2，可选）
5. `nvme: offline/shutdown 排空注入 SRC=HOST_ABORT_*`（依赖 2、3，与 `ctrl_lifecycle_draft.md` 的 A5 同 commit 更新）

第 1~3 跳不引入新锁、不改锁序，`Docs/LockDiscipline.md` 无需同步；
第 5 跳若新增临界区（注入扫描），必须同 commit 更新该档案。

---

## 12. 本草案不改什么

- `block_if_equal` / `yield.asm` / 调度器 ABI：谓词仍是"与哨兵等值比较"，一行不动；
- `NVMe::entry_block_token = ~0ull` 保留，语义从"在飞标记"扩大为"在飞标记 + 非法完成字的分界"；
- `flying_slots` 的置位/清零时机与 `release_cmd` 契约不变；
- AER 路径不变（不走 `flying_slots` / 完成字）；其 DW0 解码问题（AET 位域，`NVMe_interrupts.cpp`
  的 `cmd_spcify & 0xFF`）属另一笔，不在本草案范围内。
