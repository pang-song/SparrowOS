#pragma once

// per-CPU cache_bin（Phase 2）。
//
// 每个 CPU 一块缓存，每 size class 一个向下/向上增长的指针栈（本实现用
// 计数器 + 数组，语义与 jemalloc cache_bin 的弹栈/压栈一致）。缓存块本身
// 由 per_cpu_init() 通过页后端取得，不占 GS slot、不是静态 [ncpu][NBINS]。
//
// 快路径：
//   alloc：cache.count > 0 -> 弹一个，无锁；
//   free ：cache.count < cap -> 压一个，无锁（压栈前扫描避免重复指针）。
// 慢路径：
//   alloc 空 -> bins.take_batch() 批量补货（每 class 一把 bin 锁）；
//   free 满 -> bins.give_batch() 批量清空（每 class 一把 bin 锁）。
//
// 并发约定：一个 cache 只由绑定它的线程/CPU 访问；未挂载 cache 的 CPU 走慢路径。

#include <stdint.h>

#include "memory/kemalloc/kemalloc.h"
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
    bin_t bins[sc::KEMALLOC_MAX_CLASSES];
};

status init(uint32_t max_cpus);

// 未初始化/该 CPU 无 cache 时返回 nullptr。
cpu_cache_t* get(uint32_t cpu);
cpu_cache_t* install(uint32_t cpu);
void teardown_all();

// 快路径弹/压；返回 false 表示 bin 空/满（调用方走慢路径）。
bool try_pop(cpu_cache_t* c, uint32_t ci, void** out);
bool try_push(cpu_cache_t* c, uint32_t ci, void* ptr);

uint32_t count(const cpu_cache_t* c, uint32_t ci);
bool contains(const cpu_cache_t* c, uint32_t ci, void* ptr);

// 统计：命中/未命中（近似，用于报告快路径效果）。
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
