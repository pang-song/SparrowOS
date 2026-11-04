# r8169 第三跳 RX 设计草案（W-R1 轮询收包闭环 + W-R2 前置位消融）

> 状态：**draft**（未编译、未上机；设计方审定前不动代码）
> 日期：2026-11-04
> 关联：`behavior_blanks_draft.md` §2.8（W-R1 / W-R2）、`open_mechanisms_draft.md` Q3 3.7/3.9
> 源码依据：`/mnt/huge_data/custom-kernel/linux-vfio/src/linux-7.2.10/drivers/net/ethernet/realtek/r8169_main.c`
> （下文 `:NNN` 均指这份；换内核版本要重新对行号）
> 对端工具：`real_mechain_test/tools/spdb_tx.py`（本草案 §8 的执行体）

---

## 0. 一句话

纯轮询把"能收 + 判据靠谱"证明掉（W-R1），再用**一次开机一个变量**的消融
产出"哪个位决定哪类帧能收"的表（W-R2）。不碰中断。

## 1. 边界

| 做 | 不做 |
|---|---|
| RX 环 / `RxDescAddr` / `RxMaxSize` / `RxConfig` / `MAR0` / `MISC.rxdvgate` | 中断 / NAPI / 多队列 |
| 描述符 OWN 的回收语义、帧长是否含 FCS | jumbo、VLAN、csum offload |
| 广播 / 组播 / 单播 / 异 EtherType 四类帧的放行边界 | 驱动生命周期（`open/close`）—— 那是第四跳 |

## 2. 环与缓冲

沿用 Linux 的描述符形状，**只改尺寸**：

```
struct rx_desc {          // 16B「正常」描述符（不是 jumbo 描述符）
    uint32_t opts1;       // :583-586  DescOwn=bit31, RingEnd=bit30,
                          //           FirstFrag=bit29, LastFrag=bit28, 长度=bit13:0
    uint32_t opts2;       // VLAN tag / 标记位；归还时清 0
    uint64_t addr;        // 缓冲物理地址（64 位）
};
```

- **环**：`NUM_RX_DESC = 256` 个描述符（:75），环 4 KB，**4 KB 对齐**
  （Linux 靠 `dma_alloc_coherent` 拿页对齐；我们的 `dma_buffer` 本就是 4096 对齐）。
- **缓冲**：每个 `R8169_RX_BUF_SIZE = SZ_16K - 1 = 16383 B`（:73），
  共 256 × 16 KiB ≈ **4 MiB** DMA（每个缓冲是一个 order-2 页）。
- **`RxMaxSize` = `R8169_RX_BUF_SIZE + 1` = 16384**（:2802，注释原话
  *Low hurts. Let's disable the filtering.*）—— 与 Linux 完全一致。
- 环里**最后一个**描述符 `opts1 |= RingEnd`（:4217）。

> **2026-11-04 设计方裁定：环与缓冲照 Linux 全量，不缩。**
> 理由不是"大方"，是 **9K 巨帧在这颗芯片上免费**：
> `rtl_jumbo_max()` 对 `VER_46`（8168h）走 `default:` 分支返回
> `JUMBO_9K = 9216 − 18 − 4 = 9194`（MTU 上限），而 `rtl_jumbo_config()`
> 对 `VER_46` 同样是 `default: break` —— **不需要任何额外寄存器**。
> 也就是说：只要缓冲是 16 KiB、`RxMaxSize` 是 16384，改个 MTU 就能收 9K。
> 我先前提的 64 × 2048 是错的：它把 MTU 天花板钉死在 1500，将来验证巨帧时
> 要推倒重来（环尺寸、`RxMaxSize`、描述符长度字段全得改一遍）。
>
> 代价与风险（要写进代码，别只在文档里）：
> - init 侧要 **256 次 16 KiB 的 `dma_alloc`**（≈4 MiB 连续物理内存）。
>   分配失败必须**整体回滚 + 一行 error 日志**（照现有 `tx_setup` 的模式），
>   不许留半套环；
> - 环基址对齐 4096、缓冲地址 16 KiB 对齐（`dma_alloc` 的 align 参数给 16384）；
> - 这两条一旦在真机上失败，**先说"分配失败"再说"硬件不行"**。
>
> `maxsize96` 变异保留，但它现在只是纯消融（不再兼任"省内存"的妥协）。

## 3. 收一帧的语义（照抄 Linux 的不变量）

### 3.1 MAC 侧写回

MAC 拿到缓冲 → 写帧内容 → 把 `opts1` 改成 `长度 | (错误位) | ...`，**清掉 OWN**。
所以 RX 的"完成判据"与 TX 相反：

- TX：我们置 OWN=1，MAC 清 0 表示发完；
- RX：我们置 OWN=1（表示"这个描述符给你了"），MAC 清 0 表示**已经写回**。

### 3.2 我们归还（`rtl8169_mark_to_asic`，:4153-4161）

```
desc->opts2 = 0;
dma_wmb();                     // 先让 opts2/addr 可见
opts1 = DescOwn | (eor) | 缓冲长度;   // 最后才把 OWN 交回去
```

顺序不能反：OWN 就是"MAC 可以覆盖这块内存了"的旗子，先立旗再写内容 = 让 MAC
写一半。**缓冲长度写的是缓冲区大小**（Linux 写 `R8169_RX_BUF_SIZE`），不是帧长。

### 3.3 判据（三级，缺一不可）

1. **主判据**：`opts1 & DescOwn == 0` ⇒ 这个描述符有内容。
2. **长度**：`opts1 & 0x3FFF` 是**含 4 B FCS** 的线上长度
   ⇒ 我们发 60 B ⇒ **期望读到 64**。这是本实验里**可以当场证伪**的一条：
   读到 60 就是"不含 FCS"，读到别的数就说明长度语义不是我们想的那样。
   **设计方 2026-11-04 定：这条进 W-R1 的硬判据**（`verdict FAIL` 的一个条件），
   不是"参考值"。源码依据见 §3.4。
3. **错误位**：`RxRES(1<<21)` 是错误汇总，展开是
   `RxRWT(1<<22)` / `RxRUNT(1<<20)`（runt，<64B）/ `RxCRC(1<<19)`（:470-476）。
   只要 `RxRES=1`，先看是哪一位，**不要归因成"丢包"**。

交叉判据：`IntrStatus.RxOK(0x0001)`（:466，W1C）。
与 TX 的口径差异要记清：TX 主用 `IntrStatus.TxOK`（MMIO 永远一致），RX 主用
描述符 OWN —— 因为 `RxOK` 是**汇总位**，一次可能覆盖多帧，单靠它数不出帧数；
但它能证明"MAC 侧真的发生过一次接收事件"，两边一起看才能排除
"DMA 写回没落地"（OWN 清了但内容是旧的）。

### 3.4 FCS 的双向事实（2026-11-04 源码核对，`r8169_main.c`）

**TX：驱动不碰 FCS，MAC 走线时自己算自己加。**
描述符里的长度字段就是 `skb->len`，即**不含 FCS** 的 L2 帧长
（`opts1 = opts[0] | len;`，:4349；`len` 来自 `skb_headlen(skb)`）。
四字节 FCS 由 MAC 在发送时追加，不属于我们写进描述符的内容。
⇒ **我们的 TX 路径不用改**：写 60 就发 60，线上 64（含 FCS），
对端 `AF_PACKET`/tcpdump 看到的仍是 60（内核侧已剥）。

顺带一个和我们自己驱动有关的点：**r8169 驱动不负责补短帧的 pad**。
`rtl_quirk_packet_padto()` 只对 `VER_34` 和 `VER_61+`（8125 家族）返回
`ETH_ZLEN`（:4443-4449），`VER_46`（8168h）**不在内**；短帧配 csum 还是个
硬件 bug（:4677-4678 专门关掉 csum）。所以"补到 60 B"是我们自己的责任 ——
`tx_hello` / W-W3 已经在做，别指望芯片代劳。

**RX：芯片把 FCS 也算进长度，并且把 4 个字节真的写进了内存。**
`:4810-4812` 是本条的全部依据：

```
pkt_size = status & GENMASK(13, 0);              // 描述符长度 = 含 FCS
if (likely(!(dev->features & NETIF_F_RXFCS)))
        pkt_size -= ETH_FCS_LEN;                 // 默认减掉 4
```

三点推论，都要写进代码注释：

- **长度语义**：默认（RXFCS 关）= 含 FCS ⇒ 60 B 帧读到 **64**。
- **缓冲布局**：FCS 的 4 个字节**在 DMA 缓冲的尾部**，不是被硬件扔掉
  （`:4830-4832` 只拷 `pkt_size` 字节；RXFCS 打开时这 4 字节会被当成数据留下）。
  所以解析 payload 必须停到 `len - 4`，否则把 CRC 当帧内容。
- **RXFCS 默认是关的**，而且是"软开关"不是芯片配置：
  它只进 `hw_features`（:5767），而 `dev->features |= dev->hw_features`
  （:5766）发生在这行**之前** ⇒ 即便 VER_46 走的是"特性全开"分支，
  RXFCS 也没被带进默认特性。`rtl8169_set_features()` 里也确实没有 FCS 相关
  的寄存器动作（只动 `CPlusCmd` 的 csum/vlan 位）——
  说明芯片**总是**交付 FCS，剥不剥纯粹是驱动算长度时减不减 4。

这条直接决定 W-R1 的判据：读到 64 就证明"我们和 Linux 对长度语义的理解一致"；
读到 60 就说明这颗芯片（或这份固件）不按 Linux 的假设走，**那是新信息**，
不是我们算错 —— 也正因为如此，它是一个值钱的判据。

**对照组：Intel e1000e 是反过来的（硬件剥 FCS）。**
e1000e 的 `CrcStripping` 模块参数默认 enabled（`e1000e/param.c:463-481`）
⇒ `FLAG2_CRC_STRIPPING` ⇒ `RCTL.SECRC`（`e1000e/netdev.c:3077-3078`，
寄存器名就叫 *Strip Ethernet CRC*）⇒ **FCS 在 DMA 之前就被硬件丢掉**，
描述符长度与 `skb->len` 都不含它；驱动里那两处 `l1 -= 4` 只在 SECRC 被关掉时
才走（`e1000e/netdev.c:1424-1427`、`1453-1456`）。

所以链路两端的长度语义可以**完全相反**：一端"芯片含、驱动减"，另一端
"芯片就剥掉了"。判读时"两端差 4"是**端属性**，不是帧被改、也不是谁算错 ——
先把这条摆出来，能省掉一整类假警报。

## 4. 寄存器编程顺序（照 `rtl_hw_start`，:4113-4128）

```
rtl_unlock_config_regs            // Cfg9346 = 0xc0
rtl_set_rx_max_size               // RxMaxSize = 2048（Linux: 16384，:2802）
rtl_set_rx_tx_desc_registers      // RxDescAddr **先 high 后 low**（:2290 注释同一段 magic）
rtl_lock_config_regs              // Cfg9346 = 0x00
pci_commit                        // 读一个寄存器把 MMIO 推下去
ChipCmd = CmdTxEnb | CmdRxEnb     // :4113 —— **先使能**
rtl_init_rxcfg                    // :4114 —— **后配 RxConfig**
rtl_set_rx_config_features
rtl_set_rx_mode                   // MAR0 + accept 字段
IntrMask = 0                      // 轮询模型，沿用 tx_start 的做法
```

两条要点：

- **RX 的顺序与 TX 相反**：TX 是"先配置后使能"，RX 是"先使能后配置"。照抄，
  别按"讲道理"重排 —— Q7 的教训就是顺序是有事实依据的。
- Q7 那条"使能必须晚于 PHY bring-up"在 RX 侧同样成立：整个顺序都在
  `phy_fw → 自协商 → link up` 之后。

`rtl_init_rxcfg` 的取值按 MAC 版本分支（:2593-2621）。RTL8168h/8111h =
`VER_46`，落在 `VER_40..VER_52` 分支：

```
RxConfig = RX128_INT_EN | RX_MULTI_EN | RX_DMA_BURST | RX_EARLY_OFF
         = (1<<15) | (1<<14) | (7<<8) | (1<<11)
```

`rx_mode`（accept 字段）默认 `AcceptBroadcast | AcceptMyPhys | AcceptMulticast`
（:2837），`MAR0/MAR0+4 = 0xffffffff`（组播 hash 全通，:2838），
PROMISC 才加 `AcceptAllPhys`（:2843-2844）。注意它是
`(tmp & ~RX_CONFIG_ACCEPT_OK_MASK) | rx_mode`（:2872）——**只改低 4 位**，
别把 burst/fifo 那些位一起覆盖。

## 5. `rxdvgate`（台账 Q3 3.7）

```
MISC(0xf0) &= ~RXDV_GATED_EN        // RXDV_GATED_EN = 1<<19，:425
```

两点必须写进代码注释：

- Linux 在 `rtl_hw_start_8168h_1` 里清它（:3580），而且 `rtl_wol_enable_rx`
  对 `>= VER_40` **又清一次**（:2770-2773）—— 说明这个位会在掉电/复位之后
  **被重新置上**。所以它属于"每次 bring-up 都要做的事"，不是一次性开关。
- 只对 `MISC` 做 read-modify-write，**不要整字写**（同地址还有别的位）。

预期（待实验证伪）：不清它 → 收不到，或者收一部分就停。
这是 W-R2 的第一格，也是"照抄 Linux 全量"与"最小可用"之间的第一道分水岭。

## 6. 软件游标同步（W-W3 的教训搬到 RX）

写 `RxDescAddr` ⇒ **怀疑** MAC 的取描述符指针复位到环首 ⇒ 软件 `rx_cur_` 必须归零。

- TX 侧这条已经由 `accf8c8` 真机踩实（TSAD 写完不归零 ⇒ `TxDescUnavail`）；
- **RX 侧仍是假设**：要在 W-R1 的第二次使能上单独验 —— 若不归零也能继续收，
  说明 MAC 的 RX 读指针行为与 TX 不同，那本身就是一条结论，写进台账。
- RX 侧"游标错位"的预期指纹：全档收不到，`ChipCmd.RxBufEmpty(bit0)=1`
  或 `IntrStatus.RxOK` 不涨 —— 与 `rxdvgate` 的指纹**可能不可区分**，所以
  W-R2 的 `base` 变体必须先把手动归零做对，否则归因会串。

## 7. 实验矩阵

### W-R1（一轮开机，单配置）

配置 = 上面 §2/§4/§5/§6 的"Linux 全量"（变体名 `base`）。记录：

1. 每类的收帧数 / 首个与最后序号 / 跳号 / 重号 / 长度 min-max / 长度符合预期
   的帧数 / 错误位或集 / 首帧时刻（**热路径不打印**，见 §9）；
2. 8 条 sample：`cls / seq / t_send_ns / t_recv_us / pass / n_in_pass`；
3. RMON 增量（`rx_packets / rx_errors / rx_missed / align_errors`）与
   `RxConfig` / `RxMaxSize` / `MISC` / `ChipCmd` 的读回（`rx: start ...` 那行）；
4. 帧长是否含 FCS（§3.3）。

判据（**只对 `base` 成立**；其它变体打"判据不适用，只出数据"）：
`B`/`U`/`X`/`L` 四类都收到 + FCS 硬判据（60 B 类读到 64、`L` 读到 1518）
+ 正常帧错误位为 0；`M`/`R` 只作信息（`R` 大概率被网卡补 pad 成 60 B）。

#### W-R1 的触发顺序：这是**被动**实验

本实验自己**不产流量** —— 帧来自观察位（PSLaptop）的
`real_mechain_test/tools/spdb_tx.py --matrix --count 0` 持续循环。于是：

```
1) 先在对端起 spdb_tx.py（独占一个 Konsole 标签页，--count 0 无限发）
2) 再点火 SUT：run_experiment.sh ... --set init.leave_with_log.r8169_rx_window=1
```

顺序反了不会挂死，但那一轮什么都测不到 —— 所以实验内部**显式等第一帧**
（≤ `kStimulusTimeoutMs` = 10 s），并把"等不到"做成一个**有归因的结论**：

| 现象 | 归因提示 |
|---|---|
| 10 s 内 0 帧 | 判 `no_stimulus`，日志提示先看对端 `spdb_tx` 是否在跑 |
| 10 s 内 0 帧，但 RMON `rx_packets` 增量 > 0 | 问题在**环/DMA**，不是对端不发 |
| 有帧，但某类 0 | 该类帧被 MAC 过滤（正是 W-R2 要量的东西） |

为什么不是"开机就开始数固定 5 s"：对端是人手动起的，与点火时刻没有对齐关系；
固定窗口会让"收到几帧"变成"对端起得早还是晚"的函数。**等第一帧**把"对端已经
在发"变成前提，窗口内的计数才有意义。

> **实现状态（2026-11-04，commit `463574c`）**：`r8169_rx.{h,cpp}`（环/轮询）
> + `r8169_rx_window.{h,cpp}`（本实验）+ 门禁与变体键已落地；变体六个已在数据
> 表里，但 W-R1 只判 `base`。TCG 冒烟 `RESULT=KSHELL`/0 PANIC（TCG 无此网卡，
> 走 `no Realtek Ethernet` 分支）。真机验证待对端配合。

### W-R2（一轮开机一个变体，单变量）

| 变体 | 唯一变量 | 可证伪的预期 |
|---|---|---|
| `base` | Linux 全量 | 六类全收 |
| `no_rxdvgate` | 不清 `MISC.bit19` | 少收或 0 帧 |
| `accept0` | RxConfig accept = 0 | 0 帧（证 accept 字段是总闸） |
| `myphys_only` | accept = `AcceptMyPhys` | 广播/组播进不来，单播照进 |
| `maxsize96` | `RxMaxSize = 96` | 长帧被拒或报错，60 B 仍进 |
| `mar0_zero` | `MAR0/MAR0+4 = 0`，保留 `AcceptMulticast` | 组播（hash 不命中）进不来 |

变体选择：`init.leave_with_log.r8169_rx_variant = "base" | "no_rxdvgate" | ...`
（设计方 2026-11-04 定稿：键名保留 `init.leave_with_log.` 前缀，值仍是字符串。）

> 为什么用**字符串**键而不是整数键：现有 `boot_cfg` 只有 `bool01` 与路径字符串
> 两种解析器（`src/init/util/init_boot_cfg.cpp:91-135`），加 int 解析器是一次
> schema 改动；而字符串通道已经存在（`r8169_phy_firmware` 就用它）。
> 六个 bool 闸则会让"选了两个"变成歧义 —— 字符串天然互斥。

### W-R2 的节奏：**多次热重启、一轮一个变体（共 6 轮）；不是一轮里复位 6 次**

> **一句话**：每个变体 = 一次 `run_experiment.sh` = 一次热重启（`systemctl
> reboot`）+ 一份落盘日志。**六个变体 = 六次启动**，不是"一次开机里把网卡
> 复位六次"。物理上也几乎不可能反过来 —— 变体是 `/boot.cfg` 的键，每次开机
> 只读一次配置，代码里没有任何"同轮切变体"的入口。
> "同轮 stop → 改配置 → 重新 enable"是**另一个**机制问题，单列 W-R3。

设计方 2026-11-04 追问："确定不能[在]设备重新复位 / 彻底关机 6 次、每次打印
日志[的情况下]测想看的东西？"——能，而且**独立开机就是那个方案**：
`run_experiment.sh` 每次跑 = 造镜像 → 推 ESP → `systemctl reboot` → 起
SparrowOS → 落盘日志 → 拉回来，实测一轮约 80 s，六轮 ≈ 8 min，无人值守。

反过来说，"一轮开机里做 6 次变体"才是要避免的那个方案，五条理由：

1. **状态干净**：每次开机都从"固件刚跑完 + PHY 重新自协商"开始，寄存器是
   固件默认值。复位实验已证明 `CmdReset` **不清环形基址**、MAC 跨复位幸存，
   但 `RxConfig` / `MISC.rxdvgate` / `MAR0` 在复位后会不会被重新置上
   **没有验过** —— 而这正好是 W-R2 的几个变量本身。同轮切换时，"上一轮残留"
   和"本轮配置"分不开。
2. **被咬过**：W-W3 复用 controller 跑 3 周期，踩出 `tx_cur_` 不归零的 bug
   （`accf8c8`）。那是**驱动缺陷**，但如果没有单变量对照，它会被写成
   "硬件在第二次复位后不工作了"。同轮切换就是这个陷阱的入口。
3. **可归属**：一次开机 = 一份 `init_log_*.log` + 一份 run 记录 + 一行 verdict，
   六个变体六份档案，bisect 式回看很干净；同轮混跑则要在同一份日志里按时间
   切片，切错一次就整批结论作废。
4. **挂死只损失一格**：某变体若卡住（例如 `CmdRxEnb` 置不上、链路不 up），
   独立开机只废掉这一轮；同轮方案里一卡就废掉全部 6 个变体。
5. **不必拔电**：`run_experiment.sh` 走的是 `systemctl reboot`（热重启），
   已经稳定跑了十几轮。"彻底关机/断电"没有额外收益 —— 复位实验已证明
   MAC 跨复位幸存，冷启动唯一多出来的是固件重播，而我们本来就在
   `phy_fw` 阶段重播。

**那"同轮重配置"这条路要不要验？要，但要单列成实验，不混进消融表。**
它问的是另一个机制问题：`stop → 改 `RxConfig`/`MAR0`/`MaxSize` → 重新
`RxDescAddr` → `enable` 之后，RX 侧有没有和 TX 同款的"软件游标 vs MAC 读指针"
错位。第三跳的常驻驱动**迟早要做这件事**（换 MTU 走 `rtl8169_change_mtu` →
`rtl_jumbo_config` → 重开 RX），所以它值得一条独立的 W-R3，而不是拿消融表
的 6 个变体去顺带验证。

### W-R3（一次开机内多次复位，中间继续监听）

**设计方 2026-11-04 追加的真实动机**：kernel.elf 正在用网卡，崩溃后
panic.elf **强制复位**网卡、再用同一块 DMA 环把 panic 转储广播出去 —— 这是
正规用途，不是实验室里才有的路径。所以"复位打断正在收包的 MAC 之后还能不能
就地重来"必须单独验，而且约束比 W-R1 更硬：**panic 现场不能再分配内存**。

四个周期，一次开机内逐步加深（同一份 `/boot.cfg`，`init.leave_with_log.r8169_rx_reset=1`）：

| 周期 | 动作 | 要证的东西 |
|---|---|---|
| `control` | 什么都不做 | "同一个环连续收"本身没问题（对照） |
| `soft` | `CmdRxEnb=0` → rearm → start | 只关 RX 使能，游标会不会错位 |
| `mac_reset` | `CmdReset` → rearm → start | panic 的"强制复位"最小路径 |
| `reinit` | 复位 → 重编程 RX + `tx_start` → 真发 3 帧广播 | panic 转储广播的真实形状：复位后既收又发 |

三个实现契约（写错会像"硬件坏了"）：

1. **`rearm()` 零分配**：整环 256 条描述符重写回 `OWN|EOR|kBufBytes`，
   软件游标归零。panic 路径不允许 `dma_alloc`，所以只能就地重发；
2. **`start` 只置 `CmdRxEnb`，`tx_program` 只置 `CmdTxEnb`**（read-modify-write）。
   两个模块各自整写 `ChipCmd` 会互相抹掉对方的使能位，"复位后既收又发"就
   不可能成立。单独跑 RX/TX 时读回值与 W-R1/tx_hello 的实测一致，行为不变；
3. **RMON 基线取在 `start` 之后**：`CmdRxEnb=0` 时部分芯片不肯 dump
   （`r8169_rmon.h` 记的坑）。

判据（每个周期都要满足）：

- 收到自己的激励 ≥1 帧，且 `B/U/X/L` 四类齐（与 W-R1 同口径）；
- **周期内** seq 无跳号/重号。**跨周期跳号是预期的** —— 复位窗口里对端还在
  发，那几帧被 MAC 丢了；`gaps` 正好用来量"复位代价"；
- 正常帧错误位为 0、长度符合含 4 B FCS；
- RMON `rx_packets` 增量 ≥ 本周期取走的描述符数，差值 ≤ 3（差值 = 最后一次
  轮询到 dump 完成之间被 MAC 写进环、但没被取走的帧）。

顺带补 W-R2 留下的空白：每个复位周期都读回 `RxConfig` / `MISC.rxdvgate` /
`MAR0` / `RxMaxSize` / `RxDescAddr`，直接看**芯片在复位后自己还原了哪些位**，
不再靠"没验过，所以不敢同轮切换"这种推测。

> **结题（2026-11-04 真机 `verdict PASS`，cycles_ok=4/4）** —— panic 路径成立：
>
> 1. **`CmdReset` 只清使能位，不动配置**：复位后读回
>    `RxConfig=0x0002cf0e`（含芯片自置的 bit17）、`accept=0xe`、
>    `MAR0/MAR0+4=0xffffffff`、`RxMaxSize=16384`、`RxDescAddr` 原值，
>    连 `MISC.rxdvgate` 都还是 clear。⇒ W-R2 当时"复位后这些位会不会被
>    重新置上没有验过"的顾虑解除；panic 侧只需要写回环基址 + 置使能位，
>    不需要重放整套配置（但仍然写一遍，因为不贵且不依赖这条观察）；
> 2. **零分配重来可行**：`rearm()`（整环重写 OWN）→ `start()`（只置
>    `CmdRxEnb`）之后，四个周期都继续收到帧，周期内 `gaps=0 dups=0`；
> 3. **复位边界只丢帧、不污染后续**：`soft` / `mac_reset` / `reinit` 三个
>    周期第一次 `start` 的 `first_seq` 连续递增（117→118→120），中间缺的
>    号正好是复位窗口里对端发的帧；
> 4. **RX/TX 使能可以共存**：cycle 3 `chipcmd=0x0c`（`TxEnb|RxEnb`），
>    panic 风格 3 帧 60 B 广播 3/3 发出 —— 这正是 panic 转储广播的形状；
> 5. **RMON 与描述符逐周期对平**（26=26、11=11、9=9、8=8）：在"先排空
>    settle backlog 再取基线"的口径下，复位前后都没有白取/漏取。
>
> 机器读数在 `real_mechain_test/logs/20261104-2233_lpvice_rx_w3.md`。

## 8. 帧矩阵与工具契约（`real_mechain_test/tools/spdb_tx.py`）

### 8.1 六类帧

一组六帧，顺序固定，payload 是 **46 B 的 `rx_probe` 结构体**（定义见 §8.2）：

| # | 类别 | dst MAC | EtherType | 线上长度 | 要证的东西 |
|---|---|---|---|---|---|
| 1 | `B` | `ff:ff:ff:ff:ff:ff` | 0x88B5 | 60 | 广播基线 |
| 2 | `M` | `01:00:5e:00:53:01` | 0x88B5 | 60 | 组播 / MAR0 hash |
| 3 | `U` | `--dst-mac`（SUT 的 MAC） | 0x88B5 | 60 | 单播要 `AcceptMyPhys` |
| 4 | `X` | `ff:ff:ff:ff:ff:ff` | 0x88B6 | 60 | 异 EtherType：MAC 不看它（预期照样进） |
| 5 | `L` | `ff:ff:ff:ff:ff:ff` | 0x88B5 | 1514 | `RxMaxSize` 边界 |
| 6 | `R` | `ff:ff:ff:ff:ff:ff` | 0x88B5 | 40 | runt：<64 B 是否被丢 |

**`R` 类免责**：多数网卡 TX 会把不足 60 B 的帧自动补齐，所以"线上真的只有
40 B"未必成立。若 SUT 读到 64（=60+FCS）而不是 44，就当"硬件补齐了"，
本用例作废（写进报告，不算失败）。

**SUT 的 MAC 不进 kernel 仓**（宪法 §7.8）：工具用 `--dst-mac` 传，真值在
`real_mechain_test/machines/<machine>/machine.json`。

**同步策略：不对时。** 对端 `--count 0` 持续循环发（200 ms 一档，Ctrl-C 结束），
SUT 侧随时开收，靠 payload 里的 `cls + seq (+ run_id)` 对账 —— W-W3 已确立的
口径：编号本身就是时间。（时间戳只做**差分**，理由见 §8.2 末尾的红线。）

### 8.2 `rx_probe`：46 B payload 结构体（设计方 2026-11-04 定稿）

动机：既然两端 60 B 帧的 payload 恒为 46 B，就把"识别 + 时序"一次编码进去，
省掉事后从 payload 反推的环节。

```
偏移  类型      字段            含义
  0   char[4]   magic           "RXW2"（ASCII，tcpdump/grep 仍有肉眼线索）
  4   u8        ver             2
  5   u8        cls             类别字符 'B''M''U''X''L''R'
  6   u16       flags           bit0 = 本类预期被端侧 pad（R 类）
  8   u32       seq             每类自增，**每次运行从 0 起**
 12   u16       payload_len     本帧 payload 实载字节数（L/R 变长靠它）
 14   u16       rsv0
 16   u64       t_send_ns       PSLaptop CLOCK_MONOTONIC，紧贴 send 之前取
 24   u32       interval_ns     本批名义间隔
 28   u32       run_id          PSLaptop 侧发包工具**每次运行**的实例 id
 32   u8[14]    reserved        补到 46
```

**端序**：不是"结构体碰巧是小端"，而是**线上格式定义为小端**。两端都是
x86-64 所以现在天然一致；写死这条是为了将来（大端板子抓包、别人重写解析器）
时有据可依。SUT 侧解析用 `memcpy` 取字段，不做强转（避免对齐 UB），字段全定宽。

**字段顺序不是随意的，两条用意**：

- `payload_len` 放在偏移 12：R 类真 runt 只有 26 B payload，前 26 B 恰好覆盖到
  `t_send_ns`（16..24）—— **runt 也能带时间戳**；`interval_ns`/`run_id` 落在
  26 之外，解析器以 `payload_len` 为准判断"哪些字段可信"。
  被网卡补 pad 上来的假 runt（`payload_len` 已写死为构造时的 26、尾部全零）
  同样骗不过这一条。
- `magic + ver` 在最前：认帧和版本升级都不依赖任何后续字段。

**`run_id` 不是序列号**。`seq` 回答"这一轮里第几帧"（每次运行从 0 起）；
`run_id` 回答"这是**哪一次运行**"（W-R2 六次开机六次对端，每次都从 `seq=0`
开始；抓包日志里会同时躺着六个 `seq=0000`，只有 `run_id` 能把它们分开；
PSLaptop 重启后 monotonic 归零、时间戳倒退时，它是唯一还能用的分组键）。
默认自动取启动时的 unix 秒，可 `--run-id N` 换成人读的编号。

**时间戳语义 + 一条红线**：

- 帧里放 **`CLOCK_MONOTONIC`**（开机以来、不含睡眠），不是挂钟 —— 挂钟被 NTP
  拉一下，两帧之差就全废；挂钟只在工具横幅里打一次，用来把人肉时间锚回去。
- 跨机**只能做差分**：本链路两端没有共同时间基准（RTL8168 没有 PTP、也没有
  硬件收包时间戳，`r8169_main.c` 里唯一的 "PTP" 是 `:4419` 一句 UDP 端口匹配
  注释），所以 `t_recv − t_send` 含一个未知常数偏移。
  - ✅ 能做：到达间隔抖动、乱序、重复、丢失、轮询分辨率（一次 pass 收几帧）、
    时钟速率比（名义 `interval_ns` vs SUT 实 measured 间隔）；
  - ❌ 不能做：宣称"单向延迟 = X µs"。
- SUT 侧的时间戳是**"轮询发现 `OWN=0` 的时刻"**，是到达时刻的**上界**；
  一次遍历里发现多帧时，这些帧的时间戳会挤在同一个 pass 上 —— 所以必须同时记
  `pass_idx` / `n_in_pass`，否则离线分析会把"排队"读成"突发"。

## 9. 屏幕输出：**关掉**（设计方 2026-11-04 改判）

最初的决定是"RX 轮次开 `init.log.gop=1`，现场看收包日志"。设计方当晚改判为
**关掉**，理由是量级不匹配：

- GOP 后端是**逐像素**画字：`textConsole.cpp` 的 `render_glyph()` 每个字符
  16×32 = 最多 512 次 `InitGop::PutPixel`，而 framebuffer 是 **UC** 映射；
- 滚屏更贵：`PutChar()` 在光标越界时调 `InitGop::MoveUp()`（把整屏内容往上一
  格搬，即一次 framebuffer 大小的搬移）再 `Flush()`。按 1920×1080×4B 算就是
  **8 MB 的 UC 搬移**，量级是**数十毫秒到秒**；
- 而 RX 实验的帧是 **ms 级**（200 ms 一档已是慢的，消融可能更密）。

⇒ 打印一帧一行会把**测量本身**拖成打印的节奏：既污染时间戳（本实验的核心
数据），又可能反过来造成 ring 耗尽/丢帧 —— 用观测手段毁掉被测对象。

**结论：RX 全轮次 `init.log.gop=0`（`machine.json` 默认值，不用改）。**
可见性靠两条原有的路，够用：

1. **落盘日志**：`init_printk` 环形缓冲 → `leave_with_log` dump 到 RavenFS，
   `run_experiment.sh` 自动拉回来（`/rfs/sparrowOS_logs/init_log_*.log`）；
2. **对端 tee**：发包工具的每一行都在终端里滚（那台机器没有帧率压力）。

配套纪律不变，而且更硬：

- **热路径绝不打印**：轮询循环只累加计数（每类收了几帧、最后序号、长度
  min/max、错误位或集、每帧 `t_send_ns/t_recv_ns` 写进数组），收完一批再打。
- **每类一行 + 一行 verdict**，够人读、也不至于把 dump 撑爆。
- 屏幕在 RX 轮次是"黑"的，这是**预期现象**，不是 hang。判断机器是否还活着看
  对端 `spdb_tx` 的计数 / 事后 dump，不靠屏幕。

输出形状（进落盘日志，不是屏幕）：

```
r8169: rx: cls B got=24 last_seq=23 len(min/max)=64/64 err=0x000
r8169: rx: cls M got=24 last_seq=23 len(min/max)=64/64 err=0x000
r8169: rx: cls L got=8  last_seq=07 len(min/max)=1518/1518 err=0x000
r8169: rx: verdict PASS (classes=6/6 want>=6 err_frames=0 rxok=96)
```

## 10. 失败形态清单（先写下来，免得现场瞎猜）

| 现象 | 先查 |
|---|---|
| 0 帧、`RxOK=0`、`RxBufEmpty=1` | `CmdRxEnb` 有没有真置上；`RxDescAddr` 回读；`rxdvgate` |
| 0 帧、`RxOK` 在涨 | OWN 没被读到（`rx_cur_` 错位 / 环没对齐 / 环基址写在 low/high 顺序错） |
| 收到但长度比预期大 4 | 正常（FCS 算在长度里） |
| 长度对但类别统计错 | payload 解析，不是 MAC 的事 |
| 收到前 N 帧就停 | 环耗尽（没归还描述符） |
| 只有 `L` 类进不来 | `RxMaxSize` 太小，或被 `RxRES/RxRWT` 拒 |

## 11. 门禁与运行形状

- 门禁：`init.leave_with_log.r8169_rx_window=1`（默认关）+
  `init.leave_with_log.r8169_rx_variant=<变体名>`（默认 `base`）
- 日志前缀统一 `r8169: rx:`，末行 `verdict PASS/FAIL`
- **顺序不能反**：① 对端先发 → ② SUT 后点火（理由见 §7「被动实验的触发顺序」）

**① 对端（PSLaptop，独占一个 Konsole 标签页，不要异步/后台）：**

```sh
sudo python3 tools/spdb_tx.py --iface <观察位网卡> --matrix \
     --dst-mac <SUT 的 MAC> --count 0 --interval-ms 200 2>&1 \
     | tee /mnt/huge_data/sparrowOS_logs/LpVice_pkgs/rx_tx.log
```

**② SUT（`real_mechain_test`），对端起来之后再执行：**

```sh
SUDO_PASS_FILE=<pw> scripts/run_experiment.sh lpvice --yes \
    --set init.leave_with_log.r8169_rx_window=1 \
    --set init.leave_with_log.r8169_rx_variant=base \
    --set init.log.gop=0
```

- `init.log.gop=0` 与 `machine.json` 默认值相同，显式写出来是为了让"RX 轮次
  故意不看屏"成为决定，而不是碰巧没开（§9）。
- `--count 0` = 无限发，不靠超时收工；跑完人工 Ctrl-C。窗口给足的教训见
  `real_mechain_test/docs/03_ops_lessons.md` 第 10/11 条。
- 一轮约 80 s；`--count 0` 意味着**对端可以先起、跑多轮**，不必每轮重启工具
  （每轮的帧靠 `run_id` 与 `seq` 区分）。

## 12. 已定事项 / 待拍板事项

**已定（2026-11-04）**：

1. payload = `rx_probe` 结构体 + ASCII magic `"RXW2"`（§8.2）。
2. `t_send_ns` 存**全量 8 B ns**，语义 = PSLaptop 的 `CLOCK_MONOTONIC`。
3. `run_id` 保留，语义 = **PSLaptop 侧发包工具每次运行的实例 id**（不是序列号）。
4. R 类按"前缀可解析"处理：`payload_len` 放在偏移 12，真 runt（26 B）也能带
   `t_send_ns`；超出 `payload_len` 的字段一律视为不可信。
5. RX 全轮次 `init.log.gop=0`（§9）—— 屏上黑是预期，不是 hang。

**2026-11-04 又定三条（设计方）**：

6. 变体键：`init.leave_with_log.r8169_rx_variant`，值仍是字符串（§7）。
7. 环与缓冲照 **Linux 全量**：256 × 16383 B，`RxMaxSize = 16384`（§2）——
   理由不是"不寒酸"，是 **9K 巨帧在这颗芯片上免费**（`rtl_jumbo_max()` 对
   `VER_46` 返回 `JUMBO_9K`=9194，`rtl_jumbo_config()` 对 `VER_46` 什么都不配）。
8. "长度含 FCS（期望 64）"**是 W-R1 的硬判据**（§3.3），不是参考值。

9. W-R2 的节奏 = **多次热重启、一轮一个变体**（共 6 轮 ≈ 8 min，无人值守）；
   "同轮 stop → 改 → enable"**不**混进消融表，另立 **W-R3**（§7）。
   物理依据：变体是 `/boot.cfg` 的键，一次开机只读一次配置。

**没有悬而未决项**（W-R3 另行立项，不算本实验的待定项）。

## 13. 分工

- AI：代码、工具、文档（本草案审定后才动 `src/`）。
- 设计方：确认 §12 最后一条（W-R2 节奏）；跑 sudo 命令与实机点火。
