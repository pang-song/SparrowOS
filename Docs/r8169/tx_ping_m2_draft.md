# M2a —— TX 第一小步：ICMP echo + 回包进 IPv4 订阅者

> 状态：**draft**（2026-11-08 设计方口头定方向，实机未跑）
> 关联：`Docs/r8169/rx_delivery_draft.md` §0.3 / §2.1 / §2.5、
> `Docs/r8169/interrupt_test_draft.md` §6 / §13.5a、
> `Docs/LockDiscipline.md` §五（`tx.ring_lock`）。
> 实机报告与机器事实（IP/MAC/日志）只在 `real_mechain_test` 仓。

---

## 0. 这一步要证明什么

不是"能发一帧"，而是**同时证明两个方向**：

| 方向 | 路径 | 判据 |
|---|---|---|
| TX | 提交 → 门铃 → ISR 扫 `dirty..cur` → cookie.done | `tx.submitted == tx.completed == N`，`isr.tx > 0`，`tx_err == 0` |
| RX | 对端 echo reply → MSI-X → ISR 门铃 → worker → L2 → ipv4 订阅者 | `sub[0].matched` 增量 == N（或按对端实际回包数），四个 `lost/torn/bad/trunc` 全 0 |

节奏由 LpVice 侧命令控制（`count` + `interval_ms`）：一次提交一帧、
等 cookie 完成、再睡固定间隔。**不做自动编排**，起始时刻由人给。

## 1. 命令面

```
r8169 online 3:00.0                 # 完全体：online+board+worker+4sub+msix on+arm
r8169 tx ping <dmac> <sip> <dip> [count] [interval_ms] [payload_bytes]
r8169 tx stats
r8169 sub stats
r8169 offline
```

- `online` 默认吞掉 M1 的六条命令；`r8169 online <BDF> bare` 只做设备本身，
  用于排查顺序问题。
- `<dmac>` 是对端 MAC，`<sip>` 是本机要冒充的源 IP（**必须与对端同网段**），
  `<dip>` 是对端 IP。三者都是运行时参数，不写进代码。
- `payload_bytes` 默认 32；`interval_ms` 默认 0（背靠背），上限 60000；
  `count` 上限 1000。

`tx ping` 每帧打一行：

```
tx ping[i]: seq=i len=74 entry=<idx> submit_us=<u> wait_us=<u>
```

`tx stats` 给出：

```
tx: ready=1 cur=<seq> dirty=<seq> in_flight=0
tx: submitted=N completed=N full_waits=0 not_contig=0 bad_len=0 doorbells=N
tx: irq isr=M tx=M tx_err=0 rx=K stray=0
```

判据：

- `cur == dirty`（没有悬空描述符）且 `in_flight == 0`；
- `completed == submitted`；
- `not_contig == 0`（静态缓冲在直映射窗，理论上恒 0；非 0 说明提交方
  给了不连续/未映射的地址 —— 零拷贝拒绝 bounce，这是**正确**的失败）；
- `isr.tx > 0`（中断确实走完）：若为 0 而 `completed == submitted`，
  说明 ISR 是搭 RX 的车扫的（不致命，但要记录）；
- `tx_err == 0`。

## 2. 对端准备（PSLaptop，stock Linux）

TX 只是"发出去"，能不能收到回包还取决于对端怎么路由回来：

1. 对端要在同网段，且 `<sip>` 未被占用；
2. 对端的邻居表里要有 `<sip> → <LpVice MAC>` 的静态项。否则 Linux 会为
   `<sip>` 发 ARP，而 SparrowOS 这一跳**没有 ARP  responder**，回包就永远
   出不来。
   - MAC 由 `online` 的 ready 行打印（`mac=xx:...`）；
   - 静态项用 `ip neigh replace <sip> lladdr <mac> dev <if>`；
3. 抓包确认回包真的发出去了（对端 `tcpdump -ni <if> icmp`）。

## 3. 失败指纹

| 现象 | 先查 |
|---|---|
| `tx ping` 卡在 wait（无输出） | `isr.tx==0` → MSI-X 两级 mask / 向量；`tx_err` 非 0 → 链路/描述符 |
| `submit FAILED ... not_contig` | 提交方缓冲来源（静态 BSS 应在窗内） |
| `completed < submitted` 且 OWN 不清 | 引擎未武装：`CmdTxEnb` 是否在 PHY bring-up 之后（Q7） |
| TX 全对但 `sub[0].matched` 不涨 | 对端没有回包：静态邻居/路由；或回包 MAC 不是本机（`RxConfig.AcceptMyPhys`） |
| `stray > 0` | 中断位与 `IntrMask` 不匹配（TX/RX 共用一条向量） |

## 4. 本步**不做**的事

- 不做批量提交、不做 SG/TSO/校验和 offload（§0.1 裁定）；
- 不做 dma_map / IOMMU（零拷贝的前提是"缓冲本来就物理连续"）；
- 不做 ARP 解析/回应（对端用静态邻居表绕开）；
- 不做超时兜底：`tx_wait` 无超时，失败交给 CI/人工判读（与
  `block_if_equal` 同一口径）。
