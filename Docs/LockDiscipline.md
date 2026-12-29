# LockDiscipline.md — SparrowOS 锁纪律与锁分法

> 定位：**锁的唯一总表**——分法（taxonomy）/ 类型 / 锁序 / 临界区纪律 / 变更流程。
> `Docs/CONSTITUTION.md` §3.3 只保留硬规则与本文指针；子系统细节留在各自 spec。
> 机制实现：`src/include/util/lock.h`。本文只写「怎么选、怎么排、怎么改」。
> 状态：draft — 2026-10-26（等设计方确认后升 spec）

---

## 一、锁分法：按临界区性质选锁

| 临界区性质 | 选什么 | 说明 / 反例 |
|-----------|--------|-------------|
| 只防同核重入，无跨核共享 | `interrupt_guard` | 只关中断不占锁；跨核保护缺失时不能用它冒充互斥 |
| 跨核互斥，且可能被中断路径获取 | `spinlock_cpp_t` + `spinlock_interrupt_about_guard` | **唯一正确姿势**；裸 `lock()` 后手动 `cli` 是已知死锁写法 |
| 全局表读多写少 | `spinrwlock_cpp_t` + `spinrwlock_interrupt_about_{read,write}_guard` | 写者独占，读者共享；不要用普通 spinlock 把读打串行 |
| 宁失败不等待（诊断/统计/可能已被中断持有） | `spintrylock_cpp_t` + `spintrylock_try_guard`（失败即退）/ `spintrylock_spin_guard`（自旋） | trylock 是**策略**，不是掩盖锁序问题的手段 |
| 等待期间必须开中断 | `enable_interrupt_guard` | 只能用于**不持 IF=0 锁**的段；否则开了中断就可能被同核重入打断自己 |
| 需要「睡到事件发生」 | 不用锁：`task_wait_queue` + task 状态机（`block_if_equal`） | 自旋锁上睡眠 = 必死；见 `Docs/Sched/block_if_equal_pointer_draft.md` §二 |
| 线程态、临界区可能较长（含堆分配 / STL 节点），允许睡眠 | `kmutex` / `krwlock` / `ksemaphore` + 配套 guard（`Scheduler/sleep_sync.h`） | FIFO 点唤醒、不惊群；**禁止**在 IRQ / IF=0 内使用；见 §三.4 |
| 单写者计数器 / 只读诊断字段 | 不加锁，写注释标「单写者」 | 例：`cq_complex::interrupt_count` 仅中断路径累加 |

**反模式（禁止）：**

```
❌ 裸 spinlock_cpp_t::lock() + 事后 cli        // 线程持锁 → IRQ 重入 → 同核自旋死
❌ 用可重入锁兜底设计错误                      // 已弃用，见 §七
❌ 用 trylock 循环硬等，代替理清锁序
❌ 在 IF=0 临界区内 sleep / 等待 / 开中断
❌ 用「一把全局大锁」解决局部竞争             // 除非低频且已在本表登记理由
```

---

## 二、锁类型清单（`src/include/util/lock.h`）

| 类型 | 语义 |
|------|------|
| `spinlock_cpp_t` | 简单自旋互斥，不认 CPU、不关中断 |
| `spinrwlock_cpp_t` | 读写锁（读者共享 / 写者独占） |
| `interrupt_guard` | 进入关中断，退出还原原 IF |
| `enable_interrupt_guard` | 对偶：进入开中断，退出还原；RPC/等待段专用 |
| `spinlock_interrupt_about_guard` | ctor 先 `cli` 再 `lock`；dtor 先 `unlock` 再还原 IF |
| `spinrwlock_interrupt_about_read_guard` / `..._write_guard` | 同上，读写两版 |
| `spintrylock_cpp_t` + `spintrylock_try_guard` / `spintrylock_spin_guard` | 尝试型锁，失败返回 / 自旋 |
| `kmutex` + `kmutex_guard` | 可睡眠互斥（FIFO 严格交接；`try_lock` 非阻塞、不排队） |
| `krwlock` + `krwlock_shared_guard` / `krwlock_unique_guard` | 可睡眠读写锁（FIFO；队首连续读者批唤醒，写者单个交接） |
| `ksemaphore` + `ksemaphore_guard` | 可睡眠计数信号量（P 只能线程态；post 可在 IRQ） |
| ~~`reentrant_spinlock_cpp_t`~~ | **已弃用**（commit c4a7438），不再新增调用点 |

---

## 三、锁序总表

### 3.1 全局层级（调度器 / BQ / NVMe）

```
调度链：
task_wait_queue::lock  >  task_lock  >  sched_lock
      最高                             最低

NVMe（与调度链正交，只在 IRQ/提交路径内部成立）：
cq_lock  >  sq_lock            （等待位就挂在 sq_lock 下，之后接 task_lock）
```

- 允许从高层往低层嵌套；**禁止逆向**。
- 两个**不同**的 `task_lock` 之间没有固定顺序 → 禁止同时持有（ABBA）。
- `task_wait_queue::lock` 保护链表本体出入；「读谓词 → 入队」必须在其内部完成（§七.5）。
- 句柄系统（`container_lock` / `block_queue::qlock` / `bq_id_t`）已于 2026-11-06 第 4 跳整体
  退役（§七.7），调度链上不再有它们的位置。
- NVMe 的 `cq_lock` / `sq_lock` 是子系统内部锁，**不进调度链**：`cq_lock` 只护 CQ 环状态
  （仅 IRQ 路径持有），`sq_lock` 护 SQ 环位图、完成谓词与每 cid 单槽等待位；
  提交/清理路径只碰 `sq_lock`。自 2026-11-25 起 **NVMe 不再有等待队列锁**：
  等待侧写槽、中断侧取槽都在 `sq_lock` 内，唤醒（`bq_flush_pending`）在出锁后做，
  其内部才接 `task_lock`。
- 控制器生命周期状态 `NVMe_Controller::state` 是**原子变量**（acquire/release，
  迁移用 CAS），不属于锁登记表。提交闸门在 `sq_lock` 内只读它一次；
  `offline` / `shutdown` 的封口（`seal_submission`）逐个拿 `sqs[qid].sq_lock`，
  不新增锁、不改变 `cq_lock > sq_lock` 的层级。
- 详细路径对照见 `Docs/Sched/block_if_equal_pointer_draft.md` §二 与
  `NVMe_interrupts.cpp` 头注释。

### 3.2 子系统锁序

| 子系统 | 锁序 | 权威位置 |
|--------|------|----------|
| Scheduler（`block_if_equal`） | `task_wait_queue::lock > task_lock > sched_lock`；单槽版（调用号 9）为「调用方锁 > task_lock」；`sched_commit_publish` 在 `prev->task_lock` 内完成「换登记 + 补投 wake_pending + 清 `leaving`」，三者不可拆开（2026-11-30 丢唤醒修复）。`leaving` / `running` / `in_sched` 的宿主自收归跳 1 起为每核结构体 `each_cpu_sched_cmplx` 的字段（原 `g_cpu_leaving[]` 等 .bss 数组）；`sched_lock` 的宿主自收归跳 2 起为 `each_cpu_at(pid).sched.sched_lock`（原 `global_schedulers[pid].sched_lock`）——锁类型、锁序、保护对象均未变。`kill_waiter_on_death` 先释放 victim→task_lock，再取 waiter→task_lock，**两把 task_lock 不嵌套** | `block_if_equal_pointer_draft.md` §二 / §七.10 / `per_processor_scheduler.cpp` 交接段注释 / `src/scheduler/kill_waiter.cpp` |
| 组终止 / hres 唤醒 | `task_lock` 与每核 deadline 队列**不嵌套**：`send_pending` 在 `task_lock` 内只置 pending / 记 `sleep_hit` / `futex_hit` 与 running 目标的 `sched_owner_cpu`（锁外再发定向 resched IPI），出锁后才调 `ktime::timer_cancel_sync`（跨核 returnable IPI，等属主核摘节点 / 等回调跑完）或 `futex_wake_killed`；再取 `task_lock` 做 `set_ready`，最后取 `sched_lock` 入 ready。顺序：`task_lock →（出锁）→ deadline 队列/IPI →（出锁）→ task_lock → sched_lock`。前提：调用点必须在 priv shadow（IF=1、任务 priv_stack）上，绝不能在 int-227 每核 TSS 栈开中断（会触发 `kthread_common_save` OOR）。D6 kshell `kill <tid>` 也在 `threads_lock` 内快照线程后于锁外逐个调 `send_pending`（不嵌套 `task_lock`） | `src/user/group_terminate.cpp` 头注 / `Docs/SparrowOS_user_call/user_terminate_signal_draft.md` §3.2 / 草案 `kshell_archipelago_multiproc_draft.md` §7.1 |
| 进程登记树（D5，2026-12-18） | 新增全局 `process_registry_lock`（`spinlock_cpp_t` + irq-save guard）为**叶锁**：只保护全局侵入红黑树 `g_process_registry`（根/旋转/节点 `queued` 位）的 insert / erase_node 与查找 / 中序快照（快照在锁内只拷贝 pid/path/flags/launch_us/state/exit 字段）；锁内不分配、不睡眠、不取 `task_lock` / `process::threads_lock` / 任何其它锁；`process::path` 深拷贝在锁外（先分配、后插树），摘除在 `process_release_resources` 最前（先于资源拆除与 PCB 释放） | `Scheduler/process_registry.h` / `src/scheduler/process_registry.cpp` / 草案 `kshell_archipelago_multiproc_draft.md` §4 |
| 日志 | `DmesgRingBuffer_v2::lock`（`kernel_ring()->lock`）为**唯一写者锁 + 快照读锁**；叶锁，临界区内禁止 I/O / printk / 解析 / 分配。panic 旁路豁免（见 §四.5） | `kcirclebufflogMgr.h` |
| r8169 TX | `tx.ring_lock` 独立；与 `tx_entry[].waitq.lock` **不嵌套**（ISR 锁内只收索引，出锁后才 pop/flush） | `r8169_kernel_tx.cpp` 头注释 |
| e1000e 作业面（H1.5） | `g_job_log.lock` 与 `g_job_lock` **互不嵌套**，也不与 device 的 `TX_lock` 嵌套（作业体先出环锁/状态锁，再调设备 API；反之亦然） | `e1000e_kshell_commands.cpp` 头注释 |
| e1000e / r8169 RX（正式接口；生产单槽 + 保留深槽环） | `rx_sink_lock`（e1000e `g_rx_sink_lock` / r8169 `g_rx_sink_lock`）与掩码锁（e1000e `rx_mask_lock_` / r8169 `intr_mask_lock_`）**互不嵌套**（ISR 掩码段在 sink 段之外/之后；`rx_stop` 先取掩码锁并放锁 → 有界等待/落地（e1000e 另有 10 ms 等待，r8169 的 10 ms 在拆环内）→ 取 sink 锁 quiesce → 锁外拆环）。sink 锁内的槽锁嵌套为 `rx_sink_lock > 生产单槽 spdb_rx_slot_t::g_slot.lock`（保留深槽环为 `rx_sink_lock > spdb_rx_ring_t::lock`），唤醒侧 `bq_flush_pending` 在槽锁外、sink 锁内取 `task_lock`；整体锁序写作 `rx_sink_lock > 槽锁 > task_lock`（sink→task 由 flush 成立、槽→task 由等待落槽成立，**无三锁同持**），**单槽与深槽环不同时挂载**（同一 `rx_class_t::spdb` 槽位，生产前端 `spdb_frontend.cpp:756-763` 启动 `spdb_rx_slot_start`；`spdb_rx.cpp` 深槽环保留待 S5）。持锁范围：**deliver** 在 sink 锁内回调，槽锁内拷帧/取 consumer，**出槽锁**后 `bq_flush_pending`（但 sink 锁仍持有）；**等待** `block_if_equal_slot` 持槽锁再取 `task_lock`（`slot.lock > task_lock`），不持 sink 锁；**出锁唤醒** 只把 consumer 在槽锁内取走、锁外 flush；**注销** `rx_sink_unregister` 取 sink 锁摘表（返回后无在飞 deliver），随后另取槽锁清槽，不双持槽锁+sink 锁 | `Docs/NIC_I219/e1000e_rx_formal_draft.md` §2/§3；`src/net/spdb/spdb_rx_slot.cpp` 头注；`src/net/spdb/spdb_rx.cpp` 头注；`src/arch/x86_64/core_hardwares/{e1000e,r8169}/device_v1_rx.cpp` 锁序注释 |
| 内存 | **未登记**（见 §八） | — |
| UMMU（v0.0.0 / H1 / H1.5） | `process_vm_table::lock > content_host_t::lock`（即 `pure_mem_t::host.lock`，H1 单锁保护 `page_index_t（XArray）` + `rmap` + `window_size` + `refcount`）；`host.lock > kemalloc bin/extent`（XArray 节点分配/释放在 host.lock 内，沿用 §3.4.1 受控例外）；`content_tree` 存活链**每桶一把 `g_tree_registry[b].lock`**：**常规路径**（插入/删除/计数）为**叶锁**，与 `host.lock` **不嵌套**（插入随机选桶 / try_lock 退让，删除按 `reg_bucket` 定位）；**唯一扫描例外**：`ummu_tree_registry_scan` 在桶锁内只做 `host_ref` 短取引用，形成 `g_tree_registry[b].lock > content_host_t::lock` 的短嵌套边（见 §五 `g_tree_registry[b].lock` 详细登记）；**禁止反向 `host.lock → g_tree_registry[b].lock`**，桶锁内不得分配/睡眠/I/O；`g_registry_init_lock > kemalloc bin/extent`（仅首次建桶数组）；`AddressSpace::lock` 也是叶锁，调用方必须先放掉 `vm.lock` 再调 `enable/disable_low_half_vm_interval`。**H-1（2026-12-15）**：`host.refcount` 归零后的 `ops->release` 回调在 `host.lock` 释放之后（锁外）调用，回调不得反向重入 `host.lock`；本跳未改变既有锁序。**S3a（2026-12-15）**：`ummu_host_unmap_range_filtered`（ALL/BORROWED/OWNED）沿用同一两段式（host.lock 内按 alias 自身 `in_window_off/order` + `chunk_phys_base` 拷快照 → 锁外 AS 清 PTE/TLB → 回 host.lock 扣 `chunk.map_count`）；`BORROWED` 退休/释放只在源 `host.lock` 内 `borrow_count--` 后锁外 delete，绝不 FPA free 源帧；新增（无新锁）双 host 嵌套顺序 `i_lock > source.host.lock > private.host.lock`（借用建立、源失效摘 alias），禁止任何反向边 | `src/include/ummu/ummu.h` 头注释、`src/ummu/ummu.cpp` 注册表段、`src/user/syscall.cpp`、`src/scheduler/user_process.cpp` |
| UMMU 0.2.3 阶段 2 / 规划（R1/R2/R3） | **page_wait（已落地）**：`content_tree::page_wait.lock`（= `task_wait_queue::lock` 实体）为 per-tree 等待锁，锁序 `task_wait_queue::lock > task_lock > sched_lock`；**与 `host.lock` / `vm.lock` / `i_lock` / `AddressSpace::lock` 互不嵌套**（禁止 `host.lock → page_wait.lock` 与反向）；`page_seq` 由 `page_wait.lock` 保护（序数法：判谓词+入队同锁、`content_page_wake_all` 锁内 bump+pop、出锁 flush）；`clock_cursor_off` 与页索引/rmap 同由 `host.lock` 保护。**A/D 收割（已落地接口骨架）**：`ummu_harvest_pte_ad` 两段式（`host.lock` 固定栈快照 binding → 放锁 → `AddressSpace::scan_clear_pte_ad` 在 AS 写锁内 CAS 清 A/D、出锁 `invalidate_low_half_range` 等 ACK → 回 `host.lock` 写摘要）；不建立 `host.lock → AddressSpace::lock` 边；调用方线程态 IF=1、不持 `host.lock`/`i_lock`/`vm.lock`/AS/任何 IF=0 自旋锁；回收路径零堆分配。**R1（阶段6已落地；实际实现见下一行阶段6）**：几何/bind_id 修改在 `vm.lock(write) > host.lock(irq-save)` 内完成，rmap 快照实际只持 `host.lock` + 原子 `as_try_get_reclaim`；**禁止 `host.lock → process_vm_table::lock`**；`host.lock` 内只允许原子回收引用/`host_ref`，不得取 AS/vm 锁、调 FPA/kblk、发 IPI、睡眠；回收全序 `host.lock(资格+latch+snapshot 引用) → (放) → AddressSpace::lock(清 PTE) → (放 AS) → shootdown 等 ACK(无锁 IF=1) → host.lock 版本复核/扣 map_count → (放) → as_put_reclaim → latched swap I/O/FPA`；`process_release_resources` 的 `dying`/drain 无锁等待，drain 完成前不得 purge/delete AS 或 delete vm；rmap 修改（bind/unbind/split/resize）的 `bind_id`/几何变更在 `vm.lock(write)` 下同时短持 `host.lock` 完成 | `Docs/vfs/vfs_0.2.3_research_draft.md` R1–R3；`src/include/ummu/{content_tree.h,chunk.h,host.h,ummu.h}`；`src/ummu/ummu.cpp`；`src/include/memory/AddresSpace.h`；`src/memory/arch/x86_64/AddresSpace_lowhalf.cpp` |
| UMMU 0.2.3 阶段 5（mem_wiring / 被动换入） | **无新增锁类型/锁序边**。`ummu_host_mem_wiring_common`：`host.lock` 内只做 CLOCK 游标/状态/资格快照与摘树；锁外调 `ummu_harvest_pte_ad`（固定栈 rmap 快照 → `host.lock` 放锁 → AS scan_clear_pte_ad 出锁同步 TLB 失效 → 回 host.lock 摘要）、`ummu_host_unmap_first`（零分配固定栈 `ummu_host_unmap_range_filtered` 快照 → 放 host.lock 逐 AS disable + `invalidate_low_half_range` 同步等 ACK → 回 host.lock 扣 map_count）、`ops->sync`（`chunk_dma_begin/clear kDirty` 短 `host.lock` → 锁外 I/O → 回锁复核/drop）、`ops->reclaim_unborrow`（源 inode `i_lock` 内短增 `i_borrow_hold` → 锁外既有 `vfs_private_invalidate_borrowed_range`/filtered unmap/drop alias → 回 `i_lock` 减闸）与引擎同步桥（`swap_storage_t::lock`/`global_swap_storages_lock` 叶锁、不嵌套 host.lock）；`content_page_wake_all` 仅在锁外调用。`ummu_host_wait_page_ready`：`page_wait.lock` 快照 seq → `host.lock` 判状态 → 锁外 swapin_async/wait（引擎内部短锁）→ `block_if_equal`（`page_wait.lock` 判谓词+入队）；**page_wait.lock 与 host.lock/storage.lock 仍互不嵌套**；IF=0 返回 `-EAGAIN` 不睡眠。回收路径零堆分配（固定栈批次 + 预分配 swap_io_pool）；阶段6 已补齐 R1 `bind_id`/AS 回收引用保活与多岛/teardown drain（见下一行） | `src/ummu/ummu.cpp`（`ummu_host_mem_wiring_common`/`ummu_host_wait_page_ready`/`ummu_host_unmap_first`）、`src/ummu/swap.cpp`（`swap_engine_*_sync`）、`src/ummu/chunk_release.cpp`、`src/{ummu/ummu.cpp,vfs/inode_host.cpp,vfs/private_file*.cpp,fs/tmpfs/pages.cpp,fs/bdev/bdev_host.cpp}`、`Docs/MemoryManagement/content_tree_draft.md` §9.2 |
| UMMU 0.2.3 阶段 6（多 AS/多岛并发与 teardown 保活，2026-12-22） | **无新增锁类型/锁序边**。`binding_t` 增 `bind_id/owner_vm/prot`；几何/bind_id 变更在 `vm.lock(write) > host.lock(irq-save)` 临界区内完成（`ummu_bind` / `ummu_interval_split` / `ummu_binding_resize` / brk 扩绑）。`ummu_host_rmap_snapshot` 只在 `host.lock` 内按 `bind_id` 升序零分配拷贝 + 原子 `as_try_get_reclaim`（dying 跳过），不取 vm/AS 锁；`AddressSpace::reclaim_state` 是无锁单字原子（bit63 dying + refs），`as_try_get_reclaim/as_put_reclaim/as_begin_destroy` 不是锁、可在 `host.lock` 内调用。回收全序保持：`host.lock(快照+AS回收引用) → 放 → AS.disable(叶锁) → AS.invalidate_low_half_range 同步 shootdown 等全部 ACK → host.lock 复核 bind_id 版本/扣 map_count → as_put_reclaim`；AS 引用覆盖快照到 ACK/记账全程，`process_release_resources` 先 `as_begin_destroy`，拆完 interval 后在 purge/delete AS 与 delete vm 前**无锁 drain `as_reclaim_refs()==0`**（线程态 `kthread_yield`，IF=0 自旋）。`ummu_host_mem_wiring_common` 改为**先原子拿 resident `kOnDma` latch 再 unmap-first**（被借用源页在 `ops->reclaim_unborrow` 的 `i_borrow_hold` 闸门内撤 alias + 拿源 chunk latch（新出参 `out_dma_gen`）后才释放闸门），ACK 后再复核同一 chunk/latch/pin==1/map_count==0/borrow==0 才调 `swap_engine_swapout_latched_sync`（引擎 `swapout_async_latched/swapin_async_latched` 不重复 begin）；`ummu_host_wait_page_ready` 在 `host.lock` 内单赢家 `chunk_dma_begin(swapped)`，其余等待者睡 `page_wait`（`page_wait.lock` 判谓词+入队同临界区），走 `swap_engine_swapin_latched_sync`，失败清 latch + `content_page_wake_all`；`borrow_alias`/`classify_pf_hit`/`pf_cow_pin_source` 拒绝源页 `kOnDma`；`ummu_host_scan_resident` 跳过 `kOnDma`；`page_wait.lock` 与 host/AS/storage 锁仍互不嵌套；回收路径零堆分配 | `src/include/ummu/{host.h,ummu.h,swap.hpp}`、`src/include/memory/AddresSpace.h`、`src/ummu/{ummu.cpp,swap.cpp}`、`src/memory/arch/x86_64/AddresSpace.cpp`、`src/scheduler/process_teardown.cpp`、`src/vfs/{inode_host.cpp,private_file_borrow.cpp,private_file_cow.cpp}`、`src/user/usys_mm.cpp`、`Docs/vfs/vfs_0.2.3_research_draft.md` R1/R2（host 侧冻结查询/-EBUSY 重试见下方 UMMU 0.2.3 swapoff 行） |
| UMMU 0.2.3 阶段 7（水位/kswapd/计数器，2026-12-22） | **新增一条短嵌套边与一个活动等待锁（见登记表）**。FPA `g_fpa_free_pages` 为无锁原子；alloc/free 成功路径更新后，alloc 仅在释放 `bcb.lock` 之后调 `vm_pressure_notify_if_low`（`vm_pressure_state::q.lock` irq-save，不嵌套 bcb/host/storage）；kswapd 线程态 IF=1 阻塞在 `vm_pressure_wait_low`/`vm_pressure_wait_seq_change`（`block_if_equal`，无超时兜底、无丢唤醒），`kswapd_shrink_cycle` 不持任何锁调 `mem_wiring`/`kthread_yield`，每棵用后 `ummu_host_put`。`ummu_tree_registry_scan` 仅在桶锁内做 `host_ref`（`g_tree_registry[b].lock > host.lock`，dying 拒绝 + ANON/PRIVATE 0→1 拒绝）；`vfs_inode_try_destroy` 在 `i_lock > host.lock` 内先置 `host.dying=1` 再置 `I_FREEING`，封死 unpublish 前 0→1 回升。`chunk_dma_begin/end` 与 `chunk_account.h` 的 Cached/Dirty/Writeback 计数为无锁原子，调用点仍持宿主/引擎锁；不新增高锁嵌套边 | `src/include/memory/{vm_pressure.h,vm_stat.h,FreePagesAllocator.h}`、`src/memory/{vm_pressure.cpp,vm_stat.cpp,FreePagesAllocator.cpp}`、`src/include/ummu/{chunk.h,chunk_account.h,kswapd.h,host.h,ummu.h}`、`src/ummu/{kswapd.cpp,ummu.cpp,swap.cpp,chunk_release.cpp}`、`src/arch/x86_64/boot/kinit.cpp` |
| UMMU 0.2.3 swapoff 路径（2026-12-29） | **无新增锁类型；沿用既有叶锁并明确不嵌套约束**。`swap_storage_t::lock` 保护 `active_`（保持到 Phase6 才清）/`swapoff_in_progress`/槽与计数器；`lookup_refs_` 由 `global_swap_storages_lock` 保护（不在本锁内访问）；`global_swap_storages_lock` 只做 `global_swap_storages[]` 发布/摘除/lookup pin；两锁与 `host.lock`/`gendisk::window_lock`/`AddressSpace::lock` **互不嵌套**。**storage 查找/保活两段式**：全局锁内取指针并 `lookup_refs_++`（`swap_storage_get_by_area`），放锁后再取 storage.lock；用毕 `put` 递减；`swap_global_status_snapshot`/`swap_global_reconcile` 在 global 锁内逐个 pin 拷指针数组，放锁后逐项访问再 put；`swap_engine_release_slot_for_area`/`swapin/swapout sync` 桥同口径。swapoff Phase6 在 global 锁内确认 `global_swap_storages[area]==this` 后置空摘表，放锁后线程态等待 `lookup_refs_==0`（不得持 global/storage 锁自旋或睡眠），等归零后才允许调用方 delete storage。**冻结查询桥** `swap_engine_area_swapping_off` 经 global 叶锁 lookup pin 取 storage 并保活，放锁后取 storage.lock 读 `swapoff_in_progress`，再 global 锁内 unpin（叶锁不嵌套，不分配/不睡眠）。`ummu_host_wait_page_ready` 在 SWAPPED&&!kOnDma 时**放掉 `host.lock`** 后查询冻结；未冻结再重取 `host.lock` 复核同一 chunk 仍 SWAPPED/!kOnDma/同 area 并 `chunk_dma_begin(swapped)`；latched swapin 同步桥返回 `-EBUSY`（冻结/瞬时忙）时 `continue` 重取 snap 重查而非上抛（引擎 wrapper 已清 latch+wake）；`page_wait` 序数法等待保持 `page_wait.lock` 与 host/storage 互不嵌套；IF=0 返回 `-EAGAIN` 不睡眠。**Phase1 扫描**沿用唯一短嵌套 `g_tree_registry[b].lock > host.lock`（桶锁内只 `host_ref`，放桶锁后 `host.lock` 内只收集/置 `chunk_dma_begin(swapped)` latch）；FPA/kblk/`new`/`ummu_host_put`/`page_wait`/`content_page_wake_all` 全部在无自旋锁、线程态 IF=1；`host.lock` 与 `storage.lock`/`global_swap_storages_lock` 仍不嵌套（Phase5 提交在 host.lock、还槽在 storage.lock 分两段）。**唤醒顺序**：Phase1-5 失败回滚先清全部 latch → 解冻 → 锁外按 host 去重 `content_page_wake_all`；Phase5 成功提交后同样锁外按 host 去重 wake；`content_page_wake_all` 不得持 host/storage/page_wait 锁调用。tmpfs `truncate`/`punch_hole` 对非 RESIDENT busy（swapoff latch 的 SWAPPED+kOnDma/FAULTING）在 `i_rwsem` 线程态锁外走 `ummu_chunk_release_wait`（`page_wait` 序数法）等落地后重试，IF=0 不睡眠；RESIDENT+kOnDma、pin/borrow 仍按既有 defer/skip。`ummu_proxy_sweep_holes` 遇 busy（含 swapoff latch）按延迟退休跳过（可能处于 IF=0，不睡眠）；竞态下 `deferred_busy` 由 `ummu_chunk_release` fail-closed 放回原 key，不丢槽/帧。`g_bdev_table_lock` 扩保护 `bdev_entry_t::{swap_storage,swapoff_busy}`（仅短读写指针/标志，`stg->swapoff()`/I/O/FPA/睡眠全在锁外）；`gendisk::window_lock` 在 Phase6 摘全局表后、delete storage 前逐 interval `window_unregister`（不持其他锁）；`s_vfs_lock(shared)` 内 `vfs_swapoff` 只 walk + 取 rdev/inode 引用，回调在锁外（与 `vfs_swapon` 同构） | `src/ummu/ummu.cpp`（`ummu_host_wait_page_ready`/`ummu_proxy_sweep_holes`/`mem_wiring`）、`src/ummu/swap.cpp`、`src/ummu/chunk_release.cpp`、`src/fs/tmpfs/pages.cpp`、`src/fs/bdev/{bdev_ops.cpp,bdev_registry.cpp}`、`src/vfs/open.cpp`、`Docs/MemoryManagement/swap_engine.md` §6/§7 |
| UMMU 0.1 VMA 生命周期闸门（2026-12-28，安全修复） | **无新增锁类型/锁序边**。`ummu_interval_t::{active_users,dying,shared_file,shared_file_writeable}` 不再裸读裸写：`dying` 迁移与 `active_users` 0→1 租约获取同在 `process_vm_table::lock` 内完成（`ummu_interval_try_hold/mark_dying`）；租约释放（`ummu_interval_put`）是原子减，锁外执行；`munmap` / `brk_shrink` / 进程收尸先在 `vm.lock(write)` 内 `mark_dying + erase/pop`，放锁后 `ummu_interval_wait_quiescent` 等 `active_users==0`（线程态 `kthread_yield` / IF=0 自旋），再清 PTE、`ummu_interval_teardown_sweep`。`mmap_reserve_va` 在同一 `vm.lock(write)` 内完成 VA 分配、interval 插入、`ummu_bind` 与 fault 发布，`content_host_t::lock` 仍是内层短锁；`do_mprotect` 在同一写锁内以 `interval->shared_file/shared_file_writeable` 拒绝只读 fd 的 `MAP_SHARED` 写升级。`ummu_fault_default` 在 priv shadow 重取 VMA 租约；租约等待不得持 `vm.lock`/`host.lock`/AS 锁 | `src/include/ummu/{interval.h,fault.h,ensure.h}`、`src/ummu/ummu.cpp`、`src/user/{usys_mm.cpp,ummu_fault_default.cpp}`、`src/arch/x86_64/Interrupts/exceptions_handler.cpp`、`src/scheduler/process_teardown.cpp` |
| VFS（0.2.0 设计登记，H-2 起 inode host 路径部分落地） | `sb->s_vfs_lock`（`krwlock`，可睡眠）> `inode->i_rwsem`（`krwlock`，可睡眠）> `process->cwd_lock`（spinlock） / `process->fd_lock`（`kmutex`，可睡眠，叶锁）> `dcache->lock` / `inode_hash->lock`（spinlock，全局单表）> `dentry->d_lock` > `inode->i_lock` > `inode->host.lock`（= UMMU 的 `content_host_t::lock`，同一把 `content_tree` 单锁）。**`vfs_view->lock`** 是短持有自旋锁，只在 `s_vfs_lock` 之下查/改 `mounts`；mount/umount 顺序 `s_vfs_lock(write) → view->lock`，拿完只做链操作、不睡眠。**`file->f_lock`** 是叶锁：只做 `f_pos` 快照/更新，取完即放，不与任何锁嵌套。0.2.0.1 无 handle 表（D11），`fd → file_t*` 直连。**H-2（2026-12-15）inode host 接线**：`ummu_bind`（调用方持 `vm.lock` 写）的 I3 走 `inode_host_ops.range_ok` → 取 `inode->i_lock` 快照 `i_size`（不读 `window_size`），登记边 `process_vm_table::lock > inode::i_lock`（放锁后才继续 bind 的 host.lock）；**2026-12-15 H-3 起**：inode host miss 优先走 `i_op->page_miss_alloc`（tmpfs 公共 chunk helper 在插入前以 `i_lock > host.lock` 原子复核 `i_size` 并插入；`sb->s_lock` 逻辑容量预占/回滚在二锁之外做，不与二者嵌套）；无该槽的后端通用回退同样以 `i_lock > host.lock` 复核 `i_size` 并二次检查插入；`tmpfs_truncate` 缩小先改 `i_size`（`i_lock`）再回收 chunk（`host.lock` → 锁外 free/`s_lock` 计数），与在途 #PF 插入收敛；`inode_host_release` 在 `host.lock` **已释放的锁外**调 `vfs_inode_try_destroy`：`i_lock > host.lock` 复核统一计数 `i_count`（= `host.refcount` 指向的同一计数）/`i_nlink`/`i_private_files` 并置 `host.dying=1`+`I_FREEING`，两锁都放掉后才 `inode_hash_remove` / unpublish tree / `destroy_inode`；不得反向取 `vm.lock` / host ops。**0.2.2 文件背衬 mmap**：`MAP_SHARED` binding 直接持 inode `host.refcount`（9C-IV 起即统一计数 `i_count`，不额外 `vfs_inode_get`），close/unlink 后映射存活靠该引用，munmap/teardown 最后一个 unbind 归零后走 `inode_host_release → try_destroy`；`mmap` 路径 `vfs_fd_get` 的 `fd_lock` 取完即放（不嵌套 `i_lock`/`host.lock`），`ummu_host_unmap_range` 的 rmap 快照/回锁扣 `map_count` 仍守「host.lock 内只拷值、放锁后调 AS」；**2026-12-15 S2（mmap 预映射/CoW）inode→private_file 反指链**：`inode_t::i_private_files` 复用 `inode::i_lock` 保护（不新增锁字段；link/unlink 与短快照都在 `i_lock` 内，锁内不做 unmap/分配/睡眠）；新增锁序边 `inode::i_lock > source_inode.host.lock > private_file.host.lock`（与既有 `i_lock > host.lock` 同向）。`vfs_private_invalidate_borrowed_range` 在 `i_lock` 内只取 `ummu_host_get` 临时引用保活每个 `private_file_t`（其内部嵌套 `private_file.host.lock`，符合上述序），放锁后逐个处理再 `ummu_host_put`；`AddressSpace::lock` 仍为叶锁，**禁止与任何 `i_lock` / `host.lock` 同持**；**禁止持 `private_file.host.lock` 再取 `source_inode.host.lock`**（需要双 host 锁时按 source → private 方向，重活在锁外做）；`private_file_release` 先在锁外摘 chunk，再持源 `i_lock` 幂等摘链，之后才 unpublish/`vfs_inode_put(src)`/delete。**S3a（2026-12-15）**：只读 `MAP_PRIVATE` 借用建立按 `i_lock(source) > source_inode.host.lock > private_file.host.lock` 嵌套（锁内只复核 i_size/查找源 chunk/`borrow_count++`/私有树插入，失败逆序回滚）；`vfs_private_invalidate_borrowed_range` 先释放 `i_lock` 快照，再对每个 pf 调 `ummu_host_unmap_range_filtered(BORROWED)`（host.lock → 放锁 → AS → 回锁扣账），成功后才在 `source.host.lock > private.host.lock` 内摘 alias 并 `borrow_count--`（锁外 delete）；`private_file_release` 的 BORROWED 记录先从 private tree 摘除，再在源 `host.lock` 内 `borrow_count--`、锁外 delete（不持源锁调 FPA/put/delete）；源 inode chunk 释放/截断/punch 点检查 `borrow_count>0 \|\| pin_count>0` 跳过不 free（禁止先 free 后报错/UAF）；`AddressSpace::lock` 仍叶锁、不与任何 host/i_lock 同持。**S3b（2026-12-15）**：`chunk_cow_break` 锁外分配/清零/读源，源 resident chunk 在复制窗口以临时 `pin_count++`（叠加既有 alias `borrow_count>0`）保活；提交按 `i_lock(source) > source.host.lock > private_file.host.lock` 复核同一 alias → erase/insert/pin=1/`borrow_count--`，失败逆序回滚、锁外 delete alias/还临时 pin；`ummu_faultin_page` 写 fault 的旧 alias PTE 替换严格两段式：`host.lock` 取 alias 快照/map_count → 放锁 → `disable_low_half_vm_interval`（按 `pte_cleared` 回 `host.lock` 扣 alias.map_count）→ `invalidate_low_half_range` → `host.lock` 放锁后 `enable_low_half_vm_interval`（新 chunk 按 `pte_new` 记 map_count），不建立 `host.lock/i_lock → AddressSpace::lock` 嵌套边；`chunk_cow_break` 回调不得反向重入 `host.lock`。**S4（2026-12-15）**：`mprotect` 私有转可写先在 `vm.lock` 内由 `ummu_interval_snapshot_private_bindings` 只做 binding 快照 + `ummu_host_get`（沿用 `vm.lock > host.lock`），放 `vm.lock` 后逐个 `ummu_host_unmap_range_filtered(BORROWED)`（host.lock 快照 → 放锁 → AS → 回锁扣账）并 `host_put`，最后才对 owned 段 `protect_low_half_range`；不建立 `vm.lock/i_lock/host.lock → AddressSpace::lock` 边；filtered 失败则该段跳过 protect（绝不让借用 PTE 原地 RW）。**延迟退休**：`chunk_cow_break`/源失效摘除的 BORROWED alias 若 `pin_count>0` 不立即 delete/归还源 `borrow_count`，记入 `private_file_t::orphan_borrowed`；`ummu_chunk_put` 在 `host.lock` 内把末 pin 归零且发现 alias 已不在树（`find != c`）后，放锁调用既有 `ops->retire_borrowed`（在源 `host.lock` 内 `borrow_count--` 后 delete）；宿主 `release` 遇 pinned orphan 置 `release_pending` 保留 source inode 引用，末回调完成 finalize（不持 private.host.lock 回调/不持源锁 delete）。`host_ref/host_unref` 与归零判定在同一 `host.lock` 内原子化；ANON/PRIVATE 宿主 `refcount==0` 后拒绝 `ummu_host_get` 回升（INODE 宿主 0 为活态仍允许绑定），封死 refcount 0↔回升 UAF/误删窗口。**2026-12-16 BORROWED 映射/源失效竞态修复**：`inode_borrow_hold` 闸门读写改 atomic（gate 持 `i_lock` 下 acq_rel 增减；`borrow_map_commit` 在 private `host.lock` 内 acquire 读），`ummu_faultin_page` 对 BORROWED alias 走两段式——先 `enable_low_half_vm_interval` 写 PTE，再经 `content_host_ops::borrow_map_commit` 在 `host.lock` 内复核 alias 仍在树且闸门未关才提交 `map_count/pin`；失败则只撤销本次 `pte_new>0` 的 PTE/TLB、`ummu_chunk_put(...,0)` 并重试补页。`private_file_drop_borrowed_range`/`release` 仅在 `pin_count==0 && map_count==0` 时立即归还 borrow/delete，否则记 orphan 保留源 borrow_count；不新增锁、不建立 host.lock→AS.lock 边。**2026-12-17 0.2.2.5 S1（页缓存写回/驱逐通用驱动 + PTE D 扫描补脏）**：`ummu_mark_dirty_from_ptes` 沿用两段式——`host.lock` 内只快照落在区间内的 bindings（AS*/vbase/host_off/页范围，不分配不调 AS）→ 放锁后逐 binding 调 `AddressSpace::scan_clear_pte_dirty`（AS 写锁内清 D/记录 vpn，出锁后 `invalidate_low_half_range` 本地刷新 + 跨核 shootdown 等 ACK；要求线程态 IF=1、不得持 host.lock/i_lock/vm.lock 或任何 IF=0 自旋锁）→ 回 `host.lock` 按 host 偏移查 chunk 置 `kDirty`；**不新增锁类型、不建立 `host.lock → AddressSpace::lock` 边**。`vfs_host_writeback_range` / `vfs_host_evict_chunk`（通用 VFS 页缓存 helper）调用 `content_host_ops::sync(h, off, c)`（及可选 `evict`）时**不持 host.lock/i_lock/vm.lock/AS 锁**、处于可睡眠线程态；回调只做块 I/O，不得释放 chunk/帧、不得持锁跨 I/O，可在回调内短取 host.lock 做状态查询。回写状态机：`host.lock` 内快照候选（RESIDENT && real_address!=0 && kDirty && !kWriteback）并清 kDirty/置 kWriteback/pin++ → 放锁调 sync → 成功回锁清 kWriteback/pin--（不清 I/O 期间新置 kDirty），失败清 kWriteback/恢复 kDirty/pin-- 并记首错；`evict` 干净页仅锁内摘树、锁外 `FreePagesAllocator::free` 释放帧，脏页先 sync 成功再丢，失败不丢帧；busy/BORROWED 拒绝且不改树。后续 bdev 表/设备 pin 锁（S2/S4 新增时）规划为短自旋锁或原子操作，**不得与 host.lock 嵌套**（本轮 S1 未新增 bdev 表锁）。**2026-12-17 0.2.2.5 S2**：新增 `g_bdev_table_lock`（`src/fs/bdev/bdev_registry.cpp`，`spinlock_cpp_t` + irq-save guard，**叶锁**），保护全局 bdev 侵入链 `bdev_list`、导出 gendisk 侵入链 `g_exported_disks` 与伪 bdevfs sb 发布指针；只在锁内做链/指针操作与 `vfs_inode_get` 原子 +1，**不调 kblk/不分配/不取 `i_lock`/`host.lock`**（unregister 的 busy 检查在放表锁后单独取 `host.lock`；`bdev_get_stats` 的 dirty 统计锁内取 inode 引用快照、锁外扫各 host.lock）；`bdev_host` 的 `sync/evict` 在无 host.lock 可睡眠上下文走 kblk；bdev host 的 `note_writable_map` 沿用 S1 短取 host.lock 置 kDirty/kAccessed；不建立任何新锁序边。**2026-12-17 0.2.2.5 S3**：`vfs_fd_close` / `vfs_fd_close_all` 在放掉 `process::fd_lock` 之后、`vfs_file_put` 之前，仅当 `f_count==1`（最后引用）调用可选 `f_op->release`（bdev release 走 `vfs_host_writeback_range` 在无 fd_lock/host.lock 线程态做 kblk 回写+flush；`vfs_file_put` 不承担睡眠回写）；`close` 错误透传、收尸路径 best-effort；tmpfs/console `release=nullptr` 零行为变化。`do_msync` 在 SHADOW 阴影线程态（IF=1）执行：先在 `vm.lock` 读锁内只做覆盖检查 + 拷贝 bdev binding 几何并 `vfs_inode_get`（原子，不取 host.lock/AS；放 vm 锁后才处理），随后对每个 bdev inode 取 `i_rwsem` 写独占（`i_rwsem > host.lock` 既有边，不新增 `vm.lock > i_rwsem` 嵌套），锁内调 `vfs_host_msync_range`（PTE D 扫描两段式 → host.lock 快照回写 → 锁外 kblk；`MS_INVALIDATE` 成功后再 `ummu_host_unmap_range` 两段式清 PTE/TLB，再锁外 evict；全程不持 host.lock 调 AS/睡眠），不新增锁类型/锁序边。`do_mprotect` 对 bdev shared 只读→可写：`vm.lock` 内快照 binding 几何 + `vfs_inode_get`，放 vm 锁并 `protect_low_half_range`（AS 叶锁）成功后才调 `vfs_host_note_writable_range`（scan_resident pin → 逐块 `note_writable_map` 短取 host.lock 置 kDirty → `ummu_chunk_put` 消费 pin；不整窗保守标脏），不建立 `host.lock → AS.lock` 边；mprotect 结束统一 `vfs_inode_put` 归还临时引用。`vfs_ioctl`/`vfs_ioctl_kbuf` 只做 f_op 分派，无锁新增；用户缓冲 staging/拷贝在 SHADOW syscall 层经 `user_mem::write_span`（`ummu_ensure_page` 既有口径）。**9C-IV（2026-12-22）**：inode 的 VFS 引用与 UMMU 引用合并为唯一计数 `i_count`（`host.refcount` 指针绑定 `&ino->i_count`），`vfs_inode_put` 与 `inode_host_release`/`bdev_host_release` 只在最后归零者进入 `vfs_inode_try_destroy`（`I_FREEING` gate 单胜者）；`vfs_inode_get`/`vfs_inode_try_get` 取 `i_lock` 复核 `I_FREEING`（get fail-fast / try_get 拒绝）；`inode_hash_find` 改 `vfs_inode_try_get`（新增边 `inode_hash::lock > i_lock`），bdev 表锁内 `vfs_inode_get` 新增边 `g_bdev_table_lock > i_lock` | `Docs/vfs/vfs_0_2_0_tmpfs_struct_draft.md` §6.2、`Docs/MemoryManagement/uelf_three_host_lazy_load_draft.md` §5.4/§5.5、`Docs/vfs/vfs_0.2.2_tmpfs_mmap.md` §5.4–§5.6、`Docs/vfs/vfs_0.2.2.5_bdev_inode_draft.md` §3.1/§3.2/§3.3 |

> `task_wait_queue::lock` 是**实体名**（`src/include/Scheduler/wait_queue.h`），不是别名。
> 三个已消亡的别名：~~`bq_lock`~~（= 旧 `container_lock`）、~~`cq_wq_lock`~~（= 旧
> `cq.wait_queue.qlock`）、~~`qlock`~~（旧 `block_queue` 的锁）。它们随句柄系统与 CQ 队列
> 一起被删除，文档不再用别名指方向。

### 3.3 锁序违规示例

```
❌ sched_lock       → task_lock          // 必须先拿 task_lock
❌ task_lock        → task_wait_queue::lock  // 必须先拿 task_wait_queue::lock
❌ sq_lock          → cq_lock            // NVMe：必须先拿 cq_lock
❌ 两个不同 task_lock 无固定顺序         // ABBA
❌ task_lock 内调 timer_cancel_sync      // 跨核 IPI 等待；属主核时钟 ISR 回调也要 task_lock → 互等
❌ 调用点自持私锁写 kernel_ring           // 旧 g_printk_lock：同一资源两把锁，裸写者绕过
❌ 在 ring->lock 临界区内做 I/O / printk  // 环锁是叶锁，重活出锁做
❌ d_lock            → dcache->lock      // VFS：dput 归零后必须先放 d_lock，再拿 dcache->lock 入 LRU/摘链
❌ file->f_lock      → host.lock         // VFS：f_pos 快照后先放 f_lock，再进页操作
❌ host.lock         → AddressSpace::lock // UMMU：锁内只拷 binding/chunk 快照，放锁后再调 AS
❌ 持 host.lock 睡眠 / 分配 / 调 AS        // 0.2.2 rmap 失效必须两段式（host.lock → 放 → AS → 回 host.lock）
❌ private_file.host.lock → source_inode.host.lock // S2：双 host 锁只允许 source → private 方向
❌ i_lock            → AddressSpace::lock // S2：i_lock 内只做链/快照/ummu_host_get，AS 是叶锁不可同持
❌ i_lock            → inode_hash::lock // 9C-IV：try_destroy 先放 i_lock 再摘 hash
❌ i_lock            → g_bdev_table_lock // 9C-IV：只允许表锁内短取 i_lock（vfs_inode_get）
❌ host.lock         → page_wait.lock      // R2：页锁与等待队列锁互不嵌套
❌ page_wait.lock    → host.lock           // R2：同上（反向同样禁止）
❌ host.lock         → swap_storage_t::lock // 阶段 4：释放分派先摘链放 host.lock，再经 global 查表→storage.lock；两把叶锁与 host.lock 均不嵌套
❌ 持 host.lock 调 FPA/storage lock/睡眠    // 阶段 4：ummu_chunk_release 在锁外分派；busy 仅线程态 IF=1 经 page_wait 等待（IF=0 返回 deferred/-EAGAIN）
❌ host.lock         → process_vm_table.lock // R1 规划：只允许 vm.lock > host.lock
❌ host.lock         → g_tree_registry[b].lock // 阶段7：只允许桶锁内短 host_ref，反向禁止
❌ 持桶锁调 mem_wiring / 睡眠 / 分配 / I/O    // 阶段7：桶锁只做链扫描 + host_ref，重活放锁后做
❌ 持 bcb.lock 调 vm_pressure notify/调度锁   // R4：FPA 成功更新 free_pages 并释放 bcb.lock 后才 notify
❌ 持 i_lock 调 unmap / 分配 / 睡眠        // 反指链失效必须 i_lock 快照 → 放锁 → 处理/put
❌ 持 host.lock / storage.lock / global_swap_storages_lock 调 swapoff 扫描 / FPA / kblk / page_wait / ummu_host_put // swapoff 叶锁内只做字段/指针/计数/latch 小步，重活全在锁外
❌ 持 g_bdev_table_lock 调 stg->swapoff() 或取 gendisk::window_lock // bdev 表锁只短读写 swap_storage/swapoff_busy 指针标志；引擎/窗口操作锁外
❌ swapoff latch 提交/回滚/解冻后漏 content_page_wake_all（或持 host/storage/page_wait 锁唤醒） // 等待者必须被唤醒，唤醒在锁外/IF=1
❌ swap_global_status_snapshot / reconcile / release_slot / sync 桥持有无 lookup pin 的 storage 裸指针跨越全局锁释放点 // 必须 global 锁内 pin → 放锁访问 → put，Phase6 等归零
❌ 持任何 IF=0 自旋锁 / IF=0 上下文睡眠等待 swapoff 或 chunk busy // tmpfs truncate/punch 只在可睡眠线程态锁外等，IF=0 按 defer；page_wait 序数法
❌ 持 host.lock 查询 swap_engine_area_swapping_off 或取 chunk latch 前的冻结查询 // 必须先放 host.lock，查询后再重取 host.lock 复核同一 chunk
❌ 持 host.lock / storage.lock → gendisk::window_lock 或反向嵌套 // window_unregister 在 Phase6 无其他锁下调用
```

### 3.4 出锁后重活

临界区内只做「数据结构搬运」，重活（`set_ready` / 唤醒 / 调度 / 内存分配）一律出锁做。
范式：`bq_pop_all（锁内）→ 栈上 batch → 出锁后 bq_flush_pending`（`Scheduler/bq_system.cpp`）。
点唤醒同源：`bq_pop_head` / `bq_pop_head_n` 锁内只弹队首，出锁才 flush。

#### 3.4.1 受控例外：IF=0 自旋锁临界区内分配（2026-12-07 登记）

**默认仍按上面办：能先分配、后上锁的，一律先分配。** 但存在一类结构，节点分配与
「链接到容器」必须原子（红黑树 insert 的旋转），把分配挪出去要改容器 API；这类
调用点允许在**已关中断**的自旋锁临界区内调用 `kalloc` / `operator new`，当且仅当
下面五条全部成立：

1. **入口 IF 已为 0**，且取锁用 `spinlock_interrupt_about_guard`（不许出现
   「持锁但 IF=1」的窗口——否则 `__wrapped_heap_alloc` 的 `interrupt_guard`
   析构会把中断开回来，表锁还握着）；
2. **分配路径不睡眠、不等事件**（不进 scheduler、不取 `kmutex` / `krwlock` /
   `ksemaphore`）；
3. **不触发缺页**（kemalloc 的 slab/extent 页在启动后经 `PHYACC` 恒映射，
   热路径只碰已映射页；不按需建立内核 VA 映射）；
4. **不递归、不反向**（kemalloc 的 bin/extent 锁内不得再调 `kalloc`；
   页表/内存锁序见 §五，尤其**禁止持 `GMlock` 分配**）；
5. **ISR / NMI / fault 处理体内一律禁止分配**（`cli` 挡得住可屏蔽中断，挡不住
   NMI/MCE；同核被打断者正持分配器锁（kemalloc bin/extent/cache）时即自旋等自己）。

**条件 5 的边界：raw fault body vs priv shadow（2026-12-07 登记）。**
用户态 #PF 的落点不是铁板一块，按「是否已 iretq 到 priv_stack」分两段：

| 段 | 栈 | IF | 可抢占 | 可分配 | 定位 |
|---|---|---|---|---|---|
| **raw fault body** | 每 CPU `TSS.RSP0` 栈 | 0 | 否 | **禁止** | 只做：读 CR2/errcode、`filt_frame`、存用户现场到 `uctx`、填 `priv_ctx` + `choose=priv`、`atomic_load()` 切走 |
| **priv shadow** | 本 task `priv_stack` | 1（`INIT_DEFAULT_RFLAGS=0x202`） | **是**（时钟可打断） | **允许**（同线程上下文） | 真正的 fault 回调：建 chunk、抓页、页缓存 I/O、阻塞 |

分界线 = 一条 `iretq`：之前是 fault 处理体（条件 5 禁止分配），之后是线程
上下文（可以 `kalloc`/`operator new`）。实现上不要在 raw body 里建 chunk；
把「建 chunk + 挂 pages 树」放到 priv shadow 的回调里。
（详见 `Docs/SparrowOS_user_call/ummu_fault_upcall_draft.md`。）

现场实现：`kspace_vm_table_t::insert / remove`（`KspacMapMgr.cpp`）——字符串在锁外
复制，节点在表锁内 `new` / `delete`；`RC` 见 `allocate_node` / `deallocate_node`。

不满足任一条 → 回到「先分配、后上锁」形态。

**反例（已修，2026-12-07）**：同一张表树此前用裸 `lock.lock()`，锁自己不管 IF，
条件 1 全靠调用方自觉；`search` / `insert` / `remove` / `all_node_print` 已统一
改为 irq-save guard。同时修掉两处「guard 作用域内又手工 `unlock()`」的双重解锁
（`alloc_available_space` 参数校验分支、`enable_VMentry` 的 2MB 对齐失败分支）。

### 3.5 睡眠锁的层级（独立于自旋锁）

`kmutex` / `krwlock` / `ksemaphore` **不进入**上面的自旋锁层级；它们自己按子系统
总序拿取。硬规则：

```
跨子系统睡眠锁：先有书面总序再写代码；无总序 = 禁止嵌套。
RavenFS full driver（待接线，先登记预期序）：
    fr_lock_ (write) > extent_lock_ (write)
    fr_lock_ (write) > slice_lock[i] (try 或 lock)
    slice_lock[i] 之间永不嵌套；extent_lock_ 与 slice_lock 永不嵌套
    fr > extent > slice > heap_env_t（树节点在持锁下向注入 heap 申请）
    heap 回调内部若加锁（kpoolmemmgr HCB）必须位于最底层，且不得回调 FS

RavenFS 锁的**实现**按世界链接期注入（`src/include/init/ravenfs/rfs_lock.h`）：
    init.elf / panic.elf → no-op（+ 配平计数）
    kernel.elf           → kmutex / krwlock
    宿主单测             → std::mutex / std::shared_mutex
锁序与上下文纪律不随实现改变；实现 TU 不得进 ravenfs_module（见 draft §7）。
```

- 允许「持睡眠锁 → 取短自旋锁」（例如堆内部锁）；禁止反向「持 IF=0 自旋锁 → 取睡眠锁」。
- `try_lock` 是**非阻塞探针**：忙则 false、不排队、不保证 FIFO；只用于「忙则换片」这类策略。
- IRQ / IPI / fault handler 内只能 `ksemaphore::post` 这类不睡眠的唤醒侧；
  `lock` / `wait` / `lock_shared` 一律线程态（`sleep_sync.cpp` 有 `local_irq_enabled` 断言）。
  **例外（2026-12-14，0.2.1 B3）**：`GlobalKernelStatus < SCHEDUL_READY` 的
  调度器启动前窗口（单 BSP、AP 未启、IF=0）`krwlock` 的 lock/unlock/
  lock_shared/unlock_shared 退化为无状态 no-op（无并发、无等待对象；供
  `kernel_start` 的 initramfs 溶解调用 VFS 语义层 `s_vfs_lock` / `i_rwsem`）；
  进入 `SCHEDUL_READY` 后恢复完整 FIFO 睡眠语义与断言。`kmutex` /
  `ksemaphore` 不享此例外，仍严格要求线程态。
- 睡眠锁不支持递归、不支持读锁升级写锁、无优先级继承（`owner` 字段留给以后）。

**VFS（0.2.0 设计登记，代码未落地 — 待接线，先登记预期序）：**

```
VFS 预期睡眠锁序（外 → 内）：
    sb->s_vfs_lock（write / read）  >  inode->i_rwsem（write / read）
        >  kemalloc bin / extent（VFS 在睡眠锁内分配 dentry / inode / file / 名字副本时，堆锁在底层）
    同级睡眠锁之间不嵌套：不同 sb 的 s_vfs_lock、不同 inode 的 i_rwsem 无固定顺序 → 禁止同时持有（ABBA）
    s_vfs_lock / i_rwsem 各自的 task_wait_queue::lock 由原语内部持有，不进自旋锁层级（§五第 2 行）
```

- `krwlock` 是 `Scheduler/sleep_sync.h` 的可睡眠读写原语（配 `krwlock_shared_guard` /
  `krwlock_unique_guard`），**只有线程态（IF=1）才可拿**；IRQ / fault raw body 一律禁止
  （`sleep_sync.cpp` 有 `local_irq_enabled` 断言）。`s_vfs_lock` / `i_rwsem` 用 `krwlock`
  由 WBS D5 拍板（`vfs_0_2_0_wbs_draft.md` §0.5）。
- 睡眠锁在上、自旋锁在下：持 `s_vfs_lock` / `i_rwsem` 时允许取短自旋锁
  （`dcache->lock` / `d_lock` / `i_lock` / `host.lock`），拿到后立刻完成、放锁，再做可能
  睡眠的事（结构草案 §6.2 纪律 1）；反向「持 IF=0 自旋锁 → 取睡眠锁」一律禁止。
- 睡眠锁内的分配：VFS 在 `s_vfs_lock` / `i_rwsem` 内 `kalloc` 对象（dentry / inode / file /
  名字副本）时，kemalloc 的 bin / extent 锁位于最底层（`i_rwsem > kemalloc bin/extent`），
  因而堆锁永远不出现在睡眠锁之上；具体某条分配路径是否需要先出锁，按结构草案
  §6.2 纪律 2（`dcache->lock` 不持锁分配）逐点决定。

---

## 四、临界区纪律（硬规则）

1. **先关中断，再上锁**。由 `spinlock_interrupt_about_guard` 保证；禁止「先 lock 再 cli」。
   原理：普通自旋锁不认 CPU，同核中断重入同一把锁即自旋等自己。
2. **只用 RAII guard**，不手写 `lock()` / `unlock()`；`unlock` 漏一次就是永久死锁。
3. IF=0 临界区内：不睡眠、不阻塞等待、不 `enable_interrupt_guard`、不调用可能长期阻塞的路径。
4. 锁序违反比性能更重要：**能删一层嵌套就删**；拆不开就写进 §三。
5. panic 路径不取日志环锁（崩溃现场可能正持有它，取锁即死）→ 走 dumper 旁路；
   panic 门闩（IPI_HALT + NMI）保证事实单写者，代价是环可能被停在半写处（best-effort）。
6. 免锁字段必须在定义处写「单写者 / 只读」注释，否则视为漏锁。

---

## 五、锁登记表（锁分法正本）

> 改动任何锁（新增、删类型、改保护对象、改锁序）**必须同步更新此表**，否则视为未完成。
>
> r8169 的 `l2.ring`（单生产者 + 槽 stamp）与 `rx_text_ring[4]`（SPSC）
> 是**无锁**结构，不登记为锁；等待者队列见 `task_wait_queue` 行。
>
> ktime 的每核 `per_cpu_timer_base::q`（deadline 红黑树）同样是**无锁**结构：
> 只由属主核在 `cli` / 时钟 ISR（IF=0）里读写，不存在跨核直写；跨核摘除只经
> `timer_cancel_sync`（returnable IPI 由属主核执行）。因此它不占锁序层级，
> 但**不得在持 `task_lock` 时调用 `timer_cancel_sync`**（见 §3.3）；调用点必须
> 已在 IF=1 的 priv shadow（任务 priv_stack）上——`int 227` 直通的每核 TSS 栈
> 一旦被抢占，内核帧 rsp 不在 priv_stack，会触发 `kthread_common_save` OOR。

| 锁实体 | 类型 | 保护对象 | 归属 | 锁序层 | 状态 |
|--------|------|----------|------|--------|------|
| `task_wait_queue::lock`（i8042 全部订阅队列；`task_wait_queue` = 侵入式 `ListIntrusive<task,...>` + spinlock） | spinlock | `task_wait_queue::inner` 出入；「读谓词 → 入队」必须同一临界区 | scheduler / i8042 | 最高（调度链） | 新增 2026-11-06；2026-12-10 改侵入式（节点内嵌 `task::wait_node`，零分配）；r8169 已无此队列（旧登记作废）；**NVMe 于 2026-11-25 退出本行**（改单槽等待位） |
| `kmutex` / `krwlock` / `ksemaphore` 各自的 `task_wait_queue::lock` | spinlock | 原语状态字段 + 等待队列 inner | scheduler（`sleep_sync`） | 睡眠锁自身；不进自旋锁层级 | **新增 2026-11-15**；FIFO 点唤醒，`wait_kind` 标签 |
| `i8042_led_init_lock`（`src/arch/x86_64/core_hardwares/i8042/i8042.cpp:298`，文件内 static） | spinlock（irq-save guard） | i8042 LED worker 一次性初始化：`i8042_led_subscriber_queue` 指针与 `i8042_led_tid` | i8042 | 低频初始化锁；仅 `i8042_led_worker_init()` 在 `i8042_present` 后取；**临界区内调用 `new task_wait_queue` 与 `creat_kthread`**（后者内部入 `task_pool::lock` / `stack_alloc` 等分配路径）→ 现存「IF=0 临界区内分配/创建线程」越界风险，且未登记嵌套下游锁序；**建议**拆成锁外创建+锁内发布、仅短临区置指针/tid（只登记，不改代码） | **登记 2026-12-27（LCK-04，代码既有）**；待整改 |
| ~~`container_lock`（bq_lock）~~ | rwlock | 旧 BQ 池 `rb_map` | — | — | **已删除** 2026-11-06（§七.7） |
| ~~`block_queue::qlock`~~ | spinlock | 旧句柄版 `inner_queue` | — | — | **已删除** 2026-11-06（§七.7） |
| `task::task_lock` | spinlock | 任务状态机；含 `pending_signals` 位图（`SIGNAL_TERMINATE` 组终止 / `SIGNAL_KILL` kthread 斩杀请求；写者=killer/发起者、读者=拥有核，均在 task_lock 内）与 `kill_waiter`（单等待者，victim 侧）；`waiting_on` 为等待方反指，登记后仅 victim 清空 | scheduler | 3 | 已冻结；2026-12-10 扩保护对象 `pending_signals`/`kill_waiter`（`kill_pending` 已并入） |
| `process::threads_lock` | spinlock | `process::threads` 链表头 / `process::zombie` / `process::kill_pending`（D6 进程级 kill 请求标志）；**叶锁**，不得与 `task_lock` 嵌套（加锁代码先取本锁、放锁后再取 `task_lock`，见 `do_thread_exit` / `zombie_observe` / kshell `kill`：锁内快照线程链，锁外 `send_pending`） | scheduler（每进程） | 叶锁（不参与调度链嵌套） | **新增 2026-12-10（0.1 多线程）**；`process::thread_count` 另用原子递减，不受本锁保护；**2026-12-18（D6 kill 跳 3.5）扩保护对象 `kill_pending`** |
| `process_registry_lock`（`src/scheduler/process_registry.cpp`） | spinlock（irq-save guard） | 全局进程登记树 `g_process_registry`（`RBTreeIntrusive<process, proc_reg_hooks, proc_reg_cmp>`，键 = `process::pid` = 主线程 tid）的根/旋转/节点 `queued` 位；插入/摘除/查找/中序快照只在锁内做（零分配，节点内嵌 `process::reg_node`；快照只拷贝字段出锁） | scheduler（全局，用户进程） | **叶锁**：不与 `task_lock` / `process::threads_lock` / `vm.lock` / kemalloc 等任何锁嵌套；`path` 深拷贝在锁外，锁内不分配、不睡眠；查找须在锁内拷贝字段或快照，禁止锁外长期持 `process*` | **新增 2026-12-18（D5 跳 1，草案 §4）**；`insert` 在 `create_process_objects` 尾部（pid 已分配、`launch_process` 之前），`erase_node` 幂等并在 `process_release_resources` 第 0 步（释放 PCB 之前）调用 |
| `per_processor_scheduler::sched_lock` | spinlock | 就绪队列 | scheduler | 最低 | 已冻结 |
| `sq_complex_t::sq_lock` | spinlock | sq bitmap / tail_idx / block_tokens / waiters（每 cid 单槽）/ complete_commands_bank / SQ 计数器；等待侧「判谓词 → 落槽」与中断侧「翻谓词 → 取槽」同锁；提交侧 tail 更新与 doorbell MMIO 发布串行（2026-12-24 9B-1） | NVMe | NVMe 内层（`cq_lock > sq_lock`） | 已冻结；2026-11-25 保护对象增 `waiters[]`（等待队列锁随之消失）；2026-12-24 doorbell 移入锁内（不新增锁/不改锁序） |
| `cq_complex::cq_lock` | spinlock | CQ 环状态：head_idx / phase / is_first_time / 计数器 / doorbell 推进；仅 IRQ 路径持有 | NVMe | NVMe 外层（> `sq_lock`） | 新增 2026-11-06（替代搭车的 `wait_queue.qlock`） |
| r8169 `board.log_lock` | spinlock | 画板日志环（多写者；锁内只 memcpy，不格式化） | r8169 | 最低；不得在其它 r8169 锁内获取 | 新增 2026-11-08 |
| r8169 `tx.ring_lock` | spinlock | TX 描述符环写入 + `cur/dirty` + `tx_entry.block_token/owner` | r8169 | r8169 内层；**与 `tx_entry[].waitq.lock` 不嵌套**（ISR 锁内只收索引，出锁后才 pop/flush） | 新增 2026-11-08（M2a） |
| r8169 `intr_mask_lock_` | spinlock | `intr_mask_armed_` + `IntrMask` 写：ISR 出口重写、`rx_start/rx_stop` 改 RX 位、`isr_setup/isr_teardown` 都要同锁；防止 stop 之后出口把旧掩码写回（环已释放 → UAF） | r8169 device | **叶锁**；不与 `TX_lock` / `r8169 rx_sink_lock` 嵌套（ISR 先 drain 释放 sink 锁，再取本锁） | **新增 2026-12-02（RX1a）**；S0 起 RX 位随 `online/offline` 的 `rx_start/rx_stop` 进出掩码 |
| e1000e `g_job_log.lock` | spinlock | 8 KiB 静态作业文本环（单写 = 作业 kthread，单读 = shell 线程的 `e1000e status`）；锁内只 memcpy，格式化 / `klog::printk` 全在锁外 | e1000e 命令面 | **叶锁**；不与 `g_job_lock` / device `TX_lock` 嵌套 | 新增 2026-11-26（H1.5） |
| e1000e `g_job_lock` | spinlock | 单设备单作业槽（`state / kind / id / rc / len / n`）；「判 pending → 占坑」与「写 rc → 翻状态」都在锁内 | e1000e 命令面 | 独立；不与 device `TX_lock` 嵌套（作业体先出锁再进设备 API） | 新增 2026-11-26（H1.5） |
| r8169 `g_job_lock`（`src/arch/x86_64/core_hardwares/r8169/r8169_kshell_job.cpp:71`） | spinlock（irq-save guard） | 单设备单作业槽 `g_job`（state/kind/id/rc/len/n/wait_ms/start/end/frames_done/worker_alive/timeout_declared）+ `g_job_next_id`；「判 `worker_alive` → 占坑」与「写进度/rc → 翻状态」都在锁内，快照只复制字段出锁 | r8169 命令面（与 e1000e 同名静态锁**互不相干，不合并**） | 独立短锁；不与 device `TX_lock` / `tx.ring_lock` / `g_burst.lock` 嵌套；`job_wait_finished` 仅锁内读标志后出锁 `kthread_sleep_hres`；`creat_kthread` 在锁外调用；**注意 `job_launch_burst` 的 BUSY 分支在 `g_job_lock` 内调 `out.print`（切片分配）**，属 IF=0 临界区分配风险，建议格式化/分配移出锁外 | **登记 2026-12-27（LCK-04，代码既有）** |
| r8169 `g_burst.lock`（`r8169_kshell_job.cpp:110-119`，`burst_args_t::lock` 静态单实例） | spinlock（irq-save guard） | 作业打印器交接门：`g_burst.slice`（唯一字段语义）；作业参数 `id/len/n/wait_ms/batch_max` 也在同锁写入但作业体按约定只在启动后读 | r8169 命令面 | 独立短锁；不与 `g_job_lock` / device TX 锁嵌套；`job_log` 锁内调 `exec_log_slice::print`（内含 `::operator new` 与 `now_ts_us`），**IF=0 临界区内分配**；`job_printer_detach` 锁内只置空 slice。建议把格式化/节点分配移到锁外、锁内只交接写者（只登记，不改代码） | **登记 2026-12-27（LCK-04，代码既有）** |
| e1000e `rx_sink_lock`（`device_v1_rx.cpp` `g_rx_sink_lock`） | spinlock | 5 格 `rx_sinks[]`（arp/ipv4/ipv6/spdb/other 的 `ops + ctx`）；**deliver/quiesce 在本锁内调用**，注册/注销取同一把锁 → 注销返回后无在飞 deliver（允许 RX 运行期热插拔）；`rx_stop` 在掩码段/等待段之后取本锁 quiesce | e1000e device | **外层 sink 表锁（非叶）**：持本锁嵌套 sink 内部锁（生产单槽 `g_slot.lock` 或保留深槽环 `spdb_rx_ring_t::lock`），锁序 `rx_sink_lock > 槽锁 > task_lock`（无三锁同持）；唤醒 `bq_flush_pending` 在槽锁外执行时 sink 锁仍持有（sink→task 由此成立）；**不与 `TX_lock` / `rx_mask_lock_` 嵌套**（ISR 出口才取 `rx_mask_lock_`） | **新增 2026-12-01（RX 正式化）**；2026-12-02 改为锁内 deliver；2026-12-27 校正「非叶/与槽锁嵌套」表述（LCK-03） |
| r8169 `g_rx_sink_lock`（`device_v1_rx.cpp`） | spinlock | 5 格 `g_rx_sinks[]`（`ops + ctx`）；deliver/quiesce 在本锁内调用，注册/注销同锁 → 注销返回后无在飞 deliver；`rx_stop` 在掩码段/等待段之后取本锁 quiesce | r8169 device | **外层 sink 表锁（非叶）**：持本锁嵌套 sink 内部锁（生产单槽 `g_slot.lock` 或保留深槽环 `spdb_rx_ring_t::lock`），锁序 `g_rx_sink_lock > 槽锁 > task_lock`（无三锁同持）；唤醒在槽锁外、sink 锁内 flush（sink→task 由此成立）；**不与 `TX_lock` / `intr_mask_lock_` 嵌套** | **新增 2026-12-02（S0）**；2026-12-27 校正单槽/深槽环与持锁范围（LCK-03） |
| e1000e `rx_mask_lock`（代码字段 `rx_mask_lock_`） | spinlock | `ims_armed_` + IMS 写：ISR 出口重写与 `rx_start/rx_stop` 改掩码必须同锁，防止 stop 后出口把旧掩码写回（UAF） | e1000e device | **叶锁**；不与 `TX_lock` / `rx_sink_lock` / sink 内部锁嵌套（ISR 先释放 sink 锁，再取本锁） | 2026-11-30 新增（D1 R2c）；2026-12-01 随 online 常开转正 |
| spdb 生产单槽 `spdb_rx_slot_t::g_slot.lock`（`src/net/spdb/spdb_rx_slot.cpp`，静态单例） | spinlock（irq-save guard） | 单槽「期待门」：`frame/len/expect/filled/cmd_in_flight/consumer/stats`（不是队列）；ISR 单生产者/前端单消费者；`spdb_frontend.cpp:761` 经 `spdb_rx_slot_start` 注入驱动 `rx_class_t::spdb` | src/net/spdb（生产接收） | **sink 内部叶锁**；锁序 `rx_sink_lock > g_slot.lock > task_lock`（sink→slot 在 deliver/quiesce 内，slot→task 在等待落槽，sink→task 在锁外 flush；无三锁同持）；deliver 槽锁内拷帧/置 filled/取 consumer → **出槽锁**（sink 锁仍持有）`bq_flush_pending`；`spdb_rx_slot_wait` 先槽锁查 `filled` 释放，再 `block_if_equal_slot(lk=&g_slot.lock)` 锁内落槽+取 `task_lock`；`spdb_rx_slot_stop` 先 `rx_sink_unregister`（sink 锁返回后无在飞 deliver）再另取槽锁清槽，**不同时持两锁**；不与 `TX_lock`/`rx_mask_lock_` 嵌套 | **S2/S3 生产单槽登记（2026-12-27 核对，LCK-03）**；CMake `spdb_net_SOURCE` 同时编入单槽与保留深槽环 |
| spdb 保留深槽环 `spdb_rx_ring_t::lock`（`src/net/spdb/spdb_rx.cpp`，**非当前生产前端**） | spinlock | SpDB 深槽环：`len[]/buf[]`、`head/tail`、计数、单 `task* consumer`；ISR 单生产者 / 前端单消费者；deliver 锁内拷整帧 + 取走 consumer，**出锁后** `bq_flush_pending`；`spdb_rx_wait` 用 `block_if_equal_slot` | src/net/spdb（保留 D1/D2） | **sink 内部叶锁**：`rx_sink_lock > spdb_rx_ring_t::lock > task_lock`（sink→ring 在 deliver/quiesce 内，ring→task 在等待落槽，sink→task 在锁外 flush；无三锁同持）；与生产单槽互斥（同 `rx_class_t::spdb` 槽位只能挂一）；不与 `TX_lock`/`rx_mask_lock_` 嵌套；注销顺序同单槽（先 sink unregister 再拆环） | 2026-11-30 原属 e1000e D1/D2；2026-12-01 迁到 src/net/spdb；2026-12-02 e1000e/r8169 共用（历史）；**2026-12-27 核对：当前生产已切单槽，本环仅保留待 S5 清理** |
| `printk` `sink_lock`（`log/printk.h` 的 sink 抽象） | spinlock | 日志环写入（irq-save） | log | 独立 | **已并入 `DmesgRingBuffer_v2::lock`**（2026-11-26）：kernel 侧 `klog::printk` 不再持有私锁；该抽象当前只在 init.elf 单线程面层保留形式 |
| `DmesgRingBuffer_v2::lock`（`kernel_ring()->lock` / init `ring_log.lock`） | spinlock | 全局内核环的 `working_soul` + 环形缓冲写点；`write_record()` 的「头 + body」原子性；`snapshot_valid()` 的锁内拷贝 | log | **叶锁**（不嵌套任何锁；临界区内禁止 I/O / printk / 解析 / 分配） | **2026-11-26 定为唯一写者锁 + 快照读锁**；写者：`klog::printk` / `init_printk` / init.elf `printk`；读者：`kglog`；panic 旁路豁免。常量初始化（`spinlock_cpp_t` ctor `constexpr`），不依赖 `.init_array` |
| `debug_tmp_ring_buff::lock`（`src/include/log/debug_tmp_ring_buff.h:31`；`interrupt_log_ring` 实例） | spinlock（调用方自取，irq-save guard） | `interrupt_log_ring->working_soul` 裸文本暂存环（字节区/游标/计数）；`print` 本身不取锁，`WRAITH_LOG` / `log_exc_frame` 持本锁调用 | debug（全局） | **叶锁**：不嵌套任何锁；锁内只做栈上格式化+环形拷贝（不分配/I/O/printk）；panic/冻结现场读侧可选不取锁 | **2026-12-27 核对（LCK-06）：定义字段+调用方获取均活跃**；`wraith_probe.h:95,114` 获取；`debug_tmp_ring_buff.cpp` 无锁实现 |
| `task_pool::lock`（`src/scheduler/task_pool.cpp:9`，静态 `task_pool::lock`） | spinrwlock_cpp_t（irq-save 读写 guard） | 全局任务池 RBTree `task_pool::m_tree` + `g_next_tid` 取号；`get_by_tid` / `spawn` / `commit` / `release` / `snapshot` | scheduler（全局） | **独立池锁**：锁内只查/插/摘树和字段拷贝，头部返回 `task*` 后调用方另行取 `task_lock`（不嵌套）；`commit` 取号+插入同临界区；当前调用面未发现与其他锁的嵌套边；锁内不打印/不睡眠 | **2026-12-27 核对（LCK-06）：定义+获取均活跃**；`get_by_tid:27` / `spawn:37` / `commit:46` / `release:58` / `snapshot:150` |
| `GS_complex::tokens_lock`（`src/include/arch/x86_64/abi/GS_complex.h:69`，per-CPU） | spinlock（irq-save guard） | 每核 `gs_complex_t::tokens[256]`（`func/arg/private` 中断 token 表） | arch（per-CPU，每个逻辑 CPU 一把） | **叶锁（每核独立）**：`alloc_vec/by_apicid` 锁内只扫描空槽并写表项、`free_vec` 清表项、`get_vec` 只取表项地址（返回指针仅作短读）；dispatch/FRED 在锁内只拷贝 token 值，**出锁后**调 `func`；不分配/不睡眠/不调回调 | **2026-12-27 核对（LCK-06）：定义+获取均活跃**；`x86_vecs_alloc.cpp:38,67,93,123`；`x86_vecs_dispatch.cpp:115,194` |
| `interrupt_manage_lock`（仅 `src/include/arch/x86_64/core_hardwares/ioapic.h:80` extern 声明） | spinlock（**仅声明**） | 宣告用途：中断信息通路数据结构（历史） | arch | —（无定义/无获取点，**不计活跃锁**） | **2026-12-27 核对（LCK-06）：仅 extern 声明，src 无定义/无调用**；列为疑似退役声明，待设计方确认后清理声明（不预判已删除） |
| `FPA_modify`（仅 `src/include/memory/FreePagesAllocator.h:286` extern 声明） | spinlock（**仅声明**） | 宣告用途：FPA 元数据（历史） | memory | —（无定义/无获取点，**不计活跃锁**；现行 FPA 元数据由 `BuddyControlBlock::lock` + 原子计数保护，已在表登记） | **2026-12-27 核对（LCK-06）：仅 extern 声明，src 无定义/无调用**；列为疑似退役名称，待清理声明 |
| `BuddyControlBlock::lock` | trylock | BCB 空闲链表 / bitmap（`FreePagesAllocator::alloc` try-lock 失败即换下一个 BCB；`free` / `free_range` 用阻塞 spin；`free_range` 仅 boot 期单线程调用） | memory | **最低（层 1）**：`… > GMlock > bcb.lock`；锁内不做 I/O / 分配 | **2026-12-07 登记**；2026-12-15 B4 增加 `free_range` 调用（锁类型/层级不变） |
| ~~`hcb_lock`~~ | — | ~~heap 控制块~~ | memory | **已删除**：2026-12-12 M4 辞旧，旧 flat bitmap / HCB 路径整体移除；分配器锁改为 kemalloc 的 bin/extent/pagemap/meta_pool/cache（见下一组） | 2026-11-17 止血；2026-12-07 补锁序层；**2026-12-12 删除（M4）** |
| `kspace_vm_table_t::lock` | spinlock | 内核 VA 区间红黑树（节点指针 / 旋转 / `last_alloc_end`） | memory | **层 3**：`modify_lock > 本锁`。**必须 irq-save**（2026-12-07 从裸 `lock()` 改为 `spinlock_interrupt_about_guard`）。临界区内允许 `new`/`delete` 节点（§3.4.1 受控例外）；锁内不做 I/O（`all_node_print` / `snapshot_after` 均为锁内拷贝、锁外输出） | **新增 2026-12-07** |
| `KspacePageTable::GMlock` | spinlock | 内核页表结构（`kspaceUPpdpt` 及下层 PD/PT 写入） | memory | **层 2**：`table_lock > GMlock > bcb.lock`；`modify_lock > GMlock`。**禁止持本锁分配**（见 §3.4.1 条件 4） | **新增 2026-12-07；2026-12-12 删除 hcb_lock 边（M4）** |
| `kspace_pagetable_modify_lock` | spinlock | 「内核 VA 区间树 + 页表结构」组合原子性（`Kspace_pinterval_alloc_and_map` / `Kspace_phyaddr_direct_unmap` / `mem_init` / 提交栈 territory） | memory | **层 5（最外）**：`modify_lock > table_lock`、`modify_lock > GMlock`；不得在其内取 `task_lock` / 睡眠锁 | **新增 2026-12-07** |
| `kemalloc::bins::g_locks[class]` | spinlock | 每 size class 的 slab 链表 / region 位图 / 批量补货 | memory（kemalloc） | **kemalloc 外层**：`bin_lock > {pagemap.lock, meta_pool.lock}`；bin 之间互不嵌套。**必须 irq-save**（`os::irq_lock_guard`） | **新增 2026-12-12**（对应 544b1b8）；M2 前与旧 kpool 锁族不交叉 |
| `kemalloc::extent::g_lock` | spinlock | 页粒度 extent free-list / 相邻合并 | memory（kemalloc） | **kemalloc 外层**：`extent_lock > {pagemap.lock, meta_pool.lock}`。**必须 irq-save** | **新增 2026-12-12**（544b1b8） |
| `kemalloc::pagemap::g_lock` | spinlock | page→span 开放寻址哈希桶 / 扩容重建 | memory（kemalloc） | **kemalloc 中间层**：`pagemap.lock > bcb.lock`（扩容取页时下探 FPA）；与 `meta_pool.lock` **不嵌套**。**必须 irq-save** | **新增 2026-12-12**（544b1b8） |
| `kemalloc::meta_pool::g_lock` | spinlock | 128 B slab/extent 元数据槽池 | memory（kemalloc） | **kemalloc 内层**：`meta_pool.lock > bcb.lock`（扩容取页时）；与 `pagemap.lock` **不嵌套**。**必须 irq-save** | **新增 2026-12-12**（544b1b8） |
| kemalloc per-CPU cache 锁（`cache::cpu_cache_t` 内嵌） | spinlock | 该 CPU 的 cache_bin 计数 / 指针数组；owner 弹压与 sweeper 远程 drain 共用 | memory（kemalloc） | **叶子锁**：不嵌套 bin/extent/pagemap/meta_pool；锁内只搬运指针数组。**必须 irq-save** | **新增 2026-12-12**（c5b1c24）；宿主侧 per-thread 固定 slot。**2026-12-12 设计方拍板：保留此锁**——sweeper flush 别的 CPU 必须有并发安全边界，不追求回退无锁 |
| `kemalloc::os::event_t::wake_lock`（内核 port，每 event 一把） | spinlock | `seq` + 单等待槽 `task* slot`（`block_if_equal_slot` 谓词） | memory（kemalloc） | **叶子锁**：`event_lock > task_lock`（`block_if_equal_slot` 内部）；唤醒侧取槽后**先出锁**再 `bq_flush_pending`，不在锁内取 `task_lock/sched_lock`。**必须 irq-save** | **新增 2026-12-12**（e921b04）；当前只有 sweeper 一个等待者 |
| `g_utlb_stats_lock`（`src/memory/arch/x86_64/AddresSpace.cpp`） | spinlock（irq-save） | 用户 AS TLB shootdown 全局观测字段（`utlb_shootdown_total`/`last_target_mask`/`last_range_pages`/`last_epoch` + seqlock seq）的写者串行化与 reset | memory | **叶锁**：只在 `tlb_invalidate_execute` 发布前/`tlbstat reset` 极短持有；**绝不跨 returnable IPI 等待**，不与任何其它锁嵌套；读侧 seqlock 无锁重试 | **新增 2026-12-15（mmap_mt 前置观测）** |
| `AddressSpace::lock`（低半区映射） | rwlock | 进程虚拟地址空间 | memory | **叶锁**；`enable/disable_low_half_vm_interval` 内取；调用方不得在持 `vm.lock` / `host.lock` 时进入（v0.0.0 的 mmap/reap 均先出表锁再调 AS）。**2026-12-15 0.2.2**：`invalidate_low_half_range` / `protect_low_half_range` 复用同一叶锁口径；**2026-12-15 跨核 shootdown 两阶段（mmap_mt 前置）**：`AddressSpace::lock` 只包住「PTE 修改完成 + 递增 `tlb_epoch` + 快照 `tlb_holding_bitmap`」（`tlb_invalidate_prepare`），**出锁后**才做本地刷新与 `returnable_ipi_send`/等 ACK（`tlb_invalidate_execute`，要求线程态 IF=1、不得持任何 IF=0 自旋锁）。顺序固定为 `vm.lock →（放锁）→ AddressSpace::lock →（放锁）→ IPI wait`；UMMU host 路径为 `i_rwsem（truncate/punch 调用方仍持有，睡眠锁）→ host.lock（快照）→（放锁）→ AddressSpace::lock（清 PTE/发布 epoch）→（放锁）→ IPI wait → 回 host.lock 扣 map_count`；远端 handler 叶子式（不取任何锁）。mprotect/munmap 已入 SHADOW_TABLE（IF=1），AS 锁外等待期间仍为线程态；不得在 AS 锁内调 IPI | **2026-12-08 登记（v0.0.0）**；**2026-12-15 0.2.2 TLB 失效入口沿用**；**2026-12-15 跨核 shootdown 两阶段 + IF=1 迁移**；**2026-12-15 S3b**：CoW 写 fault 旧 alias present PTE 替换按同一叶锁口径分两段（先 disable 旧只读 PTE + invalidate 再 enable 新私有帧可写 PTE），AS 锁不与 `host.lock`/`i_lock` 同持；**S4**：owned present RO→RW 重映射在 `ummu_chunk_map` 后补 `invalidate_low_half_range`（无旧 alias 路径），`pte_new` 改按 PTE 覆盖（原不存在或 ppn 变化）计数，权限原位刷新不重复计 `map_count`；**2026-12-17 0.2.2.5 S1**：`scan_clear_pte_dirty` 沿用同一叶锁与两阶段口径——AS 写锁内只扫描 4K present PTE、清 D 位并记录 vpn（不分配/不发 IPI/不改占用账目），出锁后对已清 D 的连续 vpn 区间调用 `invalidate_low_half_range`（其内部再两阶段发布 epoch → 本地刷新 + 跨核 shootdown 等 ACK）；调用方须线程态 IF=1 且不得持 `host.lock`/`i_lock`/`vm.lock`；不新增锁类型/锁序边。**2026-12-22 0.2.3 阶段 2**：新增 `scan_clear_pte_ad` 沿用同一 AS 写锁 + 出锁 TLB 两阶段口径（A/D 用原子 CAS 清位并合并并发置位），`ummu_harvest_pte_ad` 两段式不新建 host.lock→AS 边；调用方不持 host.lock/i_lock/vm.lock/AS，线程态 IF=1，零堆分配 |
| `process_vm_table::lock` | rwlock | intervals 红黑树 / count / last_alloc_end | ummu（每进程） | **UMMU 外层**：`vm.lock > host.lock`。`alloc_available_space + insert_interval` 必须在同一写临界区；irq-save；临界区内允许 new/delete 节点（§3.4.1 受控例外）。0.0.2 起 `ummu_interval_split` 仍在 vm 写锁内调用；**WP9B-2（2026-12-22）**：`ummu_interval_teardown_sweep` 不再在 vm 写锁（IF=0）内执行长清扫——`do_munmap`/`brk_shrink` 只在 vm 写锁内 `erase_interval` 摘表，释放 vm 锁后再做 unbind/sweep/destroy（interval 摘表后对查找不可达，`teardown_sweep` 对每个唯一宿主 `ummu_host_get` 取临时引用保活，解绑后 refcount>1 才 `ummu_proxy_sweep_holes`，最后 `ummu_host_put` 归还；只取 host.lock 叶锁，不取 vm/AS 锁，无新增锁序边）；`ummu_proxy_sweep_holes` 改为单调 cursor 的 O(N) 单遍扫描（锁内 `host.lock` 合并 rmap 覆盖/收集摘链，锁外 `ummu_chunk_release`，不持 host.lock 调 FPA/AS/睡眠），消除同核 IF=0 卡住 IPI 递送的根因；mprotect/munmap/brk 的 PTE 刷新/撤除必须先放 vm.lock 再进 AS 叶锁 | **新增 2026-12-08（v0.0.0）** |
| `content_host_t::lock`（`pure_mem_t::host.lock` / `private_file_t::host.lock` / `inode_t::host.lock`） | spinlock | 宿主内联树的 `page_index_t（XArray）` / `rmap` / 指针绑定的权威引用计数 `*refcount`（9C-IV：INODE/BLOCK 指向 `inode_t::i_count`，pure_mem/private_file 指向自身 `own_refcount`）；**inode host 的 `window_size` 不使用（D10，唯一范围权威是 `i_lock` 下的 `i_size`）**，本锁保护 `tree.pages` / `rmap` / `refcount`（VFS 的 `inode->host.lock` 就是本行，不另立条目） | ummu（堆分配 host，树为宿主成员）/ VFS inode / VFS private_file_t 内联 | **UMMU 内层**：在 `vm.lock` 之下；irq-save；XArray 节点 insert/delete 与 `retire_node()` 即时 delete 均在锁内（§3.4.1 受控例外）；walk 遍历期间不得 insert/erase（要删先收集，沿用 `proxy_read_chunks` 模式）；反查两段式不变（锁内收集、锁外刷 TLB）。H1 起单锁同时护页索引 / `rmap` / `refcount`（`content_tree` 自带锁延后到 H2）。**2026-12-15 H-1**：refcount 归零判定后必须先放 `host.lock`，再在锁外调 `host->ops->release`；release 回调不得反向重入 `host.lock`（锁序未变）。**2026-12-15 H-2**：inode host 接线。`range_ok` 只取 `i_lock`（不取本锁）；`chunk_load_or_found` 的 `host.lock` 内只查/插 `tree.pages` 与 `pin_count`，`i_size` 快照、FPA 分配、清零、`readpage` 回调全在锁外（先 `i_lock` 快照→放锁→`host.lock`，不嵌套逆序）；`inode_host_release` 在锁外调 `vfs_inode_try_destroy`（其内部 `i_lock > host.lock` 重查三引用，见 VFS 行）；**H-3（2026-12-15）**：tmpfs 公共 chunk helper 的 `within_size` 建页路径按 `i_lock > host.lock` 嵌套复核 `i_size` 并插入；`sb->s_lock` 逻辑容量预占/回滚在锁外（不嵌套任何锁）；摘除 batch 后锁外按 state 回收（`host.lock` 不与 FPA/`s_lock` 嵌套）；**H-4（2026-12-15）**：`private_file_t` 复用本锁；`chunk_load_or_found` 锁内只查/插 `tree.pages` 与 `pin_count`，FPA 分配/清零与源 inode 的 `vfs_inode_read_kernel`（内部取源 `i_lock`/`host.lock`）全在锁外，不与源锁嵌套；create 只在 `i_lock` 下读源 `i_size` 快照后放锁；release 锁内收集/摘 chunk，锁外按 state 回收帧并 delete，再 unpublish / `vfs_inode_put` 源 inode / delete host（不重入本锁）。**2026-12-15 0.2.2 第一阶段（R-05/R-06）**：`ummu_host_unmap_range` / `ummu_interval_unmap_range` 在 `i_rwsem`（truncate/punch 写独占）或单用户线程边界下，持本锁只拷 binding/chunk 值快照（不调 AS、不分配；任务数组分配在锁外 `i_rwsem > kemalloc`），放锁后调 `AddressSpace::lock` 清 PTE + `invalidate_low_half_range`，再回本锁按实际 `pte_cleared` 扣 `chunk.map_count`；**不建立 `host.lock > AddressSpace::lock` 嵌套边**（锁序严格两段式：`i_rwsem → host.lock →(放锁)→ AddressSpace::lock →(放锁)→ host.lock`）；`ummu_interval_unmap_range` 同样不持本锁跨 AS。**2026-12-15 0.2.2 第二阶段（§6 第 3 步）**：`ummu_proxy_sweep_holes` 对 `CONTENT_INODE` 直接返回；`CONTENT_PRIVATE_FILE` 沿 H-4 口径只在 host.lock 内收集/摘链，锁外 `retire_chunk` 回收帧，不重入本锁、不调 tmpfs `s_lock`；`private_file` 未驻留页缺页时在锁外另取源 inode `i_lock` 快照 `i_size`（与本锁不嵌套）；**mmap 进 SHADOW_TABLE** 后 `do_mmap` 文件路径的 `vfs_fd_get` 只在其内部短取 `process::fd_lock`（叶睡眠锁）后即放，之后才取 `i_lock` / 更下层锁，无嵌套新边；本阶段**无新增锁类型/锁序边** | **H1-b/c/d 2026-12-12 归位**；**H1.5-d 2026-12-12 换 XArray**；**2026-12-13 树改为宿主内联（base 不再存 tree 指针）**；**2026-12-15 H-1 release 锁外调用**；**2026-12-15 H-2 inode host 接线生效（release→try_destroy 锁序已登记）**；**2026-12-15 H-3 within_size 建页 `i_lock > host.lock` 嵌套生效**；**2026-12-15 H-4 private_file_t 宿主接线（沿用本锁，无新增锁序边）**；**2026-12-15 0.2.2 第一阶段 rmap 失效两段式（沿用本锁，无新嵌套边）**；**2026-12-15 0.2.2 第二阶段 sweep 文件宿主收口 + mmap fd_lock 短取（无新嵌套边）**；**2026-12-15 S2**：`private_file_create` 在源 `i_lock` 内入链；`private_file_release` 锁外摘 chunk 后持源 `i_lock` 幂等摘链再 put/delete；`vfs_private_invalidate_borrowed_range` 在源 `i_lock` 内取 `ummu_host_get`（嵌套本锁）保活快照，放锁后处理并 put（无 host.lock → 更高层锁反向边）。**2026-12-15 S3a**：`BORROWED` 别名记录（state=BORROWED/real_address=源 chunk*）由本锁 + 源节点锁保护；`source.host.lock > private.host.lock` 为唯一双 host 嵌套方向（借用建立/失效摘 alias），`borrow_count` 归源 chunk 且只在源 host.lock 内增减；`retire_borrowed`/release 只在锁外 delete 记录、绝不 free 源帧；源释放扫描跳过 `borrow_count/pin_count != 0` 的 chunk。**S4**：`private_file` 的 BORROWED 在途 alias 延迟退休（`orphan_borrowed`/`release_pending`）沿用本锁，末 pin 归零的 `ummu_chunk_put` 回调在锁外调 `retire_borrowed`，不新增嵌套边；`inode::i_borrow_hold` 在 `i_lock` 下由 punch/truncate/release 置位、alias 建立在 `i_lock` 内复核（同既有 `i_lock > source.host.lock > private.host.lock`）；`host.refcount` 归零原子判定后 ANON/PRIVATE 禁止 0→1 `get`（INODE 例外）。**2026-12-17 0.2.2.5 S1**：`content_host_ops::note_writable_map` 由 `ummu_chunk_map` 在 AS 写锁释放后、`ummu_chunk_put` 解除 pin 前调用（调用方不持 `host.lock`/AS 锁；c 仍 pinned）；回调只允许短取本锁置 `kDirty` 等状态位，禁止反向调 AS / 发 IPI / 睡眠 / 跨调用持锁；未提供回调零行为变化；不新增锁序边。**同批 S1 余项**：`content_host_ops::sync/evict` 末尾可选槽在无 `host.lock`、可睡眠上下文调用（持有 c 的 pin + kWriteback 协议）；`ummu_mark_dirty_from_ptes` 与 `vfs_host_writeback_range`/`vfs_host_evict_chunk` 均按「`host.lock` 快照/改状态 → 放锁 → AS/同步 I/O/释放帧」两段式，`host.lock` 内不分配不调 AS 不睡眠；无新增锁序边。**2026-12-22 0.2.3 阶段 2**：本锁同时保护 `content_tree::{pages, clock_cursor_off}` 与 `kAccessed` 摘要写入口（`chunk_mark_accessed/chunk_clear_accessed` 调用方须持本锁）；`page_seq`/`page_wait` 由 `page_wait.lock` 独立保护、**不嵌套**本锁；`ummu_harvest_pte_ad` 固定栈快照 + 放锁后 AS 两段式，不新增锁序边。**2026-12-22 阶段 4**：`ummu_chunk_release` 仅在调用方已摘链、**锁外**调用；`pure_mem_release` / `ummu_proxy_sweep_holes` / tmpfs release / private_file release / bdev free / writeback evict 均先短持本锁摘链，再放锁按 state 分派（RESIDENT 放帧、SWAPPED 还槽、BORROWED 归还借用），本锁内不做 FPA/storage lock/睡眠；在途 `kOnDma`/`FAULTING` 在锁外以 `ummu_chunk_release_wait`（线程态 IF=1，经 `page_wait` 序数法）等待或 defer（IF=0 返回 `-EAGAIN`/deferred）。**2026-12-22 阶段 9C-II（inode 销毁公共不变量）**：SWAPPED 还槽失败改为 fail-closed（返回负 errno、不 delete 记录），各释放调用方（tmpfs release_chunk/release_all_ge、private_file dispose_batch、bdev_inode_free_pages、writeback evict、pure_mem_release/sweep_holes/mem_wiring）在 `host.lock` 外失败后按原 key 把记录放回树并保留宿主/报错（`host.lock` 只做短插回，无新增锁类型/锁序边）；`tmpfs_destroy_inode` 在销毁前校验 `tree.pages` 为空且无 pin/borrow/busy 残留，违反走 `panic_v2`；kshell 只读诊断 `ummu stat/inode` 复用 `ummu_tree_registry_scan` 取宿主引用（既有 `g_tree_registry[b].lock > host.lock` 边），锁外读 `i_lock` 与 `host.lock`（两者不嵌套），打印在锁外、不改状态。**2026-12-22 阶段 9C-IV（inode 生命周期根治）**：`content_host_t::refcount` 改为指针 `uint64_t*`（各宿主创建时绑定真实计数器：inode/bdev→`&ino->i_count`，pure/private→自身 `own_refcount`），`host_ref`/`host_unref_became_zero` 在 `host.lock` 内用原子操作访问 `*refcount`；`i_lock > host.lock` 门内 `vfs_inode_try_destroy` 复核统一计数并置 `dying=1`+`I_FREEING`；`ummu_bind` 改为先 `host_ref` 再 `range_ok`（各自独立短锁，不新增嵌套），失败逆序 unref（归零锁外 release）。`private_file_release` 在 dispose 失败且归零无重试入口时复位 `release_active` 并 `panic_v2` fail-fast |
| `g_bdev_table_lock`（`src/fs/bdev/bdev_registry.cpp`） | spinlock（irq-save guard） | 全局 bdev 侵入链 `bdev_list` + 导出 gendisk 侵入链 `g_exported_disks` + 伪 bdevfs sb 发布指针 `g_bdevfs_sb` + **`bdev_entry_t::swap_storage` / `swapoff_busy`（0.2.3 swapoff）** | VFS（bdev 注册表） | **短边锁（9C-IV 更新）**：临界区只做链/指针/原子引用操作；**新增登记边 `g_bdev_table_lock > i_lock`**（`bdev_lookup_inode` / `bdev_get_stats` 在表锁内调 `vfs_inode_get`，后者取 `i_lock` 复核 `I_FREEING`），仍不与 `host.lock` 嵌套、不调 kblk、不分配、不睡眠；禁止反向 `i_lock → g_bdev_table_lock`。**swapoff 扩展**：`bdev_swap_swapon` 成功后/`bdev_swap_swapoff` 全程只在表锁内短读/写 `entry->swap_storage` 与 `swapoff_busy` 标志；`stg->swapoff()`、`delete stg`、FPA/kblk 全在表锁外；`bdev_unregister` busy 检查在表锁内查 `swap_storage != nullptr \|\| swapoff_busy`，放表锁后再单独取 `gendisk::window_lock` 查 `window_overlaps`（两叶锁不嵌套）；禁止持本锁取 `window_lock` 或调 storage 方法 | **新增 2026-12-17（0.2.2.5 S2）**；`bdev_lookup_inode` 锁内线性扫描（少量表项）；`bdev_unregister` 锁外做 i_count/host.refcount/dirty 检查与 gendisk claim `window_overlaps` 检查（阶段 4，不持本锁）；`bdev_get_stats` 两段式快照扫 dirty。**S4 扩展**：`bdev_register_window`（分区窗口 entry 共享同一 gendisk、导出链每个 disk 只挂一次）沿用同一叶锁；`bdev_unregister_disk` 锁内只收集 rdev 快照、锁外逐个 `bdev_unregister`，不新增锁序边；`/dev` 整盘/分区节点入表不写 gendisk claim。**9C-IV（2026-12-22）**：`vfs_inode_get` 改为取 `i_lock` 查 `I_FREEING`，登记 `g_bdev_table_lock > i_lock`；`bdev_unregister` busy 检查改为统一计数 `i_count==1` + `host.lock` 下 `host_refcount_load==1`。**2026-12-29 swapoff 切片**：保护对象扩 `entry->swap_storage/swapoff_busy`，`bdev_unregister` busy 增加二者；`bdev_swap_swapoff` 以 `swapoff_busy` 串行化重复/并发 swapoff（成功清指针后锁外 `delete stg`，失败保留可重试） |
| `g_live_ctrls_lock`（`src/arch/x86_64/core_hardwares/NVMe/NVMe_init_and_shutdown.cpp`） | spinlock（irq-save guard） | NVMe 活动控制器侵入链 `live_ctrls`（节点 `NVMe_Controller::ctrl_link`） | NVMe | **叶锁**：只在 `nvme_live_ctrl_link/unlink/count/snapshot` 内做链操作或指针快照；不与 `cq_lock`/`sq_lock`/`g_bdev_table_lock`/`host.lock` 嵌套；临界区内不发 I/O、不等待、不分配、不回调 bdev/VFS | **新增 2026-12-17（0.2.2.5 S4）**；控制器 READY 后入链，offline/shutdown 拆除前摘链；快照只复制借用指针，重活在锁外 |
| `content_tree` 存活链分桶锁 `g_tree_registry[b].lock`（`src/ummu/ummu.cpp`，每桶一把 `spintrylock_cpp_t`） | spinlock（irq-save / try） | 该桶的 `head` 链与 `content_tree::reg_next` / `reg_bucket` | ummu（全局） | **叶锁（阶段 7 加一条唯一短嵌套边）**；插入随机选桶 + try_lock 失败退让到相邻桶（有限次后退回阻塞锁），删除按 `reg_bucket` 精确定位；`ummu_tree_registry_count()` / `ummu_tree_registry_scan()`（stage7 kswapd 树快照）逐桶持锁，不把全部桶锁一起拿。**禁止 host.lock → 桶锁**；仅允许 `g_tree_registry[b].lock > content_host_t::lock`（`ummu_tree_registry_scan` 在桶锁内为存活树做 `host_ref` 短取引用：原子性 + dying/0→1 检查，不调 ops/不睡眠/不分配）；放桶锁后才调 `ops->mem_wiring`/I/O/`ummu_host_put` | **H1-b 2026-12-12 新增（单链）→ 2026-12-13 提前分桶（boot.cfg `ummu.tree.shards`）**；**2026-12-22 阶段 7 增 `ummu_tree_registry_scan` 快照 ref 保活（唯一短嵌套边）** |
| `g_registry_init_lock`（`src/ummu/ummu.cpp`） | spinlock | 首次建立桶数组（`g_tree_registry` 发布指针 / shards / mask / PRNG 种子） | ummu（全局） | **一次性叶锁**：`kernel_start` 单线程调用；锁内 `new[]` 桶数组（§3.4.1 受控例外），顺序固定 `init_lock > kemalloc bin/extent`；建好后不再参与热路径 | **2026-12-13 新增（存活链提前分桶）** |
| `content_tree::page_wait.lock`（= `task_wait_queue::lock` 实体，`src/include/ummu/content_tree.h` 内嵌 `task_wait_queue page_wait`） | spinlock（irq-save guard） | `content_tree::page_wait.inner` 等待队列 + `content_tree::page_seq`（等待谓词代次） | ummu（per-tree，存活链分桶树内联） | **调度链最高**：`page_wait.lock > task_lock > sched_lock`（沿用 `task_wait_queue::lock`）；**与任何 `host.lock`/`vm.lock`/`i_lock`/`AddressSpace::lock` 不嵌套**；`content_page_wake_all` 锁内 bump `page_seq` 一次 + `bq_pop_all`，出锁 `bq_flush_pending`；锁内不睡眠/分配/I/O；等待者判谓词+入队在同一锁临界区 | **新增 2026-12-22（0.2.3 阶段 2，R2；字段与 helper 已落地，真实睡眠唤醒 L2 验证）** |
| `global_swap_storages_lock`（`src/ummu/swap.cpp` 定义，`swap.hpp` extern 声明） | spinlock（irq-save guard） | `global_swap_storages[64]` 发布/摘除/lookup + `swap_storage_t::lookup_refs_` 查找 pin（`swap_storage_lookup_access` pin/unpin/pin_all 均在本锁内增减） | swap 引擎（全局） | **叶锁（已激活 0.2.3 阶段 3）**：只做指针/计数操作；不持锁调 storage 方法/IO/FPA/kblk/睡眠；与 `host.lock` / `swap_storage_t::lock` / `gendisk::window_lock` / `AddressSpace::lock` 不嵌套（`swapon` 先在锁外找空 id，再取本锁 CAS 发布）。**swapoff 切片（2026-12-29）**：lookup pin 协议——按 area 取 storage 时在 global 锁内确认表项非空后 `lookup_refs_++`；摘表后新 lookup 返回 nullptr；用毕 put 递减；`swap_global_status_snapshot`/`swap_global_reconcile` 在 global 锁内逐个 pin 拷指针数组，放锁后逐项 storage.lock 访问再 put；sync 桥/`swap_engine_release_slot_for_area` 同口径，禁止裸指针跨锁释放点。Phase6 在 global 锁内确认身份后置 `global_swap_storages[area]=nullptr` 摘表，**放锁后**线程态等待 `lookup_refs_==0`（不得持锁自旋/睡眠）再返回给调用方 delete；`swap_engine_area_swapping_off` 在 global 锁内 pin 取 storage、放锁后 storage.lock 读 flag、再 global 锁内 unpin（叶锁不嵌套） | **2026-12-22 阶段 3 落地（`src/ummu/swap.cpp`；`swap_storage_t::swapon/swapoff` 唯一读写点）**；阶段 2 预登记转正；**2026-12-29 swapoff 切片**：全量排干实现取代旧「仅空 storage 注销」路径，增 lookup pin 两段式/Phase6 摘表等归零，锁实体仍为叶锁 |
| `swap_storage_t::lock`（`src/ummu/swap.cpp` 实现；字段在 `swap.hpp`） | spinlock（irq-save guard） | `intervals`/`window_regs`（swapon 后只读）、`fnd`/bitmap、`free_slots_`/`in_storage_chunks_`/`swap_*_pages_`/`inflight_count_`、`io_pool` 位图/指针、`active_`/`swapoff_in_progress`/`area_id_`（`lookup_refs_` 归 `global_swap_storages_lock`，不在本锁） | swap 引擎（per-storage） | **叶锁（已激活 0.2.3 阶段 3）**：短临界区；不嵌套 `host.lock`/`global_swap_storages_lock`/`gendisk::window_lock`/AS/FPA/kblk/调度锁；不跨 submit/wait/睡眠/分配（元数据分配/析构在 `swapon`/`swapoff` 锁外做；`host.lock` 置/清 chunk latch 与取本锁严格分两段、不嵌套）。**2026-12-22 阶段 4**：`release_swapped_slot` 为 SWAPPED 释放分派唯一还槽入口（`free_slot` 四护栏 + `in_storage_chunks_--`），由 `ummu_chunk_release` 在 host.lock 之外经 `swap_engine_release_slot_for_area`（先 `global_swap_storages_lock` 快照指针并放锁，再取本锁）调用；两把叶锁互不嵌套，也不与 host.lock 嵌套。**2026-12-29 swapoff 切片**：Phase0 在 storage.lock 内置 `swapoff_in_progress=true`（`active_` 保持到 Phase6 对账通过后才清）；Phase1 在 storage.lock 内取 `in_storage_chunks_` 快照，latch 在 `host.lock` 内完成；Phase5 的 `free_slot`/`in_storage_chunks_--`/`swap_in_pages_+=slots`/`vm_stat_pswpin_add` 与 `host.lock` 提交分两段不嵌套；Phase6 对账/停用/搬出指针在本锁内，global 摘表/窗口注销/释放帧与元数据/`new`/`delete`/`content_page_wake_all` 均锁外；不持本锁调 FPA/kblk/host.lock/page_wait/`ummu_host_put`/睡眠 | **2026-12-22 阶段 3 落地（`src/ummu/swap.cpp`：槽 alloc/free、池 bitmap、inflight/计数器）**；阶段 2 预登记转正；阶段 4 增 `release_swapped_slot`（释放分派）与 `status_snapshot`（swapstat 只读快照，锁内拷字段）；**2026-12-29 swapoff 切片**：全量排干 Phase0–6 落地（见 `swap_engine.md` §6），锁类型/层级不变 |
| `g_pressure_init_lock`（`src/memory/vm_pressure.cpp:40`） | spinlock（irq-save guard） | 一次性发布 `g_pressure` 指向 `.bss` 上 placement new 的 `vm_pressure_state`（拒绝重复 init）+ 测试 reset 互斥；不保护运行期水位字段（由 `q.lock`/原子变量承担） | memory（全局低水位） | **低频初始化/测试锁**：正常 init 只 placement new（静态存储，无堆分配、不睡眠）；`vm_pressure_test_reset` 嵌套 `g_pressure_init_lock > vm_pressure_state::q.lock`（仅测试路径，其余路径不嵌套）；不与 `bcb.lock`/`host.lock`/storage lock 嵌套 | **登记 2026-12-27（LCK-04，代码既有）**；`kinit.cpp:238` 启动单线程调用，`kswapd_start` 有 `vm_pressure_ready()` 保护后兜底调用 |
| `vm_pressure_state::q.lock`（FPA 低水位唤醒；实体 = `task_wait_queue::lock`；全局等待点 `.bss` placement new） | spinlock（irq-save guard） | `seq` + `low_pages/high_pages` 的等待谓词读写 + 等待者队列 `q.inner` | memory / scheduler（全局低水位唤醒） | 同调度链规则：`task_wait_queue::lock > task_lock > sched_lock`；**不与 `bcb.lock` / `host.lock` / storage lock 嵌套**；`vm_pressure_notify_if_low` 在 FPA `alloc` 成功且释放 `bcb.lock` 后调用，只锁内读 free/bump seq/pop，出锁 `bq_flush_pending`（不睡眠/分配/I/O，IF=0/IRQ 安全）；等待者 `vm_pressure_wait_low` 在 q.lock 内同时读 free+seq 再 `block_if_equal`（无丢唤醒）；`free` 不通知，high 停止由 kswapd 每批重采 free 判断 | **2026-12-22 阶段 7 落地（`src/memory/vm_pressure.cpp`，R4）** |
| `gendisk::window_lock`（`src/include/block_device.hpp` 字段；`src/block/kblk_gendisk_windows.cpp`） | spinlock（irq-save guard） | `gendisk` 区间登记树 `windows`（零分配侵入红黑树根/节点/旋转/侵入节点）与重叠查重（只查重叠不合并） | block / swap / RavenFS（per-gendisk） | **叶锁（已激活 0.2.3 阶段 3）**：只短查/插/摘/查重；不调 kblk、不分配、不睡眠；**不与 `g_bdev_table_lock` / `swap_storage_t::lock` / `global_swap_storages_lock` / `host.lock` 嵌套**；`swapon` 的窗口预检/登记/回滚均在锁外逐次取本锁，失败只撤销已登记项；`bdev_unregister` 查 claim 已接线：在标记 unregistering 并放 `g_bdev_table_lock` 后单独取本锁查 `window_overlaps`，命中返 `-EBUSY`；`swap_global_status_snapshot` 在 global 叶锁内 pin 拷指针、放锁后逐个 storage.lock 快照再 put（不嵌套）。**swapoff 切片（2026-12-29）**：`swapoff` Phase6 对账通过并摘 `global_swap_storages[area]` 且等 lookup pin 归零后，逐 interval 调 `window_unregister` 注销本 storage claim（在无 host/storage/global/bdev 锁下进行；`bdev_swap_swapoff` 成功后才 delete storage）；`bdev_unregister` 的 `swap_storage/swapoff_busy` 检查在 `g_bdev_table_lock` 内，`window_overlaps` 检查在放表锁后单独取本锁（不嵌套） | **2026-12-22 阶段 3 落地（`kblk_gendisk_windows.cpp` 实现 `window_check/register/unregister/overlaps/count`）**；阶段 2 预登记转正；阶段 4 bdev claim busy 检查接线；**2026-12-29 swapoff 切片**：登记声明 Phase6 注销时机与锁外顺序 |
| `vm_stat` 计数器（无锁原子，非锁实体） | 无（`__atomic_load/fetch_add/sub`，饱和减 CAS） | 全局 `vm_stat` 计数快照（`SwapTotal/SwapFree/SwapCached/Cached/Dirty/Writeback/pswpin/pswpout/kswapd_steal`） | memory（全局单一真相） | 写入只在各子系统短临界区内（FPA 原子 free_pages、`host.lock`（chunk_account）、`swap_storage_t::lock`/`global_swap_storages_lock`（swap）、`mem_wiring` 成功出口）或单写者；读用原子快照；不新增锁实体、不在锁内睡眠/分配 | **2026-12-22 阶段 7 落地（`src/memory/vm_stat.cpp` + `chunk_account.h`，R5）** |
| `superblock::s_vfs_lock` | `krwlock`（`Scheduler/sleep_sync.h`，可睡眠） | 命名空间：路径解析 vs create/unlink/rename（per-sb） | VFS（per-sb） | **睡眠锁外层**（见 §3.5 VFS 块）；之下可嵌 `i_rwsem` 与全部 VFS 自旋锁 | **0.2.0 设计登记（代码未落地）2026-12-13**；**9C-V（2026-12-22）**：只读/路径入口补锁——`vfs_stat`（含 `AT_EMPTY_PATH`）、`vfs_truncate`、`vfs_fallocate`、`vfs_statfs`、`vfs_swapon`、`vfs_readlink`、`vfs_chdir` 及 kshell `run`/`ls`/`rmdir`/screen 目录补全的 walk 在起点 sb 的 `s_vfs_lock(shared)` 内完成（与 `s_vfs_lock(write)` 的 unlink/rmdir/rename `d_drop`/`tmpfs_dir_del` 串行）；`vfs_swapon` 锁内只 walk + 取 rdev/`vfs_inode_try_get`，bdev/REG 回调在锁外执行（遵守回调不得持 VFS 锁契约）。**2026-12-29 swapoff 切片**：`vfs_swapoff` 与 `vfs_swapon` 同锁口径——`s_vfs_lock(shared)` 内只 walk + 取 `i_rdev`/REG inode 引用，锁外经 `bdev_lookup_inode` 取 bdev inode（沿用 `g_bdev_table_lock > i_lock`）并调 `i_op->swapoff`（可睡眠/做 I/O，不持 `s_vfs_lock`/`i_rwsem`/任何自旋锁）；不新增嵌套边。单 sb 取锁、不嵌套多把 sb 锁（无 ABBA）；未新增锁类型/锁序边（沿用 `s_vfs_lock > i_rwsem > ...`） |
| `inode::i_rwsem` | `krwlock`（可睡眠） | 文件数据：read 共享 vs write/truncate/fallocate 独占；O_APPEND 的「读 size + 写」在同一独占区 | VFS（per-inode） | **睡眠锁内层**：`s_vfs_lock > i_rwsem`；`i_rwsem > kemalloc bin/extent`。**0.2.2 第一阶段**：truncate 缩小 / fallocate PUNCH_HOLE 在写独占区内按「改 `i_size` → `ummu_host_unmap_range`（host.lock 快照 → 放锁 → AS 叶锁清 PTE/发布 epoch → 放锁 → 本地/远端定向 shootdown 等 ACK → 回 host.lock 扣 map_count）→ 最后 release chunk 帧」；它与 `host.lock` / `AddressSpace::lock` 均**顺序持有不嵌套**（AS 叶锁在 host.lock 释放之后；IPI 等待在 AS 锁外、线程态 IF=1，handler 不取 `i_rwsem`/任何锁，无逆序边） | 同上（2026-12-13）；**2026-12-15 0.2.2 失效顺序边** |
| `vfs_view::lock` | spinlock | 本 view 的 `mounts` 链 + `root` | VFS（per-view） | **短持有**，仅在 `s_vfs_lock` 之下（`s_vfs_lock(write) → view->lock`）；拿到只做链操作、不睡眠；不与 `i_rwsem` 及更内层锁嵌套 | 同上（2026-12-13） |
| `dcache::lock` | spinlock | 全局 dcache 桶链 + LRU + `nr_entries`（全局单表，不随 sb） | VFS 全局 | 自旋层级（见 §3.2 VFS 行）；`i_rwsem > dcache->lock`；**持锁不分配**（miss 先出锁分配候选再 double-check） | 同上（2026-12-13） |
| `inode_hash::lock` | spinlock | 全局 inode 身份桶链（键 `(i_sb, i_ino)`，全局单表） | VFS 全局 | 同上（`dcache::lock` 同级，两者不嵌套）。**9C-IV 新增边 `inode_hash::lock > i_lock`**：`inode_hash_find` 在桶锁内调 `vfs_inode_try_get`（取 `i_lock` 查 `I_FREEING`，失败返回 miss）；禁止反向 `i_lock → inode_hash::lock`（`vfs_inode_try_destroy` 先放 `i_lock` 再 `inode_hash_remove`） | 同上（2026-12-13）；**9C-IV（2026-12-22）inode_hash_find 改 try_get 防复活** |
| `dentry::d_lock` | spinlock | `d_count / d_mount_count / d_flags / d_inode` | VFS | 内层：`dcache::lock > d_lock`；**禁止 `d_lock → dcache->lock`**（§3.3） | 同上（2026-12-13） |
| `inode::i_lock` | spinlock | `i_size / i_nlink / i_flags / 时间戳 / i_uid / i_gid` + `i_count`（统一计数，原子读写；`vfs_inode_try_get/get` 在 `i_lock` 下查 `I_FREEING` 后取引用）+ **`i_private_files` 反指链（link/unlink/短快照，S2）** | VFS | 内层：`d_lock > i_lock > host.lock`；上层边：`process_vm_table::lock > i_lock`、`g_bdev_table_lock > i_lock`（9C-IV）、`inode_hash::lock > i_lock`（9C-IV）；锁内不拷用户。**H-2 新增边**：`process_vm_table::lock > i_lock`（`ummu_bind` I3 → inode host `range_ok` 快照 `i_size`，放锁后返回；9C-IV 起 bind 先 `host_ref` 再 `range_ok`，两锁各自短取不嵌套）；`vfs_inode_try_destroy` 在 `i_lock` 内嵌 `host.lock` 复核统一计数 `*host.refcount`（= `i_count`）并置 `host.dying=1`+`I_FREEING`，出锁后才摘 hash/unpublish/destroy；`vfs_inode_get` 遇 `I_FREEING` panic fail-fast、`vfs_inode_try_get` 返回 false；**禁止 `i_lock → inode_hash::lock` / `i_lock → g_bdev_table_lock`**。**S2 边**：`i_lock > source_inode.host.lock > private_file.host.lock`；`i_lock` 内只做链操作、短快照与 `ummu_host_get` 临时引用（嵌套 private.host.lock），禁止持锁 unmap/分配/睡眠，禁止与 `AddressSpace::lock` 同持；禁止反向 `private_file.host.lock → source_inode.host.lock`；`vfs_inode_try_destroy` 在 `i_lock` 内检查 `i_private_files.empty()`，非空拒绝销毁（账目违约防御） | 同上（2026-12-13）；**2026-12-14 保护对象扩入 `i_uid / i_gid`（B3 溶解器经 `vfs_set_owner` 写 image uid/gid）**；**2026-12-15 H-2 接线生效（i_lock > host.lock / vm.lock > i_lock 已登记）**；**2026-12-15 H-3 tmpfs 公共 chunk helper #PF 插入以 `i_lock > host.lock` 复核 i_size（truncate 先改 i_size 再回收）**；**2026-12-15 S2 反指链保护对象与 `i_lock > source_inode.host.lock > private_file.host.lock` 锁序登记**；**2026-12-15 S3a**：借用建立/源失效摘 alias 在该 `i_lock > source.host.lock > private.host.lock` 嵌套内只做查找/计数/树插入，禁止持 `i_lock` 做 unmap/分配/睡眠，禁止与 `AddressSpace::lock` 同持；**S3b**：CoW 提交仍在 `i_lock(source) > source.host.lock > private.host.lock` 内复核 alias 并替换为 owned，锁内只查/插/计数，复制与 AS 操作全在锁外。**S4**：新增 `inode_t::i_borrow_hold`（新增字段，仍由 `i_lock` 保护；不新增锁）——punch/truncate/release 在 `i_lock` 内短暂置位，`private_file_borrow_alias` 在既有 `i_lock` 范围内复核 >0 则回退私有复制；punch 在闸门内完成 invalidate→release→零化，truncate 在 i_size 更新后也持闸；锁内仍只做计数/查找，不 unmap/分配/睡眠、不与 AS 同持 |
| `file::f_lock` | spinlock | `f_pos` | VFS | **叶锁，不嵌套**：快照/更新完即放，再进 `host.lock` 等页操作（§3.3） | 同上（2026-12-13） |
| `process::cwd_lock` | spinlock | `process.cwd`（mnt+dentry 引用）替换；线程组共享 | VFS / scheduler（per-process） | 见 §3.2 VFS 行；**锁内只做 `old = cwd; cwd = new;` 的结构体换出**；walk / `path_get` / `path_put` 必须在锁外（先快照再解析） | **0.2.0.x D-1 落地 2026-12-14** |
| `process::fd_lock` | `kmutex`（可睡眠） | `process.fds`（fd → `file_t*` 红黑树，0/1/2 也是普通表项；**每进程 fd 数暂定无限**，只剩 int 的 2^31 物理边界）的分配/查找/摘除；节点存 file_t*，可共享同一 file_t | VFS / scheduler（per-process） | **叶睡眠锁**：不与 `s_vfs_lock` / `i_rwsem` 或任何自旋锁嵌套；锁内允许 rb 节点分配（§3.4.1 受控例外）；**持锁只做树操作 + `vfs_file_get`，I/O 与 `vfs_file_put` 必须出锁** | **0.2.0.1 新增（M3-1）2026-12-13**；**2026-12-14 D-3 起无 0/1/2 特例**；**2026-12-14（0.2.0.2）取消 256 槽上限** |
| `handle_table::bucket_lock` | spinlock | handle → `file_t` 桶链（handle 永不复用） | VFS 全局 | 见 §3.2 VFS 行；持锁只做链操作，`file_t` 释放出锁 | 同上（2026-12-13） |
| `tmpfs_sb_info` 计数（`superblock::s_lock`） | `spinlock_cpp_t`（irq-save guard） | `nr_inodes / nr_pages / ino_next`（D11：`nr_pages` = sb 下所有 REG/LNK content_tree 逻辑页容量，驻留+已换出）与 ENOSPC/max_inodes 判据 | tmpfs 后端 | **不参与嵌套**：独立短临界区，不在 `host.lock` / `i_lock` / FPA 锁内取；H-3 逻辑页预占/回滚在 chunk helper 的锁外做（`host.lock` 摘树后再锁外 `--`）；`tmpfs_fallocate`/`pages_write` 预扫先 `host.lock` 计数、放锁后 `s_lock` 检查 | 2026-12-13 预登记为「原子/候选 s_lock」；**2026-12-15 H-3 落地为 `sb->s_lock` spinlock 并登记不嵌套边** |
| `bitmap::bitmap_rwlock` / `used_bit_count_lock`（`src/include/lib/bitmap.h:11-12`） | rwlock / spinlock（**仅字段声明**） | 宣告用途：位图本体 / 计数 | lib | —（当前 `src/` 无任何获取点；`bitmap_t` 方法不加锁，`kernel_bitmap` 用独立缓冲） | **2026-12-27 核对（LCK-06）：仅头文件字段声明、无获取点**；不计活跃锁，待设计方清理/接线 |
| `textConsole` 锁（旧称：实例 + `runtime_service_create_lock`） | trylock（**未找到实体**） | 旧称 GOP 控制台 / 创建 | console | —（当前 `textconsole_GoP` / `init_textconsole` 无锁成员、无获取点；UART `g_uart_runtime_service_create_lock` 实属 `PortDriver.cpp`，见下/LCK-05） | **2026-12-27 核对（LCK-06）：疑旧文案/无对应锁实体**；待设计方确认删除旧行或归并（不改代码） |
| `PortDriver` / UART 发送环锁（旧称 `PortDriver::lock`；`src/arch/x86_64/core_hardwares/x86_arch/PortDriver.cpp`） | trylock（手工 lock/unlock） | `tc_uart_ring::lock`（发送环 head/tail/slots/计数）+ `g_uart_runtime_service_create_lock`（服务线程创建/环发布） | driver（kernel PortDriver） | **待设计方拍板（LCK-05，仅登记不整改）**：`serial_init_stage2` 持 create 锁在 IF 未保存的手工区里做 FPA 分配 + `creat_kthread`；环提交/服务线程手工配对 `tc_uart_ring::lock`；`rg 'serial_init_stage2\s*\(' src` 仅见声明/定义，当前启动路径启用情况未确认 | **2026-12-27 核对（LCK-06）：定义/获取见 `PortDriver.cpp:19,32-55,204-250,296-304`**；归 LCK-05 等待保留/退役决策 |

> 「待登记」= 锁实体存在、但**没有成文锁序**。加锁路径若跨子系统，必须先补锁序再改代码。
>
> **VFS（0.2.0）为预先登记**：上表 `s_vfs_lock` / `i_rwsem` / `vfs_view::lock` /
> `dcache::lock` / `inode_hash::lock` / `d_lock` / `i_lock` / `f_lock` / `cwd_lock` /
> `process::fd_lock` / `handle_table::bucket_lock` / `tmpfs_sb_info` 计数共 12 行；
> **`process::fd_lock` 已随 M3-1 落地（2026-12-13），其余未落地**；handle 表在
> 0.2.0.1 暂缓（D11，无 handle 层）。锁序以
> `Docs/vfs/vfs_0_2_0_tmpfs_struct_draft.md` §6.2 为权威；落代码的那一跳
> 必须按 §六 流程复核（尤其睡眠锁 → 自旋锁的每条边），并在同一 commit 内更新状态列。
> `inode->host.lock` 不另立条目——它就是上面 UMMU 的 `content_host_t::lock`。
>
> **2026-12-14（0.2.0.x D-5）下线两行**：`out_ring::lock` 与 `out_ring::waiters.lock`
> 随 `out_ring` / `process::out[2]` 整体删除而消失，不再登记——用户输出改走
> `/stdout.<tid>.txt`、`/stderr.<tid>.txt`（fd 1/2 是普通表项，D1，2026-12-18 起
> 文件名按 leader tid 分进程），没有环锁可排。
> 同批把 `process::fd_lock` 的保护对象从「fd≥3」改为「fd 0..255」。
> **2026-12-14（0.2.0.2 前置）再改**：保护对象去掉 256 槽上限，改为「fd 表」——
> `process::fds` 不再有每进程 fd 上限（设计方拍板「暂定无限」），`vfs_fd_alloc`
> 只在 rb 节点分配失败时返回 `-ENOMEM`，`-EMFILE` 仅剩编号耗尽 2^31 的理论路径。

**memory 子系统自旋锁总序（2026-12-07 登记）**：

```
kspace_pagetable_modify_lock  >  kspace_vm_table_t::lock  >  GMlock  >  BuddyControlBlock::lock
        (最外)                        (次外)                    (次内)       (最内)
```

- `table_lock` 内：`insert` / `remove` 可在表锁内 `new` / `delete` 节点（§3.4.1 例外）。
- ~~`hcb_lock → GMlock`：`kalloc` 命中冷堆 → `HCB_v2::online` → `enable_VMentry`。~~
  **2026-12-11 删除**：kpool 直映射化后 `online` 只走 FPA，不在 `hcb_lock` 内取 `GMlock`。
- **反向一律禁止**：持 `GMlock` 时不得 `kalloc`。
- 层 3 / 层 1 用 try-lock 优先（失败换堆 / 换 BCB），所以即使将来出现顺序不一致，
  也不会立刻 ABBA 自旋；但这**不是**放宽锁序的理由。

**kemalloc 锁族总序（2026-12-12 登记，与上面的旧 kpool 族不交叉）**：

```
bin_lock[class] / extent_lock   >   pagemap.lock   >   bcb.lock
bin_lock[class] / extent_lock   >   meta_pool.lock >   bcb.lock
```

- `pagemap.lock` 与 `meta_pool.lock` **互不嵌套**；两者在扩容取页时会下探到
  `BuddyControlBlock::lock`（FPA 页后端）。
- bin / extent 之间互不嵌套（一次只操作一个 class / 一条 extent 链）。
- per-CPU cache 现为**每 CPU 一把叶子锁**（`cache_lock`）：owner 快路径与 sweeper
  远程 drain 共用，锁内只搬运指针数组，不嵌套 bin/extent；`cache::install` 用
  `__atomic_exchange_n` 发布，不持任何 core 锁。
- `event_t::wake_lock` 同为叶子锁，只保护 `seq/slot`；唤醒侧出锁后才
  `bq_flush_pending`（两段式），不参与 bin/extent 链。
- 2026-12-12 设计方拍板：**保留 cache 锁**。sweeper 会 flush 别的 CPU 的 cache，
  没有锁就没有并发安全边界；「快路径完全无锁」的收益不值得为它增加 owner-driven
  协议与延迟回收。
- M2 之前旧 kpool 与 kemalloc **不同时承担分配**：旧路径仍服务 kernel.elf，
  kemalloc 只在宿主测试运行；切换那一跳必须重新确认两族之间没有嵌套边。

---

## 六、变更流程（强制）

```
新增锁
  1. 先在本文件 §五 登记：名字 / 类型 / 保护对象 / 归属 / 锁序层
  2. 再写代码；锁序层不确定就先问设计方
修改锁（类型 / 保护对象 / 锁序）
  1. 同一 commit 内更新本文件（§二 §三 §五 任一命中都要改）
  2. 若牵动子系统 spec（如 block_if_equal_pointer_draft.md §二），同 commit 一并改
  3. commit message 用 `lock:` 前缀，正文写清「旧序 → 新序 + 为什么」
删除锁
  1. 从 §五 移除，并在 §七 留一行「何时因何删除」（防止后来者再引入）
```

**判据：** 一个锁改动如果在本文里找不到痕迹，就是没做完——不管代码多正确。

---

## 七、历史决策（为什么这么定）

1. **`reentrant_spinlock_cpp_t` 弃用**（c4a7438）
   旧 `spinlock_interrupt_about_guard` 是「先 lock 再 cli」，存在「已持普通自旋锁、本核中断仍开」
   的窗口；同核中断重入同一把锁即自死锁（WRAITH 在 TCG+SMP6 下 sleep/wake ↔ IPI 重入）。
   改为 ctor 先 `cli` 再 `lock`，可重入锁失去存在理由，全部调用点改用
   `spinlock_cpp_t + spinlock_interrupt_about_guard`。
2. **`sink_lock` 必须 irq-save**
   printk 会在 IRQ 上下文被调用（NVMe AER 等）；裸 `lock()` 会「线程持锁 → IRQ 里 printk → 同核自旋死」。
3. **唤醒的重活出锁做**
   「锁内 pop → 栈上 batch → 出锁 set_ready」自句柄版沿用至今；现行实现见
   `bq_pop_all` / `bq_flush_pending`（`Scheduler/bq_system.cpp`）。
4. **等待段开中断**（f7cb822）
   TLB shootdown v4 用 `enable_interrupt_guard` 让等待可中断，根治并行死锁；代价是等待期间不得持 IF=0 锁。
5. **`task_wait_queue::lock` 必须跨「判谓词 + 入队」整段持有**（2026-11-06）
   指针版 `block_if_equal` 把 arg0 从 `bq_id_t` 换成队列本体指针：等待侧在 `task_wait_queue::lock`
   内完成「读谓词 → set_blocked → 入队」，唤醒侧对应「锁内 `bq_pop_all` → 出锁 `bq_flush_pending`」。
   两段必须互斥，否则唤醒者可能恰在「判完谓词、尚未入队」之间把队列 pop 空 → 丢唤醒。
   而该原语**已无 5s 超时兜底**（自扫依赖全局容器枚举，随句柄系统退役）：丢了唤醒就是
   任务永久挂起，没有第二道防线——这把锁因此是「正确性锁」而非「性能锁」，不许缩短持有段。
6. **唤醒侧可以在真 IRQ 上下文**（2026-11-06 第 2 跳实测）
   i8042 `publish_event`（`i8042_cpp_enter` 中断入口 → 解析 → 发布）就在 IRQ 里执行
   「`task_wait_queue::lock` 锁内 `bq_pop_all` → 出锁 `bq_flush_pending`」。安全前提是同核不重入：
   等待侧持锁期间走 `spinlock_interrupt_about_guard`（先关中断再拿锁），所以本核中断不会
   在持锁段插入；跨核中断只是在锁上自旋等一小段（临界区内无睡眠、无等锁以外的等待）。
   `bq_flush_pending` 必须留在锁外——它要拿 `task_lock`（层级锁序 1 > 2），并在其中
   `set_ready`/异核入队。
7. **句柄系统整体删除**（2026-11-06 第 4 跳）
   `container`（`rb_map<bq_id_t, block_queue*>`）/ `container_lock` / `bq_alloc` / `bq_free` /
   `next_will_alloc_qid` / `block_queue::qlock` / `block_if_equal_byqid`（调用号 6）/
   `bq_timeout_sweeper`（5s 兜底自扫）全部删除。删除顺序是「先迁移调用点、后拆地基」：
   第 1~3 跳把 i8042 与 NVMe 全部换成 `locked_list` 指针版（指针版不带超时），
   本跳确认零调用者后再连根拔。**不要重新引入全局等待队列句柄表**——等待谓词与队列
   必须同属一个结构，跨结构借锁/查表正是这一轮退役要消灭的东西。
8. **超时兜底不再是原语的职责**
   5s 自扫依赖全局容器枚举，容器一删它就没腿；设计方判断「超时兜底是中断 CI 自动化
   水平不够时代的补丁」，改为「丢唤醒 = 永久挂起，防线移交 CI」（§七.7 同源决策）。
   以后要加超时必须先有一个不依赖全局句柄表的枚举机制。
9. **睡眠锁只做 FIFO 点唤醒，不广播**（2026-11-15）
   `kmutex` 用 `bq_pop_head` 严格交接；`ksemaphore` 每个 permit 交给队首；
   `krwlock` 用 `task::wait_kind` 标签，一次只醒队首连续的读者或一个写者。
   `bq_pop_all` 继续留给 i8042/r8169 的广播语义，两者不混。
   （NVMe 已于 2026-11-25 改为每 cid 单槽等待位，不再用 `bq_pop_all`。）
   调用号 8 `block_if_equal_tagged` 在 trap 内、`task_lock` 下写标签，与入队同一临界区。
10. **单槽等待位（调用号 9）把「队列锁」换成「调用方锁」**（2026-11-25）
   `block_if_equal_slot(lk, slot, checker, token, wait_type)` 不建链表、不分配节点：
   等待者落进调用方给的 `task*` 单槽，`lk` 由调用方提供，且必须就是唤醒侧
   「翻谓词 + 取槽」持有的那把锁（两侧不同锁 = 丢唤醒，本原语无超时兜底）。
   锁序与 7 号同构：`lk > task_lock`；唤醒侧锁内只取槽，`bq_flush_pending` 留在锁外。
   槽位非空时再落第二个等待者属调用方记账错误（槽位复用），trap 内直接 panic，
   不允许静默覆盖成永久挂起。首个使用者：NVMe `sq_complex_t::waiters[cid]`。
11. **内核环球：锁归环，写走 `write_record`，读走 `snapshot_valid`**（2026-11-26）
   审计发现 `DmesgRingBuffer_v2` 的 `lock` 成员**从未被任何调用点使用**：runtime
   `klog::printk` 用私有 `g_printk_lock`、`init_printk` 完全裸写、`kglog` 裸读活环。
   更糟的是 `kernel_start` 在 `create_first_kthread()` 之前就 `sti`，`init_printk`
   的「单 BSP 无抢占」前提早已不成立（IRQ 里的 `klog::printk` 与它并发）。
   修正方向（设计方拍板 A）：`kernel_ring()->lock` 成为**唯一**写者锁与快照读锁；
   `record_add + putsk` 合并为 `write_record()`（一次 irq-save 临界区，禁止调用点
   自己包一半锁）；`kglog` 从活环直接 `pwrite` 改为 `snapshot_valid()` 锁内拷贝后
   再渲染/落盘。panic 旁路保留无锁，但写成显式豁免（§四.5）。
   代价：快照临界区是一次 ≤2 MiB memcpy（拷贝有效前缀，通常远小于 2 MiB），
   IF=0 窗口随环大小线性增长；这是「不撕裂」的硬成本，登记在案。
12. **IF=0 自旋锁内允许分配，但必须是「闭包成立」的受控例外**（2026-12-07）
   起因：`kspace_vm_table_t::insert/remove` 长期在表锁内 `new`/`delete` 节点
   （字符串已提前到锁外复制），运行没有翻车；设计方要求解释「为什么没出问题」，
   并要求先把 RAII 改好、再补文档。
   审计结论：安全 ≠「自旋锁里分配天然安全」。kpool 路径满足一组闭包（不睡眠、
   不等待事件、不触发缺页、不回头递归、锁序单调 `table>hcb>GM>bcb`），加上
   调用方保证入口 IF=0，才使「持锁分配」在正确性上无懈可击。任一条破了就是
   自死锁或缺页风暴，所以写成 §3.4.1 的五条硬条件，而不是一句「允许」。
   同批修掉的两个隐患（代码先落、文档同批登记）：
   · `search/insert/remove/all_node_print` 的裸 `lock()` → irq-save guard
     （条件 1 从「靠调用方自觉」变成「锁自己保证」）；
   · `alloc_available_space` / `enable_VMentry` 的「guard 外又手工 unlock」
     双重解锁（§四.2）。
   附带登记：`table_lock > hcb_lock > GMlock > bcb.lock` 全序，以及
   `hcb_lock → GMlock`（冷堆 online）这条不显眼的边。
   2026-12-11：kpool 直映射化（`kpool_phyacc_directmap_draft.md`）删除
   `hcb_lock → GMlock` 边；`online` 只取 `bcb.lock`，反查表零锁。
   后续同批修复（不改变锁序，故不再单独改条文）：
   · `all_node_print` 改为锁内拷贝、锁外 `pr_info`（名字一并拷进栈上小批）；
   · `alloc_available_space` 空隙扫描的 `do/while(front_node != maxnode)`
     空指针解引用（单节点树 / 走到最右节点后必崩）；
   · `search()` 由「解锁后返回 `Node*`」改为「锁内值拷贝 `kernel_vm_desc`」，
     副本 `interval_name` 置空，杜绝并发 `erase` 下的悬空读。

---

## 八、待办（未成文锁序）

- **VFS 已登记预期序（0.2.0 设计，M3-1 起 `fd_lock` 已落地，H-2 起 inode host 接线使 `i_lock`/`host.lock` 与 `vm.lock > i_lock` 生效，其余未落地）**：`s_vfs_lock > i_rwsem > {cwd / fd_lock（睡眠叶锁，不参与该链）
  } > dcache/inode_hash > d_lock > i_lock > host.lock` 见 §3.2 VFS 行与 §3.5 的 VFS
  睡眠锁块，handle 表暂缓（0.2.0.1 无 handle 层，D11），其余锁实体已进 §五。**不要当成「已接线」**——落代码那一跳按 §六 复核并更新
  状态列；睡眠锁内的分配边（`i_rwsem > kemalloc bin/extent`）在首次落代码时确认堆锁名与
  实际层级。**2026-12-15 H-2**：inode host 的 `range_ok`/`chunk_load_or_found`/`release`
  锁行为与 `vfs_inode_try_destroy`（`i_lock > host.lock`、`vm.lock > i_lock`）已按 §3.2
  VFS 行 / §五行复核登记。
- **（2026-12-27 LCK-06 核对）内存锁序**：现行层级已登记在 §五「memory 子系统自旋锁总序」
  与「kemalloc 锁族总序」——`kspace_pagetable_modify_lock > kspace_vm_table_t::lock > GMlock > BuddyControlBlock::lock`；
  `AddressSpace::lock` / `g_utlb_stats_lock` 为独立叶锁；kemalloc `bin/extent > pagemap/meta_pool > bcb.lock`；
  `hcb_lock` 已随 2026-12-12 M4 辞旧删除。仍欠清理的是 `FPA_modify` 的 **extern 声明**（§五已列为仅声明/疑似退役，
  无定义/无获取点，不计活跃锁）；另 `interrupt_manage_lock` 同为仅声明名称（见 §五）。
- **中断内不碰堆**（2026-12-10 已结构性消除）：等待队列与 ready 队列都改侵入式后，
  ISR 的 `bq_pop_all` 只摘链、`sched()` 的 ready 入队/出队只做指针赋值，不再有
  `operator delete` / `operator new` → 不再构成 `队列锁 → hcb_lock` 的中断内锁链。
  （历史：`locked_list` 版 ISR 在队列锁内 `bq_pop_all` → `operator delete` → `kfree`，
  2026-11-17 曾靠 `hcb_lock` 自身 irq-save 止血。NVMe 于 2026-11-25、ready/等待队列
  于 2026-12-10 先后退出该链条。）
- `block_queue_spec.md` 已随句柄系统冻结（文件顶部有退役横幅），其中 §3/§4 关于
  `qlock → task_lock` 嵌套的字面张力不再维护——现行路径以 `task_wait_queue::lock` 为准。
- `spintrylock` 使用点的失败语义（重试间隔/放弃后的返回值）未统一，需一轮审计。
