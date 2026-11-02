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

1. PCI Command：`MEM | BusMaster`；
2. UC 映射 BAR0；
3. 从 `RAL0/RAH0` 读 MAC，要求 `RAH0.AV=1` 且是合法单播，否则 `no_mac`；
4. 软静默：关 `TCTL.EN` / `RCTL.EN`，`IMC=~0`，读 `ICR` 清挂起，等 10ms；
5. 分配 TX/RX ring 与每 entry 缓冲区；
6. 写 `TDBAL/TDBAH/TDLEN/TDH/TDT`，`TCTL` 先不置 EN；
7. 写 `RFCTL.EXTEN`、`RDBAL/RDBAH/RDLEN/RDH/RDT`，`RCTL`（EN=0）；
8. `TCTL.EN=1`，TX 可用；RX 仍关闭。

**为什么不做完整 `CTRL.RST`**：QEMU 上固件留下的状态足够干净，重写 ring/TCTL
即可发包；完整 reset 会牵出 NVM 重读、PHY 训练、PCH manageability，属于
实体机 I219 bring-up 的下一轮。本版只保证 QEMU（以及固件已把 MAC 交给 OS 的
机器）上工作；真机 `PCIM_STATE=1`、`LAN_INIT_DONE=0`、`LU=0` 的问题没有在本版
伪装解决。

## 5. QEMU TCG 证据（2026-11-02）

设备模型：QEMU 11.1.3 `-device e1000e`（82574L，`8086:10d3`），
`-netdev user,id=net0`，`-object filter-dump,...,file=e1000e_tx.pcap`。
boot.cfg 后补：`init.leave_with_log.e1000e_tx_hello=1`、`e1000e_probe=0`。

串口关键行：

```
e1000e: tx_hello: device 00:03.0 bar0=0x81060000/0x20000
e1000e: MAC 52:54:00:12:34:56 (RAH0.AV=1)
e1000e: TX: 256 entries, ring pa=0x2e2e000 bytes=0x1000 (alloc=0x1000), buffers pa=0x2e2f000 bytes=0x80000
e1000e: RX: 256 entries, ring pa=0x2eaf000 bytes=0x1000 (alloc=0x1000), buffers pa=0x2eb0000 bytes=0x80200 stride=2050 headroom=2
e1000e: TX setup: TDBAL=0x02e2e000 TDBAH=0x00000000 TDLEN=0x1000 TCTL=0x0103f0f8 (EN=0)
e1000e: RX setup: RDBAL=0x02eaf000 RDBAH=0x00000000 RDLEN=0x1000 RDT=255 RCTL=0x04008000 (EN=0, receive API intentionally absent)
e1000e: ready: TX 256 entries enabled, RX 256 entries armed (RCTL.EN=0); no interrupts, TX polled
e1000e: tx_hello: sent 25B dst=ff:ff:ff:ff:ff:ff src=52:54:00:12:34:56 ethertype=0x88b5 payload="Hello,World" (DD observed, frames_sent=1)
```

`filter-dump` pcap 只有一条记录，逐字节对拍：

```
len 25
dst ff:ff:ff:ff:ff:ff
src 52:54:00:12:34:56
et  0x88b5
payload b'Hello,World'
```

TCG 末行：`RESULT=KSHELL`（6s）。TX 的 DD 由硬件回写，不是软件假装成功；
pcap 是 QEMU netdev 侧的独立证据。

> 256 首跑曾命中一次 AP bringup `#PF`（`cpu=4 WINNER FILLED
> rip=0xffff800000032907`）；同配置连跑 3 次均 `RESULT=KSHELL`，e1000e
> 日志与 pcap 每次一致。判为 TCG AP 启动竞态噪声，不是 256-entry 环导致；
> 与探针 draft 里记录的 `rip=0x70d` 同类。

第二次把 `e1000e_probe=1` 与 `e1000e_tx_hello=1` 同时打开（验证探针改用
`e1000e::init_platform` 后行为未变）：

```
e1000e: check RAH0.AV + unicast MAC        PASS  AV=1, MAC is a valid unicast
e1000e: check CTRL reset bits clear        PASS  RST=0, PHY_RST=0
e1000e: check STATUS link/speed            PASS  LU=1 speed=1000 full-duplex
e1000e: check ring alignment               SKIP  RDLEN=0 and TDLEN=0 (no firmware ring)
e1000e: probe: verdict PASS (3 pass / 0 fail / 1 skip)
...
e1000e: tx_hello: sent 25B ... (DD observed, frames_sent=1)
```

pcap 同样只有一条 25B 记录，字段与上表一致。

## 6. 复现方法

1. `make kernel_resources`（g++，产物落源码根）；
2. 后补 `/boot.cfg`（只改副本）：
   ```sh
   python3 Tools/kshell-ci/initramfs_patch_bootcfg.py \
       initramfs.img initramfs.e1000e.img \
       --set init.leave_with_log.e1000e_tx_hello=1 \
       --set init.leave_with_log.e1000e_probe=0
   ```
3. 临时把 TCG 脚本的 `virtio-net-pci` 换成 `e1000e`，并挂
   `-object filter-dump,id=fd0,netdev=net0,file=/tmp/e1000e_tx.pcap`；
4. `Tools/tcg-trace/tcg-trace.sh --tag e1000e_tx_hello`；
5. 串口看 `sent 25B ... DD observed`，pcap 看广播/0x88b5/Hello,World。

> 临时的 QEMU 命令行改动只用于本次取证，不写进 `tcg-trace.sh` 的默认路径；
> 默认路径继续用 virtio-net，避免改变人类镜像的行为。

## 7. 留白 / 下一跳

1. **RX 消费**：实现 `receive()`（轮询 RDH/DD、取 length、回收 RDT），
   然后才置 `RCTL.EN=1`；当前 Ring 已挂好，只差消费逻辑。
2. **真机 I219**：`CTRL.RST`/PHY/链路训练、NVM/flashless shadow-RAM、
   `LAN_INIT_DONE`、manageability/PBA 重配；真机 `LU=0` 时不能假设能发。
3. **中断/MSI-X/多队列/RSS**：等单队列轮询稳定、真机 TX/RX 都跑通再谈。
4. **巨帧**：`RCTL.LPE/BSEX` + `PBA` 重平衡；当前 `PBA=0x0006001a` 的 RX/TX
   配比不适合 9K。
5. **SpDB 帧协议**：EtherType 与流型已有基调，帧头/分片/可靠性仍按
   `Docs/ravenfs/spdb_roadmap.md` 的纪律，不提前设计。

## 8. 相关

- 硬件契约与探针证据：`Docs/NIC_I219/e1000e_contract_probe_draft.md`
- SpDB 排期：`Docs/ravenfs/spdb_roadmap.md`
- 源码头：`src/include/init/core_hardwares/e1000e/`
  - `e1000e_regs.h` / `e1000e_defs.h` / `e1000e_desc.h`
  - `e1000e_platform.h` / `e1000e_controller.h` / `e1000e_init_env.h`
  - `e1000e_tx_hello.h`
- 实现：`src/init/core_hardwares/e1000e_{controller,init_env,tx_hello}.cpp`
