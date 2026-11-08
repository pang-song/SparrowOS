# r8169 RX 投递与 TX 完成设计草案（kernel.elf / 线程上下文）

> 状态：**draft**（设计讨论记录，不是契约；设计方拍板前随时可改）
> 建立：2026-11-08
> 关联：`Docs/r8169/interrupt_sources_draft.md`（中断面）、
> `Docs/Sched/block_if_equal_pointer_draft.md`（等待原语）、
> `src/include/arch/x86_64/core_hardwares/NVMe/NVMe_surface.h`（TX 同构先例）、
> `src/arch/x86_64/core_hardwares/i8042/i8042_text_input_subscriber.cpp`（RX 同构先例）。

---

## 0. 一句话

**TX 是 rendezvous（会合），RX 是 publish/subscribe（发布订阅）。**
TX 有"提交者"，所以每个槽位可以有一枚私有 token，谁提交谁等；
RX 没有提交者，硬件什么时候、送来哪一帧都不由软件决定，
所以 RX 侧**不存在"每个描述符配一个等待者"**这回事。
RX 的"等"只发生在**消费者**（kshell 以太网前端、未来的协议栈/数据流），
驱动只负责"把完成的帧发布出去 + 唤醒有游标的人"。

---

## 1. 两条路径的本质差异（先对齐概念）

| | TX | RX |
|---|---|---|
| 触发者 | 软件（提交帧） | 硬件（收到帧） |
| 软件是否知道"谁会产生下一次完成" | 知道：自己填的槽 | **不知道**：下一个包可能属于任何协议/任何消费者 |
| 等待的对象 | 一次**已知的**提交的完成 | 一次**未知的**事件（"有新帧了"） |
| 天然原语 | 每槽 token：`block_if_equal(q, &token[slot], BUSY, wait_io)` | 单调序号：(`publish_seq`, 游标) |
| 失败形态 | 超时/控制器挂死（无超时，交给 CI） | 消费者太慢 → 环被覆盖 → **丢帧**（必须计数） |
| 背压方向 | 提交方等空槽（环满） | 消费者自己决定读多快；驱动不能等 |

一句话：TX 的 token 是**私有信箱**，RX 的 publish_seq 是**公告板**。
把 RX 硬塞进 token 模型，会立刻遇到"谁的这个 token？"——没有答案。

### 0.1 设计方裁定（2026-11-08）

> 这两条是**先于代码**的硬边界，后续实现不得越过：

1. **TX 严格一帧一描述符**：禁止 SG/多描述符帧；提交必须是线性缓冲，
   描述符同时置 `FirstFrag|LastFrag`。token = 描述符槽 = MAC 帧。
   非线性数据由提交方线性化。
2. **高级特性只保留巨帧，且归入未来实现**：TSO（v4/v6）、TX 校验和、
   VLAN 插入、SG 一律不做；`opts2` 恒 0，校验和走软件。
   当前 MTU 按 1500；巨帧不阻塞当前主线。
3. 将来若要做 TSO/零拷贝（必然打破第 1 条），必须先推翻本裁定、
   单独提案，不得在实现里“顺手”引入多片。

### 0.2 设计方第二号裁定（2026-11-08，TX 缓冲形状）

> TX 不做共享帧缓冲池：**每个描述符自带一块专用 16 KiB 缓冲**，裸环只有一条；
> 允许**一次提交多个描述符**（批量提交，一个门铃）。
>
> 代价：256 × 16 KiB = 4 MiB DMA（RX 也是 4 MiB，单卡合计约 8 MiB）。
> 换来：槽位 = 帧 = token 一一对应，没有第二套缓冲所有权、没有 `free_bufs`
> 这类池计数，**环满成为唯一的背压条件**。
>
> 这条同时作废 §2.1 早先的 `frame[kTxBufCount]`（16 块共享池）与
> `free_bufs` 谓词；`interrupt_test_draft.md` §6.1 的旧草图按本节读。

### 0.3 设计方第三号裁定（2026-11-08）：零拷贝 + 异步 + 逐 entry 队列

> 形状参考 `src/init/core_hardwares/e1000e_controller.cpp:504` 的
> `send_frame`，三处魔改：`frame` 是**虚拟地址**，翻译成物理地址后直接写
> 描述符（不拷贝）；提交**立即返回**；多带一个**调用方分配的 cookie**
> （一个 MAC 帧一个）。**不做 dma_map、不碰 IOMMU。**
>
> **等待挂到目标 descriptor entry 自己的 waitq 上**——不是环级队列，
> 也不是 cookie 里的队列。环满同样阻塞在目标 entry 的队列上。
>
> §0.2 的 256×16 KiB 专用帧池**删除**（不做 bounce）；非连续缓冲
> **直接报错**。TX 常驻内存 = 环 4 KiB + 每 entry 的 token/owner/waitq。

成立前提（本内核的硬事实）：

- `kpoolmemmgr` 每个 HCB 是 **2 MiB 物理连续 + 2 MiB 对齐**的一段
  （`src/memory/kpoolmemmgr_HCBv2.cpp:317-340`），线性映射 ⇒ 同一 HCB 内
  「VA 连续 ⇒ PA 连续」，`pa = data_pbase + (va - vbase_)`；
- `dma_alloc` 的缓冲在 PHYACC 直映射窗里（`main_phyaddr_access_window.h:24`），
  减法即 PA；
- **没有**通用内核 VA→PA（`AddressSpace::vaddr_to_paddr()` 拒绝内核半区，
  `AddresSpace.cpp:1021`）。已落地 `kernel_va_to_phys_contiguous()`
  （`12b51e2`）：直映射窗内免检，窗外逐 4 KiB 边界取样翻译；非连续或
  未映射 → false。

已定语义：

1. **cookie**：一帧一个，调用方分配并保证活到完成；驱动只写
   （`status` / `done` / `entry` 回填），不回读。
2. **队列**：`tx_entry.waitq` × 256，每条描述符一个。
3. **环满**：阻塞在目标 entry 的队列上（谓词 `block_token == BUSY`）。
4. **完成**：ISR 内直接唤醒，不设轮询 reaper 阶段（NVMe 同构）。
5. **非连续缓冲**：false → 提交失败，不拷贝、不兜底。

实现约束（谓词字的选择，不改变队列归属）：

> 等待完成时队列用 `entry[i].waitq`，**谓词字必须用 cookie 的 `done`**。
> 若拿 `entry.block_token` 当谓词：等待者被调度前 entry 可能已被下一帧
> 重写成 BUSY，等待者重判后又睡下，自己的完成被“吃掉”（延迟唤醒，
> 极端情况永久挂起）。**队列归 entry、谓词归 cookie**，两者解耦。

---

## 2. TX：你的方案成立，补三处边界

### 2.1 模型（零拷贝 + 逐描述符 entry 队列）

```cpp
struct tx_entry {
    volatile uint64_t block_token;   // FREE / BUSY
    tx_cookie*        owner;         // 在飞时指向调用方的 cookie
    locked_list<task*> waitq;        // 本条描述符的专用队列
};

struct tx_ring {
    tx_desc   desc[256];             // 4 KiB
    tx_entry  entry[256];
    uint32_t  cur, dirty;            // cur=已提交尾，dirty=MAC 已消费头
    spinlock_cpp_t ring_lock;
};

struct tx_cookie {                   // 调用方分配，一个 MAC 帧一个
    volatile uint64_t done;          // 0=在飞；1=完成（等待谓词字）
    volatile uint64_t status;        // 完成码
    uint32_t          entry;         // 提交时由驱动回填
};
```

- **提交**：锁内看 `entry[cur]`；`BUSY` → 出锁在 `entry[cur].waitq` 上等
  （`block_if_equal(&e.waitq, &e.block_token, BUSY, wait_io)`）；拿到后写
  描述符（`addr = 翻译后的 PA`）→ `block_token=BUSY` → `owner=cookie` →
  `cur++` → 出锁 → **一次** `TxPoll` 门铃。
- **完成（ISR）**：扫 `dirty..cur`，OWN 已清 → 先写 `cookie->status` /
  `cookie->done`（release），再 `block_token=FREE`、`owner=nullptr`、
  `dirty++`；出锁后逐个 pop 该 entry 的 `waitq` → `bq_flush_pending`。
- **等待完成**：`block_if_equal(&entry[cookie->entry].waitq, &cookie->done,
  0, wait_io)` —— 队列归 entry，谓词归 cookie（理由见 §0.3 的实现约束）。
- **环满**：没有环级 `free_seq`、没有环级队列；提交者等目标 entry 自己的
  队列，伪唤醒由谓词重判消化。
- **为什么没有 DONE 态**：零拷贝下 entry 里没有需要保护的第二份帧缓冲；
  完成码落在 cookie 里，entry 一完成就可以 FREE 给下一帧复用。
- **唤醒粒度**：`bq_pop_all` 只作用于**完成的那一条** entry 的队列，
  不会叫醒别的描述符的等待者。

### 2.2 三个必须写进契约的边界

1. **token 粒度 = 描述符 = 帧（裁定，见 §0.1）**。
   每次提交一条描述符、一块线性缓冲，`FirstFrag|LastFrag` 同时置位；
   完成判据就是这条描述符的 OWN 清。

   **为什么必须写死并断言**：硬件本身**允许**一帧跨多条描述符，
   如果我们漏置 `LastFrag`，硬件会认为"帧还没结束"，这条描述符
   可能永远不清 OWN（表现为发送卡死），而不是报错。
   所以提交路径要 `assert(FirstFrag|LastFrag)`，并拒收非线性缓冲。

   硬件契约（Linux 7.2.10 `r8169_main.c` 逐行对照，作为"为什么不许"
   的背景，不改变上述裁定）：
   - `rtl8169_tx_map()`（:4328）一次只把**一块连续缓冲**写进**一个**描述符，
     长度放 `opts1` 低 16 位；
   - `rtl8169_start_xmit()`（:4559）先映射 `skb_headlen`（:4584），
     再把 `nr_frags` 个片段逐个映射（:4590-4594），
     最后一片打 `LastFrag`（:4598）、首片打 `FirstFrag|DescOwn`（:4608），
     `cur_tx += frags + 1`（:4613）；
   - `enum`（:585-586）原文就是 "First/Final segment of a packet"；
   - 完成位 `DescOwn` 是**逐描述符**清的，非最后一片清 OWN 只表示
     "DMA 已取走"，不表示"帧已上线"；`TxOK` 中断按**帧**报。
   - 对端佐证：RX 侧 `rtl8169_fragmented_frame()`（:4756）把
     "FirstFrag/LastFrag 不齐"的帧判为错误并丢弃（:4817），
     说明同一对位在收方向表达"整帧在一个描述符里"。
2. **“环满”是第二个谓词**。per-entry token 只覆盖“我的完成”，不覆盖
   “有没有空槽”。零拷贝 + 逐 entry 队列下，提交者直接等目标 entry 的
   `block_token == BUSY`，醒来重判即可；伪唤醒无害。**不需要 `free_seq`，
   也不需要环级队列。** 没有这一步，环满时提交者会覆盖在飞描述符——
   比“卡住”更糟。
3. **一次 TxOK 可能代表多条描述符完成**，且 8168 有"连续发包时门铃丢失"
   的已知 quirk（Linux `rtl_tx()` 里补敲一次 doorbell）。所以 ISR 必须
   **从 dirty 扫到 cur**，批量翻 token，最后统一 pop/flush 一次；
   不能"来一次中断处理一个槽"。

### 2.3 RX 不适用 token 模型的证明（一句话）

若给 RX 每个描述符配 token，ISR 在收帧时知道"哪个槽完成了"，
但**不知道谁在等它**：kshell 等的是"0x88B5 的下一帧"，
数据流等的是">=4 KiB 的任意帧"，ARP 可能根本没人等。
私有信箱没有收件人，模型就退化成"每个消费者轮询 256 个 token"——不如公告板。

### 2.4 硬件卸载能力（VER_46）与 v1 取舍

硬件位（Linux `r8169_main.c`，`enum rtl_tx_desc_bit_1` :609-621）：

| 能力 | 位/字段 | 约束 |
|---|---|---|
| TSO（Giant Send）IPv4 | `opts1` bit26 `TD1_GTSENV4` | 仅 TCP |
| TSO（Giant Send）IPv6 | `opts1` bit25 `TD1_GTSENV6` | 仅 TCP |
| TCP 头偏移 | `opts1[24:18]`（`GTTCPHO`，7 位） | ≤ 0x7f（127 B） |
| MSS | `opts2[28:18]`（11 位） | ≤ 0x7ff（2047） |
| TX 校验和 | `opts2` bit29/28/30/31（IPv4/IPv6/TCP/UDP） | 仅 IP/TCP/UDP |
| VLAN 插入 | `opts2` bit17 + 低 16 位（`swab16(tci)`） | — |
| SG（多描述符） | `FirstFrag/LastFrag` | 同 §2.2 |

Linux 实际开放的（`rtl8169_init_one` :5726-5752）：
IPv4/IPv6 校验和、TCP TSO v4/v6、SG、VLAN TX/RX、RX 校验和、9K 巨帧；
`tso_max_size=64000`、`tso_max_segs=64`（`RTL_GSO_MAX_SIZE_V2`）。
**没有**：UDP 分段、SCTP 校验和、隧道分段、多队列/RSS。

三条互斥/风险（会直接改变我们的设计）：

1. **巨帧与卸载互斥**：`rtl8169_fix_features()`（:4658）规定
   `mtu > TD_MSS_MAX(2047)` 关 TSO；`mtu > 1500` 关全部 CSUM+TSO
   （VER_46 > VER_06）。即"9K MTU"与"TSO/校验和"不能同时要。
2. **TSO 必须走 SG/多描述符**：GSO 包天然是分片的。既然 §0.1 已裁定
   "一帧一描述符"，TSO 就不是"以后顺手加个开关"，而是要先推翻那条裁定。
3. 驱动源码注释（:5754-5762）记录过"SG/TSO 在部分芯片上导致 tx timeout"；
   VER_46 默认开启，但这是一条可靠性风险，不是纸面能力。

我们现在的 init.elf 明确 `opts2 = 0`、单描述符、软件校验和
（`r8169_controller.cpp:310`）。

**术语澄清：FCS ≠ 校验和卸载**（两者同名不同层，别混）：

| | L2 FCS（CRC-32） | L3/L4 校验和（IP/TCP/UDP） |
|---|---|---|
| 谁算 | **永远硬件**，无开关 | 默认软件；offload 时硬件代算 |
| TX 描述符 | 长度**不含** FCS；MAC 自动补 4 B | `opts2` 的 CS 位 + `opts2` 长度/偏移 |
| RX | MAC 校验，失败丢或置 `RxCRC`；描述符长度**含** FCS，驱动减 4 | 硬件可校验并置 `RxProto*` / `IPFail/TCPFail/UDPFail` |
| 与本次裁定 | 不受影响（软件从不碰） | 裁定不做 offload，全部软件算 |

补充长度纪律：以太网最小帧 64 B（含 FCS），L2 载荷至少 60 B；
我们的发送路径**显式补到 60 B**，不依赖 MAC 自动 pad（Linux 对 VER_46
也不在驱动里补，`rtl_quirk_packet_padto` 只覆盖 VER_34/8125 系）。

**设计方裁定（2026-11-08）**：

1. **TSO / TX 校验和 / VLAN 插入 / SG 一律不做**，`opts2` 保持 0，
   校验和全部软件计算。
2. **高级特性里只保留巨帧**，且**归入未来的 r8169 实现**，
   不阻塞当前中断/TX/RX 主线；当前 MTU 先按 1500 走。
3. 巨帧与"一帧一描述符"不冲突：`opts1` 长度字段 16 位，
   9K 帧仍装得下；VER_46 也不需要额外 Config 位（Linux
   `rtl_jumbo_config` 的 default 分支什么都不做），
   只需要 `RxMaxSize/RxConfig` 与上层 MTU/缓冲尺寸配合。
4. 代价明确接受：**任何非线性来源（散页、协议栈 skb）发送前必须线性化**；
   巨帧时代若数据流需要吞吐，仍是一次大 memcpy，而不是零拷贝。
   将来若要 TSO 或零拷贝，先推翻 §2.2 的"一帧一描述符"裁定。

### 2.5 M2a 落点（2026-11-08 实现记录）

三条实现口径，写在代码之前先说清楚，避免下一跳再猜：

1. **环归属不变**：256 × 16 B 描述符环仍由 `controller::tx_setup()` 分配、
   `tx_program()` 编程。kernel 层**不另分配环**，只通过
   `controller::tx_ring_descs()` 借用这块 4 KiB 写描述符。
   代价为零、所有权唯一。
2. **bounce 页删除**：kernel 路径调 `tx_setup(false)`，`bring_up()` 透传
   `bring_up_params::tx_frame_buffer=false`，不再分配 §0.2 的 16 KiB 专用
   帧缓冲。`poll_test` / init.elf 世界仍默认分配（它们要用 `send_frame()`）。
3. **首个载荷 = ICMP echo request**：`r8169 tx ping <dmac> <sip> <dip>`
   用静态 BSS 缓冲（该缓冲在直映射窗内，`kernel_va_to_phys_contiguous()`
   免检给 PA），submit → wait → 下一帧，天然单帧在飞。
   对端（stock Linux）回 echo reply，reply 走 RX 中断进 IPv4 订阅者 ——
   一轮实验同时验收 TX 与 RX 两个方向。

判据与手顺见 `Docs/r8169/tx_ping_m2_draft.md`。

---

## 3. RX：三段拆分（关键在 L2 的边界）

```
L1 硬件环/缓冲池       L2 帧事件环（驱动→世界的缝）        L3 消费者
┌──────────────┐      ┌────────────────────────┐      ┌─────────────────┐
│ desc[256]    │      │ entry{seq,len,st,buf}  │      │ kshell 前端      │
│ buf[256]     │ ───> │ publish_seq (u64)      │ ───> │ 协议栈/数据流     │
│ credits      │      │ waitq + 两段式唤醒       │      │ 各自游标 + 过滤   │
└──────────────┘      └────────────────────────┘      └─────────────────┘
   驱动私有                 稳定契约（本草案重点）            业务相关
```

**这条缝就是回答"RX 是不是和网络栈绑死"的地方：**
L1/L2 与业务无关（任何以太网帧都一样）；L3 才是业务/协议栈。
把缝定在 L2，kshell 前端、未来协议栈、大载荷流都只依赖 L2，不需要改驱动。

### 3.1 L1：硬件环与缓冲池（驱动私有）

- 256 个 16 KiB 缓冲（沿用 `r8169_rx.h` 现状）。
- 完成判据只看描述符：OWN 清 + 低 14 位长度 + `RxRES/RxCRC/RxRUNT/RxRWT` 状态位。
  **不数中断次数**（`RX128_INT_EN` 会让一次中断对应半帧）。
- 缓冲回收/再填充放到**线程**做（不分配、不睡眠是 IRQ 的硬约束）。
- 池空策略：**丢新帧 + 计数**，绝不在 IRQ 里等缓冲。

#### 3.1.1 RX 不是"天然严格 MAC 帧"——必须在 L1 里严格化

硬件交付的是"经 MAC 过滤/卸载后的 L2 帧"，下面这些都不是严格帧：

| 现象 | 何时出现 | 说明 |
|---|---|---|
| 带 4 B FCS | 默认 | 描述符长度**含** FCS；驱动要减 4 |
| VLAN 标签被剥离 | `CPlusCmd.RxVlan=1`（Linux 默认开） | 帧字节已不是线上的样子；TCI 在 `opts2[15:0]` |
| 错误帧（CRC/runt/片段） | `AcceptErr/AcceptRunt=1` 或 `NETIF_F_RXALL` | 状态位 `RxRES/RxCRC/RxRUNT` 置起后仍进环 |
| 超过 MTU 的帧 | 常见：`RxMaxSize` 不按 MTU 过滤（Linux 恒写 16K） | 对端发 9K，MTU 1500 的驱动照样会收到 |
| 分片描述符 | 帧大于缓冲/`RxMaxSize` 或配置错 | `FirstFrag/LastFrag` 不齐，Linux 直接丢 |

**提议的交付契约（严格化，待设计方确认）**：

1. 配置：`accept = BC|MC|MyPhys`；`AcceptErr=0`；`AcceptRunt=0`；
   `RxVlan=0`（标签**保留在帧内**，v1 不做剥离/重插）。
2. 校验（每条描述符）：`FirstFrag|LastFrag` 必须齐全；
   `RxRES|RxRUNT|RxCRC` 必须为 0；`len_with_fcs` 必须落在
   `[64, MTU+22]`（1500 MTU → 1522，含 VLAN 与 FCS 的最坏情况）。
3. 交付：长度减 4（去 FCS），数据从**目的 MAC** 开始；
   VLAN 标签（若线上有）保留在帧字节里。
4. 任一校验失败：**丢弃 + 分类计数**（runt/crc/oversize/fragmented），
   不交给 L2。前导码/SFD/IFG 永远不会出现在缓冲里。

现状差距：`r8169_rx.cpp::poll()` 只判 OWN，直接把 `len_with_fcs`
和整块缓冲交给消费者，以上校验一条都没做；`RxMaxSize` 恒 16384。
kernel.elf 实现 L1 时必须补这个"严格化"层。

### 3.2 L2：帧事件环（驱动与消费者之间唯一的契约）

```cpp
struct rx_event {
    uint64_t seq;        // 单调递增，等于 publish_seq
    uint32_t len;        // 含/不含 FCS 要写死（建议不含，交付前减 4）
    uint32_t status;     // 原始 RxStatusDesc 位，供上层计错
    frame_ref buf;       // 见 §4：v1 = 池内副本；v2 = DMA 缓冲所有权
};

// 发布端（线程或 ISR）：锁内写 ring[tail] → tail++ → publish_seq++
//                     → bq_pop_all → 出锁 bq_flush_pending
// 消费端：block_if_equal(&q, &publish_token, my_cursor, wait_other)
//         醒来后按 seq 批量读；越界（落后超过环深）→ 丢弃 + 计数
```

- **完全照抄 i8042 `text_input` 的形状**（ring + 单调 seq + 多订阅者 +
  两段式唤醒），那边已经在实机/TCG 上验证过。
- `publish_seq` 是**单调游标，不是环下标**；环下标 = `seq % capacity`。
- 每个消费者**自己记 cursor**，互不影响；慢消费者只会自己丢帧。
- L2 **不做过滤**：过滤是 L3 的事（否则驱动要认识 EtherType/协议）。

### 3.3 L3：消费者（业务相关，但接口很薄）

kshell 以太网前端（伪代码）：

```cpp
uint64_t cur = 0;
for (;;) {
    rx_wait(&cur);                       // block_if_equal(publish_seq)
    rx_event ev[8];
    uint32_t n = rx_read(&cur, ev, 8);   // 按 cursor 批量取
    for (i in 0..n)
        if (ev[i].status & err_mask)  { count; continue; }
        if (ev[i].len >= 14 && ethertype(ev[i]) == MY_PROTO)
            handle_command(ev[i]);       // 可能再走 TX 回包
}
```

- **kshell 的"等命令"就是等这个游标**，不需要驱动知道"命令"。
- 大载荷数据流同样只做一件事：按 cursor 取，取到自己的队列；
  消费不过来就让它丢（或加流控协议，属于 L3 的事）。
- 未来的 demux（EtherType → 订阅者）插在 L2/L3 之间：
  L2 仍发布"所有帧"，demux 决定把 `frame_ref` 交给哪个 L3 队列。
  **不要现在就把 demux 写进 L2**——会过早把网卡驱动变成半个协议栈。

### 3.4 SpDB 子类型 → 线程 的分发（设计方提案 + 修正）

设计方提案（2026-11-08）：SpDB 在 L2 固定占用一个 EtherType，
帧内再分子类型；**每个子类型只对应一个线程（tid）**；
RX ISR 只负责唤醒对应程序，描述符消费与数据消费交给专门线程。

**方向正确，但有一处硬限制必须修正：ISR 无法知道子类型。**

- EtherType 只能回答"这是 SpDB"，子类型在 payload 里；
- 8168H 没有可编程 EtherType 过滤器（只有单播/组播哈希），
  ISR 若不读帧就无法分类，而"读帧"意味着已经越过了
  "ISR 只唤醒"的边界（且帧可能尚未完整 DMA）；
- 把子类型编码进目的 MAC/VLAN 也不行：组播是哈希（会误收），
  `rx-vlan-filter` 在 VER_46 上是 `off [fixed]`，硬件不做精确 VLAN 过滤。

所以正确的形状是**两级唤醒**：

```
ISR            rx_worker（唯一）                 subtype 线程 × N
读状态/ack  →  扫描述符/严格化校验/解析 SpDB  →  各自等自己的队列
关掩码        按子类型投递到有界队列            （每个子类型一个 tid）
唤醒 worker   bump 各队列 publish_seq + 唤醒
```

- ISR 仍然只做"读状态、ack、关掩码、唤醒一个 worker"；
- worker 是**唯一**的描述符消费者，负责回收/重填，不被慢消费者阻塞；
- worker 解析出子类型后，只唤醒**收到数据的那些队列**（不是全部）；
- 子类型线程只做"等 + 拷走 + 处理"，可以慢、可以睡眠。

**分发器契约（建议）**：

| 项 | 规则 |
|---|---|
| 子类型表 | 静态数组 `queue[subtype]`，编译期定长；不动态分配 |
| 注册 | 子类型 → tid 在初始化时登记；未注册子类型直接丢 + 计数 |
| 队列深度 | 每子类型固定（如 16/32 帧）；满了**丢新帧 + 计数**，worker 不等 |
| 唤醒粒度 | 一批帧投递后每队列只 bump 一次 seq、唤醒一次（防唤醒风暴） |
| 顺序 | 每子类型 FIFO（单队列单线程）；跨子类型无顺序保证 |
| 归属 | 队列生命周期独立于线程；线程退出后队列仍在，帧丢弃并计数 |
| 校验 | 长度/子类型范围/版本先验；未知或畸形帧丢弃，不投递 |
| 限速 | 每子类型可加令牌桶，防止单一子类型被灌爆导致该线程永远在跑 |

**要明确接受的两个代价**：

1. **同子类型串行**：一个线程处理所有同子类型请求，慢请求会阻塞
   同类的后续请求。控制面通常可接受；将来需要并发时，再在子类型内加
   会话（session id）分用，而不是现在就上线程池。
2. **广播噪声**：L2 默认收广播/组播，SpDB 之外的所有帧都要在 worker
   里被丢弃并计数（IPv6 RS、mDNS、LLDP 等）。可考虑把 accept 收窄为
   "本机物理地址 + 广播"，但别收窄到只剩单播而丢掉未来的发现协议。

EtherType 选择：`0x88B5` / `0x88B6` 是 IEEE 本地实验值，私用合适；
现网 init.elf 已用 `0x88B5`。注意 VLAN：`RxVlan=0` 时标签在帧内，
EtherType 偏移是 16 而不是 12，解析器要显式处理 `0x8100`。

---

## 4. 缓冲所有权：三个方案，建议分两步走

| 方案 | 做法 | 优点 | 代价 |
|---|---|---|---|
| A. 发布时拷贝（v1 推荐） | RX 线程从 DMA 缓冲 memcpy 到池副本，**立刻**把描述符交还硬件 | 生命周期简单；消费者慢不占硬件环；实现小 | 一次 memcpy |
| B. 所有权移交（v2） | 环项直接引用 DMA 缓冲；消费者 release 后驱动才重填 | 零拷贝，适合大流量 | 引用计数 + 池耗尽策略 + 消费者必须归还 |
| C. 环项内联定长 | entry 内联 ≤2 KiB | 无池 | 大帧必须丢/分片，不适合数据流 |

建议：

- **v1 用 A**：先让"中断 → 发布 → kshell 收到命令 → TX 回包"闭环，
  判据是功能与计数，不追吞吐。
- **v2 换 B**：只改 `frame_ref` 的语义和 refill 时机，L2/L3 接口不变
  （`rx_event` 里放的是"引用"，A 的引用指向池副本，B 的引用指向 DMA 缓冲）。
  这就是把缝定在 L2 的收益。
- 无论 A/B，**池大小有上限、丢掉要计数**；不允许"等缓冲"进 IRQ。

---

## 5. 中断/线程分工（两段式，照 NVMe）

```
ISR（IF=0，不可睡眠）
  ① status = R16(IntrStatus)
  ② 非法/非我 → return（共享线判据，虽然我们走 MSI-X 不会共享）
  ③ LinkChg → 翻链路谓词（不在这里读 PHY）
  ④ IntrMask = 0                      // 关源，防重入
  ⑤ wake rx/tx worker                 // 只翻标志 + pop_all/flush
  ⑥ W16(IntrStatus, status)           // 最后 ack（按位）

worker（线程，可睡眠/可分配）
  ⑦ 扫描述符（TX 回收 / RX 取帧），预算上限
  ⑧ RX：拷贝发布 → 立即重填描述符
  ⑨ 重新 IntrMask = irq_mask
```

- "先关源、后唤醒、最后 ack"与 Linux `rtl8169_interrupt()` 一致；
  ack 早了会丢事件。
- ISR 不扫环也完全可以（甚至更稳）；延迟差异在 µs 级，
  先按"ISR 只唤醒"落地，需要再挪。
- 若预算没用完就重开掩码，可能立刻再中断；这与 NAPI 的
  "work_done < budget 才 enable" 同义，逻辑上要用"这一轮还有没有活"决定，
  不能无脑重开。

**停机/卸载**：等待原语**没有超时**，所以 `stop()` 必须
"置 closed 标志 + bump 一次 publish_seq + 唤醒"，
否则阻塞在 L2 的消费者永远醒不来（NVMe 用 UNINIT 检查做等价物）。
队列析构前断言空；消费者退出后驱动才能释放缓冲池。

### 5.1 这个 worker 就是"线程化的 NAPI"

可以这么理解：我们的 worker 与 Linux NAPI **在功能上同构**，
差别只在执行上下文。

| 维度 | Linux NAPI | 本设计的 worker |
|---|---|---|
| 触发 | 硬中断 → `napi_schedule` → `NET_RX_SOFTIRQ` | 硬中断 → 唤醒线程（wait queue） |
| 上下文 | softirq（不可睡眠；过载转 `ksoftirqd` 线程） | **始终是线程**（可睡眠、可分配） |
| 预算 | `netdev_budget` + 2 jiffy，`work_done == budget` 则续跑 | 每轮帧数/时间预算，未完则 `yield` 后继续 |
| 关/开中断 | ISR 关源，poll 完成后 `napi_complete_done` 再开 | ISR 写 `IntrMask=0`，worker 扫完再写回 |
| 每实例 | 每 NAPI 上下文（每队列） | 每网卡一个（单队列） |
| 额外工作 | GRO、RPS、tracepoint | 严格化校验 + SpDB 解析 + 分发（因为没有协议栈） |

**两条从 NAPI 学来的硬规则**（否则会丢中断或饿死系统）：

1. **"开中断 → 复查 → 睡眠"的顺序**：worker 扫完描述符后，
   先写回 `IntrMask`，再重读 `IntrStatus`/环状态；确认真的没活了才阻塞。
   反过来（先睡再开）会丢唤醒；先开不复查则会漏掉"扫完到开中断之间"到达的帧。
2. **单条 `IntrMask` 不能有两个 worker 各自开关**：TX 与 RX 共用
   同一个 16 位掩码。如果 TX worker 和 RX worker 各自写 0 / 写回全量，
   会互相把对方的中断关掉。**用一个 worker 一轮里先 TX 后 RX**
   （Linux `rtl8169_poll` 就是这个顺序），或者引入掩码引用计数。
   前者简单，建议照 Linux。

顺带一个收益：因为 worker 是线程，`IntrMitigate` 不需要开合并——
"关源→扫空→开回"本身就是天然合并，且每次扫描的帧数由预算控制。

---

## 6. 现成同构先例（别另造轮子）

| 需求 | 已有实现 | 复用点 |
|---|---|---|
| RX 帧广播 + 多消费者游标 | `i8042_text_input_subscriber.cpp`（ring + `publish_seq` + `subscribers_queue` + 两段唤醒） | 几乎是 L2 的模板 |
| 等待原语与丢唤醒防线 | `Docs/Sched/block_if_equal_pointer_draft.md` | 锁内判谓词+入队、谓词重判循环、无超时 |
| TX 每槽 token + 每环队列 | NVMe per-SQ `block_tokens[]` + `wait_queue` | 提交/完成/伪唤醒全套 |
| 中断里"先发布后唤醒" | `NVMe_interrupts.cpp` 头注释 | ISR 不睡、锁内只搬 |
| 批量消费 + 只读视图 | `text_input_batch_read` / `init_readonly_view` | 大帧批量取出、映射只读 |

### 6.1 Linux 接收链路与本设计的对应（回答"ISR 收不收包"）

Linux 7.2.10 的分工（行号见 `net/core/dev.c` / `net/ipv4/*` / `r8169_main.c`）：

1. **硬中断**：`rtl8169_interrupt`（:4857）只读状态、判 mask、关中断、
   `napi_schedule`、ack。**不扫描述符、不拷贝、不碰协议栈。**
2. **软中断 NAPI**：`net_rx_action`（`dev.c:8010`，有 `netdev_budget`
   与 2 jiffy 上限，可转 `ksoftirqd` 线程）→ `rtl8169_poll`（:4915）
   → `rtl_rx`（:4771）：
   - **第一次拷贝** `skb_copy_to_linear_data`（:4834）；
   - 立刻 `rtl8169_mark_to_asic`（:4851）把描述符还给网卡；
   - `napi_gro_receive`（:4847）进协议栈。
3. **协议栈逐层查表**：`ptype_base[]`（L2，`dev.c:172`）→
   `inet_protos[]`（L3，`ip_input.c:197`）→ socket 四元组（L4）；
   TCP/UDP 把 skb 挂到 `sk_receive_queue`，`sk_data_ready`
   （`sock.c:3656`）唤醒 `read()`/epoll 等待者。**不往用户缓冲拷。**
4. **用户线程**：`tcp_recvmsg_locked` / `udp_recvmsg` 里
   `skb_copy_datagram_msg`（`tcp.c:2026`、`udp.c:2080`）——
   **第二次拷贝**，发生在进程上下文。

映射到我们：

| Linux | 本设计 |
|---|---|
| 硬中断：读状态/ack/唤醒 | r8169 ISR：`IntrStatus` → 关掩码 → 唤醒 worker |
| NAPI poll：DMA → skb（拷贝 1） | RX worker：DMA → 池/事件环（拷贝 1），随后重填描述符 |
| L2/L3/L4 查表 | 未来的 demux 表（v1 不做，消费者自己按 EtherType 过滤） |
| socket 队列 + `sk_data_ready` | L2 帧事件环 + `publish_seq` + 两段式唤醒 |
| `read()` 拷贝（拷贝 2） | 消费者从事件环拷到自己的缓冲 |

结论：**ISR 不消费 RX；worker 消费描述符；消费者只做"等到 + 拷走"。**
两次拷贝的分工与 Linux 一致，复杂业务（协议栈/会话）永远不进硬中断。

---

## 7. 首跳里程碑（建议，待设计方确认）

| 里程碑 | 内容 | 判据 |
|---|---|---|
| M1 | TX：per-slot token + 每环 waitq；ISR 扫环批量翻 token | 对端抓到帧；连续 1000 帧无丢 token/无早醒 |
| M2 | RX：L1 + L2（方案 A 拷贝）+ 一个 kshell 测试消费者 | 对端 ping/ARP，消费者打印 len+ethertype，计数与对端一致 |
| M3 | RX：L3 kshell 以太网前端（等命令 → TX 回包） | `ping` 能通（ICMP echo 应答由 kshell 前端签发） |
| M4 | TX 环满背压 + RX 池耗尽丢帧计数 + 停机唤醒 | 环满不覆盖在飞描述符；stop 后消费者全部退出 |

---

## 8. 需要拍板的点

1. **L2 环深与条目大小**：建议 64 项、每项固定 32 B；
   大帧走 `frame_ref`，不内联。
2. **v1 用方案 A（拷贝）还是直接上 B（所有权移交）**？
   我建议 A，理由是先把闭环跑通，B 只影响 L2 内部。
3. **L3 过滤位置**：kshell 自己过滤 EtherType（v1），
   还是一开始就在 L2/L3 之间放 demux 表？我建议前者。
4. **ISR 职责**：只唤醒 worker（推荐），还是 ISR 内做有预算的扫环？
5. **丢帧策略**：慢消费者"环覆盖自己丢"（推荐，计数）还是给消费者发流控？
6. ~~**TX token 粒度**~~ → **已裁定（2026-11-08）**：一帧一描述符，
   token 即描述符；禁止多片。见 §0.1 与 §2.2。
7. **锁登记**：L1 环锁、L2 waitq 锁、池锁的关系需要在
   `Docs/LockDiscipline.md` 补一节（通道锁 > waitq.lock，且不得在 IF=0 内睡眠）。
