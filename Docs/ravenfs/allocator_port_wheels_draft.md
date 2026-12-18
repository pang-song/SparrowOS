# RavenFS 分配器移植 — 底层轮子调研与内存/锁策略（草案）

> 状态：**draft — W1 / 用户态核心 / 并发 / 真实镜像靶场已落地；mount / kernel 接线未做**（2026-11-15 立）
> 修订 10：2026-11-18 设计方拍板 —— **`rfs_elem_region` 固定池整体作废**。分配器核心改为
> 注入 `heap_env_t`：主树用 `Ktemplats::RBTree`（容器拥有节点、**每次 insert 真向 heap 要、
> 每次 erase 立即还**），副树用 `Ktemplats::RBTreeIntrusive`（节点嵌在元素里、零分配）；
> fr / blk_slice 的「主 owning + 副侵入」与 extent 树全部动态分配。失败原子靠操作前
> `prepare(n)` 预占待用节点、操作后 `trim()` 归还余量，树里不藏空闲节点。
> 轮子注入方式定案（同一轮）：**不在 `Ktemplats.h` 里塞 `heap_env_t`**，保留/补齐
> `allocate_node` / `deallocate_node` 虚钩子，由子类注入自己的 heap（见 §4.3a）。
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

> **不重写轮子，先收编现成的；不扩 ABI，树节点走注入的 heap；锁用新做的可睡眠原语。**

四条具体结论：

1. **侵入式红黑树已经落地**：`Ktemplats::RBTreeIntrusive`（`src/include/lib/Ktemplats.h`，
   2026-11-15 设计方拍板：放 `Ktemplats.h`、返回值一律 bool）——零分配、节点内嵌、
   同一元素可挂多棵树、带 `lower_bound`/`upper_bound`/`first`/`last`/`next`/`prev`/
   O(1) `size()`/O(n) `check()`。算法与 ravenfs 仓 C 轮子同源，但**不引那份源码**。
2. **内存走注入的 `heap_env_t`**：不动 init 映像 ABI；分配器核心不持页组、
   不自建元素区，所有树节点逐个向 `heap_env_t` 要（`alloc_alignlog2`），
   erase 时立即 `free`。面向 2 TiB 级大盘**不存在容量上限**；OOM 表现为
   `allocate_node` 返回 `nullptr` → `insert` 返回 false → `RC_ERR_STATE`，
   树不动（失败原子）。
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

⇒ **不移植 god 的跨片软分配**：trimmed 已经有**形态等价**的东西——
`blk_allocator::alloc_soft(want, base, got)`（单段、允许部分交付），在
`rfs_file.cpp:403` 是**逐 extent 循环**调用的： "一次逻辑写拆成多段物理映射"
这件事由**文件层自己拆 extent** 完成，不需要分配器把多段攒成一条链再整体回滚。
若将来真需要"一次调用返回多段、失败全回滚"，再补聚合层（连带 `fs_run_list_t`
前插链 + 回滚），本轮不立项。

接线时这条能力落在核心的 `blk_slice::alloc_soft` / `blk_group::alloc_soft`
（2026-11-18 补）：**hint 起扫、单片内、部分交付**，与 god 的 `soft_alloc`
（碎片优先 + 多段链）不是同一个东西，注释里已写清；单分片世界与片内语义等价。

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
| W11 | 整卷位图装载 + 4K 对齐切片 | `slice_config_t` 要求 `slice_base` 4K 对齐 | trimmed 只有 4K 窗口 | **缺**（随位图装载一起，§6） |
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
| 造数组失败 = `new[]` 硬停 | `:76` | 节点取不到 → `RC_ERR_STATE`，树一位没动 |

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
   24 MiB **连续**分配 + 翻倍拷贝。节点按需分配，不再有容量参数。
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

**验收（这次一并落地）**：`tests/host/rbtree_intrusive_test.cpp`

```
g++ -std=c++23 -O2 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
    -I src/include tests/host/rbtree_intrusive_test.cpp -o /tmp/opencode/rbtree_intrusive_test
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
| 元素内存 | 调用方给（`container_of` 取载荷） | 树自己 `allocate_node`（`virtual`，可覆写成从注入的 heap 取） |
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

### 4.3a 轮子怎么拿堆：虚钩子，不把 env 塞进 `Ktemplats.h`（2026-11-18 定案）

两条候选：① `Ktemplats.h` 的容器直接持有 `heap_env_t*`；② 容器保留
`allocate_node` / `deallocate_node` 虚钩子，子类注入自己的 heap。

**选 ②**：

| | ① 轮子持有 env | ② 子类重载虚钩子（选它） |
|---|---|---|
| 依赖 | `Ktemplats.h` 必须 include `abi/env_properties.h`，所有使用者被拖进 FS 的环境 ABI | 轮子零环境依赖，现有 TU 一行不改 |
| 多实例 | 仍要在实例里存指针，并不更省 | 每棵树/链表各带自己的 heap，天然多实例 |
| 失败语义 | 轮子要开始关心 RC / 回滚 | `nullptr` = insert false，回滚留在消费者 |
| 默认路径 | 必须保留 `env==nullptr → new/delete` 后门（env 草案点名的反模式） | 默认实现就是 `new/delete`，不叫后门，是「未注入」的正常形态 |

落地：

- `RBTree` 原本就有两个虚钩子，直接子类化；
- `list_doubly` 同步把 `alloc_node/free_node` 改为虚的
  `allocate_node/deallocate_node`（默认行为不变）；
- **析构期虚调用坑**：`list_doubly::~list_doubly()` 会 `clear()` → 虚函数在基类
  析构期退化为基类实现。用 env 堆的派生类必须**在自己的析构函数里先 clear()**
  （`rfs_nodetree` 已如此）。这条写进 `Ktemplats.h` 注释。

### 4.4 用户态翻译核心（本次交付：`rfs_alloc_core`）

设计方口径：**先把 fs_allocator 的语义翻成用户态可链接、可单测的版本**，再接 mount/IO。
因此本轮新增两个**纯内存**文件（不 include `rfs_platform.h` / `rfs_internal.h` / `mount`）：

| 文件 | 内容 |
|---|---|
| `src/include/init/ravenfs/rfs_alloc_core.h` | `rfs_nodetree`（heap 注入的主树基座）/ `fr_space` / `rfs_extent_tree` / `blk_slice` / `blk_group` / `inode_space` 的接口与不变量 |
| `src/init/ravenfs/rfs_alloc_core.cpp` | 逐条翻译 god 的 `mgr_slice_t` / `inode_data_plane_t` / router |
| `tests/host/rfs_alloc_core_test.cpp` | 宿主参考模型对拍 + 随机差分 + 故障注入 |

翻译对位表：

| god | 本轮 | 语义保留点 |
|---|---|---|
| `mgr_slice_t` | `blk_slice` | 全局位号、主从双树（侵入式）、best-fit 头部上挖、`free_interval` 邻接融合、`soft_occupy` 锚定前缀、`test_interval` 双查 |
| `fs_allocator_t`（block 组） | `blk_group` | 2^n 片数推导 / 末片非空 / `per_slice_bits`、per-CPU preferred、分配 `try_lock` 忙则换片、定点对阻塞抢、跨片释放、跨片锚定续圈 |
| `inode_data_plane_t` | `inode_space` | fr 主从树 best-fit/幂等释放/不合并、extent 稠密无洞校验、`locate` 翻译、`grow` 取片→extent→fr 的顺序与回滚 |
| `std::set` / `boost::intrusive` | `Ktemplats::RBTreeIntrusive` / `Ktemplats::RBTree` | 一元素双钩子；extent 节点池；`upper_bound_by` + `allocate_node` 判空（§4.3） |
| 元素与节点 | `heap_env_t` + `rfs_nodetree` | 主树 insert 真分配 / erase 立即归还；操作前 `prepare(n)`、操作后 `trim()` |

**刻意未移植**（与 §1.1 一致）：`wring_tail`、`DEFRAG` / `alloc_hard_longest_first`、
god 的跨片软分配（`soft_alloc` / `block_alloc_soft`）。`block_occupy_soft` 与
`block_free` 按完整版保留（trimmed 的 `occupy_tail` / `free_run` 是它们的单段退化形态）。

**驱动专用的补充 API**（2026-11-18，接 trimmed 时补）：
`blk_slice::alloc_soft` / `blk_group::alloc_soft`（hint 起扫、部分交付、单分片
等价片内语义）、`blk_slice/group::largest_run`（`space_info` 的 largest_run）、
`blk_slice::hint`（诊断）。它们不是 god 的 `block_alloc_soft`，见 §1.1 ③。

**接口形态（修订 6）**：初始化一律「cfg 结构体 + 元素区」，不再堆裸参数：

```cpp
rfs_fr_cfg            { ranges, count, total_inodes };
rfs_blk_slice_cfg     { bits, origin, count };
rfs_blk_group_cfg     { bitmap, nbits, cpu_slots, min_slice_bits, cpu_id };
rfs_inode_space_cfg   { pieces, extents, extent_count, fr, fr_count, grow_batch_pieces };

int fr_space::init(const rfs_fr_cfg&, const heap_env_t*);
int blk_slice::init(const rfs_blk_slice_cfg&, const heap_env_t*);   // shutdown() 对位
int blk_group::init(const rfs_blk_group_cfg&, const heap_env_t*);   // shutdown() 归还片数组
int rfs_extent_tree::init(const heap_env_t*);
int inode_space::init(const rfs_inode_space_cfg&, const heap_env_t*, blk_group* owner = nullptr);
```

**没有元素区、没有容量参数**：树的节点逐个来自注入的 heap；片数组 / preferred
数组也由 `blk_group` 从同一张 heap 申请并在 `shutdown()` 归还。宿主单测给一个
malloc 后端的 `heap_env_t`；kernel 世界给 kpoolmemmgr 包装的可失败堆。

失败模型（对位 §5.3）：

- 每次 insert 前，按本次要插的条数 `prepare(n)`（纯插入 1 条、切两段 2 条、
  融合 1 条）；prepare 失败 → `RC_ERR_STATE`，树不动；
- insert 消费待用节点，erase 立即 `heap->free`；操作收尾 `trim()` 把没用掉的
  待用节点还 heap —— 树里不保留任何已释放节点；
- `grow`：先备 fr 节点 → 改 extent（extent 节点同样按需分配，失败即回滚）
  → 扩上界 → 插 fr；任一步失败退片、`pieces` 不动；
- 固有权衡：free 路径也是 insert，所以在**持续 OOM**下 free 本身会 `RC_ERR_STATE`
  （与 god 的 `std::set::insert` 可抛同源）；调用方重试，分配器不自旋等内存。

锁：编译期的 `#if USER_MODE` 分叉**已删除**，改为 `rfs_lock.h` 的**链接期
钩子**（§7.1）：存储内联、实现按世界各链一份 TU（init/panic = no-op、
kernel = `kmutex`/`krwlock`、宿主 = `std::mutex`/`std::shared_mutex`）。
`kernel.elf` 的实体类型与预算由 `static_assert` 在构建期看住。

宿主验收（ASAN+UBSAN）：

```
g++ -std=c++23 -O2 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
    -I src/include tests/host/rfs_alloc_core_test.cpp \
    src/init/ravenfs/rfs_alloc_core.cpp tests/host/rfs_lock_host.cpp \
    -o /tmp/opencode/rfs_alloc_core_test
/tmp/opencode/rfs_alloc_core_test [seed]
```

覆盖：heap 注入 / 对齐 / 故障注入；fr 装载负例 / 池空原子失败 / **30 万 op** 与区间模型逐条对拍；
extent 树 `upper_bound_by` / 节点池；block 片 **12 万 op**（alloc 与位图模型逐结果对拍、
free 重叠拒绝、soft_occupy、test_interval）；4 片路由 **8 万 op**（逐片 dump 与全局位图
对拍、排空、逐块榨干再全还）；inode 面全域 `locate` 对拍 + grow 扩尾合并 + 块耗尽
`NO_BLOCK` + extent 节点池空回滚。多 seed 全绿（约 21 s / seed，含 ASAN）。

---

### 4.5 并发与真实碎片镜像靶场（本轮新增）

#### A. SMP / 读写争用（`tests/host/rfs_alloc_core_mt_test.cpp`）

| 项 | 内容 |
|---|---|
| blk_group | 4 线程（每线程唯一 `cpu_id`）并发 `alloc_hard` / `free_run` / `occupy_soft`；原子位图检查**绝不双发同一块**；终态逐位复原 |
| inode_space | 4 写线程 `alloc` / `free_inode` + 2 读线程 `locate` / `dump_extents` / `dump_fr` / `test_inode`；extent 固定，不混入 grow |
| sanitizer | ASan+UBSan 与 **TSan** 两套都跑；TSan 零报告 |
| 结果 | 40k op/线程（可调）：blk alloc/free/occ 6.3万/7.3万/1.1万；inode 8.1万 alloc + 16 万 locate；终态 free_total 复原、`fr_check`/`extent_ok` 通过 |

```
g++ -std=c++23 -O1 -g -fsanitize=thread -I src/include \
    tests/host/rfs_alloc_core_mt_test.cpp src/init/ravenfs/rfs_alloc_core.cpp \
    tests/host/rfs_lock_host.cpp \
    -pthread -o /tmp/opencode/rfs_alloc_core_mt_tsan
/tmp/opencode/rfs_alloc_core_mt_tsan [seed] [ops]
```
另用 `-fsanitize=address,undefined` 同源再跑一遍。

#### B. 真实碎片镜像只读靶场（`tests/host/rfs_alloc_core_image_test.cpp`）

做法：**只读**打开镜像 → 现有 `rfs::mount` 解析 SB/位图/iplane/fr → 把盘上真值喂给
`blk_group` / `inode_space` → 逐片、逐 extent、逐 fr、逐 inum 对拍 → 在真实位图上跑
随机 alloc/free/occupy，用位图 oracle 查双发 → 打印节点峰值。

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
3. **旧版元素区实测**（32G GTAV 碎片盘；修订 10 后元素区已删除，数字留作容量参考）：
   - block：位图副本 1 MiB + 34,445 × 88 B ≈ 2.9 MiB；1.5× ≈ 4.4 MiB；
   - inode：55,509 × 88 B ≈ 4.7 MiB；1.5× + extent 节点 ≈ 8 MiB；
   - 合计 ~13 MiB，远大于 init `.heap` 的 2 MiB —— 这也是旧版必须自开元素区的原因。
4. **只读证明**：测试前后 `stat` 的 `st_size/st_mtime` 必须一致（`##IMG_READONLY_OK##`）。
5. **几何一致性**：cpu=1/4/8 三种片数下，逐片 dump 都与盘上位图逐位一致；
   `E_blk` 随片数略变（34,443 / 34,445 / 34,448），符合「跨片 run 被边界切开」。
6. **grow**：8 轮 × 4 片，extent 4,950 → 4,958（真实物理不邻接，逐条追加），
   `free_blocks` 每轮 −8，新片 `locate` 正确；读只改内存，不写盘。

```
g++ -std=c++23 -O2 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
    -I src/include tests/host/rfs_alloc_core_image_test.cpp \
    src/init/ravenfs/rfs_io.cpp src/init/ravenfs/rfs_mount.cpp \
    src/init/ravenfs/rfs_iplane.cpp src/init/ravenfs/rfs_nameplane.cpp \
    src/init/ravenfs/rfs_alloc.cpp src/init/ravenfs/rfs_dentry.cpp \
    src/init/ravenfs/rfs_file.cpp src/init/ravenfs/rfs_extent.cpp \
    src/init/ravenfs/entity.cpp src/init/ravenfs/rfs_alloc_core.cpp \
    tests/host/rfs_lock_host.cpp \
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

### 5.3 内核侧的替代：注入 heap + prepare/trim（2026-11-18 修订 10）

旧版「元素池 + slab 增长」作废。现在：

| 操作 | 节点净变化 | 是否触碰 heap |
|---|---|---|
| `free_interval` 纯插入 | +1 | 是（先 `prepare(1)`） |
| `free_interval` 融合 1 邻 | 0 | 是（prepare 1、erase 归 1、insert 消 1） |
| `free_interval` 融合 2 邻 | −1 | 是（prepare 1、erase 归 2、insert 消 1） |
| `alloc` 切分 | +1 / 0 | 是（按要插的条数 prepare） |
| `alloc` 刚好用尽 | −1 | 否（erase 后无 insert） |
| 从树挂/摘 | 0 | 否（侵入式不分配） |
| `grow` 加 fr | +1 | 是（`fr_.reserve()`） |
| `extent` 树 insert | +1 节点 | 是 |

四条纪律：

1. **先备后用**：一次操作要插 n 条，就先 `prepare(n)`；失败 → `RC_ERR_STATE`，
   树一位没动。prepare 成功则后续 insert 必定成功（消费待用节点，不再打 heap）。
2. **真分配、真释放**：`allocate_node` 直接 `heap->alloc_alignlog2`；
   `deallocate_node` 立即 `heap->free`。树不缓存已释放节点。
3. **操作收尾 `trim()`**：本次多备的节点还给 heap；正常路径 `spare == 0`。
4. **装配期照抄原型**：`enable()` 失败清空片、`setup_slices` 逐片回滚。

增长发生在哪里、锁序怎么排：

- 片的树操作已持 `slice.lock`；节点分配在**持片锁**下向 `heap_env_t` 要。
  锁序是 `fr > extent > slice > heap > 世界内存管理器`。
- `heap_env_t` 回调内部若还要加锁（如 kpoolmemmgr 的 HCB 自旋锁），必须在最底层，
  且不得回调 FS；回调本身不承诺线程安全，串行化由调用方（片锁/读写锁）负责。
- 失败面：`prepare` / `insert` 返回失败 → 当前操作 `RC_ERR_STATE`，树不动；
  重试由上层（VFS/kshell）决定，不在分配器里自旋等内存。

### 5.4 「稳态零分配」已作废

新模型下每次 insert 都真实分配，**稳态零分配不再是目标**。正确性约束只剩：

- **失败原子**：操作序列的第一步（prepare）失败时，树/位图一位不动；
- **内存诚实**：erase 立即归还，分配器不长期持有已释放的节点；
- **可回滚的 OOM**：`heap->alloc` 返回 `nullptr`，不是 trap/halt/panic。

## 6. 内存轮子：`heap_env_t`（原「可增长元素区」作废）

> 2026-11-18 修订 10：`rfs_elem_region`、挂载期预分析、slab 增长**全部作废**。
> 本节保留的唯一结论是「不改 init 映像 ABI」（§6.1）。

### 6.1 结论：不改 init 映像 ABI

**不做**（明确否决）：

- 调 `init_v4.ld` 的 `INIT_HEAP_SIZE` / `INIT_IMAGE_SIZE`；
- 调 `edk2/PlayOSLoaderPkg/Kernelaffairs.h` 的 `INIT_IMAGE_VA_SIZE`（loader 逐段校验
  `p_vaddr + p_memsz ≤ base + size`，改了必须重编 bootloader）；
- 在运行期向 **init 链接期堆** 追加（`.heap` 固定 2 MiB，不扩它）。

### 6.2 新的内存形态

| 世界 | 注入给 `rfs_alloc_core` 的 heap |
|---|---|
| `init.elf` | `init_heap::alloc`（可失败，2 MiB 链接期堆） |
| `panic.elf` | panic 堆（16 MiB，可失败） |
| `kernel.elf` | `kpoolmemmgr_t::kalloc/kfree` 包装（per-CPU 堆，可失败、线程安全） |
| 宿主单测 | malloc / aligned_alloc；可注入「第 N 次分配失败」 |

分配器核心只认 `heap_env_t`（`abi/env_properties.h`）的
`alloc / calloc / alloc_alignlog2 / calloc_alignlog2 / free`；本层只用
`alloc_alignlog2` + `free`，对齐取 `alignof(Node)`。

---

## 6.5 位图权威与 `meta_sync`（2026-11-18 定案）

> 本节记录 W4 块分配器换芯（删 `blk_allocator`、直用 `blk_group`）时对
> 「位图什么时候落盘」的最终裁决；与 §6 的 heap 决策配套。

### 6.5.1 位图全量常驻内存

- mount 一次 `read_blocks(bitmap_start, bitmap_blocks)` 把**整幅**位图读进
  `heap()->alloc_alignlog2(..., 12)` 的 4K 对齐缓冲，整个挂载会话常驻。
- 块操作 = `mount::blk_*` 包装：先动 `blk_group` 的主从区间树（找块），成功
  之后再改位图缓冲（两份账同步）；失败原子性由 `blk_group` 的
  `prepare(n)` / `trim()` 保证，位图只在树操作成功后才改。
- **没有中途回写、没有 dirty 窗**：`blk_bitmap_flush()` 就是整幅写
  （`bitmap_blocks × 4K`，2 TiB 卷 = 64 MiB）。这是设计方明确接受的代价：
  崩溃窗口从「单窗」扩大到**整个挂载会话**——掉电只泄漏，绝不双发
  （盘面旧位图把已分配块当空闲 → 数据可能被覆盖；但同一块不会被两个
  inode 同时引用，因为 inode 提交本身也只在 `meta_sync` 落盘）。

### 6.5.2 `meta_sync` 是唯一的元数据落盘点

顺序（硬）：

```
位图 → 映射树节点 → fr 快照 → flush → 单块写 SB（crc 重算）→ flush
```

实现上由 `fr_allocator::sync()` 编排前五步（③ 已经调用 `blk_bitmap_flush`），
`mount::meta_sync()` 再补一次位图兜底 + `io_.flush()`，因此**幂等**：
clean 状态下重复调用只做整幅位图写 + flush，失败重试安全。

- `ravenfs_entity_t::sync()` 保留名字，转调 `mount::meta_sync()`；
- 公共头新增 `ravenfs_entity_t::meta_sync()`（业务显式调用；高风险操作前
  必须先落一次）；
- **umount 必经**：`mount::shutdown()` = pending drop → fr 兜底 sync →
  干净卸载收据 → iplane/nameplane shutdown → 位图整幅写 → 拆块组 →
  还位图缓冲 → io shutdown。顺序错了会让 fr 兜底 sync 用到已拆的 group。

### 6.5.3 单分片配置

`blk_group` 的固定参数（trimmed 单线程世界）：

```
cpu_slots      = 1
cpu_id         = nullptr        /* 恒 0 */
min_slice_bits = 32768          /* 一个位图块 */
→ slice_count() == 1
```

不做多核 preferred 路由；`blk_group` 的 try_lock/换片逻辑在单分片下退化为
「拿 1 把片锁」——锁实现仍按世界链接（init/panic = noop，kernel = kmutex）。

### 6.5.4 `block 0..meta_floor` 防呆 + D4 安全断言

`meta_floor_ = 1`（**设计方拍板 2026-11-18**，覆盖 draft 初版的
`max(root_dentry_blk + 2, 1)`）：只保**块 0 的 SB 区**，不钉任何地址区间。
演进脉络（三次收窄，都是「位图权威」压过「地址区间」）：

1. 旧值 `max(inode_plane_end, root_dentry+2, 1)` —— D4 根因（tree 态卷物理
   上界把可分配区钉在盘尾，32 GiB frag 盘实测只认 16.2 MiB）；
2. W4 初版去掉 `inode_plane_end`、保留 `root_dentry+2` —— 前提是「根 dentry
   恒在低地址」。**宿主自测打脸**：根树增长/建新根就搬家（trimmed w3 建新根
   到 7078、w75 1024 文件后到 74），重挂载后 floor 跳到中高地址，位图明明说
   `[67, floor)` 空闲，best-fit 落下去就被守卫按「位图漏标」打成
   `RC_ERR_STATE` —— 整个分配器瘫痪（比丢空间更糟，w3c/w75 全套级联失败）；
3. 现值 `1`：根 dentry 的块在被分配的当一刻就已标 used，位图本来就覆盖它，
   地址区间只是冗余且会漂移的第二道账。`data_start_ = meta_floor_`，
   `data_end_ = bitmap_start`。

位图是块归属的唯一权威：inode 片 / fr 快照区 / 根 dentry 的**当前**占用由
位图 used 保护，旧位置释放后可以被复用（这是 D4 修复的前提）。因此 boot
末尾必须做 §5.4 的**三条**断言（**拒绝挂载，不自动修盘**）：

1. inode 平面每条 extent 的物理块在位图里都是 used；
2. 当前 fr 快照区占用的块在位图里都是 used；
3. 根 dentry 叶（`root_dentry_blk` 起 2 块）在位图里都是 used
   （接替被拍掉的地址 floor 保护，2026-11-18 追加）。

`blk_alloc` / `blk_alloc_soft` / `blk_occupy_tail` 成功后还会复核落点
（`[meta_floor_, data_end)`）：出界 = 位图漏标 → `free_run` 回滚树、位图
不动、返回 `RC_ERR_STATE`，作为最后一道闸（floor=1 后实际只剩「块 0 +
位图区」两头，地址无关）。

### 6.5.5 幂等释放与 overlap 计数

旧 `blk_allocator::free_run` 对已空闲区间直接清位、不报错；现有 46 处调用点
（句柄 delayed run、pending 簿记、grow 失败退片……）依赖这条语义。
`blk_group::free_interval` 对**整段已空闲/与空闲段重叠**返回
`RC_ERR_OVERLAP`，因此 `mount::blk_free` 把 `RC_ERR_OVERLAP` **按幂等成功
返回 `RC_OK`**，并累加 `blk_free_overlap_`（诊断用，不构成盘面契约）。

注意部分重叠时核心**一块都不释放**（只泄漏，不误放他人块）；这与旧实现
「按位清整段」不同，属于换芯后更保守的失败面，已验证不影响现存调用点。

### 6.5.6 会话契约：常驻位图没有 dirty 概念 → 同一卷不得有两个活会话

窗口分配器时代，`dirty` 位标记「本次会话改过的窗」；未 dirty 的窗不写回，
所以两个会话短暂重叠时，后卸载的那个**不会**把自己没碰过的窗口盖到盘上。
换芯后位图**整幅常驻内存**，`blk_bitmap_flush()` 无差别整幅回写 —— dirty
语义消失。后果：

- 同一卷上会话 A、B 并发存在（即使同进程、同一块设备），A 先释放了一些块，
  B 的位图映像仍是 A 释放前的快照；B 一旦卸载，整幅回写会把 A 的释放
  **覆盖回去**（表现为块泄漏，或更糟：A 新分配的块在盘上被标回 free）。
- 这不是「实现 bug」，是**契约变化**：位图权威化之后，内存位图 = 盘面位图，
  同一卷的两个映像必然互相踩。

契约（宿主测试与上层调用方都必须遵守）：

1. **一个卷在同一时刻只允许一个活 `mount`**（同一进程内也不许两个 entity
   指向同一 backing device / 同一镜像文件）；
2. 测试里 entity 的作用域必须短于「下一份挂载开始」——典型反模式是
   `mount a(...); mount b(...);` 两个 entity 同时存活；正确写法是给每个
   被测会话独立 `{}` 作用域，销毁后再开下一个；
3. 未来的多会话需求（如果真有）必须走进程间锁 / 单写者仲裁，不能靠
   「反正旧窗口分配器没写」这一历史巧合。

> 来源：`tests/host/ravenfs_trimmed_selftest.cpp` w6 case8。旧代码里 case8
> 的 stale entity 与后续挂载共存也「没事」，换芯后它析构时把全 1 位图整幅
> 写回，直接覆盖掉后续会话的释放。测试已改为独立作用域（2026-11-18）。

---

## 7. 锁：可睡眠原语 + **链接期钩子**（`ab7a638`；2026-11-18 定案）

### 7.1 形态：存储在本层，实现按世界链接一份 TU

2026-11-18 之前这里是 `#if defined(USER_MODE)` 的编译期分叉（宿主 = std 锁、
其余 = 空实现）。**已作废**：编译期分叉有两个洞 —— kernel 一旦忘了换就静默
用空锁；同一份 `.o` 也没法在不引 `Scheduler` 符号的前提下链进 init/panic。

现在 `src/include/init/ravenfs/rfs_lock.h` 只给：

- 固定字节的存储（`rfs_mutex` / `rfs_rwlock`，128 B、64 B 对齐）+ 成员方法；
- 一组自由函数钩子（`rfs_mutex_lock` / `rfs_rwlock_lock_shared` / …）；
- `rfs_lock_impl_name()` / `rfs_lock_violations()` 两个自证/诊断钩子。

每个镜像链接**恰好一份**实现 TU：

| 世界 | 实现 TU | 实际类型 |
|---|---|---|
| `init.elf` | `src/init/ravenfs/rfs_lock_nop.cpp` | no-op + 配平计数 |
| `panic.elf` | 同一份 `.cpp`（各自编一份 `.o`） | no-op + 配平计数 |
| `kernel.elf` | `src/fs/rfs_kshell/rfs_lock_kernel.cpp` | **`kmutex` / `krwlock`** |
| 宿主单测 | `tests/host/rfs_lock_host.cpp` | `std::mutex` / `std::shared_mutex` |

**实现 TU 不进 `ravenfs_module`**：kernel.elf 同时链 ravenfs_module 与
rfs_kshell_module，放进去就是「no-op + kmutex」两份定义。漏了实现 TU 的镜像
会在**链接期**报未定义符号 —— 这正是选链接期钩子而不是 env 回调表的原因
（回调表漏填 = 运行期空指针，静默降级）。

### 7.2 为什么不是 `env_properties.h` 的锁子表（被否决的方案）

候选是「锁也像 `heap_env_t` 那样进 env」。否决理由（设计方 2026-11-18）：

> 还是维持 b，因为有睡眠锁的环境可难找，恐怕 b 钩子更友好。

具体不适配点：

- 锁与 heap 不同 —— 它要「对象存储 + 就地构造」。env 子表要么把存储几何
  （bytes/align）暴露给每个消费者，要么改成世界 `create/destroy` 句柄
  （每片一次分配 + 新失败面 + 一层间接）。
- 有可睡眠锁的世界只有 kernel；init / panic / 每个宿主测试都在给「没有锁」
  写样板，注入面的收益接近零。
- 漏填 env 表是**运行期**故障；漏链接钩子 TU 是**链接期**故障，后者更符合
  「不让 kernel 静默用空锁」的目标。

### 7.3 映射与预算

`kmutex::try_lock` 正好对上 router 的「忙则换片」（`sleep_sync.h` 头注释即为此写）。

存储预算 128 B / 64 B 对齐，实测：`std::mutex` 40、`std::shared_mutex` 56、
`kmutex` 56、`krwlock` 64。每个世界在自己的 TU 里 `static_assert` 这条预算 ——
将来 `kmutex` 长大，先红的是 **kernel.elf 的编译**，不是运行期对象截断。

### 7.4 为什么用睡眠锁而不是自旋锁

- god 的临界区语义就是"可睡"（历史原因：`std::set` 的堆分配可能缺页）；
- 换成注入 heap 之后临界区其实不会睡，但**保持语义对位**比省几纳秒重要：
  翻译时不需要重新论证"这里能不能睡"，减少漂移；
- 内核已有 `kmutex` / `krwlock`（含 FIFO 严格交接、读者批唤醒、不惊群），
  自旋锁留给 IRQ / IF=0 路径（`LockDiscipline.md` 的分工）。

### 7.5 契约（必须与实现同 commit 写进 `LockDiscipline.md` §3.5）

1. 分配器入口**只允许线程上下文**（kshell 线程 / 未来 VFS 线程）；
   禁止 IRQ / IPI / #PF 上下文进入。
2. 锁序固定：**`fr` > `extent`**、**`fr` > `slice`**（同 `sleep_sync.h` 头注释与
   `LockDiscipline` §3.5）；禁止反序。
3. 临界区内**不做 I/O**（与 god 一致：快照先 dump 到调用方缓冲，出锁再落盘）。
4. `init.elf` / `panic.elf` 的 no-op 以"同一时刻只有一个执行流进入 ravenfs"为
   **平台承诺**；no-op 实现仍保留 lock/unlock 配平计数（`rfs_lock_violations()`），
   防静默吞 bug；各世界启动时应打印 `rfs_lock_impl_name()` 自证。
5. 对象生命周期长于所有等待者；卸载前不得有等待者。

---

## 8. 落地顺序（供实现会话直接执行）

| 步 | 内容 | 产出 | 预估 |
|---|---|---|---|
| W0 | `rfs_rb_compat.h`：`container_of` + errno→`RC_*` | ~40 行新增 | 0.5 d |
| W1 | `Ktemplats::RBTreeIntrusive` + 宿主单测/百万混沌（**已完成**） | `Ktemplats.h` ~330 行 + 测试 ~520 行 | ✅ |
| W2 | **作废**（元素区删除）；改为 `rfs_nodetree`：`heap_env_t` + 虚钩子 + prepare/trim（已交付宿主核心） | `rfs_alloc_core.h` ~90 行 | ✅ |
| W3 | fr：主 owning（by base，heap 节点）+ 副侵入（by size）；幂等释放 / 不合并 / OOM 原子失败（已交付宿主核心；存储层 load/sync 接线待做） | `fr_space` ~280 行 | ◐ |
| W3.5 | extent 树：`upper_bound_by` + heap 节点 + `locate`/`grow`（已交付宿主核心；iplane 落盘接线待做） | `rfs_extent_tree` ~110 行 | ◐ |
| W4 | 块组 `mgr_slice_t` + router：主 owning + 副侵入、片数组由 heap 申请（**已完成**：宿主核心 + mount 接线，替换窗口位图实现，见 §6.5） | `blk_slice`+`blk_group` ~560 行 | ✅ |
| W5 | D4：`meta_floor_` = **1**（只保块 0 SB 区；拍板 2026-11-18 覆盖初版 root+2——根会搬家，钉地址区间会把 best-fit 打成 STATE 瘫痪），位图权威 + §5.4 **三条**断言（含根 dentry）（**已完成**，随 W4 换芯 + 宿主自测回归） | `rfs_mount.cpp` boot | ✅ |
| W6 | D3：上限 `bitmap_start / 2` + 下标数组 heapsort 查物理重叠 | ~50 行 | 0.5 d |
| W7 | D5（本文件顺带登记）：fr 装载/分配/查含去线性扫描 | 随 W3 | — |
| W8 | 宿主自测 + 并发/真实镜像靶场（**已完成**，§4.5）+ kshell 走查（待接线） | 3 个测试 TU | ◐ |

W2–W4 的纯内存逻辑已按修订 10 交付（§4.4：heap 注入 + 主 owning/副侵入）。
W4 的挂载接线（常驻位图 + `blk_group` + `meta_sync`）已于 2026-11-18 落地
（§6.5）；W3 / W3.5 的存储层 load/sync 仍在旧 `fr_allocator` / `iplane` 里，
尚未换成 `fr_space` / `rfs_extent_tree`。
锁钩子已四端就位（§7），kernel.elf / init.elf / panic.elf 三个镜像都已在构建期
编译对应实现 TU。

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
6. **heap 注入**：① 每次 insert 真分配、每次 erase 立即归还（宿主 heap 计数对账）；
   ② 2 TiB 级合成态下持续分配/释放不撞容量上限；③ 故障注入 heap 第 N 次返回 null，
   当前操作返回 `RC_ERR_STATE` 且树/位图一位不动；④ `shutdown()` 后 heap 活块计数归零。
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
| free 路径也会分配 | owning 树每次 insert 要节点，所以持续 OOM 下 free 本身会 `RC_ERR_STATE`；调用方重试，分配器不自旋等内存 |
| 锁内分配 | 片锁内调用 `heap_env_t`；kpoolmemmgr 的慢路径可能较长。若实测抖动明显，改成"锁外预取 + 锁内安装" |
| 2 TiB 的 fr 最坏态 | 理论 ~510 万条 × Node（≈80 B）≈ 400 MiB 量级；需确认 kernel 堆能长期提供该量级小对象，必要时再评估 slab 化 |
| 位图副本的 4K 对齐 | `slice_base` 要求 4K 对齐；切片起点按 32768 bit 倍数切即可满足（W4 已加断言） |
| 42 处 `new[]` 的清理 | 本轮不动；`rfs_alloc.cpp:511` 的 4096 块魔数是第一批候选（`rfs_iplane.cpp:75` 随 W3.5 自然消失） |
| `Ktemplats::RBTree` 的 `size()` | O(n) 递归遍历（`Ktemplats.h:704`）；extent 树自己维护 `n_ext_` 计数，热路径不许调 `size()` |
| extent 节点内存膨胀 | Node ≈ 56 B/条 vs 扁平 24 B/条（≈2.3×）；一元素一节点，1M 条极端态才会真付 |
| `panic.elf` 侧 ravenfs | panic 场景没有 24 GiB 脏卷，走同一 heap 注入路径但预期小得多；若真不够，返回 `RC_ERR_STATE` 而不是 halt |
| 锁的公平性 | `kmutex` 是 FIFO 严格交接；若将来发现"分配器短临界区被长等待拖慢"，再评估 `try_lock` 换片（router 已按此设计） |
