#pragma once

// extent 大对象层（> SMALL_MAX，<= KEMALLOC_MAX）：页粒度 span。
//
// 元数据来自 meta_pool（不占数据页、不做每分配头），地址 -> extent 复用
// pagemap。空闲 extent 按页数分档挂 singly-linked free-list（first-fit）。
//
// 本阶段只做最小回收：分配时 split，释放时与前后相邻空闲 extent 合并
// （merge）。不做 decay / 水位 / 整段归还策略（Phase 4 sweeper）。
//
// 锁：一把 irq-safe 自旋锁。锁序 extent -> pagemap / meta_pool。

#include <stddef.h>
#include "abi/base_types.h"

#include "memory/kemalloc/kemalloc.h"

namespace kemalloc {

static constexpr u64 KEMALLOC_EXTENT_MAGIC = 0x6B656D616C736578ULL;  // "kemalex"

struct extent_meta_t {
    u64 magic;
    void* base;
    u32 pages;
    u32 is_free;
    u32 reserved;
    u32 reserved2;
    u64 freed_us;    // 进入 free-list 的时刻（老化判据）
    extent_meta_t* next;  // free-list 链接
};

namespace extent {

status init();

// 分配 ceil(bytes/PAGE) 页；align_log2 只允许 <= 12（页对齐即满足）。
// 返回 span 基址；失败返回 nullptr。
void* alloc(size_t bytes, u8 align_log2);

// 释放 extent 起点；ptr 不是 extent 起点时返回 false。
bool free(void* ptr);

bool is_extent(const void* meta);

// 是否为处于已分配状态的 extent 起点。
bool is_live(void* ptr);

// 是否存在空闲 extent（sweeper 慢路径柔和水位用）。
bool has_free();

struct sweep_result {
    u32 spans;
    u32 pages;
};

// 把 freed_us 距 now_us 超过 idle_us 的空闲 extent 归还页后端。
// 锁序：extent -> pagemap/meta_pool -> bcb.lock。
void sweep_idle(u64 now_us, u64 idle_us, sweep_result& out);

struct stats_t {
    u32 live_count;
    u32 live_pages;
    u32 free_count;
    u32 free_pages;
};

stats_t stats();
status validate();

}  // namespace extent
}  // namespace kemalloc
