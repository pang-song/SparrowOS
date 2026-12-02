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
/// 16 位写：RMW 两字节。用途是**穷举**的，只有两类：
///   · Command 与 MSI/MSI-X 控制寄存器的 Enable 位开关（驱动 bring-up 的
///     一次性静默），调用方负责保存/恢复；
///   · PCIe Device Control（能力结构 +0x08）的 **MaxReadReq[14:12]**，
///     2026-12-02 设计方拍板新增：`pcie_set_readrq(4096)` 的性能对齐，
///     只改读请求大小、不动报告位与 MaxPayload。
/// 新增用途必须先改这条注释 —— 写入口的边界靠它自证。
bool write16(const bdf_t& bdf, uint16_t off, uint16_t value);

/**
 * MSI 能力专用写入口（2026-11-26 设计方拍板新增）。
 *
 * 为什么单列而不是放宽 `write32()`：
 *   `write32()` 的用途被钉死在 BAR 大小探测（`lspci -B` 的显式确认分支）。
 *   MSI 的 Message Address / Message Data 也必须是 32 位配置写，但它跟
 *   BAR 探测是两类完全不同的副作用：前者是「驱动程序接管中断」，后者是
 *   「把 BAR 写成全 1 再恢复」。把两者混进同一个函数，下一个读代码的人
 *   无法从调用点判断这次写会不会破坏 BAR。
 *
 * 调用前提（全部由调用方保证，本层不做能力链解析）：
 *   · `off` 必须落在**已解析出的 MSI 能力结构体**内的 32/16 位对齐字段上
 *     （64 位地址模式的 `Message Address Low/High`、`Message Data`、
 *     以及 per-vector-mask 能力时的 `Mask` 寄存器）；
 *   · 写 Address/Data 时设备的中断投递必须处于关闭或已静默状态
 *     （MSI Enable=0 或 `IMC=~0`），不允许在事件源已 arm 时改投递地址。
 *
 * 与 `write16()` 的分工：Message Control（能力 +2）仍是 16 位控制位，
 * 走 `write16()`；本函数只负责消息字段，不碰控制位。
 */
bool write_msi32(const bdf_t& bdf, uint16_t off, uint32_t value);
bool write_msi16(const bdf_t& bdf, uint16_t off, uint16_t value);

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
