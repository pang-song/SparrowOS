#pragma once

// slab 层：一个 slab = [region...][尾元数据页]。
//
// 布局（本阶段定案，注释即约定）：
//   base                         data_bytes                    total_bytes
//   | region 0 | region 1 | ... | meta page (4 KiB)            |
//   ^ nregions 个 region，紧密排列，region 大小 = class region_size
//
//   * 数据区恰好是 class 的 LCM 页数，region 无尾部浪费；
//   * 元数据占紧随数据区的最后一页，避免「每分配头」；
//   * slab 总字节 = (data_pages + 1) * PAGE，向页后端申请时按
//     ceil_log2(data_pages + 1) 对齐（便于将来 mask 反推的快路径）。
//
// 地址 -> slab 反查：核心不假设物理窗口，调用 os::locate_pages() 拿到
// 包含 ptr 的页块 {base, bytes}（移植层维护分配登记），随后
// meta = base + bytes - PAGE。这样 ptr 之前没有头，尺寸/档位全在尾元数据。
//
// 不变量：
//   * bitmap 中 1 = region 已分配，0 = 空闲；
//   * free_count == bitmap 中 0 的个数（仅统计 [0, nregions)）；
//   * nregions <= KEMALLOC_MAX_REGIONS，bitmap 定长 8 字。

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

slab_meta_t* slab_new(uint32_t class_index);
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

}  // namespace kemalloc
