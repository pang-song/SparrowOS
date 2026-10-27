#pragma once
/**
 * nvme_init_env.h — init.elf 的 NVMe 运行环境（平台 + 全局寻找）
 *
 * 定位：
 *   · init_leave_with_log 是第一个真正用 NVMe 驱动的调用者；
 *   · 本模块负责“找盘”所需的全部脏活：
 *       1) 先关 DMAR（VT-d DMA remapping）——实体机血泪史，NVMe DMA 前必须做；
 *       2) 解析 ACPI MCFG，遍历 PCIe 找 class=01/08 的 NVMe；
 *       3) 读 BAR0 的 PA/大小（参考 kernel.elf NVMe_Controller::pre_init 的探测法）；
 *       4) 对每个 NVMe 控制器 new + init（全部初始化，不挑食）；
 *       5) 在所有 namespace 的首块里找 RavenFS v2.0 超级块并按 volume UUID 匹配。
 *
 * 复用边界：
 *   · 驱动本体 nvme::controller / namespace_device 在 nvme_controller.cpp，
 *     通过本文件的 nvme::platform 实现接 init 的 KMMU / page_allocator_v2 / HPET；
 *   · 不碰 kernel.elf 的 NVMe_Controller（线程/锁/MSI-X 世界），只参考它的
 *     PCIe 扫描与 BAR 探测做法（src/arch/x86_64/core_hardwares/...）。
 *
 * 生命周期：init_env 必须在 init_main 的 P1 存活期内构造/析构；
 *          析构 = 关闭全部 NVMe + 解除 ECAM 映射。
 */
#include <stdint.h>
#include "init/core_hardwares/nvme/nvme_controller.h"
#include "init/core_hardwares/block_device.h"

class mmu_partition;

namespace nvme {

/**
 * init.elf 的平台实现：
 *   · map/unmap  → mmu_partition（P1）的 vbase_alloc_map/unmap，UC；
 *   · dma_alloc  → page_allocator_v2::free_ram_explore + PHYACC_VA，清零，state=dma；
 *   · now_us     → HPET now_ts_us；HPET 不可用时退回单调假时钟（只保超时能触发）；
 *   · log        → init_printk（统一 [INIT] 前缀/落环）。
 */
class init_platform final : public platform {
public:
    explicit init_platform(mmu_partition& mmio_partition);

    dma_buffer dma_alloc(uint64_t bytes, uint32_t align) override;
    void dma_free(dma_buffer buffer) override;

    volatile void* map_mmio(uint64_t pa, uint64_t bytes) override;
    void unmap_mmio(volatile void* va, uint64_t bytes) override;

    uint64_t now_us() override;
    void delay_us(uint64_t us) override;

    void log(log_level level, const char* fmt, ...) override;

    // ECAM / DMAR 等“平台自己用”的区间：返回映射基址（用于 unmap_region）。
    uint64_t map_region(uint64_t pa, uint64_t bytes, uint64_t* base_out);
    void unmap_region(uint64_t base);

private:
    mmu_partition& mmio_;
    uint64_t fake_us_ = 0;
    bool hpet_ok_ = false;
};

/**
 * 一次 leave_with_log 会话的 NVMe 资源池。
 * 用法：
 *   init_env env(P1);
 *   if (env.startup()) { dev = env.find_ravenfs_uuid(uuid); ... }
 *   // 离开作用域自动 shutdown 所有控制器
 */
class init_env {
public:
    explicit init_env(mmu_partition& mmio_partition);
    ~init_env();

    init_env(const init_env&) = delete;
    init_env& operator=(const init_env&) = delete;

    bool startup();
    void shutdown();

    uint32_t controller_count() const { return ctrl_count_; }
    controller* controller_at(uint32_t i)
    {
        return i < ctrl_count_ ? ctrls_[i] : nullptr;
    }

    /**
     * 在所有已初始化控制器的 namespace 里找整盘 RavenFS v2.0：
     *   magic[0] == RFS_SB_MAGIC_W0 && version == RAVENFS_VERSION
     *   && SB.uuid == uuid_text（8-4-4-4-12 文本 → 16B）
     * 命中返回该 namespace_device（生命周期 = 本 env），否则 nullptr。
     */
    blk::device* find_ravenfs_uuid(const char* uuid_text);

private:
    bool disable_dmar();
    bool scan_pcie();
    bool init_controllers();
    void release_ecam();

    static constexpr uint32_t MAX_CONTROLLERS = 8;
    static constexpr uint32_t MAX_ECAM        = 4;

    init_platform      platform_;
    controller*        ctrls_[MAX_CONTROLLERS] = {};
    uint32_t           ctrl_count_ = 0;

    pci_device_info    devices_[MAX_CONTROLLERS] = {};
    uint32_t           device_count_ = 0;

    uint64_t           ecam_bases_[MAX_ECAM] = {};
    uint32_t           ecam_count_ = 0;

    bool               started_ = false;
};

} // namespace nvme
