# I219 / PCH init→shutdown 生命周期 — draft

> 状态：**draft**。编译通过；QEMU TCG 用 `-device e1000e`（82574L）验证了
> **generic 路径**的 3 轮 init→hello→shutdown 幂等（`RESULT=KSHELL`，
> 资源全配平）。**I219 的 PCH 路径尚未在真机跑过**：QEMU 没有 I219 模型，
> 只能等 PSLaptop 上机验证。升级为 spec 的条件：真机 3 轮循环 `verdict PASS`
> + 至少一次冷启动复现 + LpVice 收到 3 帧。
>
> 设计方 2026-11-03 拍板：初始化/关机必须严格按 Linux e1000e 源码、按本机
> 探测到的芯片（I219-LM 18，`8086:550b`）编写；`e1000e_tx_hello` 必须重复
> 三次 init→hello→shutdown 以证明生命周期幂等。

---

## 1. 本机芯片与家族判定

| 项 | 值 | 出处 |
|---|---|---|
| PCI 地址 | `00:1f.6` | `lspci -nn` |
| device id | `8086:550b` | ECAM 配置空间 0x00/0x02 |
| Linux 名字 | `E1000_DEV_ID_PCH_MTP_I219_V18` | `hw.h` |
| `e1000_info` | `board_pch_mtp` → `.mac = e1000_pch_mtp` | `netdev.c` / `ich8lan.c` |
| MAC 操作表 | `ich8_mac_ops` | `ich8lan.c:5956` |
| PHY 操作表 | `ich8_phy_ops` | `ich8lan.c:5977` |
| NVM 操作表 | `spt_nvm_ops` | `ich8lan.c:6002` |
| 关键 flags | `FLAG_IS_ICH / HAS_WOL / HAS_CTRLEXT_ON_LOAD / HAS_AMT / HAS_FLASH` | `e1000_pch_mtp_info` |

`classify_pch_generation()` 的映射以 `netdev.c` 的 `e1000_pci_tbl`
（`.driver_data = board_*`）为准；enum 顺序照抄 `hw.h` 的 `e1000_mac_type`
PCH 段，因此源码里的 `hw->mac.type >= e1000_pch_xxx` 可原样翻译成
`pch_gen_ >= pch_generation::xxx`。

> 只有 **LPT 及以上**的 I219 走 pch 路径。ICH8/9/10、PCH/PCH2 的 device id
> 仍落到 generic（最小路径）。这是明确的留白：那些世代的 PHY 流程分支
> （`pchlan`/`pch2lan`）没有真机可验证。

## 2. init 全序列（`controller::init_pch`）

顺序 = Linux probe（`e1000_probe`）的 `get_variants` + 第一次
`reset_hw` + `e1000e_reset`，再接 open（`e1000e_open`）的
`e1000e_power_up_phy` + `e1000_configure`。

| # | 我们做的 | Linux 对应 | 备注 |
|---|---|---|---|
| 1 | `enable_pci_device` | `pci_enable_device_mem` + `pci_set_master` | Command=`MEM|BM` |
| 2 | `detect_family` | `e1000_set_mac_type` | 读 device id |
| 3 | `map_bar` | `ioremap(mmio_start, mmio_len)` | BAR0 UC 映射 |
| 4 | `pch_init_phy_workarounds` | `init_phy_params_pchlan` → `e1000_init_phy_workarounds_pchlan` | 见 §2.1 |
| 5 | `pch_read_phy_id` / `phy_kind_from_id` | `e1000e_get_phy_id` + `get_phy_type_from_id` | 本机应得 `0x015400a0` → i217 |
| 6 | `pch_reset_hw` | `e1000_reset_hw_ich8lan` | 见 §2.2 |
| 7 | `pch_read_mac` | `e1000e_read_mac_addr`（读 RAR0） | 复位后重新读 |
| 8 | `wr32(PBA, 26)` + `WUC=0` | `e1000e_reset` 开头 | PCH `.pba = 26` |
| 9 | `pch_init_hw` | `e1000_init_hw_ich8lan` | 见 §2.3 |
| 10 | `VET=0x8100`、`AIT=0` | `e1000e_reset` | |
| 11 | `FEXTNVM7/FEXTNVM9` 时钟门 | `e1000e_reset` 末尾（>=spt & legacy irq） | 本驱动无中断，仍照做 |
| 12 | `pch_power_up_phy` | `e1000e_power_up_phy` | 清 `BMCR.PDOWN` |
| 13 | `pch_setup_link` | `mac.ops.setup_link` | autoneg 再走一遍 |
| 14 | `allocate_tx/rx` + `setup_tx/rx` | `e1000e_setup_*_resources` + `e1000_configure_*` | 与 generic 共用 |
| 15 | `TCTL.EN=1` | `e1000_configure_tx` 之后 | RX 仍 EN=0 |
| 16 | `pch_get_hw_control` | `e1000e_get_hw_control` | `CTRL_EXT.DRV_LOAD` |

### 2.1 PHY workarounds（`e1000_init_phy_workarounds_pchlan`）

1. **ULP 关闭**（`e1000_disable_ulp_lpt_lp(force=true)`）
   - 先看 `FWSM.FW_VALID`：ME 接管时走 `H2ME.ULP/ENFORCE_SETTINGS`，
     轮询 `FWSM.ULP_CFG_DONE`（2.5 s 上限）。
   - 非 ME：抢 `EXTCNF_CTRL.SWFLAG` → `LANPHYPC` 翻转 →
     临时关 MDIC 重试 → `CV_SMB_CTRL` 解 SMBus → 重开重试 →
     清 `MAC CTRL_EXT.FORCE_SMBUS` → `HV_PM_CTRL.K1_ENABLE` →
     清 `I218_ULP_CONFIG1` 的有效位并 `START` → 清
     `FEXTNVM7.DISABLE_SMB_PERST` → 强制 PHY reset（`force` 时）。
2. **K1 重配**（`e1000_reconfigure_k1_params`，仅 `>= mtp`）：
   `FEXTNVM12.PHYPD_CTRL = P1`，等 1ms，改
   `I217_PHY_TIMEOUTS.K1_EXIT_TO = 0xF00`。
3. **PHY 可访问性**（`e1000_phy_is_accessible_pchlan`）：
   读 `PHYSID1/2`；不行就强制 `CTRL_EXT.FORCE_SMBUS` 等 50ms 再试；
   再不行就 `LANPHYPC` 翻转、退出 SMBus 后重试。
4. **PHY reset**（`e1000e_phy_hw_reset_generic`）：
   `CTRL.PHY_RST` 脉冲 + 等 `STATUS.PHYRA` + `LAN_INIT_DONE`。
5. **PHY reset 后再 K1**（`>= mtp`）。

> 所有 PHY 访问（MDIC + HV 分页）在实现里都要求持有
> `EXTCNF_CTRL.SWFLAG`；`phy_hv_read/write` 本身不抢锁，由调用者负责。
> 只有 FWSM/STATUS 这类纯 MAC 寄存器检查不持锁。抢锁失败会显式记 error，
> 不会静默跳过。

### 2.2 MAC 全局复位（`e1000_reset_hw_ich8lan`）

```
disable_pcie_master           (CTRL.GIO_MASTER_DISABLE; 等 STATUS.GIO_MASTER_ENABLE=0)
IMC = ~0
RCTL = 0 ; TCTL = PSP ; flush ; 10ms
ctrl = CTRL
if (!check_reset_block) ctrl |= PHY_RST          ← FWSM.RSPCIPHY
acquire_swflag
CTRL = ctrl | RST ; 20ms
  ├─ 全局复位清掉硬件 SWFLAG，不再写 EXTCNF_CTRL
if (PHY_RST) { get_cfg_done ; post_phy_reset }
  ├─ get_cfg_done: 10ms → LAN_INIT_DONE(1500×150us) → 清 STATUS.PHYRA
  └─ post_phy_reset: 10ms → 清 PHY host wakeup 位 → OEM bits(d0)
IMC = ~0 ; 读 ICR
KABGTXD |= BGSQLBIAS
if (>= ptp) CTRL_EXT &= ~DPG_EN                 ← MTP 不触发
```

### 2.3 MAC init（`e1000_init_hw_ich8lan`）

```
initialize_hw_bits:
  CTRL_EXT |= BIT(22) | PHYPDEN(>=pchlan)
  TXDCTL(0/1) |= BIT(22)
  TARC(0) |= BIT(23|24|26|27)
  TARC(1): MULR ? clr BIT(28) : set BIT(28); |= BIT(24|26|30)
  RFCTL |= NFSW_DIS | NFSR_DIS
  >= lpt: PBECCSTS |= ECC_ENABLE ; CTRL |= MEHE
acquire_swflag ; reconfigure_k1 ; release
RAR0 = MAC (RAL 后 RAH|AV) ; SHRA[0..10] 清零（受 FWSM.WLOCK_MAC 约束）
MTA 32 项清零
setup_link:
  <无 reset block 才继续>
  fc.current = full
  setup_copper_link_pch_lpt:
    CTRL |= SLU ; 清 FRCSPD/FRCDPX
    copper_link_setup_82577: I82577_CFG(22).ASSERT_CRS_ON_TX + DOWNSHIFT
                             PHY_CTRL_2(18).MDIX=auto
                             MII_CTRL1000(9).ENABLE_MASTER=0
    phy_setup_autoneg: MII_ADVERTISE/CTRL1000 写全速广告 + PAUSE 位
    BMCR |= ANENABLE | ANRESTART
    has_link(10 × 10us, BMSR 连读两次)
    link up → TCTL.COLD=63 + config_fc_after_link_up（读 ADVERTISE/LPA）
  FCTTV=0xFFFF; FCRTV_PCH=0xFFFF; PHY page769 reg27=0xFFFF
  FCRTL/FCRTH = PCH 水位（0x05048/0x05C20，含 XONE）
TXDCTL(0/1) 写回策略（GRAN=1, WTHRESH=1, PTHRESH=31）
GCR: 清 PCIE_NO_SNOOP_ALL 后 OR ~PCIE_NO_SNOOP_ALL（源码原样）
if (>= tgp) FFLT_DBG |= DONT_GATE_WAKE_DMA_CLK
CTRL_EXT |= RO_DIS
清统计寄存器（R/clr）
```

## 3. shutdown 全序列（`controller::shutdown_pch`）

| # | 我们做的 | Linux 对应 |
|---|---|---|
| 1 | `RCTL &= ~EN` | `e1000e_down` |
| 2 | `TCTL &= ~EN` | 同上 |
| 3 | flush + 10ms | 同上 |
| 4 | `IMC=~0`、读 `ICR` | `e1000_irq_disable` |
| 5 | `pch_flush_desc_rings`（>=spt） | `e1000_flush_desc_rings` |
| 6 | `PBA=26` + `reset_hw` + `init_hw` | `e1000e_reset`（close 路径 reset=true） |
| 7 | `pch_power_down_phy` | `e1000_power_down_phy` |
| 8 | **清零 TDBAL/TDBAH/TDLEN/TDH/TDT、RDBAL/…/RDT** | 无（见 §4 偏差） |
| 9 | `CTRL_EXT.DRV_LOAD=0` | `e1000e_release_hw_control` |
| 10 | 释放残留 SWFLAG | 对称性 |

`pch_flush_desc_rings` 是 I219 的“阴间”核心：`PCICFG_DESC_RING_STATUS(0xe4)`
的 `FLUSH_DESC_REQUIRED(0x100)` 置位时，复位前不把环清空会让硬件进入
unit hang，只能靠 PCI reset 解开。顺序照抄：先置
`FEXTNVM11.DISABLE_MULR_FIX`，再 flush TX（用环自身地址做一个 512B
descriptor），重查，必要时 flush RX（临时开/关 RCTL + 改 RXDCTL 阈值）。

## 4. 自觉偏差 / 为什么

| 偏差 | 理由 | 风险 |
|---|---|---|
| shutdown 清零环基址/长度 | 我们的 `dma_free` 会把页还给 `page_allocator_v2`，下一轮可能立刻复用；Linux 不复用，能容忍悬空环基址 | 无（更安全） |
| 每轮 init 都跑完整 `init_phy_workarounds` | controller 没有跨轮持久 adapter 状态；把它当“冷启动”最诚实 | 比 Linux open 慢；LANPHYPC 每轮可能翻转 |
| PHY 不可访问时仍尝试一次 PHY reset | Linux 直接返回 `-E1000_ERR_PHY` 让 probe 失败；本跳先把设备救回来 | 失败时日志明确，不伪装成功 |
| 只做一次 MAC reset（Linux probe 做两次） | 没有 NVM 读取，一次 reset + init_hw 足够 | 若真机需要二次 reset 才稳定，表现为 MAC/链路异常 |
| `sw_lcd_config` 跳过 | 需要 NVM extended configuration region；只影响 LCD/LED | LED 可能不按 OEM 配置显示 |
| `id_led_init` 跳过 | 同上（NVM + LED） | Identify LED 不可用 |
| PHY page 800 明确未实现 | 本跳没有调用点；拒绝而不是假装读到 0 | 未来做 WoL 时必须补 |
| 只映射 LPT+ 到 pch | 老 PCH 的 PHY 分支无真机可验 | 老机器仍走 generic 最小路径 |

## 5. 幂等证明（3 轮）

`e1000e_tx_hello` 固定 3 轮；每轮：

```
init → 组 25B 广播帧 → send_frame(等 DD) → shutdown
→ 检查 dma_alloc==dma_free、mmio_map==mmio_unmap
→ 比对每一轮读回的 MAC 是否与第一轮一致
```

任何一轮不平衡或 MAC 漂移立即记 FAIL（资源不平衡还会提前停止）。TCG（82574L，generic，`SMP=1`）实测：

```
cycle 1: dma_alloc=4  dma_free=4  live_dma=0 mmio_map=1 mmio_unmap=1 BALANCED
cycle 2: dma_alloc=8  dma_free=8  live_dma=0 mmio_map=2 mmio_unmap=2 BALANCED
cycle 3: dma_alloc=12 dma_free=12 live_dma=0 mmio_map=3 mmio_unmap=3 BALANCED
verdict PASS (3/3)   RESULT=KSHELL   pcap = 3 × 25B 广播帧
```

> `SMP=1` 是为了绕开 kernel 在 TCG 下的 AP 启动 `#PF/#GP` 噪声；
> 该噪声在 stock virtio-net 基线（e1000e 完全不跑）上同样复现，
> 与 NIC 生命周期无关。细节见 `e1000e_controller_draft.md` §5.1。

真机 PCH 路径的同一份代码还没有真机证据；上机判读表见
`e1000e_controller_draft.md` §6.1。

宿主侧还有一条契约测试（不需要 QEMU/内核）：

```sh
cd tests/host && make run_e1000e_pch_classify
# 16 个 device id 分档（含 0x550b→mtp、0x10d3→generic、
# CNP/ICP/CMP10-11→cnp、CMP12→spt）+ 关键 PHY/FWSM 常量 static_assert；
# 输出 “e1000e pch classify: PASS”
```

## 6. 真机风险 / 观察点

1. **PHY 可访问性**：`FWSM.FW_VALID`、`RSPCIPHY` 的组合决定走 ME 还是
   软件路径。本机 2026-11-02 基线 `FWSM=0x60000040`：
   `RSPCIPHY=1`（复位不被锁）、`FW_VALID=0`（ME 未接管）→ 应走软件路径。
2. **LANPHYPC 翻转耗时**：源码上限 ~150ms；若 `CTRL_EXT.LPCD` 一直不置位，
   会走满 20×5ms + 30ms。三轮可接受，但不要把它放进高频路径。
3. **LAN_INIT_DONE**：基线是 0；`CTRL.RST` 后应重新置位。若一直为 0，
   `pch_read_mac` 可能因 `RAH0.AV=0` 失败——先查 NVM/ME 是否锁了 MAC。
4. **link**：基线 `LU=0`。没插线时 `link=0` 是预期；此时 `send_frame`
   仍可能拿到 DD（MAC 把帧交给 PHY），也可能超时。两种情况都要记录，
   不要伪造成 PASS。
5. **`PBA=26`**：PCH 的 `PBA` 低 16 位是 RX KB，高 16 位在真机读回是 6
   （TX）；Linux 原样写 26。若真机 TX 出现 underrun，第一嫌疑是这里，
   用 `e1000e_reset` 的 jumbo 分支逻辑重新分配。

## 7. 复现

```sh
# 1) 构建（g++，产物落源码根）
make kernel_resources

# 2) 只改副本的 boot.cfg
python3 dev_tools/kshell-ci/initramfs_patch_bootcfg.py \
    initramfs.img initramfs.e1000e.img \
    --set init.leave_with_log=1 \
    --set init.leave_with_log.e1000e_tx_hello=1 \
    --set init.leave_with_log.e1000e_probe=0

# 3) TCG（generic 82574L）：临时把 virtio-net-pci 换成 e1000e + filter-dump
dev_tools/tcg-trace/tcg-trace.sh --tag e1000e_lifecycle

# 4) 真机：装 init.elf/initramfs.img 后冷启动，看串口/init_log 的 verdict
```

## 8. 相关

- `Docs/NIC_I219/e1000e_controller_draft.md`（控制器规格 / 接口 / TCG 证据）
- `Docs/NIC_I219/e1000e_contract_probe_draft.md`（寄存器契约 / 真机基线）
- 源码：`src/init/core_hardwares/e1000e_pch_bringup.cpp`
- Linux 源：`drivers/net/ethernet/intel/e1000e/{ich8lan.c,phy.c,netdev.c}`
