# r8169 中断面研究草案（8168H / VER_46，面向 kernel.elf 线程上下文）

> 状态：**draft**（研究记录，不是契约；设计方拍板前随时可改）
> 建立：2026-11-08
> 目的：把 RTL8168H 的**中断事件全集**、每个事件的产生条件、Linux 7.2.10 的处置
> 方式、以及"搬到 kernel.elf 线程上下文"时暴露的边界，一次性摊开。
> 范围内：只回答"有哪些中断、各自什么语义、Linux 怎么用"。
> 范围外：本文件**不**定驱动架构、不定向量分配、不定锁序——这些等设计方拍板。
>
> 来源：Linux 7.2.10 `drivers/net/ethernet/realtek/r8169_main.c` / `r8169.h`
> （下文行号均指该版本）；本仓既有契约
> `src/include/init/core_hardwares/r8169/r8169_defs.h` / `r8169_regs.h`。
> 仓库分工（CONSTITUTION §7.8）：本文件只写机制；真机寄存器/IRQ 读数属于
> `real_mechain_test`，本文件不抄具体机器值。

---

## 0. 一句话

8168H 的中断面只有 **一对 16 位寄存器**（`IntrStatus 0x3e` 读 / `IntrMask 0x3c` 写）
＋ **11 个事件位**，全部是**电平无关的粘滞位 + 写 1 清零（W1C）**；
真正给驱动用的只有 5 个（`RxOK / RxErr / TxOK / TxErr / LinkChg`），
Linux 就只开这 5 个。事件密度由 `IntrMitigate(0xe2)`、`RxConfig.RX128_INT_EN`、
`CPlusCmd[1:0]` 三个旋钮决定，Linux 在 8168 上把 `IntrMitigate` 显式写成 0
（= 不合并，逐包中断）。

---

## 1. 中断面本体：两个寄存器

| 寄存器 | 偏移 | 宽度 | 语义 |
|---|---|---|---|
| `IntrMask` | `0x003c` | 16 位 | 1 = 该事件允许中断。复位后为 0（全屏蔽）。整写，无位带 |
| `IntrStatus` | `0x003e` | 16 位 | 事件挂起位。**读不清**；写 1 清该位（W1C），写 0 无动作 |

接线层面的三条硬事实（已对过 Linux 与我们的 `r8169_regs.h`）：

1. **读 `IntrStatus` 无副作用**。所以"轮询里读状态"和"中断里读状态"可以共存，
   init.elf 现有的只读探针（`r8169_probe.cpp`）不改变事件状态。
2. **清位只能逐位写 1**。写 `0xFFFF` 是"清全部已置位的事件"，不是"写全 1 进状态"。
   现有 `r8169_controller.cpp` 在 `tx_start` ⑨ 的 `w16(IntrStatus, 0xFFFF)`
   就是这么用的，但它会**连带吞掉**同一时刻挂起的 `LinkChg` 等——W-S2 仍未量。
3. **8125 家族是另一套偏移**（`IntrMask_8125=0x38` / `IntrStatus_8125=0x3c`，
   32 位）。`XID 0x541 → RTL_GIGA_MAC_VER_46`，**永远不走 8125 分支**
   （`r8169_main.c:1640-1666` 的 `rtl_is_8125()` 全是否），本文件后续不再提。

---

## 2. 11 个事件位全集

位定义：`r8169_main.c:459-469`（`enum rtl_register_content`），
本仓 `r8169_defs.h:41-51` 已逐条移植并 `static_assert` 对齐。

| 位 | 名称 | 触发条件（硬件侧） | Linux VER_46 开中断？ | Linux 怎么处置 |
|---|---|---|---|---|
| 0 | `RxOK` | 一帧（或 RX128 阈值）已 DMA 进 RX 环 | ✅ | 关中断 → NAPI → `rtl_rx()` 扫描述符 |
| 1 | `RxErr` | 收帧出错（CRC/runt/片段，对应描述符 `RxRES/RxCRC/RxRUNT/RxRWT`） | ✅ | ISR 不单独处理；`rtl_rx` 按描述符状态计错并丢弃 |
| 2 | `TxOK` | 一帧发送完成（描述符写回、OWN 清） | ✅ | 关中断 → NAPI → `rtl_tx()` 回收 skb/描述符 |
| 3 | `TxErr` | 发送错误（如过量冲突/欠载，具体子因看描述符） | ✅ | ISR 不单独处理；`rtl_tx` 只看 OWN，错误由上层统计 |
| 4 | `RxOverflow` | RX FIFO 溢出（有包被丢） | ❌ | 不在 `irq_mask` 里；Linux 从不因它进 ISR |
| 5 | `LinkChg` | PHY 链路状态变化（up/down、速率/双工） | ✅ | `phy_mac_interrupt()` 交给 phylib，重读 PHY |
| 6 | `RxFIFOOver` | RX FIFO 溢出（老芯片语义） | ❌（仅 `<= VER_06` 才开） | 与 `SYSErr` 一起只给 8169/8101 时代用 |
| 7 | `TxDescUnavail` | 门铃敲了但硬件无 OWN=1 的描述符可发 | ❌ | 不在 `irq_mask`；只在诊断/文本里被提及 |
| 8 | `SWInt` | 软件中断：写 `TxPoll.FSWInt(bit0)=1` 触发 | ❌ | Linux 不用 |
| 9 | `PCSTimeout` | "PCS timeout"（PHY 侧状态机超时；权威语义未在 Linux 中出现） | ❌ | 驱动里**没有任何引用**，语义待查 |
| 10 | `SYSErr` | 系统错误（PCI 总线错误一类） | ❌（仅 `<= VER_06` 才开） | 老芯片走 `rtl8169_pcierr_interrupt()`；8168H **明确忽略**（见下） |

### 2.1 Linux 的 `irq_mask` 就一行

```c
/* r8169_main.c:5321 */
tp->irq_mask = RxOK | RxErr | TxOK | TxErr | LinkChg;
if (tp->mac_version <= RTL_GIGA_MAC_VER_06)
        tp->irq_mask |= SYSErr | RxFIFOOver;
```

对 8168H：**`0x0027`**。这五个之外的事件，Linux 一律不开——
不是"没实现"，是**有意不接**：`RxOverflow` 靠描述符/统计发现，
`TxDescUnavail` 是发送侧水位问题（驱动自己限流），`SWInt` 用不上。

### 2.2 `SYSErr` 的 8168 特例（值得记住的坑）

```c
/* r8169_main.c:4865：At least RTL8168fp may unexpectedly set the SYSErr bit */
if (unlikely(status & SYSErr && tp->mac_version <= RTL_GIGA_MAC_VER_06)) { ... }
```

8168 家族会**无故置 `SYSErr`**，所以 Linux 的判据里带版本门。
如果我们将来"看到状态位就报错"，会在这颗芯片上误报。第一阶段不开它。

### 2.3 `TxDescUnavail` 与 init.elf 的旧账

`r8169_controller.h` 已记录：空环置 `CmdTxEnb` 会置 `TxDescUnavail`，
所以 `tx_start` 要清一次；`IntrStatus.TxDescUnavail=1 + OWN 不清` 是
"引擎未武装/门铃被忽略"的指纹。它**不是完成信号**，接成中断只会得到风暴。
→ 建议：永不开它的中断位，只作为状态位读。

---

## 3. 事件密度：三个"合并"旋钮

中断不是每包必来；8168H 上有三层节流，Linux 各有取舍：

### 3.1 `IntrMitigate (0xe2)` —— 时间/帧数合并

16 位，四个 4 位字段（`r8169_defs.h:283-288`）：

| 字段 | 位 | 含义 |
|---|---|---|
| `TX_USECS` | `[15:12]` | TX 中断延迟，单位 = 时间基 × N |
| `TX_FRAMES` | `[11:8]` | TX 累积帧数 / 4 |
| `RX_USECS` | `[7:4]` | RX 中断延迟 |
| `RX_FRAMES` | `[3:0]` | RX 累积帧数 / 4 |

时间基由 `CPlusCmd[1:0]`（`INTT_MASK`）选，8168 家族 @1Gbps 为
**5 µs / 40 µs / 80 µs / 160 µs**（`r8169_main.c:2016-2048` 的注释表）。
Linux 在 `rtl_hw_start_8168()` 里**显式写 0**（`r8169_main.c:4083`）：

```c
/* disable interrupt coalescing */
RTL_W16(tp, IntrMitigate, 0x0000);
```

即：**VER_46 默认逐包中断、零延迟**。ethtool 可改，但不是默认路径。
我们现有 init 代码从未写过 `0xe2`（复位后硬件值未知），第一阶段若要
"可预期的节拍"，应照 Linux 写 0，而不是赌复位值。

### 3.2 `RxConfig.RX128_INT_EN (bit15)` —— 收包阈值中断

```c
/* r8169_main.c:2594 rtl_init_rxcfg()，VER_40..52 分支 */
RTL_W32(tp, RxConfig, RX128_INT_EN | RX_MULTI_EN | RX_DMA_BURST | RX_EARLY_OFF);
```

意思是"RX FIFO 每攒到 128 B 就可以先报一次 `RxOK`"，不必等整包。
**我们 `r8169_rx.cpp:203` 已经照这个值写了**，所以一旦开 `RxOK` 中断，
就会看到"一帧可能对应多次中断"（长帧的前半段），这是设计使然，不是重复包。
`rtl_rx()` 的判据永远是描述符 OWN/长度，不看中断次数。

### 3.3 `CPlusCmd.PktCntrDisable (bit7)` —— 与合并联动的计数器

`rtl_set_coalesce()` 里（`r8169_main.c:2200` 附近）：开了帧数合并就清
`PktCntrDisable`，全关就置它。属于"合并"的一部分，第一阶段不动 `CPlusCmd`。

> 结论：**Linux 的默认模型 = 逐包中断 + 无合并**。这对我们最省事：
> 中断频率 ≈ 包率，不会出现"一个中断里堆 20 个包"的预算问题
> （但仍然要按"中断可能对应多个描述符"来写，因为 128B 阈值与乱序完成都存在）。

---

## 4. 投递层：INTx / MSI / MSI-X

### 4.1 一个必须记住的陷阱：`Config2.bit5` 在 8168 上不是 MSI 使能

```c
/* r8169_main.c:519 */
MSIEnable = (1 << 5),   /* 8169 only. Reserved in the 8168. */
```

`r8169_defs.h:114-117` 已经写了同一件事：8168c 起同一位叫 `PME_SIGNAL`。
**在 8168H 上为了开 MSI 去写 `Config2 bit5` 是错的**——那是电源管理信号位。
8168H 的 MSI 使能只走标准 PCIe MSI capability（配置空间 `CAP_ID 0x05`）。

### 4.2 Linux 怎么选向量

```c
/* r8169_main.c:5329 rtl_alloc_irq() */
case RTL_GIGA_MAC_VER_02 ... VER_06:  /* 关 Config2.MSIEnable，强制 INTx */
case VER_07 ... VER_17:               flags = PCI_IRQ_INTX;
default:                              flags = PCI_IRQ_ALL_TYPES;  /* ← VER_46 */
return pci_alloc_irq_vectors(pdev, 1, 1, flags);
```

`PCI_IRQ_ALL_TYPES` 的优先级是 **MSI-X → MSI → INTx**，但**只要 1 个向量**。
也就是说：这颗芯片对驱动而言**没有多队列/每队列向量**的概念，
不管底层是 MSI 还是 MSI-X，都只有一条中断线。

`request_irq` 的 flags（`r8169_main.c:5110`）：

```c
irqflags = pci_dev_msi_enabled(pdev) ? IRQF_NO_THREAD : IRQF_SHARED;
```

- MSI/MSI-X → **独占**，硬中断上下文，不线程化；
- INTx（legacy PCIe 兼容中断）→ **共享**，ISR 必须能回答"是不是我"。

### 4.3 我们当前的缺口（kernel.elf 侧）

| 能力 | 现状 | 位置 |
|---|---|---|
| 向量分配/释放（每 CPU） | ✅ 有 `vec_demux::alloc_vec/free_vec` + `interrupt_token_t.func` | `src/include/arch/x86_64/Interrupt_system/` |
| MSI-X 编程 | ✅ NVMe 已跑通（表/PBA/使能） | `src/arch/x86_64/core_hardwares/NVMe/NVMe_init_and_shutdown.cpp:642+` |
| **MSI（非 X）编程** | ❌ 只有 kshell 的**只读**打印，没有 enable/写 address/data 的路径 | `PCIe/pcie_kshell_commands.cpp:748` 仅打印 |
| INTx 共享中断 | ❌ 无"共享线分发"设施（现在也没有别的 INTx 设备） | — |
| 设备中断 → 线程唤醒 | ✅ 有先例：NVMe「先发布、后唤醒」两段式 + `wait_queue` | `NVMe_interrupts.cpp` 注释段 |

**因此第一条落地决策不是 r8169 的，而是"复用哪条投递路径"**：
真机已确认该设备**同时具备 MSI 与 MSI-X**（MSI-X 4 向量，表在独立 BAR；
详见 §9.1 与 test 仓报告）。选 MSI-X 可复用 NVMe 的现成代码，代价是
多映射一个 BAR；选 MSI 则要新写非 X 的使能路径。INTx 实际被 `DisINTx`
关闭，不作为候选。

---

## 5. Linux 的 ISR 骨架（可直接对照移植的部分）

```c
/* r8169_main.c:4857 */
static irqreturn_t rtl8169_interrupt(int irq, void *dev_instance)
{
        u32 status = rtl_get_events(tp);                  /* 读 IntrStatus(16b) */

        if ((status & 0xffff) == 0xffff || !(status & tp->irq_mask))
                return IRQ_NONE;                          /* ① 共享线判据 */

        if (status & SYSErr && mac_version <= VER_06) {   /* ② 老芯片专属 */
                rtl8169_pcierr_interrupt(dev);
                goto out;
        }

        if (status & LinkChg)                             /* ③ 链路事件先处理 */
                phy_mac_interrupt(tp->phydev);

        rtl_irq_disable(tp);                              /* ④ 关中断（写 IntrMask=0） */
        napi_schedule(&tp->napi);                         /* ⑤ 唤醒下半部 */
out:
        rtl_ack_events(tp, status);                       /* ⑥ 按位 W1C */
        return IRQ_HANDLED;
}
```

`rtl8169_poll()`（`:4915`）的顺序是 **先 `rtl_tx` 后 `rtl_rx`**，
预算用完就让 NAPI 继续轮询；`work_done < budget` 才 `rtl_irq_enable()`
（把整个 `irq_mask` 写回 `IntrMask`）。这套"关中断→处理→重开"的本质是
**用中断做门铃、用轮询做清空**，避免"每包一次硬中断、每包一次线程唤醒"。

三个可照抄的细节：

1. **先读状态、再判 mask**。`status & irq_mask == 0` 时直接 `IRQ_NONE`，
   共享线上不抢别人的中断。
2. **`status == 0xffff` 视为无效**（设备掉线/PCIe 错误时读回全 1）。
3. **ack 放在最后**。处理期间新到的事件不会被提前清掉；清早了就丢事件。
   代价是"处理期间置起的事件"要靠随后的描述符扫描兜住——NAPI 模型下成立。

---

## 6. 对"kernel.elf 线程上下文"的直接含义

这一节只列**由中断面本身逼出来的约束**，不选方案。

1. **硬中断里不能做完整收发**。Linux 自己都不敢：ISR 只读状态、关掩码、
   唤醒下半部。我们如果在 ISR 里做 `rtl_rx()` 全环扫描 + 唤线程，
   会把"中断延迟"变成"整环处理时间"，且持锁时间不可控。
2. **`RxOK` 与 `TxOK` 共用一个向量**（只有 1 条线）。所以 ISR 必须
   **一次读状态、按位分发**，不能假设"这次中断只可能是 RX"。
3. **W1C 是唯一的完成信号确认**。`IntrStatus` 在处理器里读到什么就 ack 什么；
   若线程侧还想知道"期间又来没来"，只能重读（读无副作用），
   或让 ISR 每次重读直到 `status & mask == 0`（Linux 不这么做，交给 NAPI）。
4. **中断上下文不能睡眠/分配**（CONSTITUTION §3.3：IF=0 不睡眠、不等待）。
   因此"中断里取新 RX 缓冲"这条路线在锁序上最危险：`kpoolmemmgr` 的锁
   若与设备锁有交叉，就是一个停摆点。NVMe 的"先发布、后唤醒"是现成范式：
   **ISR 只搬完成队列 → 翻谓词；线程做缓冲回收/再填充**。
5. **共享中断的判据要可证伪**：`status==0xffff` 与 `(status & mask)==0`
   两个早退分支必须在日志里可区分（否则"中断丢了"和"不是我的中断"分不清）。
6. **风暴防线**：`TxDescUnavail`/`RxOverflow` 不开；`RxOK` 连发时
   要有"本轮预算"（照 NAPI），不能"来一次中断清到空"。
7. **锁序需先落档**：TX 环生产者（线程）与消费者（ISR/线程）跨上下文，
   按 §3.3 必须先在 `Docs/LockDiscipline.md` 补 r8169 的锁序，再写代码。
   现有 init 代码是单线程无锁，搬到 kernel 后**不能沿用"无锁"假设**。

---

## 7. 现有代码存量（避免把"已做过"重复做）

### 7.1 init.elf（轮询世界，已跑通）

| 项 | 现状 | 位置 |
|---|---|---|
| `IntrMask` | **始终为 0**，从不使能 | `r8169_controller.cpp:269` |
| `IntrStatus` 用法 | 仅作事件标志：`TxOK` 完成判据、`TxDescUnavail` 失败指纹、`LinkChg` 异常指纹 | `r8169_controller.cpp:323-391` |
| 清位 | `tx_start` 全清 `0xFFFF`；每帧精确清 `TxOK` | `:276` / `:327` |
| `RxConfig` | 已按 Linux `VER_40..52` 写 `RX128_INT_EN\|RX_MULTI_EN\|RX_DMA_BURST\|RX_EARLY_OFF` | `r8169_rx.cpp:199-204` |
| `IntrMitigate` | 未写（复位值未知） | — |
| `CPlusCmd` | 未按 `cp_cmd` 重设 | 台账 Q3 3.9 |
| TX 完成时延 | 引擎武装后 `TxOK` 与 OWN 清同圈出现（上界≈一个轮询周期） | 台账 W-C1 |

### 7.2 仍未刻画的行为（来自 `behavior_blanks_draft.md` W-S1/W-S2）

- 每个状态位"粘滞/自清/写 1 无效果"的**逐位实测**没有做；
- `0xFFFF` 全清是否吞掉 `LinkChg` 等事件没有量。
- 这两条**在开中断之前必须先有答案**：中断路径依赖"位是否粘住"和
  "清位会不会误伤"。尤其 `LinkChg`：开中断前若它是挂起状态，
  第一使能就会立刻来一次中断（这其实是一个**免费的自检手段**）。

---

## 8. 待设计方拍板（本轮不预设结论）

按"先投递、后事件、再并发"的顺序：

1. **投递方式**：MSI-X（4 向量里只用 1 个，复用 NVMe 的 MSI-X 路径，
   代价是多映射一个 BAR）还是 MSI（单向量，但 kernel 目前没有非 X 的
   使能代码）？→ 真机能力已取证（§9），二者皆可用；INTx 不再考虑。
2. **下半部模型**：照 Linux「ISR 关掩码 + 唤醒轮询」；还是「ISR 只翻标志，
   线程轮询」；还是「ISR 直接处理 + 预算」？三者的延迟/锁面不同。
3. **第一阶段开哪几位**：建议顺序 `SWInt`（无线上流量，纯自检投递）
   → `LinkChg`（已有挂起位，天然自检）→ `TxOK` → `RxOK`，
   但这是**建议**，需要设计方确认是否接受这条验证链。
4. **合并策略**：第一阶段是否照 Linux 写 `IntrMitigate=0`？
   还是先读复位值、测一轮再定？
5. **错误位策略**：`RxErr/TxErr` 开不开？开了之后是"计数继续"还是
   "计数 + 掩码锁存等线程处理"？
6. **共享线判据**：若最终走 INTx，`IRQ_NONE` 的判定与日志口径谁来定？
7. **与既有 init 路径的关系**：kernel.elf 的 r8169 是**重写**（kernel 世界
   的 DMA/锁/线程），还是把 init 的 `r8169_rx/tx` 抬过来改？抬过来的话，
   init 的"零锁、单线程、同步轮询"假设必须逐条显式作废。

---

## 9. 待办取证（真机）

| # | 取证项 | 方法 | 用途 | 状态 |
|---|---|---|---|---|
| 1 | 中断能力：MSI / MSI-X / INTx | `lspci -vv -s 03:00.0`；`ls /sys/bus/pci/devices/0000:03:00.0/msi_irqs/` | 定投递方式 | ✅ 2026-11-08 |
| 2 | 当前 Linux 实际向量号与类型 | `cat .../irq`、`/proc/interrupts` | 对照 | ✅ 2026-11-08 |
| 3 | `IntrStatus` 逐位行为（W-S1） | init 世界逐位实验 | 开中断前的前置 | 未做 |
| 4 | `IntrMitigate` 复位值与写 0 后行为 | init 世界只读/写实验 | 定合并策略 | 未做 |
| 5 | `SWInt` 是否真能触发（写 `TxPoll.FSWInt`） | init 或 kernel 自检 | 投递链自检 | 未做 |

### 9.1 第 1、2 项取证结果（机制层回填，读数见 test 仓）

真机报告：`real_mechain_test/docs/r8169_irq_surface_lpvice.md`（2026-11-08）。
只回填与机器无关的机制结论：

1. **同一颗设备同时具备 MSI 与 MSI-X**；MSI-X 是 **4 向量**，
   向量表与 PBA 落在**另一个内存 BAR**（不是寄存器窗口），
   因此走 MSI-X 必须额外映射一个 BAR。
2. **Linux 实际选 MSI-X，且只申请 1 个向量**（`PCI_IRQ_ALL_TYPES` + 1），
   所以"多向量/每队列中断"在这颗芯片上不存在于默认驱动模型；
   我们若要沿用 kernel 现有 MSI-X 代码路径，也是"4 个表项里只用 1 个"。
3. **INTx 不是实际选项**：设备 `Command.DisINTx=1`，legacy pin 被关，
   共享线判据没有必要引入。
4. 运行时 `IntrMask=0x002f`、`IntrMitigate=0x0000`、合并参数
   `frames=1/usecs=0`，与 §2.1/§3.1 的源码推导一致；
   负载实测约**每包 2 次中断**（RxOK + TxOK 各一次），
   证实"逐包、单向量、按位分发"是我们必须面对的模型。
5. 该机在 Linux 下启用了 IOMMU 中断重映射（MSI-X data 承载 IRTE handle），
   其表项数值**不能**与"无 VT-d 的内核"直接对照；我们自己写表时用裸
   APIC address/data，不读它的表。

> 结论对设计决策的影响：§8 第 1 问从"MSI / MSI-X / INTx 三选一"
> 收敛为"MSI-X（复用 NVMe 路径 + 多映射一个 BAR）还是 MSI（新写非 X
> 使能代码）"；两者都不需要共享中断设施。

---

## 10. 行号索引（Linux 7.2.10）

| 内容 | 行 |
|---|---|
| 寄存器偏移 `IntrMask/IntrStatus` | `r8169_main.c:270-271` |
| 事件位定义 | `r8169_main.c:459-469` |
| `Config2.MSIEnable` 仅 8169 | `r8169_main.c:519` |
| `rtl_get_events/ack_events/irq_disable/enable` | `r8169_main.c:1640-1666` |
| `rtl8169_irq_mask_and_ack` | `r8169_main.c:1668-1672` |
| `IntrMitigate` 合并单位与 `CPlusCmd[1:0]` 表 | `r8169_main.c:2016-2048` |
| `rtl_init_rxcfg`（`RX128_INT_EN` 分支） | `r8169_main.c:2594-2621` |
| `rtl_hw_start_8168` 写 `IntrMitigate=0` | `r8169_main.c:4073-4085` |
| `rtl_hw_start` 末尾 `CmdTxEnb\|CmdRxEnb` → `rtl_irq_enable` | `r8169_main.c:4104-4136` |
| `rtl_tx`（含 8168 门铃丢失补敲） | `r8169_main.c:4709-4760` |
| `rtl8169_interrupt` | `r8169_main.c:4857-4885` |
| `rtl8169_poll`（先 TX 后 RX） | `r8169_main.c:4915-4928` |
| `request_irq` flags（MSI=独占 / INTx=共享） | `r8169_main.c:5110-5111` |
| `rtl_set_irq_mask` | `r8169_main.c:5321-5327` |
| `rtl_alloc_irq`（1 向量，ALL_TYPES） | `r8169_main.c:5329-5347` |
