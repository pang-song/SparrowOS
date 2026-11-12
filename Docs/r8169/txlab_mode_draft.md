# r8169 TX 实验模式（txlab）设计草案

> 状态：**draft**（设计模型，不是契约；设计方拍板前不动代码）
> 日期：2026-11-11（2026-11-12 剪枝：删论证，只留操作指令与机制事实）
> 2026-11-12 修订：补敲踢不踢升为正交轴 `RK`（消解原 D 档）、长度档改 5 点、
> stall 只定格不自救（§7 / §8 / §11）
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

目的：把 **门铃频率 / 门铃相位 / 在飞深度 / 帧尺寸 / 是否补敲** 五个变量拆开，
得到一张能落到机制上的判定矩阵（§8 / §9）。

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
  - 5 个长度档（§8.1）共用同一套槽位映射，档间只改描述符 `len` 与 payload 头的
    `len` 字段：60 / 1514 / 4010 用第一页，5120 / 9002 用到第二、三页；
  - 每槽 12 KiB 是上限（9002 线上 = 14 + 8960 + FCS 余量），不按档缩水；
  - 60 B 是最小档：低于 60 会被 MAC 补零到 60，接收端 `len` 与声明不符。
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
[20..23] flags（bit0=单帧门铃 bit1=批量门铃 bit2=延迟 d µs 档 **bit3=RK 轴取值(1=on)**）
[24..27] 头部 FNV-1a 校验（覆盖 [0..23]）
[28..]   确定性模式：byte[i] = (slot * 31 + i * 7) & 0xFF
```

- 头部校验紧跟 id 之后：FCS 通过的帧，id 必完整；模式区用于发现"FCS 过了但
  内容不对"的帧；
- **bit3 是 run 级开关，不是"本帧被补敲过"**：某帧是否真的被补敲，记在
  completion 环的 `isr_flags`（§6.2），payload 里写不下也写不准（提交时刻还不知道）；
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

`doorbell_kind`：0=未敲（延迟档尚未到点）、1=单帧、2=批量、3=ISR 补敲
（3 只在 `RK=on` 时出现，§7）。

### 6.2 completion 环（ISR 写，单写者）

32 B/条：

```
u64 id;                  // 8
u16 slot;                // 2
u16 isr_flags;           // 2   bit0=本次 ISR 补敲了(RK=on 且谓词成立)
                         //     bit1=谓词成立但未敲(RK=off，仅计数)
                         //     bit2=本次 ISR 是空扫(status 置位但环里无可收)
u32 intr_status;         // 4   本次 ISR 读到的 IntrStatus
u64 complete_tsc;        // 8
u16 in_flight_before;    // 2   **扫之前**的在飞数
u16 rsv;                 // 2
u32 opts1_snapshot;      // 4
```

- `intr_status` 是本次 ISR 读到的 `IntrStatus`（Linux `:462-467`：
  `TxOK 0x0004` / `TxErr 0x0008` / `TxDescUnavail 0x0080`），必填；
  TX 描述符没有错误状态位，`DescOwn=0` 仅代表 MAC 用完该描述符，帧质量由
  `intr_status` 判；
- `in_flight_before` 必须是**扫之前**的快照：扫完之后必然为 0，写它没有信息量，
  而"扫之前还有多少在途"正是 RK 谓词的自变量；
- `isr_flags.bit1` 让 **RK=off 档不是"缺数据"，而是"该补没补的次数"**：谓词照算、
  只累加不敲（无 MMIO），自然触发率照样拿到；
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

txlab 的 ISR（同一向量，不同实现）。**RK 轴只影响最后一步**，前四步两档逐位相同：

```
读 IntrStatus → W1C ack 全部已置位的中断
若 (TxOK | TxErr | TxDescUnavail)：
    从 dirty 扫到 cur，遇到 DescOwn=1 停
    每收一条：追加 completion 记录（§6.2）
写计数器
（RK=on）若「本轮回收到了东西」且「扫后 cur != dirty」→ 敲一脚 TxPoll=NPQ
```

- **RK=off 是 txlab 的默认值**。这不是"少做一件事"，而是"不擦掉被测对象"：
  ISR 补敲会把"门铃丢了"变成"晚了一点"，stuck `OWN=1` 这个物证就消失了；
- RK=off 时**谓词照算**，只把结果写进 `isr_flags.bit1`（§6.2），不发生 MMIO。
  所以 off 档给出的是自然触发率，不是空白；
- RK=on 的判据与 work 路径逐字一致（`reaped && cur != dirty`，
  `r8169_kernel_tx.cpp:425-432`，源自 Linux `:4744`），目的是让 txlab 能复现
  work 的行为，而不是发明第三种补敲；
- **txlab 不做提交侧/线程侧的任何补敲或自救**。实验线程自旋等完成，超时即
  "本轮定格结束"（§11），不许修复。带分诊的兜底补敲是 txblk 的职责
  （`txblk_mode_draft.md` §7.2），两档不共享实现（互引纪律 §1）；
- 实验线程用 `pause` 自旋等完成（§11），ISR 只写环和计数器，"提交→完成"
  测量里不含唤醒延迟；
- 报告口径：自旋线程的 CPU/缓存负载与 work 模式的阻塞等待不同，
  **txlab 的绝对时延只在 txlab 内部各档之间可比**（与 `dump mem` 读数不可比）。

---

## 8. 实验矩阵

两条正交轴 + 一条 run 级轴：

| 轴 | 取值 | 说明 |
|---|---|---|
| 门铃策略 `mode` | A / B / C / E | 见下表 |
| 补敲 `RK` | off / on | txlab 默认 **off**（§7）；on = 照 work 路径的 ISR 谓词补敲 |
| 帧长 `l2` | 60 / 1514 / 4010 / 5120 / 9002 | run 级变量，一轮一档（§8.1） |

| 档 | 描述符写 | 门铃 | 在飞深度 | 目的 |
|---|---|---|---|---|
| A | 逐条 | 每帧一次，等完成再下一帧 | 1 | 基线 |
| B | 逐条 | 每帧一次，不等 | 16 / 64 | 拆"门铃频率"与"重叠" |
| C | 批量 | 每批一次 | 16 / 64 | 现状 merge 的等价物 |
| **E** | **逐条，固定** | **写完延迟 d 再敲** | 1 | **直接探 "too close" 窗口** |
| ~~D~~ | ~~批量~~ | ~~每批一次 + ISR 补敲~~ | — | **已消解：D ≡ C × RK=on** |

- 原 D 档不是独立档位：它与 C 的唯一差别就是踢不踢，把它降成一个正交轴的
  一格，才能让"每帧一脚"的 B 档也吃到这个开关（§8.2）；
- E 档 `d` 取 `{0, 0.25, 1, 4, 16} × τ(len)`，用 τ 归一化后跨长度档才可比；
- 每档 10 万帧、重复 3 次、单轮 < 10 s。

### 8.1 长度档与 τ

历史 `dump mem` 只用 `{4010, 9002}` 两点，它们**跨在 `EarlySize 4992` 两侧**，
分不开"帧长本身"与"early-TX 门限"；且两档每字节门铃数差 2.25 倍，长度与
门铃频率在历史数据里是共线的（4K 档发 2.25 倍的帧数 = 2.25 倍的门铃）。

| 档 | L2 长度 | 用途 |
|---|---|---|
| S | 60 | 最极端短帧（τ ≈ 0.6 µs 级） |
| M | 1514 | 常规以太网参考点（对标 MTU 1500） |
| L4 | 4010 | 与历史 4K 档可比 |
| L5 | **5120** | **just above 4992 —— early-TX 门限的唯一判别点** |
| J | 9002 | 与历史 9K 档、上游基线可比 |

- `τ(len)` 定义：MAC 每描述符的服务时间，`τ ≈ (len + 前导/IFG/描述符开销) / 线速`；
  实测取 A 档 `complete_tsc − fill_tsc` 的中位数，**不许用标称线速算完就当真值**；
- **60 B 只复现量级，不复现实体**：历史里那个 27.8% 的丢失率是"60 B × 每帧一脚 ×
  孤立在 burst 间隙"的复合体，txlab 里没有 ack/probe，60 B 只是一个长度档。
  报告不得把 txlab 的 60 B 读数与 `dump mem` 的控制帧读数直接对账；
- 低于 60 B 会被 MAC 补零到 60，接收端 `len` 与声明不符 → **60 B 是下限**；
- 长度是 run 级变量，**一轮一档**。混跑虽然能靠 id 逐帧归因，但长度会退化成
  "轮内位置"，与 epoch / 环位置混淆。

### 8.2 RK 轴的结构性死区（排轮次之前先看这条）

RK 谓词是「**这一轮回收到了东西**，且扫后环里**仍有 `OWN=1` 在途**」：

| 档 | RK 有无判别力 | 机理 |
|---|---|---|
| A / E（depth=1） | **零** | 收完这帧 `cur == dirty`，谓词恒假；RK=on 与 off 逐位相同 |
| B（每帧一脚，depth ≥ 2） | 有，且**队尾可自愈** | 队尾那脚丢了，前序帧的 TxOK 仍会进 ISR，`cur != dirty` 成立 → 补敲捞回来 |
| C（整批一脚） | 有，且**队尾不可救** | 那一脚就是全部；丢了之后没有任何完成事件 → ISR 永不进 → 补敲永不发生 |

由此得到一条可证伪预测（落到 §9）：**若卡死源于"丢门铃"，它在 C 档必定复现，
在 B 档应只剩"偶发晚到"；若 B 档也稳定卡死，则丢门铃不是（唯一）机制。**

推论：A / E 档跑 RK=on 是纯浪费，一次都不排。

### 8.3 排轮次（不做全因子）

```
阶段 1（筛选，depth=16，RK=off）  mode A × {60,1514,4010,5120,9002}      5 轮
      → 每轮产出：丢失率 / stall 定格（§11.1）/ τ 实测 / 对端 crc
阶段 2（RK 的贡献）  只取阶段 1 里出现 stall 或丢失的那 1~2 个长度
      mode B × RK{off,on}、mode C × RK{off,on}                          4 轮
阶段 3（窗口）  E 档 d/τ 扫描（最敏感长度 + 9002 作对照）
```


---

## 9. 判定表

| 观察 | 结论 |
|---|---|
| 坏 FCS 随 d 单调下降 | 门铃相位问题（"too close" 窗口），补敲应保留 |
| 坏 FCS 随在飞深度上升、与 d 无关 | 描述符预取 / 环压力 |
| **stall 只在 C 档出现、B 档没有（§8.2）** | **队尾丢门铃**；ISR 补敲对队尾无效，需提交侧兜底（txblk §7），不是 rekick 能修的 |
| **stall 在 B 档也稳定出现** | 丢的不是队尾单脚；"丢门铃"不足以解释卡死，转 txblk 分诊 |
| **C 档 RK=on 干净、RK=off 坏** | merge 路径**依赖** ISR 补敲；二者不是双保险，是必要条件 |
| **C 档 RK=off 也干净** | work 模式的 rekick 是空转的 MMIO 写入（每脚都在窗口里加一次机会），值得单独评估去留 |
| 丢失率随 τ 单调（60 > 1514 > 4010 ≈ 5120 ≈ 9002） | 每描述符服务时间决定"两脚靠多近" → 门铃相位机制，**不是帧长本身** |
| 4010 干净、5120 坏（其余同档） | early-TX 门限（`MaxTxPacketSize`，Linux `:320-325`、`:4076`） |
| 只有 9002 档坏 | FIFO 阈值 / 巨帧路径 |
| 丢帧与门铃模式强相关、坏 FCS 不相关 | 门铃丢失 |
| 全档干净 | 问题不在 TX 单体，转查 RX/ACK 交互或协议层 |

---

## 10. 命令面

```text
r8169 online 3:00.0                      # 按 boot.cfg 选定模式
r8169 txlab run <dmac> <l2> <mode> <depth> [delay_us] [frames] [rk]
    mode  : a | b | c | e
    l2    : 60 | 1514 | 4010 | 5120 | 9002
    depth : 1 | 16 | 64
    rk    : off | on        # 缺省 off；a/e 档忽略（§8.2 死区）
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
               → 超时则走 §11.1 定格，然后写 summary
txlab dump    → 读环（任意时刻可用）
txlab stop    → 置停止位；线程看到后停在批边界，带超时收尸
offline       → 停 ISR → 等在飞归零 → 释放事件环/缓冲/环
```

- 实验线程自旋用 `pause`，每轮检查 `done_counter >= target`、停止位、超时；
- 停止位原子读；线程在批边界自行退出（同 `dump mem` 的 tid 退出纪律）；
- `offline` 释放事件环；`resources().live()` 归零作为收尾判据
  （现有 `online/offline` 已有这套自检）。

### 11.1 卡住时只许定格，不许自救

**txlab 无提交侧补敲、无线程侧自救、无 per-frame watchdog。** 这不是省事：
自救会把"门铃丢了"修成"晚了一点"，被测的 stuck `OWN=1` 就从记录里消失
（txblk 才是带分诊的兜底档，见其 §7.2）。

超时到了的动作是**只读定格**：

```
outcome         = complete | stall        # 进 summary 与横幅
last_progress_id= 最后一条完成的 id        # stall 时定位"从哪一帧开始静默"
stall_own[]     = 对 dirty..cur 逐槽的 {id, slot, age_us, opts1}
last_intr_status= 最后一次 ISR 读到的 IntrStatus
```

- `stall_own[]` 是本档最关键的物证：它把"卡死"变成"第 N 号之后的槽全部
  `OWN=1`"，这是丢门铃与丢中断的共有的现场，**分诊留给 txblk**；
- 定格之后本轮结束，**不得**在同一轮里补敲重试（那就成了自救）。

### 11.2 stall 后的环重编（同 boot 内跑下一轮的前置条件）

`stall` 结束的那一轮会留下永久 `OWN=1` 的槽。它们不退回来，在飞预算就少一块，
再跑一轮会把"上轮残留"算成"本轮初速慢"。所以：

- 上一轮 `outcome == stall` ⇒ 下一轮 `run` 之前必须先重编环：
  重写 `TxDescStartAddr(Low/High)` + 全槽 `opts1` 清 `DescOwn` + `cur = dirty = 0`
  + 事件环写游标归零；
- 重编只动环与游标，不重启设备、不改 PHY；失败就拒绝 `run` 并打印实际
  `dirty/cur/stuck`；
- `resources().live()` 的判据不变：重编不新增分配，`offline` 时该归零还是归零。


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

1. 键名与取值：`r8169.mode` u64 {0=work,1=txlab,2=txblk}，还是拆成两个 bool？
   （本文倾向单一 enum，与 `txblk_mode_draft.md` §3.1 共用同一行 schema。）
2. ~~v1 是否同时支持 9K 档~~ → **已定**：5 个长度档（§8.1），槽位固定 3 页，
   档间只改 `len`。
3. 以太网封装：复用 SpDB `0x88B5` + 新 `stream` 号，还是给 txlab 单独
   EtherType？本文倾向新 stream + 独立 ABI 头（沿用 memdump 的"include
   同一份头"纪律）。
4. ~~实验线程自旋 vs 阻塞~~ → **已定**：本档自旋；阻塞路径归 txblk
   （其 §1 已声明此项不再属于 txlab）。代价（烧一个核、绝对时延不可跨档比）
   写进报告口径。
5. 接收端：扩 `spdb_memdump_server`，还是新写一个最小 `txlab_rx`？
   本文倾向前者只当"AF_PACKET 收帧器"复用，逻辑另起。
6. ~~`txlab` 是否在 `offline` 后保留事件环~~ → **已定**：不保留；但
   `stall` 后同 boot 下一轮必须重编环（§11.2）。
7. completion 环字段重排（`slot` u32→u16、新增 `u16 isr_flags`、`in_flight`
   → `in_flight_before`）是否接受？本文倾向接受：总长不变（32 B/条），
   换来"RK=off 档也有自然触发率"与"扫前在飞数"两个自变量。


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
