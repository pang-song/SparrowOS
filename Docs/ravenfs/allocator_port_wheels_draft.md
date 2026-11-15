# RavenFS 分配器移植 — 底层轮子调研与内存/锁策略（草案）

> 状态：**draft — 调研结论，尚未落地代码**（2026-11-15 立）
> 定位：把 `ravenfs/include/ravenfs/fs_allocator.hpp`（上帝类原型）的**语义**翻译进
> SparrowOS 内核模块 `kernel/src/init/ravenfs/` 之前，先把"缺哪些轮子、轮子怎么用、
> 内存从哪来、锁怎么给"这三件事写死。
> 真值红线：RavenFS 结构/布局真值在独立仓 `../../../ravenfs/`；本文只记**内核侧移植**的
> 结论，不复制上游设计（副本必漂移）。
> 相关：`../../../ravenfs/Docs/rfs_admin/`（工具层契约）、`trimmed_dirty_volume_defects_draft.md`
> （D1–D4 缺陷台账）、`porting_decisions.md`（移植决策台账，K5/K7 归本文细化）、
> `../Sched/sleep_sync_draft.md`、`../LockDiscipline.md` §3.5。

---

## 0. 一句话结论

> **不重写轮子，先收编现成的；不扩 ABI，内存一次要够；锁用新做的可睡眠原语。**

三条具体结论：

1. **侵入式红黑树不用新写**：`../../../ravenfs/include/linux/ravenfs_rbtree_intrusive.h` +
   `../../../ravenfs/linux/ravenfs_rbtree_intrusive.c`（158 + 421 行）已经是平台中立、零分配、
   key 唯一、带 `lower_bound`/`upper_bound`/`first`/`last`/`next`/`prev` 的成品，
   Linux KO 在用、有 O(n) 自检。**只需把它的 errno 返回换成 `rc.hpp` 的 `RC_*`。**
2. **内存不改 init 映像 ABI**：不动 `INIT_HEAP_SIZE` / `INIT_IMAGE_SIZE` /
   `PlayOSLoaderPkg` 的 `INIT_IMAGE_VA_SIZE`。分配器挂载时**一次性**要一段自己的
   HCB（页级、`platform_dma_alloc`），大小由**挂载期预分析**算出；运行期不扩张，
   不够就 `RC_ERR_STATE`。
3. **锁用 `Scheduler/sleep_sync.h` 的 `kmutex` / `krwlock`**（commit `ab7a638`），
   与 god 的 `std::mutex` / `std::shared_mutex` 语义一一对应；`init.elf` / `panic.elf`
   空实现、宿主 `pthread`、`kernel.elf` 真实现。

---

## 1. 为什么走"翻译语义"而不是"搬类"

`fs_allocator.hpp` 与它的两个 `.cpp` 合计约 1,800 行，直接搬进内核要连带
`std::set` / `boost::intrusive` / `std::shared_mutex` / 异常语义一起搬。取舍：

| 项 | 决定 |
|---|---|
| 搬**语义与不变量**（位图权威、区间不重叠、成对维护主从树、grow 退片） | ✅ |
| 搬**类与容器**（`std::set`、`boost::intrusive`、`std::list`/`forward_list`、`std::vector`） | ❌ |
| 搬**分片 + router + 每片锁** | ✅（目标是完全体，SMP 要能扩） |
| 搬 `wring_tail` / `DEFRAG` / 软分配跨片 | ❌（内核侧无消费者；连带省掉 `std::vector` + `set::extract` 两个轮子） |
| 搬 inode 面的 **extent 翻译树** | ❌（trimmed 的扁平稠密数组语义等价，见 §3.2） |
| 搬 inode 面的 **fr 主从树** | ✅（这是 D5 的根，必须换） |

> 判据来自 `trimmed_dirty_volume_defects_draft.md`：D3/D4 不是"缺完整体"，是
> trimmed 自己加了两个与参考实现相悖的启发式（`4096 + O(n²)`、把
> `inode_plane_end` 当分配下界）。翻译语义即可修，不必搬复杂度。

---

## 2. 从 god 调用点反推的容器 API（精确需求）

不看头文件猜，按 `juvenile_god/fs_allocator.cpp` 实际调用点统计：

| 操作 | 主树 `fr_pos_` | 从树 `fr_size_` | extent 树 | 行号 |
|---|---|---|---|---|
| `lower_bound(probe)` | ✅ | ✅ | — | 643 / 686 / 827 |
| `upper_bound(probe)` | ✅ | — | ✅ | 670 / 827 |
| `begin/end/prev` | ✅ | ✅ | ✅ | 684 / 715 / 758 |
| `insert(value)` | ✅ | `insert_unique` | ✅ | 650 / 805 |
| `erase(iterator)` | ✅ | ✅ | ✅ | 688 / 780 |
| `iterator_to(elem)` | — | ✅（member hook） | — | 800 |
| `clear()`（不析构元素） | — | ✅ | ✅ | 595 |
| `extract` + `insert(node_handle)` | ✅ | — | ✅ | 785 / 801 |
| `size()` | ✅ | — | ✅ | 769 / 860 |

两个结构性结论：

1. **从树必须侵入**：钩子嵌在主树元素里，同一区间只占一份内存。这是
   `boost::intrusive::set` 唯一不可替代的价值；用两棵 owning 树各存一份会把节点数
   翻倍（trimmed 现在就是这么干的，见 `rfs_alloc.h:243-244`）。
2. **`extract` / `insert(node_handle)` 只为 `wring_tail` 服务**。不移植 wring_tail
   ⇒ 该需求整体消失。

---

## 3. SparrowOS 侧轮子盘点

### 3.1 总表

| # | 轮子 | 需求来源 | 现状 | 判定 |
|---|---|---|---|---|
| W1 | **侵入式 RB 树**（member hook / 零分配 / lower+upper_bound / iterator_to） | 从树；主树亦可 | 内核无；**仓库有现成 C 轮子** | **复用**（§4.1） |
| W2 | 有序树 `lower_bound`/`upper_bound` | 主树、extent 树 | `Ktemplats::RBTree` 有迭代器与 `successor`/`predecessor`，**无 lower/upper_bound** | 被 W1 覆盖 |
| W3 | `erase(iterator)` | 主树 | `RBTree` 只有 `erase(const T&)`（按值，需探针） | 被 W1 覆盖 |
| W4 | **元素存储（可失败、稳态零分配）** | 侵入式树的元素内存 | `operator new` OOM 硬停；`kpoolmemmgr` 可失败 | **缺**（§6） |
| W5 | **锁**：`std::mutex` / `std::shared_mutex` + guards | 每片 `slice_lock`；inode 面双锁 | `kmutex` / `krwlock` 已落地（`ab7a638`） | **有**（§7） |
| W6 | 前插单链 `fs_run_list_t` | `free_intervals` / `soft_alloc` 出参 | `Ktemplats::list_doubly`（owning）；仓库有 `ravenfs_run_list.h` | 可用 |
| W7 | 双链 `fs_run_dlist_t` | `all_dump` 出参 | 同上 | 可用 |
| W8 | `std::vector` | **仅** `wring_tail` 一处（L768 `drop.reserve`） | 无 | **不需要**（不移植 wring_tail） |
| W9 | 异常 / `bad_alloc` | 所有 insert 的失败通道 | `-fno-exceptions`；`new` 硬停 | 改成返回值（§5） |
| W10 | `container_of` | 侵入式树取载荷 | 内核无（只有 `offsetof` 用于 static_assert） | **缺（2 行宏）** |
| W11 | 整卷位图装载 + 4K 对齐切片 | `slice_config_t` 要求 `slice_base` 4K 对齐 | trimmed 只有 4K 窗口 | **缺**（随 HCB 一起，§6） |
| W12 | 排序（heapsort） | D3 的物理重叠校验 | 无 `<algorithm>` | **缺（~40 行）** |
| W13 | CPU id | router 的 per-CPU preferred | `fast_get_processor_id()` | 有（需 `extern "C"` 桥 5 行） |
| W14 | crc32 / 时间 / log | 快照、SB、诊断 | `util/crc32.h`、`util/wall_clock.h`、`rfs::platform_log` | 有 |
| W15 | 每片节点池 / 空闲元素链 | W4 的落地形态 | 无 | **缺**（§6） |
| W16 | 其余 42 处 `new[]`（iplane ext、dentry 节点、extent 节点、fr 缓冲） | 现有 trimmed 代码 | OOM 时 trap/halt | **本轮不动**（§6.5） |

### 3.2 为什么 inode 面的 extent 翻译树不换

trimmed 的 `iplane` 用**扁平数组 + 二分 locate**（`rfs_iplane.cpp`），数组按 lblk
稠密、只追加（`new_lblk = pieces_ * 2` 永远在逻辑尾）。god 用 RB 树是为了支持
`wring_tail` 的尾裁剪与非稠密插入；trimmed 两者都不做。

⇒ **扁数组本身就是合法的完全体表示**（缓存局部性更好），D3 只需把校验从
"O(n²) + 4096 魔数"改回"O(n log n) + 按盘面规模给上限"。

---

## 4. 现成可复用资产

### 4.1 侵入式红黑树（W1 的主体）

`../../../ravenfs/include/linux/ravenfs_rbtree_intrusive.h`（158 行）+
`../../../ravenfs/linux/ravenfs_rbtree_intrusive.c`（421 行）：

- 节点 `struct rfs_rb_node { left/right/parent/color }` 嵌在调用方元素里；
  同一元素可嵌多个节点 ⇒ **一条 fr 区间同时挂 `by_base` 与 `by_size` 两棵树**；
- 零分配：轮子内不出现任何分配接口，元素内存全归调用方；
- key 唯一：`insert` 拒绝 `cmp==0` 的重复键（树不动）；
- 提供 `first/last/next/prev/lower_bound/upper_bound` + `rfs_rb_check`（O(n) 自检）；
- 头注释已声明 C(gnu11) / C++(c++17) 双编，只 include 一个平台头。

**移植时必须改的两处**（其余原样）：

1. 依赖 `ravenfs_platform.h` → 换成模块自己的极简头（`u8..u64`、`container_of`、
   `RC_*`），**不再 include 任何 Linux 头**；
2. `-EEXIST` / `-ENOENT` / `-EINVAL` 返回 → `RC_ERR_EXIST` / `RC_ERR_NOT_FOUND` /
   `RC_ERR_STATE`（按设计方口径：**错误码统一走 `rc.hpp`，KURD 只在 kernel.elf 边界**）。
   改动点只有 `insert`、`check` 与两处 bound 的空返回路径。

### 4.2 其余可参考件

| 资产 | 行数 | 用途 |
|---|---|---|
| `../../../ravenfs/linux/ravenfs_allocator_slice.c` | 724 | **块组 C 版完整翻译范本**（`mgr_slice_t` 逐方法对位 + 节点池 `rfs_slice_alloc`） |
| `../../../ravenfs/include/linux/ravenfs_run_list.h` | 208 | `fs_run_list_t` / `dlist` 的 C 等价物，分配器可注入 |
| `../../../ravenfs/include/linux/ravenfs_rbtree_owning.h` + `../../../ravenfs/linux/ravenfs_rbtree_owning.c` | 130 + 206 | owning 变体（复用同一套 rebalance）；本移植用不上，留作参考 |

---

## 5. 失败模型：原型怎么允许分配失败（以及它的空白）

### 5.1 原型只有 7 个"允许失败"的点

全部是 `try { ... } catch (const std::bad_alloc&) { 回滚; return RC_ERR_STATE; }`：

| # | 位置 | 失败点 | 回滚 |
|---|---|---|---|
| 1 | `fs_allocator.cpp:126-144` `mgr_slice_t::enable_slice` | 建片双树 | `clear_both()` + 计数归零，**片保持未使能** |
| 2 | `fs_allocator_router.cpp:89` `setup_slices` | `new mgr_slice_t[n]` | 指针置空 |
| 3 | `fs_allocator_router.cpp:202` ctor | `new uint32_t[cpu_slots_]` | `teardown_slices` |
| 4 | `fs_allocator.cpp:615-628` `inode_data_plane_t::init` | extent 树插入 | `extents_.clear()` |
| 5 | 同上 `:635-655` | fr 双树逐条插入 | `goto fr_fail` 清双树 |
| 6 | `fs_allocator.cpp:711-732` `grow_locked` | extent 扩尾插入 | `block_free(blk, 2k)` **退片** |
| 7 | `fs_allocator.cpp:769-770` `wring_tail` | `drop.reserve()` | 尚未变更任何状态 |

### 5.2 运行期原型**没有**模型

下列位置的 `insert_both` 全部无 `try`：`free_interval:225`、`alloc_locked` 切分、
`soft_occupy` 切分、`free_inode:838`、`grow_locked:739`（且在 `pieces_ += k` 之后）。
`ravenfs_juvenile.cpp:575` 的 `new fs_allocator_t(...)` 也没有 `try`。

⇒ 原型的真实策略是"宿主不会 OOM"；一旦 OOM 就是 `std::terminate`。

而且 `insert_both` 是两阶段（`pos.insert` 成功后 `size.insert_unique` 才可能抛）：
异常时主树有该区间、从树没有 ⇒ **best-fit 永远看不到这段空闲**（audit 视角是 leak）。

### 5.3 内核侧的替代：先备后用 + 稳态零分配

换成侵入式树 + 调用方持元素 + 空闲元素链之后，两阶段窗口直接消失：

| 操作 | 元素净变化 | 需要分配？ |
|---|---|---|
| `free_interval` 纯插入 | +1 | **是**（唯一可能失败的运行期点） |
| `free_interval` 融合 1 邻 | 0 | 取空闲链，零分配 |
| `free_interval` 融合 2 邻 | −1 | 零分配（还 1 个） |
| `alloc` 切分 | +1 | 取空闲链；空才要 HCB |
| `alloc` 刚好用尽 | −1 | 零分配 |
| 从树挂/摘 | 0 | **永不 OOM**（侵入式插入不分配） |
| `grow` 加 fr | +1 | 挂载期/增长期，失败退片（同原型 #6） |

三条纪律：

1. **先备后用**：需要新元素时先 `hcb_take()`，拿到之后才动树；拿不到 →
   `RC_ERR_STATE`，树一位没动（失败原子）。
2. **稳态零分配**：融合/切分的净变化靠空闲链周转。
3. **装配期照抄原型**：`enable_slice` 失败清空片、`setup_slices` 逐片回滚。

顺带修原型两处隐患（移植时顺手）：

- `enable_slice:136` 无条件 `free_count_ += run_len`，未检查 `insert_both` 是否成功；
- `grow_locked` 里 `pieces_ += k` 在 fr 插入之前；内核版应"先插 fr 成功、再改 pieces"。

---

## 6. 内存轮子：挂载期一次性 HCB

### 6.1 决定：不改 init 映像 ABI

**不做**（明确否决）：

- 调 `init_v4.ld` 的 `INIT_HEAP_SIZE` / `INIT_IMAGE_SIZE`；
- 调 `edk2/PlayOSLoaderPkg/Kernelaffairs.h` 的 `INIT_IMAGE_VA_SIZE`（loader 逐段校验
  `p_vaddr + p_memsz ≤ base + size`，改了必须重编 bootloader）；
- 在运行期向堆/页框追加 HCB。

理由（设计方 2026-11-15）：**"乱改这种 ABI 契约不现实；看到内存不够，就另开自己的
HCB，提前在业务逻辑里预分析规划。"** 且 `init.elf` 的 `.heap` 是 **2 MiB 链接期
arena**（`init_v4.ld:51`），按 24 GiB 脏卷的用量估算必然假性 OOM（元素 2.4 MiB +
位图 768 KiB），扩它要连环改三处并重编 loader，收益不匹配。

### 6.2 三世界的底层原语（都**可失败**）

| 世界 | 小对象原语 | 失败返回 | 容量 | 上层 `new` |
|---|---|---|---|---|
| `init.elf` | `init_heap::alloc(uint32_t, flags)` | `nullptr`（`stat_alloc_fail`/`stat_oom`） | `.heap` 固定 **2 MiB** | `__builtin_trap()` |
| `panic.elf` | 同一份 `init_heap::alloc` | `nullptr` | **16 MiB**（`panic_heap.cpp:47`） | `heap_halt()`（`cli; hlt`） |
| `kernel.elf` | `kpoolmemmgr_t::kalloc(size, KURD_t&, flags)` | `nullptr` + KURD | per-CPU HCB 动态 online | `panic_v2()` |

页级原语同样可失败：`page_allocator_v2::free_ram_explore`（0 = 失败）/
`panic_pmem_alloc`（0 = 失败）/ `FreePagesAllocator::alloc`（0 或 `INVALID_ALLOC_BASE`）。

### 6.3 三个世界已经共有同一个可失败页钩子

```
bool platform_dma_alloc(uint64_t bytes, uint32_t align, rfs::dma_mem* out);  // false = 没拿到
void platform_dma_free(rfs::dma_mem m);
```

三份实现都在，签名/语义一致，且已做"页级分配 + 物理窗口取 VA + 整段清零"：

- `src/init/ravenfs/rfs_platform_init.cpp:31`
- `src/panic/rfs_platform_panic.cpp:45`
- `src/fs/rfs_kshell/rfs_platform_kernel.cpp:28`

⇒ **HCB 的页从 `platform_dma_alloc` 要，不新增平台钩子、不碰 init 堆。**

> 记账口径：这三份实现会按用途标页状态（init=`dma`、panic=`panic_property`、
> kernel=`kernel_pinned`）。若将来要区分"FS 元数据"，加一个 `fs_meta` 状态即可；
> 本轮沿用现有状态，不新增枚举。

### 6.4 HCB 大小：挂载期预分析，一次要够

挂载时本来就要读整卷位图并建树，**顺手把"要多少元素"数出来**，不需要估：

```
run1  读整卷位图（bitmap_blocks × 4K）→ 逐片扫极大空闲 run
      ⇒ E_blk = 块组元素数（精确）
run2  读 inode 面映射树 → extent 条数
      ⇒ E_ext = extent 元素数（精确）
run3  读 fr 快照 → 条目数
      ⇒ E_fr  = fr 元素数（精确）

need = bitmap_bytes                    // 位图副本，768 KiB @24 GiB
     + E_blk × sizeof(blk_elem)        // 8 + 8 + 2×32 = 80 B
     + E_ext × sizeof(ext_elem)        // 24 B
     + E_fr  × sizeof(fr_elem)         // 80 B
     + slack                           // 见下
```

`slack` 是**运行期碎片增长的预算**：`free_interval` 纯插入每次 +1 条，理论上可碎片化
到 `total_blocks / 2`。所以 HCB 不追求覆盖最坏情况，而是：

- 挂载时按 `E_*` 的 1.25–2 倍给余量（业务侧可配）；
- **耗尽即 `RC_ERR_STATE`**，并在 `platform_log` 里打出"哪类元素耗尽 + 当前条数"；
- 需要更大工作集时，由业务侧（挂载计划/上层）决定"提高余量重挂"，而不是运行期偷偷长。

24 GiB 实例（`frag.img`：3 万洞）：

| 项 | 值 |
|---|---|
| 位图副本 | 768 KiB |
| 块组元素（30k × 80 B） | 2.4 MiB |
| inode extent（5k × 24 B） | 120 KiB |
| fr 元素 | 数 MiB 内 |
| **合计** | **~6 MiB**（不含 slack） |

### 6.5 HCB 形态与"本轮不动"清单

```
struct rfs_hcb {                 // 挂载期一次 platform_dma_alloc
    uint8_t* base;               // 页组首地址（4K 对齐）
    uint64_t bytes;              // 总字节
    // 分区：位图 | 块元素池 | extent 数组 | fr 元素池
    // 每个元素池内部：空闲链（回收的元素不还给页，也不还给池）
};
```

- 元素池 = "bump 分配 + 空闲链"：`take()` 先空闲链后 bump；`give()` 进空闲链。
  稳态零分配，无锁语义依赖（池与片绑定时受片锁保护）。
- **本轮不动**：trimmed 现有 42 处 `new[]`（`rfs_iplane.cpp:75` 的 ext 扩容、
  `rfs_dentry.cpp` 节点、`rfs_extent.cpp` 节点、`rfs_alloc.cpp:519/669` 的快照缓冲）。
  它们在 OOM 时仍然是 trap/halt；本轮只保证**分配器新增路径**可失败。
- 由此可以后续清理的一个魔数：`rfs_alloc.cpp:511` 的"fr 快照 ≤ 4096 块"规模防御
  （注释自己写着"防 operator new OOM 是 `__builtin_trap`"），切到 HCB 后应改成
  "按 `hdr.capacity` 算实际大小，不够就 `RC_ERR_STATE`"。

### 6.6 为什么不是每类元素各开一个 kpool HCB

`kpoolmemmgr` 的 HCB 是**页级、per-CPU、带自己的位图**的通用堆，适合"杂项小对象"；
FS 元数据要的是"**一次性、有上限、可精确核算、生命周期等于挂载**"。用通用堆会：

- 每分配带 `data_meta` 开销（8 B/次）；
- 无法在挂载前回答"这块卷要多少内存"；
- 与 per-CPU 亲和/online 策略耦合，破坏"分配器纯内存、单线程可测"的性质。

所以 FS 自持 HCB，页从现成钩子来，分配逻辑二十行。

---

## 7. 锁：直接用可睡眠原语（`ab7a638`）

### 7.1 映射

| god 里的类型 | `init.elf` / `panic.elf` | 宿主自测（`-DUSER_MODE`） | `kernel.elf` |
|---|---|---|---|
| `std::mutex`（每片 `slice_lock`） | no-op（+ 自检计数） | `std::mutex` | **`kmutex`** |
| `std::shared_mutex`（inode 面 fr / extent） | no-op（+ 自检计数） | `std::shared_mutex` | **`krwlock`** |
| `std::shared_lock` / `std::unique_lock` | no-op guard | std guard | `krwlock_shared_guard` / `krwlock_unique_guard` |

`kmutex::try_lock` 正好对上 router 的"忙则换片"（`sleep_sync.h` 头注释即为此写）。

### 7.2 为什么用睡眠锁而不是自旋锁

- god 的临界区语义就是"可睡"（历史原因：`std::set` 的堆分配可能缺页）；
- 换成 HCB 之后临界区其实不会睡，但**保持语义对位**比省几纳秒重要：
  翻译时不需要重新论证"这里能不能睡"，减少漂移；
- 内核已有 `kmutex` / `krwlock`（含 FIFO 严格交接、读者批唤醒、不惊群），
  自旋锁留给 IRQ / IF=0 路径（`LockDiscipline.md` 的分工）。

### 7.3 契约（必须与实现同 commit 写进 `LockDiscipline.md` §3.5）

1. 分配器入口**只允许线程上下文**（kshell 线程 / 未来 VFS 线程）；
   禁止 IRQ / IPI / #PF 上下文进入。
2. 锁序固定：**`fr` > `extent`**、**`fr` > `slice`**（同 `sleep_sync.h` 头注释与
   `LockDiscipline` §3.5）；禁止反序。
3. 临界区内**不做 I/O**（与 god 一致：快照先 dump 到调用方缓冲，出锁再落盘）。
4. `init.elf` / `panic.elf` 的 no-op 以"同一时刻只有一个执行流进入 ravenfs"为
   **平台承诺**；no-op 实现仍保留 lock/unlock 配平计数，防静默吞 bug。
5. 对象生命周期长于所有等待者；卸载前不得有等待者。

---

## 8. 落地顺序（供实现会话直接执行）

| 步 | 内容 | 产出 | 预估 |
|---|---|---|---|
| W0 | `rfs_rb_compat.h`：`container_of` + errno→`RC_*` | ~40 行新增 | 0.5 d |
| W1 | 收编侵入式树（去平台头、改返回码）+ 单元自测 | 复用 579 行，改 ~20 行 | 0.5 d |
| W2 | `rfs_hcb`：页组 + bump + 空闲链 + 预分析算大小 | ~150 行 | 1.5 d |
| W3 | `fr_allocator` 双 owning 树 → 单元素双钩子；`load/alloc/contains` 改用 bound | 重写 ~150 行 | 1 d |
| W4 | 块组 `mgr_slice_t` + router 移植（整卷位图 + 4K 切片 + 每片 `kmutex` + per-CPU preferred） | 新增 ~600 行，删窗口实现 ~400 行 | 3 d |
| W5 | D4：`meta_floor_` 只保 `root_dentry_blk + 2`，位图权威 | 改 ~20 行 | 0.5 d |
| W6 | D3：上限 `bitmap_start / 2` + 下标数组 heapsort 查物理重叠 | ~50 行 | 0.5 d |
| W7 | D5（本文件顺带登记）：fr 装载/分配/查含去线性扫描 | 随 W3 | — |
| W8 | 宿主自测（`-DUSER_MODE`）+ kshell 走查 | 验证 | 1 d |

约 **8.5 人日**；真正新写的代码不到 1,000 行，其余是复用与删减。

---

## 9. 验收

1. **W1 树**：`rfs_rb_check` 全绿；同元素双挂两棵树、摘挂顺序（从先主后 / 主先从后）
   与 god 一致；`lower_bound` / `upper_bound` 与 STL 对拍（宿主）。
2. **W3 fr**：装载 1M 条目 ≤ 100 ms（对比现在 O(n²) 不可完成）；best-fit 与 god 逐条对拍。
3. **W4 块组**：`frag.img` 的 `space free_blocks` 与 `rfs_admin df` 一致（±元数据块）；
   多切片与单切片（`RFS_ALLOC_SLICES=1`）结果一致。
4. **D3/D4**：按 `trimmed_dirty_volume_defects_draft.md` §4.5 / §5.5 原样执行。
5. **HCB**：挂载期预分析值与实际元素数打印对账；元素耗尽返回 `RC_ERR_STATE`
   且树状态不变（故障注入：把 slack 配成 0）。
6. **锁**：宿主 `pthread` 后端跑多线程压力（片锁争用 + 锁序断言）；
   `kernel.elf` 上跑 kshell 并发两路 mount/umount；`TEST_SYNC` 回归不退化。

---

## 10. 未决 / 风险

| 项 | 说明 |
|---|---|
| HCB slack 缺省值 | 1.25× 还是 2×？由 24 GiB 脏卷实测碎片增长决定，先按 1.5× 试 |
| 位图副本的 4K 对齐 | `slice_base` 要求 4K 对齐；HCB 首地址 4K 对齐 + 切片起点按 32768 bit 倍数切即可满足，需在 W4 里加断言 |
| 42 处 `new[]` 的清理 | 本轮不动；`rfs_alloc.cpp:511` 的 4096 块魔数是第一批候选 |
| `panic.elf` 侧 ravenfs | panic 场景没有 24 GiB 脏卷，HCB 按同一代码路径但预期小得多；若真不够，返回 `RC_ERR_STATE` 而不是 halt |
| 锁的公平性 | `kmutex` 是 FIFO 严格交接；若将来发现"分配器短临界区被长等待拖慢"，再评估 `try_lock` 换片（router 已按此设计） |
