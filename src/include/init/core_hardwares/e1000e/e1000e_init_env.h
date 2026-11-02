#pragma once
/**
 * e1000e_init_env.h — init.elf 的 e1000e 平台实现 + PCIe 定位
 *
 * 复用边界：
 *   · 驱动本体 e1000e::controller 只认 e1000e::platform；
 *   · 本文件把 platform 绑到 init 的 mmu_partition（UC 映射）/
 *     page_allocator_v2（DMA 页）/ HPET（now_us）/ init_printk（日志）；
 *   · PCIe 枚举走平台中立的 nvme::scan_pcie_class（ACPI MCFG → ECAM），
 *     与 NVMe 共用同一份扫描实现；e1000e 只消费结果，不自己解析 MCFG。
 *
 * 同时实现 nvme::scan_platform：scan_pcie_class 需要 map_region / ram_va /
 * log 三个面。两个 log 重载（e1000e::log_level 与 nvme::log_level）不会冲突，
 * 因为枚举类型不同；nvme 扫描内部用 nvme::log_level，驱动用 e1000e::log_level。
 */
#include <stdint.h>

#include "init/core_hardwares/e1000e/e1000e_platform.h"
#include "init/core_hardwares/nvme/nvme_pci_scan.h"

class mmu_partition;

namespace e1000e {

/**
 * init.elf 的平台实现：
 *   · map/unmap  → mmu_partition（P1）的 vbase_alloc_map/unmap，UC；
 *   · dma_alloc  → page_allocator_v2::free_ram_explore + PHYACC_VA，清零，
 *                  state=dma；
 *   · now_us     → HPET now_ts_us；HPET 不可用时退回单调假时钟（只保超时能触发）；
 *   · log        → init_printk（统一 [INIT] 前缀/落环）。
 */
class init_platform final : public platform, public nvme::scan_platform {
public:
    explicit init_platform(mmu_partition& mmio_partition);

    dma_buffer dma_alloc(uint64_t bytes, uint32_t align) override;
    void dma_free(dma_buffer buffer) override;

    volatile void* map_mmio(uint64_t pa, uint64_t bytes) override;
    void unmap_mmio(volatile void* va, uint64_t bytes) override;

    uint64_t now_us() override;
    void delay_us(uint64_t us) override;

    void log(log_level level, const char* fmt, ...) override;

    // nvme::scan_platform（ACPI/PCIe 扫描面）
    uint64_t map_region(uint64_t pa, uint64_t bytes, uint64_t* base_out) override;
    void unmap_region(uint64_t base) override;
    void* ram_va(uint64_t pa) override;
    void log(nvme::log_level level, const char* fmt, ...) override;

    /**
     * 生命周期幂等自检计数：controller 每轮 init/shutdown 必须让
     * live 归零。只统计驱动面（dma_alloc/dma_free、map_mmio/unmap_mmio），
     * 不把 ECAM 扫描的 map_region 混进来。
     */
    struct resource_stats {
        uint64_t dma_allocs = 0;
        uint64_t dma_frees = 0;
        uint64_t mmio_maps = 0;
        uint64_t mmio_unmaps = 0;
    };
    const resource_stats& resources() const { return resources_; }
    uint64_t live_dma_allocations() const
    {
        return resources_.dma_allocs - resources_.dma_frees;
    }
    uint64_t live_mmio_mappings() const
    {
        return resources_.mmio_maps - resources_.mmio_unmaps;
    }

private:
    mmu_partition& mmio_;
    uint64_t fake_us_ = 0;
    bool hpet_ok_ = false;
    resource_stats resources_{};
};

/**
 * 在 PCIe/ECAM 上找 class 02/00、vendor 8086 的 Intel Ethernet。
 *
 * 成功时：
 *   · *dev 填好 ECAM config 指针与 BAR0 PA/尺寸；
 *   · *scan 保留 ECAM 映射，调用方用完必须 nvme::release_ecam(host, scan)。
 *
 * 失败时 *dev 清零、*scan 已初始化；不保留映射（scan 内部失败会自己清理）。
 */
bool locate_pcie_device(init_platform& host, uint64_t xsdt_pa,
                        pci_device* dev, nvme::scan_result* scan);

} // namespace e1000e
