// phase7_kswapd_host_test.cpp — 0.2.3 阶段 7 R4：kswapd 预算/轮转/跳过/停止
//
// 被测：../../src/ummu/kswapd.cpp + ummu_tree_registry_scan（真实存活链分桶
// 快照 + host 引用保活）+ vm_pressure 水位。宿主不启动真实调度器：直接调用
// kswapd_shrink_cycle()，假宿主 mem_wiring 回调模拟回收并推进 FPA free_pages。
// 覆盖：
//   · 无压力（free>=high）零 mem_wiring 调用；
//   · target=high-free / budget=min(target,batch) 为全局缺口上限：先 32 页、
//     重采后 18 页，精确停到 high 不超收；
//   · 多树轮转都拿到预算；
//   · 空转树（scanned 大 & reclaimed 0）本轮跳过；只要确实扫到候选
//     （CLOCK 二次机会清 Accessed 后本轮 reclaimed 0），下一旋转必须继续
//     尝试并完成回收（真实压力停分配后不得睡死）；
//   · ummu_tree_registry_scan 逐桶快照 + host_ref 保活 + cap=1 轮转；
//   · dying / refcount==0 ANON 宿主快照拒绝（不产生引用）。
#include <cstdio>
#include <cstring>

#include "memory/vm_pressure.h"
#include "ummu/kswapd.h"
#include "ummu/ummu.h"

extern uint64_t g_host_fpa_free_pages;
extern uint64_t g_host_fpa_total_pages;

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* what)
{
    if (ok) ++g_pass;
    else {
        ++g_fail;
        std::printf("##PHASE7_KSWAPD_FAIL## %s\n", what);
    }
}

void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) ++g_pass;
    else {
        ++g_fail;
        std::printf("##PHASE7_KSWAPD_FAIL## %s: got=%llu want=%llu\n", what,
                    (unsigned long long)got, (unsigned long long)want);
    }
}

struct fake_host;

int fake_mem_wiring(content_host_t* h, uint32_t budget_pages,
                    content_mem_wiring_result* out);
void fake_release(content_host_t* h)
{
    (void)h;
}

const content_host_ops g_fake_ops = {
    .chunk_load_or_found = nullptr,
    .release = fake_release,
    .range_ok = nullptr,
    .mem_wiring = fake_mem_wiring,
};

struct fake_host {
    content_host_t host;
    content_tree tree;
    uint64_t own_refcount = 0;
    uint32_t id = 0;
    uint32_t calls = 0;
    uint32_t scanned = 0;
    uint32_t remaining_reclaim = 0;
    uint32_t budgets[8] = {};
    bool borrows = false;
    uint32_t defer_calls = 0;   /* 前 N 次调用模拟 CLOCK 二次机会：只扫不回收 */
};

int fake_mem_wiring(content_host_t* h, uint32_t budget_pages,
                    content_mem_wiring_result* out)
{
    fake_host* f = reinterpret_cast<fake_host*>(h);
    if (f->calls < 8) f->budgets[f->calls] = budget_pages;
    ++f->calls;
    out->scanned_chunks = f->scanned;
    if (f->calls <= f->defer_calls) return 0;
    uint32_t take = budget_pages;
    if (take > f->remaining_reclaim) take = f->remaining_reclaim;
    f->remaining_reclaim -= take;
    out->reclaimed_pages = take;
    if (take > 0) {
        __atomic_add_fetch(&g_host_fpa_free_pages, take, __ATOMIC_ACQ_REL);
    }
    return 0;
}

void init_fake(fake_host* f, uint32_t id)
{
    std::memset(reinterpret_cast<void*>(f), 0, sizeof(*f));
    f->id = id;
    f->own_refcount = 1;
    f->host.refcount = &f->own_refcount;
    f->host.klass = CONTENT_ANON;
    f->host.ops = &g_fake_ops;
    f->tree.host = &f->host;
    f->tree.klass = static_cast<uint8_t>(CONTENT_ANON);
    f->tree.reclaim_policy = CONTENT_RECLAIM_SWAPOUT;
    check(ummu_content_tree_publish(&f->tree), "publish fake host tree");
}

void destroy_fake(fake_host* f)
{
    ummu_content_tree_unpublish(&f->tree);
    f->own_refcount = 0;
}

fake_host g_h1{}, g_h2{}, g_h3{};

void test_no_pressure_no_call()
{
    kswapd_test_reset();
    vm_pressure_test_reset();
    g_host_fpa_total_pages = 1000;
    vm_pressure_init();
    vm_pressure_test_set_watermarks(100, 200);

    init_fake(&g_h1, 1);
    g_h1.remaining_reclaim = 100;
    g_host_fpa_free_pages = 500; /* > high，无压力 */
    kswapd_test_reset();
    check(kswapd_shrink_cycle() == 0, "shrink cycle no-pressure rc0");
    kswapd_stats st{};
    kswapd_stats_read(&st);
    check_u64(st.host_calls, 0, "no pressure => zero mem_wiring calls");
    check_u64(g_h1.calls, 0, "fake host untouched without pressure");
    check_u64(g_host_fpa_free_pages, 500, "free unchanged");
    destroy_fake(&g_h1);
}

void test_budget_deficit_cap_and_stop_high()
{
    kswapd_test_reset();
    vm_pressure_test_reset();
    g_host_fpa_total_pages = 1000;
    vm_pressure_init();
    vm_pressure_test_set_watermarks(100, 140);

    init_fake(&g_h1, 1);
    g_h1.remaining_reclaim = 100;
    g_host_fpa_free_pages = 90; /* <= low；defect high-free=50 */
    kswapd_test_reset();
    check(kswapd_shrink_cycle() == 0, "shrink cycle deficit rc0");
    kswapd_stats st{};
    kswapd_stats_read(&st);
    check_u64(g_host_fpa_free_pages, 140, "stops exactly at high watermark");
    check_u64(st.reclaimed_pages, 50, "reclaimed exactly deficit 50");
    check(g_h1.calls == 2, "two batches (32 then 18) for deficit 50");
    check_u64(g_h1.budgets[0], 32, "first budget capped at batch 32");
    check_u64(g_h1.budgets[1], 18, "re-sampled remaining 18 (global deficit cap)");
    destroy_fake(&g_h1);
}

void test_rotation_two_hosts()
{
    kswapd_test_reset();
    vm_pressure_test_reset();
    g_host_fpa_total_pages = 1000;
    vm_pressure_init();
    vm_pressure_test_set_watermarks(100, 164);

    init_fake(&g_h1, 11);
    init_fake(&g_h2, 22);
    g_h1.remaining_reclaim = 100;
    g_h2.remaining_reclaim = 100;
    g_host_fpa_free_pages = 100;
    kswapd_test_reset();
    check(kswapd_shrink_cycle() == 0, "rotation shrink rc0");
    check_u64(g_host_fpa_free_pages, 164, "rotation stops at high");
    check(g_h1.calls >= 1 && g_h2.calls >= 1,
          "both live hosts visited in batch rotation");
    check_u64(g_h1.budgets[0], 32, "host1 budget 32");
    check_u64(g_h2.budgets[0], 32, "host2 budget 32");
    destroy_fake(&g_h1);
    destroy_fake(&g_h2);
}

void test_empty_tree_skip()
{
    kswapd_test_reset();
    vm_pressure_test_reset();
    g_host_fpa_total_pages = 1000;
    vm_pressure_init();
    vm_pressure_test_set_watermarks(100, 140);

    init_fake(&g_h3, 33);
    g_h3.scanned = 10;         /* >= threshold 8 */
    g_h3.remaining_reclaim = 0; /* reclaimed 0 = 空转树 */
    g_host_fpa_free_pages = 90;
    kswapd_test_reset();
    check(kswapd_shrink_cycle() == 0, "empty shrink rc0");
    kswapd_stats st{};
    kswapd_stats_read(&st);
    check(st.empty_skips >= 1, "empty tree counted (skip round)");
    check(g_h3.calls >= 1, "empty tree attempted once in rotation");
    check_u64(g_host_fpa_free_pages, 90, "free unchanged on empty tree");
    /* 有 scanned>0 时按 CLOCK 二次机会语义最多跑 kMaxRotationsPerCycle
     * 轮，之后返回等待状态；不无限忙等。 */
    check(g_h3.calls <= 8, "empty tree attempts bounded by rotation cap");
    check(st.rounds >= 1, "round recorded");
    destroy_fake(&g_h3);
}

/* 回归（阶段9 实机暴露）：真实写入后的页在第一次 CLOCK 扫描里 A 位已置，
 * 本轮只清 A（skipped）不改 free；kswapd_shrink_cycle 必须在同一周期内继续
 * 下一旋转，把二次机会后的页真正换出到 high——否则压力停止分配后 kswapd
 * 等待 seq_change 永久睡眠，swapout 永不发生。 */
void test_second_chance_reclaims_in_same_cycle()
{
    kswapd_test_reset();
    vm_pressure_test_reset();
    g_host_fpa_total_pages = 1000;
    vm_pressure_init();
    vm_pressure_test_set_watermarks(100, 140);

    init_fake(&g_h1, 55);
    g_h1.scanned = 10;
    g_h1.remaining_reclaim = 100;
    g_h1.defer_calls = 1;   /* 第一次只扫（清 A），第二次才可回收 */
    g_host_fpa_free_pages = 90;  /* deficit 50 */
    kswapd_test_reset();
    check(kswapd_shrink_cycle() == 0, "second-chance shrink rc0");
    kswapd_stats st{};
    kswapd_stats_read(&st);
    check_u64(g_host_fpa_free_pages, 140,
              "second-chance cycle reaches high watermark");
    check_u64(st.reclaimed_pages, 50, "second-chance cycle reclaimed 50");
    check(g_h1.calls >= 2, "host called again in next rotation");
    check(st.empty_skips >= 1, "first rotation recorded empty/skip");
    destroy_fake(&g_h1);
}

void test_registry_scan_rotation_and_liveness()
{
    kswapd_test_reset();
    init_fake(&g_h1, 41);
    init_fake(&g_h2, 42);
    fake_host dead{};
    init_fake(&dead, 43);
    dead.host.dying = 1;       /* dying 应被 host_ref 拒绝 */
    fake_host zero_anon{};
    init_fake(&zero_anon, 44);
    zero_anon.own_refcount = 0; /* ANON refcount 0→1 拒绝 */

    ummu_tree_cursor cur{};
    ummu_tree_cursor_reset(&cur);
    uint32_t seen1 = 0, seen2 = 0, seen_dead = 0, seen_zero = 0;
    bool done = false;
    for (int guard = 0; guard < 1000 && !done; ++guard) {
        content_host_t* out[1] = {};
        uint32_t n = 0;
        check(ummu_tree_registry_scan(&cur, out, 1, &n, &done) == 0,
              "scan cap=1 rc0");
        for (uint32_t i = 0; i < n; ++i) {
            fake_host* f = reinterpret_cast<fake_host*>(out[i]);
            if (f == &g_h1) ++seen1;
            else if (f == &g_h2) ++seen2;
            else if (f == &dead) ++seen_dead;
            else if (f == &zero_anon) ++seen_zero;
            check(host_refcount_load(out[i]) >= 2, "scan took temporary host ref");
            (void)ummu_host_put(out[i]);
            check(host_refcount_load(out[i]) == 1, "host_put released temp ref");
        }
        if (n == 0 && !done) continue;
    }
    check(done, "scan rotation completed");
    check_u64(seen1, 1, "host1 visited once per rotation");
    check_u64(seen2, 1, "host2 visited once per rotation");
    check_u64(seen_dead, 0, "dying host refused by scan");
    check_u64(seen_zero, 0, "anon refcount0 host refused by scan");

    destroy_fake(&g_h1);
    destroy_fake(&g_h2);
    destroy_fake(&dead);
    destroy_fake(&zero_anon);
}


/* 阶段8 回归：aborted rotation（达到 high 中途返回）后新发布宿主不能被
 * mid-bucket after 游标漏掉；每个收缩周期必须从当前桶头完整扫一轮。 */
void test_new_host_not_missed_after_aborted_rotation()
{
    vm_pressure_test_reset();
    g_host_fpa_total_pages = 1000;
    vm_pressure_init();

    constexpr int kOldEmpty = 24;
    constexpr int kTrials = 48;
    static fake_host pool[kOldEmpty + 1];
    static fake_host hnew{};
    int missed = 0;

    for (int trial = 0; trial < kTrials; ++trial) {
        kswapd_test_reset();
        for (int i = 0; i < kOldEmpty; ++i) {
            init_fake(&pool[i], static_cast<uint32_t>(100 + trial * 32 + i));
            pool[i].scanned = 0;
            pool[i].remaining_reclaim = 0;
        }
        init_fake(&pool[kOldEmpty],
                  static_cast<uint32_t>(200 + trial * 32 + kOldEmpty));
        pool[kOldEmpty].remaining_reclaim = 1;

        vm_pressure_test_set_watermarks(100, 101);
        g_host_fpa_free_pages = 100;
        check(kswapd_shrink_cycle() == 0, "abort: first shrink cycle rc0");
        check_u64(g_host_fpa_free_pages, 101,
                  "abort: first cycle reclaimed 1 and stopped mid-rotation");

        for (int i = 0; i <= kOldEmpty; ++i) destroy_fake(&pool[i]);

        /* 不 reset cursor：模拟低水位事件连续、上一周期中途停高水位。 */
        init_fake(&hnew, static_cast<uint32_t>(900 + trial));
        hnew.remaining_reclaim = 1;
        g_host_fpa_free_pages = 100;
        check(kswapd_shrink_cycle() == 0,
              "abort: second shrink cycle rc0");
        if (g_host_fpa_free_pages != 101 || hnew.calls < 1) {
            ++missed;
            std::printf("##PHASE7_KSWAPD_FAIL## trial=%d new host missed "
                        "(free=%llu calls=%u)\n",
                        trial,
                        (unsigned long long)g_host_fpa_free_pages,
                        (unsigned)hnew.calls);
        }
        destroy_fake(&hnew);
    }
    check_u64(static_cast<uint64_t>(missed), 0,
              "abort: new host never missed across trials");
}

} // namespace

int main()
{
    ummu_init();
    check(ummu_tree_registry_init(64) == 0, "tree registry init");
    test_no_pressure_no_call();
    test_budget_deficit_cap_and_stop_high();
    test_rotation_two_hosts();
    test_empty_tree_skip();
    test_second_chance_reclaims_in_same_cycle();
    test_registry_scan_rotation_and_liveness();
    test_new_host_not_missed_after_aborted_rotation();
    std::printf("##PHASE7_KSWAPD_HOST_RESULT## pass=%d fail=%d\n",
                g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
