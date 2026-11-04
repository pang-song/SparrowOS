# r8169 第一轮：LpVice RTL8168H 寄存器版面（草案）

> 最终版 — 2026-11-04
> 状态：**draft**（设计方 2026-11-04 定为「先沉淀版面再动驱动」）
> 内容 = 真机实测事实 + 与 Linux 7.2.10 契约的对账结论 + 设计方裁定。
> 证据：`init_log_144d2965b316d5bf.log`（PXE 关，干净基线）/
> `init_log_612cfb7318520836.log`（PXE 开）/
> `init_log_1052a29f20a4239c.log`（LAN 被固件隐藏）/
> `init_log_4f93205f2dc5e358.log`（第一轮被 I/O BAR 挡下）
> 代码：`3ad7b2f`（探针）→ `65a414d`（窗口选第一个内存 BAR）

---
<!-- 设计方确认后可覆盖；第二轮设计落地并过编译+测试+冷却后再升 _spec.md -->

## 0. 一句话

LpVice 的 Realtek RTL8168H 用 **BAR2（4 KiB 内存窗口）** 暴露寄存器，
BAR0 只是 `Config1.MEMMAP=0` 时代的 **I/O 窗口**；把窗口选对之后，
探针 **5 PASS / 0 FAIL / 2 SKIP**，XID、MAC、链路全部与同机 Linux 驱动一致。

---

## 1. 机器事实（实测）

| 项 | 值 | 来源 |
|---|---|---|
| 机器 | Dell Vostro 3400 / i5-1135G7 | `real_mechain_test/machines/lpvice/machine.json` |
| PCIe 位置 | `03:00.0`（segment 0, bus 3, dev 0, func 0） | 探针 ECAM 扫描 |
| ID | `10ec:8168` rev `15` subsys `1028:0a23` | 配置空间 |
| class | `020000`（Network / Ethernet） | 同上 |
| Command | `0x0007`（I/O+ Mem+ BusMaster+ 固件已开） | 同上 |
| MAC | `30:d0:42:34:de:a5` | `MAC0=0x3442d030` / `MAC4=0x...a5de` |
| XID | `0x541` → `RTL8168h/8111h`（Linux `RTL_GIGA_MAC_VER_46`） | `TxConfig=0x54100800` |
| 链路 | up / 1000 Mbps / full-duplex / 流控 rx+tx | `PHYstatus=0xf3` |

同机 Linux 侧旁证（活动驱动，非推测）：

```
lspci -vv -s 03:00.0
  Control: I/O+ Mem+ BusMaster+ ...
  Region 0: I/O ports at 3000 [size=256]
  Region 2: Memory at 72204000 (64-bit, non-prefetchable) [size=4K]
  Region 4: Memory at 72200000 (64-bit, non-prefetchable) [size=16K]
  Kernel driver in use: r8169
journalctl -k | grep r8169
  r8169 0000:03:00.0 eth0: RTL8168h/8111h, 30:d0:42:34:de:a5, XID 541, IRQ 145
  r8169 0000:03:00.0 enp3s0: Link is Up - 1Gbps/Full - flow control rx/tx
```

---

## 2. BAR 版面：为什么必须枚举 BAR，不能死认 BAR0

第一轮探针只探 BAR0，真机上被直接拒绝：

```
r8169: PCIe 3:0.0: BAR0 unassigned/unsupported
       (id=10ec:8168 cmd=0x0007 lo=0x00003001 hi=0x00000000)
```

`lo=0x00003001` 的 bit0=1 → **BAR0 是 I/O 空间**。这不是错误，是这颗芯片的
两种映射模式：`Config1.MEMMAP=0` 时寄存器落在 I/O 窗口（256 B），
`MEMMAP=1` 时落在内存窗口。本机 `Config1=0xcf`（MEMMAP 位为 1），内存窗口有效。

真机枚举结果（探针实测）：

| BAR | 类型 | 基址 | 尺寸 | 说明 |
|---|---|---|---|---|
| BAR0 | I/O | `0x3000` | `0x100` | legacy I/O 窗口，只用前 256 字节 |
| BAR1 | MEM32 | — | — | 未分配 |
| **BAR2** | **MEM64** | **`0x72204000`** | **`0x1000`** | **寄存器窗口（探针选它）** |
| BAR3 | — | — | — | BAR2 的高 32 位（`0x00000000`），不是独立 BAR |
| BAR4 | MEM64 | `0x72200000` | `0x4000` | 第二个内存 BAR，Linux 不用 |
| BAR5 | — | — | — | BAR4 的高 32 位（`0x00000000`） |

**选法照抄 Linux**（`r8169_main.c:5647`）：

```c
/* use first MMIO region */
region = ffs(pci_select_bars(pdev, IORESOURCE_MEM)) - 1;   /* → 2，即 BAR2 */
tp->mmio_addr = pcim_iomap_region(pdev, region, KBUILD_MODNAME);
```

### 4 KiB 够不够？

够。8168H 用到的偏移全部 `< 0x1000`（最大 `FuncForceEvent=0xfc`）。
`0x60b0`（TX_CONFIG_V2）与 `0xe0xx`（LTR 系列）属于 **8125 家族 / 扩展 XID 路径**，
Linux 只在主表 XID 落到 `RTL_GIGA_MAC_VER_EXTENDED` 时才读 `0x60b0`；8168H 的
XID `0x541` 在主表里命中，永远走不到那条路。探针对这些越界条目**只记录不读**。

---

## 3. 寄存器基线（真机原值）

> ⚠️ 下表是 **PXE 开启时**的采样：固件明显初始化过这块网卡（环基址、过滤表、
> 卸载位都是固件留的）。**关掉 PXE 之后的干净基线见 §5.1 的左右对照**，
> 第二轮的复位判据应以那一份为参照。

| 偏移 | 名称 | 值 |
|---|---|---|
| `0x00000` | MAC0 | `0x3442d030` |
| `0x00004` | MAC4 | `0x0000a5de` |
| `0x00008` | MAR0 | `0x00000040` |
| `0x00010` | CounterAddrLow | `0x00000000` |
| `0x00014` | CounterAddrHigh | `0x00000000` |
| `0x00020` | TxDescStartAddrLow | `0x1c3f4000` |
| `0x00024` | TxDescStartAddrHigh | `0x00000001` |
| `0x00028` | TxHDescStartAddrLow | `0x00000000` |
| `0x0002c` | TxHDescStartAddrHigh | `0x00000000` |
| `0x00030` | FLASH | `0x00000000` |
| `0x00036` | ERSR | `0x00` |
| `0x00037` | ChipCmd | `0x00` |
| `0x00038` | TxPoll | `0x00` |
| `0x0003c` | IntrMask | `0x0000` |
| `0x0003e` | IntrStatus | `0x0020` |
| `0x00040` | TxConfig | `0x54100800` |
| `0x00044` | RxConfig | `0x0002cf0e` |
| `0x00050` | Cfg9346 | `0x10` |
| `0x00051` | Config0 | `0x00` |
| `0x00052` | Config1 | `0xcf` |
| `0x00053` | Config2 | `0xbc` |
| `0x00054` | Config3 | `0x60` |
| `0x00055` | Config4 | `0x11` |
| `0x00056` | Config5 | `0x02` |
| `0x00060` | PHYAR | `0x00000000` |
| `0x00064` | CSIDR | `0x0a231028` |
| `0x00068` | CSIAR | `0x8000f02c` |
| `0x0006c` | PHYstatus | `0xf3` |
| `0x0006f` | PMCH | `0x70` |
| `0x00070` | ERIDR | `0x0000a5de` |
| `0x00074` | ERIAR | `0x800020e4` |
| `0x00080` | EPHYAR | `0x0001068b` |
| `0x000b0` | OCPDR | `0x00018008` |
| `0x000b4` | OCPAR | `0x00000000` |
| `0x000b6` | COMBO_LTR_EXTEND | `0x00` |
| `0x000b8` | GPHY_OCP | `0x5221087c` |
| `0x000d0` | DLLPR / RDSAR1 | `0x32000021` |
| `0x000d1` | DBG_REG | `0x00` |
| `0x000d2` | TWSI | `0x00` |
| `0x000d3` | MCU | `0x32` |
| `0x000da` | RxMaxSize | `0x4000` |
| `0x000dc` | EFUSEAR | `0x009efffb` |
| `0x000e0` | CPlusCmd | `0x2060` |
| `0x000e2` | IntrMitigate | `0x0000` |
| `0x000e4` | RxDescAddrLow | `0x1bfaa000` |
| `0x000e8` | RxDescAddrHigh | `0x00000001` |
| `0x000ec` | MaxTxPacketSize | `0xff` |
| `0x000f0` | FuncEvent | `0x0008003f` |
| `0x000f2` | MISC_1 | `0x08` |
| `0x000f4` | FuncEventMask | `0x00000000` |
| `0x000f8` | FuncPresetState | `0x00000003` |
| `0x000fc` | FuncForceEvent | `0x00000000` |
| `0x060b0` | TX_CONFIG_V2 | 越界（窗口 4 KiB），未读 |
| `0x0e032` | LTR_OBFF_LOCK | 越界，未读 |
| `0x0e034` | LTR_SNOOP | 越界，未读 |
| `0x0e0a2` | ALDPS_LTR | 越界，未读 |

---

## 4. 对账结论（探针自检）

```
r8169: check XID decodes to known chip    PASS  xid=0x541 RTL8168h/8111h
r8169: check MAC0 valid unicast           PASS  MAC0 is a valid unicast
r8169: MAC matches recorded LpVice MAC 30:d0:42:34:de:a5
r8169: check ChipCmd reset clear          PASS  CmdReset=0
r8169: check window covers basic space    PASS  window >= 0x100
r8169: check window covers extended space SKIP  window too small — XID2 path unavailable (expected for 8168H)
r8169: check PHYstatus link/speed         PASS  link=1 speed=1000 full-duplex
r8169: check firmware-left rings          SKIP  non-zero base(s) recorded; alignment contract pinned in round 2
r8169: probe: verdict PASS (5 pass / 0 fail / 2 skip)
```

移植可信度的关键判据：**XID → 芯片表命中 `RTL8168h/8111h`**，与 Linux `dmesg`
的 `XID 541` 一致。寄存器偏移与位定义逐条对过 Linux 7.2.10
（`GPHY_OCP=0xb8`、`EFUSEAR=0xdc`、`TX_CONFIG_V2=0x60b0`、
`TBI_Enable=0x80 / TxFlowCtrl=0x40 / RxFlowCtrl=0x20`），并已用 `static_assert` 钉死。

位级解读（原始值 → 人话）：

- `TxConfig=0x54100800`：XID=0x541，DMA burst 字段=0。
- `PHYstatus=0xf3`：`LinkStatus|FullDup|_1000bpsF|TxFlowCtrl|RxFlowCtrl|TBI_Enable`。
  （8168H 上 `TBI_Enable` 常态为 1，不是 TBI 真在跑。）
- `RxConfig=0x0002cf0e`：accept broadcast/multicast/physical（不含 all-phys），
  DMA burst=7，FIFO 阈值=6。
- `CPlusCmd=0x2060`：`Normal_mode|RxVlan|RxChkSum`，固件开了卸载。
- `Config1=0xcf`：`MEMMAP|IOMAP|VPD|PMEnable|LEDS0|LEDS1` —— **MEMMAP=1 是
  BAR2 内存窗口有效的前提**。
- `IntrStatus=0x0020`：`LinkChg` 挂起；`IntrMask=0` 全屏蔽。W1C 寄存器，
  探针只读不清（符合只读纪律，挂起位保持原样留给第二轮处理）。

---

## 5. 固件残值清单（第二轮开工前必须处理）

| 观察 | 值 | 第二轮含义 |
|---|---|---|
| TX 环基址非 0 | `0x1_1c3f4000` | 固件（疑似 PXE）建过 DMA 环。开 TX 前必须 `ChipCmd.CmdReset` 并等复位完成，否则在别人的环上跑 DMA |
| RX 环基址非 0 | `0x1_1bfaa000` | 同上 |
| `IntrStatus` 有挂起位 | `0x0020 (LinkChg)` | W1C，清零是写出 1；第二轮自己管 |
| 93C46 窗口 | `Cfg9346=0x10`（未置 `0xC0`） | 改 `Config1..Config5` 前必须解锁（`0xC0`）→ 改 → 锁回（`0x00`），即 Linux `rtl_unlock_config_regs()` / `rtl_lock_config_regs()` 契约 |
| `MAR0` 非零 | `0x00000040` | multicast 过滤表被固件写过，第二轮要显式重设 |
| 间接窗口残值 | `CSIAR=0x8000f02c`（FLAG 仍立）、`CSIDR=0x0a231028`（= subsys 1028:0a23）、`ERIAR=0x800020e4`、`GPHY_OCP=0x5221087c`、`EFUSEAR=0x009efffb` | 固件最后一次间接访问的遗留。**只读没有触发新访问**（这正验证了「读窗口寄存器不触发」的纪律）；第二轮发起间接访问前要先清 FLAG 语义 |
| `MCU=0x32` | bit5=`TX_EMPTY`、bit4=`RX_EMPTY` | 固件停得比较干净，但不可依赖 |

### 5.1 固件 PXE 开 / 关 两份真机对照（2026-11-04 实测）

设计方关掉 PXE 后重跑同一份探针（代码零改动），得到「固件几乎不碰网卡」的
基线。**这是第二轮判断「我们的复位是否真的干净」的对照物。**

| 寄存器 | PXE 开（`612cfb73`） | PXE 关（`144d2965`） | 说明 |
|---|---|---|---|
| `Command` | `0x0007` | **`0x0000`** | 关 PXE 后固件连设备都不 enable（IO/MEM/BM 全 0） |
| `TxConfig` | `0x54100800` | `0x57100d00` | XID 都是 `0x541`；`bits[11:8]` 分别是 burst 0 / 5 |
| `RxConfig` | `0x0002cf0e` | `0x0002480f` | burst 7→0，fifo 阈 6→2，accept 位不同 |
| `MAR0` | `0x00000040` | `0x00000000` | 组播过滤表被清 |
| `TxDescStartAddr` | `0x1_1c3f4000` | `0x0` | **TX 环残值消失** |
| `RxDescAddr` | `0x1_1bfaa000` | `0x0` | **RX 环残值消失** |
| `CPlusCmd` | `0x2060` | `0x2020` | VLAN 卸载位被清（仍留 RxChkSum+Normal） |
| `Config2` | `0xbc` | `0x3c` | MSI 使能位（`0x80`）被清 |
| `Config3` | `0x60` | `0x62` | 低两位变化 |
| `RxMaxSize` | `0x4000` | `0x1000` | 16 KiB → 4 KiB |
| `PHYstatus` | `0xf3` | `0x93` | 都 link=1 / 1000 / full；**流控 rx/tx 两位没了** |
| `PMCH` | `0x70` | `0xf0` | bit7 `D3COLD_NO_PLL_DOWN` 被置 |
| `CSIDR` / `CSIAR` | `0x0a231028` / `0x8000f02c` | `0x0` / `0x0` | 固件不再用 CSI 读配置空间 |
| `ERIDR` / `ERIAR` | `0x0000a5de` / `0x800020e4` | `0x0` / `0x0` | 固件不再走 ERI |
| `GPHY_OCP` | `0x5221087c` | `0x80000000` | 只剩 FLAG 位 |
| `EPHYAR` | `0x0001068b` | `0x0004854a` | 间接窗口残值不同 |
| `OCPDR` | `0x00018008` | `0x00040000` | 同上 |
| `FuncEvent` | `0x0008003f` | `0x0000003f` | bit19 消失 |
| `MISC_1` | `0x08` | `0x00` | — |

**两版完全相同**（更像端口/硅片固定值，第二轮可当常量预期）：
`MAC0=0x3442d030`、`MAC4=0x0000a5de`、`IntrStatus=0x0020 (LinkChg)`、
`Cfg9346=0x10`、`Config1=0xcf`、`Config4=0x11`、`Config5=0x02`、
`ChipCmd=0x00`、`DLLPR/RDSAR1=0x32000021`、`MCU=0x32`、
`MaxTxPacketSize=0xff`、`FuncPresetState=0x00000003`、`EFUSEAR=0x009efffb`。

> `EFUSEAR=0x009efffb` 两版一字不差，说明它不是"上一次访问的残留"，更像是
> 固件（无论 PXE 与否）为了取 MAC 都读过同一处 efuse；这点留给第二轮验证。

**顺带验证了两条代码路径（此前只有 TCG 证据）**：

1. `need_mse` 分支——`Command=0x0000` 时探针自己临时置 `MEM` 才能读窗口，
   读完恢复 `0x0000`。这是该分支**首次在真机**跑到。
2. 「无设备优雅退出」——固件里把 LAN 设成 Disabled 时，`10ec:8168` 会
   **整颗从 PCIe 枚举里消失**（`init_log_1052a29f20a4239c.log`）：
   ```
   r8169: probe: begin (contract headers: regs/defs; chip table entries=56)
   r8169: probe: no Realtek Ethernet (class 02/00) on PCIe/ECAM
   ```
   探针不崩、不误判，打一行就退，启动继续。**固件能整颗隐藏设备**这个事实
   本身也值得记住：遇到"网卡不存在"先怀疑固件设置，别怀疑扫描器。

---

## 6. 只读纪律怎么保证的（可复核）

探针在 BAR 窗口上**全部是读**；对配置空间的写只有两处，且返回前都恢复原值：

1. `enumerate_bars()` 的尺寸探测：临时关 `Command.IO/MEM/BM` → 每个 BAR 写
   `0xFFFFFFFF` 读 mask → 写回原值 → 恢复 `Command`（与 `probe_bar0` 同一手法）。
2. `Command.MSE`：仅当固件没开时临时置 `0x0002`，收尾无条件写回原 `cmd`。

其余边界：

- `IntrStatus`（W1C）只回显不清除；
- `PHYAR / CSIAR / ERIAR / OCPAR / EPHYAR / EFUSEAR / GPHY_OCP` **只读窗口寄存器本身，
  不写 FLAG**，不发起任何 ERI / CSI / OCP / PHY 间接访问；
- `FuncForceEvent` 只读不写（它是写触发寄存器）；
- 读完立即 `unmap` 窗口与 ECAM，P1 台账不残留。

一个曾踩到的坑（已修，`65a414d`）：32 位 BAR 的尺寸在 64 位域里算 `~mask+1`，
高半区被补成 1，得到 `0xFFFFFFFF00000100` 被判非法。必须按 BAR 宽度计算。

---

## 7. 复现

```sh
# 1) 构建（源码内、g++，产物落仓库根）
cd kernel && make kernel_resources

# 2) 造 LpVice 镜像（boot.cfg 由 machine.json 覆写：r8169_probe=1）
cd ../real_mechain_test && ./scripts/build_sparrow_image.sh lpvice

# 3) 一轮实机实验（推 ESP → GRUB 一次性项 → 重启 → 等回来 → 拉日志）
SUDO_PASS_FILE=/tmp/pw ./scripts/run_experiment.sh lpvice --yes

# 4) 看日志
grep -a 'r8169' /mnt/huge_data/sparrowOS_logs/init_log_<hex>.log
```

TCG 侧（无 r8169 设备，只验证「无设备时优雅退出」与零回归）：

```sh
Tools/tcg-trace/tcg-trace.sh                       # SMP=6 / 4 / 8 → RESULT=KSHELL
# 想跑通「BAR0=I/O → 选第一个内存 BAR」路径，可临时给 QEMU 加 -device rtl8139
# （该设备 BAR0=I/O、BAR1=256B 内存，版面与 8168H 同类；自测用，不入库）
```

---

## 8. 设计方裁定（2026-11-04）

这两条是**先于代码**的硬边界，第二轮设计不得越过：

### 8.1 错误码：本设备一律 `SRC_LOC()`，不用 KURD

- 设备专属驱动（r8169）的**所有**错误一律 `loc_code_t` + `SRC_LOC()`
  （`src/include/abi/src_loc.h`：u64 = 路径 hash << 20 | 行号，0 = 成功，
  宿主端经 `srcloc.json` 还原 `path:line`），**不编排 KURD 拓扑**；
- 理由：KURD 是**跨子系统契约**（模块码/事件码/reason 由设计方编排，宪法 §3.2）。
  网卡目前还没有稳定的通用设备模型，此刻给单一型号编排 KURD，等于把
  RTL8168H 的临时语义钉进全局错误树；将来真要升级，也要等
  「稳定的通用网卡设备模型」成形再谈；
- 与既有先例一致：`kernel_mmu` / `page_frame_state_mgr` / `panic_prepare` /
  `init_v4_adopt` 全是 `loc_code_t` + `SRC_LOC()`（见 `src_loc.h` 头注释的
  「开发期一边构思代码一边定义错误树既不人类友好、更 AI 友好」原话）；
- 落地纪律：失败点先 `init_printk` 打人话（带寄存器值与期望值），再
  `return SRC_LOC();`；上层收到非 0 直接 `init_fatal::halt(rc)`，不解释语义。

### 8.2 运行世界：继续在 `init.elf`

- 驱动留在 init 世界（与 e1000e 探针/`tx_hello` 同一侧），先不迁 `kernel.elf`；
- 影响：可用 `mmu_partition` 的 UC 映射、`page_allocator_v2`、`init_printk`、
  `init_fatal::halt`；**不引入**调度器/中断框架/`kpoolmemmgr`。

---

## 9. 第二轮未决项（等设计方拍板）

1. **复位契约**：`ChipCmd.CmdReset` 的置位/等待判据（等 `CmdReset` 自清？
   超时多少？），以及复位后 `Cfg9346` 解锁/改配置/锁回的临界区纪律。
2. **DMA 环分配**：描述符环内存从哪来（init 的 `page_allocator_v2`），
   对齐要求（Linux 用 `dma_alloc_coherent` 天然页对齐），以及 IOMMU/DMAR
   是否需要先关。
3. **范围**：第二轮只做 TX 单帧（最小可证伪）还是 TX+RX 轮询一起？
4. **PHY 间接访问何时开放**：ERI/OCP/EPHYAR 目前严格禁写；读 PHY 寄存器
   （链路自协商能力、PHY ID）需要先定间接访问的写法与超时。
