#pragma once

// 全局 size-class bins（每 class 一条 slab 链表 + 一把 bin 锁）。
//
// 慢路径接口，per-CPU cache 的补货/清空都走这里。锁秩序：
//   bin 锁 -> { pagemap, meta_pool }（叶子方向）
//   bin 锁之间互不嵌套（一次只操作一个 class）。
// 新建 slab 在 bin 锁外完成；回锁后先复查 bin，已有空 region 则丢弃新建的
// slab（避免并发重复建 slab）。

#include <stdint.h>

#include "memory/kemalloc/kemalloc.h"
#include "memory/kemalloc/slab.h"

namespace kemalloc {
namespace bins {

status init();

// 取最多 max 个 region；返回值可能小于 max（页后端不足）或 0（OOM）。
uint32_t take_batch(uint32_t class_index, void** out, uint32_t max);

// 单个 region 归还（慢路径 free），返回 slab_give 的结果。
slab_give_result give_one(uint32_t class_index, void* region);

// 批量归还（cache flush）。重复释放/非法指针被跳过并计入 error 计数。
void give_many(uint32_t class_index, void** items, uint32_t n);

// 位图查询：region 是否仍处于已分配状态（含 per-CPU cache 暂存）。
bool region_allocated(uint32_t class_index, void* region);

uint32_t slab_count();
uint32_t allocated_regions();
uint32_t class_slab_count(uint32_t class_index);

// slab 容量统计（字节）：total = 所有 slab 的 region 容量之和，
// used = 已分配 region（含 per-CPU cache 暂存）容量之和。
void byte_stats(uint64_t* total_bytes, uint64_t* used_bytes);

status validate();

}  // namespace bins
}  // namespace kemalloc
