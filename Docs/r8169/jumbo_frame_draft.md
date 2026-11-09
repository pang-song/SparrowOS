# 9K 巨帧收发（W-J1）设计草案

> 最终版 — 2026-11-04
> 状态：**真机验证通过**（2026-11-04 22:48，`verdict PASS`，两轮；机器读数在
> `real_mechain_test/logs/20261104-2246_lpvice_jumbo.md`）。代码
> `r8169_jumbo.{h,cpp}` + 门禁 `init.leave_with_log.r8169_jumbo`。

---

## 1. 为什么要单独一格

第三跳（RX）的环与缓冲从一开始就按 **256 × 16383 B、`RxMaxSize = 16384`**
备的，理由是"9K 巨帧在这颗芯片上免费"：

- `rtl_jumbo_max()` 对 `VER_46`（8168h）走 `default:` → `JUMBO_9K`
  （= 9216 − 18 − 4 = **9194** MTU 上限）；
- `rtl_jumbo_config()` 对 `VER_46` 同样走 `default: break` —— **什么都不配**。

但"免费"只是静态推断，W-R1/W-R2 只跑过 60 / 1514 B。巨帧要真验，而且
TX 与 RX 是两条独立路径（TX 帧缓冲、TX 描述符长度、`MaxTxPacketSize`；
RX 缓冲、`RxMaxSize`、描述符 14 位长度字段），必须分开看。

## 2. 上限：9000 不是我们定的，是对端定的

| 端 | 芯片 | 上限来源 | 结论 |
|---|---|---|---|
| PSLaptop | I219（e1000e） | `max_hw_frame_size = 9022`（`ich8lan.c` 的 `pch_spt/cnp` 条目）⇒ `max_mtu = 9022 − 18 − 4 = 9000` | **9000** |
| LpVice | RTL8168H | `JUMBO_9K` = 9194 MTU | 9194 |

两端取小 ⇒ **MTU 9000**，线上 L2 长度 = 9000 + 14 = **9014 B**（不含 FCS，
FCS 由 MAC 补）。SUT 的 RTL8168 把 FCS 写进缓冲并计入描述符长度 ⇒ 应读
**9018**。想跑 9194 得换对端网卡，不是这边改代码能解决的。

另外两条 e1000e 的硬前提（Linux 源码，不是经验）：

1. `packet_snd` 以 `dev->mtu + hard_header_len` 为上限 ⇒ 对端 MTU 还是 1500
   时，9014 B 的 `sendto` 直接 `EMSGSIZE`。所以 `spdb_tx.py` 在发包前检查
   MTU，并在报错里给出 `ip link set ... mtu 9000`；
2. I219 的巨帧 workaround（`e1000_lv_jumbo_workaround_ich8lan`）要求
   **CRC stripping 打开**，`pch_spt` 默认打开；如果对端被关掉过
   （`FLAG2_CRC_STRIPPING`），MTU 9000 会直接被 `e1000_change_mtu` 拒绝 ——
   那时现象是"改不动 MTU"，不是"收不到巨帧"。

## 3. 实验形状（一次开机，先收后发）

```
locate → open_window → bus_master → PHY(固件+自协商) → link
  → rx.setup + start(base) → tx.setup + tx_start
  → 等 kPeerForwardSettleMs（1500 ms，W-W3 上界）
  → RX 窗口 3 s：收对端的 B / L / J 三类
  → RMON rx 基线对账
  → TX：1 帧 60 B（对照组）+ 3 帧 9014 B，每帧等 TxOK
  → RMON tx 基线对账（应 +4，tx_errors +0）
  → 收尾 / 资源归零检查 / verdict
```

RX 侧**不新开配置**：`base` 变体本来就该收下 9018 B。收不到说明"巨帧免费"
这条推断不成立，要回头改的是环/缓冲假设，而不是加一个过滤变体。

TX 侧复用 `send_frame`：帧缓冲已从 2048 抬到 16384（`88b52aa`），常规帧与
巨帧走同一条发送路径 —— 巨帧没有专用分支，也就没有第二个漂移点。

## 4. 判据

RX：

- `J` 类至少 1 帧，且 `len_min == len_max == 9018`（含 FCS 的硬判据）；
- `J` 的 `lenbad == 0`、错误位 `0`、窗口内 `gaps == 0`、`dups == 0`；
- 同时收到 `B`(64) 与 `L`(1518)：证明"只有巨帧进不来"这类结论有对照。

TX：

- 4 帧全部 `TxOK`（1×60 + 3×9014）；
- RMON `tx_packets` 增量 == 4、`tx_errors` 增量 == 0。

**对端是否真收到**由 `spdb_rx.py` 的日志人肉确认（内核看不见对端），与 W-W3
同一口径，不进 verdict。TX 的"RMON 记了 4 帧"只证明设备侧发了，不证明对端
收到了 9014 B —— 这条必须由对端日志闭环。

## 5. 对端准备（人做）

```sh
# ① 抬 MTU（必须；否则 9014B sendto 直接 EMSGSIZE）
sudo ip link set enp0s31f6 mtu 9000

# ② 发激励（B/L/J 三类轮流；J 不参与 --matrix，必须显式写）
sudo python3 tools/spdb_tx.py --iface enp0s31f6 --classes BLJ \
     --count 0 --interval-ms 200 --dst-mac 30:d0:42:34:de:a5 2>&1 \
     | tee -a /mnt/huge_data/sparrowOS_logs/LpVice_pkgs/rx_tx_jumbo.log

# ③ 另开一个标签页，确认收到 SUT 发的巨帧（0x88b5，payload "TJ9K?"）
sudo python3 tools/spdb_rx.py --iface enp0s31f6 2>&1 \
     | tee -a /mnt/huge_data/sparrowOS_logs/LpVice_pkgs/rx_jumbo_from_sut.log
```

## 6. 结题（2026-11-04 真机）

两轮都命中，第二轮（修掉首轮的收尾口径后）干净 PASS：

| 方向 | 读数 |
|---|---|
| RX | `J got=5 len=9018/9018 lenbad=0 err=0`；`B` 64、`L` 1518 同时收到 |
| RX 对账 | RMON `rx_packets` +31 == 描述符 31（先排空 settle backlog 后取基线） |
| TX | 4/4 帧（1×60 + 3×9014），RMON `tx_packets` +4、`tx_errors` 0 |
| 对端（人肉） | `spdb_rx.py` 收到 `src=30:d0:42:34:de:a5`：2×60 B + **6×9014 B**（两轮），payload `TJ9K0/1/2` |

**机制结论**：

1. **"9K 巨帧免费"由推断升级为事实**：整轮实验没有为巨帧写任何寄存器 ——
   `RxMaxSize` 仍是 16384、`MaxTxPacketSize` 仍是 `0x27`（`EarlySize`，
   与 60 B 帧时一致），`TxConfig`/`RxConfig` 未变。VER_46 的
   `rtl_jumbo_config()` default 分支"什么都不配"在真机上成立；
2. **长度口径在 9K 尺度同样成立**：线上 9014 → SUT 读 **9018**（+4 B FCS），
   与 W-R1 在 60/1514 上量到的一致，没有"大帧就不含 FCS"这种特例；
3. **TX 帧缓冲 16 KiB 够用且是唯一路径**：`send_frame` 对 60 B 与 9014 B
   走同一份代码、同一块缓冲，没有巨帧专用分支；
4. **对端 I219 能吃 9014 B**（MTU 9000、CRC stripping 默认开），所以
   `mac_set` 两端对巨帧没有"硬件不兼容"问题 —— 上限只是 MTU 数值。

## 7. 上游对照（2026-11-09）：巨帧路径本身不脏

M2c memdump 出现「9k data 帧 10.1% 丢/坏」后，用**上游 Linux r8169** 做控制
变量：同一根线、同一 MTU 9000、同一帧长（9002 / 9014 B）、同一速率
（53.8 MB/s = 现场区间）跑 ~23 GB，另加满速（95% 线速）档、强制 PHY 重协商
后立刻开跑档、以及接收端边收边 pwrite 到 ravenfs 档。合计 ~27 GB 上丢/坏
**0.002%**，反向（e1000e→r8169）零坏帧。机器读数与逐秒原始日志：
`real_mechain_test/logs/20261109-2145_lpvice_jumbo_upstream_baseline.md`
（`real_mechain_test` `ec9fc64`）。

对本文档的直接影响：

1. **「巨帧 + `MaxTxPacketSize=0x27`（early-TX 门限 4992 B）」不构成损坏源**：
   Linux 对 `is_8168evl_up`（含 VER_46）写的是同一个 `EarlySize`，同帧长照样
   干净。所以拿 E1（payload 8960→4000）去验门限，即使「变好」也不能归因于
   门限值 —— 只能指向 SUT 侧另有按帧长触发的路径（缓冲/描述符）。
2. **§8 的「巨帧 + FIFO 门限影响吞吐吗」有了下界**：不影响（97% 线速），
   但「影响正确性吗」仍未被证伪，那是 SUT 侧的开放项。
3. **对端侧排除**：I219 + e1000e（MTU 9000、CRC stripping）在含逐帧 pwrite
   到 ravenfs 的负载下零坏帧 ⇒「对端写盘憋坏 RX」这条不再成立。

## 8. 待定

- 9194（芯片上限）没测，受对端网卡限制；
- 巨帧 + VLAN / 校验和卸载未测。
