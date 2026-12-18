# kernel 世界 e1000e 驱动：范围约束与剪枝状态机 — draft

> 状态：**draft**。约束由设计方 2026-11-25 拍板；本文是「实现前唯一范围口径」的候选。
> 前一篇 `e1000e_device_state_machine_draft.md` 保留 Linux 行为研究；
> **其 §4 的 phase 集合已被本文剪枝替代**，两文冲突时以本文为准。
> 契约（寄存器/位/描述符）仍只认
> `src/include/arch/x86_64/core_hardwares/e1000e/`。
> 旧 e1000e 实现作废，不复用其接口。

---

## 0. 设计方约束（原文）

- 单 `kernel.elf` 路径；e1000e 至少提供 **online / offline 两套**操作。
- **online（probe）** = 全量初始化到 MAC/PHY 正常工作，**可以收发数据**；
  是否与链路层接通（link）**不影响 online 的成败**。
  **⚠ 2026-12-02 设计方修正（作废本句）**：v1 网卡驱动（r8169/e1000e）
  **把链路绑死在 online** —— `online` 成功 ⟺ 链路已稳定；运行期不再管理
  链路。原文见 `Docs/Drivers/v1_link_binding_declaration.md`。
- **offline** = 释放内存资源 + **失效化 TX/RX 的 DMA 引子**；
  **尽可能少对硬件状态机搞幺蛾子**。
- 必须允许 **online/offline 循环**。
- **完全不碰电源管理**，**不碰显式软件复位**。
- 必须保证**跨二进制残留**（固件残留、`init.elf` 残留）**不能危害驱动**。
- `panic.elf` 接管世界后，必须能**重新执掌**这颗设备。

> **术语对齐**：设计方口径里的 `probe` 指「全量初始化」；本文为避免与
> 「只读探测」混淆，把全量初始化记作 **online**，把只读定位记作 **locate**。
> kshell 命令仍按设计方口径用 `e1000e probe` 表示全量初始化。

---

## 1. 由此推出的硬约束

### 1.1 MUST

1. **online 幂等**：可从 `offline`、固件残留、`init.elf` 残留三种入口启动，
   不假设「设备刚复位」。
2. **先静默，再初始化**：任何 online 的第一步都是
   `IMC=~0` → 读 `ICR` 清 → `TCTL.EN=0` → `RCTL.EN=0` → 零化 TX/RX 环基址，
   并且**回读确认**。
3. **依赖的寄存器全部显式写全值**，不做「保留默认/只改几位」的假设；
   写完回读，不一致按失败处理。
4. **PHY/NVM 访问有界**：每一次等待/轮询都有上限，超时进 `failed`，不无限重试。
5. **offline 先停后断再释放**：先 `TCTL.EN=0/RCTL.EN=0`，有界等待，
   零化环基址并回读，**回读不通过就绝不 free**。
6. **资源配平**：N 轮 online/offline 之后，DMA 内存计数必须回到 0。
7. **panic 路径不依赖堆/锁/调度**，只依赖静态存储与有界轮询。
8. **（2026-12-02 链路绑死）online 必须等链路连续稳定**：稳定窗口内任何
   翻转都清零重来，超时进 `failed`；运行期不再管理链路。
   见 `Docs/Drivers/v1_link_binding_declaration.md`。

### 1.2 MUST NOT

1. ~~不写 `CTRL.RST`、`CTRL.PHY_RST`、`CTRL_EXT.EE_RST`、`GCR` 复位位。~~
   **2026-11-26 设计方修正**：这条约束的口径是「**不向上暴露软件逻辑上的
   复位接口**」——kshell / 对外 API 不提供「复位设备」这种动作。
   **硬件内部初始化需要怎么复位都行**（`CTRL.PHY_RST` 随便用，必要时
   `CTRL.RST` 也可），判据只有「能否初始化到可发 TX 的状态」。
2. ~~不碰 `PMCSR`/D3、`WUC`/`WUFC`/`MANC`、WoL、suspend/resume、
   runtime PM、S0ix、ULP、DMoff。~~
   **2026-11-26 设计方修正**：业务性电源管理（WoL / suspend/resume /
   runtime PM / S0ix / DMoff）仍然不做；但**为达到 TX-ready，已知电源管理
   坑允许策略性绕过**（ULP / SMBus `FORCE_SMBUS` / LANPHYPC / `BMCR.PDOWN` /
   K1 / `SMB_PERST`）。绕过动作按 `e1000e_i219_tx_path_plan_draft.md` §3.2
   的具名 step 执行，有界、可记录。
3. ~~不把 **link** 当作 online 成败或 TX/RX 使能的前置条件。~~
   **2026-12-02 设计方修正**：**link 是 online 的成败条件**（链路连续稳定
   才允许 online 成功）；TX/RX 仍不因运行期 link 变化而启停——link 管理
   只发生在 online 这一次。见 `Docs/Drivers/v1_link_binding_declaration.md`。
4. offline 不动 PHY 配置、不动 NVM、不动 MAC 过滤表——只做「停 + 断 + 释放」。
5. 不缓存跨二进制的状态：每次 online 都重新从硬件读身份/MAC/PHY 状态。
6. 不用「自动复位/自动重试」掩盖失败；失败停在 `failed`，保留现场。

---

## 2. 剪枝后的状态机

### 2.1 phase 枚举

```cpp
enum class phase : uint8_t {
    absent,      // 没有选中/匹配设备
    located,     // BDF、BAR、device_id 确认；设备未被触碰
    quiesced,    // 中断已关、TX/RX 已停、环基址已零化并回读
    nvm_ready,   // NVM 门等待完成、校验和通过、MAC 已读出
    phy_ready,   // PHY 可访问、PDOWN=0、advertise 已确认/写入
    configured,  // RAR/MTA/流控/环/缓冲全部就绪；TX/RX 仍关闭
    online,      // RCTL.EN=1、TCTL.EN=1（轮询模式，中断保持关闭）
    offline,     // DMA 环已释放、环基址已失效化；BAR 映射保留
    failed,      // 停在可诊断点，不自动重试
};
```

**link 不是 phase**，是 `online` 内部的一个只读观测字段
（**2026-12-02 修正**：link 仍是字段、不是 phase，但它是 **online 的成败
条件**——稳定判据只在 `online` 里执行一次）：

```cpp
enum class link_state : uint8_t { unknown, down, up };
```

### 2.2 迁移图

```
absent ──► located ──► quiesced ──► nvm_ready ──► phy_ready
                                                      │
                                                      ▼
                                                  configured
                                                      │
                                                      ▼
                                                   online
                                                      │
                                                      ▼
                                                   offline
                                                      │
                                                      └──► quiesced（重新静默，再走一遍）
                       （任何一步失败）──► failed
```

| 迁移 | 判据 | 失败时 |
|---|---|---|
| `absent → located` | vendor/device 命中表；BAR0 是内存 BAR 且长度足够 | 打印 BAR 原值/mask |
| `located → quiesced` | `IMC` 回读 `~0`；`TCTL.EN=0`；`RCTL.EN=0`；TX/RX 的基址/长度/head/tail 共 10 个寄存器回读全 0 | 指出哪个回读不符 |
| `quiesced → nvm_ready` | 家族门完成；NVM 累加 == `0xBABA`；MAC 合法单播 | 打印前 8 字/累加值 |
| `nvm_ready → phy_ready` | PHY ID ∈ 已知表；`BMCR.PDOWN=0`；advertise 与期望一致 | PHY ID/BMCR/ADVERTISE |
| `phy_ready → configured` | 环基址/长度/head/tail 回读一致；RAR[0].AV=1 | 全部环寄存器 |
| `configured → online` | `TCTL.EN=1`、`RCTL.EN=1` 回读 | 两寄存器回读 |
| `online → offline` | 环基址回读全 0（或隔离页兜底成功）；`EN` 均为 0；DMA 计数归零 | **拒绝 free** |
| `offline → quiesced` | 再次静默/零化回读通过（幂等） | 同上 |
| 任意 → `failed` | — | 保留寄存器快照 + 失败点 |

### 2.3 剪掉了什么，为什么

| 被剪掉 | 原属 | 理由 |
|---|---|---|
| `reset_done` | 复位后状态 | 明确不写软件复位；改为 `quiesced`（停机+失引） |
| `link_up` | 主 phase | link 与 online 成败无关；降级为只读字段 |
| `running` | 开中断 | 本阶段轮询模式，中断恒关；`online` 即最终态 |
| `stopping` / `stopped` | 关机流程 | 合并为单步 `offline`（可重入、幂等） |
| MSI/MSI-X 状态 | 中断能力 | 剪掉；留 `arm` 作为未来独立一跳 |
| suspend/resume、ULP、DMoff、WoL | PM | 约束明确不碰 |
| 多队列/RSS/TSO/VLAN/1588/EEE | 功能 | 与「能收发」无关，全部推迟 |

---

## 3. online 全序列

> 目标：从任意残留状态，**不借助复位**，把设备带到
> 「MAC/PHY 正常、TX/RX 已使能、可轮询收发」的状态。

### 3.1 接管与静默（跨二进制安全）

这一步是本文的核心，任何残留都必须在这里被中和：

| 残留 | 危害 | 无复位对策 |
|---|---|---|
| TX/RX 仍使能 | 继续 DMA 到旧环 | 先写 `TCTL.EN=0`、`RCTL.EN=0`，有界等待 |
| 环基址指向固件/init 内存 | DMA 写坏已释放内存 | 零化 `TDBAL/H/LEN`、`RDBAL/H/LEN`、head/tail，回读确认 |
| 中断仍开着 | ISR 进入未初始化代码 | `IMC=~0`、读 `ICR` 清、`EIAC=0`；并**记录 `CTRL_EXT.IAME`**——若它被上游打开，读 `ICR` 会顺带屏蔽全部中断，将来 arm 时必须成对补写 `IMS` |
| MSI-X 仍 enable | 同上 | 配置空间关 `Enable/FunctionMask`（若已映射 ECAM） |
| RAR/MTA/VFTA 残留 | 收错包/过滤错 | 重写 RAR[0]；MTA/VFTA 清零 |
| `RCTL/TCTL` 残留位 | 行为不可预测 | 后续写完整期望值，不 RMW |
| PHY 掉电/广告不符 | 无 link | 清 `BMCR.PDOWN`；advertise 比对后再写 |
| PCH PHY 在 SMBus/ULP | PHY 不可访问 | 有界尝试；失败进 `failed`，**不自行复位** |
| NVM 自动读未完成 | MAC/配置无效 | 等家族门（见 3.2），有界 |
| ME 改写 TDT/RDT | 环错位 | 写后回读；不一致 → `failed`，不复位 |

纪律：**先停、再断、最后才写我们自己的环**。顺序反了就等于把固件的
环当成自己的。

### 3.2 NVM

1. 家族门按「观测 + 有界等待」处理，**不触发新的配置周期**：
   - 82571 系：`EECD.AUTO_RD` 必须为 1；若为 0，有界等待后仍为 0 则
     `failed`（NVM 读数不可信）。`EEMNGCTL.CFG_DONE_PORT_0` 只观测，
     不因它未置位就判失败（没有复位就不会有新周期）。
   - PCH（ich10+）：`STATUS.LAN_INIT_DONE` 若已置位，等到稳定后读一次并
     清掉；若本来就是 0，视为早已完成，继续。
2. 读 `NVM_CHECKSUM_REG+1` 个字累加，要求 `0xBABA`。
3. 读 MAC（`RAL/RAH` 的 NVM 来源或 `e1000_read_mac_addr` 等价路径）。
4. 校验 MAC：非全 0、非广播、非组播。

失败处理见 §9 问题 4。

### 3.3 PHY

1. 读 PHY ID（经 `MDIC`；PCH 经 `KMRNCTRLSTA`/HV 页）。
   `0` 或 `0xFFFFFFFF` 视为不可访问。
2. 读 `BMCR`，**清 `PDOWN`**（只清不置；不碰系统 PM）。
3. 读 `ADVERTISE`/`CTRL1000`，与期望值（10/100/1000、pause）比对；
   **只有不一致才写**。
4. 读 `BMCR`：若 `ANENABLE` 未置，或第 3 步写过 advertise，
   则写 `BMCR.ANENABLE|ANRESTART`；否则不动，避免无谓断链。
5. 设置 `CTRL.SLU`（若未置）。
6. **不等 link**。online 在此之后继续；link 由 `e1000e link` 命令观测。

### 3.4 MAC / 过滤 / 环

1. `RAR[0]` = MAC，`RAH.AV=1`；`MTA` 清零，`VFTA` 清零。
2. 流控固定值：`FCAL/FCAH/FCT/FCTTV`（不启用 pause 协商也可先写默认）。
3. TX 环：`TDBAL/H`、`TDLEN`、`TDH=0`、`TDT=0`。
4. RX 环：`RDBAL/H`、`RDLEN`、`RDH=0`、`RDT` 先 0；
   填满所有 RX 描述符的 buffer 地址；最后写 `RDT = count-1`。
5. `RCTL/TCTL` 写完整期望值，但 `EN=0`。
6. 回读所有环寄存器，进入 `configured`。

### 3.5 开闸

1. `RCTL` 写期望值 + `EN=1`（先开收，保证发送前有回环能力）。
2. `TCTL` 写期望值 + `EN=1`。
3. 回读两位为 1 → `online`。
4. `IMC` 保持 `~0`（轮询模式）；不使能 MSI/MSI-X/legacy。

### 3.6 失败与回滚

- 任何一步失败 → `failed`，**不自动重试**。
- 若失败发生在环已分配之后：先执行 §4 的「停 + 断」，回读通过才释放。
- `failed` 保留：phase、失败步骤、`CTRL/STATUS/TCTL/RCTL`、
  环寄存器、PHY ID/BMCR、NVM 校验和。

---

## 4. offline 全序列

> 目标：让设备**再也碰不到**我们的内存，然后释放内存；
> 不改变 PHY/NVM/MAC 的配置语义。

1. `IMC=~0`；读 `ICR` 清；`EIAC=0`（若适用）。
2. `TCTL` 清 `EN`；`RCTL` 清 `EN`。
3. 有界等待（例如 1–10 ms）让在途 DMA 收尾。
4. 零化并回读：
   - `TDBAL/TDBAH/TDLEN/TDH/TDT`
   - `RDBAL/RDBAH/RDLEN/RDH/RDT`
5. 回读有任何非 0 → 先尝试**隔离区兜底**：把环基址指向一块驱动永久持有、
   永不释放的全零区（按最大合法环长预留，覆盖 4096×32 B 的 RX 环），
   长度写 0（硬件若拒绝 0，就写允许的最小值，且必须 ≤ 隔离区大小），
   再回读基址 + 长度。基址确认在隔离区内即可释放真正的环。
6. 隔离区兜底也回读不符 → `failed`，**不释放**（宁可泄漏，不可 UAF）。
7. 回读/兜底通过 → 释放 RX/TX 缓冲与环 → `offline`。
8. 保留：BAR 映射、PHY 上电状态、NVM、RAR/MTA/VFTA、
   `CTRL.SLU`。**不**置 `BMCR.PDOWN`，**不**写任何复位位。
9. 幂等：已在 `offline` 时直接成功返回，并说明「本来就离线」。
10. 允许从 `failed` 调用：先尝试停 + 断；回读通过才释放，否则保持
    `failed` 并保留内存（用于现场取证）。

「失效化 DMA 引子」的判据就是第 4–6 步的回读；**free 之前必须过这一关**。

---

## 5. panic.elf 接管

panic 世界拿到的设备可能处于：TX/RX 正在跑、环指向 kernel 已释放内存、
中断已 arm、寄存器写到一半。接管流程：

1. **同一个静默序列**（`IMC=~0` → 关 TX/RX → 零环 → 回读），
   不依赖 kernel 的 `phase` 对象、不依赖堆/锁/调度。
2. 定位：panic 走自己的路径——从 `bbs->xsdt_pa` 读 MCFG，复用三端共享的
   PCIe 枚举代码找 device id，再用 panic 自己的 MMU 把 BAR0 映射成 UC。
   不假设 kernel 的 BAR 虚拟地址在切表后仍然有效。
3. 有两种出口：
   - `panic_quiesce`：停在「DMA 已失效化」的安全态，供取证；
   - `panic_online`：用**静态** TX/RX 环（固定大小、固定缓冲）重新初始化到
     可发一帧的状态，全部轮询、全部有界。
4. 若 PHY 不可访问 / NVM 读失败 / 回读不符：**fail closed**，
   TX/RX 保持关闭，打印原因。
5. panic 路径永不使能中断，永不写复位位，永不进入 PM。

分层要求（与 r8169 同法）：

```
e1000e core      寄存器原语 + 静默 + 环编程 + NVM/PHY 读；无堆、无锁、无中断
kernel 层        kpoolmemmgr 分配、对象、kshell 命令
panic 层         静态缓冲、静态对象、有界轮询
```

---

## 6. link 的位置

- link 只是 `online` 的**观测字段**，不是 phase，不是 online 的前置条件。
  **2026-12-02 修正**：link 仍是字段、仍不是 phase，但**是 online 的成败
  条件** —— online 负责把链路等到稳定，稳定窗口内翻转即重来，超时即
  `failed`。运行期仍只观测（不启停 TX/RX、不重连）。
- `e1000e link` 命令：读 `ICR`（清 LSC）+ 双读 `BMSR` + `STATUS`，
  更新 `link`、`speed`、`duplex`、`link_gen`。
- **TX/RX 不因运行期 link 变化而启停**。后果要写清楚：
  - link down 时提交的帧，硬件可能不消费（Linux 注释：控制器停止 DMA），
    `tx_stuck_us` 会增长；这是可观测的，不自动复位。
  - 「发送成功」的语义 = **描述符被硬件消费并置 DD**，不等于「上了线」。
- `offline` 不改变 link 字段的含义；再次 online 后重新观测并重新等稳。

---

## 7. 明确的范围外

| 整块 | 状态 |
|---|---|
| 电源管理（D0/D3、WoL、suspend/resume、runtime PM、S0ix、ULP、DMoff） | 不做 |
| 显式软件复位（`CTRL.RST`、`CTRL.PHY_RST`、`EE_RST`、`GCR`） | 不做 |
| 中断（legacy/MSI/MSI-X） | 不做；`IMC=~0` 恒关，轮询。原因全集与「若将来 arm 各原因对应什么业务」见 `e1000e_device_state_machine_draft.md` §4.9 |
| 多队列 / RSS / MSI-X 多向量 | 不做 |
| TSO / 校验和卸载 / VLAN 卸载 / 巨帧 / EEE / 1588 | 不做 |
| 固件共存（AMT/ME 的 `DRV_LOAD`、ULP 协调） | 暂不做；视为「不能危害驱动」的只读障碍 |
| link 作为状态机 | 不做；**稳定判据只在 online 执行一次**（2026-12-02 链路绑死） |

---

## 8. kshell / CI 接口

| 命令 | 前置 | 副作用 | 关键断言 |
|---|---|---|---|
| `e1000e locate <bdf>` | 无 | 只读定位 + 映射 | 命中 device id；BAR 合法 |
| `e1000e probe` | ≥ located / offline | 全量初始化（本文 online） | `phase=online`、`rctl_en=1`、`tctl_en=1`、`reset_count=0` |
| `e1000e offline` | ≥ located | 停 + 断 + 释放 | `phase=offline`、10 个环寄存器全 0、`dma_live=0` |
| `e1000e cycle <n>` | ≥ located | n 轮 probe/offline | 结束后 `dma_live=0`、无 PANIC |
| `e1000e status` | ≥ located | 只读 | 单行固定字段 |
| `e1000e link` | ≥ online | 读 PHY，不改配置 | `link=up/down`、`speed`、`link_gen` |
| `e1000e tx <len> <n>` | ≥ online | 提交 n 帧 | `submitted=n`；`completed` 可滞后 |
| `e1000e rx <ms>` | ≥ online | 轮询收包 | `frames` 计数 |
| `e1000e regs` | ≥ located | 只读快照 | 失败现场取证 |

`status` 建议字段：

```
e1000e status: phase=online link=down speed=- duplex=-
               dev=.... bar=.... reset_count=0 online_count=..
               tctl_en=1 rctl_en=1 dma_live=.. tx_stuck_us=..
```

CI 关键用例：

1. **冷启动 → online → offline**：断言 `reset_count=0`（证明全程无复位）。
2. **online/offline × N**：每轮后 `dma_live=0`，最后一轮仍能 online。
3. **无 link 的 online**：断言**失败**（`phase=failed`，错误点=link 未稳定）；
   **2026-12-02 修正**：原「仍成功、link=down 不影响 phase」作废——
   链路绑死在 online，见 `Docs/Drivers/v1_link_binding_declaration.md`。
4. **link down 下 TX**：断言 `submitted` 成功、`tx_stuck_us` 可增长、
   `offline` 仍能完成且不 free 未失效的内存。
5. **残留模拟**：先由命令写入一个假环基址/开 TX，再 `online`，
   断言静默步骤把它清掉（这直接验证跨二进制安全）。

---

## 9. 需要设计方确认的剩余问题

1. **PCH PHY 访问恢复**：若固件把 PHY 留在 SMBus/ULP，允许做
   `disable_ulp` / `LANPHYPC` 翻转吗？这不算 `CTRL.RST`，但算不算
   「搞幺蛾子」？若不允许，PCH 上 online 可能只能 fail closed。
   → **2026-11-26 拍板：允许，按路径规划 §3.2 的策略性绕过执行。**
2. **`BMCR.PDOWN`**：按「PHY 工作态前置」处理（只清不置），是否认可？
   → **2026-11-26 拍板：认可。**
3. **`DRV_LOAD`**：要不要在 online 置位/offline 清位？它会给 ME 发信号，
   属于固件共存；本文默认**不动**。
   → 仍然默认不动。
4. **NVM 校验失败**：直接 `failed`，还是允许用本地管理地址兜底
   （仅 CI）？
5. **中断**：~~确认本阶段纯轮询、`IMC=~0` 恒关？~~
   → 2026-11-26 拍板：第二跳先做 **MSI 单向量 + `TXDW`**，见 §11；
   RX/链路/其它原因仍关。
6. **BAR 映射**：`offline` 保留映射（便于快速循环）是否认可？
7. **硬静默**：panic 是否允许用 `CTRL.GIO_MASTER_DISABLE` 保证在途 DMA
   彻底停止？默认不做，只做「停 EN + 零环 + 回读」。
8. **`tx_stuck_us` 的判定口**：只报告不处理，还是超过阈值就进 `failed`？
   建议只报告，避免把「没插网线」误判成驱动故障。

---

## 10. 与 Linux 的取舍对照

| Linux 动作 | 我们 | 理由 |
|---|---|---|
| probe 两次 `reset_hw` | PCH 路径按需做 | 2026-11-26 修正：内部复位不受限；PCH bring-up 的 PHY reset 照做，82574 路径仍用「停机+零环+回读」 |
| `e1000e_reset` 重写 PBA/流控/PHY | 部分做 | 只做收发必需项；PBA/EEE/管理特性不做 |
| open 等 link 才开 `TCTL.EN` | 不等 | online 成功与 link 无关 |
| watchdog 每 2 s 对账 link | 命令驱动 | 无定时器；link 只观测 |
| link down 时 `restart_task` 复位 | 不做 | 禁止复位；用 `tx_stuck_us` 暴露 |
| runtime suspend / WoL | 不做 | 禁止 PM |
| MSI-X / NAPI | 不做 | 本阶段轮询 |
| offline 保留环 → free | 先失引再 free | 跨二进制/panic 安全 |

---

*本文是 draft；§9 的答案确定后，状态机与命令面才可升级为 spec。*

---

## 11. 第二跳（2026-11-26）：TX 中断面（MSI）与阻塞等待

> 本节记录**当前 v1 实现**的真实范围；它与 §2/§3 的最终九态不冲突，
> 只是把「中断」这一项从「推迟」改成「先做 TX 单原因的最小闭环」。
> v1 的 phase 仍是四态 + failed，终点是 **`tx_ready`**（TX 环 + TX 中断），
> 不是 §3.5 的全量 `online`。

### 11.1 设计方拍板（2026-11-26）

1. **只做 MSI（单向量），不做 MSI-X**。82574L 同时暴露两者，QEMU 模型
   两者都有；本跳只启用 MSI。
2. 新增 `pcie_cfg::write_msi32/16` 专用写入口：`write32` 仍只给 BAR 探测，
   `write16` 仍只给 Command / Message Control；MSI 的 Address/Data 不允许
   借用这两条通道。
3. `offline` **对称归还**向量：`IMC=~0` → 清 MSI Enable → 有界等 ISR
   in-flight 归零 → `out_interrupt_vec_free`。
4. `tx_wait_on` **纯阻塞、无超时**（调用号 9 `block_if_equal_slot`）。
   硬件不发中断就永久睡；将来需要时另立「硬件专属超时巡逻线程」，
   不允许把等待改回轮询。
   → **2026-11-26 补充**：它只能跑在 worker 线程里，kshell 命令处理函数
   不阻塞（见 `e1000e_i219_tx_path_plan_draft.md` H1.5）。
5. 若固件/init.elf 残留把 MSI-X `Enable` 置了，**防御性清零并记录**
   （只清 Enable，不拆别人的 MSI-X 表）。

### 11.2 建立顺序（`probe` 的最后一段）

```
tx_setup() 成功（TCTL.EN=1、环已回读）
  → 能力链找 MSI(0x05) / MSI-X(0x11)
  → MSI-X Enable=1 ? 写 Message Control 清掉并记录
  → IMC=~0；读 ICR 清残留
  → out_interrupt_vec_alloc(当前 CPU)
  → 编程 MSI Address（0xFEE00000 | (x2APIC[7:0]<<12)）/ Upper / Data=vector
       · Enable 保持 0；per-vector-mask 能力时 Mask 清 0
  → IMS = TXDW（只置位，不产生消息）
  → 最后置 MSI Enable=1，回读确认
```

顺序纪律：**先定原因掩码，最后开总闸**。反序会出现「总闸已开、原因掩码
还是上一任」的窗口。

### 11.3 ISR 纪律

1. `ICR` 读一次 = 应答 + 取原因，**不可重复**；`status/regs` 在 armed 状态下
   **禁止**读 ICR（否则偷走 TXDW，等待者永远等不到唤醒）。
2. 只处理 `TXDW` → `reclaim_core()`；其余位只计数并 `IMC` 摘掉
   （mask-on-fault）。QEMU 的 TX 完成会同时置 `TXQE(0x2)`，属于「未启用位」，
   因此每批第一次中断会看到 `unhandled=1`，这是预期。
3. 出口无条件重写 `IMS = TXDW`：上游若开着 `CTRL_EXT.IAME`，读 ICR 会把
   IMS 全掩掉；重写是幂等的，不依赖 IAME 当前值。
4. 唤醒两段式：`TX_lock` 内翻谓词 + 取走 `wait_slots[]`，**出锁后**
   `bq_flush_pending()`；clamp 满 64 先冲刷再回来继续。
5. ISR 用 `isr_inflight_` 计数；`offline` 等它归零后才允许释放环/向量。

### 11.4 等待与放弃

- `tx_wait_on` 每次都真的调用 `block_if_equal_slot`（谓词已翻时由原语内部
  返回 0，不再有「先查一次、跳过原语」的快路径）。
- 唤醒后先看 `phase()`：已离开 `tx_ready` 说明是 `offline()` 放弃批次，
  返回 `SRC_LOC()`，**不把「被丢弃」当「已完成」**。因此 `offline` 的顺序是
  **先改 phase，再拆环/唤醒**。
- 一批一个等待者（单槽 futex），第二个落槽 = 记账错误，trap 内 panic。

### 11.5 验证口径（TCG + stock QEMU 82574L）

- 普通 `e1000e tx` 经常在进 `tx_wait_on` 前就已完成（`races=1`），
  证明不了唤醒；
- `e1000e txhold <len> <n>` 是专门的验证路径：先 `IMC=TXDW` 关投递
  （原因仍锁存在 ICR）→ send → wait 必然睡下 → 辅助线程 100 ms 后
  `IMS=TXDW` 补发 → ISR 回收并唤醒。
- 判据：`wait OK ... blocked=1 woke=1 tx_irqs=1`，且 `wait: blocks/wakeups`
  同步前进；online/offline 循环后 `msi=0 vec=255`，再次 online 重新拿到向量。

### 11.6 本跳明确没做

- RX 环 / `RXT0` / `RXDMT0` / `RXO` / `RXSEQ` / `LSC` / `ECCER` 的业务；
- MSI-X 表编程、多向量、多队列；
- 超时巡逻线程、`tx_stuck_us` 的自动判死；
- PHY / NVM / MAC / 链路。

### 11.7 CI 与实体机共用脚本（2026-11-26）

目的：一次回归脚本同时跑 stock QEMU 82574L 与 PSLaptop I219，不在两份
脚本里维护两套 BDF。

- `e1000e online` 的 BDF 可省略。省略时按 **PCI class base 02（Ethernet）
  + vendor 0x8086** 枚举；唯一命中才落 `bdf`，0 个 / 多个都显式失败。
  自动定位只选 BDF，**不放宽 `family_allowed()` 门禁**——I219 仍会被
  `locate()` 拒绝并在日志里留下 vendor/device id。
- 共用脚本：`scripts/kshell/e1000e.txt`，随 initramfs 打包。
  实体机由 `/boot.cfg` 的 `kshell.script.path` 指向它；CI 用
  `dev_tools/kshell-ci/run-script.sh --nic e1000e --script /scripts/e1000e.txt`。
- 日志优先：脚本在每段危险操作前先 `kglog` + `log flush`，把原始全局环
  与文本环落盘；脚本前端收尾仍无条件再 `log flush`。`log` / `kglog`
  失败只打印、不计入 `failed`，因此 CI 没有日志卷时也不会判红。
- 已知边界：本跳实体机只会得到 `auto-locate` 命中 + `probe refused`
  的取证日志；I219 的 PHY/NVM 生命周期仍未接（另立设计）。
