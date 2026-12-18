# e1000e 单队列控制器（init.elf 原型）— 设计草案

> 状态：**draft**（未过真机冷却，不承诺长期稳定）
> 日期：2026-11-02
> 范围：`init.elf` 里的 e1000e 控制器原型；QEMU TCG 已跑通第一帧 TX。
> 契约来源：Linux `drivers/net/ethernet/intel/e1000e/`（master 2026-11-02 快照）。
> **I210/I211 属于 `igb` 家族，不是 e1000e；本文不拿 I210 数据手册当契约。**

## 1. 设计方拍板的规格

| 项 | 决定 |
|---|---|
| 队列 | 只做一对 TX/RX（queue 0） |
| 中断 | 不做；IMS 全屏蔽 |
| TX 完成 | 轮询描述符 `upper.status.DD` |
| TX entry 数 | 256 |
| RX entry 数 | 256 |
| RX 接收 | **留白**：环/描述符/每 entry 缓冲区就绪，但 `RCTL.EN=0`，无 receive API |
| 第一帧 | dst=`ff:ff:ff:ff:ff:ff`，src=本机 MAC，EtherType=`0x88B5`，payload=`"Hello,World"` |
| 验证档位 | QEMU TCG（KVM 复用同一虚拟设备，不单独测） |

`256` 与 Linux e1000e 默认值一致。默认/范围：

```c
E1000_DEFAULT_TXD = 256;  E1000_MIN_TXD = 64;  E1000_MAX_TXD = 4096;
E1000_DEFAULT_RXD = 256;  E1000_MIN_RXD = 64;  E1000_MAX_RXD = 4096;
```

16B 描述符 × 256 = 4096B，正好是 128B 的整数倍；按 e1000e 的
`ALIGN(ring->size, 4096)` 分配 4KiB。以后调 4096 只改常量。

## 2. 类与接口

```cpp
namespace e1000e {

class controller {
public:
    result init(platform& host, const pci_device& device);
    void   shutdown();                                   // 幂等

    const uint8_t* mac() const;
    bool ready() const;
    bool rx_armed() const;                               // 环就绪；RCTL.EN 仍为 0

    result send_frame(const void* frame, uint16_t length,
                      uint32_t timeout_us = 100'000);
};

}
```

`send_frame` 契约：

- `frame` 是完整 Ethernet II 帧：`dst[6] + src[6] + ethertype[2] + payload`；
- `length` 不含 FCS；描述符置 `IFCS`，由硬件追加 FCS；
- 长度上限 2048B（标准帧；巨帧不在本版）；
- 小于 60B（不含 FCS）由 `TCTL.PSP=1` 补齐；
- **同步**：返回 `ok` 时该描述符已 DD，entry 的 TX 缓冲区可复用；
- 驱动不解析 EtherType，不做 VLAN/TSO/校验和卸载。

错误用小型 `status` + `stage`：

```cpp
enum class status : uint8_t {
    ok, invalid_param, not_found, no_resource, no_mac,
    not_ready, too_large, timeout, hardware_fault,
};
enum class stage : uint8_t {
    none, pci_enable, bar_map, mac_read, quiesce,
    tx_alloc, rx_alloc, tx_setup, rx_setup, tx_send, shutdown,
};
```

## 3. 内存布局

全部经 `e1000e::platform::dma_alloc`：物理连续、CPU 可访问、全零、按页对齐。

| 区域 | 大小 | 说明 |
|---|---|---|
| TX ring | 256 × 16B = 4096B，分配 4096B | TDBAL/TDBAH 基址 4KiB 对齐；TDLEN=4096 |
| TX buffers | 256 × 2048B = 512KiB | 每 entry 一块；`send_frame` 拷入 |
| RX ring | 256 × 16B = 4096B，分配 4096B | extended descriptor |
| RX buffers | 256 × (2048B + 2B) = 512KiB + 512B | 每 entry 一块；+2B 是 `NET_IP_ALIGN` |

- TX 2048B 覆盖标准以太网帧（含 VLAN 1522B）。巨帧后续另开实验。
- RX 的 +2B 只为让 IP 头落 4B 边界，**不是 DMA 硬件对齐要求**。
- `descriptor.buffer_addr` 没有 16B/128B 对齐要求；e1000e 源码里 RX 用
  `__netdev_alloc_skb_ip_align` + `dma_map_single(skb->data)`，TX 用
  `dma_map_single(skb->data + offset)`，没有包缓冲区对齐检查。
- ring 基址按 4KiB 分配，镜像 e1000e 的 `ALIGN(count * desc_size, 4096)` +
  `dma_alloc_coherent`，不是 I210 的 128B/0xC000 口径。

## 4. init 顺序

`controller::init()` 先读 PCI device id 判定家族（`classify_pch_generation`），
再走两条不同的生命周期：

### 4.1 generic 家族（QEMU 82574L）

1. PCI Command：`MEM | BusMaster`；
2. UC 映射 BAR0；
3. 从 `RAL0/RAH0` 读 MAC，要求 `RAH0.AV=1` 且是合法单播，否则 `no_mac`；
4. 软静默：关 `TCTL.EN` / `RCTL.EN`，`IMC=~0`，读 `ICR` 清挂起，等 10ms；
5. 分配 TX/RX ring 与每 entry 缓冲区；
6. 写 `TDBAL/TDBAH/TDLEN/TDH/TDT`，`TCTL` 先不置 EN；
7. 写 `RFCTL.EXTEN`、`RDBAL/RDBAH/RDLEN/RDH/RDT`，`RCTL`（EN=0）；
8. `TCTL.EN=1`，TX 可用；RX 仍关闭。

**为什么 generic 不做完整 `CTRL.RST`**：82574L 上固件留下的状态足够干净，重写
ring/TCTL 即可发包；完整 reset 会牵出 NVM 重读、PHY 训练等真正属于 I219 的问题。
QEMU 的 `-device e1000e` 只有 82574L 一个模型，这条路径是 TCG 回归的基准。

### 4.2 pch 家族（真机 I219-LM 18，`8086:550b`）

完整生命周期按 Linux `ich8lan.c` 翻译，逐条出处与“刻意跳过什么”见
`e1000e_pch_lifecycle_draft.md`；代码在 `e1000e_pch_bringup.cpp`。摘要：

```
enable_pci_device (MEM+BM)
→ init_phy_workarounds (ULP disable / K1 / LANPHYPC / PHY reset)
→ reset_hw (IMC/RCTL/TCTL → CTRL.RST(+PHY_RST) → cfg_done → LAN_INIT_DONE
            → post_phy_reset → OEM bits → KABGTXD → DPG_EN)
→ read_mac (RAR0 after reset)
→ init_hw (initialize_hw_bits → K1 → RAR0 + SHRA → MTA → setup_link
           → TXDCTL writeback → GCR no-snoop → FFLT_DBG)
→ power_up_phy + setup_link (82577 copper setup → autoneg → link → FC)
→ allocate/program TX/RX rings
→ TCTL.EN + CTRL_EXT.DRV_LOAD
```

shutdown 走 `e1000e_down(reset=true)` + close 的次序：关 RX/TX → 10ms →
`IMC=~0` → `e1000_flush_desc_rings`（I219 环 hang workaround）→
`reset_hw` + `init_hw` → PHY 掉电 → **清零环基址/长度** → 交回 `DRV_LOAD`。
最后一步是自觉偏差：Linux 不复用这些 DMA 页，我们的 page_allocator 会，
所以必须在归还前把设备看到的环地址清掉。

## 5. QEMU TCG 证据（2026-11-03，3 轮生命周期）

设备模型：QEMU `-device e1000e`（82574L，`8086:10d3`），
`-netdev user,id=net0`，`-object filter-dump,...,file=e1000e_tx.pcap`。
boot.cfg 后补：`init.leave_with_log.e1000e_tx_hello=1`、`e1000e_probe=0`。

`e1000e_tx_hello` 现在强制走 **3 轮 init → hello → shutdown**，并在每轮之后
检查 `dma_alloc/dma_free` 与 `mmio_map/unmap` 是否配平。串口关键行：

```
e1000e: tx_hello: begin (3 cycles: init->hello->shutdown)
e1000e: family: generic (pci 8086:10d3, minimal bring-up)
e1000e: tx_hello: sent 25B dst=ff:ff:ff:ff:ff:ff src=52:54:00:12:34:56 ethertype=0x88b5 payload="Hello,World" (DD observed, frames_sent=1, cycle 1/3)
e1000e: tx_hello: cycle 1: done sent_ok=1 dma_alloc=4 dma_free=4 live_dma=0 mmio_map=1 mmio_unmap=1 live_mmio=0 BALANCED
e1000e: tx_hello: cycle 2: done sent_ok=1 dma_alloc=8 dma_free=8 live_dma=0 mmio_map=2 mmio_unmap=2 live_mmio=0 BALANCED
e1000e: tx_hello: cycle 3: done sent_ok=1 dma_alloc=12 dma_free=12 live_dma=0 mmio_map=3 mmio_unmap=3 live_mmio=0 BALANCED
e1000e: tx_hello: verdict PASS (3/3 cycles completed, live_dma=0 live_mmio=0)
```

> ⚠ `sent` 行保持 `tx_hello: sent … frames_sent=<n>` 的相邻顺序，轮次信息
> 只追加在 `frames_sent` 之后：LpVice 的 `spdb-hello-recv` 用
> `RE_SENT = r"tx_hello:\s+sent\s+… frames_sent=(\d+)"` 解析这行。
> 不要把 `cycle N:` 插到 `tx_hello:` 与 `sent` 之间——那会让对账工具
> 认为“init 侧没有成功发包记录”。

`filter-dump` pcap 里有 **3 条 25B 广播帧**，逐字节相同：

```
len 25
dst ff:ff:ff:ff:ff:ff
src 52:54:00:12:34:56
et  0x88b5
payload b'Hello,World'
```

TCG 末行：`RESULT=KSHELL`。TX 的 DD 由硬件回写，不是软件假装成功；
pcap 是 QEMU netdev 侧的独立证据。3 轮全 PASS 说明
`controller::init/shutdown` 在这颗设备模型上是幂等的，且没有 DMA/MMIO 泄漏。

> **I219 的 PCH 路径无法用 TCG 覆盖**：QEMU 的 e1000e 模型只有 82574L，
> 没有 I219（0x550a/0x550b）。PCH 生命周期的寄存器序列只能靠真机验证；
> 步骤与 Linux 出处见 `e1000e_pch_lifecycle_draft.md`，实机跑法在 §6.1。

### 5.1 TCG 的 AP 启动噪声与稳定跑法

2026-11-03 复测时发现：`SMP=6` 默认配置下，kernel 的 AP 启动偶发
`#PF/#GP`（如 `cpu=2 rip=0xffff800000056578 cr2=0x30000000fa`）。
关键证据：

- 每次 panic 之前，e1000e 的 `verdict PASS (3/3)` 都已经打印；
- **基线**（stock `virtio-net-pci` + `e1000e_tx_hello=0`，e1000e 代码完全不跑）
  在同一时段也是 2/5 次 PANIC，签名同为 AP `#PF/#GP`；
- 因此这是 kernel AP bringup 的既有 TCG 竞态，不是 NIC 生命周期引入的。

要得到确定性的 e1000e 回归结论，用 `SMP=1`（BSP 单核跑完 init，
不进入 AP bringup 竞态）：

```sh
SMP=1 dev_tools/tcg-trace/tcg-trace.sh --tag e1000e_lifecycle
# 连跑 3 次均 RESULT=KSHELL + verdict PASS + 3 条 pcap 帧
```

> 历史噪声：`cpu=4 rip=0xffff800000032907`、`cpu=1 rip=0x4de`、
> `cpu=2 rip=0xffff800000056578` 都属于同一类 AP 启动竞态；
> 与探针 draft 里记录的 `rip=0x70d` 同类。

## 6. 复现方法

### 6.0 TCG（generic 82574L）

1. `make kernel_resources`（g++，产物落源码根）；
2. 后补 `/boot.cfg`（只改副本）：
   ```sh
   python3 dev_tools/kshell-ci/initramfs_patch_bootcfg.py \
       initramfs.img initramfs.e1000e.img \
       --set init.leave_with_log.e1000e_tx_hello=1 \
       --set init.leave_with_log.e1000e_probe=0
   ```
3. 临时把 TCG 脚本的 `virtio-net-pci` 换成 `e1000e`，并挂
   `-object filter-dump,id=fd0,netdev=net0,file=/tmp/e1000e_tx.pcap`；
4. `SMP=1 dev_tools/tcg-trace/tcg-trace.sh --tag e1000e_lifecycle`
   （`SMP=1` 规避 §5.1 的 AP 启动噪声；`SMP=6` 也能跑，但 e1000e 结论
   要连同“panic 在 verdict 之后”一起判读）；
5. 串口看 3 条 `cycle N: done ... BALANCED` + `verdict PASS`；
   pcap 看 3 条广播/0x88b5/Hello,World。

> 临时的 QEMU 命令行改动只用于本次取证，不写进 `tcg-trace.sh` 的默认路径；
> 默认路径继续用 virtio-net，避免改变人类镜像的行为。

### 6.1 真机 I219（PSLaptop，8086:550b）

同一份 boot.cfg 即可；不需要任何“强制 pch”开关——device id 0x550b 会
自动命中 `pch_generation::mtp`。串口（或 `init_log_<salt>.log`）应看到：

```
e1000e: family: pch generation=11 (pci 8086:550b, ich8lan.c lifecycle)
e1000e: pch: reset_hw done (do_phy_reset=1 ...)
e1000e: pch: PHY id=0x015400a0 revision=... type=9 (i217=9 ...)
e1000e: pch: MAC <real-mac> (RAR0.AV=1 after reset)
e1000e: pch: ready (link=1 speed=1000 duplex=2) ...
e1000e: tx_hello: cycle N: done sent_ok=1 ... BALANCED
e1000e: tx_hello: verdict PASS (3/3 cycles completed, ...)
```

判读要点：

| 现象 | 含义 |
|---|---|
| `generation=11`（mtp） | device id 分档正确 |
| `do_phy_reset=1` | FWSM.RSPCIPHY 置位，ME 没有阻止 PHY 复位 |
| `PHY id=0x015400a0 type=9` | I217 集成 PHY 可访问，分页/MDIC 契约通过 |
| `link=1` / `STATUS.LU=1` | PHY autoneg 完成；没插线时 `link=0` 属预期 |
| `sent_ok=1`（DD） | MAC 真的把帧交给了 PHY；pcap 端由 LpVice 对账 |
| `BALANCED` ×3 | 三轮 init/shutdown 无 DMA/MMIO 泄漏 |

若 `link=0`：检查网线/对端；若 `PHY id` 为 0：看前一行是否
`LANPHYPC toggle blocked by ME/SOL`，那是 manageability 独占 PHY，
不是本驱动的 bug。

## 7. 留白 / 下一跳

1. **RX 消费**：实现 `receive()`（轮询 RDH/DD、取 length、回收 RDT），
   然后才置 `RCTL.EN=1`；当前 Ring 已挂好，只差消费逻辑。
2. **真机 I219 验证**：PCH 生命周期已按 `ich8lan.c` 落地，但 QEMU 没有
   I219 模型；需要在 PSLaptop 上跑一次 3 轮循环，并观察 `link=1` / DD /
   LpVice pcap 对账。若失败，按 §6.1 的判读表定位。
3. **NVM/Flash 子系统**：MAC 备份、校验和、LED 扩展配置（`sw_lcd_config`）、
   EEE 广告、PBA 字符串目前显式跳过；它们不阻塞数据面，但要在 PCH 生命周期
   升级为 spec 之前补齐或书面确认“永不做”。
4. **中断/MSI-X/多队列/RSS**：等单队列轮询稳定、真机 TX/RX 都跑通再谈。
5. **巨帧**：`RCTL.LPE/BSEX` + `PBA` 重平衡；当前 `PBA=0x0006001a` 的 RX/TX
   配比不适合 9K。
6. **SpDB 帧协议**：EtherType 与流型已有基调，帧头/分片/可靠性仍按
   `Docs/ravenfs/spdb_roadmap.md` 的纪律，不提前设计。

## 8. 相关

- 硬件契约与探针证据：`Docs/NIC_I219/e1000e_contract_probe_draft.md`
- **I219/PCH 生命周期逐条出处与跳过项**：`Docs/NIC_I219/e1000e_pch_lifecycle_draft.md`
- SpDB 排期：`Docs/ravenfs/spdb_roadmap.md`
- 对端收包与对账（LpVice）：`/opt/sparrowos/bin/spdb-hello-recv`、
  `spdb-hello-arm`；帧的逐字节形状与对账清单见
  `/opt/sparrowos/docs/hello-rx.md`（快照，冲突时以本仓 `e1000e_tx_hello.h` 为准）
- 源码头：`src/include/init/core_hardwares/e1000e/`
  - `e1000e_regs.h` / `e1000e_defs.h` / `e1000e_desc.h`
  - `e1000e_platform.h` / `e1000e_controller.h` / `e1000e_init_env.h`
  - `e1000e_tx_hello.h`
- 实现：
  - `src/init/core_hardwares/e1000e_controller.cpp`（家族判定 + generic 路径）
  - `src/init/core_hardwares/e1000e_pch_bringup.cpp`（I219/PCH 生命周期）
  - `src/init/core_hardwares/e1000e_{init_env,tx_hello}.cpp`
