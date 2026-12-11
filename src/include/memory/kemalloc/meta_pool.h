#pragma once

// 元数据池：固定 128 B 槽，按页向移植层取页并切槽，空闲槽用侵入式链表。
// slab / extent 的元数据都从这里取，避免每分配头，也避免每 slab 浪费一页。
//
// 锁：内部一把 irq-safe 自旋锁。允许在 bin / extent 锁内调用（锁序见
// kemalloc.cpp 顶部注释）；池锁本身不回调到 bins/extent，不会形成环。

#include <stddef.h>
#include <stdint.h>

#include "memory/kemalloc/kemalloc.h"

namespace kemalloc {
namespace meta_pool {

static constexpr uint32_t SLOT_BYTES = 128;

struct stats_t {
    uint32_t pages;       // 已从页后端取得的页数
    uint32_t slots;       // pages * (PAGE / SLOT_BYTES)
    uint32_t in_use;      // 已借出槽数
};

status init();
void* alloc_slot();
void free_slot(void* slot);
stats_t stats();

}  // namespace meta_pool
}  // namespace kemalloc
