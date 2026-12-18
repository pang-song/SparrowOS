# VFS 0.2.3（内存压力与回收）— 从 0.2.2.5 现状到切片的代码/机制缺口调研（草案）

> 草案 — 2026-12-18。**这是 draft，不是契约；只是现状调研，不是施工授权。**
> 未过编译 / 未过测试 / 未冷却；设计方一句话即可覆盖。
>
> 基准：`vfs_0_2_draft.md` §5.5 / §10 / §11（0.2.3 切片与验收）、
> `Docs/MemoryManagement/swap_design_draft.md`（swap 机制真值草案）、
> `Docs/MemoryManagement/content_tree_draft.md` §3 / §8 / §9、
> 以及 `HEAD`（`a0410e7f`，含 0.2.2.5 S1–S5 提交 `df800477`/`b79a7511`/
> `50163fa4`/`343d444c`/`8bc7cbe5`）的代码事实。
>
> 关联：
> - `Docs/vfs/vfs_0.2.2.5_bdev_inode_draft.md`（0.2.2.5 契约与 S5 验证记录）
> - `Docs/vfs/vfs_0.2.2_tmpfs_mmap.md`（0.2.2 mmap 已落地事实）
> - `Docs/MemoryManagement/chunk_layout_deself_flags_draft.md`（chunk 新真值）
> - `Docs/LockDiscipline.md`（锁序；0.2.3 任何锁改动必须同 commit 同步）

---

## 0. 一句话

**0.2.2.5 已经把「回写/驱逐的公共状态机 + bdev 宿主 + PTE 脏位扫描」建好，
但 0.2.3 的另一半——「压力源（水位 + kswapd）、可换出的宿主（pure_mem /
private_file / tmpfs 的 evict → swap-out）、swap 后端与槽状态机、以及换入
（SWAPPED/Fault 等待）——目前代码里几乎全部为零。** 现有唯一有
`sync/evict` 的宿主是 bdev（文件背衬），而且它的驱逐前提是调用方先
unmap（`msync(MS_INVALIDATE)` 自己先撤 PTE）；直接拿给 kswapd 用会留下
「映射仍指向已释放帧」的 UAF 缺口。

---

## 1. 0.2.2.5 已经具备的地基（复用项，不重做）

| 能力 | 代码真值 | 0.2.3 能否直接用 |
|---|---|---|
| chunk 元数据字（`order/state/flags` 位域访问器，32B 固定布局） | `src/include/ummu/chunk.h` | 可扩展 state/flags，但 `sizeof(chunk)==32` 有 `static_assert`，**不能靠加字段**；槽编码只能走 `real_address` |
| `content_tree` 全局分桶存活链 | `src/ummu/ummu.cpp`（`g_tree_registry`、`reg_next`/`reg_bucket`） | 链在，但**没有遍历/快照 API**，只有 `ummu_tree_registry_count()` 与注释里的口径 |
| host 生命周期：`host.refcount` 归零 → 锁外 `ops->release` | `host.h` / `ummu.cpp` | 可用；但 release 内部的回收分支都只处理 RESIDENT/BORROWED，未处理 SWAPPED/在途 |
| `content_host_ops::sync/evict` 槽 | `src/include/ummu/host.h` 末尾 | 契约已写清（无 `host.lock`、可睡眠、调用方 pin/kWriteback 协议）；**只有 bdev 实现** |
| 通用回写/驱逐驱动 | `src/vfs/writeback.cpp`（`vfs_host_writeback_range` / `vfs_host_evict_chunk` / `vfs_host_msync_range`） | file 页路径可复用；**anon 换出路径不是这个语义**（见 G3） |
| PTE D 位扫描补脏 + TLB 失效 | `AddressSpace::scan_clear_pte_dirty` + `ummu_mark_dirty_from_ptes` | 可用（线程态 IF=1、不持锁） |
| bdev 宿主完整数据面 + `sync/evict` + 观测计数 | `src/fs/bdev/bdev_host.cpp`、`bdev_registry.cpp`、`bdevstat` | 数据面可用；**evict 缺「映射撤 PTE 前置」**（见 G5） |
| 块层同步读写窗口 | `src/include/block_device.hpp`（`kblk::block_device::read/write/flush`、`gendisk::open_window`、`pbuf_t`） | 可作原盘 swap 后端；一个 4K 页需 `pbuf` 物理直写（chunk 的 `real_address` 已对齐） |
| GPT 分区枚举 + `/dev/nvmexnypz` 静态节点夹具 | `src/block/gpt.*`、`bdev_create_dev_nodes()`（0.2.2.5 S4） | 可给 swap 窗口提供「现成的分区窗口/节点」来源；但**未登记 swap 用途** |
| `BCB_fnd_V5`（buddy 位图分配器） | `src/include/memory/BCB_fnd_V5.h`、`src/memory/BCB_fnd_V5.cpp` | 可作 `swap_space` 内核；**外层包装 `swap_space` / `swap_area` 不存在** |
| 自由帧分配/归还与预算查询 | `FreePagesAllocator`（`alloc/free/get_free_bytes/get_total_budget_bytes`） | 分配/释放可用；**水位与压力触发不存在** |
| 可睡眠同步/内核线程原语 | `Scheduler/kthread_abi.h`（`creat_kthread`/`kthread_sleep_hres`）、`sleep_sync.h`、`wait_queue.h`（`task_wait_queue`）、`bq_system.h` | 可建 kswapd 与页等待；**等待队列尚未挂到 content_tree** |
| 用户态页失效两阶段（本地 INVLPG + 定向 IPI shootdown 等 ACK） | `AddressSpace::invalidate_low_half_range`、`scan_clear_pte_dirty` | 换出 unmap-first 必须复用；要求 kswapd 线程态 IF=1、不持 IF=0 自旋锁 |
| 宿主测试假盘 | `tests/host/kblk_fake_disk.h`（错误/延迟注入） | 可做 swap/回收宿主单测；**尚无 swap/压力测试** |

---

## 2. 缺口总览

> 标 **阻塞** 的项不做就没法进 0.2.3 验收；标 **决策** 的是机制形状未冻结前不能写代码。

| # | 缺口 | 层 / 位置 | 性质 | 影响 |
|---|---|---|---|---|
| **G1** | chunk 状态机缺 `SWAP_IN` / `SWAPOUT` 位，槽编码未定义 | `ummu/chunk.h`、`swap_design_draft.md` §4.3/§5 | 阻塞 | SWAPPED 与在途 I/O 不可表达；`real_address` 槽编码无编解码 helper |
| **G2** | `content_tree` 无页等待队列 | `ummu/content_tree.h` | 阻塞 | FAULTING / SWAP_IN / SWAPOUT 等待者只能睡 host.lock（禁止）或直接报错 |
| **G3** | host ops 的 `evict/sync` 只有 bdev 实现；anon 三类宿主全缺 | `ummu/ummu.cpp`、`vfs/inode_host.cpp`、`vfs/private_file.cpp` | 阻塞 | kswapd 挑到 anon/tmpfs/private 页时无 `evict` 可调；tmpfs 还卡在「`g_inode_host_ops` 全后端共用」 |
| **G4** | 换入（被动 fault）路径未实现：SWAPPED/FAULTING 一律当错误 | `ummu.cpp::pure_mem_chunk_load_or_found`、`tmpfs/pages.cpp::find_pin_locked`、`inode_host.cpp`、`private_file.cpp` | 阻塞 | 换出后再次访问直接 `PAGE_NOT_BACKED`/`-EIO`，无法换回 |
| **G5** | 驱逐缺「映射先撤 PTE/TLB」前置；`vfs_host_evict_chunk` 只看 pin/writeback 不看 map_count | `vfs/writeback.cpp`、`fs/bdev/bdev_host.cpp::bdev_host_evict` | 阻塞（安全） | kswapd 直接驱逐已映射 bdev 页会留下悬空 PTE → UAF；0.2.2.5 是靠 `msync(MS_INVALIDATE)` 自己先 unmap 才安全 |
| **G6** | swap 子系统整体不存在：`swap_area` / `swap_space` / 槽分配 / I/O / 统计 / teardown 归还槽 | 全仓无 `swap*.{h,cpp}` | 阻塞 | 0.2.3 主战场无地基 |
| **G7** | `retire_chunk` / 各宿主 release / truncate / punch / sweep 只按 RESIDENT/BORROWED 分支 | `ummu.cpp`、`tmpfs/pages.cpp`、`private_file.cpp`、`bdev_host.cpp` | 阻塞 | SWAPPED 记录释放会把槽编码误当 paddr 或静默泄漏槽；多处分身易漂移 |
| **G8** | kswapd 不存在：存活链无遍历 API、无候选链/游标、无线程、无预算/让出 | `ummu.cpp` 注册表、无 kthread | 阻塞 | 「只在压力下回收」的触发面全空 |
| **G9** | 水位与压力触发不存在（只有内核堆 `kemalloc` 的 low watermark，另一子系统） | `memory/kemalloc/sweeper.*`、FPA 无水位 | 阻塞 | 不知道「何时该回收 / 何时停」；FPA 分配失败只返回错误，无回收回退 |
| **G10** | 计数器/口径缺失：`meminfo` 无 swap/Cached/Dirty/Writeback，bdev 计数只管 bdev；无 pswpin/pswpout | `memory/mem_kshell_commands.cpp`、`fs/bdev/bdev_registry.cpp` | 阻塞（验收） | §10.9 第 6 条无法核对；且不能与 `/proc` 同源（0.2.7 再收口但数据源现在就要有） |
| **G11** | 锁纪律未登记 swap/等待/kswapd 路径 | `Docs/LockDiscipline.md` | 阻塞（流程） | 新锁（`swap_area.lock`、页等待队列锁）与两段式必须先成文再落代码 |
| **G12** | 后端策略归属：tmpfs（RAM 背衬）与未来 RavenFS（文件背衬）同 class `CONTENT_INODE`、同静态 ops 表 | `vfs/object.cpp:86`、`inode_host.cpp:464` | 决策 | 要按 host ops 区分「换出」vs「写回/丢弃」；需按 sb/后端给 inode 绑定不同 ops |
| **G13** | 映射/借用保护缺口：换出源页前必须跳过 `borrow_count>0` / `map_count>0`？rmap 两段式如何收集/保活 AS | 设计 + `ummu.cpp` | 阻塞 | 与 `MAP_PRIVATE` 只读借用、文件 truncate/punch、munmap 并发需定死 |
| **G14** | swap 窗口来源与 ABI 未拍板：无 `swapon/swapoff` syscall；boot.cfg / 机器配置无 swap 窗口键；分区与 bdev 页缓存 alias 检查不存在 | `abi/usercall_abi.h`、`boot/boot_cfg*`、`configs/vm_machine.cfg.default` | 决策 | 0.2.3 验收需要指定「哪块盘/哪个窗口做 swap」并保证不与 bdev/RavenFS 地址重叠（R16） |
| **G15** | 测试与观测入口缺失：无 swap/压力宿主测试、无 SCRIPT/`.tmt` 压力场景、无 swap kshell 命令 | `tests/host/`、`scripts/kshell/`、`tests/` | 阻塞（判绿） | §10.9 八项验收无载体 |

---

## 3. 分层展开

### 3.1 G1 — chunk 状态/标志与槽编码

现状（`src/include/ummu/chunk.h`）：

```cpp
enum class chunk_state : uint8_t {
    resident = 0, swapped = 1, faulting = 2, borrowed = 3
};
chunk_flags: kDirty, kWriteback, kUptodate, kAccessed, kDetached（bit 5..11 保留）
```

- 缺 `SWAP_IN` state（`swap_design_draft.md` §4.1 的 state 3；当前 state 3 已被
  `BORROWED` 占用——**这是与 swap 草案命名冲突，必须先由设计方重排/定值**，
  注意 `raw_meta` state 6 bits 足够，但 `BORROWED` 已落代码与测试）。
- 缺 `SWAPOUT` flag（换出写在途时页仍 RESIDENT、可读）。`kAccessed` 只是
  观测位，**没有 CLOCK 消费者**；swap 草案的 `REFERENCED` 是复用 `kAccessed`
  还是新增 flag，需拍板（保留位 5..11 够用）。
- `real_address` 在 `SWAPPED/SWAP_IN` 时承载 `area_id[63:56] | base_slot[55:0]`，
  但**没有任何编码/解码 helper**；`chunk_phys_base` 目前对非 resident 返回
  `real_address`（除 borrowed 外），任何误用都会把槽号当物理地址。
- `chunk` 32B 有 `static_assert`；`borrow_count` 已占位，不能依赖扩字段解决
  等待/候选链——候选链节点需要另设计（或 per-tree 游标扫 `pages`）。

### 3.2 G2 — 页等待队列

`content_tree` 当前只有 `nr_chunks`（注释：H1-a 暂不维护）/`klass`/`host`/
`reg_next`/`reg_bucket`/`pages`，**没有 wait queue**。

需要补：
- per-tree 等待队列（草案建议 `task_wait_queue` 或等价侵入式队列 + 自旋锁），
  等待语义：锁内检查 `state/flags` → 满足则继续，否则入队并 `block_if_equal`
  等谓词；完成者改状态后 `wake_all`，醒来重查。
- 关键约束：**不能睡在 `host.lock` 里**；队列锁与 `host.lock` 的嵌套顺序、
  「入队与判谓词同临界区」（防丢唤醒，`task_wait_queue` 头注已有口径）必须
  写进 `LockDiscipline.md`。
- 等待者覆盖：`SWAPOUT` 在途、`SWAP_IN` 在途、`FAULTING`（含首次抓取，当前
  纯匿名慢路径并不设 `FAULTING` 状态，靠一次性持锁插入；换入/换出并发后必须
  真正使用 latch 状态）。
- `content_tree` 的 `nr_chunks` 目前不维护；若 kswapd/统计要用（meminfo
  Cached/SwapCached），要么维护计数，要么明确口径。

### 3.3 G3 — host ops 的 anon 侧与 tmpfs 策略归属

现状的 `content_host_ops` 表：

| 宿主 | ops 表 | `sync` | `evict` | 地址 |
|---|---|---|---|---|
| `pure_mem_t`（CONTENT_ANON） | `g_pure_mem_ops` | 无 | 无 | `src/ummu/ummu.cpp` 末尾 |
| `private_file_t`（CONTENT_PRIVATE_FILE） | `g_private_file_host_ops` | 无 | 无 | `src/vfs/private_file.cpp:978` |
| tmpfs/普通 inode（CONTENT_INODE） | **全局唯一** `g_inode_host_ops` | 无 | 无 | `src/vfs/inode_host.cpp:464` |
| bdev（CONTENT_BLOCK） | `g_bdev_host_ops` | `bdev_host_sync` | `bdev_host_evict` | `src/fs/bdev/bdev_host.cpp:418`（`bdev_registry.cpp:384` 覆盖 inode 的 ops） |

- `vfs_inode_alloc` / `object.cpp:86` 统一给 inode 赋 `vfs_inode_host_ops()`；
  tmpfs 没有任何「覆盖成 anon 策略」的入口。0.2.3 需要 tmpfs 的 chunk 走
  「evict → swap-out」，而 0.2.4/0.2.5 RavenFS 的 inode chunk 走「clean 丢 /
  dirty sync」。二者同 class，**必须按 sb/后端绑定不同 `content_host_ops`**
  （例如分配时由 `s_op` 或 inode 初始化回调提供 ops），而不是往
  `g_inode_host_ops` 里塞 class/后端分支。
- `evict` 的契约歧义：现有 `vfs_host_evict_chunk` 是**文件页丢弃**语义
  （摘树 + `FreePagesAllocator::free` + `delete`）；swap 草案里的
  `host->ops->evict(h, off, c)` 对 anon 是**换出**语义（留 chunk 记录、
  改 state/real_address、还帧、PTE 变 not-present）。两者不能共用一个
  helper，否则会把 SWAPPED 记录删掉。建议明确：
  - `ops->evict` 是「按宿主政策回收这一 chunk」的入口（anon→swap-out；
    file→干净丢/脏 sync 后丢；bdev 复用现有）；
  - `vfs_host_evict_chunk` 继续定位为「文件页 drop 驱动」，供 bdev/msync
    与未来 RavenFS 用，并在入口加 `map_count == 0`/映射另行处理的前置检查；
  - anon 的 swap-out 驱动单独放 swap/ummu 层，不混进 `writeback.cpp`。
- `pure_mem_t` / `private_file_t` / tmpfs 的 evict 需遵守：
  - 跳过 `pin_count > 0`、`borrow_count > 0`（tmpfs 源页被 BORROWED alias 引用时
    不可换出）、`map_count > 0` 映射未撤前的状态；换出本身必须先 unmap-first；
  - tmpfs 页是单页 `order=0`（`tmpfs/pages.cpp` 注释），但 `pure_mem_t` 默认
    `order=3`（32K 多页 chunk）——**多页 chunk 换出必须占 `2^order` 个连续槽**，
    要不到就降级（`swap_design` 待拍板项 #2）；`private_file` 私有页也是单页。

### 3.4 G4 — 换入与 fault 路径

三处现状都把非 RESIDENT 当错误：

1. `pure_mem_chunk_load_or_found`（`src/ummu/ummu.cpp:418` 起）：
   命中 `resident` 才 pin；`FAULTING/SWAPPED` 置
   `ummu_fetch_page_error(PAGE_NOT_BACKED)` 返回 `nullptr`，注释写「等待者阻塞与
   换入均未落地（H-6）」。
2. tmpfs `find_pin_locked`（`src/fs/tmpfs/pages.cpp:111` 起）：命中非 resident
   返回 `-EIO_V`，带 `TODO(H-6: swap-in)`；`tmpfs_chunk_get` / `tmpfs_pages_write`
   等调用点同样会冒泡错误。
3. `inode_host.cpp::vfs_inode_host_page_load_or_found` / `inode_host_chunk_lookup_resident`
   与 `private_file.cpp` 的加载/借用：只接受 `resident`，其余走
   `nonresident → PAGE_NOT_BACKED`。

0.2.3 需要补的完整换入路径（按 `swap_design_draft.md` §7）：

- 命中 `SWAPPED`：锁内置 `SWAP_IN` latch 并解槽 → 放锁 →
  分配 `2^order` 帧（可睡眠/可失败）→ 从 `swap_area` 窗口读块 I/O →
  回锁 `real_address = paddr`、state=`RESIDENT`、归还槽（`BCB order_return`）→
  wake_all；pin++ 交给调用方；I/O 失败按拍板语义返回错误（不得把槽释放）。
- 命中 `SWAP_IN`/`FAULTING`/`SWAPOUT`：睡 `content_tree.page_wait`，醒来重查
  （不能把 host.lock 带进睡眠）。
- 命中 `RESIDENT`：原快路径。
- 需要小心 `inode_host` 的通用慢路径已有「新帧 + readpage + 插树」；它只在
  `pages.find(off)==nullptr` 时走。命中 SWAPPED 时不能再分配新帧覆盖记录；
  应先在锁内识别 SWAPPED/SWAP_IN 分支。
- `tmpfs` 逻辑容量 `nr_pages` 口径已是「驻留 + 已换出」（`tmpfs/pages.cpp` 头注），
  swap-out/in 不改 `nr_pages`；`release_chunk` 目前只对 resident free，
  SWAPPED 的槽归还是 `TODO(H-6: swap-release)`，**同时是 G7 的一部分**。
- `private_file_t` 只读借用：源 inode 的页处于 SWAPPED 时不能建立 BORROWED
  alias（`private_file.cpp` 要求源 chunk 为 resident）；应回退到
  `vfs_inode_read_kernel` 播种私有页（该路径不读源页缓存，见 C9），
  还是先促源 inode 换入，需拍板；至少换出逻辑必须跳过 `borrow_count>0` 的源页。

### 3.5 G5 — 驱逐的 unmap 前置与 bdev 页安全（安全阻塞项）

- `vfs_host_evict_chunk`（`src/vfs/writeback.cpp:181` 起）流程：
  `mark_dirty_from_ptes(off, off+cbytes)` → 锁内检查
  `borrowed/resident/real_address/kWriteback/pin_count` → 脏则 sync → 复核后
  `pages.erase(off)` → 锁外 `FreePagesAllocator::free` + `delete`。
  **它不检查 `map_count`，也不撤 PTE / 不失效 TLB。**
- 0.2.2.5 的安全前提：唯一调用者是 `msync(MS_INVALIDATE)`，它先执行
  `ummu_host_unmap_range(host, off_lo, off_hi)` 撤掉该范围 PTE 并等 TLB
  shootdown，之后才逐个 `vfs_host_evict_chunk` 丢弃干净页。kswapd 不会有这个前置。
- 0.2.3 需要定义 kswapd 回收一个「已映射页」的统一顺序（可以复用
  `ummu_host_unmap_range` 的两段式，但它按 host 区间工作、需要 caller
  保证 host 存活且要处理并发 munmap；swap 草案 §11 第 8 条要求 interval/AS
  保活）：
  1. `host.lock` 内确认候选、置 busy latch（如 `SWAPOUT`/`kWriteback` 或
     临时 pin）；
  2. 锁外按 rmap 快照（`host.rmap` 的 binding 几何；注意 `ummu_host_unmap_range`
     头注说明 0.2.2 单线程模型下不处理并发 munmap 删除 binding 的极端竞争，
     kswapd 是异步线程，**必须先补保活/收集协议**）；
  3. 逐 AS 清 PTE → 同步 TLB shootdown 等 ACK（线程态 IF=1）；
  4. 之后才允许 I/O / 改 state / 释放帧。
- `bdev_host_evict` 里 `bdev_stats_note_evict_attempt` 已有计数；修复 unmap
  前置后 `evict_attempts/evict_failures` 语义要同步（busy 拒绝 vs 成功丢弃）。
- 干净 bdev 页丢弃后再次 fault 需要 `readpage_paddr` 重读（已有）；脏页
  kswapd 路径需「先 sync 成功再丢、失败保留 `kDirty` 不丢帧」（`vfs_host_evict_chunk`
  已实现该状态机，可保留其顺序，但补 unmap 前置与 map_count 检查）。

### 3.6 G6 — swap 子系统（全缺）

全仓 grep 不到 `swap_area` / `swap_space` / `swapon` / `swap_slot` 等的实现
（仅注释、文档、机器配置注释）。需要新建（建议独立模块/文件，归
MemoryManagement 或 VFS 下新目录，由设计方定落点）：

1. **`swap_space`（`BCB_fnd_V5` 外部包装）**：按 `swap_design_draft.md` §4.4–4.5：
   - 字段：`BCB_fnd_V5 fnd`、`bitmap`（2^(M+1) bits，swapon 时分配并 pin）、
     `M=ceil_log2(head_reserved+nr_slots)`、`usable_lo/hi`、`lock`、计数器；
   - 构造「掐头去尾」：区间外叶子清 0（occupied）→ `inherit_init` →
     `fold_up_from_leaves`；
   - `alloc(order)` / `free(order, slot)` 四道护栏（阶/对齐/范围/v5 内部防线）；
   - **单位换算**：wrapper 对外 4K 槽号，进 `fnd` 前 `slot >> order`；
   - 注意 `BCB_fnd_V5::ORDER_COUNT=65` 与 `swap_space` 位图随 `M` 增长；
     落地前用无 cache 的 `swap_space` 压测一遍（待拍板项 #11）。
2. **`swap_area`**：`area_id`/`slot_shift=12`/`kblk::block_device* dev`/
   `lba_size`/`swap_space` + lock + 统计（`total_slots/free_slots/swap_in_pages/
   swap_out_pages`）；0.2.3 单 area、`area_id=0`；`swapoff` 不做。
3. **槽编码 helper**：`encode(area_id, base_slot)` / `decode(chunk.real_address)`；
   强制不变量 `SWAPPED/SWAP_IN ⇒ real_address 为槽编码`、
   `RESIDENT/SWAPOUT ⇒ real_address 为 paddr`。
4. **I/O 封装**：
   - 换出：`chunk.real_address`（paddr）→ `kblk::pbuf_t{paddr, 4096<<order}` →
     `dev->write(lba = base_slot * 4096 / lbs, count = (4096<<order)/lbs, pbuf)`；
     多页 chunk 一次连续 I/O；4K 槽粒度、LBS 512/4096 都要换算正确。
   - 换入：帧分配后用同一窗口 `dev->read(...)`。
   - 回收路径**零分配**：槽来自位图；写回数据缓冲直接用页帧 paddr（不另分配
     bounce）；`kblk::bio` 在未分片时 piece 内联（`block_device.hpp` 头注），
     需确认 `4K/32K ≤ limits.max_hw_bytes` 不触发堆分配，若可能分片则预分配
     并 pin 一批 bio/pbuf（`swap_design` §11 第 4 条）。
5. **teardown 归还槽**：所有会删除 chunk 的地方（见 G7）遇到
   `SWAPPED` 调 `swap_area` 归还槽；`SWAP_IN` 在途先等落地；`SWAPOUT` 在途
   先等完成。`pure_mem_t::release` / `tmpfs` release / `private_file` release /
   `ummu_proxy_sweep_holes` / `bdev_inode_free_pages`（bdev 不换出但防御）/
   truncate/punch 都要一致。建议在 `ummu.cpp` 提供统一的
   `retire_chunk` 状态分派 helper，并把各宿主的重复回收分支收敛过去。
6. **窗口与 alias 防呆**：`swap_area.dev` 的 LBA 范围必须与 bdev 页缓存 /
   未来 RavenFS 区域不重叠（R16）；当前 `bdev_register` 没有任何
   「窗口占用登记」，需要最小占用检查或由配置静态保证并测试（G14）。
7. **接线入口（拍板项）**：0.2 不要求 `swapoff`；是否新增 `swapon` syscall
   还是仅内核 API + kshell 命令？`vfs_0_2_draft.md` §14/§10 未冻结；
   0.2.3 验收可用 kshell 驱动，但需要明确可复现的「启用 swap」入口。

### 3.7 G7 — `retire_chunk` 与各宿主释放路径的状态分派

当前实现：

- `src/ummu/ummu.cpp::retire_chunk`：只对 `resident && real_address!=0`
  做 `FPA::free`，其余仅 `delete c`——若传 SWAPPED/SWAP_IN 进来会**泄漏槽**；
  `pure_mem_release` 对 `pages.for_each` 全部调 `retire_chunk(free=true)`。
- `src/fs/tmpfs/pages.cpp::release_chunk`：`resident` 才 `tmpfs_frame_free`，
  default 注释 `TODO(H-6: swap-release)`；`release_all_ge` / truncate /
  punch 都走它。
- `src/vfs/private_file.cpp` 的 release 与延迟退休分支只处理
  `resident`/`borrowed`。
- `src/ummu/ummu.cpp::ummu_proxy_sweep_holes`（约 2320–2410 行）只处理
  resident 释放。
- `bdev_inode_free_pages`：只释放 resident 帧。

另外 `pin_count` 在途、`kWriteback` 在途、`SWAPOUT` 在途时的释放策略需与
`swap_design_draft.md` §10.1 对齐（等在途落地再回收，或从树摘除后延迟退休）。

### 3.8 G8 — kswapd 与候选选择

缺：

- **注册表遍历 API**：`src/ummu/ummu.cpp` 只有 `ummu_tree_registry_count()`；
  注释要求「逐桶持锁取快照，不要拿全部桶锁」。需要提供分页/游标快照
  （按桶 + 桶内游标，返回 `content_tree*` 时如何保活 tree？需要 `ummu_host_get`
  取 host 引用，防止 kswapd 遍历期间 host 被 release；注意 `CONTENT_INODE`
  的 `host.refcount` 0 是活态，`ummu_host_get` 语义要用对）。
- **每树候选链 / 游标**：`content_tree_draft.md` §9 要求「每树游标 + 全局预算」；
  `content_tree` 没有候选链字段（且 chunk 布局固定，不能随便加链节点）。
  可选项：
  (a) 用 `pages.for_each` 按 `kAccessed` 做 CLOCK 近似（需清 referenced）；
  (b) 在 `content_tree` 增字段/侧表（需评审内存与生命周期）；
  (c) 每树游标（host 偏移）+ 每轮固定扫描页数。
  需设计方拍板（与 `content_tree_draft` §14.2 待拍板 #2 一致）。
- **kswapd 线程**：无。需要 `creat_kthread` 派生（入口放哪、名、优先级在
  `kthread_ymir` 的 NORMAL 路径 spawn；注意 `kthread_ymir` 已 spawn 各种
  业务/kshell，kswapd 不应阻塞启动）；单 kswapd（E1），多核压力 0.4 再说。
- **收缩循环语义**：遍历活树 → 每树挑 victim → 调宿主 `evict`
  （anon→swap-out；bdev/未来 RavenFS→drop/sync）→ 每轮预算上限、超预算让出；
  跳过 `SWAPPED/SWAP_IN/FAULTING/SWAPOUT/pin_count>0/kWriteback/borrowed`。
  注意当前 `vfs_host_evict_chunk` 会自己再调 `mark_dirty_from_ptes`（可能触发
  TLB shootdown），kswapd 调用时上下文必须 IF=1 线程态。
- **锁序与并发**：kswapd 在核 A、用户线程在核 B，换出竞态按
  `swap_design_draft.md` §6 必须 unmap-first + 同步 ACK shootdown；
  `pin_count` 不挡已有 TLB 的直接访问，不能省。

### 3.9 G9 — 水位、压力触发与 FPA 协作

- `FreePagesAllocator` 有 `get_free_bytes()`（头注：无锁扫描，只在静默时有
  意义，多核运行是近似值）与 `get_total_budget_bytes()`；**没有**低/高水位
  配置与唤醒回调。
- `src/memory/kemalloc/sweeper.*` 有 `g_low_watermark` / `set_low_watermark_bytes`
  等，但那是 **kemalloc 内核堆**的 sweeper，与页缓存/物理帧水位是两回事，
  不要复用其语义；可借鉴其「阈值登记」形态。
- 0.2.3 需要：
  - 水位口径与 `/proc/meminfo`、kshell `meminfo` 同源（§10.8）：
    `MemTotal`（FPA budget 或物理内存口径）、`MemFree`（FPA free，注意
    近似值/需要可回收计数）、`Cached`（tmpfs + 页缓存 + ？需口径拍板）、
    `SwapTotal/SwapFree`、`Dirty/Writeback`；
  - 低水位唤醒 kswapd、高水位停止；预算与让出；
  - 压力触发点：FPA 分配失败/低水位时是否同步尝试回收再重试？0.2.3 草案
    §5.5/§10.8 只说 kswapd 低水位触发；需确认「分配路径是否等待/重试」
    以及 `page_miss_alloc` 返回 `-ENOMEM` 的上层语义（OOM 不在本刀，
    止于 swap 容量内）。
  - kswapd 线程睡眠/唤醒原语：`task_wait_queue` + `block_if_equal` 或
    `kthread_sleep_hres` 轮询（建议事件驱动等待队列，避免忙等；要确认
    调度器提供的定时/唤醒限制，见 `kthread_ymir.h` 注释「无超时兜底线程」）。

### 3.10 G10 — 计数器与观测

- `meminfo`（`src/memory/mem_kshell_commands.cpp:710`）目前只采 FPA / heap /
  MMU（kernel 虚拟空间），**没有**：
  `SwapTotal/SwapFree/SwapCached`、`Cached`、`Dirty`、`Writeback`、
  `pgfault/pgswapin/pgswapout/kswapd_steal` 等 VM 事件计数；
  注释还明确 FPA free 是无锁扫描近似值（多核运行）。
- `bdevstat`（`src/fs/bdev/bdev_kshell_commands.cpp`）已有
  `system_page_cache dirty_chunks`（通过 `bdev_get_stats` 扫 bdev host）、
  `writeback_attempts/pages/bytes/failures`、`msync/fsync/release/evict`
  计数；但：
  - 只管 `CONTENT_BLOCK`，不覆盖 tmpfs/anon/private 页；
  - 没有单个全局「页缓存/回收」计数器模块（§9.3 纪律要求「计数器只有一个
    写者、一个真相」；`/proc` 0.2.7 收口，0.2.3 起 kshell 就要用同一数据源）；
  - 需要新增 swap 计数器（`swap_out_pages/swap_in_pages` 放 `swap_area`，
    `pgswapin/pgswapout/kswapd_steal` 放全局 VM 统计）与页类统计
    （resident/dirty/writeback/swapped 按 anon/INODE/BLOCK 分，或至少总量）。
- 现有 `meminfo -v` 输出格式与脚本消费者（若有）要检查兼容；0.2.3 验收
  §10.9 第 6 条要求 `SwapTotal/SwapFree/SwapCached`、`Cached/Dirty/Writeback`
  与实际一致，且 `vmstat` 有 `pswpin/pswpout`（0.2.7 才落到 `/proc`，但
  0.2.3 用 kshell `meminfo` 核对；kshell 是否已有 `vmstat` 命令需确认——目前
  未发现）。

### 3.11 G11 — 锁纪律缺口

`Docs/LockDiscipline.md` 当前没有以下条目（需与 0.2.3 首个涉及 commit 同步）：

1. `swap_area.lock`（`swap_space` 位图锁）：与 `host.lock` **不嵌套**（方向：
   先 host 锁下状态/放锁，再 area 锁分槽/还槽）；不得持 area 锁发 I/O/睡眠；
2. 页等待队列锁：与 `host.lock` 的嵌套顺序（「入队 + 谓词检查同临界区」），
   唤醒 `bq_flush_pending` 出锁执行；参考 `wait_queue.h` 头注锁序
   `task_wait_queue::lock > task_lock > sched_lock`；
3. kswapd 换出路径两段式：
   `host.lock(选 victim/置 busy) → 放锁 → AddressSpace::lock(清 PTE/发布 epoch)
   → 放锁 → TLB shootdown 等 ACK(线程态 IF=1) → swap_area.lock(分槽) →
   放锁 → kblk I/O → host.lock(翻 state/放帧/唤醒)`；
   禁止 `host.lock → AddressSpace::lock`、`host.lock → swap_area.lock` 嵌套；
4. rmap 收集与并发 munmap 的保护：kswapd 异步收集 `(AS, vaddr)` 时必须保活
   AS/interval（持 `process_vm_table.lock` 收集或加引用，遵守
   `vm.lock > host.lock`，见 `swap_design_draft.md` §11 第 8 条）；
   当前 `ummu_host_unmap_range` 的快照只复制值、不保留 binding 指针，且头注
   写「0.2.2 单用户线程模型下不处理并发 munmap 竞争」——0.2.3 要补；
5. `ops->evict`/`sync` 在 kswapd 上下文中的调用契约（无 host.lock、可睡眠、
   pin 协议）已在 `host.h` 注释与 LockDiscipline S1 条目部分登记，需把
   swap-out/evict 实际调用方补登记；
6. kswapd 线程与调度器等待/唤醒锁（`task_wait_queue::lock` 等）的参与位置。

### 3.12 G12 / G13 / G14 — 需要先拍板的机制形状

- **G12 tmpfs 宿主 ops 注入**：同 class `CONTENT_INODE` 下单列 tmpfs ops
  还是给 tmpfs 单独 class（`content_tree_draft.md` §14.2 #4 已列为待拍板，
  倾向同 class 靠 ops 区分）；实现上需改 `inode_t` 创建路径（`object.cpp`
  统一赋 ops）让 sb/后端决定 ops，并保留 bdev 的覆盖先例。
- **G13 映射保护**：
  - unmap-first 的 rmap 需要「保活 AS + 并发 munmap 安全」的收集协议；
  - `borrow_count>0` 的源 inode 页不可换出；`MAP_SHARED` bdev 页换出前
    unmap（bdev 已映射页的 PTE 清理后重新 fault 要能正确走 `readpage_paddr`）；
  - `MAP_PRIVATE` 借用 alias 自身的 chunk 是 `BORROWED`，不是 SWAP 候选；
    owned 私有页可换出（但 `private_file_t` 目前没有换出实现）；
  - `msync(MS_INVALIDATE)` 现有的 unmap→evict 流程在 kswapd 下是否与
    `vfs_host_evict_chunk` 并发（要保证同一 chunk 不被两者同时释放）。
- **G14 swap 入口与窗口**：
  - `swapon` 是 syscall 还是仅内核/kshell？是否要从 `/dev/nvme...` 节点
    打开还是直接用 `kblk::block_device`（GPT 分区窗口）？
  - swap 窗口来源：`configs/vm_machine.cfg.default` 只有注释提到 A 盘
    `p3 swap 8GiB`；kernel 侧 boot.cfg 没有 swap 键（`boot_cfg.h` grep 无
    swap）；需要机器配置/配置 blob 注入（`real_mechain_test` 机器事实不能
    写进 kernel 仓，§7.8）；
  - 与 bdev 页缓存/未来 RavenFS 的窗口 alias 检查（R16）如何最小落地；
  - swap 区是否写 magic/头（`swap_design` 待拍板 #4，0.2 可先靠配置指定不写头）。

### 3.13 G15 — 测试与判绿载体

现有：

- 宿主单测：`run_bdev_host`、`run_s1_host_state`、`run_writable_map_hook_host`、
  `run_vfs_host`、`run_tmpfs_host` 等；`kblk_fake_disk.h` 可脚本化错误/延迟。
- SCRIPT：`bdev_*_smoke`（`scripts/kshell/`）；运行入口
  `dev_tools/kshell-ci/run-script.sh --test-disk ...`；
  `scripts/run/run-ci.sh --accel tcg <x.tmt>`、`tcg-trace.sh`。
- 无：swap 槽分配/归还宿主测试（含掐头去尾、双释放、连续多页）、
  swap-out/in 状态机测试（fake disk 故障注入）、等待队列唤醒测试、
  水位/kswapd 调度测试、混合压力 SCRIPT/`.tmt`、kswapd/meminfo 观测命令。
- 0.2.3 验收 §10.9 是「真压力下三类页政策正确、校验和一致、零分配、
  无递归」；需要明确压力规模（超过物理内存、止于 swap 容量内）与 TCG/KVM
  可复现入口（TCG 慢，需控制规模或 KVM 跑压力 + TCG 跑机制 smoke）。

---

## 4. 依赖顺序（调研建议，非施工授权）

> 按「机制先于施压、元数据先于 I/O、宿主先于 kswapd」排；每步都应可编译 +
> 有宿主测试。

| 步 | 内容 | 对应缺口 |
|---|---|---|
| **0** | 拍板：state/flags 命名（`SWAP_IN` vs `BORROWED` 冲突）、tmpfs ops 归属、swap 槽粒度（4K 建议）、等待队列落点、水位口径、swap 入口/窗口、`evict` 契约拆分、多页 chunk 换出降级 | G1/G2/G12/G14 + 文档待拍板 |
| **1** | chunk 元数据与等待基础设施：state/flags + 槽编解码 helper + `content_tree.page_wait` + `retire_chunk`/各宿主按 state 释放（先只支持 resident/borrowed，预留 swapped 分支） + 锁纪律登记 | G1/G2/G7/G11 |
| **2** | swap 核心（无宿主接入）：`swap_space` + `swap_area` + 窗口注册/校验 + kblk 同步读写封装 + 槽归还 + teardown 挂钩 + 宿主单测（fake disk、掐头去尾、多页连续槽、失败注入、零分配断言） | G6 |
| **3** | anon 换出/换入：`pure_mem_t` / tmpfs / private_file 的 ops->evict 与 fault 换入分支 + 等待唤醒 + rmap unmap-first + shootdown 保活；先在单线程宿主测试验证状态机，再接 kernel | G3/G4/G13 |
| **4** | kswapd + 水位 + 计数：注册表遍历快照 + 候选选择/游标 + kswapd 线程 + 低/高水位唤醒/预算让出 + 全局 VM/页缓存/swap 计数 + kshell `meminfo` 扩展（与 `/proc` 未来同源） | G8/G9/G10 |
| **5** | bdev 回收接入 shrinker：`vfs_host_evict_chunk` 的 unmap 前置/map_count 检查 + 干净丢/脏 sync 丢路径在 kswapd 下验证 + 混合压力测试与回归（§10.9 全部） | G5/G15 |

---

## 5. 与 vfs_0_2_draft §10.9 / swap_design §13 验收项对照

| 验收项（§10.9） | 当前缺什么 |
|---|---|
| 1 anon 换出（tmpfs + `pure_mem_t`）：超物理内存 → 换出 → 再访问一致；槽编码/位图双向一致；swapoff 后归还（0.2 不做 swapoff，以 teardown 对账） | G1/G2/G3/G4/G6/G7/G13 |
| 2 bdev 干净页丢弃：只读页缓存超内存 → 丢弃 → 再 fault 重读一致 | G5（unmap 前置）+ G8/G9（触发）+ G10（Cached/Dirty 观测） |
| 3 bdev 脏页写回：读写 mmap 脏超内存 → sync 写回 → drop → 重读一致；Dirty/Writeback 回落 | G5 + G8/G9 + G10（Writeback 当前 bdev 仅 `bdevstat`，`meminfo` 无） |
| 4 混合压力：anon+tmpfs+bdev-dirty 各自政策正确；无递归；回收途中零分配 | G3/G5/G6（零分配 I/O 路径）G8/G9；G10 计数 |
| 5 无递归/无死锁：swap 压力下同时读文件 | G4/G6/G11/G13（锁序、teardown 等待） |
| 6 计数器口径：SwapTotal/SwapFree/SwapCached、Cached/Dirty/Writeback、pswpin/pswpout 与实际一致；kshell `meminfo` 核对 | G6（swap 计数）+ G10（统一数据源 + meminfo 输出） |
| 7 边界：压力止于 swap 容量内不触发 OOM | G9（水位/容量检查；OOM 0.4） |
| 8 回归：前序全绿、TCG `##KSH_READY##`、无 PANIC | G15（压力测试脚本/回归入口） |

另 `swap_design_draft.md` §13 第 5 条（SMP 双核换出竞态、写访问阻塞到换出落地→
换入→写不丢写、fire-and-forget 反证）也依赖 G11/G13 的 unmap-first + 同步
ACK；该条为 0.2.3 必须覆盖的并发项。

---

## 6. 明确不在本刀（避免范围膨胀）

- OOM-killer（0.4，依赖多进程 + RSS 记账）；
- `swapoff` / 主动批量换回 / `TRIM`（0.2 不做；0.2.3 以 teardown 归还槽与
  对账代替）；
- 32K 槽聚合（先 4K 正确性；32K 作为后续 patch，且要写清槽内页映射）；
- swapfile over RavenFS（0.2.6 第二刀）；
- `/proc` 文件系统本身（0.2.7；0.2.3 只保证计数器数据源单一、kshell `meminfo`
  可用）；
- 多 kswapd / 多核压力（0.4）；多 swap area / 优先级 / 加密压缩；
- 完整设备注册表/生命周期（0.2.7）；本轮 swap 窗口只按最小口径接入。

---

## 7. 待拍板清单（在 vfs_0_2_draft §14 与 swap_design §14 基础上收窄到 0.2.3）

1. **`SWAP_IN` state 编号与 `BORROWED` 冲突处理**：重排枚举 + 同步
   `chunk.h` 静态断言/布局测试；`SWAPOUT` / `REFERENCED` 使用保留 flag 还是
   复用 `kAccessed`。
2. **tmpfs ops 归属**：同 class `CONTENT_INODE` + 按后端注入 ops，还是 tmpfs
   单 class；`inode_t` ops 绑定入口放哪（`s_op` / inode alloc 回调）。
3. **swap 槽粒度**：4K（建议）还是 32K；多页 chunk 连续槽要不到时的降级策略。
4. **页等待队列落点与粒度**：per-`content_tree`（建议）还是更细；队列实现用
   `task_wait_queue` 还是独立侵入队列；等待者醒来重查的责任边界。
5. **swap 入口/窗口**：是否新增 `swapon` syscall/kshell 命令；窗口由
   boot.cfg/配置 blob/GPT 分区如何指定；是否需要 alias 占用登记。
6. **`evict` 契约拆分**：`host.ops->evict`（按宿主政策回收）与
   `vfs_host_evict_chunk`（文件页 drop）的职责边界、签名是否调整、是否仍保持
   末尾追加兼容旧 ops。
7. **kswapd 候选选择**：CLOCK 软件 referenced（`kAccessed`）还是 per-tree
   游标扫 `pages`；候选链节点放哪（chunk 不能扩字段）；`content_tree` 是否
   增字段（需改布局/初始化路径）。
8. **水位口径**：低/高水位按物理内存百分比还是固定值；MemTotal/MemFree/
   Cached/Dirty/Writeback/Swap* 的精确定义（含 tmpfs 是否计入 Cached、swap
   page 不进页缓存后的口径）；FPA `get_free_bytes` 无锁近似是否可接受，
   还是需要可回收页原子账本。
9. **换入 I/O 失败语义**：返回错误杀进程 / panic / 退化零页（不建议）；
   以及换出分配槽失败时是否同步降级/重试（不得在锁内睡眠）。
10. **私有文件借用与换出交互**：源页 `borrow_count>0` 跳过；源页 SWAPPED
    时只读借用是促换入还是走 `read_kernel` 私有播种。
11. **swap_space 无 cache 实测**：落地前用不带 `BuddyControlBlock` cache 的
    `swap_space` 压测确认吞吐仍远高于 swap I/O（§4.6 数据带 cache）。
12. **零分配路径核对**：kblk `bio` 是否在 4K/32K 下绝不堆分配（若可能分片，
    预分配策略与 pin 挂在哪）。

---

## 8. 参考与代码索引

- 切片/验收：`Docs/vfs/vfs_0_2_draft.md` §5.5、§10、§11、§13（R13–R16）、§14
- swap 机制草案：`Docs/MemoryManagement/swap_design_draft.md`
- 页元数据/kswapd 口径：`Docs/MemoryManagement/content_tree_draft.md` §3/§8/§9
- chunk 元数据真值：`Docs/MemoryManagement/chunk_layout_deself_flags_draft.md`
- 0.2.2.5 已落地：`Docs/vfs/vfs_0.2.2.5_bdev_inode_draft.md` §1.3/§3/§4/§9
- 锁序：`Docs/LockDiscipline.md` §3.2 VFS/UMMU 行、`AddressSpace::lock` 行
- 代码：
  - `src/include/ummu/{chunk.h,host.h,content_tree.h,ummu.h}`
  - `src/ummu/ummu.cpp`（`retire_chunk`、`pure_mem_release`、`pure_mem_chunk_load_or_found`、分桶注册表）
  - `src/vfs/{writeback.cpp,inode_host.cpp,private_file.cpp}`
  - `src/fs/tmpfs/pages.cpp`（`find_pin_locked` / `release_chunk` / `release_all_ge`）
  - `src/fs/bdev/{bdev_host.cpp,bdev_registry.cpp,bdev_kshell_commands.cpp}`
  - `src/include/block_device.hpp`、`src/block/*`、`src/block/gpt.*`
  - `src/include/memory/BCB_fnd_V5.h`、`src/include/memory/FreePagesAllocator.h`
  - `src/memory/mem_kshell_commands.cpp`（`meminfo`）
  - `src/arch/x86_64/boot/kthread_ymir.cpp`、`src/include/Scheduler/{kthread_abi.h,sleep_sync.h,wait_queue.h,bq_system.h}`
  - `tests/host/kblk_fake_disk.h`（后续 swap/回收宿主测试假盘）
