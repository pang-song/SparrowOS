#pragma once
/**
 * nvme_pci_scan.h — ACPI/PCIe 层「按 class 找设备」的平台中立实现（init/panic 共用）
 *
 * 为什么单独一个 TU：
 *   `nvme::controller` 只管寄存器与队列，设备从哪来由平台决定。init.elf 与
 *   panic.elf 都需要同一套"XSDT → MCFG → ECAM → class 过滤 → BAR0 探测"，
 *   抄两份 = 两种行为（哪颗盘、BAR 多大、DMAR 关没关都可能分叉）。
 *
 * 2026-11-02：扫描从"只找 NVMe"泛化为 `scan_pcie_class`；e1000e 探针复用同一条
 * ECAM 路径（class 02/00, vendor 0x8086），不再走 CF8/CFC 的 legacy I/O 口。
 * `scan_pcie_nvme` 保留为 01/08 的薄包装，NVMe 侧调用点不用改。
 *
 * 平台边界（本文件的三个洞）：
 *   · map_region / unmap_region —— ECAM、DMAR 寄存器（MMIO，UC）；
 *   · ram_va                   —— ACPI 表在 RAM 里，用各自的物理访问窗；
 *   · log                      —— 各自的日志出口。
 *
 * 不作为平台中立的部分：**要不要用这颗盘、控制器怎么建**。init 侧是
 * init_env（找 RavenFS 超级块），panic 侧是 panic_nvme（dump 落盘），
 * 各自决定。
 *
 * 纪律：
 *   · BAR0 探测是**破坏性**的（临时写全 1 再恢复），只在 bring-up 语境调用；
 *   · DMAR 关闭是 NVMe DMA 的前置条件（实体机血泪史），但失败只降级不阻断：
 *     没有 VT-d 的机器本来就不需要这一步；
 *   · 一次 scan 保留 ECAM 映射（pci_device_info::config 指向其中），
 *     用完必须 release_ecam，否则映射泄漏在分区 arena 里。
 */
#include <stdint.h>

#include "init/core_hardwares/nvme/nvme_platform.h"

#if defined(__GNUC__) || defined(__clang__)
#  define NVME_SCAN_PRINTF_LIKE(fmt_idx, arg_idx) \
        __attribute__((format(printf, fmt_idx, arg_idx)))
#else
#  define NVME_SCAN_PRINTF_LIKE(fmt_idx, arg_idx)
#endif

namespace nvme {

/**
 * 探查平台面。生命周期必须覆盖 scan_pcie_nvme + 该批 controller 的整个存活期
 * （pci_device_info::config 指向 map_region 的产物，驱动 init 时会读写）。
 */
class scan_platform {
public:
    virtual ~scan_platform() = default;

    /// [pa, pa+bytes) → 可直接访问的 UC VA（整段连续）；返回 0 = 失败。
    /// 返回值是 pa 对应的 VA（pa 未按页对齐时可能不等于映射起点），
    /// base_out 回传映射起点（unmap_region 的入参）。
    virtual uint64_t map_region(uint64_t pa, uint64_t bytes,
                                uint64_t* base_out) = 0;

    /// 释放 map_region 的整段映射（base 必须是它回传的起点）。
    virtual void unmap_region(uint64_t base) = 0;

    /// RAM 物理地址 → 已在物理访问窗内的 VA（ACPI 表就是 RAM）。
    /// 窗不覆盖该地址时返回 nullptr。
    virtual void* ram_va(uint64_t pa) = 0;

    virtual void log(log_level level, const char* fmt, ...)
        NVME_SCAN_PRINTF_LIKE(3, 4) = 0;
};

/// 一次 scan 的产物。POD：调用方负责零初始化（scan 内部会先清空）。
struct scan_result {
    static constexpr uint32_t MAX_DEVICES = 8;
    static constexpr uint32_t MAX_ECAM    = 4;

    pci_device_info devices[MAX_DEVICES];
    uint32_t        device_count;
    uint64_t        ecam_bases[MAX_ECAM];   ///< 保留的映射起点（release_ecam 用）
    uint32_t        ecam_count;
};

/**
 * 设备过滤条件（平台中立）。
 *
 * 同一个 MCFG/ECAM 扫描现在服务 NVMe（class 01/08）与 e1000e（class 02/00）：
 *   · base_class/sub_class 必须匹配；
 *   · vendor_id != 0 时再按 vendor 过滤（e1000e 只要 Intel）；
 *   · tag 只用于日志前缀（"NVMe" / "PCIe"），不参与判定；
 *   · bar0_fallback_bytes 只在 BAR0 尺寸探测失败时兜底（NVMe 16K，I219 128K）。
 */
struct pci_scan_filter {
    uint8_t     base_class;
    uint8_t     sub_class;
    uint16_t    vendor_id;
    uint64_t    bar0_fallback_bytes;
    const char* tag;
    /**
     * BAR0 探测失败（例如 BAR0 是 I/O 窗口而非内存窗口）时，是否仍把设备
     * 交给调用方。默认 false = 旧行为：探不到 BAR0 就丢弃该设备。
     *
     * 为什么需要这个开关（2026-11-04 LpVice 实测）：RTL8168H 的 BAR0 是
     * 256B I/O 窗口，寄存器窗口在 **BAR2**（4 KiB 内存 BAR），Linux 也是
     * `ffs(pci_select_bars(IORESOURCE_MEM)) - 1` 取第一个内存 BAR。若扫描器
     * 在 BAR0 探测失败处直接丢弃，r8169 连 cfg 指针都拿不到，无法自己枚举
     * BAR。打开本开关时 bar0_pa / bar0_bytes 置 0，由调用方自行枚举——
     * BAR 的选择与尺寸探测逻辑仍留在调用方本地，扫描器不替它决定。
     */
    bool        keep_on_bar0_fail;
};

/**
 * 遍历 MCFG 描述的全部段/总线，找出匹配 filter 的设备，探测 BAR0 的 PA 与尺寸。
 *
 * 返回 true = 至少找到一个（out->device_count > 0）。
 * ECAM 映射在 out->ecam_bases 里保留；调用方用完调 release_ecam。
 */
bool scan_pcie_class(scan_platform& host, uint64_t xsdt_pa,
                     const pci_scan_filter& filter, scan_result* out);

/**
 * 关掉 ACPI DMAR 描述的全部 IOMMU 的 DMA remapping / 中断重映射 / 队列失效。
 *
 * 判据只看 ACPI 表：没有 DMAR 表 = 没有 IOMMU 描述 = 直接成功。
 * 返回 false 只表示"表坏了或某个 unit 映射失败"，调用方可以继续（可能 DMA 失败）。
 */
bool dmar_disable(scan_platform& host, uint64_t xsdt_pa);

/**
 * 遍历 MCFG 描述的全部段/总线，找出 class=01/08（Mass Storage / NVM）的设备，
 * 探测 BAR0 的 PA 与尺寸，填进 out。
 *
 * 返回 true = 至少找到一颗（out->device_count > 0）。
 * ECAM 映射在 out->ecam_bases 里保留；调用方用完调 release_ecam。
 */
bool scan_pcie_nvme(scan_platform& host, uint64_t xsdt_pa, scan_result* out);

/// 释放 scan_pcie_nvme 保留的 ECAM 映射，并把 out 清空。
void release_ecam(scan_platform& host, scan_result* out);

} // namespace nvme

#undef NVME_SCAN_PRINTF_LIKE
