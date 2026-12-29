# VFS 0.2.3（内存压力与回收）— 设计收口与执行规划（草案）

> 草案 — 2026-12-21。**这是 draft，不是契约；未过编译 / 未过测试 / 未冷却。**
> 定位：把 `vfs_0.2.3_gap_survey_draft.md` 的缺口调研收口成「设计决策 + 前置研究 + 分阶段执行」，
> 供 0.2.2.5 → 0.2.3 施工使用。设计真值仍以 `swap_design_draft.md`、`swap_engine.md`、
> `content_tree_draft.md`、`swap_engine_test_draft.md` 及各头文件契约为准。
>
> 基线：`HEAD = 86d75ea7` + 工作区尚未提交的 `chunk.h`（`kOnDma`/`dma_gen`/`chunk_dma_*`）
> 与 `writeback.*`/`host.h`/相关宿主测试迁移。施工前必须先完成阶段 1 的基线复核与提交。
>
> 范围边界（不再重复讨论）：
> - **本阶段不做 `swapoff` / TRIM**（先打通 `swapon` + 换出/换入，KVM + 实体机高并发测试
>   过关后再落 `swapoff`；TRIM 留到 `swapoff` 时做，普通释放不 trim）；
> - 不做 OOM-killer（0.4）、swapfile over RavenFS（0.2.6）、多 kswapd / 多 area 优先级、
>   32K 槽聚合、swap 加密/压缩、hibernation、`/proc` 文件系统（0.2.7）。
> - 槽粒度固定 4K，`SWAP_MAX_STORAGES = 64`，槽编码 `[63:56] area_id / [55:0] base_slot`，
>   多 interval 自动拆 bio，`swapoff` 不实现但契约保留。
>
> **2026-12-29 更新**：上述「本阶段不做 swapoff/TRIM」是阶段 0–8 的历史边界；按
> `/tmp/opencode/swapoff-FROZEN.md` 冻结口径，**swapoff 切片已另行实现**（见下文
> 「swapoff 切片」节与 `vfs_stability_ledger_draft.md` §5.6），**最终验收包含 LpVice
> 实体机**；TRIM/discard 仍不做，不新增 UABI/syscall。

---

## 0. 一句话

**0.2.3 的战略问题已经收口：映射页（`map_count > 0`）照样必须被回收，唯一跳过的是
`state == BORROWED` 的别名记录本身（源主会在自身树遍历中被回收）；被借用源页
（`borrow_count > 0`）即使被映射也要可回收，只是在 `swapout` 候选中最后尝试。
其余（rmap 保活、page_wait、CLOCK/A-D、水源/kswapd、计数器、引擎实现细节）属于
实现层的工程规划：其中会冻结跨模块接口/锁序/内存布局的必须先做前置研究，其余允许
实现时由施工者细化，不阻塞战略推进。**

---

## 1. 设计收口：战略层最终口径（不再立新方案）

1. **回收 eligibility**
   - 不按 `map_count` 跳过任何页；`map_count` 语义固定为 **present PTE 计数**。
   - 唯一按 chunk 类型跳过的是 `state == BORROWED` 的别名记录本身：它不拥有帧
     （`real_address` 是源 `chunk*`，非 RESIDENT/非槽编码），不参与 swap-out/drop；
     其源主会被源树的遍历扫到。
   - 所有映射页回收必须 **unmap-first**：收集 rmap（跨多 AS/多岛）→ 清 present PTE →
     **同步 TLB shootdown 等全部 ACK** → 才能写盘/翻状态/放帧；禁止 fire-and-forget
     invalidate 后放帧；禁止先翻 `SWAPPED` 再拆 PTE。
   - 被只读借用的源页（`borrow_count > 0`）即使 `map_count != 0` 也必须可回收：
     在 `swapout` 候选排序中排在普通页之后**最后尝试**；真正换出前必须按现有 borrow
     失效/退休路径解除 alias 的映射与引用，不允许换出仍被 alias 映射的源帧。
   - 任何宿主仍跳过 `pin_count > 0`、`on_dma`（`kOnDma`）在途、`FAULTING`；
     `writeback_drop` 树还要跳过 `sync` 失败/保留脏页不丢帧。
2. **回收策略**：每树 `reclaim_policy`（`writeback_drop` / `swapout`，publish 前定值）；
   `content_host_ops::mem_wiring(h, budget_pages, &res)` 为唯一树级入口；
   `writeback_drop` clean drop → dirty sync+drop 优先，`swapout` 最后；swap 槽纳入预算；
   无槽页留 RESIDENT、不杀进程；OOSwap 不是独立 kill 事件（OOM 0.4 看 RAM+swap 真耗尽）。
3. **水线/预算**：低水位唤醒、高水位停、无压力不调用；`target = max(0, high - free)`，
   `budget_pages = min(remaining_target, batch)` 是全局缺口上限、不是每树配额；
   分批轮转树、每轮重采水位；per-tree CLOCK 游标不回头重扫，`scanned_chunks` 大而
   回收 0 的树本轮跳过并推进游标。
4. **chunk DMA 协议**：`kOnDma` 是唯一在途 latch，`dma_gen` 配对，`chunk_dma_begin/end`
   在 `host.lock` 下维护 `pin_count++/--`；state 只有 `resident/swapped/faulting/borrowed`；
   `kAccessed`/`kDirty` 是摘要，硬件 PTE A/D 是权威。
5. **引擎契约**：`swap_storage_t` + `swap_interval_t` + `swap_alloc_engine` + `swap_io_pool` +
   外部持有 `swap_bio` 两阶段 `swap*_async/wait` + deferred commit；`-EBUSY`/`-ENOMEM`
   区分、`*_async` fail-fast、上层编排打满管线；`swapoff` 先不落地。
6. **入口与防呆**：分区合法性/FS 防呆在 VFS/inode 回调层（只接受 Linux 兼容 swap 分区，
   拒绝 RavenFS v2.0 / ext / ntfs / btrfs 等），`swap_engine::swapon` 只消费解析好的
   interval 链表；gendisk 区间登记树只查重叠、不合并区间。

---

## 2. 实现层研究清单：前置研究 vs 施工时细化

> 用户口径：本节 2–8 不属战略层；以下按「是否冻结接口/锁序/结构布局、会阻塞多模块开工」
> 区分 **必须先前置研究** 与 **交给正式 coder 在实现时研究**。

### 2.1 必须先前置研究并写成短设计记录（阻塞相关阶段开工）

| # | 研究项 | 必须产出的结论 | 阻塞阶段 |
|---|---|---|---|
| **R1 rmap/unmap-first 保活协议** | 如何在 `host.rmap` 上跨多 AS/多岛收集 `/` 并保活 AS、interval、binding；与并发 `munmap`/`truncate`/`punch`/`msync(MS_INVALIDATE)`/`release_user_process` 的竞争协议（持 `process_vm_table.lock` 收集 vs 引用/版本复核）；零分配快照批次方案；`AddressSpace::lock`/`host.lock`/`vm.lock`/桶锁的完整锁序；alias 映射（BORROWED）在源页换出前如何收集/解除 | 协议文档 + `LockDiscipline.md` 锁序条目；零分配快照 API 草图 | 阶段 2/5/6 |
| **R2 page_wait / FAULTING / on_dma 等待契约** | `content_tree.page_wait` 字段与锁名；谓词与入队同临界区；`wake_all`/`wake_one` 选择与锁外 flush；失败路径也唤醒；首次抓取如何置 `FAULTING`；`pure_mem/tmpfs/private/bdev` 所有访问路径的状态分派；`private_file` 源页 `SWAPPED` 时只读借用是促源换入还是私有播种 `read_kernel` | 等待/唤醒接口与状态分派表；各宿主 TODO(H-6) 的替换清单 | 阶段 2/5/6 |
| **R3 CLOCK 游标 + A/D 收割 API** | per-tree 游标字段形态与 XArray 前进/并发 erase/insert 语义；`kAccessed` 所有写者/清位点；`ummu_harvest_pte_ad` / `scan_clear_pte_ad` 的签名、范围、大页失败语义、零分配快照 | 字段布局 + helper 声明 + 零分配证明/测试点 | 阶段 2/5 |
| **R4 水位 / FPA 压力闭环** | `free_pages` 原子口径（4K 折算）与低/高水位配置来源（boot.cfg 去中心化 `knob_*`、缺省/非法回退）；FPA alloc/free 如何在临界外/中断安全地触发低水位唤醒；`alloc` 失败是否同步等回收（`#PF`/SHADOW 边界）；kswapd 等待源与防丢唤醒；kswapd 自身零分配/不递归 | 水位配置表 + FPA 唤醒协议 + kswapd 等待状态机 | 阶段 7 |
| **R5 统一计数器口径** | `SwapTotal/SwapFree/SwapCached/Cached/Dirty/Writeback/pswpin/pswpout/kswapd_steal` 的精确定义与更新点（多页 chunk 按 4K；`SwapCached` 在“换入即还槽”下口径）；单一真相模块；`meminfo` 兼容扩展、是否新增 `vmstat`/`swapstat`；`content_tree.nr_chunks` 是否维护或走扫描 | 计数器定义表 + 更新点清单 + kshell 输出契约 | 阶段 2/7/8 |
| **R6 kblk 零分配与 bio 分段验证** | 确认 `kblk::bio` 未分片内联前提：4K/`2^order`（pure_mem 可能 order=3）页是否恒 `<= limits.max_hw_bytes`；若可能分片则 `swap_bio.bio_count` 必须同时计入硬件分段或 swapon 限制最大 order；`io_pool` 连续槽 sizing 与 `max_hw_bytes` 取小方式 | 零分配成立条件；不成立时的 `bio_count`/池 sizing 规则 | 阶段 3 |
| **R7 swapon 入口/窗口最小契约** | `inode_ops` `swapon` 回调签名与谁负责 FS 防呆；`/dev/…` 节点如何取 `kblk::block_device` 窗口；Linux swap 头校验/写入归属（引擎 8B 头 vs 分区头）；gendisk 区间树的登记项/所有窗口注册时机/锁；0.2.3 用 kshell 命令还是 `SPARROW_NR_*` syscall（若 syscall 按 §9 取号） | 入口路径图 + 窗口登记表 + 头格式最终选择 | 阶段 4 |

> 这些研究不改战略口径，只把「跨模块契约/锁序/布局」先钉死，避免施工时到处打补丁。

### 2.2 适合正式 coder 在实现时细化（不阻塞开工）

- `swap.cpp` 内部辅助函数拆分、`swap_io_pool` 位图扫描实现、`swap_bio.phase/status` 细节、
  可选 `swap*_batch` helper 的命名/签名；
- 固定批次大小、CLOCK 扫描 batch 大小、内存屏障细节、日志级别/打印上下文；
- 8B 槽 0 头的具体字段编码（magic/version/uuid 等）与 interval 排序键；
- `swap_engine_test_draft.md` 中 fake disk gate/线程安全、FPA 替身 arena 布局、
  `swap_host_stubs.cpp` 的测试夹具实现细节；
- `meminfo`/`vmstat`/`swapstat` 的列格式与脚本解析；性能小优化（在正确性与零分配前提下）；
- `bdev_host_evict` 向 `mem_wiring` helper 收口的内部重构细节，但须保持 `bdevstat`
  既有 key 语义或同步更新测试/audit。

---

## 3. 分阶段执行规划

> 原则：每跳都可编译、可回退、通过至少 `materials` 构建 + 已有宿主单测；涉及运行期的
> 跳跑 TCG 冒烟（`##KSH_READY##` 无 PANIC）；压力/KVM 放阶段 8。每跳一个逻辑变更，
> 锁改动同 commit 同步 `Docs/LockDiscipline.md`。

### 阶段 0：设计收口与文档同步（本文件完成）

- 产出：本执行规划 + `swap_design_draft.md` / `swap_engine.md` / `content_tree_draft.md` /
  `swap.hpp` 注释同步「map_count 不跳过、只跳过 BORROWED 别名、被借用源页最后尝试」。
- 同步旧调研：`vfs_0.2.3_gap_survey_draft.md` 标记过期段落，避免旧 `SWAP_IN`/`swap_area`/
  `swap_space`/“首版跳过映射页”口径被误用。
- 判据：设计方确认战略口径；无新的战略待拍板。

### 阶段 1：基线整理（先提交未落库的 0.2.3 前置改动）

- 内容：复核工作区 uncommitted 的 `chunk.h`（`kOnDma`/`dma_gen`/`chunk_dma_*`）、
  `host.h` 注释、`writeback.*` 的 `kOnDma` 迁移、受影响宿主测试；按仓库纪律整理为独立
  bisect-safe commit（不要和 0.2.3 新功能混）；跑构建、宿主单测、TCG 冒烟。
- 判据：HEAD 基线干净、全绿；后续每个阶段都基于可回退的干净基线。

### 阶段 2：元数据与跨模块接口（先落 R1–R5 的接口/布局骨架，不改行为）

- 内容：
  - `content_tree`：`reclaim_policy`、`page_wait`（按 R2）、per-tree CLOCK 游标（按 R3）；
  - `content_host_ops`：`mem_wiring` 槽 + 结果结构/负 errno 契约；`host.h` 增 swapin
    `page_state` 字段；旧 `evict` 收口方向（helper/删除，保留必要兼容到阶段 5）；
  - `chunk.h`/`ummu`：槽编码 helper 已由 `swap.hpp` 提供，补状态不变量断言/访问 helper；
    `kAccessed` 写者入口与 PTE A/D 收割 helper 骨架（按 R3，零分配批次）；
  - `LockDiscipline.md`：登记 `global_swap_storages_lock`、`swap_storage_t::lock`、
    `page_wait` 队列锁、FPA 水位/唤醒锁、gendisk 区间树锁、rmap/桶锁/进程锁序（R1/R4/R7）；
  - 文档同步 `content_tree_draft` §9/§14。
- 测试：宿主元数据/位域静态断言、wait 探针、A/D 收割假 AS 编排（不接真页表）。
- 判据：元数据/接口测试绿；既有测试不回归；仍在 0.2.2.5 行为范围内可启动。

### 阶段 3：swap 引擎核心（可宿主单测，不接内核宿主）

- 内容：按 `swap_engine.md`/`swap.hpp` 实现 `swap.cpp`：
  - `swap_interval_t` 排序/校验/逻辑槽映射、`swap_alloc_engine`（`BCB_fnd_V5` 无 cache、
    槽 0 保留、四道护栏、单位换算）、8B 头；
  - `global_swap_storages[64]` + `area_id` 登记/注销（`swapoff` 路径可保留但本阶段不接入口）；
  - `swap_io_pool` 预分配池 + `swap_bio` 两阶段 `swapout/swapin async/wait`、deferred commit、
    失败排干/回滚、跨 interval 自动拆 bio（按 R6 验证 `max_hw_bytes`/零分配）；
  - gendisk 区间登记树（零分配侵入红黑树，只查重叠、不合并）；
  - `swap_engine_test_draft.md` 的 L0/L1 宿主测试与 fixture（fake disk gate、FPA 替身、
    树/宿主最小 fixture、wake 探针）。
- 测试：L0 全绿（chunk/编码/interval/header/区间树/allocator）；L1 单线程成功与失败注入、
  async/wait 两阶段窗口、pool 耗尽 `-EBUSY`/`-ENOMEM` 区分、零分配、可重试成功；
  **碎片化多 interval swap 镜像夹具**（2026-12-22 设计方细化）：故意把一大块 bdev 区域
  切成大小不一、顺序打乱/交错的多个区间，模拟文件型碎片化 swap 布局，覆盖多 interval
  自动拆 bio、逻辑槽映射、区间树重叠/不合并、换出/换入归还槽。
  `swapoff` 用例可只保留 L0/L1 设计测试或延后，不接运行期入口。
- 判据：引擎宿主测试通过；不链接内核也可回归；此阶段不修改内核回收行为。

### 阶段 4：释放分派 + `swapon` 入口（最小运行期可见）

- 内容：
  - 统一按 state 的 `retire_chunk`/释放分派：`RESIDENT` 放帧、`SWAPPED` 解码 `area_id`
    经 `global_swap_storages` + `storage->lock` 还槽、`on_dma`/`faulting` 等在途等待/延迟、
    `BORROWED` 只归还 borrow；覆盖 tmpfs release/truncate/punch、private release/CoW、
    `ummu_proxy_sweep_holes`、bdev free、`ummu_interval_teardown`/process teardown；
    **禁止持 `host.lock` 做 FPA/storage 锁/睡眠**；
  - `swapon` 入口按 R7：VFS `inode_ops` 回调（kshell 或按需 syscall）→ Linux swap 分区
    防呆（拒绝 RavenFS v2.0/ext/ntfs/btrfs）→ 构造 interval 链表 → `swap_storage_t::swapon`；
    gendisk 区间登记树接上真实 gendisk/bdev 窗口注册；
  - 运行期 kshell `swapon`/状态命令（最小）或测试钩子。
- 测试：宿主覆盖「SWAPPED 释放不把槽编码当 paddr/归还槽/在途等待」；TCG 冒烟覆盖
  合法/非法 `swapon`、无泄漏、既有功能不回归。此时还不自动回收。
- 判据：`swapon` 可启用 storage、对账一致；前序切片全绿。

### 阶段 5：宿主 `mem_wiring` + 换出/换入（含 unmap-first）

- 内容：
  - `reclaim_policy` 在各自创建路径 publish 前设置（pure/private/tmpfs → `swapout`；
    bdev/RavenFS → `writeback_drop`）；实现各宿主 `mem_wiring` + 公共 CLOCK helper；
  - 按 R2/R3 接通所有故障/访问路径的 `SWAPPED` 被动换入、`FAULTING`/`on_dma` 等待唤醒、
    `private_file` BORROWED 规则与源页 `borrow_count>0` 最后尝试；
  - **unmap-first 作为硬流程**（不是可选优化）：先从单 AS/简单绑定验证「rmap 收集 →
    拆 PTE → 同步 shootdown → swapout/drop → commit」全链路，映射页（`map_count>0`）
    必须被回收；bdev `writeback_drop` 同样接入 unmap-first 与 `sync`；
  - A/D 收割接入 CLOCK：选 victim 前收割 PTE.A（并清位+TLB），dirty/drop 前收割 D，
    写回后再收割 D；未映射页靠软件 `kAccessed`；回收路径零堆分配。
- 测试：
  - 宿主：各宿主 `mem_wiring`、tmpfs/private/pure 换出→换入数据一致、SWAPPED/faulting/
    on_dma 等待、borrow 源页最后尝试、bdev drop/sync、策略隔离；更新 tmpfs 旧 h4E2/h3E
    断言（保留“不误 free 槽号”防御断言）；
  - 运行期：单岛未映射 + 映射页交换入出校验和一致；bdev 干净 drop / 脏 sync+drop；
    **默认使用碎片化多 interval swap 夹具**（故意切碎大 bdev 区域，模拟文件型碎片化
    swap），验证多区间跨段 I/O 与槽回收。
- 判据：阶段内机制测试绿；无递归换入/死锁；零分配观测通过；TCG 冒烟通过。

### 阶段 6：多 AS/多岛并发与 teardown 竞态加固

- 内容（按 R1）：
  - rmap 快照保活（AS/interval/binding）与版本复核；跨多 AS/多岛的 unmap-first + 同步
    TLB shootdown；并发 `munmap`/`truncate`/`punch`/`msync(MS_INVALIDATE)`/进程
    teardown/kill 与回收互斥；
  - 源页被 alias 映射时的换出解除协议（borrow 失效/退休与 swap-in 的竞态）；
  - 共享 tmpfs `MAP_SHARED` 多岛映射同一页的并发换入（只有一个拿 `kOnDma` latch，其余
    睡 `page_wait` 唤醒重查，不重复分配帧）。
- 测试：宿主假 AS 编排顺序/引用版本；运行期多岛 `run/wait` + 共享 tmpfs 并发；
  连续多轮无 UAF/PANIC；shootdown fire-and-forget 反证测试仅测试分支可复现崩。
- 判据：多岛并发回收压测不炸、唤醒不丢、无悬空 PTE。

### 阶段 7：水位 + kswapd + 计数器（压力闭环）

- 内容（按 R4/R5）：
  - FPA 原子 `free_pages` 水位统计和低/高水位配置；低水位事件可靠唤醒 kswapd、高水位停；
    明确 `alloc` 失败与回收的关系（不递归、不在 IF=0 睡）；
  - 架构无关 kswapd（`creat_kthread` + `task_wait_queue`/`block_if_equal`），存活链逐桶
    快照 + 宿主引用保活（遵守 anon/private 0→1 拒绝与 INODE/BLOCK 0 活态），预算轮转、
    空转跳过、让出；
  - 全局单一真相计数器模块（与未来 `/proc` 同源）与 `meminfo`/`vmstat`/`swapstat` 扩展；
    计数来源与水位同源；
  - 阶段 4 的 kshell 入口接入观测与 `swapon` 验收命令。
- 测试：水位/预算/轮转/空转跳过宿主测试或 kthread 自测；计数器与 storage/FPA 对账；
  TCG 冒烟低压力回收；`meminfo` 兼容性检查。
- 判据：无压力不调用 `mem_wiring`；小压力只回收到 high；计数一致；无死锁/丢唤醒。

> 阶段 7 状态（2026-12-22）：R4 水位/kswapd、R5 vm_stat/kshell 观测与只读对账、
> `kswapdtest` 运行期低压力回收已按本阶段落地；kswapd 采用惰性启动（kshell
> `swapon` 成功或 `kswapd start`，无 swap 默认 boot 不建线程），水位测试钩子与
> 偏差记录见 `Docs/vfs/vfs_0.2.3_research_draft.md` R4.7 / `Docs/MemoryManagement/
> content_tree_draft.md` §9.4 / `Docs/MemoryManagement/swap_engine_test_draft.md`
> 阶段 7 节。

### 阶段 8：硬化与 0.2.3 验收

- 内容：混合压力（anon + tmpfs + bdev-dirty）；多岛共享 tmpfs + kill/teardown 并发；
  swap 槽不足边界（保持 RESIDENT、不杀进程、无半换出）；被借用源页最后回收验证；
  零分配检查；TCG 回归 + KVM 压力；按 `vfs_0.2_draft` §10.9 / `swap_design_draft` §13
  逐项验收；更新 `vfs_stability_ledger_draft`、gap survey 与参考文档。
- 判据：TCG `##KSH_READY##`、无 PANIC、前序切片全绿；KVM 压力校验和一致、无泄漏/
  死锁/UAF/丢唤醒、计数器与存储对账一致；KVM/TCG 混合压力默认跑碎片化多 interval
  swap 夹具；`swapoff` 明确不在本刀验收（后续切片）。

> 阶段 8 状态（2026-12-22）：已落地并判绿。新增宿主 `phase8_stress_host_test`
> （混合压力 3 轮含 anon+tmpfs+bdev clean/dirty、49 槽耗尽边界与恢复、借用源页
> 最后回收、共享 tmpfs 多 AS+teardown 屏障、kswapd 真宿主零分配）与运行期
> kshell `swapstress`（RAM gendisk 碎片化多 interval 夹具：mixed/slot_exhaustion/
> borrowed_source_last_reclaim/shared_tmpfs_teardown 3 轮/concurrent_race 48 轮），
> 脚本留档 `scripts/kshell/swap_stress_0_2_3.txt`。本轮修复 kswapd 收缩周期沿用
> mid-bucket `after` 游标漏扫新发布宿主（`49bf0125`，含宿主回归）与 kswapdtest
> 两处测试自锁/水位抖动。TCG（`tcg-trace` BOOT_OK/MATCH，run-ci swapstress×2/
> swaptest/kswapdtest/swapon p3/观测全 PASS）与 KVM（swapstress×3 全 PASS）均无
> PANIC、`swapcheck ok=1`、计数器/槽对账一致。fire-and-forget shootdown 破坏性
> 反证按隔离边界明确延后（详细证据/逐项验收见 `Docs/vfs/vfs_stability_ledger_draft.md` §5）。
> `swapoff`/TRIM 仍不在本刀；阶段 9 实机压测未开始。

### 阶段 9：LpVice 实体机压测（2026-12-22 加塞；kshell over SPDB）

> **2026-12-22 升格（设计方决定）**：阶段 9 不再由单个会话一把梭哈做完，已独立为
> **PM 指挥 + 人类监制**的独立阶段；编码组 / 测试组 / 复核组必须是不同 subagent
> 会话，每轮结束由 PM 向人类监制汇报并获放行后再进下一轮。角色隔离、工作包拆分
> （9A–9F）、当前状态快照与门禁见
> `Docs/vfs/vfs_0.2.3_phase9_lpvice_draft.md`。本节保留原机制口径与判据。

- **定位与仓库分工**：阶段 8 之后加塞的实机验收。实验脚本 / 报告 / 日志 / 原始采样 /
  机器事实只落 `/home/PS/PS_git/OS_pj_uefi/real_mechain_test`（宪法 §7.8）；kernel 仓
  只保留机制、通用入口与本文规划，不写机器专属数据。
- **前提**：阶段 8 TCG + KVM 全绿；镜像经机器 profile 管线构建部署（
  `real_mechain_test/scripts/build_sparrow_image.sh lpvice` →
  `scripts/deploy_sparrow_esp.sh lpvice --apply`，复用既有 LpVice 部署链路）。
- **入口与驱动**：走 **kshell over SPDB**（复用/扩展现有 `lpvice_spdb_shell.sh` 及
  SPDB 执行链路；需要非交互批量驱动时，驱动脚本放 `real_mechain_test`，运行期
  kshell 命令序列/`.tmt` 按仓库既有约定归档）；**复用 LpVice 既有的 Linux swap
  分区（8G `[SWAP]`）作为 swap 试验场**，由 kshell `swapon` 启用；具体设备名/分区号
  等机器事实只记在 `real_mechain_test/machines/lpvice/machine.json` 与阶段 9 报告，
  kernel 仓不写死。如需重建 swap 头/分区，按 `real_mechain_test` 机器流程执行并
  记录（2026-12-22 设计方细化：实机试验场 = 机器既有 Linux swap 分区）。
- **碎片化模拟（与 TCG/KVM 同源）**：文件型 swap 的碎片化机制通过「故意把一大块
  bdev 区域切成大小不一、交错打乱的区间」夹具模拟；TCG/KVM 必须在阶段 3/5/8 就用
  该碎片化多 interval swap 夹具验收，实机若条件允许也可用多个打散区间叠加验证同一
  多 interval / bio 拆段路径。
- **压测形态（群岛式 · 多进程 · 多线程）**：
  - 多个独立用户进程（群岛）各自拉起多线程，混合制造 anon mmap/写入、tmpfs 共享页、
    文件页脏页压力，触达低水位 → kswapd 回收；
  - 覆盖共享 tmpfs 多岛映射同一页的并发换入（只有一个拿 `kOnDma`，其余睡
    `page_wait` 唤醒重查）、以及并发 `munmap`/`kill`/进程 teardown/`MS_INVALIDATE`
    与回收竞态；
  - 压测程序对换出/换入前后数据做校验和一致性检查，并穿插槽不足边界（保持
    RESIDENT、不杀进程、无半换出）与被借用源页最后回收场景。
- **见证与观测**：通过 kshell 的 `meminfo`/`vmstat`/`swapstat`（R5 计数器）确认
  `SwapTotal`/`SwapFree` 变化与 `pswpout`/`pswpin` 非零（实际发生换出与换入）；
  同步做槽位图/`in_storage_chunks_`/池占用/计数器只读对账；全程无 PANIC/UAF/
  死锁/丢唤醒/泄漏，无悬空 alias PTE。
- **失败判定、panic 打捞与看门狗（2026-12-22 设计方细化 + 修正）**：
  - **目标侧 PANIC（`panic.reset` 路径）不是终局失败，而是必要的坎坷/可挽回事件**：
    捕获 PANIC 与 `panic.reset` 证据后，切到 Linux 环境打捞镜像/内存转储，交由
    subagent 团队用 `dev_tools/postmortem` 打捞转储、定位根因并修复 bug，然后重新
    构建部署重跑，直到连续多轮通过——不得因一次 panic.reset 就宣布阶段 9 失败或
    半途而废；
  - **SPDB 链路不明原因挂断/失联/长时间无响应**是最坏情形：由**看门狗**在确定性
    超时后主动宣布本轮失败（记录挂断阶段、最后收到的心跳/日志序号、未完成的命令），
    不得无限等待、不得把 silent hang 当成通过；驱动脚本有界超时 + 清理残留进程/
    连接，失败保留证据归档到 `real_mechain_test`；只有 SPDB 链路崩坏等无可救药、
    不可挽回的情况才允许停下；
  - 除上述不可挽回情形外，一切可力挽狂澜的问题（panic、数据不符、计数不对账、
    唤醒丢失、泄漏等）都要继续分析修复并推进到底。
- **判据**：LpVice 真机连续多轮（建议 ≥ 3 轮，含混合压力轮与并发 teardown 轮）全
  完成，且**最终轮次无 PANIC/`panic.reset`、看门狗无挂断超时**；计数器与 swap 存储
  对账一致、数据校验和一致；过程中出现过的 panic 均经 `dev_tools/postmortem` 打捞
  分析并修复回归；实验报告与原始日志归档到 `real_mechain_test`；`swapoff`/TRIM 仍
  不在本刀验收（后续切片）。实机不可用或部署失败时如实记录「阶段 9 未完成」，不
  伪造结果、不把实机原始数据回写 kernel 仓。
- **风险/止损**：实机链路（SSH/SPDB/网卡）异常先停下排查，不带病压测；出现
  PANIC/UAF 保存现场证据到 `real_mechain_test` 后回退到阶段 8 状态重审。

> 阶段 9 当前状态（2026-12-22 复核）：**进行中，未验收**。kernel 已提交 5 个阶段 9
> 相关 commit（`d3daf375`/`b5322728`/`97f38dcb`/`0b1dafc5`/`a16d22d9`）；实机第 1 轮
> 已真实换出/换入且数据校验通过，但清理后 `swapped_chunks=5180` 断言失败，驱动异常
> 路径未 reset/拉日志；`Panic_5H9` 根因尚未书面定论。阶段 9 已按
> `Docs/vfs/vfs_0.2.3_phase9_lpvice_draft.md` 升格为独立阶段（9A–9F），由 PM 指挥、
> 人类监制逐轮放行，编码/测试/复核分属不同 subagent 会话；另已拍板新增
> 「inode 销毁公共不变量」（声明于 `src/include/vfs/vfs_types.h`，工作包见
> 阶段 9 草案 §2 9C-不变量）。9C 根治已提交 `0a58f933`；9B-O 可观测性已提交
> `3fe4b098`；9B-2（`utlb_invalidate` deadline）根因修复已提交 `c570c21c` 且
> KVM A/B 0/9 panic（老 2/9），但 9B-1 运行期数据损坏、实机第一路异常与 9E 验收
> 仍未完成。**新接手 PM 请先读交接文档
> `Docs/vfs/vfs_0.2.3_phase9_handoff_draft.md`**。证据与机器事实只落 `real_mechain_test`。

### swapoff 切片（2026-12-29 加塞；已验收 PASS）

> 依据：`/tmp/opencode/swapoff-FROZEN.md`（PM 冻结约束，含 §3.5 LpVice 最终验收硬要求）
> 与 `Docs/MemoryManagement/swap_engine.md` §6/§7、`swap_design_draft.md` §10.2。
> 宿主/TCG/KVM/LpVice 结果已回填；证据索引见 `vfs_stability_ledger_draft.md` §5.6。

- **范围（只做 swapoff）**：
  - 引擎 `swap_storage_t::swapoff()`：Phase 0–6 全量排干（冻结/排干 inflight、存活树
    扫描 + `chunk_dma_begin(swapped)` latch、`in_storage_chunks_` 快照后一次性 plan/
    held_hosts/私有 batch bio 分配、FPA exact 全量预分配失败整体回滚、按小批私有 bio
    submit/wait 不占 `io_pool`、全部成功 deferred commit、槽/计数对账后摘
    `global_swap_storages`、等 `lookup_refs_ == 0`、注销 gendisk window、释放资源）；
    失败 Phase 0–5 全量回滚，chunk/槽/`real_address`/vm_stat 零变化、可重试。
  - VFS/bdev/kshell：`inode_ops` 末尾追加 `swapoff`；`vfs_swapoff` 与 `vfs_swapon`
    同锁口径；bdev 回调校验 + `g_bdev_table_lock` 短保护 `swap_storage/swapoff_busy`
    并在锁外 `stg->swapoff()`/`delete stg`；`bdev_unregister` busy 增加二者；
    kshell `swapoff <path>`（成功 `swapoff: <path>: disabled`，失败 errno_name）。
  - 并发修补：`ummu_host_wait_page_ready` 冻结查询/`-EBUSY` 重查不睡眠；tmpfs
    `truncate`/`punch_hole` 对非 RESIDENT busy 线程态锁外等待重试；sweep 遇 busy
    延迟退休；锁档案 `Docs/LockDiscipline.md` 同 commit 同步（UMMU 0.2.3 swapoff 行
    与相关锁表）。
- **明确不做**：TRIM/discard（不调 discard/write_zeroes、不清零 Linux/8B 头，保留
  `mkswap` 内容）、OOM-killer、用户态 syscall/UABI（不新增 `SPARROW_NR_*`/不动
  `usercall_abi.h`/`syscall.cpp`）、多 area 策略、swapfile over RavenFS、多 kswapd、
  `/proc`、RavenFS/tmpfs 普通文件 swapon。
- **验收轮次（最终必须上 LpVice 实体机；前置：宿主+TCG+KVM 全绿 + PM 最终构建）**：
  1. 宿主/TCG/KVM：引擎全量排干成功/失败注入回滚（FPA/I/O/EBUSY）、全量预分配与
     deferred commit、swapoff 访问数据校验、`swapstat active=0`/`swapcheck ok=1` 且
     active_storages=0 全零/SwapTotal/Free 归零/pswpin 增量符合、并发 fault/teardown
     与再 swapon 复用；宿主 `run_swapoff_host` 1643/0、全量宿主 39/39 全绿；
     TCG 14/14 `RESULT=PASS ACCEL=tcg`、KVM 16/16 `RESULT=PASS ACCEL=kvm`、
     `tcg-trace` `BOOT_OK/REASON=MATCH`（证据 `/tmp/opencode/swapoff-{tcg-final,kvm-final,trace-final}`），
     **已通过**。
  2. LpVice 实体机（人类监制放行/可人工复位；沿用既有 Linux swap 分区，不 mkswap/
     不重建/不做 TRIM）：
     - 镜像经机器 profile 管线
       `real_mechain_test/scripts/build_sparrow_image.sh lpvice` →
       `scripts/deploy_sparrow_esp.sh lpvice --apply`；
     - 驱动/配置/自测落 `real_mechain_test`：
       `scripts/lpvice_swapoff_accept.py`、`scripts/test_lpvice_swapoff_selftest.py`、
       `machines/lpvice/swapoff_accept.json`（复用 phase9 的 SPDB/kshell/看门狗/
       失败分类/reset 回 Linux/证据框架；机器事实只在 real 仓）；
     - 轮次：swapon → swap_islands 制造 SWAPPED（anon/tmpfs shared/private CoW +
       borrow/churn/exit/kill 并发 teardown）→ 记录 swapstat/swapcheck/vmstat/meminfo
       → `swapoff <path>` → wait 岛校验全部数据校验和一致 → swapstat active=0 /
       swapcheck ok=1 全零 / SwapTotal/SwapFree 归零 / pswpin 增量符合 → cleanup 后
       残留归属（`ummu stat` unlinked_inodes=0）→ reuse profile 再 swapon→换出→swapoff；
       全程无 PANIC/看门狗超时；回 Linux 后 swap 头页首 4K sha256 前后一致；
     - 失败分类/退出码：0 PASS；2 FAIL_ASSERT/FAIL_RESIDUAL；3 WATCHDOG_TIMEOUT/
       SPDB_LOST；4 ENV_FAIL；42 PANIC_DETECTED（保留 vmcore/日志先归档再修）；
     - LpVice 轮次结果：**全部 PASS（人类监制逐轮放行）**——mixed（peak
       swapped_chunks=2427/pswpin_delta=3043/swapoff 0.09s）、kill_teardown
       （5514/7867/0.54s）、reuse 两 cycle（c1 4871/6531/0.26s，c2 434/434/0.01s）；
       三轮 swapstat active=0、swapcheck ok=1 全零、数据校验一致、无 PANIC/vmcore、
       回 Linux 后 swap 头页 sha256 前后一致；证据目录（仅 real 仓）
       `logs/raw/20261229-200936_lpvice_phase9_swap`、
       `logs/raw/20261229-201211_lpvice_phase9_swap`、
       `logs/raw/20261229-201735_lpvice_phase9_swap`；驱动脱机自测 `SELFTEST tests=14 failed=0`。
- **状态**：**已验收 PASS（2026-12-29）**。实现与测试已汇总；阶段 9 既有历史记录
  保持不变（其「`swapoff`/TRIM 不在本刀」是阶段 9 当时边界）；本切片验收单独列账，
  不改写阶段 9 历史。

---

## 4. 测试与判据策略（应对“耦合高、宿主难单测”）

1. **先宿主化纯逻辑/引擎**：`chunk.h`、`swap.hpp` 编码、`swap_alloc_engine` + 真实
   `BCB_fnd_V5`、`swap.cpp` + fake disk/FPA 替身、树/rmap 编排（假 AS）、`mem_wiring`
   公共 helper 均可宿主 L0/L1 验证；不把“无法宿主化”当借口跳过可测部分。
2. **运行期只验证真耦合**：真实页表 A/D、TLB shootdown ACK、调度器睡眠唤醒、多核 FPA
   水位、进程 teardown/多岛、`swapon` 入口与 `meminfo`。用 kthread/kshell 探针脚本 +
   TCG 冒烟 + KVM 压力；失败注入放 L1 假盘，真实设备错误不硬造。
3. **可观测不变量先于压力**：实现一个只读对账检查（槽位图/`free_slots`/`in_storage_chunks_`/
   out-standing 帧/池占用/计数），kshell 可触发；每次失败注入后断言「状态零变化 + 资源
   零泄漏 + 可重试成功」。
4. **确定性并发测试**：fake disk gate / barrier，不靠 sleep 赌时序；测试有界超时与清理。
5. **既有断言同步更新**：tmpfs h4E2/h3E、bdev `evict`/`bdevstat`、writeback `kOnDma`
   迁移相关测试必须随实现同 commit 更新，不允许旧断言静默失效。
6. **锁纪律门禁**：任何锁新增/换类型/保护对象/锁序变化必须同 commit 更新
   `Docs/LockDiscipline.md`（宪法 §3.3）；新代码过 `hygiene-check` / `fpu-vector-check`。
7. **碎片化多 interval swap 夹具（2026-12-22 设计方细化）**：TCG/KVM 与宿主测试统一
   构造「大 bdev 区域故意切碎打乱」的多 interval swap 镜像，模拟文件型碎片化 swap；
   覆盖跨区间拆 bio、区间排序/映射、重叠检查不合并、槽归还，并作为阶段 3/5/8 默认
   压力夹具。实机阶段 9 复用 LpVice 既有 Linux swap 分区（8G `[SWAP]`），机器事实
   只落 `real_mechain_test`。

---

## 5. 风险与止损

| 风险 | 止损 |
|---|---|
| 映射页 unmap-first 与多岛 teardown 竞态导致 UAF / 向已释放 AS 发 IPI | 阶段 6 前必须先完成 R1 协议；锁序/引用版本复核走查；假 AS + barrier 测试覆盖；出现 stale `binding`/`AS` 立即停机重审 |
| 回收路径堆分配 / `kblk::bio` 分片堆分配导致自噬或递归 | 阶段 3 先做 R6 验证；宿主 L1 统计 `operator new`；`swap_io_pool` 耗尽返回 `-EBUSY`/`-ENOMEM` 不降级临时分配 |
| `host.lock`/`storage.lock`/队列锁/`vm.lock` 嵌套死锁 | 锁序写入 `LockDiscipline.md` 后再写代码；强制「host.lock 不与 storage.lock/page_wait 嵌套」「IF=0 不睡/不做 FPA/kblk」 |
| 源页被 borrowed alias 映射时换出导致悬空 alias PTE | 只跳过 BORROWED 别名记录本身；被借用源页最后尝试且换出前走 borrow 失效/退休路径；无解除协议不换出 |
| 水位/kswapd 唤醒丢失或 `block_if_equal` 永久睡眠 | R4 先定可靠低水位事件源；禁止超时轮询缺席；TCG/KVM 多轮唤醒测试 |
| 文档口径漂移（旧 gap survey/content_tree 的 `SWAP_IN`/`swap_area`/跳过映射页） | 每阶段同 commit 同步对应 draft；以 `swap_design_draft`/`swap_engine`/本规划为准 |
| 原型 `swapoff`/TRIM/swapfile/多 area 抢占本刀 | 硬边界：本刀只做上述阶段 0–8；`swapoff` 与 TRIM 只保留契约不验收 |

---

## 6. 参考

- `Docs/MemoryManagement/swap_design_draft.md`（机制层：状态机、回收策略、A/D、预算）
- `Docs/MemoryManagement/swap_engine.md`（引擎层：storage/interval/bio/两阶段 I/O/锁/errno）
- `Docs/MemoryManagement/swap_engine_test_draft.md`（L0/L1/L2 测试矩阵与夹具）
- `Docs/MemoryManagement/content_tree_draft.md`（页元数据真值、C1–C11、§9）
- `Docs/vfs/vfs_0.2.3_gap_survey_draft.md`（代码现状调研；部分旧待拍板已作废）
- `Docs/vfs/vfs_0_2_draft.md` §5.5 / §10 / §11 / §14（切片/验收/版本边界）
- `Docs/vfs/vfs_0.2.2.5_bdev_inode_draft.md`（bdev 数据面与既有契约）
- `Docs/LockDiscipline.md`（锁序，任何锁改动同 commit 同步）
- `Docs/CONSTITUTION.md` §2.5 / §3.2 / §3.3 / §7.4 / §7.8 / §9
- 代码：`src/include/ummu/{chunk.h,swap.hpp,content_tree.h,host.h,ummu.h}`、
  `src/ummu/ummu.cpp`、`src/vfs/writeback.cpp`、`src/vfs/{inode_host.cpp,private_file*.cpp}`、
  `src/fs/tmpfs/pages.cpp`、`src/fs/bdev/bdev_host.cpp`、
  `src/include/memory/FreePagesAllocator.h`、`src/include/block_device.hpp`、
  `src/include/Scheduler/wait_queue.h`、`src/scheduler/kthread_core.cpp`
- 测试入口：`tests/host/`、`scripts/kshell/`、`scripts/run/run-ci.sh`、
  `scripts/run/tcg-trace.sh`、`scripts/run/human_launch.sh`、`dev_tools/hygiene-check/`
