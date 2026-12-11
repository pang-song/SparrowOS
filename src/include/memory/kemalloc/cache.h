#pragma once

// per-CPU cache_bin（Phase 2 + Phase 4 sweeper 协调）。
//
// 每个 CPU 一块缓存，每 size class 一个指针栈（计数器 + 数组，语义等同
// jemalloc cache_bin 的弹栈/压栈）。缓存块由 per_cpu_init() 通过页后端取得，
// 不占 GS slot、不是静态 [ncpu][NBINS]。
//
// 快路径：
//   alloc：cache.count > 0 -> 弹一个；
//   free ：cache.count < cap -> 压一个（压栈前扫描避免同一 cache 内重复）。
// 慢路径：
//   alloc 空 -> bins.take_batch() 批量补货（每 class 一把 bin 锁）；
//   free 满 -> bins.give_batch() 批量清空（每 class 一把 bin 锁）。
//
// 与 sweeper 的并发：
//   每个 cache 有一把短临界区锁，只保护 bin 的 count/stack；owner 弹/压、
//   sweeper 摘取都持它。块操作是「取/放指针数组」，绝不在这把锁内调
//   bin 锁或页后端（锁序：cache 锁为叶子，bin 锁独立，二者不嵌套）。
//   last_use_us 用原子读写，供 sweeper 做冷判。
//
// double-free 检测口径：
//   * 同一个 cache 内重复压入同一指针：压栈时扫描立即返回 false（free 报
//     double_free）；
//   * 跨 CPU / 线程的重复释放：只有等到某个 cache flush 回 bin 时，由 slab
//     位图发现，**不保证即时**。测试不得依赖跨线程 double-free 的即时报错。

#include <stdint.h>

#include "memory/kemalloc/kemalloc.h"
#include "memory/kemalloc/port.h"
#include "memory/kemalloc/sc.h"

namespace kemalloc {
namespace cache {

static constexpr uint32_t BIN_CAP = 16;

struct bin_t {
    uint32_t count;
    uint32_t cap;
    void** stack;
};

struct cpu_cache_t {
    uint32_t cpu;
    uint32_t nclasses;
    uint64_t last_use_us;  // 原子读写
    os::lock_t lock;       // 短临界区：保护各 bin 的 count/stack
    bin_t bins[sc::KEMALLOC_MAX_CLASSES];
};

status init(uint32_t max_cpus);

cpu_cache_t* get(uint32_t cpu);
cpu_cache_t* install(uint32_t cpu);
void teardown_all();

// 快路径弹/压；返回 false 表示 bin 空/满（调用方走慢路径）。
bool try_pop(cpu_cache_t* c, uint32_t ci, void** out);
bool try_push(cpu_cache_t* c, uint32_t ci, void* ptr);

// 批量把 items 压回 bin（补货后回填）；返回实际压入数。
uint32_t fill_bin(cpu_cache_t* c, uint32_t ci, void** items, uint32_t n);

// 从 bin 摘最多 max 个到 out；返回摘取数。owner flush 与 sweeper 共用。
uint32_t drain_bin(cpu_cache_t* c, uint32_t ci, void** out, uint32_t max);

uint32_t count(cpu_cache_t* c, uint32_t ci);
bool contains(cpu_cache_t* c, uint32_t ci, void* ptr);

// 刷新活跃时间（alloc/free 的命中与慢路径都调用）。
void touch(cpu_cache_t* c);
uint64_t last_use(cpu_cache_t* c);

struct stats_t {
    uint64_t alloc_hit;
    uint64_t alloc_miss;
    uint64_t free_hit;
    uint64_t free_miss;
};
stats_t stats();
void record_alloc_hit();
void record_alloc_miss();
void record_free_hit();
void record_free_miss();

}  // namespace cache
}  // namespace kemalloc
