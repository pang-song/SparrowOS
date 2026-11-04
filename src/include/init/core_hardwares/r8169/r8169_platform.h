#pragma once
/**
 * r8169_platform.h — init.elf 侧 r8169 驱动的“外部世界”契约
 *
 * 复用边界（与 e1000e_platform.h / nvme_platform.h 同构，但刻意不互相包含）：
 *   · 驱动本体只碰设备 MMIO、DMA 内存、时间和日志；
 *   · 不碰调度器 / 线程 / 锁 / 中断 / MSI-X；
 *   · 不碰页表内部结构：窗口映射与 VA→PA 由平台实现；
 *   · 不碰堆分配器：TX/RX 环与缓冲区一律走 dma_alloc。
 *
 * 为什么要独立一份而不是复用 e1000e::platform：
 *   e1000e 的 platform 是 Intel 网卡的外部世界；r8169 若直接继承它，
 *   “r8169 依赖 e1000e”就会变成将来的拆分债（r8169_init_env.h 头注释
 *   同一裁定）。两者字段今天相同，明天 e1000e 加 PCH 专用面就会把
 *   Realtek 拖下水。
 *
 * 本文件**刻意不含 `pci_device`**（与 e1000e_platform.h 的差异点）：
 *   RTL8168 家族的寄存器窗口**不是 BAR0**——BAR0 在 `Config1.MEMMAP=0`
 *   时是 256B I/O 窗口，寄存器在第一个**内存** BAR（真机是 BAR2，4 KiB）。
 *   设备定位与 BAR 选择目前留在 r8169_probe.cpp 的 `enumerate_bars`；
 *   第二跳（轮询 TX）需要复用时，再把「扫描 + BAR 枚举」搬成共享的
 *   locate 函数（按 §7.2 单独一笔 refactor），而不是现在凭空定义半套
 *   与探针不一致的设备描述。
 *
 * 线程模型：所有回调都在「单线程、无中断、不睡眠」的 init 语境下调用。
 */
#include <stdint.h>

namespace r8169 {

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

} // namespace r8169
