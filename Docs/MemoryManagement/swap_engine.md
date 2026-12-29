# swap 引擎层（`swap_storage_t` / `swap_bio` / `global_swap_storages`）设计草案

> 草案 — 2026-12-21。**这是 draft，不是契约；未过完整编译 / 未过测试 / 未冷却；设计方一句话即可覆盖。**
>
> 定位：`Docs/MemoryManagement/swap_design_draft.md` 讲「swap 在对象页模型上的机制与状态机」；
> 本文补它之外**引擎实现层**的空白：`src/include/ummu/swap.hpp` 的 `swap_storage_t`、`swap_bio`、
> `swap_interval_t`、`global_swap_storages[64]` 如何拼装、如何做两阶段 I/O、`swapoff` 如何不靠
> `swap_slot_table` 完成全量排干与回滚。
>
> 本文不重新定义 `chunk` 状态机、`reclaim_policy`、`mem_wiring`、页等待队列、锁分法总表；
> 这些仍以 `swap_design_draft.md`、`content_tree_draft.md`、`Docs/LockDiscipline.md` 为准。
> 与 `swap_design_draft.md` 冲突时由设计方拍板并在同一 commit 更新两处。
>
> 状态说明：0.2.3 阶段 3 已落 `src/ummu/swap.cpp`（连同 `ummu/swap_internal.h` 纯逻辑与
> `block/kblk_gendisk_windows.cpp` 区间登记树），已编进 `kernel.elf`（不改回收行为）；
> L0/L1 宿主测试见 `tests/host/swap_core_host_test.cpp` / `swap_engine_host_test.cpp`，
> TCG 冒烟 `BOOT_OK`。（阶段 3 基线时 `swapoff` 仅空 storage 注销；0.2.3 swapoff 切片
> 已扩为全量排干，见下方 2026-12-29 状态更新。）
>
> 状态更新（0.2.3 阶段 4）：已落统一 state 释放分派 `ummu_chunk_release` /
> `ummu_chunk_release_wait`（`src/ummu/chunk_release.cpp`，头文件契约在 `ummu/ummu.h`）；
> SWAPPED 释放经 `swap_engine_release_slot_for_area` → `swap_storage_t::release_swapped_slot`
> 归还槽并更新 `free_slots_`/`in_storage_chunks_`（绝不把槽编码交给 FPA）；在途
> `kOnDma`/`FAULTING` 在锁外 wait/defer（线程态 IF=1 走 `page_wait` 序数法，IF=0 返回
> deferred/-EAGAIN）；BORROWED 仅经 `retire_borrowed` 归还源 borrow_count 后删除 alias。
> 已覆盖 `pure_mem_release`（改为锁外分派、锁内只摘链）、`ummu_proxy_sweep_holes`（busy
> 跳过延迟）、tmpfs release/truncate/punch、private_file release、bdev free、writeback evict。
> 宿主测试见 `tests/host/phase4_release_host_test.cpp` 与 `tmpfs_host_test.cpp` h3F/h3G。
>
> 状态更新（0.2.3 阶段 4 swapon 入口）：VFS 追加 `inode_ops::swapon` 回调 +
> `vfs_swapon(view, path, flags)`（S_IFBLK 经 `i_rdev` 重定向到共享 bdev inode；
> REG 直调；tmpfs/目录 `-EOPNOTSUPP`）。`bdev_ops.cpp` 实现防呆回调：只读校验
> 首 4096B Linux swap 头（`fs/bdev/swap_header.h` 与 `blk swap` 共用），接受
> magic `"SWAPSPACE2"` + version==1 + last_page 合理，显式拒绝 RavenFS v2.0 /
> ext / ntfs / btrfs 等非 swap FS；成功后构造单 interval 链表调用
> `swap_storage_t::swapon`（引擎写/校验 8B 槽 0 头并登记 gendisk 区间 claim /
> global_swap_storages / area_id）。`bdev_unregister` 在放 `g_bdev_table_lock`
> 后检查 `gendisk::window_overlaps(e->whole)`，被 swap claim 覆盖的 entry 返回
> `-EBUSY`；`/dev` 整盘/分区节点注册本身不写 claim（避免重叠夹具自冲突）。
> kshell 新增 `swapon <path>`（WARNING）与 `swapstat`（只读，`active=0` 或逐
> area 输出 total/free/swapped_chunks/swap_in/out_pages；实现
> `swap_global_status_snapshot`）。宿主测试 `phase4_swapon_host_test` 覆盖
> 合法/非法防呆、claim 重叠/重复回滚、bdev_unregister busy；TCG run-ci 冒烟
> `swapon /dev/nvme0n1p3` 成功（total_slots=2097152）而 `/dev/nvme0n1p2`
> （RavenFS）`EINVAL`。不自动回收（阶段 5/7 才接 `mem_wiring`/kswapd），不
> 实现 swapoff 运行期入口（后续切片）。

> 状态更新（0.2.3 阶段 5）：引擎新增宿主同步桥 `swap_engine_swapout_sync` /
> `swap_engine_swapin_sync`（栈上 `swap_bio` 壳、选 active storage、复用
> `*_async/*_wait` 与 deferred commit；不改变 engine 状态机/零分配池契约），供
> `ummu_host_mem_wiring_common` 与 `ummu_host_wait_page_ready` 调用。所有 chunk
> latch 后的 async 失败路径补齐 `content_page_wake_all`（失败也唤醒 page_wait）；
> `swapout_wait` 提交清 `kAccessed`，`swapin_wait` 提交置 `kAccessed=1`（R3.2）。
> 运行期 `swaptest` 命令覆盖单岛 pure 未映射/映射页（真实 AS/PTE/TLB）与碎片化
> 多 interval RAM gendisk 夹具；宿主 `phase5_mem_wiring_host_test` 覆盖各宿主
> mem_wiring/unmap-first/借用源最后回收/等待失败唤醒/零分配。

> 状态更新（0.2.3 阶段 6）：引擎新增 `swapout_async_latched` / `swapin_async_latched`
> 与同步桥 `swap_engine_swapout_latched_sync` / `swap_engine_swapin_latched_sync`：
> 调用方已在 `host.lock` 内完成 `chunk_dma_begin`（单赢家 latch/`dma_gen`）；引擎只复核
> state/latch/gen/槽编码/order 后继续原两阶段流程，**不重复 begin**；wrapper 在参数/查找/
> launch 失败时兜底清 latch + `content_page_wake_all`，`*_wait` 失败路径沿用既有清 latch+
> 唤醒。`swap_storage_t` 状态机、槽/池规模与 deferred commit 不变；运行期 `swaptest`
> 增阶段6 多 AS/共享 tmpfs 并发轮次，宿主 `phase6_concurrency_host_test` 覆盖单 latch
> 成功/失败唤醒。（阶段 6 当刀未含 `swapoff`；0.2.3 swapoff 切片见下方状态更新。）

> 状态更新（0.2.3 阶段 8，2026-12-22）：引擎两阶段/槽池/deferred commit 契约不变；
> 运行期 `swapstress` 在碎片化多 interval 夹具上覆盖混合压力、槽耗尽边界（保持
> RESIDENT/无半换出/归还后恢复）、借用源页最后回收与多核并发换出/换入竞态，
> `swapcheck`/`swap_global_reconcile` 对账全过（TCG/KVM）。kswapd 收缩游标修正
> 属调度层（`49bf0125`），不改引擎接口；验收证据见
> `Docs/vfs/vfs_stability_ledger_draft.md` §5。
>
> 状态更新（0.2.3 swapoff 切片，2026-12-29，draft — 实现落点，待统一构建/测试由
> 测试组与 PM 回填证据）：`swap_storage_t::swapoff()` 由旧的「仅空 storage 注销」
> 扩为 `swap_engine.md §6` 的 Phase 0–6 全量排干（冻结/排干在途 → 存活树扫描 +
> `chunk_dma_begin(swapped)` latch → early reject + order 降序 FPA exact 全量预分配
> → swapoff 私有 batch bio 小批 I/O（不占 `io_pool`）→ 全部成功后 deferred commit
> → 对账后摘表/等 lookup pin 归零/注销 gendisk window/释放资源）；失败整体回滚，
> chunk/槽/`real_address`/vm_stat 零变化。新增跨 TU 桥
> `swap_engine_area_swapping_off(area_id, out)`（两次叶锁不嵌套，未链接时弱符号
> nullptr 视为未冻结）；storage 查找/保活增 `lookup_refs_` 计数（global 锁内 pin/
> put，Phase6 摘表后等归零再删）；`ummu_host_wait_page_ready` 在 SWAPPED&&!kOnDma
> 放 host.lock 查冻结、latched sync `-EBUSY` 回 `page_wait` 重查；tmpfs
> truncate/punch 对非 RESIDENT busy（swapoff latch）在锁外等落地后重试；sync 桥
> 选 storage 跳过冻结项。`vm_stat.pswpin` 与 `swap_in_pages_` 均按 Phase5 成功提交
> 页数 `+= 2^order`；`SwapFree` 随 `free_slot` 递增、Phase6 摘表减剩余（净归零）。
> 本切片**不做 TRIM/discard、不清零 Linux swap 头或槽 0 的 8B 引擎头**（保留
> `mkswap` 内容；同一窗口可再次 swapon）；运行期入口 `vfs_swapoff`/`inode_ops::swapoff`/
> bdev 回调/kshell `swapoff <path>` 同步接入。测试结果不在本文宣称，由测试组/PM 回填。

---

## 1. 引擎层负责什么、不负责什么

| 层 | 对象 | 负责 | 不负责 |
|---|---|---|---|
| 设计/机制层 | `swap_design_draft.md`、`content_tree_draft.md` | chunk 状态/`kOnDma`+`dma_gen`、A/D 收割、`reclaim_policy`、`mem_wiring`、水线/预算、槽编码原则 | 具体 `swap_io_pool`、`kblk::bio` 对象池、`swap_bio` 字段、`swapoff` 预分配阶段 |
| **引擎层（本文）** | `src/include/ummu/swap.hpp`：`swap_storage_t`、`swap_bio`、`swap_interval_t`、`global_swap_storages` | interval 拼装、`BCB_fnd_V5` 槽分配包装、槽/帧预留、两阶段 bio I/O、`swapoff` 批量排干与回滚 | 谁调用 kswapd/何时触发回收、页表 PTE 操作与 TLB shootdown、宿主 `mem_wiring` 策略 |
| VFS/UMMU 宿主层 | `pure_mem_t` / `private_file_t` / `inode_t` / `bdev` | 在 `fault`/回收回调中识别 `SWAPPED`，调用 `swap_storage_t`；eligibility 只跳过 `state==BORROWED` 的别名记录，映射页先 unmap-first，被借用源页最后尝试 | swap 槽分配/I/O 细节 |
| 调度/系统层 | kswapd、kshell/ABI、`boot.cfg` | 低/高水位、压力驱动、`swapon/swapoff` 入口、机器 profile | 引擎内部对象布局 |

引擎层的核心承诺：

1. **全局只剩 `BCB_fnd_V5` 槽分配器状态**，不建 `chunk** swap_slot_table` / `rev_ref` 反向表；
2. **不动 `chunk.real_address` 的 paddr 语义**：`RESIDENT`（含 `on_dma` 写回/换出）永远是 paddr，槽编码只在
   `swapout_wait` 全部 I/O 成功后提交；`SWAPPED`（含 `on_dma` 换入）永远是槽编码；
3. **两阶段阻塞接口**：`async` 只做资源占位/构造/`submit`，`wait` 保证全部 bio 落地；
   任何失败路径都能回滚且不留下在途 bio；
4. **`swapoff` 资源先行 + deferred commit**：按 `in_storage_chunks_` 快照预分配元数据上界并
   枚举/锁存待换入 chunk，再按 order 降序全量 exact 预分配物理帧；小池分批 I/O，全部成功后
   才统一提交状态/还槽；任一失败整体回滚，chunk/槽/`real_address` 零变化。

---

## 2. 数据结构与坐标

### 2.1 `swap_interval_t` → 一个 storage 的连续逻辑槽域

`swap_interval_t`（`swap.hpp`）描述一个 `kblk::block_device` 窗口里的连续 order-0（4K）页段：

| 字段 | 含义/约束 |
|---|---|
| `blk` | 长期借用 `kblk::block_device*`；窗口已绑定、容量有效。生命周期假设：底层 `gendisk` 永恒存在、不失效、不热拔，不做 pin/unpin/refcount/租约（剪枝决定，见 §8.8） |
| `pages_count` | order-0 页数（乘以 4096 字节为段字节数）；必须 `> 0` |
| `in_blk_base_lba` | 段起始 LBA，单位是 `blk` 窗口的 logical block size（512/1024/2048/4096 均允许） |

`swapon` 输入 `Ktemplats::list_doubly<swap_interval_t>`，引擎负责：

1. 拒绝空链表、空 `blk`、`pages_count==0`、区间重叠；
2. 按 `in_blk_base_lba`（或调用方约定顺序，见 §8 实现待办）排序，按序拼成
   `swap_interval_index { interval, logical_page_base }` 数组；
   `logical_page_base` 从 0 单调累加，逻辑槽号 = 该 interval 内页偏移 + `logical_page_base`；
3. `pages_count`（storage 总槽数）= 各 interval `pages_count` 之和；
4. 校验每段字节数可被设备 `logical_block_size` 整除且不越界；溢出/非法返回负 errno。

**逻辑槽号 `slot` 是 order-0 页号（不是字节偏移）**；字节偏移 = `slot << 12`。
**逻辑槽 0（第一个 interval 的起始槽）保留为 8B 固定头**（magic/version 等，不参与分配）：
`usable_lo = 1`、`usable_hi = pages_count`，`pages_count` 仍含该槽，初始化时
`free_slots_ = pages_count - 1`。不按每个 interval 各扣一槽——逻辑槽数组仍是连续数组，
interval 映射公式不变，槽 0 的 LBA 就是第一个 interval 的 `in_blk_base_lba`。
`swapon` 负责写入并校验该 8B 头；不匹配返回 `-EINVAL`，不改变 storage/全局表。

`swap_storage_t::resolve_interval(slot)` 由 `intervals` 二分/线性查得 `(blk, lba)`：
`lba = interval.in_blk_base_lba + (slot - interval.logical_page_base) * (4096 / lbs)`。

多页 chunk（order>0）要求 `2^order` 个连续逻辑槽。**允许跨 interval 边界**时必须拆成多个
`kblk::bio`（每个 bio 覆盖一个 interval 内的连续段），这正是 `swap_bio.bios[] / bio_count`
存在的理由；如果 `swapon`/分配器选择禁止跨段分配，则 `bio_count` 可恒为 1（两者都是实现选择，
必须在 `swap.cpp` 落地时固定并测试）。

### 2.2 槽编码：`chunk.real_address`

`swap.hpp` 统一采用与 `swap_design_draft.md` §4.3 一致的编码（以本区域为准，若设计方改编码必须
同步修改两处）：

```
state == SWAPPED（含换入在途 on_dma）:
  bits[63:56] = area_id       // 0..63（当前 global_swap_storages[64]）
  bits[55:0]  = base_slot     // 4K 槽基址；占 [base_slot, base_slot + 2^order)
state == RESIDENT（含写回/换出在途 on_dma）:
  real_address = paddr（chunk 基址，不是槽号）
```

`swap_encode_slot(area_id, base_slot)` / `swap_decode_area()` / `swap_decode_base_slot()` 是唯一
编解码入口；**其他代码不得手写位移**。当前 `chunk.h` 中 `real_address` 注释仍写「槽位编码待定」，
实现前需在 `chunk.h` 同步注释/静态断言与 `chunk_phys_base` 等分支（见 `vfs_0.2.3_gap_survey_draft.md` G1）。

> 注意：前一版 `swap.hpp` 注释曾写 `[12:63]` 为地址、`[0:5]` 为设备 id；它和 `swap_design_draft.md`
> 的 `[63:56]/[55:0]` 不一致。本文统一到设计草案编码；**若设计方坚持 6-bit 设备 id + 低 12 位留空
> 的布局，必须同步修改 `swap_design_draft.md`、`swap.hpp` 编解码与所有使用点，不能两套并存**。

### 2.3 `global_swap_storages[64]` 与 `area_id`

- `global_swap_storages[SWAP_MAX_STORAGES]` 下标即 `area_id`（0..63）；`global_swap_storages_lock`
  是叶锁，保护数组发布/摘除与 lookup，不与 `host.lock` 嵌套。
- `swapon()` 成功时为本 storage 分配一个空闲 `area_id`（0.2.3 单 area 自然得到 0），写入
  `swap_storage_t::area_id_` 并登记到 `global_swap_storages[area_id]`；失败不留任何登记。
- `swapoff()` 成功且在途工作清空后才清空该槽；**结束前任何 `on_dma` 换入在途/其他 chunk 解码都
  必须还能查到 storage**。禁止在 swapoff 返回前提前摘表。
- 后续多 area 时，`swap_bio` 的 `owner` 指针与 `area_id`/数组查询二选一；引擎层归还需要确认
  `owner` 仍是活对象（`owner->is_active()`/引用/生命周期由调用方保证；0.2.3 单 area 简单成立）。
- 机器实际启用哪个分区/窗口由 `boot.cfg`/机器 profile/kshell 决定，不写死进 `global_swap_storages`
  或引擎代码（机器事实归 `real_mechain_test`，宪法 §7.8）。

### 2.4 `swap_alloc_engine`（`BCB_fnd_V5` 包装）与槽分配

`swap.hpp` 中 `swap_storage_t::swap_alloc_engine` 是对 `BCB_fnd_V5` 的**外部包装**（不要直接用
`BuddyControlBlock`），字段：

- `fnd`：`BCB_fnd_V5` 底座；`bitmap`：引擎自己存 `2^(M+1)` bits 内存地址（释放时归还）；
- `model_order` = `M = ceil_log2(pages_count)`（`pages_count>0` 时至少 0；模型槽域 `2^M`）；
- `usable_lo=1`（逻辑槽 0 保留 8B 固定头）、`usable_hi=pages_count`：头槽不分配/不释放，
  由 wrapper 护栏和位图共同保证；`swapoff` 对账后仅剩槽 0 的保留占用，不能把它计为泄漏。

必须实现/测试的 wrapper 规则（与 `swap_design_draft.md` §4.5 相同）：

- **构造**：`bitmap` 清零 → 只把 `[usable_lo, usable_hi)` 的叶子置 FREE、区间外全部 occupied →
  `fnd.inherit_init(bitmap, M)` → `fnd.fold_up_from_leaves()`；`fold_up_from_leaves` 返回
  `loc_code_t`（非 errno），失败需转成引擎错误并释放资源。**禁止**直接用 `pure_init` 假定全空闲。
- **分配**：`alloc_slot(order)`：锁内 `find_candidate(order)` → 需要则 `split` → `order_occupy_try`
  → 槽号 = `blk << order`；校验落在 `[usable_lo, usable_hi)` 内，否则回滚返回 `-ENOMEM`/内部错误。
  对外只用 4K 槽号；未找到返回 `-ENOMEM`。
- **释放**：`free_slot(order, base_slot)` 四道护栏缺一不可：`order <= model_order`；槽对齐
  `base_slot & ((1<<order)-1) == 0`；区间在 `[usable_lo, usable_hi)`；再 `fnd.order_return(order,
  slot >> order)`，失败原样返回，不吞错。**特别提醒**：掐头/尾部保留位在树里是 occupied，
  `BCB_fnd_V5` 的双释放检查拦不住“误还到保留区”，只有 wrapper 的范围护栏能拦。
- 位图/池的物理内存要 pin 住不参与换出；`swapon` 分配、`swapoff`/析构释放。回收/换出路经不得
  在 wrapper 内做堆分配；槽分配只操作已存在位图。
- `swap_storage_t::lock` 保护 `fnd`/bitmap/槽计数/池指针/`in_storage_chunks_`/统计；**不得持此锁
  调 FPA、kblk、host.lock、AddressSpace 或睡眠**。

### 2.5 `swap_storage_t` 字段口径

| 字段 | 口径 |
|---|---|
| `intervals` / `intervals_count` | `swapon` 输入的排序后区间映射；`swapoff`/析构释放 |
| `pages_count_` | storage 总 order-0 槽数（=`swap_space` 总槽） |
| `free_slots_` | 当前空闲槽数，和 `fnd`/位图一致；供 `meminfo`/对账 |
| `in_storage_chunks_` | **当前处于 SWAPPED 的 chunk 数**（多页 chunk 算 1，不是 slot/页数）；swapout 提交成功 +1，swapin 成功归还槽 / teardown 删除 SWAPPED chunk 时 -1；供 swapoff 预分配 sizing 与统计，但不是 FPA/元数据的唯一依据（见 §6.1） |
| `swap_in_pages_` / `swap_out_pages_` | 累计换入/换出 4K 页数（多页 chunk 按 `1<<order` 折算） |
| `io_pool` | 预分配 IO 槽池：`bio_pool`（平铺的 `bio_pool_size` 个 `kblk::bio` 原始存储，async 时取连续槽做 placement new）、`bio_ptrs_pool`（并行指针表，预渲染 `&bio_pool[i]`）、`slot_bitmap`（占用位图）；**不存 `swap_bio`**（由调用方外部构造并持有）；`bio_pool_size` 由 `swapon(interval, bio_pool_size=256)` 定，非 0；`swapon` 创建，析构销毁 |
| `active_` / `swapoff_in_progress` | 生命周期/冻结状态；未 active 或 swapoff 中按接口契约拒绝/等待 |
| `area_id_` | 0..63；未 active 为 0xFF |

`swap.hpp` 声明了 `swap_storage_t` 构造/析构和私有辅助函数（`build_alloc_engine`、`init_io_pool`、
`acquire_io_slot/release_io_slot`、`resolve_interval` 等）；实现时须遵守宪法 §3.4：**真构造**（`new`/placement
new），不得把 BSS/原始页清零当构造；全局指针数组 `global_swap_storages` 是 BSS 零初始化 POD 指针，
实际 storage 对象由 `swapon` 路径显式构造/析构。

---

## 3. `swap_bio` 与两阶段 I/O 契约

### 3.1 字段与所有权

`swap_bio`（`swap.hpp`）字段分两类：

- **调用方填写（swapoff 内部代填）**：`c`（chunk*）、`host`（`content_host_t*`，用于
  `host.lock`/page_wait/页树上下文）、`dir`（out/in）、`order`、`page_state`（FPA 分配/释放口径：
  pure_mem/private → `user_anonymous`，tmpfs/inode → `user_file`）。
- **storage 维护（调用方只读）**：`owner`、`phase`、`base_slot`、`paddr`、`bio_count`、`submitted`、
  `status`、`bios`。

生命周期规则：

1. `swap_bio` 由调用方**在外部构造并持有**（栈上、静态数组、或 `swapoff` 自己分配的
   `plan[in_storage_chunks_]` 数组均可）；storage **不分配、不回收、不复用 `swap_bio`
   本体**。调用方在调 `*_async` 前手动填写 `c`、`host`、`dir`、`order`、`page_state`，
   在 `*_async` 成功返回到 `*_wait` 完成期间地址必须稳定；调用方不得改写 storage
   维护字段（`owner/phase/base_slot/paddr/bio_count/submitted/dma_gen/status/io_token/bios`）。
2. storage 的 `swap_io_pool` 只管理 **IO 槽**：`bio_pool` 是一块平铺的 `bio_pool_size`
   （默认 256，`swapon` 可选参数）个 `kblk::bio` 原始存储，`bio_ptrs_pool[i]` 预渲染为
   `&bio_pool[i]`，占用位图 `slot_bitmap` 记录使用情况。`kblk::bio` 无默认构造、不可拷贝、
   一次性生命周期（`submit`/`wait` 后析构），因此由 `*_async` 在 `storage.lock` 下分配一段
   连续的 `bio_count` 个空槽后，对占用槽 placement new 构造，`*_wait`（或失败路径）先
   `wait` 再显式析构并归还槽；`bio->bios` 指向 `bio_ptrs_pool[start]` 的连续切片，
   `bio->io_token` 记录起始槽/句柄。池耗尽或无连续段时 `*_async` 返回 `-EBUSY`（瞬时占用，
   排空在途后可重试）；只有请求本身超出池容量（如 `bio_count > bio_pool_size`）才返回
   `-ENOMEM`。不得在回收/fault 路径临时 `new`。
3. `bio_count`：一个 `swap_bio` 可拆成多个 `kblk::bio`（跨 interval 时每段一个）；`submitted` 记录
   已成功 `submit` 的数量。`bios` 是 `kblk::bio**`，不是对象数组；`bios[i]` 由池管理。
4. `status`：首个负 errno；0 表示尚无错/成功。`phase` 状态机：
   `idle -> prepared -> submitted -> waited -> done`，失败为 `failed`。
5. DMA 在途由 chunk 的 `kOnDma` latch 表达，开始/结束用 `host.lock` 下的
   `chunk_dma_begin(c, expected_state, &gen)` / `chunk_dma_end(c, gen)`（`gen` 保存在请求内，
   对应 chunk `dma_gen`），同时成对增减 `pin_count`；不再使用 `SWAP_IN`/`SWAPOUT`/`kWriteback`。

### 3.2 `*_async` 与 `*_wait` 的语义

**两阶段阻塞接口**（不是 fire-and-forget）：

- `swapout_async(bio)` / `swapin_async(bio)`：
  - 在 `host.lock` 内做 chunk 状态检查/latch/预留需要的槽或帧（短临界区）；
  - 在 `storage->lock` 内分配槽/登记计数（短临界区）；
  - **放掉所有自旋锁**后构造 `kblk::bio` 并逐个 `submit`；`kblk::bio::submit` 可能因队列满而阻塞，
    内部会 pump/reap，允许阻塞；
  - 成功后返回 0，所有 bio 都已进入“submit 完成或已投出等待 wait”的可等待状态；
  - 中间失败：**自行等待已提交 bio 全部完成（排干）→ 回收已分配帧/槽 → 清 latch/恢复状态/归还池**，
    返回负 errno；调用方看到错误**不需要也不能再调 wait**。
  - 约束：线程态 IF=1、不得持 `host.lock`/IF=0 自旋锁调 `submit`；不得在 IRQ/panic 调用。
- `swapout_wait(bio)` / `swapin_wait(bio)`：
  - 对所有 `bio_count` 个 bio 调 `wait()`（未 submit 的错误不会进入这里）；收集首个错误到 `status`；
  - 全部成功后按方向提交最终 chunk 状态（见 §4/§5）；
  - 失败按方向回滚（见 §4/§5）；
  - 最后析构/归还池内 bio 与请求资源，`phase=done/failed`；调用方此后可复用 `swap_bio`/缓冲。
  - `wait` 不能重复调用（对 done/failed 第二次调用返回 `-EINVAL`）。

### 3.3 零分配与池容量

- 回收路径（`mem_wiring`/kswapd）调用 swap 时不得分配堆/kemalloc；`swap_storage_t::swapon` 需预分配：
  - **IO 槽池**：由 `swapon(intervals, bio_pool_size)` 的 `bio_pool_size`（默认 256）定总槽数，
    平铺 `kblk::bio` 原始存储 + 并行指针表 + 占用位图；不预分配 `swap_bio`（外部构造）；
  - 若支持跨 interval 拆分，一个请求按 `bio_count`（跨段数）占用连续槽；池 sizing 需覆盖并发
    请求的段数总和（或限制单 chunk 不跨段，见 §8.2）；
  - 池耗尽或无连续槽时返回 `-EBUSY`（瞬时占用；排在途完成归还后重试），**不**在
    `*_async` 内部阻塞等槽，也不做单请求降级分段；`-ENOMEM` 只用于请求本身超出池容量
    （如 `bio_count > bio_pool_size`）；不降级为临时分配。
  - **管线编排（调用方/批量 helper）**：需要多请求在途以打满管线的调用方（kswapd /
    `mem_wiring`）维护在途 `swap_bio` 列表，遇 `-EBUSY` 主动 `swap*_wait` 已提交请求回收
    IO 槽后重试。也可在 `swap_storage_t` 上提供轻量批量 helper（如 `swapout_batch` /
    `swapin_batch`，调用方传栈上/自有的 `swap_bio[]`）：内部循环 `*_async`、遇 `-EBUSY`
    回收已提交请求后继续、最后 wait 剩余；**逐 bio 独立提交/回滚（允许部分成功）**，
    不是新的存储状态机，也不改变 `swap_bio` 外部持有、`io_pool` 不存 `swap_bio` 的约定。
- `swapoff` 的批量 plan/`swap_bio[]` 是低频线程态操作，由 `swapoff` 在自己的调用路径上分配并持有，
  不属于 storage 的 `io_pool`；它**不**用 per-bio 立即提交的批量 helper，继续走 §6 的
  全量预分配 + small io_pool batches + deferred commit；**FPA 帧与 IO 槽等大资源仍要在批量
  I/O 前一次性准备完**（§6）。

---

## 4. `swapout` 流程（RESIDENT → SWAPPED）

x
- 上层已完成 unmap-first + 同步 TLB shootdown（rmap 保活 → 拆 PTE → 等全部 ACK）并复核
  无新映射；**`map_count>0` 的页照样必须回收**，不允许以 map_count 为由跳过（拆完 PTE 后
  复核 `map_count` 应为 0，否则回滚/重试）；
- 已在 `host.lock` 内确认 `on_dma` 未置（`!chunk_is_busy`）与 `pin_count==0`；只跳过
  `state==BORROWED` 的别名记录；被借用源页 `borrow_count>0` 可换出但要排最后尝试且先解除
  alias 映射/引用。

引擎流程：

1. `host.lock`：`chunk_dma_begin(c, resident, &gen)` 置 `on_dma`（+`dma_gen`++/`pin_count`++），
   复核状态/计数；**不得在此改 `real_address`**。
2. `storage->lock`：`alloc_slot(order)` 预留 `2^order` 个连续槽；记录 `base_slot`、`in_storage`
   在途计数（不增加 `in_storage_chunks_`，直到完成提交）；如失败清 latch 返回 `-ENOMEM`。
3. 释放锁；按 chunk 的 `order` 和跨 interval 情况准备 bios（`paddr = chunk.real_address`，
   目标 LBA = `resolve_interval(base_slot + 段偏移)`），`kblk::bio` 用写方向构造。
4. 逐个 `submit`；任一步失败 → 等待已提交 bio 完成 → 释放槽 → `chunk_dma_end(c, gen)`
   清 `on_dma` → 归还池 → 返回负 errno（chunk 仍 RESIDENT、`real_address` 未变）。
5. 返回 0，`bio->base_slot` 保存槽号。调用方随后必须调 `swapout_wait(bio)`。

`swapout_wait(bio)`：
- 等待全部 bio 完成并收集状态（`status` = 首个负 errno）。
- **全部成功**：`host.lock` 内：
  - 再次校验 chunk 仍为 RESIDENT/仍挂在该 host 的树（防并发 teardown/替换）；
  - `chunk.real_address = swap_encode_slot(area_id, base_slot)`；
  - `chunk.state = SWAPPED`；`chunk_dma_end(c, gen)` 清 `on_dma`/还 pin；`storage->lock` 下 `in_storage_chunks_++`、
    `swap_out_pages_ += 1<<order`、`free_slots_ -= 1<<order`（若不在 alloc_slot 已扣则此处只更新统计）；
  - 放掉所有锁后释放原 `2^order` 物理帧（exact，按 chunk 原 paddr/bytes）；
  - `wake_all(page_wait)`；`phase=done`。
- **有失败**：`host.lock`：`chunk_dma_end(c, gen)` 清 `on_dma`，保持 `state=RESIDENT`、`real_address` 原 paddr；
  `storage->lock` 归还槽（`free_slot(order, base_slot)`）、恢复统计；不释放原帧；`wake_all`；
  `phase=failed`；返回首个负 errno。

关键不变量：**在 `swapout_wait` 全部成功之前，绝不能把槽号写入 `real_address`，也不能释放原帧**；
否则“resident= paddr”不变量与读并发被破坏。

---

## 5. `swapin` 流程（SWAPPED → RESIDENT）

正常 passive 换入路径（由 `#PF`/`host->ops->chunk_load_or_found` 触发）：

1. `host.lock`：若 `state==SWAPPED` 且 `!on_dma` → `chunk_dma_begin(c, swapped, &gen)`；
   解码 `base_slot = swap_decode_base_slot(real_address)`，校验 `area_id` 对应本 storage；
   state 保持 `SWAPPED`（在途由 `on_dma` 表示）。若已 `on_dma`/`FAULTING` → 按等待/返回
   `-EBUSY` 约定，不在锁内睡眠；若 `RESIDENT` → 竞争后由调用方重查/快路径（不属于 swap-in 请求）。
2. 放锁；按 `chunk.order`（及调用方给出的 `page_state`）分配 `2^order` 连续物理帧
   （FPA exact，失败回滚 latch 返回 `-ENOMEM`；不得持有 `host.lock`/storage 锁）。
3. 释放锁后构造读 bios：源 dev/LBA 由 `decode area/slot` 查 `global_swap_storages`→`resolve_interval`
   得（多段则多个 bio），目标 `paddr` 为刚分配的帧；`submit`。
4. 任一步失败 → 排干已提交 bio → 释放已分配帧 → `host.lock` `chunk_dma_end(c, gen)` 清
   `on_dma`、保持 `SWAPPED`（槽不变）→ `wake_all` → 归还池 → 返回负 errno。

`swapin_wait(bio)`：
- 等待全部 bio；**全部成功** → `host.lock`：`chunk.real_address = paddr`、
  `state = RESIDENT`、`chunk_dma_end(c, gen)`；放锁 → `storage->lock` 归还槽（`free_slot(order, base_slot)`）、
  `in_storage_chunks_--`、`swap_in_pages_ += 1<<order`、`free_slots_ += 1<<order`；`wake_all(page_wait)`；
  `phase=done`。注意：**换入完成即归还槽**；磁盘副本作废，再换出需新槽。
- **有失败** → 释放 `paddr` 帧；`host.lock` 保持 `state=SWAPPED`（`real_address` 仍是槽编码）
  `chunk_dma_end(c, gen)`；`wake_all`（等待者重查/重试）；槽不归还；`phase=failed`；返回首个负 errno。
  （开发期策略：同 QEMU 设备/硅片上 Linux 正常时优先怀疑内核 bug，fault 侧收到 swap-in
  `-EIO` 选择直接 panic 自爆，不退化零页；引擎仍保持上述回滚/可重试契约。）

`swapoff` 的批量换入复用同一状态机，但：
- 帧不是在第 2 步临时 FPA 分配，而是 swapoff 预先分配好的 per-chunk 帧（`bio->paddr` 已填）；
- **完成提交延迟到全部 plan 的 I/O 全部 `wait` 成功之后**（§6），期间 chunk 保持 `SWAPPED` +
  `on_dma`/swapoff latch，槽不还；任一 I/O 失败则丢弃全部帧、全部清 latch，chunk/槽不变。

---

## 6. `swapoff`：无 `swap_slot_table` 的全量排干

### 6.1 为什么不用 `chunk**` 反向表

`swap_slot_table` 是一种 slot → chunk 反查；它会让 chunk 生命周期与表项维护强耦合（teardown/CoW/
truncate 都要清表），且 8 GiB swap 常驻 16 MiB 指针。本引擎用**按对象遍历枚举**：

> 已换出页的所有者是存活 `content_tree` 中 `state == SWAPPED` 且
> `swap_decode_area(chunk.real_address) == 本 area_id` 的 chunk。

`chunk` 换出后记录保留在 `content_tree.pages`（设计草案硬约束 §12 第 8 条）。`swapoff` 需要时
遍历全局存活链即可；换入热路径不查表，仍沿 `VA → binding → pages.find(off)`。

**枚举需要补的 UMMU API**：当前 `ummu.cpp` 只有分桶链内部结构和 `ummu_tree_registry_count/shards`，
没有对外遍历。需新增（与 kswapd 共用）：

- 逐桶持桶锁（`g_tree_registry[b].lock` 是叶锁）取当前桶 `content_tree*` 快照，**不持全部桶锁**；
- 对每个 `tree` 经 `tree->host` 取宿主引用/保活（遵守 `CONTENT_ANON/PRIVATE` refcount 0 拒绝回升、
  `CONTENT_INODE/BLOCK` 0 为活态的既有口径）；持桶锁时不得调锁外/分配/睡眠；
- 放桶锁后再取 `host.lock` 扫 `tree->pages`（`for_each` 期间只收集，不 erase/I/O），用完放回引用。
- 未发布树不可见，但 `CLOCK`/`swapoff` 只看已发布且可换出的宿主树；纯非页宿主（BAR/GOP）无 tree。

### 6.2 执行阶段（资源先行 + deferred commit）

```text
Phase 0  冻结
  - 置 swapoff_in_progress（storage lock 下）；禁止新的 swapout 向本 area 分配槽。
  - 等待/排干本 area 在途 `on_dma` 请求（无方向 flag：resident 侧是换出/写回，swapped 侧是换入）；
    处理在途换入（可等它完成或由本流程接管）。
  - 任何时刻不得持 global_swap_storages_lock / host.lock 睡眠。

Phase 1  枚举 + 锁存（plan）
  - storage.lock 内取 in_storage_chunks_ 快照作为元数据上界；放锁后一次性
    `new[]` 预分配 swapoff 自己的 plan / held_hosts / 私有 batch bio 原始存储
    （管理员线程态允许这次一次性元数据分配，**不占 `io_pool`、不改变回收热路径
    零分配**；失败返回 -ENOMEM，无任何状态改动；Phase 4/5 循环期间不再分配）。
  - 逐桶扫存活树，host.lock 内收集 SWAPPED 且 area_id==本 area 的 chunk；
  - 收集时置 latch：对 `SWAPPED` 且 `!on_dma` 的 chunk 调 `chunk_dma_begin(c, swapped, &gen)`
    阻止并发 swap-in/teardown/truncate 删除或改写该 chunk；
  - 记录 plan 项：chunk*, host*, order, page_state, base_slot, lba 分段信息；
  - 对每个 tree 用 host 引用保活；扫完放锁；
  - 校验实际收集数 <= 快照（冻结后只减不增；超出说明计数维护异常，清 latch
    释放元数据并返回 -EBUSY/-EIO）。
  - 若并发 fault 已先完成 swap-in/teardown 删除了某 chunk，则以实际仍 `SWAPPED`
    且 `!on_dma` 为准；重复扫直到无新发现/稳定（在 swapoff_in_progress 下不会
    新增换出）。

Phase 2  预检与分配排序（仅启发式预检，不作正确性保证）
  - 按 plan 汇总每项 2^order 页数与 page_state，计算总帧需求；用
    FreePagesAllocator::get_free_bytes()（无锁近似值）做 early reject：明显不够
    时直接清 latch、释放元数据并返回 -ENOMEM，不触碰任何 chunk/槽/帧；
  - 预检通过不代表后续一定成功（总字节够不等于 per-BCB/连续 order 块够，
    且并发分配会变化）；因此后续失败仍按下述整体回滚处理；
  - 将 plan 按 order 降序排序（同 order 可按 page_state 分组），优先满足大块
    连续分配，减少小块切碎大块的概率。

Phase 3  全量预分配物理帧（大资源，资源先行核心）
  - 遍历排序后的 plan，逐 chunk 按其 order 和 page_state 调用
    FreePagesAllocator::alloc(4096<<order, params, page_state, &pa)，其中
    params.exact_alloc=1；params.try_lock_always_try=0，把返回的 -EBUSY 视为
    锁竞争/瞬时繁忙做有限次重试，-ENOMEM 视为真实不足不黑洞重试；
  - 任一最终失败 → 逆序 free 已分配的全部帧（exact 配对）→ 释放元数据 →
    清 latch → 返回 -ENOMEM（真不足）或 -EBUSY（重试耗尽）；chunk 状态/槽/
    real_address 全部未改，可重试；
  - 记录每项 pa 到 plan/bio->paddr。FPA 没有跨调用 reserve 事务，这是
    “全有或全无”的回滚；并发分配者可能让本次 swapoff 失败，但不会留下
    半状态。

Phase 4  分批构造 + submit + wait 全部请求（私有小批 I/O，不占 io_pool）
  - 按 §5 的换入 bios 构造规则填每个 swap_bio（此时已持有预分配 paddr，
    不再 alloc 帧）；**不占 `io_pool`**：用 Phase 1/2 一次性分配的 swapoff
    私有 `kblk::bio` 原始存储 + 指针数组（`batch_cap = max(max_bio_count, 64)`，
    `io_token=nullptr`，复用 `submit_all_/wait_all_/destroy_bios_`），按批
    submit/wait（每批仍需保持全部 chunk latch 与槽不动）；
  - 任一批 submit 失败 → 排干该批已提交 bio，进入失败回滚；
  - 全部批次 wait 完成后收集首个错误；任一批 I/O 失败 → 丢弃全部预分配帧、
    清全部 latch、释放元数据，不提交任何 chunk（chunk 仍 SWAPPED、槽仍占用），
    返回首个错误（-EIO/-EBUSY）；**本切片不发送 discard/TRIM，不改写槽 0/Linux 头**。

Phase 5  延迟提交（deferred commit）
  - 仅在全部 plan 的 I/O 都成功后执行：
      对每个 plan 项在 host.lock 下提交：real_address=paddr、state=RESIDENT、
      chunk_dma_end(c, gen) 清 on_dma；
      放锁后归还槽（free_slot）、in_storage_chunks--/计数更新；wake_all(page_wait)；
    *提交动作是纯内存 + 锁内字段写入，不会失败；I/O 结果只决定是否执行提交。*
  - 提交前任何一步失败都走上述整体回滚：不改变任何 chunk 状态/槽/real_address，
    不留下“部分 RESIDENT、部分 SWAPPED”的混合状态。

Phase 6  对账 + 停用
  - 校验 swap_alloc_engine 槽全部空闲（仅槽 0 保留、free_count/位图与 pages_count
    一致）、in_storage_chunks==0、无在途 swap_bio；不满足则记录错误并返回 -EBUSY/-EIO，
    不摘表（保持 active/可重试并 wake）；
  - 对账通过后在 global_swap_storages_lock 内确认 global_swap_storages[id]==this
    并置空摘表（扣 SwapTotal/剩余 SwapFree），放锁后线程态等待 lookup_refs_==0
    （不得持锁自旋/睡眠）；
  - 逐 interval 注销 gendisk window claim、清 active_/swapoff_in_progress/area_id_、
    释放 plan/held_hosts/私有 batch/io_pool/alloc_engine/intervals/window_regs；
    `swapoff()` 不 delete this，成功返回后由调用方（bdev 回调）在锁外 delete storage；
  - 失败回滚（Phase 0–5）：先清全部 latch → 解冻 → 锁外按 host 去重
    `content_page_wake_all` → 逆序 exact free 预分配帧 → 归还 host 引用/释放元数据；
    chunk/槽/`real_address`/vm_stat 零变化。
```

### 6.3 为什么采用「全量预分配 + 小池分批 I/O + deferred commit」

曾考虑过的替代方案是：先按 `in_storage_chunks_` 预分配 `swap_bio[]`，冻结后遍历树逐块
`swapin` 并立即提交，某块失败就把之前已换入的 chunk 再 `swapout` 回去。该方案被否决，
保留本节的合流法：

- **峰值内存需求不变**：`swapin` 成功后 chunk 为 `RESIDENT`，物理帧一直占用到 `swapoff`
  结束；无论一次性还是逐块分配，峰值都是 `Σ 2^order` 帧，碎片/连续块需求并未减少。
  改善碎片应靠先扫后配、按 order 降序分配和预检，而不是提前提交。
- **补偿回滚不是原子回滚**：`swapin` 提交后回滚需重新 `swapout`，其自身也会 I/O 失败或
  槽分配失败，并留下“部分 RESIDENT、部分 SWAPPED”的混合状态，违背失败后 chunk/槽
  零变化的契约，还会多出一轮写 I/O。
- **提交后回滚与换出前置矛盾**：提交并 `wake_all(page_wait)` 后，并发 fault 可把 chunk
  映射进页表（`map_count>0`）；而回滚的 `swapout` 仍需完整 unmap-first + 同步 TLB
  shootdown（不能跳过映射页），使补偿回滚更复杂/更易出错；若延迟唤醒则又退回
  deferred commit。

合流法的具体口径：

1. **`in_storage_chunks_` 作为元数据上界**：Phase 0 冻结并排干后，计数只减不增；在
   `storage.lock` 内取快照用于一次性 `new[]` 预分配 plan / held_hosts / 私有 batch
   bio 存储（swapoff 是低频线程态操作，允许这一次性堆分配；不占 `io_pool`；扫描后
   校验实际数 `<=` 快照）。`swap_bio[]` 只是请求壳，还必须有 plan 项、私有
   `kblk::bio` 原始存储与 host 引用保活。
2. **`mem_info` / `get_free_bytes()` 只作 early reject**：该值是无锁近似，总字节够不代表
   单 BCB/单 order 有连续块，且未计 `kpoolmemmgr`/slab 开销与并发分配；1 MiB 余量只能
   作为经验值写进实现常量，不作为正确性依据。预检失败直接返回 `-ENOMEM`、不触碰状态。
3. **FPA 全量 exact 分配 + 失败整体回滚**：预算显式包含 `full_swapped` 请求数组、plan
   与 bios 元数据（`kpoolmemmgr` 底层也是 FPA exact，会占物理页）、按 plan 汇总的
   `2^order` 帧以及经验余量；`get_free_bytes()` 只能用于快速拒绝，最终以实际 `alloc`
   成功为准。plan 按 order 降序分配；`try_lock_always_try=0` 只处理锁竞争（返回
   `-EBUSY`，上层有限重试后仍失败则返回 `-EBUSY`），真正的 `-ENOMEM` 立即逆序 free
   已分配帧并整体失败，chunk/槽/`real_address` 不变。
4. **小池分批 I/O**：帧一次性预分配并全程持有，但 `kblk::bio` 不必一次全量在途；按
   `io_pool` 容量分批 submit/wait，任一批失败丢弃全部帧、清 latch、不提交任何 chunk。
5. **deferred commit**：全部批次成功后统一在锁内提交（纯内存、不会失败），再还槽/唤醒。
   碎片导致分配失败时允许上层有限次重试，或先触发 kswapd/kemalloc 回收腾出连续块后
   重试；仍失败则返回 `-ENOMEM`/`-EBUSY`，全过程不留下半状态。

### 6.4 并发与生命周期

- `swapoff_in_progress` 必须同时挡住：新 `swapout`、新 `swapin` 对 target area 的分配、kswapd
  对该 area 的换出；并发 fault 若已持有某 chunk 的 `on_dma` latch，swapoff 应等待它或复用它的
  结果，不能与其各自分配帧覆盖。
- Phase 1 的 latch 必须让 `retire_chunk`/teardown/truncate 看到在途并等待或延迟退休；chunk 在
  swapoff 失败回滚后恢复原状态；成功后变 RESIDENT，由原路径继续。
- 多岛/多进程临时压力：swapoff 期间 `page_wait` 的等待者必须最终被唤醒（成功 -> RESIDENT；
  失败 -> 仍 SWAPPED 可重试），不能永久丢唤醒；完成提交用 `chunk_dma_end(c, gen)` 后唤醒。
- `global_swap_storages` 表项在 Phase 6 之前保持有效；在途 `swap_bio` 通过 `owner` 指针使用
  storage，storage 析构前必须无在途请求（由 Phase 5/6 保证）。
- **冻结查询与等待接线（0.2.3 swapoff 切片实现）**：`swap_engine_area_swapping_off`
  供 `ummu_host_wait_page_ready` 等查询冻结；`ummu_host_wait_page_ready` 在
  `SWAPPED && !kOnDma` 时先放 `host.lock` 查询，冻结则按 `page_seq` 序数法睡
  `page_wait`，未冻结再重取 `host.lock` 复核同一 chunk 并 `chunk_dma_begin(swapped)`；
  latched sync 返回 `-EBUSY` 时继续循环重查（真实 `-EIO/-ENOMEM` 保持上抛，IF=0 返回
  `-EAGAIN` 不睡眠）。所有 swapoff latch/提交/回滚后按 host 去重、锁外
  `content_page_wake_all`（先清 latch、失败再解冻、最后 wake，顺序不可颠倒）。
- **storage 查找/保活（lookup pin）**：`swap_storage_t` 增 `lookup_refs_` 计数；按
  area 取指针的全局表查找/快照/reconcile/sync 桥/release_slot 全部走 pin/put 两段式
  （global 锁内 pin → 放锁后 storage.lock 访问 → put）；Phase 6 摘表后等 pin 归零
  才允许调用方 `delete`。sync 桥选 storage 跳过 `swapoff_in_progress` 项（单 area 全冻结
  返回 `-EBUSY`）。
- **对象侧并发**：tmpfs `truncate`/`punch_hole` 对非 RESIDENT busy（swapoff latch 的
  `SWAPPED+kOnDma`/`FAULTING`）在可睡眠线程态锁外经 `ummu_chunk_release_wait` 等
  落地重试（IF=0 不睡眠；pin/borrow 与 RESIDENT+kOnDma 仍 defer/skip）；
  `ummu_proxy_sweep_holes` 对 busy 接受延迟退休（IF=0 不睡眠；`deferred_busy` 由
  `ummu_chunk_release` 放回原 key，不丢槽/帧）。

---

## 7. 锁、上下文与错误

### 7.1 锁序（已登记 `Docs/LockDiscipline.md` §三/§五 UMMU 0.2.3 行与 swap 锁行）

本文新增/涉及的锁（0.2.3 实现 commit 已同步登记；swapoff 切片无新增锁类型/层级，
补充 lookup pin 两段式、冻结查询桥两叶锁不嵌套、`g_bdev_table_lock` 扩 `swap_storage/
swapoff_busy`、`window_lock` 注销时机、`s_vfs_lock` 下的 `vfs_swapoff`）：

| 锁/原语 | 规则 |
|---|---|
| `global_swap_storages_lock` | 叶锁（spinlock_cpp_t）；只保护全局数组发布/摘除/lookup，不嵌套 `host.lock`/storage lock；不持锁做 I/O/FPA/睡眠 |
| `swap_storage_t::lock` | 叶锁；保护 `intervals` 常量、`fnd`/bitmap、`in_storage_chunks_`/槽/计数、`io_pool` 指针；**不**在锁内调 FPA/kblk/host.lock/AS/睡眠；不跨 submit/wait |
| `host.lock` | 只做 chunk 状态/latch/real_address/计数快照（短临界区）；不放锁跨 I/O/FPA/页等待 |
| page_wait 队列锁 | 复用 `task_wait_queue::lock`（`> task_lock > sched_lock`）；「判状态 + 入队」同临界区；唤醒 `bq_flush_pending` 出锁调用；不与 `host.lock` 嵌套 |
| `swapoff` 线程 | 线程态 IF=1、可睡眠；不持任何 IF=0 自旋锁调 FPA/kblk/`wait`；可让出 CPU（`creat_kthread` 任务） |
| FPA | 在无锁（释放 host/storage 锁后）调用；与 `swapoff`/异常回滚成对 exact free；不持 storage lock |
| 进程/多岛 | `process_registry_lock`/`threads_lock` 是叶锁，不得与 storage/host.lock 形成反向边；teardown 与 swapoff 的 chunk latch 协议需在 `process_teardown`/`retire_chunk` 实现时同步登记 |

禁止的新边：`host.lock → storage.lock`（改为先放 host 锁再取 storage 锁，或反向统一约定并登记）、
`storage.lock → host.lock`、任意自旋锁 → FPA/kblk/AddressSpace。0.2.3 实现前需先补锁序表。

### 7.2 上下文约束

- `swapout_async` / `swapin_async`：线程态 IF=1；可在 kswapd 或可睡眠 fault（`chunk_load_or_found`
  回调）上下文调用；不得在 IRQ/NMI/panic/持 IF=0 自旋锁时调用；`submit` 阻塞可接受。
- `swapout_wait` / `swapin_wait`：线程态可睡眠；需等 `kblk::bio::wait()` 完成；不得在 #PF 原子段或
  IF=0 临界区调用。
- `swapoff`：低频管理员操作，线程态；需能睡眠/等待/让出；Linux 风格入口为 VFS path →
  `inode_ops` 的 `swapon/swapoff` 回调（块设备/special inode 后端按真实磁盘占用构造 interval
  链表并调用引擎）；0.2.3 也可先由 kshell 钩子或内核 API 发起。若做 syscall，入口按
  `SPARROW_NR_*` + `syscall.cpp` 私有 class 表/无 class 位编码接入（见
  `vfs_0.2.3_gap_survey_draft.md` G14/§1）。

### 7.3 负 errno 契约摘要

| 接口 | 成功 | 主要失败 |
|---|---|---|
| `swapon` | 0（登记 + active） | `-EINVAL` 参数/区间非法；`-ENOMEM` 元数据/bitmap/FPA 资源失败；`-EEXIST` area 用尽；`-EIO` BCB 初始化/折叠失败 |
| `swapoff` | 0（全量换入 + 槽全空 + 注销） | `-EINVAL`，`-ENOMEM`（预检/帧分配真不足，无状态改动，可重试或先触发 kswapd 后重试），`-EBUSY`（`-EBUSY` 锁竞争重试耗尽/仍有在途/状态不一致，无状态改动或可重试），`-EIO`（I/O 失败已整体回滚） |
| `swap*_async` | 0（全部 submit；必须随后 wait） | `-EINVAL` 状态/参数非法；`-ENOMEM` 帧分配真实不足/请求超出池容量（如 `bio_count > bio_pool_size`，重试无意义）；`-EBUSY` chunk 在途，或 IO 池瞬时占用/无连续段（排空在途后可重试）；`-EIO` submit 失败（已排干并回滚） |
| `swap*_wait` | 0（最终状态已提交） | `-EINVAL` 请求/phase 非法；`-EIO` I/O 失败（按方向回滚并保留可重试状态） |

均只使用标准 `<cerrno>` 负 errno；不新增 KURD/`OS_*`/`return -1`；错误细节在源点 logger 打上下文。

---

## 8. 设计澄清与实现待落实项（与 `swap_design_draft.md` §14 的分工）

> 2026-12-21 设计方逐项答疑后，原待拍板项已收口（见 `swap_design_draft.md` §14 已定
> 条目）；以下保留引擎层澄清与实现层待办：

本文补的是引擎实现层；以下仍需要设计方在实现前确认的项已清零，剩余为已定口径与实现待办：

1. **chunk 状态/flag 编码（已落第一半）**：`chunk.h` 已统一 `kOnDma`（替代 `kWriteback`）、
   增加 `dma_gen` 与 `chunk_dma_begin/end`/`chunk_is_busy`，四 state 不含 `SWAP_IN`；
   `A/D` 收割 helper 与 `content_tree.page_wait` 仍待下一步实现。
2. **跨 interval 槽分配（已定）**：必须允许跨 interval 类型——对外只呈现连续逻辑槽区间，
   分配引擎分好槽后，内部自动按 `swap_interval_index* intervals` 拆成多个 `kblk::bio`：
   先填 `swap_bio` 字段，再准备 `bios[bio_count]` 指针数组（来自 `io_pool` 连续 IO 槽切片，
   不是临时堆分配），每个 bio 的 placement new 构造与 submit 在 `*_async` 内处理；池 sizing
   需覆盖并发请求的最坏跨段数。
3. **`swapoff` 全量预分配的规模/策略（2026-12-21 合流法定稿；2026-12-29 swapoff 切片已按此实现，待统一构建/测试验证）**：
   原 2026-12-21 的「先不支持」节奏已被 0.2.3 swapoff 切片取代（接口/Phase 0–6 落地，
   测试证据由测试组/PM 回填）；以下合流法即为实现依据。
   口径为“内存容得下才排干，
   失败不改变任何 chunk/槽”，采用「资源先行 + 小池分批 I/O + deferred commit」，不采用
   “逐块 swapin 提交、失败再 swapout 回滚”的乐观补偿方案（峰值同为 `Σ 2^order`、补偿
   I/O 自身可失败、提交后并发 fault 可把 chunk 重新映射进页表，回滚需再做完整
   unmap-first + shootdown）。
   - **元数据上界**：Phase 0 冻结并排干在途后，在 `storage.lock` 内取 `in_storage_chunks_`
     快照（只减不增）预分配 `full_swapped[]`/plan（含 `bios`/`kblk::bio` 池与 host 保活），
     扫描后校验实际收集数 `<=` 快照；
   - **预检**：用 `FreePagesAllocator::get_free_bytes()`/`mem_info` 做 early reject；该值是
     无锁近似、不保证 per-BCB/order 连续块且需计 `kpoolmemmgr`/slab 开销，1 MiB 仅作经验余量，
     不作为正确性依据；
   - **帧分配**：按 plan 汇总各 `order/page_state` 需求，按 order 降序做 FPA exact 全量
     预分配（`try_lock_always_try=0` 仅处理锁竞争 `-EBUSY`，区分真正 `-ENOMEM`）；任一失败
     逆序 free 全部已分配帧、清 latch、释放元数据，chunk/槽/`real_address` 零变化；
   - **I/O**：帧全部预分配后，按小 `io_pool` 分批 submit/wait（无需一次全量在途）；任一批
     失败丢弃全部帧、清 latch、不提交任何 chunk；
   - **提交**：全部成功后统一 deferred commit（锁内纯内存、不可失败），随后还槽/唤醒/对账；
   - **碎片失败**：允许上层有限次重试，或先触发 kswapd/kemalloc 回收腾出连续块后重试；仍失败
     返回 `-ENOMEM`/`-EBUSY`，不留半状态。
4. **IO 槽池容量与耗尽语义（2026-12-21 定稿）**：`swap_io_pool` 以
   `swapon(intervals, bio_pool_size)` 的 `bio_pool_size` 定总槽数（默认 256，非 0），
   `bio_ptrs_pool[i]` 预渲染 `&bio_pool[i]`，位图 `slot_bitmap` 管理占用；一次请求占用连续
   的 `bio_count` 个槽。**错误必须区分**：`-EBUSY` = 瞬时占用/无连续段（已有在途完成归还后
   可满足，调用方排空/重试）；`-ENOMEM` = 请求本身不可满足（如 `bio_count > bio_pool_size`
   或 swapin 帧分配真实不足，重试无意义）。`*_async` 保持 fail-fast，不在内部阻塞等槽、
   不做单请求降级分段；上层（kswapd/`mem_wiring`）维护在途 `swap_bio` 列表，遇 `-EBUSY`
   先 `wait` 已提交请求回收槽再重试；可选提供轻量 `swap*_batch(swap_bio*, n)` helper
   （调用方传栈上/自有数组，内部循环 async + 遇 `-EBUSY` 回收 + 末尾 wait 剩余，逐 bio
   独立提交/回滚、允许部分成功）以打满管线。`swap_bio` 本体由调用方外部构造持有，不来自
   池；`swapoff` 的 plan/`swap_bio[]` 数组由 `swapoff` 自己分配，与普通 `io_pool` 分开，
   且**不**使用 per-bio 立即提交的批量 helper，仍走 §6 的 deferred commit 合流法。
5. **`page_state_t` 判定（已定）**：`swapin_async` 使用的 `page_state_t` 由调用方
   （host 类型）填；设计方口径是在 `content_host_t`/`host.h` 增加字段专门昭示换入时用什么
   `page_state`，不在引擎按 class 猜；`swapoff` 批量由 plan 从 `tree->host` 同字段推导。
   （落地时需确认所有宿主是否只用 `user_anonymous`/`user_file` 两种，与 FPA 账本口径对齐。）
6. **槽编码最终版（已定）**：统一到 `swap_design_draft.md` §4.3 的 `[63:56]/[55:0]`
   （保持不改）：`bits[63:56] area_id`（0..63）、`bits[55:0] base_slot`；不采用
   `[0:5]` 设备 id + `[12:63]` 地址布局；64 storage 上限固定，不做多区优先级扩展。
7. **`swapoff` 与 kswapd/mem_wiring/PageWait 的接线**：本引擎只做存储层；`mem_wiring` 调用
   `swapout_async`/`wait` 的接口按两阶段契约（遇 `-EBUSY` 排空/重试或批量 helper）。
   0.2.3 swapoff 切片已补 `swap_engine_area_swapping_off` 冻结查询桥与
   `ummu_host_wait_page_ready` 的 `-EBUSY` 重查/`page_wait` 等待；`swapoff_in_progress`
   冻结时 sync 桥跳过冻结 storage（单 area 全冻结返回 `-EBUSY`）；运行期入口走
   `vfs_swapoff`/`inode_ops::swapoff`/bdev 回调/kshell `swapoff <path>`（不新增
   `SPARROW_NR_*`）；TRIM/discard 明确不在本切片。
8. **swap 生命周期假设、入口与窗口登记（2026-12-21 设计方定稿方向）**：
   - **设备生命周期剪枝**：假设 `kblk::block_device`/`gendisk` 永恒存在、不会坏、不热拔；不做
     `pin/unpin`/refcount/租约，也不设计 offline/shutdown 协调。`swap_interval_t.blk` 长期借用
     （或 `swapon` 复制值窗口）；I/O 仍按 `-EIO` 走回滚，但不处理“设备消失”场景。将来真需要
     热插拔再另开 WP，不在 0.2.3 假设内。
   - **入口与配置来源**：对齐 Linux `swapon(const char* path, ...)` 的形态，在
     `inode_ops` 增加 `swapon`（以及后续的 `swapoff`）回调（由块设备/special inode 后端实现）。
     VFS 解析 path 到 inode 后调用回调；后端根据真实磁盘/分区占用自己构造
     `Ktemplats::list_doubly<swap_interval_t>` 再调 `swap_storage_t::swapon`，调用方不手拼窗口
     链表。**分区/文件系统防呆归 inode 回调层，不归引擎**：只接受 Linux 兼容的 swap 分区，
     遇到 RavenFS v2.0 / ext / ntfs / btrfs 等已有文件系统必须拒绝 `swapon`；`swap_engine`
     自身只消费已解析好的 interval 链表。选哪块盘/分区由 `boot.cfg`/机器 profile/kshell/用户
     path 决定，机器事实不进 kernel 常量；若是 syscall 入口，nr/class 按宪法 §9 与 G14 落地
     （具体 `SPARROW_NR_*` 在入口落地时定）。
   - **窗口不重叠（gendisk 区间登记树）**：在 `gendisk` 上挂区间登记树（零分配
     `Ktemplats::RBTreeIntrusive`，节点嵌在登记项中；按 gendisk 坐标
     `[start_lba, start_lba+nr_lbas)` 登记），整盘/分区/bdev/RavenFS/swap 窗口统一注册；
     新窗口注册时先查交集，有交集返回 `-EBUSY`/`-EEXIST` 并报错。**只做重叠查询/查重，不合并
     区间**（不同 A/B 文件区间可能交错相邻，合并会破坏归属与语义；侵入式红黑树也不需要合并
     来维持语义）。`swapon` 先把输入各 interval 换算成 gendisk 坐标做全量查重与交集检查，再
     原子登记；任一失败回退已登记项并释放所有已分配资源，保证 `swapon` 失败无残留。区间树
     锁/锁序与排序键等实现细节在落地时同步 `Docs/LockDiscipline.md`。
   - **槽 0 保留头**：引擎内部逻辑槽 0 保留为不可分配保留头槽（`usable_lo=1`），8B 头的具体
     字段属实现细节；分区类型识别/防呆由上述 inode 回调层负责，不依赖引擎 8B 头判别 FS。
9. **swapoff 的并发测试矩阵**：多岛共享 tmpfs、并发 fault/teardown/kswapd、I/O 错误注入、
   FPA 分配中途失败、`capacity=0`/跨段槽/多页 chunk、`swapoff` 中 `swapin_wait` 竞态，需宿主
   假盘测试补齐后再写 TCG/KVM 压力脚本。

---

## 9. 参考

- 设计草案：`Docs/MemoryManagement/swap_design_draft.md`（状态机、槽编码、BCB 包装、无反向表原则、§10.2/§11/§12）
- 页元数据/宿主：`Docs/MemoryManagement/content_tree_draft.md` §3/§5/§8/§9
- 0.2.3 代码缺口：`Docs/vfs/vfs_0.2.3_gap_survey_draft.md`（G1/G2/G4/G5/G6/G7/G8/G11/G13/G14/G16）
- 锁纪律：`Docs/LockDiscipline.md`（待增 swap/等待/kswapd 行）
- 错误语言：`Docs/CONSTITUTION.md` §3.2、`Docs/error_handling_errno_refactor_draft.md`
- 头文件：`src/include/ummu/swap.hpp`
- 相关代码：`src/include/ummu/chunk.h`、`src/include/ummu/content_tree.h`、`src/include/ummu/host.h`、
  `src/ummu/ummu.cpp`（存活链/`retire_chunk`/`ummu_mark_dirty_from_ptes`/`ummu_interval_teardown`）、
  `src/include/memory/BCB_fnd_V5.h`、`src/memory/BCB_fnd_V5.cpp`、
  `src/include/memory/FreePagesAllocator.h`、`src/include/block_device.hpp`、
  `src/include/Scheduler/wait_queue.h`、`src/include/Scheduler/kthread_abi.h`、
  `src/scheduler/process_teardown.cpp`、`src/fs/tmpfs/pages.cpp`、`src/vfs/private_file*.cpp`
- 测试现状/入口：`tests/host/`（`kblk_fake_disk.h`、`bdev_host_test`、`tmpfs_host_test` 等）、
  `scripts/run/run-ci.sh`（`--cmd`）、`scripts/run/tcg-trace.sh`


## 阶段 7 落地补记（2026-12-22，R4/R5）

- `swap_storage_t` 计数器（`free_slots_`/`in_storage_chunks_`/`swap_in_pages_`/
  `swap_out_pages_`）继续作为 storage 内部真值；全局 `vm_stat` 的
  `SwapTotal/SwapFree` 在 swapon/swapoff/槽 alloc/free 同临界区镜像更新，
  `pswpin/pswpout` 在 swapin_wait/swapout_wait 成功提交点累加（多页 chunk 按
  `1<<order` 页折算）。`SwapCached` 恒 0（换入即还槽）。
- 新增只读对账 `swap_storage_t::reconcile` + `swap_global_reconcile`：核对
  BCB `btree_validation`、位图 `free_count` 折算与 `free_slots_`、`in_storage_chunks_
  <= 已用槽`、`inflight_count_`/io_pool 位图，以及 vm_stat 的 SwapTotal/SwapFree
  精确相等（pswpin/pswpout 为累计值 >= active storage 之和）；kshell `swapcheck`。
- `swapon` 运行期 kshell 入口成功后会启动 kswapd（见阶段 7 kswapd 文档/规划）。
  阶段 7 当时尚未实现 `swapoff` 运行期入口与 TRIM；0.2.3 swapoff 切片已补
  `swapoff` 全量排干与 `vfs_swapoff`/kshell 入口，**TRIM/discard 仍不做**（保留
  Linux swap 头与槽 0 8B 引擎头）。
