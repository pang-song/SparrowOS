#pragma once
/**
 * r8169_abi.hpp — Realtek RTL8169/8168 家族硬件契约的总入口
 *
 * 定位
 * ----
 *   与 `arch/x86_64/core_hardwares/e1000e/e1000e_abi.hpp` 同构：
 *   三端（init.elf / kernel.elf / panic）以及将来任意一份 Realtek 千兆驱动
 *   共用同一份契约；只依赖 <stdint.h>/<stddef.h>，不依赖内核错误码、不 include
 *   任何平台抽象或驱动实现头。
 *
 * 分类（详见各文件头）
 * ------------------
 *   device.hpp      硅片身份：PCI Device ID + mac_version + XID 识别表 + fw_name
 *   csr.hpp         BAR0 寄存器偏移 + PCI 配置空间偏移
 *   csr_bits.hpp    寄存器位域与间接窗口编码
 *   desc.hpp        TX/RX 描述符布局与描述符位
 *   phy.hpp         MII 寄存器/位 + OCP 地址空间（GPHY / MAC MCU）
 *   tally.hpp       硬件 tally 计数器块布局与 DTCCR 协议
 *   firmware.hpp    厂商 PHY 固件 blob 格式与 opcode
 *
 * 依赖方向（不可逆）
 * ----------------
 *   驱动实现 → 本家族 → <stdint.h>/<stddef.h>
 *   本家族任何文件都不得 include 驱动实现、平台、内核错误码、调度器、锁。
 *
 * 生命周期
 * --------
 *   `_draft` → 编译 + 测试 + 冷却 → `_spec`（工作区 HISTORIAN.md）。
 *   在此之前，本家族随 Linux 源与 Realtek 手册更新而更新；历史在 git。
 */
#include <arch/x86_64/core_hardwares/r8169/r8169_device.hpp>
#include <arch/x86_64/core_hardwares/r8169/r8169_csr.hpp>
#include <arch/x86_64/core_hardwares/r8169/r8169_csr_bits.hpp>
#include <arch/x86_64/core_hardwares/r8169/r8169_desc.hpp>
#include <arch/x86_64/core_hardwares/r8169/r8169_phy.hpp>
#include <arch/x86_64/core_hardwares/r8169/r8169_tally.hpp>
#include <arch/x86_64/core_hardwares/r8169/r8169_firmware.hpp>
