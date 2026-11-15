# RavenFS 分配器移植 — 底层轮子调研与内存/锁策略（草案）

> 状态：**draft — W1 / 用户态核心 / 并发 / 真实镜像靶场已落地；mount / kernel 接线未做**（2026-11-15 立）
> 注意：修订 8 之后，已交付的**固定容量池需要返工为可增长 slab**（W2/W3/W3.5/W4 的 `◐` 含此项）。
> 修订 1：2026-11-15 设计方审核 —— extent 翻译树**改判为移植**（§3.2，用内核
> `Ktemplats::RBTree`）；补 §1.1 把"舍掉的 wring_tail / DEFRAG / 软分配跨片"
> 三样东西写清定义与不移植理由。
> 修订 2：2026-11-15 设计方二次拍板 —— 侵入式红黑树**进 `Ktemplats.h`、返回值一律
> bool**（§4.1）；已随百万级随机增删混沌测试交付，W1 关闭。
> 修订 3：2026-11-15 设计方要求「先做成用户态可以链接测试的版本，先做用户态单测」——
> 交付 `rfs_alloc_core.{h,cpp}`（§4.4），把 W2/W3/W3.5/W4 的**纯内存逻辑**一次落地，
> 宿主参考模型逐操作对拍；**尚未**接 mount / I/O / kernel 锁。
> 修订 4：2026-11-15 设计方要求「更真实场景：mkfs + rfs_admin 灌 GTAV + 随机删造碎片，
> 并测 blk_group SMP / inode_space 读写争用」——交付并发测试与真实镜像只读靶场
> （§4.5）；量化 D4 gap（1.96M 块）、1.5× slack 余量、元素区实测 ~13 MiB。
> 修订 9：2026-11-15 设计方指出「环境注入要改成顶层实体注入 `rfs_env_t*` 回调表，
> 不喜欢符号耦合」—— 另立 `Docs/env_injection_draft.md`（范式草案，将被迁移到其他
> 子系统）；本文件 §6.6 同步：元素区页源/堆源由 env 的 `bulk` / `meta` 提供。
> 修订 8：2026-11-15 设计方指出 32 GiB 是过拟合、目标是 2 TiB 级大盘 —— **任何
> 「一次性分配好」作废**：fr 可无限细碎、block_slice 主从树同样会持续长大，池必须
> **运行期可增长**。§5.3 / §6.4 重写，预分析降级为「初始预留（hint）」。
> 修订 7：2026-11-15 设计方追问 kernel.elf 是否绕过 kpoolmemmgr —— 拍板**分层**：
> bulk 元素区走 FPA（不是 DMA 语义），小对象走 kpoolmemmgr；核心层只管 `attach`
> 好的页组。§6.3 措辞修正，§6.6 重写为决策 + 依据。
> 修订 6：2026-11-15 设计方指出 `blk_slice` / `blk_group` / `fr_space` 的 init 参数太杂、
> `rfs_hcb` 与 kernel 的 `kpoolmemmgr` HCB 撞名 —— 统一改为 cfg 结构体 + 元素区，
> 类名改 `rfs_elem_region`（不持有内存）；宿主测试统一 aligned_alloc/free。
> 修订 5：2026-11-15 真实镜像上再补 **SMP / 读写争用相位** —— blk_group 4 线程
> （原子位图查双发）峰值 36,776；inode_space 4 写 + 2 读，终态 fr 复原；ASan 与
> TSan（含完整 mount 解析）均全绿。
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

> **不重写轮子，先收编现成的；不扩 ABI，元素区可增长；锁用新做的可睡眠原语。**

四条具体结论：

1. **侵入式红黑树已经落地**：`Ktemplats::RBTreeIntrusive`（`src/include/lib/Ktemplats.h`，
   2026-11-15 设计方拍板：放 `Ktemplats.h`、返回值一律 bool）——零分配、节点内嵌、
   同一元素可挂多棵树、带 `lower_bound`/`upper_bound`/`first`/`last`/`next`/`prev`/
   O(1) `size()`/O(n) `check()`。算法与 ravenfs 仓 C 轮子同源，但**不引那份源码**。
2. **内存不改 init 映像 ABI**：不动 `INIT_HEAP_SIZE` / `INIT_IMAGE_SIZE` /
   `PlayOSLoaderPkg` 的 `INIT_IMAGE_VA_SIZE`。分配器自持一个**可增长**的元素区：
   挂载期按预分析先要一块（hint，避免一开始就几百次小增长），运行期池耗尽时按
   slab 继续向 `env->bulk` 要；要不到就 `RC_ERR_STATE`，树/位图不动。
   面向 2 TiB 级大盘，**不存在"一次要够"的静态上限**。
3. **锁用 `Scheduler/sleep_sync.h` 的 `kmutex` / `krwlock`**（commit `ab7a638`），
   与 god 的 `std::mutex` / `std::shared_mutex` 语义一一对应；`init.elf` / `panic.elf`
   空实现、宿主 `pthread`、`kernel.elf` 真实现。
4. **inode 面的 extent 翻译树也换**（2026-11-15 设计方审核改口，见 §3.2）：不新写轮子，
   用内核现成的 `Ktemplats::RBTree`（只补 `upper_bound` 与 `allocate_node` 判空两处）；
   换掉 trimmed 的扁平数组后，扩尾 `new[]`、`1<<20` 条数魔数、O(n²) 物理重叠校验
   一并消失。

---

## 1. 为什么走"翻译语义"而不是"搬类"

`fs_allocator.hpp` 与它的两个 `.cpp` 合计约 1,800 行，直接搬进内核要连带
`std::set` / `boost::intrusive` / `std::shared_mutex` / 异常语义一起搬。取舍：

| 项 | 决定 |
|---|---|
| 搬**语义与不变量**（位图权威、区间不重叠、成对维护主从树、grow 退片） | ✅ |
| 搬**类与容器**（`std::set`、`boost::intrusive`、`std::list`/`forward_list`、`std::vector`） | ❌ |
| 搬**分片 + router + 每片锁** | ✅（目标是完全体，SMP 要能扩） |
| 搬 `wring_tail` / `DEFRAG` / 软分配跨片 | ❌（内核侧无消费者；定义见 §1.1。连带省掉 `std::vector` + `set::extract` 两个轮子） |
| 搬 inode 面的 **extent 翻译树** | ✅（2026-11-15 改：只需 `Ktemplats::RBTree`，换掉数组上限/扩尾/二次方校验，见 §3.2） |
| 搬 inode 面的 **fr 主从树** | ✅（这是 D5 的根，必须换） |

> 判据来自 `trimmed_dirty_volume_defects_draft.md`：D3/D4 不是"缺完整体"，是
> trimmed 自己加了两个与参考实现相悖的启发式（`4096 + O(n²)`、把
> `inode_plane_end` 当分配下界）。翻译语义即可修，不必搬复杂度。

### 1.1 被舍掉的三样东西到底是什么

上一版只写了"不移植"，没写"那是什么"，这里补齐（免得后来人以为是三坨同样量级的复杂度）。
三者**互不相干**：一个离线运维件、一个初始化模式、一个分配策略。

#### ① `wring_tail` — inode 面离线"拧水"（尾收缩）

`inode_data_plane_t::wring_tail(out_released_pieces, dry_run)`（`fs_allocator.cpp:752`）：

- **只动尾巴**：只有 fr 的**最大 base 区间**正好顶到逻辑末端
  （`tail.base + tail.len == pieces*32`）才收；被已用 inum 占住就原样返回 `RC_OK`（`*out=0`）。
- `new_pieces = ceil(tail_base / 32)`：含最后一个已用 inum 的**整片保留**，
  其余整片释放；`released == 0`（尾巴落在末片内）也直接返回。
- 翻译面：删/裁 `lblk >= new_lblk_end` 的 extent；跨界的**至多一条**用
  `set::extract` + `insert(node_handle)` 原地改长（节点复用、零分配）。
- 空闲面：尾区间 `[tail_base, old_end)` 裁成 `[tail_base, new_end)`；主从树按
  "从先摘 → 主提取 → 改长 → 主回插 → 从挂回"操作，`fr_free_` 扣减。
- 释放出来的物理块逐段 `owner_->block_free(phys, len)`（fr 仍持 → fr → block）。
- **纪律：从不搬 inode**（任何在用 inum 的物理位置一位不动），内部空闲一律保留——
  否则重新上线后第一次 `inode_alloc` 就会撞上增片。
- 唯一可能分配点：`std::vector drop` 的 `reserve`（失败 = 尚未变更任何状态）。

⇒ **不移植**：这是离线运维入口（上帝类的 `inode_plane_wring_tail`），trimmed 没有这个
命令，也没有"缩卷"需求。连带 `std::vector` 与 `set::extract`/`insert(node_handle)` 两个
轮子整体不需要（§3.1 的 W8 / §2 第 2 条）。

#### ② `DEFRAG` — 分配器**初始化模式**（不是函数）

`enum slices_mode_t`（`include/ravenfs/alloc_mode.hpp`）：`RUNTIME`（默认）/ `DEFRAG`。
`DEFRAG` 只改两件事，且只作用于 **block 组**：

1. ctor 把 block 组**压成单分片**（没有 preferred 轮转、没有跨片）；
2. `block_alloc_hard` 改走 `mgr_slice_t::alloc_hard_longest_first`（吃**最长**空闲段、
   从段头取），而不是 best-fit（最小够用）。

目的：离线碎片缓解时让数据往大空洞里堆、把小碎片往后留（顺序写沿同一大段头部推进、
容易融合）。

⇒ **本轮不移植**：等于"一个 `uint8_t mode_` + 一个三目分支 + 片数推导处一个 if"，不是轮子；
内核侧先只做 `RUNTIME`。哪天要用，加模式位即可，无需新容器。

#### ③ 软分配跨片 — "一次请求凑多段不连续"

两层，别混：

- **片内** `mgr_slice_t::soft_alloc(align_log2, bitscount, runs, sat)`（`fs_allocator.cpp:537`）：
  从**从树小端**（len 升序）逐段消费，**碎片优先**、整段优先、只有最后一段不足才劈头；
  多段 `run` 用 `push_front` 构建进同一条调用方链；**允许部分交付**（Σ len < bitscount 也算
  `RC_OK`），`all_satisfied` 只是布尔归类；片内一位未扣 → `RC_ERR_NO_BLOCK`。
- **跨片** `fs_allocator_t::block_alloc_soft(require_count, align_log2, runs)`
  （`fs_allocator_router.cpp:278`）：自 preferred 片起逐片调上面的片内版，按 Σ len 累计，
  凑满提前收敛；穷尽所有片仍不够 → `block_intervals_free(runs)` 逐段回滚，
  **all-or-nothing** 返回 `RC_ERR_NO_BLOCK`。
- 配套还有 `block_occupy_soft`（锚定把 `blkbase` 起的前缀往上顶，撞占用即停；只有"恰好
  顶到片尾"才解锁上一片、锁下一片续圈 ⇒ 最多产出一段跨片连续 run）与
  `block_intervals_free`（多段链逐段 `block_free`，释放不可逆、已消费段不回滚）。
  消费者是 `direct_file_ops.cpp:82/97` 与 `name_data_plane.cpp:139`。

⇒ **不移植**：trimmed 已经有**形态等价**的东西——`blk_allocator::alloc_soft(want, base, got)`
（单段、允许部分交付），在 `rfs_file.cpp:403` 是**逐 extent 循环**调用的：
"一次逻辑写拆成多段物理映射"这件事由**文件层自己拆 extent** 完成，
不需要分配器把多段攒成一条链再整体回滚。若将来真需要"一次调用返回多段、失败全回滚"，
再补聚合层（连带 `fs_run_list_t` 前插链 + 回滚），本轮不立项。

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
3. **extent 树是 set 的真子集**：只用 `upper_bound`（locate：第一个 lblk > target 再回退一格）、
   `insert`、按 key `erase`、中序迭代（`dump_extents` / `prepare` 落盘）。
   `size()` 只在审计里（`:860`），`clear()` 只在析构/失败回滚里。
   ⇒ 不需要 member hook，也不需要第二棵树（`fr` 才有"一元素挂两树"的需求）。

---

## 3. SparrowOS 侧轮子盘点

### 3.1 总表

| # | 轮子 | 需求来源 | 现状 | 判定 |
|---|---|---|---|---|
| W1 | **侵入式 RB 树**（节点内嵌 / 零分配 / bound / bool 返回） | fr 主树 + 从树（一元素挂两树） | **已落地** `Ktemplats::RBTreeIntrusive`（§4.1） | **已交付**（百万混沌全绿） |
| W2 | 有序树 `lower_bound`/`upper_bound` | fr 主树（lower）；extent 树（upper） | `RBTreeIntrusive` 已有；`Ktemplats::RBTree` 已补 `upper_bound_by`（2026-11-15，~25 行） | fr 用侵入式；extent 树用 `RBTree` + `upper_bound_by`（§4.4） |
| W3 | `erase(iterator)` / `erase(key)` | fr 主树；extent 树 | `RBTree` 只有 `erase(const T&)`（按值，需探针） | fr 走 W1；extent 树用按值版（Compare 只认 lblk） |
| W4 | **元素存储（可失败、可增长）** | 侵入式树的元素内存 | `operator new` OOM 硬停；`kpoolmemmgr` 可失败 | **缺**（§6） |
| W5 | **锁**：`std::mutex` / `std::shared_mutex` + guards | 每片 `slice_lock`；inode 面双锁 | `kmutex` / `krwlock` 已落地（`ab7a638`） | **有**（§7） |
| W6 | 前插单链 `fs_run_list_t` | `free_intervals` / `soft_alloc` 出参 | `Ktemplats::list_doubly`（owning）；仓库有 `ravenfs_run_list.h` | 可用 |
| W7 | 双链 `fs_run_dlist_t` | `all_dump` 出参 | 同上 | 可用 |
| W8 | `std::vector` | **仅** `wring_tail` 一处（L768 `drop.reserve`） | 无 | **不需要**（不移植 wring_tail） |
| W9 | 异常 / `bad_alloc` | 所有 insert 的失败通道 | `-fno-exceptions`；`new` 硬停 | 改成返回值（§5） |
| W10 | `container_of` | 侵入式树取载荷 | 已不需要：`Hooks::owner` 用 `offsetof(成员名)`（编译器内建，无 UB） | **不需要** |
| W11 | 整卷位图装载 + 4K 对齐切片 | `slice_config_t` 要求 `slice_base` 4K 对齐 | trimmed 只有 4K 窗口 | **缺**（随元素区一起，§6） |
| W12 | 排序（heapsort） | D3 的物理重叠校验 | 无 `<algorithm>` | **缺（~40 行）** |
| W13 | CPU id | router 的 per-CPU preferred | `fast_get_processor_id()` | 有（需 `extern "C"` 桥 5 行） |
| W14 | crc32 / 时间 / log | 快照、SB、诊断 | `util/crc32.h`、`util/wall_clock.h`、`rfs::platform_log` | 有 |
| W15 | 每片节点池 / 空闲元素链 / extent 节点池 | W4 的落地形态；extent 树节点 | 无 | **缺**（§6） |
| W16 | 其余 42 处 `new[]`（dentry 节点、extent 节点、fr 缓冲…） | 现有 trimmed 代码 | OOM 时 trap/halt | **本轮不动**（§6.5；iplane 那处随 W3.5 消失） |

### 3.2 为什么 extent 翻译树要换（2026-11-15 设计方审核改口）

上一版判"扁平数组语义等价、不必换"，**被否**。现在定：**换**。理由不是"god 用树所以照抄"，
而是数组那一侧为了自保挂了一串魔数与二次方校验，换树之后这些**整体消失**：

| 数组带来的东西 | 位置 | 换成树之后 |
|---|---|---|
| 扩尾翻倍 `new ip_extent[nc]` + 全量拷贝 | `rfs_iplane.cpp:73-81` | 消失（一元素一节点，来一个取一个） |
| 条数上限 `n_ >= 1<<20` 魔数 | `:150` | 消失 |
| 物理重叠校验 O(n²) 双层循环 | `:165-172` | 挂载期一遍 + 下标数组排序 O(n log n)（W12） |
| `prepare()` 整数组遍历 / `inode_plane_base/end` 全扫 | `:182-188`、`:319` | `first()` / `last()` |
| 逻辑尾只认 `ext_[n_-1]`（"假定稠密有序"由数组下标保证） | `:227`、`:259-260` | 树尾 = 最大 lblk，由结构保证 |
| 造数组失败 = `new[]` 硬停 | `:76` | 元素区取不到 → `RC_ERR_STATE`，树一位没动 |

代价如实写清（都在轮子里补，不改调用方）：

1. **`Ktemplats::RBTree` 两处缺口**：
   - 无 `lower_bound`/`upper_bound` → 加模板成员 `upper_bound_by(KeyCompare cmp)`
     （与既有 `find_by` 同风格：`cmp(cur->data)` 返回 `cur` 与目标键的序，~15 行）；
   - `bst_insert` 里 `subroot = allocate_node(val); subroot->parent = ...` **不判空** →
     加三行：`allocate_node` 返回 `nullptr` 时整条 `insert` 返回 `false`（不动树）。
     这正好接上 §5.3 的"先备后用"：池空 → insert 失败 → 调用方回滚。
2. **`Compare` 是函数指针模板参数**（`int (*)(const T&, const T&)`），不是函子：
   写一个 `static int ip_extent_cmp(const ip_extent&, const ip_extent&)`（只比 `lblk`，
   对位 `inode_extent_less`）。
3. **元素内存变大**：`Node` = 4 指针 + bool + `T`（24 B）≈ 56 B，对比扁平 24 B/条 ≈ 2.3×。
   极端 1M 条是 56 MiB vs 24 MiB——但这只在"真有一百万条映射"时才付，且数组版要先付出
   24 MiB **连续**分配 + 翻倍拷贝。元素区按挂载期数出的 `E_ext` 精确给（§6.4）。
4. **`erase(iterator)` 用不上**：`RBTree::erase(const T&)` 按值探针即可（Compare 只认 lblk）。
5. **仍不引入 `extract` 轮子**：那是 `wring_tail` 的（§1.1 ①），本轮不移植。

锁不变：仍然 `extent_lock_`（`krwlock`），锁序 `fr > extent`（§7）。

---

## 4. 现成可复用资产

### 4.1 侵入式红黑树（W1 的主体）—— **已落地 `Ktemplats::RBTreeIntrusive`**

2026-11-15 设计方二次拍板（覆盖上一版的"C 轮子 + errno→RC"方案）：

> "侵入式红黑树轮子代码进入 `src/include/lib/Ktemplats.h`，返回值一律通过 bool
> 表示成功失败。"

落地形态（`Ktemplats.h`，紧接 `RBTree` 之后；**`RBTree` 一行未改**）：

| 项 | 决定 |
|---|---|
| 位置 | `src/include/lib/Ktemplats.h`（与 `RBTree` 同文件，头文件即轮子，无 `.cpp`） |
| 节点 | `struct RBIntrusiveNode { left; right; parent; bool is_red; }`（32 B） |
| 返回 | **全部 bool**：`insert` 等键 → false 且树不动；`erase` 未命中 → false；`check` 破坏 → false。查找类返回 `T*`（nullptr = 未命中） |
| 模板参数 | `<T, Hooks, Compare>`：`Hooks::node(T&)→Node&` 与 `Hooks::owner(Node&)→T&` 双向映射；`Compare` 仍是 `int(*)(const T&, const T&)`（与 `RBTree` 同风格） |
| 为什么不用成员指针模板参数 | 成员指针 → 偏移只能靠"取空指针的成员地址"（UB、UBSan 报），而 `offsetof(成员名)` 是编译器内建 —— 所以映射交给 Hooks 两个 2 行的 static 函数（零成本） |
| 规模 | `size()` O(1)（`RBTree::size()` 是 O(n) 递归，别混用） |
| 自检 | `check()`：父子自洽 / 颜色合法 / 红红不相邻 / 黑高一致 / 中序严格递增 / 根黑 / 计数一致 |

与 ravenfs 仓 C 轮子的关系：算法同源（CLRS insert + delete 双黑修复，parent 指针版），
但**不引那份 C 源码**，也不再需要 `ravenfs_platform.h`、`container_of` 宏、errno 映射。
那份 C 轮子继续留作 Linux KO 侧实现（两边的"真值"仍是同一套不变量）。

**验收（这次一并落地）**：`src/tests/rbtree_intrusive_test.cpp`

```
g++ -std=c++23 -O2 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
    -I src/include src/tests/rbtree_intrusive_test.cpp -o /tmp/opencode/rbtree_intrusive_test
/tmp/opencode/rbtree_intrusive_test [seed]
```

三层判据（ASAN+UBSAN 必开）：

1. 边界单测：空树、单点、顺序 1000、逆序 5000、两头交替、删根、重复键、bound 边界、`clear` 复用；
2. 双挂单测：一条元素同时挂 `by_base` / `by_size`，两棵树分别与 `std::set` 全序对拍，
   交替使用"从先摘主后"与"主先摘从后"两种摘挂顺序；
3. **百万次随机增删混沌**（大魔王）：1M key 宇宙 / 1,000,000 op，`std::set` 做 oracle，
   逐 op 对账 size、每 4096 op 全树 `check()`、每 65536 op 全量中序对拍，
   收尾随机全量排空 + 空树再删必 false；另加 4096 key / 20 万 op 的高翻台补刀。
   节点池故意预填垃圾链接（0x1/0x2/0x3），证明轮子不依赖"干净节点"。

多条 seed 全绿（`0x5eed1234` + 12 个随机 seed），单次约 4 s（含 ASAN）。

### 4.2 其余可参考件

| 资产 | 行数 | 用途 |
|---|---|---|
| `../../../ravenfs/linux/ravenfs_allocator_slice.c` | 724 | **块组 C 版完整翻译范本**（`mgr_slice_t` 逐方法对位 + 节点池 `rfs_slice_alloc`） |
| `../../../ravenfs/include/linux/ravenfs_run_list.h` | 208 | `fs_run_list_t` / `dlist` 的 C 等价物，分配器可注入 |
| `../../../ravenfs/include/linux/ravenfs_rbtree_owning.h` + `../../../ravenfs/linux/ravenfs_rbtree_owning.c` | 130 + 206 | owning 变体（复用同一套 rebalance）；本移植用不上，留作参考 |

### 4.3 extent 树用内核自己的 `Ktemplats::RBTree`，不用侵入式树

两条路都通，选后者是为了**少接一层转接**：

| | 侵入式树（§4.1） | `Ktemplats::RBTree`（选它） |
|---|---|---|
| 元素内存 | 调用方给（`container_of` 取载荷） | 树自己 `allocate_node`（`virtual`，可覆写成从元素区池取） |
| 一个元素挂多棵树 | 支持（member hook） | 不支持 |
| bound | 有 | **缺，补 ~15 行** |
| 适配工作量 | `container_of` + 节点内嵌 + C/C++ 混编 | 一个子类（覆写 alloc/dealloc）+ 一个 `Compare` 函数 |

extent 树**不需要**"一元素挂两树"（那是 fr 的特权），也不需要跨语言复用；
元素生命周期与树完全同步（挂载期建、卸载期拆）。所以直接子类化内核树：

```
struct extent_tree_t : Ktemplats::RBTree<ip_extent, ip_extent_cmp> {
    rfs_pool* pool;
protected:
    Node* allocate_node(const ip_extent& v) override { /* pool.take()，空返回 nullptr */ }
    void  deallocate_node(Node* n) override        { /* pool.give(n) */ }
};
```

注意 `size()` 是 O(n) 递归遍历（`Ktemplats.h:704`）：树里维护一个自己的 `n_ext_` 计数，
**不要**在热路径调 `size()`。

---

### 4.4 用户态翻译核心（本次交付：`rfs_alloc_core`）

设计方口径：**先把 fs_allocator 的语义翻成用户态可链接、可单测的版本**，再接 mount/IO。
因此本轮新增两个**纯内存**文件（不 include `rfs_platform.h` / `rfs_internal.h` / `mount`）：

| 文件 | 内容 |
|---|---|
| `src/include/init/ravenfs/rfs_alloc_core.h` | `rfs_elem_region` / `fr_space` / `rfs_extent_tree` / `blk_slice` / `blk_group` / `inode_space` 的接口与不变量 |
| `src/init/ravenfs/rfs_alloc_core.cpp` | 逐条翻译 god 的 `mgr_slice_t` / `inode_data_plane_t` / router |
| `src/tests/rfs_alloc_core_test.cpp` | 宿主参考模型对拍 + 随机差分 + 故障注入 |

翻译对位表：

| god | 本轮 | 语义保留点 |
|---|---|---|
| `mgr_slice_t` | `blk_slice` | 全局位号、主从双树（侵入式）、best-fit 头部上挖、`free_interval` 邻接融合、`soft_occupy` 锚定前缀、`test_interval` 双查 |
| `fs_allocator_t`（block 组） | `blk_group` | 2^n 片数推导 / 末片非空 / `per_slice_bits`、per-CPU preferred、分配 `try_lock` 忙则换片、定点对阻塞抢、跨片释放、跨片锚定续圈 |
| `inode_data_plane_t` | `inode_space` | fr 主从树 best-fit/幂等释放/不合并、extent 稠密无洞校验、`locate` 翻译、`grow` 取片→extent→fr 的顺序与回滚 |
| `std::set` / `boost::intrusive` | `Ktemplats::RBTreeIntrusive` / `Ktemplats::RBTree` | 一元素双钩子；extent 节点池；`upper_bound_by` + `allocate_node` 判空（§4.3） |
| 元素区（§6） | `rfs_elem_region` + 各池空闲链 | 初始预留 + slab 增长；增长失败 → `RC_ERR_STATE` 且树不动 |

**刻意未移植**（与 §1.1 一致）：`wring_tail`、`DEFRAG` / `alloc_hard_longest_first`、
跨片软分配（`soft_alloc` / `block_alloc_soft`）。`block_occupy_soft` 与 `block_free`
按完整版保留（trimmed 的 `occupy_tail` / `free_run` 是它们的单段退化形态）。

**接口形态（修订 6）**：初始化一律「cfg 结构体 + 元素区」，不再堆裸参数：

```cpp
rfs_fr_cfg            { ranges, count, total_inodes, capacity };
rfs_blk_slice_cfg     { bits, origin, count, capacity };
rfs_blk_group_cfg     { bitmap, nbits, cpu_slots, min_slice_bits, cpu_id, slack_per_slice };
rfs_inode_space_cfg   { pieces, extents, extent_count, fr, fr_count, ... };

int fr_space::init(const rfs_fr_cfg&, rfs_elem_region*);
int blk_slice::init(const rfs_blk_slice_cfg&, rfs_elem_region*);   // shutdown() 对位
int blk_group::init(const rfs_blk_group_cfg&, rfs_elem_region*);
int rfs_extent_tree::init(rfs_elem_region*, uint64_t capacity);    // 只有一个参数，留在位
int inode_space::init(const rfs_inode_space_cfg&, rfs_elem_region*, blk_group* owner = nullptr);
```

元素区**不持有内存**：kernel.elf 由 mount `platform_dma_alloc` 后 `attach`，卸载
`platform_dma_free`；宿主单测自己 `aligned_alloc` / `free`。同一份 `.o` 三世界通吃，
不需要编译期宏。名字叫 `rfs_elem_region` 而不是 HCB，避免与 `kpoolmemmgr` 的
Heap Control Block（多堆、2 MiB/堆）混淆。

失败模型（对位 §5.3）：

- `free_interval` 纯插入 = 净 +1，先 `pool_take()` 再动树；池空 → `RC_ERR_STATE`，树不动；
- 融合 1/2 邻、alloc 切分 = 复用被摘元素（净 ≤ 0），零分配；
- `grow`：先备 fr 元素 → 改 extent → 扩上界 → 插 fr；任一步失败退片、`pieces` 不动；
- 元素池的**初始容量**由调用方（挂载期预分析）给；`blk_group::init` 的
  `slack_per_slice` 就是 §6.4 的初始 hint。运行期池空时按 slab 向注入的
  `rfs_mem_source` 增长（§5.3），预分析值不是上限。

锁：**目前只做了宿主/空实现两档**（`USER_MODE` = `std::mutex` / `std::shared_mutex`；
其余 = 空实现）。**这是本轮唯一未闭合的世界边界**：`kernel.elf` 必须接
`kmutex` / `krwlock`，而 init/panic 要空实现；同一批 `.o` 同时链进三个世界，
所以接线时应改成 `rfs_platform.h` 的**链接期 lock 钩子**（不能靠编译期宏，
否则 kernel 会静默用到空锁）。`rfs_alloc_core.h` 文件末尾已写 TODO。

宿主验收（ASAN+UBSAN）：

```
g++ -std=c++23 -O2 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
    -DUSER_MODE -I src/include src/tests/rfs_alloc_core_test.cpp \
    src/init/ravenfs/rfs_alloc_core.cpp -o /tmp/opencode/rfs_alloc_core_test
/tmp/opencode/rfs_alloc_core_test [seed]
```

覆盖：元素区边界；fr 装载负例 / 池空原子失败 / **30 万 op** 与区间模型逐条对拍；
extent 树 `upper_bound_by` / 节点池；block 片 **12 万 op**（alloc 与位图模型逐结果对拍、
free 重叠拒绝、soft_occupy、test_interval）；4 片路由 **8 万 op**（逐片 dump 与全局位图
对拍、排空、逐块榨干再全还）；inode 面全域 `locate` 对拍 + grow 扩尾合并 + 块耗尽
`NO_BLOCK` + extent 节点池空回滚。多 seed 全绿（约 21 s / seed，含 ASAN）。

---

### 4.5 并发与真实碎片镜像靶场（本轮新增）

#### A. SMP / 读写争用（`src/tests/rfs_alloc_core_mt_test.cpp`）

| 项 | 内容 |
|---|---|
| blk_group | 4 线程（每线程唯一 `cpu_id`）并发 `alloc_hard` / `free_run` / `occupy_soft`；原子位图检查**绝不双发同一块**；终态逐位复原 |
| inode_space | 4 写线程 `alloc` / `free_inode` + 2 读线程 `locate` / `dump_extents` / `dump_fr` / `test_inode`；extent 固定，不混入 grow |
| sanitizer | ASan+UBSan 与 **TSan** 两套都跑；TSan 零报告 |
| 结果 | 40k op/线程（可调）：blk alloc/free/occ 6.3万/7.3万/1.1万；inode 8.1万 alloc + 16 万 locate；终态 free_total 复原、`fr_check`/`extent_ok` 通过 |

```
g++ -std=c++23 -O1 -g -fsanitize=thread -DUSER_MODE -I src/include \
    src/tests/rfs_alloc_core_mt_test.cpp src/init/ravenfs/rfs_alloc_core.cpp \
    -pthread -o /tmp/opencode/rfs_alloc_core_mt_tsan
/tmp/opencode/rfs_alloc_core_mt_tsan [seed] [ops]
```
另用 `-fsanitize=address,undefined` 同源再跑一遍。

#### B. 真实碎片镜像只读靶场（`src/tests/rfs_alloc_core_image_test.cpp`）

做法：**只读**打开镜像 → 现有 `rfs::mount` 解析 SB/位图/iplane/fr → 把盘上真值喂给
`blk_group` / `inode_space` → 逐片、逐 extent、逐 fr、逐 inum 对拍 → 在真实位图上跑
随机 alloc/free/occupy，用位图 oracle 查双发 → 打印元素区标定值。

镜像（一次性资产，放 `/mnt/huge_data`，不进 git）：

```
truncate -s 32G /mnt/huge_data/rfs-frag32.img
mkfs.ravenfs -f --label=gta-frag /mnt/huge_data/rfs-frag32.img
rfs_admin /mnt/huge_data/rfs-frag32.img cpin "/mnt/huge_data/GTAV Source" /GTAV
# 外部生成删除清单（script 内不做随机），删 40% 文件
find "/mnt/huge_data/GTAV Source" -type f | shuf -n <40%> | sed 's#^./#/GTAV/#' > /tmp/rm.list
rfs_admin /mnt/huge_data/rfs-frag32.img script - <<'EOF'
#!rfs-script v1
rm --batch /tmp/rm.list --fail-fast
EOF
```

实测（GTAV 18 GiB / 138,772 文件，删 55,508 个）：

| 指标 | 灌入后 | 删 40% 后 |
|---|---|---|
| free blocks | 3,891,134 | **5,850,478** |
| 极大空闲 run（`E_blk`，cpu=4） | 5 | **34,445** |
| 最长 run | 2,096,895 | 2,096,895 |
| inode 片 / inode 总数 | 4,987 / 159,584 | 同 |
| fr 条目 / 空闲 inode | 1 / 29 | **55,509 / 55,537** |
| extent 条数 | 4,950 | 4,950 |

关键发现：

1. **D4 的量化证据**：同一张碎片盘，位图权威账 `free_all=5,850,478`，
   现有 `blk_allocator::space_scan` 只数到 `3,891,197` —— **1,959,281 块空闲位
   落在当前 `data_start_ = inode_plane_end` 之下**。这正是 W5/D4 要修的
   「`data_start_` 被 inode 平面上界钉死」；新核心按位图权威，34,445 个 run 全部可见。
2. **1.5× slack 够用**：50k 随机 op 下块池高水位 **35,222**，`1.5×E_blk=51,731`；
   fr 池高水位 **55,510**，`1.5×E_fr≈83,263`。两组都在 1.5× 内。
3. **元素区实测**（32G GTAV 碎片盘）：
   - block：位图副本 1 MiB + 34,445 × 88 B ≈ 2.9 MiB；1.5× ≈ 4.4 MiB；
   - inode：55,509 × 88 B ≈ 4.7 MiB；1.5× + extent 节点 ≈ 8 MiB；
   - 合计 ~13 MiB，远大于 init `.heap` 的 2 MiB —— 继续证明必须自开元素区（§6.1）。
4. **只读证明**：测试前后 `stat` 的 `st_size/st_mtime` 必须一致（`##IMG_READONLY_OK##`）。
5. **几何一致性**：cpu=1/4/8 三种片数下，逐片 dump 都与盘上位图逐位一致；
   `E_blk` 随片数略变（34,443 / 34,445 / 34,448），符合「跨片 run 被边界切开」。
6. **grow**：8 轮 × 4 片，extent 4,950 → 4,958（真实物理不邻接，逐条追加），
   `free_blocks` 每轮 −8，新片 `locate` 正确；读只改内存，不写盘。

```
g++ -std=c++23 -O2 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
    -DUSER_MODE -I src/include src/tests/rfs_alloc_core_image_test.cpp \
    src/init/ravenfs/rfs_io.cpp src/init/ravenfs/rfs_mount.cpp \
    src/init/ravenfs/rfs_iplane.cpp src/init/ravenfs/rfs_nameplane.cpp \
    src/init/ravenfs/rfs_alloc.cpp src/init/ravenfs/rfs_dentry.cpp \
    src/init/ravenfs/rfs_file.cpp src/init/ravenfs/rfs_extent.cpp \
    src/init/ravenfs/entity.cpp src/init/ravenfs/rfs_alloc_core.cpp \
    src/utils/crc32.cpp -pthread -o /tmp/opencode/rfs_alloc_core_image_test
/tmp/opencode/rfs_alloc_core_image_test /mnt/huge_data/rfs-frag32.img 50000 4
```

同一张盘上的并发相位（测试内自动执行）：

- **blk_group**：4 线程、每线程唯一 `cpu_id`、原子位图逐位 CAS；25k op/线程，
  alloc 41,590 / free 43,417 / occupy 10,014，池峰值 **36,776**，双发计数 0，
  终态逐位回到盘上初值；TSan 无报告。
- **inode_space**：4 写线程（alloc/free_inode）+ 2 读线程（locate/dump_extents/
  dump_fr），12.5k op/线程；25,497 次 alloc、50,000 次 locate，终态
  `free_total=55,537` 复原、`fr_check`/`extent_ok` 通过；池峰值 55,509。
- 上述相位在 **ASan+UBSan** 与 **TSan**（含完整 mount 解析）下都跑过；TSan 一次约 2 min。

**边界**：这是「真实初始态 + 内存分配」的靶场，不是持久化端到端。写回位图/fr/extent
再 `rfs_admin audit/df` 仍要等 W4/W3.5 接线（见 §8 W8）。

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

### 5.3 内核侧的替代：池可增长 + 失败原子

侵入式树 + 调用方持元素 + 空闲元素链把原型的「两阶段窗口」消掉了；但**元素来源
不能是固定上限**（修订 8）：

| 操作 | 元素净变化 | 可能触发增长？ |
|---|---|---|
| `free_interval` 纯插入 | +1 | **是**（池空 → 要新 slab） |
| `free_interval` 融合 1 邻 | 0 | 取空闲链，不增长 |
| `free_interval` 融合 2 邻 | −1 | 不增长（还 1 个） |
| `alloc` 切分 | +1 | **是**（池空 → 要新 slab） |
| `alloc` 刚好用尽 | −1 | 不增长 |
| 从树挂/摘 | 0 | **永不增长**（侵入式插入不分配） |
| `grow` 加 fr | +1 | **是** |
| `extent` 树 insert | +1 节点 | **是**（节点池空 → 新 slab） |

四条纪律：

1. **先备后用**：需要新元素时先 `pool_take()`，拿到之后才动树；拿不到 →
   `RC_ERR_STATE`，树一位没动（失败原子）。
2. **池可增长，但按 slab**：每池维护 `slab / bump / cap`；耗尽时向
   `env->bulk->alloc(slab_bytes, alignof(elem))` 要一块（默认 64 KiB），
   切成元素继续用。**不是**每次插入一次分配。
3. **slab 不回收**（直到 shutdown）：元素地址必须稳定（树节点在元素里），回收
   slab 需要 per-slab 引用计数 + 空闲链拆分，收益不抵复杂度。风险见 §10。
4. **装配期照抄原型**：`enable()` 失败清空片、`setup_slices` 逐片回滚。

顺带修原型两处隐患（移植时顺手）：

- `enable_slice:136` 无条件 `free_count_ += run_len`，未检查 `insert_both` 是否成功；
- `grow_locked` 里 `pieces_ += k` 在 fr 插入之前；内核版应"先插 fr 成功、再改 pieces"。

增长发生在哪里、锁序怎么排：

- 片的树操作已持 `slice.lock`；池耗尽时在**持片锁**的情况下向 `env->bulk` 要
  slab。因此锁序是 `fr > extent > slice > env.bulk > 世界内存管理器`。
  env 回调内部若还要加锁（如 kpoolmemmgr 的 HCB 自旋锁），必须在最底层，
  且不得回调 FS。
- 增长是摊薄的：一次 64 KiB slab ≈ 744 个 88 B 元素，稳态插入远少于这个量。
- 失败面：`pool_take()` 返回 nullptr → 当前操作 `RC_ERR_STATE`，树不动；
  重试由上层（VFS/kshell）决定，不在分配器里自旋等内存。

### 5.4 与"稳态零分配"的关系（旧不变量的降级）

旧版写的是「稳态零分配」。**这条现在只作为性能目标，不再是正确性约束**：

- 软目标：稳态下绝大多数操作走空闲链，不进 env；
- 硬约束只剩「失败原子」——增长失败时树/位图必须一位不动；
- 因此 `pool_take()` 的失败必须一路透传到 `RC_ERR_STATE`，不能在中间吞掉。

## 6. 内存轮子：可增长的元素区（挂载期起步 + 运行期生长）

### 6.1 决定：不改 init 映像 ABI

**不做**（明确否决）：

- 调 `init_v4.ld` 的 `INIT_HEAP_SIZE` / `INIT_IMAGE_SIZE`；
- 调 `edk2/PlayOSLoaderPkg/Kernelaffairs.h` 的 `INIT_IMAGE_VA_SIZE`（loader 逐段校验
  `p_vaddr + p_memsz ≤ base + size`，改了必须重编 bootloader）；
- 在运行期向 **init 链接期堆** 追加（`.heap` 固定 2 MiB，不扩它）；
  运行期的增长走各自的 `env->bulk` / `env->meta`，与 init 映像 ABI 无关。

理由（设计方 2026-11-15）：**"乱改这种 ABI 契约不现实；看到内存不够，就另开自己的
元素区，提前在业务逻辑里预分析规划。"** 且 `init.elf` 的 `.heap` 是 **2 MiB 链接期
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

⇒ **元素区的 bulk 页从现成页钩子要，不碰 init 堆。**

> 注意：元素区是**纯 CPU 元数据**，不需要设备可见、不需要物理连续，只要 4K 对齐。
> 现在借 `platform_dma_alloc` 是因为它是三世界唯一现成的"bulk 页"入口；接线时可
> 视情况改名为 `platform_pages_alloc(bytes, align, state)`（顺带把 `page_state_t::fs_meta`
> 定下来），语义更准确。**核心层不调用它**，只 `attach` 调用方给的页组。

> 记账口径：这三份实现会按用途标页状态（init=`dma`、panic=`panic_property`、
> kernel=`kernel_pinned`）。若将来要区分"FS 元数据"，加一个 `fs_meta` 状态即可；
> 本轮沿用现有状态，不新增枚举。

### 6.4 元素区大小：预分析只做「初始 hint」，不是上限

挂载时本来就要读整卷位图并建树，**顺手把"起步要多少元素"数出来**，用来避免
一上来就几百次 slab 增长；它**不是**容量上限：

```
run1  读整卷位图（bitmap_blocks × 4K）→ 逐片扫极大空闲 run
      ⇒ E_blk = 块组元素数（精确）
run2  读 inode 面映射树 → extent 条数
      ⇒ E_ext = extent 元素数（精确）
run3  读 fr 快照 → 条目数
      ⇒ E_fr  = fr 元素数（精确）

need = bitmap_bytes                    // 位图副本，768 KiB @24 GiB
     + E_blk × sizeof(blk_elem)        // 8 + 8 + 2×32 = 80 B
     + E_ext × sizeof(ext_node)        // ~56 B（RBTree Node：4 指针 + bool + T）
     + E_fr  × sizeof(fr_elem)         // 80 B
     + slack                           // 见下
```

2 TiB 级大盘的碎片上限根本无法静态给出：块空闲 run 最坏可到 `total_blocks/2`，
fr 在长期增删下可持续细碎。所以：

- 初始按 `E_*` 的 1.25–2 倍预留（hint，只看挂载那一刻的碎片度）；
- 运行期池空 → 按 slab 向 `env->bulk` 增长（§5.3），**没有硬上限**；
- 增长失败才 `RC_ERR_STATE`，并由 `env->log` 打出"哪类元素耗尽 + 当前条数 + slab 数"；
- 2 TiB 参考量级：位图副本 64 MiB；inode 片 ≈ 31.9 万 / inode ≈ 1020 万；
  fr 元素最坏 ~510 万条 × 88 B ≈ 450 MiB —— 这些数字说明"一次要够"必然作废。

24 GiB 实例（`frag.img`：3 万洞）：

| 项 | 值 |
|---|---|
| 位图副本 | 768 KiB |
| 块组元素（30k × 80 B） | 2.4 MiB |
| inode extent 元素（5k × 56 B） | ~280 KiB |
| fr 元素 | 数 MiB 内 |
| **合计** | **~6 MiB**（不含 slack） |

32 GiB 脏卷（GTAV 删 40%）实测 ~13 MiB —— 见 §4.5 与 §6.6 的容量核对。

### 6.5 元素区形态（`rfs_elem_region`，不叫 HCB）与"本轮不动"清单

```
struct rfs_elem_region {          // 可增长的 bump 区（不分页、不回收）
    rfs_mem_source* src;          // 从 env->bulk / env->meta 注入
    chunk* head;                  // 当前 bump 块（单向链，≥4K 对齐）
    uint64_t slab_bytes;          // 默认 64 KiB
    rfs_mutex lock;               // 只在增长时取
    // chunk = { next; bytes; off; } 放在块头；分配 = 对齐 bump，不够就向 src 要下一块
    // 大请求（如 2 TiB 的 64 MiB 位图副本）单独占一块，不塞进 slab
    // 注意：**不是** kpoolmemmgr 的 HCB；本类只借内存，不拥有。
};
```

- 每个元素池自己维护 `slab / bump / cap`：`take()` 先空闲链，再 slab bump，
  最后向 region 要一块 64 KiB slab；`give()` 进空闲链。这样增长发生在**池锁内**
  但频率极低，且 region 的内部锁只在换块时被取到。

- 元素池 = "空闲链 + slab bump"：`take()` 先空闲链，再当前 slab 的 bump，
  最后向 `rfs_mem_source` 要新 slab；`give()` 进空闲链。增长频率是摊薄的；
  slab 生命周期 = 挂载期（不回收）。
- **本轮不动**：trimmed 现有 42 处 `new[]` 里的绝大多数（`rfs_dentry.cpp` 节点、
  `rfs_extent.cpp` 节点、`rfs_alloc.cpp:519/669` 的快照缓冲）。它们在 OOM 时仍然是
  trap/halt；本轮只保证**分配器新增路径**可失败。迁移计划见
  `Docs/env_injection_draft.md` §4.4 E3（`new[]` → `env->meta`）。
  **例外（随 W3.5 消失）**：`rfs_iplane.cpp:75` 的 ext 扩容 `new ip_extent[nc]`——
  extent 换成 `Ktemplats::RBTree` 后由 `rfs_elem_region` 节点池供节点，取不到即 `RC_ERR_STATE`。
- 由此可以后续清理的一个魔数：`rfs_alloc.cpp:511` 的"fr 快照 ≤ 4096 块"规模防御
  （注释自己写着"防 operator new OOM 是 `__builtin_trap`"），切到 `rfs_elem_region` 后应改成
  "按 `hdr.capacity` 算实际大小，不够就 `RC_ERR_STATE`"。

### 6.6 决定：分层——**小对象走 kpoolmemmgr，bulk 元素区走 FPA**

设计方 2026-11-15 追问："你规划确定在 kernel.elf 里面不走 kpoolmemmgr 的统一机制？
而是自己管理？关键是 kpoolmemmgr 天生分片机制，alloc 时候快路径 SMP 友好。"

先把边界说清：核心层**不管理任何页**，"页从哪来"是 mount / 世界层的决定。上一版
把它写成"从 `platform_dma_alloc` 来"，是过粗的措辞，不是"绕过 kpoolmemmgr"的决策。

对 kpoolmemmgr 的实际核对（`src/memory/kpoolmemmgr*.cpp`）：

- 分片是真的：per-CPU 热点堆 `try_lock` → 全局扫描 → `first_linekd_heap` 兜底自旋；
  地址反查 `(ptr - heap_area.start) / 2MiB` 是 O(1)；
- 但它分的是**内存**，FS 要分的是**块号空间**。即使元素内存来自 per-CPU 堆，
  `blk_slice` / `blk_group` 的块号分片一行都省不掉——两件事正交；
- 修订 8 之后元素内存确实要**运行期增长**；但增长是按 64 KiB slab 摊薄的
  （≈744 个元素一次），不是每次插入一次分配。kpoolmemmgr 的快路径是为
  "高频、小对象、短命"设计的，与"低频、大块、长命"的 slab 不匹配；
- 硬约束：`Mem_module` 只链进 `kernel.elf`（`CMakeLists.txt:244`），而
  `ravenfs_module` 要同时链进 init / panic / kernel。核心直接 `kalloc` ⇒ 另外两个
  世界链接失败 ⇒ 只能加桩 ⇒ 又是按世界分叉；
- 容量/粒度（修订 8 后部分缓解）：单堆数据区 2 MiB、单次分配上限约 2 MiB、
  对齐上限 32 KiB。slab 化之后 64 KiB 一块放得下，所以"4.5 MiB 连续数组放不进
  一个堆"这条不再成立；但 2 TiB 量级下元素总量可达数百 MiB，且 slab 生命周期 =
  挂载期，长期占满 per-CPU 小对象堆并不合适 —— 这正是 FPA 的活。

⇒ **决策（设计方拍板）**：

| 用途 | 机制 |
|---|---|
| bulk 元素区（位图副本 / 块元素 / extent 节点 / fr 元素） | `env->bulk`（kernel = FPA `kernel_pinned`，后续可加 `fs_meta`）；初始一块 + slab 增长 |
| 小对象（`mount`、`blk_slice` 数组、控制块、nameplane 头） | `env->meta`（kernel = `kpoolmemmgr_t::kalloc/kfree`） |
| 核心层（`rfs_alloc_core.cpp`） | 只认注入的 `rfs_mem_source`，**不 include 任何堆/页头文件、不认 `rfs_env_t`** |

注入形态见 `Docs/env_injection_draft.md`：顶层实体构造时收 `const rfs_env_t*`，
env 里 `bulk` / `meta` 就是两个 `rfs_mem_source`。

这样 kpoolmemmgr 的"统一机制"覆盖它擅长的部分，bulk 不被 2 MiB 天花板和通用堆
碎片绑架；同一份核心 `.o` 仍能三世界链接。

若将来要连 bulk 也走 kpoolmemmgr（保留全部原意）：需要把 `fr_space` / `blk_slice`
的池从"一个连续数组"改成 chunk 链表，并在 kernel 侧写一个 kpoolmemmgr-backed
region provider。约 200 行核心改动 + 3 个测试回归，可行但不推荐。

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
- 换成元素区之后临界区其实不会睡，但**保持语义对位**比省几纳秒重要：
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
| W1 | `Ktemplats::RBTreeIntrusive` + 宿主单测/百万混沌（**已完成**） | `Ktemplats.h` ~330 行 + 测试 ~520 行 | ✅ |
| W2 | `rfs_elem_region`：**可增长** chunk + bump + 空闲链（宿主核心先交付了固定版，修订 8 要求改为 slab 增长）；页源接线待做 | ~120 行 + 池 | ◐ |
| W3 | fr 双 owning 树 → 单元素双钩子（宿主核心已交付；**池需改 slab 增长**；存储层 load/sync 接线待做） | `fr_space` ~280 行 | ◐ |
| W3.5 | extent 树（**宿主核心已交付**）：`upper_bound_by` + `allocate_node` 判空 + 节点池 + `locate`/`grow`；iplane 落盘接线待做 | `rfs_extent_tree` ~110 行 | ◐ |
| W4 | 块组 `mgr_slice_t` + router（宿主核心已交付；**池需改 slab 增长**；替换窗口位图实现待做） | `blk_slice`+`blk_group` ~560 行 | ◐ |
| W5 | D4：`meta_floor_` 只保 `root_dentry_blk + 2`，位图权威 | 改 ~20 行 | 0.5 d |
| W6 | D3：上限 `bitmap_start / 2` + 下标数组 heapsort 查物理重叠 | ~50 行 | 0.5 d |
| W7 | D5（本文件顺带登记）：fr 装载/分配/查含去线性扫描 | 随 W3 | — |
| W8 | 宿主自测（`-DUSER_MODE`）+ 并发/真实镜像靶场（**已完成**，§4.5）+ kshell 走查（待接线） | 3 个测试 TU | ◐ |

约 **9.5 人日**；真正新写的代码不到 1,100 行，其余是复用与删减。
W2–W4 的纯内存逻辑已交付一版（§4.4），但修订 8 要求把固定池改成**可增长 slab**，
所以剩余是：slab 返工 + 页源/堆源经 `rfs_env_t` 注入（`Docs/env_injection_draft.md`）
+ 挂载装载 / 落盘 / kernel 锁钩子 / 现有 `rfs_alloc.cpp`、`rfs_iplane.cpp` 的替换。

---

## 9. 验收

1. **W1 树**：`rbtree_intrusive_test` 三层全绿 —— 边界单测、双挂（从先主后/主先从后）、
   **1,000,000 op 随机增删混沌**（std::set oracle + 周期 `check()` + 全量中序对拍 +
   随机排空），ASAN+UBSAN 下多条 seed 通过；`lower_bound`/`upper_bound`/`next`/`prev`
   逐 op 与 STL 对拍。
2. **W3 fr**：装载 1M 条目 ≤ 100 ms（对比现在 O(n²) 不可完成）；best-fit 与 god 逐条对拍。
3. **W3.5 extent 树**：与现扁平数组实现**逐条对拍**——`frag.img`（tree 态）与
   `direct.img`（direct 态）的 `dump_extents` 顺序/内容一致、`prepare` 落盘字节一致；
   `locate` 对 0..inode_count 全域逐 inum 与二分版一致；造 1M 条映射的合成盘能挂上
   （旧实现会撞 `1<<20` 或 `new[]`）；池打空时返回 `RC_ERR_STATE` 且树未变。
4. **W4 块组**：`frag.img` 的 `space free_blocks` 与 `rfs_admin df` 一致（±元数据块）；
   多切片与单切片（`RFS_ALLOC_SLICES=1`）结果一致。
5. **D3/D4**：按 `trimmed_dirty_volume_defects_draft.md` §4.5 / §5.5 原样执行。
6. **元素区**：① 初始预留值与实际起步元素数打印对账；② 2 TiB 级合成态下持续
   分配/释放，池能按 slab 增长而不撞上限；③ 故障注入 `env->bulk` 第 N 次返回 null，
   当前操作返回 `RC_ERR_STATE` 且树/位图一位不动；④ `detach` 后 env 的已分配块计数归零。
7. **锁**：宿主 `pthread` 后端跑多线程压力（片锁争用 + 锁序断言）；
   `kernel.elf` 上跑 kshell 并发两路 mount/umount；`TEST_SYNC` 回归不退化。
8. **用户态翻译核心（本轮）**：`rfs_alloc_core_test` 全绿 —— fr 30 万 op / block 12 万 op /
   路由 8 万 op 与参考模型逐操作对拍；装载负例、重叠拒绝、池空原子失败、grow 回滚
   全部覆盖；ASAN+UBSAN 多 seed。
9. **并发**：`rfs_alloc_core_mt_test` 在 ASan+UBSan 与 **TSan** 下全绿；块绝不双发、
   inode 终态 `free_total` 复原、`fr_check`/`extent_ok` 通过。
10. **真实碎片镜像**：`rfs_alloc_core_image_test` 在 32 GiB GTAV 碎片盘（删 40%）上全绿；
    已量化 D4 的 1.96M 块 gap、1.5× slack 余量、元素区 ~13 MiB 实测；镜像只读（mtime 不变）。
11. **真实镜像并发**：同一张盘上 blk_group 4 线程（原子位图，峰值 36,776，双发 0）+
    inode_space 4 写/2 读（终态 `free_total` 复原）；ASan+UBSan 与 TSan 均全绿。

---

## 10. 未决 / 风险

| 项 | 说明 |
|---|---|
| 元素区 slack 缺省值 | 只影响"初始预留"，不再影响正确性；先按 1.5× |
| slab 不回收的膨胀风险 | 长期运行 + 反复大分配可能让池的高水位长期占住内存；先接受（元素地址要稳定），若实测不可接受再上 per-slab 引用计数 |
| 锁内增长的阻塞 | 片锁内调用 `env->bulk`；FPA 慢路径可能要映射/清零。用 64 KiB slab 把频率压低；若实测抖动明显，改成"锁外预取 + 锁内安装" |
| 2 TiB 的 fr 最坏态 | 理论 ~450 MiB 元素；动态增长能覆盖，但需要确认 FPA 在该量级仍能连续/非连续供给 |
| 位图副本的 4K 对齐 | `slice_base` 要求 4K 对齐；元素区首地址 4K 对齐 + 切片起点按 32768 bit 倍数切即可满足，需在 W4 里加断言 |
| 42 处 `new[]` 的清理 | 本轮不动；`rfs_alloc.cpp:511` 的 4096 块魔数是第一批候选（`rfs_iplane.cpp:75` 随 W3.5 自然消失） |
| `Ktemplats::RBTree` 的 `size()` | O(n) 递归遍历（`Ktemplats.h:704`）；extent 树自己维护 `n_ext_` 计数，热路径不许调 `size()` |
| extent 节点内存膨胀 | 56 B/条 vs 扁平 24 B/条（≈2.3×）；元素区按 `E_ext` 精确给，1M 条极端态才会真付 |
| `panic.elf` 侧 ravenfs | panic 场景没有 24 GiB 脏卷，元素区按同一代码路径但预期小得多；若真不够，返回 `RC_ERR_STATE` 而不是 halt |
| 锁的公平性 | `kmutex` 是 FIFO 严格交接；若将来发现"分配器短临界区被长等待拖慢"，再评估 `try_lock` 换片（router 已按此设计） |
