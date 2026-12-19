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
#include <stdint.h>

namespace kemalloc {

enum class status : uint8_t {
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
    uint8_t align_log2 = 3;
};

// extent 实现上限（与 extent.cpp 的 free-list 页数上限一致）。
static constexpr uint32_t KEMALLOC_EXTENT_MAX_BYTES = 4u * 1024u * 1024u;

// 跨 CPU double-free 检测口径：同一 per-CPU cache 内压栈时立即扫描检出；
// 跨 CPU/线程释放要等到该 cache flush 回 bin 时由位图检出，**不保证即时**。
// 测试不得依赖跨线程 double-free 的即时报错。

// ── 边界参数（BSS，enable() 读取一次）─────────────────────────────────────
void set_small_max(uint32_t bytes);
uint32_t small_max();
void set_max(uint32_t bytes);
uint32_t max_allocation();
void set_max_cpus(uint32_t cpus);
uint32_t max_cpus();

// ── 生命周期 ──────────────────────────────────────────────────────────────
status enable();
status per_cpu_init(uint32_t cpu);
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
    uint32_t slab_count;
    uint32_t slab_allocated;   // 含 per-CPU cache 暂存的 region
    uint32_t extent_live;      // 已分配 extent 个数
    uint32_t extent_free;      // 空闲 extent 个数
    uint32_t extent_live_pages;
    uint32_t extent_free_pages;
    uint32_t meta_slots_used;
    uint32_t pagemap_capacity;
    uint32_t pagemap_used;
    uint64_t used_bytes;       // slab/extent 已用容量（region/extent 粒度）
    uint64_t total_bytes;      // kemalloc 当前管理的容量
    uint64_t free_bytes;       // total - used
    uint64_t alloc_calls;
    uint64_t free_calls;
    uint64_t alloc_fail_calls;
};

status debug_snapshot(snapshot_t* out);

// 把所有 per-CPU cache 清空回 bin（测试期对账用；不与其他线程并发调用）。
status debug_drain_caches();

struct cache_stats_t {
    uint64_t alloc_hit;
    uint64_t alloc_miss;
    uint64_t free_hit;
    uint64_t free_miss;
};
cache_stats_t debug_cache_stats();

}  // namespace kemalloc
