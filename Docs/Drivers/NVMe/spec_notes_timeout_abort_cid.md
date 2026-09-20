# NVMe 规范判据 — 超时归因 / Abort 边界 / CID 语义（0921 研究纪要）

> **锚点**：`NVMe 规范判据`
> **性质**：研究纪要 / 设计判据。把 0921 会话里翻规范翻出来的"脏活累活"沉淀下来，
> 方便日后复习、复用，避免重新翻规范、重新踩坑。
> **双源依据**：
> - 规范：`~/Documents/05-硬件与OS规范/NVMe/NVM-Express-Base-Specification-Revision-2.2-2025.03.11-Ratified-1.pdf`（下称 Base 2.2）
> - 本仓源码：`src/arch/x86_64/core_hardwares/NVMe/`、`src/include/arch/x86_64/core_hardwares/NVMe/`
> **关联**：`audit_2026-09-20_submit_complete_path.md`（问题清单）、`linux_error_degradation_reference.md`（Linux 降级对照）、`command_result_discipline.md`（内部语义）

---

## 0. 三条判据速览（先看这个）

| # | 判据 | 一句话 |
|---|---|---|
| A | **CID 是标签，不是槽位** | 规范只要求「同一 SQ 内在飞命令不重号」，`cid=slot_index` 是我们的实现约定，不是义务 |
| B | **超时能区分一半** | 「丢中断 vs 其他」「送达 vs 未送达」可确证；「设备慢 vs 设备卡死」**原理上分不开** |
| C | **Abort 是 Admin 命令** | 只能发 Admin SQ（可指名 I/O 队列）；**绝不能塞进 I/O 队列**（opcode 08h 在 NVM CS 里是 Write Zeroes） |

---

## 1. CID 语义：标签，不是槽位

### 1.1 规范定性（Base 2.2）

- **Fig.91（Command Dword 0, bit 31:16）**：*"Command Identifier (CID): This field specifies a unique
  identifier for the command **when combined with the Submission Queue identifier**."*
  → 唯一性范围 = **每个 SQ**，不是全局。
- **Fig.98（CQE DW3, bit 15:00）**：*"The combination of the **SQ Identifier and Command Identifier**
  uniquely identifies the command that is being completed. The maximum number of requests outstanding
  for a Submission Queue at one time is 65,535."*
  → CID 是 16 位、**主机自选**、设备**原样回填**的标签。
- **Fig.97（CQE DW2, bit 31:16, SQID）**：多 SQ 共用一个 CQ 时，靠 `SQID + CID` 配对。
- 两条硬约束：
  1. **`FFFFh` 不可用** —— Error Information log 用它表示"该错误不关联任何命令"；
  2. **同一 SQ 在飞命令之间不得重号** —— 否则可能返回 `Command ID Conflict`（通用状态 03h，且"查多少个算冲突"是实现相关）。

**结论：规范对「CID 是否等于槽位索引」零要求。** `cid = tail_idx` 是我们为了 O(1) 索引
`complete_commands_bank[cid]` / `flying_slots[cid]` 定的**内部约定**。

### 1.2 AER 为什么必须解耦（三原因，各管一件事）

本仓实现：`cid = AER_base_cid + aer_index`（`AER_base_cid = 0xf000`，`NVMe_surface.h:156`），
而 **SQ 槽位仍是 `tail_idx`**（写入位置与 CID 已经解耦）。三个原因：

1. **怕数组越界**：`complete_commands_bank[]` 只有 `DEFAULT_IO_SQ_ENTRY_COUNT = 256` 项。
   AER 若走普通 CID 语义、被当作索引访问 `bank[]`，直接灾难性越界。
   所以中断路径**先按 CID 段分流**，再碰数组：
   ```cpp
   if (cmd_id >= AER_base_cid) { ...aer_handle_*... }   // 高位段：不进 bank[]
   else { sqs[sq_id].complete_commands_bank[cmd_id] = entry; }
   ```
   高位 CID 段就是这个**分流开关**。
2. **语义根本不同**：AER 是**长寿/挂起**命令（提交后一直挂着，直到设备有事件才完成），没有"结果"
   要收，套不进"提交 → 阻塞等 → `bank[cid]` 收结果"的同步范式。
3. **防重号**：AER 与普通管理命令**共用 admin SQ（qid=0）**，若 AER 用 slot 索引会撞 CID →
   `Command ID Conflict`。用一段**专用高位区**把两者隔开。

### 1.3 事实清单（源码现状）

| 项 | 值 / 状态 |
|---|---|
| `AER_base_cid` | `0xf000`（`NVMe_surface.h:156`） |
| `AER_batch_size` | `16`（写死常量；`0xf000+16=0xf00f`，离保留值 `0xFFFF` 尚远，安全） |
| `aer_submit()` 调用点 | **无**（全仓只有定义 + 注释，链未接） |
| `start_poll_thread()` | stub |
| **AERL 读取** | **未读**（见 1.4） |

### 1.4 规范对 AER 数量的约束

- **AERL**（Identify Controller **字节 259**）：**并发在飞 AER 上限**，0-based；规范**建议至少支持 4 条**。
- 超限 → `Asynchronous Event Request Limit Exceeded`（命令专用状态 **05h**）。
- 接 AER 时的纪律：
  - **读 AERL** 定在飞上限，**别写死 16**；
  - 完成一个事件后**重新武装**（AER 被消费，不补就收不到后续事件；同类型事件在 host 清之前会被 mask）；
  - CID 段要留够且**不踩 `0xFFFF`**。

### 1.5 纪律（建议写进头文件注释）

- **解耦必须成对**：既然 CID 不再是索引，**所有"拿 CID 当数组/位图下标"的地方都必须先甄别 CID 段**。
  目前 `bank[cmd_id]` 只在 `else` 分支（已分流，对）；但 `flying_slots[cid]` / `release_cmd`
  只覆盖 256 槽，AER 绕过它们**目前是注释声明的有意行为** → 升格为纪律，防止将来在 AER 路径误调
  `release_cmd` 越界。

---

## 2. 完成谓词与 CID 槽位复用（`complete_commands_bank`）

### 2.1 现状：同 64 位双重语义

`complete_commands_bank[cid]` 是**裸 CQE（16 B）**，其**头 64 位 `cmd_spcify` 被复用为 block token**：

- **提交**（`asynchronized_cmd_submit`）：`bank[cid].fields.cmd_spcify = entry_block_token`（`~0ull` 哨兵）；
- **完成**（`cq_interrupt_handler`）：`bank[cmd_id] = entry` 整条 CQE 覆写 → `cmd_spcify` 变回真实 payload；
- **等待**（`cmd_submit_and_process`）：`block_if_equal(qid, &bank[cid].fields.cmd_spcify, entry_block_token)`
  —— 谓词就是「该字段是否仍 == `~0ull`」。

`block_if_equal`（`kthread_interfaces.cpp:425`）里 `if (*check_address == block_token)` 比的就是**CQE payload 本身**。

### 2.2 判据：这是"偶然复杂度"，须整改

- **有干净设计被塌缩**：`NVMe_surface.h:37` 仍留着 `sq_rq_t { complete_command_common sq_entry; uint64_t block_token; }`
  ——「谓词与 payload 分离」的形态曾存在，但**是死代码**（全仓无使用）。当初为省内存而复用，换来维护性拉胯。
- **三条衍生问题**（与审计 0920 同源）：
  1. **哨兵别名（latent）**：合法 CQE 的 `cmd_spcify == 0xFFFF_FFFF_FFFF_FFFF` 时无法与"在飞"区分
     （现命令打不到，但把哨兵塞进数据字段本身是隐患）。
  2. **§1 伪唤醒**：谓词 == payload，广播唤醒后 payload 未变即"未完成" → 必须重判（不是写法啰嗦，是数据结构决定的）。
  3. **§3 二次无锁读**：完成路径 `ksystemramcpy(&bank[cid], &r, 16)` 在 `sq_lock` 外重读整条 16 B，
     而中断是**在 `cq_wq_lock` 内、不持 `sq_lock`**写 `bank[]` → 无同步读（x86 对齐 64 位不撕裂，但缺屏障）。

### 2.3 整改方向（低成本解耦）

- 给每个 slot 加独立 `bool done`（≈1 B/slot，256 B/SQ）；或
- 复活 `sq_rq_t` 的独立 `block_token`（+8 B/slot = 2 KB/SQ，可忽略）。
- 约束：`block_if_equal` 原语比较「某地址 == 某 64 位 token」，故谓词须是**可比较的 64 位位置**
  （用 bool done 的话，原语要改成 bool 比较，或拿 64 位 done 计数器当谓词）。

---

## 3. 超时归因判定树

### 3.1 规范的三个定义（Base 2.2 §3.3.1 / §4.2）

- **submitted** = *host 写了 SQ Tail Doorbell*（**我们的动作，设备无回执**）。
- **consumed** = *有 CQE 报告 SQ Head Pointer 越过了该 slot*，且原文强调
  *"A new SQHD value indicates that submission queue entries have been consumed, **but does not indicate
  either execution or completion** of any command."*
- **posted** = *控制器写 CQE 并反转 Phase Tag（P）位*；host 检查 CQ 内存里的 P 位判有无新 CQE。

→ 两个**互相独立**的信号：**P 位 = 完成了没；SQHD = 送到了没（是否被消费）**。

### 3.2 判定树（按成本从低到高）

1. **直接 poll CQ（查 P 位）** → 发现 CQE = **丢中断**。确证，且顺手补收。最常见、最便宜、**应无条件做**。
2. **无 CQE → 看同队列最近 CQE 的 SQHD：**
   - SQHD **越过**本 cid → 已被消费（**送达了**）。命令在设备手里没完成 → 只能归入"设备慢 / 卡"。
   - SQHD **没越过**本 cid → 未被消费 → 排队积压 / 尚未送达（**常非故障**）。
3. **读 CSTS**：`CFS=1` 或 `RDY=0` → 控制器级故障 = **设备不可信**，与"没送达"无关。
4. **整队完全静默**（再无 CQE、SQHD 冻结）→ 无法归因单条 → 按"控制器不可信"处理。

### 3.3 硬边界（必须承认）

**一旦被 consume，命令就是黑盒，直到完成 —— NVMe 没有"进度上报"。** 规范在 Abort 章节自己就承认命令
*"may be deeply queued"*。所以「已消费但未完成」这一支，**"设备很慢" 与 "设备卡死" 在单条命令层面不可判定**，
只能靠旁证：时间 + 其他命令/队列是否仍在流动。

### 3.4 "设备不可信 vs 设计 bug" —— 靠指纹，不靠猜

判据不是"超时本身"，而是**一致性**：

- **设备侧指纹**：SQHD 正常前进、phase 正常、CSTS 异常 / 全静默。
- **我们 bug 的指纹**：phase 错乱、**SQHD 回退**、CQE 对应陌生 CID、同一 slot 被消费两次、doorbell 写越界。
- → 工程落点：**加计数器**（phase 异常数、SQHD 回退数、未知 CID 数、超时按"未消费 / 已消费未完成"分类计数）。

---

## 4. Abort 命令的队列边界

### 4.1 Abort 只能发 Admin SQ（Base 2.2）

- **Fig.142**：`0000 10b 00b 08h → Abort`，属 **Admin Command Set**。
- **§2**（Figure 5 段）：*"Only commands that are part of the Admin Command Set or the Fabrics Command Set
  **may be submitted to the Admin Submission Queue**."*；I/O SQ 的定义是 *"used to submit I/O commands"*。
- **§5.1.1（p.170）**：*"Upon completion of the Abort command, the controller posts a completion queue entry
  to the **Admin Completion Queue**."*

Abort 可以 **target** I/O 队列上的命令，但**自身必须走 Admin 队列**，靠参数指名（**Fig.144**）：
```
CDW10[31:16] = CID    ← 要 abort 的命令 ID
CDW10[15:00] = SQID   ← 该命令所在 SQ（I/O SQ 亦可）
```
（Linux 同款：`cmd.abort.sqid = cpu_to_le16(nvmeq->qid)`，abort 发在 `admin_q`。）

### 4.2 🔴 红线：把 opcode 08h 塞进 I/O 队列 ≠ 报错

I/O SQ 上 ack 的是 **I/O Command Set**，其命令集由 NSID 选（*"the I/O Command Set with which a
submission queue entry is associated is determined by the NSID field"*）。在 **NVM Command Set 中 `08h` = Write Zeroes**
（该 opcode 表在 NVM Command Set 子规范，Base 未列；**引用前需对该子规范核实**）。
而 Abort 的 `CDW10[15:00]`（SQID，小数值）会被当 **Write Zeroes 的 Starting LBA** → **静默写零**。
→ **绝不复用 I/O 提交路径塞 admin opcode**。此条进纪律。

### 4.3 正门替代（要"abort 一整队"时）

1. **Cancel 命令（§7.1, p.456）** —— **发在目标 I/O SQ 自己身上**，`Cancel Action = Multiple Command Cancel`
   + `NSID = FFFFFFFFh` 可一次 cancel 该队多条。**可选**命令；支持性查 *Commands Supported and Effects* log page。
2. **Delete 再 Create I/O SQ（§3.3.1.3）** —— 删队成功即代表该队命令全部完成/abort，然后重建。重，但无条件可用。

### 4.4 对我们的取向

**超时不发 Abort。** 它必须落到共享的 `admin qid=0`，而该队列本身可能就是卡住的那个 → 超时路径抢 admin 队列 = 自锁。
Linux 正用一条规则绕开：**admin 队列超时 → 不 abort，直接 reset**（`pci.c:1948` `if (!nvmeq->qid || ...) goto disable`）。
最小安全网：**超时 → 补轮询一次 → 仍无果即升级为"控制器不可信"**，压根不需要命令级 Abort。

---

## 5. 信任边界清单（设备写的字段 → 必须校验/归一化）

| 字段来源 | 风险 | 处置 |
|---|---|---|
| CQE 的 `cmd_id` → `bank[cmd_id]` | 只查了 `>= AER_base_cid`，**无上界**；`cmd_id ∈ [256, 0xEFFF]` 即 **OOB 写** | 加归一化/上界校验（与审计 §2 齐做） |
| `cmd_spcify` 作哨兵 | 合法值与哨兵 `~0ull` 可能别名 | 谓词与 payload 解耦（见 §2.3） |
| 往**已满 SQ** 写 tail doorbell | 规范（§3.3.1）：若有 AER 挂起，回 **`Invalid Doorbell Write Value`** 并**删除重建该队列** | queue-full **禁止静默覆盖**（审计 §2） |
| CQ 的 phase 位 | 依赖 device 正常翻转；错乱 = 我们的 bug 指纹之一 | 计数告警 |

---

## 6. 落地清单（与其它文档对齐）

- [ ] **止血（审计 §2/§3）**：超时 `release_cmd`；queue-full 禁止静默覆盖；消二次无锁读。
- [ ] **谓词解耦（本文 §2.3）**：`done`/`block_token` 独立出来。
- [ ] **超时归因（本文 §3）**：超时先 poll CQ（P 位）+ 读 CSTS + 记 SQHD 分类；加异常计数器。
- [ ] **超时基准首睡定死**（现重判循环每次重睡刷新 5 s，判据失真）。
- [ ] **AER 接线（本文 §1）**：读 AERL 定上限；完成即重新武装；`aer_submit` 目前无调用点。
- [ ] **红线入纪律（本文 §4.2）**：admin opcode 不进 I/O SQ；超时不发 Abort。
- [ ] **信任边界校验（本文 §5）**：`cmd_id` 上界归一化。

---

## 7. 关联

- 问题清单：`audit_2026-09-20_submit_complete_path.md`
- Linux 降级对照：`linux_error_degradation_reference.md`
- 内部语义：`command_result_discipline.md`
- 下层原语：`src/scheduler/bq_system.cpp`（`block_if_equal` / `pop_all` / `bq_flush_pending`）
- 规范：Base 2.2 → Fig.91 / Fig.97 / Fig.98（CID、SQID、SQHD）；§3.3.1（submitted/consumed/posted、
  Invalid Doorbell Write Value）；§4.2（Phase Tag）；§5.1.1 + Fig.142/144（Abort）；§7.1（Cancel）；
  §3.3.1.3（Delete+Create SQ）；Identify Controller 字节 259（AERL）
