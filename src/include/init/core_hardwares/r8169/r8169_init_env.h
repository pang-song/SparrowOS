#pragma once
/**
 * r8169_init_env.h — init.elf 的 r8169 平台实现（本轮只有 scan 面）
 *
 * 复用边界：
 *   · r8169 探针只消费 `nvme::scan_platform` 四个面：ACPI MCFG → ECAM
 *     扫描（map_region/unmap_region/ram_va）+ 日志（log）；
 *   · 本文件把 platform 绑到 init 的 mmu_partition（UC 映射）/ init_printk；
 *   · PCIe 枚举走平台中立的 nvme::scan_pcie_class（与 NVMe/e1000e 共用
 *     同一份扫描实现），r8169 只消费结果，不自己解析 MCFG。
 *
 * 为什么先只做 scan 面（2026-11-04 设计方拍板）
 * ---------------------------------------------
 *   第一跳是**只读探针**：不分配 DMA、不轮询计时、不驱动控制器。
 *   e1000e::init_platform 的 dma_alloc/now_us/delay_us 三面这里一个都不用；
 *   等第二跳（纯轮询驱动）落地时再按需扩进来——现在拷 200 行没人调用的
 *   DMA 代码，违反“不建未用代码”。
 *
 * 与 e1000e_init_env 的关系：结构平行（每个子系统自带平台绑定，见
 * nvme_init_env / e1000e_init_env 先例），**不**复用 e1000e::init_platform
 * ——跨命名空间复用会让“r8169 的代码依赖 e1000e”成为将来的拆分债。
 */
#include <stdint.h>

#include "init/core_hardwares/nvme/nvme_pci_scan.h"

class mmu_partition;

namespace r8169 {

/**
 * init.elf 的平台实现（scan 面）：
 *   · map/unmap  → mmu_partition（P1）的 vbase_alloc_map/unmap，UC；
 *   · ram_va     → PHYACC_VA（ACPI 表在 RAM 里）；
 *   · log        → init_printk（统一 r8169: 前缀/落环）。
 */
class init_platform final : public nvme::scan_platform {
public:
    explicit init_platform(mmu_partition& mmio_partition);

    uint64_t map_region(uint64_t pa, uint64_t bytes, uint64_t* base_out) override;
    void unmap_region(uint64_t base) override;
    void* ram_va(uint64_t pa) override;
    void log(nvme::log_level level, const char* fmt, ...) override;

private:
    mmu_partition& mmio_;
};

} // namespace r8169
