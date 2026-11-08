#pragma once
/**
 * pcie_config.h —— 内核侧 ECAM 配置空间只读访问器
 *
 * 为什么单独一层：
 *   · ECAM 窗口由 kinit 的 `global_container` 统一映射（MCFG → ACPI)，任何
 *     kernel 模块要做只读配置空间诊断都该走这里，而不是各自抄一遍偏移公式；
 *   · 现有 `PCIe.cpp` 的 `pcie_bus_scan` 是「打印 + 触发 NVMe 注册回调」的
 *     初始化路径，不能给 kshell 的只读命令复用（否则 `lspci` 会重复注册设备）；
 *   · 所有读取一律走 **32 位 MMIO**：部分 ECAM 实现只保证 32 位访问
 *     （见 e1000e_controller.cpp 的注释），8/16 位由 read32 提取。
 *
 * 生命周期：调用方必须保证 `global_container` 已构造（kinit 在进入调度前完成）。
 * 本层不持有锁、不分配内存、无副作用。
 */
#include <stdint.h>
#include "arch/x86_64/PCIe/base.h"

namespace pcie_cfg {

struct bdf_t {
    uint16_t seg;
    uint8_t  bus;
    uint8_t  dev;
    uint8_t  func;
};

/// 把 BDF 落到本映像已映射的 ECAM 窗口起点（指向 4KB 配置页首字节）。
/// 返回 false：global_container 未就绪 / bus 不在任何 MCFG 区间内。
/// 这里用 uint64_t 而不是 vaddr_t，避免本头把 memory 世界整个拖进调用方。
bool lookup(const bdf_t& bdf, uint64_t* out_cfg_va);

/// 32 位读原语（唯一允许直接触碰 ECAM 的入口）。越界/未映射返回 0xFFFFFFFF。
uint32_t read32(const bdf_t& bdf, uint16_t off);

/// 8/16 位读取：按 32 位访问后提取（不产生 8/16 位 MMIO）。
uint16_t read16(const bdf_t& bdf, uint16_t off);
uint8_t  read8 (const bdf_t& bdf, uint16_t off);

/// 功能是否存在（vendor ID != 0xFFFF）。
bool present(const bdf_t& bdf);

/**
 * 32 位写原语 —— 【唯一】写入口，只允许 BAR 大小探测（lspci -B）使用。
 *
 * 调用方必须先通过 `confirm_subcommand()` 取得用户确认，并在探测期间关闭
 * Command.MemorySpace/IoSpace 解码，避免设备响应全 1 地址。任何常规诊断
 * 路径都不应导入此函数。
 */
bool write32(const bdf_t& bdf, uint16_t off, uint32_t value);
/// 16 位写：RMW 两字节。只用于 Command 与 MSI/MSI-X 控制寄存器的
/// Enable 位开关（驱动 bring-up 的一次性静默），调用方负责保存/恢复。
bool write16(const bdf_t& bdf, uint16_t off, uint16_t value);

/// 把 [0, len) 配置空间读进快照缓冲。len 必须是 4 对齐且 <= 4096。
/// 解析派用它：先 32 位读满 256B，再对快照做结构体 cast。
bool snapshot(const bdf_t& bdf, uint8_t* out, uint32_t len);

/**
 * 只读遍历所有 ECAM 节点下的 PCI 功能。
 *
 * 枚举规则与固件/现有扫描一致：func0 不存在则整设备跳过；存在但
 * Header Type 的 multifunction 位未置位时只访问 func0。
 * 回调只应做只读事情；本函数不触发 `pcie_nvme_on_device`。
 */
using visit_fn = void (*)(const bdf_t& bdf, void* ud);
void enumerate(visit_fn fn, void* ud);

}  // namespace pcie_cfg
