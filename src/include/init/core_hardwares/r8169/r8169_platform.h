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

#include "util/ns_timer.h"   /* timing::raw_time_counter（微观时基策略） */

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
 * 时基来源（见 Docs/r8169/behavior_blanks_draft.md 的 W-E1）。
 *
 * 为什么要把这件事做成显式查询而不是让实验自己猜：
 *   · `now_us()` 在 HPET 不可用时是**假时钟**（每次 +1000 µs），只为让超时
 *     能触发；这种降级下的延迟读数不是测量值，必须能在日志里被一眼识别；
 *   · TSC 是否标定成功（`init_tsc_fs_per_tick() != 0`）决定了 `timing::ns_timer`
 *     能不能用；TCG/缺 invariant/未标定三种情况都会走到"不可用"。
 *   实验输出必须带上这个标记，否则后人会把降级读数当亲测值引用。
 */
enum class timebase_source : uint8_t {
    hpet = 0,   ///< now_us/delay_us 走 HPET：微秒刻度是真实时间
    fake,       ///< HPET 不可用：now_us 每次 +1000 µs，delay_us 是忙等假循环
};

/// 时基健康度快照（每次实验开头取一次，落进日志横幅）。
struct timebase_health {
    timebase_source source;
    bool            tsc_calibrated;   ///< init_tsc_fs_per_tick() != 0

    /// 降级 = 延迟类读数只能当超时兜底，不得当测量值。
    bool degraded() const { return source != timebase_source::hpet; }
};

/// 稳定的短名，直接进日志（不含机器事实）。
inline const char* timebase_source_name(timebase_source s)
{
    return (s == timebase_source::hpet) ? "hpet" : "fake";
}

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

    /**
     * 微观时基计数器（`timing::ns_timer` 的策略对象）。
     *
     * 与 `now_us()` 的分工，别混用：
     *   · `now_us()` 是**宏观刻度**，只用来判超时（HPET 不可用时是假时钟）；
     *   · 本接口给的是**微观事件的尺子**，实验按 `ns_timer` 的 start/halt 用。
     *
     * 实现约定：
     *   · 返回的对象必须比 platform 活得久（通常是成员），可以为 nullptr；
     *   · 标定不可用（`fs_per_tick()==0`）时**照样返回**，由 ns_timer 的
     *     `usable()` 判废 —— 不要在这里返回 nullptr 来"假装不可用"，
     *     那会让"时基不通"和"实现漏了"看起来一样；
     *   · `fs_per_tick()` 允许在每次调用时现取（见 r8169_init_env.h 的
     *     init_tsc_counter：标定发生在首次探测之后，构造时冻结会永远为 0）。
     *
     * 驱动本体（controller/phy）不得为了超时去用这个接口；它只服务实验。
     */
    virtual timing::raw_time_counter* fine_counter() = 0;

    /// 时基体检（HPET / 降级 / TSC 标定）。实验输出必须带上，见 W-E1。
    virtual timebase_health timebase() = 0;

    // ── 日志 ─────────────────────────────────────────────────
    /// 早期世界的日志出口；实现不得分配内存、不得递归调用驱动。
    virtual void log(log_level level, const char* fmt, ...) = 0;
};

} // namespace r8169
