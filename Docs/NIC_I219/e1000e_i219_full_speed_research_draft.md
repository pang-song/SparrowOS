# I219 千兆链路研究：为什么我方 bring-up 之后只有 10M — draft

> 状态：**研究草案（draft）**，未上机验证，不代表接口契约。
> 触发：H2b–H3.1 实机全程 `link state=up speed=10 fd=1`。
> 参考源码：`/mnt/huge_data/custom-kernel/linux-vfio/src/linux-7.3.5/drivers/net/ethernet/intel/e1000e/`
> （下文 `ich8lan.c:NNN` / `phy.c:NNN` 均指该目录）。
> 机器事实与原始寄存器采样只落在 `real_mechain_test` 仓，本文只写机制与判据。

---

## 0. 结论先行

我方 bring-up 复刻的是 Linux 的 **probe 半段**（`e1000_init_phy_workarounds_pchlan`），
但漏掉了 Linux 在 **open/reset 半段**才做的三件事：

1. `e1000_reset_hw_ich8lan`（`ich8lan.c:4834`）—— **整芯片复位**
   `CTRL.RST | CTRL.PHY_RST`（不是只脉冲 PHY_RST），并清 `LAN_INIT_DONE`；
2. `e1000_post_phy_reset_ich8lan`（`ich8lan.c:3007`）—— 复位后的
   `BM_PORT_GEN_CFG` 主机唤醒位清除、`sw_lcd_config`（NVM 扩展配置）、
   `oem_bits_config`（GBE_DIS/LPLU + 重启自协商）；
3. `e1000_reset_hw_ich8lan` 的 `CTRL_EXT.RO_DIS` / `PHYPDEN` 等整芯片初始化位。

其中 **2 里的 `sw_lcd_config` 是当前第一嫌疑**：它把 NVM 里的扩展配置区
（PHY 模拟参数）写回 PHY。`prepare` 里已经把 `EXTCNF_CTRL.GATE_PHY_CFG`
置 1（硬件自动配置被闸掉），PHY 复位后若软件不补这一遍，PHY 就带着
“缺模拟参数”的默认状态去自协商；1000BASE-T 与 100BASE-TX 都拉不起来时，
`I82577_CFG` 默认的自动降速（bits 11:10 = 11b，见 I219 datasheet §9.5.2.17）
会把链路一路降到 10BASE-T —— 与实测 `10 / full` 完全吻合。

但 **是否真的需要 `sw_lcd_config`，取决于 `FEXTNVM.SW_CONFIG_ICH8M`（bit27）**：
Linux 的 `sw_lcd_config` 和 `oem_bits_config` 都在这个位为 0 时直接返回
（`ich8lan.c:2283` / `2516`）。所以下一步不是先写 NVM，而是先用**只读**
把这一位和 `MII_LPA`/`MII_STAT1000`/`PHY_STATUS_2` 抓下来，一次分开
“缺 LCD 配置”与“FLP 没交换/并行检测”。

---

## 1. 证据链（来自 test 仓 H2d.1 / H3.1）

| 观测 | 含义 |
|---|---|
| 同一根线、同一对端，Linux 下 `NIC Link is Up 1000 Mbps Full Duplex` | 线缆/对端/1G 能力都没有问题 |
| 对端 r8169 `ethtool`：supported/advertised 均含 `1000baseT/Full`，当前 1G，`master-slave status: slave` | 对端不是瓶颈 |
| 我方 `MII_ADVERTISE` / `MII_CTRL1000` 回读 = 10/100 全半双工 + 1000FULL | 本地通告在**寄存器层正确** |
| 我方 `BMSR`：LSTATUS=1、AN complete=1、1000BASE-T full 能力位=1 | 自协商“完成”了，PHY 自认 1000BASE-T 有能力 |
| 我方 `MII_STAT1000` 读回 0，全程不变 | **对端 1000BASE-T 能力页从未读到** |
| 对端在同一窗口只看到 10M | 不是“我方读错 MAC STATUS”，线上确实是 10M |
| `FW_VALID=0`、`RSPCIPHY=1`、PHY ID 可读、`FORCE_SMBUS=0` | 排除 ME/SMBus/ULP 这类“PHY 不可达” |
| `EXTCNF_CTRL`：`GATE_PHY_CFG=1`、`LCD_WRITE_ENABLE=1`、`OEM_WRITE_ENABLE=1` | 硬件自动 PHY 配置被闸住；扩展配置/ OEM 位是“可被硬件自动加载”的 |

`STAT1000=0` + `BMSR.AN complete=1` 这两条同时成立，只有两种解释：

- **A. 走到了并行检测（parallel detection）**：双方 FLP 没交换成功，PHY
  靠 10/100 空闲电平判型，自协商位仍会置 complete，但 LPA/STAT1000 = 0，
  且 1000BASE-T 在并行检测下**不可能**建立；
- **B. 协商成功但只到 10M**：对端 base page 里没有 1000 位（与 Linux 实测矛盾），
  或 PHY 在降速重试后把 LPA 清掉了。

这一轮还没有 `MII_LPA` / `PHY_STATUS_2`，只能把范围收窄到
“PHY 的 1000/100 发射模拟参数或自协商 FLP 行为异常”。H2e 的只读补测
（§5.1）读到 **LPA 非 0**，因此属于 B 分支；再结合 `HV_OEM_BITS` 的
`a1000_dis`/`rev_aneg`，最终定位到“复位后没人按 `PHY_CTRL` 覆盖 OEM 位”。

---

## 2. 与 Linux 7.3.5 的逐项差异（只列可能影响速率的）

### 2.1 已确认一致，别在这里浪费时间

| 项 | Linux | 我方 | 判定 |
|---|---|---|---|
| HV 分页 / addr 规则 | `phy.c:2796` | `family_pch.cpp::pch_access_locked` | 一致（PHY ID 读得到） |
| gate → disable_ulp → acquire → K1 → accessible | `ich8lan.c:341` | `pch_prepare` | 一致 |
| MTP K1 三次重配（初始化/复位后/init_hw） | `ich8lan.c:298` | `pch_reconfigure_k1_locked`（prepare/reset） | 一致 |
| PHY_RST 脉冲 + `get_cfg_done` + 清 PHYRA | `phy.c:2138` + `ich8lan.c:5835` | `pch_reset` | 一致 |
| 82577 CRS/DOWNSHIFT/MDIX + advertise + ANRESTART | `phy.c:665` / `:958` | `pch_copper_setup` | 一致 |
| 自动降速默认值 11b | datasheet §9.5.2.17 | 显式写 3<<10 | 一致 |
| post-link TIPG/EMI/PLL/K1_CLK_REQ/PTR gap | `ich8lan.c:1521` | `pch_link_up` | 一致 |

### 2.2 缺口一：没有 `e1000_post_phy_reset_ich8lan`

对 `pch_mtp`，这个函数实际只做三件事（`ich8lan.c:3007`）：

```
① (pchlan/pch2lan 的 hv/lv workaround 不适用于 MTP，跳过)
② BM_PORT_GEN_CFG &= ~BM_WUC_HOST_WU_BIT      // phy_reg(769,17)，清 host wakeup
③ e1000_sw_lcd_config_ich8lan()                // FEXTNVM.SW_CONFIG=1 才做；读 NVM 扩展配置区写 PHY
④ e1000_oem_bits_config_ich8lan(hw, true)      // FEXTNVM.SW_CONFIG=1 才做；GBE_DIS/LPLU + RESTART_AN
```

我们只做了 `get_cfg_done`，②③④ 全缺。注意 ③ 需要 **NVM 读**（ich8lan
flash 窗口），当前驱动一行 NVM 都没实现 —— 这是这块的主要工作量。

### 2.3 缺口二：只有 PHY 复位，没有整芯片复位

Linux `e1000_reset_hw_ich8lan`（`ich8lan.c:4834`）：

```
RCTL=0; TCTL=PSP; delay 10ms
ctrl = CTRL
if (!check_reset_block) ctrl |= CTRL_PHY_RST     // 注意：MAC 与 PHY 同时复位
acquire swflag
CTRL = ctrl | CTRL_RST                            // 整芯片复位
msleep(20)                                        // 不能 flush
...
get_cfg_done → post_phy_reset → 清 LAN_INIT_DONE
```

注释明确写了：**“Full-chip reset requires MAC and PHY reset at the same time
to make sure the interface between MAC and the external PHY is reset.”**
我方只脉冲 `CTRL.PHY_RST`，Kumeran（MAC↔PHY 内部接口）没有跟着复位。
这条是否能单独造成“能收能发但只有 10M”还不确定，但它是 Linux 与我们
最大的结构性差异，且代价不大（复位序列本来就是实现细节）。

另：我方 `pch_reset` 等完 `LAN_INIT_DONE` 后只清 `PHYRA`，没有清
`LAN_INIT_DONE`（Linux `e1000_lan_init_done_ich8lan` 末尾会清）。属同一处补齐。

### 2.4 缺口三：没有 `e1000_set_master_slave_mode`

`e1000_copper_link_setup_82577`（`phy.c:665`）最后会调
`e1000_set_master_slave_mode`（`phy.c:626`），自动模式下显式
`CTRL1000 &= ~CTL1000_ENABLE_MASTER`。我方从读到的 `CTRL1000` 里只清
1000HALF/FULL，不动 bit11/bit12。实机日志里 `CTRL1000` 的 master/slave
位为 auto，说明当前**恰好**是自动模式，所以这不是本次的根因；但它是一个“如果固件残留
强制主/从就会踩”的隐患，建议顺手补齐（对端 `master-slave status: slave`，
双方都强制 slave 时 1000BASE-T 必失败）。

---

## 3. 下一步：先只读分开 A/B，再动代码

### H2e-1（只读，零风险）一次抓全这些寄存器

在 `e1000e phy` 报告里加（或临时在 `observe_link` 首次 LU=1 时打一行）：

| 来源 | 寄存器 | 判读 |
|---|---|---|
| MAC | `FEXTNVM(0x28)` bit27 | **1 = 必须 SW 补 LCD/OEM；0 = 这两步在 Linux 里也是空操作** |
| MAC | `EXTCNF_SIZE(0xF08)` 高 8 位 | 扩展配置区长度；0 = NVM 里没有 LCD 配置 |
| MAC | `EXTCNF_CTRL` 的 `EXT_CNF_POINTER` | 扩展配置区字地址 |
| MAC | `PHY_CTRL(0xF10)` | `GBE_DISABLE=0x40`、`D0A_LPLU=0x02` 是否为 1 |
| PHY 0.4 | `MII_ADVERTISE` | 应 0x0de1 |
| PHY 0.5 | `MII_LPA` | **0 = 没有收到对端 base page（并行检测）；非 0 再看 100/10 位** |
| PHY 0.9 | `MII_CTRL1000` | 应 0x0200 |
| PHY 0.10 | `MII_STAT1000` | 已读，恒 0；与 LPA 一起判 FLP |
| PHY 0.26 | `I82577_PHY_STATUS_2` | bits9:8：`0x0200`=1000、`0x0100`=100 —— **PHY 自己认定的速率** |
| PHY 0.22 | `I82577_CFG` | bits11:10 降速模式；bit15 CRS |
| PHY 768.25 | `HV_OEM_BITS` | bits6/2 = GBE_DIS / LPLU |
| PHY 769.17 | `BM_PORT_GEN_CFG` | bit4 = host wakeup |

**其中 PHY 侧 8 个寄存器现在就能读，不用改代码**——`e1000e phyrd <page> <reg>`
已经实现（`device_v1.cpp::phy_read` → 家族 `read_reg`，自带 SWFLAG）。在
`scripts/kshell/e1000e.txt` 的 `e1000e online` 之后、`offline` 之前补：

```
e1000e phyrd 0 4        # MII_ADVERTISE
e1000e phyrd 0 5        # MII_LPA          ← 0 = 没收到对端 base page
e1000e phyrd 0 9        # MII_CTRL1000
e1000e phyrd 0 10       # MII_STAT1000
e1000e phyrd 0 26       # I82577_PHY_STATUS_2  ← PHY 自认速率
e1000e phyrd 0 22       # I82577_CFG（降速模式）
e1000e phyrd 768 25     # HV_OEM_BITS（GBE_DIS/LPLU）
e1000e phyrd 769 17     # BM_PORT_GEN_CFG
```

MAC 侧 `FEXTNVM(0x28)` / `EXTCNF_SIZE(0xF08)` / `PHY_CTRL(0xF10)` 目前不在
`e1000e phy` 的打印里，需要在 `read_phy_report()` 增加三个字段（纯只读，
建议和上面一起上机）。

判读表：

```
FEXTNVM.SW_CONFIG=1 且 LPA=0           → A：先补 LCD/OEM（需要 NVM 读）
FEXTNVM.SW_CONFIG=1 且 LPA≠0、无1000位 → B：FLP 到了但 1000 没谈成；查 CTRL1000/主从/LCD
FEXTNVM.SW_CONFIG=0 且 LPA=0           → 不是 LCD；重点查整芯片复位/Kumeran/PHY 模拟默认
OEM_BITS.GBE_DIS=1                     → 直接就是 1000 被禁；补 oem_bits_config
OEM_BITS.LPLU=1                        → 反向自协商，优先选最低速（datasheet §8.1 → 10 full）
PHY_STATUS_2=0x0100/0x0000 而 MAC=10M   → PHY 与 MAC 状态不一致，查 Kumeran
```

### H2e-2（代码）：按 Linux 顺序补齐，一次一跳

建议拆成三个可独立验证的 commit（每跳都要过编译 + TCG）：

1. **`pch_post_reset`：BM_PORT_GEN_CFG + oem_bits_config**
   - 只读 `FEXTNVM`；`SW_CONFIG=1` 才动 OEM bits，否则只打一行“skipped”。
   - `oem_bits_config` 不需要 NVM：`PHY_CTRL`(MAC) → `HV_OEM_BITS`(768.25) →
     清 `GBE_DIS|LPLU` → 按 `PHY_CTRL` 重填 → `!check_reset_block` 时置
     `RESTART_AN`。常量都已在 `phy.hpp` / `csr_bits.hpp`。
   - 顺带清 `BM_WUC_HOST_WU_BIT`。

2. **`sw_lcd_config` + NVM 读**
   - NVM 侧：`e1000_read_flash_dword_ich8lan` + `e1000_flash_cycle_*` +
     `valid_nvm_bank_detect`（签名看 `nvm::ich`，窗口/opcode 常量已在
     `nvm.hpp`，缺的是实现）。这是唯一的大块。
   - LCD：`EXTCNF_SIZE` 长度 + `EXTCNF_CTRL` 指针 → 逐对读
     (value, addr)，`addr==31` 时更新页号，其余写 `(page<<5)|(addr&0x1F)`。
   - 先只读打印“长度/指针/前几对”，确认 NVM 内容合理再写 PHY。

3. **整芯片复位 + `LAN_INIT_DONE` 清除 + master/slave auto**
   - `CTRL = CTRL | RST | PHY_RST` → `msleep(20)` → `get_cfg_done` →
     `post_phy_reset` → 清 `LAN_INIT_DONE`。
   - 保留“被 ME 禁复位就退回 PHY-only 复位”的分支。

### H2e-3（实验开关，只用于归因，不进主线）

- **关降速**：把 `I82577_CFG` bits11:10 清 0，再自协商。
  - 仍 10M → 降速逻辑不是原因（PHY 真在 10M 协商成功）；
  - 变成无 link → 证明 1000/100 真的拉不起来，回到 LCD/模拟参数；
  - 变成 100M → 说明只是降速计数/时序问题。
- **跳过 PHY 复位**（只 `power_up + copper_setup`）：若直接拿回 1G，
  就证明“复位本身把固件/上电时的好配置丢了”，进一步锁定 LCD 方向。

---

## 4. 不建议做的事

- ❌ 只把 `I82577_CFG` 的 DOWNSHIFT 关掉当“修复”：那只是让坏链路
  连 10M 都没有，掩盖根因。
- ❌ 在代码里写死某台机器的 NVM 值/寄存器值（违反宪法 §7.8）。
- ❌ 为了“看起来 1G”去强制 `CTRL.FRCSPD`：绕过自协商，双工/流控全不可信。
- ❌ 先补 LTE/EEE/ ASPM：与当前 10M 症状无因果关系，别扩大变量。

---

## 5. H2e 上机卡（本次已落地到脚本）

**代码改动（未提交）**：

- `src/include/arch/x86_64/core_hardwares/e1000e/device_v1.hpp`
  `phy_report_t` 增加 `extcnf_size / fextnvm / phy_ctrl`；
- `src/arch/x86_64/core_hardwares/e1000e/device_v1.cpp`
  `read_phy_report()` 读 `EXTCNF_SIZE / FEXTNVM / PHY_CTRL`；
- `src/arch/x86_64/core_hardwares/e1000e/e1000e_kshell_commands.cpp`
  `print_phy_report()` 增加一行解码：
  `FEXTNVM=... SW_CONFIG=... EXTCNF_SIZE=... ext_len=... PHY_CTRL=... GBE_DIS=... LPLU(D0a)=...`；
- `scripts/kshell/e1000e.txt`
  online 前补 `phyrd 0 5/10`（固件基线），online 后补 `phy` + 8 条
  `phyrd`（`0.4/0.5/0.9/0.10/0.26/0.22`、`768.25`、`769.17`）。

脚本全部是只读；`phyrd` 走家族 profile，自带 SWFLAG acquire/release。

**上机后先对照这几行**：

```
[e1000e] phy FEXTNVM=0x........ SW_CONFIG=0x........ EXTCNF_SIZE=0x........ ext_len=.. PHY_CTRL=0x........ GBE_DIS=. LPLU(D0a)=.
[e1000e] phyrd: page=0 reg=5 => 0x....        # online 前 / 后各一份
[e1000e] phyrd: page=0 reg=10 => 0x....
[e1000e] phyrd: page=0 reg=26 => 0x....       # 0x0200=1000 / 0x0100=100 / 0x0000=10
[e1000e] phyrd: page=768 reg=25 => 0x....     # bit6 GBE_DIS / bit2 LPLU
```

**判据（一条成立就够定位）**：

| 观测 | 结论 / 下一步 |
|---|---|
| online 前 `reg5/reg10` 有 1000 位，online 后变 0 | PHY 复位/配置丢了；直接进 H2e-2 的 ①② |
| `SW_CONFIG=0x08000000`（bit27=1） | `sw_lcd_config` 必须补 → 先做 NVM 读 |
| `SW_CONFIG=0` 且 `ext_len=0` | LCD/OEM 在 Linux 里也是空操作，重点转整芯片复位/Kumeran |
| `reg5=0x0000`（online 后） | 没收到对端 base page → 并行检测；先排除 FLP/模拟参数 |
| `reg10` 非 0 但无 1000 位 | 对端 base page 到了、1000 没谈成 → 查 CTRL1000/主从 |
| `reg26=0x0100` 而 MAC=10M | PHY 与 MAC 速率不一致 → Kumeran/整芯片复位 |
| `OEM_BITS.GBE_DIS=1` 或 `LPLU=1` | 1000 被禁 / 反向自协商选最低速 → `oem_bits_config` |

**不上机也能先验证的**：TCG `--nic e1000e`（82574L）跑同一脚本，新增行应
只打印、不改变 H3 既有 PASS 结论；82574 没有 HV 页，后两条 `768/769`
读到的值没有 I219 语义，只看“命令没有把脚本打成 FAIL”。

### 5.1 首轮 H2e 实机判读（机制结论，原始读数见 test 仓）

- `FEXTNVM.SW_CONFIG_ICH8M = 1` 且 `EXTCNF_SIZE.ext_len != 0`
  → 目标机属于「必须由软件补 LCD/OEM」的机型，两个函数都不是空操作；
- **PHY 复位后 `HV_OEM_BITS` 的 `a1000_dis`(bit6) 与 `rev_aneg`(bit2) 同时置位**
  → 这正是 datasheet §9.5.8.2 的复位缺省（`a1000_dis` 默认 1）叠加 LPLU：
  1000 被禁 + 反向自协商取最低速，对端 base page 只剩 10/100，链路落到 10 full；
- `MII_LPA` 非 0（收到了对端 base page）、`MII_STAT1000=0`（没有 1000 能力页）
  → 属于 §3 判读表的「base page 到了、1000 没谈成」分支，不是并行检测；
- `OEM_BITS` 在 `online` 之后仍是这两位 → **我方从未执行 `oem_bits_config`**，
  不是寄存器写不进去。

**因此第一优先修复就是 `oem_bits_config`（不需要 NVM）**：用 MAC `PHY_CTRL`
（本例 `GBE_DISABLE=0`、`D0A_LPLU=0`）覆盖 PHY 的 `HV_OEM_BITS`，把
`a1000_dis`/`rev_aneg` 清掉并 `RESTART_AN`。`sw_lcd_config`（NVM 扩展配置）
仍要补，但它决定的是模拟参数质量，不是「1000 是否被禁」这一刀。

---

## 6. 一句话

本地通告没问题、PHY 也可达；问题在“PHY 复位之后没有把 NVM 的扩展配置
（以及 OEM 位/整芯片复位）补回去”。先用一次只读把
`FEXTNVM.SW_CONFIG`、`MII_LPA`、`PHY_STATUS_2`、`OEM_BITS` 抓齐，
就能确定是补 `sw_lcd_config`（要写 NVM 读）还是查 Kumeran/整芯片复位。
