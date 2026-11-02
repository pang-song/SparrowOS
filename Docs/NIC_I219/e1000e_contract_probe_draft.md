# e1000e 硬件契约探针（第一跳）— draft

> 状态：**draft**。编译通过；真机 I219 已跑出 `verdict PASS`（2026-11-02，
> `init_log_1fb7c873fb17ed72`），但当时 `STATUS.LU=0`（链路未起），
> 1000/full 的链路判定只走到 SKIP。QEMU/TCG 另用 `-device e1000e`（82574L）
> 跑通了 LU=1 的完整路径。升级为 spec 的条件：真机在 link-up 状态下再跑一次，
> 且至少一次冷启动复现。
>
> 设计方 2026-11-02 定：第一跳只移植硬件契约（寄存器 + TX/RX 描述符），
> 不做队列/DMA/中断；探针挂在 `init_leave_with_log()` 的业务总线上，
> 输出进 ring_log，再由 sink 落成 `init_log_<salt>.txt`。

---

## 1. 这一跳做了什么

| 类别 | 内容 |
|---|---|
| 寄存器偏移 | `e1000e::regs::*`，从 Linux `e1000e/regs.h` 逐条移植（BAR0 内偏移） |
| 位定义 / 器件 ID / NVM 常量 | `e1000e::defs::*` + `e1000e::dev_id::*`，从 `defines.h` / `hw.h` 移植 |
| TX/RX 描述符 | `e1000e::desc::tx_desc` / `rx_desc_extended` / `rx_desc_packet_split` / `context_desc` / `data_desc`，尺寸与关键偏移由 `static_assert` 钉死 |
| 探针 | `e1000e_probe(mmu_partition&)`：PCI 找设备 → BAR0 映射 → 只读 dump → 契约自检 |

### 文件

```
src/include/init/core_hardwares/e1000e/
├── e1000e_regs.h      # BAR0 寄存器偏移（299 行，含 static_assert）
├── e1000e_defs.h      # 525 条位定义/NVM 常量 + 器件 ID（679 行）
├── e1000e_desc.h      # 16B/32B 描述符，packed + static_assert
└── e1000e_probe.h     # 探针入口声明
src/init/core_hardwares/e1000e_probe.cpp   # 探针实现（ACPI MCFG/ECAM + P1 UC 映射）
```

移植纪律：

- 名字只去掉 `E1000_` 前缀（器件 ID 保留完整 `E1000_DEV_ID_*`），
  任何一条都能在 Linux 源里直接 grep 对拍；
- 表达式原样保留（别名、掩码、移位不做数值化简）；
- 不链 Linux 内核头/宏；`__le*`/`u8` 改成 `uint*_t`；
- 不裁剪“暂时用不到”的寄存器/位——裁剪会让后人分不清“没有”还是“漏了”。

### 1.1 PCIe 访问路径：ECAM，不是 CF8/CFC

设计方 2026-11-02 纠正：**e1000e 是 PCIe 设备，配置空间应走 MMIO 的 ECAM**，
不是 legacy I/O 口的 CF8/CFC。第一版探针曾用 CF8/CFC 抄近路（rowhammer 读
D0:F0 的先例），已废弃。

现在：

- ACPI `MCFG` → ECAM 的扫描复用 `nvme::scan_pcie_class`（与 NVMe 找盘同一份实现）；
- `pci_scan_filter` 传 class 02/00、vendor 0x8086、BAR0 兜底 128 KiB；
- BAR0 与 ECAM 都是 P1 的 UC 映射，探针结束全部 `unmap`；
- 设备寄存器（CTRL/RCTL/TX/RX…）本来就是 BAR0 MMIO，这一点没有变化。

`scan_pcie_nvme` 保留为 01/08 的薄包装，NVMe 侧行为不变。

## 2. 怎么开

`/boot.cfg` 两个键都要开：

```json
"init.leave_with_log": 1,
"init.leave_with_log.e1000e_probe": 1
```

- `init.leave_with_log=1` 是外层总线：探针代码在 `init_leave_with_log()` 里；
- `init.leave_with_log.e1000e_probe=1` 是探针自己的总闸，默认 0；
- `init.leave_with_log.target_partition_uuid` **可以留空**：探针在 uuid 检查之前跑，
  没有目标卷也能把结果打到 ring/UART。之后函数会打印“target uuid 为空，跳过”
  并返回，不影响启动。

CI/临时镜像可以用：

```bash
python3 Tools/kshell-ci/initramfs_patch_bootcfg.py \
  initramfs.img /tmp/initramfs.probe.img \
  --set init.leave_with_log=1 \
  --set init.leave_with_log.e1000e_probe=1
```

## 3. 日志长什么样

关键行（前缀 `[INIT]` 由 init_printk 统一加）：

```
e1000e: probe: begin (contract headers: regs/defs/desc)
e1000e: desc sizeof: tx=16 rx_ext=16 rx_ps=32 ctx=16 data=16 (static_assert locked)
e1000e: pci 00:1f.6 id=8086:550b rev=...
e1000e: device id matches dev_id::E1000_DEV_ID_PCH_MTP_I219_V18 (0x550b)
e1000e: BAR0 pa=0x88300000 bytes=0x20000 32-bit ...
e1000e: baseline: firmware-left register values (not silicon reset defaults)
e1000e:   BAR0+0x00000 CTRL     = 0x...
...
e1000e: decode STATUS: lu=1 fd=1 speed=1000 ...
e1000e: decode RCTL: en=... bam=... lpe=... secrc=... bsex=... bsize=...
e1000e: decode RAH0/RAL0: av=1 asel=0x0 mac=40:c2:ba:4c:cb:64
e1000e: check RAH0.AV + unicast MAC      PASS  AV=1, MAC is a valid unicast
e1000e: check CTRL reset bits clear      PASS  RST=0, PHY_RST=0
e1000e: check STATUS link/speed          PASS  LU=1 speed=1000 full-duplex
e1000e: check ring alignment             SKIP  RDLEN=0 and TDLEN=0 (no firmware ring)
e1000e: probe: verdict PASS (3 pass / 0 fail / 1 skip)
```

判定项只做“与具体板子无关”的检查：

1. `RAH0.AV=1` 且 RAL0/RAH0 拼出的 MAC 是合法单播；
2. `CTRL.RST=0`、`CTRL.PHY_RST=0`（MAC 不在复位中，基线才可信）；
3. `STATUS.LU=1` 时速度字段不是 reserved；没插线则 SKIP；
4. 若 UEFI 留了环：base 至少 16B 对齐、len 是 128B 的倍数；环全 0 则 SKIP。
   这是保守 sanity check；e1000e 驱动自己分配时会把 ring size `ALIGN` 到 4KB，
   并用 `dma_alloc_coherent` 拿页对齐基址。

`EECD.PRES` 只打印、不判定：I219 的 NVM/Flash 是 PCH 共享的，不同板子可能为 0。

### 3.1 对齐契约（以 e1000e Linux 源码为准）

> ⚠ **I210/I211 不是 e1000e**：它们走 `igb` 驱动，寄存器模型和实现对不上。
> 具体证据：① `RDBAL(0)` 在 e1000e `regs.h` 是 `0x02800`，在 I210 数据手册是
> `0xC000 + 0x40*n`；② e1000e `hw.h` 的器件 ID 表里是 I219 系列，没有 I210。
> I210 只能当“邻居参考”，不能拿它的 128B/0xC000 口径套 e1000e。
> 以下全部来自 e1000e 源码（2026-11-02 从
> `git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/plain/drivers/net/ethernet/intel/e1000e/`
> 取的 master 快照）。

| 对象 | e1000e 的实现/要求 | 出处 |
|---|---|---|
| descriptor 条目 | 16B；packet split 32B | `hw.h` / `e1000e_desc.h` static_assert |
| ring 内存分配 | `ring->size = ALIGN(count * desc_size, 4096)`；`dma_alloc_coherent` → 4KB 基址 | `netdev.c` `e1000e_setup_tx_resources()` / `e1000e_setup_rx_resources()` |
| ring 长度 | `tdlen = count * 16`；`rdlen = count * 16`（extended）或 `* 32`（packet split）；默认 count=256 | `netdev.c` `e1000_configure_tx()` / `e1000_configure_rx()`；`e1000.h` `E1000_DEFAULT_TXD/RXD` |
| **packet buffer 地址** | **无显式对齐检查**；RX `__netdev_alloc_skb_ip_align` + `dma_map_single(skb->data)`；TX `dma_map_single(skb->data + offset)` | `netdev.c` `e1000_alloc_rx_buffers()` / `e1000_tx_map()` |
| RX 头空间 | `NET_IP_ALIGN` 预留 2B | `__netdev_alloc_skb_ip_align` |
| packet split 头缓冲 | `rx_ps_bsize0 = 128` | `e1000_sw_init()` |

结论：

- **包缓冲区地址没有 16B/128B 硬性对齐**；源码里只有 `skb->data` 的
  `NET_IP_ALIGN` 预留，目的是让 IP 头 4B 对齐，不是 DMA 对齐。
  64B cacheline 对齐是我们自己的性能选择，源码没有强制。
- **ring 内存按 4KB 对齐**（`ALIGN(...,4096)` + coherent alloc），不是 I210 的
  128B；我们自己的分配直接镜像 4KB。
- descriptor count 取 8 的倍数（16B 描述符）即可保证 `count * 16` 是 128B 倍数；
  e1000e 默认 256，正好 4KB。
- RX buffer 大小：`e1000_set_rx_buffer_len()` 在 `max_frame <= 2048` 时选 2048，
  否则 4096；`e1000_setup_rctl()` 把它映射成 `RCTL.BSIZE`（默认 1500 MTU
  走 `E1000_RCTL_SZ_2048`）。E1 先固定 2048，巨帧另开实验。
- I210 数据手册里“RDBA 16B / 128B”“NSE 2B”“header buffer DD”等说法，
  在 e1000e 源码里没有对应的强制检查；**不要把它们写成 e1000e 的契约**。
  等我们真的实现 packet split / NSE 时，再按 e1000e 源码和真机行为单独验证。

## 4. 安全边界

- **不写 MAC 寄存器**：不 reset、不启动 RX/TX、不碰中断/DMA。
- PCI 配置空间只做 BAR0 尺寸探测：临时清 `IO/MEM/BusMaster` → 写全 1 读掩码 →
  原样恢复 BAR 与 Command。属于 bring-up 语境，与 `nvme_pci_scan.cpp` 同法。
- **统计寄存器故意不读**：`0x04000..0x04124` 是 R/clr，读一次就清零。
- `ICR` 也是 R/clr，放在 dump 最后读并标注；探针不依赖它。
- 读完立即 `mmio.unmap()`，P1 台账不残留。

## 5. 真机验证清单

### 5.0 真机证据（2026-11-02，PSLaptop I219-V18）

- 原始 LWL1 落盘：`/mnt/huge_data/init_log_1fb7c873fb17ed72.txt`
  （21:56，records=319，mileage=27824）
- 解码文本：`/mnt/huge_data/sparrowOS_logs/init_log_1fb7c873fb17ed72.log`

关键行（原文）：

```
e1000e: PCIe 0:31.6: id=8086:550b cmd=0x0006
        BAR0 pa=0x88300000 bytes=0x20000
e1000e: pci 00:1f.6 id=8086:550b rev=20 class=0200 cmd=0x0006
        status=0x0010 subsys=17aa:382b
e1000e: device id matches dev_id::E1000_DEV_ID_PCH_MTP_I219_V18 (0x550b)
e1000e: decode STATUS: lu=0 fd=0 speed=1000 txoff=0
        lan_init_done=0 phyra=0 gio_master=1
e1000e: decode RCTL: en=0 bam=0 ...（全 0）
e1000e: decode TCTL: en=0 psp=1 rtlc=0 mulr=1 ct=15 cold=63
e1000e: decode TIPG: ipgt=8 ipgr1=8 ipgr2=9 (raw=0x00902008)
e1000e: decode PBA=0x0006001a (rxa=0x001a txa=0x0006) PBS=0x00000020
e1000e: rings: RX base=0x5ee6d000 len=0x0 | TX base=0x5ee72000 len=0x0
e1000e: decode RAH0/RAL0: av=1 asel=0x0 mac=40:c2:ba:4c:cb:64
e1000e: check RAH0.AV + unicast MAC   PASS
e1000e: MAC matches recorded PSLaptop MAC 40:c2:ba:4c:cb:64
e1000e: check STATUS link/speed       SKIP  LU=0 (no link)
e1000e: probe: verdict PASS (2 pass / 0 fail / 2 skip)
```

判读：

| 事实 | 含义 |
|---|---|
| `id=8086:550b`、`BAR0 0x88300000/128K` | ECAM 扫描、BAR0 探测在真机上正确；与 Linux `lspci` 的 00:1f.6 一致 |
| `RAH0.AV=1`、MAC `40:c2:ba:4c:cb:64` | RAR0 在 init 阶段已经有效，且与 `ip link` 一致——偏移/字节序契约通过 |
| `STATUS=0x40080080` | `PCIM_STATE=1`、`GIO_MASTER=1`、SPEED=1000、`LU=0`、`LAN_INIT_DONE=0`：设备仍在固件/管理态，PHY 链路未起 |
| `CTRL=0x00100240` | `SLU=1`、SPEED=1000、`RST=0`、`PHY_RST=0`；已置 link-up 但 PHY 还没给出 LU |
| `RCTL=0`、`TCTL.EN=0` | MAC 未开收/发；UEFI 只留了 RDBAL/TDBAL 基址，RDLEN/TDLEN=0 |
| `PBA=0x0006001a` | RX 26KB / TX 6KB；后面开 9K 巨帧时必须重算 PBA |
| `TIPG=8/8/9` | 真机 IPGR2=9（QEMU 82574L 是 6）；记录为基线，不据此判定 |
| `EECD.PRES=0` | I219 走 PCH 共享 Flash，PRES 不置位；不要拿它当“NVM 不存在” |

结论：**硬件契约头在真机上对上了**（MAC/AV、BAR0、寄存器偏移、TX/RX 描述符
尺寸），但这次日志没有验证 link-up 路径。下一跳 E1 必须先处理
“MAC 还在固件/管理态、LU=0”这个真实起点——不能假设 init 阶段链路已就绪。

### 5.0.1 TCG 证据（2026-11-02）

QEMU 里加 `-device e1000e`（82574L，id `8086:10d3`），探针走同一份 ECAM 代码：

```
e1000e: PCIe 0:4.0: id=8086:10d3 cmd=0x0007 BAR0 pa=0x81060000 bytes=0x20000
e1000e: decode STATUS: lu=1 fd=1 speed=1000 ...
e1000e: decode TIPG: ipgt=8 ipgr1=8 ipgr2=6 (raw=0x00602008)
e1000e: decode RAH0/RAL0: av=1 asel=0x0 mac=52:54:00:12:34:57
e1000e: probe: verdict PASS (3 pass / 0 fail / 1 skip)
```

`sink rc=0`、`RESULT=KSHELL`。这证明 ECAM 扫描、BAR0 映射、寄存器 dump、
MAC 提取和 verdict 逻辑都能在真实 QEMU 设备模型上走通；剩下的是 I219 的
真机数值对账。另有一次 TCG 命中已知的 AP bringup iret 竞态
（`[panic] cpu=5 WINNER FILLED ... rip=0x70d`），与探针无关，重跑即 KSHELL。

### 5.1 真机步骤

1. `make kernel_resources`（g++，产物落源码根）；
2. 按 §2 打开两个键，装到 PSLaptop；
3. 冷启动，抓串口或等 sink 落盘后读 `init_log_<salt>.txt`；
4. 对账：
   - MAC 是否等于 `ip link` 里的 `40:c2:ba:4c:cb:64`；
   - `STATUS` 是否为 `LU=1 speed=1000 full-duplex`；
   - `RCTL/TCTL` 的 EN/BAM 等位是否与 UEFI 留下的状态自洽；
   - `verdict` 是否 PASS；
5. 把“已知基线”记进本文件（日期 + 机器 + 日志文件名），作为下一跳的对照。

## 6. 下一跳（E1）的边界

> 2026-11-02 更新：E1 的第一刀（单队列 TX + RX 环预分配）已落地，
> 设计/接口/TCG 证据见 `Docs/NIC_I219/e1000e_controller_draft.md`。
> 下面保留当时定的边界，作为该 draft 的上游约束。

- 把“映射 / 日志 / 时间”抽成 `e1000e::platform`（对照 `nvme_platform.h`），
  让 init.elf（P1 + init_printk）和将来的 kernel.elf 共用驱动核心；
- 队列：单队列、轮询、无 MSI-X；TX legacy descriptor（EOP|IFCS|RS），
  RX extended descriptor；先 1500，再 9K（LPE/SECRC/BSEX + PBA 重算）；
- 过滤器：`RAL0/RAH0 + AV=1`、`RCTL.BAM=1`；单播正式路径，广播兜底；
- 只有把 E1 的 TX/RX 跑通，才谈 MSI-X / 多队列 / SpDB 流。
  （当前 TX 已跑通；RX 只完成环/缓冲区预分配，接收 API 留白。）

## 7. 相关

- 对端（LpVice）目录：`/opt/sparrowos/`（MTU 工具 + 拓扑/协议快照 +
  `spdb-hello-recv` / `spdb-hello-arm` 收包与两侧对账工具，用法见其
  `docs/hello-rx.md`）；
- 内核仓协议真值：`Docs/ravenfs/spdb_roadmap.md`；
- I219 的 init→shutdown 生命周期（按 `ich8lan.c` 逐条翻译）：
  `Docs/NIC_I219/e1000e_pch_lifecycle_draft.md`；
- 数据手册：`Docs/NIC_I219/Intel-Ethernet-Connection-I219_Datasheet_2015.pdf`；
- Linux 参考：`drivers/net/ethernet/intel/e1000e/{regs.h,defines.h,hw.h}`。
