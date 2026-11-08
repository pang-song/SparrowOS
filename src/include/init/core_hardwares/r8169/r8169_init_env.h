#pragma once
/**
 * r8169_init_env.h — init.elf 的 r8169 平台实现（scan 面 + 驱动面）
 *
 * 复用边界：
 *   · r8169 探针只消费 `nvme::scan_platform` 四个面：ACPI MCFG → ECAM
 *     扫描（map_region/unmap_region/ram_va）+ 日志（log）；
 *   · 驱动本体（第二跳起）只认 `r8169::platform`（r8169_platform.h）；
 *   · 本文件把两个面绑到同一份 init 资源：mmu_partition（P1，UC 映射）/
 *     page_allocator_v2（DMA 页）/ HPET（now_us）/ init_printk（日志）；
 *   · PCIe 枚举走平台中立的 nvme::scan_pcie_class（与 NVMe/e1000e 共用
 *     同一份扫描实现），r8169 只消费结果，不自己解析 MCFG。
 *
 * 两面都在一个类里的理由：init 世界只有一份 mmu_partition、一份物理页
 * 分配器、一个时钟。拆成两个对象只会让“同一块 BAR 被映射两次”成为可能。
 *
 * 演进记录
 * --------
 *   第一跳（2026-11-04）：只有 scan 面。只读探针不分配 DMA、不轮询计时，
 *     实现里根本没有 dma_alloc/now_us/delay_us。
 *   第二跳 2a（2026-11-04 设计方拍板）：扩驱动面 —— dma_alloc/dma_free、
 *     map_mmio/unmap_mmio、now_us/delay_us、resource_stats。这是为轮询 TX
 *     准备的地基；本轮**不加** pci_device/locate（见 r8169_platform.h 头注释：
 *     设备定位与 BAR 选择仍留在探针，等真正复用时单独 refactor）。
 *   第三跳前移（2026-11-04）：驱动面加 `fine_counter()` —— 微观时基（TSC）
 *     只给**实验**用；驱动的超时判定继续走 now_us()，两条时间语义不混。
 *     这是 W-T1/W-T4「尺子」实验的底座，不改任何驱动行为。
 *
 * 与 e1000e_init_env 的关系：结构平行（每个子系统自带平台绑定，见
 * nvme_init_env / e1000e_init_env 先例），**不**复用 e1000e::init_platform
 * ——跨命名空间复用会让“r8169 的代码依赖 e1000e”成为将来的拆分债。
 */
#include <stdint.h>

#include "init/core_hardwares/nvme/nvme_pci_scan.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"

class mmu_partition;

namespace r8169 {

/**
 * init.elf 的微观时基：直接把 TSC 接到 `timing::raw_time_counter` 上。
 *
 * 为什么不用现成的 `timing::tsc_counter`（它更短，只要一行）：
 *   `tsc_counter` 在**构造时**把 fs_per_cycle 冻进成员；而 init 的标定
 *   (`init_tsc_fs_per_tick()` → `probe_tsc_once()`) 是**首次调用才做**的。
 *   如果 platform 构造得比首次探测早（现在是），用 tsc_counter 就会拿到 0
 *   并永远返回 0 —— `ns_timer::usable()` 恒 false，现象是"所有实验都 n/a"，
 *   极难归因。所以这里让 `fs_per_tick()` **每次现问**，标定一到就能用。
 *
 * 顺序纪律由 `init_tsc_now()` 保证（lfence + rdtsc + memory clobber）。
 * 单核 BSP 下 start/halt 必然同核，不涉及跨核 TSC offset。
 */
class init_tsc_counter final : public timing::raw_time_counter {
public:
    uint64_t get_count() const override;
    uint64_t fs_per_tick() const override;
};

/**
 * init.elf 的平台实现：
 *   · map/unmap  → mmu_partition（P1）的 vbase_alloc_map/unmap，UC；
 *   · ram_va     → PHYACC_VA（ACPI 表在 RAM 里）；
 *   · dma_alloc  → page_allocator_v2::free_ram_explore + PHYACC_VA，清零，
 *                  state=dma；
 *   · now_us     → HPET now_ts_us；HPET 不可用时退回单调假时钟（只保超时能触发）；
 *   · log        → init_printk（统一 r8169: 前缀/落环）。
 */
class init_platform final : public platform, public nvme::scan_platform {
public:
    explicit init_platform(mmu_partition& mmio_partition);

    // ── r8169::platform（驱动面）──────────────────────────────
    dma_buffer dma_alloc(uint64_t bytes, uint32_t align) override;
    void dma_free(dma_buffer buffer) override;

    volatile void* map_mmio(uint64_t pa, uint64_t bytes) override;
    void unmap_mmio(volatile void* va, uint64_t bytes) override;

    uint64_t now_us() override;

    /**
     * 忙等至少 us 微秒（不得睡眠）。
     *
     * 两条已实测的宏观时钟特性（2026-11-04 真机 ruler 首轮；读数在
     * `real_mechain_test` 的报告里，本仓只记机制）：
     *   · **速率准确**：长等待（秒级）的偏差在 ppm 量级，换算系数没问题；
     *   · **但有固定开销**：一对 `now_us()` 取值本身 ≈5 µs，`delay_us()` 的
     *     粒度地板 ≈10 µs（请求 1 µs 实际等 ~10 µs）。
     *
     * 由此两条纪律：
     *   1. <100 µs 的等待**不得当测量值**（地板比它大一个数量级）；
     *   2. 秒级等待只影响"超时是否触发"，不污染时间戳结论。
     * 微观测量一律走 `fine_counter()` + `timing::ns_timer`，不要用本接口。
     */
    void delay_us(uint64_t us) override;

    /// 微观时基（实验用；驱动超时仍走 now_us）。
    timing::raw_time_counter* fine_counter() override { return &tsc_; }

    /// 时基体检：HPET 起没起来（构造时已经探过）+ TSC 是否标定成功。
    timebase_health timebase() override;

    void log(log_level level, const char* fmt, ...) override;

    // ── nvme::scan_platform（ACPI/PCIe 扫描面）────────────────
    uint64_t map_region(uint64_t pa, uint64_t bytes, uint64_t* base_out) override;
    void unmap_region(uint64_t base) override;
    void* ram_va(uint64_t pa) override;
    void log(nvme::log_level level, const char* fmt, ...) override;

    /**
     * 生命周期幂等自检计数：controller 每轮 init/shutdown 必须让 live 归零。
     * 只统计驱动面（dma_alloc/dma_free、map_mmio/unmap_mmio），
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
    init_tsc_counter tsc_{};
    resource_stats resources_{};
};

} // namespace r8169
