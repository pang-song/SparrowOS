# r8169 kshell 命令设计草案（第一跳：poll_test）

> 状态：**draft**（未编译、未上机；设计方审定前不动代码）
> 日期：2026-11-08
> 关联：`rx_delivery_draft.md` §0.1 / §2.2 / §2.4、`open_mechanisms_draft.md` Q7、
>       `rx_first_hop_draft.md` §3/§4/§8、`interrupt_sources_draft.md`
> 机器事实：`real_mechain_test/logs/2026-11-08_kshell_log_metal_fail_analysis.md`
> （kernel kshell 首次实机落盘）、`real_mechain_test/docs/r8169_irq_surface_lpvice.md`
> （BDF / BAR / MSI-X 实测）。本文只写机制，**不写真机 MAC / 物理地址 / IP**。

---

## 0. 一句话

在 **kernel.elf 的 kshell** 里加一个 `r8169` 顶层命令，第一跳只有
`poll_test <BDF>` 一个子命令：按 BDF 定位设备 → 全链路初始化 →
轮询 TX/RX 巨帧 → MAC/PHY 下线 → 打印可判读的 verdict。

它不是最终驱动，而是**把 init.elf 已经跑通的轮询路径搬进 kernel.elf 世界**
的冒烟与地基：先证明「运行时内核能碰这颗网卡」，再谈中断 / NAPI / SpDB。

---

## 1. 边界

| 做 | 不做 |
|---|---|
| `r8169 poll_test [seg:]bus:dev.func` | 中断、MSI/MSI-X、ISR、NAPI、worker |
| BDF 定位 + PCI Command/BAR 读取与恢复 | 常驻驱动生命周期（open/close/重配 MTU） |
| BAR 映射（UC）、bus master、DMA 分配 | 多队列、RSS、TSO、TX 校验和、VLAN 插入、SG |
| PHY 固件播放、软复位、自协商、等链路 | 协议栈 / SpDB 子类型分发 / kshell 以太网前端 |
| RX 环 + 256×16 KiB 缓冲、`RxConfig`/`MAR0`/`rxdvgate` | 改 MTU；巨帧只作为**测试载荷**，不是配置项 |
| TX 环 + 线性单描述符、`FirstFrag|LastFrag` | 多描述符帧、零拷贝、散页发送 |
| RMON 基线/增量对账、失败分类计数 | 吞吐/延迟上界（轮询只能给下界） |
| 结束把 PHY 下电、MAC 停/复位、Command 还原 | 保证对端一定收到（对端靠人看工具日志） |

**为什么先轮询**：第一跳只回答「kernel.elf 能不能驱动它」。把中断/NAPI/锁
全部排除后，失败只可能落在 PCIe/DMA/PHY/环四块，归因干净；这些正是
init.elf 已经验证过的路径。中断版（rx_delivery_draft 的两级唤醒）是下一跳。

**为什么放在 kernel.elf 而不是继续加 init.elf 实验**：init.elf 是 UEFI 一次性
BSP，没有线程、没有调度、没有 kernel 的 FPA/页表世界。`poll_test` 要验证的正是
运行时内核的 DMA 映射、时间源、日志与设备生命周期，这些是 init 世界给不了的。

---

## 2. 命令面

### 2.1 形态

```
r8169 poll_test <BDF>
```

- `BDF` 语法与 `lspci -s` 一致：`[seg:]bus:dev.func`（如 `2:1.0`、`0000:02:01.0`）。
  无默认值：**必须显式给出设备**，避免命令在未知机器上猜。
- 顶层 `r8169` 登记为 `SAFE`（与 `nvme` / `blk` 同法），`poll_test` 在动手前
  调 `kshell_v2::confirm_subcommand("r8169 poll_test")`。理由：它会抢 DMA、
  改 PCI Command、让链路 down/up 一次；失败时还会留下设备状态。
- 第一跳**不做可选参数**。所有节拍用下面这张表里的编译期常量；要调参就改
  常量并单独提交（避免命令面过早长成一棵参数树）。

| 常量 | 值 | 来源 |
|---|---|---|
| 等链路预算 | 8000 ms | `r8169_jumbo.cpp::kPhyLinkTimeoutMs` |
| 对端转发 settle | 1500 ms | `r8169_link.h::kPeerForwardSettleMs`（W-W3 实测上界 0.7 s × 2） |
| RX 窗口 | 3000 ms | `r8169_jumbo.cpp::kRxWindowMs` |
| RX 轮询预算 / 间隔 | 256 描述符 / 1000 µs | `r8169_jumbo.cpp` |
| TX 载荷 | 1×60 B + 3×9014 B | `r8169_jumbo.cpp`（60 = 最小帧；9014 = MTU 9000 线上长度） |
| 单帧 TX 超时 | 300000 µs | `r8169_jumbo.cpp::kTxTimeoutUs` |
| PHY 固件路径 | `/firmware/rtl8168h-2.fw`（**必须存在**；缺失即 FAIL） | 设计方 2026-11-08 裁定 |

### 2.2 返回值与输出

- handler 一律返回 `0`（失败返回负 errno）（与其他诊断命令一致）；**结论在输出里**，
  不靠错误码表达测试失败。
- 前缀统一 `[r8169]`；最后一行必须是机器可读的汇总，供 CI / 人肉对账：

```
[r8169] poll_test: verdict PASS (bdf=%s rx=%u tx=%u link=%u fw=%u clean=%u)
```

- 命令整体耗时 ≈ PHY 自协商（0.5~3 s）+ settle 1.5 s + RX 窗口 3 s +
  TX 4 帧 ≈ **6~10 s**。kshell 的 `exec_log_slice` 是命令结束才整片输出，
  所以执行期间屏幕不会滚动；这是已知代价，不为它加第二条日志通道。

### 2.3 重复调用

- 设计上**允许同一开机内连续运行**：每次从 `hw_reset` 开始，收尾释放全部
  DMA / 映射并还原 Command；不缓存任何跨次状态。
- 第一跳不单独做「连续 N 次」的自动化判据；但人工复跑两次是验收的一部分
  （第二次失败 = 生命周期有残留，比功能失败更值得先查）。

---

## 3. 全链路时序

顺序不是「讲道理」排的，每一条都有 init.elf 的真机依据（尤其 Q7：
`CmdTxEnb` 必须在 PHY bring-up 之后置位）。

```
① BDF 预检
   pcie_cfg::lookup → 读 vendor/class/Command/BAR
   校验：vendor=0x10EC、device=0x8168、class=02/00
   保存：pci_cmd_orig（固件原值，收尾最后写回）
   （芯片校验要读 BAR 里的 TxConfig，放到 ③ 之后，不在这里猜）

② 关中断源（在开窗前后均可，但必须在使能 DMA 之前）
   Command.INTx disable
   遍历 capability：MSI Enable=0、MSI-X Enable=0
   （不必分配/填表；只是不让设备有机会拉线）

③ BAR 枚举与映射
   `pcie_type0::probe(ecam, &bars)`（见 §4.2；内部先关 IO/MEM/BusMaster）
   选第一个 valid && assigned 的内存 BAR（Linux ffs(pci_select_bars(MEM))-1）
   `Kspace_pinterval_alloc_and_map(KSPACE_RW_UC_ACCESS)`

③' 芯片校验（映射后、reset 前）
   读 TxConfig → xid；gmii 由 PCI device id 决定（`gmii_from_pci_device`）
   `get_chip_version(xid, gmii)`；第一跳**只接受 xid=0x541**
   （LpVice 上的 RTL8168h/8111h），其它芯片打印名字后停止
   不 reset、不 DMA；不做家族泛化

③'' 固件预检（fail-fast）
   从 initramfs 资产表解析 `/firmware/rtl8168h-2.fw`
   缺失/资产表不可用 ⇒ 直接判 FAIL，不分配 DMA、不 reset、不碰 PHY

④ DMA 资源（失败时设备还没被碰过，回滚最便宜）
   tx_setup()  : 256×16 B 环（4 KiB）+ 16 KiB 帧缓冲
   rx_setup()  : 256×16 B 环（4 KiB）+ 256×16384 B 缓冲（≈4 MiB）
   rmon buffer : 4 KiB（RMON dump 的目标）
   全部经 FreePagesAllocator + PHYACC_VA；失败逐级归还

⑤ 第一次 hw_reset
   固件/PXE 可能留下别人的环（真机基线里 TSAD/RxDescAddr 非 0）
   → 不 reset 就在别人的环上跑 DMA 是真会写坏内存

⑥ PHY bring-up
   play_phy_firmware（③'' 已保证存在；播放失败 ⇒ FAIL，不降级）
   → reset_and_autoneg(8000 ms) → 等 link
   链路起不来：仍继续？—— 不。记 link=0，直接进收尾，
   因为「链路没起时 MAC 会攥住描述符」，继续只会产出假失败（Q7 已证）

⑦ 第二次 hw_reset（Q7 的顺序契约）
   PHY 完成 → hw_reset 清使能 → 再编程 RX/TX 使能
   顺序反了：ChipCmd 读回正常，但引擎不武装，OWN 永不清

⑧ RX 启动（rx.start("base")）
   MISC.rxdvgate 清；Cfg9346 解锁 → RxMaxSize=16384 → RxDescAddr(high→low)
   → 回读自证 → ChipCmd |= CmdRxEnb → RxConfig → MAR0 全 1 → accept
   = BC|MC|MyPhys → IntrMask=0 → IntrStatus=0xFFFF

⑨ 显式固定 CPlusCmd
   清 RxVlan（标签保留在帧内，解析器才看得到线上原样）
   RX 校验和位不参与判据（硬件只置状态位，不改字节）
   这一步在 init.elf 的实验里没做，属于本命令要补的「配置确定性」

⑩ TX 启动（tx_start）
   TSAD(high→low) + 回读 → ChipCmd |= CmdTxEnb → TxConfig → IntrMask=0
   单描述符、线性缓冲、FirstFrag|LastFrag（rx_delivery_draft §0.1 裁定）

⑪ 排空窗口前的积压帧（discard，不计数）
⑫ RMON 基线（rx-before）
⑬ RX 窗口 3000 ms：对端 B/L/J 轮流，按 rx_probe 解析
⑭ RMON 增量（rx-after）
⑮ TX：1×60 B + 3×9014 B；每帧等 TxOK/OWN；间隔 200 ms
⑯ RMON 增量（tx-before/after）
⑰ 判 verdict
⑱ 收尾（见 §3.1）
```

### 3.1 收尾：直接关机（设计方 2026-11-08 裁定）

**结论：这颗网卡没有 NVM / 用户数据，粗暴关机不会损伤它。** 不需要
Linux `rtl8169_down()` 那套 rxdvgate 等待、PHY 先下电、`pci_clear_master`
的礼数；命令末尾直接调一个 `shutdown()` 函数，把该停的停掉、该还原的还原。

```
shutdown():
a. phy.power_down()               BMCR |= PDOWN：PHY 先离线（一条写，不等）
b. ChipCmd = 0                    停 TX/RX 使能（DMA 必须在这里停住）
c. ctl.hw_reset()                 CmdReset 自清（100×100 µs），引擎归零
d. IntrMask = 0；IntrStatus = 0xFFFF（仅记录/收尾，不再依赖中断）
e. 释放 DMA：rx.release() / tx_release() / rmon
f. 写回 pci_cmd_orig              最后一步；MEM/BM/INTx 全部还原
g. Kspace_phyaddr_direct_unmap(BAR 区间)
h. 读回最终状态并打印：ChipCmd / PHYstatus / CPlusCmd / IntrMask / IntrStatus
```

**唯一不能省的硬约束**：释放 DMA 之前必须先把 MAC 停住（`ChipCmd=0` +
`hw_reset`）。这不是"以礼相待"，是正确性：环/缓冲一旦归还给 FPA，设备
若还在 DMA，就会写进别人的页。除此之外不添加任何等待、不查 NVM 状态、
不做 WOL/电源管理。

`pci_cmd_orig` 只在最后写一次：`controller::tx_release()` 会把它构造时
拿到的 `pci_cmd` 写回；命令层必须在构造前保存原始值，并在 tx_release
之后再写一次原始值，否则 INTx/MEM/BM 的还原会被中间值覆盖。

---

## 4. PCIe / BDF 与配置空间写权限

### 4.1 读

全部走 `pcie_cfg::lookup/read32/read16/read8`（kernel 已有层，避免各驱动
自己抄 ECAM 偏移公式）。BDF 由命令参数给出，不做全总线扫描。

写分两类，各只有一个入口：

- **BAR 版面探测**：§4.2 的 `pcie_type0::probe` —— 接收调用方已 UC 映射的
  ECAM 指针，在内部完成「关 DMA/解码 → 全 1 探测 → 恢复」；
- **Command 位**（MEM / BusMaster / INTx-disable）：`pcie_cfg::write16`
  （`controller::bus_master_enable` 内部也是这条），调用方负责保存/恢复。

除此之外不新增任何裸写配置空间的入口。

### 4.2 写：专门的 type-0 BAR 探测函数（设计方 2026-11-08 裁定）

不再让 r8169 直接调 `pcie_cfg::write32` 做全 1 探测，而是在 PCIe 层提供
**一个只负责 type-0（endpoint）BAR 版面的函数**：

```cpp
// src/include/arch/x86_64/PCIe/pcie_type0_bars.h
namespace pcie_type0 {

enum class bar_kind : uint8_t {
    unused = 0,   // 未实现 / 全 0
    io,           // I/O 空间 BAR
    mem32,        // 32 位内存 BAR
    mem64,        // 64 位内存 BAR（低槽）
    upper_half,   // 64 位 BAR 的高 32 位槽（不是独立 BAR）
};

struct bar_probe {
    uint8_t  index;        // 0..5
    bar_kind kind;
    bool     valid;        // 尺寸探到且合法（2 的幂、<= 16 MiB）
    bool     assigned;     // 原基址非 0
    bool     prefetchable; // 内存 BAR 的预取位
    uint64_t base;         // 原基址（按类型对齐）
    uint64_t size;         // 0 = 未探到/非法
    uint32_t raw_lo;       // 原低 32 位（证据）
    uint32_t raw_hi;       // 64 位 BAR 的高 32 位；否则 0
    uint32_t mask_lo;      // 全 1 写回读到的可写位（证据）
    uint32_t mask_hi;
};

struct result {
    uint16_t  command_before;   // 探测前 Command 原值
    uint16_t  command_after;    // 恢复后回读（应等于 before）
    uint8_t   header_type;      // 0x00 = type 0
    uint8_t   count;            // 固定 6
    uint8_t   mem_count;        // 内存 BAR 数（不含高半槽）
    int8_t    first_mem;        // 第一个可用内存 BAR；-1 = 无
    bar_probe bars[6];
};

/**
 * 探测 type-0 设备的 BAR 版面。输入输出都是纯内存/纯寄存器，不分配、不打印。
 *
 * @param ecam 该 function 的 4 KiB 配置页起点；调用方保证已用正确的 UC 映射，
 *             本函数不做 map、不查 global_container。
 * @param out  结果写入此结构（函数开头整体清零；失败时也保留已探测到的证据）。
 * @return 0 = 探测完成；非 0 = SRC_LOC()（空指针 / 非 type-0 / Command 恢复失败）。
 *
 * 内部顺序（契约，不留给调用方猜）：
 *   1. 读 Header Type(0x0E)，低 7 位必须为 0（type-0）；否则拒绝。
 *   2. 保存 Command，清 bit0/1/2（IO/MEM/BusMaster）——**先关 DMA 与解码**，
 *      避免设备响应全 1 地址窗口，也避免探测期间发起 DMA。
 *   3. 逐个 BAR：读原值 → 写全 1 → 读 mask → 原值写回；64 位 BAR 连高槽
 *      一起处理，高槽只作占位、不重复计入。
 *   4. 尺寸合法 = 2 的幂且 <= 16 MiB；否则 valid=false，mask 原样保留作证据。
 *   5. 恢复 Command，回读确认；恢复失败 → 返回 SRC_LOC()。
 *
 * 并发：不取锁。调用方必须保证同一设备的配置空间访问是串行的。
 */
loc_code_t probe(volatile uint8_t* ecam, result* out);

} // namespace pcie_type0
```

放置位置：`src/arch/x86_64/core_hardwares/PCIe/pcie_type0_bars.cpp`，
不依赖 `global_container`，只依赖 `abi/src_loc.h` 与传入的 ECAM 指针；
kernel 与 init 都可编译同一份。错误模型用 `loc_code_t + SRC_LOC()`
（三端通用），不自造错误码。

**第一跳的使用方式**：kernel 的 `r8169_kernel_locate` 用
`pcie_cfg::lookup` 拿 ECAM 指针 → `pcie_type0::probe` 填结果 → 选第一个
`valid && assigned` 的内存 BAR → `Kspace_pinterval_alloc_and_map`。
init 侧现有的 `enumerate_bars` **本次不动**（它是已验证代码），等这个
helper 在 kernel 真机验证后，再单独一笔让 init 复用，避免把两次风险叠在
同一个 commit。

helper 是纯函数（只碰传入的 ECAM 指针与结果结构体），建议先用宿主测试的
假 ECAM 缓冲覆盖四种形态：32 位内存 BAR、64 位内存 BAR（含高半槽）、
I/O BAR、mask 全 0（设备不回报可写位）。这比在真机上猜 mask 便宜。

### 4.3 BAR 选择

- **不是 BAR0**：RTL8168 家族的 BAR0 在 `Config1.MEMMAP=0` 时是 256 B I/O
  窗口；寄存器在第一个**内存** BAR。真机版面见 test 仓报告。
- 64 位 BAR 占两个槽，高 32 位槽不参与选窗。
- BAR 尺寸必须探到 2 的幂且 ≤ 16 MiB；探不到就拒绝，不用猜的尺寸去 map。
- 第一跳只映射寄存器窗口（够 0x00–0xff 即可）；MSI-X 的 BAR4 留给中断跳。
- `probe()` 的 `command_before/after` 要打印出来；`after != before` 直接判
  收尾失败（配置空间没还原干净）。

---

## 5. kernel 侧平台实现

驱动核心只认 `r8169::platform`（`r8169_platform.h`），kernel 侧实现一张新表：

| 平台服务 | kernel.elf 实现 |
|---|---|
| `dma_alloc/dma_free` | `FreePagesAllocator::alloc/free`（`kernel_pinned`）+ `PHYACC_VA`；清零 |
| `map_mmio/unmap_mmio` | `Kspace_pinterval_alloc_and_map(KSPACE_RW_UC_ACCESS)` / `Kspace_phyaddr_direct_unmap` |
| `now_us` | `ktime::get_microsecond_stamp()` |
| `delay_us` | `ktime::microsecond_polling()` |
| `fine_counter` | 第一跳返回 `nullptr`（poll_test 不做微观时基实验） |
| `timebase` | HPET/TSC 由 `ktime` 分派；不实现 init 的「假时钟」降级 |
| `log` | `klog::vprintkv2` 格式化到栈缓冲 → `exec_log_slice::print` |

约束：

- `log` 不得在热路径（每帧/每轮询）调用；只在阶段边界与判据行打印。
- `delay_us` 是忙等，允许被调度器抢占；因此所有超时都是**上界**，日志里
  不要把它当精确测量值。
- 平台对象必须比 `controller` / `rx_ring` 活得久（命令 handler 的栈上对象，
  析构顺序按逆序声明）。

### 5.1 PHY 固件来源（kernel 侧）

`play_phy_firmware` 的 init 半边依赖 `g_initramfs_pa`（init 世界）。kernel
侧用资产表取同一份 initramfs：

```
asset_find("initramfs movable")   // asset_names::initramfs
  → movable_file_entry_t → base_ppn << 12
  → (const initramfs_header*)PHYACC_VA(pa)
  → initramfs_lookup(hdr, "/firmware/rtl8168h-2.fw", &size)
```

- `initramfs_lookup.cpp` 已经在 kernel.elf 的源码清单里，不需新搬一份。
- 资产不存在 / 资产视图未就绪 / 文件不存在 → 按 §11.3 直接 FAIL，
  不再走 init 的「缺失跳过」。
- 固件数据在 RAM 里，经主窗口直接读；`run_phy_firmware` 不分配、不持有指针。

### 5.2 DMAR / IOMMU 前提

kernel 启动时 `dmar::Init()` 对每个 DRHD 调 `command_disable_traslation()`；
即当前 DMAR **不做地址翻译**，设备用的就是物理地址。这是 `PHYACC_VA` +
`FreePagesAllocator` 直接当 DMA 地址的前提。

第一跳不引入 IOMMU 映射；但要在命令的预检行里打印「DMAR translation is
disabled by kernel init」之类的现状说明（如果拿不到就说 unknown），
避免将来有人以为 DMA 地址是 IOVA。

---

## 6. 内存与资源

| 资源 | 大小 | 分配点 |
|---|---|---|
| TX 描述符环 | 256×16 B = 4 KiB | `tx_setup` |
| TX 帧缓冲 | 16 KiB | `tx_setup` |
| RX 描述符环 | 256×16 B = 4 KiB | `rx_setup` |
| RX 缓冲 | 256×16384 B ≈ 4 MiB | `rx_setup` |
| RMON dump 目标 | 4 KiB | poll_test |

- 全部物理连续、页对齐；RX 缓冲 16 KiB 对齐（`dma_alloc(bytes, 16384)`）。
- 分配顺序：**先 DMA 后 PHY**。分配失败时设备还没被 reset/使能，回滚只释放
  内存，不会留下「PHY 起来了但没环」的半状态。
- 释放顺序与分配相反；每条失败路径都要走同一个 `teardown()`（只做已做过的
  步骤，幂等），不允许在各个 `return` 前手写不同的清理序列。
- 命令结束打印 `clean=1/0`：本次分配/释放计数相等、映射计数相等。

---

## 7. 判据与输出

### 7.1 RX 判据（对端 `spdb_tx.py --classes BLJ`）

| 类 | 线上长度 | 期望描述符长度（含 4 B FCS） | 必须满足 |
|---|---|---|---|
| B | 60 | 64 | 至少 1 帧 |
| L | 1514 | 1518 | 至少 1 帧 |
| J | 9014 | 9018 | 至少 1 帧，且 min=max=9018 |
| 任意 | — | — | `RxRES/RxRUNT/RxCRC/RxRWT` 全 0；无跳号/重号；无 foreign 帧计入判据 |

- 逐帧只累加，不打印（照 `r8169_jumbo.cpp` 的 collector）。
- `len_with_fcs` 与 FCS 语义见 `rx_first_hop_draft.md` §3.4；**长度含 FCS 是
  硬判据**，不是参考值。
- `foreign`（非 `RXW2` 载荷/非 BLJ）单独计数，不参与 PASS/FAIL；但若
  foreign 异常大，说明 accept 过滤或 VLAN 偏移有问题，需在输出里提示。

### 7.2 TX 判据

- 4 帧全部 `send_frame` 成功（TxOK + OWN 清）。
- RMON `tx_packets` 增量 = 4、`tx_errors` 增量 = 0。
- 每帧描述符必须 `FirstFrag|LastFrag`，长度 ≤ 16 KiB（提交前断言）。

### 7.3 verdict 组成

```
PASS = link && fw_ok && rx_ok && tx_ok && clean
```

- `fw_ok`：**固件缺失即 FAIL**（设计方 2026-11-08 裁定），不再沿用 init.elf
  jumbo 的「缺失跳过」口径。理由：第一跳要的是 LpVice 上的"全链路正式"，
  缺厂商 trim 的链路不能算通过。
- `clean`：DMA/映射计数归零；不 clean 即使功能全过也判 FAIL。
- 对端是否收到 TX 帧**不在** verdict 里（内核看不见对端），
  由 PSLaptop 的 `spdb_rx.py` 日志人肉确认，并在测试报告里单列。

### 7.4 输出形状（示例，不含机器事实）

```
[r8169] poll_test: bdf=... vendor=10ec device=8168 xid=0x541 chip=RTL8168h/8111h
[r8169] bar: window=BAR2 pa=... bytes=... cmd=0x....->0x....
[r8169] phy: fw=ok link=1 after 1234 ms (PHYstatus=0x..)
[r8169] rx: start variant=base maxsize=16384 rxconfig=0x........ accept=0x0e
[r8169] rx: cls B got=15 len=64/64 bad=0 | L got=5 len=1518/1518 bad=0 |
        J got=5 len=9018/9018 bad=0 | err=0x000 foreign=0
[r8169] rx: rmon delta rx_packets=25 rx_errors=0 (descriptors=25)
[r8169] tx: sent 4/4 (1x60B + 3x9014B) rmon delta tx_packets=4 tx_errors=0
[r8169] offline: chipcmd=0x00 phystatus=0x.. cpluscmd=0x.... intrmask=0x0000
[r8169] clean: dma_allocs=... frees=... mmio_maps=... unmaps=...
[r8169] poll_test: verdict PASS (bdf=... rx=1 tx=1 link=1 fw=1 clean=1)
```

---

## 8. 对端工具与点火流程

第一跳复用现有 `real_mechain_test/tools/spdb_tx.py` / `spdb_rx.py`，不新造协议：

1. PSLaptop：`sudo ip link set <iface> mtu 9000 up`（J 类前置）。
2. PSLaptop 终端 A（先起）：
   `sudo python3 tools/spdb_rx.py --iface <iface> --ethertype 0x88b5 --count 4 --timeout 120 | tee ...`
3. PSLaptop 终端 B：
   `sudo python3 tools/spdb_tx.py --iface <iface> --classes BLJ --count 0 --interval-ms 200 | tee ...`
4. LpVice：进 SparrowOS → kshell → `r8169 poll_test <BDF>`。
5. 对账：SUT 的 verdict 证明 RX 与链路；终端 A 的 4 帧证明 TX 真的上线；
   终端 B 的 `run_id/seq` 证明对端持续在发。

> `spdb_tx.py --count 0` 是无限发，靠 Ctrl-C 收工；每轮用 `run_id` 分组，
> 不要靠 `seq` 从 0 判断「这轮开始」。

待补（不阻塞命令设计）：PSLaptop 侧需要一条「一键起 RX+TX 并保存两份日志」
的 wrapper；当前两个终端手工起也够第一轮。

---

## 9. 失败形态清单（先写下来，免得现场瞎猜）

| 现象 | 先查 |
|---|---|
| 命令报 `no such device` / vendor 不符 | BDF 写错、设备被固件隐藏、`pcie_cfg::lookup` 失败 |
| BAR 尺寸探不到（mask=0） | 设备没响应全 1 写；Command 解码没关净；按 §4.3 拒绝，不用猜的尺寸 map |
| `bus_master_enable` 读回 BM=0 | Command 写没生效；ECAM 不是 32 位可写；固件锁 |
| PHY 固件缺失/播放失败 | initramfs 里的路径/文件/版本；**直接判 FAIL**，不降级继续 |
| link=0 | PHY 自协商 / 网线 / 对端端口；先看 `PHYstatus`，不要先怀疑 RX |
| RX 0 帧、`RxOK` 不涨 | `CmdRxEnb` / `RxDescAddr` / `rxdvgate`；先排空积压帧再基线 |
| RX 0 帧、`RxOK` 在涨 | OWN 没读到：环基址 high/low 顺序、软件游标、环对齐 |
| 收到长度比预期大 4 | 正常（FCS 计入描述符长度）；先确认判据口径 |
| TX 卡在 OWN 不清 | Q7 顺序契约：使能位是不是在 PHY 之后置的；不要先改超时 |
| `clean=0` | 某条失败路径漏释放；按 `teardown()` 的步骤表逐项对 |
| 第一次 PASS、第二次 FAIL | 生命周期残留：`pci_cmd_orig` 写回、使能位/复位状态、DMA 释放 |

---

## 10. 代码落点与提交拆分（设计方 2026-11-08 已定）

### 10.1 代码落点（设计方 2026-11-08 已定：搬家）

**共享驱动核心**（controller / rx / phy / phy_fw / rmon / defs / regs /
platform / rx_probe）从 `src/init/core_hardwares/r8169_*` 搬到
`src/arch/x86_64/core_hardwares/r8169/` + `src/include/arch/x86_64/core_hardwares/r8169/`，
由 init.elf 与 kernel.elf 各自编译同一份源码。理由：

- 两份拷贝 = 两个漂移点（Q7 的顺序契约、FCS 长度语义、RX 严格化都属于
  「改一处必须两边生效」的契约）；
- kernel 侧新增的只有 `r8169_kernel_env`（平台）+ `r8169_kernel_locate`
  （BDF/配置空间）+ `r8169_poll_test`（编排）+ `r8169_kshell_commands`；
- init.elf 继续保留实验 wrapper（jumbo / rx_window / tx_hello…），只改
  include 路径，行为不变。

**PCIe type-0 BAR 探测**独立成 `pcie_type0::probe`（§4.2），放在
`src/arch/x86_64/core_hardwares/PCIe/pcie_type0_bars.cpp` + 对应头文件，
不依赖 `global_container`，kernel/init 都可编译。第一跳只让 kernel 用；
init 的 `enumerate_bars` 等 helper 真机验证后再单独一笔替换。

### 10.2 提交拆分

1. **PCIe helper**：新增 `pcie_type0::probe`（纯函数 + `loc_code_t`），
   暂不接入 init；kernel 侧可先编译。
2. **refactor**：搬家共享核心 + 更新 include（纯移动，不改逻辑）；
   init.elf 编译 + TCG 冒烟通过。
3. **kernel 平台与定位**：`r8169_kernel_env` + `r8169_kernel_locate`
   （`pcie_cfg::lookup` + `pcie_type0::probe`）；只编译，不注册命令。
   TCG 无此设备 → 走「not present」分支。
4. **poll_test 命令**：命令注册 + 全链路 + 收尾 + verdict；TCG 冒烟确保
   无设备时干净退出；LpVice 真机点火。
5. **文档**：本轮结果回填 test 仓；kernel 侧草案在冷却后再谈 `_spec.md`。

第一跳严格只做 1~4；中断/NAPI 是下一跳，不在本命令里「顺手」加。

每跳的验证入口（与宪法 §7.4 / §8 一致）：
`make kernel_resources`（g++）+ `dev_tools/tcg-trace/tcg-trace.sh` 末行
`RESULT=KSHELL`；命令跳额外要求 TCG 无设备时走「not present」且不 PANIC。

---

## 11. 已定事项（设计方 2026-11-08）

1. **共享核心搬家**：已定，按 §10.1 搬到 `core_hardwares/r8169`，
   init.elf 与 kernel.elf 编译同一份源码。
2. **BAR 探测**：已定，PCIe 层新增 `pcie_type0::probe(ecam, result*)`：
   调用方保证 ECAM 已 UC 映射；函数只写结果结构体、不打印；内部先关
   IO/MEM/BusMaster 再探测，返回前恢复 Command；类型/基址/大小/32-64 位
   全部落进 `result`（§4.2）。
3. **PHY 固件**：已定，**缺失即拒绝测试**（`fw_ok=0` → FAIL），不降级继续。
4. **收尾**：已定，**直接关机**——`phy.power_down` → `ChipCmd=0` →
   `hw_reset` → 释放 DMA → 还原 Command → 解映射；不做 rxdvgate 等待、
   不做 `pci_clear_master` 礼数。没有 NVM/用户数据，粗暴关机不伤卡；唯一硬
   约束是释放 DMA 前必须停住 MAC（§3.1）。若连 PHY PDOWN 也不要，删掉 a 即可。
5. **芯片范围**：已定，**只接受 xid=0x541**（LpVice 上的 RTL8168h/8111h），
   不做家族泛化；换芯片先改判据。
6. **错误模型**：已定，驱动核心与共享 PCIe helper 一律 `loc_code_t + SRC_LOC()`
   （三端通用）；kernel.elf 核心通用模块与 kshell 命令边界按负 errno / `SRC_LOC()` 两档语言返回。

**没有悬而未决项。** 下一步按 §10.2 的 1~4 落代码。
