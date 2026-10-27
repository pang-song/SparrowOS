#pragma once
/**
 * nvme_platform.h — 平台中立 NVMe 驱动的“外部世界”契约
 *
 * 驱动自身只碰三样东西：
 *   1. 设备 MMIO（BAR0）           → map_mmio / unmap_mmio
 *   2. DMA 可访问的物理内存         → dma_alloc / dma_free
 *   3. 时间与日志                   → now_us / delay_us / log
 *
 * 不碰：
 *   · 调度器 / 线程 / 锁 / 中断 / MSI-X
 *   · 页表内部结构（BAR 映射与 VA→PA 由平台实现）
 *   · 堆分配器（队列、PRP List、Identify 缓冲全部走 dma_alloc）
 *
 * 这样 init.elf 可以把 platform 绑到 page_allocator_v2 + KMMU，
 * panic.elf 可以绑到预冻结的 UC 恒等窗 + 预留 DMA 区，
 * 宿主侧也可以绑一套 malloc/mmap 做协议级单测。
 */
#include <stdint.h>

#if defined(__GNUC__) || defined(__clang__)
#  define NVME_PRINTF_LIKE(fmt_idx, arg_idx) \
        __attribute__((format(printf, fmt_idx, arg_idx)))
#else
#  define NVME_PRINTF_LIKE(fmt_idx, arg_idx)
#endif

namespace nvme {

/**
 * 一块已分配好的 DMA 缓冲。
 *
 * 约束（由 platform 实现保证）：
 *   · 物理连续；
 *   · CPU 可读写（在 init/panic 的映射下可直接解引用 va）；
 *   · 内容全零；
 *   · 起始地址至少按调用方请求的 align 对齐；
 *   · x86_64 上 Cache 一致，无需额外 flush/invalidate。
 */
struct dma_buffer {
    void*    va = nullptr;   ///< CPU 虚拟地址
    uint64_t pa = 0;         ///< 设备看到的物理地址
    uint64_t bytes = 0;      ///< 实际分配字节数

    constexpr bool valid() const { return va != nullptr; }
};

enum class log_level : uint8_t {
    error = 0,
    warn,
    info,
    debug,
};

/// PCIe 定位（仅用于日志与平台侧匹配；驱动本身不枚举总线）。
struct pci_location {
    uint16_t segment = 0;
    uint8_t  bus = 0;
    uint8_t  device = 0;
    uint8_t  function = 0;
};

/**
 * 平台交给驱动的“已定位 NVMe 设备”。
 *
 * 关键决策：**不在驱动里做破坏性 BAR 探测**。
 *   · init.elf / panic.elf 的 PCIe 枚举（ACPI MCFG / ECAM）与 BAR 尺寸/PA
 *     属于平台层职责；驱动只消费结果；
 *   · config 指向该 function 的 4 KiB ECAM 窗口，驱动只做非破坏性的
 *     Command 寄存器读写（Memory Space / Bus Master 使能）；
 *   · bar0_pa / bar0_bytes 来自固件已分配的 BAR0/1（NVMe 的 BAR0 是 64-bit
 *     memory BAR）。bar0_bytes 至少要覆盖 0x1000 + 2*stride*(max_qid+1)。
 */
struct pci_device_info {
    pci_location      location{};
    volatile uint8_t* config = nullptr;
    uint64_t          bar0_pa = 0;
    uint64_t          bar0_bytes = 0;
};

/**
 * 平台服务抽象。
 *
 * 生命周期：platform 对象必须比 controller 活得久；controller 只存裸指针。
 * 线程模型：所有回调都可能在“单线程、关中断/无中断”的语境下调用，
 *           实现不得阻塞、不得睡眠、不得做需要调度的等待。
 */
class platform {
public:
    virtual ~platform() = default;

    // ── DMA 内存 ─────────────────────────────────────────────
    /// 分配物理连续、全零、CPU 可访问的缓冲；失败返回 {nullptr,0,0}。
    virtual dma_buffer dma_alloc(uint64_t bytes, uint32_t align) = 0;

    /// 归还 dma_alloc 的缓冲；不得用于部分释放。
    virtual void dma_free(dma_buffer buffer) = 0;

    // 注：刻意不提供 VA→PA 翻译接口。
    //   · blk::device::read/write 收物理地址，调用方本来就该持 PA
    //     （物理页由 page_allocator_v2 分配，CPU 侧经 PHYACC_VA 访问）；
    //   · init 世界只有 init_va_to_pa（只认映像 5 段账本，不做通用页表 walk），
    //     提供通用 va_to_pa 只会诱导调用方拿任意 VA 往返，反而更容易把
    //     非物理连续的缓冲区喂给设备。

    // ── MMIO ─────────────────────────────────────────────────
    /// 把 [pa, pa+bytes) 映射为 UC 的设备内存并返回可直接访问的指针。
    /// 失败返回 nullptr。若平台已把该区间恒等映射为 UC，可直接返回地址。
    virtual volatile void* map_mmio(uint64_t pa, uint64_t bytes) = 0;

    /// 配对释放 map_mmio 的映射；实现可为空操作。
    virtual void unmap_mmio(volatile void* va, uint64_t bytes) = 0;

    // ── 时间 ─────────────────────────────────────────────────
    /// 单调递增微秒计数（只用于超时判定，不要求墙钟语义）。
    virtual uint64_t now_us() = 0;

    /// 忙等至少 us 微秒（不得睡眠）。
    virtual void delay_us(uint64_t us) = 0;

    // ── 日志 ─────────────────────────────────────────────────
    /// 早期世界的日志出口。实现不得分配内存、不得递归调用驱动。
    virtual void log(log_level level, const char* fmt, ...)
        NVME_PRINTF_LIKE(3, 4) = 0;
};

} // namespace nvme

#undef NVME_PRINTF_LIKE
