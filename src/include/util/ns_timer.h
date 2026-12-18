#pragma once
/**
 * ns_timer.h — 微观事件计时器（init.elf / kernel.elf / panic.elf 三端通用）
 *
 * 定位（2026-11-04 设计方裁定）：
 *   · 全局日志时间戳保持 **µs**（HPET / ktime）——那是宏观刻度，改单位 = 改跨
 *     ELF 的记录头契约（sink 文本头 / logtext.py / kshell 活体切片 / panic 渲染）；
 *   · **ns 属于微观事件**：一段窗口里隔了多久。所以做成显式 start / halt 的秒表
 *     对象，由实验代码持有，测完把 dt_ns 直接写进日志正文 —— 运行时算好，
 *     事后零换算、零理解偏差。
 *
 * 本头文件**零依赖**（只有 <stdint.h>）：不引 ktime / 调度 / 分配器 / 打印，
 * 三个 ELF 都能直接 include。kernel 侧经 ktime.h 间接可见（见该文件）。
 *
 * ── 时基策略（策略模式）──────────────────────────────────────────
 *   raw_time_counter  只回答两件事：原始 tick、tick→fs 的标定；
 *   ns_timer          只做 (now - base) × num / den，全程不认识 TSC / HPET。
 *
 * 于是"换时基"= 换 counter，测量代码一行不改：
 *     · 裸机 / KVM :  tsc_counter(tsc_fs_per_cycle)          （ns 级）
 *     · TCG        :  各端自己的 HPET counter（fs_per_tick 取 GCAP 的 period；
 *                     不可用时给 0 → timer 自动判不可用，绝不拿假数出结论）
 *     · 宿主单测   :  假 counter（注入 tick 序列，见 tests/host/ns_timer_test.cpp）
 *
 * ── 语义（与 "start/stop 后结果消失" 的常见坑划清）──────────────
 *   start()  失败 = 已在计时中，或标定不可用（fs_per_tick = 0 / 分母 = 0）；
 *   halt()   **冻结终点**（秒表语义）：之后 count() 仍返回终值，不丢测量；
 *   count()  未启动 / 标定不可用 / 计数器回退 → invalid（不是 0 —— 漏一次
 *            start() 就得到一串 0，比崩了更难查）；
 *   halt 之后可以再 start（重新计时，覆盖旧终值）。
 *
 * ── 两条硬约束 ────────────────────────────────────────────────
 *   ⚠️ 定序：tick "什么时候读" 必须由 counter 自己保证。tsc_counter 内含
 *      lfence + "memory" clobber（范式见 dev_tools/dram-probe/dram_probe.c:81/89）。
 *      裸 rdtsc 会被编译器/CPU 挪到被测的 MMIO 读之前，测出来的时间戳是假的。
 *   ⚠️ 迁移：TSC 每核有 offset。kernel 线程可能在任意 AP 上跑，start 与 count
 *     必须同核；跨核采样要么绑核，要么在两端记 processor_id 后把样本判废。
 */

#include <stdint.h>

namespace timing {

/// 1 ns = 1e6 fs（与 ktime.h 的 ::fs_per_ns 同值；此处独立定义以保持零依赖）
constexpr uint64_t fs_per_ns = 1000000ull;

/**
 * 原始计数器（策略接口）。
 *
 * 实现方约束：
 *   · get_count() 必须单调（回退由 ns_timer 判 invalid，不在这里掩盖）；
 *   · get_count() 自带定序语义 —— 读到的时刻就是"读完这一条指令"的时刻；
 *   · fs_per_tick() 返回该计数器 1 tick 等于多少飞秒；0 = 本环境下不可用。
 */
class raw_time_counter {
public:
    virtual ~raw_time_counter() = default;

    virtual uint64_t get_count() const = 0;
    virtual uint64_t fs_per_tick() const = 0;
};

/**
 * 微观事件秒表。非线程安全、不可重入：一个测量窗口一个实例，放栈上。
 */
class ns_timer {
public:
    /// count() 的哨兵值：没有有效计时。
    static constexpr uint64_t invalid = ~0ull;

    /// 用 counter 自带的标定（推荐）。
    explicit ns_timer(raw_time_counter* counter)
        : counter_(counter),
          state_(state_t::idle),
          base_stamp_(0),
          frozen_ns_(0),
          numerator_((counter != nullptr) ? counter->fs_per_tick() : 0),
          denominator_(fs_per_ns)
    {
    }

    /// 显式指定分数：ns = ticks × numerator / denominator。
    /// 分数只在"counter 没说、或要临时换标定"时用；分母 0 视为不可用。
    ns_timer(raw_time_counter* counter, uint64_t numerator, uint64_t denominator)
        : counter_(counter),
          state_(state_t::idle),
          base_stamp_(0),
          frozen_ns_(0),
          numerator_(numerator),
          denominator_(denominator)
    {
    }

    /// 标定齐全且 counter 非空 = 可用。
    bool usable() const
    {
        return counter_ != nullptr && numerator_ != 0 && denominator_ != 0;
    }

    bool running() const { return state_ == state_t::running; }
    bool stopped() const { return state_ == state_t::stopped; }

    /// 开始计时。已在跑 → false；标定不可用 → false。
    /// stopped 状态下再 start = 重新计时。
    bool start()
    {
        if (!usable() || state_ == state_t::running) return false;
        base_stamp_ = counter_->get_count();
        frozen_ns_  = 0;
        state_      = state_t::running;
        return true;
    }

    /// 停止并**冻结** elapsed（秒表语义）。未在计时 → false（终值保持原样）。
    bool halt()
    {
        if (state_ != state_t::running) return false;
        const uint64_t now = counter_->get_count();
        frozen_ns_ = ticks_to_ns(now, base_stamp_);
        state_     = state_t::stopped;
        return true;
    }

    /// 回到初始态（丢弃终值）。常用于复用同一个对象。
    void reset()
    {
        state_     = state_t::idle;
        base_stamp_ = 0;
        frozen_ns_  = 0;
    }

    /**
     * 已过纳秒数。
     *   running → 自 start 起算的实时值；
     *   stopped → halt 时冻结的终值；
     *   idle / 标定不可用 / 计数器回退 → invalid。
     * 可在 running 期间反复调用（非破坏性），适合"一个窗口内多点采样"。
     */
    uint64_t count() const
    {
        if (state_ == state_t::stopped) return frozen_ns_;
        if (state_ != state_t::running || !usable()) return invalid;
        return ticks_to_ns(counter_->get_count(), base_stamp_);
    }

private:
    enum class state_t : uint8_t { idle, running, stopped };

    /// ticks → ns。分母是 fs_per_ns 时走两段式，免掉 __udivti3 / libgcc
    /// （与 init_time.cpp / hpet_early.cpp 同一个顾虑）。
    uint64_t ticks_to_ns(uint64_t ticks, uint64_t base) const
    {
        if (ticks < base) return invalid;          // 计数器回退 / 回绕：判废
        const uint64_t delta = ticks - base;
        if (denominator_ == fs_per_ns) {
            const uint64_t q = delta / fs_per_ns;
            const uint64_t r = delta % fs_per_ns;
            return q * numerator_ + (r * numerator_) / fs_per_ns;
        }
        return static_cast<uint64_t>(
            (static_cast<__uint128_t>(delta) * numerator_) / denominator_);
    }

    raw_time_counter* counter_;
    state_t           state_;
    uint64_t          base_stamp_;
    uint64_t          frozen_ns_;
    uint64_t          numerator_;
    uint64_t          denominator_;
};

/**
 * TSC 计数器 —— 裸机 / KVM 的 ns 级时基（TCG 下不要把 fs_per_tick 传进来）。
 *
 * @param fs_per_cycle 每 tick 飞秒，由各端提供：
 *        kernel → tsc_fs_per_cycle；init → init_tsc_fs_per_tick()。
 *        传 0 = 本环境不可用（timer.usable() 随之为 false）。
 *
 * 读法固定为 `lfence; rdtsc` + memory clobber：lfence 把此前所有 load
 * （包括 UC MMIO 读）压到 rdtsc 之前，保证时间戳不早于被测事件。
 */
class tsc_counter final : public raw_time_counter {
public:
    explicit tsc_counter(uint64_t fs_per_cycle) : fs_per_cycle_(fs_per_cycle) {}

    uint64_t get_count() const override
    {
        uint32_t lo = 0;
        uint32_t hi = 0;
        asm volatile("lfence\n\trdtsc" : "=a"(lo), "=d"(hi) : : "memory");
        return (static_cast<uint64_t>(hi) << 32) | lo;
    }

    uint64_t fs_per_tick() const override { return fs_per_cycle_; }

private:
    uint64_t fs_per_cycle_;
};

}  // namespace timing
