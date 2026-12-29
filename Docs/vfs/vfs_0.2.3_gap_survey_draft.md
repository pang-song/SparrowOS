# VFS 0.2.3（内存压力与回收）— 从 0.2.2.5 现状到切片的代码/机制缺口调研（草案）

> 草案 — 2026-12-21 重写（覆盖式；替代 2026-12-18 初版调研）。
> **这是 draft，不是契约；只是现状调研，不是施工授权。**
>
> 2026-12-21 后续：设计已由 `swap_design_draft.md` / `swap_engine.md` 收口，施工规划见
> `vfs_0.2.3_execution_plan_draft.md`。本文中旧待拍板/旧命名（`SWAP_IN` state、`swap_area`/
> `swap_space`、是否写 swap 头、首版 `map_count>0` 跳过、源页 `borrow_count>0` 跳过等）已被
> 后续拍板覆盖——**映射页（`map_count>0`）照样必须回收，唯一跳过 `state==BORROWED` 的别名
> 记录本身；被借用源页 `borrow_count>0` 最后尝试 swapout**。以 swap 设计与执行规划为准。
> 未过编译 / 未过测试 / 未冷却；设计方一句话即可覆盖。本次为纯文档重写，未改代码，也未因本文重跑验证。
>
> 2026-12-22 阶段 4 状态补记：G7（释放分派缺 SWAPPED/busy 归槽）已落统一
> `ummu_chunk_release`/`ummu_chunk_release_wait`（tmpfs/private/bdev/pure/sweep/
> teardown 接线）；G14 的 `swapon` 运行期入口已落 VFS `inode_ops::swapon` +
> `vfs_swapon` + bdev Linux swap 防呆 + gendisk claim + kshell `swapon`/`swapstat`
> （`swapoff` 运行期入口与自动回收仍在后续阶段）。G4 换入、G8/G9 回收驱动、
> G10 全局计数器等仍未落。
>
> 2026-12-22 阶段 5/6 状态补记：G4/G5/G13/G16 的多 AS/多岛部分已落——阶段5 宿主
> `mem_wiring` + 被动换入 + unmap-first/借用源最后回收；阶段6 R1 `bind_id`/AS 回收
> 引用保活 + teardown drain、先 latch 后 unmap-first、借用 alias gate+latch、共享
> tmpfs 单 latch page_wait 并发换入。G10 全局水位/计数器、kswapd 自动回收、swapoff
> 运行期入口仍留阶段 7+；旧 G4/G5 中「单 AS 跳过映射页」口径已作废，以
> swap_design_draft/执行规划为准。
>
> 2026-12-22 阶段 7 状态补记（R4/R5）：G8 架构无关 kswapd（惰性启动、树快照
> 保活、全局缺口预算/轮转/空转跳过/高水位停）、G9 的 FPA 原子 free_pages +
> low/high 水位配置/压力等待、G10 的 `vm_stat` 单一真相计数器与 `meminfo` VM 段 /
> `vmstat` / `swapcheck` 对账均已落；`swap_design_draft`/`swap_engine`/content_tree
> 同步接口口径。`swapoff` 运行期入口与 TRIM 仍不在本刀（按规划边界保留契约）。
>
> 2026-12-22 阶段 8 状态补记（硬化与验收）：`phase8_stress_host_test` 与运行期
> `swapstress` 覆盖混合压力（碎片化多 interval swap 夹具）、槽耗尽边界保持
> RESIDENT/无半换出/恢复、借用源页最后回收、共享 tmpfs 多岛+teardown 并发、
> 多核写读 vs 持续换出/换入；`swapcheck` 每轮对账通过，TCG/KVM 压力全绿，前序
> 宿主单测全绿。顺带修复 kswapd 收缩周期 mid-bucket 游标漏扫新发布宿主
> （`49bf0125`）与 kswapdtest 自锁/临时水位未先恢复。fire-and-forget shootdown
> 破坏性反证按隔离边界延后；`swapoff`/TRIM 当时不在本刀，阶段 9 实机未开始。
> 逐项验收证据见 `Docs/vfs/vfs_stability_ledger_draft.md` §5。
>
> 2026-12-29 swapoff 切片状态补记（已实现并验收 PASS）：G7/G14 的
> `swapoff` 全量排干已按 `swap_engine.md` §6 Phase 0–6 接入——引擎
> `swap_storage_t::swapoff()` 冻结/存活树 latch 扫描/FPA exact 预分配/
> 私有 batch bio/deferred commit/槽与计数对账/摘表等 `lookup_refs_` 归零/注销
> gendisk 窗口；VFS 新增 `vfs_swapoff` + `inode_ops::swapoff` 末尾追加，bdev
> 回调经 `g_bdev_table_lock` 短保护 `swap_storage/swapoff_busy`，kshell 新增
> `swapoff <path>`（成功输出 `swapoff: <path>: disabled`）；`ummu_host_wait_page_ready`
> 冻结查询/-EBUSY 重查、tmpfs truncate/punch 的 busy 锁外等待、sweep 延迟退休等
> 并发修补同步落地；锁档案见 `Docs/LockDiscipline.md` UMMU 0.2.3 swapoff 行。
> **范围边界不变**：不做 TRIM/discard、不清零 Linux 头或槽 0 8B 引擎头、不新增
> UABI/syscall。**最终验收包含 LpVice 实体机**（`/tmp/opencode/swapoff-FROZEN.md`
> §3.5）：宿主/TCG/KVM 证据与 LpVice 轮次证据均由测试组/PM 回填到
> `vfs_stability_ledger_draft.md` §5.6 与 `vfs_0.2.3_execution_plan_draft.md`
> 「swapoff 切片」节；本文不宣称未跑出的结果。TRIM/discard 仍明确延后。
>
> 基准：`HEAD` = `86d75ea7`（2026-12-21，已含 0.2.2.5 S1–S5 与其后的顶层整改、群岛式多进程、
> 调用号去 class 位、错误语言负 errno 迁移、kthread ABI 去架构绑定，以及 12-21 两份回收设计增补）。
>
> 设计真值（仍为 draft，按需复核）：
> - `Docs/vfs/vfs_0_2_draft.md` §5.5 / §10 / §11 / §13 / §14（切片与验收；OOM 已移出 0.2）
> - `Docs/MemoryManagement/swap_design_draft.md`（12-21 增补：每树 `reclaim_policy`、`mem_wiring`、
>   全局水线/预算/OOSwap 语义、`private_file_t` BORROWED 跳过）
> - `Docs/MemoryManagement/content_tree_draft.md` §3 / §5 / §8 / §9 / §14（12-21 同步）
> - `Docs/MemoryManagement/chunk_layout_deself_flags_draft.md`（chunk 布局/状态位）
> - `Docs/LockDiscipline.md`（锁序；0.2.3 任何锁改动必须在同 commit 同步）
> - `Docs/CONSTITUTION.md` §3.2（负 errno）、§9（调用号分区与版本纪律）
>
> 关联：
> - `Docs/vfs/vfs_0.2.2.5_bdev_inode_draft.md`（0.2.2.5 契约与 S1–S4 验证记录）
> - `Docs/vfs/vfs_0.2.2_tmpfs_mmap.md`（0.2.2 mmap / borrow / CoW 已落地事实）
> - `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`（群岛式多进程）
> - `Docs/SparrowOS_user_call/syscall_nr_class_table_draft.md`（调用号去 class 位）
> - `Docs/Sched/kthread_abi_wrapper_contract_draft.md`（kthread ABI wrapper / 架构无关业务层）
> - `Docs/error_handling_errno_refactor_draft.md`（负 errno 错误语言迁移）
> - `Docs/CICD/vm_resources_req.md`（机器资源、A 盘 GPT 布局与 CI 入口）

---

## 0. 一句话

**0.2.2.5 已把「回写/驱逐的通用状态机 + bdev 宿主 + PTE 脏位扫描」建好；但 0.2.3 的另一半——
「树级回收策略/入口（`reclaim_policy` + `mem_wiring`）、全局水线与 kswapd、swap 后端与槽状态机、
anon/tmpfs/private 换出与被动换入、以及共享 tmpfs 在多岛并发下的映射失效安全」——在 HEAD 代码里仍几乎全部为零。**
现有唯一有 `sync/evict` 的宿主是 bdev；`evict` 仍假定调用方先撤映射（`msync(MS_INVALIDATE)`），
不能直接给 kswapd 用。

此外，从初版调研（2026-12-18）到本次重写之间，**工程基线发生了五项必须吸收的变化**，它们改变了
0.2.3 的并发前提、接口/错误口径、代码落点与测试入口——本文先把这五项列清，再展开缺口。

---

## 1. 本次重写吸收的五项基线变化（与 0.2.3 的关系）

| 变化 | HEAD 事实（代码/文档） | 对 0.2.3 调研与施工的约束 |
|---|---|---|
| **群岛式多进程** | kshell 已落 `run / wait / procs / logs / kill` 与 `env/setenv/unsetenv`（`src/user/kshell_proc_commands.cpp`）；全局进程登记树 `process_registry`（`src/scheduler/process_registry.cpp`，`process_registry_lock` 叶锁）；PCB 持 `pid/proc_flags/path/launch_us`、线程链、`view/cwd/image_inode`、`mem`（每进程 `mem_obs`）；`PROC_FLAG_KSH_SPAWNED` 与 `kill_pending`；per-tid stdio `/stdout.<tid>.txt`；`creat_user_process_exec` + Linux 初始栈 argv/envp/auxv；所有岛共享同一 kshell view / tmpfs 根 | 0.2.3 不再假设「单用户进程/单 AddressSpace」：同一 tmpfs inode 的 `content_tree` 可被多个岛的 AddressSpace/多个内核线程同时映射（`MAP_SHARED` 跨进程可见，已由 tmpfs file-backed mmap 提供）。kswapd 的 rmap 收集、unmap-first、TLB shootdown、宿主/树生命周期、teardown 竞态都必须按 **多 AS、多进程、异步回收** 设计。压力测试可用多个 `run` 岛并行施压，岛内/岛间同步只能依赖现有文件/信号机制（跨进程 futex 的 `FUTEX_SHARED` 仍是将来项，不是可用依赖）。每进程 `mem_obs` 只是观测账本，不是全局页/swap 计数器。OOM-killer 仍在 0.4。 |
| **nr 外显摘除** | 调用号 `rax` 现在是完整 64 位 nr，**不再携带 class 位**；调用类型由 `src/user/syscall.cpp` 私有 `.rodata` 表按 nr 索引决定（`SPARROW_SYSCALL_CLASS_TABLE_SIZE = 0x2000`，8 KiB，未使用槽填 `SPARROW_SC_RSVD=3`）；`x64_standard_context_v2` 入口统一查表分流；`LINUX_NR_* <= 0x1000`、`SPARROW_NR_* > 0x1000`；`SPARROW_SYSCALL_CLASS_SHIFT` / `SPARROW_RAX_*` 等旧编码常量与别名已删；用户态 shim 使用新常量 | 0.2.3 若只加 kshell `swapon` 类命令，不占 UABI 号、不动版本号。若将来增加 `swapon/swapoff` syscall：必须按宪法 §9 用 `SPARROW_NR_*`（`> 0x1000`），同时写入 `src/include/abi/usercall_abi.h` + `src/user/syscall.cpp` 的 8K 私有 class 表和入口表（建议 class 1 SHADOW 或按实际阻塞语义定），用户态 shim 同步；不得再编码 class 位，也不得把新 nr 放进 Linux 兼容区。 |
| **顶层结构改制** | `BCB_fnd_V5.cpp` / `vm_interval_pages.cpp` 已迁入 `src/memory/`；BCB 头仍在 `src/include/memory/BCB_fnd_V5.h`；kshell 进程命令在 `src/user/kshell_proc_commands.cpp`，VFS 命令/cwd 在 `src/vfs/`，进程登记/收尸在 `src/scheduler/`；`private_file` 拆成 `src/vfs/private_file{,_load,_borrow,_cow,_premap}.cpp` + `private_file_internal.h`；kthread x64 wrapper 在 `src/arch/x86_64/Interrupts/kthread_abi_x64.cpp`、通用核心在 `src/scheduler/kthread_core.cpp` / `kthread_interfaces.cpp`；统一构建树 `build/kernel/`、发布 `out/`；测试脚本入口收敛到 `scripts/run/{run-ci,tcg-trace,human_launch}.sh`，宿主单测在 `tests/host/`，运行期 SCRIPT `.txt` 在 `scripts/kshell/`，`dev_tools/` 为开发/取证工具 | 本文所有路径已按 HEAD 重写。旧入口不能继续引用：`dev_tools/kshell-ci/run-script.sh`、旧 `.tmt` 驱动（2026-12-19 已退役）、旧 `src/utils/` 下的内存/进程/ VFS 命令路径均不是当前入口。0.2.3 的压力测试脚本应落在新的 `scripts/kshell/` + `scripts/run/run-ci.sh --cmd ...` 口径（或按新增验收约定扩展入口），不得在旧路径上复活脚本。 |
| **uabi / kthread_abi 去架构绑定** | 2026-12-21 `60eabab8` 落地：`src/include/Scheduler/kthread_abi.h` 只保留架构无关入口；`src/include/arch/x86_64/abi/kthread_abi_x64.h` + `src/arch/x86_64/Interrupts/kthread_abi_x64.cpp` 承接 `x64_standard_context_v2`/中断帧相关 wrapper；`src/scheduler/kthread_core.cpp` 为无 `pt_regs` 参数的业务核心。`block_if_equal`（指针版/带 tag 版/单槽版）与 `task_wait_queue` 已存在；kthread 表调用号冻结（1/3/5/6 留空不复用） | kswapd 的创建/睡眠/事件等待必须走 `creat_kthread`、`kthread_sleep_hres`、`task_wait_queue`/`block_if_equal*` 等架构无关接口；业务层不得出现 `x64_standard_context_v2` / `pt_regs` / 帧寄存器解参。需要新 kthread ABI 槽位时必须按 `kthread_abi_wrapper_contract_draft.md` 分成 x64 wrapper 与架构无关 core，更不能把等待语义塞进 `host.lock`。页等待队列不能依赖中断帧返回路径。 |
| **KURD 斩杀 / 负 errno 收口** | 旧 KURD / `OS_*` / 64 位错误描述符体系已删除（`Docs/ModuleErrorTree.md`、`error_code_struct_doc.txt` 已移除，`dev_tools/hygiene-check` 设防回潮门禁）；成熟接口统一 `int`：`0` 成功 / 负标准 errno；契约写在各头文件注释（如 `src/include/ummu/host.h`、`ummu.h`、`vfs/writeback.h`）；错误细节在源点 `printk`，不再造错误码。`usercall_abi.h` 既有 `E*_V` 常量仅为冻结 UABI 兼容保留，内核新代码用 `<cerrno>` 的标准 `E*` | 0.2.3 所有新增/修改接口（`swap_space`/`swap_area`、`mem_wiring`、`swap-in`、水位/回收控制、`meminfo` 扩展）必须声明完整负 errno 契约；不得新增 `OS_*`/KURD 树/自造错误码，不得 `return -1`；页未 backing（原 `PAGE_NOT_BACKED`）语义今已归并进 `-EFAULT`，tmpfs 非驻留返回 `-EIO` 等是当前实现事实（见 G4），新 swap-in 的错误集合需重新拍板并在调用点收敛。 |

> 这五项是本次重写的上下文，不是新增 0.2.3 范围。0.2.3 仍只做「内存压力与回收」；但缺口的
> 描述、锁序、路径和验收载体都必须按当前 HEAD 表述。

---

## 2. 0.2.2.5 已具备的地基（复用项，不重做）

| 能力 | 当前代码真值（HEAD） | 0.2.3 能否直接用 |
|---|---|---|
| chunk 元数据字与生命周期字段 | `src/include/ummu/chunk.h`：`raw_meta` 64 位访问器 `order[0:5]` / `state[6:11]` / `flags[12:23]`，保留位恒 0；`sizeof(chunk)==32` 有 `static_assert`；字段 `real_address/map_count/pin_count/borrow_count`；`chunk_borrow_source`、`chunk_phys_base`、`chunk_map_count_add/sub` | 可扩展 state/flags 与槽 helper，但布局不能靠加字段破坏 32B；`borrow_count` 已占位用于借用保护；状态编号 `borrowed=3` 与 swap 草案的 `SWAP_IN` 冲突未解决 |
| 页索引与全局存活链 | `content_tree` 内联在所有宿主（`offsetof(T, host)==0`、tree 紧跟 host）；`pages` 是 `page_index_t`（`Ktemplats::XArray<chunk>`，键单位 4 KiB 页号，存 `chunk*`）；`ummu.cpp` 全局分桶存活链，默认 64 shard，boot.cfg `ummu.tree.shards` 可调；`ummu_tree_registry_count/shards`、`ummu_content_tree_publish/unpublish` | 有统一树容器和分片注册表，但**只有计数/分片查询，没有遍历快照 API**；`nr_chunks` 注释「H1-a 暂不维护」；无等待队列、无 `reclaim_policy`、无候选/游标字段 |
| host 生命周期与共享反查 | `content_host_t` 是具体宿主偏移 0 的头子对象；host 内联 tree；`host.refcount` 归零后锁外调用 `ops->release`；`binding_t` 挂在 interval 的 `by_vma` 与 host 的 `rmap`；`pure_mem_t`/`private_file_t` 的 host 0 后拒绝 `ummu_host_get` 回升，INODE/BLOCK 宿主 0 为活态允许绑定 | 释放钩子框架可用；但 `ops->release` 目前只处理 RESIDENT/BORROWED，缺 SWAPPED/SWAP_IN/SWAPOUT 分支；kswapd 需要 host 引用/树遍历的保活协议 |
| `content_host_ops` 当前表 | `src/include/ummu/host.h`：必填 `chunk_load_or_found/release/range_ok`；末尾可选 `range_page_ok`、`chunk_lookup_resident`、`chunk_load_or_found_ro`、`retire_borrowed`、`chunk_cow_break`、`borrow_map_commit`、`note_writable_map`、`sync`、`evict`。语义均为负 errno，成功 get-or-fill+pin；**没有 `mem_wiring`** | `sync` 可作回写机制；`evict` 只是单 chunk 回收原型（仅 bdev 实现），12-21 已拍板不再作为 kswapd 树级入口；需要新增 `mem_wiring`（或等价树级入口）并收口旧 `evict` |
| 借用/私有 CoW 生命周期（S3a/S3b/S4） | `private_file_t` 的 BORROWED alias：只读借用创建 `borrow_count++`、`chunk_cow_break` 写时转 owned、`retire_borrowed` 延迟退休、`borrow_map_commit` 两段式提交；源 inode 释放/truncate/punch 检查 `borrow_count>0 || pin_count>0` 跳过；`inode_t::i_borrow_hold` 闸门；G1–G13 的 bind/hold 锁序已入 `LockDiscipline.md` | 换出/回收路径必须复用这些保护：`private_file_t` 的 BORROWED alias 不得换出/释放；源 inode chunk `borrow_count>0` 时不得换出/释放；回收前必须检查 `pin_count`/`borrow_count`/`map_count` |
| 通用回写 / 驱逐驱动 | `src/vfs/writeback.cpp`：`vfs_host_writeback_range`（PTE D 扫描 → `kDirty` 快照 → `sync` → 清 `kWriteback`/恢复失败）；`vfs_host_evict_chunk`（脏页先 sync 再 drop，干净页摘树 + 锁外 FPA free；busy/BORROWED 拒绝）；`vfs_host_msync_range`（`MS_INVALIDATE` 先 `ummu_host_unmap_range` 再逐 chunk evict）；`vfs_host_note_writable_range` | file 页回写驱动可复用；`evict` 缺「映射未撤先拒/先 unmap」与 `map_count` 检查（G5）；anon 换出不是这套 drop 语义（见 G3/G4） |
| PTE D 位扫描与 TLB 失效 | `ummu_mark_dirty_from_ptes` + `AddressSpace::scan_clear_pte_dirty` + `invalidate_low_half_range`；`ummu_host_unmap_range` / `ummu_host_unmap_range_filtered`（ALL/BORROWED/OWNED）两段式：host.lock 只快照 → 放锁 → AS 清 PTE/TLB → 回锁扣 `map_count` | 可复用；要求线程态 IF=1、不持 IF=0 自旋锁、不持 `host.lock/i_lock/vm.lock` 调 AS；**当前 `ummu_host_unmap_range_filtered` 明确不处理并发 munmap 删 binding 的极端竞争**（G13/G16） |
| bdev 宿主完整数据面 + `sync/evict` | `src/fs/bdev/bdev_host.cpp`：`bdev_host_chunk_load_or_found`（复用 `vfs_inode_host_page_load_or_found`）、`bdev_host_sync`（kblk 写整页/末页截短）、`bdev_host_evict`（调 `vfs_host_evict_chunk` 并计 `bdev_stats`）、`note_writable_map` 置 `kDirty/kAccessed`；`src/fs/bdev/bdev_registry.cpp` 有 `g_bdev_table_lock` 与 `bdev_get_stats`（`dirty_chunks`、`writeback_*`、`evict_*` 等）；kshell `bdevstat` 输出这些键 | 数据面与统计可作 file 页回收基准；但 bdev `evict` 仍缺映射前置（G5），`bdevstat` 不覆盖 tmpfs/anon/private，且无 `mem_wiring`/`reclaim_policy` |
| 块层同步读写窗口 | `src/include/block_device.hpp`：`kblk::block_device` 窗口（`read/write`、LBA 单位 = logical_block_size、`pbuf_t{pbase,size}`、`bio` 同步 `submit/wait`、未分片 piece 内联、分片才堆分配）；`gendisk::open_window`；`src/fs/bdev/bdev_devnodes.cpp` 建 `/dev/nvmexny` 与 GPT 分区 `/dev/nvmexnypz`；`src/block/block_kshell_commands.cpp` 的 `blk swap` / `blk wt` 能读/校验 Linux swap 头并做写回读自校验 | 可作原盘 swap 后端窗口；一个 4K 页用 `pbuf` 直写（chunk `real_address` 对齐）；`blk swap`/`blk wt` 只是 kshell 探针/测试，**不是**内核 swap 子系统，也没有 `swapon` 登记 |
| GPT 分区与 `/dev` 夹具 | `src/block/gpt.*` 读 GPT；`bdev_register_window` 注册分区窗口；kernel NORMAL 路径 `bdev_create_dev_nodes()` 建静态块节点（不导出 GPT GUID、不做热插拔） | 可提供 swap 窗口/节点来源；但没有 swap 用途登记、窗口占用/alias 校验；boot.cfg 无 swap 键，机器 A 盘 p3 布局仅在 `configs/vm_machine.cfg.default` 注释与 `Docs/CICD/vm_resources_req.md` 记载 |
| BCB_fnd_V5 / FPA | `src/memory/BCB_fnd_V5.cpp`、`src/include/memory/BCB_fnd_V5.h`；FPA 默认底座 `BCB_fnd_V5 fnd`，支持 exact alloc/free、per-BCB `free_bytes()`、`get_total_budget_bytes()`、`get_free_bytes()`（无锁近似，注释声明启动期单核才有意义）、`get_fpa_stats`；负 errno 契约 | 可做 `swap_space` 内核；但无 `swap_space`/`swap_area` 外层包装，无槽分配/归还 wrapper 护栏；FPA 无低/高水位配置与 kswapd 唤醒 |
| 可睡眠原语 / 等待队列 / 内核线程 | `task_wait_queue`（侵入式双向链 + spinlock，`lock > task_lock > sched_lock`）；`block_if_equal` / `block_if_equal_tagged` / `block_if_equal_slot`（`enable_interrupt_guard`、无超时兜底）；`kmutex/krwlock/ksemaphore`；`kthread_sleep_hres`、`creat_kthread`；`kthread_ymir` 在 NORMAL 路径 spawn kshell/各交付线程；`src/scheduler/kthread_core.cpp` 架构无关业务 | 可建 kswapd 与页等待；但 `content_tree` 没有 page_wait 字段，等待队列尚未挂到页树；`task_wait_queue` 的「判谓词+入队同一临界区」与唤醒两段式必须纳入锁序；kthread 表无 `WAIT` 实现（槽 3 为空） |
| 用户态页失效两阶段 | `AddressSpace::lock` 叶锁；`disable_low_half_vm_interval`/`enable_low_half_vm_interval`/`protect_low_half_range`；`invalidate_low_half_range` 做本地 INVLPG + 目标核定向 IPI 等 ACK；`scan_clear_pte_dirty` 两段式清 D → 失效；`utlb_invalidate_ipis` 按 AS PCID 定向；`tlbstat` 观测 | 换出 unmap-first 必须复用；要求 kswapd 线程态 IF=1、不持 IF=0 自旋锁；`#PF`/中断/panic 路径禁止调 shootdown（TLB v4 R1/R3） |
| 进程/地址空间与观测 | `process` 持 `as`（AddressSpace）、`vm`（process_vm_table）、`image_inode`、`view/cwd/fds`、`mem`（`anon_pages_cur/peak/total/freed`）；`release_user_process` → `process_release_resources` 逐段撤 PTE → `ummu_interval_teardown` → 释放 AS/PCB；`proc_report_obs` 打印每进程账本；`process_registry_lock` 叶锁 | 多岛并发下 teardown 会与 kswapd 竞争同一 host/chunk/AS；每进程 `mem_obs` 不能代替全局页/swap 统计；`ummu_interval_teardown` 的逐段拆除是 release 状态分派的现成入口 |
| 宿主测试与假盘 | `tests/host/kblk_fake_disk.h`（错误/延迟注入）；已有 `bdev_host_test`、`bdev_vfs_host_test`、`bdev_nvme_fixture_host_test`、`tmpfs_host_test`、`vfs_host_test`、`premap_resident_host_test`、`writable_map_hook_host_test`、`s1_host_state_test`、`s3a_borrow_host_test`、`s3b_cow_host_test`、`s4_closeout_host_test`、`kblk_block_device_test(_b)`、`BCB_16g_stress` 等；`tmpfs_host_test` 已有模拟 SWAPPED 状态下「不把槽编码当帧 free、逻辑容量计数」用例（h4E2/h3E） | 可做 swap/回收宿主单测；**尚无 swap 槽/换出换入/等待队列/水位/kswapd 测试**；现有「非驻留返回错误」的测试在换入落地后需同步更新契约断言 |

---

## 3. 缺口总览

> 标 **阻塞** 的项不做就没法进 0.2.3 验收；标 **决策** 的是机制形状未冻结前不能写代码；
> 标 **阻塞（流程/验收）** 的是流程或判绿载体缺口。G1–G15 延续初版编号便于对照，G16 为本次
> 吸收「群岛式多进程」后新增的并发缺口。

| # | 缺口 | 层 / 位置 | 性质 | 影响 |
|---|---|---|---|---|
| **G1** | chunk 状态机缺 `SWAP_IN` 位；`SWAPOUT`/CLOCK 引用位未定；槽编码无编码/解码 helper；`real_address` 在 SWAPPED 下语义未落地 | `src/include/ummu/chunk.h`、`Docs/MemoryManagement/swap_design_draft.md` §4.1/§4.3/§5 | 阻塞（+决策） | 无法表达换入/换出在途与 `BORROWED` 并存；`chunk_phys_base` 等拒绝把槽号当 paddr；`retire` 状态分派无依据 |
| **G2** | `content_tree` 无页等待队列 | `src/include/ummu/content_tree.h` | 阻塞 | `FAULTING / SWAP_IN / SWAPOUT` 等待者只能睡 `host.lock`（禁止）或报错；多岛并发换入/换出必丢唤醒 |
| **G3** | 树级回收入口与策略不存在：`content_tree` 无 `reclaim_policy`，`content_host_ops` 无 `mem_wiring`；anon/tmpfs/private 无 `sync/evict`；bdev 仅有单 chunk `evict` | `src/include/ummu/content_tree.h`、`host.h`、`src/ummu/ummu.cpp`、`src/vfs/inode_host.cpp`、`src/vfs/private_file.cpp`、`src/fs/bdev/bdev_host.cpp` | 阻塞 | kswapd 无法按树/宿主政策统一换出/写回丢弃；旧 `g_inode_host_ops` 仍是全 INODE 共用，policy 无法表达 |
| **G4** | 换入（被动 fault）路径未实现：RESIDENT 以外的 chunk 一律错误；纯匿名慢路径不设 FAULTING；无等待重查 | `src/ummu/ummu.cpp`、`src/fs/tmpfs/pages.cpp`、`src/vfs/inode_host.cpp`、`src/vfs/private_file.cpp` | 阻塞 | 换出后再次访问直接 `-EFAULT`/`-EIO`，无法换回；tmpfs/private 的读写、fallocate、punch 等路径全部受影响 |
| **G5** | 驱逐缺「映射先撤 PTE/TLB」前置；`vfs_host_evict_chunk` 只看 pin/writeback/dirty，不看 `map_count`；`msync(MS_INVALIDATE)` 自带上游 unmap 才安全 | `src/vfs/writeback.cpp`、`src/fs/bdev/bdev_host.cpp::bdev_host_evict`、`src/include/ummu/ummu.h` | 阻塞（安全；首版可先跳过映射页） | kswapd/mem_wiring 直接驱逐已映射页会留下悬空 PTE → UAF；多岛共享同一 tmpfs 页时映射集合更多、失效竞态更重 |
| **G6** | swap 子系统整体不存在：无 `swap_area`/`swap_space`/槽分配归还/槽 I/O/统计/teardown 归还 | 全仓无 `swap*.{h,cpp}` 实现（仅 kshell `blk swap`/`blk wt` 探针与文档） | 阻塞 | 0.2.3 主战场无地基；`SWAPPED` 状态只能靠测试造假 |
| **G7** | `retire_chunk` / 各宿主 release / truncate / punch / sweep 只按 RESIDENT/BORROWED 分支；SWAPPED/SWAP_IN/SWAPOUT 的槽归还与在途等待缺失 | `src/ummu/ummu.cpp`、`src/fs/tmpfs/pages.cpp`、`src/vfs/private_file.cpp`、`src/vfs/private_file_cow.cpp`、`src/fs/bdev/bdev_host.cpp` | 阻塞 | SWAPPED 记录释放会泄漏槽（或误把槽当 paddr）；多宿主重复实现易漂移；teardown/多岛 kill 与回收竞态无统一分派 |
| **G8** | kswapd 不存在：存活链无遍历 API、无候选游标/CLOCK helper、无 kswapd 线程、无宿主 `mem_wiring` 回调调度；`kAccessed` 在 anon/tmpfs/private 无写者 | `src/ummu/ummu.cpp` 分桶注册表、无 kswapd 文件；`src/arch/x86_64/boot/kthread_ymir.cpp`；`src/include/ummu/chunk.h` | 阻塞 | 「压力下回收」没有任何执行体；无压力不调用/预算/让出/空转跳过无处落地 |
| **G9** | 水位与压力触发不存在：FPA 无低/高水位配置与回调；`get_free_bytes` 是无锁近似；`alloc` 失败不尝试回收；`kemalloc` sweeper 是内核堆另一子系统 | `src/include/memory/FreePagesAllocator.h`、`src/memory/FreePagesAllocator.cpp`、`src/memory/kemalloc/sweeper.*`、`configs/boot.cfg.default` | 阻塞 | 不知道何时唤醒/停止 kswapd；无 `target=max(0, high-free)` 与 `budget_pages` 口径；无 swap 容量预算/OOSwap 语义 |
| **G10** | 全局计数器/口径缺失：`meminfo` 仅 FPA/heap/MMU；无 `SwapTotal/SwapFree/SwapCached`、`Cached/Dirty/Writeback`、`pswpin/pswpout`；`bdevstat` 只管 bdev；每进程 `mem_obs` 非全局；无 `vmstat` 命令 | `src/memory/mem_kshell_commands.cpp`、`src/fs/bdev/bdev_registry.cpp`、`src/fs/bdev/bdev_kshell_commands.cpp`、`src/include/user/user_obs.h` | 阻塞（验收） | §10.9/§13 计数器验收无数据源；0.2.7 `/proc` 收口前也必须先有单一真相 |
| **G11** | 锁纪律未登记 swap/等待/kswapd/mem_wiring/多 AS 回收路径 | `Docs/LockDiscipline.md` | 阻塞（流程） | 新锁（`swap_area.lock`、页等待队列锁、`reclaim` 外围锁/rwsem）与两段式未成文前不能写代码；现有「memory 未登记」与 UMMU/VFS 行需扩展 |
| **G12** | 回收策略归属：12-21 已拍板**同 `CONTENT_INODE` class + 每树 `reclaim_policy`，ops 按宿主类型不按 fs**；代码尚未有 `reclaim_policy` 字段/初始化点，`vfs_inode_alloc` 仍统一赋 ops | `src/include/ummu/content_tree.h`、`src/vfs/object.cpp:86`、`src/vfs/inode_host.cpp:448`、`src/fs/tmpfs/inode.cpp`、未来 RavenFS | 决策已定 / 代码实现缺口 | tmpfs 必须为 `swapout`，bdev/RavenFS 为 `writeback_drop`；不能在 `g_inode_host_ops` 里按 fs 分支或按 class 猜策略 |
| **G13** | rmap/借用/映射保护：回收候选必须跳过 `pin_count>0`、`borrow_count>0`、BORROWED alias、`WRITEBACK/SWAPOUT/SWAP_IN/FAULTING`；首版 `map_count>0` 跳过；异步 kswapd 与 munmap/teardown 并发时 AS/interval/binding 保活未解决 | `src/ummu/ummu.cpp`、`src/include/ummu/ummu.h:206`、`src/include/ummu/host.h`、`src/vfs/private_file*.cpp` | 阻塞（+决策） | `ummu_host_unmap_range_filtered` 注释仍声明「0.2.2 单用户线程模型不处理并发 munmap 删 binding」；群岛多进程后不再是单线程假设，直接复用会 UAF |
| **G14** | swap 窗口来源与入口未定：无 `swapon/swapoff` syscall；boot.cfg 无 swap 键；无窗口 alias/占用检查；swap 头/magic 待定；A 盘 p3 只在配置注释/CI 文档里；新 syscall 还要服从 nr 去 class 位与版本纪律 | `src/include/abi/usercall_abi.h`、`src/user/syscall.cpp`、`src/include/boot/boot_cfg.h`、`configs/`、`src/fs/bdev/bdev_registry.cpp`、`src/block/block_kshell_commands.cpp` | 决策 | 0.2.3 必须有可复现的「启用哪块 swap」入口，并保证与 bdev/RavenFS 地址不重叠；机器事实只能进 `real_mechain_test` 的 profile |
| **G15** | 测试与验收载体缺失：无 swap/压力宿主测试、无 kshell swap 命令/状态观测、无多岛压力脚本；当前 `run-ci.sh` 已是 `--cmd` 冒烟而非旧 `.tmt` 驱动；TCG 慢需与 KVM 分工 | `tests/host/`、`scripts/kshell/`、`scripts/run/`、`dev_tools/hygiene-check/` | 阻塞（判绿） | §10.9 / `swap_design` §13 十项验收无载体；跨核换出竞态需 KVM/TCG 可复现入口 |
| **G16** | **群岛多进程并发边界**：多岛共享同一 tmpfs 根/同一 inode 的 `MAP_SHARED` 页；`release_user_process`/kill 组终止与 kswapd/mem_wiring 并发；rmap 跨多个 AddressSpace/进程；每进程 `mem_obs` 不是全局账本；跨进程 futex 仍缺 | `src/scheduler/process_teardown.cpp`、`src/user/kshell_proc_commands.cpp`、`src/user/group_terminate.cpp`、`src/ummu/ummu.cpp`、`src/fs/tmpfs/pages.cpp` | 阻塞 / 决策 | 回收必须能处理「同一 inode 被多岛映射」；teardown 拆 interval 与 kswapd 换出/换入互斥；压力测试需用多岛真实并发但止于 swap 容量内（OOM 0.4） |

---

## 4. 分层展开

### 4.1 G1 — chunk 状态/标志与槽编码

现状（`src/include/ummu/chunk.h`）：

```cpp
enum class chunk_state : uint8_t {
    resident = 0, swapped = 1, faulting = 2, borrowed = 3
};
flags 逻辑位：kDirty(0) kWriteback(1) kUptodate(2) kAccessed(3) kDetached(4)
保留位 5..11 恒 0；raw_meta 的 order[0:5]/state[6:11]/flags[12:23]/保留[24:63]
```

与 12-21 swap 草案（`swap_design_draft.md` §4.1/§4.3）的差距：

- **缺 `SWAP_IN` state**：草案用 state 3，当前 state 3 已是 `BORROWED`。必须由设计方拍板重排/新增编号，
  并同步 `chunk.h` 的位域静态断言、`chunk_layout` 测试、`chunk_phys_base` 等全部分支；不能把两者混用。
- **缺 `SWAPOUT` flag**：换出写在途时页仍 RESIDENT、可读；`SWAPOUT` 只能是 busy flag。
  现有 `kWriteback` 只表达 file 页回写在途；`SWAPOUT` 需新增位或明确复用纪律。
- **CLOCK 引用位**：草案用 `REFERENCED`；现有 `kAccessed` 已是逻辑 bit 3。需要拍板「复用 kAccessed
  作为 CLOCK 二次机会位」还是新增位。**当前 anon/tmpfs/private 路径都没有写 `kAccessed`**；只有
  bdev host 的 read/write/note_writable 等路径置位（`bdev_host.cpp`）。若直接按草案写 CLOCK helper，
  anon/tmpfs/private 页永远没有二次机会，需补齐访问路径写者与扫描清位约定（`content_tree_draft.md` §9
  已标注这是前置项）。
- **`real_address` 槽编码**：草案规定 `SWAPPED/SWAP_IN` 时 `[63:56]=area_id`、`[55:0]=base_slot`
  （`slot_shift=12`，chunk 覆盖 `2^order` 连续槽）；`RESIDENT/SWAPOUT` 时为 paddr。当前没有
  encode/decode helper，`chunk_phys_base` 只对 BORROWED 解源 chunk，其他状态直接返回 `real_address`。
  任何误用都会把槽号当物理地址；必须提供集中编码/解码/状态不变量 helper，并让 retire/teardown 只能
  经它所认状态分派。
- **多页 chunk**：`pure_mem_t` 默认 `order=3`（32 KiB），tmpfs/private 为 `order=0`；多页 chunk 换出
  需 `2^order` 个连续槽，槽不够时的降级/跳过策略仍待拍板（G14 / §8）；`mem_wiring` 的 `budget_pages`
  也必须按 `2^order` 个 4K 页折算（12-21 已定）。
- **布局约束**：`sizeof(chunk)==32` 有静态断言且 `borrow_count` 已存在；不能靠给 chunk 加字段放
  wait/candidate 链节点——等待队列/cursor 必须在 `content_tree` 或侧表（G2/G8）。
- `content_tree.nr_chunks` 注释为「H1-a 暂不维护」；若 `meminfo` 或遍历预算要按树统计，需明确维护
  点（插入/擦除/换出不移除）或改用扫描口径，不能默认它是真值。

### 4.2 G2 — 页等待队列

`content_tree` 当前只有 `nr_chunks/klass/host/reg_next/reg_bucket/pages`，**没有 wait queue**。

需要补：

- per-tree（建议，0.2 粗粒度足够）等待队列：`task_wait_queue` 或等价侵入式队列，挂在 `content_tree`
  或由所有宿主共享的辅助结构；同步拍板其字段布局与 `content_tree` 初始化/析构路径。
- **等待语义**：在队列锁 + `host.lock` 的短临界区内检查 `state/flags`，不满足则入队并
  `block_if_equal` 等谓词；完成者改状态后 `wake_all`（`bq_pop_all` 锁内弹 → 出锁 `bq_flush_pending`），
  醒来后重查 chunk 状态。**禁止睡在 `host.lock`**。
- **丢唤醒防线**：`wait_queue.h` 头注已写「读谓词 → 入队」必须同一临界区；`task_wait_queue::lock >
  task_lock > sched_lock`。页等待队列锁与 `host.lock` 的嵌套顺序、`wake_all` 在出锁后调用、IF 约束
  必须写入 `Docs/LockDiscipline.md`（G11）；`bq_flush_pending` 会取 `task_lock/sched_lock`，不得在
  `host.lock` 内调。
- 等待者覆盖：`FAULTING`/`SWAP_IN` 在途、`SWAPOUT` 在途（页仍 RESIDENT、写盘完成后再按最终状态
  处理）。当前 `pure_mem_chunk_load_or_found` 慢路径是一次性持锁插入，没有真正设置 `FAULTING`；换入/
  换出并发后需要补 latch，否则两个并发 fault 会各自分配页。
- 当前 kthread ABI 表中 `WAIT`（调用号 3）为空；页等待走 `task_wait_queue` 指针版/单槽版即可，
  **不要**为页等待新造一个 kthread trap 或依赖 `x64_standard_context_v2` 帧（§1）。
- `content_tree.nr_chunks` 不维护，若唤醒/观测需要页数，需在拍板时一起决定维护或扫描口径。

### 4.3 G3 — 宿主 ops、`reclaim_policy` 与 `mem_wiring`

当前 `content_host_ops` 实现总览（`src/include/ummu/host.h` 定义，HEAD）：

| 宿主 | klass | 当前 ops 表 / 入口 | `sync` | `evict` | `mem_wiring` | `reclaim_policy` |
|---|---|---|---|---|---|---|
| `pure_mem_t`（匿名） | `CONTENT_ANON` | `src/ummu/ummu.cpp` `g_pure_mem_ops`：`chunk_load_or_found` / `release` / `range_ok`；`range_page_ok=nullptr` | 无 | 无 | 无 | 无 |
| `private_file_t`（私有文件背衬） | `CONTENT_PRIVATE_FILE` | `src/vfs/private_file.cpp` `g_private_file_host_ops`：load / release / range / lookup_resident / load_or_found_ro / retire_borrowed / cow_break / borrow_map_commit | 无 | 无 | 无 | 无 |
| tmpfs / 普通 inode | `CONTENT_INODE` | `src/vfs/inode_host.cpp` 全局唯一 `g_inode_host_ops`：load / release / range_ok / range_page_ok / lookup_resident；`vfs_inode_host_page_load_or_found` 被 bdev 复用 | 无 | 无 | 无 | 无 |
| bdev 共享 inode | `CONTENT_BLOCK` | `src/fs/bdev/bdev_host.cpp` `g_bdev_host_ops`：load / release / range / lookup_resident / note_writable_map / sync / evict | `bdev_host_sync`（只写块设备，失败恢复由 writeback 驱动做） | `bdev_host_evict`（调 `vfs_host_evict_chunk` + 统计） | 无 | 无 |

12-21 已拍板的机制形状（尚只存在于 draft，不在代码中）：

1. `content_tree` 增加 `reclaim_policy`（`CONTENT_RECLAIM_WRITEBACK_DROP` / `CONTENT_RECLAIM_SWAPOUT`），
   **publish 前由具体后端写一次，之后只读**；class 说「宿主是什么」，policy 说「这棵树怎么回收」。
   `content_host_ops` 仍按**宿主类型**绑定，不按 fs 绑定；同一 `CONTENT_INODE` class 下 tmpfs（swapout）
   / RavenFS（writeback_drop）靠 policy 区分（G12 已拍板，代码实现见 4.12）。
2. 树级回收统一入口为 `content_host_ops::mem_wiring(h, budget_pages, &res)`；`res` 至少含
   `reclaimed_pages` 与 `scanned_chunks`；`reclaimed_pages` 严格不超过 `budget_pages`（多页 chunk 按
   4K 折算）。内部用**公共 CLOCK 近似 helper + 每树游标**选 victim，按 policy + 本宿主 eligibility
   执行单页动作；宿主 callback 不复制整套扫描循环。
3. 外部（kswapd / 压力驱动 / 宿主类型 shrinker）负责压力、预算、生命周期与外围锁/读写信号量；
   **外部不持 `host.lock` 跨回调**，回调内不得持 `host.lock` 睡眠/发 I/O；`i_rwsem` 等外围锁不跨
   整段换出块 I/O 长持。
4. 旧 `content_host_ops::evict` 不再作为 kswapd 树级分派入口；规划收口为 `mem_wiring` 内部单 chunk
   helper 或删除。`sync` 保留为写回机制。
5. 回收优先级：`writeback_drop` 的 clean 文件页直接 drop（0 写盘/0 swap 槽）→ dirty 文件页
   `sync` 成功后再 drop → `swapout`（tmpfs/pure_mem/private owned）最后换出。swap 槽纳入预算，无槽
   时页保持 RESIDENT、不产生半换出、不杀进程；OOSwap 不是独立 kill 事件（OOM 0.4 只看 RAM+swap
   真耗尽）。小压力只回收到 high watermark，不薅同一棵树。

当前缺失/需改：

- `content_host_ops` 没有 `mem_wiring` 槽；`content_tree` 没有 `reclaim_policy` 字段；各宿主 ops 表
  未报名 `sync`/`mem_wiring`（bdev 除外）。
- `vfs_host_evict_chunk` 是**文件页 drop**语义：锁内看 `state/resident/real_address/kWriteback/pin/
  dirty`，脏页先 sync，干净页摘树 + 锁外 FPA free + delete；它不会返回 SWAPPED 记录。anon 换出不能
  复用它，否则会删掉应保留的 chunk 记录。
- `evict` 契约与 `mem_wiring` 的 eligibility：`private_file_t` 只换出自己 owned 的 RESIDENT 页，
  跳过 BORROWED alias；源 inode 的 `mem_wiring`（如 tmpfs）跳过 `borrow_count>0`；任何宿主都跳过
  `pin_count>0`、`WRITEBACK/SWAPOUT/SWAP_IN/FAULTING`，首版跳过 `map_count>0`（4.5/4.13）。
- `pure_mem_t` / `private_file_t` / tmpfs 当前无 `sync`；`mem_wiring` 的 `swapout` 不需要 `sync`
  （写到 swap 后端而非源文件），但 `writeback_drop` 仅在 bdev/未来 RavenFS 上要求 `sync` 非空。
- `multi-page chunk`：pure_mem 默认 order=3（32K），换出需连续槽，预算按 `2^order`；tmpfs/private
  order=0。`mem_wiring` 内部跳过或下批策略需与 G6/G14 拍板一致。

### 4.4 G4 — 换入与 fault 路径

当前所有非 RESIDENT 分支都当错误（清晰标注 `TODO(H-6)`）：

1. `src/ummu/ummu.cpp::pure_mem_chunk_load_or_found`：锁内命中 `RESIDENT` 才 `pin_count++` 返回；
   命中 `SWAPPED/FAULTING`（含其他非 resident）置 `saw_nonresident`，放锁后返回 `-EFAULT`；
   未命中走 order 3→0 的 FPA exact 分配 + 清零 + 插树慢路径，**没有设置 FAULTING latch**，并发 fault
   靠一次持锁插入竞争（当前实现见 §2）。
2. `src/fs/tmpfs/pages.cpp::find_pin_locked`：命中非 RESIDENT 返回 `-EIO`；`tmpfs_chunk_get` 的
   `create=false`（read/read_kernel）和 `create=true`（write/fallocate/inode host #PF）都传播该错误；
   `zero_range` / punch / truncate / release 等对非驻留也跳过/报错（`TODO(H-6 swap-in/swap-release)`）。
3. `src/vfs/inode_host.cpp::vfs_inode_host_page_load_or_found` / `inode_host_chunk_lookup_resident`：
   非驻留走 `saw_nonresident` → `-EFAULT`；只接受 `resident && real_address != 0`。bdev 复用该 helper，
   但 bdev 是文件背衬，回收政策是 drop 后重新 `readpage_paddr`，不走 swap-in。
4. `src/vfs/private_file.cpp` / `private_file_load.cpp`：非驻留 `-EFAULT`；只读借用加载
   `chunk_load_or_found_ro` 对源 inode 只接受 resident order=0 页；源页 SWAPPED 时不能建 BORROWED
   alias，需回退私有播种（`vfs_inode_read_kernel`）或先促源 inode 换入，属待拍板项。

0.2.3 要补的完整被动换入路径（按 `swap_design_draft.md` §7）：

- 命中 `SWAPPED`：`host.lock` 内置 `SWAP_IN` latch、解出 `base_slot = decode(real_address)`、放锁 →
  分配 `2^order` 连续帧（可睡眠/可失败）→ 从 `swap_area` 窗口经 kblk 读入 → 回锁把
  `real_address = paddr`、`state = RESIDENT`、交还槽（`order_return`）→ 放锁 `wake_all(page_wait)` →
  给调用方 `pin_count++`（PTE 装好后由 `ummu_chunk_put/map` 消费）。
- 命中 `SWAP_IN` / `FAULTING`：睡 `page_wait`，醒来重查；`SWAPOUT` 在途等换出落地后再按目标状态处理。
- 命中 `FAULTING`（首次抓取在途）：等待或由抓取者唤醒；当前 slow path 不设 FAULTING，需补齐以处理
  并发 fault（尤其是多岛同时访问同一 tmpfs inode 的同一页）。
- 多页 chunk：任意 4K 页缺页换入整块（保双桶聚合），随后只映射请求区间；`tmpfs.nr_pages` 逻辑容量
  口径（驻留+已换出）在 swap-in/out 不动计数。
- I/O 失败语义待拍板：`swap-in` 读盘失败返回 `-EIO` 杀进程、panic、还是退化零页（草案不建议零页）；
  失败不得泄漏帧/槽或把记录留在半状态；槽在未成功读入前不得归还。
- `private_file_t` 只读借用与 `borrow_count`：换出源页必须跳过 `borrow_count>0`；BORROWED alias
  自身不拥有帧，不做换入。
- tmpfs 现有测试 h4E2/h3E 把「SWAPPED 时读/写/read_kernel/#PF 返回 `-EIO`，且 truncate/release 不把槽
  编码当物理帧 free，逻辑容量仍扣减」固定为当前契约；实现换入后必须更新这些断言的错误分支，保留
  「不误 free 槽号」的防御断言。

### 4.5 G5 — 驱逐/回收的 unmap 前置与 bdev 页安全

现状（`src/vfs/writeback.cpp`、`src/fs/bdev/bdev_host.cpp`）：

- `vfs_host_evict_chunk`：先 `ummu_mark_dirty_from_ptes(off, off+cbytes)` 补扫 PTE D 位 →
  循环 `host.lock` 内检查 `state==RESIDENT`、`real_address!=0`、非 BORROWED、`!kWriteback`、
  `pin_count==0`；脏页清 `kDirty` 置 `kWriteback` + `pin++`，锁外调 `ops->sync`，成功回锁清
  `kWriteback`/`pin--` 再循环，失败恢复 `kDirty` 不丢帧；干净页锁内 `pages.erase(off)`，锁外
  FPA free + delete。**全程不看 `map_count`、不撤 PTE、不做 TLB shootdown。**
- `vfs_host_msync_range` 的 `MS_INVALIDATE` 路径先 `vfs_host_writeback_range` → `ummu_host_unmap_range`
  （清该 host 区间所有 RESIDENT+BORROWED PTE 并等 TLB 失效）→ 再 `ummu_host_scan_resident` +
  `vfs_host_evict_chunk`。这是当前唯一安全的「先撤映射再丢帧」调用者。
- `bdev_host_evict` 只是包装 `vfs_host_evict_chunk` 并记 `bdev_stats`（`evict_attempts/evict_failures`）；
  `bdev_host_sync` 做 kblk 整页写（失败返回 `-EIO`，由 writeback 状态机恢复 dirty）；`bdev_register /
  bdev_get_stats` 里 `dirty_chunks` 通过扫各 bdev host 的 `kDirty` 统计。
- 新设计已明确：kswapd/树级回收走 `mem_wiring` 而非直接 `vfs_host_evict_chunk`；**首版 `mem_wiring`
  对 `map_count > 0` 的映射页直接跳过**；后续再做 unmap-first：
  1. `host.lock` 内确认候选、置 `SWAPOUT`/busy latch、收集所有 `(AddressSpace*, vaddr)` 绑定；
  2. 放锁，逐个 AS 清 PTE（线程态 IF=1），同步 TLB shootdown 等全部 ACK；
  3. 之后才允许写 swap / 改 state / 释放物理帧；失败回滚与 `SWAPOUT` busy 语义见 §6。
  **禁止 fire-and-forget invalidate 后放帧**；**禁止先翻 SWAPPED 再拆 PTE**。
- 现有 `ummu_host_unmap_range_filtered` 在 `host.lock` 内只快照 binding 的几何/AS 指针（不保留
  `binding_t*`），出锁后按页清 PTE，回锁按 `chunk_map_count_sub` 扣账。头注/`ummu.h:206` 明确
  「0.2.2 单用户线程模型下不处理并发 munmap 删除 binding 的极端竞争」。群岛多进程下 kswapd 与
  用户 munmap / truncate / punch / 进程 teardown 并发时，AS 指针可能失效、binding 可能被摘除、
  目标 interval/AS 可能被释放（G13/G16）。'unmap-first' 落地前必须补保活/收集协议（持
  `process_vm_table.lock` 收集或对 AS/interval 取引用；锁序 `vm.lock > host.lock`，不得反向），
  并把 `AddressSpace::lock` 保持叶锁约束写入 `LockDiscipline.md`。
- `bdev_host_evict` 的 `evict_attempts/failures` 语义在改成统一 `mem_wiring`/map_count 检查后需同步
  定义（busy 拒绝 vs 成功丢弃）；`bdevstat` 消费者（audit 脚本/测试）不能静默改变 key 语义。
- TLB v4 约束：shootdown 由 kswapd 线程态调用，`#PF`/中断/panic 路径禁止调用；`scan_clear_pte_dirty`
  与 `invalidate_low_half_range` 内部会等 ACK，外部不得持任何 IF=0 自旋锁。

### 4.6 G6 — swap 子系统（全缺）

全仓没有 `swap_area` / `swap_space` / `swapon` 的内核实现；`src/block/block_kshell_commands.cpp`
的 `blk swap` 只是读分区前 4096B 检查 Linux swap 头，`blk wt` 是分区写回读自校验测试；两者不接入
VFS/UMMU 页回收。0.2.3 需要按 `swap_design_draft.md` §4/§10 新建：

1. **`swap_space`（BCB_fnd_V5 外部包装，无 `BuddyControlBlock` 缓存）**：
   - `fnd`、`bitmap`（`2^(M+1)` bits，`M = ceil_log2(head_reserved + nr_slots)`）、`usable_lo/hi`、
     `lock`、`total_slots/free_slots/swap_in_pages/swap_out_pages`；`slot_shift = 12`（4K）；
   - 构造「掐头去尾」：区间外叶子清 0（occupied）→ `inherit_init` → `fold_up_from_leaves`；
     非 2 的幂容量也能建模；
   - `alloc(order)` / `free(order, slot)` 四道护栏：阶合法 / 对齐 / 可用区间内 / v5 `order_return`
     内部防线（防双释放/错阶/还空闲区）；警告：掐头去尾的保留区在树里像 occupied，双释放检查不会拦
     「误还到保留区」，只有 wrapper 范围护栏能拦；
   - 单位换算：对外 4K 槽号，进 fnd 前 `slot >> order`，出 fnd 后 `blk << order`；
   - 多页 chunk 要 `2^order` 连续槽；要不到的降级/跳过策略与预算折算需与 G14/§8 一致。
2. **`swap_area`**：`area_id`（0.2.3 单 area = 0）、`slot_shift`、`kblk::block_device* dev` 窗口、
   `lba_size`、`swap_space`、锁、统计（`total_slots/free_slots/swap_in_pages/swap_out_pages`）；
   `swapoff` 0.2 不做；是否写 Linux swap magic/头（G14）待拍板（0.2.3 可先靠配置指定不写头）。
3. **槽编码 helper**：`encode(area_id, base_slot)` / `decode(chunk.real_address)`；强制不变量：
   `SWAPPED/SWAP_IN ⇒ real_address 为槽编码`，`RESIDENT/SWAPOUT ⇒ real_address 为 paddr`；供
   `chunk_phys_base`、retire、mem_wiring、swap-in 共用。
4. **I/O 封装与零分配**：
   - 换出：`chunk.real_address`（paddr）→ `kblk::pbuf_t{pbase=paddr, size=4096<<order}` →
     `dev->write(lba = base_slot*4096/lbs, count = (4096<<order)/lbs, pbuf)`；4K 槽粒度、LBS 512/4096
     都要换算正确；多页 chunk 一次连续 I/O。
   - 换入：分配帧后 `dev->read(...)`；失败按拍板语义处理，不泄漏槽/帧。
   - 回收路径**零分配**：槽来自位图；数据缓冲直接用页帧 paddr，不另分配 bounce；`kblk::bio` 在未分片时
     piece 内联（`block_device.hpp` 头注），需确认 `4K/32K ≤ limits.max_hw_bytes` 不触发堆分配；
     若可能分片，需在 `swapon`/挂载时预分配并 pin 一批 bio/pbuf（`swap_design` §11 第 4 条、§14 待拍板
     第 12 条）。
5. **teardown 归还槽**：所有删除逻辑 chunk 的路径（G7）遇到 `SWAPPED` 调 `swap_area` 归还槽；
   `SWAP_IN` 在途先等落地；`SWAPOUT` 在途等完成；`pure_mem_release` / tmpfs release / private release /
   `ummu_proxy_sweep_holes` / bdev `bdev_inode_free_pages` / truncate/punch / `ummu_interval_teardown`
   都要一致。建议在 `ummu.cpp` 提供统一状态分派 `retire_chunk`（或 `chunk_release_by_state`）并收敛
   各宿主重复分支。
6. **窗口与 alias 防呆**：`swap_area.dev` 的 LBA 范围必须与 bdev 页缓存 / 未来 RavenFS 区域不重叠；
   当前 `bdev_register` / `bdev_register_window` 没有「窗口占用登记」，`bdev_create_dev_nodes` 把整盘与
   所有 GPT 分区都注册为 `/dev` 节点；需要最小占用检查（或由配置静态保证并测试）。A 盘 p3 的布局
   只在 `configs/vm_machine.cfg.default` 注释和 `Docs/CICD/vm_resources_req.md` 中记载；机器特定事实
   必须经 `real_mechain_test` 的 machine profile 注入，不写进 kernel 仓代码常量（宪法 §7.8）。
7. **启用入口（拍板项 G14）**：0.2 不要求 `swapoff`；是否新增 `swapon` syscall（新 nr 必须
   `SPARROW_NR_*` + rodata class 表）还是仅内核 API + kshell 命令，`vfs_0_2_draft` §14 未冻结；
   0.2.3 验收至少需要可复现的「启用指定窗口」入口（kshell 驱动可以，但需登记在命令表/文档）。
8. **锁与观测**：`swap_area.lock` / `swap_space.lock` 须在 `LockDiscipline.md` 登记（G11）；
   `swap_out/in_pages` 计数供 `meminfo`/`vmstat`（G10）；teardown 后 BCB `free_bytes` 回满用于泄漏对账。

### 4.7 G7 — `retire_chunk` 与各宿主释放路径的状态分派

当前实现事实：

- `src/ummu/ummu.cpp::retire_chunk(chunk* c, bool free_physical)`：只对 `resident && real_address!=0`
  做 FPA exact free；其余状态只 `delete c`（不归还槽）；BORROWED 注释说明“不拥有物理帧，源
  borrow_count 由调用方/宿主回调归还”。`pure_mem_release` 对树内全部 chunk 调它（在 `host.lock`
  内执行；沿用既有 release 例外）。
- `src/fs/tmpfs/pages.cpp::release_chunk`：`resident` 才 `tmpfs_frame_free`；default `TODO(H-6:
  swap-release)`；`release_all_ge` / truncate / punch / `release_range` 走它；逻辑容量 `nr_pages` 递减
  已在删除逻辑 chunk 时做（swap-out/in 不动计数）。
- `src/vfs/private_file.cpp` 的 release 已按 S3/S4 处理 BORROWED alias（`orphan_borrowed`、
  `release_pending`、源 `borrow_count--`）与 resident 帧 free；`pf_release_dispose_batch` 把非
  resident/non-borrowed 项放 `plain_now` 只 `TODO(H-6 swap-release)` delete；`private_file_borrow.cpp` /
  `private_file_cow.cpp` 有 CoW 替换/摘除/延迟退休。
- `src/ummu/ummu.cpp::ummu_proxy_sweep_holes`（约 2004 行起）：只对 RESIDENT 帧 free，非 resident 只
  当普通记录删除/跳过；需按 state 归还槽/等在途。
- `src/fs/bdev/bdev_host.cpp::bdev_inode_free_pages`：只对 `resident && real_address!=0` free 帧，其他
  delete；bdev 不换出但作为防御需保持不把槽编码当 paddr。
- `src/scheduler/process_teardown.cpp`：`release_user_process` → `process_release_resources` 逐段
  `pop_first_interval` → `ummu_interval_unmap_range` → `ummu_interval_teardown`（解绑 host 引用，
  host refcount 归零触发 release）；`ummu_interval_teardown` / `ummu_proxy_sweep_holes` 是进程收尸
  与匿名 orphans 的入口。群岛多岛下，teardown 与 kswapd/mem_wiring 可能并发。
- 现有测试覆盖：`tmpfs_host_test` 的 h4E2/h3E 已经验证「SWAPPED 记录 release/truncate 不把槽编码当
  物理帧 free、逻辑容量正确扣减；非驻留读写返回错误」；`s3a/s3b/s4` 测试覆盖 borrow/CoW/orphan 释放；
  但没有真实槽子系统，无法验证「归还槽/等在途」。

0.2.3 要求：

- 建立**按 chunk.state 的统一释放分派**（建议集中在 `ummu.cpp`，各宿主提供最小回调或统一 helper）：
  - `RESIDENT && real_address!=0` → 释放 `2^order` 物理帧（exact）；
  - `SWAPPED` → 向对应 `swap_area` 归还 `2^order` 槽（`order_return` + wrapper 护栏），不碰物理帧；
  - `SWAP_IN` 在途 → 先等在途 I/O 落地（或按引用延迟退休），再按最终状态释放；
  - `SWAPOUT` 在途 → 等换出完成后再处理（可能在途 pin/借位）；
  - `BORROWED` → 只按私有协议归还源 `borrow_count--` 后 delete，绝不 free 源帧/槽；
  - `FAULTING` 等 latch → 等待/延迟退休，禁止半状态 delete。
- 释放/回收前必须检查 `pin_count`/`borrow_count`/in-flight flag；对 `borrow_count>0` 的源 chunk 与
  仍被借用的 alias 跳过或延迟（现有 S3/S4 已有释放路径，但需接入回收策略与 swap release）。
- 所有会删除逻辑 chunk 的路径（munmap/teardown、host release、truncate、punch、hole sweep、bdev
  inode free、tmpfs destroy、private release、localize）都必须走同一 state 分派，不再各自决定
  “非 resident 直接 delete”；否则 SWAPPED 记录会泄漏槽或把编码当 paddr。
- `release_user_process` / 进程 teardown 与 kswapd 的竞态：teardown 拆 host/binding 时，kswapd 不得
  持 stale host/chunk 指针；需 host refcount / tree traversal 保活（G8/G13/G16）。

### 4.8 G8 — kswapd、候选选择与 `mem_wiring` 调度

当前缺：

- **注册表遍历 API**：`src/ummu/ummu.cpp` 有分桶 `tree_registry_bucket {head, lock}`、`reg_next`、
  `reg_bucket`、`ummu_tree_registry_count/shards`；注释写明「kswapd 遍历应逐桶持锁取快照，不要把
  全部桶锁一起拿」。没有返回 `content_tree*`/`content_host_t*` 的遍历快照 API。新增时必须解决：
  - 树是宿主的**内联成员**（`content_host_tree()` 由宿主地址 + `sizeof(content_host_t)` 推出）；
  - 取快照后宿主可能被 release/delete（尤其 anon/private refcount 0 后拒绝 `ummu_host_get`）；
    需要「在桶锁保护下取宿主引用」或「先快照指针再校验」的生命周期协议；`ummu_host_get/put`
    （`ummu.h`）是现有引用入口，但 `CONTENT_ANON/PRIVATE` 的 0→1 已被封死，INODE/BLOCK 0 是活态，
    遍历与回收必须按宿主类型遵守，不能持桶锁调 `mem_wiring`/睡眠。
- **每树候选/游标与 CLOCK helper**：12-21 已拍板「每树游标 + 公共 CLOCK 近似 helper；不按物理
  地址线性扫；不用每次 `pages.for_each` 从头重扫」。当前 `content_tree` 没有游标/候选链字段；
  可选：
  - (a) `content_tree` 增加 per-tree 游标字段/索引（需拍板布局、初始化、publish 前设置）；
  - (b) 侧表（需生命周期/锁设计，不推荐除非避免改树布局）；
  - `kAccessed` 当前在 anon/tmpfs/private 无写者，必须先补写者与 CLOCK 清位约定；`kAccessed` 与
    `REFERENCED` 命名关系见 G1。
- **kswapd 线程**：当前无 `kswapd` / `src/.../kswapd.*`。需要以架构无关方式 spawn（`creat_kthread`，
  `kthread_creating_package`：`func_raw`、`args`、`launch_pid`、`name`、`affinity`、`launch_flags`），
  在 `kthread_ymir` NORMAL 路径或 scheduler 就绪后的合适点启动，不能阻塞 boot；
  `kswapd` 的等待用 `task_wait_queue`/`block_if_equal` 或 `kthread_sleep_hres`（注意 `block_if_equal`
  无超时兜底，低水位事件驱动时必须有可靠唤醒源；没有超时兜底不能靠睡超时轮询兜底）；
  可参考 `src/scheduler/sleep_sync_selftest.cpp`、`src/scheduler/sched_kshell_commands.cpp` 的
  spawn 形态。单 kswapd（E1）0.2.3；多 kswapd/多核并行 0.4。
- **收缩循环语义**（按 12-21 定稿）：
  - 水线驱动：低水位唤醒，高水位立即停；`target = max(0, high_free_pages - free_pages)`（4K 页）；
    无压力**不调用** `mem_wiring`，不做空闲期/定时顺手回收。
  - 循环按回收优先级（clean file drop → dirty file sync+drop → swapout）轮转树；每次
    `budget_pages = min(remaining_target, batch_pages)`，不是每树配额；`mem_wiring` 严格不超过
    `budget_pages`（多页 chunk 按 4K 折算）；每轮后重采 `free_pages`，`target<=0` 立即停。
  - 每树每轮小批（如 32/64 页）后轮转；只有本轮仅剩一棵可回收树时才允许吃剩余预算；per-tree 游标
    不回头重扫；`scanned_chunks` 大而 `reclaimed_pages==0` 的树本轮跳过并推进游标；置 `kAccessed`
    二次机会。
  - 宿主 `mem_wiring` 内部按 `tree.reclaim_policy` 与自身 eligibility 选 victim；外部不持
    `host.lock` 跨回调；外围锁/rwsem 由宿主类型 shrinker/钩子安排（VFS inode shrinker 自己持
    `i_rwsem` 调 inode `mem_wiring`；anon/private 不需要 rwsem；`i_rwsem` 不得跨整段块 I/O 长持）。
  - swap 槽预算与 OOSwap：要不到槽的 chunk 保持 RESIDENT，不产生半换出；swap 满不杀进程；
    OOM 4.0 后看 RAM+swap 真耗尽。
- **候选 selection / 遍历预算**：`content_tree_draft.md` §9 要求每树游标 + 全局预算 + 让出；不能按
  paddr 线扫；群岛多进程下树数/映射数增加，按树查询+游标必须保持不随对象数线性恶化（`kswapd`
  每回收一页的扫描成本有计量要求）。

### 4.9 G9 — 水位、压力触发与 FPA 协作

当前事实：

- `FreePagesAllocator::get_free_bytes()`（`FreePagesAllocator.h/.cpp`）是各 BCB 各阶 `free_count`
  求和的无锁扫描，头注声明「只在静默时有意义，多核运行下瞬时值无意义」；`get_total_budget_bytes()`
  是 Init 时总预算；`BCB::free_bytes()` 可读单 BCB 空闲；`get_fpa_stats` 有 alloc/free/fail/
  lock_try_fail/bcb_scan。
- 无低/高水位配置、无水位变化回调/唤醒源；`FreePagesAllocator::alloc` 失败返回负 errno（`-ENOMEM`/
  `-ERANGE` 等），不会等待 kswapd 回收重试。
- `src/memory/kemalloc/sweeper.*` 是 **kemalloc 内核堆** 的 sweeper（`g_low_watermark`、
  `set_low_watermark_bytes`、`notify_pressure`），与页缓存/物理帧水位是两回事，不要复用其语义；
  `kthread_ymir` 启动时 `kemalloc::sweeper::start_background()` 已用事件阻塞演示了后台线程形态。
- 12-21 拍板：水位口径与 `/proc/meminfo`、kshell `meminfo` 同源；`target = max(0, high - free)`；
  低水位唤醒、高水位停；无压力不调用 `mem_wiring`；swap 槽预算与 OOSwap 语义（G6/G8）；0.2.3
  压力测试止于 swap 容量内，不触发 OOM（OOM-killer 0.4）。
- 待补：
  - FPA 水位配置与事件/等待点（boot.cfg 新键或内核固定/百分比，需过 `BOOT_CFG_SCHEMA`；配置缺失/
    非法 fail-safe 默认；机器 profile 可覆盖，不写机器事实进代码）。
  - 压力触发点：仅低水位唤醒 kswapd；是否在 `FreePagesAllocator::alloc` 失败时同步等待/重试回收
    （与 `#PF` / SHADOW / kshell 上下文关系）需拍板；压力路径不能递归进分配/回收；指定
    `page_miss_alloc`/FPA 失败到上层 `-ENOMEM` 的语义与 OOM 边界。
  - `meminfo`/`vmstat` 可读的全局计数（G10）必须与水位使用的是同一份 `free` 口径，不能一个用
    无锁近似、一个用其他账本；若 `get_free_bytes` 无锁近似足够，需在文档/验收中明确；否则补
    per-BCB 汇总或可回收账本。
- 注意 `free_bytes()` 返回物理页空闲，不包含“可回收页”估算；swap 容量、`Cached`、`SwapFree` 等
  由 G6/G10 提供。

### 4.10 G10 — 计数器与观测

当前：

- `src/memory/mem_kshell_commands.cpp::cmd_meminfo` 仅打印：`=== FPA ===`（budget/free/used/calls）、
  `=== HEAP (kpoolmemmgr) ===`、`=== MMU (kernel virtual space) ===`；`-v` 增 BCB/heap 明细；
  没有 `SwapTotal/SwapFree/SwapCached`、`Cached`、`Dirty`、`Writeback`、`pgfault/pgswapin/pswpout`、
  `kswapd_steal` 等 VM 事件。`mem_kshell_commands.cpp` 另有 `tlbstat`（shootdown 统计）与内存
  `palloc/pfree/valloc/vfree/pread/pwrite/pmap/punmap/dmap/stackalloc/phymem/vminfo` 等。
- `bdevstat`（`bdev_kshell_commands.cpp`）有 `registered_devices/dirty_chunks/load_requests/cache_hits/
  cache_misses/readpage_*/writeback_*/fsync_calls/release_calls/msync_calls/evict_*`；dirty_chunks
  由 `bdev_get_stats` 扫各 bdev host 的 `kDirty` 统计；只管 `CONTENT_BLOCK`。
- 每进程 `process::mem`（`src/include/Scheduler/obs.h` `mem_obs`）有 `anon_pages_cur/peak/total/freed`，
  由 `obs_anon_alloc/free` 在 `ummu.cpp` 分配/释放点记账，`proc_report_obs` 打印；这是**每进程**、
  **仅匿名分配**、且 teardown 线程路径 `obs_current_process()` 可能为空不回扣，不是全局页缓存/
  swap 计数器。
- `tlbstat`（`mem_kshell_commands.cpp`）已有 `utlb_shootdown_total/last_target_mask/last_range_pages/
  last_epoch/ipi_handled/miss`，可复用为 shootdown 观测；不是 VM 水位计数。
- 无 `vmstat` kshell 命令（周期 0.2.7 `/proc` 收口前，0.2.3 需用 kshell 核对）。

0.2.3 需要：

- 建立**全局、单写者/单一真相**的 VM/页/swap 统计模块或明确归属：`SwapTotal/SwapFree/
  SwapCached`、`Cached`、`Dirty`、`Writeback`、`pswpin/pswpout`，以及验收需要的 `kswapd_steal`/
  回收计数（按 anon/tmpfs/INODE/BLOCK 分类或至少总量）。
- 定义 `Cached`/`Dirty`/`Writeback` 口径（tmpfs/private/BLOCK/RavenFS 是否计入、多页 chunk 按
  4K 折算、swap 页不进页缓存）；`SwapCached`（已换入但槽未释放/在途？需拍板，当前设计换入即还槽，
  该字段含义需与 Linux 差异说明一致）；`SwapTotal/SwapFree` 来自 `swap_area`/`swap_space`。
- 更新 `meminfo` 输出并保持既有输出兼容（脚本消费者检查；新增键/字段是否追加不破坏旧行，或同步
  改验收脚本）；`bdevstat` 现有键保持稳定；新增 `vmstat` 或把 swap/pg 计数纳入 `meminfo`（拍板）。
- 计数来源与水位/kswapd 同源；0.2.7 `/proc/meminfo`/`/proc/vmstat` 只能读同一数据源，不另造账本。
- 注意多岛下每进程 `mem_obs` 的合计不等于全局 `Cached`/`anon`（有共享页/未回扣/页缓存），不能拿它
  冒充全局验收口径。

### 4.11 G11 — 锁纪律缺口

`Docs/LockDiscipline.md` 在 HEAD 已有 UMMU/VFS/进程登记树/等待队列等条目，但**未登记 0.2.3
新增路径**；现有「memory 未登记」与 UMMU/VFS 行需要在 0.2.3 首个涉及 commit 同步扩展：

1. **页等待队列锁**：per-tree page wait queue 的锁名与锁序；`page_wait.lock` 与
   `task_wait_queue::lock > task_lock > sched_lock` 的关系（若直接复用 `task_wait_queue`，其
   `lock` 已是实体名）；「判谓词 + 入队」同临界区；唤醒侧锁内 `bq_pop_all/pop_head`、出锁
   `bq_flush_pending`；不与 `host.lock` 嵌套、不在 `host.lock` 内睡。
2. **`swap_area.lock`（及 `swap_space` 内部锁）**：位图/槽分配锁，登记为叶锁或明确层级；
   与 `host.lock` **不嵌套**，方向是 `host.lock` 下只改 state/取快照 → 放锁 → `swap_area.lock`
   分/还槽；不得持 area 锁发 I/O、睡眠、调用 FPA/kblk；`swap_space` 构造/`swapon` 初始化锁顺序
   （若需 `kemalloc`/FPA 分配 bitmap/BCB，须在锁外或按已登记方向）。
3. **kswapd / `mem_wiring` 路径**：
   - 注册表分桶锁是叶锁，遍历时逐桶短快照，不持全部桶锁；桶锁与 `host.lock` 不嵌套；不得持桶锁
     调 `mem_wiring`/I/O/睡眠。
   - 外部不持 `host.lock` 跨 `mem_wiring`/`sync`/`evict` 回调；`host.lock` 内只快照/改 state；
     释放帧、FPA、kblk I/O、AddressSpace 操作全部锁外。
   - 外围 reclaim 锁/rwsem 归属（VFS inode shrinker 持 `i_rwsem`；anon/private 无 rwsem）；
     `i_rwsem` 不跨整段换出块 I/O 长持；若通用 kswapd 要按宿主类型安排锁，需定义宿主回调或按
     子系统拆 shrinker。
   - 不建立 `vm.lock → AddressSpace::lock` / `host.lock → AddressSpace::lock` /
     `host.lock → swap_area.lock` 等反向边；现有 `vm.lock > host.lock`、`i_rwsem > host.lock`、
     `i_lock > host.lock`、`AddressSpace::lock` 叶锁保持。
4. **rmap 收集与多 AS/多进程 munmap/teardown 并发**：kswapd 收集 `(AS, vaddr)` 必须保活 AS/
   interval/binding（持 `process_vm_table.lock` 收集或加引用，遵守 `vm.lock > host.lock`；
   禁止 `host.lock → process_vm_table.lock`）；`ummu_host_unmap_range_filtered` 当前不保留
   `binding_t*`、假设单线程，需拍板新的快照/版本复核协议并登记；进程 teardown 路径
   (`process_teardown.cpp`) 与回收路径竞态需锁序/引用协议。
5. **多岛进程锁**：`process_registry_lock` 是叶锁（只护登记树，不嵌套 `task_lock`/
   `process::threads_lock`/其他锁）；`threads_lock` 是叶锁；`release_user_process` 等线程收尸流程
   与 kswapd 的交叉点（host refcount、区间解绑）不得持进程锁做 I/O/睡眠；`kill` 组终止的 hres/
   IPI 路径保持既有锁序。
6. **sync/evict 调用契约**：`host.h` 已写 `sync`/`evict` 无 host.lock、可睡眠、调用方已 pin；
   新 `mem_wiring` 需写同类契约并在 LockDiscipline 登记实际调用方（kswapd / shrinker / 压力驱动）。
7. 任何锁类型/锁序/保护对象变化必须在同一 commit 同步 `Docs/LockDiscipline.md`（宪法 §3.3）。

### 4.12 G12 — 回收策略归属（设计已定，代码未落）

12-21 设计方已拍板（`content_tree_draft.md` §3/§8/C10、`swap_design_draft.md` §8.1）：

- **不再讨论**「tmpfs 是否单独 class / 单独 ops 表」：tmpfs 与 RavenFS 同属 `CONTENT_INODE` class；
  `content_host_ops` 按宿主类型绑定，不按 fs 绑定；`content_tree.reclaim_policy` 在 publish 前由具体
  后端写一次、之后只读：
  - `pure_mem_t` / `private_file_t` / tmpfs inode（RAM 背衬）→ `swapout`；
  - bdev 页缓存 / RavenFS inode（文件背衬）→ `writeback_drop`；
  - `class` 仍表达宿主种类（`ANON / PRIVATE_FILE / INODE / BLOCK`），不用于猜策略；
  - C10 强制 class/policy/ops 自洽：`writeback_drop` 必须 `sync` 非空；`swapout` 不需要 `sync`；
    禁止按 fs 分裂 `content_host_ops` 或按 class 硬编码 swap。
- 代码缺口：`content_tree` 目前没有 `reclaim_policy` 字段；`vfs_inode_alloc`（`src/vfs/object.cpp:70`）
  统一给 inode 赋 `host.ops = vfs_inode_host_ops()`、`tree.klass=CONTENT_INODE`；`bdev_registry.cpp`
  覆盖为 `CONTENT_BLOCK` + `bdev_host_ops()`；`private_file_t` 创建设置 `CONTENT_PRIVATE_FILE`；
  `pure_mem_t` 创建设置 `CONTENT_ANON`。需要在各自创建/初始化路径（publish 前）设置 policy：
  tmpfs inode 创建时设 `swapout`；bdev/RavenFS inode 创建时设 `writeback_drop`；private/pure 设
  `swapout`。设置入口应由设计方确认（后端 `s_op` / inode 初始化回调 / host create helper），不能
  在 `content_tree` publish 后改，也不能靠 kswapd 猜 fs。
- 现有 `g_inode_host_ops` 是全 INODE 共用（`vfs_inode_host_ops()`），不需要也不应拆出 tmpfs 专用
  ops 表；`mem_wiring` 实现可按宿主类型加在 ops 表上（inode host 类型一个实现，内部读
  `tree.reclaim_policy` 分派 drop/sync 或 swapout；或按设计方规定的宿主类型回调用公共 helper），
  但 `reclaim_policy` 的每树差别必须在树字段体现。

### 4.13 G13 — 映射、借用保护与 rmap 并发

现有已落地保护（复用，不能破坏）：

- `private_file_t` 的 BORROWED alias（S3a/S3b/S4）：只读借用使源 `borrow_count++`；写时 CoW
  `chunk_cow_break` 复制成 owned；源失效/释放先检查 `borrow_count>0 || pin_count>0`；
  `i_borrow_hold` 闸门；alias 自身不拥有物理帧、`real_address` 存源 `chunk*`（`chunk_borrow_source`），
  绝不把源帧/槽当自己 paddr free；延迟退休 `orphan_borrowed` / `release_pending`。
- `inode_t::i_borrow_hold`、`vfs_private_invalidate_borrowed_range`、`ummu_host_unmap_range_filtered`
  的 BORROWED 过滤、`borrow_map_commit` 两段式提交等已有测试 `s3a/s3b/s4`。
- `chunk.map_count` 按实际新增/清除 4K PTE 数记账；`pin_count` 是 pin 计数（pin>0 不得迁移/回收/
  换出/释放）；`i_size`/truncate/punch 与 #PF 插入有 `i_lock > host.lock` 收敛。

0.2.3 回收必须遵守（12-21 已定 + 待细化）：

- `private_file_t::mem_wiring`：只换出**自己拥有的 owned RESIDENT** 私有页；跳过 `BORROWED` alias；
  不释放/换出 alias 的源帧；`borrow_count>0` 的源 chunk 不得换出/释放。
- 源 inode 的宿主（tmpfs 等）回收候选：跳过 `borrow_count>0` 的 chunk；truncate/punch/release 同样
  检查 `borrow_count`/`pin_count`（现有路径已做，需与 swap 状态机对齐）。
- 任何宿主回收候选跳过：`pin_count>0`、`kWriteback`（在途）、`SWAPOUT`/`SWAP_IN`/`FAULTING`；
  首版跳过 `map_count>0`（先保正确性；后续 unmap-first 协议落地再放开，见 4.5）。
- rmap 是跨多 AS/多岛共享页的失效入口：`ummu_host_unmap_range_filtered` 当前只复制值快照、不保留
  `binding_t*`，头注释说明单用户线程模型不处理并发 munmap（G16）。kswapd 异步回收需要：
  - 从 `host.rmap` 收集所有绑定（可能来自多岛/多 AS/多 VMA），确保 AS/interval 在 shootdown 前存活；
  - 与并发 munmap/truncate/punch/CoW/进程 teardown 互斥或版本复核；不能把已摘 binding 当有效、
    不能向已释放 AS 发 IPI；
  - `AddressSpace::lock` 叶锁、shootdown 线程态 IF=1、等待段不持任何 IF=0 自旋锁；`host.lock` 只做
    短临界区。
- `msync(MS_INVALIDATE)` 现有路径（`do_msync` 持有 `i_rwsem` 写 → `vfs_host_msync_range` → unmap →
  evict）与 kswapd/mem_wiring 并发时，必须保证同一 chunk 不被两者同时释放（引脚/latch/锁序或
  trylock 复核）；`msync` 的既有行为不能退化（0.2.2.5 验收）。
- `map_count` 语义待拍板（草案 §14 #9：计数 present PTE 还是逻辑映射；建议 present-only，回收决策
  主要用 `pin_count`，`map_count` 作为「有映射」快路）。

### 4.14 G14 — swap 窗口、入口与 ABI

现状：

- **无 `swapon`/`swapoff` syscall**：`src/include/abi/usercall_abi.h` 无对应常量；
  `src/user/syscall.cpp` 的 8K class 表与入口表无该项。若增加 syscall，按 §1「nr 外显摘除」：
  - 新调用号必须 `SPARROW_NR_*`（`> 0x1000`）并在 `usercall_abi.h` + `syscall.cpp` 私有 8K class 表
    与入口表同步；`rax` 只传完整 nr；用户态 shim/ABI 文档同步；版本号按 `uabi_versioning_draft`
    纪律（0.2 内新增私有调用是否改 patch/minor 由设计方按路线图定，内部 0.2.3 回收机制本身不占
    版本）。
  - `swapon/swapoff` 是否真做 syscall，还是仅 kshell 命令/内核 API，`vfs_0_2_draft` §14 未冻结；
    0.2.3 验收可用 kshell 驱动，但要有可复现启用入口。
- **窗口来源**：
  - `configs/vm_machine.cfg.default` 注释：A 盘 32GiB，p1 EFI 1GiB、p2 RavenFS 日志卷 1GiB、
    **p3 swap 8GiB**、p4 RavenFS 数据卷约 22GiB；`Docs/CICD/vm_resources_req.md` 确认分区布局；
    但 `configs/boot.cfg.default` 与 `src/include/boot/boot_cfg.h` 无 swap 键；`boot_cfg` 解析核心在
    `src/boot_cfg_praser/`（拼写历史保留）。机器 profile 在 `real_mechain_test/machines/<m>/machine.json`，
    机器事实不能写进 kernel 仓代码常量（宪法 §7.8）。
  - `bdev_create_dev_nodes()` 在 kernel NORMAL 路径建 `/dev/nvmexny` 与 GPT 分区节点
    `/dev/nvmexnypz`，但 bdev 表没有「这个窗口被 swap 占用」登记；`swap_area` 若直接打开
    `/dev/nvmexnypz` 或 `kblk::block_device` 窗口，需与 bdev/RavenFS 窗口不重叠（R16），需要最小
    占用检查/测试或由启动配置静态圈定。
  - `blk swap` / `blk wt` 只验证 Linux swap 头；0.2.3 是否在槽 0 写 Linux swap magic/version/UUID
    防呆、还是配置指定不写头，仍待拍板（`swap_design` §14 #4）。
- **`blk wt` 与真实盘安全**：`blk swap` 是只读探测；`blk wt` 会写分区并要求 Linux swap 头，属
  DANGEROUS kshell 人工测试，不是自动压力测试入口；0.2.3 压力验收不能依赖它直接改母版盘，应走
  VM 工作副本/专用盘。

### 4.15 G15 — 测试与判绿载体

当前入口（HEAD）：

- 宿主单测在 `tests/host/`（Makefile/各测试二进制），含 `kblk_fake_disk.h` 假盘；现有 bdev/tmpfs/
  vfs/S1-S4 测试；`tests/host/` 下不要新增自动 `tests/` 忽略规则，测试产物由 `tests/host/.gitignore`
  收口（宪法 §2.5）。
- 运行入口：`scripts/run/run-ci.sh [--accel tcg|kvm] [--cmd '<kshell command>']...`（2026-12-19 起
  已退役 tmpfs_test 命令与 `.tmt` 驱动，改为 SPDB_NET + e1000e 的 kshell 命令面冒烟，默认 `meminfo`）；
  `scripts/run/tcg-trace.sh`（默认 `kshell.frontend=0`，正常锚点 `##KSH_ABSENT##`，异常 PANIC/WF/TB/
  超时）；`scripts/run/human_launch.sh <Debug|Release>`；`dev_tools/kshell-ci/` 目前是辅助/audit 脚本，
  旧 `run-script.sh` 入口不存在，不引用。
- `scripts/kshell/` 有现有 `.txt` 命令脚本（bdev smoke、vfs smoke、mmap smoke 等）；没有 `.tmt`。
- `dev_tools/hygiene-check/check.py` 已在 `run-ci.sh` preflight（KURD 退役/旧错误码防回潮等）；
  0.2.3 新增代码必须过该门禁。
- 无：swap 槽分配/归还宿主测试（掐头去尾、双释放、多页连续槽）、swap-out/in 状态机测试（fake disk
  错误/延迟注入）、页等待队列唤醒测试、水位/kswapd 预算/轮转测试、混合压力脚本、多岛并发压力脚本、
  swap kshell 状态/观测命令（除现有 `meminfo` 之外）。

0.2.3 验收 `vfs_0_2_draft` §10.9 / `swap_design_draft` §13 是「真压力下三类页政策正确、校验和
一致、零分配、无递归、策略隔离/不过度换出」；需要明确：

- 压力规模：超过物理内存、止于 swap 容量内；`free_pages` 采样与水位可控；TCG 慢，建议 KVM 跑真压力
  + TCG 跑机制 smoke/回归（具体入口由设计方定）；多岛施压通过 kshell `run` 启多个岛，`wait` 收尸，
  用共享 tmpfs 文件/`MAP_SHARED` 制造跨岛共享页；跨进程同步不要依赖 `FUTEX_SHARED`（未落地）。
- 零分配断言：回收路径 `mem_wiring`/swap I/O 不得触发堆分配/`new`/FPA 分配；可用宿主单测计数钩子或
  运行观测定点，但需设计方给可判定判据；`kblk::bio` 未分片内联需确认 4K/32K 不超 `max_hw_bytes`。
- 计数器与 `meminfo`/`vmstat`（或扩展输出）核对；`bdevstat` 回归；TCG `##KSH_READY##` 前序切片全绿；
  反证项（把 shootdown 降级为 fire-and-forget 应能复现崩溃）由测试分支提供。

### 4.16 G16 — 群岛多进程并发边界

HEAD 已落地的群岛框架事实：

- `kshell` 是唯一的创建者与收尸者：`run` 异步创建并立即返回 `RUN tid=.. path=..`；可多个岛并发；
  `wait <tid> <max_us>` 轮询 zombie、打印终止/观测证据、`release_user_process` 收尸、dump per-tid stdio；
  `procs` 中序遍历 `process_registry` 只列 `PROC_FLAG_KSH_SPAWNED`；`logs <tid>` 运行中可按 tid 读日志；
  `kill <tid>` 只置 `kill_pending` + 组终止 pending，victim 在安全点自裁，不远程拆 PCB/资源；
  所有岛共享同一 kshell view/tmpfs 根；`MAP_SHARED` 文件映射跨岛共享物理页；无 fork/clone/execve，
  无进程间父子/wait4/reparent（0.4）；跨进程 futex `FUTEX_SHARED` 未落地。
- `process` PCB 持 `as`/`vm`/`image_inode`/`view`/`cwd`/`fds`；`release_user_process` 先等全组线程
  离核，再 `process_release_resources` 拆登记树 → 逐 interval unmap/teardown → AS/PCB/fd/view；
  `ummu_interval_teardown`/`ummu_host_unmap_range` 是当前拆除路径。
- 每进程 `mem_obs` 只记 anon 当前/峰值/累计/释放，`proc_report_obs` 打印；无全局 RSS 记账，无
  OOM-killer。
- 锁：`process_registry_lock` 叶锁；`process::threads_lock` 叶锁；`release_user_process` 的线程离核
  等待与 kshell 单线程收尸；新增锁序已入 `LockDiscipline.md`。

对 0.2.3 的影响（必须纳入施工/验收）：

1. **共享页的回收**：同一 tmpfs inode 可被多个岛以 `MAP_SHARED` 映射到不同 AS 的不同 VA；`host.rmap`
   上有多条 binding、多个 `owner_interval`/AS。`mem_wiring` 选 victim/换出/丢弃前必须按全 host 收集所有
   AS（或按首版 `map_count>0` 跳过映射页），后续 unmap-first 要等所有目标 AS 的 PTE 清掉+ACK。
2. **多岛并发访问与换入**：一个岛 fault SWAPPED 页进行换入，另一个岛也可能 fault 同一 chunk；
   `SWAP_IN` latch、页等待队列、fault 重查必须原子，不能让两个岛各自分配帧覆盖 `real_address`。
3. **teardown 与 kswapd 竞态**：岛退出/被 kill 时 `release_user_process`/`ummu_interval_teardown`/
   `vfs_private_invalidate` 与 kswapd 的 `mem_wiring`/`host.lock`/rmap 收集可能并发；回收不得持已
   释放 AS/host 指针；host/tree 生命周期的引用/保活协议（G8/G13）必须覆盖这一场景。
4. **压力测试形态**：可用多个 `run` 岛同时分配/读写冷页，借共享 tmpfs 文件做跨岛共享页验证；
   跨岛同步用文件/睡眠/共享 fd 读写，不依赖未落地的 `FUTEX_SHARED`；`kill`/`wait` 后确认无 UAF/
   泄漏（BCB free_bytes / 宿主测试计数）；压力止于 swap 容量内，不测 OOM（0.4）。
5. **观测口径**：每岛 `mem_obs` 可用于报告单岛 anon 占用/峰值，但全局 `Cached/Swap*` 必须来自统一
   全局账本（G10），不能把各岛 `anon_pages_cur` 简单相加当页缓存/共享页总量。
6. **锁纪律**：新增 `mem_wiring`/kswapd 不得与 `process_registry_lock`/`threads_lock`/进程收尸锁
   形成嵌套；登记相应锁序/引用协议（G11）。

---

## 5. 依赖顺序（调研建议，非施工授权）

> 机制先于施压、元数据先于 I/O、宿主先于 kswapd；每步应可编译 + 有宿主测试。
> 12-21 已定的策略/预算口径直接纳入，不再重开已拍板项。

| 步 | 内容 | 对应缺口 |
|---|---|---|
| **0** | 拍板：state/flags 命名与 `BORROWED`/`SWAP_IN` 编号冲突、`kAccessed` vs `REFERENCED`、`SWAPOUT` 位；`reclaim_policy` 字段落点与各宿主 publish 前初始化点；`mem_wiring` 签名/errno/旧 `evict` 收口；页等待队列实现与锁序；首版 `map_count>0` 跳过与后续 unmap-first 时间表；swap 槽粒度/多页 chunk 降级；水位配置位置与口径；swap 窗口/入口与是否写 swap 头；`kAccessed` 写者点位；统一计数口径 | G1/G2/G3/G5/G6/G8/G9/G10/G11/G12/G13/G14 |
| **1** | 元数据与基础设施：chunk state/flags 扩展 + 槽编码 helper + `content_tree` 加 `reclaim_policy`/`page_wait`/per-tree 游标（或侧表）+ `retire_chunk`/各宿主按 state 释放预留分支 + `kAccessed` 写者/CLOCK helper 骨架 + 锁纪律登记；宿主单测先覆盖元数据/静态断言/等待队列 | G1/G2/G7/G11 |
| **2** | swap 核心（无宿主接入）：`swap_space`（BCB_fnd_V5 无 cache 包装、掐头去尾、四道护栏、单位换算）+ `swap_area` + 槽编码/解码 + kblk 同步读写封装 + 窗口占用/alias 校验 + 槽归还/teardown 挂钩；宿主单测覆盖 fake disk、掐头去尾、双释放/错阶、多页连续槽、失败注入、零分配断言、无 cache 压测 | G6（+G14 窗口） |
| **3** | 宿主回收与换入：给 pure_mem/private/tmpfs/bdev 按设计上 `reclaim_policy` + `mem_wiring`（公共 CLOCK helper + eligibility）；`pure_mem`/tmpfs/private 的 swap-out/in + 等待唤醒 + 多页 chunk；`private_file` BORROWED 跳过/源 `borrow_count>0` 跳过；bdev `writeback_drop` 的 clean drop/dirty sync+drop 接入；首版跳过 `map_count>0`；rmap unmap-first + 多 AS/teardown 保活协议在宿主测试验证后再接核 | G3/G4/G5/G7/G12/G13/G16 |
| **4** | kswapd + 水位 + 计数：存活链遍历快照/宿主引用保活 + per-tree 游标/CLOCK 调度 + 架构无关 kswapd 线程（`creat_kthread`）+ 低/高水位唤醒/预算轮转/空转跳过 + 全局 VM/页/swap 计数器 + `meminfo`/`vmstat` 扩展（与未来 `/proc` 同源）+ 多岛压力脚本 | G8/G9/G10/G15/G16 |
| **5** | 硬化与验收：bdev/INODE 统一 shrinker 调用路径 + 映射页 unmap-first 放开（如本刀排入）+ 多岛并发混合压力 + TCG/KVM 回归 + 反证项（shootdown 降级复现） + 前序全绿/无 PANIC | G5/G11/G15/G16 + 全部验收 |

> 若设计方决定 0.2.3 首版不放开 `map_count>0`（12-21 已写「首版跳过」），步 3/5 的 unmap-first
> 可后移，但验收中的「压力下三类页」需明确映射页跳过口径与测试覆盖，不能把「跳过映射页」误判成
> 「已验证换出映射页」。

---

## 6. 与 `vfs_0_2_draft` §10.9 / `swap_design_draft` §13 验收项对照

| 验收项（综合 §10.9 与 12-21 §13） | 当前缺什么 |
|---|---|
| 1 anon 换出（tmpfs + `pure_mem_t`）：超物理内存 → 换出到原盘窗口 → 再访问（被动换入）校验和一致；槽编码/位图双向一致；teardown 后 BCB `free_bytes` 回满（swapoff 0.2 不做，以 teardown 对账代替） | G1/G2/G3/G4/G6/G7/G13 |
| 2 bdev 干净页丢弃：只读页缓存超内存 → kswapd 丢弃 → 再 fault 从 kblk 重读一致 | G5（unmap/map_count）+ G8/G9/G10 + G16 |
| 3 bdev 脏页写回：读写 mmap 脏页超内存 → kswapd `sync` 写回 → drop → 重读一致；`Dirty/Writeback` 回落 | G5 + G8/G9 + G10（当前仅 `bdevstat`，`meminfo` 无 Writeback） |
| 4 混合压力：anon + tmpfs + bdev-dirty 同存，三类页各走对政策；无「换入需换入」递归；回收途中零分配 | G3/G5/G6/G8/G9/G10 + G16 |
| 5 并发（换出竞态）：SMP 双核/多岛下 kswapd 持续换出 + 另一核/另一岛高频读写同一批页，写访问阻塞到换出落地→换入→写，不丢写；连续多轮无 UAF/三重故障/PANIC；fire-and-forget 反证可复现崩 | G5/G11/G13/G16 |
| 6 无递归/无死锁：swap 压力下同时读文件（含跨岛共享 tmpfs/文件） | G4/G6/G11/G13/G16 |
| 7 计数器口径：`SwapTotal/SwapFree/SwapCached`、`Cached/Dirty/Writeback`、`pswpin/pswpout` 与实际一致；kshell `meminfo`（或新增 vmstat）核对；0.2.7 收口 `/proc` | G6（swap 计数）+ G10（统一数据源/输出） |
| 8 边界：压力止于 swap 容量内，不触发 OOM（OOM 0.4）；swapoff 不在本刀验 | G9/G14（容量预算/OOSwap 语义/不杀进程） |
| 9 策略隔离与借用保护：同 `CONTENT_INODE` 下 tmpfs 走 swapout、RavenFS/bdev 走 writeback_drop，由 `tree.reclaim_policy` 生效；`private_file_t` BORROWED alias 不被换出；源 `borrow_count>0` 不被换出；首版 `map_count>0` 不被驱逐 | G3/G7/G12/G13/G16 |
| 10 不过度换出/不先 OOSwap：小压力只回收到 high watermark；有 clean/dirty 文件页时优先 drop/sync，swapout 接近 0；swap 槽不足时页留 RESIDENT、不杀进程；`mem_wiring` 不超 `budget_pages`；`scanned_chunks` 大而回收 0 的树被轮转跳过 | G8/G9/G10/G15 |
| 回归：TCG `##KSH_READY##`、无 PANIC、前序切片全绿；多岛 `run/wait` 回归；宿主单测全绿 | G15/G16 |

> 2026-12-29 swapoff 切片补记：上表为阶段 8 当时的调研/缺口语境，保留作历史。
> `swapoff` 全量排干与 VFS/bdev/kshell 入口已实现（见顶部补记与
> `vfs_0.2.3_execution_plan_draft.md` 新增「swapoff 切片」节），其验收项
> （宿主/TCG/KVM + LpVice 实体机轮次、数据校验、槽/计数/帧归零与复用）以
> `vfs_stability_ledger_draft.md` §5.6 为准（宿主 39/39、TCG 14/14、KVM 16/16、
> LpVice mixed/kill_teardown/reuse 三轮均 PASS）；TRIM/discard 仍不在范围。

---

## 7. 明确不在本刀（避免范围膨胀）

- **OOM-killer**（0.4；依赖多进程 + RSS 记账；0.2.3 压力测试止于 swap 容量内，不杀进程）；
- **fork/clone/execve、进程间父子/wait4/reparent**（0.4 群岛真正多进程代号；当前只有 kshell 造岛/收岛）；
- **跨进程 futex（`FUTEX_SHARED`）**（`futex_0_1_draft.md` 将来项；压力测试不得依赖）；
- **TRIM/discard**（0.2.3 swapoff 切片 2026-12-29 已实现 `swapoff` 全量排干/入口，
  但明确**不做 TRIM/discard**、不清零 Linux/8B 头；旧「`swapoff` 不做」口径仅保留为
  阶段 8 历史；主动批量换回仅限 `swapoff` 切片定义的合流法）；
- **32K 槽聚合**（先 4K 正确性；32K 作为后续 patch，且要写清 4K 物理页如何映射进 32K 槽）；
- **swapfile over RavenFS**（0.2.6 第二刀；extent 预解析/零分配/pin/无递归）；
- **`/proc` 文件系统本身**（0.2.7；0.2.3 只保证计数器单一数据源、kshell `meminfo`/vmstat 可用）；
- **多 kswapd / 多核并行压力二次开发**（0.4；0.2.3 单 kswapd E1）；
- **多 swap area / 优先级 / 加密 / 压缩 / hibernation / zswap/zram**；
- **swap 页进入页缓存**（0.2 起明确禁止；swap I/O 走 kblk 直接旁路，否则递归/自噬）。

---

## 8. 待拍板清单（在 `swap_design_draft` §14 / `vfs_0_2_draft` §14 基础上收窄到 0.2.3）

> 已定项不重复问：slot 分配用 `BCB_fnd_V5`；外部包装 `swap_space` 无 `BuddyControlBlock` 缓存、
> 掐头去尾 + 四道护栏；4K 槽粒度建议；每树 `reclaim_policy` + 宿主类型 `mem_wiring` + 公共 CLOCK
> helper；全局水线 `target=max(0, high-free)`、`budget_pages` 为全局缺口上限非每树配额、分批轮转；
> 回收优先级 clean file drop → dirty file sync+drop → swapout；swap 槽纳入预算、无槽页留 RESIDENT
> 不杀进程、OOSwap 非独立 kill 事件；`private_file_t` BORROWED 跳过、源 `borrow_count>0` 跳过；
> 首版 `map_count>0` 跳过；`sync` 留作写回、旧 `evict` 收口；tmpfs/RavenFS 同 class 靠 policy 区分。
>
> 仍待拍板：

1. **`SWAP_IN` state 编号与 `BORROWED` 冲突处理**：重排/新增枚举值并同步 `chunk.h` 静态断言、布局
   测试；`SWAPOUT` / `REFERENCED` 是复用现有 `kAccessed` 及新增 flag，还是另定编码。
2. **页等待队列落点与实现**：per-`content_tree`（建议）还是更细；用 `task_wait_queue` 还是独立侵入
   队列；wait 队列锁与 `host.lock` 的嵌套/唤醒边界；等待者醒来重查责任。
3. **`reclaim_policy` 初始化入口**：`content_tree` 字段布局/位置；tmpfs/RavenFS/bdev/private/pure 的各
   自 publish 前设置点（`s_op` / inode 初始化回调 / host create helper）；`mem_wiring` 在
   `content_host_ops` 的具体签名、`res` 字段、错误码集合；旧 `evict` 是降为内部 helper 还是删除。
4. **swap 槽粒度/多页 chunk**：4K（建议）还是 32K；多页 chunk（pure_mem 默认 order=3）要不到
   `2^order` 连续槽时的降级/跳过策略；`swap_area` 位图/`swap_space` 无 cache 实测（落地前用无 cache
   的 `swap_space` 压测确认吞吐远高于 swap I/O）。
5. **swap 窗口/入口**：`swapon` 是 kshell 命令/内核 API 还是 syscall；若 syscall，具体 `SPARROW_NR_*`
   号、class（SHADOW vs BLOCK）、用户态 shim 与 `usercall_abi.h` 同步；窗口由 boot.cfg/配置 blob/
   GPT 分区/dev 节点/机器 profile 如何指定；是否在槽 0 写 swap magic/header；与 bdev/RavenFS 窗口的
   占用/alias 校验最小实现。
6. **`map_count` 语义与 unmap-first 启用时点**：present-only 还是逻辑映射；0.2.3 是否只做「首版跳过
   映射页」，unmap-first + 同步 ACK shootdown 放开映射页排在哪一刀；rmap 收集/AS/interval 保活协议
   （持 `vm.lock` 收集 vs 引用计数）与并发 munmap/teardown 的版本复核。
7. **kswapd 候选与遍历**：per-tree CLOCK 游标/候选链放 `content_tree` 还是侧表；`kAccessed` 写者/清位
   精确点位；是否抽检硬件 A 位；存活链遍历快照 + 宿主引用协议（anon/private 0→1 被拒与 INODE 0 活态
   的差异）；kswapd spawn 时机/CPU affinity/优先级/是否在 `kthread_ymir` NORMAL 路径；新 kthread ABI
   槽位若需要如何按 wrapper/core 分层。
8. **水位口径与配置**：低/高水位按物理内存百分比还是固定页数；boot.cfg 键名/`BOOT_CFG_SCHEMA`/
   默认值/非法值回退；MemTotal/MemFree/Cached/Dirty/Writeback/Swap* 的精确定义（含 tmpfs/private/
   bdev/RavenFS 归类、多页 chunk 折算）；FPA `get_free_bytes` 无锁近似是否可接受，还是需要可回收页
   原子账本；`FreePagesAllocator::alloc` 失败是否同步等待/重试回收。
9. **换入 I/O 失败语义**：`-EIO` 返回杀进程 / panic / 退化零页（不建议）；槽/帧泄漏防护；`SWAP_IN`
   失败回滚与等待者唤醒后的错误传播；`private_file` 源页 SWAPPED 时只读借用是促源换入还是私有
   播种走 `read_kernel`。
10. **计数器定义/命令**：`SwapCached` 在「换入即还槽」设计下的语义；`Cached` 是否含 tmpfs/private/
    bdev；`Dirty/Writeback` 是否含非 bdev 页；`pswpin/pswpout`/`kswapd_steal` 计数归属；`meminfo`
    输出格式扩展与兼容；是否新增 `vmstat` kshell 命令；0.2.7 `/proc` 同源字段映射。
11. **多岛并发竞态范围**：0.2.3 是否必须覆盖「多岛共享 tmpfs 映射 + 并发换出 + 并发 teardown/kill」；
    压力测试 spawn 多少个岛、跨岛同步方式（只用文件/睡眠，不依赖未落的 `FUTEX_SHARED`）；每岛
    `mem_obs` 是否需要在回收验收中纳入报告。
12. **当前测试断言更新**：tmpfs 现有 h4E2/h3E「SWAPPED 读写返回 `-EIO`、release 不 free 槽编码」断言
    在换入落地后改为「换入一致 + 槽归还」；`bdev_host` 的 `evict`/`bdevstat` 语义调整需同步测试与
    脚本。
13. **零分配路径核对**：kblk `bio` 在 4K/32K 下是否绝不堆分配（若可能分片，预分配/pin 策略）；
    `swap_space` 无 cache 实测；回收路径 `mem_wiring` 内不得分配/递归的宿主测试判据。

---

## 9. 参考与代码索引（HEAD）

- 切片/验收/版本纪律：
  - `Docs/vfs/vfs_0_2_draft.md` §5.5、§10、§11、§13（R13–R16）、§14
  - `Docs/MemoryManagement/swap_design_draft.md`（12-21 增补 §8–§13）、`content_tree_draft.md`
  - `Docs/MemoryManagement/chunk_layout_deself_flags_draft.md`
  - `Docs/MemoryManagement/h1_de_proxy_draft.md`、`h1_5_xarray_draft.md`
  - `Docs/vfs/vfs_0.2.2.5_bdev_inode_draft.md`、`vfs_0.2.2_tmpfs_mmap.md`
  - `Docs/LockDiscipline.md`（UMMU/VFS/进程登记树/等待队列行；memory 行未登记）
  - `Docs/CONSTITUTION.md` §3.2、§3.4、§3.4.2、§7.8、§9
  - `Docs/CICD/vm_resources_req.md`、`Docs/CICD/`、`Docs/one-time-docs/`
- 本次五项基线变化文档：
  - `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`
  - `Docs/SparrowOS_user_call/syscall_nr_class_table_draft.md`、`direct_syscall_abi_draft.md`
  - `Docs/Sched/kthread_abi_wrapper_contract_draft.md`
  - `Docs/error_handling_errno_refactor_draft.md`
  - `Docs/kshell_v2/`、`Docs/vfs/vfs_0.2.0.2_usercall_draft.md` 等按需查阅
- 代码（HEAD 路径）：
  - `src/include/ummu/{chunk.h,host.h,content_tree.h,ummu.h,page_index.h,process_vm_table.h,interval.h,fault.h,ensure.h}`
  - `src/ummu/ummu.cpp`（`retire_chunk`、pure_mem ops/load、`ummu_tree_registry_*`、`ummu_proxy_sweep_holes`、`ummu_mark_dirty_from_ptes`、`ummu_host_unmap_range*`、`ummu_interval_unmap_range`）
  - `src/include/vfs/{inode.h,writeback.h,private_file.h,vfs_types.h,open.h,path.h}`
  - `src/vfs/{writeback.cpp,inode_host.cpp,object.cpp,private_file.cpp,private_file_load.cpp,private_file_borrow.cpp,private_file_cow.cpp,private_file_premap.cpp,private_file_internal.h}`
  - `src/fs/tmpfs/{pages.cpp,pages_kernel.cpp,inode.cpp,super.cpp,dir.cpp}`
  - `src/fs/bdev/{bdev_host.cpp,bdev_registry.cpp,bdev_devnodes.cpp,bdev_nodes.cpp,bdev_ops.cpp,bdev_kshell_commands.cpp}`
  - `src/include/block_device.hpp`、`src/block/{block_kshell_commands.cpp,gpt.cpp,gpt_name.cpp,kblk_*.cpp}`
  - `src/include/memory/{BCB_fnd_V5.h,FreePagesAllocator.h,AddresSpace.h}`、`src/memory/{BCB_fnd_V5.cpp,FreePagesAllocator.cpp,FreePagesAllocator_BCB*.cpp,vm_interval_pages.cpp,mem_kshell_commands.cpp}`
  - `src/include/memory/kemalloc/`、`src/memory/kemalloc/sweeper.*`
  - `src/include/Scheduler/{kthread_abi.h,wait_queue.h,bq_system.h,sleep_sync.h,process.h,process_registry.h,obs.h}`
  - `src/arch/x86_64/Interrupts/kthread_abi_x64.cpp`、`src/include/arch/x86_64/abi/kthread_abi_x64.h`、`src/scheduler/{kthread_core.cpp,kthread_interfaces.cpp,process_registry.cpp,process_teardown.cpp,user_process.cpp}`
  - `src/arch/x86_64/boot/kthread_ymir.cpp`、`src/arch/x86_64/boot/kinit.cpp`
  - `src/include/Scheduler/process.h`（`mem_obs`/`PROC_FLAG_KSH_SPAWNED`）、`src/include/user/user_obs.h`、`src/user/{proc_report.cpp,kshell_proc_commands.cpp,process_create.cpp,group_terminate.cpp,syscall.cpp}`
  - `src/include/abi/usercall_abi.h`、`src/user/usys_{mm,vfs,process}.cpp`
  - `src/boot_cfg_praser/`、`src/include/boot/boot_cfg.h`、`configs/{boot.cfg.default,vm_machine.cfg.default,run-ci.boot.cfg}`
  - `src/include/fs/bdev/bdev.h`、`src/include/fs/tmpfs/{tmpfs.h,tmpfs_inode.h,tmpfs_pages.h}`
- 测试/工具入口：
  - `tests/host/`（`kblk_fake_disk.h`、各 `*_host_test.cpp`、`tmpfs_host_test.cpp`、`BCB_16g_stress.cpp`、`tests/host/.gitignore`）
  - `scripts/kshell/`（现有 SCRIPT `.txt`）、`scripts/run/run-ci.sh`、`scripts/run/tcg-trace.sh`、`scripts/run/human_launch.sh`
  - `dev_tools/hygiene-check/check.py`、`dev_tools/kshell-ci/`、`dev_tools/fpu-vector-check/check.sh`、`dev_tools/spdb/`
  - 关键提交锚点：`df800477`（0.2.2.5 S1 通用回写/驱逐）、`794c432e`（chunk 去自描述/显式 XArray 键）、`9c52d36c`（S3a BORROW）、`dce68cc9`（S4 收口）、`60eabab8`（kthread ABI wrapper 拆分）、`67bde09d`（调用号去 class 位）、`792ea13e`/`f12610da`（KURD 退役）、`88ba89bc`/`86d75ea7`（12-21 回收策略/mem_wiring/预算文档）、`4cf21947`/`dc5106b6`（群岛式进程命令）
