#pragma once

// size class 表（算法参考 jemalloc v5.3.1 `src/sc.c`，按本仓场景重写）。
//
// 常量沿 jemalloc x86_64 默认：
//   LG_QUANTUM = 4（16 B）、LG_PAGE = 12（4 KiB）、SC_LG_NGROUP = 2、
//   LG_TINY_MIN = 3（8 B 起）。
//
// 与 jemalloc 的差异：
//   * 只生成 size <= small_max 的类（本阶段 slab 仅覆盖小对象）；
//   * 保留 size->class / class->size / slab 页数 三张查表；
//   * 生成后做一次独立重算 + 单调性自检（照 `sc.c:228` 的思路，失败返回
//     status::internal_error 而不是 assert）。
//
// SMALL_MAX 可配置到 8 KiB：8 KiB 类 region 恰为 2 页 / 1 region，
// slab 数据页仍是 LCM 结果，不再受「region <= PAGE」限制。

#include <stddef.h>
#include "abi/base_types.h"

#include "memory/kemalloc/kemalloc.h"

namespace kemalloc {
namespace sc {

// 8 KiB：默认 4 KiB 的两倍余量，够「SMALL_MAX 抬到 8K」这条配置路径。
// 超过此上限 enable() 返回 invalid_config。
static constexpr u32 KEMALLOC_SMALL_MAX_LIMIT = 8192u;

// 单个 slab 最多 region 数：最小类 8 B / 1 页 = 512。
static constexpr u32 KEMALLOC_MAX_REGIONS = 512u;
// 位图按 64 位字存；512 bit = 8 字。
static constexpr u32 KEMALLOC_BITMAP_WORDS = KEMALLOC_MAX_REGIONS / 64u;

static constexpr u32 KEMALLOC_MAX_CLASSES = 128u;

struct class_info {
    u32 region_size;      // 该类的 region 字节数（= 类的「尺寸」）
    u32 slab_data_pages;  // slab 中数据页数（LCM(region, PAGE)/PAGE）
    u32 slab_data_bytes;  // slab_data_pages * PAGE
    u32 slab_align_log2;  // alloc_pages 的对齐（ceil_log2(数据页数)）
    u32 nregions;         // slab_data_bytes / region_size
};

// 生成表；small_max 必须 ∈ [8, KEMALLOC_SMALL_MAX_LIMIT]。
status build(u32 small_max_bytes);

u32 class_count();
const class_info& info(u32 class_index);

// 返回能容纳 `bytes` 且 region 对齐满足 2^align_log2 的最小 class 下标；
// bytes == 0 或 align_log2 过大（> 12）返回 -1。
int lookup(size_t bytes, u8 align_log2);

// 生成的表是否可用（build 成功后为 true）。
bool ready();

}  // namespace sc
}  // namespace kemalloc
