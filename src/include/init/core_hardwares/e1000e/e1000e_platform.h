#pragma once
/**
 * e1000e_platform.h — init.elf 侧 e1000e 驱动的“外部世界”契约
 *
 * 复用边界（与 nvme_platform.h 同构，但刻意不互相包含）：
 *   · 驱动本体只碰设备 MMIO、DMA 内存、时间和日志；
 *   · 不碰调度器 / 线程 / 锁 / 中断 / MSI-X；
 *   · 不碰页表内部结构：BAR 映射与 VA→PA 由平台实现；
 *   · 不碰堆分配器：TX/RX 环和每个 entry 的缓冲区全部走 dma_alloc。
 *
 * 为什么要独立一份而不是直接复用 nvme::platform：
 *   NVMe 的 platform 是 NVMe 驱动的外部世界，e1000e 不应把它当契约；
 *   两者字段今天相同，明天 NVMe 加一个 doorbell/队列参数就会把网卡拖下水。
 *   init 侧的具体实现（mmu_partition + page_allocator_v2 + HPET）在
 *   e1000e_init_env.cpp 里只写一次，probe 与驱动共用。
 *
 * 线程模型：所有回调都在「单线程、无中断、不睡眠」的 init 语境下调用。
 */
#include <stdint.h>

namespace e1000e {

/**
 * 一块已分配好的 DMA 缓冲。
 *
 * 约束（由 platform 实现保证）：
 *   · 物理连续；
 *   · CPU 可读写（init 的物理访问窗可直接解引用 va）；
 *   · 内容全零；
 *   · 起始地址至少按调用方请求的 align 对齐；
 *   · x86_64 上 cache 一致，无需额外 flush/invalidate。
 */
struct dma_buffer {
    void*    va = nullptr;   ///< CPU 虚拟地址
    uint64_t pa = 0;         ///< 设备看到的物理地址
    uint64_t bytes = 0;      ///< 实际分配字节数（按页取整）

    constexpr bool valid() const { return va != nullptr; }
};

enum class log_level : uint8_t {
    error = 0,
    warn,
    info,
    debug,
};

/**
 * 平台交给驱动的“已定位设备”。
 *
 * 关键决策：驱动不做破坏性 BAR 尺寸探测。PCIe 枚举 / ECAM / BAR0 PA 与尺寸
 * 属于平台层（init 走 ACPI MCFG → ECAM，见 e1000e_init_env.cpp）。
 *   · config 指向该 function 的 4 KiB ECAM 窗口，驱动只做非破坏性的
 *     Command 寄存器读写（Memory Space / Bus Master）；
 *   · bar0_pa / bar0_bytes 来自固件已分配的 BAR0。
 */
struct pci_device {
    uint16_t          segment   = 0;
    uint8_t           bus       = 0;
    uint8_t           device    = 0;
    uint8_t           function  = 0;
    volatile uint8_t* config    = nullptr;
    uint64_t          bar0_pa   = 0;
    uint64_t          bar0_bytes = 0;
};

/**
 * 平台服务抽象。
 *
 * 生命周期：platform 对象必须比 controller 活得久；controller 只存裸指针。
 */
class platform {
public:
    virtual ~platform() = default;

    // ── DMA 内存 ─────────────────────────────────────────────
    /// 分配物理连续、全零、CPU 可访问的缓冲；失败返回 {nullptr,0,0}。
    virtual dma_buffer dma_alloc(uint64_t bytes, uint32_t align) = 0;

    /// 归还 dma_alloc 的缓冲；不得用于部分释放。
    virtual void dma_free(dma_buffer buffer) = 0;

    // ── MMIO ─────────────────────────────────────────────────
    /// 把 [pa, pa+bytes) 映射为 UC 并返回可直接访问的指针；失败返回 nullptr。
    virtual volatile void* map_mmio(uint64_t pa, uint64_t bytes) = 0;

    /// 配对释放 map_mmio 的映射；实现可为空操作。
    virtual void unmap_mmio(volatile void* va, uint64_t bytes) = 0;

    // ── 时间 ─────────────────────────────────────────────────
    /// 单调递增微秒计数（只用于超时判定，不要求墙钟语义）。
    virtual uint64_t now_us() = 0;

    /// 忙等至少 us 微秒（不得睡眠）。
    virtual void delay_us(uint64_t us) = 0;

    // ── 日志 ─────────────────────────────────────────────────
    /// 早期世界的日志出口；实现不得分配内存、不得递归调用驱动。
    virtual void log(log_level level, const char* fmt, ...) = 0;
};

} // namespace e1000e
