# r8169 未明机制台账（调查队列，非契约）

> 状态：**draft**（不是 spec；随时可改、可删条目）
> 建立：2026-11-04，第二跳收尾时登记
> 用途：把「已经跑通但机制没查清」的点集中记下来，供后续专门会话逐个研究。
> 边界（§7.8）：这里只写**与具体机器无关**的机制与验证方法；真机读数、
> 实验报告、机器事实一律在 `real_mechain_test`（当前对应报告见
> `real_mechain_test/logs/20261104-145327_lpvice_run.md`）。

---

## 0. 当前基线（研究这些问题的前提）

第二跳（TX 路径）已通过，真机可复现：

```
r8169: tx_hello: verdict PASS (3/3 cycles, 30 frames sent, fw_ok=1,
                              live_dma=0 live_mmio=0)
```

每一轮的实际顺序：`phy_fw 播放 → PHY 软复位 → 自协商 → 等链路 → settle 5 s
→ 连发 10 帧（60 B, 间隔 300 ms）→ PHY 下电 → MAC 停/复位 → 释放 DMA`，
观察位（另一台 Linux 机）用 `AF_PACKET` 抓 `0x88B5` 能收到全部帧。

也就是说：**功能成立，下面这些是"为什么"没弄清。**

---

## Q1. `IntrStatus.TxOK` 为什么滞后约 100 ms？

**现象**
- 每帧从 `TxPoll = NPQ` 敲门铃到 `IntrStatus.TxOK` 置起，实测 **≈100 ms**；
- 帧**在此之前就已经上线**（观察位在更早的时间点收到）；
- 描述符 `DescOwn` 的清零在 CPU 视图里同样滞后（双视图诊断：用
  `platform::map_mmio` 重映射同一物理页，两个视图最终都显示 OWN 已清）。

**为什么重要**
- 现在只能用 300 ms 预算"兼容"它；如果它其实是配置缺失导致的（见 Q3 的
  未移植项），那每帧都在付 100 ms 的代价，RX/协议层会被拖累。

**候选机制（未验证，按可疑度排序）**
1. **FIFO 门限/暂停阈值未按厂商值配置**（ERI `0xc8/0xe8`、`0xcc/0xd0`
   未写）→ MAC 等到某个内部条件才排空 FIFO；
2. **EEE（节能以太网）**：Linux 对 `VER_46` 在 probe 阶段就关 EEE
   （`phy_disable_eee`），我们没关；LPI 唤醒时延是否达到 100 ms 量级待验；
3. **`CPlusCmd` / `MaxTxPacketSize` / `TxConfig` 的 IFG 与 burst 组合**
   导致 MAC 内部有个"发送窗口"节拍；
4. **是不是测量假象**：`now_us()`（HPET）在我们这种紧凑轮询下是否被
   `delay_us` 的粒度放大（PHY 里的 1000 ms 等待实测 ≈1071 ms，存在 ~7% 偏差，
   但不足以解释 100 ms）。

**整条 Q1 已被 W-C1 首轮真机结果改写（2026-11-04）**：引擎**真正武装**之后，
`TxOK` 与 `OWN` 清在同一圈轮询内出现（上界 = 一个轮询周期），四信号序列在
**2 圈**内跑完。"~100 ms" 不再复现 —— 它来自**引擎未被武装**的状态（首帧门铃
被忽略，旧的 tx_hello 靠 recovery stage 2 把它拽起来，代价记在了延迟上）。
由此 Q1 的候选 1/2/3（FIFO 门限 / EEE / IFG-burst）**失去观测对象**，不再优先；
新的开放项是 Q7（引擎武装条件）。读数见 `real_mechain_test` 的 tx_timeline 报告。

**候选 4 已按 W-T1 的首轮真机结果排除（2026-11-04）**：`clock_ruler` 用 TSC
同时量 `delay_us`，秒级档位的偏差在 **ppm 量级**——`delay_us` 的问题是
~10 µs 的粒度地板与每次 `now_us` 取值的 ~5 µs 常数开销，**不随 N 增长**。
所以"1000 ms 实测 1071 ms"那 7% 不能归给时钟；要么是那一段等待循环本身的
子步骤开销，要么另有机制。Q1 的候选缩小为 1/2/3（FIFO 门限、EEE、
IFG/burst 组合）。读数见 `real_mechain_test` 的 clock_ruler 报告。

**验证方法（可判定，按顺序做）**
1. `tx_start` 后读 `MCU(0xd3)`，每 1 ms 采一次，记录 `TX_EMPTY(bit5)` 从 0
   到 1 的时刻；同时记录 `TxConfig.TXCFG_EMPTY(bit11)`。两者与 TxOK 的
   先后关系能直接区分"FIFO 没排空"与"状态位滞后"。
2. 把 `eee` 关掉（Linux 在 probe 里怎么关就怎么关）再测 100 ms 是否消失。
3. 按 Q3 的清单补齐 ERI FIFO 门限后重测。
4. 保持链路 up、连续发 100 帧，统计每帧延迟分布：若始终 ~100 ms 是
   "固定节拍"，若随负载变化则更像 FIFO/水位。

**判定标准**：若补齐厂商初始化后延迟降到微秒级，说明是配置缺口（Q3 合并）；
若仍然是固定 ~100 ms，则属于该芯片在"无中断、纯轮询"模型下的固有行为，
需要重新评估完成判据（是否该改用描述符 write-back + `sfence` 之外的机制）。

---

## Q2. `mcu=0x12` / `TXCFG_EMPTY=0` 到底表示什么状态？

**现象**：帧在途时读 `MCU(0xd3)` 得到 `0x12`（`TX_EMPTY` 清、`RX_EMPTY` 置），
帧完成后是 `0x32`（两者都置）。曾在报告里误读为"FIFO 卡死"，实际是发送在途。

**待查**
- `MCU` 寄存器 `bit5/bit4` 的权威语义（Linux 只在 `rtl_enable_rxdvgate` 里
  等 `RXTX_EMPTY`，没有把它们当发送完成判据）；
- 是否存在比 `IntrStatus.TxOK` 更早、更可靠的"已出 FIFO"信号。

**验证**：见 Q1 的第 1 条（MCU 采样），同一实验即可回答。

**2026-11-04 结论**：`TX_EMPTY` 在"忙"之后回到 1 的时刻**晚于** `TxOK`
约一个轮询周期，`RX_EMPTY` 侧未被本实验触及。所以：
- 两位的语义是"FIFO/引擎侧空了"，**不是**更早的完成信号；
- 原来"在途时 0x12"的读法要修正：`0x12` 说明 `TX_EMPTY=0`（在发），
  `0x32` 说明发了且空了 —— 但不能反推"空了 = 完成得更早"。
结论：**仅供参考，不入完成判据**；完成仍用 `IntrStatus.TxOK`。

---

## Q3. 尚未移植的 Linux 初始化（"全量正式"缺口清单）

来源：Linux 7.2.10 `rtl_hw_start_8168h_1()` + `rtl8168h_2_hw_phy_config()`
（固件已移植，其余未做）。逐条标注"是否已知影响链路/TX"：

| # | Linux 项 | 位置 | 现状 | 已知影响 |
|---|---|---|---|---|
| 3.1 | `rtl_ephy_init`（6 条模拟 trim：`0x1e/0x1d/0x05/0x06/0x04/0x01`） | `main.c:3567` | **未移植** | 未知（无消融实验） |
| 3.2 | `rtl_set_fifo_size(0x08,0x10,0x02,0x06)` → ERI `0xc8=0x0008_0002`、`0xe8=0x0010_0006` | `main.c:3569` | **未移植** | 疑似与 Q1 相关（FIFO 门限） |
| 3.3 | `rtl8168g_set_pause_thresholds(0x38,0x48)` → ERI `0xcc/0xd0` | `main.c:3570` | 未移植 | 仅流控 |
| 3.4 | `rtl_eri_set_bits(0xdc, 0x001c)`、`rtl_reset_packet_filter` | `main.c:3574-3576` | 未移植 | RX 过滤 |
| 3.5 | `rtl_eri_write(0x5f0, 0x4f87)` | `main.c:3578` | 未移植 | 未知（无注释） |
| 3.6 | ERI `0xc0 = 0`、`0xb8 = 0` | `main.c:3582-3583` | 未移植 | 未知 |
| 3.7 | `rtl_disable_rxdvgate`（`MISC(0xf0) &= ~BIT(19)`） | `main.c:3580` | 未移植 | RX 数据通路必需 |
| 3.8 | MAC OCP 串：`0xe056/0xe052/0xe0d6/0xd420/0xe63e/0xc094/0xc09e` | `main.c:3603-3611` | 未移植 | 未知（厂商调优） |
| 3.9 | `CPlusCmd` 按 `tp->cp_cmd` 重设、`RxConfig`/`RxMaxSize`/`rtl_set_rx_mode` | `main.c:4104-4136` | 未移植 | RX 为主 |
| 3.10 | `MaxTxPacketSize` 之外的 `TxConfig` 位（`TXCFG_AUTO_FIFO` 已做） | `main.c:2788` | 已做 | — |

**验证顺序建议**：3.2 → 3.1 → 3.5/3.6 → 3.8。每加一条都跑一次
`tx_hello`（3 轮）+ 观察位抓包，并按 Q1 的方法记录 TxOK 延迟，用数据决定
哪些是"必须"，哪些是"锦上添花"。

---

## Q4. PHY 固件里的通道与分页语义（已实现，但细节仍有疑点）

**已知**
- 8168H 的 PHY 访问走 `GPHY_OCP(0xb8)`；MAC 侧走 `OCPDR(0xb0)`；
- 通道由 `PHY_MDIO_CHG` 显式给出（0 = GPHY，1 = MAC MCU）；
- 分页由"写 `0x1f`"建立，`0x1f` 的写被吸收成 page 状态。

**疑点**
- 真机上固件第一条 MAC 侧写是 `page=0xf80, reg=0x0`，而 Linux 侧的
  `rtl_ocp_reg_failure()` 只拒绝 `reg & 0xffff0001`；本驱动现在按
  `addr = (page<<4) + reg` 计算并成功。**这个换算对任意 page 是否都成立**
  需要对照 `r8168_mac_mcu_write` 的完整上下文确认（已按源码移植，但未做
  逐条 diff 复核）。
- 固件跑完 `done` ≠ 每条都真的生效：缺少回读校验（Linux 也不回读）。

---

## Q5. 复位语义的后续观察

已在 `r8169_controller.h` 头注释记录的真机结论：
- `ChipCmd.CmdReset` **不清环形基址**（必须自己写 TSAD）；
- MAC 跨复位幸存；
- 复位自清很快（≤ 数百 µs）。

**仍开放**：复位对 `MAR0`（组播过滤表）与 `Cfg9346` 的影响，实测是"无变化"，
但只在一台机器、一种固件状态下验证过；换机器/换 PXE 设置需要重测
（`r8169_reset_experiment` 就是为此准备的独立实验）。

---

## Q6. 观察位看到的 link flap

三轮实验各做一次 PHY 复位+下电，对端交换机因此看到 3 次 link down/up
（观察位 `dmesg` 可查）。这不是缺陷，是"生命周期幂等测试"的固有代价。

**待定**：真正的驱动生命周期里，`open/close` 会不会这么频繁地复位 PHY？
如果不会，那么三轮实验里的 settle 5 s 只是为了迁就"立刻复位又立刻发帧"的
人造时序；需要在第三跳（RX/常驻驱动）里重新定义生命周期契约。

### 2026-11-04 补充：settle 的真实边界已量到（W-W3）

`r8169_fwd_window` 在三轮开机 / 7 个链路周期里做了"链路一 up 就每 100 ms 发一档"
的实测（不做 settle、不补发，档位号写在 payload 里，对端 `spdb_rx.py` 收）：

- 对端转发就绪的落点**全部在本机 link up 之后 1 s 以内**（跨度 0～0.7 s，
  本机链路轮询 100 ms 一档 ⇒ 量化误差 ±100 ms）；
- 每轮丢的都只是**开头连续几档**，之后一帧不落、间隔稳定；
- 同轮 RMON 72/72 对平，对端 NIC 的 RX `dropped`/`errors` 不动
  ⇒ 帧死在链路就绪之前，不是"收下再丢"。

所以 5 s settle 是**约 7 倍余量**，不是"必须"。但落点本身是抖的（7 个样本里
1 个 0 ms、2 个 0.6～0.7 s 等），**不能缩到 0**。

**裁定（2026-11-04，设计方："我选 A 激进点 1.5s"）**：settle 5 s → **1.5 s**，
已落地在 `r8169_tx_hello.cpp` 的 `kLinkSettleMs`（commit `fdac8aa`）。

同时按设计方要求补了一条**启动延迟的原始读数**，供将来 kshell 的常驻 hello 帧
直接用（"未来 kshell 的相关初始化 hello 帧会考虑这个初始化时候的延迟"）：

```
r8169: tx_hello: cycle N: first frame at <X> ms after link up (settle <Y> ms of it)
```

**真机复核（2026-11-04 21:07，LpVice）**：3/3 轮 `sent 10/10`、`verdict PASS`，
对端 30/30 帧全收到（0 丢），`first frame at 1500 ms after link up`。
即：1.5 s 的余量在这台机器上够，且缩表本身没有引入丢帧。

余量与判据的分工写清楚，免得后来者以为 1.5 s 是"硬件要求"：
- 0.7 s 是**实测上界**（7 个样本）；
- 1.5 s 是**工程余量**（约 2×），留的余地是"分布可能比 7 个样本更宽"；
- 若将来在别的对端（交换机 / 别的网卡）上又见首帧丢失，先看这条读数，
  再决定是加余量还是查别处 —— 不要再回到"5 s 一把梭"。

---

## Q7. `CmdTxEnb` 是**请求位**：置位必须晚于 PHY bring-up（2026-11-04，实测 + 源码双向确认）

**一句话**：这一位回答"我们请求开 TX 了吗"，不回答"TX 引擎武装了吗"。而且它有一个
**必须遵守的顺序**——置位要发生在 MAC 侧 PHY bring-up（固件播放 / 自协商）**之后**。
顺序错了，位读回仍然是 `0x04`，引擎一个描述符都不取。

---

### 实测（tx_timeline，LpVice，2026-11-04）

| 状态 | 描述符 OWN | `IntrStatus` | `TxDescUnavail` | `ChipCmd` | 结果 |
|---|---|---|---|---|---|
| 在 phy_fw + 自协商**之前**置使能 | 一直 1 | 只有 `LinkChg` | **0** | `0x04` | 12/12 帧 timeout |
| link up 之后补 `0x04→0x00→0x04` | 同圈清零 | `TxOK` 置起 | 0 | `0x04` | 12/12 完成，四信号 2 圈内到齐 |

同一份描述符、同一个门铃、同一个寄存器读回值，**唯一差别是使能位有没有在 PHY 之后
重新置一次**。同一个指纹也出现在 tx_hello 的历史日志里：每一轮的第一帧都要靠
`recovery stage 2`（`ChipCmd` 关→开 + 重敲门铃）才动。

### 源码（linux-7.2.10，`drivers/net/ethernet/realtek/r8169_main.c`）

```
rtl8169_up()                    :5029
    phy_init_hw / phy_resume
    rtl8169_init_phy()          :5037   ← r8169_hw_phy_config：播固件 + EPHY/ERI 那串
    rtl_reset_work()            :5040
        rtl8169_cleanup()       :4269
            rtl_hw_reset()      :2676  ← ChipCmd = CmdReset，使能位随之清零
        rtl_hw_start()          :4104
            rtl_set_rx_tx_desc_registers()      ← TSAD / RxDesc
            ...
            RTL_W8(ChipCmd, CmdTxEnb|CmdRxEnb)  :4131  ← **最后一步**才置使能
```

Linux 的固定顺序是：**复位清使能 → PHY bring-up（含固件）→ 描述符寄存器 →
最后置使能**。于是每一次生命周期都天然带一个"发生在 PHY 之后"的 0→1 边沿。
我们的 `tx_start()` 把这一整步（TSAD + `CmdTxEnb` + `TxConfig`）提前到了 PHY 之前 ——
不是踩了别人的雷，而是**挪走了 Linux 里位置固定的那一步**。

### 判定

1. `CmdTxEnb` = **请求位**；读回 `0x04` 只证明"请求过"，不证明"武装了"。
2. 真正的契约是**顺序契约**：使能必须在 MAC 侧 PHY bring-up 完成之后置位。
3. 目前**没有任何寄存器**能自证"武装好了"。唯一判据是发一帧看 `OWN`/`TxOK`；
   或者认失败指纹：`OWN` 不清 + `TxDescUnavail=0` + `IntrStatus` 只有 `LinkChg`
   + `chipcmd=0x04`。tx_timeline 里 `mask` 缺位就是这一组指纹。

### 机制级仍开放（候选，别往下猜）

- **A**：固件播放里的 MAC OCP 批写把 MAC 数据通路复位了（我们播的是同一份
  `rtl8168h-2.fw`）；
- **B**：PHY 软复位 / 自协商期间 MAC 的时钟或复位域被牵动，使能锁存被清；
- **C**：使能是**边沿锁存**语义，长期置位后再发生其它事件就失效。

已排除（本轮实测数据直接否掉）：

- `r8168g_wait_ll_share_fifo_ready`（`MCU.LINK_LIST_RDY = BIT(1)`，:375/:5371）——
  我们每帧日志里 `mcu=0x12 / 0x32`，**bit1 始终为 1**，说明未武装状态下共享 FIFO
  也是 ready 的，不是它；
- MAC OCP `0xe8de` 的 `BIT(14)=0 / BIT(15)=1` 握手（:5507/:5510）——只在 probe 的
  `rtl_hw_init_8168g()`（:5499）里做，与本次现象无关。

### 裁定与落地（2026-11-04，设计方："抄 linux 最稳妥的作业"）

选 **A（对齐 Linux 顺序）+ 恢复分支去掉**，已落地（commit `3d111b6` 纯搬家
`tx_program(ring_pa)`、`daa3fb9` 顺序与去自救）：

- `tx_hello` 的每轮顺序改为：`tx_setup` → `phy_fw` → 自协商/等链路 →
  `hw_reset`（清使能）→ `tx_start`（TSAD + `CmdTxEnb` + `TxConfig`）→ 发帧；
- `send_frame` 删掉两段式恢复；超过 2 ms 仍被 `OWN` 攥着时**只记录**一条
  诊断（带"查 Q7，不是完成问题"的提示），不自救、不重敲门铃；
- `tx_timeline` 不再自己抄一份寄存器顺序，改用共用的
  `controller::tx_program(ring.pa)`，并删掉"重新武装"补丁。

**真机验证（2026-11-04 20:44，LpVice）**：

| 观察点 | 改前 | 改后 |
|---|---|---|
| tx_hello 每轮第一帧 | 必有 `recovery stage 1/2`（2 ms / 4 ms 各一条） | **一条都没有**，3/3 轮 `sent 10/10`，verdict PASS |
| tx_timeline 首帧 | 需要显式补 `0x04→0x00→0x04` | 不需要；12/12 完成，四信号仍在 2 圈内到齐 |
| 完成时延 | ≈21 µs / 44.5 µs | 不变（≈21 µs / 44.4 µs）—— 改的是"能不能动"，不是"动多快" |

也就是说：顺序契约**双向成立**（源码顺序 + 真机行为），且恢复分支确实是
在掩盖它——去掉之后一次都没触发。

### 机制级仍开放

见上一节三条候选（固件批写复位 / 时钟复位域 / 边沿锁存）。它们不阻碍使用：
顺序契约已经可执行、可验证；要坐实"到底谁清了使能"需要单独立项的消融实验。

---

## 附：怎么用这份台账

- 每条都给了"现象 → 候选机制 → 可判定实验 → 判定标准"，**优先做实验，不优先
  读代码猜**；
- 一次实验只回答一个问题；结论回填到本文件（并把已验证的机制提升到对应
  头文件注释 / `_spec.md`），本文件保持是 **队列**，不是知识库；
- 与机器相关的原始读数一律写 `real_mechain_test`，这里只留机制。
