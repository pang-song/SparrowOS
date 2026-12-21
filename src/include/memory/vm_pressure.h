#pragma once
#include <stdint.h>

/*
 * memory/vm_pressure.h — FPA 低/高水位配置与 kswapd 压力唤醒（0.2.3 阶段 7，R4）
 *
 * 单一水位真值是 FreePagesAllocator::get_free_pages()（4K 页原子计数）；
 * 本模块只持有「配置出来的 low/high 页数」与一个可靠的低水位等待点：
 *   · 配置来源：boot.cfg 去中心化旋钮（默认值在本模块消费点）：
 *       vm.watermark.low_pct   1..99  缺省 10
 *       vm.watermark.high_pct  1..99  缺省 20
 *     约束 low_pct < high_pct；违反（或键非法）回退默认值。
 *     low_pages  = max(1, total_pages * low_pct / 100)
 *     high_pages = max(low_pages + 1, total_pages * high_pct / 100)
 *   · 唤醒协议：FPA alloc 成功、释放 BCB 锁后调用 vm_pressure_notify_if_low()；
 *     仅当 free_pages <= low_pages 时在 wait_queue.lock 内递增 seq + pop_all，
 *     出锁 bq_flush_pending（可 IRQ/IF=0 调用；不睡眠、不分配）。
 *   · 等待者（kswapd 线程态）在 wait_queue.lock 内同时读 free_pages 与 seq，
 *     再用 block_if_equal 判 seq 入队；无丢唤醒窗口。free 增加不通知，
 *     kswapd 自己在每批后重采 free 判 high 停止。
 *   · alloc 失败不递归回收、不睡眠（R4.5）：alloc 返回 -ENOMEM/-EBUSY，
 *     由上层处理；唯一副作用是 alloc 成功后的低水位 notify。
 *
 * 锁：wait_queue.lock（实体 = task_wait_queue::lock）> task_lock > sched_lock；
 * 与 bcb.lock / host.lock / storage lock 不嵌套。
 */

struct vm_watermark_config {
    uint64_t total_pages = 0;
    uint64_t low_pages = 0;
    uint64_t high_pages = 0;
    uint32_t low_pct = 0;
    uint32_t high_pct = 0;
};

/*
 * 纯公式：由总页数与百分比算 low/high 页数。
 * 返回：0 成功；-EINVAL low_pct/high_pct 不在 1..99 或 low_pct >= high_pct。
 */
int vm_watermark_compute(uint64_t total_pages, uint32_t low_pct,
                         uint32_t high_pct, uint64_t* out_low_pages,
                         uint64_t* out_high_pages);

/*
 * 初始化水位配置（幂等；boot 单线程调用一次，读取 boot.cfg 旋钮）。
 * 首次调用构造内部全局等待点（.bss placement new，无全局 C++ 构造）。
 * 在 Init 之前调用无效；`vm_pressure_ready()` 可查询是否已就绪。
 */
void vm_pressure_init();

bool vm_pressure_ready();

/* 只读快照当前水位配置（未初始化时全 0）。 */
void vm_pressure_get(struct vm_watermark_config* out);
uint64_t vm_pressure_low_pages();
uint64_t vm_pressure_high_pages();

/*
 * FPA alloc 成功后的低水位通知（在 bcb.lock 释放之后调用）。
 * 可在 IF=0 / IRQ 上下文调用：只取 wait_queue.lock（irq-save）+ pop_all，
 * 锁外 bq_flush_pending；不睡眠、不分配、不等待。free > low 时零动作。
 */
void vm_pressure_notify_if_low();

/*
 * kswapd 线程态等待：在 wait_queue.lock 内读 free_pages，若 free <= low
 * 立即返回；否则按 seq 快照进入 block_if_equal 阻塞到下一次低水位通知。
 * 调用方必须线程态 IF=1、不持任何 IF=0 自旋锁。
 */
void vm_pressure_wait_low();

/* 在 wait_queue.lock 内取当前压力代次 seq（用于「无产出后等下一次压力事件」）。 */
uint64_t vm_pressure_seq_snapshot();

/*
 * 阻塞直到 seq 变化（block_if_equal 判 seq != seen）；若 seq 已变化立即返回。
 * 用于 kswapd 收缩一轮无产出时等待下一次 alloc 低水位事件（不忙等/不轮询）。
 */
void vm_pressure_wait_seq_change(uint64_t seen_seq);

/* ── 测试钩子（仅宿主单测 / 运行期阶段 7 压测命令调用）──
 * vm_pressure_test_set_watermarks：在已初始化状态下覆盖 low/high 页数
 * （运行期低压力测试用小水位带，不修改 boot.cfg）；
 * vm_pressure_test_reset：清空 seq/等待队列并回到未配置（宿主单测重复用例）。
 * 生产路径不调用；调用方不得并发持有等待者。 */
void vm_pressure_test_set_watermarks(uint64_t low_pages, uint64_t high_pages);
void vm_pressure_test_reset();
