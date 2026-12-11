#pragma once

// page -> span 元数据映射（slab 与 extent 共用）。
//
// 实现：开放寻址哈希（线性探测 + tombstone），key = 页对齐地址，
// value = slab_meta_t* / extent_meta_t*（由 magic 区分）。桶数组按页从
// 移植层申请；负载（含 tombstone）超过 70% 时扩容重建。
//
// 一个 span 的每一页都登记同一个 meta 指针，因此任意 region 内地址都能
// O(1) 反查（ptr 不必是 region/extent 起点）。地址不假设物理窗口。
//
// 锁：内部一把 irq-safe 自旋锁（叶子锁）。约定：可在 bin / extent 锁内调用
// （bin/extent -> pagemap），反向不允许；lookup 不调用任何上层。

#include <stddef.h>
#include <stdint.h>

#include "memory/kemalloc/kemalloc.h"

namespace kemalloc {
namespace pagemap {

struct stats_t {
    uint32_t capacity;    // 桶数（2 的幂）
    uint32_t used;        // 有效 key 数
    uint32_t tombstones;
};

status init();

// 登记 [base, base+bytes) 的每一页 -> meta；已存在的 key 会被覆写。
// 失败（扩容取页失败）返回 false，已登记部分保持原状。
bool insert_range(void* base, size_t bytes, void* meta);

// 注销 [base, base+bytes) 的每一页。
void remove_range(void* base, size_t bytes);

// 返回 ptr 所在页登记的 meta；未登记返回 nullptr。
void* lookup(void* ptr);

stats_t stats();

}  // namespace pagemap
}  // namespace kemalloc
