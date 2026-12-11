#pragma once

// sweeper（Phase 4）：逻辑与状态机在 TU 内，线程创建/睡眠走移植层。
//
// 第一版策略（WBS/设计 §4.7、§4.10 的简化）：
//   * 冷判：每个 per-CPU cache 有 last_use_us；now - last_use >= cold_idle
//     时把该 cache 的全部 bin flush 回 bins（空 slab 随 flush 销毁归页）。
//   * extent 目前释放即归还，没有 retained 链，本棒不造新结构。
//   * 水位线参数先登记（set_low_watermark_bytes），本棒不参与判定，
//     留给 M2/M3 接 FPA get_free_bytes。
//
// 计数：
//   sweep_duration_us       累计 / 最大 / 最近
//   sweep_lock_wait_ratio   本版用「flush 内耗时（含等 bin 锁）/ 总耗时」近似
//   alloc_fail_after_sweep  分配失败 -> 触发一次 sweep -> 仍失败的次数
//   sweep_reclaimed         累计 flush 回 bin 的 region 数
//
// sweep_step(now_us) 是纯函数入口，不创建线程；宿主用喂时间戳单测。

#include <stdint.h>

#include "memory/kemalloc/kemalloc.h"

namespace kemalloc {
namespace sweeper {

struct step_result {
    uint64_t reclaimed;        // flush 回 bin 的 region 数
    uint64_t extent_spans;     // 老化归还的 extent 个数
    uint64_t extent_pages;     // 老化归还的 extent 页数
    uint64_t duration_us;
    uint64_t lock_wait_us;
};

status start_background();
status stop_background();
bool background_active();

// 运行期可写策略参数（原子变量）。
void set_sweep_period_us(uint64_t us);
void set_cold_idle_us(uint64_t us);
void set_low_watermark_bytes(uint64_t bytes);
void set_extent_idle_us(uint64_t us);
uint64_t sweep_period_us();
uint64_t cold_idle_us();
uint64_t low_watermark_bytes();
uint64_t extent_idle_us();

// 压力信号：合并 pending 后唤醒 sweeper（无周期、无超时）。
void notify_pressure();

// 慢路径柔和水位：仅当存在空闲 extent 且距上次 notify 超过 extent_idle
// 阈值时才 notify，避免每次 alloc 都 wake。
void maybe_notify_slow_path();

// 执行一次扫描；now_us 由调用方给（宿主测试直接喂）。
step_result sweep_step(uint64_t now_us);

struct stats_t {
    uint64_t duration_total_us;
    uint64_t duration_max_us;
    uint64_t duration_last_us;
    uint64_t lock_wait_total_us;
    uint64_t lock_wait_ratio_ppm;  // 百万分比，避免浮点
    uint64_t alloc_fail_after_sweep;
    uint64_t reclaimed;
    uint64_t extent_reclaimed;
};
stats_t stats();

// alloc_impl 首次失败时调用：若后台 sweeper 已启用，立即 sweep 一次并
// 返回 true（调用方重试一次分配）。sweep_step 本身不分配，无递归风险。
bool retry_after_alloc_failure();
void record_alloc_fail_after_sweep();

}  // namespace sweeper
}  // namespace kemalloc
