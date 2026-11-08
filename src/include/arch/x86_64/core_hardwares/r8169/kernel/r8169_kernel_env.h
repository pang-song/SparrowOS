#pragma once

// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本头只允许 kernel 专有层使用；共享核心 include 它会直接编译失败。
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel-only header included outside kernel layer"
#endif
/**
 * r8169_kernel_env.h — kernel.elf 的 r8169 平台实现
 *
 * 与 init.elf 的 init_platform（src/include/init/core_hardwares/r8169/
 * r8169_init_env.h）是同一张 `r8169::platform` 契约的两份落地：
 *   · DMA    → FreePagesAllocator::alloc(kernel_pinned) + PHYACC_VA，返回前清零；
 *   · MMIO   → Kspace_pinterval_alloc_and_map(KSPACE_RW_UC_ACCESS) /
 *              Kspace_phyaddr_direct_unmap；
 *   · 时间   → ktime::get_microsecond_stamp() / ktime::microsecond_polling()；
 *   · 日志   → klog::vprintkv2 格式化到栈缓冲，再交 exec_log_slice（命令执行期）
 *              或缺省 printk（无切片时）。
 *
 * 与 init 侧的差异（都是有意的）：
 *   · `fine_counter()` 返回 nullptr —— 第一跳 poll_test 不做微观时基实验，
 *     ns_timer 的 usable() 会判废；要接 TSC 时按 init_tsc_counter 的做法另开一笔；
 *   · `timebase()` 没有「假时钟」档：kernel 世界由 ktime 分派 HPET/TSC，
 *     不存在 init 那种 HPET 不可用就 +1000 µs 的降级。`source` 沿用同一枚举，
 *     语义是「微秒刻度是否真实」，在 kernel 路径恒为 hpet（=真实）。
 *
 * 生命周期：platform 对象必须比 controller / rx_ring 活得久；它们只存裸指针。
 * 线程模型：第一跳全部在 kshell 命令线程的单线程语境下调用，不睡眠、不并发。
 */
#include <stdint.h>

#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"

class exec_log_slice;

namespace r8169 {
namespace kernel {

class kernel_platform final : public platform {
public:
    /**
     * @param sink 命令执行期的日志切片；nullptr ⇒ 退回内核 printk。
     *             调用方保证它比本对象活得久（kshell 命令 handler 内是栈对象）。
     */
    explicit kernel_platform(exec_log_slice* sink = nullptr);

    // ── r8169::platform ──────────────────────────────────────
    dma_buffer dma_alloc(uint64_t bytes, uint32_t align) override;
    void dma_free(dma_buffer buffer) override;

    volatile void* map_mmio(uint64_t pa, uint64_t bytes) override;
    void unmap_mmio(volatile void* va, uint64_t bytes) override;

    uint64_t now_us() override;
    void delay_us(uint64_t us) override;

    timing::raw_time_counter* fine_counter() override { return nullptr; }
    timebase_health timebase() override;

    void log(log_level level, const char* fmt, ...) override;

    // ── 生命周期自检 ─────────────────────────────────────────
    /// controller 每轮 init/shutdown 必须让 live 计数归零。
    struct resource_stats {
        uint64_t dma_allocs = 0;
        uint64_t dma_frees = 0;
        uint64_t mmio_maps = 0;
        uint64_t mmio_unmaps = 0;

        uint64_t dma_live() const { return dma_allocs - dma_frees; }
        uint64_t mmio_live() const { return mmio_maps - mmio_unmaps; }
    };

    const resource_stats& resources() const { return resources_; }
    bool clean() const
    {
        return resources_.dma_live() == 0 && resources_.mmio_live() == 0;
    }

/// 命令入口把日志接到本次命令的切片；命令出口必须传 nullptr 解除。
/// 切片是 handler 的栈对象，跨命令持有就是悬垂指针。
void rebind_sink(exec_log_slice* sink) { sink_ = sink; }

private:
    exec_log_slice* sink_;
    resource_stats resources_{};
};

}  // namespace kernel
}  // namespace r8169
