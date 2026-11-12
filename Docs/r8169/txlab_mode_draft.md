# r8169 TX 实验模式（txlab）设计草案

> 状态：**draft**（设计模型，不是契约；设计方拍板前不动代码）
> 日期：2026-11-11（2026-11-12 剪枝：删论证，只留操作指令与机制事实）
> 关联：
> - `Docs/r8169/tx_ping_m2_draft.md`（M2a：TX/RX 第一条真实通路）
> - `Docs/r8169/interrupt_test_draft.md`（ISR / MSI-X / online-offline 生命周期）
> - `Docs/r8169/kshell_r8169_command_draft.md`（kshell 命令面与边界）
> - `Docs/ravenfs/spdb_memdump_draft.md`（流 04：memdump 协议与引擎）
> - `Docs/LockDiscipline.md`（锁登记表；txlab 不新增锁）
> - Linux `drivers/net/ethernet/realtek/r8169_main.c`（机制正本，行号见 §15）
>
> 本文只写机制与操作；真机 MAC / 物理地址 / IP 等机器事实落
> `real_mechain_test` 仓（宪法 §7.8）。

---

## 0. 一句话

给 r8169 驱动加一个**启动期模式选择**（`work` / `txlab`），由 `/boot.cfg` 的
`r8169.mode` 决定：

- **work**：现状。ISR 拥有完整 TX/RX 权能，服务 `r8169 dump mem` 业务；
- **txlab**：只做 TX 的纯实验模型。无 RX 服务、无 worker、ISR 只记账（计数器 +
  内存事件环），kshell 用一条命令驱动单线程按指定门铃策略发带 `u64 id` 的帧。

目的：把 **门铃频率 / 门铃相位 / 在飞深度 / 帧尺寸** 四个变量拆开，得到一张
能落到机制上的判定矩阵（§8 / §9）。

---

## 1. 实现范围

- `/boot.cfg` 新增 `r8169.mode`（0=work 1=txlab），启动期一次读入、运行期不可变；
- `online` 按模式选择 ISR 变体与设备使能面；
- txlab 固定缓冲（256 片，各 3 页连续）、确定性内容、id 进线上 payload；
- 双事件环：submit 环（线程写）+ completion 环（ISR 写），单写者无锁；
- kshell 命令 `r8169 txlab ...` 同步驱动一轮实验；
- 接收端按 id 做集合对齐；
- txlab 作用域 = kernel.elf 世界（panic.elf 保持现状，引擎的 panic 兼容性不变）。

---

## 2. 模式键归属

`r8169.mode` 是**单个驱动的运行形态**，与 `ymir.mode`（kthread_ymir 的世界选择，
`src/include/boot/boot_cfg.h:110`，消费点 `src/arch/x86_64/boot/kthread_ymir.cpp:85/108`）
正交：kshell、调度器、日志、panic 通道保持原样，只换 r8169 的 ISR 与设备使能面。

- 新增键 `r8169.mode`，owner = `BOOT_CFG_OWNER_KERNEL`（`boot_cfg.h:52` 附近的
  `BOOT_CFG_SCHEMA`）；
- `txlab` 只在 `ymir.mode == NORMAL` 下生效；`online` 时若 `ymir != NORMAL`
  直接拒绝并打日志（含两项实际值）。

---

## 3. 模式控制面

### 3.1 键与取值

```c
/* boot_cfg.h：BOOT_CFG_SCHEMA 新增一行 */
{ "r8169.mode", BOOT_CFG_VAL_U64, BOOT_CFG_OWNER_KERNEL },

/* 取值落地：新增枚举，默认 work */
enum class r8169_mode_t : uint8_t {
    WORK  = 0,   // 现状：TX+RX 全权能（dump mem 业务）
    TXLAB = 1,   // TX 纯实验：无 RX 服务，ISR 只记账
};
```

- 默认 `WORK`，缺省/损坏/越界一律回落默认（`boot_cfg` 既有语义，`boot_cfg.h:105`）；
- 解析分支照 `ymir.mode` 的写法（`src/utils/boot_cfg_core.cpp:53`）；
- `boot_cfg` 是机器 profile 的一部分：具体某台机器写哪个值，属于
  `real_mechain_test/machines/<m>/machine.json`，不进本仓（宪法 §7.8）。

### 3.2 消费点：`online`

模式在 `r8169 online <BDF>` 时读取并作用于 bring-up：

```
r8169 online 3:00.0
  ├─ g_boot_cfg.r8169_mode == WORK   → 现状路径
  │    msix on + arm、spawn rx_worker、四个 RX 订阅者、TX 就绪
  └─ g_boot_cfg.r8169_mode == TXLAB  → txlab 路径
       PHY/link 照常、TX 环照常；RxEnb 不开、RX 环不编程、
       不 spawn worker、不订阅；ISR 绑定 txlab 变体
```

- 设备操作只发生在 `online`；启动期不碰设备，BDF 写错/换机器的失败留在命令里；
- `online` 日志横幅带 `mode=work|txlab` 与 `build_id`，让事后能从一行日志认出
  属于哪个实验（现有横幅已有 build_id）。

### 3.3 运行期不可变

ISR 变体（work 的完整 TX/RX vs txlab 的只记账）在 `online` 时绑定。
换模式流程 = `offline` → 改 boot.cfg → 重启。

### 3.4 错误语义（显式报错）

| 情形 | 行为 |
|---|---|
| `txlab` 模式下敲 `r8169 dump mem` | 明确报错：`txlab mode: dump engine not available` |
| `work` 模式下敲 `r8169 txlab ...` | 明确报错：`work mode: run with r8169.mode=1` |
| `txlab` 模式但 `ymir.mode != NORMAL` | `online` 拒绝，日志写两项实际值 |
| 键值越界（>1） | 回落 `WORK` + 计数（`boot_cfg` 既有"类型错=丢弃+计数"口径） |

---

## 4. 两种模式的分工

| 面 | work | txlab |
|---|---|---|
| 设备使能 | `CmdTxEnb \| CmdRxEnb` | 只 `CmdTxEnb`（RX 环不编程） |
| RX 环 / 缓冲 | 256 × 16 KiB | 不分配 |
| RX 订阅者 / `rx_worker` | 有 | 无 |
| MSI-X 向量 | 1 条，TX+RX 事件位 | 1 条，只使能 `TxOK/TxErr/TxDescUnavail` |
| ISR 职责 | 扫 TX 完成 + 唤醒 worker/等待者 + L2 分类 | 扫 TX 完成 + 追加事件记录 + 计数器（§7） |
| 门铃策略 | `tx_submit_many`（整批一次，可选补敲） | 由实验参数显式指定（单帧/批量/延迟） |
| 帧来源 | 任意物理内存（dump 源） | 固定缓冲池（256 片，确定性内容） |
| 上层业务 | `dump mem` / `dump stats` / `dump log` | `txlab run` / `txlab dump` / `txlab stats` |
| panic.elf 复用 | 引擎是 panic 兼容的 | 作用域 = kernel.elf（§1） |

> 关键差异一句话：**work 的 ISR 是"业务中断"，txlab 的 ISR 是"示波器"。**

---

## 5. txlab 的硬件形状

### 5.1 环与缓冲

- 环沿用 `controller` 已编程的那条（`kTxDescCount = 256`，16 B/条，4 KiB，
  256 B 对齐）；硬件只有一个 `TxDescStartAddr`（Linux `:262-263`）。
- 缓冲：`dma_alloc` 一次，**256 片 × 3 页（12 KiB）连续**，全零后按槽预填；
  置 `page_state_t::dma` 占住，永不释放给其他用途。
  - 4K 档只用第一页（线上 4010 B）；
  - 9K 档用满三页（线上 9002 B）；
  - 每槽 12 KiB，两档共用同一套槽位映射。
- 物理地址不写死：PA 在 `txlab run` 横幅里打印（每次上机不同），
  机器事实落 `real_mechain_test`。

### 5.2 id 与帧格式

id 是三条观察线的唯一锚点，进线上 payload：

```
id    = epoch * 256 + slot        // slot = id % 256，epoch 每绕环一圈 +1
约束  : 在飞帧数 ≤ 256
```

L2 payload 固定头（偏移相对**以太网 payload 起点**，即 14 B 之后）：

```
[0..3]   id 低 32
[4..7]   id 高 32
[8..15]  提交时刻 TSC（fill 时刻）
[16..17] slot
[18..19] len
[20..23] flags（bit0=单帧门铃 bit1=批量门铃 bit2=延迟 d µs 档 bit3=补敲开启）
[24..27] 头部 FNV-1a 校验（覆盖 [0..23]）
[28..]   确定性模式：byte[i] = (slot * 31 + i * 7) & 0xFF
```

- 头部校验紧跟 id 之后：FCS 通过的帧，id 必完整；模式区用于发现"FCS 过了但
  内容不对"的帧；
- 提交时刻进 payload = 线上单向时钟样本：接收端按 id 对齐后，用全程最小延迟
  估计时钟偏移，其余样本看抖动。

### 5.3 描述符写法（与 work 完全相同）

沿用现有零拷贝顺序（`r8169_kernel_tx.cpp` 的 `tx_submit_one`）：

```
写 addr/len/opts2 → fence → opts1 = len | FirstFrag | LastFrag | (RingEnd if 255)
                  → fence → opts1 |= DescOwn
```

- `DescOwn` 是硬件唯一可见的"发到哪"（Linux `:582`）；
- `RingEnd` 每次复用到 255 号都要重置（Linux `:4351`）；
- 门铃是 `TxPoll = NPQ` 命令（Linux `:4551` / `:2713`）。

txlab 需要的新原始面：**写描述符但不敲门铃**，以及**单独敲门铃**。
前者在 `tx_submit_one` 里已经是私有函数，暴露成 `txlab_*` 即可（§12 第 1 笔）。

---

## 6. 三条事件线

```
SUT 实验线程            SUT ISR                PSLaptop
fill desc → doorbell → OWN=0 → 记完成 → 收帧 → 读 payload 的 id
（submit 环）           （completion 环）      （接收端日志）
        └────── 三份日志都带 id + 各自 TSC，离线按 id 对齐 ──────┘
```

### 6.1 submit 环（实验线程写，单写者）

32 B/条：

```
u64 id; u32 slot; u16 len; u16 flags;
u64 fill_tsc; u32 doorbell_kind; u32 rsv;
```

`doorbell_kind`：0=未敲（延迟档尚未到点）、1=单帧、2=批量、3=ISR 补敲。

### 6.2 completion 环（ISR 写，单写者）

32 B/条：

```
u64 id; u32 slot; u32 intr_status;
u64 complete_tsc; u32 opts1_snapshot; u32 in_flight;
```

- `intr_status` 是本次 ISR 读到的 `IntrStatus`（Linux `:462-467`：
  `TxOK 0x0004` / `TxErr 0x0008` / `TxDescUnavail 0x0080`），必填；
  TX 描述符没有错误状态位，`DescOwn=0` 仅代表 MAC 用完该描述符，帧质量由
  `intr_status` 判；
- `complete_tsc` 是 ISR 观察到的时刻，是真实完成时刻的**上界**（MAC 清 OWN
  到 ISR 读到之间有一段，MSI-X 下很小但不为零）。

### 6.3 接收端

- 复用/派生一个最小 AF_PACKET 接收工具（照 `spdb_memdump_server` 的
  "include 同一份 ABI 头"的纪律），记录：到达 TSC/`SO_TIMESTAMPNS`、id、
  payload 头部校验结果、模式区比对结果、接口 MTU、NIC 的 `crc/missed`；
- 坏 FCS 帧不进 socket，receiver 读到的是"好帧集合"。id 缺口 = 发送侧 issue
  集合 − 接收集合；缺口里坏 FCS 的数量由 NIC 计数器给出。口径与 memdump 报告
  的 `传输 − 好帧 − crc` 一致，只是现在能精确到 id 区间。

### 6.4 环的容量与刷新

- 两环各 64K 条（32 B × 64K = 2 MiB），一次性 `dma_alloc`；
- 一轮实验按 ≤ 32K 帧一批，批末 `txlab dump` 把两环落到 kshell 日志卷；
- 环不跨轮。

---

## 7. ISR 特化

txlab 的 ISR（同一向量，不同实现）只做以下四件事：

```
读 IntrStatus → W1C ack 全部已置位的中断
若 (TxOK | TxErr | TxDescUnavail)：
    从 dirty 扫到 cur，遇到 DescOwn=1 停
    每收一条：追加 completion 记录（§6.2）
写计数器
```

- 实验线程用 `pause` 自旋等完成（§11），ISR 只写环和计数器，"提交→完成"
  测量里不含唤醒延迟；
- 报告口径：自旋线程的 CPU/缓存负载与 work 模式的阻塞等待不同，
  **txlab 的绝对时延只在 txlab 内部各档之间可比**（与 `dump mem` 读数不可比）。

---

## 8. 实验矩阵

| 档 | 描述符写 | 门铃 | 在飞深度 | 目的 |
|---|---|---|---|---|
| A | 逐条 | 每帧一次，等完成再下一帧 | 1 | 基线 |
| B | 逐条 | 每帧一次，不等 | 16 / 64 | 拆"门铃频率"与"重叠" |
| C | 批量 | 每批一次 | 16 / 64 | 现状 merge 的等价物 |
| D | 批量 | 每批一次 + ISR 补敲 | 16 / 64 | 拆"批量"与"补敲" |
| **E** | **逐条，固定** | **写完延迟 d 再敲** | 1 | **直接探 "too close" 窗口** |

- 尺寸档：4010 B（< `EarlySize` 4992）与 9002 B（>）各跑一遍；
- E 档 `d ∈ {0, 1, 10, 100, 1000} µs`，矩阵核心：描述符写法不动，只动门铃时刻；
  判定口径见 §9；
- 每档 10 万帧、重复 3 次、单轮 < 10 s。

---

## 9. 判定表

| 观察 | 结论 |
|---|---|
| 坏 FCS 随 d 单调下降 | 门铃相位问题（"too close" 窗口），补敲应保留 |
| 坏 FCS 随在飞深度上升、与 d 无关 | 描述符预取 / 环压力 |
| 只有 9002 档坏、4010 档干净 | early-TX / FIFO 阈值（`MaxTxPacketSize`，Linux `:320-325`、`:4076`） |
| 丢帧与门铃模式强相关、坏 FCS 不相关 | 门铃丢失；rekick 是有效补丁 |
| 全档干净 | 问题不在 TX 单体，转查 RX/ACK 交互或协议层 |

---

## 10. 命令面

```text
r8169 online 3:00.0                      # 按 boot.cfg 选定模式
r8169 txlab run <dmac> <l2> <mode> <depth> [delay_us] [frames]
    mode  : a | b | c | d | e
    l2    : 4000 | 9000
    depth : 1 | 16 | 64
r8169 txlab stats                        # 计数器 + 缺口摘要（跑中可敲）
r8169 txlab dump [n]                     # 把两环按 id 序吐到日志（带读游标）
r8169 txlab stop                         # 叫停并按预算收尸
r8169 offline
```

- `run` 立即返回、进度在画板，与 `dump mem` 同形（命令层不设超时、不做
  失败判定）；
- `dump` 有读游标，同一轮多次敲只吐新增；
- 所有参数都是运行时值，不写死在代码里。

---

## 11. 生命周期与收尸

```
online(txlab) → 分配环/缓冲/事件环 → 预填 → ready
txlab run     → spawn 实验线程（单线程）
               → 线程：fill → (可选 delay) → doorbell → 自旋等完成
               → 批末停手，等在飞清零（带超时）
               → 写 summary
txlab dump    → 读环（任意时刻可用）
txlab stop    → 置停止位；线程看到后停在批边界，带超时收尸
offline       → 停 ISR → 等在飞归零 → 释放事件环/缓冲/环
```

- 实验线程自旋用 `pause`，每轮检查 `done_counter >= target`、停止位、超时；
- 停止位原子读；线程在批边界自行退出（同 `dump mem` 的 tid 退出纪律）；
- `offline` 释放事件环；`resources().live()` 归零作为收尾判据
  （现有 `online/offline` 已有这套自检）。

---

## 12. 代码落点与 commit 计划

按宪法 §7.2「拆改分离」，三步，每步可编译：

1. **纯重构**：把 `tx_submit_one` 的"写描述符不敲门铃"暴露为可复用原始面，
   行为逐位不变（现有 `kick_before_block` 拆分就是同一手法，照抄结构）。
2. **新增**：`r8169_kernel_txlab.{h,cpp}` —— 独立文件、独立事件环、独立
   ISR 变体、`txlab_*` 命令；生产路径 `tx_submit` / `tx_submit_many` 一行不动。
3. **新增**：`boot_cfg.h` 的 `r8169.mode` + `online` 分支 + 横幅 `mode=`。
   （若第 2 步先以编译期常量跑通，这一步可以后置。）

文档与代码同 commit；runbook、机器 profile、原始日志进 `real_mechain_test`。

---

## 13. 定位与前提

- **定位**：txlab 是 TX 单体的分量测试，把"门铃相位 / 环压力 / 尺寸阈值"三件
  事分开；集成行为（RX/ACK 交织、引擎重传、`dump mem` 端到端吞吐）在 work
  模式下验。
- **前提**：链路已 up；PHY / 固件 / 链路质量为另一层，txlab 不涉及。
- **读数口径**：txlab 绝对时延只在 txlab 内部各档之间可比（§7）。
- x86 缓存一致域，描述符与缓冲不做 flush。

---

## 14. 未决（需设计方拍板）

1. 键名与取值：`r8169.mode` u64 {0=work,1=txlab}，还是拆成两个 bool？
   （本文倾向 enum，未来可加 `rxlab` 而不改键。）
2. v1 是否同时支持 9K 档（需要每槽 3 页 = 3 MiB 缓冲）？还是先只做 4K？
3. 以太网封装：复用 SpDB `0x88B5` + 新 `stream` 号，还是给 txlab 单独
   EtherType？本文倾向新 stream + 独立 ABI 头（沿用 memdump 的"include
   同一份头"纪律）。
4. 实验线程自旋 vs 阻塞：自旋保时序、烧一个核；阻塞省 CPU、但 ISR 要
   调调度器，违背"ISR 只记账"。本文倾向前者，并把偏差写进报告。
5. 接收端：扩 `spdb_memdump_server`，还是新写一个最小 `txlab_rx`？
   本文倾向前者只当"A F_PACKET 收帧器"复用，逻辑另起。
6. `txlab` 是否需要在 `offline` 后保留事件环供事后读？本文认为不需要：
   `dump` 在 `offline` 前读完即可，环随 `offline` 释放。

---

## 15. 参考（机制正本）

Linux `drivers/net/ethernet/realtek/r8169_main.c`：

| 主题 | 行 |
|---|---|
| `struct TxDesc`（opts1/opts2/addr，16 B） | `:650` |
| `DescOwn/RingEnd/FirstFrag/LastFrag` | `:582-586` |
| `TxPoll = 0x38`、`NPQ = 0x40` | `:269`、`:486` |
| 门铃写 `TxPoll=NPQ` | `:4551` |
| 读回 `TxPoll & NPQ`（门铃是否待处理） | `:2713` |
| `TxDescStartAddrLow/High` 与写序 | `:262-263`、`:2805` |
| `dma_alloc_coherent` 分配环 | `:5094` |
| `RingEnd` 只置 255 号 | `:4351` |
| `dma_wmb` → `DescOwn` → `smp_wmb` → `cur_tx` | `:4606-4614` |
| 完成扫描：遇 `DescOwn` 停 | `:4709-4723` |
| 8168 "too close" 补敲门铃 | `:4744` |
| `IntrStatus` 的 `TxOK/TxErr/TxDescUnavail` | `:462-467` |
| `rtl8169_poll`：NAPI 里跑 `rtl_tx` | `:4921` |
| `MaxTxPacketSize` / `EarlySize` | `:320-325`、`:4076` |

本项目：

| 主题 | 位置 |
|---|---|
| `boot_cfg` schema / `ymir_mode_t` | `src/include/boot/boot_cfg.h:52`、`:110` |
| `ymir.mode` 解析 | `src/utils/boot_cfg_core.cpp:53` |
| `ymir` 世界分支 | `src/arch/x86_64/boot/kthread_ymir.cpp:85/108` |
| `online_opts` / `online` | `src/include/.../kernel/r8169_kernel_online.h:61/92` |
| `tx_submit_one` / `tx_submit_many` / `tx_reap_isr` | `src/arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_tx.cpp` |
| `tx_stats`（sub/dbell/rekick） | `src/include/.../kernel/r8169_kernel_tx.h` |
| dump 引擎（work 模式的消费者） | `src/utils/spdb_memdump.cpp`、`src/include/.../kernel/r8169_kernel_dump.h` |

---

*本文件是设计模型，未编译、未上机；所有判据待设计方审定后，按 §12 拆 commit 落地。*
