# r8169 硬件契约家族（草案）

> 最终版 — 2026-12-01
>
> 本轮目标：把 r8169 从「init 上长出来、复用 kernel」的形态，整改成与
> e1000e / NVMe 同构的**硬件契约叶子头家族**，并**全面拆除软件功能实现层**。
> 文档（`Docs/r8169/*.md`）全部保留：里面有此前真机测量的行为与踩坑。

---

## 1. 契约家族

位置：`src/include/arch/x86_64/core_hardwares/r8169/`

| 文件 | 内容 | 对应 Linux 7.3.5 |
|------|------|------------------|
| `r8169_abi.hpp` | 总入口（只 include 下面七个） | — |
| `r8169_device.hpp` | PCI Device ID、`mac_version`、XID 识别表、`fw_name` | `r8169.h` `enum mac_version`；`r8169_main.c` `rtl_chip_infos*`、`rtl8169_pci_tbl`、识别函数 |
| `r8169_csr.hpp` | BAR0 寄存器偏移 + PCI 配置空间偏移 | `enum rtl_registers` / `rtl8168_8101_registers` / `rtl8168_registers` / `rtl8125_registers` |
| `r8169_csr_bits.hpp` | 寄存器位域、间接窗口编码、芯片内杂项位 | `enum rtl_register_content` + 各寄存器 enum 内的 `#define` |
| `r8169_desc.hpp` | TX/RX 描述符布局与描述符位 | `struct TxDesc/RxDesc`、`rtl_desc_bit`、`rtl_tx_desc_bit*`、`rtl_rx_desc_bit` |
| `r8169_phy.hpp` | MII 寄存器/位、OCP 地址空间（GPHY / MAC MCU） | `OCP_STD_PHY_BASE`、`r8168g_mdio_*`、`mac_mcu_*`、`include/uapi/linux/mii.h` |
| `r8169_tally.hpp` | 硬件 tally 计数器块布局 + DTCCR 协议 | `struct rtl8169_counters` |
| `r8169_firmware.hpp` | 厂商 PHY 固件 blob 格式与 opcode | `r8169_firmware.c/.h` |

依赖方向（不可逆）：

```
驱动实现 → r8169_abi → <stdint.h>/<stddef.h>
```

契约家族**不 include** 平台抽象、错误码/errno 体系、调度器、锁、驱动实现，也不按世界宏分支。
因此 init.elf / kernel.elf / panic.elf 以及将来多份 Realtek 驱动可以共用同一份。

## 2. 与旧头文件的对应

旧头（已删除）→ 新契约：

| 旧 | 新 |
|----|----|
| `r8169_regs.h` | `r8169_csr.hpp` |
| `r8169_defs.h`（位段 + 芯片表） | `r8169_csr_bits.hpp` + `r8169_device.hpp` |
| `r8169_platform.h` / `r8169_cfg.h` | 删除（平台抽象 / 访问原语属实现层） |
| `r8169_controller.h` / `r8169_bring_up.h` / `r8169_rx.h` | 删除（实现层） |
| `r8169_phy.h` / `r8169_phy_fw.h` / `r8169_rmon.h` | 契约部分进 `r8169_phy.hpp` / `r8169_firmware.hpp` / `r8169_tally.hpp`；播放器/驱动函数删除 |
| `r8169_rx_probe.h` | 删除（实验载荷格式，不是硅片契约） |
| `.../r8169/kernel/*.h` | 全部删除（kernel 专有实现层） |
| `src/include/init/core_hardwares/r8169/*.h` | 全部删除（init 实验层） |

## 3. 已拆除的软件实现层

- `src/arch/x86_64/core_hardwares/r8169/`（共享核心 + kernel 专有层，全部 `.cpp`/CMake）
- `src/init/core_hardwares/r8169_*.cpp`（13 个实验/平台文件）
- `cmake/r8169_core_sources.cmake`
- `dev_tools/r8169-guard/`
- 宿主单测 `r8169_l2_codec_test` / `r8169_msix_decode_test`（测的是实现，不是硬件契约）
- kshell `r8169` 命令与帮助文本
- init 侧 `init.leave_with_log.r8169_*` 实验开关（boot_cfg schema、解析、打印、示例配置）
- `configs/boot.cfg.default` / `var/boot.cfg` 中对应键

保留：`Docs/r8169/*.md`。

## 4. 本轮核对

- **Linux 源**：`/mnt/huge_data/custom-kernel/linux-vfio/src/linux-7.3.5/`
  （相对旧头注释里的 7.2.10，本轮按 7.3.5 重新对齐）。
- **Realtek 手册**：
  - `Realtek_RTL8111B_RTL8168B_Registers_Rev1.0_2006.pdf`（主参考）；
  - `Realtek_RTL8168B_Datasheet_Rev1.1_2005.pdf`；
  - `Realtek_RTL8169S-32_64_Datasheet_Rev1.4_2003.pdf`；
  - `Realtek_RTL8100_Programming_Guide_Rev1.0_2001.pdf`。

核对结果：

| 项 | 结论 |
|----|------|
| BAR0 偏移（0x10/0x20/0x28/0x37/0x38/0x3c/0x3e/0x40/0x44/0x50/0x60/0x6c/0xda/0xe0/0xe4/0xec） | 与 8168B Registers §2.1 逐项一致 |
| 寄存器位（Command / TPPoll / IMR/ISR / TCR / RCR / CONFIG0..5 / PHYStatus / MTPS） | 与 8168B 手册一致；代际差异保留行尾注释 |
| DTCCR / tally 布局（64 B、13 项、偏移 0/8/16/24/28/30/32/36/40/48/56/60/62） | 与 §2.2 一致 |
| 全部 291 个 Linux 寄存器/位/描述符标识符 | 新家族逐项覆盖（脚本比对） |
| 所有可数值化的同名常量 | 与 Linux 表达式求值结果 0 处不一致（脚本比对） |
| RX 描述符错误位 | 按 8168B Table 58 修正：`PID/IPF/UDPF/TCPF` 在 dword0；`TAVA` 在 dword1 |

7.3.5 相对旧头新增/修正并已并入：

- `Q_NUM_CTRL_8125 = 0x4800`、`INT_CFG0_ENABLE_8125`、`INT_CFG0_CLKREQEN`；
- `MagicPacket_v2 = (1 << 16)`；
- 芯片表新增 `fw_name` 列（这一代该喂哪份 PHY 补丁）；
- 8125 专有偏移与位随源补全。

## 5. 明确**不在**契约里的东西

- MSI-X 能力结构解码：通用 PCIe，不是 Realtek 专属；应由共享 PCIe 契约承载。
- L2 帧分类 / FNV hash / 实验载荷格式：协议与测试脚手架，不是硅片契约。
- 环深度、缓冲大小、队列划分、默认 offload 开关、超时/重试预算：驱动策略。
- 平台服务（DMA、MMIO 窗口、时间、日志）：由各世界自己的 platform 抽象提供。
- 厂商固件**字节内容**：只冻结格式（`r8169_firmware.hpp`），内容走 initramfs/资产表。

## 6. 验证

当前仓库里没有实现引用契约家族，因此静态断言只在宿主编译时生效。本轮已用：

```sh
g++   -std=c++23 -Isrc/include -Wall -Wextra -Werror -c <聚合包含 TU>
clang++ -std=c++23 -Isrc/include -Wall -Wextra -Werror -c <聚合包含 TU>
```

逐头文件 + 聚合入口均通过。下一轮实现落地时，契约家族的静态断言会随第一次
include 进入真实构建。
