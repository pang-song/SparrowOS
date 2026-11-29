# e1000e RX D0b（I219 · `SZ_16384` 真伪判定）— 实验设计 draft

> 状态：**草案（draft）**。2026-11-29 设计方要求「上实体机确认 I219 的
> `SZ_16384` 是否真工作」。本文只写**实验设计与判据**；机器事实（机型、
> 接口名、MAC、IP、卷 UUID、日志路径）只在 `real_mechain_test` 仓，
> 拓扑见该仓 `docs/00_strategy_draft.md`。
> 被测代码：`Docs/NIC_I219/e1000e_rx_stream_draft.md` §10 R0（轮询式 RX 环）。
> 关联：`e1000e_i219_jumbo_draft.md`（PCH 巨帧 TX workaround）、
> `e1000e_kernel_lifecycle_scope_draft.md`（phase / 静默序列）。

---

## 0. 要回答的唯一问题

**I219 上 `RCTL.BSEX=1 + SZ_16384` 能不能把 9014 B 的帧收进单个描述符？**

`SZ_16384` 是 Linux **从不实际走到**的编码（`e1000e_setup_rctl()` 里
`rx_buffer_len` 只到 4096，PCH 走 `4096 + EOP 链`）。它在我们这边的价值是
「一帧一描述符、ISR 不用追链」；如果这块硅片不认，R2 之后的所有设计
（槽环 stride、`non_eop` 的语义）都要按 4K+EOP 重排。

所以这一轮**不是**性能测试，也不测吞吐；它是一个**功能真伪判定**。

---

## 1. 判据（通过 / 失败）

| # | 观测 | 结论 |
|---|---|---|
| P1 | `buf=16384` 窗口：`frames > 0`、`non_eop = 0`、`len_saturated = 0`，取样里 `max(len) = 9014` | **通过**：16 K 单描述符成立 |
| F1 | `buf=16384` 窗口收到 9014 帧但 `non_eop > 0` 或 `len` 只到 4096 | 尺寸编码**没生效** → 路线变更（退 4K+EOP 链），设计方拍板 |
| F2 | 只有 60/1514 进得来，9014 完全没有（`max(len) ≈ 1514`） | PCH 巨帧 RX workaround 没生效 → 先落 R1 三笔 |
| F3 | 所有窗口 `frames=0` 且 `hw_delta.gprc=0` | 帧没到 MAC：激励/链路/MTU/PHY 过滤。**不能**据此判 `SZ_16384` |
| F4 | 所有窗口 `frames=0` 但 `hw_delta.gprc>0` | MAC 收到了、驱动没收：查环/状态位（`rdh/rdt/rdlen`） |

**只有 P1 算通过。** F1–F4 都是「结论未达成」，不写「已证伪」——除非能
在 F1 的形态上再排除激励因素。

> **`bad_frame` 不得参与本判定。** 如果激励链路对大帧本身就会产生 FCS
> 错误（2026-11-29 实测：对端 r8169 发 9014 B 时约 45% 帧带坏 CRC，
> 与 H4 记录的「r8169 大帧退化、整机复位可恢复」同型），
> 9014 窗口里 `bad_frame` 必然非 0。P1 只看**进来了的那些帧**的
> `length / EOP`：坏帧已经在 `rx_d0` 的 `status` 位里被标出，单独计入
> `bad_frame` 与 `hw_delta.crcerrs`，不能拿来否定 `SZ_16384`。
> 判据只问「9014 B 有没有落进单个 16 K 缓冲」，不问「线上有没有坏帧」。
>
> > ⚠ **2026-11-30 更正**：上面「45% 坏 CRC」是**本机 I219 收端**的 K1，
> > 不是 r8169 发送的问题，「与 H4 同型」的说法作废（H4 那条是 r8169 收）。
> > 判定结论不受影响：`bad_frame` 仍然不许参与 `SZ_16384` 判定。

---

## 2. 为什么必须做同流对照（这一节的实验设计是重点）

「9K 帧没收到」有两个互不相干的原因：

```
(a) 尺寸编码没生效     → 硬件按 2048/4096 切帧，帧其实进来了
(b) 巨帧 RX 路径没通   → 帧根本没进 MAC/FIFO（workaround、过滤、LPE）
```

单跑一档 `buf=16384` 时，两者的现象都是「没看到 9014 的单描述符」，
**不可区分**。因此本轮在**同一条流**上跑四档缓冲，用 `non_eop` 的**形状**
做对照：

| 窗口 | buf | 60 B | 1514 B | 9014 B | 预期 `non_eop` |
|---|---|---|---|---|---|
| 1 | 16384 | 1 描述符 | 1 | 1 | 0 |
| 2 | 4096 | 1 | 1 | 3（4096/4096/822） | ≈ 2 × #9014 |
| 3 | 16384 | 1 | 1 | 1 | 0 |
| 4 | 1024 | 1 | 2（1024/490） | 9 | 大幅高于窗口 2 |

窗口 1/3 与窗口 2 是**对照**：同样的流、同样的工作区，只有缓冲尺寸不同。
`16384` 出 0、`4096` 出大量，才说明「尺寸位被硬件认下」；如果两档都出 0，
说明 9014 帧压根没进来（(b)），这一轮没有判到 `SZ_16384`。

窗口 4（1024）是**追加旁证**：它连 1514 都切，把「`non_eop` 计数链路本身
是通的」这件事钉死——否则窗口 2 的「0」也可能是计数器坏了。

窗口 1 与 3 重复同一个尺寸，是为了排除「偶然一窗干净」；中间夹 4096 让
链路状态在两次 16384 之间保持一致。

---

## 3. SUT 侧：脚本与命令

**脚本**：`scripts/kshell/e1000e_rx_d0.txt`（随 initramfs 打包到
`/scripts/e1000e_rx_d0.txt`）。

**为什么是这条脚本，而不是 `e1000e.txt` / `e1000e_stress_9k.txt`**：

| 脚本 | 侧重 | 能不能答 D0b |
|---|---|---|
| `e1000e.txt` | TX 闭环 + PHY 取证，**没有 RX 窗口** | ❌ |
| `e1000e_stress_9k.txt` | TX 9K 长时间压测（1.2 GB），**没有 RX** | ❌ |
| `e1000e_rx_d0.txt` | RX 四窗对照，只有 `rx` 与 `status` | ✅ |

三者互不替代：本轮把 `kshell.script.path` 指到 `e1000e_rx_d0.txt`，
跑完回归时改回 `e1000e.txt`（boot.cfg 里已有这句提示）。

**脚本语义**（每条命令都是既有命令，不新增命令面）：

```
e1000e online                    # probe → tx_ready（RX 环要 tx_ready 才能建）
e1000e rx 4000 16384             # 4 s 窗口，16 K 单描述符
e1000e status                    # 收割作业日志（rx_d0 / rx: done / hw_delta / 取样）
e1000e rx 4000 4096              # 对照
e1000e rx 4000 16384             # 重复
e1000e rx 4000 1024              # 旁证
e1000e offline                   # 停 EN → 零环回读 → 释放
```

`e1000e rx <ms> [buf]` 的行为（R0 已落地）：

- 建 256 × `buf` 缓冲 + 256 × 16 B 扩展描述符环，`RCTL` 读-改-写、
  `RFCTL.EXTEN=1`、`RDTR/RADV=0`、`RXCSUM=0`，最后单独置 `EN` 并回读自证；
- 窗口内**紧轮询**（不睡：心跳 20 ms 粒度会漏掉整段证据），空转 `pause`，
  每 4096 次空轮让一次 CPU；
- 收满一窗后 `rx_teardown`：停 EN → 10 ms 等在飞 DMA → 快照硬件计数 →
  零环回读 → 释放；
- 每窗输出固定四类行：`rx_d0`（RCTL/RDLEN/PBA 回读）、`rx: done`
  （frames/bytes/min/max/non_eop/…）、`rx: hw_delta`（GPRC/MPC/RNBC/CRCERRS）、
  `rx_sample[0..7]`（length/status/前 16 B）。

---

## 4. 激励侧：对端怎么发

用 `real_mechain_test/tools/spdb_tx.py`（现成工具，AF_PACKET，需 root）：

```
sudo ip link set <iface> mtu 9000          # 9014 B 帧要求对端 MTU 也是 9000
sudo python3 tools/spdb_tx.py --iface <iface> --classes B,L,J \
     --count 0 --interval-ms 20
```

- `B`=60 B、`L`=1514 B、`J`=9014 B，全部 **广播**，EtherType `0x88B5`；
- `--count 0` = 无限循环，Ctrl-C 结束；`--interval-ms 20` 每 20 ms 一帧，
  三类别轮流（总 50 fps，9014 B 约 150 KB/s）——**刻意远低于线速**：
  这一轮只判「收得进不进」，不压环，避免 `RNBC/MPC` 把结论搅浑；
- **为什么只用广播**：单播会撞上 PCH 的 PHY 侧地址过滤（RAR→PHY，属 R1
  的第三笔）。用广播可以先把「巨帧能不能进 MAC」与「PHY 过滤配没配对」
  解耦；单播留给 R1 之后的用例；
- **必须先起发包、再启动 SUT**：SUT 从开机到进入第一个观测窗口要十几秒，
  而窗口只有 4 s。发包端一直循环，SUT 落地即被覆盖。

时序覆盖（示意）：

```
t=0   对端开始循环发
t≈10s SUT 进入 kshell → online（含 ~1.4 s 链路等待）→ 窗口1..4（16 s）
t≈30s SUT 脚本结束 → log flush → RESET
t>30s 对端仍在发（人工 Ctrl-C 收尾）
```

覆盖余量靠「对端一直发」而不是靠两边对表：没有共同时间基准时，让激励
窗口远大于观测窗口是唯一稳的做法（与 W-W3 的口径一致）。

---

## 5. 前置条件与责任划分

| # | 前置 | 谁做 | 判据 |
|---|---|---|---|
| 1 | R0 已落地（`e1000e rx <ms> [buf]`） | 已完成 | TCG 上三种编码回读正确 |
| 2 | **R1**：PCH 巨帧 RX 三笔（`SECRC` 已在 `rx_setup` 里；缺 `FFLT_DBG`、RAR→PHY） | AI 出草案，设计方拍板 | 未落地时，F2 是预期形态 |
| 3 | 对端 iface MTU 9000 | 设计方（root） | `ip link` 读回 9000 |
| 4 | 镜像构建 + 写 ESP | 设计方（root） | `build_image.sh --boot-cfg var/PSLaptop_boot.cfg --initramfs-config var/PSLaptop_imgcfg.json` |
| 5 | 激励起在 SUT 启动之前 | 设计方 | 对端 `tx_packets` 在涨 |
| 6 | **激励侧 9 K 发送质量自证** | 设计方 | 先量「对端发的 9014 帧有多少带 CRC 错」；若显著非 0，先按 H4 的做法整机复位对端再跑，否则报告中要写明坏帧比例 |

> 第 2 项：`SECRC` 已经在 `rx_setup()` 里置了（属于三笔之一），但
> `FFLT_DBG` 与 RAR→PHY 还没做。**广播 + 60/1514 的窗口不受影响**，
> 所以本轮即使不落 R1 也能拿到「RX 环在 I219 上能工作」的证据；
> **9014 的判定依赖 R1**。

---

## 6. 判读流程（拿到日志后按这个顺序看）

1. `rx_d0: rctl=... bsex=1 bsize=16384` —— 配置是否真的站住（回读，不是意图）；
2. 每个窗口的 `rx: done ... frames=N non_eop=M min=.. max=..`；
3. `hw_delta.gprc` —— MAC 到底收了多少（区分 F3/F4）；
4. `rx_sample[i]` 的 `len` 与 `hdr[12..13]`（`0x88 B5`）——确认是激励的帧；
5. 对照表（§2）判 P1 / F1 / F2。

一次完整的通过应当长这样（示意，数值随激励而异）：

```
rx_d0: rctl_before=0x... rctl=0x06018022 bsex=1 bsize=16384 secrc=1 en=1 ...
rx: done buf=16384 frames=612 bytes=... min=60 max=9014 ... non_eop=0 len_saturated=0
rx: done buf=4096  frames=...  ...                        non_eop>0
rx: done buf=16384 frames=...  ...                        non_eop=0
rx: done buf=1024  frames=...  ...                        non_eop>>窗2
```

---

## 7. 记录去向

- 机制/契约/判据：本文（kernel 仓）；
- 机器事实、原始日志（`kglog` / kshell 落盘）、对端 `tx_packets` 计数、
  pcap：`real_mechain_test` 仓的实验报告 + `logs/raw/<时间戳>_*`；
- 两端引用用「路径 + commit 短哈希」，不复述。

---

## 8. 未决

1. **R1 是否本轮就落**：不落，本轮只能判「60/1514 的 RX 通路 + 尺寸编码
   回读」；9014 的 P1/F1/F2 全部无法判定。
2. **单播是否要单独补一窗**：需要 R1 的 RAR→PHY 之后才有意义。
3. **窗口长度 4 s 是否合适**：取决于实机开机到 online 的抖动；若日志显示
   窗口开始时对端早已在发（`frames` 每窗都接近满），可缩到 2 s。
