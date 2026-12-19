#pragma once
/**
 * e1000e_abi.hpp — Intel e1000e 硬件契约的总入口
 *
 * 三端（init.elf / kernel.elf / panic）共用；只依赖 <stdint.h>/<stddef.h>，
 * 不依赖内核错误码/平台抽象、不 include 任何驱动实现头。
 *
 * 分类（详见各文件头）：
 *   device.hpp     硅片身份：PCI Device ID + 家族/介质/PHY 类型枚举
 *   csr.hpp        BAR0 寄存器偏移 + 索引寄存器公式
 *   csr_bits.hpp   CSR 位域与字段编码
 *   desc.hpp       DMA 描述符布局与描述符位
 *   phy.hpp        PHY 地址空间（MDIC/KMRN 间接窗口）
 *   nvm.hpp        NVM/Flash 地址空间
 *   manage.hpp     管理引擎 / Host 接口二进制结构
 */
#include <arch/x86_64/core_hardwares/e1000e/device.hpp>
#include <arch/x86_64/core_hardwares/e1000e/csr.hpp>
#include <arch/x86_64/core_hardwares/e1000e/csr_bits.hpp>
#include <arch/x86_64/core_hardwares/e1000e/desc.hpp>
#include <arch/x86_64/core_hardwares/e1000e/phy.hpp>
#include <arch/x86_64/core_hardwares/e1000e/nvm.hpp>
#include <arch/x86_64/core_hardwares/e1000e/manage.hpp>
