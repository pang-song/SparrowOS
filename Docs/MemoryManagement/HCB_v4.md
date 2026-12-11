# HCB_v4 — kpoolmemmgr_t::HCB_v3 升级记录

> **历史记录（2026-12-12 M4 辞旧）**：HCB_v2 flat bitmap 已被删除，
> `kpoolmemmgr_t` 只剩 kemalloc facade；本文仅作历史参考，不是现行实现依据。

## 变更概览

从 HCB_v3 (独立的 mixed_bitmap_v2) 升级到 HCB_v4 (BuddyControlBlock_foundation)。

### 核心变更

| 维度 | HCB_v3 (master 9c82200) | HCB_v4 (当前) |
|------|------------------------|---------------|
| 位图编码 | heap-encoded, 1-bit/node | 非 order0 2-bit + order0 1-bit, 4-state |
| 位图大小 | 2 × 2^N bits | 3 × 2^N bits (+50%) |
| 分配算法 | cache → BFS scan_free_block | cache → DFS find_candidate |
| 释放 | internal_split + free_page_without_merge + conanico_free | order_return + 自动坍缩展开 |
| free_count | HCB 成员数组手动维护 | 底座自动维护 |
| 缓存验证 | bcb_bitmap.bit_get（未区分占用/折叠失效） | fnd.is_free（单次位图读） |
| **BUG 修复** | 地址公式 `offset * 32` 不随 order 缩放 | `(offset << order) * 32` |

## BUG 修复：地址计算

这是原 HCB_v3 (master 9c82200) 就存在的 bug，被 v4 移植连带修复。

### alloc 侧

```cpp
// 旧 (v3) — 错误
addr = vbase_ + offset * BYTES_PER_ORDER0 + sizeof(buddy_meta);
// 例: order=3, offset=1 → vbase_ + 32 + 16 = vbase_ + 48
//     但 order-3 块应为 256 字节，offset=1 → vbase_ + 272

// 新 (v4) — 正确
addr = vbase_ + (offset << order) * BYTES_PER_ORDER0 + sizeof(buddy_meta);
// 例: order=3, offset=1 → vbase_ + (1<<3)*32 + 16 = vbase_ + 272 ✓
```

### free 侧

```cpp
// 旧 — ptr_to_offset 无 order 参数，返回 flat byte offset
uint64_t ptr_to_offset(void* ptr) const {
    return ((uint64_t)ptr - 16 - vbase_) / 32;  // 总是除以 32
}

// 新 — 接受 order 参数，按块大小缩放
uint64_t ptr_to_offset(void* ptr, uint8_t order) const {
    return ((uint64_t)ptr - 16 - vbase_) >> (order + 5);  // ÷ (32 << order)
}
```

### 影响

v3 下所有 cache 命中的分配（不同 size）全返回同一地址。测试"通过"是因为：
- 多次分配覆写同一 `buddy_meta`，`magic` 字段被后续 `MAGIC_ALLOCATED` 覆盖后仍然匹配
- `free` 检查 `meta->magic == MAGIC_ALLOCATED` ⇒ 通过 ⇒ 释放错误地址 ⇒ 后续校验不触发
- 实际上是 **隐蔽的数据损坏**

v4 修复后，不同 size 的 alloc 返回不同地址，`flush` 校验通过。实测验证了 11 种不同 size 的分配+释放均正确。

## 受影响的源文件

### src/include/memory/kpoolmemmgr.h

```
─ class mixed_bitmap_v2 : bitmap_t     (40 行, 删除)
─ mixed_bitmap_v2 bcb_bitmap            (成员, 删除)
─ internal_split / free_page_without_merge  (声明, 删除)
─ order_free_count[MAX_ORDER+1]        (成员, 删除)

+ #include "util/BuddyControlBlock_foundation.h"
+ BuddyControlBlock_foundation fnd;      (成员, 新增)
+ bitmap_pbase / bitmap_allocated_size  (成员, 从原 mixed_bitmap_v2 移植)
+ ptr_to_offset 签名: 增加 order 参数   (修改)
```

变化：约 _70 行替换 + 20 行新增_。

### src/memory/kpoolmemmgr_HCBv3.cpp

```
─ idx_from_order_offset / order_offset_from_idx / u64_scan_interval  (~30 行, 删除)
─ 全部 mixed_bitmap_v2:: 方法         (~90 行, 删除)
─ internal_split / free_page_without_merge  (~50 行, 删除)
─ scan_free_block                      (~15 行, 删除)

test_init / online:
  bcb_bitmap.init_existing() / online() → fnd.init()  (替换, 各处均改)

internal_alloc:
  旧: cache → scan_free_block → bit_set0 → 手动 order_free_count
  新: cache(is_free) → find_candidate → split → order_occupy_try
  + 缓存右兄弟链                       (重写, ~60 行)

internal_free:
  旧: conanico_free 手动合并
  新: fnd.order_return (自动合并+坍缩展开)  (重写, ~15 行)

flush_free_count:
  旧: 手动扫描位图
  新: fnd.btree_validation()           (简化, 5 行)

alloc 函数:
  addr 公式: offset*32 → (offset<<order)*32  (修复, 1 行)

cache_pick:
  加入 fnd.is_free 验证                 (修改, 8 行)

offline:
  bcb_bitmap.offline() → 直接清理 bitmap_pbase  (修改, ~25 行)
```

变化：约 _200 行替换 + 80 行新增_。

## 架构变化

```
HCB_v3:
  kpoolmemmgr_t::HCB_v3
    ├─ mixed_bitmap_v2 (独立的 bitmap 实现)
    ├─ internal_split / free_page_without_merge
    ├─ BuddyCache (简单环形缓冲)
    ├─ order_free_count[MAX_ORDER+1] (手动维护)
    └─ flush_free_count (手动扫描)

HCB_v4:
  kpoolmemmgr_t::HCB_v3 (同一种)
    ├─ BuddyControlBlock_foundation (共享底座)
    │   ├─ 4-state 位图
    │   ├─ free_count (自动维护)
    │   ├─ find_candidate / split / order_occupy_try / order_return
    │   └─ btree_validation
    ├─ BuddyCache (保留, is_free 验证)
    └─ order_free_count 已移除 (底座替代)
```

## 测试验证

| 测试 | 结果 |
|------|------|
| test_various_sizes（11 种 size） | PASS |
| test_realloc / test_clear | PASS |
| Stress 1M cycles | PASS (489K alloc, 484K free, 222ms) |
| btree_validation ×10 | ALL CLEAN |

## 启动流程与演化阶段

kpoolmemmgr 的初始化贯穿内核启动的两个阶段：

### 阶段 1：无堆启动期（链接堆已删除）

`multi_heap_enable()` 之前内核**没有堆可用**（链接堆 `first_linekd_heap` 与其
2MB BSS 数据已删除）。这段窗口内：

- 一切对象存储走 BSS + placement new（RawFB / HPET_driver / panic 槽 / uart ring）
- 信息包里的 `phymem_segments` / `free_segs_descriptors_table` 只存只读指针，
  不做堆拷贝
- 若有人误用 `new`：`kalloc` 返回 `REASON_CODE_HEAP_NOT_ONLINE`，
  `operator new` 随即 panic，便于定位误用点

### 阶段 2：多堆时代（per-processor 热点）

`multi_heap_enable()` 现在由 `exec_env_prepare` 在
`page_frame_state_mgr::adopt` 之后、`FreePagesAllocator::Init` 完成之后调用
（不再在 `mem_init` / mmu_init 阶段末尾），完成：

1. 从 FPA 精确分配 HCB_ARRAY 存储与 `pbase→idx` 反查表，经 `PHYACC_VA` 访问
   （2026-12-11 直映射化后不再向 `kspace_vm_table` 预留 VA）
2. 每核 4 个 HCB 的物理堆在 `alloc_heap()` 时按需 `online()`，由 FPA 取 2MB
   物理块 + bitmap，同样经主窗口直映射
3. 此时 FPA 已 `early_alloc_close()`：KMMU 重建的页表页改由 FPA 分配（见
   `pgtable_page_alloc`）

### 阶段 3：宏内核 kalloc（在以上基础之上运行）

`multi_heap_enable()` 之后，`kalloc` 按 2 阶段搜索：

```
Phase 1: 本 CPU 热点堆（hotspot_start ~ hotspot_end），try_lock，优先
Phase 2: 其他 CPU 的 HCB，try_lock，偷取
```

（原 Phase 3 `first_linekd_heap` 自旋回退随链接堆删除；Phase 1/2 都失败时
返回 `REASON_CODE_NO_AVALIABLE_MEM`。）

### 冷堆回收（kpool_sweeper）

- `kthread_ymir` NORMAL 分支 spawn `kpool_sweeper` 内核线程。
- 周期 3s 高精度睡眠（`kthread_sleep_hres(3_000_000)`），单线程遍历全部 HCB。
- “冷堆”判据（同时满足）：
  - `valid`
  - 纯空闲：`used_bytes()==0`、`cache_.entry_count==0`、`free_bit_count==total_bits_`
  - `now - last_alloc_us >= 5s`
- 回收动作：逐堆 `hcb_lock` try-lock（抢不到跳过，下周期再看）→
  `HCB_v2::offline()` 归还 FPA 的 data/bitmap 物理页 → `pbase_idx_remove`。
- `last_alloc_us` 在 `online` / `kalloc` / `realloc` 成功时刷新；
  offline 时清零。后续 kalloc 命中无效 HCB 会按需重新 online。

具体实现见 kpoolmemmgr.cpp `kpoolmemmgr_t::kalloc()`。

```cpp
uint32_t hotspot_start = id << PER_PROCESSOR_MAX_HCB_COUNT_ALIGN2;  // id × 4
uint32_t hotspot_end   = hotspot_start + (1 << PER_PROCESSOR_MAX_HCB_COUNT_ALIGN2);
```

每个 CPU 的 4 个热点 HCB 以 try_lock 方式竞争，不互斥等待，
保证 alloc 路径不会因其他核正在操作同 HCB 而阻塞。

## 分配释放策略

### kalloc 核心策略

1. **CPU 亲和优先**：先扫自己的热点堆，利用 cache 局部性。4 个 HCB 由同一核
   轮询，减少 buddy tree 锁竞争。
2. **try_lock 非阻塞**：热点堆和全局扫描全部用 `spintrylock_try_guard`，
   拿到锁就试，拿不到就下一个，绝不原地旋转。
3. **懒分配**：`alloc_heap()` 在 kalloc 尝试时按需调用 `HCB_v3::online()`
   分配物理页，而非在 `multi_heap_enable` 一次性分配。

### kfree 核心策略

1. **地址反查 HCB**：`find_hcb_by_address()` 用 pbase→idx 平索引表反查
   （2026-12-11 直映射化后不再靠 `heap_area` 的 VA 连续性算线性下标；
   链接堆删除后也不再检查首堆；见 `kpool_phyacc_directmap_draft.md` §3.3）。
2. **单 HCB 锁定**：只锁定指针所属的那个 HCB，不碰全局结构。
3. **不做回收**：HCB 全空后不触发 `offline()`，只标记时间戳
   （见 HCB空闲回收线程设计草案.txt）。

## 未实现：空闲 HCB 回收

kfree 释放最后一笔分配后，HCB 的物理页不会被自动归还。设计了一个
空闲回收线程方案（详见 HCB空闲回收线程设计草案.txt），但尚未实现。
当前的 kfree 路径只执行 buddy tree 层面的合并释放，不释放 HCB 级别
的物理页。

## 与 BCB_v4 的关系

BCB_v4 和 HCB_v4 共用同一个 `BuddyControlBlock_foundation` 底座，但使用场景不同：

| 维度 | BCB_v4 (FreePagesAllocator) | HCB_v4 (kpoolmemmgr) |
|------|---------------------------|----------------------|
| 管理对象 | 物理页框 (4KB) | 堆内小块 (32B order-0) |
| max_order 典型值 | 16~24 | 16 |
| 缓存 | 24×8 多槽, 带 LRU 游标 | 每 order 8 项环形缓冲 |
| 上层建筑 | all_pages_arr, KspacePageTable | buddy_meta 元数据, alloc_flags, realloc |
| 锁策略 | 读写锁 + 每核 stat 剥离 | try_lock, 不旋转 |
| 物理页回收 | 直接释放 | 线程化延迟回收（未实现） |
