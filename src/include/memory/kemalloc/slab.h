#pragma once

// slab 层：一个 slab = [region 0 | region 1 | ...]，元数据走独立侧表。
//
// 布局（Phase 2 修正：不再占尾页）：
//   base                                   data_pages * PAGE
//   | region 0 | region 1 | ... | region n-1 |
//   ^ nregions 个 region，紧密排列，region 大小 = class region_size
//
//   * slab 只向页后端要 slab_data_pages 页（LCM(region, PAGE)/PAGE）；
//   * slab_meta_t 从 meta_pool（独立元数据池，128 B 槽）取，不占数据页；
//   * region 地址 = meta->base + index * region_size，ptr 前无任何头；
//   * 地址 -> slab_meta_t 由核心 pagemap（页对齐开放寻址哈希）反查，
//     free 不依赖调用方给 size。
//
// 不变量：
//   * bitmap 中 1 = region 已分配（含被 per-CPU cache 暂存的对象），0 = 空闲；
//   * free_count == bitmap 中 0 的个数（仅统计 [0, nregions)）；
//   * nregions <= KEMALLOC_MAX_REGIONS（512），bitmap 定长 8 字。

#include <stdint.h>

#include "memory/kemalloc/sc.h"

namespace kemalloc {

static constexpr uint64_t KEMALLOC_SLAB_MAGIC = 0x6B656D616C736C62ULL;  // "kemalslb"

struct slab_meta_t {
    uint64_t magic;
    void* base;              // slab 起始地址（region 0 所在）
    uint32_t class_index;
    uint32_t region_size;
    uint32_t nregions;
    uint32_t free_count;     // 空闲 region 数
    uint32_t data_pages;
    uint32_t reserved;
    uint64_t bitmap[sc::KEMALLOC_BITMAP_WORDS];
    slab_meta_t* next;       // 同 class slab 链表
};

// 创建 slab：数据页来自 os::alloc_pages，元数据来自 meta_pool；成功后
// 已把数据页登记进 pagemap。失败返回 nullptr（不泄漏页/槽）。
slab_meta_t* slab_new(uint32_t class_index);

// 销毁空 slab：注销 pagemap、归还页、归还元数据槽。调用方须保证
// free_count == nregions 且已从 bin 链表摘除。
void slab_destroy(slab_meta_t* meta);

void* slab_take(slab_meta_t* meta);          // 取一个 region；空返回 nullptr
bool slab_valid(const slab_meta_t* meta);

enum class slab_give_result : uint8_t {
    ok = 0,
    double_free,
    invalid_pointer,
};

// 归还 region（必须是 region 起点且当前已分配）。
slab_give_result slab_give(slab_meta_t* meta, void* region);

// 已分配 region 数（= nregions - free_count）；测试对账用。
uint32_t slab_allocated(const slab_meta_t* meta);

// 位图查询（region 起点且已分配才返回 true）。
bool slab_region_allocated(const slab_meta_t* meta, void* region);

}  // namespace kemalloc
