# e1000e 软件视角设备状态机 — draft

> 状态：**draft**（调研结论，不是契约）。建立 2026-11-25。
> 目的：为「kernel.elf 独占的 e1000e device 对象 + kshell 自动 CI」确定
> **需要哪些状态、状态之间靠什么硬件事实迁移、每个状态怎么被机器判定**。
> 契约（寄存器/位/描述符）已单独落在
> `src/include/arch/x86_64/core_hardwares/e1000e/`，本文只谈状态与流程。
> 参考实现：Linux 7.3.5 `drivers/net/ethernet/intel/e1000e/`
> （`netdev.c` / `mac.c` / `phy.c` / `nvm.c` / `ich8lan.c` / `82571.c`）。
> 旧 e1000e 实现与旧生命周期草案**已作废**，本文不继承其接口，只借鉴其结论。
>
> **⚠ 2026-11-25 起：§4 的 phase 集合已被
> `e1000e_kernel_lifecycle_scope_draft.md` 剪枝替代。**
> 本文 §1–§3 的 Linux 行为研究仍然有效；实现口径以剪枝文为准。

---

## 0. 一句话结论

e1000e 的「状态机」不是一张图，而是**四层状态叠在一起**：

1. **PCI function 状态**（D0/D3、Command.MEM/BM、MSI/MSI-X Enable）；
2. **硬件块状态**（MAC 的 TX/RX 使能、PHY 的掉电/自协商、NVM 的自动读、管理固件的共享资源）；
3. **驱动对象状态**（我们自己的 phase：定位→静默→复位→NVM→PHY→配置→链路→运行→停机）；
4. **观测状态**（kshell 命令此刻能证明什么、vmcore 能证明什么）。

自动 CI 只能断言第 4 层，所以**每一层状态迁移都必须先落成一条可读的观测事实**，
否则「状态机」只是代码里的 if，不是 CI 的判据。

---

## 1. 四个「状态」不要混

| 层 | 谁拥有 | 典型判据 | 迁移方式 |
|---|---|---|---|
| PCI function | 配置空间 | `Command.MEM/BM`、`MSI-X Message Control.Enable/FunctionMask`、`PMCSR` | 写配置空间；无硬件异步事件 |
| 硬件块 | 硅片 | `STATUS.LU`、`RCTL.EN`、`TCTL.EN`、`EECD.AUTO_RD`、`EXTCNF_CTRL.SWFLAG`、`FWSM.FW_VALID` | 写寄存器 + **轮询自清/置位**；没有「复位完成」中断 |
| 驱动对象 | kernel.elf | 我们定义的 `phase` + 资源账本 | 只允许 kshell 命令线程推进；ISR 只上报事件 |
| 观测 | kshell / 日志 | 每条命令一行 `phase=...`、寄存器快照、计数器 | 只读 |

**纪律**：驱动对象状态是第 3 层，**不能**用第 2 层的瞬时值代替。例如
`STATUS.LU=1` 只说明此刻链路在，不说明我们已经完成 `TCTL.EN` 和接收环填充；
反过来 `phase=running` 也不代表链路没掉——链路是异步事件。

---

## 2. Linux 的实际流程（逐段，带函数名）

### 2.1 probe（一次）：先复位两次，再注册

| 步 | 动作 | 关键点 |
|---|---|---|
| P1 | `pci_enable_device_mem` / `dma_set_mask_and_coherent(64)` / `pci_request_selected_regions` / `pci_set_master` | DMA 与总线主控在这里开；失败即退 |
| P2 | `ioremap(BAR0)`；`mac.type < pch_spt` 时再映射 BAR1（flash） | 本内核只有 BAR0 语义，BAR1 不做 |
| P3 | `e1000_sw_init`：`e1000e_set_interrupt_capability`（MSI-X→MSI→legacy）、队列分配、`IMC=~0`、置 `__E1000_DOWN` | **软件态先于硬件态**：中断先关死 |
| P4 | 绑定家族 ops（`mac_ops/nvm_ops/phy_ops`）+ `get_variants` | `get_variants` 读 `FWSM`/`CTRL_EXT` 决定 PHY 类型、RAR/MTA 数量；PHY 初始化还会读 `STRAP` 判 SMBus 模式 |
| P5 | `reset_hw` #1 | 目的是「把设备放到已知状态」，为读 NVM 做准备 |
| P6 | `validate_nvm_checksum`（最多 3 次）+ 读 MAC + 读 WoL/版本字 | NVM 校验和必须是 `0xBABA` |
| P7 | `e1000e_reset` #2 | PBA/流控/`init_hw`（LED、RAR、MTA、`setup_link`、TXDCTL 写回策略、清统计、EEE advertisement） |
| P8 | `e1000e_get_hw_control`（非 AMT）| 置 `SWSM.DRV_LOAD` 或 `CTRL_EXT.DRV_LOAD`，告诉固件「驱动接管」 |
| P9 | `register_netdev`，carrier off | 此时**没有** TX/RX 环，也没有中断 |

要点：
- **probe 就做了两次 reset**（`reset_hw` + `e1000e_reset` 内再 `reset_hw`/`init_hw`）。
  所以「复位」在 Linux 是幂等动作，不是一次性初始化。
- probe 阶段不做环、不申请中断、不开 `RCTL.EN/TCTL.EN`。

### 2.2 open/up：资源 → 配置 → 开闸

`e1000e_open()`（netdev.c）顺序：

1. `netif_carrier_off` + `netif_stop_queue`
2. `e1000e_setup_tx_resources`（DMA 环 + 每描述符缓冲）
3. `e1000e_setup_rx_resources`
4. 若 `FLAG_HAS_AMT`：`get_hw_control` + `e1000e_reset`（AMT 机型要再复位一次）
5. `e1000e_power_up_phy`：清 `BMCR.PDOWN` + `setup_link`（自协商/流控）
6. 处理管理 VLAN（`mng_cookie.status & VLAN`）
7. `e1000_configure`：
   - `set_rx_mode`（RAR/MTA、混杂）
   - `restore_vlan` / `init_manageability_pt`
   - `configure_tx`：`TDBAL/H/LEN`、`TDH/TDT=0`、`TIDV/TADV`、`TXDCTL`、`TCTL`（`PSP|RTLC|CT`）
   - （可选）RSS 表
   - `setup_rctl`：`RCTL`（`EN|BAM|LBM_NO|RDMTS`、`SZ_*`、`LPE`、`SECRC`）、`RFCTL.EXTEN`、PSRCTL
   - `configure_rx`：先清 `RCTL.EN` → 等 10 ms → `RDBAL/H/LEN`、`RDH/RDT=0`、`RDTR/RADV`、`IAM`、`CTRL_EXT.IAME`、`RXCSUM`、再写回 `RCTL`（带 `EN`）
   - 填满 RX 缓冲（写 `RDT`）
8. `e1000_request_irq`：MSI-X（3 向量：RXQ0/TXQ0/other）→ MSI → legacy
9. 中断模式非 legacy（MSI/MSI-X）时还要 `e1000_test_msi()`（芯片 errata：MSI 可能被忽略）
10. 清 `__E1000_DOWN` → `napi_enable` → `e1000_irq_enable`（`IMS` 或 `EIAC`+`IMS`）
11. `mac.get_link_status = true` → 触发 `ICS.LSC`，把链路判断交给 watchdog

要点：
- **`RCTL.EN` 在配置期先关后开**；`TCTL.EN` 则直到 watchdog 确认 link-up 才开。
  即 `configured` 状态可以没有 TX、可以没有 link。
- 中断在环配置**之后**才申请，且申请前 `clean_rx` 已就绪（DEBUG_SHIRQ 场景）。

### 2.3 running：一切靠 watchdog 与中断推动

`e1000_watchdog_task()`（每 2 s）：

- `e1000e_has_link` → 铜缆走 `check_for_copper_link`：读 PHY 状态、清
  `get_link_status`、`check_downshift`、`config_collision_dist`、
  `config_fc_after_link_up`；
- link up：`phy_read_status` → `get_link_up_info` → 打链路日志 → 按速度调整
  `tx_timeout_factor` →（82571 系）改 `TARC` → **`TCTL.EN=1`** → `cfg_on_link_up`
  → 唤醒发送队列；
- link down：`carrier off`、停队列；某些家族置 `FLAG_RESTART_NOW` 触发整机复位；
- 每轮：`update_stats`（全部 R/clr 计数器）、adaptive ITR、`ICS.RXDMT0`
  提醒清接收环、`detect_tx_hung`；
- 82571 系：LAA 重写、82574 PHY hang 检测。

中断路径（`e1000_intr*`）只做：读 `ICR` → 清 → 标记 `LSC`/`RXO`/`RXDMT0`/
`TXDW` → `napi_schedule`。真正的收包在 `e1000_clean_rx_irq*`，发包完成在
`e1000_clean_tx_irq`。

### 2.4 down/close：先停硬件，再拆资源

`e1000e_down(adapter, reset)`：

1. 置 `__E1000_DOWN`（让中断不再重排 watchdog）
2. `RCTL.EN=0`（`FLAG2_NO_DISABLE_RX` 除外）→ `TCTL.EN=0` → flush → 睡 10 ms
3. `e1000_irq_disable`：`IMC=~0`、`EIAC=0`、`synchronize_irq`
4. 停 watchdog/phy_info 定时器、`napi_synchronize`
5. 抓最后一次统计、flush 描述符、清 `link_speed/duplex`
6. 可选 `e1000e_reset`（或 PCH SPT 以上只 flush desc ring）
7. `clean_tx_ring` / `clean_rx_ring`

`e1000e_close()` 再：`free_irq` → `napi_disable` → `free_tx/rx_resources`
→ 管理 VLAN 清理 → `release_hw_control`（AMT）→ `power_down_phy`
（置 `BMCR.PDOWN`）→ runtime PM put。

### 2.5 异步/再入事件（状态机真正复杂的地方）

| 事件 | 触发 | Linux 处理 | 对状态的后果 |
|---|---|---|---|
| LSC（链路变化） | `ICR.LSC` | 置 `get_link_status`，watchdog 下一轮判断 | `running` 内部子态 up/down 切换 |
| RXSEQ | `ICR.RXSEQ` | 同样当作链路可疑 | 同上 |
| RXO（溢出） | `ICR.RXO` | 记录 + 可能复位 | 可能进 `reset_task` |
| TX 挂死 | `detect_tx_hung` + `tx_timeout` | `reset_task` | `down(true)` + `up` |
| 82574 PHY 挂死 | 周期检测 | `reset_task` | 同上 |
| `RESTART_NOW` | 丢链路且 TX 有待发 | `reset_task` | 整机复位 |
| PM suspend | 系统 | `pm_freeze` ≈ `down(false)` | 保持资源，停硬件 |
| PM resume | 系统 | `pm_thaw` ≈ `up` | 不重新分配环 |

**关键结论**：`reset` 是运行期的一等公民，不是只有 probe/open 才有。
任何「一次初始化后永远运行」的假设在真机上都会被 LSC/挂死打破。

---

### 2.6 网线插拔的完整路径（LSC）

**会中断，但中断只是「提示」，不是「事实」。**

硬件路径（铜缆）：

1. PHY 检测到链路变化 → `BMSR.LSTATUS` 变化（该位是**锁存低**的：
   一旦读到 0 会保持 0，直到再读一次才反映当前值。所以判定 link 必须
   **读两次**，第二次才是现状；Linux 对所有 PHY 统一双读）；
2. MAC 的 `STATUS.LU` 跟随 PHY（铜缆模式下 LU 是 MAC 对 PHY 结论的镜像）；
3. MAC 置 `ICR.LSC`（Link Status Change）。该位读 `ICR` 即清；
   开了 `IAM`/`EIAC` 时读 ICR 会自动掩码，避免同一事件反复触发。

中断路径：

| 模式 | 投递 | 处理 |
|---|---|---|
| legacy / MSI | 同一中断向量 | `e1000_intr` / `e1000_intr_msi`：读 `ICR`，若 `LSC` 置 `get_link_status=true`，`mod_timer(watchdog, +1 tick)` |
| MSI-X（仅 82574/82583） | 第 3 个向量（"other"） | `e1000_msix_other`：同样置标志 + 重排 watchdog；82574 还要 `RFCTL.ACK_DIS=1` 抑制 spurious 中断 |

**不会产生中断的情形**（必须记住）：

- `IMS.LSC` 被屏蔽（接口 down、`IMC=~0`、MSI-X 未 arm）；
- PHY 被 `BMCR.PDOWN` 掉电（离线状态）——此时网线插拔对软件不可见，
  除非走 WoL（`WUC.PHY_WAKE` / `WUFC.LNKC`）；
- 管理固件接管链路（AMT / ULP / DMoff）时，链路状态可能由 ME 维护，
  驱动看到的 `LU` 与物理线缆不同步。

软件栈的处理链（Linux）：

1. **ISR 只做标记**：`get_link_status=true` + 排 watchdog。除 ICH8 的
   gig-speed-drop workaround 外，ISR **不读 PHY**（PHY 访问要拿共享信号量，
   不能在中断里做）。
2. **watchdog（每 2 s）对账**：`e1000e_has_link` → 铜缆走
   `check_for_copper_link`：
   - 读 `BMSR` **两次**（锁存位）；
   - 有 link → `STATUS` 取速度/双工 → `check_downshift` →
     `config_collision_dist` → `config_fc_after_link_up`（重读
     `BMSR/ADVERTISE/LPA` 决定 `CTRL.RFCE/TFCE`）；
   - 然后才 `TCTL.EN=1`、唤醒发送队列、`carrier on`；
   - 无 link → `carrier off`、停队列；某些家族置 `RESTART_NOW`
     触发整机复位，其余可能安排 runtime suspend。
3. **phy_info_timer（link-up 后 2 s）**：读全量 PHY 快照
   （BMCR/BMSR/ADVERTISE/LPA/EXPANSION/CTRL1000/STAT1000/ESTATUS），
   82579+ 在这里开 EEE；`e1000e_get_phy_info_*` 还读极性、MDI/MDIX、
   线缆长度、1000BASE-T 本地/远端接收状态。
4. **家族专属的「链路一变就要做」**：
   - ICH8 + IGP3 @1G：Kumeran PCS lock-loss 检查，必要时复位 PHY（最多 10 次）；
   - 80003ES2LAN：link-down 时在 ISR 里先关 `RCTL.EN`，watchdog 再整机复位；
   - PCH2+：按速度/双工调 `TIPG.IPGT`（10M half = `0xFF`），
     写 EMI `RX_CONFIG`，LPT+ 还要调 PLL clock gate；
   - PCH SPT：`FEXTNVM6` 的 K1-off 取决于 `PCIEANACFG`；
   - PCH 半双工：调 `HV_KMRN_FIFO_CTRLSTA` 的前导码剥离位数；
   - 82571：link 后可能因对端复位被改写 LAA，要重写 RAR[0]。
5. **降速（downshift）**：对端不支持千兆时 PHY 可能自动降到 100M，
   Linux 在 link-up 后立刻查 PHY specific status 的 downshift 位，
   只告警不纠正。

**最重要的结论**：Linux 铜缆路径在 `get_link_status == false` 时直接
认为“link 仍 up”，**不再读 PHY**；链路掉线的发现完全依赖 LSC 中断
（`RXSEQ` 只用于 MSI 自检，不参与链路判断）。也就是说，一旦 LSC 没有
送达（`IMS` 被屏蔽、`IAM` 自动掩码后没来得及重开、固件接管），
状态会保持旧的 `up`，直到下一次中断或重新 open。我们自己的状态机
不能继承这个假设，必须把“中断提示”和“寄存器对账”分开（见 §4.6）。

---

### 2.7 拔掉再插上：第二次插入要不要重新初始化 PHY？

先把「PHY 初始化」拆成三件事，否则答案会含糊：

| 动作 | 手段 | 代价 |
|---|---|---|
| A. PHY 复位 | `CTRL.PHY_RST` / PHY 自身 reset | 大，链路会断几秒 |
| B. PHY 上电 | 清 `BMCR.PDOWN` | 小 |
| C. 自协商参数重配/重启 | 写 `ADVERTISE/LPA/CTRL1000`、`BMCR.ANENABLE\|RESTART_AN` | 小 |

答案：**硬件不需要重新初始化；软件是否需要，取决于拔线期间做了什么。**

情形 1：接口仍 up、PHY 仍上电、没有 suspend（纯 LSC 路径）
- 拔线：`BMSR.LSTATUS=0`、`STATUS.LU=0`、`ICR.LSC`；驱动停 `TCTL.EN`、停队列。
- 再插：PHY **自己**重新跑自协商（`BMCR.ANENABLE` 和 advertise 寄存器都还在，
  硬件检测到 energy 就重启 AN）。驱动只做 link-up 后处理：
  双读 `BMSR`、从 `STATUS` 取速度/双工、重协商流控、按速度调 `TIPG`/K1/EEE、
  `TCTL.EN=1`、计数。
- **A/B/C 都不需要**，只做 C 的“重启”也是 PHY 自动完成的。这是最常见、
  也最便宜的路径。

情形 2：拔线后进了 runtime suspend / D3（Linux 的可选路径）
- `e1000_watchdog_task` 在 link down 后 `pm_schedule_suspend(..., LINK_TIMEOUT)`；
  进入 runtime suspend 会 `e1000e_down(false)` + `__e1000_shutdown` 并把
  `WUFC.LNKC` 作为唤醒源。
- 再插网线 → PME/链路唤醒 → runtime resume → `e1000e_power_up_phy` +
  **`e1000e_reset`**（`reset_hw` + `init_hw` + `setup_link`）+ `e1000e_up`。
- 也就是说：**这一轮会做完整 PHY 初始化（A+B+C）**，但原因是电源管理，
  不是“网线要求”。

情形 3：接口已经 down（`e1000e_close`，或我们的 `offline`）
- `power_down_phy` 置 `BMCR.PDOWN`，中断已屏蔽 → 拔/插都不产生事件。
- 下次 open/online 必须 `power_up_phy` + `setup_link`（AMT 机型还要
  `get_hw_control` + `reset`）。
- 注意 Linux 的注释：PHY 的寄存器配置**跨掉电保持**，所以这里通常是
  B+C（上电 + 重启自协商），不一定要 A（复位）。

情形 4：家族/固件特例（这些确实会做 PHY 复位）
- ICH8 + IGP3 @1G：link-up 后 Kumeran PCS lock-loss，必要时复位 PHY（最多 10 次）；
- 80003ES2LAN：link-down 时置 `RESTART_NOW`，watchdog 做整机复位；
- 82574：PHY 连续两次被判定挂死 → `reset_task`；
- PCH 进入 SMBus/ULP/DMoff：需要 `disable_ulp` / 翻 `LANPHYPC` / 复位 PHY 才能回到正常 MDIO。

**结论一句话**：纯拔插（接口 up、PHY 上电）**不需要**重新初始化 PHY，
硬件自己重跑自协商；需要重新初始化的是「PHY 被掉电/被固件接管/整机复位」
这几种情形。**不要把“链路变化”和“PHY 初始化”绑成同一件事**。

---

## 3. 硬件「门槛」——不可跳过的等待点

这些是 Linux 用轮询实现、而我们如果漏掉就会「偶发失败」的点。状态机必须把它们
做成**显式子步 + 超时失败**，不能靠 `delay` 蒙：

| 门槛 | 判据 | 出现位置 | 说明 |
|---|---|---|---|
| GIO master 空闲 | `STATUS.GIO_MASTER_ENABLE` | 复位前 | 82571 系要求先置 `CTRL.GIO_MASTER_DISABLE` 再轮询该位 |
| 中断全关 | `IMC=0xFFFFFFFF` | 任何复位前 | 复位期间不能有中断 |
| NVM 自动读完成 | `EECD.AUTO_RD` | `reset_hw` 后 | 82571 还要清 `EECD.REQ/GNT`；82573+ 睡 25 ms |
| 管理配置完成 | `EEMNGCTL.CFG_DONE_PORT_x` | `get_cfg_done` | PHY 配置由固件/NVM 启动，必须等完成 |
| PCH 共享资源 | `EXTCNF_CTRL.SWFLAG` 置位/清除 | PHY/NVM 访问前 | 拿不到就是 `-E1000_ERR_CONFIG`，不能强读 |
| 固件有效 | `FWSM.FW_VALID` | 决定走 managed/unmanaged 分支 | 影响 PHY 上电、K1、ULP、DMoff |
| PHY 可访问 | `e1000_phy_is_accessible_*` | PCH PHY 初始化 | 可能需要 LANPHYPC 翻转把它从 SMBus 模式拉出来 |
| PHY 复位不可阻塞 | `check_reset_block` | 复位前 | SOL/IDER 会话时不许复位 PHY |
| MSI-X 两级闸 | `Message Control.Enable=1` + `FunctionMask=1` | 建管线 | 先建表再开闸，和 r8169 的经验一致 |
| 链路状态有效 | `STATUS.LU` / PHY BMSR | watchdog | `LU` 是 MAC 侧结论，PHY 侧还要看自协商完成 |

---

## 4. 给 kernel.elf device 对象的状态机（建议）

> **已被剪枝**：设计方 2026-11-25 拍板「单 kernel.elf、online/offline、
> 不碰 PM/复位、link 不参与成败」，最终 phase 集合见
> `e1000e_kernel_lifecycle_scope_draft.md` §2。本节保留作为 Linux 视角的
> 对照与「为什么原来会想要这些状态」的记录。

### 4.1 状态枚举

按「能单独失败、能单独观测」来切，不照抄 Linux 的 netdev 生命周期：

```cpp
enum class phase : uint8_t {
    absent,      // 没有选中/没有匹配设备
    located,     // BDF、BAR、device_id、BAR 版面已确认；设备未被触碰
    quiesced,    // 中断掩码已关、Command 已知、DMA 未开
    reset_done,  // reset_hw 完成，NVM AUTO_RD 已完成
    nvm_ready,   // NVM 校验通过、MAC/WoL/版本已读出
    phy_ready,   // 家族参数 + PHY 可访问 + setup_link 完成（可无 link）
    configured,  // TX/RX 环、过滤器、RX 缓冲就绪；RCTL.EN=1；TCTL.EN=0
    link_up,     // 自协商完成、TCTL.EN=1、发送队列可放行
    running,     // 中断开闸，收发运行（可有 link up/down 子态）
    stopping,    // 有序停机中（不可再提交新请求）
    stopped,     // 资源已归还，Command 已恢复
    failed,      // 停在可诊断点，保留现场
};
```

与 Linux 的对应关系：

| phase | Linux 对应 | 备注 |
|---|---|---|
| `located` | probe 前半（P1–P2） | 我们拆出只读定位，CI 可以单独跑 |
| `quiesced` | `sw_init` 的 `irq_disable` | `IMC=~0` 完成 |
| `reset_done` | `reset_hw` #1 | 判据 `EECD.AUTO_RD` |
| `nvm_ready` | probe P6 | 判据 checksum==`0xBABA` |
| `phy_ready` | `get_variants` + `init_hw`/`setup_link` | 判据 PHY ID 合法 + link 配置写入回读 |
| `configured` | `e1000_configure` 完成 | 判据 `RCTL.EN=1`、环基址回读一致 |
| `link_up` | watchdog 的 link-up 分支 | 判据 `STATUS.LU=1` + `TCTL.EN=1` |
| `running` | `irq_enable` 后 | 判据 `IMS != 0`（或 MSI-X armed）+ 计数器增长 |
| `stopping/stopped` | `e1000e_down` + `close` | 判据 `RCTL.EN=0/TCTL.EN=0/IMC=~0` |

**不建议**把 Linux 的 `probe` 拆成两个 phase（`probed`/`registered`）：
我们没有 netdev 注册，`nvm_ready` 之后就可以直接进 `phy_ready`。

### 4.2 谁推进状态

- **只有 kshell 命令线程能写 `phase`**；ISR 只写 BSS 里的谓词/计数（r8169 的教训）。
- ISR 上报的事件用「挂起位图」表达，下一轮命令或 watchdog 消费，
  **不能在 ISR 里推进 phase 或碰堆对象**。
- `phase` 的每次写入必须同时落一条观测记录（见 §4.3），否则 CI 看不到中间态。

### 4.3 每个状态的「机器判据」

CI 断言锚点 = kshell 输出记录（不是串口；串口只用于判 PANIC/活锁）。
建议 `e1000e status` 一行内固定字段：

```
e1000e status: phase=running link=up speed=1000 duplex=full
               mac=... dev=550b rev=.. bar=... cmd=0x... ims=0x...
               tx=... rx=... irq=... resets=... live=dma:..,mmio:..
```

对应 transition 判据：

| 迁移 | 判据（读寄存器/配置空间） | 失败时打印 |
|---|---|---|
| `absent → located` | vendor/device 命中表、BAR0 是内存 BAR 且长度 ≥ 0x20000 | 全部 BAR 原值 + mask |
| `located → quiesced` | 写 `IMC=~0` 后读回 `~0`；`Command.BM` 已置 | Command 前后值 |
| `quiesced → reset_done` | `CTRL.RST` 自清 + `EECD.AUTO_RD=1` | `CTRL/STATUS/EECD/FWSM` 快照 |
| `reset_done → nvm_ready` | checksum==`0xBABA`；MAC 是合法单播 | 前 8 个字 + 累加值 |
| `nvm_ready → phy_ready` | PHY ID ∈ 已知表；`setup_link` 关键位回读一致 | PHY ID、`CTRL/CTRL_EXT/FWSM` |
| `phy_ready → configured` | `RDBAL/RDBAH/RDLEN/TDBAL/...` 回读一致；`RCTL.EN=1` | 全部环寄存器 |
| `configured → link_up` | `STATUS.LU=1`；`TCTL.EN=1` | `STATUS` + PHY BMSR/BMSR 镜像 |
| `link_up → running` | `IMS != 0`（或 MSI-X `FunctionMask=0`）；`ICR` 可清 | `IMS/EIAC/IAM`、MSI-X 表项 |
| `* → stopping` | `RCTL.EN=0`、`TCTL.EN=0`、`IMC=~0` 均回读确认 | 三寄存器回读 |
| `stopping → stopped` | 资源账本 `dma_live=0, mmio_live=0`；`Command` == 进入值 | 账本 + Command |

**每个迁移都要能「只做一半」而不崩**：失败一律进 `failed`，不自动重试；
重试由人/CI 显式再发一条命令。理由同 r8169：自动重试会把「芯片不响应」
伪装成「慢」。

### 4.3.1 资源账本（给 CI 的泄漏判据）

| phase | 已持有资源 | 释放点 |
|---|---|---|
| `located` | ECAM 页（借用 global_container）、BAR0 的 UC 映射 | `stopped` / `failed` |
| `quiesced` | 同上 | 同上 |
| `reset_done` / `nvm_ready` / `phy_ready` | 同上 | 同上 |
| `configured` | + TX/RX 环（物理连续）、每描述符缓冲 | `stopping` |
| `running` | + 中断向量 / MSI-X 表映射 | `stopping` |
| `stopped` | 无（BAR 映射与 Command 恢复后归零） | — |

CI 判据：`status` 的 `live=dma:N,mmio:M,vec:V` 在 `stopped` 后必须全 0；
N 轮 `online/offline` 后仍为 0（单调配平，不靠单轮巧合）。

### 4.4 kshell 命令面（与 CI 脚本对齐）

参照 r8169 的「一条命令 = 一个可断言单元」，不要把整条链路塞进一条命令：

| 命令 | 前置 | 副作用 | CI 用例 |
|---|---|---|---|
| `e1000e list` | 无 | 只读 ECAM | 设备存在、ID 命中 |
| `e1000e probe <bdf>` | 无 | 映射 BAR + 只读 dump，不 reset | 不是 e1000e 时报错可读 |
| `e1000e reset` | ≥ located | 整机复位 + NVM 读 | 断言 `EECD.AUTO_RD`、checksum |
| `e1000e online` | ≥ reset_done | 配置环/中断（不开闸） | 断言环回读、`RCTL.EN` |
| `e1000e link` | ≥ configured | 等自协商，超时可配 | 断言 `STATUS.LU`/速度 |
| `e1000e arm` | ≥ link_up | 开中断 | 断言 `IMS`/MSI-X armed |
| `e1000e tx <n>` / `rx <ms>` | ≥ running | 收发 | 断言描述符 DD/收到帧数 |
| `e1000e stats` | ≥ configured | 只读计数器 | 断言 R/clr 行为 |
| `e1000e offline` | ≥ located | 停硬件 + 归还资源 | 断言账本归零、Command 恢复 |
| `e1000e dump regs` | ≥ located | 只读快照 | 失败现场取证 |

注意：
- **`probe` 与 `online` 必须分开**。Linux 的 probe 会 reset，但那是驱动绑定；
  我们的 CI 需要一个「只定位、不碰设备」的只读阶，否则一条 `list` 就可能改硬件状态。
- `offline` 必须幂等（`stopped` 再调返回成功并说明）。
- 多轮 `online/offline` 的资源账本必须单调配平（参考 r8169 的 `live()` 计数），
  这是替代「长时间跑」的最强静态证据。

### 4.5 与 CI 脚本的硬约束

1. **一条命令只推进一个状态**：失败能定位到 phase。
2. **等待必须有显式预算**：`link` 的等待由命令参数决定，超时打印最后 3 次
   `STATUS/PHY BMSR` 采样，不打印「timeout」了事。
3. **状态迁移写日志环 + kshell 输出**：CI 读 kshell 记录；串口只兜底。
4. **复位类用例单独启动**：整机复位后不再回 kshell（同 `Docs/CICD` 对 `log reset`
   的处理），不能塞进同一条 `@case` 清单。
5. **CI 里禁止依赖时序**：所有断言基于寄存器/计数器，不基于「睡 2 秒后应该好」。

### 4.6 链路子状态（link substate）

链路不是 `phase` 的主迁移（`configured/link_up/running` 是驱动能力阶段），
而是 `running` 内部持续变化的**子状态**。建议：

```cpp
enum class link_state : uint8_t {
    unknown,      // 尚未对账 / PHY 掉电 / 固件接管
    down,         // BMSR.LSTATUS=0 且 STATUS.LU=0
    negotiating,  // PHY 上电、自协商进行中
    up,           // BMSR.LSTATUS=1 且 STATUS.LU=1
};
```

对象里保存的链路事实：

| 字段 | 来源 | 用途 |
|---|---|---|
| `link_state` | 对账函数写入 | 状态展示 / CI 断言 |
| `link_gen` | 每次 up↔down 递增 | 检测「中间掉过又起来」，CI 可断言不变 |
| `lsc_count` | ISR 递增（BSS） | 证明中断真的到过 |
| `last_change_us` | 对账时取时基 | 计算链路稳定时长 |
| `speed / duplex` | `STATUS`（不是 PHY） | 展示、`TIPG`/TCTL 调参 |
| `fc` | `CTRL.RFCE/TFCE` | 展示 |
| `link_stale` | 超过预算未对账 | CI 断言「没人喂它」 |

**推进规则**：

1. ISR 只做：`lsc_count++`、`lsc_pending=1`，然后返回。不读 PHY、不碰对象。
2. 对账函数 `link_reconcile()`（命令线程调用，幂等）：
   - 读 `ICR` 清中断源，确认 `LSC` 是否置位；
   - 读 `BMSR` **两次** + `STATUS`；
   - `LU=1` → `up`，更新 speed/duplex/fc，`link_gen++`（从非 up 进入时），
     按家族做 link-up 调参（TIPG/K1/EEE/流控），必要时 `TCTL.EN=1`；
   - `LU=0` → `down`，`TCTL.EN=0`、停队列、`link_gen++`；
   - 写 `last_change_us`；清 `lsc_pending`。
3. **不能用 ISR 的 `lsc_pending` 代替对账**：它只说明“发生过”，不说明
   “现在是什么”。反过来，没有中断也必须能靠对账发现变化。
4. 链路 down 时是否整机复位（Linux 的 `RESTART_NOW`）是**策略**，
   第一版建议只停 TX、保留环，等链路恢复；整机复位留给显式命令。

**CI 怎么测网线插拔**：

- QEMU 的 `-device e1000e`（82574L）链路恒 up，**没有拔线模型**，
  不能用来测真实插拔；只能测“link 对账代码不崩、计数稳定”。
- 真机插拔应在 `real_mechain_test` 仓用人工/继电器执行，kernel 仓只留
  机制与判据。
- CI 里可做的**代理用例**（明确标注是代理，不是插拔）：
  1. `e1000e link down`：置 `BMCR.PDOWN=1` 让 PHY 掉电；
  2. `e1000e link poll`：对账后断言 `link=down`、`TCTL.EN=0`；
  3. `e1000e link up`：清 `PDOWN` 并重启自协商；
  4. `e1000e link wait <ms>`：轮询到 `link=up` 或超时，打印 `STATUS/BMSR`
     的最后 3 次采样；
  5. 全程断言 `lsc_count` 是否增长——若不增长，说明这条路径在 QEMU 上
     没有中断，只能证明对账逻辑，不能证明 LSC 投递。

> 代理用例的边界要写死在用例注释里：`PDOWN` 掉电不是“拔网线”，
> 它验证的是「链路丢失后的软件反应」，不验证 PHY 的 energy-detect 行为。

### 4.7 把「链路后处理」与「PHY 初始化」拆成两个函数

§2.7 的结论直接决定接口分层。建议：

```cpp
// 每次进入 link_up 都跑；幂等、便宜、不写 PHY 配置寄存器。
// 内容：双读 BMSR、STATUS 取 speed/duplex、重协商流控、
//       按速度调 TIPG/K1/EEE、TCTL.EN=1、link_gen++、计数。
loc_code_t link_post_up();

// 只在「PHY 不在工作态」时跑：首次 online、offline 过、整机复位后、
// PM/ULP/DMoff 退出后、显式 reset 命令。
// 内容：power_up_phy（清 PDOWN）→ setup_link（advertise/CTRL1000/重启 AN）
//       → （需要时）PHY 复位 / 家族工作区。
loc_code_t phy_reinit();
```

对象里要有本事判断“现在该走哪条”：

| 字段 | 含义 |
|---|---|
| `phy_powered` | PHY 是否在正常工作态（PDOWN=0 且未被 ULP/SMBus 接管） |
| `hw_owned` | `DRV_LOAD` 是否仍在我们这边（AMT 释放后为 false） |
| `reset_count` | 整机复位次数（区分“便宜重插”与“贵重置”） |
| `link_gen` | 链路翻转次数 |

**判据**：`link_reconcile()` 发现 `down → up` 时，
- `phy_powered && hw_owned` → 只 `link_post_up()`；
- 否则 → `phy_reinit()` 再 `link_post_up()`。

CI 用例应把两者分开断言：

```
@case E1000-LINK-1  接口保持 up 的拔插循环（代理）
@cmd e1000e link down
@cmd e1000e link up
@has e1000e status: link=up
@assert reset_count 不变          ← 证明没有走整机复位
@assert link_gen 增加 2           ← 证明两次链路翻转都被记账

@case E1000-LINK-2  offline/online 循环
@cmd e1000e offline
@cmd e1000e online
@assert reset_count 增加 1
@assert phy_reinit 出现过          ← 证明掉电后确实重新初始化
```

这样能防住两个相反的错误：**每次插拔都整机复位**（丢包、慢、掩盖问题），
以及**该重新初始化时没做**（PHY 还在 SMBus/掉电，怎么等都等不到 link）。

### 4.8 TX/RX 原语与「链路无关」的边界

结论先说：**「写描述符」可以链路无关；「把帧发出去」不行。
「RX 补货」是必要动作，但不是 RX 的全部职责。**

拆成三层看 TX：

| 层 | 做什么 | 是否依赖链路 |
|---|---|---|
| ① 入环 | 写 `buffer_addr/lower/upper`，更新 `next_to_use` | **不依赖**，只判空位与 gap |
| ② 敲门铃 | 写 `TDT`（或 PCIM2PCI 家族的 WA：写后回读） | **依赖 TX 单元状态**；`TCTL.EN=0` 时写了也不会被消费 |
| ③ 回收 | 扫 `upper.status.DD`，更新 `next_to_clean` | **依赖硬件真的发完**；链路掉了可能永远不置 DD |

Linux 的证据：

- `e1000_maybe_stop_tx(tx_ring, count + 2)`：入环前要求 **count+2** 个空位
  （多留 2 个，防止 tail 追上 head）；
- `e1000_tx_queue()` 末尾只有 `wmb()`，真正敲门铃在 `e1000_xmit_frame()`，
  且 PCH/ME 家族走 `e1000e_update_tdt_wa()`——**写 TDT 后要回读，
  发现被固件改了就关 `TCTL.EN` 并复位**；
- watchdog 里有一句关键注释：链路一掉，控制器停止 DMA，**排队中的 TX
  无法完成**，所以 `e1000_desc_unused(tx_ring) + 1 < count` 时置
  `RESTART_NOW` 做整机复位，把 TX buffer 冲掉。

所以「只看满没满」的漏洞是：**“满”可能是永久满**。永久满的来源至少有：

- `TCTL.EN=0`（接口 not ready / link down / 正在复位）；
- link down 后 DMA 停住，DD 永不置位；
- 复位期间 `GIO master` 被关，TDT 写入丢失；
- ME/固件改写 TDT（WA 回读能发现）；
- `RS` 位没置，硬件不写回 DD。

因此 TX 原语的返回值至少要能区分：

```cpp
enum class tx_result {
    submitted,   // 描述符已入环且门铃已敲
    no_space,    // 环空位不足（暂时；等回收）
    not_ready,   // TX 单元未使能 / 正在复位（不该重试，等状态迁移）
};
```

并且对象要记 `tx_stuck_us`（最后一次 DD 进展到现在），供 CI 判「永久满」。

RX 侧，「补货」只是其中一个动作。完整职责：

1. **初始化顺序**：先挂满 buffer，再让硬件看到（`RDT` 初始为 0，
   `RDT==RDH` 表示空环，安全）；
2. **回收与补货的顺序**：读 `DD`/`EOP` → 处理（或丢弃）→ 重新挂 buffer
   → 最后写 `RDT`。写 `RDT` 前要有屏障，且**不能把软件还在读的 buffer
   交回硬件**；
3. **多描述符包**：`EOP=0` 的片段要串起来，不能每段当一个包；
4. **错误面**：CRC/SE/SEQ/CXE/RXE、长度非法、`RXDMT0` 低水位、
   `RXO` 溢出。`RXO` 在部分家族要重启接收单元，光补货救不回来；
5. **家族 WA**：PCH/ME 可能改 `RDT`，`e1000e_update_rdt_wa()` 回读不一致
   会关 `RCTL.EN` 并复位；
6. **缓冲尺寸**：由 `RCTL.SZ_*/BSEX` 或 `PSRCTL` 决定，补货时必须一致，
   否则描述符写的长度和硬件写回的长度对不上。

建议的对象接口（策略与机制分开）：

```cpp
// 机制层：不读链路、不读 phase，只信调用方已确认前置条件
tx_result tx_enqueue(const frame_ref& f);   // ①
loc_code_t tx_kick();                       // ② 含屏障与家庭 WA
unsigned  tx_reclaim();                     // ③ 返回回收的描述符数

// 策略层（device 对象）：把「能不能发」收敛成一个判据
bool tx_ready() const {
    return phase_ >= phase::configured &&
           link_.state == link_state::up &&
           !resetting_;
}
```

**纪律**：`tx_enqueue` 可以“不看链路”，但它的调用者必须先过
`tx_ready()`；如果直接暴露给测试命令，命令层要显式打印 `not_ready`
原因，而不是让环慢慢填满。

CI 上的负向用例同样有价值：

- 无 link / `TCTL.EN=0` 时提交一帧 → 断言 `not_ready`；
- 强制 `TCTL.EN=0` 但绕过策略层提交 → 断言 `submitted` 后
  `tx_stuck_us` 持续增长（证明「永久满」可被观测），再 `offline`
  收尾。

---

### 4.9 中断面：这颗设备能因什么爆中断，以及我们各自的业务

#### 4.9.1 本机事实（先说硬件给的是什么）

`8086:550b` → `e1000_pch_mtp`（MTP/I219 家族，PCH 路径，`mac.type >= pch_lpt`）。
能力项里**只有 MSI，没有 MSI-X**（Linux 侧同理：`FLAG_HAS_MSIX` 只在
82574/82583 上置位）。所以本机是：

```
Control: I/O- Mem+ BusMaster+ ... DisINTx+       ← INTx 已被禁用
MSI: Enable+ Count=1/1 Maskable- 64bit+          ← 单向量，不可 mask
Address: 00000000fee01058  Data: 0000
```

含义：**所有中断原因被硬件 OR 到同一条 MSI message 上**，`Data=0`
说明没有 per-cause 编码，驱动必须自己读 `ICR` 才知道是谁。软件侧不存在
「区分向量」这条捷径，`ICR` 既是「原因表」也是「应答口」。

#### 4.9.2 原因全集（`ICR`，Linux `defines.h` 与本仓 `csr_bits.hpp::icr` 一致）

| bit | 名称 | 硬件含义 | 在本机（I219 单 MSI）上的可达性 | 我们的业务（若 arm 中断） | 是否启用 |
|---|---|---|---|---|---|
| 0x1 | `TXDW` | TX 描述符写回（`RS` 置位、受 `TXDCTL.WTHRESH` 成批） | 是 | `tx_reclaim()`：推进 `next_to_clean`、释放缓冲、更新 `tx_stuck_us` | ✅ |
| 0x4 | `LSC` | 链路状态变化（MAC 侧对 PHY 结论翻转） | 是（插拔/对端开关） | 只更新 `link/link_gen` 并置「待对账」标志；**不启停 TX/RX** | ✅ |
| 0x8 | `RXSEQ` | 接收序列错误（半双工/线序异常） | 铜缆全双工下几乎不出现 | 计数；**主要用途是 CI 注入**（见 4.9.4） | ✅（只计数） |
| 0x10 | `RXDMT0` | RX 空闲描述符跌破 `RCTL.RDMTS` 阈值（Linux 默认 `RDMTS_HALF`） | 是，且是**最先**出现的那一个 | `rx_refill()`：补 buffer + 写 `RDT` | ✅ |
| 0x40 | `RXO` | 接收溢出（FIFO 满 / 无描述符可写） | 是（补货跟不上时） | 计数 + 标记「丢包已发生」；部分家族要重启接收单元，**Linux 在 PCH 上只是唤醒**，我们同样只记账 | ✅（只计数） |
| 0x80 | `RXT0` | RX 定时器到期且有描述符待处理（频度受 `RDTR/RADV/ITR` 节流，**不是一包一次**，见 4.9.5） | 是，正常收包的主信号 | `rx_drain()`：扫完所有 `DD/EOP`、交包、再补货 | ✅ |
| 0x200 | `MDAC` | MDIO 访问完成（`MDIC` 命令结束） | 是 | **不写**：我们固定轮询 `MDIC.READY`，不用中断 | ❌ |
| 0x10000 | `SRPD` | 小包检测（管理过滤特性） | 取决于固件/AMT | 不做 | ❌ |
| 0x20000 | `ACK` | 收到 ACK 帧（管理特性） | 同上 | 不做 | ❌ |
| 0x40000 | `MNG` | 可管理性事件（ME/AMT 动了东西） | 同上；但它是「固件在碰设备」的唯一早期信号 | 只计数、只告警（可用于诊断 ME 改写环） | ❌（计数走轮询读 ICR） |
| 0x400000 | `ECCER` | 不可纠正 ECC 错误（PCH LPT+；**与 82574 的 `TXQ0` 同位**） | 是 | `PBECCSTS` 取 corr/uncorr 计数 → **fail closed**：停 TX/RX、进 `failed`，不复位 | ✅（致命） |
| 0x100000 / 0x200000 | `RXQ0/RXQ1` | MSI-X 队列向量 | **不可达**（无 MSI-X） | 无 | ❌ |
| 0x400000 / 0x800000 | `TXQ0/TXQ1` | 同上（`TXQ0` 与 `ECCER` 同位，靠家族区分语义） | **不可达** | 无 | ❌ |
| 0x1000000 | `OTHER` | MSI-X 的「其它」向量汇总 | **不可达** | 无 | ❌ |
| 0x80000000 | `INT_ASSERTED` | 该中断确实由本设备产生 | MSI 模式不作为判据；legacy 共享 IRQ 必须看 | 仅 legacy 路径用于「不是我的中断就返回」 | 只读 |

三条容易踩的：

1. **`ECCER` 与 `TXQ0` 共用 bit 22**：同一位在 82574 上是队列中断、在
   PCH LPT+ 上是 ECC 致命错误。按家族解释，不能只看位。
2. **`RXSEQ` 不是「链路错」**：Linux 拿它做 MSI 自检，因为它是唯一
   「能被软件用 `ICS` 注入、又不产生真实副作用」的原因。
3. **`MNG` 不是垃圾**：它出现＝ME 在动这颗设备。我们不处理它，但值得
   计数，因为「环被谁改了」的第一手线索在这里。

#### 4.9.3 单向量 ISR 的六步纪律

```text
① icr = read(ICR)          ← 一次读同时完成「应答」与「取原因」
② if (icr == 0) return      ← 共享 legacy IRQ 的假中断
③ 按位分派 → 只置「待办标志 / 计数」，ISR 里不做重活
④ 处理不了的原因：记一次 + 从 IMS 永久摘掉（mask-on-fault）
⑤ 重新 arm：IMS = 已处理原因集合           ← 见下面的 IAME 陷阱
⑥ 退出
```

**`ICR` 读清 + IAME 自动屏蔽**：Linux 在 `configure_rx` 里置
`CTRL_EXT.IAME` 并写 `IAM=0xFFFFFFFF`，此后**读 `ICR` 会顺带把全部中断
屏蔽掉**。所以：

- 「读 `ICR` → 处理 → 写 `IMS` 重新放行」是**必须成对**的动作，
  漏了第 ⑤ 步，中断从此静默丢失，且没有任何报错；
- 反过来，若不知道 IAME 是否被固件/init 打开，就不能假设「`IMS` 写一次
  永久有效」——这是跨二进制残留的一个真实抓手，必须写进 online 的
  「接管与静默」清单（读 `CTRL_EXT` 并记录 IAME 状态）。

**`IMS`/`IMC` 不是赋值语义**：`IMS` 只置位、`IMC` 只清位，写 `0` 到
`IMS` 不会关掉任何东西。对象接口应按动作命名：
`irq_mask_set(uint32_t)` / `irq_mask_clear(uint32_t)`，禁止出现
`IMS = ...` 这种「看起来像赋值」的写法。

#### 4.9.4 我们现在是纯轮询，但 `ICR` 仍然有用

`IMC=~0` 只关**投递**，不关**锁存**：原因位照样会被硬件置起。于是：

- 轮询路径可以照常读 `ICR` 当**事件日志**（`lsc_count`、`rxo_count`、
  `mgng_count`、`eccer_count`），代价是一次 MMIO 读，不需要中断；
- 这条「读 ICR 得计数」也顺手验证了中断源真的会跳——只是没接线；
- 反过来，`RXT0/RXDMT0/TXDW` 在轮询模式下**没有对应状态位可扫**：
  收包看描述符 `DD`、TX 完成看 `DD`，而「快没货了」只能靠
  `RDH/RDT` 差值自己算。别指望在 `ICR` 之外找到它们。

CI 的两个杠杆（都只依赖 `ICS` 软件注入，不需要网线/对端）：

```text
@case E1000-IRQ-1  注入式自检（Linux 的 MSI 自检同款）
@cmd e1000e irq inject RXSEQ      → 写 ICS.RXSEQ
@cmd e1000e irq stats
@has icr_last & RXSEQ             ← 证明「硬件→ICR→软件」这条路通
@assert irq_delivered 仅在 arm 后为真

@case E1000-IRQ-2  未处理原因不得变成风暴
@cmd e1000e irq inject SRPD       → 一个我们声明「不处理」的原因
@cmd e1000e irq stats
@assert spurious_count 递增 1，且该位已被 mask-on-fault 摘掉
```

#### 4.9.5 RX 中断的频度：不是「一包一次」

容易想当然的一点：**`RXT0` 是「收包」的定时器中断，但默认配置下它不代表
「每收到一个包就中断一次」**。频度被四个旋钮叠在一起决定：

| 旋钮 | Linux 默认（本机 PCH） | 作用 |
|---|---|---|
| `RDTR`（Receive Delay Timer） | 0（`RxIntDelay` 默认 0） | 收到包后延迟多久再报；0 = 立即模式。param.c 注释：**设成非 0 硬件很可能挂死**，所以 Linux 一律 0 |
| `RADV`（Absolute Delay） | 8（≈ 8.192 µs） | 绝对上限：无论 RDTR 怎样，最晚这么久必须报 |
| `ITR`（Throttling Rate） | 动态（`InterruptThrottleRate=3`）：100M/10M 固定 **4000/s**，1G 动态 **4000–70000/s** | 全局中断节流；`ITR` 寄存器单位 256 ns |
| `CTRL_EXT.IAME` | 1（`configure_rx` 里置） | 读 `ICR` 自动屏蔽全部，ISR 期间不再来 |

所以「一包一中断」只在**RDTR=0、RADV=0、ITR=0、IAME=0** 这个组合下才近似
成立。本机实际是 1G 链路上 4 000–70 000 次/秒的中断上限，配合 NAPI 批量收包
——**几乎总是一批包一次中断**。

更要紧的是反过来的坑：**`ICR` 的原因位是粘滞位，不是计数器。**

```
两次读 ICR 之间来了 N 个包
  → ICR 只置 1 位 RXT0（不是 N）
  → MSI 也只再来 1 条 message（cause 已置位，硬件不重复发）
```

因此 ISR **必须把环抽干**（drain）：一条中断对应「现在有 0..N 个包待收」，
不是「刚好一个包」。若照「一个中断处理一个包」写，环里剩下的包会一直
等到下一次中断——而那一次中断要等新包到达才产生，于是旧包被扣住。

同理，`RXDMT0` 是**另一条**独立原因（空闲描述符跌破阈值），和「收到包」
不是一回事；它比 `RXT0` 先出现，是补货的提前量而不是收包的信号。

对我们（轮询）的对应关系：轮询没有这个问题——每轮直接把环扫到空；
若将来 arm 中断，业务必须是

```text
on RXT0/RXDMT0/ECCER 任一 → rx_drain(budget) 扫完所有 DD 描述符 → refill → 重新 arm
```

而不是「一次中断一个包」。

---

#### 4.9.6 TX 中断的频度：也不是「一个描述符一次」

分三层看，每层粒度都不同：

| 层 | 粒度由谁决定 | Linux 实际 |
|---|---|---|
| **写回（DD 置位）** | 描述符的 `RS` 位 + `TXDCTL.WTHRESH/GRAN` | **每包一次**：`txd_cmd = EOP\|IFCS\|RS` 只在 `e1000_tx_queue()` 循环**之后**加到**最后一个**描述符上；TSO/分片的中间描述符不带 `RS`。PCH 家族不写 `TXDCTL`（默认 `WTHRESH=0`，来一个写回一个）；82571/80003 才置 `WTHRESH=1+GRAN` |
| **中断延后** | 描述符 `IDE` 位 + `TIDV`/`TADV` | 默认 `tx_int_delay=8`（`TIDV`）、`tx_abs_int_delay=32`（`TADV`）；`IDE` 只在 `tx_int_delay != 0` 时置。注意 `IDE` 延迟的是**写回本身**（DD 也晚到），不只是中断 |
| **中断投递** | `ITR` 节流 + `ICR` 粘滞位 + `IAME` | 与 RX 共用同一条 MSI 和同一个 `ITR`；`TXDW` 是粘滞位，N 次写回 → 1 位 → 1 条 message |

所以精确说法是：

- **DD 写回**：约等于每包一次（每包最后一个带 `RS` 的描述符）；
- **中断**：一批包一次，且与 RX 共享同一条向量——`TXDW` 与 `RXT0` 必须靠
  `ICR` 分派，不能靠向量分。Linux 的 NAPI poll 里 `e1000_clean_tx_irq()`
  一次扫完所有 `DD`，就是这个原因。

两条给我们的纪律：

1. **`RS` 必须置**（每帧最后一个描述符）。不置 `RS` → 硬件永远不写回 `DD`
   → 我们的 `tx_stuck_us` 会把「正常发送」误报成「永久卡死」。
2. **`tx_reclaim()` 必须扫到第一个 `DD=0` 为止**（硬件按环序写回），一次
   中断/一轮轮询回收 0..N 个描述符，不能「回收一个就返回」。

顺带一个对我们有利的点：**不置 `IDE` 就没有写回延迟**，DD 在包发完立刻
置位，轮询看到的延迟只是 poll 周期本身。Linux 置 `IDE` 是为了压中断率，
我们纯轮询不需要，所以 `TIDV`/`TADV` 保持 0。

---

#### 4.9.7 寄存器读的副作用清单（ISR 里能读什么，不能读什么）

结论先说：**大部分读是安全的；真正「读一下就改变世界」的只有 `ICR`
和统计计数器**。但 `ICR` 的副作用是双层的，足以让「随手打印一下寄存器」
变成事故。

`ICR` 读一次同时做三件事：

1. **清掉已置的原因位**（`R/clr`，`regs.h` 行尾就写着）；
2. **把 `IAM` 的内容写进 `IMC`** —— Linux 在 `configure_rx` 里写
   `IAM=0xFFFFFFFF` 并置 `CTRL_EXT.IAME`，于是**读 ICR 等于把全部中断
   屏蔽掉**；
3. 于是「读 ICR」既是唯一的应答动作，也是**不可重复**的动作：第二个
   读的人看到的是 0。

I210 手册（`335761 ... v1_8`）把这三件事写得很清楚，值得逐条对照：

| 出处 | 原文要点 |
|---|---|
| §6.3.3.1.2 | `ICR bits are cleared on register read.`（读清） |
| §6.3.3.5 IAM | `An ICR read or write has the side effect of writing the contents of this register to the IMC register`（读 ICR 顺带自动屏蔽） |
| §6.3.3.3 IMS | 写 1 置位、写 0 **不变**；要关必须写 `IMC`（`IMS` 没有赋值语义） |
| §6.3.3.2 ICS | `Writing a 1b in an ICS bit causes the corresponding bit in the ICR register to be set` —— 软件**注入**原因 |
| §7.8.17 `GPIE.NSICR` | `NSICR=0` 时读清**有条件**：`IMS≠0` 且真实断言（`ICR.INTA=1`）才清；`IMS=0` 时无条件清 |

最后一条特别值得记：**在 `IMS=0` 的纯轮询态下，读 `ICR` 是无条件清的**。
这正是我们「轮询读 `ICR` 当事件日志」可行的依据，也说明这份日志**必须
自己累加**，不能隔一会儿再读一次「看看还有什么」。

`ICS` 的存在理由也在手册里：软件要往 `ICR` **置**位。三个真实用途：

1. **自检**：Linux `e1000_test_msi_interrupt()` 写 `ICS.RXSEQ`，
   证明「硬件→ICR→MSI→ISR」整条路是通的，而不用网线；
2. **补发**：MSI-X 的 tx handler 若没把环清完，直接
   `ew32(ICS, tx_ring->ims_val)` 给自己再来一发；
3. **re-arm**：手册原话「re-arm interrupts the driver didn't have time to
   handle in the current routine」。

顺带解释了 `IMS`/`IMC` 为什么要拆成两个寄存器：**避免 read-modify-write**
（§6.3.3.8 对 `EIMS`/`EIMC` 的说明：`more "thread safe" by avoiding a
read-modify-write operation`）。所以我们的接口必须按动作命名，不能写成
`IMS = mask`。

**其它读操作的安全性与陷阱**：

| 寄存器 | 读的副作用 | 我们的处理 |
|---|---|---|
| `ICR` | 清原因 + 自动屏蔽 | **单消费者**；读一次就累加进对象 |
| `IMS` | 无（返回当前掩码） | 可随时读，用于 `status` |
| `STATUS` | 无（`LU`/速度/`LAN_INIT_DONE`） | 安全 |
| `RDH/TDH/RDT/TDT` | 无（写才是门铃） | 安全；轮询靠它算余量 |
| `RCTL/TCTL/TDBAL…` | 无（读回是校验手段） | 安全，正是「零化后回读」的依据 |
| `MDIC` | 无（**写**才发起 PHY 访问） | 安全，但别在 ISR 里轮询它 |
| 统计计数器（`GPRC`/`GPTC`…） | **读清**（`ich8lan.c` 注释：`Clear all of the statistics registers (clear on read)`） | 快照命令必须「读一次 → 存进对象」，否则 `e1000e regs` 会把计数抹掉 |

**I210 与 I219 的边界**：I210 是 `igb` 家族，有 `EICR`/`EICS`/`EIMS`/`EIAC`
和 5 个 MSI-X 向量，`EICR` 在 MSI-X 模式下「读不清、写 1 清」；我们的
I219 走 `e1000e` 家族，**没有 MSI-X**，只有 `ICR` 一条路（`e1000e` 全代码
里连 `GPIE` 都不写）。寄存器**语义同源**可以互相印证，但**模型不能照搬**：
igb 那套 `EICR` 自动清除的花活在 I219 上不存在。

---

#### 4.9.8 结论对着当前范围口径

- **现在（`IMC=~0` 纯轮询）**：唯一要写的「中断业务」是 `ICR` 计数面 +
  `irq inject` 自检命令；不装 ISR、不碰 `IAM`、不改 `CTRL_EXT`。
- **将来 arm（单独一跳）**：只需实现 `TXDW / LSC / RXDMT0 / RXT0` 四个
  业务，`RXO / RXSEQ` 只计数，`ECCER` fail-closed，其余**永不启用**。
- **不要**为了「看起来完整」把 `MDAC/SRPD/ACK/MNG` 也拉进 `IMS`——
  Linux 自己也只在 MSI-X 的 other 向量里才碰它们。

---

## 5. 与 r8169 的差异（不能照抄的地方）

| 维度 | r8169 | e1000e | 后果 |
|---|---|---|---|
| 间接访问 | PHYACC/ERI，单一窗口 | `MDIC` + `KMRNCTRLSTA` + EMI + NVM SPI + PCH flash | PHY 状态机要带「窗口/页/共享信号量」子态 |
| 固件共存 | 基本无 | AMT/管理引擎、`DRV_LOAD`、DMoff、ULP | 上电/复位顺序受固件影响；必须先读 `FWSM` 分支 |
| 家族分支 | 基本一套 | 82571/80003/ICH8/ICH9/ICH10/PCH/PCH2/LPT/SPT/CNP/TGP/ADP/MTP/LNP/PTP/NVP | 同一 phase 内部分支极多，必须按 `mac_type` 剖面化，不能 if 散落 |
| 队列/中断 | 单队列、可先轮询 | 多队列；MSI-X 仅 82574/82583 有，PCH 只到 MSI，legacy 回退 | 中断子状态机更复杂；MSI 还有 errata 自检测试 |
| NVM | 简单 | SPI/Flash、PCH 独立 flash 窗口、校验和、写保护 | NVM 读失败是常见真机故障，必须独立 phase |
| QEMU 覆盖 | 有 8168 模型 | 只有 82574L 模型（`-device e1000e`），**没有 I219 模型** | CI 只能覆盖 82574 分支；PCH 分支必须真机 + `status` 里标出实际分支 |

**结论**：共享核心可以借 r8169 的「寄存器原语 + 纯轮询 + 显式 phase」骨架，
但 **PHY/NVM/固件三段必须按 e1000e 自己的门槛重写**，不能抽象成通用 PHY 层。

---

## 6. 关于 Linux `FLAG_*` 的处理（设计决策点）

现状：ABI 头里明确不收 `FLAG_*`（它们是板级驱动策略）。但状态机确实需要
「这颗芯片支持什么」。建议：

- **不进 ABI**，在驱动侧建一份 `capability profile`，来源优先级：
  1. `device::id` → `mac_type`（编译期表）；
  2. 运行时读：`FWSM.FW_VALID`、`CTRL_EXT.LSECCK`、`STRAP`、NVM 字；
  3. 少量「同 mac_type 但板级不同」的差异，用 `device_id` 显式表补。
- 剖面字段只保留**影响状态迁移**的项：`has_msix`、`has_amt`、`has_flash`、
  `has_wol`、`rar_count`、`mta_count`、`pba_kb`、`max_frame`、`phy_kind`、
  `nvm_kind`。其余（TSO/VLAN/时间戳）等做功能时再加。
- **禁止**把 Linux 的 `FLAG_*` 名字搬进来，避免下一个人以为数值语义一致。

---

## 7. 需要设计方拍板的点

1. **首批目标家族**：只做 PCH/I219（真机），还是同时做 82574L（TCG 可回归）？
   两者状态机骨架相同，但 PHY/NVM 分支不同；同时做会让 CI 立刻有覆盖。
2. **中断策略**：第一版是否先纯轮询（像 r8169 M0.2），把 MSI-X 留到独立一跳？
   若先轮询，`running` 的判据改为「计数器增长」而不是 `IMS`。
3. **AMT/管理固件**：是否要求与 ME 共存？若否，可以在 `quiesced` 直接
   `release_hw_control` 并跳过 `FWSM.FW_VALID` 分支，状态机显著变窄。
4. **多队列**：第一版只做 queue 0（Linux 默认单环），还是把多队列/多向量
   纳入状态机？建议只做 queue 0，但 `configured` 的环描述保留 queue 参数。
5. **是否保留 init.elf 探针**：新 device 对象只给 kernel.elf；init.elf 侧是
   完全退出 e1000e，还是保留只读身份探针？
6. **复位策略**：运行期链路掉时，我们是否也做「整机复位」？
   Linux 按家族有 `RESTART_NOW`；建议第一版只做「停 TX、重等链路」，
   整机复位留给显式命令，避免自动复位掩盖问题。
7. **链路靠谁对账**：第一版没有内核定时器，是否需要引入一个低频
   `link_poll` kthread？还是只在 kshell 的 `link poll / link wait`
   命令里对账（链路状态在两条命令之间可能过期）？建议先命令驱动，
   但在 `status` 里明确打印 `link_stale_ms`。
8. **离线时是否 PHY 掉电**：掉电省功耗但失去链路事件（只剩 WoL）；
   若要 CI 能反复演练 link-up/down，`offline` 是否保持 PHY 上电？
9. **`status` 字段冻结**：一旦 CI 用例写了 `@has`，字段名就变成事实上的契约，
   需要设计方确认后当 spec 维护。

---

## 8. 附：Linux 函数 → phase 速查

| 函数（文件） | 负责的状态迁移 |
|---|---|
| `e1000_probe`（netdev.c） | absent → located → quiesced → reset_done → nvm_ready |
| `e1000_sw_init`（netdev.c） | quiesced（中断能力 + `IMC=~0` + `DOWN=1`） |
| `e1000e_set_interrupt_capability`（netdev.c） | MSI-X→MSI→legacy 选择 |
| `get_variants`（`ich8lan.c` / `82571.c` / `80003es2lan.c`） | 家族参数与 PHY 类型 |
| `e1000_reset_hw_*`（mac 家族文件） | 硬件复位 + `AUTO_RD` + 中断清理 |
| `e1000e_validate_nvm_checksum_generic`（nvm.c） | `0xBABA` 校验 |
| `e1000e_reset`（netdev.c） | PBA/流控/`init_hw`/EEE/PHY 信息 |
| `e1000e_open`（netdev.c） | nvm_ready → configured → running |
| `e1000_configure_tx/rx`（netdev.c） | 环与 `RCTL/TCTL` |
| `e1000_irq_enable/disable`（netdev.c） | running ↔ （中断闸） |
| `e1000_watchdog_task`（netdev.c） | link_up ↔ link_down、统计、挂死检测 |
| `e1000e_has_link` / `e1000e_check_for_copper_link`（netdev.c / mac.c / ich8lan.c） | LSC 后的链路对账 |
| `e1000e_phy_has_link_generic`（phy.c） | `BMSR` 双读判 link（锁存位） |
| `e1000_phy_read_status`（netdev.c） | link-up 后的 PHY 全量快照 |
| `e1000e_get_speed_and_duplex_copper`（mac.c） | 从 `STATUS` 取速度/双工 |
| `e1000e_config_fc_after_link_up`（mac.c） | 重协商流控 → `CTRL.RFCE/TFCE` |
| `e1000e_check_downshift`（phy.c） | 检测 PHY 自动降速 |
| `e1000_update_phy_info` / `e1000e_update_phy_task`（netdev.c） | link-up 2 s 后 PHY 诊断 + EEE |
| `e1000_intr*` / `e1000_msix_other`（netdev.c） | 只置 `get_link_status`，不读 PHY |
| `e1000e_down` / `e1000e_close`（netdev.c） | stopping → stopped |
| `e1000e_reinit_locked` / `e1000_reset_task` | 运行期复位（down+up） |
| `e1000_power_up/down_phy_copper`（phy.c） | PHY 掉电/上电子态 |
| `e1000_acquire_swflag_ich8lan`（ich8lan.c） | PCH 共享资源门槛 |

---

*本文是调研草案；状态枚举、命令面、`status` 字段在设计方确认前都可覆盖。*
