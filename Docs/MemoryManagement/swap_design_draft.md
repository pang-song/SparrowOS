# swap 设计草案（对象页模型下的换出/换入）

> 草案 — 2026-12-13 初稿；2026-12-21 增补回收策略 / `mem_wiring` 约定、
> `chunk` 统一 `on_dma` 与 PTE A/D 收割协议（与 `chunk.h` 同步）；
> 2026-12-21 按 `swap_engine.md` 的引擎层澄清重写数据结构 / 两阶段 I/O /
> `swapoff` / 锁与验收口径（`swap_storage_t`、`swap_interval_t`、`swap_bio`、
> `swap_alloc_engine`、`global_swap_storages[64]`）。
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，设计方一句话即可覆盖。
> 决策上下文进 git log；本文件只写「swap 在 content_tree/chunk 模型上怎么长」。
> 引擎实现层（`swap.hpp` 的 `swap_storage_t` / `swap_bio` / `swap_interval_t` /
> `global_swap_storages`、两阶段 I/O、`swapoff` 预分配与回滚）以
> `Docs/MemoryManagement/swap_engine.md` 为准；两文档冲突时由设计方拍板并在
> 同一 commit 同步两处。
>
> 2026-12-21 设计方拍板（与 `content_tree_draft.md` §3 / §8 / §9 / §14 同步）：
> 1. 每棵 `content_tree` 带 publish 前定值、之后只读的 `reclaim_policy`
>    （`writeback_drop` / `swapout`），声明本树脏页写回还是换出及 clean 页同行口径；
>    `content_host_ops` 仍按宿主类型绑定，不按 fs 绑定（tmpfs 与 RavenFS 同
>    `CONTENT_INODE` class，靠各自树的 policy 区分）。
> 2. 树级回收统一由 `content_host_ops::mem_wiring(h, budget_pages, &res)`
>    （`res: reclaimed_pages/scanned_chunks`）驱动：外部安排压力/预算/生命周期与
>    外围锁、读写信号量；内部用公共 CLOCK 近似 helper 按 policy + 宿主 eligibility
>    选 victim 并执行换出/丢弃。
> 3. **回收 eligibility 只跳过 `state == BORROWED` 的别名记录**（alias 不拥有帧，
>    `real_address` 是源 chunk*；其源主会在自身树中被遍历到）；`map_count > 0` 的页
>    **照样必须回收**（通过 unmap-first + 同步 TLB shootdown，不按 `map_count` 跳过）。
>    被只读借用的源页（`borrow_count > 0`）即使 `map_count != 0` 也必须可回收，只是在
>    `swapout` 候选中**最后尝试**（先让普通页/`writeback_drop` 页走，尽量给 alias 退休/CoW
>    机会；源页换出时其别名映射的解除沿用现有 borrow 失效路径，具体实现前置研究见执行规划）。
> 4. 外部不持 `host.lock` 跨回调，`i_rwsem` 不跨整段换出块 I/O；映射页回收一律
>    unmap-first（rmap 收集 → 拆 PTE → 同步 ACK shootdown → 再写盘/翻 state/放帧）。
> 5. 全局水线驱动：低水位唤醒、高水位停，无压力不调用；`target = max(0, high - free)`；
>    `budget_pages = min(remaining_target, batch)` 是全局缺口上限不是每树配额，`mem_wiring`
>    严格不超预算（多页 chunk 按 4K 折算），分批轮转并每轮后重采水位。
> 6. 回收优先级：`writeback_drop` clean drop → `writeback_drop` dirty sync+drop →
>    `swapout` 最后；swap 槽纳入预算、无槽页留 RESIDENT 不杀进程（OOSwap 不是独立
>    kill 事件，OOM 看 RAM+swap 真耗尽）；per-tree 游标不回头重扫、`kAccessed` 二次
>    机会、`scanned_chunks` 大而回收 0 的树本轮跳过并推进游标。
>
> 关联：
> - `Docs/MemoryManagement/swap_engine.md`（引擎实现层：`swap_storage_t` / `swap_bio` /
>   `swap_interval_t` / `global_swap_storages` / 两阶段 I/O / `swapoff` 合流法；本文的
>   机制层与它配套，不重复引擎实现细节）
> - `Docs/MemoryManagement/swap_engine_test_draft.md`（引擎测试矩阵与宿主夹具）
> - `Docs/MemoryManagement/content_tree_draft.md`（页元数据唯一真值；C1 / C5 / C11 / §9 遍历口径）
> - `Docs/MemoryManagement/2026-12-04_对象化页面回收_draft.md`（rmap / 对象回收）
> - `Docs/MemoryManagement/LRU_SWAP设计演进记录.md`（旧 32K 槽草案，历史保留）
> - `Docs/vfs/vfs_0_2_draft.md` §10（0.2.3 / 0.2.6 切片与验收）
> - 代码真值：`src/include/ummu/swap.hpp`、`chunk.h`、`content_tree.h`、`host.h`、
>   `src/ummu/ummu.cpp`（`pure_mem_fault` / `retire_chunk`）、
>   `src/include/block_device.hpp` + `src/block/`（kblk 原盘窗口）、
>   `Docs/LockDiscipline.md`（锁序，改动必须在同 commit 同步）

---

## 0. 一句话

**换入只有一条热路径：被动——访问到才发现 SWAPPED，再换回；因此不建全局
`swap_slot_table`。换出位置编码在 `chunk.real_address` 里，换入沿
`VA → binding → pages.find(off)` 直接找回 chunk；「正在 I/O」用 chunk 的 `kOnDma` +
`dma_gen` 表达（状态仍是 RESIDENT 或 SWAPPED，不新增方向 flag/state）；全局只留
`global_swap_storages[64]`（下标即 `area_id`）与每 storage 的 `swap_storage_t`
（内含 `BCB_fnd_V5` 槽分配包装 `swap_alloc_engine`、interval 映射、预分配的
`swap_io_pool`），由引擎提供两阶段 `swap*_async/wait` 与 `swapoff`。swap 只服务
RAM 背衬页（anon / tmpfs / pure_mem_t）；块背衬页（bdev / RavenFS）走「丢弃 / 写回」，
不占 swap 槽。**

---

## 1. 定位与边界

### 1.1 是什么

- swap 是**内存延伸**：把暂时不用的 RAM 背衬页写到块设备，腾出物理帧；再访问时换回。
- 只服务 **RAM 背衬的匿名页**：`pure_mem_t`（纯 anon）、tmpfs（shmem）、`private_file_t`
  （uelf 私有写段播种后也是私有 anon）。
- 后端在 0.2 分两刀：
  - **0.2.3 第一刀**：`kblk::block_device` 窗口（整盘或分区窗口），无 FS、无 extent、无递归；
  - **0.2.6 第二刀**：普通大文件（swapfile over RavenFS），extent 预解析、零分配、pin。

### 1.2 不是什么（0.2 明确不做）

- **不扛 OOM**：OOM-killer 依赖多进程 + RSS 记账，放 0.4。swap 的压力测试止于容量内。
- **`swapoff` 范围（2026-12-21 先延后 → 0.2.3 swapoff 切片按冻结口径接入）**：
  引擎层契约（无 `swap_slot_table`、资源先行、私有 batch bio 小批 I/O、deferred commit
  整体回滚）见 `swap_engine.md` §6（Phase 0–6 已按该口径落地接口/实现，测试证据由测试组/
  PM 回填）；本文 §10.2 只讲对象侧释放原则。**本切片不做 TRIM/discard、不清零 Linux swap
  头与槽 0 8B 引擎头**（保留 `mkswap` 内容；TRIM 另开 WP）。
- **不做 swap 加密 / 压缩（zswap/zram）**、**不做 hibernation**、**不做多 swap area 优先级**。
- **不把 swap 页放进页缓存**：swap I/O 走直接块 I/O 旁路，否则「为了换出一页而缓存一页」，
  还会递归。

### 1.3 术语

| 术语 | 本文含义 |
|---|---|
| **anon 页** | RAM 背衬、无块设备背衬的页（pure_mem_t / tmpfs / private_file_t 播种后） |
| **file 页** | 块设备背衬的页（bdev 页缓存、RavenFS）；回收走写回/丢弃，不走 swap |
| **slot** | swap 后端上的一个 **order-0（4K）逻辑槽**（`SWAP_SLOT_SHIFT = 12`）；多页 chunk 占 `2^order` 个连续逻辑槽 |
| **swap_interval_t** | 一个 `kblk::block_device` 窗口里的连续页段（`pages_count` / `in_blk_base_lba`）；`swapon` 接收一个 interval 链表 |
| **swap_storage / area_id** | `swap_storage_t` 是一次 `swapon` 的实例；`area_id` 为 0..63，登记在 `global_swap_storages[area_id]`；0.2.3 只有单 area（通常占 id 0） |
| **swap_bio** | 一次请求的调用方持有壳（`c/host/dir/order/page_state`）；引擎两阶段 `swap*_async/wait` 维护其 `base_slot/paddr/bios/phase/status/dma_gen` |
| **active（主动迁移）** | 把已换出页**批量**搬回（`swapoff`）；引擎层 `swap_engine.md` §6 定义，非热路径 |
| **passive（被动换入）** | 访问触发 #PF 才发现 SWAPPED，再换回；唯一热路径 |

---

## 2. 对象模型的落点

SparrowOS **没有全局 `struct page` 数组**，也没有全局帧归属表。页元数据是对象化的：

| Linux | SparrowOS | 说明 |
|---|---|---|
| `struct address_space` | `content_tree`（`src/include/ummu/content_tree.h`） | 每宿主一棵；`pages` = XArray 页索引 |
| `struct page` | `chunk`（`src/include/ummu/chunk.h`） | 可变 order（覆盖 `2^order` 个 4K 页）；记录独立分配 |
| `page->mapping` + offset | `chunk.in_window_off` + 所属 `content_tree` | 页的身份 = (host, window off) |
| 全局 `mem_map` | 无 | 物理帧账本只在 `page_frame_state_mgr`（无归属语义） |

既有约束（`content_tree_draft.md`，本文件不重定义）：

- **C1 单宿主互斥**：一个物理页最多属一个 chunk；**换出后一个 slot 全局只被一个 chunk 记**。
- **C5 生命周期链** binding → host → tree：host refcount 归零时释放 tree，**按 state 释放帧/槽**。
- **C11 fault 只产 chunk、不碰 MMU**：`host->ops->fault(off, out)` 可阻塞做块 I/O 或换入；
  装 PTE / `map_count` / TLB 由 UMMU/#PF 做。

**关键事实**：chunk **换出后仍留在 `content_tree.pages` 里**（记录不随换出销毁，否则丢失
slot 与对象身份）。所以「谁占了这个槽」天然由 chunk 自己持有，不需要反查表。

---

## 3. 为什么不需要 `swap_slot_table`

Linux 需要它，是因为 **PTE swap entry 里只有 slot**、`struct page` 又是全局数组，换入时只能
靠 slot → page/vma 反查；`swapoff` 也只能靠它枚举。

这里正反两个方向都能就地解出：

- **owner → slot**：换出时把槽编码写进 `chunk.real_address`（`chunk.h` 里
  「SWAPPED = 编码槽位（待定）」就是为这个留的）；
- **slot → owner**：换入由 `#PF` 触发，手里有 VA，沿
  `vaddr → binding → content_host + host_off → content_tree.pages.find(off)` 直接找回 chunk
  （= `host->ops->fault` 的既有入口）；引擎请求壳 `swap_bio` 里**直接带 `chunk*`**，
  不需要 slot → chunk 反查。
- 全局只剩 **每个 `swap_storage_t` 内 `swap_alloc_engine`（`BCB_fnd_V5`）的位图**：
  分配、释放、`df`、泄漏对账；再加 `global_swap_storages[64]` 的 `area_id → storage`
  登记表（只用于按 area 找 storage 做 I/O 映射/统计，不是页级反查表）。它们
  **是分配器/登记状态，不是反查表**。

> 一句话：**身份用 offset 找，位置用 chunk 记，I/O 用 `swap_bio`（携带 `chunk*`）回填。** 三处都不用全局反向映射。

`swapoff` 是唯一「需要枚举已换出页」的操作，降级为可选、低频；0.2.3 swapoff 切片按
存活树遍历 + 全量排干落地（§10.2 / `swap_engine.md` §6）。

---

## 4. 数据结构

### 4.1 `chunk` 字段与 flags（2026-12-21 设计方拍板：统一 `on_dma` + A/D）

`chunk.h` 仍是 32B 紧凑布局：`raw_meta` 位域（order/state/flags）+ `real_address` +
`map_count`/`pin_count`/`borrow_count`，原先 4B 尾填充显式改成 `uint32_t dma_gen`。
`state` 保持四个值，**不再新增 `SWAP_IN`（与 `borrowed=3` 冲突）或 `SWAPOUT` flag**：

```c
enum class chunk_state : uint8_t {
    resident = 0,   // 驻留；real_address = paddr（on_dma 写回/换出时仍是 paddr）
    swapped  = 1,   // 已换出；real_address = 槽编码（on_dma 换入时仍是槽）
    faulting = 2,   // 首次抓取、内容尚不可用；等待者阻塞
    borrowed = 3,   // 只读借用别名；real_address = 源 chunk*，别名自身不置 on_dma
};

namespace chunk_flags {
kDirty    = 1u << 0;  // D：内容相对背衬/回写源脏；writeback_drop 页有意义
kOnDma    = 1u << 1;  // 统一 DMA 在途：换入读/换出写/文件写回/首次抓取读
kUptodate = 1u << 2;  // 内容有效可读
kAccessed = 1u << 3;  // A：CLOCK 引用位
kDetached = 1u << 4;  // 既有 borrow/COW 摘链标记
// bit 5..11 保留，恒 0
}
```

- `kWriteback` 收口为 `kOnDma`（不再保留第二个 busy 位）；`writeback.cpp` /
  `writeback.h` / `host.h` 的 sync 协议同步迁移。
- `dma_gen`：每次成功开始 DMA 在 `host.lock` 下单调自增（0 为初始保留值，不回绕/不复用；
  在途与否看 `kOnDma`）；请求保存自己的 generation，完成时校验匹配才允许清
  `on_dma`/`pin_count`，防双 wait/迟到完成误清。
- `on_dma` 与 `pin_count` 分工：`on_dma` 是可见独占 latch（挡新换出/换入/回写/回收/摘树，
  也是 `page_wait` 判据）；`pin_count++` 是寿命钉（内部 DMA 期间保留一个 pin，与现有
  writeback 协议一致）。两者在 `host.lock` 同一临界区由 `chunk_dma_begin/end` 成对维护。
- 复合 flag 转换必须持 `host.lock`；`chunk_dma_end` 校验 generation 后清 `on_dma` 并还 pin。

### 4.2 `content_tree` 新增：页等待队列

`FAULTING` 或 `on_dma` 在途的等待者需要一个睡眠点。**不能睡在 `host.lock` 里**（自旋锁
临界区禁止阻塞）。草案：`content_tree` 增加一个 `bq`/wait_queue 字段（per-tree 粗粒度）：

```c
struct content_tree {
    ...
    uint8_t      klass;
    uint8_t      reclaim_policy; // 草案：writeback_drop / swapout；publish 前定值，之后只读
    ...
    page_index_t pages;
    WaitQueue    page_wait;      // 草案：FAULTING / on_dma 在途的等待者
    // 每树 CLOCK 游标（形态待细化，见 content_tree_draft.md §9）
};
```

等待语义：等待者睡在这里，完成者 `wake_all`，醒来**重查 chunk 状态**再决定继续等还是走。
粗粒度（一棵树一个队列）在 0.2 规模足够；若热点换入频繁再细化。

### 4.3 `chunk.real_address` 换出编码

`state == SWAPPED` 时（含换入在途 `SWAPPED + on_dma`）：

```
bits[63:56]  area_id      // 0..63，对应 global_swap_storages[area_id]
bits[55:0]   base_slot    // 4K 逻辑槽号；多页 chunk 占 [base_slot, base_slot + 2^order)
state == RESIDENT（含写回/换出在途 on_dma）时：
real_address = paddr（chunk 基址，不是槽号）
```

- **唯一编解码入口是 `swap.hpp` 的 `swap_encode_slot` / `swap_decode_area` /
  `swap_decode_base_slot`**；其它代码不得手写位移（`swap_engine.md` §2.2）。
- 槽粒度固定为 **order-0 4K 逻辑槽**（`SWAP_SLOT_SHIFT = 12`）；多页 chunk 需要
  `2^order` 个连续逻辑槽。字节偏移 = `slot << 12`，再经 interval 映射换算成
  `lba = interval.in_blk_base_lba + (slot - logical_page_base) * (4096 / lbs)`
  （kblk 的 LBA 单位 = `logical_block_size`，见 `block_device.hpp`）。

### 4.4 引擎层对象：`swap_storage_t` / `swap_interval_t` / `swap_bio`

引擎实现细节以 `swap_engine.md` 与 `src/include/ummu/swap.hpp` 为准，这里只列对象模型落点
（取代旧草案的 `swap_space` / `swap_area` 命名）：

```c
struct swap_interval_t {          // swapon 输入：一段连续 4K 页窗口
    kblk::block_device* blk;      // 长期借用；假设 gendisk 永恒存在、不热拔
    uint64_t pages_count;         // order-0(4K) 页数，> 0
    uint64_t in_blk_base_lba;     // 该窗口内起始 LBA（设备 LBS 单位）
};

class swap_storage_t {            // 一次 swapon 实例；area_id 登记到全局表
    swap_interval_index* intervals;   // 排序后的区间 + logical_page_base
    uint32_t intervals_count;
    uint64_t pages_count_;            // 总 order-0 槽数（含保留头槽 0）
    uint64_t free_slots_;             // 当前空闲槽数（不含头槽）
    uint64_t in_storage_chunks_;      // 当前 SWAPPED chunk 数（多页 chunk 算 1）
    uint64_t swap_in_pages_, swap_out_pages_; // 累计 4K 页数
    swap_alloc_engine alloc_engine;   // BCB_fnd_V5 外层包装（§4.5）
    swap_io_pool io_pool;             // 预分配 IO 槽池（平铺 kblk::bio + 指针表 + 位图）
    uint8_t area_id_;                 // swapon 分配 0..63；未 active=0xFF
    bool active_, swapoff_in_progress;
    spinlock_cpp_t lock;              // 叶锁：槽/池/计数/状态；不跨 I/O
};

struct swap_bio {                 // 调用方在外部构造并持有；storage 不分配/回收本体
    chunk* c; content_host_t* host;   // 调用方填：目标 chunk / 宿主
    swap_bio_dir dir; uint8_t order; page_state_t page_state;
    swap_storage_t* owner;            // 以下 storage 维护、调用方只读
    swap_bio_phase phase;             // idle/prepared/submitted/waited/done/failed
    uint64_t base_slot, paddr;
    uint32_t bio_count, submitted, dma_gen;
    int status;                       // 首个负 errno
    kblk::bio** bios;                 // 指向 io_pool 内连续切片
    void* io_token;
};

extern swap_storage_t* global_swap_storages[64]; // 下标即 area_id
extern spinlock_cpp_t global_swap_storages_lock; // 叶锁：只保护表发布/摘除/lookup
```

- **不复用 `BuddyControlBlock` 包装层**：它有 per-order 缓存表、还依赖 PFSM 构造，swap
  两样都不要；在 `BCB_fnd_V5` 外面套自己的 `swap_alloc_engine`（见下）。
- `swap_storage_t` 负责 interval 拼装、槽分配、两阶段 bio I/O、`swapoff` 排干；`swap_bio`
  是请求壳，调用方填 `c/host/dir/order/page_state` 后调 `swap*_async`；`*_async` 成功返回 0
  后必须调 `*_wait`，失败时 async 已自行排干并回滚、调用方不得再 wait。
- `swap_io_pool` 只存**预分配的 IO 槽**（`bio_pool_size` 个 `kblk::bio` 原始存储，默认 256，
  `swapon` 时建、析构时毁；`bio_ptrs_pool` 预渲染指针，`slot_bitmap` 记占用），
  **不存 `swap_bio`**；回收路径禁止临时堆分配；池耗尽/无连续段返回 `-EBUSY`（瞬时、可排空
  重试），请求超出池容量（如 `bio_count > bio_pool_size`）返回 `-ENOMEM`（重试无意义）。
- `swapon` 输入 `Ktemplats::list_doubly<swap_interval_t>`，引擎负责排序/校验/拼成连续逻辑
  槽域（`logical_page_base` 从 0 累加）、检查区间不重叠与 LBS 对齐/不越界；多 area 预留
  64 个 id，0.2.3 单 area（通常 id 0）。
- 0.2.6 swapfile over RavenFS 仍在此 storage 抽象上扩展（`file*/inode*` + 预解析 extent 表）。

### 4.5 逻辑槽域构造（含保留头槽）/ 分配 / 释放（带护栏）

**槽域构造**（`swapon` 内 `swap_alloc_engine`）：storage 总槽数 `pages_count` 通常不是
2 的幂，不能只用 `pure_init`（它假定 2^M 全空闲）；且**逻辑槽 0（第一个 interval 的起始
槽）保留为 8B 固定头**（magic/version 等，不参与分配）：

```
M         = ceil_log2(pages_count)          // 建模成 2^M 槽；pages_count>0
usable_lo = 1                              // 槽 0 为 8B 固定头，保留
usable_hi = pages_count                    // 头槽含在 pages_count 内
free_slots_ = pages_count - 1
memset(bitmap, 0, 2^(M+1) bits)
for j in [usable_lo, usable_hi): set leaf bit (1<<M)+j   // 只有可用区叶子 = free
fnd.inherit_init(bitmap, M)     // 数叶子 → free_count[0]，juvenile
fnd.fold_up_from_leaves()       // 归一化成规范 adult 树（返回 loc_code_t，失败转 -EIO）
```

- 与 FPA 构造同一路径（写叶 → `inherit_init` → `fold_up`），但**不读、不写 PFSM**。
- 头部槽 0 由 `swapon` 负责写入并校验 8B 固定头（magic/version 等；不匹配返回 `-EINVAL`，
  不改变 storage/全局表）；不按每个 interval 各扣一槽——逻辑槽数组是连续数组，interval
  映射公式不变。
- 区间外（`[0, usable_lo)`、`[usable_hi, 2^M)`）叶子恒 0 = occupied，`find_candidate`
  永远不会发出去——「掐头去尾/保留头槽」对未来 alloc 透明。
- 代价：`2^M` 最多到 `pages_count` 的 2 倍，位图随之最多 2×——仍是万分之一量级。

**单位约定**：`BCB_fnd_V5` 的 `offset` 是**该阶的块索引**（`slot >> order`），wrapper
对外一律用 **4K 逻辑槽号** `slot`。进 fnd 前 `slot >> order`，出 fnd 后 `blk << order`。

**分配**（`swap_alloc_engine::alloc_slot(order)`，受 `swap_storage_t::lock` 保护；**不得**
持此锁调 FPA/kblk/host.lock/AS/睡眠）：

```
lock
base_order = order
blk = fnd.find_candidate(base_order)      // 返回 base_order 阶的块索引
if base_order > order:
    fnd.split(base_order, blk, order)
    blk <<= (base_order - order)          // 降到 order 阶块索引
fnd.order_occupy_try(order, blk)
slot = blk << order                       // 换回 4K 槽号
// 防御：落在 [usable_lo, usable_hi) 内（正常构造已保证，防构造/合并 bug）
if slot < usable_lo || slot + (1<<order) > usable_hi:
    fnd.order_return(order, blk); return err
unlock; *out_slot = slot                  // 未找到返回 -ENOMEM
```

**允许跨 interval 边界分配**：多页 chunk 的 `2^order` 个连续逻辑槽可以跨多个 interval。
分配成功后由引擎按 `swap_interval_index` 自动拆成多个 `kblk::bio`（每个 bio 覆盖一个
interval 内的连续段）：先填 `swap_bio` 字段，再按 `bio_count` 在 `io_pool` 取连续 IO 槽并
逐槽 placement new 构造 `bios[bio_count]`，这些都在 `*_async` 内处理（`swap_engine.md` §2.1
/ §3.1 设计方定稿口径）。

**释放**（`swap_alloc_engine::free_slot(order, base_slot)`）——**四道护栏，缺一不可**：

```
lock
1) order <= M                                              // 阶合法
2) (slot & ((1<<order)-1)) == 0                            // 对齐
3) slot >= usable_lo && slot + (1<<order) <= usable_hi     // 不还到保留头槽/区间外
4) fnd.order_return(order, slot >> order, rc)            // 传 order 阶块索引；内部三防线：
                                                           // 目标位已 1(双释放)/祖先位 1/子位 1
   error → 原样返回，不吞
unlock
```

v5 的 `order_return` 已拒「双重释放 / 还进更大的空闲块 / 还一个已分裂节点」，wrapper
的 1~3 再挡「错阶 / 错地址 / 越界/保留区」。**配对纪律**：`chunk.order` 是分配阶真值，
分配/释放必须同阶。

> 特别提醒：保留头槽/区间尾部的**保留槽在树里是 occupied**，所以 v5 的双重释放检查
> **不会**拦「误还到保留区」——它看起来像合法的占用块。**只有 wrapper 第 3 道范围护栏能拦**，
> 这就是护栏必须存在的硬理由，不是可选的防御性代码。`swapoff` 对账后仅剩槽 0 的保留占用，
> 不能把它计为泄漏。

### 4.6 为什么用 BCB_fnd_V5（实测依据）

仓库里 v5 已是 FPA 的默认底座（`FreePagesAllocator.h`: `BCB_fnd_V5 fnd;`），
`BCB_fnd_V5.h` 的取舍记录写明 **v4 的 4-state DFS 在 78% 占用下每次 miss 约 512 µs**，
并不是宣称的「与碎片化无关」；v5 回到 **1-bit 堆编码 + free_count 选阶 + 目标层 word
扫描 + next-fit 游标**。

**实测**（`tests/host/BCB_16g_stress`，v5，16 GiB / order-22，峰值 79.29% 占用、高碎片）：

| 动作 | 平均墙钟 | 吞吐 |
|---|---|---|
| buddy 分配 | 97.9 ns | 10.2 Mops/s |
| buddy 释放 | 102.2 ns | 9.8 Mops/s |

对比 swap I/O：4K 命令固定成本约 60 µs（先前实测）→ QD1 约 16.7K 次/s。
**分配器比它喂的 I/O 快约 600 倍**，即使高碎片也不是瓶颈。

> 注意：上面的 10 Mops/s 是 `BuddyControlBlock`（含 per-order cache）的数。
> `swap_alloc_engine` 按设计**不带 cache**，走的是 v5 底座的 word 扫描；BCB_v5 无缓存层
> 已有压测，量级预计仍在 Mops，且瓶颈预计在 I/O，**不再单独补测、不做过度优化**
> （§14 第 8 条）。

**元数据开销**（审计口径）：

| 方案 | 每 4K 槽 | 16 GiB 总量 | 占比 |
|---|---|---|---|
| 平面位图 1 bit/槽 | 1 bit | 512 KiB | 0.003% |
| **BCB_fnd_V5** | **2 bit**（`2^(N+1)` bits / `2^N` 槽） | **1 MiB** | **0.006%** |

即你说的「1 bit/4K → 2 bit/4K，翻两倍」——绝对值仍只有万分之一量级，换来的却是
**O(目标层 word 扫描) 的连续块分配 + 自动合并**，对「chunk.order → 2^order 连续槽」正好。

---

## 5. chunk 状态机（`on_dma` 统一在途）

```
                 ┌────────────── FAULTING（首次抓取；内容尚不可用）
                 │                    │ 完成
                 ▼                    ▼
   (新页) ──fault──► FAULTING ─────► RESIDENT ◄──────────────┐
                                      │  ▲                    │
                        换出写完成     │  │ 换入读完成          │ fault 命中
                                      ▼  │                    │
                                   SWAPPED ──fault──► SWAPPED(on_dma 换入)
                                      ▲                     │
                                      └── 均靠 on_dma 做在途 latch ──┘
```

| 事件 | 起点 | 动作 | 终点 |
|---|---|---|---|
| 首次缺页 | — | 分配帧 + 抓取（文件读 / 零填；可带 `on_dma`） | RESIDENT |
| 换出写 | RESIDENT | `resident + on_dma` → 写 →（unmap-first）→ 提交槽 | SWAPPED |
| 换入读 | SWAPPED | `swapped + on_dma` → 读 → 还槽 | RESIDENT |
| 命中驻留 | RESIDENT | `pin_count++` 交引用 | RESIDENT |
| 等待在途 | FAULTING / `on_dma` | 睡 `page_wait`，醒来重查 | 视最终态 |

**不变式**：

- `state == SWAPPED` 时 `real_address` 必为槽编码（含换入在途 `on_dma`）；
  `state == RESIDENT` 时必为 paddr（含写回/换出在途 `on_dma`）。
- `BORROWED` 别名永不置 `on_dma`、不参与回收/换出；源 chunk 即使 `borrow_count>0`
  且 `map_count!=0` 仍可回收，但在 `swapout` 候选中最后尝试（源页换出前必须解除/失效
  其别名映射，见 §6/§8.1）。
- 换出写完成提交前，必须已把所有 PTE 变 not-present 并 shootdown（`map_count>0` 页不跳过）。
- `pin_count > 0` 的 chunk 不得进入换出；内部 DMA 自身额外持有一个 pin。
- `state` 与 `flags` 互斥性：`Dirty/Accessed` 的语义按 `reclaim_policy` 解释
  （`writeback_drop` 用 D/A；`swapout` 用 A，D 不决定是否换出）；`on_dma` 是跨策略统一 busy 位。

---

## 6. 换出（swap-out）与「另一核正在访问」的竞态

宿主 `mem_wiring`（`swapout` 树，由外部 shrinker 经 §9 契约调用）用公共 CLOCK helper
选中一个 anon chunk 后，**先拆映射、再写盘**（unmap-first）：这样写 swap 期间没有任何核能
直接碰这块帧。引擎层把这次写盘拆成 `swapout_async` + `swapout_wait` 两阶段（`swap_engine.md`
§4），**所有 I/O 成功前不把槽编码写进 `chunk.real_address`、也不释放原帧**（deferred commit）。

```
上层（mem_wiring / kswapd 线程态）:
  1. CLOCK 选 victim；跳过非 RESIDENT / SWAPPED / FAULTING / on_dma 在途 /
     pin_count>0 / `state==BORROWED` 的别名记录；**不按 map_count 跳过**。
     映射页（map_count>0）必须回收：进入引擎前完成 unmap-first
     （rmap 快照保活 → 逐 AS 拆 PTE → 同步 TLB shootdown 等全部 ACK →
     锁内复核/置 on_dma latch 防 fault 重新装 PTE，协议见 §6.1/§11.6；
      拆 PTE + ACK 后无核能经 TLB 碰帧）。
     源页若 `borrow_count>0`（被只读借用）排在 swapout 候选最后尝试；
     其换出前需按既有 borrow 失效路径解除 alias 的映射/引用（不允许仅换出仍被
     alias 映射的源帧）。
  2. 准备 swap_bio（外部持有）：填 c/host/dir=out/order/page_state
     调 swapout_async(bio)

引擎 swapout_async:
  3. host.lock：复核 state==RESIDENT/!on_dma/pin_count==0；
     chunk_dma_begin(c, resident, &bio->dma_gen)  // on_dma + dma_gen++ + pin++
     放锁（短临界区；不得在此改 real_address）
  4. storage.lock：swap_alloc_engine 分配 2^order 个连续逻辑槽；失败清 latch 返回 -ENOMEM
     记录 bio->base_slot、更新在途计数（in_storage_chunks_ 到提交时才 ++）。放锁
  5. 按 chunk.order 与 interval 映射自动拆成 bio_count 个 kblk::bio（跨 interval 时每段一个），
     从 swap_io_pool 取连续 IO 槽 placement new 构造；逐个 submit（可阻塞）
     任一步失败 → 等待已提交 bio 全部完成（排干）→ 归还槽 → chunk_dma_end 清 on_dma/pin →
     归还池 → 返回负 errno（real_address/state 不变，调用方不得再 wait）
  6. 返回 0，调用方必须随后调 swapout_wait(bio)

引擎 swapout_wait:
  7. wait 全部 bio；全成功：host.lock 复核 chunk 仍 RESIDENT/挂在原 host 树 →
     real_address = swap_encode_slot(area_id, base_slot)；state = SWAPPED；
     chunk_dma_end(c, dma_gen) 清 on_dma + 还 pin。放锁
     storage.lock：in_storage_chunks_++、swap_out_pages_ += 1<<order、槽统计更新
     放锁后释放原 2^order 物理帧（步 1 的拆映射+ACK 已完成才到这一步）；wake_all(page_wait)
  8. 有失败：host.lock chunk_dma_end 清 on_dma，保持 state=RESIDENT、real_address 原 paddr；
     storage.lock free_slot(order, base_slot) 归还槽并恢复统计；不释放原帧；wake_all；
     返回首个负 errno
```

> **关键不变量（引擎层 deferred commit）**：`swapout_async` 只占槽、置 `kOnDma` 并 submit；
> **只有 `swapout_wait` 全部成功后才改 `real_address`/state、释放原帧**。失败路径不改
> chunk 状态/槽/帧（槽归还、帧保留），PTE 若已拆则下次访问 fault 会重装（见 §7）。

### 6.1 为什么这样能挡住竞态

- **拆映射 + ACK 之后，没有核能通过 TLB 直接读写这块帧**：写盘期间真正的并发访问只会
  落进 `#PF`，而 `#PF` 拿 `host.lock` 看到 `resident + on_dma` → **不碰帧**，睡 `page_wait`。
- **fault 侧配合**：换出完成醒来后——`SWAPPED` → 换入；`RESIDENT`（换出失败）→ 重装 PTE
  继续。**不丢写**：写访问在拆映射后会 fault，等到换出落地再换入 + 写。
- **两个致命窗口（必须堵死）**：
  1. **不做 ACK 就放帧**（fire-and-forget invalidate）：另一核的 stale TLB 仍映射旧帧 →
     **UAF**。所以「发 IPI」不等于「可以放帧」，要等回执。
  2. **先翻 `state=SWAPPED` 再拆 PTE**：出现「PTE present 指旧帧 + state SWAPPED」→ 写
     fault 误走换入、与旧帧打架。所以顺序必须是「拆 PTE + ACK → 翻 state → 放帧」。

### 6.2 与现有 TLB / PCID 机制的对接

- 用户页失效走 `utlb_invalidate_ipis`（**按 AS 的 PCID 定点**），不是内核 PCID 0 的全局广播；
  **本地核也要 `INVLPG`**（别只管远端）。
- 仓库 v4 shootdown 是 `returnable_ipi_send` / `fly_ipi_send` 的**核间 RPC**，有 confirmed /
  deadline，天然是 ACK 语义；且要求**线程态、IF=1 等待、不持 IF=0 临界区**——kswapd 是内核
  线程，满足；`#PF` / 中断 / panic 路径**禁止**调它，所以换出只能由 kswapd 发起，不能在
  `#PF` 里做。
- **store buffer / 可见性**：ACK 表示目标核已处理失效；但「目标核 ACK 前的数据 store 是否
  已对 kswapd 可见」要在 v4 的 ACK 语义里确认——必要时在回执写前加 `mfence`。这是实现
  细节、不是设计缺口，但未确认前不要把「ACK 即可见」当默认。
  （帧回收本身只依赖「翻译已失效」；store 可见性只影响「写盘副本是否含最后一次写」。）

### 6.3 常见误解

- **`pin_count` 不是这个竞态的解**：它只挡「#PF 正在装 PTE（在途映射）」和 DMA pin，
  挡不住另一核通过**已有 TLB** 的直接访问；后者只能靠拆映射 + shootdown。
- **单 kswapd ≠ 单核**：kswapd 在核 A、用户线程在核 B，竞态照样发生；E1 也不能省这套。
- **present-RO 优化**（读不阻塞、只 W-shootdown）能让写盘期间读继续，但要额外一次
  「写完成后 R/W shootdown」才能放帧；0.2 用 unmap-first 换实现简单，不做该优化。

---

## 7. 换入（swap-in）

入口就是既有的 `host->ops->fault(off)`（C11：可阻塞）。`pure_mem_fault` 扩展成：

```
pages.find(off):
  命中且 resident + on_dma     → 等换出/写回落地，醒来重查
  命中且 state==SWAPPED + 无 on_dma → 换入（见下）
  命中且 SWAPPED + on_dma / FAULTING → 睡 page_wait，醒来重查
  命中且 state==RESIDENT + 无 on_dma → pin_count++，返回（原快路径）
  未命中                        → 原慢路径（分配 order、补零/读盘）

换入（引擎两阶段 swapin_async / swapin_wait，swap_engine.md §5）：
  准备 swap_bio：填 c/host/dir=in/order；page_state 取宿主字段（见 §14 已定）
  swapin_async:
    锁 host：state==SWAPPED 且 !on_dma → chunk_dma_begin(c, swapped, &gen)；
             base_slot = swap_decode_base_slot(real_address)，校验 area_id 属本 storage；
             state 保持 SWAPPED（在途由 on_dma 表示）；已 on_dma/FAULTING → 返回 -EBUSY
             由上层走 page_wait 等待；放锁
    放锁后分配 2^order 连续物理帧（FPA exact，失败清 latch 返回 -ENOMEM；不得持 host/storage 锁）
    按 order / interval 映射拆多个读 bio（槽区间 → 帧），从 io_pool 取槽构造并 submit；
    任一步失败 → 排干已提交 bio → 释放已分配帧 → chunk_dma_end 清 on_dma →
                 保持 SWAPPED 与槽 → wake_all → 返回负 errno（调用方不得再 wait）
  swapin_wait:
    wait 全部 bio；全成功：
      host.lock：real_address = 帧 paddr；state = RESIDENT；chunk_dma_end(c, gen)
      放锁 → storage.lock：free_slot(order, base_slot) 归还槽、in_storage_chunks_--、
              swap_in_pages_ += 1<<order、free_slots_ += 1<<order
      wake_all(page_wait)
    有失败：
      释放已分配帧；host.lock 保持 state=SWAPPED、real_address 仍槽编码；
      chunk_dma_end(c, gen) 清 on_dma；wake_all 让等待者重查/重试；槽不归还；
      返回首个负 errno
  pin_count 的生命周期 pin 在 dma_end 归零后，由调用方按原有语义持引用/装 PTE
```

- **换入即还槽**：数据进了 RAM 磁盘副本作废，`swapin_wait` 提交成功后立刻归还该槽；
  再换出要新槽。
- `SWAPPED + on_dma` 期间 `real_address` 仍是槽（源），目的帧在 `swap_bio.paddr` 里；
  完成时覆写为 paddr。失败清 `on_dma`/还 pin、保持 SWAPPED 与槽，可重试。
- 多页 chunk 任意 4K 缺页都会换入整块（保双桶聚合），随后该 #PF 一并映射块内其余页；
  多 interval 时按段拆成多个 bio。
- `swapoff` 的批量换入复用同一状态机，但帧由 `swapoff` 预先分好、且**全部 plan I/O 成功
  后才 deferred commit**（§10.2 / `swap_engine.md` §6）。

---

## 8. 回收策略与 file 页（bdev / RavenFS）复制回收，不占 swap 槽

### 8.1 每树策略 `reclaim_policy`（2026-12-21 拍板）

`content_tree` 带 publish 前定值、之后只读的 `reclaim_policy`：

| 宿主 / 后端 | `reclaim_policy` | 回收动作（`mem_wiring` 内） | 是否占 slot |
|---|---|---|---|
| `pure_mem_t` / `private_file_t` / tmpfs inode（RAM 背衬） | `swapout` | RESIDENT（clean/dirty）→ 换出到 swap，保留 SWAPPED 记录 | ✅ |
| bdev 页缓存 / RavenFS inode（文件背衬） | `writeback_drop` | clean → **丢弃**（删 chunk、放帧，再 fault 重读）；dirty → 先 `sync` 回写背衬，再丢 | ❌ |

- `content_host_ops` 仍按宿主类型绑定、不按 fs 绑定；`reclaim_policy` 解决同一
  `CONTENT_INODE` class 下 tmpfs（swapout）与 RavenFS（writeback_drop）的策略差异。
  策略字段在树 publish 前由具体后端写一次，之后只读；kswapd 不查 fs 类型。
- 宿主的 `mem_wiring` 必须按自身 eligibility 过滤：`private_file_t` 只换出自己拥有的
  owned RESIDENT 私有页，**跳过 `state == BORROWED` 的别名记录**（alias 不拥有帧，
  `real_address` 是源 chunk*；源主会被其自身树的遍历扫到，别名撤销/归还走现有源
  inode 失效路径）。源 inode 的 `mem_wiring`（如 tmpfs）对 `borrow_count > 0` 的源页
  **不跳过**：它照样可回收，但在 swapout 候选中排最后尝试（先让普通页/文件页回收，
  给 alias 退休/CoW 机会；真正换出前必须解除/失效仍指向该源帧的 alias 映射）。
- 任何宿主都跳过 `pin_count > 0`、`on_dma` 在途、`FAULTING`；**不按 `map_count` 跳过**：
  `map_count > 0` 的页照样回收，但必须先走完 unmap-first + 同步 TLB shootdown（§6）。
- `swapout` 分支通过引擎 `swapout_async/wait` 写盘（§6）；引擎负责 interval 映射、
  跨 interval 拆多 bio、`swap_io_pool` 与 deferred commit，宿主不直接碰 `BCB_fnd_V5`/bio。

### 8.2 文件页动作

- file 页没有「槽」：数据本来就在块设备的固定位置，丢弃即可，重 fault 重读。
- `sync(chunk)`：`chunk_dma_begin(resident)`（置 `on_dma`+gen+pin）→ 放锁 → 写块设备 →
  完成 `chunk_dma_end(gen)`；失败恢复 `kDirty`；state 仍 RESIDENT。
- `mem_wiring` 对 `writeback_drop` 树：dirty 页先 `sync` 成功后再 drop，失败保留 `kDirty`
  不丢帧；clean 且 `!pin && !on_dma` → 删 chunk + 放帧。

> 这与 `content_tree_draft.md` 的 C10 一致：文件背衬（RavenFS/bdev）
> `reclaim_policy=writeback_drop` 且 `sync` 非空；RAM 背衬（`pure_mem_t` /
> `private_file_t` / tmpfs）`reclaim_policy=swapout`。旧 `content_host_ops::evict` 槽
> 不再作为树级回收入口，规划收口为 `mem_wiring` 内部单 chunk helper 或删除。

### 8.3 A/D 双位 CLOCK 与 PTE 脏/引用位收割（2026-12-21）

- **权威在硬件 PTE**：`chunk.kAccessed` / `chunk.kDirty` 只是缓存摘要；CPU 通过已存在
  的可写 PTE 写页时只置 PTE.D，不触发 `#PF`，不会同步到 chunk——「读分配时填 Accessed、
  之后写只落 PTE.D」正是必须补的假阴性。映射页的 A/D 判断前必须扫描 PTE。
- **收割入口**：沿用 `ummu_mark_dirty_from_ptes` 的两段式（`host.lock` 只快照
  `host->rmap` 绑定 → 释放锁 → 逐 `AddressSpace` 扫 present 叶子 PTE →
  锁外 TLB 失效 → 回 `host.lock` 按 host 偏移标 chunk）。扩展为
  `scan_clear_pte_ad` / `ummu_harvest_pte_ad`：PTE.D/A 置位累加 dirty/accessed，
  在 AS 写锁内 cmpxchg 清位，随后失效对应 VA 的 TLB；大页不能静默拆时沿用 `-EIO`
  停止并返回首错。
- **使用时机**：
  1. CLOCK 选 victim 前收割 A：避免所有映射页因 PTE.A=1 永久获得二次机会；
     清 PTE.A + TLB 失效才能让下一轮真实反映最近访问。
  2. `writeback_drop` 的 clean/drop 判定前收割 D：`kDirty==0` 不可信，先补标脏再决定
     drop/sync；回写成功后还要再收割一次 D 才允许 drop（回写期间的新写可能已在 PTE.D）。
  3. `swapout`：`kDirty` 不参与是否换出（内容整页写入 swap）；只需收割 A 供 CLOCK 选择，
     写盘一致性由 unmap-first + shootdown + `on_dma` 阻止并发写保证。
- **写者与锁**：收割只在线程态（kswapd/可睡眠回收）执行，不持 `host.lock` 调
  AS/TLB，不在 `#PF`/IRQ/panic 调用；回收路径零堆分配，不能像现有
  `ummu_mark_dirty_from_ptes` 那样临时 `new[]` 绑定快照，需使用预分配/栈上固定批次。
- **未映射页**：没有 PTE 可收割；由 fault/换入/读写命中路径显式置 `kAccessed`（及
  `writeback_drop` 页的 `kDirty`），CLOCK 消费后再清。

---

## 9. kswapd 收缩入口与 `mem_wiring` 契约

```
外部（kswapd / 压力驱动 / 宿主类型 shrinker）:
  kswapd_shrink():
    low watermark 唤醒，high watermark 停止；无压力不调用 mem_wiring
    target = max(0, high_free_pages - free_pages)   // 全局本轮最多只要这么多 4K 页
    remaining = target
    while remaining > 0:
      按回收优先级轮次选树；每树轮转、一次只给一小批
      budget = min(remaining, batch_pages)          // 不是每树配额/树页数
      host = tree->host，先取生命周期引用保活
      按宿主类型契约安排外围锁 / 读写信号量（不持 host.lock）
      rc = host->ops->mem_wiring(host, budget, &res) // res.reclaimed_pages <= budget
      释放外围锁；remaining -= res.reclaimed_pages；必要时让出
      重采 free_pages；target <= 0 立即停止
      res.scanned_chunks 大而 res.reclaimed_pages==0 的树本轮跳过并推进游标

宿主 mem_wiring（宿主类型实现 + 公共 CLOCK 近似 helper）:
  switch (tree.reclaim_policy):
    swapout:
      eligibility：RESIDENT && real_address!=0 && pin_count==0 && !on_dma &&
        !FAULTING；**跳过 state==BORROWED 的别名记录**；不按 map_count 跳过
      CLOCK 二次机会扫描 kAccessed（先收割 PTE A/D）→ 选 victim；候选排序：
        普通页优先 → borrow_count>0 的源页（被只读借用的）最后尝试
      → 放锁 → unmap-first（rmap 收集/保活 → 逐 AS 拆 PTE → 同步 shootdown；
        map_count>0 页必须走）→ swapout_async/wait
        （§6：latch + 占槽 + kblk 写 → 全成功后翻 SWAPPED + 放帧）
    writeback_drop:
      eligibility 同样跳过 state==BORROWED / pin_count>0 / on_dma / FAULTING；
      clean → 摘 chunk + 放帧丢弃；dirty → sync 成功后 drop；
      在途/失败不丢帧；不按 map_count 跳过，映射页先 unmap-first
```

> `mem_wiring` 与引擎的边界：宿主负责 eligibility/PTE/上层 unmap-first 与选 victim，
> 引擎负责 `chunk_dma_begin/end`、槽分配、`swap_io_pool` 与跨 interval 拆 bio、两阶段
> 提交/回滚；`swap_storage_t::lock` 总是短临界区，不跨 submit/wait/FPA。

**全局预算 / 优先级 / OOSwap（2026-12-21 拍板）**：

- **水线驱动**：只在低水位触发、回到高水位立即停止；`target = max(0, high - free)`
  按 4K 页计，无压力不调用 `mem_wiring`，不做空闲期定时回收。
- **`budget_pages` 语义**：外部每次传 `min(remaining_target, batch)`，是全局缺口上限的
  一部分，**不是每树配额**；`mem_wiring` 严格不超过 `budget_pages`（多页 chunk 按
  `2^order` 个 4K 页折算，整块回收需 `2^order <=` 剩余预算，否则跳过/下批）。
- **分批轮转**：每树一小批（如 32/64 页）后轮转下一棵，一轮后重采水位；只有本轮仅剩
  一棵可回收树时才允许它吃剩余预算。这样 31 GiB DRAM / 16 GiB swap 上一次小压力只
  回收缺口这么多，不会把某一棵树的冷页全换出。
- **回收优先级**：clean `writeback_drop` 文件页 drop（0 写盘/0 swap 槽）→ dirty
  `writeback_drop` 页 sync+drop → `swapout` 树最后；`swapout` 树内普通页优先，
  `borrow_count>0` 的被借用源页最后尝试；外部按 `tree.reclaim_policy`
  分轮次（`writeback_drop` 树排在 `swapout` 树前，树内 clean 先于 dirty 由
  `mem_wiring` 自己处理），不查 fs。
- **swap 槽预算 / OOSwap**：swapout 分支把可用 swap 槽纳入预算（留低水位余量，按
  `2^order` 检查；`swap_storage_t::free_slots()` 供外部参考，最终以 `alloc_slot` 实际
  成功为准）；要不到槽时 `swapout_async` 返回 `-ENOMEM`/槽分配失败，chunk **保持
  RESIDENT、不产生半换出**（latch 已清、无 bio 在途），返回部分结果；外部见 swapout
  持续 0 产出停止空转。OOSwap 不是独立 kill 事件：swap 满只表示匿名回收能力耗尽，OOM
  判定只看 RAM free 低于阈值且 RAM+swap 都无法满足分配。0.2.x 无 OOM-killer，压力测试
  止于容量内；不得存在 “先 OOSwap 杀一轮、还没到 OOM”的路径。
- **防反复薅同一棵树**：per-tree CLOCK 游标只前进/轮转，不得每次从头 `for_each`；
  刚 fault/换入/命中的页置 `kAccessed` 取二次机会（写者前置项见下）；
  `scanned_chunks` 大而 `reclaimed_pages==0` 的树本轮跳过并推进游标。

- 水位 / 预算 / 单 kswapd 沿用 `content_tree_draft.md` §9 与对象化草案 §6/§13。
- 树级回收是 `mem_wiring` 的事：内部按 `tree.reclaim_policy` + 本宿主 eligibility
  分派换出或写回/丢弃；kswapd 不关心底层是 swap 还是磁盘，也不按 class 或 fs 猜策略。
- 公共 CLOCK helper 负责 `kAccessed` 二次机会与 per-tree 游标；各宿主 callback 不复制
  整套循环。`kAccessed` 需由 fault/map/读写命中等访问路径置位（当前仓库无写者，
  落地前置项），clock 扫描时清位决定是否降级。
- **锁 / 读写信号量归属（2026-12-21 拍板）**：外部安排外围锁或读写信号量，
  `mem_wiring` 内部只在短临界区取 `host.lock`；**外部不持 `host.lock` 跨回调**，
  回调内不得持 `host.lock` 睡眠或发 I/O；引擎内部 `swap_storage_t::lock` 与
  `global_swap_storages_lock` 都是叶锁，不与 `host.lock` 嵌套（`swap_engine.md` §7.1）。
  通用 kswapd 不能按 class 硬猜 `i_rwsem`：
  要么宿主类型提供外围 reclaim lock/unlock 钩子，要么按子系统拆 shrinker（VFS
  inode shrinker 自己持 `i_rwsem` 调 inode `mem_wiring`，anon/private 不需要 rwsem）。
  `i_rwsem` 不得跨整段换出块 I/O 长持；外围锁只覆盖候选收集/状态切换窗口，I/O 由
  chunk pin / `on_dma` latch 保护（或 trylock + 版本复核）。
- 旧 `content_host_ops::evict` 槽不再作为 kswapd 的树级分派入口（语义与文件页 drop /
  `mem_wiring` 重叠，规划收口）；`sync` 保留为写回机制。
- 唤醒/停止：低水位唤醒 kswapd，高水位停；口径与 `/proc/meminfo`、kshell `meminfo` 同源。

---

## 10. 释放路径

### 10.1 per-object teardown（局部，无全局反查）

`munmap` / host refcount→0 / proxy sweep 时，手里已有该 `content_tree`，直接
`pages.for_each` 释放**本对象自己的** chunk：

- `RESIDENT` → 还物理帧；
- `SWAPPED` → 还 swap 槽（`on_dma` 换入在途要先等落地）；
- `resident/swapped + on_dma` 在途 → 等落地（等 `chunk_dma_end`/`page_wait` 语义）再处理；
  不得删除正在 `on_dma`/swapoff latch 中的 chunk（否则迟到完成会写悬空记录）。

现有 `retire_chunk`（`src/ummu/ummu.cpp`）只处理 `RESIDENT`，要按 state 补分支。
`SWAPPED` 释放路径：从 `real_address` 用 `swap_decode_area` / `swap_decode_base_slot`
解出 `area_id` 与槽基址 → 在 `global_swap_storages_lock`（叶锁）内查
`global_swap_storages[area_id]` 取得 storage（需保活：storage 在 `swapoff` Phase 6 前不摘表）
→ 放全局锁后持 `storage->lock` 调 `free_slot(order, base_slot)` 归还槽、`in_storage_chunks_--`、
`free_slots_ += 1<<order`（统计口径与 swapin 完成归还一致）。不得在持全局锁/`host.lock` 时
做上述释放或 FPA 操作。

> 阶段 4 落地：统一入口为 `ummu_chunk_release` / `ummu_chunk_release_wait`
> （`src/ummu/chunk_release.cpp`，契约见 `ummu/ummu.h`）：RESIDENT 放帧（可选宿主
> 回调，如 tmpfs）、SWAPPED 经 `swap_storage_t::release_swapped_slot` 还槽、BORROWED
> 只经 `retire_borrowed` 归还借用、`kOnDma`/`FAULTING` 返回 `deferred_busy`（线程态
> IF=1 可先等 `page_wait`；IF=0 不解锁睡眠）。各 teardown 路径先短持 `host.lock`
> 摘链，再锁外分派；tmpfs/pure/sweep 对在途项 defer，host 销毁路径（pure/private/
> bdev）在线程态 IF=1 等 `page_wait` 收敛。`ummu.cpp` 旧 `retire_chunk` 已删除。

### 10.2 `swapoff`（对象侧释放原则；引擎流程见 `swap_engine.md` §6）

> 0.2.3 swapoff 切片（2026-12-29，draft）按冻结口径接入：引擎 Phase 0–6 全量排干 +
> VFS `vfs_swapoff`/`inode_ops::swapoff`/bdev 回调/kshell `swapoff <path>`；实现描述见下，
> 测试结果由测试组/PM 回填。
> **TRIM 口径（覆盖旧句）**：本切片**不做 TRIM/discard**，普通释放也不 trim；不清零
> Linux swap 头（`mkswap` 内容）与槽 0 的 8B 引擎头（保留后同窗口可再次 `swapon`），
> TRIM 留待独立 WP。

这是**唯一**「主动把已换出页批量搬回」的需求（对应 Linux `try_to_unuse`）。

- 不建 `swap_slot_table`；通过全局 `content_tree` 存活链遍历 `pages`（逐桶快照 +
  `host_ref` 保活的 `ummu_tree_registry_scan`/游标，与 kswapd 共用；持桶锁只做 `host_ref`、
  不睡眠/不分配），收集 `state==SWAPPED && area_id==本 storage` 的 chunk（`BORROWED`
  别名/其他 area 不触碰）。
- 入口是 `swap_storage_t::swapoff()`，引擎层 `swap_engine.md` §6 定义全量排干（合流法）：
  - Phase 0 置 `swapoff_in_progress` 冻结新换出/换入（新请求返 `-EBUSY`；sync 桥选 storage
    跳过冻结项），排干在途 `inflight_count_`；`active_` 保持到 Phase6 对账通过；
  - Phase 1 按 `in_storage_chunks_` 快照一次性 `new[]` 预分配 plan/held_hosts/私有 batch
    bio 元数据（不占 `io_pool`），扫描并对每个 SWAPPED chunk
    `chunk_dma_begin(c, swapped, &gen)` 锁存；校验实际收集数 `<=` 快照；
  - Phase 2 用 `get_free_bytes()`/`mem_info` 做 early reject（只作启发式），plan 按 order
    降序排序；
  - Phase 3 逐项 FPA exact 预分配 `2^order` 连续帧（`page_state` 按 plan/host 字段）；
    任一失败逆序 free 全部已分配帧/元数据/清 latch，chunk/槽/`real_address` 零变化；
  - Phase 4 用 swapoff 私有 batch bio 小批 submit/wait（不占 `io_pool`，帧全程持有、槽
    不动）；任一批失败丢弃全部帧、清 latch、不提交任何 chunk；
  - Phase 5 全部成功后 deferred commit（`host.lock` 内置 RESIDENT、`real_address=paddr`、
    `chunk_dma_end`、`chunk_mark_accessed`、`after_swapin_commit`；锁外 `storage.lock` 内
    归还槽、更新 `in_storage_chunks_--`/`swap_in_pages_ += 2^order`/`vm_stat_pswpin_add(2^order)`
    及 `SwapFree`；按 host 去重 `content_page_wake_all`）；提交是纯内存/锁内不可失败；
  - Phase 6 对账（槽全空仅剩槽 0 头、`in_storage_chunks_==0`、无在途）→ storage.lock 清
    active/标志 → `global_swap_storages_lock` 摘 `global_swap_storages[area_id]`（扣
    `SwapTotal`/剩余 `SwapFree`）→ 锁外线程态等 `lookup_refs_ == 0`（不持锁睡眠）→ 注销
    gendisk window claim → 释放引擎资源；不满足则返回 `-EBUSY/-EIO` 不摘表。`swapoff()`
    不 `delete this`，由 bdev 回调在成功返回后锁外 delete。
- 对象侧约束：`on_dma` 在途 chunk 必须先等落地；teardown/truncate 不得删正在 swapoff
  latch 中的 chunk（tmpfs truncate/punch 对非 RESIDENT busy 在可睡眠线程态锁外等落地重试；
  `ummu_proxy_sweep_holes` 在 IF=0 路径接受延迟退休且不丢槽/帧）；`ummu_host_wait_page_ready`
  遇冻结先放 `host.lock` 查询，冻结/`-EBUSY` 走 `page_wait` 重查而非上抛；swapoff 失败
  回滚后所有 chunk 仍 SWAPPED、槽仍占用、可重试。

---

## 11. 并发、锁与零分配

沿用宪法 §3.3 / §3.4.1 与 `Docs/LockDiscipline.md`：

1. **先关中断再上锁**；只用 RAII guard；IF=0 临界区内不睡眠、不发 I/O。
2. **页锁不跨 I/O**：`host.lock` 只用于改 state/flags 和选择 victim，放锁后再发 kblk I/O
   （kblk `submit/wait` 可阻塞，完成记账在提交线程）。
3. **等待睡眠点 = `content_tree.page_wait`**，不是 `host.lock`。
4. **回收路径零分配**：slot 来自位图、写回/换入的 bio buffer 在 swapon/挂载时预分配并 pin；
   `swap_io_pool` 在 `swapon` 时预分配平铺 `kblk::bio` 槽 + 指针表 + 占用位图（默认
   `bio_pool_size=256`），`swap_bio` 由调用方外部构造持有；回收途中不进堆、不触发分配
   （否则「为回收一页而分配一页」）；`-EBUSY` = 瞬时占用/无连续段（排空重试），`-ENOMEM` =
   请求超出池容量/帧真实不足，不做临时分配。上层遇 `-EBUSY` 主动 `wait` 在途回收槽或走
   批量 helper 打满管线（§14 第 10 条）；`*_async` 内部不阻塞等槽。
   `swapoff` 属低频管理员线程态，可一次性分配自己的 plan/`swap_bio[]`，但不占 `io_pool`。
5. **锁序先成文再写代码**：`global_swap_storages_lock`、`swap_storage_t::lock`、
   `host.lock`、`AddressSpace.lock` 的先后次序写进 `Docs/LockDiscipline.md`（锁改动同 commit
   同步）；`swap_engine.md` §7.1 列新锁行。草案方向：
   - `global_swap_storages_lock` 与 `swap_storage_t::lock` 都是**叶锁**（只保护表发布/摘除/
     lookup 与 storage 槽域/池/计数），**不嵌套** `host.lock`/`AddressSpace`，不持锁做
     I/O/FPA/睡眠；
   - `host.lock` 与 `swap_storage_t::lock` **不嵌套**（禁止 `host.lock → storage.lock`
     与 `storage.lock → host.lock` 两条新边）：先 host 下状态/latch、放锁，再 storage 下
     槽分配/统计，分别短临界区完成；
   - 外围锁 / 读写信号量由外部按宿主类型契约安排，**不持 `host.lock` 跨 `mem_wiring` 回调**，
     `i_rwsem` 不跨整段换出块 I/O 长持；`reclaim_policy` publish 后只读，读取无需锁。
   - `page_wait` 队列锁复用 `task_wait_queue::lock`（`> task_lock > sched_lock`），
     「判状态 + 入队」同临界区，唤醒 `bq_flush_pending` 出锁调用，不与 `host.lock` 嵌套。
6. **TLB shootdown 约束**（TLB v4 R1/R3）：只在 kswapd 线程态、不持任何 IF=0 自旋锁、
   等待段 IF=1 时调用；`#PF` / 中断 / panic 路径禁止调。换出流程：
   host.lock 快照/收集 → 逐 AS 短临界区拆 PTE → 放全部锁后同步 shootdown → 引擎 I/O；
   `swap*_async/wait` 要求线程态 IF=1（可阻塞 submit/wait），不得在 IRQ/NMI/panic 或持
   IF=0 临界区调用。
7. **swap 独占窗口 / 不重叠**：swap 窗口与 bdev 页缓存 / RavenFS 区域地址不重叠（同一块盘
   也要划开），避免 alias；由 `gendisk` 上的区间登记树统一查重/登记（整盘/分区/bdev/
   RavenFS/swap 窗口都注册，新窗口有交集返回 `-EBUSY`/`-EEXIST`，`swapon` 先全量换算
   gendisk 坐标查重再原子登记，失败回退已登记项与资源；细节见 `swap_engine.md` §8.8）。
8. **rmap 与 munmap 的并发**：kswapd 收集的 `(AS, vaddr)` 必须保证 interval/AS 在
   shootdown 完成前不被 munmap 释放——要么持 `process_vm_table.lock` 收集（遵守
   `vm.lock > host.lock`，禁止反向），要么对 AS/interval 加引用；收集完放锁再逐 AS 拆 PTE。

---

## 12. 硬约束清单（违反即该 commit 未完成）

1. 换入只有被动 fault 一条热路径；不得引入「主动批量找回」的热路径依赖。
2. 不建全局 slot→owner 反查表；位置只记在 `chunk.real_address`（唯一编解码入口
   `swap_encode_slot` / `swap_decode_*`）；`global_swap_storages[64]` 只是 area_id →
   storage 登记表，不是页级反查表。
3. **换出 = unmap-first**：先拆 PTE + **同步 ACK shootdown**，之后才可写盘/翻 state/放帧。
   禁止 fire-and-forget invalidate 后放帧（UAF）；禁止先翻 SWAPPED 再拆 PTE。
4. `pin_count>0` 不换出；`DIRTY` file 页先回写再丢。
5. 回收路径零分配；页锁不跨 I/O；不在自旋锁内睡眠；`swap_io_pool` 耗尽/无连续段返回
   `-EBUSY`（排空在途后可重试），请求超出池容量/帧不足返回 `-ENOMEM`，不做临时分配；
   `*_async` 不内部阻塞等槽；`swap_bio` 由调用方外部构造持有。
6. `#PF` / 中断 / panic 路径**禁止**调 TLB shootdown（v4 R1）；换出只能由 kswapd 线程发起；
   `swap*_async/wait` 只在 IF=1 线程态调用。
7. swap 页不进页缓存；swap 元数据（extent 表、`swap_alloc_engine` 位图、`swap_io_pool`、
   plan/swap_bio 等）pin 住不可换出。
8. `SWAPPED` chunk 记录必须保留在 `pages` 里，直到换入或 teardown。
9. 锁序变更同 commit 同步 `Docs/LockDiscipline.md`。
10. 回收策略按 `tree.reclaim_policy` + 宿主类型 `mem_wiring` 分派；不得按 class/fs
    猜换出还是写回，也不得为 fs 另起 `content_host_ops` 表。
11. **BORROWED 规则**：只跳过 `state == BORROWED` 的别名记录本身（它不拥有帧，源主会被
    遍历到）；`private_file_t` 的 alias 永不换出。被借用的源页（`borrow_count>0`）与
    `map_count>0` 页**都必须可回收**：源页在 swapout 候选中最后尝试，换出前通过现有
    borrow 失效路径解除 alias 映射/引用；不允许仅回收仍被 alias 映射的源帧。
12. `mem_wiring` 是树级唯一外部回收驱动；外部不持 `host.lock` 跨回调，`i_rwsem` 不跨
    整段换出块 I/O 长持。**不按 `map_count>0` 跳过**：所有映射页回收前必须 unmap-first
    + 同步 TLB shootdown。
13. 全局水线目标驱动回收：`target = max(0, high - free)`，`budget_pages` 是全局缺口
    上限的一部分而非每树配额，`mem_wiring` 严格不超预算；分批轮转树并每轮后重采水位。
    无压力不调用，禁止空闲期定时回收。
14. 回收优先级固定为 clean 文件页 drop → dirty 文件页 sync+drop → swapout；swap 槽纳入
    预算，无槽页保持 RESIDENT 不杀进程；OOSwap 不是独立 kill 事件（OOM 看 RAM+swap
    真耗尽）。per-tree 游标不回头重扫，`kAccessed` 二次机会，空转树推进游标跳过。
15. **引擎两阶段/deferred commit 不变量**：`swapout_async` 失败须自行排干已提交 bio、
    还槽、清 latch，调用方不得再 wait；`swapout_wait` 全部成功前不得把槽编码写入
    `real_address`、不得释放原帧；`swapin_wait` 成功即还槽，失败保持 SWAPPED 与槽、
    释放新帧；`swapoff` 任一阶段失败整体回滚，chunk/槽/`real_address` 零变化、无半状态。
16. `swapoff` Phase 6 之前不得摘除 `global_swap_storages[area_id]`；storage 析构前必须
    无在途 `swap_bio`。
17. 多页 chunk 的 `2^order` 个逻辑槽允许跨 interval 分配，由引擎按 interval 自动拆成
    `bio_count` 个 bio（每个 bio 覆盖一个 interval 内连续段）；不得假设 `bio_count==1`。

---

## 13. 验收（0.2.3 真压力，不通过就停）

1. **anon 换出**（tmpfs + `pure_mem_t`）：吃超物理内存 → 换出到原盘窗口 → 再访问（被动换入）
   校验和一致；换入归还该槽；teardown 后 BCB `free_bytes` 回满（位图全清）。
2. **bdev 干净页丢弃**：只读页缓存吃超内存 → kswapd 丢弃 → 再 fault 从 kblk 重读一致。
3. **bdev 脏页写回**：读写 mmap 写脏超内存 → kswapd `sync` 写回 → drop → 重读一致；
   `Dirty/Writeback` 计数回落。
4. **混合压力**：anon + tmpfs + bdev-dirty 同存，三类页各走对政策；无「换入需换入」递归；
   回收途中零分配。
5. **并发（换出竞态）**：SMP 双核下，kswapd 持续换出，同时另一核高频读写同一批页：
   - 写访问必须「阻塞到换出落地 → 换入 → 写」，**不丢写**、校验和一致；
   - 连续多轮无 UAF / 三重故障 / PANIC；
   - 反证：把 shootdown 临时降级成 fire-and-forget（仅测试分支）应能复现崩，证明 ACK 是必需项。
6. **计数器**：`SwapTotal/SwapFree/SwapCached`、`Cached/Dirty/Writeback` 与实际一致；
   `pswpin/pswpout` 有数；与 kshell `meminfo` 同源（0.2.7 收口到 `/proc`）。
7. **边界**：压力止于 swap 容量内，**不触发 OOM**（OOM 0.4）；0.2.3 swapoff 切片已接入
   `swapoff` 全量排干（按 `swap_engine.md` §6 验全量预分配、deferred commit、失败零变化与
   对象侧并发；测试结果由测试组/PM 回填）；**TRIM/discard 仍不在本切片**（保留 Linux swap
   头与槽 0 8B 引擎头）。
8. **回归**：TCG `##KSH_READY##`、无 PANIC、前序切片全绿。
9. **策略隔离与借用保护**：同一 `CONTENT_INODE` class 下 tmpfs 页（`swapout`）走换出、
   RavenFS/bdev 页（`writeback_drop`）走丢弃/写回，各按 `tree.reclaim_policy` 生效；
   只跳过 `state==BORROWED` 的别名记录本身，源主经遍历回收；被借用源页（`borrow_count>0`）
   与 `map_count>0` 映射页同样被回收，其中被借用源页最后尝试 swapout；映射页卸载走
   unmap-first + 同步 TLB shootdown，回收后访问校验和一致、无悬空 PTE。
10. **不过度换出 / 不先 OOSwap**：小压力（远小于 DRAM）只回收到 high watermark，
    有可再生 clean/dirty 文件页时优先 drop/sync，swapout 页数接近 0；swap 槽不足时
    页保持 RESIDENT、不杀进程，压力超过 RAM+swap 后才按 OOM 语义处理（0.2 压力测试
    止于容量内）；`mem_wiring` 实际回收不超过 `budget_pages`，`scanned_chunks` 大而
    回收 0 的树被轮转跳过。
11. **引擎两阶段/回滚**：`swapout_async` 失败（槽不足、bio submit 失败）无残留 half-out
    （chunk 仍 RESIDENT、槽已还、latch 已清、调用方不再 wait）；`swapout_wait` 失败保留原帧
    并恢复 RESIDENT；`swapin_wait` 失败保持 SWAPPED 与槽、释放新帧；`swap_io_pool` 耗尽
    返回 `-EBUSY`（瞬时，排空重试）/`-ENOMEM`（请求超池容量/帧不足），不做临时分配；
    多 interval/跨段 `bio_count>1` 的槽→LBA 拆分
    读回一致；`swapoff` 中途注入 FPA/I/O 失败后 chunk/槽/`real_address` 零变化且可重试；
    `swapoff` 对账后仅剩槽 0 保留头占用、`in_storage_chunks_==0`。
12. **入口与窗口**：`swapon/swapoff` 走 VFS/inode_ops 路径（或 0.2.3 kshell 钩子）由后端
    构造 interval 链表；gendisk 区间登记树拒绝与 bdev/RavenFS/另一 swap 窗口重叠的区间并
    在失败时回退已登记项；`swapon` 校验/写入槽 0 的 8B 固定头，头不匹配返回 `-EINVAL`。

---

## 14. 设计决策记录（原待拍板已逐项收口）

**已定（2026-12-13 设计方口径）**

- **slot 分配用 `BCB_fnd_V5`**（1-bit 堆编码 + word 扫描 + next-fit），取代平面位图 +
  线性扫描；元数据 2 bit/4K（1 MiB/16 GiB）。
- **外部包装 `swap_alloc_engine`，不复用 `BuddyControlBlock`**：不要它的 per-order 缓存表，
  也不要它的 PFSM 构造依赖；单独写构造 + 分配 + 释放。
- **构造按「掐头去尾 + 非 2 的幂」处理**：`M=ceil_log2(pages_count)`，区间外叶子置
  occupied，走 `inherit_init → fold_up_from_leaves`，见 §4.5。
- **释放带护栏**：阶 / 对齐 / 是否落在可用区间 / v5 内部三道防线，缺一不可，见 §4.5。

**已定（2026-12-21 引擎层澄清，见 `swap_engine.md` / `swap.hpp`）**

- **对象与命名**：旧 `swap_space`/`swap_area` 收口为 `swap_storage_t`（含 `swap_interval_t`
  排序映射、`swap_alloc_engine` 槽分配、`swap_io_pool` 预分配 IO 槽、槽/页计数、`area_id`、
  `lock`），全局表 `global_swap_storages[64]` 下标即 `area_id`（0..63；0.2.3 单 area 通常
  为 0），`global_swap_storages_lock` 为叶锁；`swapon` 成功才登记、`swapoff` Phase 6 前不摘表。
- **槽粒度与槽编码最终版**：槽固定为 **order-0 4K 逻辑槽**（`SWAP_SLOT_SHIFT=12`）；多页
  chunk 占 `2^order` 个连续逻辑槽；`chunk.real_address` 编码固定为
  `[63:56] area_id / [55:0] base_slot`（`RESIDENT` 永远是 paddr，`SWAPPED` 永远是槽编码），
  唯一编解码入口 `swap_encode_slot` / `swap_decode_area` / `swap_decode_base_slot`。
- **单 storage 多 interval 连续逻辑槽域**：`swapon` 收 `list_doubly<swap_interval_t>`，排序/
  校验后拼成连续逻辑槽号数组；逻辑槽 0 保留为 8B 固定头，`usable_lo=1`、`usable_hi=pages_count`，
  `swapon` 写入/校验头，不匹配返回 `-EINVAL`；**多页 chunk 的连续逻辑槽允许跨 interval 边界**，
  引擎按 interval 自动拆成 `bio_count` 个 `kblk::bio`（先填 `swap_bio`，再在 `*_async` 内
  从 `io_pool` 取连续槽并逐槽 placement new 构造）。
- **两阶段阻塞 I/O 与 deferred commit**：`swapout_async/swapin_async` 只做 latch/占槽/分配帧/
  构造 bio/`submit`，返回 0 后必须调 `*_wait`；async 失败自行排干已提交 bio 并回滚，调用方
  不得再 wait。`swapout_wait` 全部成功前不得改 `real_address`/state、不得释放原帧；`swapin_wait`
  成功即还槽、失败保留 SWAPPED 与槽并释放新帧；`*_wait` 第二次调用返回 `-EINVAL`。
- **请求壳与零分配池**：`swap_bio` 由调用方在外部构造/持有（storage 不分配/回收其本体）；
  `swap_io_pool` 只预分配 `bio_pool_size`（默认 256）个 `kblk::bio` 原始槽 + `bio_ptrs_pool`
  + `slot_bitmap`，回收路径不堆分配；`-EBUSY` = 瞬时占用/无连续段（排空重试），
  `-ENOMEM` = 请求超出池容量（如 `bio_count > bio_pool_size`，重试无意义）；`*_async`
  fail-fast 不内部等槽，上层可在遇 `-EBUSY` 时先 wait 已在途请求回收槽后重试，或用批量
  helper 打满管线。
- **`swapoff` 合流法定稿**：冻结 → 按 `in_storage_chunks_` 快照预分配 plan 元数据 → 存活树
  遍历 + `chunk_dma_begin` latch → `get_free_bytes()` early reject（仅启发式）→ 按 order 降序
  全量 FPA exact 预分配帧 → 小池分批 submit/wait → 全部成功后 deferred commit（置 RESIDENT、
  还槽、`chunk_dma_end`、wake）→ 对账并摘表；任一阶段失败逆序释放全部资源、清 latch，
  chunk/槽/`real_address` 零变化。不采用“逐块提交失败再 swapout 补偿”。
- **`page_state` 来源**：swapin 使用的 `page_state_t` 由宿主（`content_host`）增加字段专门昭示，
  而非引擎按 class 猜；`swapoff` 由 plan 从 `tree->host` 字段推导（设计方口径，落地待
  `host.h` 同步）。
- **设备生命周期剪枝**：`kblk::block_device`/`gendisk` 假设永恒存在、不坏、不热拔；不做
  pin/unpin/refcount/租约/offline 协调，`swap_interval_t.blk` 长期借用；I/O 仍按 `-EIO`
  回滚，但不处理设备消失。
- **入口与窗口登记（方向）**：对齐 Linux `swapon/swapoff(path)` 形态，在 `inode_ops` 增加
  `swapon`/`swapoff` 回调（块设备/special inode 后端按真实占用构造 interval 链表并调
  `swap_storage_t`）；在 `gendisk` 上挂零分配区间登记树统一注册整盘/分区/bdev/RavenFS/swap
  窗口，`swapon` 先全量查重交集再原子登记，失败回退；具体 syscall `SPARROW_NR_*`/头字段待定。

**已定（2026-12-21 回收策略 / A-D，沿用上轮）**

- **回收策略与树级入口（2026-12-21）**：`content_tree` 增加 `reclaim_policy`
  （`writeback_drop` / `swapout`，publish 前定值、之后只读）；`content_host_ops`
  仍按宿主类型绑定、不按 fs 绑定。树级回收统一 `mem_wiring(h, budget_pages, &res)`
  （`res: reclaimed_pages/scanned_chunks`）：外部安排压力/预算/生命周期与外围锁、
  读写信号量，内部公共 CLOCK helper 按 policy + 宿主 eligibility 选 victim；
  只跳过 `state==BORROWED` 的别名记录；源页 `borrow_count>0` 与 `map_count>0` 均可回收
  （映射页必须 unmap-first；被借用源页最后尝试 swapout；`map_count` 永不作为跳过条件）；
  `sync` 留作写回机制，旧 `evict` 槽收口。
- **全局预算/优先级/OOSwap（2026-12-21）**：低水位唤醒高水位停、无压力不调用；
  `target = max(0, high - free)`，`budget_pages = min(remaining_target, batch)`
  是全局缺口上限不是每树配额，严格不超预算，分批轮转并重采水位；回收优先级
  clean 文件页 drop → dirty 文件页 sync+drop → swapout；swap 槽纳入预算、无槽页
  留 RESIDENT 不杀进程，OOSwap 不是独立 kill 事件（OOM 看 RAM+swap 真耗尽）；
  per-tree 游标不回头重扫、`kAccessed` 二次机会、空转树据 `scanned_chunks` 跳过。
- **chunk 统一 DMA 位与 A/D 收割（2026-12-21）**：以 `kOnDma` 统一在途 latch（替代
  `kWriteback`/`SWAPOUT`/`SWAP_IN` 的分散表达），配对 `dma_gen` 与 `pin_count++`；
  `kAccessed`/`kDirty` 只是缓存摘要，硬件 PTE A/D 是权威。回收/clean drop 前必须经
  `host->rmap` 扫所有绑定的 PTE，清 PTE A/D + TLB 失效并回标 chunk；回写成功后再收割一次
  PTE D 才可 drop；回收路径禁止堆分配。

**已定（2026-12-21 设计方逐项答疑，原“仍待拍板”收口）**

1. **swap 区域上限 / 多区**：`SWAP_MAX_STORAGES = 64` 就是硬上限（`area_id` 0..63），
   不再搞多区扩展/优先级等花样；0.2.3 单 area 是使用形态，表按 64 预留。
2. **槽 0 保留头与分区级防呆**：`swap_engine` 的 `swapon` 只接受**解析好的**
   `swap_interval_t` 链表，不负责判别分区/文件系统；哪些设备可用是 VFS/inode 回调层的事情：
   块设备上必须是 **Linux 兼容的 swap 分区**才允许 `swapon`，并必须显式防呆——遇到
   RavenFS v2.0 / ext / ntfs / btrfs 等已有文件系统直接拒绝 `swapon`。引擎内部逻辑槽 0 仍保留
   为不可分配的保留头槽（`usable_lo=1`，头字段内容属实现细节，不阻塞设计）。
3. **等待队列粒度**：定为 **per-`content_tree`**（`content_tree.page_wait`），不细化到页级。
4. **swap-in I/O 失败**：引擎仍按契约返回 `-EIO` 并回滚（保持 SWAPPED 与槽、可重试）；但在
   当前开发期，同样 QEMU 设备模型/硅片上 Linux 正常、本内核失败时应优先怀疑内核 bug，
   **fault 侧对 swap-in I/O 失败选择最暴烈处置：直接 panic 自爆**（不杀进程、不退化零页）。
5. **`swapoff` 落地节奏（2026-12-21 原定先不支持；2026-12-29 swapoff 切片按冻结口径接入）**：
   0.2.3 swapoff 切片已落 `swap_storage_t::swapoff()` Phase 0–6 全量排干与
   `vfs_swapoff`/`inode_ops::swapoff`/bdev 回调/kshell `swapoff <path>` 入口；实现对齐
   `swap_engine.md` §6，测试验收证据由测试组/PM 回填。
6. **`map_count` 语义**：永远按 **present PTE** 计数；换出拆 PTE 后归零、换入重装再计；
   回收决策只用 `pin_count`，不靠 `map_count`；记账继续用 `chunk_map_count_add/sub` 对称维护。
7. **TRIM 时机（口径更新，2026-12-29 冻结）**：**释放不 trim；本切片 `swapoff` 也不做
   TRIM/discard**（不调 discard/`write_zeroes`、不清零 Linux swap 头或槽 0 8B 引擎头，
   保留 `mkswap` 内容；旧「`swapoff` 时 trim」留作后续独立 WP，不再作为本切片验收项）。
8. **`swap_alloc_engine` 无 cache 实测**：不需要再单独测——BCB_v5 无缓存层已有压测；瓶颈
   预计在 I/O，不做过度优化。
9. **`swap_io_pool` 耗尽语义（定稿）**：
    - **必须区分**：`-EBUSY` = 瞬时占用/无连续段，已有在途 bio 完成归还槽后即可满足（调用方
      应排空/重试）；`-ENOMEM` = 请求本身不可满足（例如 `bio_count > bio_pool_size`，池物理
      容量装不下；或 `swapin_async` 物理帧分配真实不足），重试无意义。
    - 底层 `swap*_async` 保持 **fail-fast**：不在 async 内部阻塞等槽，不做单请求“降级拆更小
      分段”；async 失败仍自行排干/回滚该请求已提交的 bio。
    - 管线打满由上层编排负责：调用方（kswapd/`mem_wiring`）维护在途 `swap_bio` 列表，遇
      `-EBUSY` 主动 `swap*_wait` 已提交请求回收 IO 槽后重试；也可在 `swap_storage_t` 提供轻量
      批量 helper（调用方传栈上/自己持有的 `swap_bio[]`，内部循环 async、遇 `-EBUSY` 回收
      已提交请求后继续、最后 wait 剩余），逐 bio 独立提交/回滚（允许部分成功），不新增存储
      状态机，不改变 `swap_bio` 由调用方持有、`io_pool` 不分配 `swap_bio` 的约定。
    - `swapoff` 不使用 per-bio 立即提交的批量 helper，走 §10.2 合流法（全量预分配帧 +
      swapoff 私有 batch bio 小批 submit/wait（不占 `io_pool`）+ deferred commit）。
10. **gendisk 区间登记树**：采用侵入式红黑树节点（嵌在登记项中，零分配），**只做窗口重叠
    查询/查重，不合并区间**——不同 A/B 文件的区间可能交错相邻，合并会破坏归属与语义。
    `swapon` 先换算 gendisk 坐标做全量交集检查再登记，失败回退；区间树锁/锁序与排序键等
    实现细节在落地时同步 `Docs/LockDiscipline.md`。
11. **映射页与被借用页的回收口径（2026-12-21 设计方再确认）**：`map_count > 0` 的页
    **照样必须被回收**，绝不按 `map_count` 跳过；通过 unmap-first + 同步 TLB shootdown 完成。
    eligibility 唯一跳过的对象是 `state == BORROWED` 的别名 chunk 记录本身（alias 不拥有帧，
    其源主会在源树的遍历中被扫到）。被只读借用的源页（`borrow_count > 0`）即使
    `map_count != 0` 也必须可回收，只是在 `swapout` 候选中**最后尝试**（先让普通页/文件页
    走）；源页换出前必须经现有 borrow 失效路径解除 alias 映射/引用，不能换出仍被 alias
    映射的源帧（alias 映射遍历/解除与 unmap-first 的配合列入实现前置研究）。

**阶段 5 落地记录（2026-12-22）**

- 宿主 `mem_wiring` 全链路落地（`ummu_host_mem_wiring_common` + 各宿主 ops 槽）：
  公共 CLOCK/kAccessed 二次机会、PTE A/D 收割（`ummu_harvest_pte_ad`）、映射页
  硬 unmap-first（零分配 `ummu_host_unmap_range_filtered` → disable + 同步 TLB
  失效等 ACK → 复核 map_count==0）、swapout（普通页先、`borrow_count>0` 源页最后；
  换出前 `reclaim_unborrow` 撤 alias PTE/归还 borrow，未清干净安全延迟）、
  `writeback_drop`（clean drop / dirty sync+drop / 失败保留 kDirty 不丢帧 / 缺 sync
  返回 `-EOPNOTSUPP`）；回收路径零堆分配，drop/swapout 成功后由 `ummu_chunk_release`
  释放帧/记录。
- 引擎同步桥 `swap_engine_swapout_sync` / `swap_engine_swapin_sync` 复用两阶段
  `async/wait` + deferred commit；所有 latch 后失败路径统一 `content_page_wake_all`
  （失败也唤醒）；swapout 提交清 `kAccessed`、swapin 提交置 `kAccessed=1`。
- R2 被动换入/等待接通全部宿主访问路径：`ummu_host_wait_page_ready` 统一分派
  RESIDENT/`kOnDma`/`FAULTING`/SWAPPED（policy=swapout 走引擎被动换入）/
  BORROWED（private 语义）；`page_wait` 序数法谓词+入队同临界区、wake_all；
  IF=0 不睡眠返回 `-EAGAIN`；`FAULTING` 占位插入仍沿用各宿主原有原子插入竞争
  （R2.3 完整 fetcher 占位状态机留后续硬化，等待路径已按 FAULTING 处理）。
- `private_file` 源页 SWAPPED 的只读借用按 R2.5：不建 alias，回退私有播种
  `vfs_inode_read_kernel`（源 inode 被动换入已有逻辑页）。
- `#PF` 侧 dev-mode panic：`vm.swap.fault_panic=1`（boot.cfg，缺省 0）时，
  `ummu_faultin_page` 返回 `-EIO` 且故障页 chunk 仍 SWAPPED → `panic_v2` 自爆；
  未配置则沿用原 kill 口径。
- 回收路径零堆分配与 TLB 同步失效已由宿主 L1 fake-AS 测试与 TCG 运行期
  `swaptest` 验证；多 AS/teardown 保活（R1 `bind_id`/`reclaim_refs`）与共享
  tmpfs 多岛并发换入硬化留阶段 6。

**阶段 6 落地记录（2026-12-22）**

- **R1 保活/版本**：`binding_t` 落 `bind_id/owner_vm/prot`；`AddressSpace` 落无锁原子
  `reclaim_state`（dying + refs）与 `as_try_get_reclaim/as_put_reclaim/as_begin_destroy`；
  `ummu_host_rmap_snapshot` 零分配按 `bind_id` 批量 + AS 回收引用；filtered/interval unmap、
  dirty/ad 收割统一 AS 引用 + TLB ACK 后版本复核 + 身份校验扣 `map_count`；
  `process_release_resources` 先置 dying、拆完 interval 后在 AS purge/delete 与 vm delete 前
  无锁 drain refs==0（不再向已释放 AS 发 IPI）。
- **unmap-first 与 latch 顺序修正**：`mem_wiring` 先取 resident `kOnDma` latch（被借用源页
  在 `reclaim_unborrow` 借闸窗口内撤 alias + 拿源 latch）再 unmap-first + 同步 shootdown，
  ACK 后复核 chunk/latch/pin/map_count/borrow 再走 `swap_engine_swapout_latched_sync`；
  关闭「unmap 与 latch 之间 fault 重装 PTE」窗口。
- **共享 tmpfs 多岛并发换入**：`ummu_host_wait_page_ready` 在 `host.lock` 内单赢家
  `chunk_dma_begin(swapped)`，其余等待者睡 `page_wait`（序数法），引擎 latched swapin；
  失败清 latch + wake_all；共享 tmpfs 同页多 AS 并发 fault 只分配/换入一次。
- **借用 alias 竞态**：源页 `reclaim_unborrow` 的 `i_borrow_hold` 覆盖撤 alias → 拿源 latch；
  `borrow_alias`/`classify_pf_hit`/`pf_cow_pin_source` 拒绝源 `kOnDma`；alias pin 在途时源页
  延迟换出、pin 归零后 retire 归还 borrow_count；不会换出仍被 alias 映射的源帧。
- 运行期 `swaptest` 增 `runtime_multi_as_rounds`（多 AS 映射页 unmap-first/换入 3 轮）与
  `runtime_shared_tmpfs_rounds`（多 AS + kthread 双岛并发共享 tmpfs 页换入 3 轮，单次
  swap_in 校验）；宿主 `phase6_concurrency_host_test` 覆盖快照/顺序/版本重查、屏障
  munmap/teardown+drain、alias retire、共享 tmpfs 单 latch 成功/失败唤醒与零分配。

**实现层待办（非设计待拍板）**

- `chunk.h` 已于 2026-12-21 落地 `kOnDma`、`dma_gen`、`chunk_dma_begin/end` 与
  `chunk_is_busy`；`content_tree.h` 的 `reclaim_policy`/`page_wait`/CLOCK 游标、
  CLOCK 游标字段形态、PTE A/D 收割 helper 的批量/零分配接口、`kAccessed` 写者/清位点位、
  `mem_wiring` 返回码细分、外部 reclaim lock 钩子与通用 kswapd 接线、`host.h` 增加 swapin
  `page_state` 字段、树注册表遍历 API、gendisk 区间树落地、`inode_ops` 的 `swapon/swapoff`
  回调、`swap.cpp` 实现，均属实现层排期事项，不再作为设计待拍板项。

---

### 阶段 7 落地补记（2026-12-22，R4/R5）

- **水位配置**：`vm.watermark.low_pct` / `vm.watermark.high_pct`（boot.cfg 去中心化
  消费点；缺省 10/20，1..99，low<high，否则回退 10/20）；`vm_pressure_init()` 在
  kernel_start 早期（FPA Init 后）计算低/高页数；`vm_pressure_notify_if_low()` 在
  FPA alloc 成功释放 BCB 锁后调用，free<=low 才 bump seq/pop/flush；等待者
  `vm_pressure_wait_low` 同锁读 free+seq（无丢唤醒）。free 增加不通知；high 停由
  kswapd 每批重采 free。
- **kswapd**：`src/ummu/kswapd.cpp` 惰性启动（kshell `swapon` 成功后或 `kswapd start`；
  无 swap 默认 boot 不建线程）；预算/轮转/跳过/让出按 §9 与执行规划，空转无产出
  等下一次压力事件；零分配、不调用 FPA alloc、无 swapin 递归触发。
- **计数器**：`memory/vm_stat` 单一真相；`SwapTotal/SwapFree` 在 swapon/swapoff/
  slot alloc/free 同 storage.lock 更新；`pswpin/pswpout` 在 swapin/swapout 成功
  提交更新；`Cached/Dirty` 经 `chunk_account.h` 集中记账；`Writeback` 在
  `chunk_dma_begin/end`（仅 RESIDENT）；`kswapd_steal` 在 `mem_wiring` 成功出口；
  `SwapCached` 恒 0。kshell `meminfo` VM 段 / `vmstat` / `swapcheck` 同源。
- **偏差/边界**：阶段 7 当时 `swapoff` 运行期入口与 TRIM 未做；0.2.3 swapoff 切片已接
  运行期入口与全量排干（`pswpin` 与 `swap_in_pages_` 按 Phase5 成功提交页数 `+= 2^order`
  累计；`SwapTotal` Phase6 摘表减、`SwapFree` 随 `free_slot` 递增并在摘表减剩余，净归零），
  **TRIM 仍不做**；`swapcheck` 对 pswpin/pswpout 与 active storage 用累计 >= 之和核对，
  SwapTotal/SwapFree 精确对账。ktrace/宿主测试见 `swap_engine_test_draft.md` 阶段 7 节。

---

### 阶段 8 硬化与 0.2.3 验收补记（2026-12-22）

- **验收结论**：§13 的 0.2.3 范围 1–12 项全部通过（逐项证据见
  `Docs/vfs/vfs_stability_ledger_draft.md` §5）；阶段 8 当时 `swapoff`/TRIM 按边界延后
  （0.2.3 swapoff 切片已补 swapoff 全量排干与入口，**TRIM 仍延后**）；
  OOM（0.4）、多 kswapd、32K 槽聚合、swapfile over RavenFS（0.2.6）不在本刀。
- **新增压力验收**：宿主 `phase8_stress_host_test` + 运行期 kshell `swapstress`
  （RAM gendisk 碎片化多 interval swap 夹具）：mixed（anon+tmpfs+bdev clean/dirty）
  3 轮、49 槽耗尽保持 RESIDENT/无半换出/计数零漂移/换入还槽后恢复、借用源页
  最后回收（alias PTE/TLB 撤除、无悬空、校验和一致）、共享 tmpfs 多岛 swapin+
  teardown 3 轮、多核并发读写 vs 持续换出/换入 48 轮；每轮 `swap_global_reconcile`
  对账；宿主覆盖 reclaim/kswapd/swapin `operator new` 零分配观测。
- **发现并修复**：kswapd 收缩周期沿用上一周期 mid-bucket `after` 游标会漏扫新
  发布宿主（低水位持续却无二次唤醒）；改为每周期从当前桶头完整扫一轮（保留桶
  轮转起点），见 `content_tree_draft.md` §9.4 与 commit `49bf0125`。运行期
  `kswapdtest` 修正校验阶段临时水位未先恢复导致的二次换出抖动，以及回退路径
  在 `h->lock` 内调 `mem_wiring` 的自锁。
- **延后项**：fire-and-forget shootdown 破坏性反证（需独立隔离构建/专项实验，
  避免污染默认 boot/CI）；已以宿主顺序钩子 + TCG/KVM 真页表多 AS 轮次提供正向
  证据。
- **证据**：宿主 34 个 `run_*` 全绿；TCG `tcg-trace` BOOT_OK/MATCH、run-ci
  压力序列 RESULT=PASS（pswpin/pswpout=314/314、kswapd_steal=366、swapcheck
  ok=1 swapped_chunks=0）；KVM 同序列 swapstress×3 RESULT=PASS（pswpin/pswpout=
  445/445、kswapd_steal=521、swapcheck ok=1 swapped_chunks=0）。

---

## 15. 与 Linux 的对照（为什么这里更简单）

| 维度 | Linux | 本设计 |
|---|---|---|
| swap entry | PTE 里编码 slot | PTE 只标 not-present；槽在 chunk |
| slot → owner | `swap_slot_table` / `swap_map` 反查 | 无表；VA→binding→pages.find |
| I/O 完成 | 全局 page 查表 | 外部持有的 `swap_bio` 带 `chunk*`；两阶段 `*_async/wait` |
| slot 分配/映射 | `swap_map` 数组 + 块设备偏移 | 每 storage `swap_alloc_engine`（BCB_v5）+ interval 映射，可跨 interval 拆 bio |
| 页身份 | 全局 `struct page` | per-object `chunk`（换出后仍保留） |
| 主动迁移 | `swapoff` 常用，靠反查 | 低频；`swap_engine.md` §6 存活树遍历 + 全量预分配 + deferred commit（非热路径） |
| 文件页 | page cache + writeback | 同一套 chunk/rmap；file 页只丢弃/写回，不占槽 |

---

## 16. 参考

- `Docs/MemoryManagement/swap_engine.md`（引擎实现层：storage/interval/bio/两阶段 I/O/swapoff/锁/errno）
- `Docs/MemoryManagement/swap_engine_test_draft.md`（引擎测试矩阵、宿主假盘/FPA 替身）
- `Docs/MemoryManagement/content_tree_draft.md`（元数据真值 / C1-C11 / §9）
- `Docs/MemoryManagement/2026-12-04_对象化页面回收_draft.md`（rmap / 对象回收）
- `Docs/MemoryManagement/LRU_SWAP设计演进记录.md`（历史 32K 槽）
- `Docs/MemoryManagement/BCB_foundation.md`、`BCB_v4.md`（v4 含 DFS，已否）
- 代码：`src/include/memory/BCB_fnd_V5.h`、`src/memory/BCB_fnd_V5.cpp`、
  `src/include/memory/FreePagesAllocator.h`（`BCB_fnd_V5 fnd` 为默认底座）
- 压测：`tests/host/BCB_16g_stress.cpp`（16 GiB / 79% 占用 / ~10 Mops/s，PASS）
- `Docs/vfs/vfs_0_2_draft.md` §10（切片与总体验收）
- `Docs/LockDiscipline.md`（锁序）
- 代码：`src/include/ummu/swap.hpp`、`chunk.h`、`content_tree.h`、`host.h`；`src/ummu/ummu.cpp`；
  `src/include/block_device.hpp` + `src/block/`
