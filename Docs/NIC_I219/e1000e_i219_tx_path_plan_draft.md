# e1000e I219 TX-only 实机路径规划 — draft

> 状态：**draft（规划，不是契约，也不是已落地）**。建立 2026-11-26。
> 目标由设计方拍板：**路径 B（按 `ich8lan.c` 做完整 PCH bring-up）**，
> 终点是 **e1000e TX-only 发帧，LpVice 观测侧能收到**。
> 上位约束：`e1000e_kernel_lifecycle_scope_draft.md`（范围/剪枝状态机）、
> `CONSTITUTION.md`（构建与提交纪律）。
> 知识底稿：`e1000e_phy_bringup_briefing_draft.md`（PHY 访问路径与 Linux 行号）、
> `e1000e_device_state_machine_draft.md`（Linux 行为研究）。
> 契约代码：`src/include/arch/x86_64/core_hardwares/e1000e/`。
> 实机/对端手册：`real_mechain_test/docs/LPVICE.md`、
> LpVice 上 `/opt/sparrowos/docs/hello-rx.md`（快照）。
>
> **不在本文范围**：GRUB / BootNext 启动项（设计方另开 session 处理）、
> RX、SpDB 帧协议、memdump、EEE/PM。

> **设计方 2026-11-26 二次澄清（优先于约束文档里“禁止复位/不碰 ULP”的旧措辞）**：
>
> 1. 早先说的“禁止软件复位”，指的是**不向上暴露“复位”这种软件逻辑接口**
>    （kshell / API 里不提供 `reset` 命令）；**硬件内部初始化要复位多少次、
>    复位哪个块，都随便**，包括 `CTRL.PHY_RST`，必要时 `CTRL.RST` 也可以。
>    唯一的判据是：**能不能初始化到可以发 TX 的状态**。
> 2. 本规划的验收关注点只有三件事：
>    - **最终软件状态能发 TX，并被外部观测到**（LpVice 收到帧）；
>    - **online / offline 循环幂等**；
>    - **对已知电源管理坑做策略性绕过**（ULP / SMBus / LANPHYPC / PDOWN /
>      K1 / SMB_PERST）。
>
>    不追求“保持上游状态不动”——为了 TX-ready，该绕就绕、该复位就复位。
> 3. 由此，`e1000e_kernel_lifecycle_scope_draft.md` §1.2 第 1/2 条按本条
>    重新解释（文档已同步补注），两处冲突时以本条为准。
> 4. **kshell 命令不阻塞**：命令处理函数里不允许任何无界等待。会阻塞的操作
>    （PHY 秒级等待、TX 的 `tx_wait_on`）一律放到**独立 kthread**；命令只
>    启动/查询/放弃。原因：TX 丢中断丢唤醒时，shell 必须还能 `kglog` /
>    `log flush`，否则外部拿不到证据。详见 §3 的 H1.5。

---

## 0. 终态：什么叫做“成了”

判据按优先级排，**上位判据不过，下面判据全都不算数**：

| 序 | 判据 | 证明方式 |
|---|---|---|
| 1 | 最终软件状态**能发 TX** | 命令返回完成，且对端收到（不能只靠 `DD=1`） |
| 2 | **外部验收**通过 | LpVice `spdb-hello-recv` 收到 3 帧且逐字节吻合 |
| 3 | **online/offline 循环幂等** | N 轮后 PHY ID/MAC/link 不变，TX 仍能发，DMA 计数归零 |
| 4 | 已知电源管理坑**被策略性绕过** | 日志里能看到 ULP/SMBus/LANPHYPC/PDOWN 的处置结果 |

一次冷启动，同时在两侧拿到下列事实，缺一条都不算成功。

### 0.1 线上（LpVice，`spdb-hello-recv`）

| 项 | 期望 |
|---|---|
| 帧数 | 3 帧（3 轮 online→hello→offline，每轮 1 帧） |
| 线上长度 | 60 B（25 B 逻辑帧 + 35 B `TCTL.PSP` 补齐；FCS 由接收网卡剥掉） |
| dst | `ff:ff:ff:ff:ff:ff` |
| src | 运行期从 RAR0 读出的本机 MAC（具体值见 `real_mechain_test`） |
| EtherType | `0x88B5` |
| payload 前缀 | `"Hello,World"`（11 B） |
| 对账 | `--log <kshell_log>` 后 `src/payload/长度/ethertype` 四项全 PASS |

注意 `spdb-hello-recv` 的默认期望就是这套值（`DEFAULT_EXPECT_SRC`、
`DEFAULT_PAYLOAD`、`DEFAULT_WIRE_LEN=60`），所以**不要改工具去迁就驱动**；
驱动要么符合，要么把不符写进设计讨论。

### 0.2 PSLaptop 侧（kernel 日志）

三条 `tx_hello` 行（每轮一条），格式**逐字符**对齐工具的正则
（`RE_SENT` + `RE_CYCLE`，见 §3.5）：

```
e1000e: tx_hello: sent 25B dst=ff:ff:ff:ff:ff:ff src=<RAR0 MAC> \
ethertype=0x88b5 payload="Hello,World" (DD observed, frames_sent=1, cycle 1/3)
```

外加上线前后的取证行：PHY ID/FWSM/SMBus/BMCR/BMSR/STATUS/RAR0。

### 0.3 明确不当作成功判据

- `TCTL.EN=1`、描述符 `DD=1`、`TDT` 前进 —— 这些只是“帧交给了 MAC”，
  帧可能死在 PHY。最终判据只有**对端收到**。
- link up 不是 `online` 的成败条件（scope §1.2 第 3 条），但**是本次验收的前提**
  —— 没有 link，帧不可能出现在对端。二者要在日志里分开记录。
- **初始化内部复位了几次、复位了哪个块**不是判据；只要不留可见的 reset 命令，
  也不把“复位成功”当成 TX 成功。

---

## 1. 起点：现在的代码差在哪

### 1.1 现有实现（kernel 世界，v1）

`src/arch/x86_64/core_hardwares/e1000e/device_v1.cpp`（1100 行）已经是一个
**能跑通 TX 闭环**的 82574L 驱动：定位 / 静默 / TX 环 / MSI 单向量 / 阻塞等待 /
offline 回收，TCG 上 `e1000e tx` 与 `e1000e txhold` 都过。

但它是**故意只服务 82574 家族**的：

| 位置 | 现状 | I219 需要 |
|---|---|---|
| `family_allowed()`（`device_v1.cpp:195`） | 只放 `10D3/10F6/150C` | 放 `550A/550B`，且走 PCH 分支 |
| `locate()`（`:201`） | 门禁在**映射之前**，I219 连 BAR 都拿不到 | 门禁必须后移（见 §7 D1） |
| PHY | **完全没碰** | MDIC + HV 分页 + SWFLAG/SMBus/ULP/K1/复位/自协商 |
| MAC 读取 | 不读，测试帧写死 `02:00:5e:00:53:01` | 必须读 RAR0（日志与线上 src 要一致） |
| TIPG | 整写 82543 铜缆默认（`IPGR2=6`） | 实机 RAR0 基线 `IPGR2=9`；PCH 应只改 IPGT 字段 |
| 帧内容 | `0x40+i` 循环填充 | 需要 25 B 的 hello 帧 |
| 帧缓冲 cache | 注释写“真机要补 cache 维护” | x86 DMA 一致性（见 §3.4） |

### 1.2 旧 init.elf 实现不能搬

`src/init/core_hardwares/e1000e_pch_bringup.cpp` 已在 `e806630` 删除；
`Docs/NIC_I219/e1000e_pch_lifecycle_draft.md`、`e1000e_controller_draft.md`
里对它的引用是**历史记录**。不复活它的原因：

- 世界不同：init 世界无调度/无锁/无中断，kernel 世界有 kthread、RAII 锁、
  中断向量、buddy 分配器；接口与生命周期模型对不上。
- scope 明确“旧实现作废，不复用其接口”。

可以复用的只有**结论**（寄存器顺序、判据、日志口径），代码重写。

### 1.3 TCG 能证明什么、不能证明什么

| 项 | stock QEMU 82574L（`run-script.sh --nic e1000e`） | PSLaptop I219 |
|---|---|---|
| MDIC 读 PHY ID | ✅ 可证原语（PHY addr 1，`PHYID=0x01410CB1`） | ✅ 真值 `0x015400A0` |
| HV 分页 | ⚠ 部分（QEMU 只实现 addr 1 的若干页） | ✅ |
| SMBus / ULP / LANPHYPC / K1 | ❌ 模型里没有 | ✅ |
| PHY reset / autoneg / link | ❌ 模型 `STATUS.LU` 恒 1 | ✅ |
| TX 环 / MSI / DD | ✅ | ✅ |
| **对端收帧** | ❌ 只有 user-mode netdev 后端 | ✅（唯一最终判据） |

所以：H0/H1 可以在 TCG 上把原语和门禁调对；H2 之后**必须上真机**，
TCG 只负责“别把已经能跑的东西改坏”。

---

## 2. 路线总览

四个跳，每跳一个逻辑变更、一个 commit、都能编译。

| 跳 | 一句话 | 主要产物 | 验证位置 |
|---|---|---|---|
| **H0** | 只读看清这颗 I219 | 门禁后移 + `attach_readonly` + `e1000e phy` 只读报告 | TCG（82574L 走同一函数）+ 真机 |
| **H1** | 复用过桥：`family_ops` 接口 + 共用 MDIC + **82574 profile** | `phy_mdic.cpp`、`family_82574.cpp`、`e1000e phyrd/phywr` | TCG（行为与现状一致）+ 真机只读 |
| **H1.5** | kshell 不阻塞：作业模型 + 前台有界等待 | 作业表、命令改“启动即返回”、脚本前端有界等待 | TCG（人为丢唤醒仍能落盘）+ 真机 |
| **H2** | PCH profile 与生命周期 | `family_pch.cpp`：HV 分页 / SWFLAG / ULP / SMBus / LANPHYPC / K1 / PHY reset / 82577 copper | 真机为主 |
| **H3** | TX 集成与日志契约 | hello 帧、`tx_hello` 日志、脚本段、实机闭环 | TCG 回归 + 真机验收 |

后续（本文不做，只留接口位置）：RX 环、MSI-X、EEE/post-link workarounds、
SpDB 四流。

### 2.1 复用架构：一个 `online`，两份 profile

**结论**：PHY 初始化确实是主要差异点（家族代码的约 3/4），但不是唯一。
另外三处差异（设备表、TIPG、MAC 来源）里有两处可以直接**统一掉**；
最后真正“必须两套”的只有 PHY 的 4 项：**分页读写、prepare、copper_setup**
——复位则是共用流程 + 一个 `cfg_done` 钩子。

**可复用的底子已经很大**：v1 除 `locate()` 的 ID 表外没有任何家族分支——
TX 环 105 行、ISR 121 行、reclaim 93 行、wait 58 行、quiesce 40 行全部与
硅片无关。所以这不是“写两套驱动”，而是“把 PHY 抽成 profile”。

**差异清单**（A=完全共用，B=共用流程+参数/小钩子，C=家族独立函数，
D=主动统一、消除差异）：

| 差异点 | 82574 | I219（pch_mtp） | 处理 |
|---|---|---|---|
| 设备 ID / mac_type | `10D3/10F6/150C` | `550A/550B` | **B**：constexpr 表 |
| PHY 传输（MDIC 握手） | 同一段 | 同一段 | **A** |
| PHY 分页 | reg 22 选页 + addr 1 | HV 规则（addr 1/2，page≥768 用 reg 号） | **C**：两个函数 |
| PHY 所有权 / PM 绕过 | 无 | SWFLAG + ULP + SMBus + LANPHYPC + K1 | **C**：PCH 独有，82574 空实现 |
| PHY 复位 | `CTRL.PHY_RST` + 延时 | 同上 + `get_cfg_done(LAN_INIT_DONE)` | **B**：同一流程 + `cfg_done` 钩子 |
| PHY 上电 | 清 `BMCR.PDOWN` | 同 | **A** |
| 铜缆物理层 | M88 `copper_link_setup` | 82577 + MDIX + `ASSERT_CRS_ON_TX` | **C**：两个函数 |
| 自协商 | advertise + `ANRESTART` | 同 | **A** |
| MAC 地址来源 | Linux 读 NVM | Linux 读 NVM | **D**：都读 RAR0（硬件已预载） |
| TIPG | Linux 不写（用 NVM 默认） | 只改 IPGT | **D**：都只改 IPGT 字段，不碰 IPGR1/2 |
| PBA / 流控 / MTA | 不用 | 不用 | **D**：都不写 |
| TX 环 / MSI / DD / offline | — | — | **A** |

**最小家族面（接口）**：

```cpp
struct phy_ctx;                      // mdic 句柄 + page 缓存 + phy_addr + SWFLAG 状态

struct family_ops {
    // 分页读/写：PCH 的实现内部持 SWFLAG，82574 直接 MDIC
    loc_code_t (*read_reg)(phy_ctx&, uint32_t page, uint32_t reg, uint16_t*);
    loc_code_t (*write_reg)(phy_ctx&, uint32_t page, uint32_t reg, uint16_t);
    // 生命周期
    loc_code_t (*prepare)(phy_ctx&);        // PCH: gate/ULP/SMBus/LANPHYPC/K1；82574: 空
    loc_code_t (*reset)(phy_ctx&);          // pulse + cfg_done；82574 只需延时
    loc_code_t (*copper_setup)(phy_ctx&);   // M88 或 82577
};

struct family_profile {
    uint16_t              device_ids[4];
    device::mac_type      mac;
    uint32_t              phy_ids[3];   // 82574: 0x01410CB1；PCH: 0x015400A0
    const family_ops*     ops;
};
```

**共用 `online()` 骨架**（对外只有一个 `online`，内部没有 `if (pch)`）：

```
identify() → quiesce() → p = profile_for(device_id)
  → p.ops->prepare()        // 82574: 空；PCH: 策略性绕过 PM 坑
  → p.ops->reset()
  → power_up()              // 共用：清 BMCR.PDOWN（经 p.ops->write_reg）
  → id = identify_phy(); 与 p.phy_ids 比对
  → p.ops->copper_setup()
  → observe_link()          // 共用：BMSR + STATUS，只观测
  → mac = read_rar0()       // 共用
  → tipg_configure()        // 共用：只改 IPGT 字段
  → tx_setup() → isr_setup()
```

> 这段骨架整体在 worker 线程里执行（H1.5）；命令只负责启动与查询，
> 不在 shell 线程上等它。

**纪律**：

1. `online()` 里**不允许出现 `if (pch)` / `switch (device_id)`**；
   家族判断只出现在 `profile_for(device_id)` 一处。
2. 每个 ops 自己管等待/超时/SWFLAG；共用层只看返回码。
3. 任何一步失败统一转 `phase=failed`，失败点由 family 函数写日志。
4. **82574 profile 先落地**，TCG 立刻证明“抽接口没改坏行为”；
   PCH profile 后加，共用层不动。

**代码布局**：

```
device_v1.cpp      online 骨架 + 环/MSI/offline（新增约 60 行接线）
phy_mdic.cpp       MDIC 传输，共用（约 80 行）
family_82574.cpp   profile + 4 个 ops（约 180 行）
family_pch.cpp     profile + prepare/read/write/reset/copper（约 450 行）
```

---

## 3. 逐跳详案

### H0 — 只读取证：先证明“能看见”，再谈“能改”

**目的**：在**不改变设备状态**的前提下，拿到 I219 的第一手证据。
这一跳的价值不是功能，而是把后面所有失败的前提排除掉（PHY 在不在 SMBus、
ME 有没有接管、RAR0 是不是那个 MAC）。

**关键设计：门禁后移（D1）**

现状 `locate()` 在映射 BAR 之前就拒绝 I219，导致连只读都做不了。拆成两段：

```
identify()          只做：vendor/device/revision、BAR 版面、Command.MEM、映射
                    不做家族判断 → 任何 Intel 以太网都能到这里
probe() 的写段入口   family_allowed() 在这里才判
                    I219 进入 PCH 分支；不认识的 ID 仍在写硬件前失败
```

`identify()` 之外再加一个**只读挂载**：

```
attach_readonly():
    保存 Command 原值
    置 MEM（不动 BM）
    探测 BAR → 映射 UC 窗口
    …读…
    卸映射 → 恢复 Command 原值
```

这样 H0 结束时设备的持久状态与进来前一致（只碰了 Command 的 MEM 位并还原）。
MDIC 读事务本身会写 `MDIC` 命令寄存器，这是读操作的组成部分，不改变 PHY。

**新增命令**（只读，risk = SAFE）：

```
e1000e phy            # 一次性打印下面这张表
```

```
e1000e: phy id=0x015400a0 rev=0x0 (expect 0x015400a0) mdic ready=1 err=0 echo=ok
e1000e: phy FWSM=0x........ FW_VALID=0 RSPCIPHY=1 ULP_CFG_DONE=0
e1000e: phy EXTCNF_CTRL=0x... SWFLAG=0 GATE_PHY_CFG=0
e1000e: phy CV_SMB_CTRL(769.23)=0x... FORCE_SMBUS(phy)=0 CTRL_EXT=0x... FORCE_SMBUS(mac)=0
e1000e: phy BMCR=0x... PDOWN=0 BMSR=0x... LSTATUS=1 STATUS=0x... LU=0 speed=-- fd=--
e1000e: phy KMRNCTRLSTA=0x... RAR0=<MAC> PBA=0x........
```

**判据**

- TCG（82574L）：`phy id=0x01410cb1`，`ready=1 err=0`，`echo=ok`；
  证明 MDIC 原语的握手/回读判据正确。QEMU 的 `STATUS.LU=1` 属预期差异。
- 真机：`phy id` 非 0 非 `0xFFFFFFFF` 且高 24 位 = `0x015400`；
  `FWSM` 与历史基线一致（具体值见 `real_mechain_test`）→ 证明我们没动过它；
  `RAR0` 是合法单播且与 Linux 侧 `ip link` 一致。
- 失败：`mdic err=1` 或 `id=0/0xffff`。H0 **保持只读**，不在这里做补救；
  补救（SMBus 解绑 / LANPHYPC / ULP）是 H2 的职责，按 §3.2 的策略执行。
  把现场写清楚，H2 才知道从哪一步开始。

**改动文件**：`device_v1.cpp`（拆 `locate`、加 `attach_readonly`）、
`device_v1.hpp`（新私有方法 + `phydump` 结果结构）、`csr.hpp` 无需改、
`e1000e_kshell_commands.cpp`（`phy` 子命令）。

> H0 的 MDIC 读先写成最小 helper；H1 抽到 `phy_mdic.cpp` 时**只搬家不改
> 逻辑**（拆改分离，宪法 §7.2），H0/H1 的 commit 各自独立。

---

### H1 — 复用过桥：接口 + 共用 MDIC + 82574 profile

**目的**：先把 `online()` 与 PHY 解耦，**用 82574 把骨架和接口在 TCG 上
压稳**，再让 H2 只加一份 PCH profile。这一跳结束时，82574 路径的行为必须
与现在完全一致。

**本跳交付**

1. **接口定义**（§2.1）：`family_ops` / `family_profile` / `phy_ctx`。
   `online()` 骨架只依赖接口，不认设备 ID。

2. **`phy_mdic.cpp`：共用 MDIC 传输**（`phy.c:129/208`）
   ```
   MDIC = data | reg<<16 | phy_addr<<21 | OP
   有界轮询 READY（上限 ≈ 640×3 × 50us）
   成功 = READY=1 && ERROR=0 && 回读 reg 字段 == 请求 reg
   ```
   三条同时判，缺一条都按失败。**这段代码两个家族一字不差**，
   页面策略在调用者（profile）里。

3. **`family_82574.cpp`：profile + 4 个 ops**
   - `read_reg/write_reg`：`BM_PHY_PAGE_SELECT(22)` 选页 + addr 1；
   - `reset`：`CTRL.PHY_RST` 脉冲 + `reset_delay_us`；
   - `copper_setup`：M88 路径（advertise 由共用层写）；
   - `prepare`：空实现。

4. **`online()` 接线**：`probe()` 改成“identify → quiesce → profile →
   prepare → reset → power_up → phy_id → copper_setup → link 观测 →
   RAR0 → tipg → tx_setup → isr_setup”，82574 走通即证明骨架正确。
   H1 先同步调用；H1.5 把这个函数原样搬进 worker（只改调用点，不改逻辑）。

5. **命令**：`e1000e phyrd <page> <reg>`（SAFE）与
   `e1000e phywr <page> <reg> <value>`（DANGEROUS），都走 profile 的
   read/write，不另开直通后门。

**判据**

- TCG 回归：82574 的 `online` / `tx` / `txhold` / `offline` 行为与改动前
  一致，日志只允许**新增** PHY 行；
- TCG：`phyrd 0 2` / `phyrd 0 3` 得到 `0x0141` / `0x0CB1`；
- 真机：H0 的只读报告仍然成立（同一套 read 路径）。

**H2 才做**：HV 分页、SWFLAG、`check_reset_block`、`prepare`
（gate/ULP/SMBus/LANPHYPC/K1）、82577 `copper_setup`——全部落在
`family_pch.cpp`，**不改共用层**。

**上下文纪律（H1 就要定）**：PHY 等待跨度到秒级（SWFLAG 1 s、ULP 2.5 s），
不能忙等。若 kshell 命令路径的线程允许 `kthread_sleep`，就地等待；
否则整个 PHY 流程放进一个 kthread（同 `txhold` 的 `creat_kthread` 模式）。
**不允许在 ISR / panic 路径里调 PHY 访问。**

**改动文件**：新增 `phy_access.hpp`（接口 + `phy_ctx`）、`phy_mdic.cpp`、
`family_82574.cpp`；`device_v1.cpp`（骨架接线）、
`e1000e_kshell_commands.cpp`（两条命令）。

---

### H1.5 — kshell 不阻塞：作业模型与前台有界等待

**规则（设计方 2026-11-26）**：kshell 命令处理函数里**不允许任何无界等待**。
会阻塞的操作——PCH bring-up 的秒级等待、TX 的 `tx_wait_on` 无超时阻塞——
一律在**独立 kthread** 里执行。命令只负责启动 / 查询 / 放弃。

**为什么必须这样**：TX 一旦丢中断、丢唤醒，`tx_wait_on` 会永久睡。如果它跑在
shell 线程上，shell 就再也发不出 `kglog` / `log flush`，外部什么证据都拿不到。
把阻塞放进 worker，shell 始终可用，日志始终能落盘。

**现状违规点（本跳要修）**：

- `e1000e tx` / `e1000e txhold` 在命令处理函数里调 `submit_and_wait` →
  `tx_wait_on`（纯阻塞、无超时，scope §11.2 拍板保留）；
- 将来的 `e1000e online`（PCH）会做 1 s SWFLAG、2.5 s ULP 等等待。

**实现**

1. **作业表**（e1000e 模块内静态）：`id / kind(online|hello|tx|txhold) /
   state(pending|done|failed|abandoned) / started_ms / rc`。单设备单作业，
   同时只允许一个；新命令遇到 pending 直接返回 **BUSY**（不排队、不等待）。
   执行体优先用**一个常驻 worker 线程 + 作业槽**（避免反复建线程与退出
   竞态）；若常驻线程与现有调度原语不合，退回 `txhold` 的 per-job
   `creat_kthread` 模式。
2. **命令全部“启动即返回”**：
   - `e1000e online` → `job_start(online_body)`
   - `e1000e tx / txhold / hello` → `job_start(tx_body)`
   - `e1000e status` → 打印作业状态，**绝不 join**
   - `e1000e jobs` → 只读快照（可选，用于脚本/排障）
3. **作业体内**允许 `tx_wait_on`（无超时）和 PHY 睡眠；只写日志与作业状态，
   不调用任何 shell 前端 API。
4. **前台等待放在脚本前端，不放命令里**：前端增加一个模块无关的
   “pending 计数”注册接口；`kshell_v2_script` 在**每行执行前**若发现
   pending > 0，做一次**有界等待**（默认 30 s，键
   `kshell.script.job_wait_ms` 可覆盖）。等待用 `kthread_sleep(10 ms)`
   轮询 pending 实现，不依赖“带超时的条件变量”。等待前先 `log flush`；
   超时后记录 `job=timeout` 并继续执行（不是死等）。**同一作业只等一次**，
   超时后本轮不再等它，避免后续每行再各等 30 s。这样即使唤醒永久丢失，
   **等待前日志已经在盘上**，机器照常 reset。
5. `e1000e offline` 也走作业；与 pending 作业冲突时先 `abandon`
   （改 phase 让 `tx_wait_on` 返回 `SRC_LOC()`，是现有语义）。

**判据**

- TCG：`txhold` 仍能证明唤醒（worker 里 `blocked=1 woke=1`）。
- **故障注入**：临时让 `IMS=TXDW` 不再补发（debug 开关或 gdb 改寄存器），
  `e1000e tx` 立即返回；随后 `e1000e status` / `kglog` / `log flush`
  全部成功；脚本 `job=timeout` 后仍落盘并 reset。
- 真机：PCH bring-up 期间 shell 可响应，日志里能看到作业 `start/done`
  与 `pending` 状态行。

**改动文件**：`e1000e_kshell_commands.cpp`（作业表、命令改造）、
`src/kshell_v2/kshell_v2_script.cpp`（前台有界等待）、
`src/include/boot/boot_cfg.h`（新键 `kshell.script.job_wait_ms`）、
`device_v1.cpp`（`online_body` / `tx_body` 拆分，不改变逻辑）。

> 这是 kernel 级改动（脚本前端），单独一个 commit；CI 输出判据
> （`##SCRIPT_DONE##` / `status=OK`）不变。

---

### H2 — PCH profile 与生命周期（写路径，真机为主）

> **2026-11-26 拆分**：H2a（只读）= PCH 的 HV 地址规则 + `e1000e phy` 走
> profile，先用 **addr 2** 复核 PHY 是否可达（H0 用 addr 1 读到全 0，不能
> 据此判定不可达）；H2b（写路径）= prepare / reset / 82577 copper。
> 地址规则以 Linux `__e1000_read_phy_reg_hv` 为准：page 0（IEEE 0..15）
> 用 addr 2；page≥768 用 addr 1，且只有 reg>15 才写 reg 31 = page<<5。

**目的**：把 PHY 从“固件/ME 留下的任意状态”带到“能自协商、能通链路”，
并读出 MAC。顺序照 `init_phy_workarounds_pchlan`（`ich8lan.c:341`），
但**每一步都要有可读判据**，失败停在具名步骤。

**范围纪律**：这一跳**只新增 `family_pch.cpp`**，共用层与 `online()` 骨架
不动。PCH profile 实现的就是 §2.1 那 5 个 ops：

| op | 要点 |
|---|---|
| `read_reg/write_reg` | HV 分页：`page = off>>5`；`page>=768` → addr 1、低 5 位是寄存器号；`page<768` → addr 2、走 16/17 地址-数据端口。内部持 SWFLAG |
| `prepare` | gate → ULP → SWFLAG → K1 → SMBus/LANPHYPC（下表） |
| `reset` | `check_reset_block` → `CTRL.PHY_RST` 脉冲 → `get_cfg_done(LAN_INIT_DONE)` + 清 `PHYRA` |
| `copper_setup` | 82577：`ASSERT_CRS_ON_TX`/DOWNSHIFT、MDIX auto、KMRN 参数；advertise 由共用层写 |

SWFLAG 纪律（`ich8lan.c:1883`）：构造等 0（100×1 ms）→ 置 1 → 等站住
（1000×1 ms）；析构清 0，若已被别人清掉只记 debug、不假装成功。
**这是本项目第一次在 e1000e 里引入锁语义，必须在同一 commit 更新
`Docs/LockDiscipline.md`**（宪法 §3.3）。

```
PCH bring-up（仅 pch_mtp：0x550A/0x550B）
 ├─ ① gate_hw_phy_config(1)                    EXTCNF_CTRL.GATE_PHY_CFG=1
 ├─ ② disable_ulp(force)                       电源管理坑，策略性绕过
 ├─ ③ swflag_guard 取得所有权
 ├─ ④ reconfigure_k1（MTP）                    FEXTNVM12.PHYPD_CTRL + 770.21.K1_EXIT_TO
 ├─ ⑤ phy_is_accessible                        SMBus 解绑 / 必要时 toggle LANPHYPC
 ├─ ⑥ 归还 SWFLAG
 ├─ ⑦ check_reset_block                        只判定（被 ME 禁则记失败）
 ├─ ⑧ phy_hw_reset                             CTRL.PHY_RST 脉冲（内部复位，允许）
 │     └─ get_cfg_done: LAN_INIT_DONE，清 PHYRA
 ├─ ⑨ 再 check_reset_block
 ├─ ⑩ 再 acquire → reconfigure_k1 → release
 ├─ ⑪ get_phy_id → phy_type=i217                期望 0x015400A0
 ├─ ⑫ BMCR.PDOWN=0（power up）                  电源管理坑，策略性绕过
 ├─ ⑬ setup_link
 │     ├─ CTRL.SLU=1；清 FRCSPD/FRCDPX
 │     ├─ copper_link_setup_82577（ASSERT_CRS_ON_TX|ENABLE_DOWNSHIFT、MDIX auto）
 │     ├─ KMRNCTRLSTA 不写：MTP 的 setup_copper_link_pch_lpt 不走
 │     │   setup_physical_interface（那是更老 ich8lan 路径），2026-11-26 复核删除
 │     ├─ advertise(MII_ADVERTISE / MII_CTRL1000) + BMCR ANENABLE|ANRESTART
 │     └─ 有界轮询 BMSR（>10 轮即“link 未起”，不是失败）
 └─ ⑭ 读 RAR0 → MAC 合法性校验（单播、非全 0/全 F）
```

**复位纪律（D1 已由设计方澄清）**：上面 ⑧（以及 ② 内部隐含的 PHY reset）
可以自由执行，必要时连 `CTRL.RST` 全复位也在授权范围内。唯一的“禁止”是
**不向上暴露 reset 命令**——kshell 与对外 API 里没有 `e1000e reset` 这种东西，
初始化内部的复位属于实现细节，不进调用面。

**为什么是这个顺序**：ULP 关闭（②）和 PHY reset（⑧）都会让 PHY 短暂不可访问，
所以“可达性判定”（⑤）夹在中间；K1 要在可达性判定前后各刷一次，因为
ULP/reset 会改 PHY 的超时参数。这个顺序不是我们发明的，是 `ich8lan.c` 的顺序。

**每一步的日志**（失败时能定位到具体步骤，scope §1.2 第 6 条）：

```
e1000e: pch step=gate-phy-cfg ok
e1000e: pch step=disable-ulp ok (ulp_cfg_done=1)
e1000e: pch step=swflag ok
e1000e: pch step=k1 ok
e1000e: pch step=smbus ok (forced=0)
e1000e: pch step=phy-reset ok (cfg_done=1)
e1000e: pch step=phy-id ok id=0x015400a0
e1000e: pch step=power-up ok bmcr=0x1140
e1000e: pch step=autoneg started (advertise=0x01e1 ctrl1000=0x0300)
e1000e: pch step=link state=up speed=1000 fd=1 (bmcr=0x1140 bmsr=0x796d status=0x...)
e1000e: pch step=mac ok rar0=<MAC>
```

**判据**

- 真机：每一步 `ok`；`phy-id` 命中 `0x015400A0`；`link state=up speed=1000`
  （对端 r8169 也应是 1000/全双工）；`rar0` 是合法单播。
- `link state=down` **不算 H2 失败**（可能没插线、对端没起来），
  但 H3 的验收必须等 link up。
- 失败处置：停在具名 step，`phase=failed`，保留寄存器快照；
  **不无限重试**；LANPHYPC/SMBus 只按上表的有界流程执行一次，仍失败就停。

**已知电源管理坑与绕过策略**（设计方口径：策略性绕过，不追求“保持上游状态”）：

| 坑 | 硬件现象 | 绕过动作 | 判据 |
|---|---|---|---|
| **ULP**（I218 超低功耗） | PHY 时钟/供电被关，MDIC 不通 | `disable_ulp(force)`：LANPHYPC → 解 `FORCE_SMBUS` → `HV_PM_CTRL.K1_ENABLE=1` → 清 `I218_ULP_CONFIG1` 有效位再置 `START` → 清 `FEXTNVM7.DISABLE_SMB_PERST` → PHY reset | `ULP_CFG_DONE=1`，随后 PHY ID 可读 |
| **SMBus 占用** | MDIC ERROR / 超时 | 清 `CV_SMB_CTRL.FORCE_SMBUS` + `CTRL_EXT.FORCE_SMBUS`；读失败时置 MAC 侧 50 ms 重试再清 | PHY ID 可读，两侧 `FORCE_SMBUS=0` |
| **LANPHYPC / PERST 滞留** | PHY 接口没接到 MAC | toggle LANPHYPC：`FEXTNVM3.PHY_CFG_COUNTER=50ms` → `LANPHYPC_OVERRIDE` → 拉低 → 释放 → 等 `LPCD` | 切换窗口外 MDIC 稳定，不把窗口内的 MDI error 当结论 |
| **PHY PDOWN** | `BMCR.PDOWN=1`，不发链路 | 清 `PDOWN`（只清不置） | 回读 0 |
| **K1 退出参数** | 链路唤醒慢、丢包 | `reconfigure_k1`（MTP）：`FEXTNVM12.PHYPD_CTRL=P1` + `770.21.K1_EXIT_TO=0xF00` | 写完回读一致 |
| **SMB_PERST** | PERST 后 PHY 又掉回 SMBus | 清 `FEXTNVM7.DISABLE_SMB_PERST` | 回读 0 |
| **PCIe ASPM L1** | 空闲进低功耗，首帧唤醒慢 | 本阶段不改 ASPM，只记录 `LNKCTL`；真出现首帧丢再单独立项 | 日志有 `LNKCTL` 快照 |

**online/offline 循环幂等判据**（设计方三个验收点之一）：

| 时点 | 必须成立 |
|---|---|
| 每轮 `online` 后 | PHY ID == 首轮；RAR0 == 首轮；link 状态不劣于首轮；能发 TX |
| 每轮 `offline` 后 | `TCTL.EN=0`、`RCTL.EN=0`、环 5 组寄存器回读全 0；DMA 计数归零；**PHY 不回滚**（`PDOWN` 仍 0、advertise 不变） |
| 3 轮之后 | `status` 的 `free_slots` 复原；`batches_completed == batches_submitted`；`failed` 不增长 |
| 反例处理 | 第二轮 PHY ID 读不到 → 说明 offline 期间有东西（ME/固件/PM）把 PHY 送回 SMBus/ULP：先记录 `FWSM/EXTCNF_CTRL/CTRL_EXT` 快照，再决定 online 是否要重跑 ②⑤ |

**改动文件**：新增 `device_v1_pch.cpp`（或 `pch_bringup.cpp`）+ 头文件声明；
`device_v1.cpp` 的 `probe()` 在 `nvm_ready` 位置调用；
`e1000e_kshell_commands.cpp` 的 `status` 增加 PCH 字段。

---

### H3 — TX 集成、日志契约、实机闭环

**目的**：把 H2 的 PHY 状态接到已有的 TX 环上，发出那 25 B，
并让两侧日志能自动对账。

#### 3.1 家族门正式放开

门禁不再是 `family_allowed()` 的硬编码列表，而是 `profile_for(device_id)`
是否返回非空：82574 profile 与 PCH profile 都注册后，`0x550A/0x550B`
自然通过。但**不是为了放而放**：`online()` 的骨架顺序保证
“PHY 没就绪就不会进 `tx_setup()`”。反例（必须避免）：门放开了、
PHY 步骤失败、代码继续开 `TCTL.EN` —— 那正是当初加门禁要防的
“TCTL 开着、PHY 没初始化”半状态。做法：

```
online():
  identify → quiesce → profile
  → PHY 段（任一步失败 → phase=failed，直接返回）
  → tx_setup → isr_setup
```

#### 3.2 修正 TIPG 写法（真机差异）

#### 3.2 修正 TIPG 写法（真机差异）

现状整写 `TIPG = IPGT(8) | IPGR1(8)<<10 | IPGR2(6)<<20`。
实机基线 `IPGR2=9`，Linux 在 PCH 路径上**只改 IPGT 字段**（`ich8lan.c:1560`，
读-改-写掩 `E1000_TIPG_IPGT_MASK`）。改为：

```
只有 82574 家族整写 82543 默认
PCH 家族：读 TIPG，只改 IPGT（1000M 用 8），保留 IPGR1/IPGR2
```

#### 3.3 hello 命令

```
e1000e hello [cycles]     # 默认 3，上限 8
```

每次调用 = `cycles` 轮「online（或复用已 online）→ 发 1 帧 → 等 DD」。
组帧（25 B 逻辑帧，不含 FCS）：

| 偏移 | 内容 |
|---|---|
| 0..5 | `ff:ff:ff:ff:ff:ff` |
| 6..11 | RAR0 读出的 MAC |
| 12..13 | `0x88 B5` |
| 14..24 | `"Hello,World"`（11 B，无 NUL） |

`TCTL.PSP` 已置位 → 硬件补到 60 B；描述符 `IFCS` → 硬件加 FCS。
作业体内发送前确认 `phase == tx_ready` 且 `link_state` 已记录（不要求 up，
但要写进日志，免得“没插线”被当成驱动 bug）。

**执行模型**：`e1000e hello` 是**作业启动器**（H1.5），命令立即返回；
3 轮在 worker 里跑，每轮结束写一条 `tx_hello` 行。脚本前端在下一行前
有界等待作业完成，等待前已 `log flush`，所以中途卡住也不丢证据。

#### 3.4 帧缓冲与 cache（x86 事实，别再抄错）

x86-64 上 PCIe DMA 对 WB 内存是**cache-coherent**（设备读会 snoop CPU cache）。
`r8169_controller.cpp:38` 已经这么写。所以：

- 默认**不**需要 `clflush`，也**不**需要 `invalidate`；
- `e1000e_kshell_commands.cpp:190` 那句“真机路径要补 cache 维护”是 TCG 时期的
  保守注记，H3 时改成“x86 DMA 一致，无需 flush；若页面属性为 WC/UC 才需
  `sfence`”；
- 如果真机出现“描述符/帧内容不是我们写的那份”，先查页属性，再考虑 flush，
  **不要先加一条无条件 clflush**（那会掩盖真正的问题）。

#### 3.5 日志契约（逐字符）

LpVice 工具的正则（`spdb-hello-recv:210-215`）：

```
RE_SENT  = tx_hello:\s+sent\s+(\d+)B\s+dst=(..)\s+src=(..)\s+ethertype=0x(....)\s+payload="(.*?)".*?frames_sent=(\d+)
RE_READY = controller ready,\s+src MAC\s+(..)
RE_CYCLE = cycle\s+(\d+)\s*/\s*(\d+)
```

驱动侧必须打出（每轮一条，`frames_sent` 固定 1）：

```
e1000e: tx_hello: sent 25B dst=ff:ff:ff:ff:ff:ff src=<RAR0 MAC> ethertype=0x88b5 payload="Hello,World" (DD observed, frames_sent=1, cycle 1/3)
```

online 成功后再补一条（工具会收集，暂不作硬判据）：

```
e1000e: controller ready, src MAC <RAR0 MAC>
```

**纪律**：格式属于跨仓契约，改动必须同步 LpVice 侧工具与
`/opt/sparrowos/docs/hello-rx.md`；不允许单边改。

#### 3.6 脚本与 CI

`scripts/kshell/e1000e.txt`（CI 与实机共用）在现有段后追加：

```
e1000e hello 3
e1000e status
kglog
log flush
```

- QEMU 82574L：走 82574 分支，`hello` 只是 25 B 测试帧，用来回归“新命令没
  破坏环”；`link`/PHY 字段在 QEMU 里是假的，脚本不据此判红。
- 真机 I219：走 PCH 分支，这条命令就是验收动作。

#### 3.7 实机闭环（执行顺序）

1. LpVice 侧先武装：`spdb-hello-arm`（3 帧 / 900 s，先武装后冷启动）。
2. PSLaptop 构建 + 部署三大件（`installandtestonthismechain.sh`）。
3. 启动进 SparrowOS —— **由设计方另开 session 处理**（本文不写 GRUB 步骤）。
4. 机器跑完脚本自动 `log flush` + reset 回 Linux。
5. 取回 `kshell_log_<salt>.txt`，在 LpVice 上：
   `spdb-hello-recv --replay <pcap> --log <kshell_log>` 或直接看 arm 的结论。
6. 把结果写进 `real_mechain_test/logs/`（机器事实与原始日志只进那个仓）。

### H3.1 — TX 压测：64B × 1000 / 1500B × 1000

**目的**：把「能发 1 帧」扩到「能连发 1000 帧」，压的是**环回收**而不是 PHY：
槽位有无泄漏、handle 的 generation 是否防住 ABA、批尾 DD 判据在高批量下是否漏唤醒。

#### 4.1 准入判据（先写死，代码与文档同口径）

```
send_frame_async 接受条件：
  TX.free_slots >= descs_count
其中 TX.free_slots = tx_desc_count - 1 - 在飞槽数
     （环长减 1 的「留空槽」已经扣掉，不在调用方再减一次）
```

- **不存在第二条**基于 `tx_desc_count` 的判据；`descs_count > tx_desc_count - 1`
  只是这条判据的推论（`free_slots` 上界），实现里要么删掉、要么写成注释/断言。
- 一次调用最多 `tx_desc_count - 1`（256 环 → 255）个描述符；**压测必须分块**：
  每块 `min(剩余, 当前 free_slots)` → 提交 → `tx_wait_on(块尾 handle)` → 下一块。
- 分块大小由 `tx_free_slots()` 现场决定，**不写死 200**；`kTxCaseMaxFrames`
  只当命令参数上限用（H3.1 提到 ≥ 1000，建议 4096）。

#### 4.2 命令

```
e1000e burst <len> <n>      # 默认 len=64 n=1000；len 14..1514，n 1..4096
```

- 与 tx/txhold 一样是**作业启动器**（H1.5），正文在 worker 里；命令立即返回。
- 帧缓冲复用现有 `ensure_frame_buffer()` 那块 DMA 页：所有描述符指向**同一物理
  地址**（零拷贝演示；内容一次写好，整轮不变）。
- 打印策略（有界日志，8 KiB 静态环不能刷爆）：每 256 帧一行进度，结束时一行汇总：
  ```
  [e1000e] burst: done len=64 n=1000 blocks=4 frames=1000/1000 irqs=... elapsed_ms=... fps=...
  ```
- 失败语义：`send_frame_async` 拒绝（含 `rejected_no_room`）或 `tx_wait_on` 失败
  → 立刻失败收尾并打印已完成的帧数，**不忙等重试**；单批等待仍靠 ISR（无超时，
  与现有 tx 一致），脚本前端只做有界等待。

#### 4.3 判据

| 项 | 期望 |
|---|---|
| `frames_completed` | == n |
| `batches_completed` | == `batches_submitted` |
| `reclaimed_slots` | == n |
| `tx_free_slots()` 收尾 | 回到 `tx_desc_count - 1`（255） |
| `bad_status_slots` | 0 |
| `rejected_no_room` | 0（分块正确时不该出现） |
| 帧长 | 64B 帧线上 64B；1500B 帧线上 1500B（PSP 只补 <60B） |

#### 4.4 LpVice 侧

- 64B × 1000：`spdb_pcap_analyze.py` 的 window 统计应是 1000 帧、长度全 64B、
  src 一致；`over-threshold` 允许出现（10M 线速下发送窗口短，间隔阈值仍按 50 ms）。
- 1500B × 1000：线上 1500B；10M 链路上约 **12–13 s**（含 IFG），要确认脚本前端
  `kshell.script.job_wait_ms`（默认 30000）够用，不够就显式调大而不是改驱动。
- 丢帧要区分「驱动没提交」与「线上丢了」：前者看 `frames_completed`，
  后者看 pcap 计数差。

---

## 4. 代码落点与新增契约

| 文件 | H0 | H1 | H1.5 | H2 | H3 |
|---|---|---|---|---|---|
| `device_v1.hpp` | 拆接口、`attach_readonly`、phy 快照结构 | 持有 `profile*` | — | — | `hello`/link 字段 |
| `device_v1.cpp` | `identify()`/`locate()` 拆分、只读报告 | `online()` 骨架接线 | `online_body`/`tx_body` 拆分 | **不改** | 门禁、TIPG、hello |
| 新增 `phy_access.hpp` | — | ✅ 接口 + `phy_ctx` | — | — | — |
| 新增 `phy_mdic.cpp` | — | ✅ 共用 MDIC | — | — | — |
| 新增 `family_82574.cpp` | — | ✅ profile + 4 ops | — | — | — |
| 新增 `family_pch.cpp` | — | — | — | ✅ profile + 5 ops | — |
| `phy.hpp` | 不动（纯常量） | 不动 | — | 复用 | 复用 |
| `csr_bits.hpp` | 可能要补 ULP/K1/FEXTNVM 位常量 | — | — | 同左 | 同左 |
| `e1000e_kshell_commands.cpp` | `phy` | `phyrd/phywr` | 作业表 + 命令改启动 | `status` 字段 | `hello`，日志契约 |
| `src/kshell_v2/kshell_v2_script.cpp` | — | — | ✅ 前台有界等待 | — | — |
| `src/include/boot/boot_cfg.h` | — | — | ✅ `kshell.script.job_wait_ms` | — | — |
| `scripts/kshell/e1000e.txt` | — | — | — | — | ✅ |
| `Docs/LockDiscipline.md` | — | — | — | ✅ SWFLAG | — |

新增常量一律按 Linux 原名注释出处（`ich8lan.c:xxxx` / `defines.h:xxx`），
不造名字、不猜位。

---

## 5. 风险登记

| # | 风险 | 现象 | 缓解 |
|---|---|---|---|
| R1 | PHY 停在 SMBus（ME/ULP/PERST 留下） | MDIC 全 ERROR/超时，PHY ID=0 | H0 只读先判定；H2 ⑤ 按 §3.2 表解绑（已获授权） |
| R2 | ME 接管（`FWSM.FW_VALID=1`） | 我们写的 PHY 配置被 ME 覆盖 | 本机基线 0；每次 online 重读 FWSM，=1 直接 fail closed + 日志 |
| R3 | `RSPCIPHY=0`（复位被 ME 禁） | `check_reset_block` 超时 | 有界判定后记 step 失败；默认不动 `DRV_LOAD`（scope §9.3），并把 `FWSM` 一起落日志 |
| R4 | PHY ID 读到 0 或全 1 | 无法确认型号 | 先试 `set_mdio_slow_mode_hv` 再读；仍失败即 fail，不猜 |
| R5 | **无 link** | `BMSR.LSTATUS=0`，帧死在 PHY | 区分“online 成功”与“验收失败”；日志分开打；先查线/对端 ethtool |
| R6 | 对端 r8169 速率抖动（LPVICE.md 记过 10M/1G 抖动） | 偶发收不到或半双工 | 真机记录两侧 `ethtool`；必要时 advertise 只留 1000 全双工 |
| R7 | TIPG 整写改了 `IPGR2` | 与厂商 NVM 默认（9）不一致，互操作异常 | H3 改成 PCH 只改 IPGT 字段 |
| R8 | PBA/流控未按 I219 写 | 高负载丢包（本次 3 帧不受影响） | 本次不追；记入后续项 |
| R9 | MSI 在 I219 上行为 | 中断不来 / 向量错 | v1 已有 MSI 单向量；真机以 `tx_irqs` 计数判定；失败退回纯轮询（另立跳） |
| R10 | 无 RTC/时间基准 | 日志 salt 与时间 | 与本次无关；沿用 boot_salt |
| R11 | 脚本前端不认失败 | PCH 失败后继续 `tx` | 脚本无分支；靠 `probe()` 的 `phase=failed` 让后续 tx 显式失败 |

---

## 6. 拍板状态

> 2026-11-26 设计方澄清后，D1/D2/D3/D8/D9/D10 已定；剩下 D4/D5 不阻塞动工，
> 默认按推荐执行，设计方否决再改。

| # | 状态 | 结论 |
|---|---|---|
| D1 | ✅ **已拍板** | **内部复位不受限**：`CTRL.PHY_RST` 随便用，必要时 `CTRL.RST` 也行。唯一约束是**不向上暴露 reset 接口**（没有 `e1000e reset` 这种命令/API）。判据只有“能否初始化到可发 TX”。 |
| D2 | ✅ **已拍板** | `disable_ulp` / LANPHYPC / `FORCE_SMBUS` 属于**策略性绕过电源管理坑**，允许；按 §3.2 表有界执行、每步留日志。 |
| D3 | ✅ **已拍板**（并入 D2） | `BMCR.PDOWN` 只清不置。 |
| D4 | 🟡 默认执行 | 家族门后移到写段：`identify()` 不判家族，`probe()` 写硬件前判。否则 H0 连 PHY 都读不到。 |
| D5 | 🟡 默认执行 | MAC 从 RAR0 读；本次 TX 不需要 NVM 校验和，`nvm_ready` 语义相应放宽为“身份已确认”。 |
| D6 | 🟡 默认 3 轮 | 3 轮 cycle 顺带验证 online/offline 幂等；对端工具原生支持。 |
| D7 | 🟡 默认保留 | `phywr` 保留但标 DANGEROUS，只用于真机排障。 |
| D8 | ✅ 已定 | offline 不回滚 PHY（`PDOWN` 保持 0、advertise 不变），否则第二轮幂等判据无法成立。 |
| D9 | ✅ **已定（设计要求）** | **最大复用**：对外只有一个 `online`，内部是“共用骨架 + `family_ops` profile（82574 / PCH 各一份）”；家族判断只允许出现在 `profile_for(device_id)` 一处，共用层不出现 `if (pch)`。详见 §2.1。 |
| D10 | ✅ **已定（设计要求）** | **kshell 命令不阻塞**：命令处理函数不做无界等待，阻塞操作进独立 kthread；前台只在脚本层做有界等待，且等待前先落盘。详见 H1.5。 |

---

## 7. 不做什么（防止范围膨胀）

- 不做 RX 环、不做 `RCTL.EN`（本阶段 RCTL 保持 0）。
- 不做 MSI-X、不做多队列、不做 NAPI。
- 不做 EEE / DMoff / WoL / S0ix / runtime PM（初始化里绕 ULP 不在此列）。
- 不做 NVM 读写与校验和（MAC 走 RAR0）。
- **不向上暴露 reset 命令**（kshell / API 无 `e1000e reset`）；初始化内部复位不受限。
- **不在 kshell 命令处理函数里做任何无界等待**：阻塞一律进 worker，
  前台只在脚本层做有界等待（H1.5）。
- 不做 SpDB 帧格式（本阶段只发 hello 常量帧）。
- 不写 GRUB / BootNext（设计方另 session）。
- 不在 kernel 仓写机器事实（MAC/日志路径/原始采样 → `real_mechain_test`）。

---

## 8. 验收清单（一次性打勾）

```
[ ] TCG 回归：run-script.sh --nic e1000e 仍 ##SCRIPT_DONE## status=OK
[ ] TCG：e1000e phy 报 id=0x01410cb1 ready=1 err=0
[ ] 真机：e1000e phy 报 PHY ID=0x015400aX、FWSM 与基线一致、RAR0 为合法单播
[ ] 真机：pch step 全 ok（ULP/SMBus/LANPHYPC 处置结果可见）
[ ] 真机：link state=up speed=1000 fd=1
[ ] 真机：3 条 tx_hello 行，cycle 1/3..3/3，frames_sent=1
[ ] 真机：3 轮后 PHY ID/RAR0 仍与首轮一致，TX 仍能发（幂等）
[ ] 真机：3 轮后 DMA 计数归零，batches_completed == submitted
[ ] 故障注入：IMS 不补发时 `e1000e tx` 立即返回，status/kglog/log flush 仍成功
[ ] 脚本：`job=timeout` 时等待前日志已落盘，机器仍 reset
[ ] 真机：`log flush` 后 reset 回 Linux，kshell_log 完整
[ ] LpVice：收到 3 帧，wire=60B，25B 前缀逐字节 == 契约
[ ] LpVice：--log 对账 src/payload/长度/ethertype 全 PASS
```

---

## 9. 参考

| 主题 | 位置 |
|---|---|
| PHY 访问路径/门 | `e1000e_phy_bringup_briefing_draft.md` §1–§3 |
| Linux 行为研究 | `e1000e_device_state_machine_draft.md` §1–§3 |
| 范围/剪枝状态机 | `e1000e_kernel_lifecycle_scope_draft.md` §1、§9、§11 |
| 现有 TX 实现 | `src/arch/x86_64/core_hardwares/e1000e/device_v1.cpp` |
| 命令面 | `src/arch/x86_64/core_hardwares/e1000e/e1000e_kshell_commands.cpp` |
| 共享脚本 | `scripts/kshell/e1000e.txt` / `var/PSLaptop_boot.cfg` |
| 对端工具 | LpVice `/opt/sparrowos/bin/spdb-hello-recv` `:210-215` |
| Linux 源 | `/mnt/huge_data/custom-kernel/linux-vfio/src/linux-7.3.5/drivers/net/ethernet/intel/e1000e/` |

---

*本文件是 draft：每跳落地后回来改“现状”，不保留历史版本（历史在 git log）。*
