# r8169 内核绑定设备对象 v1（草案）

> 最终版 — 2026-12-01
>
> 定位：kernel.elf 世界的 RTL8168 设备对象。本跳**只落头文件 + 设计**，
> 不写实现、不接构建。实现落地时按本文的顺序拆 commit。
> 硬件契约在 `src/include/arch/x86_64/core_hardwares/r8169/r8169_abi.hpp`；
> 本对象只做「契约 + kernel 世界原语」的绑定。

---

## 1. 本跳边界（设计方 2026-12-01 拍板）

| 项 | 决定 |
|----|------|
| 生命周期入口 | **只有 `online()` / `offline()`**，不提供显式软件复位 |
| 中断 | **MSI-X only**；没有 MSI-X / 表 BAR 不可映射 → online 失败，不回退 MSI/INTx |
| 放行范围 | 暂时只放行 LpVice 上的 RTL8168H：vendor `0x10ec`、device `0x8168`、XID `0x541` / `RTL_GIGA_MAC_VER_46`；其它身份在写硬件前失败 |
| 寄存器窗口 | **第一个可用内存 BAR**，不绑死 BAR0（`Config1.MEMMAP=0` 时 BAR0 是 I/O 窗口） |
| 固件 | 两层：kshell 拿 initramfs.img 地址自己 lookup；`online()` 只接收 `r8169_blob_desc*` |
| RX | **本头不设计任何 RX 接口**；先压测，压测过后再讨论软件栈 |

## 2. 文件落点

```
src/include/arch/x86_64/core_hardwares/r8169/r8169_device_v1.hpp   ← 本跳产物
src/arch/x86_64/core_hardwares/r8169/                              ← 下一跳
    device_v1_internal.hpp
    device_v1_lifecycle.cpp
    device_v1_mmio.cpp
    device_v1_tx.cpp
    device_v1_phy.cpp
    device_v1_isr.cpp
```

依赖方向：

```
r8169_device_v1_t
  → r8169_abi（纯契约）
  → pcie_cfg / pcie_type0（ECAM / BAR）
  → phyaddr_t / PHYACC_VA / FreePagesAllocator（DMA）
  → spinlock_cpp_t / bitmap_base / block_if_equal_slot / bq_flush_pending
  → out_interrupt_vec_alloc/free（MSI-X）
```

`device_v1_internal.hpp` 只放实现 TU 之间共用的私有常量（例如 offline 的
有界等待上界），不放任何硬件数值。

## 3. 构造与对象存放

```cpp
explicit r8169_device_v1_t(const pcie_cfg::bdf_t& bdf);
```

- 构造只做字段初始化、绑定 bdf、`flying_slots.enable(raw_map, 256)`；
- **不碰硬件、不分配、不失败**；
- 禁止拷贝/移动（`bitmap_base` 持有指向自身成员的指针）；
- 调用方必须静态存储 + placement new，不能 memset（`spinlock_cpp_t` 不是 POD）。

## 4. 状态机

```
absent ──online──> located ──online──> quiesced ──online──> phy_ready ──online──> tx_ready
                                                                                     │
tx_ready ──offline──> quiesced <──────────────────────────────────────────────────────┘
failed   ──offline──> quiesced（能拉回就拉回）
```

与 e1000e 的差异与理由：

1. **没有 `reset` 公共方法。** 复位是 `quiesced` 的内部步骤，而且发生两次：
   - 第一次：接管时清掉固件/PXE 留下的环；
   - 第二次：PHY bring-up 之后、`CmdTxEnb` 之前。
   暴露公共 reset 会诱导调用方绕过「PHY 之后才使能」的顺序（Q7 事故）。
2. **`quiesced` 必须显式零化环基址并回读。** 真机已证复位**不清**
   `TxDescStartAddr/RxDescStartAddr`，不能拿「复位后读回 0」当判据。
3. **`phy_ready` 是 `tx_ready` 的硬前置。** 链路未起时 MAC 会攥住描述符；
   online 把「链路未起」判为失败，不继续开 TX 制造假失败。
4. **使能不是 `TCTL.EN/RCTL.EN`，是 `ChipCmd.TE/RE`。** 本跳只置
   `CmdTxEnb`；RX 不涉及。

## 5. online 顺序（实现契约）

1. 若已 `tx_ready`，先 `offline()`。
2. 若未 `located`：`locate()`。
   - 读 vendor/device/revision；
   - `pcie_type0::probe` 探 BAR；
   - Command 只置 MEM；
   - **第一个可用内存 BAR** 映射 UC；
   - 读 `TxConfig` 取 XID，查 `r8169_abi::device`。
3. 身份门禁（写硬件前）：只放行 `0x10ec:0x8168` + XID `0x541` / `VER_46`。
4. Command |= MEM | BusMaster。
5. `quiesce()`（第一次复位）：
   `IntrMask=0` → `IntrStatus` W1C → `ChipCmd=0` → `CmdReset` 等自清
   → 零化三个环基址寄存器并回读。
6. `phy_bringup(fw)`：
   固件格式校验 → opcode 播放（GPHY_OCP / MAC OCP）→ PHY 软复位
   → 写通告 → 重启自协商 → 有界等链路（~3.5 s）。
7. 第二次内部复位（与 5 同语义）。
8. `tx_setup()`：
   `Cfg9346` 解锁 → `MaxTxPacketSize`（VER_46 → `EarlySize`）→ 锁回
   → 写 TSAD（先 high 后 low）并回读 → 软件游标归零
   → `ChipCmd |= CmdTxEnb` → `TxConfig = burst | IFG | auto-fifo`
   → `IntrMask=0` / `IntrStatus` W1C。
9. `isr_setup()`（MSI-X）：能力链找 `0x11` → 表 BAR 映射 → 全表项 Mask
   → 申请向量 → 编程 entry[0] → `IntrMask = TX 原因位`
   → Enable=1 / FunctionMask=0。
10. `phase = tx_ready`。

执行上下文：线程、允许睡眠（PHY 自协商会等 2~3 s）。**panic 路径不能复用**。

## 6. 固件两层分工

```
kshell:
  命令参数 = initramfs.img 地址（+ 可选固件路径）
    → 构造 initramfs_header*
    → initramfs_lookup(hdr, "/rtl_nic/rtl8168h-2.fw", &size)
    → r8169_blob_desc{data, bytes}
    → dev.online(&blob)

设备层 online(fw):
  只认 r8169_blob_desc
    → 格式校验（fw_info / checksum / 区间）
    → opcode 播放
    → 失败即 online 失败
```

- 设备层不认识 initramfs、资产表、文件系统，也不复制字节；
- `fw == nullptr` 时 online 显式失败：8168H 的厂商补丁不是可选项；
- 固件路径来自 `r8169_abi::device::chip_info::fw_name`，不在设备层写死。

## 7. TX 设计（照抄 e1000e 形状，换 RTL 语义）

保留：

- 一批 N 个单片段描述符，一个 handle；
- handle = 槽号 + 队列号 + generation；
- 满环留一空槽；
- 提交先检查后写，失败不留半批；
- 回收按批（只看批尾槽）；
- `tx_wait_on` 用 `block_if_equal_slot`，出锁 `bq_flush_pending`；
- 无超时出口，硬件挂死交给 stats/CI。

RTL 替换点：

| e1000e | RTL8168 |
|---|---|
| `TDBAL/TDBAH/TDLEN/TDH/TDT` | `TxDescStartAddrLow/High`（无长度/头尾指针） |
| `TCTL.EN` | `ChipCmd.CmdTxEnb` |
| `TCTL` 的 IFG/burst | `TxConfig` |
| `TIDV/TADV=0` | `IntrMitigate=0` |
| `RS` + `DD` | 无；完成 = 硬件清 `DescOwn` |
| `TDT` 门铃 | `TxPoll.NPQ` |
| MTU 来自 RCTL/PBA | `MaxTxPacketSize(0xec)` |

描述符写法：

```
opts1 = DescOwn | len | FirstFrag | LastFrag
        (slot == 255 时再 | RingEnd)
opts2 = 0
addr  = frame_base
```

`RingEnd` 是环属性，不是批次属性，不能像 e1000e 的 `RS` 一样挂批尾。

## 8. MSI-X 设计

- 能力链找 `0x11`；不存在 → `online` 失败；
- 表所在 BAR 必须是已探测、已分配的内存 BAR；表区间必须完整落在 BAR 内；
- 映射表后**先全表项 Mask**，再申请向量、编程 entry[0]；
- 最后 `IntrMask = TxOK | TxErr | TxDescUnavail`，配置空间
  `Enable=1 / FunctionMask=0`；
- ISR：
  - 读 `IntrStatus`（W1C）；
  - 只要有 TX 相关原因就 `tx_reclaim_core()`（TxOK 是队列级/聚合位，
    不能“一位对应一个槽”）；
  - 回写已处理位清中断；未 arm 的原因计数后写 1 清掉（mask-on-fault）；
  - 进出 `isr_inflight_`，offline 有界等待归零后才释放向量与环。

## 9. offline 顺序

1. 停中断：`IntrMask=0` → `IntrStatus` W1C → 表项 Mask → Enable=0；
2. 有界等 `isr_inflight_` 归零；
3. 释放向量；
4. `ChipCmd=0`；
5. 放弃在飞批次：清 handle、`++slot_generation`、取走等待者并唤醒；
6. 零化环基址寄存器并回读；回读不通过 → TSAD 指向永久零页隔离区；
7. 释放环；`phase=quiesced`。

被唤醒的 `tx_wait_on` 先看 `phase`，离开 `tx_ready` 就返回 `SRC_LOC()`。

## 10. 观测面

- 身份：vendor/device/revision、XID、`mac_version`、`chip_name`、`fw_name`；
- 窗口：BAR index / PA / bytes；
- 生命周期：两次复位轮数、零化回读、固件结果、链路结果；
- TX：提交/完成/门铃/拒绝原因/wait_*；
- MSI-X：cap/vector/vectors/ctrl/armed mask；
- 站 MAC 缓存（`MAC0/MAC4`）。

## 11. 明确不做

- RX 环、RX 排空、RX sink、协议分类：全部留给压测之后；
- 显式软件复位 API；
- MSI / INTx 回退；
- 8168H 之外的芯片兼容；
- 8125 专属寄存器路径（契约里保留，驱动不用）；
- Jumbo/offload/TSO/VLAN 插入等策略开关。

## 12. 实现顺序（下一跳起）

1. ✅ `device_v1_mmio.cpp` + `lifecycle.cpp` 的 locate / 身份门禁；
2. ✅ `quiesce` + 两次内部复位 + 零化回读（第一跳已落，见 §13）；
3. `device_v1_tx.cpp`（环/提交/回收/等待）+ TX 相关统计；
4. `device_v1_isr.cpp`（MSI-X only）+ `tx_reclaim/tx_wait_on` 打通；
5. `device_v1_phy.cpp`（固件播放 + GPHY_OCP + 自协商 + 链路）；
6. kshell 命令（initramfs 地址参数 + online/offline/tx 冒烟）；
7. RX 压测与软件栈：另立草案。

## 13. 第一跳落地记录（2026-12-01，生命周期 online/offline）

### 13.1 本跳产物与边界

```
src/arch/x86_64/core_hardwares/r8169/device_v1_mmio.cpp
src/arch/x86_64/core_hardwares/r8169/device_v1_lifecycle.cpp
```

- **不写数据通路、不写 ISR**：`phy_bringup()` / `tx_setup()` /
  `tx_teardown()` / `isr_setup()` / `isr_teardown()` 仍只有声明。
  两个 TU 可以单独编成 object（未解析符号只到链接期才需要），
  **本跳不接 CMake**；接入时必须让缺失的 TU 同时到位，否则链接期显式
  报未定义 —— 这是“缺一块就停”，不是静默半上线。
- 归属本跳的实现：构造、`identify`、`locate`、`map_mem_bar`、
  `find_capability`、身份门禁、`quiesce`、`hw_reset`、
  `zero_ring_registers`、`online` 编排、`offline` 编排、`station_mac`、
  `log_line`、MMIO 访问器与 `flush_mmio`。

### 13.2 已固化的实现判据

| 点 | 落地方式 |
|----|----------|
| 窗口 | `bars.first_mem`（第一个 valid && assigned 内存 BAR），下限 `0x100`；不读 BAR0 假设 |
| 身份 | `0x10ec:0x8168` + XID `0x541` + `VER_46`；门禁在 BusMaster/复位之前 |
| XID | `TxConfig` 32 位读 → `xid_from_txconfig` → `get_chip_version(xid, gmii)` |
| 固件 | `online` 在任何设备写之前检查 `fw != nullptr && fw->valid()`；缺失直接 `failed` |
| 复位 | 8 位 `ChipCmd = CmdReset` → 100 µs → 100 × 100 µs 轮询自清，超时不重试 |
| 静默 | `IntrMask=0` → `IntrStatus` W1C → `ChipCmd=0` → 复位 → 6 个环基址寄存器写 0 并回读 |
| 两次复位 | 第一次在 PHY 前（`reset_polls_used`），第二次在 PHY 后（`reset2_polls_used`） |
| offline | `located`/`quiesced` 直接返回；`tx_ready` 先降阶段再 `tx_teardown`；其余停 MAC + 零化回读 |
| 字节访问 | `ChipCmd`/`Cfg9346` 走 8 位；32 位读-改-写会连带 `TxPoll`(0x38) 误敲门铃 |
| 屏障 | `flush_mmio()` 读 `TxConfig`（32 位、无读副作用），不用 `IntrStatus`/`TxPoll` |

### 13.3 本跳刻意没做的

- **没有** `reset()` 公共方法：复位仍是 `online` 内部步骤（两次）。
- **没有** 把 `phy_bringup`/`tx_setup`/`isr_setup` 写成桩：桩会让 `online`
  看起来“能跑”，实际半上线，违反“失败要显式”。
- **没有** TSAD 隔离页回退：`zero_ring_registers()` 失败时 `offline` 返回
  `SRC_LOC()` 并置 `failed`。等 `tx_teardown` 落地、知道环的物理地址后，
  再把 TSAD 指向永久全零隔离区。
- **没有** 碰 `bars_` 之外的 BAR 映射（MSI-X 表 BAR 属于 isr 跳）。
- **没有** 读写站 MAC：`mac_valid_` 留给 `tx_setup()` 成功后填充。

### 13.4 验证

- 两个 TU 用 kernel 实际编译选项（`-ffreestanding -mno-red-zone
  -mgeneral-regs-only -Werror=class-memaccess -DKERNEL_MODE -DPGLV_4`）
  各自 `g++ -c` 通过，无警告。
- 当时未接入构建；第二跳补 PHY/TX/ISR 后一起接入。

## 14. 完整驱动 + 实机验证（2026-12-01）

### 14.1 补齐的三个 TU

```
device_v1_phy.cpp   GPHY_OCP / 厂商固件播放 / 复位 / 自协商 / 链路
device_v1_tx.cpp    TX 环 / 提交 / 回收 / 等待 / 拆除
device_v1_isr.cpp   MSI-X only 的中断面 + ISR 本体
r8169_kshell_commands.cpp   kshell `r8169` 命令面
```

接入 `r8169_kernel_module`（OBJECT 库）并注入 `kernel.elf`；
`kshell_v2` 注册 `r8169` 命令。

### 14.2 实机结果（LpVice / RTL8168H，BDF 03:00.0）

证据：`real_mechain_test/logs/20261201-1305_lpvice_r8169_v1.md`
（kshell 日志 `kshell_log_VN65EVEXPRMC0TAADCA1.txt`）。

| 项 | 实测 |
|----|------|
| 身份 | `10ec:8168 rev=15 xid=0x541 mac_ver=36`（RTL8168h/8111h） |
| 窗口 | BAR2（第一个内存 BAR），pa `0x72204000`，size `0x1000` |
| 固件 | 从资产表 initramfs 找到 `/firmware/rtl8168h-2.fw`，976 B，播放成功 |
| 复位 | 第一次 1 轮、第二次 1 轮自清；环基址零化回读 OK |
| 链路 | 4216 ms 起来，1000 Mbps / 全双工 |
| TX | 2 帧广播（60 B + 9014 B）`PASS`，batches 2/2，doorbells 2 |
| MSI-X | cap 0xb0、4 向量、vector 0x23；ISR entries=4、spurious=0 |
| offline | 回 `phase=2 (quiesced)`，MSI-X 关闭、环释放 |

### 14.3 这轮暴露的脚本前端问题（与本驱动无关）

第一次脚本以 `log status` / `log flush` / `kglog` 开场，机器在 `log status`
之后复位；没有 panic、没有 vmcore。把 r8169 放到第一条命令、并把
`kshell.script.job_wait_ms` 置 0 后全链路通过。暂按“脚本前端/日志卷的
先跑 `kglog` 路径问题”记录，后续单独查，不混进驱动 commit。

### 14.4 仍未做

- RX 环/排空/软件栈：按设计方口径留到压测之后。
- 自定义 `r8169` 命令的 `reset` 收尾仍走 kshell 的 DANGEROUS 确认路径；
  实机 `finish=RESET` 能在确认后复位，但日志最后一行停在
  “awaiting confirmation”，后续可考虑给脚本收尾单独放行。

## 15. 反复 online/offline 的内存账（2026-12-01）

### 15.1 为什么先做这一步

单次 online/offline 通过只证明「能起来、能拆」。生命周期里真正容易翻车的是
**重复进入**：环页、MSI-X 表映射、中断向量、heap、页表页，每一样只要有一处
没配平，跑几十轮就是几个 MB 的稳定增长。所以先上 7 轮循环，用 `meminfo`
在同一 boot 内取四本账。

脚本每轮：`online → msix → tx 1 → offline → meminfo → log flush`。
`meminfo`（`src/memory/mem_kshell_commands.cpp`）先采样再打印，避免观测自身的
堆分配混进数字。

### 15.2 七轮实测（LpVice / RTL8168H）

| 轮次 | FPA used | FPA alloc/free | heap used | heap total | vm intervals | 页表页 |
|---|---|---|---|---|---|---|
| 基线 | 150,618,112 | 76 / 12 | 368,836 | 6,291,456 | 43 | 20 |
| 1 | 163,401,728 | 94 / 17 | 369,076 | 18,874,368 | 44 | 21 |
| 2 | 163,401,728 | 98 / 21 | 369,076 | 18,874,368 | 44 | 21 |
| 3 | 163,401,728 | 102 / 25 | 369,076 | 18,874,368 | 44 | 21 |
| 4 | 163,401,728 | 106 / 29 | 369,076 | 18,874,368 | 44 | 21 |
| 5 | 163,401,728 | 110 / 33 | 369,076 | 18,874,368 | 44 | 21 |
| 6 | 163,401,728 | 114 / 37 | 369,076 | 18,874,368 | 44 | 21 |
| 7 | 163,401,728 | 118 / 41 | 369,076 | 18,874,368 | 44 | 21 |

判读：

- **每轮 FPA 增量 alloc +4 / free +4**（TX 环 1 页、TX 帧缓冲 1 页、MSI-X 表
  映射 1 页、对齐余量），当轮全部归还；
- **used 字节数第 1 轮之后 7 轮零漂移**；heap used 恒 369,076，vm intervals
  恒 44，页表页恒 21；
- 基线→第 1 轮的一次性跳变是暖机：`kpoolmemmgr` 扩容（6→18 MB）、BAR2
  窗口按设计保留（offline 注释「bar map kept」）、首次 MSI-X 表映射留下的
  页表页。**都不是逐轮泄漏**；
- 7 轮 `tx` 全 PASS，每轮 `msix vec=0x22 cpu=7 cap_ctrl=0x8003 ctrl=0`。

### 15.3 一次偶发卡死（未定因，已加护栏）

7 轮轮询版跑完后，手工用**阻塞版** `tx_wait_on`（`txb`）连跑 7 轮全部 PASS，
其中一轮向量从 0x22 漂到 0x23 也正常。但先前有一次在**第 2 轮 online 之后的
`r8169 tx 1` 睡死**：i8042 worker 仍活着（大写锁定灯有响应），不是 panic，
没有 vmcore；屏幕停在那条命令之后。

判定边界（目前能说的）：

- 硬件侧 7/7 轮都能在毫秒级完成帧（轮询版 `waited=0 ms`），所以不是「MAC
  不发」的常态缺陷；
- 阻塞版此后 7/7 轮正常，说明**不是必现逻辑错误**，是偶发竞态；
- 由于当时 shell 睡死，拿不到 `IntrStatus` / 描述符现场，根因仍未定。

已落地的护栏（不是修复）：

1. **kshell `r8169 tx` 改为有界轮询**（`tx_wait_on_poll`，3 s 上限）：超时会
   打出 `head_opts1`（含 OWN）、`IntrStatus`、`IntrMask`、MSI-X 表项 0 的
   addr/data/control，脚本再也不会因为一条 TX 命令卡死。
2. **`r8169 txpoll`**：单独一条「提交 → 轮询 → 打现场」的诊断命令。
3. **`r8169 msix`**：表项 0 + 能力寄存器 + 芯片中断现场的只读快照。
4. **`device_v1_tx.cpp` 的 `kTxTrace`**：默认 false；置 true 重编后
   `TXSUB / TXBLK / TXWOKE` 会经 `init_printk` 上 GOP（需 `log.gop=1`），
   下次复现时能直接看出是「没提交」「睡下没被叫醒」还是「正常唤醒」。
5. **`r8169 txb`**：保留阻塞版入口，专门用来复现。

待设计方定：`tx_wait_on` 的「无超时出口」要不要改成**分片睡眠 + 描述符
轮询**（或加一个驱动侧看门狗）。理由是 MSI-X 消息在真机上是可能丢的，单靠
「等中断唤醒」的语义在丢消息时就是永久挂起；但改等待语义属于接口契约变更，
不自行决定。

### 15.4 顺带发现：日志卷的目录项别名（与驱动无关）

打捞时发现 `/rfs-kernel/sparrowOS_logs/` 下四个不同 salt 的
`kshell_log_*.txt` **共用 inode 196**、内容全是最后一次会话。也就是说早期
“0 字节 / 看不到内容”的日志不一定没写，而是被目录项别名覆盖。这是 RavenFS
侧的问题，记录在 `real_mechain_test` 仓，不并入本驱动结论。
