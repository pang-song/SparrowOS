#pragma once

// kemalloc 公共接口（Phase 1 + Phase 2 + Phase 3）。
//
// 设计依据：Docs/MemoryManagement/kemalloc_design_draft.md §4.11-§4.13；
// 实施计划：Docs/MemoryManagement/kemalloc_wbs_draft.md Phase 1/2/3。
//
// 尺寸三分法：
//   * <= KEMALLOC_SMALL_MAX（默认 4 KiB，可配到 8 KiB）：size-class slab；
//   * (SMALL_MAX, KEMALLOC_MAX]（默认 4 MiB）：页粒度 extent；
//   * > KEMALLOC_MAX：size_too_large。
//
// M1 实现上限：extent 的 free-list 按 1024 页（= 4 MiB）定长分档，因此
// set_max() 会被钳制到 KEMALLOC_EXTENT_MAX_BYTES；max_allocation() 返回
// 钳制后的值，且 enable() 之后再改不生效（表与分档已生成）。
//
// 无每分配头：尺寸由 pagemap（地址 -> slab/extent 元数据）反查。
// 错误用 kemalloc::status，内核 shim（M2）负责映射为标准负 errno。

#include <stddef.h>
#include "abi/base_types.h"

namespace kemalloc {

enum class status : u8 {
    ok = 0,
    not_enabled,
    already_enabled,
    invalid_argument,
    invalid_config,
    size_too_large,
    unsupported,
    out_of_memory,
    double_free,
    invalid_pointer,
    internal_error,
};

const char* status_name(status s);

struct alloc_flags {
    u8 align_log2 = 3;
};

// extent 实现上限（与 extent.cpp 的 free-list 页数上限一致）。
static constexpr u32 KEMALLOC_EXTENT_MAX_BYTES = 4u * 1024u * 1024u;

// 跨 CPU double-free 检测口径：同一 per-CPU cache 内压栈时立即扫描检出；
// 跨 CPU/线程释放要等到该 cache flush 回 bin 时由位图检出，**不保证即时**。
// 测试不得依赖跨线程 double-free 的即时报错。

// ── 边界参数（BSS，enable() 读取一次）─────────────────────────────────────
void set_small_max(u32 bytes);
u32 small_max();
void set_max(u32 bytes);
u32 max_allocation();
void set_max_cpus(u32 cpus);
u32 max_cpus();

// ── 生命周期 ──────────────────────────────────────────────────────────────
status enable();
status per_cpu_init(u32 cpu);
bool is_enabled();

// ── 分配 ──────────────────────────────────────────────────────────────────
status alloc_impl(size_t bytes, const alloc_flags& flags, void** out);
status realloc_impl(void* ptr, size_t bytes, const alloc_flags& flags,
                    void** out);
void* alloc(size_t bytes, const alloc_flags& flags = alloc_flags{});
void* realloc(void* ptr, size_t bytes, const alloc_flags& flags = alloc_flags{});
status free(void* ptr);  // free(nullptr) == ok

// 已分配对象的可用字节数（slab = region_size，extent = pages*PAGE）。
// 供 clear / meminfo / realloc 拷贝使用；ptr 非法时返回 invalid_pointer。
status usable_size(void* ptr, size_t* out);

// ── 巡检与统计（测试期使用）────────────────────────────────────────────────
status validate();

struct snapshot_t {
    u32 slab_count;
    u32 slab_allocated;   // 含 per-CPU cache 暂存的 region
    u32 extent_live;      // 已分配 extent 个数
    u32 extent_free;      // 空闲 extent 个数
    u32 extent_live_pages;
    u32 extent_free_pages;
    u32 meta_slots_used;
    u32 pagemap_capacity;
    u32 pagemap_used;
    u64 used_bytes;       // slab/extent 已用容量（region/extent 粒度）
    u64 total_bytes;      // kemalloc 当前管理的容量
    u64 free_bytes;       // total - used
    u64 alloc_calls;
    u64 free_calls;
    u64 alloc_fail_calls;
};

status debug_snapshot(snapshot_t* out);

// 把所有 per-CPU cache 清空回 bin（测试期对账用；不与其他线程并发调用）。
status debug_drain_caches();

struct cache_stats_t {
    u64 alloc_hit;
    u64 alloc_miss;
    u64 free_hit;
    u64 free_miss;
};
cache_stats_t debug_cache_stats();

}  // namespace kemalloc
