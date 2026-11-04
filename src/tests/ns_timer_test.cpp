// ns_timer_test.cpp — 微观事件计时器的宿主验收
//
// 被测：../include/util/ns_timer.h（零依赖头；init.elf / kernel.elf / panic.elf
//       三端同一份实现）
// 目标：状态机（idle/running/stopped）与 count() 哨兵语义、冻结语义、
//       分数换算（两段式快路径 vs 128 位通用路径）、回退/标定缺失的判废。
//
// 时基用假 counter 注入 tick 序列 —— 不依赖真实 TSC，结果逐位可复现。
#include "util/ns_timer.h"

#include <cstdio>
#include <cstdint>

using timing::ns_timer;
using timing::raw_time_counter;
using timing::tsc_counter;

static int g_fail = 0;
static int g_pass = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (cond) { ++g_pass; }                                            \
        else {                                                             \
            ++g_fail;                                                      \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                  \
    } while (0)

// ── 假计数器：tick 由测试手动推进 ────────────────────────────────
class fake_counter final : public raw_time_counter
{
public:
    explicit fake_counter(uint64_t fs_per_tick) : tick_(0), fs_(fs_per_tick) {}

    uint64_t get_count() const override { return tick_; }
    uint64_t fs_per_tick() const override { return fs_; }

    void advance(uint64_t ticks) { tick_ += ticks; }
    void set(uint64_t ticks) { tick_ = ticks; }

private:
    uint64_t tick_;
    uint64_t fs_;
};

// 2.4192 GHz（LpVice 真实标定值）：fs/tick = 1e15 / 2.4192e9 = 413359（取整）
constexpr uint64_t kTglFsPerTick = 413359ull;

// ── 1. 初始态与哨兵 ─────────────────────────────────────────────
static void test_idle()
{
    fake_counter c(1000000); // 1e6 fs/tick = 1 ns/tick
    ns_timer t(&c);

    CHECK(t.usable());
    CHECK(!t.running());
    CHECK(!t.stopped());
    CHECK(t.count() == ns_timer::invalid);   // 未启动不是 0
    CHECK(!t.halt());                        // 没在跑，halt 拒绝
    CHECK(t.count() == ns_timer::invalid);   // 且不产生终值
}

// ── 2. 1:1 计数的基本计量（快路径，分母 = 1e6）──────────────────
static void test_one_to_one()
{
    fake_counter c(1000000); // 1e6 fs/tick = 1 ns/tick
    ns_timer t(&c);

    CHECK(t.start());
    CHECK(t.count() == 0);          // 刚 start，delta = 0
    c.advance(250);
    CHECK(t.count() == 250);        // 250 ns
    c.advance(750);
    CHECK(t.count() == 1000);       // 1 µs
}

// ── 3. halt 冻结终值（秒表语义）─────────────────────────────────
static void test_halt_freezes()
{
    fake_counter c(1000000);
    ns_timer t(&c);

    CHECK(t.start());
    c.advance(1234);
    CHECK(t.halt());
    CHECK(!t.halt());               // 二次 halt 拒绝
    CHECK(t.stopped());
    CHECK(!t.running());
    CHECK(t.count() == 1234);

    c.advance(999999);              // halt 之后 tick 继续走，终值不许变
    CHECK(t.count() == 1234);

    // stopped 下再 start = 重新计时（覆盖终值）
    CHECK(t.start());
    CHECK(t.count() == 0);
    c.advance(7);
    CHECK(t.count() == 7);
}

// ── 4. 已在跑时 start 拒绝 ──────────────────────────────────────
static void test_double_start()
{
    fake_counter c(1000000);
    ns_timer t(&c);

    CHECK(t.start());
    c.advance(10);
    CHECK(!t.start());              // 拒绝，且不重置 base
    CHECK(t.count() == 10);
}

// ── 5. reset 复用对象 ──────────────────────────────────────────
static void test_reset()
{
    fake_counter c(1000000);
    ns_timer t(&c);

    CHECK(t.start());
    c.advance(50);
    CHECK(t.halt());
    CHECK(t.count() == 50);

    t.reset();
    CHECK(!t.running() && !t.stopped());
    CHECK(t.count() == ns_timer::invalid);
    CHECK(t.start());
    CHECK(t.count() == 0);
}

// ── 6. 真实标定下的换算精度 ────────────────────────────────────
// 1 ms @ 2.4192 GHz = 2,419,200 tick；fs_per_tick 取整到 413359 后
// 相对误差 1.7 ppm → 1 ms 上不到 2 ns。
static void test_realistic_calibration()
{
    fake_counter c(kTglFsPerTick);
    ns_timer t(&c);

    CHECK(t.start());
    c.advance(2419200);             // 1 ms 的 tick 数
    const uint64_t ns = t.count();
    CHECK(ns == 999998ull || ns == 999999ull || ns == 1000000ull);

    // 100 ms（Q1 的量级）
    fake_counter c2(kTglFsPerTick);
    ns_timer t2(&c2);
    CHECK(t2.start());
    c2.advance(241920000);
    const uint64_t ns2 = t2.count();
    CHECK(ns2 >= 99998000ull);      // ≥ 99.998 ms
    CHECK(ns2 <= 100002000ull);     // ≤ 100.002 ms
}

// ── 7. 显式分数（通用 128 位路径）的换算 ──────────────────────
static void test_explicit_fraction_math()
{
    fake_counter c(0);              // 分数由构造参数给，counter 的标定不参与
    ns_timer t(&c, 3, 2);
    CHECK(t.usable());
    CHECK(t.start());
    c.advance(1000);
    CHECK(t.count() == 1500);       // 1000 × 3 / 2

    // 分母 ≠ fs_per_ns → 走 128 位通用路径
    fake_counter c2(0);
    ns_timer t2(&c2, 7, 3);
    CHECK(t2.start());
    c2.advance(1000000);
    CHECK(t2.count() == 2333333ull); // 7e6 / 3 截断
}

// ── 8. 标定缺失 / 分母为 0 → 不可用，且不出假数 ─────────────────
static void test_unusable()
{
    fake_counter zero(0);
    ns_timer t1(&zero);
    CHECK(!t1.usable());
    CHECK(!t1.start());
    CHECK(t1.count() == ns_timer::invalid);

    fake_counter c(1000000);
    ns_timer t2(&c, 1000, 0);       // 分母 0
    CHECK(!t2.usable());
    CHECK(!t2.start());
    CHECK(t2.count() == ns_timer::invalid);

    ns_timer t3(nullptr);
    CHECK(!t3.usable());
    CHECK(!t3.start());
    CHECK(t3.count() == ns_timer::invalid);
}

// ── 9. 计数器回退（回绕 / 换核 offset）→ 判废，不出巨大数 ────────
static void test_counter_backwards()
{
    fake_counter c(1000000);
    ns_timer t(&c);

    c.set(1000);                    // 让 base 不是 0，才能构造"回退"
    CHECK(t.start());
    c.advance(500);
    CHECK(t.count() == 500);

    c.set(10);                      // 计数器回退到 base 之前
    CHECK(t.count() == ns_timer::invalid);

    CHECK(t.halt());
    CHECK(t.count() == ns_timer::invalid);   // 冻结的也是"判废"

    // 回退后再正常推进仍然判废（终值已冻结为 invalid）
    c.set(900);
    CHECK(t.count() == ns_timer::invalid);
}

// ── 10. tsc_counter 的接口形状（不校验真实时间，只校验契约）──────
static void test_tsc_counter_shape()
{
    tsc_counter c(0);               // fs_per_tick = 0 = 本环境不可用
    CHECK(c.fs_per_tick() == 0);
    ns_timer t(&c);
    CHECK(!t.usable());
    CHECK(!t.start());

    tsc_counter c2(kTglFsPerTick);
    CHECK(c2.fs_per_tick() == kTglFsPerTick);
    ns_timer t2(&c2);
    CHECK(t2.usable());
    CHECK(t2.start());
    // 真实 TSC 单调：连续读两次，第二次不小于第一次
    const uint64_t a = c2.get_count();
    const uint64_t b = c2.get_count();
    CHECK(b >= a);
    CHECK(t2.count() != ns_timer::invalid);
    CHECK(t2.halt());
}

int main()
{
    test_idle();
    test_one_to_one();
    test_halt_freezes();
    test_double_start();
    test_reset();
    test_realistic_calibration();
    test_explicit_fraction_math();
    test_unusable();
    test_counter_backwards();
    test_tsc_counter_shape();

    std::printf("ns_timer: %d passed, %d failed\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
