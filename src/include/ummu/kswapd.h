#pragma once
#include <stdint.h>

/*
 * ummu/kswapd.h — 架构无关 kswapd（0.2.3 阶段 7，R4）
 *
 * 单线程、零分配、事件驱动（无周期/无超时轮询）：
 *   · vm_pressure_wait_low()：free<=low 被唤醒；free > low 时按 seq 阻塞；
 *   · kswapd_shrink_cycle()：每批重采 free / high，target = high - free，
 *     budget = min(remaining, batch) 是全局缺口上限；通过
 *     ummu_tree_registry_scan（逐桶宿主引用保活）轮转树/宿主，调用
 *     ops->mem_wiring(host, budget, &res)；空转树（scanned 大 & reclaimed 0）
 *     本轮跳过；空闲/每处理一棵后 kthread_yield；到 high 立即停；
 *   · 无产出且仍 free<=low：等下一次压力事件（seq 变化），不忙等/不丢唤醒；
 *   · 不自分配（只用栈上固定 batch + swap_io_pool 预分配）；不递归 swapin。
 *
 * 启动：kswapd_start() 幂等（creat_kthread name="kswapd" launch_pid=0）；
 * 不占启动关键路径、无 swap/无压力时不唤醒不回收。运行期由 kshell
 * `swapon` 成功后或 `kswapd start` 启动；宿主/运行期测试可显式调用
 * kswapd_shrink_cycle()/kswapd_start() 并读 kswapd_stats_read() 观测。
 */

struct kswapd_stats {
    bool     running = false;
    uint64_t wakeups = 0;          /* 低水位唤醒次数 */
    uint64_t rounds = 0;           /* shrink cycle 次数 */
    uint64_t batches = 0;          /* 树扫描 batch 数 */
    uint64_t host_calls = 0;       /* 调 mem_wiring 的宿主次数 */
    uint64_t reclaimed_pages = 0;  /* mem_wiring 报告回收的 4K 页累计 */
    uint64_t empty_skips = 0;      /* 空转树跳过次数 */
};

/* 幂等启动 kswapd 内核线程；返回 0 已启动/已运行，负 errno 失败（可重试）。
 * 调用方须线程态 IF=1（kshell/测试）；内部先确保 vm_pressure 已初始化。 */
int kswapd_start();
bool kswapd_running();
void kswapd_stats_read(struct kswapd_stats* out);

/* 执行一个受限收缩周期（kswapd 线程与宿主单测共用；线程态 IF=1）。
 * 返回：0 周期正常结束（可能已达 high / 无树 / 本旋转无产出）；
 *       -EINVAL vm_pressure 未初始化。 */
int kswapd_shrink_cycle();

/* 仅宿主单测：重置轮转游标/统计，便于同一进程多用例隔离。 */
void kswapd_test_reset();
