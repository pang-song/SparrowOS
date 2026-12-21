# swap 设计草案（对象页模型下的换出/换入）

> 草案 — 2026-12-13 初稿；2026-12-21 增补回收策略 / `mem_wiring` 约定。
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，设计方一句话即可覆盖。
> 决策上下文进 git log；本文件只写「swap 在 content_tree/chunk 模型上怎么长」。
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
> 3. `private_file_t` 只换出自己拥有的 owned RESIDENT 私有页，**跳过 BORROWED alias**；
>    源 inode 侧跳过 `borrow_count > 0` 的 chunk，避免换出正被只读借用的源帧。
> 4. 外部不持 `host.lock` 跨回调，`i_rwsem` 不跨整段换出块 I/O；首版 `map_count > 0`
>    的映射页直接跳过，等 unmap-first + TLB shootdown 协议落地再放开。
> 5. 全局水线驱动：低水位唤醒、高水位停，无压力不调用；`target = max(0, high - free)`；
>    `budget_pages = min(remaining_target, batch)` 是全局缺口上限不是每树配额，`mem_wiring`
>    严格不超预算（多页 chunk 按 4K 折算），分批轮转并每轮后重采水位。
> 6. 回收优先级：`writeback_drop` clean drop → `writeback_drop` dirty sync+drop →
>    `swapout` 最后；swap 槽纳入预算、无槽页留 RESIDENT 不杀进程（OOSwap 不是独立
>    kill 事件，OOM 看 RAM+swap 真耗尽）；per-tree 游标不回头重扫、`kAccessed` 二次
>    机会、`scanned_chunks` 大而回收 0 的树本轮跳过并推进游标。
>
> 关联：
> - `Docs/MemoryManagement/content_tree_draft.md`（页元数据唯一真值；C1 / C5 / C11 / §9 遍历口径）
> - `Docs/MemoryManagement/2026-12-04_对象化页面回收_draft.md`（rmap / 对象回收）
> - `Docs/MemoryManagement/LRU_SWAP设计演进记录.md`（旧 32K 槽草案，历史保留）
> - `Docs/vfs/vfs_0_2_draft.md` §10（0.2.3 / 0.2.6 切片与验收）
> - 代码真值：`src/include/ummu/chunk.h`、`content_tree.h`、`host.h`、
>   `src/ummu/ummu.cpp`（`pure_mem_fault` / `retire_chunk`）、
>   `src/include/block_device.hpp` + `src/block/`（kblk 原盘窗口）、
>   `Docs/LockDiscipline.md`（锁序，改动必须在同 commit 同步）

---

## 0. 一句话

**换入只有一条热路径：被动——访问到才发现 SWAPPED，再换回；因此不建全局
`swap_slot_table`。换出位置编码在 `chunk.real_address` 里，换入沿
`VA → binding → pages.find(off)` 直接找回 chunk；「正在 I/O」用 chunk 的 state/flags
表达；全局只留一个 swap 空间分配器（`BCB_fnd_V5`）做分配与对账。swap 只服务 RAM 背衬页（anon / tmpfs /
pure_mem_t）；块背衬页（bdev / RavenFS）走「丢弃 / 写回」，不占 swap 槽。**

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
- **不做 `swapoff`**（低频主动迁移）：见 §10.2。0.2 的换出页在关机 / 进程结束后整体废弃。
- **不做 swap 加密 / 压缩（zswap/zram）**、**不做 hibernation**、**不做多 swap area 优先级**。
- **不把 swap 页放进页缓存**：swap I/O 走直接块 I/O 旁路，否则「为了换出一页而缓存一页」，
  还会递归。

### 1.3 术语

| 术语 | 本文含义 |
|---|---|
| **anon 页** | RAM 背衬、无块设备背衬的页（pure_mem_t / tmpfs / private_file_t 播种后） |
| **file 页** | 块设备背衬的页（bdev 页缓存、RavenFS）；回收走写回/丢弃，不走 swap |
| **slot** | swap 后端上的一个 4K 槽（`slot_shift = 12`） |
| **swap_area** | 一次 `swapon` 的实例；0.2.3 只有一个 |
| **active（主动迁移）** | 把某后端上的已换出页**批量**搬回（`swapoff`）；0.2 不做 |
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
  （= `host->ops->fault` 的既有入口）；块 I/O 完成的 cookie 里**直接带 `chunk*`**。
- 全局只剩 **swap 空间分配器（`BCB_fnd_V5`）的位图**：分配、释放、`df`、泄漏对账。它
  **是分配器状态，不是反查表**。

> 一句话：**身份用 offset 找，位置用 chunk 记，I/O 用 cookie 回填。** 三处都不用全局反向映射。

`swapoff` 是唯一「需要枚举已换出页」的操作，降级为可选、低频、0.2 不做（§10.2）。

---

## 4. 数据结构

### 4.1 `chunk` 新增字段（草案，待设计方确认）

现有布局 28B→对齐 32B，`_pad` 有两字节空位；`flags` 占一字节即可，结构仍 32B：

```c
enum ummu_chunk_state_t : uint8_t {
    UMMU_CHUNK_RESIDENT = 0,   // 驻留；real_address = paddr（chunk 基址）
    UMMU_CHUNK_SWAPPED  = 1,   // 已换出；real_address = 换出位置编码（§4.3）
    UMMU_CHUNK_FAULTING = 2,   // 首次抓取在途（盘上读 / 零填）；等待者阻塞
    UMMU_CHUNK_SWAP_IN  = 3,   // 换入 I/O 在途；real_address 仍 = 槽编码；等待者阻塞
    // SWAP_OUT 不占 state：换出写在途时页仍 resident、可读 —— 用 flag
};

enum ummu_chunk_flag_t : uint8_t {
    UMMU_CHUNK_DIRTY      = 1u << 0,  // file 页脏（anon 不用）
    UMMU_CHUNK_WRITEBACK  = 1u << 1,  // file 页回写在途（state 仍 RESIDENT）
    UMMU_CHUNK_SWAPOUT    = 1u << 2,  // anon 换出写在途（state 仍 RESIDENT）
    UMMU_CHUNK_REFERENCED = 1u << 3,  // CLOCK 引用位
    UMMU_CHUNK_UPTODATE   = 1u << 4,  // 内容与背衬一致（诊断用）
};

struct chunk {
    uint64_t in_window_off = 0;                 // 窗口内 4K 对齐偏移；pages 树键 = off>>12
    uint64_t real_address  = 0;                 // RESIDENT/SWAPOUT = paddr；SWAPPED/SWAP_IN = 槽编码
    uint32_t map_count     = 0;                 // 映射此块的 PTE 数
    uint32_t pin_count     = 0;                 // >0 时不得换出/回收
    uint8_t  order         = 0;                 // 伙伴 order；覆盖 2^order 个 4K 页
    uint8_t  state         = UMMU_CHUNK_RESIDENT;
    uint8_t  flags         = 0;                 // ummu_chunk_flag_t
    uint8_t  _pad          = 0;                 // 预留（0.4 shared/read-only 用）
};
```

> 落地前按宪法 §5 由设计方确认字段与命名；这是 draft。

### 4.2 `content_tree` 新增：页等待队列

`FAULTING / SWAP_IN / SWAPOUT` 的等待者需要一个睡眠点。**不能睡在 `host.lock` 里**（自旋锁
临界区禁止阻塞）。草案：`content_tree` 增加一个 `bq`/wait_queue 字段（per-tree 粗粒度）：

```c
struct content_tree {
    ...
    uint8_t      klass;
    uint8_t      reclaim_policy; // 草案：writeback_drop / swapout；publish 前定值，之后只读
    ...
    page_index_t pages;
    WaitQueue    page_wait;      // 草案：FAULTING / SWAP_IN / SWAPOUT 的等待者
    // 每树 CLOCK 游标（形态待细化，见 content_tree_draft.md §9）
};
```

等待语义：等待者睡在这里，完成者 `wake_all`，醒来**重查 chunk 状态**再决定继续等还是走。
粗粒度（一棵树一个队列）在 0.2 规模足够；若热点换入频繁再细化。

### 4.3 `chunk.real_address` 换出编码

`state ∈ {SWAPPED, SWAP_IN}` 时：

```
bits[63:56]  area_id      // 多 swap_area 预留；0.2 单 area = 0
bits[55:0]   base_slot    // 4K 槽号；chunk 覆盖 [base_slot, base_slot + 2^order)
```

- `slot_shift = 12`（4K）。要更大槽（32K 聚合）只是把 `slot_shift` 调大，键单位仍 4K；
  见 §14 待拍板。
- `base_slot << 12` → swap 后端字节偏移；原盘窗口再换算成 LBA
  （kblk 的 LBA 单位 = `logical_block_size`，见 `block_device.hpp`）。

### 4.4 `swap_space`（外部包装，无 cache）与 `swap_area`

**不复用 `BuddyControlBlock` 包装层**：它有 24×8 的 per-order 缓存表、还依赖 PFSM 构造，
swap 两样都不需要。在 `BCB_fnd_V5` 外面套一个**自己的** `swap_space`，单独构造、单独护栏：

```c
struct swap_space {
    BCB_fnd_V5      fnd;
    uint8_t*        bitmap;     // 2^(M+1) bits；swapon 分配 / swapoff 释放（pin 住）
    uint8_t         M;          // 建模槽域 = 2^M（不要求 nr_slots 是 2 的幂）
    uint64_t        usable_lo;  // 掐头：可用区间 [usable_lo, usable_hi)
    uint64_t        usable_hi;  // 去尾
    spinlock_cpp_t  lock;
    uint64_t        total_slots, free_slots, swap_in_pages, swap_out_pages;
};

struct swap_area {
    uint8_t             area_id;      // 编进 chunk.real_address 高位
    uint8_t             slot_shift;   // 12
    kblk::block_device* dev;          // 原盘窗口
    uint64_t            lba_size;
    swap_space          space;        // 槽域分配（BCB_fnd_V5）
    // 0.2.6 swapfile：另加 file*/inode* + 预解析 extent 表
};
```

### 4.5 构造（掐头去尾）/ 分配 / 释放（带护栏）

**构造**（`swap_space_init`）：swap 区间通常不是 2 的幂、还可能掐头去尾，不能只用
`pure_init`（它假定 2^M 全空闲）：

```
M         = ceil_log2(head_reserved + nr_slots)   // 建模成 2^M 槽
usable_lo = head_reserved
usable_hi = head_reserved + nr_slots
memset(bitmap, 0, 2^(M+1) bits)
for j in [usable_lo, usable_hi): set leaf bit (1<<M)+j   // 只有可用区叶子 = free
fnd.inherit_init(bitmap, M)     // 数叶子 → free_count[0]，juvenile
fnd.fold_up_from_leaves()       // 归一化成规范 adult 树（跨 head/tail 不合并）
```

- 与 FPA 构造同一路径（写叶 → `inherit_init` → `fold_up`），但**不读、不写 PFSM**。
- 区间外（`[0, usable_lo)`、`[usable_hi, 2^M)`）叶子恒 0 = occupied，`find_candidate`
  永远不会发出去——「掐头去尾」对未来 alloc 透明。
- 代价：`2^M` 最多到 `nr_slots` 的 2 倍，位图随之最多 2×——仍是万分之一量级。

**单位约定**：`BCB_fnd_V5` 的 `offset` 是**该阶的块索引**（`slot >> order`），wrapper
对外一律用 **4K 槽号** `slot`。进 fnd 前 `slot >> order`，出 fnd 后 `blk << order`。

**分配**（`swap_space_alloc(order)`）：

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
unlock; *out_slot = slot
```

**释放**（`swap_space_free(order, slot)`）——**四道护栏，缺一不可**：

```
lock
1) order <= M                                              // 阶合法
2) (slot & ((1<<order)-1)) == 0                            // 对齐
3) slot >= usable_lo && slot + (1<<order) <= usable_hi     // 不还到掐头/去尾里
4) fnd.order_return(order, slot >> order, rc)            // 传 order 阶块索引；内部三防线：
                                                           // 目标位已 1(双释放)/祖先位 1/子位 1
   error → 原样返回，不吞
unlock
```

v5 的 `order_return` 已拒「双重释放 / 还进更大的空闲块 / 还一个已分裂节点」，wrapper
的 1~3 再挡「错阶 / 错地址 / 越界」。**配对纪律**：`chunk.order` 是分配阶真值，分配/释放
必须同阶。

> 特别提醒：掐头/去尾的**保留槽在树里是 occupied**，所以 v5 的双重释放检查**不会**拦
> 「误还到保留区」——它看起来像合法的占用块。**只有 wrapper 第 3 道范围护栏能拦**，
> 这就是护栏必须存在的硬理由，不是可选的防御性代码。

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

> 注意：上面的 10 Mops/s 是 `BuddyControlBlock`（含 per-order cache）的数。`swap_space`
> 按设计**不带 cache**，走的是 v5 底座的 word 扫描；量级预计仍在 Mops（cache 只是命中加速，
> 不是算法本体），但**落地前要用 `swap_space` 跑一遍实测确认**，别拿带 cache 的数当承诺。

**元数据开销**（审计口径）：

| 方案 | 每 4K 槽 | 16 GiB 总量 | 占比 |
|---|---|---|---|
| 平面位图 1 bit/槽 | 1 bit | 512 KiB | 0.003% |
| **BCB_fnd_V5** | **2 bit**（`2^(N+1)` bits / `2^N` 槽） | **1 MiB** | **0.006%** |

即你说的「1 bit/4K → 2 bit/4K，翻两倍」——绝对值仍只有万分之一量级，换来的却是
**O(目标层 word 扫描) 的连续块分配 + 自动合并**，对「chunk.order → 2^order 连续槽」正好。

---

## 5. chunk 状态机

```
                 ┌────────────── FAULTING（首次抓取在途）
                 │                    │ 完成
                 ▼                    ▼
   (新页) ──fault──► FAULTING ─────► RESIDENT ◄──────────────┐
                                      │  ▲                    │
                        换出写完成     │  │ 换入读完成          │ fault 命中
                                      ▼  │                    │
                                   SWAPPED ──fault──► SWAP_IN ─┘
                                      ▲
                                      └── 有映射访问/丢弃时？
```

| 事件 | 起点 | 动作 | 终点 |
|---|---|---|---|
| 首次缺页 | — | 分配帧 + 抓取（文件读 / 零填） | RESIDENT |
| 换出写 | RESIDENT | 置 `SWAPOUT` → 写 → 改 PTE → 放帧 | SWAPPED |
| 换入读 | SWAPPED | 放置 `SWAP_IN` → 读 → 还槽 | RESIDENT |
| 命中驻留 | RESIDENT | `pin_count++` 交引用 | RESIDENT |
| 等待在途 | FAULTING/SWAP_IN/SWAPOUT | 睡 `page_wait`，醒来重查 | 视最终态 |

**不变式**：

- `SWAPPED / SWAP_IN` 时 `real_address` 必为槽编码；`RESIDENT / SWAPOUT` 时必为 paddr。
- `SWAPOUT` 结束时，**先**让所有 PTE 变 not-present 并 shootdown，**再**释放物理帧。
- `pin_count > 0` 的 chunk 不得进入 `SWAPOUT`。
- `state` 与 `flags` 互斥性：`DIRTY/WRITEBACK` 只对 file 页有意义；`SWAPOUT` 只对 anon 页。

---

## 6. 换出（swap-out）与「另一核正在访问」的竞态

宿主 `mem_wiring`（`swapout` 树，由外部 shrinker 经 §9 契约调用）用公共 CLOCK helper
选中一个 anon chunk 后。**先拆映射、再写盘**（unmap-first）：这样写 swap 期间没有任何核能
直接碰这块帧。

```
1. 锁 host：
     若 state != RESIDENT / pin_count>0 / flags&SWAPOUT → 跳过
     flags |= SWAPOUT                        // busy latch：独占换出权 + 挡住 fault
     收集本 chunk 的所有 (AddressSpace*, vaddr)   // rmap 两段式第一段
   放锁
2. 逐 AddressSpace（各持 AS 锁，短临界区）：这些 PTE 清成 not-present，记下脏区间
3. **同步 TLB shootdown**（本地 INVLPG + 其他核 returnable IPI，等全部 ACK）
     —— 必须在 kswapd 线程态、不持 IF=0 自旋锁、等待段 IF=1（TLB v4 R1/R3）
4. swap_area.lock 下向 BCB 要 2^order 个连续槽；要不到 → 回滚
5. 提交 kblk 写：paddr → 槽区间（一次 I/O），cookie = chunk*
6. 完成 → 锁 host：real_address = 编码(area_id, base_slot)
                  state = SWAPPED
                  flags &= ~SWAPOUT
          放锁；wake_all(page_wait)
7. 释放物理帧（2^order 页）        // 步 3 已 ACK，到这一步才安全
8. 失败：锁 host 清 SWAPOUT、state 留 RESIDENT；还槽；wake
          （PTE 已是 not-present，下次访问 fault 会重装，见 §7）
```

### 6.1 为什么这样能挡住竞态

- **拆映射 + ACK 之后，没有核能通过 TLB 直接读写这块帧**：写盘期间真正的并发访问只会
  落进 `#PF`，而 `#PF` 拿 `host.lock` 看到 `SWAPOUT` → **不碰帧**，睡 `page_wait`。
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
  命中且 flags&SWAPOUT         → 等换出落地（转 SWAPPED）后按 SWAPPED 处理
  命中且 state==SWAPPED        → 换入（见下）
  命中且 state==SWAP_IN/FAULTING → 睡 page_wait，醒来重查
  命中且 state==RESIDENT       → pin_count++，返回（原快路径）
  未命中                        → 原慢路径（分配 order、补零/读盘）

换入：
  锁 host：state = SWAP_IN（latch），base_slot = decode(real_address)；放锁
  分配 2^order 连续帧（失败 → 降 order / 返回 OOM 语义）
  提交 kblk 读：槽区间 → 帧，cookie = chunk*
  完成：
    锁 host：real_address = 帧 paddr；state = RESIDENT
            swap_area 还掉该 chunk 的槽（BCB `order_return`）
    放锁
    wake_all(page_wait)
  pin_count++（交给调用方，PTE 装好后 ummu_chunk_put）
```

- **换入即还槽**：数据进了 RAM，磁盘副本作废；再换出要新槽。
- `SWAP_IN` 期间 `real_address` 仍是槽（源），目的帧在 cookie 里；完成时覆写为 paddr。
- 多页 chunk 任意 4K 缺页都会换入整块（保双桶聚合），随后该 #PF 一并映射块内其余页。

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
- 宿主的 `mem_wiring` 必须按自身 eligibility 过滤：`private_file_t` **只换出 owned
  RESIDENT 私有页，跳过 `BORROWED` alias**（alias 不拥有帧，`real_address` 是源
  chunk*，撤销/归还 borrow 归源 inode 失效路径）；源 inode 的 `mem_wiring`（如 tmpfs）
  跳过 `borrow_count > 0` 的 chunk，避免换出/释放正被只读借用的源帧。
- 任何宿主都跳过 `pin_count > 0`、在途 `WRITEBACK`/`SWAPOUT`/`SWAP_IN`/`FAULTING`，
  以及首版未做 unmap-first 时的 `map_count > 0` 映射页。

### 8.2 文件页动作

- file 页没有「槽」：数据本来就在块设备的固定位置，丢弃即可，重 fault 重读。
- `sync(chunk)`：置 `WRITEBACK` → 放锁 → 写块设备 → 完成清 `DIRTY|WRITEBACK`；state 仍 RESIDENT。
- `mem_wiring` 对 `writeback_drop` 树：dirty 页先 `sync` 成功后再 drop，失败保留 `kDirty`
  不丢帧；clean 且 `!pin && !WRITEBACK` → 删 chunk + 放帧。

> 这与 `content_tree_draft.md` 的 C10 一致：文件背衬（RavenFS/bdev）
> `reclaim_policy=writeback_drop` 且 `sync` 非空；RAM 背衬（`pure_mem_t` /
> `private_file_t` / tmpfs）`reclaim_policy=swapout`。旧 `content_host_ops::evict` 槽
> 不再作为树级回收入口，规划收口为 `mem_wiring` 内部单 chunk helper 或删除。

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
      跳过非 RESIDENT / SWAPPED / FAULTING / SWAP_IN / SWAPOUT /
        pin_count>0 / WRITEBACK / borrow_count>0 / map_count>0（首版）/
        private_file 自身 BORROWED alias
      CLOCK 二次机会扫描 kAccessed → 置 SWAPOUT latch → 放锁
      → 按 §6 换出（unmap-first + shootdown + kblk 写 → 翻 SWAPPED + 放帧）
    writeback_drop:
      clean → 摘 chunk + 放帧丢弃；dirty → sync 成功后 drop；在途/失败不丢帧
```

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
  `writeback_drop` 页 sync+drop → `swapout` 树最后；外部按 `tree.reclaim_policy`
  分轮次（`writeback_drop` 树排在 `swapout` 树前，树内 clean 先于 dirty 由
  `mem_wiring` 自己处理），不查 fs。
- **swap 槽预算 / OOSwap**：swapout 分支把可用 swap 槽纳入预算（留低水位余量，按
  `2^order` 检查）；要不到槽的 chunk **保持 RESIDENT、不产生半换出**，返回部分结果
  （内部可为 `-ENOSPC` 但不得杀进程）；外部见 swapout 持续 0 产出停止空转。OOSwap
  不是独立 kill 事件：swap 满只表示匿名回收能力耗尽，OOM 判定只看 RAM free 低于阈值
  且 RAM+swap 都无法满足分配。0.2.x 无 OOM-killer，压力测试止于容量内；不得存在
  “先 OOSwap 杀一轮、还没到 OOM”的路径。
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
  回调内不得持 `host.lock` 睡眠或发 I/O。通用 kswapd 不能按 class 硬猜 `i_rwsem`：
  要么宿主类型提供外围 reclaim lock/unlock 钩子，要么按子系统拆 shrinker（VFS
  inode shrinker 自己持 `i_rwsem` 调 inode `mem_wiring`，anon/private 不需要 rwsem）。
  `i_rwsem` 不得跨整段换出块 I/O 长持；外围锁只覆盖候选收集/状态切换窗口，I/O 由
  chunk pin / `SWAPOUT` latch / `kWriteback` 保护（或 trylock + 版本复核）。
- 旧 `content_host_ops::evict` 槽不再作为 kswapd 的树级分派入口（语义与文件页 drop /
  `mem_wiring` 重叠，规划收口）；`sync` 保留为写回机制。
- 唤醒/停止：低水位唤醒 kswapd，高水位停；口径与 `/proc/meminfo`、kshell `meminfo` 同源。

---

## 10. 释放路径

### 10.1 per-object teardown（局部，无全局反查）

`munmap` / host refcount→0 / proxy sweep 时，手里已有该 `content_tree`，直接
`pages.for_each` 释放**本对象自己的** chunk：

- `RESIDENT` → 还物理帧；
- `SWAPPED / SWAP_IN` → 还 swap 槽（`SWAP_IN` 在途要先等落地）；
- `SWAPOUT` 在途 → 等落地再处理。

现有 `retire_chunk`（`src/ummu/ummu.cpp`）只处理 `RESIDENT`，要按 state 补分支。
注意它需要能触达 swap 子系统归还槽（通过 `area_id` 查全局 `swap_areas[]` 或注入指针）。

### 10.2 `swapoff`（可选、低频、0.2 不做）

这是**唯一**「主动把已换出页批量搬回」的需求（对应 Linux `try_to_unuse`）。

- 没有 slot 表 → 只能遍历 `reg_next` 活树 → `pages.for_each` → 找 `area_id` 匹配且
  `SWAPPED` 的 chunk，逐个换入 + 还槽；收尾对账 BCB `free_bytes` 必须回满（泄漏检测），
  否则拒绝 swapoff。
- 成本 O(活 chunk 数)；0.2 不实现（swap 在关机/进程结束整体废弃）。
- 将来真需要：给 chunk 加 **per-area 侵入链节点**，让 swapoff 只扫「已换出的」，O(swapped)。
- 也可只允许在「无用户映射」时 swapoff（等价于 teardown 路径）。

---

## 11. 并发、锁与零分配

沿用宪法 §3.3 / §3.4.1 与 `Docs/LockDiscipline.md`：

1. **先关中断再上锁**；只用 RAII guard；IF=0 临界区内不睡眠、不发 I/O。
2. **页锁不跨 I/O**：`host.lock` 只用于改 state/flags 和选择 victim，放锁后再发 kblk I/O
   （kblk `submit/wait` 可阻塞，完成记账在提交线程）。
3. **等待睡眠点 = `content_tree.page_wait`**，不是 `host.lock`。
4. **回收路径零分配**：slot 来自位图、写回/换入的 bio buffer 在 swapon/挂载时预分配并 pin；
   回收途中不进堆、不触发分配（否则「为回收一页而分配一页」）。
5. **锁序先成文再写代码**：`swap_area.lock`、`host.lock`、`AddressSpace.lock` 的先后次序
   写进 `Docs/LockDiscipline.md`（锁改动同 commit 同步）。草案方向：
   `host.lock` 与 `swap_area.lock` **不嵌套**（先 host 下 state、放锁，再 area 下位图）。
   外围锁 / 读写信号量由外部按宿主类型契约安排，**不持 `host.lock` 跨 `mem_wiring` 回调**，
   `i_rwsem` 不跨整段换出块 I/O 长持；`reclaim_policy` publish 后只读，读取无需锁。
6. **TLB shootdown 约束**（TLB v4 R1/R3）：只在 kswapd 线程态、不持任何 IF=0 自旋锁、
   等待段 IF=1 时调用；`#PF` / 中断 / panic 路径禁止调。换出流程按 §6 分四段：
   host.lock 收集 → 逐 AS 短临界区拆 PTE → 放全部锁后同步 shootdown → I/O。
7. **swap 独占窗口**：swap 窗口与 bdev 页缓存 / RavenFS 区域地址不重叠（同一块盘也要
   划开），避免 alias。
8. **rmap 与 munmap 的并发**：kswapd 收集的 `(AS, vaddr)` 必须保证 interval/AS 在
   shootdown 完成前不被 munmap 释放——要么持 `process_vm_table.lock` 收集（遵守
   `vm.lock > host.lock`，禁止反向），要么对 AS/interval 加引用；收集完放锁再逐 AS 拆 PTE。

---

## 12. 硬约束清单（违反即该 commit 未完成）

1. 换入只有被动 fault 一条热路径；不得引入「主动批量找回」的热路径依赖。
2. 不建全局 slot→owner 反查表；位置只记在 `chunk.real_address`。
3. **换出 = unmap-first**：先拆 PTE + **同步 ACK shootdown**，之后才可写盘/翻 state/放帧。
   禁止 fire-and-forget invalidate 后放帧（UAF）；禁止先翻 SWAPPED 再拆 PTE。
4. `pin_count>0` 不换出；`DIRTY` file 页先回写再丢。
5. 回收路径零分配；页锁不跨 I/O；不在自旋锁内睡眠。
6. `#PF` / 中断 / panic 路径**禁止**调 TLB shootdown（v4 R1）；换出只能由 kswapd 线程发起。
7. swap 页不进页缓存；swap 元数据（extent 表、BCB 位图）pin 住不可换出。
8. `SWAPPED` chunk 记录必须保留在 `pages` 里，直到换入或 teardown。
9. 锁序变更同 commit 同步 `Docs/LockDiscipline.md`。
10. 回收策略按 `tree.reclaim_policy` + 宿主类型 `mem_wiring` 分派；不得按 class/fs
    猜换出还是写回，也不得为 fs 另起 `content_host_ops` 表。
11. `private_file_t` 的 BORROWED alias 永不参与换出；源 inode 的 chunk `borrow_count>0`
    时不得换出/释放（撤销借用归源 inode 失效路径）。
12. `mem_wiring` 是树级唯一外部回收驱动；外部不持 `host.lock` 跨回调，`i_rwsem` 不跨
    整段换出块 I/O 长持。首版 `map_count>0` 跳过。
13. 全局水线目标驱动回收：`target = max(0, high - free)`，`budget_pages` 是全局缺口
    上限的一部分而非每树配额，`mem_wiring` 严格不超预算；分批轮转树并每轮后重采水位。
    无压力不调用，禁止空闲期定时回收。
14. 回收优先级固定为 clean 文件页 drop → dirty 文件页 sync+drop → swapout；swap 槽纳入
    预算，无槽页保持 RESIDENT 不杀进程；OOSwap 不是独立 kill 事件（OOM 看 RAM+swap
    真耗尽）。per-tree 游标不回头重扫，`kAccessed` 二次机会，空转树推进游标跳过。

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
7. **边界**：压力止于 swap 容量内，**不触发 OOM**（OOM 0.4）；`swapoff` 不在本刀验。
8. **回归**：TCG `##KSH_READY##`、无 PANIC、前序切片全绿。
9. **策略隔离与借用保护**：同一 `CONTENT_INODE` class 下 tmpfs 页（`swapout`）走换出、
   RavenFS/bdev 页（`writeback_drop`）走丢弃/写回，各按 `tree.reclaim_policy` 生效；
   `private_file_t` 的 BORROWED alias 不被 swapout，源 inode `borrow_count>0` 的 chunk
   不被换出；映射页 `map_count>0` 首版不被驱逐。
10. **不过度换出 / 不先 OOSwap**：小压力（远小于 DRAM）只回收到 high watermark，
    有可再生 clean/dirty 文件页时优先 drop/sync，swapout 页数接近 0；swap 槽不足时
    页保持 RESIDENT、不杀进程，压力超过 RAM+swap 后才按 OOM 语义处理（0.2 压力测试
    止于容量内）；`mem_wiring` 实际回收不超过 `budget_pages`，`scanned_chunks` 大而
    回收 0 的树被轮转跳过。

---

## 14. 待拍板

**已定（2026-12-13 设计方口径）**

- **slot 分配用 `BCB_fnd_V5`**（1-bit 堆编码 + word 扫描 + next-fit），取代平面位图 +
  线性扫描；元数据 2 bit/4K（1 MiB/16 GiB）。
- **外部包装 `swap_space`，不复用 `BuddyControlBlock`**：不要它的 per-order 缓存表，
  也不要它的 PFSM 构造依赖；单独写构造 + 分配 + 释放。
- **构造按「掐头去尾 + 非 2 的幂」处理**：`M=ceil_log2(head+nr_slots)`，区间外叶子置
  occupied，走 `inherit_init → fold_up_from_leaves`，见 §4.5。
- **释放带护栏**：阶 / 对齐 / 是否落在可用区间 / v5 内部三道防线，缺一不可，见 §4.5。
- **回收策略与树级入口（2026-12-21）**：`content_tree` 增加 `reclaim_policy`
  （`writeback_drop` / `swapout`，publish 前定值、之后只读）；`content_host_ops`
  仍按宿主类型绑定、不按 fs 绑定。树级回收统一 `mem_wiring(h, budget_pages, &res)`
  （`res: reclaimed_pages/scanned_chunks`）：外部安排压力/预算/生命周期与外围锁、
  读写信号量，内部公共 CLOCK helper 按 policy + 宿主 eligibility 选 victim；
  `private_file_t` 跳过 BORROWED alias，源 inode 跳过 `borrow_count>0` 的 chunk；
  `sync` 留作写回机制，旧 `evict` 槽收口。
- **全局预算/优先级/OOSwap（2026-12-21）**：低水位唤醒高水位停、无压力不调用；
  `target = max(0, high - free)`，`budget_pages = min(remaining_target, batch)`
  是全局缺口上限不是每树配额，严格不超预算，分批轮转并重采水位；回收优先级
  clean 文件页 drop → dirty 文件页 sync+drop → swapout；swap 槽纳入预算、无槽页
  留 RESIDENT 不杀进程，OOSwap 不是独立 kill 事件（OOM 看 RAM+swap 真耗尽）；
  per-tree 游标不回头重扫、`kAccessed` 二次机会、空转树据 `scanned_chunks` 跳过。

**仍待拍板**

1. **槽粒度**：4K（建议）还是 32K？若 32K，写清「4K 物理页如何映射进 32K 槽」。
2. **多页 chunk**：换出时要求 `2^order` 连续槽（建议），还是要不到就拆成小块？
3. **swap 区域上限 / max_order**：`swap_space` 用 `BCB_fnd_V5` 的 `ORDER_COUNT=65`，不受
   `BuddyControlBlock` 的 25 上限约束；但单区 `2^M` 槽的位图要随 M 增长（2^(M+1) bits）。
   0.2 单区够；更大 swap 要多区吗？
4. **`swap_area` 头**：是否在槽 0 写 swap magic/version/uuid 防呆（类似 Linux swap
   signature）？0.2 可先靠 boot.cfg 指定窗口、不写头。
5. **`chunk.flags` / 新 state 落地时机**：按本文改 `chunk.h` + `content_tree.h`（加
   `reclaim_policy`/wait 字段与每树 CLOCK 游标），还是先在 draft 冻结一轮再动代码。
   仍需细化的实现细节：CLOCK 游标具体字段形态、`kAccessed` 写者/清位精确点位、
   `mem_wiring` 返回码细分、外部 reclaim lock 钩子与通用 kswapd 的接线形状。
6. **等待队列粒度**：per-`content_tree`（建议）还是更细。
7. **swap-in I/O 失败**：panic、返回 `-EIO` 交给 fault 杀掉进程，还是退化为零页（不建议）。
8. **`swapoff` 何时补**：0.4 多进程/大 swap 时？还是永远只做 teardown 式。
9. **`map_count` 语义**：计数「present PTE」还是「逻辑映射」？换出拆 PTE 后归零、换入重装
   再计（建议 present-only），回收决策只用 `pin_count`，不靠 `map_count`。
10. **释放即 TRIM**：`order_return` 后是否对该槽区间发 discard？0.2 建议不做（额外 I/O，
    先保正确性）。
11. **`swap_space` 无 cache 的实测**：落地前用 `swap_space`（不带 `BuddyControlBlock` cache）
    重跑一遍压测，确认去掉 cache 后仍远快于 swap I/O；§4.6 的 10 Mops/s 是带 cache 的数。

---

## 15. 与 Linux 的对照（为什么这里更简单）

| 维度 | Linux | 本设计 |
|---|---|---|
| swap entry | PTE 里编码 slot | PTE 只标 not-present；槽在 chunk |
| slot → owner | `swap_slot_table` / `swap_map` 反查 | 无表；VA→binding→pages.find |
| I/O 完成 | 全局 page 查表 | cookie 直接带 `chunk*` |
| 页身份 | 全局 `struct page` | per-object `chunk`（换出后仍保留） |
| 主动迁移 | `swapoff` 常用，靠反查 | 可选、低频、0.2 不做 |
| 文件页 | page cache + writeback | 同一套 chunk/rmap；file 页只丢弃/写回，不占槽 |

---

## 16. 参考

- `Docs/MemoryManagement/content_tree_draft.md`（元数据真值 / C1-C11 / §9）
- `Docs/MemoryManagement/2026-12-04_对象化页面回收_draft.md`（rmap / 对象回收）
- `Docs/MemoryManagement/LRU_SWAP设计演进记录.md`（历史 32K 槽）
- `Docs/MemoryManagement/BCB_foundation.md`、`BCB_v4.md`（v4 含 DFS，已否）
- 代码：`src/include/memory/BCB_fnd_V5.h`、`src/memory/BCB_fnd_V5.cpp`、
  `src/include/memory/FreePagesAllocator.h`（`BCB_fnd_V5 fnd` 为默认底座）
- 压测：`tests/host/BCB_16g_stress.cpp`（16 GiB / 79% 占用 / ~10 Mops/s，PASS）
- `Docs/vfs/vfs_0_2_draft.md` §10（切片与总体验收）
- `Docs/LockDiscipline.md`（锁序）
- 代码：`src/include/ummu/chunk.h`、`content_tree.h`、`host.h`；`src/ummu/ummu.cpp`；
  `src/include/block_device.hpp` + `src/block/`
