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

---

## Q7. `CmdTxEnb` 需要一次 0→1 边沿才真正武装（2026-11-04 新增）

**现象**
- bring-up 顺序照 Linux（`Cfg9346` 解锁 → `MaxTxPacketSize` → 锁回 → TSAD →
  `ChipCmd=CmdTxEnb` → `TxConfig`）之后，**首帧门铃什么都不会发生**：
  描述符 `OWN` 一直是 1、`IntrStatus` 只有 `LinkChg`、`TxDescUnavail=0`、
  `ChipCmd` 读回仍是 `0x04`（使能位在）。
- tx_hello 的历史日志里，每一轮的第一帧都靠 **recovery stage 2**
  （`ChipCmd` 关→开 + 重敲门铃）才动起来 —— 同一个现象，只是被当成"恢复手段"。
- 显式在 PHY bring-up 之后做一次 `CmdTxEnb` 的 0→1 边沿，随后 12/12 帧正常，
  四信号 2 圈内全部到齐。

**为什么重要**
- 它把"首帧慢"从"完成语义问题"里摘出去了：不武装时四信号一个都不来，
  不是"来得很晚"。
- 现驱动的 `tx_start()` 把 `CmdTxEnb` 写在 PHY bring-up **之前**，而 PHY 固件
  播放 / 自协商期间 MAC 侧状态机被复位过 —— 使能位"写着"不等于"武装着"。

**待设计方裁定（不是 AI 自行改的）**
1. 武装动作放哪：`tx_start()` 尾部再补一次边沿？还是在 `open()`/PHY bring-up
   之后由生命周期负责？
2. `send_frame` 的两段式恢复要不要保留：如果武装在前面做对了，恢复分支应该
   永不触发；它现在既是安全网，也是"武装没做对"的遮羞布，日志里看不出来。

**验证方法**：在 `tx_start()` 之后读 `ChipCmd`/`IntrStatus`，再做/不做边沿，
各发一帧对照即可；tx_timeline 的 `tx_timeline.frame` 行里 `mask` 全 0 就是
"没武装"的特征指纹。

---

## 附：怎么用这份台账

- 每条都给了"现象 → 候选机制 → 可判定实验 → 判定标准"，**优先做实验，不优先
  读代码猜**；
- 一次实验只回答一个问题；结论回填到本文件（并把已验证的机制提升到对应
  头文件注释 / `_spec.md`），本文件保持是 **队列**，不是知识库；
- 与机器相关的原始读数一律写 `real_mechain_test`，这里只留机制。
