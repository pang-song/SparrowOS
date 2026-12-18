# r8169 RX：D0 / D1 / D2 落地草案（目标 = D2 压测）

> 状态：**历史草案**。2026-12-09 设计方裁定 r8169 进入正式收发时代，
> `r8169 rx_d1` / `rx_d2` 调试命令面已从代码删除（见 commit
> `r8169/kshell: 删除 rx_d1/rx_d2 调试作业面`）；本文只保留当时的设计记录，
> 不再描述现役命令。
>
> 原状态：**draft**（未编译、未上机；设计方审定前不动 `src/`）。
> 简历：2026-12-02，设计方口径「r8169 接下来做 RX，照 e1000e 的路径图与
> `var/e1000e_rx_d1_and_d2_fake_code.txt` 的伪代码，目标是 D2 压测」。
>
> 输入（不改动，只引用）：
> - `Docs/NIC_I219/e1000e_rx_stream_draft.md`（路径图：D0 → D1 → D2 分界、§2 两个环、
>   §3 ISR 顺序、§4 arm/disarm、§5 分类计数、§6 协商协议）
> - `Docs/NIC_I219/e1000e_rx_d0_draft.md`（D0 的实验设计与判据形状）
> - `Docs/NIC_I219/e1000e_rx_d1_draft.md`（D1 命令面/实体交互/计数自洽式/压测事故）
> - `Docs/NIC_I219/e1000e_rx_d2_draft.md`（D2 单消费者阻塞唤醒、丢唤醒修复、linger）
> - `var/e1000e_rx_d1_and_d2_fake_code.txt`（kshell 进程 / SUT_thread / rx_isr /
>   spbd_buff 的四段伪代码）
> - `Docs/r8169/rx_delivery_draft.md`（TX=rendezvous / RX=publish-subscribe，
>   L1/L2/L3 三段切开）
> - `Docs/r8169/rx_first_hop_draft.md`（init 世界已跑通的 W-R1/W-R2/W-R3：环形状、
>   FCS 口径、`rxdvgate`、复位后重来）
>
> 机器事实、原始日志、tester 侧记录只落 `real_mechain_test`。
>
> **2026-12-02 后续**：正式 RX（sink 注册 + ISR 分发 + `online` 常开）的接口
> 与纪律见 `Docs/r8169/rx_sink_draft.md`。
>
> **S0-c2 已落地（同上日期）**：设备内嵌槽环与 `rx_arm/rx_disarm/rx_slot_*`
> 已删除，槽环搬进 `src/net/spdb/spdb_rx.*`；`rx_d1/rx_d2` 命令现在通过
> `spdb_rx_start(dev, depth, stride)` 注册 sink、从 `spdb_rx_take/wait` 消费。
> 本文 §3.2 / §6 / §7 中「设备内嵌槽环 / `rx_slot_*`」的描述是当时的设计
> 记录，**不再是代码现状**；判据与线上格式不变。

---

## 0. 一句话

**r8169 的 RX 在 kernel.elf 里一行都没有**（`device_v1.hpp` 明确写着「RX 不进入本头」），
所以不能直接抄 e1000e 的 D2，只能按同一把尺子重新走三级：

```
RX0 (D0)  纯轮询、无中断、无槽环        → 证明这颗 8168H 的环/长度/FCS/过滤是通的
RX1 (D1)  ISR → 分类 → 槽环 → 睡眠轮询  → 证明中断面、槽满与交还解耦、arm/disarm 无 UAF
RX2 (D2)  消费者阻塞在槽环、ISR 唤醒    → 证明 wait_blocks == wait_wakes
RX3       实机 D2 压测（9K / 1.5K / 64B，linger）
```

每一级只引入一个变量，且**上一级同时是下一级的对照工具**。RX0 的 `r8169 rx`
曾充当这个对照（回答「中断路径坏了但环是好的」），但按 §0.1 第 5 条已在
RX4 删除；对照能力改为保留内核内的非交付式扫描 `rx_poll()`（不对外暴露命令）。

---

## 0.1 设计方裁定（2026-12-02）

1. **槽环归属 = 设备内嵌**（照伪代码 `dev.rx_spbd_buff_arm()`），不抽公共模块；
2. **1024 × 16 KiB 照伪代码**，不缩水。内存占用有既有证据：LpVice 上
   online/offline 循环时 FPA 占用率极低（`meminfo` 数据），分配能成功；
3. **tally 计数器必须读** —— 「谁也猜不准哪个地方会出幺蛾子，必须有观测手段」，
   所以 `DTCCR` dump 是 D0/D1/D2 的硬要求，不是可选加分项；
4. **64 B 窗要跑**，但按丢帧预期判读（不是失败）；
5. **`r8169 rx`（D0）命令在 D2 收口后删除** —— 它只是 D0 的取证工具，
   不留成常驻命令面。

---

## 1. r8169 与 e1000e 的硬差异（照抄前必须先看清）

| 维度 | e1000e | r8169（本草案） | 影响 |
|---|---|---|---|
| 完成判据 | 描述符 `DD` 位（wb.status_error） | **`opts1.DescOwn == 0`** | 判据换成 OWN，没有 DD |
| 交还方式 | 推 `RDT` 门铃（环留一格） | **逐描述符重写 `opts1/opts2`** | **没有 RDT**；「交还与丢弃解耦」天然成立（丢帧也照常重写） |
| 描述符复写 | 硬件只覆写 offset 0..7，需重填 `buffer_addr` | 硬件覆写 `opts1`（长度+状态）与 `opts2`（VLAN） | **每次交还必须重写两个 dword + 地址按原值保留**；`addr` 不被覆盖，但 `opts1/opts2` 必须整写 |
| 长度口径 | `SECRC=1` → 不含 FCS | **含 4 B FCS**（Linux `pkt_size -= ETH_FCS_LEN`） | 交付前 `len - 4`；60 B 帧描述符读 **64** |
| 缓冲尺寸 | `RCTL.BSEX/BSIZE` 多档（D0 的自变量） | 固定 **16383**（`R8169_RX_BUF_SIZE`），`RxMaxSize=16384` | **没有 BSIZE 自变量**，D0 少一整个维度 |
| 环尾 | `RDLEN` 规定环长 | 最后一个描述符打 **`RingEnd`** | 重写时必须保留 `eor` 位 |
| 中断 | `ICR` 一次读即应答；`IMS/IMC` 单写者 | `IntrStatus` W1C + `IntrMask` 读改写；**当前 ISR 出口无条件写常量 `kTxIntrMask`** | **必须先做 `intr_mask_armed_` 单写者修复**（= e1000e R2a） |
| 硬件计数 | `GPRC/MPC/RNBC/...` 直接读 | **`DTCCR` 的 tally DMA**（`RxOk/RxEr/MissPkt/FAE`） | D1/D2 的「MAC 到底收了多少」要新写一次 dump 协议 |
| 巨帧 | I219 有 K1/3 KB FIFO 一大串坑 | VER_46 巨帧「免费」（`rtl_jumbo_config` 走 default） | r8169 的 9K 风险低得多 |

一条容易踩的：**r8169 的 `RX128_INT_EN`**（`RxConfig` bit15，Linux 对 VER_40..52 置 1）
使 `RxOK` 不是「一帧一次中断」。ISR 必须允许「进了中断但一个描述符都没完成」，
且**帧数只能数描述符，不能数中断**（`rx_first_hop §3.3` 已写死）。

---

## 2. 寄存器编程（照 `rtl_hw_start` 的顺序，不「讲道理」重排）

本驱动 `online()` 现到 `tx_ready` 为止；RX 由**测试作业**在 arm 时建立
（与 e1000e D1/D2 的裁定 7 同口径：`online/offline` 不改去调 `rx_arm`）。

```
rx_setup(buf_bytes = 16384):
  1. 分配：环 256 × 16 B（4 KiB，页对齐）+ 每描述符一块 16 KiB 缓冲（逐块申请）
  2. 填 256 条：addr = 缓冲 PA; opts2 = 0; opts1 = DescOwn | eor? | 16383
     最后一条 opts1 |= RingEnd
  3. Cfg9346 = Unlock
       RxMaxSize = 16384                    // Linux: R8169_RX_BUF_SIZE + 1
       CPlusCmd &= ~(RxVlan | RxChkSum)     // 契约：VLAN 留在帧内、校验和走软件
     Cfg9346 = Lock
  4. RxDescStartAddrHigh / Low（先 high 后 low）；回读校验
  5. ChipCmd |= CmdRxEnb                   // Linux 先使能、后配 RxConfig
  6. RxConfig = RX128_INT_EN | RX_MULTI_EN | RX_DMA_BURST | RX_EARLY_OFF
               | accept(BC|MC|MyPhys)      // 0x0e，不置 AcceptErr/AcceptRunt
  7. MAR0..MAR0+28 = 0xFFFFFFFF            // Linux rx_mode 的组播哈希全通
  8. ChipCmd.RxBufEmpty 回读 / RxConfig 回读，进报告
```

- `MISC.rxdvgate` 的清位**已在** `hw_start_8168h_1()`（`device_v1_tx.cpp:163`）里做过，
  RX 侧不再重复；报告里回读一次作为证据。
- 顺序依据：Linux `rtl_hw_start()` 把 `rtl_set_rx_max_size` 与
  `rtl_set_rx_tx_desc_registers` 放在 `Cfg9346` 解锁窗口内，然后
  `ChipCmd = CmdTxEnb|CmdRxEnb`，再 `rtl_init_rxcfg`，最后 `rtl_set_rx_mode`。
- `rx_teardown()`：`ChipCmd &= ~CmdRxEnb` → 等 10 ms（在飞 DMA 落地）→
  零化 `RxDescStartAddr` 并回读 → 释放缓冲与环。零化沿用 `quiesce()`
  已有的「显式零化 + 回读」纪律（复位不清环基址，真机已证）。

### 2.1 为什么不复用 `tx_setup()` 的解锁窗口

`tx_setup` 的解锁段已经结束（`Cfg9346_Lock` 之后才写 TSAD/ChipCmd），
而 `RxMaxSize` 必须在解锁窗口内写。两个选项：

- **A（本草案）**：`rx_setup()` 自己重新 Unlock/Lock 一次。`Cfg9346` 只是
  「配置寄存器可写」的总闸，重复开关无害；`tx_setup` 一行不改。
- B：把 `rx_setup` 的 `RxMaxSize` 挪进 `tx_setup` 的解锁段。省一次开关，但把
  RX 的一部分塞进 TX 的 TU，`online` 不带 RX 时也写 RX 寄存器 —— 不如 A 干净。

---

## 3. 两个环

### 3.1 硬件 RX 环（DMA，256 × 16 KiB）

- 环 4 KiB、页对齐；每块缓冲 16 KiB（`align_log2 = 14`），**逐块 `FreePagesAllocator`
  申请**（每块自己连续即可，不要求整片 4 MiB 连续 —— e1000e D1 草案 §7 的 P0 风险
  在 r8169 侧直接绕过）。
- 分配失败 = 测试失败（不允许退化成小环）。
- `addr` 字段硬件不覆写；`opts1/opts2` 会被覆写，交还时整写：

```
d->opts2 = 0;
dma_wmb();                       // 先让 opts2 可见
d->opts1 = DescOwn | eor | R8169_RX_BUF_SIZE;   // 最后交 OWN
```

与 Linux `rtl8169_mark_to_asic()` 逐行同构。顺序反了就是「让 MAC 写一半」。

### 3.2 SpDB 槽环（CPU 内存，1024 × 16 KiB）

形状照 `var/e1000e_rx_d1_and_d2_fake_code.txt` §4，**归设备对象**（`dev.rx_spbd_buff_arm()`）：

```cpp
struct rx_slot_ring_t {
    uint8_t*  buf;        // 逐槽申请，每槽 16 KiB
    phyaddr_t buf_pa;     // 释放用
    uint16_t* meta;       // 每槽 u16 len（元数据与缓冲两套数组）
    phyaddr_t meta_pa;
    uint32_t  depth;      // 1024
    uint32_t  stride;     // 16384
    uint64_t  head, tail; // u64 单调游标（D2 的 block_if_equal_slot 要 u64*）
    uint64_t  enqueued, consumed, dropped, oversize;
    uint64_t  wait_calls, wait_wakes, wake_calls, wake_safety;
    task*     consumer;   // D1 恒 nullptr；D2 单槽
    spinlock_cpp_t lock;
};
```

- 槽要**逐槽申请**（1024 次 16 KiB）：16 MiB 单块连续在 LpVice 未证过，
  而「每槽连续」是纯 DMA 之外的普通内存，没有理由赌碎片。
- 生产者（ISR）：槽满 → 丢**最新** + `dropped++`，描述符照常交还；
  `len > stride` → `oversize++`。
- 消费者：D1 睡眠轮询；D2 阻塞（§6）。

> 归属说明：e1000e 后来把槽环迁出了设备对象（`fca4042` → `src/net/spdb/`），
> 那是因为 e1000e 的 RX 要**常开**、要接协议 sink。r8169 本轮是**实验脚手架**
> （arm/disarm 由测试作业持有），伪代码也明确写成 `dev.rx_spbd_buff_*`，
> 所以先按设备内嵌落地；将来 r8169 要常开 RX 时，再按 spdb_rx 的接口整体迁出，
> 那时才决定 sink 表要不要共用。

---

## 4. 一帧的严格化（L1 的边界）

`rx_first_hop_draft.md` §3.1.1 已经写死了「RX 不是天然严格 MAC 帧」。落地点：

| 检查 | 依据 | 失败计入 |
|---|---|---|
| `FirstFrag` 与 `LastFrag` 必须齐 | Linux `rtl8169_fragmented_frame()` | `fragmented`（丢弃） |
| `RxRES/RxCRC/RxRUNT/RxRWT` 必须为 0 | 描述符状态位 | `bad_frame`（丢弃，**绝不入槽**） |
| 长度 `len_with_fcs ∈ [64, 16383]` | 硬件最小帧 64 含 FCS | `runt` / `oversize` |
| 交付长度 = `len_with_fcs - 4` | Linux 默认（`NETIF_F_RXFCS` 关） | — |

- **坏帧绝不进槽**：SpDB 头可能完好、载荷已坏，转发出去就是静默数据损坏。
- 分类只看 14 B 头（VLAN 时看偏移 16），只进桶，不解析载荷：
  `arp / ipv4 / ipv6 / spdb(0x88B5) / other / vlan_seen`。
- `CPlusCmd.RxVlan=0` 保证 tag 留在帧内；`RxChkSum=0` 保证不做卸载。

---

## 5. 中断面（D1 的唯一前置修复 + RX 原因）

### 5.1 必须先做：`intr_mask_armed_` 单写者（= e1000e R2a）

现状（`device_v1_isr.cpp:377,419`）：ISR 入口 `IntrMask=0`，出口**无条件**写常量
`kTxIntrMask`。若 D1 用 `IntrMask` 摘 RX 位去 disarm，而 ISR 正在飞行，
出口会把 RX 位写回去 → 环已释放后 RX 中断重开 → UAF。修法照 e1000e：

- `intr_mask_armed_` 成为唯一真值源；arm/disarm 在锁内改，ISR 出口只写当前值；
- `handled = kTxIntrMask | (rx_armed ? kRxIntrMask : 0)`，
  **RX 位不进「未处理位永久摘除」集合**；
- 新锁 `intr_mask_lock`（叶锁，ISR 出口 / arm / disarm 三方），与
  `TX_lock`、槽环锁都不嵌套（ISR 里先 drain 释放槽环锁，再取掩码锁）。

### 5.2 RX 原因位

```
kRxIntrMask = RxOK | RxErr | RxOverflow | RxFIFOOver
```

Linux `rtl8169` 的 `rtl_irq_mask` 正是这一组（外加 TxOK/TxErr/LinkChg）。
`RxErr` 不是「坏帧」，是 MAC 侧接收错误事件；坏帧判定仍看描述符位。

### 5.3 ISR 顺序（r8169 版）

```
on_interrupt:
  isr_inflight++; st = IntrStatus            // 一次读 = 取原因
  IntrMask = 0                               // A2′：先让中断线落下
  if (st & kTxIntrMask)  → tx_reclaim_core()          // 现有
  if (st & LinkChg)      → 读 PHYstatus 翻 link        // 现有
  if (st & kRxIntrMask)  → rx_drain(&woke)             // 新增
  ack = st & (handled)                        // 未处理位照旧 mask-on-fault
  IntrStatus = ack
  IntrMask = intr_mask_armed_                 // 锁内读当前值，不是常量
```

`RxOK` 的 `RX128_INT_EN` 语义决定了**一次中断可能没有完成的描述符**：
`rx_drain` 扫到队首 OWN=1 就返回，不当作错误。

---

## 6. D2：单消费者阻塞唤醒

与 e1000e D2 完全同构，只是把「槽环」换成设备内的 `rx_slot_ring_t`：

- `rx_slot_wait()`：锁内判 `head == tail` → `block_if_equal_slot(&lock,
  &consumer, &head, tail, wait_other)`；**谓词是「head 还是那个值」**，醒来只
  代表可能翻了，外层重判。
- `rx_drain` 入槽成功时，**同一把锁内**取走 `consumer` 并置空，
  **出锁后** `bq_flush_pending`；一次 drain 只取一次（`wake_consumer == nullptr`
  才取），否则第二次入槽会把已取到的 `task*` 覆盖成空 → 永久睡死
  （e1000e 2026-11-30 首跑事故，`e1000e_rx_d2_draft.md` §3.2）。
- drain 末尾安全网：`consumer != nullptr && head != tail` 则补取 + flush，
  计入 `wake_safety`（正常应恒 0）。
- `rx_disarm` 摘环前取走 `consumer` 并唤醒（防御性；正常路径消费者自己在退出）。

已知代价（e1000e 已经付过一次）：`block_if_equal_slot` 只有「被唤醒」一条路，
没有超时。所以 D2 的 `window_ms` 是**软 deadline**（只在被唤醒后检查），
**tester 必须 linger**（发满 `limit` 后继续发重复 seq 直到窗口末），
否则少一帧就永久 pending。这一条写进脚本与判读。

---

## 7. 命令面

```
r8169 rx_d1 <limit|auto> <len> <tester_mac> [window_ms]
r8169 rx_d2 <limit|auto> <len> <tester_mac> [window_ms]
r8169 rx_slot                              # 槽环实时快照（pending 时也能读）
r8169 status                               # 现有；追加 RX 汇总行
```

`limit = auto`（2026-12-02，RX3 口径）：帧数由命令按 1000BASE-T 物理层估算，
写进 `rx_req` 的 `limit` 字段，tester 照单回灌，两侧不各算一套。

```
一帧线上占用 = len + 24 字节（7 B 前导 + 1 B SFD + len + 4 B FCS + 12 B IFG）
1 Gbps ⇒ 1 bit/ns
limit = window_ms * 1e6 / ((len + 24) * 8)      # 整数截断
```

15 s 窗：9K=207457、1.5K=1219115、64B=22321428。启动行旁边打
`auto limit=... => N ms at line rate` 做自审，N 必须等于 `window_ms`（差 1 ms
是整除截断）。理由：tester 用 `sendmmsg` 硬灌、不做节奏控制，本轮按「TX
一刻不停」模型做实验——这个模型下窗口内能收到多少帧只由物理层决定，手写
数字既随窗口变、算错也没人发现。

- `rx_d1/rx_d2` 走现有作业模型（独立 kthread、命令立即返回、`status` 收割），
  与 `tx burst/batch` 共用作业槽与前端登记（`register_job_frontend`）。
  **不新增无界等待进 handler**（`SCRIPT_FRONTEND_DRAFT §2.5`）。
- `rx` 单窗口跑在作业里（轮询可能 10 s+），同样不占 handler。
- D0 无需槽环/位图/rx_req：对端用现成 `spdb_tx.py --classes B,L,J` 手动发。

### 7.1 控制帧与数据帧（与 tester 已有实现对齐，不新造协议）

沿用 `d1_link.py` / `d1_stress.py` / `d1_stress_tx`（`real_mechain_test` 现成）：

| 帧 | 形状 |
|---|---|
| `rx_req`（SUT→tester） | EtherType `0x88B5`，dst=tester MAC，src=SUT MAC；12 B 头 `'S'/ver1/stream5/op1/flags(u16)/hdr_bytes=24/session(u32)` + `len:u16, pad:u16, id_limit:u32, session:u32` |
| `rx_data`（tester→SUT） | 同头 `op2/hdr_bytes=16`，`seq:u32` 在以太偏移 **26..29（小端）**，其余补 `0x40+(i&0x3f)` |

SUT 消费者按 `magic/version/stream/op` 过滤，再按 `seq < limit` 置位图；
`seq >= limit` 记 `out_of_range`；重复记 `duplicate`。（Q2 已按 D1 裁定：
**必须解析**，否则背景 0x88B5 流量会污染位图。）

---

## 8. 报告与计数自洽式

```
drained           = 处理过的完成描述符数（含被丢弃的）
good_frames       = enqueued + dropped + oversize_for_slot + cls_dropped
enqueued          = consumed + (环中未消费)
drained           = good_frames + bad_frame + runt + oversize + fragmented
硬件锚（tally delta）：
  rx_ok_delta  ≈ drained（含坏帧？→ 见下）
  rx_missed == 0 且 rx_errors 口径能解释 bad_frame
```

- **tally 口径要当心**：`RxOk` 只数「MAC 认下的好帧」，坏帧不进 `RxOk`；
  所以 `rx_ok_delta` 应对齐 `good_frames`，而 `drained - good_frames` 应与
  `rx_errors`/`FAE` 同量级。三条一起看才能定位「MAC 之前丢」还是「驱动丢」。
- `MissPkt`（FIFO 溢出）> 0 → 降速或查 PBA，不是驱动 bug。
- 位图：`bytes = (limit + 7) / 8`，FPA 申请，`limit ≤ 64M`（位图 ≤ 8 MiB）。
  报告里带首 16 段缺号区间。
- 线速利用率（2026-12-02 新增，D2 主判据）：
  `util_permille = received * (len+24)*8 / (elapsed_ms * 1000)`，1000 = 1 Gbps
  打满。它把「收了多少帧」折成带宽占比，与 `window_ms` 和发送侧能力都解耦。

### 8.1 新增 tally dump（`DTCCR`）

```
tally_dump(out64B):
  缓冲 64 B、64 B 对齐（逐块 FPA 申请，离线释放）
  CounterAddrHigh = pa>>32; flush_mmio()
  CounterAddrLow  = pa_low;  CounterAddrLow = pa_low | CounterDump
  轮询 CounterAddrLow 的 (CounterDump|CounterReset) == 0（10 µs × 1000）
  __atomic_thread_fence(acquire); memcpy 出来
```

前置条件：`ChipCmd.CmdRxEnb=1`（Linux 注释：部分芯片在接收关掉时不肯 dump）。
失败只记 WARNING、delta 记 0，不阻断实验。

> 顺带收益：这块 dump 同时能读 `TxUndrn / TxER / TxAbt`，把上一轮 TX 9K
> 亏 17% 的那个「唯一判据」一并补上（README 里早就写好了偏移，至今没人读）。

---

## 9. 落地拆分（每跳可编译，目标过 TCG 摸到运行时）

| 跳 | 内容 | 自证 / 回归 |
|---|---|---|
| **RX0** | `device_v1_rx.cpp`：分配/编程/回读/轮询 `rx_poll()`/拆除 + `r8169 rx <ms>` + 报告行 + tally dump | TCG 冒烟（无此网卡 → 走「无设备」分支）；实机 D0 |
| **RX1a** | `intr_mask_armed_` 单写者 + `handled` 排除未 arm 的 RX 位 + 出口写当前值 | 现有 `tx burst/batch/txb/txpoll` 全回归；`r8169 status` 看 IntrMask |
| **RX1b** | 槽环 + `rx_arm/rx_disarm` + ISR RX 原因 + `rx_drain` + 分类 + `r8169 rx_d1` + 位图 + 报告 + `Docs/LockDiscipline.md` 两行 | 实机 E1；D1 判据 1/2/3 |
| **RX2** | `consumer` 单槽 + `rx_slot_wait` + ISR 唤醒 + `r8169 rx_d2` + `rx_slot` 快照 | 实机 E2；`wait_blocks == wait_wakes > 0` |
| **RX3** | 压测脚本 + tester（`d1_stress.py --linger`）+ 报告 | 9K / 1.5K / 64B 三窗 |
| **RX4** | **删掉 `r8169 rx`（D0 工具）**，保留内部 `rx_poll()` 作为内核内非交付式扫描 | 命令面回归：`r8169 rx` 变 unknown subcommand |

拆分理由与 e1000e 完全一致：RX0 只证「环与语义」，RX1a 是纯并发修复（可独立回归），
RX1b 才引入中断，RX2 只换等待方式。

---

## 10. 实验设计

### E0 — TCG 冒烟（编译 + 运行时）

`r8169 online 03:00.0 <pa>` → `r8169 rx 2000` → `status`。
TCG 无 RTL8168H，预期停在「无设备 / online 失败」，判据只有：不 panic、
`RESULT=KSHELL REASON=MATCH`。D1/D2 同样只验「命令面不挂、作业能收尾」。

### E1 — 实机基础收包（D1）

| 项 | 内容 |
|---|---|
| 激励 | `d1_stress.py --iface <tester> --iface ...`（等 `rx_req`，背靠背发 seq） |
| 步骤 | tester 先起 → `r8169 online` → `r8169 rx_d1 <limit> <len> <tester_mac> 30000` → `status` |
| 期望 | `received=limit`、`missing=0`、`dropped=0`、`bad_frame=0`、`rx_ok_delta≈enqueued`、`rx_missed=0` |
| 归因 | `frames=0 且 rx_ok=0` → 环/RxConfig/过滤（先用 `r8169 rx` 对照）；`frames=0 且 rx_ok>0` → 中断/掩码/drain |

### E2 — arm/disarm 竞态（D1 判据 3）

20 轮 `r8169 rx_d1 1 1514 <mac> 50`，tester 手动持续发（不依赖 `rx_req`）。
期望 20/20 `arm ok`/`disarm ok`、disarm 后 `rx_irqs` 不再增长、无 `#PF`。
（无超时出口的作业在 D1 不存在 —— D1 是睡眠轮询 + deadline，能自己退出。）

### E3 — 槽环溢出与交还解耦（D1 判据 2）

64 B 背靠背。期望 `dropped > 0` 而 `drained/consumed` 持续增长、`rx_slot` 不冻结、
`rx_missed=0`（FIFO 没溢出，丢的是我们自己的槽环）。

### E4 — 分类正确性

tester 依次发 ARP / IPv4 / IPv6 / 0x88B5 / VLAN+0x88B5 各 N 帧，逐桶对账；
tagged 窗 `vlan_seen≈N` 且 `spdb≈N`（偏移 16）。

### E5 — D2 基础闭环

`r8169 rx_d2 1000 1514 <mac> 30000`：`received=1000`、`wait_blocks == wait_wakes > 0`、
`wake_safety=0`、`consumer` 在收满后为空。

### E6 — **D2 压测（本轮目标）**

| 组 | len | limit | 窗口 | 备注 |
|---|---|---|---|---|
| 9K | 9014 | `auto` → 207457 | 15 s + linger | 主判据：`util_permille` ≈ 1000、`dropped==0` |
| 1.5K | 1514 | `auto` → 1219115 | 15 s + linger | 同上 |
| 64B | 60 | `auto` → 22321428 | 15 s + linger | 预期 `dropped` 很大（e1000e 93.6%）；判「consumed 持续增长、无停摆」 |

- 帧数口径与 e1000e RX 压测、r8169 TX 压测**同一套线速换算**（`(len+24)×8`），
  但改为由命令自算（§7 `limit=auto`）：满窗口线速，而不是手写的 12 s 量。
- **`received == limit` 不是 D2 判据**（2026-12-02 修正）：limit 恰是线速上限，
  tester 的 `sendmmsg` 循环自身有开销，收端不可能超线速；差的那部分是发送侧
  能力，和 RX 路径丢帧必须分开读。改看 `rx_d2: rate` 行的 `util_permille`
  （1000 = 1 Gbps 打满）。
- 每一窗之间 `offline` + `online`（e1000e 的金丝雀绕法；r8169 是否有同类现象未知，
  先按更严的做，代价只有 1.4 s 链路等待）。

**RX3 首机结果（2026-12-02，`32b84f0` + `3793cec`）**

| len | SUT received | util‰ | tester SENT | tester pps | 线速所需 pps |
|---|---|---|---|---|---|
| 9014 | 191 764 | 923 | 197 952 | 13 185 | 13 830 |
| 1514 | 1 164 561 | 954 | 1 172 480 | 78 151 | 81 272 |
| 60 | 9 101 721 | 407 | 9 113 600 | 607 543 | 1 488 095 |

三窗 `dropped/duplicate/out_of_range/bad_len/hdr_mismatch/disconnect = 0`，
`bad_frame/runt/fragmented/oversize/overflow/rxerr/safety = 0`，
`rx_ok ≈ enqueued + cls_dropped`，`wait_blocks == wait_wakes`。
**RX 路径在三个尺寸上都不丢帧。**

`util_permille` 不足 1000 的部分全在发送侧，与 RX 无关：
- 9K / 1.5K：发送机 `fq_codel` 丢帧（`tc -s qdisc` 的 `dropped` 随帧长变多，
  与 SENT−received 的差额 3.1% / 0.68% / 0.13% 同向）；
- 64B：单线程 `sendmmsg` 的 pps 天花板 ≈610 k，线速需 1489 k。

**判据口径因此要分开读**：`util_permille` 量的是「这条链路被灌了多少」，
不是「RX 吃了多少」；RX 是否丢帧看 `dropped` / `rx_ok` 恒等式，两者不能混。
要真正灌满 64B，发送侧得换 `PACKET_TX_RING` 零拷贝（另起工具跳，不混进 RX 路径）。

另记一个**未复现**的异常：首轮第三窗（64B）卡死 —— `received=0`、`enq=1`、
3.06 M 次中断、`ackwin=3.06 M`、`offline` 被判 BUSY；随后 64B 单窗与
64B 作第三窗两次都 9.1 M 帧全收。1/2 复现率、无解释，`rx_slot` 已补
`rx_live` 两行供下次判树。
- 每窗结束 `log flush`；D0 的取样与 D1/D2 的汇总都进持久环，`kglog` 取回。

---

## 11. 已知风险 / 未验证

1. **`RX128_INT_EN` 的中断率**：1 Gbps 64 B 时 `RxOK` 可能百万级/秒。
   本轮不改 Linux 的配置；若 64B 窗中断风暴明显，A/B 变体（清 bit15）单独立项，
   不混进主判据。
2. **16 KiB 逐块分配**：1024 + 256 = 1280 次申请，LpVice 的 FPA 是否扛得住
   没有实测；失败即测试失败（不退化），报告里带失败点。
3. **`r8169 rx` 的「一次中断都没接」与 D1 的对照**：如果 D0 好而 D1 全丢，
   问题必在中断/掩码/槽环，与 `rx_first_hop` 的 W-R1 结论不冲突。
4. **tally 只在 `CmdRxEnb=1` 时可信**：disarm 之后再 dump 可能读不到，
   所以 D1/D2 的 teardown 快照必须在 `CmdRxEnb=0` **之前**取。
5. **arm/disarm 与 TX 共用一个 `IntrMask`**：E5 之前先跑一次 `tx burst` 回归，
   证明 `intr_mask_armed_` 单写者没有把 TXDW 掩掉。

---

## 12. 待设计方拍板（只列真正影响代码形状的）

**2026-12-02 全部拍板，见 §0.1**：Q1 设备内嵌 · Q2 照伪代码 1024×16 KiB ·
Q3 tally 必读 · Q4 64 B 跑但接受丢帧 · Q5 `rx` 命令 D2 后删除（RX4 跳）。

实现状态：

| 跳 | 状态 | 自证 |
|---|---|---|
| RX0 | ✅ 已落地（`05c0c5b`） | `device_v1_rx.cpp` + `r8169 rx <ms>`；`build_image.sh` 通过；TCG `RESULT=KSHELL REASON=MATCH`（0 PANIC）。**实机 D0 未跑** |
| RX1a | ✅ 已落地（`c5b3baa`） | `intr_mask_armed_` 单写者 + `intr_mask_lock_`；行为保持；TCG 绿 |
| RX1b | ✅ 已落地（`d2fa353`） | `rx_arm/rx_disarm` + 槽环 + ISR `rx_drain` + `r8169 rx_d1`；TCG 绿；**实机 E1 三窗通过（2026-12-02，见下）** |
| RX2 | ✅ 已落地 | `rx_slot_wait`（`block_if_equal_slot` 单槽）+ ISR 唤醒 + `r8169 rx_d2` + `r8169 rx_slot`；TCG 绿 |
| RX3 | 🟡 部分达成 | 实机 D2 三窗：RX 零丢帧 ✔；「线速灌满」被发送侧挡住（见 §10 E6） |
| RX4 | ✅ 已落地 | 删 `r8169 rx`（D0 工具）；`rx_poll()` 保留为内核内非交付式扫描；TCG 回归见下 |

**RX4 回归（2026-12-02）**：`r8169 rx 100` 现在走
`unknown subcommand (... rx_d1|rx_d2 ... )`，D0 代码（`do_rx` / `rx0_body` /
`job_launch_rx` / `rx_args_t`）连同命令表项一并删除；`rx_poll()` 及其注释
改为「非交付式扫描，供内核内诊断」，`rx_scan()` 仍是 ISR `rx_drain` 与它
共用的唯一实现。TCG 顺序脚本 `scripts/kshell/r8169_rx_auto.txt` 已加这条
断言。

**D1 实机结论（2026-12-02，`3793cec` 之后）**：同样的三窗脚本（1514×1000 连跑两次
+ 9014×1000）三窗全绿，`received=1000/1000`、`elapsed` 44/43/100 ms、`overflow=0`
`rxerr=0`、`rx_ok = enqueued + cls_dropped`。

此前「1514 时好时坏、9014 基本能过」**不是尺寸相关**：每窗都走 `offline`+`online`，
旧 `online` 在 BMSR 见 link 后数毫秒即返回，窗口落在链路仍在重协商的 ~3 s 内，
L2 裸帧无重传即整窗丢光。加 `phy_wait_link_stable()`（链路连续稳定 3 s 才进
`tx_ready`，见 `Docs/r8169/tx_link_stability_draft.md`、
`Docs/Drivers/v1_link_binding_declaration.md`）后同一实验全过。

观察待查：首次 online `settle_ms=7035`（= 3 s 窗口用满后清零重来过）但
`link_evt=0/0` —— 翻转由稳定等待的轮询发现，`LinkChg` 中断分支没计到。
v1 剪枝下不影响正确性，但「ISR 翻转计数」暂不能当唯一凭据。

机器事实与原始日志：`real_mechain_test/logs/20261202-1830_lpvice_rx_d1_settle.md`。

---

## 13. 上机手顺（2026-12-02 起，代码已就位，实机未跑）

### 13.1 D0（先跑，只用现成发射器）

对端（观察位机器，root）：

```sh
sudo ip link set <tester_iface> mtu 9000
sudo python3 tools/spdb_tx.py --iface <tester_iface> \
     --classes B,L,J --count 0 --interval-ms 20
```

SUT（kshell 脚本里）：

```
r8169 online 03:00.0
r8169 rx 5000
r8169 rx 5000
r8169 offline
```

判据：`rx_sample[*]` 的 `len_fcs` 必须是 60→64 / 1514→1518 / 9014→9018
（**含 FCS**），`fragmented == 0`，样本 `hdr` 的 dst/src/EtherType 与
`spdb_tx` 一致；`rx_hw` 的 `setup_dump/teardown_dump` 都是 1（tally 可读）。

### 13.2 D1

对端：`sudo python3 tools/d1_stress.py --iface <tester_iface> --timeout 180`
（**不加** `--linger`；D1 有断联判据与 deadline，不需要撑窗口）。

SUT：

```
r8169 online 03:00.0
r8169 rx_d1 1000 1514 02:00:00:00:00:01 30000
r8169 status
r8169 offline
```

判据：`received=1000 missing=0 dropped=0 disconnect=0`、
`rx_ok ≈ enqueued + cls_dropped`、`missed=0`、`rx_irqs > 0`。

### 13.3 D2（本轮目标）

对端（`kernel/dev_tools/spdb-tester`）：`--linger` **必须**加（D2 没有超时出口），
`--window-timeout` 必须 ≥ 脚本的 `window_ms`：

```sh
sudo kernel/build/spdb-tester/spdb-tester --iface <tester_iface> \
     --timeout 0 --linger --window-timeout 15
```

SUT：把 `/boot.cfg` 的 `kshell.script.path` 指到
`/scripts/r8169_rx_d2_stress.txt`（已注册进 `machines/lpvice/machine.json`），
或手工按脚本三窗敲。判据见该脚本头注与本文 §10 E6。

### 13.4 已知坑（上机前先读）

1. **tester 必须先起**：SUT 从开机到 `online` 要十几秒，`rx_req` 丢了只能
   等 deadline；tester 常驻（`--timeout 0`/180）可以把这段盖住。
2. **`rx_d1/rx_d2` 发 `rx_req` 用的是 `tx_wait_on`（无超时）**：若 TX 面本身
   卡住，作业会永久 pending，命令超时后 `offline` 会被 BUSY 拒绝 —— 那时先
   `r8169 tx job` / `r8169 status` 看 TX 现场，再重启。这是已知的作业模型
   缺口（与 TX 压测同源），不在本轮修。
3. **64 B 档预期 `dropped` 很大**：只判「consumed 持续增长、槽环不冻结」。
4. D2 若出现 `waits > wakes` 且 `consumer=0`：先查调度器的 `wake_pending`
   交接窗口（e1000e `e1000e_rx_d2_draft.md` §10.1 已有修复，r8169 共用同一
   段调度代码）；再看 `wake_calls` 是否为 0（ISR 没取到等待者）。
