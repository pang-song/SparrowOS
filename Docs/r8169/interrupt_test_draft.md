# r8169 `interrupt_test` 实验架构草案（第二跳：online/offline + 中断数据流）

> 状态：**draft**（架构讨论记录，不是契约；设计方拍板前不动代码）
> 日期：2026-11-08
> 关联：
> - `Docs/r8169/rx_delivery_draft.md`（TX token / RX L2 / worker / 订阅者 / 掩码纪律）
> - `Docs/r8169/interrupt_sources_draft.md`（MSI-X、事件位、ISR 骨架）
> - `Docs/r8169/kshell_r8169_command_draft.md`（第一跳 `poll_test` 的命令面与判据）
> - `Docs/Sched/block_if_equal_pointer_draft.md`（无超时等待原语）
> - `Docs/LockDiscipline.md`（锁登记表）
>
> 本文件只写机制，不写真机 MAC / 物理地址 / IP。
>
> **当前目标：M1a（§13.5a）→ M1b（§13.5）**。
> M1a 先上线 L2 事件环 + 四个 RX 订阅者 + 每类文本日志，**仍用软件
> `worker kick` 喂，不接中断**；M1b 再把门铃换成 ISR。两步都不唤起 TX 组。
> 下面 §0 / §1 描述的是 **M2.3 目标态**（含 TX 组与完整并发编排）；
> 里程碑阶梯与每跳判据看 §13。

---

## 0. 一句话

`r8169 interrupt_test <BDF>` 分两层：

1. **驱动生命周期（kshell 线程执行）**：
   `online(BDF, opts{init_interrupts})` —— 设备初始化；`opts.init_interrupts=true`
   时**在中断初始化里 spawn `rx_worker`**，并由 ISR 唤醒它。
   `offline()` 根据 online 时记录的「中断是否初始化」决定**是否叫停 `rx_worker`**。
2. **测试数据面（kshell 线程 spawn 两组线程）**：
   - **TX submitters 组**：阻塞在 TX token 上提交帧；
   - **RX subscribers 组**：各自持有 L2 游标，阻塞在 `publish_seq` 上；
   - 验证链路 `RX ISR → rx_worker → L2 事件环 → RX subscribers` 通畅，
     同时压调度器与阻塞/唤醒路径。

kshell 在测试阶段只轮询共享画板、按阶段预算判超时、abort、收尸；
不把 shell 的命押在测试线程一定能退出上。

---

## 1. 范围

| 做 | 不做 |
|---|---|
| `r8169 interrupt_test [seg:]bus:dev.func`，唯一参数 BDF | 把组大小/超时/窗口做成命令参数（先用编译期常量） |
| `online(BDF, {init_interrupts})` / `offline()` 驱动生命周期 | 常驻驱动、自动探测、热插拔 |
| `init_interrupts=true`：MSI-X 1 向量 + ISR + spawn `rx_worker` | MSI（非 X）、INTx 共享线、多向量 |
| TX 多提交者：per-slot token + 环满谓词 + 帧缓冲池 | TSO / TX 校验和 / VLAN 插入 / SG（沿用 §0.1 裁定） |
| RX：ISR → `rx_worker`（唯一描述符消费者）→ L2 事件环 → N 个订阅者 | 在 ISR 里扫 RX 环 / 拷贝 / 分配 |
| L2 事件携带元数据 + 帧头快照；严格校验 | 本跳做完整帧池零拷贝 / refcount（归下一跳） |
| 线程组可扩展（1 → N），统计阻塞/唤醒延迟 | 动态线程池 / 运行中改组大小 |
| 阶段超时、abort、收尸、资源归零 | 强杀内核线程 |

---

## 2. 分层总览

```
┌────────────────────────────────────────────────────────────────────┐
│ kshell 线程（interrupt_test handler）                              │
│                                                                    │
│ ① preflight：读 ECAM 身份字段（只读，早退用）                       │
│ ② online(bdf, {init_interrupts=true})                              │
│      ├─ locate / BAR map / XID 校验                                │
│      ├─ hw_reset / PHY fw / autoneg / link                         │
│      ├─ tx ring + tx_program / rx setup + rx.start                 │
│      └─ if (init_interrupts)                                       │
│            ├─ MSI-X vector + table + cap enable                    │
│            ├─ spawn rx_worker（驱动所有）                          │
│            └─ arm IntrMask                                          │
│ ③ spawn TX submitters[0..N) / RX subscribers[0..M)                 │
│ ④ supervise：kthread_sleep(10ms) 轮询画板 + 阶段预算 + abort        │
│ ⑤ reap 两组线程                                                     │
│ ⑥ offline()：if (intr_active) 叫停 rx_worker；mask/disable MSI-X；  │
│              停 MAC、释放环、还原 PCI                               │
│ ⑦ verdict / 打印                                                    │
└────────────────────────────────────────────────────────────────────┘
        │ spawn                      │ spawn                 │ online 时 spawn
        ▼                            ▼                       ▼
  TX submitter × N             RX subscriber × M        rx_worker（驱动）
        │                            ▲                       │
        │ submit / wait token        │ block on publish_seq  │ 扫 RX 描述符
        ▼                            │                       ▼
  tx_channel（token+waitq）      L2 event ring  ◄──────── publish
        ▲                            ▲
        │ TxOK ISR 翻 token          │ RxOK/RxErr ISR bump wake_seq
        └────────────── r8169 ISR ───┘
```

### 2.1 为什么 online/offline 放在 kshell 线程

设计方裁定：`interrupt_test` 里由 kshell 线程负责设备初始化，`online` 通过参数
决定是否初始化中断。这样：

- 设备生命周期只有**一个线程**在写，不存在两个 worker 抢 `Cfg9346`；
- `rx_worker` 的 spawn 时机关在 `online` 里，和中断初始化同生；
- `offline` 只需要看 `intr_active` 一个标志，就知道要不要停 worker；
- 测试线程组只消费「已经 online 的设备」，不参与 bring-up。

代价：`online` 里的 `hw_reset`、PHY 自协商（8 s 预算）、DMA 分配都可能变慢，
这段不在「kshell 超时保护」范围内。它们都是**驱动内部有界预算**：
`hw_reset` 100×100 µs、autoneg 8 s、DMA 分配有限重试。若将来要把 online
也纳入监督，再单独提案（不在这跳顺手做）。

### 2.2 为什么测试线程组由 kshell 管

- 组是**测试载荷**，不是驱动的一部分；驱动只提供 `tx_submit/tx_wait` 与
  `rx_subscribe/rx_read` 的薄接口；
- kshell 直接持有组 tid，`zombie_observe` / `release_kthread` 现成；
- 不再有「实验线程 spawn 实验线程」的第二层结构，少一层自己先卡死的可能。

---

## 3. 驱动生命周期：`online` / `offline`

### 3.1 状态

```cpp
enum class r8169_state : uint32_t {
    OFFLINE = 0,
    ONLINE_POLL,        // online 成功，但未初始化中断
    ONLINE_INTR,        // online 成功，中断已初始化，rx_worker 在跑
    QUARANTINED,        // 测试组收尸失败：设备已静默，但资源不释放
};
```

- `online` 只允许从 `OFFLINE` 进入；`offline` 只对 `ONLINE_*` / `QUARANTINED` 有效。
- `QUARANTINED` 是「停 MAC、关中断，但不释放环/映射」的保命状态，
  防止孤儿测试线程还在写环时把 DMA 释放掉。
- 一次开机只允许一个设备实例、一个测试实例。

### 3.2 `online(BDF, opts)`（kshell 线程）

```
① 身份预检：vendor/device/class 校验；保存 pci_cmd_orig
② locate：pcie_type0::probe → 选第一个有效内存 BAR → map_mmio(UC)
③ 芯片校验：XID 必须 0x541 / VER_46
④ PHY 固件预检：/firmware/rtl8168h-2.fw 必须存在（缺失即失败）
⑤ tx_channel 分配环 + 帧缓冲池；rx_ring.setup()
⑥ 第一次 hw_reset（清固件/PXE 的环）
⑦ PHY：fw 播放 → reset_and_autoneg(8 s) → 等 link
⑧ 第二次 hw_reset（Q7：使能位必须在 PHY 之后）
⑨ rx.start(base)：RxMaxSize/RxDescAddr/CmdRxEnb/RxConfig/MAR0
⑩ 清 CPlusCmd.RxVlan（标签保留在帧内）
⑪ tx_program(tx_ring.pa)：MaxTxPacketSize/TSAD/CmdTxEnb/TxConfig
⑫ if (opts.init_interrupts):
      a. msix_init：能力解析、表 BAR map、vec_demux::alloc_vec；L2 归零
      b. spawn rx_worker（tid 存驱动上下文）
      c. IntrMitigate=0；shadow=0x0027；写 IntrMask
      d. MSI-X cap Enable=1，FunctionMask=0，entry0 unmask
    else:
      IntrMask=0，IntrStatus=0xFFFF
```

失败：按已完成的步骤反向回滚；`touched` 标记保证「固件预检失败」不碰设备。
回滚顺序与 `poll_test` 一致：先停 MAC，再释放 DMA，最后还原 Command/解映射。
若失败发生在 `spawn rx_worker` 之后，回滚必须包含「叫停 worker + 收尸」，
不能把 worker 留在没有中断/没有环的设备上。

### 3.3 `offline()`（kshell 线程）

```
① if (state == ONLINE_INTR):
      rx_stop = 1
      lock(rx_waitq) → rx_wake_seq++ → bq_pop_all → unlock → bq_flush_pending
      等 rx_worker 变 zombie（≤1 s），release_kthread
      失败 → 进入 QUARANTINED：只 mask/disable MSI-X，不释放环
② mask 全部中断：intr_shutdown=1 → shadow=0 → 写 IntrMask
③ if (intr_active): MSI-X entry mask → cap disable → free_vec
④ 停 MAC：ChipCmd=0 → hw_reset → IntrStatus=0xFFFF
⑤ 读回离线寄存器（必须在释放 DMA / 关 MEM 之前）
⑥ 释放 rx_ring、tx_channel 的环/缓冲池
⑦ unmap MSI-X 表 BAR、unmap 寄存器 BAR
⑧ 写回 pci_cmd_orig
⑨ state = OFFLINE
```

**关源必须先于停 MAC/释放环**：先 `intr_shutdown=1` + mask + disable MSI-X，
保证在飞的 ISR 不会再重开 TX 位或碰 token；否则会出现「释放后 ISR 仍写」
的窗口。ISR 末尾重开 TX 位前也检查 `intr_shutdown`。

**关键判定**：`offline` 只根据 `intr_active` 决定是否叫停 `rx_worker`。
`ONLINE_POLL`（未来 `poll_test` 复用 online 时）没有 worker，直接走 ②–⑨。

### 3.4 `rx_worker`（驱动所有）

- 由 `online(opts.init_interrupts=true)` 在中断初始化里 spawn；
- ISR 只 bump `rx_wake_seq` + pop/flush；worker 是**唯一** RX 描述符消费者；
- 每轮：扫描述符（预算 64）→ 严格校验 → 发布 L2 → 立即重填 → 重开 RX 掩码位
  → 复查 → 再阻塞；
- 退出条件：`rx_stop`（offline 设置）或 `board.abort`（测试失败）；
- 返回码进 `zombie_observe` 的 `priv_ctx.rdi`，offline 打印。

worker 与测试订阅者之间只通过 **L2 事件环** 接触，不共享描述符/缓冲。

### 3.5 重复调用

- `interrupt_test` 结束后 `offline` 成功 → 可以再跑；
- `QUARANTINED` → 下一次命令拒绝，提示重启；
- 不做「热重配」，不做运行中改 MTU/组大小。

具体的重复语义（M0.2 已落地并实测前的约定）：

| 调用 | 行为 |
|---|---|
| `online` 时再次 `online` | **错误**：提示先 `offline`，不碰设备 |
| `offline` 时再次 `offline` | **幂等**：返回成功并说明本来就没上线 |
| 设备 online 时跑 `poll_test` | **拒绝**：poll_test 自带整套 bring-up/teardown，会把在线对象脚下的环复位掉 |
| `online(init_interrupts=1)`（M1 前） | **错误**：明确说未实现，不静默降级 |

---

## 4. 测试编排：`interrupt_test`

### 4.1 命令面

```
r8169 interrupt_test <BDF>
```

- BDF 语法同 `lspci -s`；唯一参数，无默认值。
- 顶层 `r8169` 登记 `SAFE`；子命令动手前
  `confirm_subcommand("r8169 interrupt_test")`。
- 组大小、窗口、预算全为编译期常量：
  - `kTxSubmitters = 1`（可加到 N）— **M2.2 才生效**
  - `kRxSubscribers = 4`（IPv4/IPv6/ARP/SpDB，固定四类）— **M1a 生效**
  - `kFramesPerSubmitter = 4`
  - `kTestWindowMs = 3000`
- M1a/M1b 形态（§13.7）：先用手动 `r8169 sub` 子命令控制节拍；
  `kEnableTxGroups=false`，`kEnableRxSubscribers/kEnableL2Ring=true`。
  自动 `interrupt_test` 编排留 M1c。

### 4.2 时序

```
[kshell]
  preflight
  online(bdf, init_interrupts=true)          // rx_worker 已起
  board.test_epoch++
  spawn TX submitters[0..N)
  spawn RX subscribers[0..M)
  supervise：
      while (未到停止条件) {
          drain_board_log(out)
          check tx_group / rx_group / rx_worker 的阶段预算
          check 全局预算
          kthread_sleep(10ms)
      }
  abort = 1；翻 TX token / bump L2 publish_seq / pop+flush
  宽限 2 s 等组退出
  reap 两组（每组 1 s 预算）
  offline()                                   // 根据 intr_active 停 rx_worker
  verdict
```

停止条件（任一）：

| 条件 | 说明 |
|---|---|
| 所有 TX submitter `done` 且 RX 窗口到时 | 正常结束 |
| `board.fatal != 0` | 任一线程报不可继续 |
| 某组阶段超预算 | 「真阻塞」判据 |
| 全局预算 | 兜底 |

### 4.3 abort 与「不真阻塞」

与第一版相同：`block_if_equal` 没有超时出口，abort 必须**翻谓词**：

- **TX**：`board.abort=1`；`ring_lock` 内把所有 `BUSY` token 改 `ABORT`；
  `tx.waitq.lock` 内 `bq_pop_all`；出锁 `bq_flush_pending`。等待循环
  `while (token == BUSY && !abort)`。
- **RX subscriber**：`board.abort=1`；在 `l2.waitq.lock` 内
  `publish_seq++`（abort 的假事件）+ `bq_pop_all`；订阅者醒来先看 `abort`，
  看到就 `cursor = publish_seq` 退出，不把假事件当数据。
- **rx_worker**：由 `offline` 的 `rx_stop + rx_wake_seq++` 唤醒；
  测试 abort 不直接叫停驱动 worker（它还要服务 offline 的收尾）。
- 睡眠轮询阶段每 1 ms 看 `abort`。

「真阻塞」的三组证据：

1. 每个组线程发布 `phase + phase_enter_us`，kshell 按阶段预算判；
2. `hb` 每次控制循环 +1，kshell 打印增量；
3. `max_block_us`：`block_if_equal` 前后取 ktime，记录单次最长阻塞。
   正常唤醒应在 µs~ms；超预算即阶段失败。

### 4.4 收尸

- 每组 tid 独立 `zombie_observe` / `release_kthread`，每 tid 1 s 预算；
- 正常：全部释放 → 调 `offline`；
- 失败：`run_state = ORPHANED`，**不调完整 offline**（不能让孤儿线程写已释放的环），
  改走 `offline_quiesce`：mask 中断、停 MAC、保留环/映射/worker，
  返回 FAIL；下一次命令拒绝运行。

`offline_quiesce` 是 §3.1 的 `QUARANTINED` 路径，也是「kshell 不被测试线程拖死」
的最后一道保险。

---

## 5. RX 数据流：ISR → rx_worker → L2 → subscribers

### 5.1 ISR（只做门铃）

```
status = r16(IntrStatus)
if (status == 0xFFFF || (status & shadow) == 0) { spurious++; return 0; }

lock(intr_mask_lock)
shadow &= ~status
w16(IntrMask, shadow)
unlock

if (status & TX_BITS)
    tx_channel::on_tx_irq()           // 扫 dirty..cur，翻 token，pop/flush

if (status & RX_BITS) {
    lock(rx_waitq)
    rx_wake_seq++
    bq_pop_all
    unlock
    bq_flush_pending
}

w16(IntrStatus, status)               // ack 最后

lock(intr_mask_lock)
shadow |= (status & TX_BITS)          // TX 在 ISR 内已处理完，立即重开
w16(IntrMask, shadow)
unlock
return 1;                             // resched（NVMe 先例）
```

- RX 位由 `rx_worker` 扫完后重开；TX 位由 ISR 重开；位集不相交；
- ISR 不扫 RX 环、不 memcpy、不分配、不打印、不碰 PHY；
- 不开 `RxOverflow/TxFIFOOver/TxDescUnavail/SWInt/SYSErr`。

### 5.2 rx_worker

```
seen = rx_wake_seq;
for (;;) {
    if (rx_stop || board.abort) break;

    n = rx.poll(64, batch_collector);        // 唯一描述符消费者；回调即 release_desc
    if (n > 0) {
        l2.publish(batch, n);                // 描述符已全部归还后，再统一发布/唤醒
        continue;
    }

    reopen(RxOK|RxErr|LinkChg);              // shadow RMW
    if (IntrStatus & RX_BITS) continue;      // 开完复查
    block_if_equal(&rx_waitq, &rx_wake_seq, seen, wait_other);
    seen = rx_wake_seq;
}
```

- `batch_collector` 做 L1 严格化并**只累积**到本地批次；`rx.poll` 在回调返回后
  立即 `release_desc`，所以 publish 发生在描述符全部归还之后，不在关键路径上；
- 批次数组（64 条）放在驱动上下文里，不放 `rx_worker` 的 16 KiB 内核栈上；
- 严格化（不改共享 `rx_ring::poll` 的交付语义）：
  `FirstFrag|LastFrag` 齐全、`RxRES/RxCRC/RxRUNT/RxRWT==0`、
  长度 `[64, 16384]`、交付前减 4 B FCS；
- 不实现完整 frame_ref/refcount：L2 事件携带**元数据 + 前 64 B 帧头快照**，
  足够验证路径与内容（EtherType / probe magic / class / seq）；
- 完整帧池所有权（draft §4 方案 B）留到下一跳，L2 接口不变。

### 5.3 L2 事件环

```cpp
struct rx_event {
    uint64_t seq;          // = publish_seq
    uint32_t len;          // 不含 FCS
    uint32_t status;       // 原始 RxStatusDesc 位
    uint16_t ethertype;
    uint16_t flags;
    uint8_t  head[64];     // 帧头快照（含目的 MAC / EtherType / probe magic）
};

struct rx_delivery {
    rx_event ring[64];
    volatile uint64_t publish_seq;
    task_wait_queue waitq;
};
```

发布（worker，唯一写者；每批 n 条）：

```
锁 l2.lock：
  for (i = 0; i < n; ++i) {
      ring[publish_seq % 64] = batch[i]
      publish_seq++
  }
  wmb
  bq_pop_all(waitq)
解锁
bq_flush_pending
```

订阅（每个 subscriber 自己记 cursor）：

```
cursor = subscribe()          // 初始值 = 当前 publish_seq（跳过 online 期间的积压）
for (;;) {
    while (cursor == publish_seq) {
        block_if_equal(&l2.waitq, &publish_seq, cursor, wait_other);
        if (abort) goto out;
    }
    n = read(cursor, ev[8])   // 批量；若 publish_seq - cursor >= 64 → 丢到 publish_seq-63 并计 lost
    validate(ev, n)           // EtherType / magic / class / seq
    cursor += n;
}
```

- **单调序号不是环下标**；每个订阅者独立游标，互不影响；
- 慢订阅者只会自己丢帧（`lost` 计数），不阻塞 worker；
- 发布端「锁内只搬、出锁唤醒」两段式，照 i8042 / NVMe 先例；
- L2 不做协议过滤；过滤在订阅者（测试层）。

### 5.4 RX subscribers 组

- kshell spawn M 个线程，每个 `rx_subscribe()` 拿独立 cursor；
- **统一开闸**：所有线程 spawn 后，kshell 写 `board.start=1`；订阅者在开闸时
  才把 cursor 设为当前 `publish_seq`（跳过 online 期间的积压），
  submitter 也等开闸后才提交，保证两组看到同一个测试窗口；
- 每个订阅者统计：`got / lost / bad_magic / bad_len / bad_class / last_seq`；
- 默认 M=1；加到 M>1 时验证**扇出**：所有订阅者应看到同一批事件，
  `got` 在启动误差内一致；慢订阅者允许 `lost>0`（按设计），但默认低速率下应为 0；
- 订阅者是测试线程，不是驱动的一部分；退出由 abort + 假事件唤醒。

---

## 6. TX 数据流：零拷贝 + per-entry 等待队列（M2a 定稿）

> 2026-11-08 第三号裁定（`rx_delivery_draft.md` §0.3）取代早先的
> 「每槽 16 KiB 专用缓冲 + 批量提交」。本节按**代码现状**写。

### 6.1 结构

```cpp
struct tx_entry {
    volatile uint64_t block_token;   // FREE / BUSY（等待谓词字）
    tx_cookie*        owner;         // 在飞时指向调用方 cookie
    task_wait_queue waitq;  // 本条描述符专用队列
};

struct tx_ring_state {
    tx_entry entry[256];
    volatile uint64_t cur;           // 已提交尾（单调）
    volatile uint64_t dirty;         // MAC 已消费头（单调）
    spinlock_cpp_t ring_lock;        // desc 写入 + cur/dirty/token/owner
};

struct tx_cookie {                   // 调用方分配，一帧一个
    volatile uint64_t done;          // 0=在飞 / 1=完成（等待谓词）
    volatile uint64_t status;        // 完成码
    uint32_t          entry;         // 提交时由驱动回填
};
```

- 描述符环复用 `controller` 已分配并编程的那条（256 × 16 B），
  kernel 层不另分配；**没有** 16 KiB bounce 页（`tx_setup(false)`）；
- 环满（`entry[cur].block_token == BUSY`）是唯一背压，阻塞在**目标 entry
  自己的 waitq** 上；没有环级队列、没有 `free_seq`；
- 一帧一描述符：`opts1 = len | FirstFrag | LastFrag | (RingEnd if 255)`；
- `online` 负责 `tx_program(ring.pa)`（Q7 顺序契约的唯一一份实现）；
  `offline` 先 `tx_teardown()` 再 `tx_release()`。

### 6.2 提交（零拷贝，立即返回）

```
for (;;) {
    lock(ring_lock);
    e = entry[cur % 256];
    if (e.block_token == FREE) {
        pa = kernel_va_to_phys_contiguous(frame, len);   // 失败 → 提交失败，不拷贝
        desc[cur%256] = { opts2=0, addr=pa, opts1(len|FF|LF) };
        wmb; desc[cur%256].opts1 |= DescOwn;
        e.owner = cookie; cookie->{done=0,status=0,entry}=…;
        e.block_token = BUSY; cur++;
        unlock;
        w8(TxPoll, NPQ);          // 单帧一次门铃
        return;
    }
    unlock;
    block_if_equal(&e.waitq, &e.block_token, BUSY, wait_io);  // 环满：等这条 entry
}
```

- **队列归 entry、谓词归 cookie**：等完成用
  `block_if_equal(&entry[cookie->entry].waitq, &cookie->done, 0, wait_io)`。
  若拿 `entry.block_token` 当完成谓词，entry 被下一帧重写时会吃掉本次完成；
- 非连续缓冲 → `not_contig++` + 返回错误，**不拷贝、不兜底**；
- 长度 < 60 B 直接拒收（补 pad 是提交方责任，ICMP 构造器已补）。
- 一次提交一帧、一个门铃；批量提交**2026-11-10 由设计方重启**（原判据"9K 帧下
  ROI 低"记在案，不再作数）：`tx_submit_many()` 一次占 n 张描述符、**整批只敲
  一次门铃**，环满时仍在目标 entry 自己的队列上阻塞（等待谓词与单帧路径相同）。
  默认路径不变（逐帧门铃）；批量路径由 `r8169 dump mem --merge` 打开，同一镜像
  两条路径并存，A/B 只看这一个开关（起跑打 `dump: spawned ... merge=0/1` 落档）。
  判据看 `tx|` 行的 `dbell` 与 `sub`：merge 下 `dbell ≈ sub/burst + 控制帧数`。
  动机是收窄 "TxPoll requests are lost when the Tx packets are too close" 那个
  窗口（16 帧 16 次 MMIO 写 → 16 帧 1 次）；**效果只认实机对照，不认推理**。

### 6.3 ISR 完成（无条件扫描）

```
for (;;) {
    n = 0;
    lock(ring_lock);
    while (dirty != cur && n < 32 && desc[dirty%256].OWN == 0) {
        e = entry[dirty%256];
        e.owner->status = 0;
        store(&e.owner->done, 1, release);   // 先写 payload 再翻谓词
        e.owner = nullptr;
        e.block_token = FREE;
        dirty++;
        done_idx[n++] = slot;
    }
    unlock;
    for (i < n) { lock(entry[done_idx[i]].waitq.lock); bq_pop_all; unlock;
                  bq_flush_pending; }        // 出 ring_lock 之后才唤醒
    if (n < 32) break;
}
```

- **无条件扫**，不以 `IntrStatus.TxOK` 置位为前提：TxOK 是 W1C 单 bit，
  丢一次边沿就会有一批完成没人唤醒；
- `ring_lock` 与 `entry[].waitq.lock` **不嵌套**（锁内只收索引，锁外 pop/flush）；
- 一次 `TxOK` 可对应多条完成，所以按 `dirty..cur` 整段扫；
- 8168 连续发包的门铃丢失 quirk：提交侧仍是**每帧一次**；ISR 在
  「本轮回收到了东西 **且** 环里仍有 OWN=1 的在途」时**补敲一次**
  `TxPoll = NPQ`（Linux `rtl_tx()` 的 8168 hack，`r8169_main.c:4744`：
  "TxPoll requests are lost when the Tx packets are too close"）。
  2026-11-09 落地：判据照抄 Linux，位置在 `tx_reap_isr()` 尾部、`ring_lock`
  之外，计数 `tx.rekicks`（`tx|` 逐秒行与 `r8169 tx stats` 都带出）。
  **为什么不是"提交侧多敲"**：正常路径已经每帧一次，多敲只会在上一帧门铃
  还没被消化时更堵；这个 hack 要的是"漏了才补"，所以判据必须挂在
  "还有 OWN=1 的在途"上，而不是挂在帧数/频率上。
  2026-11-10 起提交侧多了一条**可选**的合并路径（`dump mem --merge`：整批一次
  门铃），与这条补敲不冲突 —— 合并只改"每批敲几次"，补敲的判据原样不动。
  两条计数都在 `tx|` 逐秒行里（`dbell` = 提交侧，`rekick` = ISR 侧），A/B 一起看。
  另有一条边界：批量路径在**等槽位之前**会补敲一次（单帧路径不需要）——
  批内已写好的描述符可能还没被 MAC 看见过，卡在等一张永远轮不到的 entry 上时，
  补敲是唯一能把它推下去的东西（见 `tx_submit_many` 注释）。

### 6.4 M2a 的 submitter：kshell `tx ping`

- 不 spawn submitter 线程：`r8169 tx ping` 在 kshell 线程里
  「构造 → submit → wait → 睡 interval」循环，**节奏是人给的**；
- 帧缓冲是 ICMP 模块的静态 BSS 单帧（直映射窗内，翻译免检），
  一帧在飞，天然复用安全；
- `count` / `interval_ms` 控制频率；对端回包走 RX 链进 ipv4 订阅者，
  用 `r8169 sub stats` 对账；
- 高级 submitter 组（N 线程、每线程 seq、对端按来源核对）留到吞吐阶段。

---

## 7. 中断投递与掩码所有权

### 7.1 MSI-X

- 表项 0，1 个向量；`vec_demux::alloc_vec` 在 kshell 所在处理器分配；
- 表/PBA 在能力寄存器给出的 BIR（不假设 BAR0）；`online` 额外 map 该 BAR，
  `offline` unmap；
- 编程顺序（照 NVMe `msix_enable`）：mask entry → upper/addr/upper=0/data →
  unmask → cap Enable=1、FunctionMask=0；
- `offline`：mask entry → cap disable → `free_vec`；
- ISR 返回 1（`TOKEN_FLAG_MASK_TOKEN_SCHEDULE`），沿用 NVMe 的 resched 先例。

### 7.2 事件位

```
irq_mask = RxOK | RxErr | RxOverflow | RxFIFOOver | TxOK | TxErr = 0x005f
IntrMitigate = 0x0000
```

`TxDescUnavail / SWInt / PCSTimeout / SYSErr / LinkChg` 不开。
（`LinkChg` 在 v1 只做 ISR 计数：位没使能，正常恒 0。）
`SYSErr` 在 8168 上会无故置位，不作判据。

**v1 不掩码**：`msix_arm` 一次写 `IntrMask`，ISR 处理完 W1C 只回写
处理过的位；不做「进 ISR 先掩、出 ISR 重开」的 shadow RMW。
理由：RX 侧 worker 每次 drain 整条环，一帧一个 `RxOK` 边沿天然合并成
一批；TX 侧完成判据是描述符 OWN，不依赖 `TxOK` 边沿（ISR 无条件扫）。
真出现中断风暴（`isr` 远大于帧数）再上影子字。

### 7.3 单寄存器、多写者：v1 只有一个写者

| 写者 | 时机 | 位 |
|---|---|---|
| `msix_arm`（命令线程） | 一次写 `0x005f` | RX 组 + TX 组 |
| `msix_disarm` / `offline` | 写 0 | 全部 |
| ISR | 只 W1C `IntrStatus`，**不改** `IntrMask` | 处理过的位 |
| `rx_worker` | 不改 `IntrMask` | — |
| kshell 测试层 | 从不 | — |

M1b 曾按「ISR 掩 RX、worker 扫完重开」设计过 shadow + `intr_mask_lock`；
实机证明不需要（M1b PASS：`isr=34 rx=34 stray=0`），v1 因此**不引入**
第二把锁。若将来真的需要掩码 RMW，必须先在 `LockDiscipline.md` 登记
`intr_mask_lock` 的位置（不得嵌套进 waitq/token/日志）。

### 7.4 ISR 早退

1. `status == 0xFFFF` → `isr_spurious++`，返回 0；
2. `(status & shadow) == 0` → `spurious++`，返回 0；
3. 其余按 §5.1 处理。

---

## 8. 共享画板

### 8.1 生存期

> **2026-11-08 设计方拍板：画板改为「堆对象 + 静态指针」**，不再整块放 BSS。
> 落地：`kernel/r8169_board.{h,cpp}`，`r8169 board on|off|dump`。

```cpp
static r8169_board* g_board = nullptr;   // BSS 里只有这一个指针
```

为什么改（原来是 `alignas(64) static interrupt_test_ctx g_it_ctx;`）：

1. **跨轮不残留**：上一轮崩在 `phase=running`，下一轮不复位就会把旧状态当新状态
   读。堆对象值初始化天然清零，不依赖"记得调 `board_reset()`"这种人工纪律；
2. **事后仍可寻址**：ELF 里 `g_board` 是固定符号，vmcore 读指针再解引用即可；
   整块放 BSS 只少一次解引用，不带来额外能力；
3. **大小可调**：日志环容量将来要跟 L0/L1/L2 级别与压测时长挂钩。

配套纪律（缺一条就别上堆）：

- **ISR 里绝不分配、绝不触碰画板**：`kpoolmemmgr::kalloc` 要拿 HCB 锁；
  M1 的 ISR 只做门铃，只碰 BSS 里的谓词/计数；
- `board_destroy()` 之后 `g_board` 必须为 `nullptr` —— 指针为空是"没有画板"的
  唯一判据（先摘指针再 `delete`，遍历者看不到半死的对象）；
- **分配在碰设备之前**，失败 fail-fast；
- 画板是 `rx_waitq` 与日志环所在处：**worker 活着时禁止 `board off`**。

其余生存期约束不变：

- **驱动上下文必须比 `online()` 的栈帧活得久**：`controller / rx_ring /
  tx_channel / platform` 都放在静态存储里（placement-new），因为 `online()`
  返回后 `rx_worker` 还在用它们；绝不能是 `online` 的局部变量；
- 一次开机一个实例；`run_state`（M1 起）CAS `FREE → RUNNING`。

### 8.2 字段（示意）

```cpp
struct it_group_state {
    volatile uint32_t phase;
    volatile uint32_t hb;
    volatile uint32_t wake_count;
    volatile uint32_t park_count;
    volatile uint64_t phase_enter_us;
    volatile uint64_t max_block_us;
    volatile uint32_t done;
    volatile uint32_t ok;
    volatile uint32_t err;
    volatile uint32_t tid;
    // TX: sent / aborted；RX: got / lost / last_seq
};

struct interrupt_test_board {
    volatile uint32_t run_state;     // FREE/RUNNING/DONE/ORPHANED
    volatile uint32_t generation;
    volatile uint32_t start;         // 统一下发开闸
    volatile uint32_t abort;
    volatile uint32_t abort_reason;
    volatile uint32_t fatal;
    volatile uint32_t test_epoch;

    // 驱动侧
    volatile uint32_t state;         // r8169_state
    volatile uint32_t intr_active;
    volatile uint32_t vec, cpu;
    volatile uint32_t isr_count, isr_spurious;
    volatile uint32_t tx_irq_count, rx_irq_count, link_irq_count;
    volatile uint64_t rx_wake_seq;   // ISR/offline 共用
    volatile uint64_t published;     // L2 publish_seq 镜像
    it_group_state    rx_worker;     // 只读观测（驱动所有）

    // 测试组
    it_group_state tx[kMaxTxSubmitters];
    it_group_state rx[kMaxRxSubscribers];

    // 结果
    volatile uint32_t link_up, fw_ok;
    volatile uint32_t rx_b, rx_l, rx_j;
    volatile uint32_t rx_bad, rx_gap, rx_dup, rx_err;
    volatile uint32_t orphaned;

    // 日志环
    spinlock_cpp_t log_lock;
    uint32_t log_head, log_tail;
    char log_buf[64][160];
};
```

### 8.3 内存序

- `phase/hb/done/publish_seq/rx_wake_seq` 写 release、读 acquire；
- 发布描述符/token/事件前 `wmb`，读侧 acquire；
- 禁止「读一个 volatile 就假设后续字段一致」；逐字段 acquire 或 seqlock。

### 8.4 日志

- worker / submitter / subscriber 不能写 kshell 的 `exec_log_slice`；
- 统一写 `board.log_lock` 保护的固定环；锁内只 memcpy，不格式化、不 printk；
- kshell 每次轮询把新行搬进 `exec_log_slice`；命令结束后环是静态死数据。
- 环里放什么、放多少由 §10.1 的 L0/L1/L2 分级决定；`ktime_us` 必须在采样
  瞬间取，搬运时补时间戳等于伪造。

---

## 9. 阶段预算与收尸

### 9.1 预算表（编译期）

| 阶段 | 预算 | 说明 |
|---|---:|---|
| `online` | 驱动内部预算 | 不在 kshell 超时保护内（§2.1） |
| 组 spawn → `WAIT_START` | 1 s | 上调度 |
| TX 全部帧 | 6 s | N × 4 帧，含环满等待 |
| RX 窗口/消费 | 6 s | 复用 3 s 对端窗口 + 余量 |
| `rx_worker` 单轮 drain | 1 s | 从被叫醒到重开掩码 |
| 组 `OFF`/退出 | 2 s | abort 后 |
| 全局（测试阶段） | 15 s | 兜底 |
| `offline` 停 worker | 1 s | `zombie_observe` 预算 |

> 静默窗口：吞吐 / 压测阶段日志强制降到 L0（§10.1），该阶段的预算见上表对应行；
> 打日志与压调度器不能同时做。

### 9.2 收尸

```cpp
bool reap_one(uint64_t tid, uint64_t budget_us) {
    const uint64_t end = ktime::get_microsecond_stamp() + budget_us;
    for (;;) {
        zombie_observe_results_t zr;
        (void)zombie_observe(tid, &zr);
        if (zr == ZOMBIE_DEAD) {
            ckurd k = release_kthread(tid);
            if (!error_kurd(raw_analyze(k))) return true;
        } else if (zr == ZOMBIE_TID_NOT_FOUND) return true;
        if (ktime::get_microsecond_stamp() >= end) return false;
        kthread_sleep(1000);
    }
}
```

- 测试组每组 1 s；全部成功才走完整 `offline`；
- 任一失败 → `ORPHANED` + `offline_quiesce`（停 MAC/mask 中断，不释放环）；
- `offline` 停 `rx_worker` 也是 1 s 预算；失败同样进 `QUARANTINED`，
  不释放 RX 环/L2（worker 可能还在写）。

### 9.3 「不真阻塞」判据

- 阶段超预算 → FAIL，日志带 `组号 / phase / hb / max_block_us / err`；
- `hb` 连续两个轮询周期不增且阶段不是 `WAIT_DATA/WAIT_STOP` → `stall_suspect`
  （只报告；判败仍看阶段预算）；
- 唤醒延迟 = `now - last_wake_us` 在每次醒来后记录；正常 µs~ms，
  只统计，不单独判败（建议，待拍板）。

---

## 10. 输出与 verdict

```
[r8169] interrupt_test: bdf=... vendor=10ec device=8168 cmd=0x...
[r8169] online: state=ONLINE_INTR intr=1 vec=0x.. cpu=0
[r8169] msix: table_bar=... entry=0 enabled
[r8169] tx: ring 256 desc, bufs=16, submitter[0..N)
[r8169] rx: worker tid=.. L2 capacity=64, subscribers[0..M)
[r8169] tx[0]: sent=4/4 ok=1 max_block_us=..
[r8169] rx[0]: got=.. lost=.. bad=.. last_seq=..
[r8169] worker: phase=DONE hb=.. wake=.. max_block_us=..
[r8169] isr: total=.. tx=.. rx=.. link=.. spurious=..
[r8169] reap: tx_group=reaped rx_group=reaped worker=reaped
[r8169] clean: dma_allocs=.. frees=.. mmio_maps=.. unmaps=.. vec_freed=1
[r8169] interrupt_test: verdict PASS (tx=1 rx=1 link=1 fw=1 irq=1 workers=1 clean=1)
```

| 项 | 判据 |
|---|---|
| `tx` | 所有 submitter 完成各自配额；token 由 ISR 翻完成码；RMON 增量 = 总帧数；`tx_errors` 增量 0 |
| `rx` | worker 发布的 B/L/J 计数正确；每个 subscriber `lost=0`、`bad=0`、`last_seq` 连续；M>1 时各订阅者计数一致 |
| `data` | 见 §10.2：每帧 L0 判别量与对端日志逐项对上；RMON 增量与 L0 行数一致 |
| `link` | online 后链路 up |
| `fw` | 固件存在且播放成功 |
| `irq` | `isr_count>0`、`tx_irq_count>0`、`rx_irq_count>0`；spurious 只报告 |
| `workers` | 两组全部收尸成功；offline 成功停 `rx_worker` |
| `clean` | DMA/MMIO 计数归零；向量释放；MSI-X mask/disable；`IntrMask=0` |

### 10.1 帧级取证：L0 / L1 / L2 分级（设计方拍板 2026-11-08）

> 结论：**要记，但记的是判别量，不是全文。** 中断版不得比第一跳降级成
> 「数帧数」——第一跳的 PASS 就是靠内容判别量判出来的
> （`0x88B5` + tag + seq），这里原样延续并扩到双向。

**为什么只验「有帧到」会给出假 PASS。** L2 上数据正确性是**驱动的责任**，
不是硬件保证：硬件只保证线缆段内 FCS 没崩，DMA 到内存这一段没人兜底。
下列 bug 全部可以在「路径完全通畅」下产出错数据：

- RX 描述符 `FS/LS/EOF` 读错 → 截断帧或两帧拼接；
- 环回绕下标算错 → 收到的其实是上一轮的旧帧（长度与头都「看起来合法」）；
- DMA 写回可见性没做对 → 半新半旧的缓冲。

这三种情况下「有帧到 / 长度合理 / worker 被唤醒 / 订阅者收到」全成立，
只看这些就是 PASS 但数据错。丢帧 / 重复 / 乱序同理，只有序号能发现，
而这恰是环 refill 最容易错的地方。

**为什么不能逐帧打全文。** 串口 115200 ≈ 11.5 KB/s，1514 B 帧全年 hex
≈ 3 KB ≈ 0.26 s 串口时间。逐帧全文会把本测试要压的
「RX ISR → rx_worker → 唤醒订阅者」序列化掉，测出来的就不是那条路径。

分级（`interrupt_test` 只有 BDF 一个参数，级别**不进命令行**）：

| 级别 | 内容 | 何时 |
|---|---|---|
| **L0**（恒开） | 每帧一行判别量：`dir / ktime_us / seq / len / desc_idx / status 位 / 头 16B hex / 负载 hash` | 全程 |
| **L1**（采样） | 整帧 hex | M1a 起：**每类第一帧**（2 KiB capture 槽，§10.3） |
| **L2**（触发） | 整帧 hex + 环上下文 + RMON/计数快照 | 仅 mismatch / hash 不符 / 环满丢帧 |

- 分级常量 `R8169_ITR_LOG_LEVEL` 放 kernel 层
  `r8169/kernel/r8169_kshell_commands.cpp` 顶部；**共享核心不认识日志级别**。
- **静默窗口**：吞吐 / 压测阶段强制降到 L0，见 §9.1 表下注记。
  「压调度器」与「打日志」两个目标不能互相拆台。
- 日志仍走 §8.4 的 `board.log_lock` 环：worker / submitter / subscriber
  不直接 printk，`ktime_us` 在**采样瞬间**取，不是搬运瞬间。

单行格式（示意，字段名与对端脚本一一对应）：

```
rx seq=17 len=1518 desc=17 st=FS|LS|EOF|RXS head=ffffffffffff001122334455 88b5 "R8169IT\x11" hash=8f3c1a2e ktime=18423317 pub=17 sub=1
tx seq=17 len=1518 desc=17 st=OWN=0 head=... hash=8f3c1a2e ktime=18415002 submit=3 done=18416311
```

**快照时机必须诚实**——这是这类日志唯一有意义的两个瞬间：

- TX：在把描述符交给硬件那一刻取（记硬件**真会读**的字节，不是构造帧的意图）；
- RX：在归还描述符**之前**取（否则硬件覆盖，记到的是下一帧）。

### 10.2 与对端的双向对账

- **按内容对账，不按时间戳**。两台机器没有共同时钟，跨机比时间戳是自欺
  （除非专门做一次 magic frame 对齐，那是另一个实验）。对账键：
  `seq + len + 头 16B + hash`，两边字段名一致，diff 即可。
- 对端（PSLaptop）侧脚本必须用同一套字段名，否则对账无从谈起。
- **必须有第三方证人**：日志自证不可信。RMON 的 tx/rx 计数
  （`r8169_rmon.cpp`）是独立的第二本账——日志说 100 帧、RMON 也说 100，
  才说明日志本身没漏；不一致说明丢在日志与环之间，本身就是发现。
- **校验和 / offload 全程关闭**，payload 逐字节（hash）比，责任明确归驱动。
  开了 offload 等于把判定权交给硬件，那时连「hash 不符」都解释不了。
  真要用，硬件 checksum verdict 只能当附加证人记一次，不得替代逐字节比。
- **已定（2026-11-08）：hash 用 FNV-1a 32**，覆盖整帧 `[0, len_without_fcs)`
  （含以太网头、不含 FCS）。对端脚本必须同一实现；`spdb_tx.py` 当前没有
  hash，需要在对端补上，字段名与本侧一致。

### 10.3 落盘：定长文本环 + kshell 单线程写文本（设计方 2026-11-08 拍板）

> 结论：**四个订阅者各一个定长文本环；线程只写内存，kshell 负责落盘。**
> 不用 `exec_log_slice` 当订阅者的写缓冲（理由见本节末），也不新增文件系统驱动。

#### 数据路径

```
subscriber[i]（内核线程）
   vprintkv2 → 栈缓冲（≤ kRxLineBytes）
   → rx_text_ring[i]（SPSC，无锁，有界，满则丢新行 + dropped++）
kshell 线程（sub stats / sub stop）
   → 逐行取出 → open → lseek(end) → write → close
   → <日志目录>/r8169_<salt>_r<run>_rx<i>_<class>.txt
```

- 生产者只有该订阅者线程，消费者只有 kshell 线程，SPSC 语义；
  `head/tail` 用 acquire/release，**不需要锁**；
- `sub stats` 可以在订阅者活着时 drain（SPSC 允许单生产者/单消费者并发），
  但 **footer 只在 `sub stop` 收尸成功后写**；线程没收尸就不写 footer，
  文件自然表现为"不完整"；
  - 如果要求严格“回收后再消费”，把 `sub stats` 的 drain 改成只读 counters、
    只在 `sub stop` 收尸后 drain 即可；环容量 128 在本测试速率下够一轮。
- 环满丢**新**行并计数（`dropped`），不覆盖未消费行——与 kshell_log
  的"无疏漏"口径一致：宁可明确丢，不静默覆盖。

#### 环结构（示意）

```cpp
constexpr uint32_t kRxLineBytes    = 256;
constexpr uint32_t kRxLineCapacity = 128;   // 每订阅者

struct rx_text_line {
    uint16_t len;
    char     text[kRxLineBytes];
};

struct rx_text_ring {
    volatile uint64_t head = 0;   // 生产者
    volatile uint64_t tail = 0;   // 消费者
    uint64_t          dropped = 0;
    rx_text_line      lines[kRxLineCapacity];
};
```

4 × 128 × 258 B ≈ 132 KiB，全部并进画板那一次堆分配（不增加 alloc/free 对数）；
加上 L2 环（256 槽 + 4 个 2 KiB capture）约 37 KiB，画板总增量约 170 KiB。

#### 文件格式（纯文本，无二进制头）

```
# r8169 rxlog v1
# run=1 salt=<salt> bdf=<BDF> class=ipv4 ethertype=0x0800 sub=0
# start_us=<ktime> l2_cap=256
# fields: n seq len i head hash ktime_us wake_us desc status vlan
rx n=0 seq=3 len=60 i=0 head=ffffffffffff0011223344550800 hash=8f3c1a2e ktime_us=... wake_us=... desc=3 status=0x... vlan=none
full seq=3 len=60 trunc=0 hex=ffffffffffff...
# end_us=<ktime> status=complete matched=8 logged=8 dropped=0 lost=0 torn=0 last_seq=31 last_n=7
```

- `n` = 本类第几帧（连续无跳 = 日志没漏）；`seq` = L2 全局发布序号；
  `i` = 对端帧尾测试头的序号（有则记，无则 `-`）；`len` **不含 FCS**，
  与对端 `spdb_tx.py` 的 `len=` 同口径（RTL 描述符长度含 FCS，驱动减 4）。
- `head` 16 B = 目的 MAC(6) + 源 MAC(6) + EtherType(2) + VLAN TCI(2)；
  有效 EtherType 与 `vlan=` 另列，保证带标签帧也能对账。
- `hash` = FNV-1a 32，覆盖整帧 `[0, len_without_fcs)`，含以太网头、不含 FCS。
- `full` 行：worker 在归还描述符前抓**每类第一帧**（2 KiB capture 槽），
  kshell 渲染成 hex。订阅者拿不到描述符，全帧只能在 worker 侧抓；
  超过 2 KiB 的帧标 `trunc=1`。
- **没有 `# end_...` footer 的文件 = 不完整**（崩溃 / 收尸失败 / 写盘失败），
  不能用来判 PASS。

#### 命名与生命周期

- 同一 `kshell_log.target_uuid` 卷、同一日志目录，和 `kshell_log_<salt>.txt`
  做兄弟文件；**不新增配置键、不新增卷**。
- `<salt>` 用 kshell_log 的 boot salt；`<run>` 是 boot 内递增的本次测试序号。
- 文件名全部 ASCII：`r8169_<salt>_r<run>_rx0_ipv4.txt` 等四个。
- `kshell_log` 非 READY 时：`log=disabled(<reason>)`，不建文件、不报错；
  屏幕/kshell_log 只留 sample 与 counters。
- 写盘失败：该文件标记 `sink=io_error`，后续不再尝试；测试继续跑，
  footer 不写，summary 里明确报出来。

#### 写入方式与崩溃语义

- `open → lseek(end) → write → close`，每块提交。原因：
  `ravenfs_entity_t::open()` 对同一 inode 已有句柄返回 `-RC_ERR_BUSY`；
  `close()` 才是 inode 唯一提交点。短块提交 = 崩溃最多丢最后一个未提交块，
  也不需要在 `shutdown` 时额外处理未关闭句柄。
- 代价：每个 drain tick 每文件一次 open/close。本测试帧率下可接受；
  将来压测再改常驻句柄 + 周期 commit（另一个决策）。
- 落地接口：`src/include/log/aux_text_log.h`（`available` / `compose_path` /
  `append`），实现在 `src/fs/rfs_kshell/rfs_aux_log.cpp`；只允许 kshell 线程调用。

#### 为什么不用 `exec_log_slice`

1. 它的头注写明「单线程 by construction；禁止在其它线程触碰；要跨线程传递
   请先落持久层记录」——订阅者写、kshell 读，正是它明确禁止的用法。
2. 构造/析构/`reset()` 私有，`friend` 只有 `kshell_v2`；r8169 层造不出四个实例。
3. `print()` 每条一次 `operator new` + `vprintkv2`，单条上限 1024 B；
   在订阅者热路径里逐帧分配会污染延迟测量、放大已归档的 16 B/alloc 漂移，
   且链表无上限。全帧 hex（>1024 B）也放不进一条。

`exec_log_slice` 继续只做它该做的事：`interrupt_test` 的摘要/sample 写进
handler 的 `out`，进 kshell_log；不跨线程。

---

## 11. 锁登记（实现 commit 必须同 commit 更新 `Docs/LockDiscipline.md`）

| 锁实体 | 类型 | 保护对象 | 锁序 |
|---|---|---|---|
| `r8169_intr_mask_lock` | spinlock | shadow + `IntrMask` RMW | 独立；不与 waitq/token/log 嵌套 |
| `tx_channel::ring_lock` | spinlock | `cur/dirty/描述符/token/free_bufs` | 独立；出锁后才 block |
| `tx_channel::waitq.lock` | `task_wait_queue` | TX 等待者 | 调度链：`task_wait_queue::lock > task_lock > sched_lock` |
| `rx_waitq.lock` | `task_wait_queue` | rx_worker 等待者 | 同上 |
| `l2.waitq.lock` | `task_wait_queue` | RX subscriber 等待者 | 同上 |
| `l2.ring` | **无锁**（单生产者 + 槽 stamp） | 事件槽 / `published` | 不参与锁序；生产者在 release 后才唤醒 |
| `rx_text_ring[i]` | **无锁**（SPSC） | 文本行 / `head-tail` | 不参与锁序；生产者在 release 后才可见 |
| `board.log_lock` | spinlock | 日志环 | 最低；不得在其它 r8169 锁内获取 |

硬规则：锁内不睡眠、不 `bq_flush_pending`、不 printk、不分配；
`bq_pop_all` 锁内、`bq_flush_pending` 锁外。

---

## 12. 共享核心 / kernel 专有层的隔离（防混用）

> 这是本跳的**第一优先级**：`controller / rx_ring / phy / phy_fw / rmon`
> 必须保持「纯轮询、无锁、无线程、无中断」的契约，能够原样编进
> `init.elf` 和 `panic.elf`；kernel 的中断/线程只允许**单向叠加**在核心之上。

### 12.1 依赖方向

> 落地状态（2026-11-08）：目录拆分、共享源清单、`R8169_CORE_TU` /
> `R8169_KERNEL_LAYER` 守卫、`r8169::kernel` 命名空间、
> `dev_tools/r8169-guard/check.sh` 均已落地；kernel.elf / init.elf / panic.elf
> 三端可编译，TCG `RESULT=KSHELL`，init/panic 的符号检查为 0。

```
kernel 专有层（ISR / rx_worker / tx_channel / L2 / online_intr）
        │  只允许这条边：kernel → core
        ▼
共享核心（r8169::controller / rx_ring / phy / rmon）
        │
        ▼
r8169::platform（唯一外部世界接口：DMA / MMIO / time / log / fine_counter）
```

反方向一律禁止：

- 核心**不 include** 任何 `kernel/` 头、`Scheduler/`、`Interrupt_system/`、
  `util/lock.h`、`bq_system.h`、`ktime.h`、`printk.h`、`FreePagesAllocator`、
  `Kspace_*`、`shell/`、`exec_log_slice`；
- 核心**不出现** `task*`、`spinlock`、`waitq`、`block_if_equal`、`KURD_t`、
  MSI-X 类型；
- 核心**不按 `KERNEL_MODE` 分支**（`KERNEL_MODE` 是构建/ABI 宏，不是功能开关）。

### 12.2 目录与构建：共享源清单只有一份

```
src/arch/x86_64/core_hardwares/r8169/
├── r8169_controller.cpp            # 共享核心（轮询）
├── r8169_rx.cpp
├── r8169_phy.cpp
├── r8169_phy_fw.cpp
├── r8169_phy_fw_play_core.cpp
├── r8169_rmon.cpp
├── r8169_tx_desc.cpp               # 新增：描述符构造 + 门铃（无状态、共享）
├── r8169_bring_up.cpp              # 新增：reset→phy→rx→tx 的共享顺序
└── kernel/                         # 仅 kernel.elf 编译
    ├── r8169_kernel_env.cpp        # kernel_platform（platform 的 kernel 实现）
    ├── r8169_kernel_locate.cpp
    ├── r8169_kernel_fw.cpp
    ├── r8169_kernel_intr.cpp       # MSI-X / 向量 / ISR / mask shadow
    ├── r8169_kernel_tx.cpp         # tx_channel：token / waitq / 帧缓冲池
    ├── r8169_kernel_rx.cpp         # rx_worker + batch_collector
    ├── r8169_kernel_l2.cpp         # L2 事件环
    ├── r8169_kernel_online.cpp     # online/offline（中断开关、spawn worker）
    └── r8169_kshell_commands.cpp   # kshell 命令面
```

共享头仍放 `src/include/arch/x86_64/core_hardwares/r8169/`；
kernel 专有头放同目录下的 `kernel/` 子目录。

**共享源清单只写一份**，例如 `cmake/r8169_core_sources.cmake`：

```cmake
set(R8169_CORE_SOURCES
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/r8169/r8169_controller.cpp
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/r8169/r8169_rx.cpp
    ...
)
```

三个世界各自用同一份清单建 OBJECT 库（编译选项/宏不同，所以 .o 不共用）：

| 世界 | 链接 | platform 实现 | 允许的层 |
|---|---|---|---|
| `init.elf` | `r8169_core_init` + init 实验 wrapper | `r8169_init_env.cpp` | 纯轮询 |
| `panic.elf` | `r8169_core_panic` + panic wrapper | `r8169_panic_env.cpp` | 纯轮询（未来接入） |
| `kernel.elf` | `r8169_core_kernel` + `r8169_kernel_layer` | `r8169_kernel_env.cpp` | 纯轮询核心 + 中断/线程层 |

一条硬规则：**新增共享 `.cpp` 只改 `R8169_CORE_SOURCES`**；如果某个文件只
出现在 kernel 的 source list 里，它就不是核心，必须放进 `kernel/`。

### 12.3 编译期宏：让混用直接编译失败

| 宏 | 谁定义 | 用途 |
|---|---|---|
| `R8169_CORE_TU` | 三个核心 OBJECT 库 | 标记「这是共享核心 TU」 |
| `R8169_KERNEL_LAYER` | 仅 `r8169_kernel_layer` | 标记「这是 kernel 专有 TU」 |

- 所有 `kernel/` 头文件顶部：

```cpp
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel-only header included outside kernel layer"
#endif
```

- 共享核心 `.cpp` 顶部（防 CMake 配错把核心编进 kernel 层）：

```cpp
#if defined(R8169_KERNEL_LAYER)
#  error "shared r8169 core must not be compiled as kernel layer"
#endif
```

- 共享头只允许出现世界无关类型；kernel 层可以 include 共享头，反向不行。

### 12.4 `r8169::platform` 是唯一缝，且不允许长成 kernel 接口

- 现有接口只保留：`dma_alloc/free`、`map_mmio/unmap_mmio`、`now_us/delay_us`、
  `fine_counter`、`timebase`、`log`。
- **禁止**往里加 `interrupt_register`、`spawn_thread`、`lock`、`waitq` 一类方法；
  中断/线程属于 kernel 层，直接调用 kernel API，不经过 platform。
- 三个世界必须各自实现完整 platform；改 `r8169_platform.h` 时三个实现
  （init / panic / kernel）在同一 commit 内补齐，缺一个就是链接失败。
- 平台实现是**唯一**允许同时 include 核心头和世界头的地方
  （例如 `r8169_kernel_env.cpp`）；核心 `.cpp` 永远看不到世界头。

### 12.5 轮询路径与中断路径的切分

| 能力 | 共享核心 | kernel 专有层 |
|---|---|---|
| 复位 / PHY / 固件 / RMON | ✅ `controller` / `phy` / `rmon` | — |
| 同步发一帧（忙等） | ✅ `controller::send_frame` | — |
| 同步扫环（轮询） | ✅ `rx_ring::poll` | — |
| 描述符构造 / 门铃 | ✅ `tx_desc_build` / `tx_doorbell`（无状态） | — |
| TX 提交 + token 等待 | — | ✅ `tx_channel::submit/wait` |
| ISR / MSI-X / 向量 | — | ✅ `r8169_kernel_intr` |
| RX worker / L2 / 订阅者 | — | ✅ `r8169_kernel_rx` / `l2` |
| `online/offline` 生命周期 | — | ✅ `r8169_kernel_online` |
| `bring_up/quiesce` 顺序 | ✅ `r8169_bring_up` | — |

两条防漂移规则：

1. **描述符布局只有一份**：`send_frame` 与 `tx_channel::submit` 都调用
   `tx_desc_build()`，不允许各写一份 `opts1/opts2/addr` 赋值；
2. **提交/完成状态只在 kernel 层**：token、waitq、free_bufs、ISR 扫描
   全部留在 `kernel/r8169_kernel_tx.cpp`，核心类里不出现。

建议把 `poll_test` 里的 bring-up 序列抽成共享 `r8169_bring_up()`（纯搬家，
不改行为）；kernel `online` 调它之后再叠加中断初始化。这样 init / panic /
kernel 的复位、PHY、环启动顺序永远是同一份。

### 12.6 panic.elf 的特别约束

- panic 世界没有调度器/线程，核心必须保持：
  - 不睡眠（只用 `delay_us` 忙等）；
  - 不分配堆（`dma_alloc` 由 panic platform 提供；可返回静态 arena 或失败）；
  - 不加锁、不依赖中断；
  - 无全局构造/析构（与内核纪律一致）。
- panic.elf **只链接 `r8169_core_panic` + panic platform**，绝不链接
  `r8169_kernel_layer`；这样「能不能在 panic 里用」是链接期就能回答的问题。

### 12.7 CI 防混用检查（工具入口）

建议新增 `dev_tools/r8169-guard/check.sh`，作为构建前置：

```sh
# ① 共享核心不得 include 世界头
grep -RInE '#include .*(Scheduler/|Interrupt_system/|util/lock\.h|task_wait_queue|bq_system|ktime\.h|printk\.h|FreePagesAllocator|Kspace_|shell/|r8169/kernel/)' \
     src/arch/x86_64/core_hardwares/r8169/*.cpp \
     src/include/arch/x86_64/core_hardwares/r8169/*.h && fail

# ② 共享核心不得按世界宏分支
grep -RIn 'KERNEL_MODE\|R8169_KERNEL_LAYER' \
     src/arch/x86_64/core_hardwares/r8169/*.cpp \
     src/include/arch/x86_64/core_hardwares/r8169/*.h && fail

# ③ 核心 .o 不得引用 kernel 符号
nm -uC build*/.../r8169_core_*.o | \
  grep -E 'r8169::kernel::|spinlock|task::|bq_|out_interrupt_vec|FreePagesAllocator|Kspace_|ktime::|klog::|exec_log_slice' && fail

# ④ init.elf / panic.elf 不得含 kernel 层符号
nm -C init.elf panic.elf | grep -E 'r8169::kernel::' && fail
```

另加一个宿主链接测试：核心 + fake platform（`tests/host/`），
用 `-DR8169_CORE_TU` 编译，不提供任何 kernel 头；链接通过 = 核心没有
偷偷依赖世界。

### 12.8 快速禁止清单

```
❌ 核心 include Scheduler / Interrupt_system / lock / bq / ktime / printk / shell
❌ 核心里出现 task* / spinlock / waitq / token / MSI-X / KURD_t
❌ 核心按 KERNEL_MODE 分支
❌ 共享 .cpp 只加到 kernel 的 source list
❌ 在 r8169::platform 里加中断/线程方法
❌ init.elf / panic.elf 链接 r8169_kernel_layer
❌ 两份描述符构造 / 两份 bring-up 顺序
```

---

## 13. 里程碑阶梯（每跳可编译 + TCG `RESULT=KSHELL`）

> **设计方 2026-11-08 划定（M1a / M1b 边界）**：先把 L2 事件环 + 四个
> RX 订阅者 + 每类文本日志单独做成一跳（M1a，仍用软件 `worker kick`），
> 再把 ISR 门铃接上同一套订阅者（M1b）。两步都不唤起 TX 组。
>
> 理由：一次只引入**一类**新机制（发布/订阅 / 中断 / 并发编排），失败时能
> 立刻定位到层；把「路径通不通」「中断通不通」「并发编排对不对」拆开验。
> TX channel 与 TX submitter 后移 M2.2。

| 里程碑 | 内容 | 新增机制 | 判据 |
|---|---|---|---|
| **M0.0** | 隔离基座：共享源清单单份 + 目录/宏/CI 守卫 | — | ✅ 2026-11-08 `0dc119e` |
| **M0.1** | `r8169_bring_up()` 纯搬家（`poll_test` 改为调用） | 无（纯重构） | ✅ 2026-11-08（编译 + TCG；实机逐行对比待跑） |
| **M0.2** | `online/offline` 骨架，`init_interrupts=false` | 状态机 + 生命周期 | ✅ 2026-11-08（编译 + TCG；实机幂等待跑） |
| **M0.3** | MSI-X 管线：表映射 / entry 编程 / 向量申请释放 | MSI-X | ✅ 2026-11-08（编译 + TCG + 宿主单测 + **实机 PASS**） |
| **M0.4** | `rx_worker` 骨架（软件踢，无中断） | 线程 + 唤醒 + 收尸 | ✅ 2026-11-08（编译 + TCG + **实机 PASS**） |
| **M1a** | **L2 事件环 + 四个 RX 订阅者 + 每类文本日志**（软件踢，无中断） | publish/subscribe + 四类过滤 + 文本环 | 见 §13.5a |
| **M1b** | **RX 中断闭环**：ISR 门铃接上 M1a 的同一套订阅者 | 中断 + 线程联动 | 见 §13.6 |
| **M1.1** | 异常路径：阶段超时 / abort / `offline_quiesce` | 故障注入 | 人为卡死能 1 s 内收场 |
| **M2.1** | 订阅者扩展（按类型队列 / 更大规模；仍无 TX） | demux / 压测 | 扩展后 `lost=0`、序号连续 |
| **M2.2** | `tx_channel`（token / 环满谓词 / 帧池）+ TX submitter | 提交-完成 rendezvous | 宿主 token 单测 + TCG |
| **M2.3** | ISR 完成扫描 + N×M 混合压测 + 与对端对账 | 并发编排 | §10.2 全项对上 |
| **M3** | 长稳 + `real_mechain_test` 报告 + 文档升 spec | — | 真机长跑无 PANIC |

### 13.0 里程碑免测判据：init.elf 回归什么时候必要

> 2026-11-08 设计方确认：**不**为每个里程碑都上机跑一遍 init.elf 回归。

每个里程碑收尾时对比 `sha256 init.elf`：

| 情况 | 处理 |
|---|---|
| **逐字节不变** | 免 init 实机回归；把 sha 写进 commit message |
| **变了** | 必须实机回归（开机到 `kshell>` 即可，不必跑实验） |

为什么这条判据成立（三条可验证的事实，而不是"我觉得没事"）：

1. **init 侧的 r8169 实验默认全关**：`var/boot.cfg` 里
   `init.leave_with_log.r8169_*`（probe / reset_experiment / tx_hello /
   clock_ruler / tx_timeline / fwd_window / rx_window / rx_reset / jumbo）
   全为 `0`。共享核心虽然在 init.elf 里，正常启动时**没有调用者**。
2. **TCG 跑的是同一个 init.elf**：能到 `kshell>` 就说明 UEFI 入口、探硬件、
   建页表、加载 kernel.elf、跳转这一整段没被破坏。
3. 于是剩下的唯一风险是「链接输入变了导致镜像变了」，而这条用 sha 直接回答。

必须重新判定（即视同"变了"）的三种情形：

- `cmake/r8169_core_sources.cmake` 或共享核心文件被改动；
- init 侧开始调用共享核心的新函数；
- **panic 接入 r8169**（§12.6）—— panic 世界的实机行为 TCG 替不了。

### 13.1 M0.1 — `bring_up()` 纯搬家

- 把 `poll_test` 里的复位 / PHY / 固件 / 环启动顺序抽成共享
  `r8169_bring_up()`，`poll_test` 改为调用它。
- 为什么排第一：M0.2 的 `online()` 必须复用同一顺序，否则立刻出现两份
  bring-up（§12.8 禁止项）。先搬家，再叠中断，顺序永不打折。
- 判据：`poll_test` 实机日志与搬家前**逐行一致**（同一台机、同一对端）。
- 不做：任何行为改动、任何 kernel 层改动。
- 落地状态（2026-11-08）：`bring_up_check()` + `bring_up()` 已进共享核心
  （`r8169_bring_up.{h,cpp}`，进 `cmake/r8169_core_sources.cmake`），
  `poll_test` 改为调用，日志文本除前缀由 `params.tag` 给出外一字未改。
  唯一偏差：RMON/scratch 的 DMA 分配挪到 `bring_up()` 之前（原来是夹在
  `rx.setup()` 与首次 `hw_reset` 之间），符合「设备没被碰过时回滚最便宜」
  的原意；成功路径日志不变。已过编译 + TCG `RESULT=KSHELL`，
  **实机逐行对比尚未执行**。

### 13.2 M0.2 — `online / offline` 骨架（无中断）

- 新增 `kernel/r8169_kernel_online.cpp`：
  - `driver_state { OFFLINE, ONLINE_POLL }`；
  - `online(bdf, init_interrupts=false)`：locate（临时打开 Command.MEM，
    关闭推迟到 `release`）→ `bring_up()` → `rx.start` → 本跳的「ARM」=
    `IntrMask=0` + `IntrStatus=0xFFFF`（无中断世界）；
  - `init_interrupts=true` 时返回明确「未实现」错误码，**不得静默降级**；
  - `offline()`：停 MAC → 归还 TX/RX 环 → unmap → 恢复 Command → 资源计数归零。
- 判据：TCG `RESULT=KSHELL`；实机 `online → offline → online` 幂等；
  `dma_allocs==dma_frees`、`mmio_maps==mmio_unmaps`；重复 `online` 返回错误码
  而不是踩内存。
- 不做：中断、线程、MSI-X。`poll_test` 一个字不动。
- 落地状态（2026-11-08）：`kernel/r8169_kernel_online.{h,cpp}` 已落地。
  对象（controller / rx_ring / phy）与平台单例全部落静态存储
  （`alignas` + placement new，禁全局构造函数），因为它们的生存期必须跨
  kshell 命令；日志切片是 handler 栈对象，用 `rebind_sink()` 在入口挂、出口解。
  `quiet_interrupts()` 一并从 kshell 文件搬进本模块（poll_test 改调它，行为不变）。
  子命令 `r8169 online <BDF> [intr]` / `r8169 offline` 已暴露（§14 第 9 条）。
  `init_interrupts=1` 返回明确错误，不静默降级。
  `poll_test` 增加一条互斥检查：设备已 online 时拒绝执行（否则会把在线对象
  脚下的环复位掉，随后的 `offline` 面对的就是过期对象）。
  已过编译 + TCG；**实机幂等与资源归零尚未执行**。
  init.elf 未重建（mtime 早于同次构建的 kernel.elf，init 侧输入零改动）。

### 13.3 M0.3 — MSI-X 管线（无事件源）

- 读 cap 布局（`table_bar` / `table_size` / PBA）→ map table → entry 编程
  （`addr`/`data`/vector control）→ `out_interrupt_vec_alloc` / `free`。
- 释放顺序与失败回滚是本跳的重点：申请一半就失败必须能干净退回。
- 判据：宿主单测用已归档的真机 cap dump 解析布局；实机/TCG 上
  alloc → program → mask 全源 → free 全通，`isr_count==0`（没有源放开）。
  资源判据要写准：设备**在线期间** `dma_live` 恒为结构值（TX 环 + TX 帧 +
  RX 环 + 256 RX 缓冲 = 259）、`mmio_live` 至少 1（BAR 窗口），所以
  「归零」只在 `offline` 之后成立；MSI-X 本跳的正确判据是
  **`dma_live` 前后不变、`mmio_live` on 后 +1 / off 后 −1**。
- 为什么单列：MSI-X 的失败形态全是「当时看着没事、后面莫名其妙」
  （table 没映射、entry 地址写错漏、vector 没释放），越早隔离越省事。
- 不做：任何事件位、任何 ISR 逻辑。
- 落地状态（2026-11-08）：
  - `kernel/r8169_msix_decode.{h,cpp}`：**纯**解码（吃 256 B 配置空间快照），
    宿主单测 `tests/host/r8169_msix_decode_test.cpp` 与 kernel.elf 编同一份源码；
  - `kernel/r8169_kernel_msix.{h,cpp}`：映射表 → 全表项 Mask → 申请向量 →
    编程 entry 0（保持 Mask）→ `Enable|FunctionMask`；
  - 表在 **BAR4**（`kernel_locate` 只映射第一个内存 BAR＝BAR2），所以 MSI-X
    自己从 `dev.bars` 取 BAR4 基址再单独 `map_mmio`；
  - 子命令 `r8169 msix on|off`（要求设备已 online），输出带
    `dma_live/mmio_live`，便于不看 offline 也能判资源归零；
  - 意外中断记账：`stray_irqs` 恒应为 0，非 0 即掩码纪律有漏。
  - **真机配置空间原值不进本仓**（CONSTITUTION §7.8），放在
    `real_mechain_test/data/r8169_msix_cfgspace_lpvice_0000-03-00.0.txt`；
    宿主单测默认用脱敏合成夹具，需要真值时把该路径作为 argv[1] 传入。
  - 已过编译 + TCG + 宿主单测（PASS，含真机 dump 用例）；
    **实机 PASS（2026-11-08）**：两轮 `msix on → off` 均 OK，`stray_irqs=0`，
    向量 `0x22 → 0x23`（释放后可重分配），`dma_live` 全程 259 不变、
    `mmio_live` on 后 +1 / off 后 −1，`offline` 收尾 `live=0/0`。
    机器原值与原始日志见 `real_mechain_test`
    （`logs/20261108-1549_lpvice_m03_msix.md`）。

### 13.4 M0.4 — `rx_worker` 骨架（无中断）

- `spawn` 一个 worker，`block_if_equal(&rx_wake_seq, ...)` 等待；
  kshell 手工 `rx_wake_seq++` 踢它，它 drain 一遍（环里没包，只确认全 `OWN=1`），
  写一行 `worker alive round=k`，回去等。
- `offline()` 加入 `rx_stop + rx_wake_seq++ + zombie_observe` 收尸路径。
- 画板、日志环、`rx_waitq` 全部落静态 BSS（§8.1），本跳把它们的生存期先立住。
- 判据：TCG + 实机 spawn/reap 成功；L0 行数 == 踢的次数；abort 后 1 s 内退出。
- 不做：中断、L2、订阅者、TX。
- 落地状态（2026-11-08）：
  - `kernel/r8169_kernel_rx.{h,cpp}`：worker 入口 + start/stop/kick；
  - 等待协议照 i8042 订阅者：`block_if_equal(&board->rx_waitq, &wake_seq, seen,
    wait_other)`；唤醒是 `wake_seq++` → 锁内 `bq_pop_all` → 出锁
    `bq_flush_pending`（先 pop 后 flush 是硬纪律）；
  - 循环里两处 `if (stop)`：进阻塞前一次、醒来后一次 —— 停止请求本身
    就是一次唤醒，醒来必须先看它；
  - 伪唤醒（`wake_seq == seen`）直接回到等待，不做假工作；
  - 收尸预算 1 s，超预算**不收尸、不清 tid**，保留现场交给上层（草案 §9.2）；
  - `offline()` 里先停 worker 再拆 MSI-X 再还环 —— 环被 release 之后
    worker 再 drain 就是 UAF；
  - `board off` 在 worker 活着时直接拒绝。
  - **调度器绑核能力已确认不存在**（`creat_kthread` 无 CPU 参数，
    `belonged_processor_id` 是调度时被写的），所以 `worker_cpu` 只作观测，
    判据里不出现「必须绑到 X 核」。
  - 已过编译 + TCG + **实机 PASS（2026-11-08）**：`rounds=3` == kick 次数，
    三轮 drain 共 36 帧（环里真有包，poll/归还描述符顺带走通）；重复
    `worker start` 被拒；`stop` 后 `active=0`、`tid` 归零、`rounds/frames`
    保留；`offline` 收尾 `live=0/0`。
  - 实机还确认了两件事：`launch_cpu=0` 而实际跑在 `cpu=1`（绑核不存在，
    判据不得固定 CPU 号）；画板每轮 `on` +10888 B、`off` 全额退回，
    但 `used_bytes` 每轮多 16~17 B 稳定漂移。
  - ⚠️ **该漂移已按设计方 2026-11-08 指示归档为缺陷，暂不深究**：
    `Docs/Debug/BUG_heap_live_drift_alloc_free.md`（对象本身不漏，
    但 live 计数每轮 +1；是统计错还是真泄漏未定）。
    判据不变：**固定次数 alloc/free 之后 `used_bytes` 必须精确回到初值**，
    在缺陷修掉之前，本跳的"不泄漏"结论只到"10888 B 对象是对称的"这一层。
  - 报告与原始日志：`real_mechain_test` `6cff855`
    （`logs/20261108-1609_lpvice_m04_board_worker.md`）。

### 13.5a M1a — L2 事件环 + 四个 RX 订阅者（软件踢，无中断）

> 设计方 2026-11-08 拍板：`rx_worker` 已实机验证，下一跳先上线
> RX_subscribers 组线程，按 EtherType 各订阅一类，四个刚好：
> IPv4 `0x0800` / IPv6 `0x86DD` / ARP `0x0806` / SpDB `0x88B5`。
> 仍用 `worker kick` 喂，不接中断；中断留给 M1b。

#### 组成

| 环节 | 来源 / 新增 |
|---|---|
| `bring_up` / `online` / `rx_worker` | M0.1–M0.4 |
| L2 事件环 | 新增 `kernel/r8169_kernel_l2.{h,cpp}` |
| 四个订阅者 + 文本环 | 新增 `kernel/r8169_kernel_rx_sub.{h,cpp}` |
| 每类文本落盘 | 新增 `kernel/r8169_kernel_rxlog.{h,cpp}` + 日志层的 aux 文本 API（§10.3） |
| `r8169 sub` 命令面 | 新增（手动节拍，见下） |

#### 数据流

```
rx_worker（唯一描述符消费者）
  poll → 严格校验（FS/LS、RxRES/RxCRC/RxRUNT/RxRWT==0、len 范围）
       → 去 FCS → 分类 EtherType（含一层 VLAN）
       → FNV-1a 32 + head 16B + 帧尾测试头
       → 写 L2 槽（seq / stamp）→ published++
  poll 返回后：锁内 bq_pop_all(l2.waitq) → 出锁 bq_flush_pending

subscriber[i]（四个固定过滤器）
  seen = l2.wake_seq                     // 先记谓词，再读数据
  block_if_equal(&l2.waitq, &wake_seq, seen, wait_other)
  醒来按 cursor 批量读；落后超过环深 → 跳到最旧可用项 + lost++
  EtherType == filter → vprintkv2 一行 → rx_text_ring[i]
  cursor += n
```

- L2 是**单生产者 + 多消费者**；每个订阅者独立 cursor，慢订阅者只丢自己的；
- 等待谓词是独立的 `l2.wake_seq`（worker 每批 +1，`sub stop` 也 +1），
  不是 `published`：`published` 只有 worker 一个写者，stop 若去改它就会变成
  第二个写者，还会在数据序列里留一个没有槽的洞；
- L2 不做协议过滤：四个订阅者都看同一份事件流，各自按 EtherType 过滤；
  四类互斥，所以每帧只会进一个文件；
- `other`（非四类）由 worker 计数，不写文件；
- VLAN：外层 `0x8100/0x88A8` 时取内层 EtherType，日志记 `vlan=<tci>`。

#### 命令面（手动节拍）

> 设计方 2026-11-08：先用手动子命令，不上自动 `interrupt_test` 编排——
> 这样才能自由控制“对端什么时候发、本端什么时候踢”。

```
r8169 online <BDF>
r8169 board on
r8169 worker start
r8169 sub start          # 起四个订阅者；写文件头（日志卷 READY 时）
（对端按四类发帧）
r8169 worker kick        # 视需要多次；一次 drain 最多 256 描述符
r8169 sub stats          # drain 文本环 → 文件，打 per-class counters
r8169 sub stop           # stop 谓词++ → pop/flush → 收尸 → 最后 drain → footer
r8169 worker stop
r8169 board dump
r8169 board off
r8169 offline
```

- `sub start` 要求 `worker` 已启动；重复 start 拒绝；
- **订阅者不追溯历史**：`sub start` 时把 cursor 对齐到当前 `published`，
  此前已发布的帧不会补发。每个订阅者把 `start / cursor` 记进观测槽，
  `sub stats` / footer 都打印，用来一眼区分「没收到」和「启动前就发完了」；
- `worker kick` 打印 `l2_published` 与 `sub_active`：`sub_active=0` 时踢出来的
  事件只留在环里，没有消费者（实测踩坑：先 kick 后 start → 四个订阅者
  全部 `matched=0` 而 `published=70`）；
- `worker stop` 在订阅者活着时拒绝（先 `sub stop`）；
- `board off` 在 worker 或订阅者活着时拒绝；
- `offline` 顺序：先停订阅者 → 停 worker → 拆 MSI-X → 还环；
- 四个过滤器是编译期常量，不加命令参数。

#### 验收判据

1. 四个订阅者 spawn 成功，`ready=1`；重复 `sub start` 被拒；
2. `worker_rounds == kick 次数`；
3. 每类 `matched` == 对端该类发送数（测试窗口内）；`sum(matched) + other == published`；
4. 低速率下每类 `logged == matched`、`lost=0`、`torn=0`；环满时 `dropped` 明确计数；
5. 四个文件都有 header 与 footer；`n` 连续；逐帧 `len/head/hash/i` 与对端日志对上；
6. `sub stop` 四个线程 1 s 内全部收尸；`offline` 收尾 `live=0/0`；
7. TCG `RESULT=KSHELL`；无日志卷时 `log=disabled`，但 counters 与 sample 仍可判路径；
8. 全程**未** spawn TX 组；只有四个固定 RX 订阅者。

#### 不做

- ISR / 门铃（M1b）；TX channel / submitter（M2.2）；完整帧池/refcount；
- 每类型队列 demux（M2.1 再议）；自动 `interrupt_test` 编排（M1c）。

#### 分笔落地（每笔可编译 + TCG）

| 笔 | 内容 | 判据 |
|---|---|---|
| 1 | L2 事件环 + worker 发布；`board dump` 显示 `published` | 编译 + TCG；`board dump` 计数 |
| 2 | 四个订阅者 + 文本环 + `sub start/stats/stop`（先只上屏/样本） | 编译 + TCG + 实机 counters |
| 3 | aux 文本落盘 + 四个 `.txt` + header/footer + 每类首帧 capture | 编译 + TCG（无卷降级）+ 实机文件对账 |

> 每笔单独 commit；第 1 笔不引入任何线程，第 2 笔不引入任何文件 I/O，
> 第 3 笔才把 FS 接进来——失败时能立刻定位到“发布/订阅”还是“落盘”。

### 13.5 M1b — RX 中断闭环（在 M1a 之上接 ISR）

组成（全部是前面里程碑的拼装，不引入新机制）：

| 环节 | 来源 |
|---|---|
| `bring_up()` | M0.1 |
| `online/offline` 状态机 | M0.2（本跳把 `init_interrupts=true` 接上） |
| MSI-X 表 + 向量 | M0.3 |
| `rx_worker` 生命周期 | M0.4 |
| L2 事件环 + 四个订阅者 + 文本日志 | M1a |
| ISR 门铃 + 唤醒 | 新增（唯一新代码，见 §5.1） |

- `online(init_interrupts=true)`：`bring_up()` → MSI-X → spawn `rx_worker`
  → ARM（**只放开 RX 相关事件位**，TX 侧保持 mask）。
- ISR 只做门铃：读 `IntrStatus` → 写回清 → mask RX 源 → `rx_wake_seq++`
  → 唤醒；不做任何收包、不打印、不分配。
- `rx_worker`：drain → 严格化 → 发布 L2 → 归还描述符 → 重开 RX mask。
- **M1a 已实现 L2 + 四个订阅者；M1b 只把 `worker kick` 换成 ISR 门铃，
  订阅者 / 文本环 / 落盘一行不改。** 这样失败时只可能是 ISR/掩码，
  不会是发布/订阅/日志。

### 13.6 M1b 验收判据（缺一不算过）

> M1b 是“M1a 的四类订阅路径 + ISR 门铃”。M1a 的 per-class 对账判据
> （§13.5a 第 1–8 条）继续有效；本表只列 ISR 新增项。

1. 对端（PSLaptop）按 EtherType 发 IPv4 / IPv6 / ARP / SpDB 各若干帧；
2. 每帧 L0 行的 `seq / len / 头 16B / hash / i` 与对端日志**逐项对上**（§10.2）；
3. RMON rx 增量 == L0 行数 + `other`（第三方证人，§10.2）；
4. `isr_count>0`、`rx_irq_count>0`；spurious 只报告不判负；
5. `rx_worker` 与四个订阅者全部收尸成功，`offline()` 后 clean 计数归零；
6. TCG `RESULT=KSHELL`，实机无 PANIC、无 UAF；
7. 全程**未** spawn TX 组；`nm` 证明 TX channel 符号未被引用（RX 订阅者是
   M1a 的固定四个，不算“组”）。

### 13.7 命令面与开关

`r8169 interrupt_test <BDF>` 保持唯一参数。M1a/M1b 阶段先用手动子命令
（`online / board / worker / sub`）控制节拍；自动编排是 M1c。

M1c 的 `interrupt_test` 形态由编译期常量决定，不新增运行时开关：

```cpp
constexpr bool kEnableTxGroups        = false;  // M2.2 打开
constexpr bool kEnableRxSubscribers   = true;   // M1a 起打开
constexpr bool kEnableL2Ring          = true;   // M1a 起打开
```

M1a/M1b 不开 TX 组；`interrupt_test` 自动编排（spawn/stop/reap/supervise）
留到 M1c，届时复用同一套 `sub` 实现，只加阶段预算与 verdict。

---

## 14. 需要设计方拍板的点

> **已定（2026-11-08）**：M1 拆成 **M1a**（L2 事件环 + 四个 RX 订阅者 +
> 每类文本日志，仍用软件踢）与 **M1b**（ISR 门铃接上同一套订阅者）。
> M1a 的日志容器用定长文本环（§10.3），**不用 `exec_log_slice`**；
> 命令面先用手动 `r8169 sub` 子命令，自动 `interrupt_test` 编排留 M1c。
> M1a/M1b 不唤起 TX 组；TX 帧池顺延 M2.2。

1. `online/offline` 放 kshell 线程、接受 bring-up 不在 kshell 超时保护内，是否确认？
2. `rx_worker` 由 `online(init_interrupts=true)` spawn、`offline` 按 `intr_active`
   叫停，是否确认？
3. ~~组默认 `1 TX + 1 RX`~~ —— M1a/M1b 只有四个固定 RX 订阅者，
   无 TX 组；TX 帧池顺延到 M2.2。
4. L2 事件只带「元数据 + 前 64 B 帧头快照」，完整帧池/refcount 留到下一跳，
   是否接受？（**M1a 落地**；全帧只抓每类首帧，见 §10.3）
5. ~~TX 帧缓冲池 `kTxBufCount`~~ —— 顺延到 M2.2。
6. 阶段预算表（§9.1）是否按这个数值？
7. 收尸失败走 `offline_quiesce`（停 MAC/mask，不释放环），是否认可？
8. `interrupt_test` 是否要顺带把 `poll_test` 迁到 `online(init_interrupts=false)`？
   （建议本跳不动 `poll_test`，只让新命令用 online。）
9. `online/offline` 是否要同时暴露成 `r8169 online <BDF> [intr]` / `r8169 offline` 子命令，
   方便手工调试？还是本跳只作为 `interrupt_test` 的内部生命周期、不扩命令面？
   **（已定 2026-11-08：暴露。理由：M0.2 的验收项——幂等、资源归零——
   没有可调用面就无法在真机上验。收回只是删两处注册项。）**
10. §12 的隔离方案是否认可：共享源清单单份 + `kernel/` 子目录 +
    `R8169_CORE_TU` / `R8169_KERNEL_LAYER` 宏 + CI 符号检查？
    **（已定：2026-11-08 落地并提交 `0dc119e`，本条转为记录）**
11. `poll_test` 的 bring-up 序列是否先抽成共享 `r8169_bring_up()`（纯搬家，
    不改行为），作为隔离基座的第 0 跳？
12. §10.1 / §10.2 的取证口径已定（L0 恒开 + 每类首帧全文、内容对账、
    RMON 作第三方证人、offload 全程关）。hash 项**已定：FNV-1a 32**
    覆盖整帧 `[0, len_without_fcs)`，对端脚本同实现（`spdb_tx.py` 需补）。
13. §13 的里程碑阶梯已改为 M0.1 → M0.4 → **M1a** → **M1b** → M1.1 →
    M2.x → M3；M0.3（MSI-X 单列）与 M0.4（worker 先软件踢）的切法保留。
14. 四个订阅者固定为 IPv4/IPv6/ARP/SpDB，编译期常量，不加命令参数
    —— **已定（2026-11-08）**。
15. 文本环容量/行宽（128 × 224 B）与文件名
    `r8169_<salt>_r<run>_rx<i>_<class>.txt` —— **已定（2026-11-08）**，
    实机后可调常量，不改命令面。
16. 对端帧尾测试头（`magic "RXT1"` + `run_id` + 序号）与“帧长 ≥ 60 B，
    不依赖网卡补 padding” —— 待对端脚本确认；`spdb_tx.py` 目前没有
    hash，也没有这个尾头，需要在 `real_mechain_test` 侧补。

---

## 15. 与第一跳的关系

- `poll_test` 保留：无中断、单线程、同步轮询的基线；中断路径失败时用它区分
  「设备坏了」还是「中断/线程路径坏了」。
- 两者共用：BDF 解析、locate、共享 controller/rx/phy/rmon、PHY 固件、
  B/L/J 判据、直接关机/资源归零。
- 新增层：`online/offline` 状态机、MSI-X、ISR、`rx_worker`、L2、线程组。
  共享核心继续保持「无锁、无线程、同步」的契约，不被本跳污染。
