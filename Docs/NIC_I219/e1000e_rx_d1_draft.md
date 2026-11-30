# e1000e RX D1（R2）— 命令面 / 实体交互 / 实验设计 draft

> 状态：**草案（draft），待设计方审核**。2026-11-30 建立；未过编译、未上机，随时可改。
> 定位：`e1000e_rx_stream_draft.md` 已完成它的历史使命——它是 **D0 的解决记录**
> （R0 / R0.5 / R0.6 / R1 判据核心全部在里面）。从本文起，**D1（R2）的命令面、
> 核心程序实体之间的交互、实验设计独立成文**；D1 落地后只把状态回填到 stream draft 的 §10 表。
> 输入（不改动，只引用）：
> - `e1000e_rx_stream_draft.md` §0 设计方裁定、§1 硬件口径、§2 两个环、§3 ISR 顺序、
>   §4 arm/disarm、§5 分类与计数、§6 协商协议（R3）、§7 测试线程（R3）、§8 位图（R3）；
> - `e1000e_rx_d0_draft.md`（D0 实验设计，已收口）；
> - `Docs/r8169/rx_delivery_draft.md`（RX = 发布/订阅，不是 TX 的 token 模型）；
> - `Docs/ravenfs/spdb_memdump_draft.md` §2（SpDB 12 B 头形状）。

---

## 0. 一句话

**D1 = 把 RX 从「作业线程紧轮询描述符环」改成「ISR 收帧 → 分类 → 拷贝进 SPSC 槽环」，
作业线程改为紧轮询槽环消费。** 不加唤醒、不加协商协议、不加位图、不加 rxtest 生命周期。

D1 只回答三个问题（对应 stream draft §10 的 R2 判据）：

1. RX 中断真的能起来，且中断计数与收包计数自洽；
2. 槽环满（`dropped > 0`）时 `RDT` 照常前进——交还与丢弃解耦，整条 RX 不停摆；
3. arm/disarm 在 ISR 飞行时没有 UAF，也没有「ISR 出口把刚 disarm 的 RX 中断重新打开」。

### 0.1 已确认裁定（2026-11-30）

设计方对 `var/e1000e_rx_d1_and_d2_fake_code.txt` 的口径，先锁这三条：

1. **拷贝模型（拍板）**：RX ISR 做的是 **RX ring → spdb_buff 的拷贝**。
   - 硬件 RX 描述符环保持 256 槽、缓冲地址**值**恒定，由 ISR 推 `RDT`；
     注意：描述符里的 `buffer_addr` 字段会被硬件写回覆盖，ISR 交还前
     必须重填（2026-11-30 压测定位，见 §14）；
   - `spdb_buff` 是**独立的** CPU 内存槽环：`slot_meta[]`（长度等）+ `slot_buf[]`（16 KiB/槽）两套数组，**不是**硬件 RX 描述符数组；
   - 因此"槽满丢帧"只丢 spdb 槽，不消耗硬件描述符——交还与丢弃解耦成立。
2. **控制帧（暂定格式）**：SUT `arm` 完成后**发一条 SpDB 帧**通知 tester 开始；格式见 §6.3。
   tester 端程序写在 `real_mechain_test`，用 agent 的免密特权账户驱动（AF_PACKET 原始 L2），
   到时候按 §6.3 实现即可；本轮不冻结线上格式。
3. **范围修正（设计方口径）**：D1 实验本身就带 `limit` + seq 位图（你的 `SUT_thread` 伪代码），
   所以**位图/缺号计数进入 D1**，不再整体推迟到 R3。R3 保留的是完整协商、
   `rx_end` 自报与 `sent/GPRC/received` 三方对账。
4. **命令名（拍板）**：`e1000e rx_d1 <args>`（§6.1）。
5. **位图预算上限 64M**：`limit ≤ 64 MiB 位`（= 8 MiB 位图），超限直接拒绝命令。
6. **D1 消费者 = 睡眠轮询**：每轮 `kthread_sleep(500)`（名义 µs，实际唤醒粒度 ~20 ms）；
   **两次收割无新帧 = 断联，提前返回失败**（`disconnect = 1`，§4.5）。
   首帧到达后才启用该判据；`received == limit` 的完成判定优先。
   「kshell 观测到超时」作为兜底失败路径保留，先按设计方口径赌一把（2026-11-30）。
7. **arm/disarm 与 `rx_mask_lock` 是 D1/D2 实验期的临时逻辑（拍板）**：
   - `online` / `offline` **不改**去调用 `rx_arm`；`rx_arm`/`rx_disarm` 只由 `rx_d1` 测试作业调用；
   - 锁本身仍必须放在设备对象里（ISR 出口要取同一把锁，测试侧无法单独持有）；
     但它的**归属是临时的**：D1/D2 压测通过后才把 `rx_arm` 收编进 `online`，
     届时再决定锁是否转正/改名；
   - `spdb_buff` 同样按测试脚手架生命周期管理，不收编进设备对象（正式 RX 投递另议）。

---

## 1. D1 的边界

### 1.1 做

| # | 内容 | 依据 |
|---|---|---|
| 1 | `IMS` 单写者修复（`ims_armed_` 成为唯一真值源） | stream draft §4.2，**必须先于任何 RX 位进 IMS** |
| 2 | ISR 增加 `RXT0` / `RXDMT0` 原因，调 `rx_drain()` | §3 |
| 3 | `rx_drain()`：扫 DD → 校验 → 分类 → 拷槽环 → 推 `RDT` | §3.1 |
| 4 | SpDB 槽环（1024 槽，SPSC，自旋锁，ISR 单生产者 / 作业线程单消费者） | §2.2 |
| 5 | 分类计数（ARP / IPv4 / IPv6 / SpDB / other / vlan_seen）与帧级丢弃计数 | §5 |
| 6 | 消费者**紧轮询**（不唤醒、`consumer` 恒 null） | §3.2 D1、§7.1 |
| 7 | 新的 kshell 命令 + 作业体 + 报告行 | 本文 §6 |
| 8 | 实验矩阵与脚本 | 本文 §10 |

### 1.2 不做（留给 D2 / R3，别顺手引入）

- ❌ `block_if_equal_slot` 唤醒、心跳 deadline（D2，§9.3 表）
- ❌ 完整协商协议（`rx_end`、多流、数量确认/重传）与 `sent/GPRC/received` 三方对账（R3）
  —— D1 只实现**最小控制帧 `rx_req`**（§6.3，格式暂定），并自带位图判到达
- ❌ `rxtest start/status/stop` 三命令（R3；D1 用独立测试命令，见 §6.1）
- ❌ 时间戳、VLAN 剥离、校验和卸载、IP 解析、ARP 应答（§5.1 边界）
- ❌ 每任务时间片 / 调度器改动（裁定 13）

> 注：位图与缺号计数**属于 D1**（设计方口径），不在上面的 ❌ 之列。

---

## 2. 现状（D1 的起点，代码事实）

| 文件 | 现状 | D1 要变成 |
|---|---|---|
| `device_v1_rx.cpp::rx_service()` | 在**调用线程**里扫环：计数/取样 → 清 DD → 推 `RDT`；不分类、不拷贝 | 拆出 `rx_drain()`（可在 ISR 调）：分类 + 槽环发布；取样逻辑保留（D0 取证/回归仍要） |
| `device_v1_rx.cpp::rx_setup/teardown` | 建/拆 256 × buf 环；`SECRC=1`（只剥 FCS，不保证丢坏帧）；`RDTR/RADV=0`；`RXCSUM=0` | 增加「中断 arm/disarm 段」与槽环指针的发布/摘除；环本体不变 |
| `device_v1_isr.cpp::on_interrupt()` | `ICR` 读一次；只认 `TXDW`；出口**无条件** `write(IMS, ims_armed_)`；未处理位**永久** `IMC` | `handled = TXDW | (armed ? RXT0\|RXDMT0 : 0)`；RX 位不进「永久摘除」集合；`ims_armed_` 由 arm/disarm 在锁内改，ISR 只写当前值 |
| `device_v1_isr.cpp::isr_setup()` | `ims_armed_ = TXDW` 常量 | 初值仍是 `TXDW`；RX 位在 `rx_arm()` 时 OR 进去 |
| `e1000e_kshell_rx.cpp` | `e1000e rx [ms] [buf]` 作业体里紧轮询 `rx_service()` | 保留不动（D0 回归工具）；新增 D1 作业体与命令 |
| `e1000e_kshell_internal.hpp` `job_kind_t` | `none/online/tx/txhold/hello/burst/rx` | 加 `rx_d1` |
| `device_v1_lifecycle.cpp` `online` / `offline` | `online` 只到 `tx_ready`，不碰 RX；`offline` 里有一句防御性 `if (rx_.state == ready) rx_teardown()` | **D1/D2 期间不改**：arm/disarm 只由测试作业调用；那句防御性 teardown 暂时保留为安全网，收编 `online` 后才成为正式 disarm |
| `Docs/LockDiscipline.md` | e1000e 只登记 `g_job_lock` / `g_job_log.lock` | 新增槽环锁与 IMS 锁两行（§5），IMS 锁标「临时」 |
| 槽环 | **不存在** | 新增 `spdb_slot_ring`（CPU 内存，非 DMA） |

现状里还有一个**已知未定位**的现象要带进 D1 判据：同一 `online` 内连续两个 RX 窗口，
第二窗可能读到缓冲金丝雀 `0xA5`（硬件报 `DD`/长度、MAC 也计数，但数据没落进我们读的页）。
现有绕法是每窗前 `offline` + `online`；D1 **必须保留 `buf_pa == ring0.buffer_addr` 自证行**，
把「描述符指向别处」与「硬件报完成但没写数据」分开（stream draft 第七轮）。

---

## 3. 核心程序实体

| # | 实体 | 所在 | 职责 | 并发角色 |
|---|---|---|---|---|
| E1 | `e1000e_device_v1_t` | `device_v1.hpp` | 描述符环、`RCTL`、`ims_armed_`、槽环指针、统计快照 | 被 arm/disarm（作业线程）与 ISR 共同访问，**共享状态靠 §5 的锁** |
| E2 | `on_interrupt()`（ISR 入口） | `device_v1_isr.cpp` | `ICR` 一次读 → 分原因 → `TXDW` 回收 / `RXT0\|RXDMT0` 调 `rx_drain` → 出口按 `ims_armed_` 重写 `IMS` | 中断上下文（IF=0） |
| E3 | `rx_drain()` | `device_v1_rx.cpp` | 扫 DD → `dma_rmb` → 长度/状态校验 → 分类 → 锁内写槽/推 `head` → 清 DD → 推 `RDT` | ISR 上下文；**唯一的槽环生产者** |
| E4 | `spdb_slot_ring` | 新头（`device_v1.hpp` 内嵌或独立 private 头） | 1024 槽、`stride`、`head/tail`、`dropped/oversize`、`consumer`（D1 恒 null）、`lock` | SPSC；锁见 §5 |
| E5 | 槽消费者（D1） | 新作业体 `rxirq_body()` | 紧轮询 `tail != head` → 取槽 → 校验 → 计数 → `tail++`；查 deadline/abort | 作业 kthread 单消费者 |
| E6 | `rx_arm()` / `rx_disarm()` | `device_v1_rx.cpp` | 分配槽环（失败=测试失败）→ 发布指针 → 环编程 → 置 `EN` → 锁内 OR `IMS`；反序拆除 + 有界等 in-flight + 10 ms | 作业线程（命令层不暴露 arm） |
| E7 | kshell 命令层 | `e1000e_kshell_rx.cpp` + `commands.cpp` | 参数校验、起作业、`status` 收割；**命令立即返回**（H1.5 作业模型） | shell 线程 |

> 实体边界一句话：**E6 是唯一的 arm/disarm 执行者，E3 是唯一的环读者/槽写者，
> E5 是唯一的槽读者，E2 是唯一改 `IMS` 出口值的地方。** 任何跨角色的读写都必须走 §5 的锁。

---

## 4. 实体交互（时序）

### 4.1 正常路径

```
kshell 线程                作业 kthread (E6/E5)               ISR (E2/E3)           硬件
    │  e1000e rxirq ...         │                                │                    │
    ├─ job_launch ─────────────►│                                │                    │
    │  立即返回 job id          ├─ rx_arm()                      │                    │
    │                           │   分配槽环/位图(无)/清计数       │                    │
    │                           │   RCTL &= ~EN；写环；RDT=255    │                    │
    │                           │   RCTL |= EN                   │                    │
    │                           │   锁内 ims_armed_ |= RXT0|RXDMT0├─ 帧到 ────────────►│
    │                           │   write(IMS)                   │                    │
    │                           │                                ├─ ICR 读一次          │
    │                           │                                ├─ rx_drain()          │
    │                           │                                │   扫 DD/分类/入槽    │
    │                           │                                │   RDT 前进           │
    │                           │◄──── 槽环 head 前进 ───────────┤                    │
    │                           ├─ 紧轮询 tail != head           │                    │
    │                           │   取槽/计数/tail++             │                    │
    │                           │   （每 4096 空轮 yield）        │                    │
    │                           ├─ deadline / abort              │                    │
    │                           ├─ rx_disarm()                   │                    │
    │                           │   RCTL &= ~EN                  │                    │
    │                           │   锁内清 RX 位 → IMC 对应位     │                    │
    │                           │   等 isr_inflight_==0（有界）   │                    │
    │                           │   等 10 ms（在飞 DMA 落地）     │                    │
    │                           │   清槽环指针；算报告            │                    │
    │                           │   释放槽环                     │                    │
    │                           └─ kthread_exit（作业 done）      │                    │
    │  e1000e status ──────────► 收割静态文本环 + 最近报告快照     │                    │
```

要点：

- **命令不阻塞**：arm/观察/disarm 全在作业线程里；shell 始终可用（H1.5）。
- **arm 必须在 `RDT` 填满之后、`EN` 置起之后再开 RX 中断**；ISR 早于环就绪是 UAF 的另一种形状。
- 观察窗口的 deadline **由作业线程自己持有**（stream draft §7.2）；D1 没有 `rx_end`，
  到点即 disarm，报告里 `end_received = 0`（这是 R3 才补的字段，D1 报告可以先不带）。

### 4.2 `rx_arm()` 的顺序（不可交换）

```
1. phase == tx_ready 检查
2. 分配槽环（stride × depth），失败 → 测试失败（不退化）
3. 锁: ring->stride/depth/head=tail=0/dropped=oversize=0；发布 ring 指针
4. 快照硬件计数（GPRC/MPC/RNBC/CRCERRS/RUC/ROC/ALGNERRC/RLEC/RXERRC/CEXTERR/FCRUC）
5. RCTL &= ~EN
6. RDBAL/RDBAH/RDLEN；RDH=0；首轮填 256 个 buffer_addr；之后每次
   `rx_drain` 处理完一个描述符都要重填该描述符的 `buffer_addr`
7. RDT = 255
8. RCTL |= EN（完整位见 stream draft §1.1）
9. 锁: ims_armed_ |= (RXT0|RXDMT0)；write(IMS, ims_armed_)
```

第 9 步为什么在最后：`EN` 之前开中断只会收到「上一任的残留原因」；
第 3 步槽环指针先发布，是因为 ISR 一旦起来就会往里写。

### 4.3 ISR

```
on_interrupt:
  irq_inflight++
  icr = read(ICR)                     // 一次读 = 应答 + 取原因
  if (icr & TXDW)   → reclaim_core()
  if (icr & (RXT0|RXDMT0)) → rx_drain()
  handled = TXDW | (ims_armed_ 含 RX 位 ? RXT0|RXDMT0 : 0)
  if (icr & ~handled) → 计数 + write(IMC, icr & ~handled)   // RX 位不得进这里
  锁: write(IMS, ims_armed_)          // 当前值，不是常量
  irq_inflight--
```

三条硬约束：

1. `ims_armed_` 是**唯一真值源**；ISR 出口只写当前值。现有「未处理位永久摘除」的
   可摘集合必须**排除** RX 位（否则第一次 ARM 后的 `RXDMT0` 被永久摘掉，RX 中断静默死亡）。
2. **出口写 `IMS` 与 arm/disarm 的掩码修改必须同锁**（§5 的 `rx_mask_lock`），
   否则 disarm 的 `IMC` 之后 ISR 出口可能把旧掩码写回去 → 环已释放在飞 → UAF（stream draft §4.2）。
3. `rx_drain()` 与出口的掩码写**不嵌套锁**：drain 释放槽环锁之后，才轮到出口取掩码锁。

### 4.4 `rx_drain()`（ISR 上下文）

```
for (i = next_to_clean; ; i = next(i)) {
    d = &ring[i];
    if (!(d.wb.upper.status_error & DD)) break;
    dma_rmb();                              // 先屏障，再读 status/length/数据
    len = d.wb.upper.length;
    st  = d.wb.upper.status_error;

    if (!(st & EOP))            { non_eop++; discarding = true; goto release; }
    if (st & RXDEXT_ERR_FRAME_ERR_MASK) { bad_frame++; goto release; }
    if (len < 60)               { runt++;    goto release; }
    if (len > kMaxL2)           { oversize++; goto release; }

    classify(frame)             // 纯 14 B：ARP / IPv4 / IPv6 / SpDB / other / vlan
    if (class != spdb) { 分类桶++; goto release; }   // v0：非 SpDB 只有计数，没有消费者
    // SpDB：
    if (len > ring->stride) { oversize_for_slot++; goto release; }
    锁: if (head - tail >= depth) { dropped++; }        // 丢最新，描述符照常交还
        else { 槽[head % depth] = {len, frame[0..len)}; head++; }
    解锁
release:
    d.wb.upper.status_error = 0;            // 先清 DD
    next_to_clean = next(i); last = i;
}
if (advanced) write(RDT, last);             // 每轮一次，不是每帧一次
```

硬规矩照抄 stream draft §3.1：坏帧绝不进槽；`!EOP` 进 `discarding` 直到下一个 EOP；
**交还与丢弃解耦**（槽满只跳过拷贝，`RDT` 照常前进）；一次中断可能完成多帧。

### 4.5 消费者（D1 作业线程，睡眠轮询）

D1 的消费循环是**睡眠轮询**（设计方口径 2026-11-30）：

```
empty = 0
armed_for_disconnect = false
while (now < deadline && received < limit) {
    got = 0
    while (tail != load(head)) {
        slot = ring[tail % depth]; tail++          // 锁内取元数据
        校验 magic/version/stream/op 与 len（§6.3）
        seq < id_limit ? 置位图 + received++ : out_of_range++
        重复 id → duplicate++（不改 received）
        got++
    }
    consumed += got

    if (received >= limit) break                   // 完成判定先于断联判定

    if (got > 0) {
        empty = 0
        armed_for_disconnect = true                // 首帧之后才启用断联判据
    } else if (armed_for_disconnect) {
        if (++empty >= 2) { disconnect = 1; break }// 两次收割无新帧 → 提前失败
    }
    kthread_sleep(500)                             // µs；实际唤醒粒度见下
    check abort
}
```

三条要点：

1. **「两次收割无新帧」= D1 的断联判据**：`empty >= 2` 即提前返回，报告 `disconnect = 1`。
   但它的**实际时间窗不是 1 ms**：`kthread_sleep` 吃微秒，可唤醒受心跳约束（20 ms 粒度），
   所以两次空收割 ≈ **40 ms**。
2. **断联判据只在首帧到达后启用**：否则 arm 之后、tester 还没开炮的那两轮会立刻误判。
3. **完成判定先于断联判定**：`received >= limit` 直接成功退出，避免「收满最后一帧后再睡一轮被判断联」。

> **速率前提（成立条件）**：断联判据要求 tester 的帧间隔远小于 40 ms。
> - 9 K 背靠背：线速间隔 ≈ 74 µs，40 ms 空窗 ≈ 540 帧未到 → 判断联成立；
> - tester 按 20 ms 间隔发包：40 ms 空窗只是正常两拍 → **会误判**；
> - ≥1000 pps（1 ms 间隔）：40 ms 空窗 ≈ 40 帧 → 判断联成立。
>
> 所以 D1 脚本必须让 tester **背靠背发**（不 pacing），或把 pacing 固定为 ≥1000 pps；
> 这一条写进 `rx_req` 的 tester 侧契约（§6.3）。64 B 高速时帧一直有，断联不会触发，
> 槽环溢出只会体现在位图缺号与 `dropped`（E3）。

D1 的「消费」做三件事：**把槽环腾出来**、**置位图**、**计数**。
字节级全帧比对不在 D1（属于更后面的判据），D1 只认「12 B 头合法且 seq 在范围内」。

### 4.6 `rx_disarm()` 的顺序（不可交换）

```
1. RCTL &= ~EN                            // 先停新 DMA
2. 锁: ims_armed_ &= ~(RXT0|RXDMT0)；write(IMS, ims_armed_)
3. write(IMC, RXT0|RXDMT0)                // 按位清，不动 TXDW
4. 等 isr_inflight_ == 0（有界，复用现有 5 ms）
5. 等 10 ms（Linux e1000e_down 口径：给在飞 DMA 落地）
6. 锁: 清槽环指针与 consumer；bump 一次发布游标（D2 用，D1 空操作）
7. 快照硬件计数，算 delta → 写报告
8. 释放槽环
```

第 4、5 步的顺序是 UAF 防护的核心：**先确认没有 ISR 还握着环，再等 DMA，
最后才摘指针/释放**。

---

## 5. 锁与共享状态

### 5.1 两把新锁（都在 device 内，都是叶锁）

| 锁 | 保护对象 | 谁取 | 取法 |
|---|---|---|---|
| `spdb_slot_ring::lock` | 槽内容、`head/tail`、`dropped/oversize`、`consumer` | ISR（`rx_drain`）与消费者（作业线程） | 消费者侧必须用**关中断版** guard（宪法 §3.3：先关中断再上锁）；ISR 侧 IF 已为 0 |
| `rx_mask_lock`（建议命名） | `ims_armed_` + `IMS` 写——arm/disarm 的掩码修改与 ISR 出口的 `IMS` 重写 | ISR 出口 / arm / disarm | 作业线程侧关中断版 guard |

**归属口径（2026-11-30 拍板）**：

- `rx_mask_lock` 与 `rx_arm/rx_disarm` 是 **D1/D2 实验期的临时逻辑**，`online/offline` 不调用它们；
- 锁**必须**放在设备对象里（ISR 出口要取同一把锁，测试侧无法单独持有），
  但它保护的是「测试期才存在」的 arm 状态——D1/D2 通过后才随 `rx_arm` 一起收编进 `online`；
- `spdb_slot_ring` 与位图按测试脚手架生命周期管理（arm 时申请、disarm 时释放），
  不收编进设备对象；正式 RX 投递模型另议。

**不嵌套**：

- ISR：`rx_drain` 内取 `slot_ring::lock` → **释放后**出口才取 `rx_mask_lock`；
- disarm：`rx_mask_lock` 段（2）、有界等待（4）、10 ms（5）、`slot_ring::lock` 段（6）依次进行，不重叠；
- 两把锁都不与 `TX_lock` 嵌套（`rx_mask_lock` 与 `slot_ring::lock` 之间也不嵌套）。

### 5.2 免锁字段（单写者，必须在定义处写注释）

| 字段 | 单写者 |
|---|---|
| 分类桶（arp/ipv4/ipv6/spdb/other/vlan_seen） | ISR（消费者 `__atomic_load_n(relaxed)` 快照） |
| `next_to_clean`、`rx_.ring`（只要 §4.6 的顺序守住） | ISR |
| `rx_stats_.polls`（仅轮询路径）/ `isr_entries` / `rx_irqs` | 各自单写者 |

### 5.3 LockDiscipline 同步（同一 commit）

新增两行登记，`Docs/LockDiscipline.md` §五：

- `spdb_slot_ring::lock`：spinlock；保护 ISR→消费者的槽环；SPSC；叶锁，不与 `TX_lock` / `rx_mask_lock` 嵌套；
- `rx_mask_lock`：spinlock；保护 `ims_armed_` 与 `IMS` 出口写；ISR 出口 + arm/disarm；叶锁。
  状态栏写 **「D1/D2 临时；收编 online 后转正」**，别让后来人误以为它是正式生命周期的一部分。

> 宪法 §3.3：锁改动与代码同一 commit，否则视为该 commit 未完成。
> 临时锁也要登记——「临时」指的是归属，不是可以跳过档案。

---

## 6. 命令面（D1）

### 6.1 命令（已定名）

```
e1000e rx_d1 <limit> <len> <tester_mac> [window_ms]
e1000e status                 收割作业日志（含 rx_d1 报告、位图摘要与分类计数）
```

| 参数 | 范围 | 说明 |
|---|---|---|
| `limit` | 1 .. 67108864（64M） | 期望帧数；tester 发 `seq = 0..limit-1`；位图 `ceil(limit/8)` 字节（≤ 8 MiB） |
| `len` | 60 .. 9014 | 期望 L2 长度（含 14 B 头、不含 FCS）；tester 补齐到该长度 |
| `tester_mac` | `xx:xx:xx:xx:xx:xx` | `rx_req` 的单播目的地址；也用于 tester 侧对拍 |
| `window_ms` | 1000 .. 300000，默认 5000 | kshell 观测窗；SUT 内部 deadline 同值（少 500 ms 余量） |

- **与 `e1000e rx` 并列，不改 `rx` 的语义**：`rx` 是 D0 的取证/回归工具（纯轮询、
  不接中断、不建槽环），D1 之后仍然保留，用来做「中断路径坏了但环是好的」的对照。
- 作业 kind 新增 `rx_d1`（内部枚举名建议 `rx_d1`）；单设备单作业。
- 命令层只做参数校验并起作业，**不阻塞 shell**；`d1_test` 的 `sleep(窗口)` 与
  `zombie_observe` 都在作业线程里做（H1.5）。
- 失败兜底：`window_ms` 到点 SUT 还没退出 → 作业线程打印 `timeout`、置 abort、
  有界等僵尸、`release_kthread`，并输出不完整报告（设计方口径：先按赌一把，出问题再说）。

### 6.2 输出行（固定格式，脚本按前缀抓）

```
[e1000e] rx_d1: arm len=9014 limit=... stride=16384 depth=1024 ims=0x... en=1
[e1000e] rx_d1: arm buf_pa=0x... ring0.buffer_addr=0x... match|MISMATCH
[e1000e] rx_d1: req sent dst=xx:xx:xx:xx:xx:xx session=... rc=...
[e1000e] rx_d1: done expected=... received=... missing=... duplicate=...
                          out_of_range=... bad_len=... disconnect=0|1
                          drained=... consumed=... dropped=... oversize_for_slot=...
                          non_eop=... bad_frame=... runt=... irqs=... elapsed_ms=...
[e1000e] rx_cls: arp=... ipv4=... ipv6=... spdb=... other=... vlan_seen=...
[e1000e] rx_hw:  gprc=... mpc=... rnbc=... crcerrs=... rlec=... algnerrc=...
                 rxerrc=... cexterr=... ruc=... roc=... fcruc=...
[e1000e] rx_ring: rdh=... rdt=... rdlen=0x... (teardown 前采样)
[e1000e] rx_d1: bitmap first_missing_ranges=... (首 16 段，其余只给计数)
[e1000e] rx_d1: disarm ok inflight_waited_us=... rctl_en=0 ims=0x...
```

`buf_pa ... match` 行**必须保留**（§2 末的金丝雀未定位现象）。

### 6.3 控制帧 `rx_req`（暂定，不冻结线上格式）

**载体**：EtherType `0x88B5`、`stream = 5`（stream draft 裁定 10：test-local，不占正式流号）。
12 B 头形状复用 `Docs/ravenfs/spdb_memdump_draft.md` §2。

```
hdr (12 B): magic('S') version stream(=5) op(=rx_req) flags(u16) hdr_bytes(u16) session(u32)
payload   : len(u16) pad(u16) id_limit(u32) session(u32)          // 共 24 B
```

| 字段 | 语义 |
|---|---|
| `op` | `rx_req = 1`（SUT → tester） |
| `hdr_bytes` | 24（头 + 载荷总长，自描述，便于 tester 跳过未知字段） |
| `len` | 期望的 L2 长度（含 14 B 以太头、不含 FCS），`60..9014` |
| `id_limit` | 期望帧数；tester 发 `seq = 0 .. id_limit-1` |
| `session` | 本轮会话号（可用 boot 时间戳低 32 位；tester 原样回填进数据帧，便于区分多轮） |

**数据帧（tester → SUT，同样暂定）**：`op = rx_data = 2`，`hdr_bytes = 16`
（12 B 头 + `seq:u32`），`seq` 在以太偏移 **26..29**；载荷补齐到 `len`。
SUT 消费者按 `magic/version/stream/op` 过滤后再用 `seq` 索引位图。

**时序**：`arm` 成功 → 发一条 `rx_req` → tester 收齐参数后连续发数据。
`rx_req` 本身丢了：SUT 只能走内部 deadline；tester 程序允许**人工带参启动**
（不依赖 `rx_req`）作为兜底。`rx_end`（op=3）留 R3，D1 不用。

**发帧节奏（D1 契约）**：tester 必须**背靠背发**（不 pacing），或 pacing ≥1000 pps。
原因：D1 把「连续两次收割无新帧」当断联判据，而实际收割间隔约 20 ms（心跳粒度），
两次 ≈ 40 ms；若 tester 按 20 ms 间隔发，40 ms 空窗是正常两拍，会误判断联（§4.5）。

**tester 端落点**：`real_mechain_test` 下写 AF_PACKET 程序，用 agent 的免密特权账户运行；
它要么先起后等 `rx_req`（解析 0x88B5 / stream 5 / op 1），要么直接按命令行参数发。

---

## 7. 槽环规格（D1 取值）

| 项 | D1 取值 | 理由 |
|---|---|---|
| `depth` | 1024 | 裁定 6（测试期慷慨值；R2/R3 实测后再收缩） |
| `stride` | **16384**（每槽 16 KiB） | 设计方口径（`var/e1000e_rx_d1_and_d2_fake_code.txt`）；帧 ≤ `kMaxL2` 时只拷 `len` 字节 |
| 槽头 | `u16 len`（元数据数组与缓冲数组分开） | stream draft §2.2；拷贝只拷 `len` 字节 |
| 总量 | 1024 × 16 KiB = **16 MiB** | 见下「分配风险」 |
| 分配 | `FreePagesAllocator`（优先），失败 = 测试失败 | §2.2：不允许退化成小环 |
| 满 | 丢**最新** + `dropped++`，描述符照常交还 | §3.1 第 4 条 |
| `consumer` | D1 恒 `nullptr` | §3.2 D1 |

> **与 RX 环的关系（拷贝模型，已拍板）**：硬件 RX 环仍是 256 × buf（默认 16384），
> `buffer_addr` 的值恒定，但字段每次写回后由 ISR 重填；`spdb_buff` 是
> **第二套**数组（1024 × 16 KiB + 1024 × len 元数据），
> ISR 把帧从 RX 缓冲拷进 spbd 槽。两者不是同一组描述符。
>
> **分配风险（P0）**：16 MiB 连续块在本机还没证过（H4 只证过 2.2 MiB burst）。
> 实现时要么整块一次申请，要么按槽分块申请（每槽 16 KiB 连续）；两者都要在
> 实机上先跑一次分配自证，失败就按测试失败上报，不退化成小环。

---

## 8. 计数口径与自洽式

D1 报告里的计数必须能闭合，判据才不是「看着像」：

```
drained            = 处理过的 DD 描述符数（含被分类后丢弃的）
consumed           = 消费者从槽环取走的槽数
slot_enqueued      = 进入槽环的帧数（ISR 侧）
ring_dropped       = 槽满丢弃
oversize_for_slot  = len > stride
cls_dropped        = 非 SpDB 分类（arp/ipv4/ipv6/other/vlan 未命中 spdb）

恒等式（D1 判据 1）：
  good_frames   = slot_enqueued + ring_dropped + cls_dropped
  slot_enqueued = consumed + (在环中未消费)
  drained       = good_frames + bad_frame + runt + non_eop + oversize

与硬件（D1 判据 1 的外部锚）：
  gprc_delta ≈ good_frames
  mpc == 0 且 rnbc == 0  → 差口不在 FIFO/环耗
```

> **`SECRC` 只剥 FCS，不负责丢 CRC 坏帧。**
> 当前机器实测：`SBP=0` 时硬件仍可能把 CRC/帧错误帧交给描述符环。
> 因此 D1 的兜底是**软件**：`rx_drain` 用 `kRxFrameErrMask`
> （extended 高位 + legacy 错误字节）判坏帧，只记 `bad_frame`，绝不入槽。
>
> `bad_frame > 0` 是正常观测，不是“SECRC 口径变了”；`gprc` 只数好帧，
> 所以 `gprc_delta` 会相应低于 `drained`。

### 8.1 位图（D1 就做）

| 项 | 值 |
|---|---|
| 语义 | bit `i` = `seq == i` 已到达；`received = popcount` |
| 大小 | `bytes = (limit + 7) / 8`；`limit ≤ 64M` → 位图 ≤ **8 MiB** |
| 分配 | `FreePagesAllocator`（`new/delete` 不可用；内核无堆 delete 语义） |
| 计数 | `missing = limit - received`；`duplicate` = 置位时已为 1；`out_of_range` = `seq ≥ limit`（不索引位图）；`bad_len` = 帧长 ≠ 协商 `len` |
| 缺号段 | 位图扫零位，报告首 16 段 `{first, count}`，其余只给总数 |
| 存活 | disarm 前把摘要拷进静态报告（位图随槽环一起释放，`status` 事后仍可读） |

---

## 9. D1 判据（R2 的三条）

| # | 判据 | 通过条件 | 失败归因方向 |
|---|---|---|---|
| 1 | 中断计数与收包计数自洽 | 恒等式闭合；`rx_irqs > 0`；`gprc_delta ≈ drained`；`mpc=rnbc=0` | `rx_irqs=0` → IMS/向量编程；`rx_irqs>0 但 drained=0` → ICR 位映射/`RXT0` 未使能；计数差 → 分类/槽环漏记 |
| 2 | 槽环 `dropped` 与 `RDT` 前进不互锁 | `dropped > 0` 的窗口里 `rdh` 持续前进、`consumed` 继续增长、无停摆；teardown 成功 | RDT 停在原处 → 被丢弃路径 `continue` 掉了 `release`（本草案伪代码已显式 `goto release`） |
| 3 | arm/disarm 无 UAF、无中断重开 | N=20 轮短窗口全部 `arm ok`/`disarm ok`；disarm 后 `rx_irqs` 不再增长；无 `#PF`/panic；可重复 | disarm 后仍收帧 → `ims_armed_` 单写者没生效；panic → 释放早于 in-flight 归零 |

> 退出语义（D1 暂定）：`received == limit` → 成功；`disconnect = 1` → 提前失败；
> `window_ms` 到点仍未完成 → 超时失败（kshell 侧兜底）；`arm/disarm` 失败 → 失败。
> 报告里必须带上区分这三者的字段，别只给一个 bool。

---

## 10. 实验设计

> 共同前提：
> - 每个 RX 窗口前 `offline` + `online`（§2 末的金丝雀绕法）；
> - 软件以 `##KSH_READY##` 为运行时锚点（宪法 §八）；每个窗口后 `log flush` + `kglog`；
> - **激励契约**：tester 收 `rx_req` 后**背靠背**发 `seq = 0..limit-1`（不 pacing），
>   或 pacing ≥1000 pps——否则 40 ms 空窗会误触断联（§4.5 / §6.3）。

### E0 — QEMU / TCG 冒烟（编译 + 运行时）

| 项 | 内容 |
|---|---|
| 目的 | 验证 arm/disarm/IMS 往返在 QEMU 82574L 上不挂、不 panic；`rx_d1` 作业模型可用 |
| 步骤 | `e1000e online` → `e1000e rx_d1 1000 1514 02:00:00:00:00:01 2000` → `e1000e status` |
| 期望 | `arm ... en=1`；`req sent rc=...`（链路不通时允许 rc 非 0，**不致命**）；窗口走满后 `done received=0 disconnect=0`；`disarm ok`；无 panic；`RESULT=KSHELL` |
| 判据 | arm/disarm 与作业收尾干净；若 QEMU 能注入帧，则顺带验 `received>0`（Q5） |

### E1 — 实机基础收包（D1 主实验）

| 项 | 内容 |
|---|---|
| 目的 | ISR 路径在真流量下工作；位图收满；计数自洽 |
| 激励 | tester 程序等 `rx_req`，背靠背发 `limit` 帧（先 `len=1514`，再 `len=9014`） |
| 步骤 | tester 先起 → `e1000e online` → `e1000e rx_d1 <limit> <len> <tester_mac> 30000` → `status` |
| 期望 | `received=limit`、`missing=0`、`duplicate=0`、`disconnect=0`、`dropped=0`、`non_eop=0`、`bad_frame=0`、`mpc=rnbc=0`、`rx_irqs>0` |
| 判据 | §9 判据 1 + 位图闭合 |
| 归因 | `frames=0 且 gprc=0` → 激励/链路（与 D0 同树）；`frames=0 且 gprc>0` → 中断或 `rx_drain`；`j 类收不到` → K1 是否真的在 1G 下关闭（`770.17` 回读） |

### E2 — arm/disarm 竞态（核心）

| 项 | 内容 |
|---|---|
| 目的 | 证明 `ims_armed_` 单写者 + 释放顺序正确 |
| 激励 | tester **手动模式**持续背靠背发（不依赖 `rx_req`），让 disarm 时大概率有 ISR 在飞 |
| 步骤 | 20 轮 `e1000e rx_d1 1 1514 <tester_mac> 50`（窗口 50 ms；本实验故意在热路径反复 arm/disarm；窗口间只 `status` 收割） |
| 期望 | 20 轮全部 `arm ok`/`disarm ok`；每轮 `elapsed_ms≈50`；无 panic/UAF；轮次间 `irqs` 增量只在 armed 窗口内 |
| 判据 | §9 判据 3 |
| 归因 | disarm 后仍有 `rx_irqs` → 出口写回旧掩码；panic → 等待/释放顺序 |

### E3 — 槽环溢出与不互锁

| 项 | 内容 |
|---|---|
| 目的 | 判据 2：丢帧只发生在槽环，环本身不停摆 |
| 激励 | 64 B 背靠背（tester 手动模式，目标尽量高包速） |
| 步骤 | `offline/online` → `e1000e rx_d1 <limit> 64 <tester_mac> 3000` → `status` |
| 期望 | `dropped>0` 且 `rdh` 持续前进、`consumed` 与 `slot_enqueued` 守恒；`mpc/rnbc=0`；无停摆；位图大量缺号（预期） |
| 判据 | §9 判据 2 |
| 归因 | `dropped>0` 但 `rdh` 停 → `release` 路径被跳过；`mpc>0` → 降速或 PBA |

### E4 — 分类正确性

| 项 | 内容 |
|---|---|
| 目的 | 纯 14 B 分类器与 VLAN 偏移正确 |
| 激励 | tester 手动模式分别发 ARP（0x0806）/ IPv4 / IPv6 / 0x88B5 / **VLAN tag 0x8100 + 0x88B5** 各 N 帧 |
| 步骤 | 每类一窗（`limit=1` 占位，窗口 2 s；只读 `rx_cls`） |
| 期望 | `arp≈N`、`ipv4≈N`、`ipv6≈N`、`spdb≈N`；tagged 窗 `vlan_seen≈N` 且 `spdb≈N`（offset 16）；`other` 只含背景流量 |
| 判据 | 逐桶误差为 0（背景流量单独说明） |
| 归因 | tagged 被算进 `other` → VLAN 偏移分支 |

### E5 — 与 TX 共存（IMS 单写者回归）

| 项 | 内容 |
|---|---|
| 目的 | RX 位 OR 进 IMS 不破坏 TXDW；TX 压测判据不回归 |
| 步骤 | `rx_d1` 运行中同时 `e1000e burst 64 1000`（或先后紧邻）→ 两侧报告 |
| 期望 | TX 侧 `bad_status=0/stuck=0`、TX 中断回收正常；RX 侧计数正常；`e1000e regs` 的 IMS 含两族位 |
| 判据 | TX 回归判据不下降 + RX 判据 1/3 仍过 |
| 归因 | TX 卡住 → 出口重写掩码覆盖了 TXDW，或 `unhandled` 误摘 |

### 脚本

- 实机 / QEMU **共用**：`scripts/kshell/e1000e_rx_d1.txt`
  （E1 两窗：1514 B ×64、9014 B ×32；段间 `log flush`/`kglog`）；
- 溢出：`scripts/kshell/e1000e_rx_d1_drop.txt`（E3，配合高包速激励，待建）；
- 分类：`scripts/kshell/e1000e_rx_d1_cls.txt`（E4，待建）；
- QEMU harness：`Tools/e1000e-d1/run-d1-qemu.sh` +
  `Tools/e1000e-d1/qemu_tester.py`（QEMU e1000e 模型 + socket netdev）。
  脚本本体不变；tester 只负责「收 `rx_req` → 背靠背发 `seq`」。

**QEMU e1000e 验收结果（2026-11-30，TCG）**

| 窗口 | expected | received | gprc_delta | rdh | irqs | 结果 |
|---|---|---|---|---|---|---|
| 1514 B | 64 | 64 | 64 | 64 | 2 | PASS |
| 9014 B | 32 | 32 | 32 | 32 | 30 | PASS |

`dropped=0 / non_eop=0 / bad_frame=0`，脚本
`##SCRIPT_DONE## ... status=OK ... failed=0`。这证明：
RX 中断真的在走、ISR→槽环→消费者闭环、9K 单描述符在 QEMU 82574L
模型上也成立。KVM 本机受既有 `TSC registration failed` 启动 panic 阻塞，
与 D1 无关，D1 的 QEMU 验证以 TCG 为准。

---

## 11. 落地拆分（每跳可编译，目标过 TCG 摸到运行时）

| 跳 | 内容 | 自证 / 回归 |
|---|---|---|
| R2a | `IMS` 单写者修复：`ims_armed_` 为真值源；`handled` 排除未 armed 的 RX 位；出口只写当前值 | 现有 `tx` / `burst` / `hello` 全回归；`e1000e regs` 看 IMS |
| R2b | 把 `rx_service()` 的扫环拆成 `rx_drain()` + 分类计数；**仍由轮询驱动**（`e1000e rx` 调它） | D0 回归：`e1000e rx` 三档 buf + 分类行与旧输出不矛盾 |
| R2c | 槽环 + `rx_arm/rx_disarm` + ISR RX 原因 + `e1000e rx_d1` + `LockDiscipline.md` 两行 | E0；实机 E1 |
| R2d | 实验矩阵（E2/E3/E4/E5）+ 报告；回填 stream draft §10 的 R2 行 | 本文 §9 三条判据 |

拆分理由：R2a 是纯行为保持的并发修复（可独立回归）；R2b 只改数据路径不改触发方式
（D0 能对照）；R2c 才引入中断——中断出问题时，前面两跳已经把「分类/拷贝/交还」证过。

**落地状态（2026-11-30）**

| 跳 | 状态 | commit | 自证 |
|---|---|---|---|
| R2a | ✅ 已落地 | `94cdd27` | `scripts/build_image.sh` 通过 |
| R2b | ✅ 已落地 | `879bd39` | 编译通过；D0 轮询路径未改触发方式 |
| R2c | ✅ 已落地 | `35397de` | 编译通过；TCG `RESULT=KSHELL REASON=MATCH`（6 s） |
| R2d | 🟡 QEMU E1 已过 | `scripts/kshell/e1000e_rx_d1.txt` + `Tools/e1000e-d1/` | TCG e1000e：1514 B×64、9014 B×32 两窗全收满 |

R2d 的 QEMU（TCG + e1000e 82574L 模型）已跑通同一份
`e1000e_rx_d1.txt`：两窗 `received == expected`、`gprc_delta` 对齐、
`dropped=0`、RX `irqs > 0`。**实机 E1–E5 仍未执行**，本表不把 QEMU
结果外推成实机结论；实机严格复用该脚本，只换 tester 的物理网口。

---

## 12. 与 stream draft 的关系 / 待设计方拍板

### 12.1 stream draft 只作为输入与索引

- 本文**不改** stream draft 的任何裁定；D0/R1 的取证记录原样留在那里。
- D1 落地后回填：stream draft §10 的 R2 行（状态/判据结果）、§11 未决 2（depth 收缩）。
- R3（完整协商 / `rx_end` / 三方对账 / rxtest 生命周期）另开文档，
  届时引用本文的槽环、位图与计数口径。

### 12.2 待拍板（Q1..Q8）

> 已于 2026-11-30 拍板：**Q1 = `e1000e rx_d1`**、**Q2 改为必须解析**、**Q3 = 16384**、
> 拷贝模型与控制帧 `rx_req` 见 §0.1 / §6.3。下表只留仍开放的选择。

| # | 问题 | 本文建议 |
|---|---|---|
| Q1 | 命令命名 | **已定 `e1000e rx_d1 <limit> <len> <tester_mac> [window_ms]`**（§6.1） |
| Q2 | 消费者是否解析 SpDB 12 B 头 | **必须解析到 `magic/version/stream/op`**：D1 已带位图，必须过滤掉非本次测试的 SpDB 流量；`seq` 在偏移 26..29 |
| Q3 | 槽环 stride | **已定 16384**（设计方口径，§7）；不再讨论 |
| Q4 | 是否 D1 就做报告静态快照让 `status` 事后可读 | **做**（报告比槽环活得久的问题 R3 也会遇到，先按 stream draft §7.3 的形状铺好） |
| Q5 | QEMU 是否有帧注入手段 | 有则加一条 `received>0` 冒烟；无则 E0 只判 arm/disarm |
| Q6 | R1 收口走 A（K1 A/B 即判过）还是 B（补四窗） | **A**（4096 分裂那格验的是 BSIZE 编码，D0 已用 1514 证过） |
| Q7 | `ITR` 是否在 D1 关闭 | **不动**（当前只服务 TX；RX 走「关源→扫空→开回」的天然合并） |
| Q8 | `rx_mask_lock` 命名与落点（device 成员 vs 文件级） | **已定**：device 成员（ISR 必须共享）；归属标「D1/D2 临时，收编 online 后转正」，见 §0.1 第 7 条 |

> 新增已知限制（不是问题，是事实）：`kthread_sleep(500)` 的实际唤醒粒度约 20 ms，
> 所以 D1 的「两次空收割」断联窗 ≈ **40 ms**，不是 1 ms。这一点必须写进报告，
> 否则以后会把 40 ms 的空窗误当成「1 ms 级别的断联检测能力」。

---

## 13. 本文明确不知道 / 未验证的

1. QEMU 82574L 上 RX 中断与 `RXT0` 的实际行为（E0 就是为它设计的）；
2. 64 B 高包速下 1024 槽 + ISR drain 的真实 `dropped` 量级（E3 实测）；
3. `RXDMT0` 的阈值语义在 I219 上是否与 `RDMTS_HALF` 严格一致（D1 只要求它不误触发，
   真正的补货节奏由每轮 drain 的 `RDT` 推进入证）；
4. 金丝雀 `0xA5` 现象的根因（§2 末）——D1 带 `buf_pa match` 自证行，但不承诺定位；
5. 中断在高包速下的合并/丢失（`ITR` 未动，Q7）。

---

## 14. 2026-11-30 实机三组压测：buffer_addr 重填缺陷

三组压测（15 s 窗口，扣 20% 余量，tester 在 LpVice）：

| 组 | tester 发出 | `gprc_delta` | MAC 收包率 | 位图唯一 seq | `non_eop` |
|---|---:|---:|---:|---:|---:|
| 9014 B | 165,965 | 162,880 | 98.1% | **255** | 900 |
| 1514 B | 975,292 | 972,434 | 99.7% | **254** | 28,235 |
| 64 B | 6,712,320（15 s 上限） | 6,707,499 | 99.9% | **256** | 1,867,130 |

`mpc=rnbc=0`，MAC 侧并没有“接包率逐步下降”；真正异常的是
**位图唯一 seq 恰好卡在 RX ring 深度 256**，其余全部 `duplicate`。

根因：e1000e `rx_extended` 是 read/wb 共用 16 B：

```
read: buffer_addr(0..7) | reserved(8..15)
wb  : mrq/rss(0..7)     | status/error(8..15)
```

硬件写回把 offset 0..7 覆盖成 mrq/rss。`rx_drain` 只清 DD、没重填
`buffer_addr`，所以第二圈起硬件把写回字段当地址用，帧落到错误位置/旧
缓冲；软件读到的多是第一圈 256 个旧帧，于是 seq 重复、`non_eop`/`bad_len`
随包速上升。

修复（R2c 补丁）：`rx_drain` 处理完一个描述符后、清 DD 之前，
`d->read.buffer_addr = buf_pa + idx * buf_bytes`；只写 offset 0..7，
不碰与 `wb.status_error` 重叠的 `reserved`；RDT 门铃前加 release fence。

QEMU e1000e 验证（1514 B × 1000，刻意绕环 >4 圈）：

```
done expected=1000 received=1000 missing=0 duplicate=0 bad_len=0 hdr_mismatch=0
stats drained=1000 consumed=1000 enqueued=1000 dropped=0 non_eop=0 irqs=294
rx_hw gprc_delta=1000 mpc_delta=0 rnbc_delta=0
```

修复前同一路径会卡在 255 个唯一 seq。**实机三组压测需要在修复后重跑**，
不能用上面那张表下最终结论。

---

## 15. D2 已另开文档

D2（消费者阻塞在槽环、由 ISR 唤醒）的实现与 QEMU 结果见
`Docs/NIC_I219/e1000e_rx_d2_draft.md`。本文的 arm/disarm、槽环、位图与
计数口径**原样复用**；D2 只替换消费者的等待方式（`block_if_equal_slot`，
单 `task*` 槽），并新增 `e1000e rx_d2` 命令。D1 的 `rx_d1` 路径不变。
