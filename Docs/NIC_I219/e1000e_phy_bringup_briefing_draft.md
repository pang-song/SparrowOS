# I219 PHY 补课笔记（真机上机前）

> 状态：**draft / 学习笔记**，不是接口契约，也不代表代码已落地。
> 目的：给 I219（`00:1f.6`，`8086:550b`）真机测试做 PHY 侧的知识对齐。
> 参考源：Linux 7.3.5 `drivers/net/ethernet/intel/e1000e/`
> （下文 `phy.c:L129` 之类均指该目录下的文件与行号）。
> 现有设计文档：`e1000e_pch_lifecycle_draft.md`、`e1000e_controller_draft.md`、
> `e1000e_contract_probe_draft.md`。

---

## 0. 先纠正一个名字

Linux 7.3.5 `hw.h:109-110`：

| Device ID | Linux 名字 |
|---|---|
| `0x550A` | `E1000_DEV_ID_PCH_MTP_I219_LM18` |
| `0x550B` | `E1000_DEV_ID_PCH_MTP_I219_V18` |

本机是 `8086:550b`，按 Linux 命名是 **I219-V18**，不是 LM18。
早期文档写成 “I219-LM 18” 是笔误；家族判定（`e1000_pch_mtp`）两者相同，
不影响寄存器路径，但日志里别再把型号写错。

---

## 1. I219 的 PHY 到底是什么

- I219 不是“MAC + 外挂 PHY”，而是 PCH 里的 **集成 LAN PHY**；
  Linux 把它归到 I217 家族：PHY ID 期望 `0x015400A0`（`phy.h` `I217_E_PHY_ID`）。
- MAC 与 PHY 之间不是 MDIO 总线直连，而是 **Kumeran（KMRN）** 内部链路。
  站在软件角度只有两条路：
  1. `MDIC`（BAR0 `0x20`）间接发 clause-22 MDIO 事务；
  2. `KMRNCTRLSTA`（MAC CSR）配置 Kumeran 本身（超时、in-band 参数等）。
- PHY 寄存器**不占 BAR0 偏移**。任何 `BAR0 + 0x??` 直接读 PHY 的想法都是错的；
  必须经 `MDIC` 窗口。

### 1.1 三条访问通道

| 通道 | 入口 | 用途 | 关键约束 |
|---|---|---|---|
| MII / MDIC | `MDIC` | 标准寄存器 0..31（BMCR/BMSR/PHYSID/ADVERTISE/…） | **addr 随 page**：page 0（IEEE 0..15）= addr 2；page≥768 = addr 1（见下）；轮询 `READY`；查 `ERROR`；回读 reg 字段必须等于请求值 |
| HV 分页 | `PHY_REG(page, reg)` 编码 | PCH PHY 的高页寄存器（769/770/776/779…） | phy addr = 2（page < 768）或 1（page ≥ 768）；page ≥ 768 时低 5 位是寄存器号 |
| KMRN | `KMRNCTRLSTA` | Kumeran 链路参数（不是 PHY 寄存器） | 与 PHY 分页是两套东西，别混 |

补充：

- `HV_INTC_FC_PAGE_START = 768`（`phy.h:107`）。page 0 与 page 768 在 HV 访问里
  都落到“普通页 0”，但 **phy addr 不同**（0 → 2，768 → 1）。
- `BM_WUC_PAGE = 800` 走单独的唤醒窗口（地址/数据端口 + opcode `0x11/0x12`），
  不是普通分页；本驱动目前明确不实现（生命周期 draft §4 已书面留白）。
- page 1..767 是 vendor debug 寄存器，走 addr/data 端口
  （`e1000_access_phy_debug_regs_hv`，`phy.c:3044`），I82577 用 reg 16/17。
- **地址规则的权威实现**（`__e1000_read_phy_reg_hv` / `__e1000_write_phy_reg_hv`）：
  `phy_addr = (page >= 768) ? 1 : 2`；page≥768 时先写 reg 31
  （`IGP01E1000_PHY_PAGE_SELECT`）= `page << 5`。因此 **page 0 的 BMCR/BMSR/
  PHYID 在 addr 2，不在 addr 1**。I219 数据手册 §9.3 的“general registers 在
  PHY address 01”与 Linux 这版实现的命名相反；以 Linux 驱动为准。
  2026-11-26 H0 的只读探针用 addr 1 读到全 0，不能据此判 PHY 不可达。

### 1.2 MDIC 事务的完整判据

`e1000e_read_phy_reg_mdic`（`phy.c:129`）/ `write`（`phy.c:208`）：

```
MDIC = data[15:0] | (reg << 16) | (phy_addr << 21) | OP
轮询 READY（最多 640*3 次 × 50us）
成功条件（三条同时满足）：
  READY=1
  ERROR=0
  回读的 reg 字段 == 请求的 reg
```

只等 `READY` 不看 `ERROR` / reg 回显，会把“读到了别的寄存器”当成成功。
PCH2（`0x1502/0x1503`）还要求每次事务后额外 100us；MTP 不吃这条，但保留无害。

---

## 2. 所有权：SWFLAG、ME、SMBus、ULP

PHY 访问前必须同时确认四件事，顺序不能乱：

1. **`EXTCNF_CTRL.SWFLAG`**（`ich8lan.c:1883`）
   - acquire：先等 SWFLAG 为 0（100 × 1ms），再置 1 并等它站住（1000 × 1ms）；
   - release：清 0；若发现已被别人清掉，记 debug，不假装成功；
   - **所有 HV/MDIC PHY 访问都应在持锁状态下做**。我们的实现也应遵守
     “acquire 在外、read/write 在内”，而不是每个寄存器各自抢锁。
2. **`FWSM.FW_VALID`**：ME 是否接管。置位时很多流程要让 ME 做，不能硬抢。
3. **`FWSM.RSPCIPHY`**：PHY 复位是否被 ME 允许。
   `check_reset_block`（`ich8lan.c:2182`）就是轮询这一位，最多 30 × 10ms。
4. **`EXTCNF_CTRL.GATE_PHY_CFG`**：硬件自动 PHY 配置闸门。
   PCH2 以上在 init 入口先 gate=1，非 ME 的 PCH2 在出口再 gate=0
   （`e1000_gate_hw_phy_config_ich8lan`，`ich8lan.c:2955`）。

### 2.1 PHY 可能在 SMBus 模式里

这是 I219 真机最常见的第一道坎：PCH 的 LAN PHY 默认可能挂在 SMBus 侧
（ME / ULP / PERST 都可能把它留在那里），此时 MDIC 读 PHY 会超时或 ERROR。

Linux 的处理（`e1000_phy_is_accessible_pchlan`，`ich8lan.c:176`）：

```
读 PHYSID1/PHYSID2（最多两轮）
成功 → 若 >= pch_lpt 且 ME 未接管：
         清 CV_SMB_CTRL.FORCE_SMBUS（PHY 侧）
         清 CTRL_EXT.FORCE_SMBUS（MAC 侧）
失败 →
  CTRL_EXT.FORCE_SMBUS = 1
  等 50ms（让 MAC 把之前的重试跑完）
  再读一次 PHYSID
失败 →
  toggle LANPHYPC
  清 CTRL_EXT.FORCE_SMBUS
  再读一次 PHYSID
```

`toggle_lanphypc_pch_lpt`（`ich8lan.c:254`）：

```
FEXTNVM3.PHY_CFG_COUNTER = 50ms
CTRL |= LANPHYPC_OVERRIDE
CTRL &= ~LANPHYPC_VALUE
flush；等 10~20us
CTRL &= ~LANPHYPC_OVERRIDE
flush
LPT+：轮询 CTRL_EXT.LPCD（20 × 5ms）后 msleep(30)
```

注意：**切换 PHY 接口期间 MDIC 事务会报 MDI error 是正常的**。
Linux 在切换前 `e1000e_disable_phy_retry()`，切换后再 enable；
我们的实现也要把“切换窗口内的失败”与“真的访问不到”区分开。

### 2.2 ULP（I218 超低功耗）

`e1000_disable_ulp_lpt_lp`（`ich8lan.c:1364`）在 `init_phy_workarounds` 一进门
就以 `force=true` 调一次。要点：

- 早退条件（`ich8lan.c:1370` 附近）：`mac < lpt`、I217 LM/V（`0x153a/0x153b`）、
  I218 LM2/V2（`0x15a0/0x15a1`）、`ulp_state == off`。
  **`0x550b` 不在早退名单里，所以这条流程会真跑。**
- ME 接管：`H2ME.ULP=0` + `ENFORCE_SETTINGS=1`，轮询 `FWSM.ULP_CFG_DONE`
  最长 2.5s；完成后清 `ENFORCE_SETTINGS`。
- 非 ME（本机 2026-11-02 基线 `FWSM=0x60000040`：`FW_VALID=0`）：
  先 toggle LANPHYPC → 解 `CV_SMB_CTRL.FORCE_SMBUS`（读失败就临时置
  `CTRL_EXT.FORCE_SMBUS`、等 50ms 再试）→ 清 MAC 侧 `FORCE_SMBUS`
  → `HV_PM_CTRL.K1_ENABLE=1`
  → 清 `I218_ULP_CONFIG1` 的有效位，再置 `START` 提交
  → 清 `FEXTNVM7.DISABLE_SMB_PERST`
  → 最后 `e1000_phy_hw_reset` + 50ms。

### 2.3 K1（MTP+）

`e1000_reconfigure_k1_params`（`ich8lan.c:298`）在 MTP 上：

```
FEXTNVM12.PHYPD_CTRL = P1
等 1ms
I217_PHY_TIMEOUTS(770,21).K1_EXIT_TO = 0xF00
```

调用点有两处：accessibility 检查之前一次，PHY reset 之后再一次
（`init_phy_workarounds_pchlan`，`ich8lan.c:341`）。

---

## 3. Linux 的 PHY 序列（按调用顺序）

```
probe → get_variants
  └─ init_phy_params_pchlan (ich8lan.c:508)
       ├─ phy.addr = 1, reset_delay_us = 100
       ├─ set_page = e1000_set_page_igp
       ├─ read/write = *_hv（不是 igp！）
       ├─ MTP: retry_count = 2, enable_phy_retry
       ├─ init_phy_workarounds_pchlan (ich8lan.c:341)
       │    ├─ gate_hw_phy_config(true)
       │    ├─ disable_ulp(force=true)
       │    ├─ acquire SWFLAG
       │    ├─ reconfigure_k1（MTP+）
       │    ├─ phy_is_accessible（SMBus 解绑 / LANPHYPC）
       │    ├─ release SWFLAG
       │    ├─ check_reset_block
       │    ├─ phy_hw_reset_generic (phy.c:2138)
       │    │    └─ CTRL.PHY_RST 脉冲 100us → 清 → 150~300us
       │    │       → get_cfg_done（10ms + LAN_INIT_DONE + 清 PHYRA）
       │    ├─ check_reset_block
       │    └─ acquire → reconfigure_k1 → release
       ├─ get_phy_id (phy.c:60)
       │    └─ 读 PHYSID1 / 20~40us / PHYSID2；0 或全 1 重试
       │       仍 unknown → set_mdio_slow_mode_hv → 再读
       └─ get_phy_type_from_id (phy.c:2273) → e1000_phy_i217
            └─ get_info = e1000_get_phy_info_82577（82577/82579/i217 共用）

open → e1000e_power_up_phy (netdev.c:3799)
  └─ BMCR.PDOWN = 0

reset → init_hw → setup_link (ich8lan.c:5283)
  ├─ CTRL.SLU = 1；清 FRCSPD/FRCDPX
  └─ copper_link_setup_82577 (phy.c:665)
       ├─ I82577_CFG(22) |= ASSERT_CRS_ON_TX | ENABLE_DOWNSHIFT
       ├─ I82577_PHY_CTRL_2(18) 的 MDIX 位 = auto
       └─ master/slave 配置
  └─ setup_physical_interface (ich8lan.c:5199)
       ├─ KMRNCTRLSTA.TIMEOUTS = 0xFFFF
       ├─ KMRNCTRLSTA.INBAND_PARAM |= 0x3F
       ├─ copper_link_setup_82577（同上）
       └─ e1000e_setup_copper_link
            ├─ phy_setup_autoneg：写 MII_ADVERTISE(4) + MII_CTRL1000(9)
            ├─ BMCR |= ANENABLE | ANRESTART
            └─ phy_has_link：BMSR 连读两次，最多 10 轮 × 10us
```

### 3.1 link/speed 到底从哪读

- link 判定优先看 **PHY `BMSR.LSTATUS`**，不是只看 `STATUS.LU`。
  两者通常一致，但 autoneg 刚完成时 MAC 侧 `LU` 可能滞后。
- speed/duplex 看 **MAC `STATUS`**：`SPEED_1000=0x80`、`SPEED_100=0x40`、
  `FD=0x01`（`mac.c:1316`）。
- link up 之后 Linux 还有一串 workaround（`check_for_copper_link_ich8lan`，
  `ich8lan.c:1521`）：TIPG 调整、EMI `I217_RX_CONFIG`、`I217_PLL_CLOCK_GATE`、
  1000M 时置 `HV_PM_CTRL.K1_CLK_REQ`、`FEXTNVM4` beacon 8us、`FEXTNVM6`、EEE。
  最小 TX 实验可以不做全，但 **1000M 链路稳定性**与这些有关；真机偶发丢包时
  先回来查这一节。

---

## 4. 和当前 kernel 代码的差距

当前 kernel 侧只有 `src/arch/x86_64/core_hardwares/e1000e/device_v1.cpp`
（TX-only v1）：

| 能力 | 现状 | 上 I219 需要补什么 |
|---|---|---|
| 家族门禁 | 只放 82574 / 82574LA / 82583V，I219 明确拒绝 | 放开 `pch_mtp`，或另开 `device_v2` PCH 路径 |
| MDIC 原语 | 契约位已有（`csr.hpp:MDIC`、`csr_bits.hpp:mdic`），无实现 | read/write + READY/ERROR/reg 回显 + 有界超时 |
| HV 分页 | `phy.hpp` 只有常量，无访问函数 | `phy.addr` 规则、page select、lock 内访问 |
| SWFLAG | 位常量已有（`csr_bits.hpp:extcnf::SWFLAG`） | acquire/release + 关闭中断下的等待 |
| FWSM / RST 判定 | 常量已有 | `RSPCIPHY` / `FW_VALID` / `ULP_CFG_DONE` 判读 |
| PHY 复位 | 位常量已有（`CTRL.PHY_RST`） | 脉冲 + `LAN_INIT_DONE` + 清 `PHYRA` |
| ULP / SMBus / LANPHYPC | 常量齐 | 流程未实现 |
| MAC 读取 | v1 不读 MAC（依赖固件留的 RAR0） | PCH 路径需要复位后重读 RAR0（`AV=1`） |
| link 判定 | 无 | BMSR + STATUS；没有 link 时 TX 仍可能出 DD，要如实记录 |

注意：`device_v1.cpp` 的 `quiesce()` 会清环寄存器并回读，但**完全不碰 PHY**。
对 I219 来说，这意味着“设备被留在固件/ME 给的状态里”。如果只是验证 TX
门铃→DD 闭环，这未必不够；但链路、速率、EEE、K1 都不在我们的控制内，
判读时要明确写“PHY 仍是上游状态”。

---

## 5. 真机上机的最小验证顺序（只读优先）

建议按“先证 PHY 可达，再谈链路，最后才动复位/ULP”推进：

1. **读身份**（只读，不写）
   - `MDIC` 读 PHYSID1(2) / PHYSID2(3)；PCH 的 page 0 用 **addr 2**
     （82574 用 addr 1；以 profile 的 HV 规则为准）；
   - 期望 `0x015400A0`，低 4 位是 revision；
   - 同时记录 `FWSM`、`EXTCNF_CTRL`、`STATUS`、`CTRL_EXT`、`CTRL`。
2. **判 SMBus 状态**（仍只读）
   - 读 `CV_SMB_CTRL(769,23)` 的 `FORCE_SMBUS`；
   - 读 `CTRL_EXT.FORCE_SMBUS`；
   - 若 ID 读不到：先不要 reset，按 §2.1 的“FORCE_SMBUS 50ms 重试”做，
     仍失败才考虑 LANPHYPC。
3. **读链路**（只读）
   - `BMSR(1)` 连读两次看 `LSTATUS`；
   - `STATUS` 看 `LU/SPEED/FD`；
   - `BMCR(0)` 看 `PDOWN`（应为 0）。
4. **才允许写**
   - 清 `BMCR.PDOWN`（power up）；
   - setup_link：`CTRL.SLU=1`、清 FRCSPD/FRCDPX；
   - `I82577_CFG |= ASSERT_CRS_ON_TX|DOWNSHIFT`、`PHY_CTRL_2=auto MDIX`；
   - 写 advertise + `BMCR |= ANENABLE|ANRESTART`；
   - 轮询 BMSR，记录 link/speed。
5. **最后才是** PHY reset / ULP / LANPHYPC。理由：这三件事都会让 PHY
   短暂不可访问，失败时很难区分“本来就不通”与“被我们弄坏了”。

真机日志至少要能回答：

```
PHY: id=… rev=… (expected 0x015400a0)
PHY: FWSM=… FW_VALID=… RSPCIPHY=… ULP_CFG_DONE=…
PHY: EXTCNF_CTRL=… SWFLAG=… GATE_PHY_CFG=…
PHY: CV_SMB_CTRL=… FORCE_SMBUS(PHY)=… FORCE_SMBUS(MAC)=…
PHY: BMCR=… PDOWN=… BMSR=… LSTATUS=… STATUS=… LU=… speed=… fd=…
```

---

## 6. 容易踩的坑（本机相关）

| 坑 | 说明 |
|---|---|
| 把 MDIC 当普通 MMIO | `MDIC` 是命令+数据窗口；写完必须轮询，不能“写后即读” |
| 只看 READY 不看 ERROR/reg 回显 | 会把切换接口期间的 MDI error 当成功 |
| PHY addr 用错 | standard MII 用 1；HV page <768 用 2；page ≥768 用 1 |
| page 0 与 768 混用 | 两者都映射到普通页 0，但 phy addr 不同 |
| 在 SWFLAG 外访问 | ME/固件可能同时持有；表现为随机 ERROR |
| 以为 ULP 对 I217 一定跑 | I217 LM/V 有早退；**I219 0x550b 没有**，会真跑 |
| 以为 `FWSM.FW_VALID=0` 就一定没有 ME | 还要看 `RSPCIPHY`、`EXTCNF_CTRL`、`CTRL_EXT` |
| 没插线就判驱动失败 | 无 link 是合法状态；TX 仍可能拿到 DD，帧死在 PHY |
| 1000M 下忽略 post-link workaround | `I217_PLL_CLOCK_GATE` / `K1_CLK_REQ` / `FEXTNVM4` 与稳定性有关 |
| 拿 I210/I211 数据手册套 | I210/I211 是 `igb`，不是 `e1000e`（已有文档反复强调） |

---

## 7. 参考行号速查（Linux 7.3.5）

| 主题 | 位置 |
|---|---|
| PHY ID 读取 | `phy.c:60` `e1000e_get_phy_id` |
| MDIC 读 / 写 | `phy.c:129` / `phy.c:208` |
| IGP page select | `phy.c:338` `e1000_set_page_igp` |
| 82577 copper setup | `phy.c:665` `e1000_copper_link_setup_82577` |
| autoneg advertisement | `phy.c:958` `e1000_phy_setup_autoneg` |
| autoneg 启动 | `phy.c:1117` `e1000_copper_link_autoneg` |
| PHY reset（通用） | `phy.c:2138` `e1000e_phy_hw_reset_generic` |
| PHY type 表 | `phy.c:2273` `e1000e_get_phy_type_from_id` |
| power up / down | `phy.c:2745` / `phy.c:2768` |
| HV 读 / 写 | `phy.c:2796` / `phy.c:2904` |
| debug 页访问 | `phy.c:3044` |
| 82577 PHY info | `phy.c:3207` |
| swflag acquire | `ich8lan.c:1883` |
| phy_is_accessible | `ich8lan.c:176` |
| LANPHYPC toggle | `ich8lan.c:254` |
| K1 reconfigure | `ich8lan.c:298` |
| PHY workarounds 总入口 | `ich8lan.c:341` |
| PCH PHY 参数初始化 | `ich8lan.c:508` |
| ULP disable | `ich8lan.c:1364` |
| link 变化处理 | `ich8lan.c:1521` |
| reset block 检查 | `ich8lan.c:2182` |
| mdio slow mode | `ich8lan.c:2561` |
| gate PHY cfg | `ich8lan.c:2955` |
| post PHY reset | `ich8lan.c:3007` |
| setup_physical_interface | `ich8lan.c:5199` |
| setup_link（PCH LPT+） | `ich8lan.c:5283` |
| get_cfg_done | `ich8lan.c:5835` |
| speed/duplex 读取 | `mac.c:1316` |
| open 时 power up | `netdev.c:3799` |
| MTP info（pba/flags/ops） | `ich8lan.c:6204` |

---

## 8. 一句话总结

I219 的 PHY 不是“读个 ID 就完事”：它是 PCH 集成 PHY（I217），
要经 `MDIC` + HV 分页访问，前有 SMBus/ME/ULP/SWFLAG 四道门。
真机测试最稳的顺序是 **先只读证明可达（PHY ID + FWSM + SMBus 状态）**，
再动 `BMCR.PDOWN` 与 autoneg，最后才考虑 PHY reset / ULP / LANPHYPC。
当前 kernel v1 是 TX-only 且明确拒绝 I219；要上真机，至少需要补
MDIC 原语、PHY 可达性判定、以及“谁负责 PHY 初始化”的明确决定。
