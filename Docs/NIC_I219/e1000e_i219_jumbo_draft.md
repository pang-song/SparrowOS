# I219 9K 巨帧（MTU 9000）— draft

> 状态：**草案（draft）**。发送侧已于 2026-11-26 上机验证（见 §3.4）；
> 运行时 MTU 配置（1500 ↔ 9000 切换）尚未实现，目前是编译期默认值。
> 参考源码：`/mnt/huge_data/custom-kernel/linux-vfio/src/linux-7.3.5/drivers/net/ethernet/intel/e1000e/`
> （下文 `ich8lan.c:NNN` / `netdev.c:NNN` 均指该目录）。
> 机器事实、原始寄存器采样、抓包与日志路径只落在 `real_mechain_test` 仓；
> 本文只写机制、配置项与判据。

---

## 0. 目标与边界

- 需求：**e1000e 默认 MTU = 9000**，能发 9K 巨帧。
- 当前驱动是 **TX-only**（没有 RX 环、没有 RCTL 配置）。因此本次只处理
  **发送**链路；Linux 巨帧 workaround 里只影响收包的部分不做。
- 硬件上界来自 Linux `e1000_pch_mtp_info.max_hw_frame_size = 9022`
  （`ich8lan.c:6204`）：
  - `MTU 9000 + VLAN_ETH_HLEN 18 + FCS 4 = 9022`
  - 所以 MTU 最大正好 9000；线上 L2 长度（含 14 B 头、不含 FCS）= **9014**。
- 82574（QEMU/CI 路径）也支持巨帧，但没有 PCH 那套 workaround，`jumbo` op
  填 `nullptr`。

---

## 1. 软件侧改动（已落地）

| 位置 | 改动 | 原因 |
|---|---|---|
| `device_v1.hpp` | `mtu_bytes = 9000`，`max_frame_bytes = 9014` | 驱动准入判据的最终上界 |
| `e1000e_kshell_commands.cpp` | `kMaxFrameLen = 9014`；`tx/txhold/burst` 参数上界改为它 | 命令面与驱动面同口径 |
| 同上 | `kFrameBufferBytes 4096 → 16384` | tx / txhold / hello 共用缓冲装得下 9014 B |
| 同上 | `kBurstMaxLen = 9014`，burst DMA 区 = 256 × 9014 ≈ 2.2 MiB | 每帧独立物理地址，保留 seq 归因能力 |
| `scripts/kshell/e1000e.txt` | 新增 `e1000e burst 9014 200` | 上机巨帧用例 |

`n = 200` 是有意的：对端 r8169 的 RX 环最大 256，1G 突发下留一点余量，
避免把对端接收侧的溢出误判成我方丢帧（H3.1 已经踩过一次）。

---

## 2. 硬件侧：为什么 PCH 需要巨帧 workaround

Linux 在 `e1000e_reset()` 的 `e1000_setup_rctl()` 里，链路建立之后调用：

```c
if (hw->mac.type >= e1000_pch2lan) {
    if (netdev->mtu > ETH_DATA_LEN)
        e1000_lv_jumbo_workaround_ich8lan(hw, true);
    else
        e1000_lv_jumbo_workaround_ich8lan(hw, false);
}
```

函数本身（`ich8lan.c:2705`）同时包含 RX 与 TX 两类动作。对 **TX** 关键的是
PHY/KMRN 这几笔：

| 步骤 | 寄存器 | 值（enable=true） | 作用 |
|---|---|---|---|
| ① | PHY 769.20 | 置 BIT(14) | 写入期间临时关 PHY Rx 路径 |
| ② | KMRN CTRL（MAC 0x34，offset 0x1） | 置 BIT(0) | Kumeran 控制 |
| ③ | KMRN HD_CTRL（offset 0x10） | bits 11:8 = 0xB | Kumeran 半双工控制 |
| ④ | PHY 769.23 | bits 11:5 = 0x37 | KMRN 配置 |
| ⑤ | PHY 769.16 | 清 BIT(13) | KMRN 模式 |
| ⑥ | **PHY 776.20** | bits 11:2 = **0x1F** | **Tx FIFO 读写指针间隙** |
| ⑦ | PHY 776.23 | `0xF100` | PHY 侧巨帧配置 |
| ⑧ | HV_PM_CTRL（770.17） | 置 BIT(10) | 电源管理相关 |
| ⑨ | PHY 769.20 | 恢复原值 | 重新打开 PHY Rx 路径 |

第 ⑥ 步是硬需求：Linux commit `493004d`（"e1000e: Fix CRC errors with jumbo
traffic"）把该字段从 `0x1A` 提到 `0x1F`，原因就是巨帧下 **Tx FIFO 读写指针
间隙不足会发 CRC 错的帧**。这一步不做，9K 帧能不能发出去不确定，但 CRC
错误风险是明确的。

`pch_link_up` 现有的 1000M 分支只保证 gap `>= 0x18`（`kPtrGapMin`），对
巨帧不够；H4 在 link 稳定后把 gap 覆盖成 `0x1F`。

### 2.1 不做的部分（RX-only）

Linux 同一函数里还有：

- RAR/SHRAR → PHY（`e1000_copy_rx_addrs_to_phy_ich8lan`，走 BM_WUC page 800）；
- `FFLT_DBG` 巨帧位；
- `RCTL.SECRC`。

这些只影响收包。本驱动没有 RX 环，跳过；将来做 RX 时**必须一起补**，否则
9K 收包会受 PHY 过滤/CRC stripping 影响。

### 2.2 未改动：PBA

- 实机快照 `PBA = 0x0012000e` → Tx 空间 18 KB、Rx 空间 14 KB。
- Linux 对巨帧的 TX 要求：Tx FIFO 至少容纳两个完整包
  `(9022 + 16 - 4) × 2 = 18068 B`，按 1 KB 向上取整 = **18 KB**。
- 当前 18 KB 正好满足，且 9K 单帧（9014 B）远小于「Tx 空间 − 96 B」。
- 因此 **不改 PBA**。若实机出现「巨帧发不出/发一半卡住」，再按 Linux
  `e1000e_reset` 的 pch 分支检查 PBA。

### 2.3 实现落点

- `family_ops` 新增 `jumbo` 回调（`phy_access.hpp`）；
- PCH 实现 `pch_jumbo_tx_config()`（`family_pch.cpp`）：整段持 SWFLAG，
  逐步读-改-写，失败只告警；
- `phy_bringup()` 在 `copper_setup()` 之后、`observe_link()` 之前调用
  （与 Linux `setup_link → setup_rctl → check_link` 的顺序一致；该
  workaround 会短暂关/开 PHY Rx 路径，放在链路稳定之前可让随后的
  `link_up` 兜住任何掉链）；
- 82574 的 `jumbo` 为 `nullptr`。

---

## 3. 上机步骤（H4）

### 3.1 对端（LpVice / r8169）

```sh
sudo ip link set enp3s0 mtu 9000
ip link show enp3s0 | head -1          # 确认 mtu 9000
```

注意：两端 MTU 任一为 1500 时，对端 AF_PACKET 收 9K 帧会直接 `EMSGSIZE`；
`spdb-rx.service` 的 tcpdump 不受 MTU 限制，但驱动必须能收。

### 3.2 SUT（SparrowOS / I219）

跑 `scripts/kshell/e1000e.txt`，关注：

- `[e1000e] phy: jumbo begin` / `jumbo ok`（或 `jumbo workaround warn`）；
- `e1000e burst 9014 200` 的 `frames=200/200`、`bad_status=0`、`stuck=0`；
- `e1000e status` 里 `rejected_bad_len=0`。

### 3.3 对端核对

```sh
python3 tools/spdb_burst_check.py <pcap> --len 9014
```

判绿：`frames=200`、`seq 1..200`、缺/重/乱全 0。

同时对比每次 burst 前后 `ethtool -S` 的 `rx_missed` / `rx_errors` 增量，
把「对端 RX 环溢出」与「线上坏帧」分开。

### 3.4 上机结论（2026-11-26，发送侧）

- `phy: jumbo ok`，三个只读回读点与 Linux 写法一致：
  `776.20 = 0xc07d`（bits11:2 = `0x1f`）、`769.16 = 0x0180`（bit13 = 0）、
  `770.17 = 0x9684`（bit10 = 1）。
- 热身 `burst 9014 200`：`frames=200/200`、`blocks=1`，对端 `seq 1..200` 全到。
- 持续压测 33 × `burst 9014 4096`（135,368 帧 ≈ 1.22 GB）：本侧
  `frames=135368/135368`、`batches=562/562`、`bad_status=0`、`stuck=0`、
  `rejected_bad_len=0`、`free_slots` 回到 255；对端按 `--len 9014` 逐批核对，
  收 134,839 帧（99.61%），**无重复、无乱序**，缺失集中在批首（另有批中
  一段 315 帧连续空洞），未归因到发送侧。
- 结论：**巨帧发送通路成立**；PCH workaround 的三个回读点与 Linux 一致。
  机器事实、原始 pcap 与逐批归因在 `real_mechain_test`
  仓 `logs/20261126-2317_pslaptop_h4_stress9k.md`。

---

## 4. 已知风险 / 待验证

1. ~~**KMRN 在 I219 上是否真的可写**~~ → ✅ 2026-11-26 已证：`jumbo ok`，
   且 `769.16` 回读 bit13 = 0。
2. ~~**PHY 页面缓存**~~ → ✅ 2026-11-26 已证：`phyrd 776 20` 回读 `0xc07d`
   （bits11:2 = `0x1f`），页切换没有把写入吞掉。
3. **对端 r8169 的 9K 接收能力**：已证能收（134,839/135,368）；但「529 帧
   缺失是否全落在 `rx_missed_errors`」尚未取跑前基线，需重跑补齐。
4. **CRC 错误判据**：本轮对端 `rx_crc_errors` 全程 0，未随巨帧上升，
   所以 ⑥ 步确实生效；该判据保留，作为下次回归的第一眼。
5. **`sw_lcd_config` 仍未实现**（H2e-2）：与巨帧无直接关系，但若 PHY
   模拟参数不稳，可能表现为高速率下的偶发错误；不混进 H4。

---

## 5. 回滚

`mtu_bytes` 改回 1500、`kMaxFrameLen` 改回 1514、两处缓冲尺寸回退即可；
`jumbo` op 留在 profile 里也不会在 MTU=1500 时调用。
