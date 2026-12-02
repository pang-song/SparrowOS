# r8169 TX 链路稳定性门禁（send_frame_async 等链路稳定再发）

> draft — 2026-12-02
> 来源：LpVice `r8169 tx batch` 线速复跑（收端首次取证）暴露「发端在链路未稳定时开打」。
> 决策：**v1 网卡驱动把链路绑死在 `online`**（跨驱动宣言见
> `Docs/Drivers/v1_link_binding_declaration.md`，r8169 与 e1000e 同一口径）；
> r8169 的落地就是本文 §4。
> 机器事实、原始 pcap、对端 dmesg 只进 `real_mechain_test` 仓
> （本轮：`real_mechain_test/logs/20261202-1705_lpvice_tx_batch_rerun/`、
> `real_mechain_test/logs/raw/20261202-170431_lpvice_tx_batch_recv/`）；本文只写机制。

---

## 0. 一句话

`online()` 的链路判据是**本端 PHY**的「link up + autoneg complete」；对端驱动在
链路建立之后还要重新编程 RX（秒级窗口），而 L2 裸帧没有重传 —— 于是
`online` 返回后 7 ms 就开打的 1.48 Mpps 流量，开头一段全掉在线上。
修法：驱动里补「链路稳定」状态（翻转时间戳 + 连续稳定窗口），
`send_frame_async` 在提交前等它成立。

---

## 1. 现象与时间轴（复跑证据）

发端 `r8169 tx batch`：9K 165965/165965 PASS（ratio 116），1.5K 975292/975292
PASS（ratio 100 = 线速）。收端 pcap：

| 组 | 收到 | seq 范围 | 缺口 |
|----|------|----------|------|
| 9K 9014 | 132667 / 165965 | 33299..165965 | **seq 1..33298（前 ≈2.50 s）整段没有** |
| 1.5K 1514 | 975292 / 975292 | 1..975292 | 零缺零重零乱（999.5 Mbit/s） |

对端 dmesg 与本端 kshell 日志对齐（本端只有 µs 戳，按帧数反推墙钟
t0 ≈ 17:05:38.84；建议下次压测脚本开头加 `date` 锚点）：

| 墙钟 | 侧 | 事件 |
|------|----|------|
| 17:05:37 | 对端 | 链路 Down（被测机重启） |
| 17:05:43.4 | 本端 | `online` 进程内 PHY 软复位 + **自协商重启**（`BMCR_RESET|ANRESTART`） |
| 17:05:43–47 | 对端 | 驱动重新 open/configure（RX 重新编程、jumbo C-state 调整等） |
| 17:05:47 | 对端 | Link is Up（第一次） |
| 17:05:48.21 | 本端 | `phy_wait_link` 看到 BMSR link=1 / aneg=1 → **立即返回** |
| 17:05:48.22 | 本端 | `online` 置 `tx_ready`；**+7 ms** 后 `tx batch` 开打 |
| 17:05:50.71 | 对端 | Link is Up（第二次，watchdog 在 configure 之后）→ **从这刻起才真正收得到帧** |
| 17:05:50.715 | 收端 | pcap 第一帧（seq 33299）= 与「对端就绪」同一时刻 |

缺口 33298 帧 ÷ 13.35 kfps ≈ **2.50 s**，正好是本端 link-up 到对端 RX 就绪的差。

---

## 2. 根因（驱动侧缺什么）

1. `phy_wait_link()` 的退出条件只有 `BMSR_LSTATUS`（外加打印 aneg 位）：
   **本端 PHY 视角**，不含「对端数据面已就绪」。
2. `link_state_` / `stats_.link_up` 只在 `phy_bringup` 与 ISR 的 `LinkChg` 分支更新，
   **没有时间戳、没有翻转计数、没有日志** —— 事后无法判断中间有没有再翻。
3. `send_frame_async()` 只查 `phase_ == tx_ready` 与环空间，**完全不看链路**；
   `tx_ready` 一旦置上，压测作业就会以满速灌帧。
4. `online()` 的 PHY 复位 + 自协商重启本身会让对端链路翻一次，触发对端驱动
   重新配置 RX —— 这条链路上的「对端未就绪窗口」正是我们自己制造的，但
   我们没有任何等待。

L2 裸帧压测没有 TCP 重传兜底，所以这个窗口只能靠**发送侧等**。

---

## 3. Linux 参考（linux-7.3.5）与它能给我们的边界

| 机制 | 位置 | 对本案的意义 |
|------|------|--------------|
| phylib 1 s 轮询（`PHY_STATE_TIME = HZ`） | `drivers/net/phy/phy.c:42` | carrier-on 天然比 BMSR 首次置位晚 ≤1 s —— 这就是 Linux 白捡的缓冲 |
| `phy_check_link_status()`：只在 `phydev->link` 翻转时 `phy_link_up()` | `phy.c:1000+` | 我们是 ISR 逐次刷新，语义上等价，但没有「稳定」概念 |
| `genphy_update_link()`：BMSR 连读两次取第二次 | `phy_device.c` | 我们的 `phy_read_status()` 已同构（锁存位处理正确） |
| `genphy_read_status()`：link 已 up 且 autoneg 使能且未翻转时直接返回 | `phy_device.c:2560` | 只在翻转时解析速率/双工；可作为「翻转事件」的判据参考 |
| 驱动 `r8169_phylink_handler()` → `netif_carrier_on/off` | `r8169_main.c:4966` | TX 门禁在协议栈（carrier 关 → qdisc 不跑），不在 `start_xmit` 里等 |
| `e1000e_up() → e1000_configure() → e1000_configure_rx()` | `e1000e/netdev.c` | 对端（I219）链路建立后重编程 RX 的来源；本端看不到，只能等 |

**结论**：Linux 没有「等对端」的逻辑（靠上层重传吸收），其 1 s 轮询只提供
≈1 s 的偶然缓冲；本事件需要 ≈2.5 s。照抄「1 s」不够，必须把
「**链路连续稳定一段时间**」变成显式判据。

---

## 4. 修复设计（v1 剪枝：online 是唯一的链路判定点）

### 4.1 剪枝原则

> 跨驱动宣言：`Docs/Drivers/v1_link_binding_declaration.md`
> （r8169 与 e1000e 同口径：链路绑死在 online，运行期不管理链路）。

v1 类设计**故意不管理运行期链路**：

- `online()` 返回 `tx_ready` 即代表**物理链路已稳定**，这是一次性、唯一的判据；
- 数据面（`send_frame_async` / 作业）不再判链路、不等待、不引入新的拒绝分支；
- 完全体驱动必须有 link state machine（up/down 事件、carrier 语义、运行期
  重连、对端就绪探测），但一阶段不在上面花心智与 token——链路断就是
  online 的失败，重来即可。

### 4.2 稳定判据

```
link && aneg 连续保持 settle_ms（不翻转）→ 稳定
任一采样看到 down → 计时清零重来
总耗时超过 budget → online 失败（SRC_LOC）
```

- `kLinkSettleMs = 3000`：实机复跑测得 ≈2.5 s（本端 link-up → 对端 RX 就绪），
  3000 ms 覆盖该窗口；
- `kLinkStableBudgetMs = 10000`：窗口内反复翻链路时判失败，不带半稳链路
  进 `tx_ready`；
- 轮询 100 ms，与 `phy_wait_link` 同量级（不新增定时器/中断逻辑）；
- **不对外暴露**：不做 kshell 参数、不进 boot.cfg。settle 只为物理链路稳定
  负责，属于驱动内部常量。

### 4.3 落点

`phy_bringup()` 末尾、`phase_ = phy_ready` 之前调用
`phy_wait_link_stable(kLinkSettleMs, kLinkStableBudgetMs, ...)`。
失败 → `SRC_LOC()` → `online` 失败（现有错误路径，不新增 KURD 拓扑）。

### 4.4 诊断（仍属同一逻辑变更）

- ISR `LinkChg` 分支补 `link_up_events / link_down_events` 翻转计数
  （之前完全静默，本轮事故只能靠反推时间轴）；
- `r8169 status` 增加 `settle_ms` 与 `link_evt=up/down` 读数 —— 压测前后各
  打一次即可判定「跑的过程中链路有没有翻」。

### 4.5 影响面与不动项

- 每次 `online` 多等 ≤3 s（压测/冒烟可接受）；
- **不改** `send_frame_async` 契约、锁序、环语义、回收语义、`tx_wait_on`；
- 运行期链路翻转不阻塞发送（v1 明确不承诺），只留计数供事后判读。

---

## 5. 测试计划

1. 重跑 `r8169 tx batch`（9K + 1.5K）+ 收端 pcap：期望两档全收、序号零缺，
   发端日志出现 `phy: link stable after ~3000 ms`，且 `link_evt` 增量为 0。
2. 编译 + TCG 冒烟（`RESULT=KSHELL`）。
3. 回归：`r8169 tx` / `txpoll` / `txb` / `rx` 等单帧路径行为不变。

---

## 6. 决策记录（设计方 2026-12-02 拍板）

1. `online` **阻塞到稳定**（不做首帧才等）——v1 剪枝，链路稳定性唯一。
2. settle 默认 **3000 ms**，**不暴露**（无 kshell 参数、不进 boot.cfg）。
3. 失败沿用 **`SRC_LOC()`**，不新增 KURD event_code。
4. v1 不做运行期链路管理；完全体的 link state machine 留给后续阶段。

---

## 7. 实机验证（2026-12-02 傍晚）

- 修复后 `online`：`link up after 5325 ms` → `settling` → **`link dropped during
  settle (bmsr=0x7989 link=0)`** → 约 3.0 s 后重新 up → `link stable after 6934 ms`
  → `tx_ready`。即首次 link-up 后本端链路又掉了约 3 s，正是上一轮丢帧窗口。
- `r8169 tx batch` 两档 PASS（9K ratio 116 → **103**）；收端 pcap：
  9K **165965/165965**、1.5K **975292/975292**，序号零缺零重零乱。
- 原始证据在 `real_mechain_test` 仓（两仓分工 §7.8）。

**遗留观察**：`link_evt=0/0` 是因为 ISR 在 `isr_setup()` 才 arm，掉链发生在 arm
之前（online 的 PHY 段），计数器天然看不到；这符合 v1 剪枝语义，不是缺陷。
若将来要做运行期链路管理（v2），需要把 LinkChg 观察前移到 online 的 PHY 段。
