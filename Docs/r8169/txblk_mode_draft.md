# r8169 阻塞中断 TX 超时兜底实验模式（txblk）设计草案

> 状态：**draft**（设计模型，不是契约；设计方拍板前不动代码）
> 日期：2026-11-12
> 2026-11-12 修订：长度档改 5 点（§8.1）、判据表补"队尾丢门铃 vs 队内随机"
> 与长度两行（§8.2）、§15.4 结案
> 定位：`r8169.mode = 2`（`0=work`、`1=txlab`、`2=txblk`）
> 关联：
> - `Docs/r8169/txlab_mode_draft.md`（**非阻塞**中断 TX 实验：自旋档，只做门铃相位/环压力/尺寸阈值）
> - `Docs/r8169/interrupt_test_draft.md`（online/offline 生命周期、画板、收尸纪律）
> - `Docs/Sched/block_if_equal_pointer_draft.md`（无超时等待原语；5 s 扫描器已退役）
> - `Docs/LockDiscipline.md`（锁分法/锁序/登记表；本文新增 `txblk.*` 必须同 commit 登记）
> - `Docs/error_handling_errno_refactor_draft.md`（现行错误语言：负 errno）
> - Linux `drivers/net/ethernet/realtek/r8169_main.c`（机制正本，行号见 §14）
>
> 本文只写机制与操作；机器事实（MAC / 物理地址 / IP / 串口日志路径）落
> `real_mechain_test` 仓（宪法 §7.8）。

---

## 0. 一句话

给 r8169 加一个**阻塞提交 + ISR 唤醒 + TX 环专用兜底线程**的实验模型，专门回答一个问题：

> **生产路径上的 TX 永久卡死，是"丢中断"造成的吗？如果是，它的发生率随门铃相位 /
> 在飞深度怎么变？兜底线程能不能可靠地救回来？**

本档不是 txlab 的参数化变体，是**另一个实验实体模型**：

| | txlab（非阻塞档） | txblk（本档） |
|---|---|---|
| 实验线程数 | 1（提交线程，自旋） | 2（提交线程阻塞 + 兜底线程） |
| ISR 职责 | 只记账（计数器 + 事件环） | 记账 + **回收** + **唤醒** |
| 完成判据来源 | 实验线程自旋读计数 | 阻塞谓词被翻 → 调度器唤醒 |
| 失败形态 | 超时 → 线程自己停（可收场） | **无超时 → 永久阻塞**（这正是被测对象） |
| 槽位结构 | token + owner | token + owner + **提交时间戳** + 回收者标记 |
| 主要产出 | 坏 FCS / 丢帧率 / 门铃相位判定 | 丢中断率 / 救援率 / 唤醒延迟分布 |

一句话：**txlab 问"帧怎么坏的"，本档问"完成通知怎么丢的、为什么丢完就卡死"。**

---

## 1. 互引边界（两文档独立的硬规矩）

两份 draft 允许互相引用，但只按下列三条执行。**违反即视为该文档越界**：

**允许**

1. 动机与背景（"另一个实验档看到了什么"）；
2. 同机对照口径（"两档的绝对时延不可比"这类判读约定）；
3. 硬件机制正本（指 Linux `r8169_main.c` 行号，或各自的 §号）。

**禁止**

1. "在 txlab 基础上加参数 / 加开关"；
2. "复用 txlab 的环 / ISR / 事件环"（实现结构不得成为对方前提）；
3. "照 txlab §Y 实现"（判据、生命周期、命令面各自写全）。

**可以共享的只有契约，不共享实现结构**：id / 帧头 ABI、接收端字段口径属于**跨机线格式**，
必须同源（照 memdump 的"include 同一份 ABI 头"纪律）；而槽位结构、事件环、ISR 变体、
命令面、判据**各自实现、各自成文**。

**边界样例（本次新增）**：`RK`（ISR 踢不踢补敲）是 **txlab 的正交实验轴**；
本档把补敲固定成兜底线程的动作（§7.3），**不设开关**。两档都有"补敲"这个机制，
但一个是被测变量、一个是恒定的实现选择——这是"机制可共享、实验设计不可共享"。

本文因此**不写自旋档的任何内容**；txlab 的"自旋 vs 阻塞"未决项在本档成立后不再属于它。

---

## 2. 实现范围

- `/boot.cfg` 的 `r8169.mode` 增加取值 `2 = TXBLK`；键名/schema **不新增第二把键**；
- `online` 按模式选择：设备使能面、ISR 变体、spawn 兜底线程；
- txblk 固定缓冲（256 片 × 3 页连续），确定性内容，`u64 id` 进线上 payload；
- 三份日志线：submit 环（提交线程）、completion 环（ISR）、rescue 环（兜底线程），
  各单写者、无锁、离线按 id 合并；
- 提交线程**阻塞等待**完成，无等待原语层面的超时（§6.3）；
- 兜底线程按固定周期扫环，做**分诊 + 救援 + 账目**（§7）；
- kshell 命令面 `r8169 txblk ...`，参数全为运行时值；
- 作用域 = `kernel.elf` 世界（panic.elf / init.elf 保持纯轮询，不接本档）。

不做：RX 服务、worker、订阅者、dump 引擎、`dump mem` 业务、多提交者、TSO/校验和 offload。

---

## 3. 模式键与消费点

### 3.1 取值

```c
/* boot_cfg.h：键只登记一次（与 txlab 共用同一行，不新增键） */
{ "r8169.mode", BOOT_CFG_VAL_U64, BOOT_CFG_OWNER_KERNEL },

/* 取值落地 */
enum class r8169_mode_t : uint8_t {
    WORK  = 0,   // 业务：TX+RX 全权能
    TXLAB = 1,   // 非阻塞 TX 实验：自旋档（见 txlab_mode_draft.md）
    TXBLK = 2,   // 阻塞 TX 实验：阻塞提交 + ISR 唤醒 + 兜底线程（本文）
};
```

- 默认 `WORK`；缺省/损坏/越界回落默认（`boot_cfg` 既有语义）；
- 解析分支照 `ymir.mode` 的写法（`src/utils/boot_cfg_core.cpp`）；
- **落地顺序不互相绑定**：键与 schema 由先落地的那份文档落地；后落地者只补自己的
  枚举值与分支。两份文档都不以对方已实现为前提。

### 3.2 消费点：`online`

```
r8169 online 3:00.0
  └─ mode == TXBLK
       PHY/link 照常；只 CmdTxEnb（RxEnb 不开、RX 环不编程）；
       MSI-X 1 向量，只使能 TxOK/TxErr/TxDescUnavail；
       绑定 txblk ISR 变体（§5）；
       spawn 兜底线程（必须在任何提交之前活着）；
       分配固定缓冲 / submit 环 / completion 环 / rescue 环；
       日志横幅带 mode=txblk 与 build_id。
```

- 设备操作只发生在 `online`；启动期不碰设备；
- `txblk` 只在 `ymir.mode == NORMAL` 下生效，否则 `online` 拒绝并打印两项实际值；
- 运行期不可变；换档 = `offline` → 改 boot.cfg → 重启。

### 3.3 错误语义

| 情形 | 行为 |
|---|---|
| `txblk` 下敲 `r8169 dump mem` | 明确报错 `txblk mode: dump engine not available` |
| `txblk` 下敲 `r8169 txlab ...` | 明确报错 `txblk mode: spin lab not available (r8169.mode=1)` |
| `work`/`txlab` 下敲 `r8169 txblk ...` | 明确报错，带当前实际 mode 值 |
| `ymir.mode != NORMAL` | `online` 拒绝 |
| 键值越界（>2） | 回落 `WORK` + 计数 |

---

## 4. 硬件形状

### 4.1 环与缓冲

- 描述符环沿用 `controller` 已编程那条（256 条 × 16 B = 4 KiB，256 B 对齐）——
  硬件只有一个 `TxDescStartAddr`（Linux `:262-263`），不另分配环；
- 缓冲：`dma_alloc` 一次，**256 片 × 3 页（12 KiB）连续**，`page_state_t::dma` 占住，
  永不释放给其他用途；5 个长度档（§8.1）共用同一套槽位映射，档间只改描述符 `len`
  与 payload 头的 `len` 字段：60 / 1514 / 4010 用第一页，5120 / 9002 用到第二、三页；
  60 B 是最小档（更低会被 MAC 补零到 60，接收端 `len` 与声明不符）；
- 物理地址运行期打印（每次上机不同），机器事实进 `real_mechain_test`；
- x86 缓存一致域，描述符与缓冲不做 flush。

### 4.2 描述符写法（机制事实，本文自持一份）

```
写 addr/len/opts2 → fence → opts1 = len | FirstFrag | LastFrag | (RingEnd if 255)
                  → fence → opts1 |= DescOwn
门铃：TxPoll = NPQ（Linux :4551）；读回 TxPoll & NPQ 判断门铃是否仍待处理（Linux :2713）
完成：DescOwn 被硬件清零；TX 描述符**没有**错误状态位，帧质量只能看 IntrStatus 的
      TxOK 0x0004 / TxErr 0x0008 / TxDescUnavail 0x0080（Linux :462-467）
```

上述六行是本文自持的最小机制正本；不再引用对方文档章节（互引纪律 §1）。

### 4.3 id 与帧格式

id 是三条日志线的唯一对齐锚点：

```
id = epoch * 256 + slot        // slot = id % 256；epoch 每绕环一圈 +1
约束：在飞帧数 ≤ 256
```

L2 payload 固定头（偏移相对以太网 payload 起点，即 14 B 之后）：

```
[0..3]   id 低 32
[4..7]   id 高 32
[8..15]  提交时刻 TSC（fill 时刻）
[16..17] slot
[18..19] len
[20..23] flags（bit0=单帧门铃 bit1=批量门铃 bit2=延迟 d µs 档 bit3=兜底补敲）
[24..27] 头部 FNV-1a 校验（覆盖 [0..23]）
[28..]   确定性模式：byte[i] = (slot * 31 + i * 7) & 0xFF
```

- 头部校验紧跟 id：FCS 通过的帧 id 必完整；
- 提交时刻进 payload，接收端按 id 对齐后可用最小延迟估计时钟偏移，其余样本看抖动。

---

## 5. ISR 契约（本档与 txlab 的分叉点）

### 5.1 行为

```
status = r16(IntrStatus)
if (status == 0xFFFF || (status & kTxBits) == 0) { spurious++; return 0; }

if (status & (TxOK|TxErr|TxDescUnavail)):
    锁 txblk.ring_lock：
        while (dirty != cur && 本批 < kReapBatch):
            若 desc[dirty%256].opts1 & DescOwn → 停（后面的更没完）
            翻本槽完成：complete_tsc=now、reaped_by=ISR、done=1(release)
            block_token=FREE；dirty++；记录索引
    出锁：逐槽「锁内 bq_pop_all → 出锁 bq_flush_pending」   ← 唤醒
    追加 completion 环记录（ISR 单写者）
    计数器：isr_reap += n、isr_wake += 被唤醒的等待者数

w16(IntrStatus, status)          // W1C 最后
```

- **无条件扫 `dirty..cur`，不以 TxOK 置位为前提**：TxOK 是 W1C 单 bit，丢一次边沿就是
  一批完成没人唤醒（`r8169_kernel_tx.cpp` 头注释同口径）；
- ISR 不分配、不打日志、不碰画板、不做 MMIO 以外的长活；
- 锁内只翻状态与收索引；`bq_pop_all` 锁内、`bq_flush_pending` 锁外；
- ISR 末尾**不**做补敲（补敲归兜底线程，§7.3）——本档把"门铃补敲"从 ISR 里摘出来，
  因为它本身就是要被测量与计数的行为，不能藏在 ISR 的顺手里。

### 5.2 为什么 ISR 必须是主回收者（而不是把回收交给兜底线程）

更"对称"的写法是：ISR 只 bump `wake_seq`，兜底线程当唯一描述符消费者（照 `rx_worker`
的形状）。本档**故意不这么做**，理由是**测什么就长什么样**：

- 生产路径（`dump mem` 卡死）里，ISR 是唯一的回收者。若实验里换成线程回收，
  则"丢中断"退化成"多一次轮询延迟"，**丢失本身不可观测**，也就量不到发生率；
- 保留 ISR 回收 → 兜底线程只做**补漏**，"由谁回收"这一位（`reaped_by`）就是
  丢中断的直接计数。

代价必须写明：本档的 ISR 比 txlab 的重（多一次扫环 + 唤醒），所以
**两档的绝对时延不可比**；本档内部各档之间可比。

---

## 6. 数据结构：槽位、时间戳、等待

### 6.1 槽位（driver 拥有，256 份）

```cpp
struct txblk_slot {
    volatile uint64_t block_token;   // FREE / BUSY（等空槽的谓词）
    volatile uint64_t done;          // 0=在飞 1=完成 2=废弃（等完成的谓词）
    volatile uint64_t submit_tsc;    // fill 时刻 —— 超时扫描的判据源
    volatile uint64_t complete_tsc;  // 回收时刻（ISR 或兜底写入）
    uint64_t          epoch;
    uint32_t          id;
    uint32_t          len;
    uint32_t          flags;
    uint32_t          reaped_by;     // 0=未收 1=ISR 2=兜底（诊断位）
    task_wait_queue waitq;   // 本槽等待者
};
```

**为什么本档的凭据在槽位里、而业务路径在调用方的 cookie 里**：业务路径的 `tx_cookie`
由调用方分配并保证活到完成（`r8169_kernel_tx.h`），因为调用方可能是任意业务；本档的
提交者是**唯一的实验线程**、槽位集合**固定**、深度 ≤ 256，因此驱动可以自己拥有凭据，
换来两件事：兜底线程能沿槽位拿到 `submit_tsc` 与 `done`（不必回读调用方内存），
以及"一槽一帧一代"的对应关系可直接观测。

**这条所有权模型的有效前提（写死在这里）**：单提交线程 + 在飞深度 ≤ 256 + 只在前一代
被回收后才复用槽位 ⇒ 槽位不会在等待者醒来前被重写。**一旦引入第二个提交者，这条不成立**，
必须回退到 cookie 模型——这是本档不扩到多提交者的硬理由，不是省事。

### 6.2 三条日志线（各单写者，无锁）

```
SUT 提交线程                SUT ISR                  SUT 兜底线程        PSLaptop
fill desc → doorbell →      OWN=0 → 记完成 → 唤醒      周期扫环 → 分诊/救援   收帧 → 读 payload 的 id
(submit 环)                 (completion 环)          (rescue 环)         (接收端日志)
        └──────────── 四条日志都带 id + 各自 TSC，离线按 id 对齐 ────────────┘
```

- **submit 环**（提交线程写，32 B/条）：
  `u64 id; u32 slot; u16 len; u16 flags; u64 fill_tsc; u32 doorbell_kind; u32 rsv;`
  `doorbell_kind`：0=未敲、1=单帧、2=批量、3=兜底补敲；
- **completion 环**（ISR 写，32 B/条）：
  `u64 id; u32 slot; u32 intr_status; u64 complete_tsc; u32 opts1_snapshot; u32 in_flight;`
- **rescue 环**（兜底线程写，32 B/条）：
  `u32 tick; u32 cls; u64 id; u64 tsc; u32 dirty; u32 cur; u32 in_flight; u32 rsv;`
  `cls`：1=丢中断（已救援）、2=丢门铃（已补敲）、3=描述符卡死（劝退）、0=空转心跳；
- 三环各 64K 条（32 B × 64K = 2 MiB），一次性 `dma_alloc`；一轮 ≤ 32K 帧，
  批末 `txblk dump` 落到 kshell 日志卷；环不跨轮；
- **completion 环只有一个写者**：兜底线程不写 completion 环，它把"我收了哪一帧"
  写进 rescue 环。这样 ISR / 兜底各自单写者，两条线靠 id 离线合并
  （同理，不共享写游标）。

### 6.3 等待：不新增等待原语，超时由兜底线程翻谓词

`block_if_equal` 没有超时，5 s 全局扫描器已随句柄系统退役
（`block_if_equal_pointer_draft.md` §一.4，设计方决策，代价"丢唤醒 = 永久挂起"已记在案）。
本档**不复活扫描器、不加新的带超时原语**，而是把超时做成兜底线程的**显式救援动作**：

```
txblk_wait(slot):
    do {
        block_if_equal(&slot.waitq, &slot.done, 0, wait_io);
        重判：done == 1 → 完成；done == 2 → 废弃（带 status）
    } while (done == 0);
```

- 谓词被翻只有两条路：**ISR 收了**（`done=1`）或**兜底线程判死并放弃**（`done=2`）；
- 兜底线程判"丢中断"时，它自己走回收核心（同 §5.1 的锁内收索引、出锁唤醒），
  于是提交线程正常醒来——**这就是超时兜底的全部实现**；
- 这条写法符合既有纪律"abort 必须翻谓词"（`interrupt_test_draft.md` §4.3），
  也不给调度器增加任何新原语；
- 副作用（必须写进报告）：救援后提交线程看到的完成时刻是**兜底时刻**，不是真实完成时刻，
  两者之差就是丢中断的代价。`reaped_by` 区分样本，报告不得混统。

---

## 7. 兜底线程（本档唯一的"新实体"）

### 7.1 形态

- `online(TXBLK)` 时 spawn，早于任何提交；单实例；
- 周期 `dt`（默认 1 ms，走 `kthread_sleep`）醒来一次，**不是自旋**；
- 每 tick 只做四件事：读进度快照 → 分诊 → 必要时救援 → 记 rescue 环/计数；
- 空闲 tick 只写一条心跳（`cls=0`）并 `dt` 后继续睡（心跳也进环，用于证明"线程没死"）。

### 7.2 分诊（本档的核心产出）

每 tick 取 `dirty / cur / in_flight` 与 `slot[dirty%256].submit_tsc`：

```
若无在飞（in_flight == 0）           → 心跳，走人
若最老在飞帧的 age <= T_stall       → 心跳，走人（正常在飞，不打扰）
否则（age > T_stall，开始分诊）：
  ① desc[dirty%256].opts1 & DescOwn == 0
       → 完成已发生但没人收：**丢中断**
       → 走回收核心（同 §5.1 的锁纪律），reaped_by=2，计 fb_reap
  ② DescOwn == 1 且 (r8(TxPoll) & NPQ) != 0
       → 门铃没被 MAC 消化：**丢门铃**
       → 补敲 TxPoll=NPQ，计 fb_kick（不翻谓词，继续观察）
  ③ DescOwn == 1 且 (TxPoll & NPQ) == 0
       → **描述符卡死**（硬件不回 OWN，谁也救不了）
       → 该槽 done=2 + 唤醒提交线程；标 hard_stall；计 fb_abort
       → 停手进入"收场"：置 stop_hint，由 kshell 侧走 quarantine（§9）
```

- `T_stall` 默认 5 ms（运行时值，与 `dt` 一起进 `txblk run` 横幅）；
- 分诊必须**先看 DescOwn 再看门铃位**：顺序反了会把"丢中断"误判成"丢门铃"；
- ③ 是唯一不可救一类。它的存在本身就是结论：如果大多数卡死落在 ③，
  那"丢中断"假设被证伪，问题在 MAC/描述符侧，方向要转（这正是本档能给出的最有价值否定）。

### 7.3 为什么补敲从 ISR 挪到兜底线程

- 业务路径的补敲（`tx.rekicks`）挂在 ISR 的"回收到了且仍有在途"上，是**顺手的自愈**；
  本档要的是**可数的诊断**：补敲了几次、补完有没有效果（下一 tick 的 dirty 是否前进）；
- 补敲与"丢中断救援"必须分开计数，否则两种完全不同的病因会被同一个数字掩盖；
- 代价：本档的补敲延迟 ≥ `dt`（业务路径是 ISR 立即补）。这个差异写进报告口径。

### 7.4 锁与内存序

- 与 ISR 共用 `txblk.ring_lock`（两个回收者、一个提交者：写者多于一个 ⇒ 必须有锁）；
- 仍然「锁内收索引/翻状态，出锁 pop/flush」；`bq_pop_all` 锁内、`bq_flush_pending` 锁外；
- 兜底线程**不得**在持有 `txblk.ring_lock` 时做 MMIO（补敲在锁外，同业务路径"锁内不
  MMIO"的规矩）；
- `desc[...]` 读、`TxPoll` 读都是 MMIO，需在锁外读好快照再进锁判定（避免长临界区）。

---

## 8. 实验矩阵与判据

### 8.1 矩阵（本档自己的设计，不是 txlab 的子集照搬）

| 档 | 门铃 | 在飞深度 | 目的 |
|---|---|---|---|
| B1 | 逐帧一次 | 16 / 64 | 阻塞路径的基线；唤醒延迟分布 |
| C1 | 每批一次 | 16 / 64 | 现状 merge 的等价物；门铃"太近"窗口 |
| E1 | 写完延迟 d 再敲 | 1 | 直接探 "too close" 窗口（`d` 取 `{0, 0.25, 1, 4, 16} × τ(len)`） |

- **尺寸档 5 点：60 / 1514 / 4010 / 5120 / 9002 B**（run 级变量，一轮一档），
  理由同 txlab 的档位表：`{4010, 9002}` 两点跨在 `EarlySize 4992` 两侧，分不开
  "帧长本身"与"early-TX 门限"，且 4K 档每字节门铃数是 9K 档的 2.25 倍，
  长度与门铃频率在历史数据里共线。`5120` 是唯一能判 early-TX 的点；
  `60` 只复现量级（τ ≈ 0.6 µs 级），不复现 `dump mem` 的 60 B 控制帧实体；
- `τ(len)` 实测取 B1 档 `complete_tsc − submit_tsc` 的中位数，不用标称线速反算；
- **本档没有 RK 轴**：ISR 末尾不补敲（§5.1），补敲固定由兜底线程做、固定计数
  （§7.3）。"踢不踢"在 txblk 是一个恒定的设计选择，不是被控变量——这正是本档
  与 txlab 分叉的地方；
- 每档 10 万帧、重复 3 次；`dt` / `T_stall` 固定并进横幅；
- 只取三个门铃档的理由：本档的因变量是**丢中断率**，不是坏 FCS 率；门铃矩阵的自由度
  在 txlab 里已经拆过，本档只需要极值来确定"是否与相位相关"。

### 8.2 判据表

| 观察 | 结论 |
|---|---|
| `fb_reap` 随 `d`（门铃延迟）单调下降、随深度上升 | 丢中断与丢门铃**同源**：too-close 窗口里 W1C 边沿合并/丢失 |
| `fb_reap` 只随深度上升、与 `d` 无关 | 环压力下的投递丢失（MSI-X/中断合并），与门铃相位无关 |
| `fb_kick` 命中为主、`fb_reap ≈ 0` | 丢的是**门铃**不是中断；现有 rekick 已覆盖，不必改等待模型 |
| **`fb_kick` 只在 C1 出现、B1 为零** | **队尾丢门铃**：B1 每帧一脚，队尾那脚丢了还有前序帧的 TxOK 进 ISR，业务路径的 ISR 补敲（`cur != dirty`）能自愈；C1 整批一脚，丢了没有任何完成事件可借力 |
| **`fb_kick` 在 B1 也出现** | 丢的不是队尾单脚，而是整串里随机某一脚；补敲只是赌下一脚能中，`fb_kick` 的命中率（补完下一 tick 的 `dirty` 是否前进）才是有效数 |
| **损失率随 τ 单调（60 > 1514 > 4010 ≈ 5120 ≈ 9002）** | 每描述符服务时间决定"两脚靠多近"→ 门铃相位机制，不是帧长本身 |
| **4010 干净、5120 坏（其余同档）** | early-TX 门限（`MaxTxPacketSize` 4992） |
| `fb_abort > 0`（③ 类） | 硬件不回 OWN；"丢中断"假设被证伪，转查 MAC/描述符侧 |
| 全档 `fb_reap = 0` 且 `fb_abort = 0` | 生产卡死不是完成通知丢失 → 转查停止/收尸路径（`fl=0` 之后静默那类形态） |
| `wake_delay` 分布长尾（ISR→唤醒 ≫ 完成→ISR） | 问题在唤醒/调度侧，不在中断投递 |

- 前四行与后三行是**同一张表里的两个因变量**（丢通知 / 线上帧质量），
  报告不得混统：`fb_*` 只从 SUT 侧计数器得出，坏 FCS 只从对端得出；


- `lost_irq_rate = fb_reap / (isr_reap + fb_reap)`；
- `wake_delay = wake_tsc − complete_tsc`（提交线程醒来时刻减回收时刻）；
- 报告口径：`reaped_by` 必须分组统计，禁止混统（§6.3 副作用）。

---

## 9. 生命周期与收尸

```
online(TXBLK)
  → 分配固定缓冲 / submit·completion·rescue 环 / 槽位初始化
  → 绑定 txblk ISR 变体，arm IntrMask
  → spawn 兜底线程（tid 存驱动上下文）
  → ready

txblk run
  → spawn 提交线程（单线程）
  → 线程：fill → (可选 delay) → doorbell → txblk_wait → 下一帧
  → 批末停手，等 in_flight 清零（预算内）
  → 写 summary

txblk stop
  → 置 stop 位（原子）→ 提交线程在批边界退出
  → 兜底线程做最后一轮：把在飞清零（能救就救）或判死（done=2）
  → 收尸（每 tid 1 s 预算，`zombie_observe` / `release_kthread`）

offline
  → 先 mask/disable MSI-X（关源先于停 MAC，同 interrupt_test §3.3）
  → 停兜底线程 → 等 in_flight 归零
  → 释放事件环/缓冲/环；resources().live() 归零作为收尾判据
```

- **停止必须能打断阻塞**：`stop` 不只置位，还要按 §7.2 ③ 的方式翻谓词（`done=2`）并
  `bq_pop_all`，否则提交线程会无视 stop 继续睡——这是业务路径"停不下来"的直接教训；
- 收尸失败 → `QUARANTINED`：只 mask 中断、停 MAC，不释放环（同 `interrupt_test` §3.1）；
- `txblk dump` 在有在飞帧时也可用（读环不动环），但它不构成停止条件。

---

## 10. 命令面

```text
r8169 online 3:00.0                              # 按 boot.cfg 选档（mode=txblk）
r8169 txblk run <dmac> <l2> <bell> <depth> [delay_us] [frames] [dt_us] [stall_us]
    bell  : batch | delay
    l2    : 60 | 1514 | 4010 | 5120 | 9002
    depth : 1 | 16 | 64
r8169 txblk stats                                # 计数器 + 分诊摘要（跑中可敲）
r8169 txblk dump [n]                             # 三环按 id/tick 序吐到日志（带读游标）
r8169 txblk stop                                 # 叫停 + 翻谓词 + 收尸
r8169 offline
```

- `run` 立即返回、进度在画板（与 `dump mem` 同形）；命令层不设超时、不做失败判定；
- `dump` 有读游标，同一轮多次敲只吐新增；
- `dt_us` / `stall_us` 缺省 1000 / 5000；只允许在未 `run` 时改；
- 所有参数都是运行时值，不写死在代码里。

---

## 11. 计数器与统计口径

```cpp
struct txblk_stats {
    uint64_t submitted;      // 提交线程成功交给 NIC 的帧数
    uint64_t completed;      // 完成总数（= isr_reap + fb_reap）
    uint64_t isr_reap;       // 由 ISR 回收
    uint64_t fb_reap;        // 由兜底线程回收（丢中断的直接计数）
    uint64_t fb_kick;        // 兜底补敲门铃次数（丢门铃）
    uint64_t fb_abort;       // 判死劝退次数（描述符卡死）
    uint64_t isr_empty;      // ISR 进了但一条没收到（边沿虚警/合并的诊断量）
    uint64_t spurious;       // status==0xFFFF 或不在 kTxBits
    uint64_t full_waits;     // 因目标槽 BUSY 阻塞的次数
    uint64_t ticks;          // 兜底线程 tick 数
    uint64_t cur_seq;        // 已提交尾（单调）
    uint64_t dirty_seq;      // 已回收头（单调）
    uint32_t in_flight;
    uint32_t last_class;     // 上一 tick 的分诊结果
    uint32_t hard_stall;     // 一旦置 1，本档进入收场
    uint32_t ready;
};
```

- `isr_empty` 是重要诊断量：TxOK 置位但环里无可收 ⇒ 边沿合并或其它中断源冒充；
- 所有计数器按 `__ATOMIC_RELAXED` 自增（统计量，不承担同步语义）；
- `cur/dirty` 的 acquire/release 语义与业务路径一致。

---

## 12. 锁登记（实现 commit 必须同 commit 更新 `Docs/LockDiscipline.md`）

| 锁实体 | 类型 | 保护对象 | 锁序 |
|---|---|---|---|
| `txblk.ring_lock` | spinlock | 描述符写入 + `cur/dirty` + `slot[].block_token/done/owner` | r8169 内层；**与 `slot[].waitq.lock` 不嵌套**（锁内只收索引，出锁 pop/flush） |
| `txblk.slot[256].waitq.lock` | `task_wait_queue` | 每槽等待者 | 调度链：`task_wait_queue::lock > task_lock > sched_lock` |
| `txblk` 计数器 / `reaped_by` / 三环 | **无锁**（原子自增 / 各单写者） | 统计与事件环 | 不参与锁序 |

硬规则：锁内不睡眠、不 MMIO、不 `bq_flush_pending`、不 printk、不分配；
`bq_pop_all` 锁内、`bq_flush_pending` 锁外。

> `txblk.ring_lock` **不与** `tx.ring_lock` 共用：两个 mode 互斥上线，但共用一把锁等于让
> 两份设计的锁语义互相绑定；独立档位、独立锁、独立登记。

---

## 13. 代码落点与 commit 计划

按宪法 §7.2「拆改分离」，三步，每步可编译（g++，`make kernel_resources`），
每跳过 TCG 摸到 `##KSH_READY##`：

1. **纯重构**：把"写描述符不敲门铃"从 `tx_submit_one` 暴露为可复用的**共享核心原语**
   （无状态、无锁、纯描述符写）——`r8169_core` 层，`work` 与两个实验档都可调用，
   行为逐位不变。
   > 注意：这是**共享核心**的机会，不是"复用 txlab"；若某段逻辑只服务实验、不服务业务，
   > 它就该留在各自档里，不进 core。
2. **新增（本档主体）**：`r8169_kernel_txblk.{h,cpp}` — 槽位、三环、txblk ISR 变体、
   兜底线程、`txblk_*` 命令；业务路径 `tx_submit` / `tx_submit_many` / `tx_reap_isr`
   一行不动。
3. **模式键**：`r8169.mode` 的 `TXBLK` 枚举值 + `online` 分支 + 横幅 `mode=txblk`
   （若键已由 txlab 落地，本步只补枚举值与分支）。

- 文档与代码同 commit；runbook、机器 profile、原始日志进 `real_mechain_test`；
- 若落地过程中发现"必须改 txlab 的文件才能跑"，那是**信号**：该逻辑属于共享核心，
  应移进 `r8169_core`，不得在 txlab 文件里加分支。

---

## 14. 参考（机制正本）

Linux `drivers/net/ethernet/realtek/r8169_main.c`：

| 主题 | 行 |
|---|---|
| `struct TxDesc`（opts1/opts2/addr，16 B） | `:650` |
| `DescOwn/RingEnd/FirstFrag/LastFrag` | `:582-586` |
| `TxPoll = 0x38`、`NPQ = 0x40` | `:269`、`:486` |
| 门铃写 `TxPoll=NPQ` | `:4551` |
| 读回 `TxPoll & NPQ`（门铃是否待处理） | `:2713` |
| `RingEnd` 只置 255 号 | `:4351` |
| 完成扫描：遇 `DescOwn` 停 | `:4709-4723` |
| 8168 "too close" 补敲门铃 | `:4744` |
| `IntrStatus` 的 `TxOK/TxErr/TxDescUnavail` | `:462-467` |
| `rtl8169_poll`：NAPI 里跑 `rtl_tx` | `:4921` |
| `MaxTxPacketSize` / `EarlySize` | `:320-325`、`:4076` |

本项目：

| 主题 | 位置 |
|---|---|
| `boot_cfg` schema / `r8169_mode_t` | `src/include/boot/boot_cfg.h` |
| `ymir.mode` 解析范式 | `src/utils/boot_cfg_core.cpp:53` |
| `tx_submit_one` / `tx_submit_many` / `tx_reap_isr` / `tx_wait` | `src/arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_tx.cpp` |
| `tx_entry` / `tx_cookie` / `tx_stats`（业务路径形状） | `src/include/.../r8169/kernel/r8169_kernel_tx.h` |
| `online_opts` / `online` | `src/include/.../r8169/kernel/r8169_kernel_online.h` |
| 无超时等待原语与"永久挂起"代价 | `Docs/Sched/block_if_equal_pointer_draft.md` §一.4 |
| 画板 / 收尸 / quarantine | `Docs/r8169/interrupt_test_draft.md` §3.3、§8、§9 |
| 锁序与登记表 | `Docs/LockDiscipline.md` §3.2、§五 |

---

## 15. 未决（需设计方拍板）

1. 门铃档只取 B1/C1/E1 三个极值是否够（本文倾向够；坏 FCS 的正题在 txlab）。
2. `dt` / `T_stall` 默认值：本文倾向 1 ms / 5 ms；是否允许跑中改（本文倾向不允许）。
3. `done` 用三值 `{0,1,2}`，还是 `done` 二值 + 独立 `abort` 位（本文倾向三值，
   与"abort 必须翻谓词"直接对应）。
4. ~~v1 是否同时支持 9K 档（每槽 3 页 = 3 MiB）~~ → **已定**：5 个长度档
   （§8.1），槽位固定 3 页，档间只改 `len`；否则尺寸阈值那几行判据整块作废。
5. ③ 类判死后的收场：直接 `QUARANTINED`（保守），还是"停提交线程、保留环、允许
   `dump` 后人工复位"（更利于取证）——本文倾向后者，但需要 `offline` 语义扩展，
   属独立决策。
6. 三环容量 64K 是否过大（2 MiB × 3 = 6 MiB）；可按 32K 起步。
7. 接收端复用/派生哪个工具：本档与 txlab 的接收端是同一份"AF_PACKET 收帧器 + 同一份
   ABI 头"（契约共享），还是各写一份——本文倾向共享 ABI 头、接收逻辑各自可读。
