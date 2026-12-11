# kemalloc 设计与实现草案（参考用户态 jemalloc 剪枝）

> 最终版 — 2026-12-11
> 工作树：`kernel_jemalloc/`（分支 `jemalloc-port-research`）
> 参考实现：`/home/PS/PS_git/jemalloc/`（v5.3.1-144-ge36a0fa5，只读）
> 状态：**draft，非契约** — 结论待设计方拍板，不承诺落地

---

## 0. 调研前提（设计方判断）

> 「极大可能不能全部一字不改地移植，而是核心思想要采纳，剔除用户态依赖」

本文按此前提工作：**不搬代码，搬思想**。产出物定名 **kemalloc** ——
它参考用户态 jemalloc、按内核场景做了大量剪枝（对外仍是
`kpoolmemmgr_t` 的 `kalloc / kfree / realloc` 接口）。每节回答三个问题：
jemalloc 怎么做的 → 内核现状是什么 → 采纳/改造/剔除。

> 本文即 kemalloc 的设计与实现草案；文件名随项目定名从
> `jemalloc_port_research_draft.md` 改为 `kemalloc_design_draft.md`。
> 文中「jemalloc」一律指只读的用户态参考实现，「kemalloc」指本仓实现。

---

## 1. kemalloc 前身现状（kpoolmemmgr_t 考古结论）

### 1.1 现有架构：HCB_v2.1 flat bitmap

- 代码：`src/memory/kpoolmemmgr.cpp`（facade）、
  `src/memory/kpoolmemmgr_HCBv2.cpp`（HCB 实现）、
  `src/include/memory/kpoolmemmgr.h`（接口头）。
- **粒度**：1 bitmap bit = 8 bytes（`BYTES_PER_BIT=8`），最小分配 16 B
  （8 B `data_meta` + 8 B 对齐余量）。
- **堆模型（链接堆已退役）**：
  - **无 BSS 静态首堆**：`first_linekd_heap` 已随 `f6de87a` 删除，`Init()`
    不再有 `linktime_init()`。启动期在 `multi_heap_enable()` 之前的任何
    `new`/`kalloc` 一律失败（`REASON_CODE_HEAP_NOT_ONLINE`；`operator new`
    直接 panic），不再有「首堆兜底」。
  - `multi_heap_enable()` 只建**控制面**：从 FPA 取 pbase→idx 反查表与
    HCB 数组（`BUDDY_ALLOC_EXACT` + `kernel_pinned`，经 `PHYACC_VA` 直映射），
    逐个 placement new `HCB_v2`；**不预上线任何堆**。
  - 堆数据块在首次命中时由 `alloc_heap(i)` **惰性 online**（向 FPA 取
    2 MiB 物理块 + 位图页）；之后 `kalloc` 走 Phase1 本 CPU 热点堆 →
    Phase2 全局扫描（原 Phase3 首堆兜底已随链接堆删除）。
  - 冷堆回收：`kthread_ymir` 起 `kpool_sweeper`（3 s 周期），把
    「纯空闲且 5 s 无新分配」的堆 `offline()` 归还 FPA（`4bd27a4`）。
- **元数据**：每分配 8 B `data_meta`（`data_size` / `alloc_flags` /
  `magic` / `align_pad_bits`），放在用户指针前。
- **扫描**：next-fit（`last_success_idx` 游标）+ 64-bit word 级
  `__builtin_ctzll` 扫描 + `ScanCache`（free_bit_count / largest_free_hint）。
- **校验**：padding 填 0xFF canary；double-free 靠 `data_size==0` 判；
  bitmap 与账本分叉靠 alloc 前的 run-free 断言兜底
  （`BUG_kpool_bitmap_shift64_silent_skip.md`）。
- **锁**：每 HCB 一把 `spintrylock_cpp_t`，先关中断再上锁
  （`LockDiscipline.md` 口径）；facade 层 `interrupt_guard`。
- **realloc**：原地扩/缩（相邻 bit 空闲则原地），否则 alloc-copy-free。
- **释放路径**：`find_hcb_by_address` 用 `ptr - main_window_vbase` 反推
  2 MiB 对齐的 pbase，再查 pbase→idx 平索引表定位 HCB（O(1)、零锁读）。

### 1.1.1 启动链：堆从哪一刻起可用（现状，2026-12-11 核实）

`kernel.elf` 从入口到 `multi_heap_enable()` 返回之间**没有任何堆**——这是
链接堆退役后的新常态，也是 kemalloc 落地必须服从的第一约束。

| 阶段 | 起点 | 可用后端 | 本阶段的"分配" |
|---|---|---|---|
| S0 入口 | `exec_env_prepare` | 无堆（只有 BSS 定容槽） | 信息包/资产 = 只读视图，零拷贝；panic 槽 / HPET / ksym 走 BSS + placement new |
| S1 账本 | `page_frame_state_mgr::adopt` 返回 | `early_alloc`（裸物理页） | —— |
| S2 物理页 | `FreePagesAllocator::Init` 返回 | FPA | FPA 自身元数据走 `early_alloc` / 定容区，不再 `new` |
| S3 堆上线 | `multi_heap_enable`（未来 `kemalloc::enable`）返回 | kemalloc（控制面 + 惰性 online） | 此后 `new/delete` 才合法 |
| S4 回收 | `kthread_ymir` | kemalloc + `kpool_sweeper` | 冷堆整堆归还 FPA |

硬规则（后续清理/迁移都按它判）：

1. **S3 之前禁止 `operator new` / `kalloc`**——没有后端，失败即
   `HEAP_NOT_ONLINE`；启动期新代码只能用 BSS 定容结构或 S1 的 `early_alloc`。
2. **FPA 自身元数据不得走堆**（`abcbff2` 已落实）——否则 S2 内 `new` 会撞
   「FPA 尚未构造完」的自举环。
3. **kemalloc 的 `enable()` 本身也不得走堆**：元数据由 FPA 直取（§4.12）。

### 1.2 已知痛点（演进文档 `Docs/MemoryManagement/kpoolmgr_evolution_v2.1.md`）

1. HCB_v3 buddy 树利用率低（内部碎片 20~50%）已回滚到 flat bitmap ——
   说明**本仓已经历过一次「结构复杂化失败」**，新方案必须正视碎片率。
2. flat bitmap 对**任意大小**分配走同一张位图 → 大小混布 →
   外部碎片由 next-fit 缓解但无 size 分档，这是 jemalloc 思想最直接的切入点。
3. 规划中的 Phase 2-5（`install_hcb_pde` 绕过全局页表锁）与 jemalloc 的
   extent/decay 思想同向；「压力回收闲置堆」已先行落了一版简化实现
   （`kpool_sweeper`：3 s 周期 / 5 s 冷判据 / 整堆 offline），尚无 extent
   级 split/merge 与按页回收。
4. 每堆固定 2 MiB、每 CPU 16 个 HCB 槽位（按需 online）——无「按需扩展单堆」。

### 1.3 不可变约束（kemalloc 必须服从）

| 约束 | 出处 |
|------|------|
| freestanding：无 libc/STL，禁 TLS/RTTI/异常/PIC/红区 | `CONSTITUTION.md` §3.1/§3.4 |
| 内核函数返回 `KURD_t`，不自造错误码 | §3.2 |
| 锁：先关中断再上锁，只用 RAII guard，锁改动同步 `LockDiscipline.md` | §3.3 |
| 清零 ≠ 构造：非平凡类型必须 placement new | §3.4.1 |
| FPU 纪律：内核热路径 GPR-only（kemalloc 代码不得引入 SIMD） | §3.4.2 |
| 每 commit 可编译、目标过 TCG（`##KSH_READY##`） | §7.4 |
| 仓库分工：本调研属 kernel 仓工程文档 | §7.8 |

### 1.4 对接点（kemalloc 要调用的内核接口）

- **物理页**：`FreePagesAllocator::alloc(size, buddy_alloc_params, page_state_t, KURD_t&)`
  / `free(base, size, exact)`（`src/include/memory/FreePagesAllocator.h:268-274`）。
  buddy 底座、支持 `align_log2` 与 exact 页分配。
- **虚拟空间**：`kspace_vm_table->alloc_available_space` + `insert`；
  映射 `KspacePageTable::enable_VMentry / disable_VMentry` + `broadcast_invalidate_tlb`。
- **per-CPU**：`fast_get_processor_id()`（GS slot）；
  未来 per-CPU cache 可挂 GS 或 per-CPU 数据区（`GS_Slots_index_definitions.h`）。
- **锁**：`spintrylock_cpp_t` + `spintrylock_{try,spin}_interrupt_about_guard`。
- **测试**：`src/tests/test_kpoolmemmgr/`（572 行 suite）、
  `src/tests/kpool_bitmap_test.cpp`，均 `-DTEST_MODE` 宿主编译，
  同一份 TU（`kpoolmemmgr_HCBv2.cpp`）——kemalloc 落地时此基建直接复用。

### 1.5 调用方盘点（改接口的波及面）

- facade：`out_surfaces.cpp` 的 `__wrapped_heap_alloc/free/realloc`
  → `operator new/delete`（panic-on-fail）。
- 直接调用（现状，2026-12-11）：`fpu_switch.cpp`（`align_require_log2=6`）、
  `rfs_platform_kernel.cpp`（运行期对齐）、`exec_env_prepare.cpp`
  （`FreePagesAllocator::Init` → `multi_heap_enable` 的唯一调用点）。
- `alloc_flags_t` 实际被用到的位：`align_require_log2`（3 处：
  `fpu_switch` / `rfs_platform_kernel` / `AddresSpace` 默认 flag）；
  `is_when_realloc_force_new_addr` 无外部使用者。
  `force_first_linekd_heap` 已随链接堆删除，不再存在。
  → **对齐需求必须保留**（FPU xsave 画布要 64 B 对齐）。
- `kalloc` 的所有调用点都包在 `interrupt_guard`（关中断）里
  → per-CPU 快路径在本 CPU 上不会被中断重入打断，
  「per-CPU 无锁栈」的正确性前提成立。

---

## 2. jemalloc 侧架构（调研报告摘要）

> 完整报告（含行号）见会话记录；此处只留实现决策需要的结论。
> 路径相对 `/home/PS/PS_git/jemalloc/`。

### 2.1 分层与调用链

| 层 | 职责 | 关键文件 |
|---|---|---|
| L0 入口 | `malloc/free`、参数归一化、TSD | `src/jemalloc.c` |
| L1 tcache | **per-thread 无锁 per-size-class 指针栈** | `src/tcache.c`、`cache_bin.h` |
| L2 arena+bin/slab | 小对象按 size class 分 bin，slab 内 bitmap 切 region；大对象走 `large.c` | `src/arena.c`、`src/bin.c` |
| L3 PA | 统一页分配入口（PAC 经典 / HPA 大页） | `src/pa.c`、`src/pac.c` |
| L4 extent 生命周期 | dirty→muzzy→retained 三态、split/merge/coalesce、decay | `src/extent.c`、`src/ecache.c`、`src/decay.c` |
| L5 元数据 | `edata_t` 对象池、地址→extent 映射（rtree/emap） | `src/base.c`、`src/emap.c`、`src/rtree.c` |
| L6 OS 抽象 | **ehooks**（alloc/dalloc/commit/purge/split/merge）、mmap/madvise | `src/ehooks.c`、`src/pages.c` |

**快路径**（≤4 KB、tcache 命中、全程无锁）：
`size2index 查表 → cache_bin_alloc_easy 弹栈` —— 不碰任何锁。

**慢路径**：tcache 空 → `arena_ptr_array_fill_small` **批量**从 bin 补货
（持 bin 锁循环取 slabcur → nonfull → 锁外分配新 slab 再回锁重试）。
free 对称：tcache 满 → 批量 flush 回 bin。

### 2.2 size class 设计（`src/sc.c`、`include/.../sc.h`）

- 分组算法：每组 4 类（`SC_LG_NGROUP=2`），覆盖 `(base, 2*base]`，
  `lg_delta = lg_base - 2`；tiny 区从 8 B 到 quantum。
- x86_64 常量：`LG_PAGE=12`（4 KB）、`LG_QUANTUM=4`（16 B 对齐）、
  `SC_LG_TINY_MIN=3`（8 B 起步）。
- **小对象分界**：`size < 4*PAGE = 16 KB` → slab（bin）；否则 large
  （`sc.c:60`）。查表快路径上限 `SC_LOOKUP_MAXCLASS = 4 KB`。
- `slab_size()`：**page 与 reg_size 的最小公倍数页数**，
  保证 slab 内无尾部浪费（每档最多迭代 7 次收敛）。
- size→index：≤4 KB 查 `uint8_t` 表，以上纯算术（`sz.h:165/206/220`）。
- **表的生成**：`sc_boot()` 运行期算一次填 3 张查表；
  同一套公式同时用宏（编译期）展开并 `assert` 两者相等（`sc.c:228-243`）。

### 2.3 extent / 页管理

- `edata_t`（128 B 对齐）：一段连续页的所有权+元数据载体，
  位域打包 state/szind/slab/nfree 等；**无每分配头**。
- 状态机：`active → dirty → muzzy → retained`（回收强度递增）。
- emap/rtree：**任意地址 → `{edata*, szind, slab}`**，free 路径靠它判
  small/large；读无锁（per-thread rtree 缓存 + atomic）。
- split/merge/coalesce：`extent_split_impl:1342` /
  `extent_merge_impl:1411` / `extent_try_coalesce_impl:923`
  （前后向各试一次、循环到失败，`emap_try_acquire_edata_neighbor`
  原子「先验邻居状态再拿锁」）。
- 空闲容器：`ecache`（每 arena × 每状态一个）内含 `eset`
  = **按页数分档的 pairing heap + `fb` bitmap 找非空档 + 全局 LRU**；
  dirty ecache `delay_coalesce=true`（延迟合并、缩短锁持有）。

### 2.4 tcache / per-CPU 缓存

- `cache_bin_t`（`cache_bin.h:75-130`）：**向下增长的指针栈**，
  只有 `stack_head` 是全指针，边界存 16 bit 低位（单栈 < 64 KB 保证正确）。
  无锁，alloc/dalloc 都是弹栈/压栈。
- `tcache_t`：`{ slow 数据; cache_bin_t bins[TCACHE_NBINS_MAX]; }`
  快慢分离，hot 只有 bins。默认上限 32 KB。
- 补货自适应：`nfill = ncached_max >> lg_div`（批量，非单个）。
- **GC 防碎片**：每 10 ms 把「远端地址」（不属本 arena 的对象）洗出去。
- arena 绑定：TSD 持有；`percpu_arena` 模式按 CPU 迁移
  （`sched_getcpu`）→ **内核等价物就是 per-CPU 结构**。

### 2.5 decay / 回收

- `decay_t`：200 段 smoothstep 加权（`smoothstep.h` 定点表），
  `npages_limit = Σ backlog[i] * h_steps[i] >> 24` ——
  越久远的脏页权重越小 → 上限随时间自动收缩。
- 驱动：alloc/free 路径上的**几何分布 ticker 摊薄**（不是每次查时钟）
  + background thread（内核可改 kthread 或 deferred work）。
- 三态 purge：dirty 直接复用 → `madvise(DONTFREE)`（muzzy）→ unmap（retained）。

### 2.6 用户态依赖清单（必须剔除/替换）

**整文件剔除**：`prof*.c`（~4.6k 行）、`ctl.c`（4562 行）、`stats.c`、
`zone.c`、`jemalloc_fork.c`、`conf.c`（getenv/malloc.conf）、
`background_thread.c`、`san*.c`、`buf_writer.c`、probe/dtrace 头。

**保留抽象、换实现**：

| jemalloc 侧 | 依赖 | 内核替代 |
|---|---|---|
| `pages.c` / `extent_mmap.c` | mmap/munmap/madvise | `FreePagesAllocator` + `KspacePageTable`（未来 `KspacMapMgr` PDE 直管） |
| `extent_dss.c` | sbrk | 删除 |
| `ehooks` | 上两者 | **保留抽象**（split/merge/commit/purge 关键接口） |
| `os/posix/mutex.h` | pthread | `spintrylock_cpp_t` + 先 cli 再锁 |
| `tsd_tls/generic.h` | TLS/pthread key | **per-CPU 结构**（最大改造点） |
| `os/posix/cpu.h` | sched_getcpu | `fast_getprocessor_id()`（GS） |
| `os/time.h`、`nstime.c` | clock_gettime | 内核单调时钟（decay 用） |
| `malloc_io.c` | fd write | `kout`/`printk`（其自带 `vsnprintf:345` 反而可留） |
| `jemalloc_init.c` | atexit/errno | 去掉，初始化并入 `kpoolmemmgr_t::Init` |

配置：`jemalloc_internal_defs.h.in`（configure 生成）→ 手写常量头。

### 2.7 纯算法可移植模块（算法参考清单，默认重写）

> 2026-12-11 口径：以下只是「算法参考清单」，按 §4.5 默认重写；
> 仅确认零改动（不需要任何修改）的项才复制并保留 license 头。

```
sc/sz（分档与映射）     bitmap.h（slab region 位图）   fb.h（flat bitmap 索引）
ph.h（pairing heap）    ql.h/qr.h/typed_list.h（链表） rb.h（红黑树）
div.c（magic 除法）     bit_util.h / prng.h / ticker.h / lockedint.h
edata_cache（per-CPU 快速对象池，:61-152）  decay.c + smoothstep.h
eset/ecache（空闲 extent 集）               atomic（留 gcc_atomic 后端）
```

**锁模型**：`malloc_mutex_t` = pthread + 自旋；witness rank
`ecache → edata_cache → rtree → base → bin(leaf)`；
tcache/cache_bin **无锁**（thread-local）。
→ 内核侧必须按 `LockDiscipline.md` 重新登记，且 jemalloc 锁没有
关中断语义，照搬即违规。

### 2.8 最小核心阅读清单（按学习顺序）

1. `sc.h`（前 170 行算法文档）+ `sc.c` — 分档
2. `sz.h` + `sz.c` — 三向映射与查表
3. `bin_info.h` + `bin.c` — slab region 分配（`bitmap_sfu` + `div_compute`）
4. `cache_bin.h` — 每 CPU 缓存载体
5. `tcache.c` — replenish/flush/GC 策略
6. `arena.c:715/745/876/1292` — 「锁外分配、锁内重试」模式
7. `edata.h`/`emap.h`/`rtree.c` — extent 元数据与地址映射
8. `extent.c:923/1342/1411` — split/merge/coalesce
9. `eset.h`/`ecache.h` — 空闲集
10. `decay.c` + `smoothstep.h` — 回收算法（可近乎原样搬）
11. `pac.c`/`pa.c` — 页分配主流程
12. `ehooks.h` — 唯一必须保留的 OS 边界
13. `jemalloc_init.c:155-240` — 初始化顺序模板 → `Init()`

---

## 3. 差距分析：采纳 / 改造 / 剔除

### 3.1 思想级对照

| # | jemalloc 思想 | 对应内核痛点 | 裁决 |
|---|---|---|---|
| 1 | **size class 分档**（sc/sz + slab LCM 页数） | flat bitmap 大小混布 → 外部碎片；HCB_v3 教训是「没有分档的结构化」也失败 | ✅ **核心采纳** |
| 2 | **per-CPU 无锁快路径**（cache_bin 栈 + 批量 fill/flush） | kalloc 现在 Phase1/2 逐堆抢锁扫描，热点堆失败还要全局扫 | ✅ **核心采纳**；TSD→per-CPU |
| 3 | **extent 生命周期**（edata + split/merge/coalesce + ecache/eset） | 每堆固定 2 MiB、每 CPU 16 个 HCB 槽位、无扩张收缩；仅有整堆级冷回收（`kpool_sweeper`）；evolution 文档 Phase 2/3 同向 | ✅ 采纳（**简化版**，见 3.3） |
| 4 | **decay 平滑回收**（smoothstep + 几何 ticker） | 闲置堆无回收（evolution Phase 3 规划中） | ⚠️ **改造**：内核无 madvise，三态退化为「复用 / 归还 FPA」两态；优先水位线，时间 decay 后置 |
| 5 | **emap/rtree 地址映射** | 现有 `find_hcb_by_address` 区间法 O(1) 已够用 | ⚠️ **简化**：slab 内按档位反推，见 3.3 |
| 6 | **ehooks OS 边界** | FPA/页表接口已存在 | ✅ 采纳形态（薄接口） |
| 7 | per-thread arena 绑定 | 已有每 CPU 16 个 HCB 槽位（按需 online） | ✅ **采纳 jemalloc 式**：全局 bins + per-CPU 缓存，废弃槽位上限 |
| 8 | 无每分配头设计（edata 里存 szind） | 现有 8 B `data_meta` 承担 double-free/canary/realloc | ✅ **采纳**：kemalloc **彻底删除 `data_meta`**，全面对齐 jemalloc（ptr 无前置头，尺寸由 slab/edata 元数据反查） |
| 9 | background thread 驱动回收 | 已有 `kpool_sweeper` 整堆冷回收雏形 | ✅ **采纳（简化版）**：沿用单个全局 sweeper kthread 作重回收唯一执行者，alloc 路径只发压力信号（见 §4.7） |
| 10 | prof/ctl/stats/conf/fork/san/zone | — | ❌ 全部剔除；stats 保留现有 `meminfo` 并扩 per-size-class 计数 |

### 3.2 用户态依赖剔除结论

按 §2.6 清单执行：**不引入任何 `src/` 里的 OS 层文件**；
`ehooks` 形态保留为内核自己的薄接口（`kpool_os_hooks`）；
`tsd` 整个不搬（per-CPU 直接静态数组）；
`configure` 体系不搬，写一个 `kpool_sc_config.h` 手写常量
（`LG_PAGE=12 / LG_QUANTUM=4 / SC_LG_NGROUP=2`）。

### 3.3 三个「简化而非照搬」的关键点

1. **emap/rtree → 两级定位**：
   - slab 小对象：地址落在某个 slab 区间内，slab 基址对齐 +
     region 大小已知 → `(addr - slab_base) / reg_size` 反推，
     **slab 元数据放 slab 头部一页内**（或侧表），
     不需要全局 rtree；
   - large 对象：保留现有 `find_hcb_by_address` 式区间/页索引即可。
   - rtree 的 per-thread 缓存在内核里没有 TLS，硬搬反而要造 per-CPU
     缓存层 —— 收益不成比例。
2. **ecache/eset → 先单态**：jemalloc 三态（dirty/muzzy/retained）
   服务于 madvise 分级；内核只有「复用」和「归还 FPA」，
   第一版一个 free-list + 按页数分档即可，pairing heap 可先用
   简单链表 + `fb` bitmap 找非空档，稳定后再上 ph。
3. **decay → 水位线优先**：内核回收的目标是「归还 FPA 页给 buddy」，
   触发条件是内存压力/闲置，不是时间。smoothstep 算法保留为
   后续可选（若出现「渐进缩堆」需求再引入）。**重回收的执行者不在
   alloc 热路径，而是线程上下文的 sweeper kthread（见 §4.7）。**

---

## 4. kemalloc 实现方案草案

### 4.1 目标架构（思想映射）

```
调用方 (operator new / kalloc)
   │
   ├─ 快路径：per-CPU cache_bin[size_class] 弹栈（无锁，关中断下安全）
   │
   └─ 慢路径：按 size class 进 bin
        ├─ 小对象 (< 分界值)：slab + region bitmap（1 bit = 1 region）
        │     slab 由「堆/arena」供给；bin 锁 = 现 HCB 锁粒度演进
        └─ 大对象：extent 路径（页对齐，FPA 直取/缓存复用）
              └─ kpool_os_hooks{alloc_pages, dalloc_pages}
                    └─ FreePagesAllocator（§4.8 下不碰页表）
```

与现状的连续性：`kalloc/kfree/realloc/clear` 签名与 `KURD_t` 错误模型
**不变**（§1.5 调用方零波及）；`alloc_flags_t.align_require_log2`
由 size class 天然覆盖（档位即对齐），保留 flag 语义。

### 4.2 分阶段路线（每阶段独立可编译、可过 TCG）

> 顺序原则：先换「找空闲块的机制」（收益最大、波及最小），
> 再上「快路径」，最后动「堆形态」（动锁与页表，风险最高）。

**Phase 1 — size class 表 + slab 分档（替换小对象路径）**
- 在 `src/memory/kemalloc/` 下新增 sc TU + 配置头（落位见 §4.13）：
  `sc_boot` 式一次性计算 + 3 张查表 + 宏/循环一致性 assert（照
  `sc.c:228` 模式）。
- HCB 内部按 size class 分 bin：每档一个 slab 池
  （LCM 页数算法照搬 `slab_size()`），slab 内 1 bit = 1 region 的
  bitmap（**复用现有 bitmap_set/clear/scan 词级扫描与
  `batch==64` 安全写法**）。
- **不保留 `data_meta`（8 B 每分配头彻底删除，全面对齐 jemalloc）**：
  size class 由 slab 头/侧表记录（地址落 slab + region 反推），ptr 不前置头。
  连带扩大 Phase 1 范围：尺寸反查、canary、double-free 判据、realloc 原地
  扩缩、统计全部改走 slab 元数据，**没有过渡期**。
- 验收：`test_kpoolmemmgr` 全绿 + 新增 sc 表一致性测试 +
  **碎片率对比测试**（同负载跑 flat bitmap vs 分档，数据说话——
  HCB_v3 的教训）+ TCG。

**Phase 2 — per-CPU cache_bin 快路径**
- 引入 `cache_bin_t`（纯结构，无 TLS 依赖）；per-CPU 存储由
  `per_cpu_init(cpu)` 在 FPA 就绪后以 `BUDDY_ALLOC_EXACT` 分配
  （2026-12-11 定案），不用静态 `[ncpu][NBINS]` 数组、不占 GS slot。
- 批量 fill/flush 语义照 `arena_ptr_array_fill_small`：
  持 bin 锁批量取、锁外分配新 slab、回锁重试。
- kalloc/kfree 走「快路径弹栈 → 慢路径 bin」，
  **删除 Phase1/Phase2 全局扫描循环**（热点堆扫描被 tcache 取代）。
- 锁变化：新增 per-CPU cache 无锁（关中断保证本 CPU 独占）；
  bin 锁与现有 HCB 锁的关系需登记 `LockDiscipline.md`（§5 问题）。
- 验收：现有 suite + cache_bin 单测 + 多核压测（TCG 单核先行，
  KVM 多核补）+ 分配延迟对比（`stat_alloc` 路径计数）。

**Phase 3 — extent 层（大对象 + 动态堆）**
- `edata` 简化版（页对齐段 + state + szind，可 64 B 头或侧表）+
  free-list 按页数分档 + `fb` bitmap；split/merge/coalesce 照
  `extent.c` 语义（先邻居状态验证再拿锁的模式照搬）。
- `kpool_os_hooks` 薄接口落地（只对接 FPA；§4.8 下数据与元数据都走
  主窗口直映射，不碰页表）。
- 2 MiB 固定堆 → 「slab/large 都可向 hooks 要页」的动态形态；
  **废弃每 CPU 16 槽位上限，改用 jemalloc 式「全局 bins + per-CPU 缓存」**
  （2026-12-11 定案），`alloc_heap` / `HCB_ARRAY` / pbase→idx 的索引形态随之
  替换；主干入口仍是 §4.12 的 `kemalloc::enable()`。
- 验收：TCG + 大小混合压测 + 空闲段合并率统计。
- **不并入 evolution 文档**（2026-12-11 定案）：kemalloc 只管自己的堆与
  回收；`kpoolmgr_evolution_v2.1.md` 的 PDE 直管/压力回收是其他子系统的
  话题（§4.8 已指出堆数据不碰页表）。

**Phase 4 — 回收（sweeper kthread + 水位线 + 闲置归还）**
- **重回收交给单个全局 sweeper kthread 执行**（执行模型见 §4.7）：
  `enable` 只登记参数，由 `kemalloc::start_background()` 在 `kthread_ymir`
  里 `creat_kthread` 派生、`kthread_sleep_hres` 周期睡眠 + 水位线唤醒；
  `sweep()` 三段式（持锁摘批 → 放锁 → 一次性 shootdown + `FreePagesAllocator::free`），
  批量摊销 TLB shootdown。
- **alloc/free 热路径不做重回收**：压力下只置标志 + 唤醒 sweeper；
  **仅线程上下文的分配**可在压力下同步调一次 `sweep()` 兜底；
  中断/#NM 上下文绝不调 `sweep()`（见 §4.7 硬约束）。
- 触发策略第一版从简：**水位线**（FPA free bytes 低于阈值）+ **简单老化**
  （idle 超过 T 归还）；smoothstep/时间 decay 仍**后置为可选项**。
- 验收：内存压力场景（大分配失败 → sweeper 回收 → 重试成功）TCG 脚本；
  以及「#NM 懒分配在高压力下不再杀任务」的回归。

**Phase 5 — 拆旧与清理**
- flat bitmap 扫描路径退役：先留 TEST_MODE 对照基线，待 kemalloc 在
  编译+测试+冷却后完全顶替其全部工作，再单独一笔删除（辞旧，见 §4.13）；
- 文档：`_draft.md` → 数据齐后升 `_spec.md`（三关：编译+测试+冷却）。

### 4.3 锁模型定案（**IRQ-safe + 自旋锁，2026-12-11 设计方拍板**）

**定案：堆内存分配必须 IRQ-safe。** 由此三条硬约束不可协商：

1. **堆分配必须可在关中断 / 中断上下文调用**（IRQ-safe）——
   `#NM` 懒分配、同核中断里的 `kfree` 都依赖这一条。
2. **因此只能用自旋锁，不得使用 mutex。** 会睡的锁在 `IF=0` 下睡
   = 整核失联；在中断上下文里也不存在可阻塞的实体。
3. **自旋锁临界区必须整体包在关中断临界区之内**（先 `cli` 再上锁）——
   否则同核中断会在持锁期间重入同一把锁，**自死锁**。
   这条是 `LockDiscipline.md`「先关中断，再上锁」的直接后果，
   任何 kemalloc 代码都不得违反。

> 起因：jemalloc 用 pthread mutex，本仓用 spinlock + 关中断。
> 是否放弃「IRQ 上下文堆分配」全面转 mutex？→ **否，定案不转。**

**结构上仍采纳 jemalloc 的「无锁快路径 + 短临界区慢路径」，锁种类换成
spinlock + cli。** 依据（均已在代码中核实）：

1. **jemalloc 热路径本无锁**：`malloc` 快路径 = `cache_bin` 弹栈
   （`cache_bin.h:431`），mutex 仅在 tcache 空时的慢路径补货。
   所以「jemalloc 用互斥锁」对热路径不成立。
2. **mutex 与「IF=0 临界区」物理互斥**：会睡的 mutex 在 `IF=0` 下睡
   = 整核失联。而本仓每次 alloc 都包 `interrupt_guard`
   （`out_surfaces.cpp:755` → save-IF→`cli`，`lock.cpp:176`），
   mutex 根本进不了这条路径。
3. **IRQ/异常上下文分配是承重契约**：
   - `lock.cpp:235` 注释明写「中断里同样会走 kfree → 同一把锁」；
   - `#NM` 懒分配：`device_not_available_cpp_enter` → `nm_restore` →
     `kalloc`（`fpu_switch.cpp:171`），异常上下文、IF=0、必须返回重试，
     不可睡。
   要废除 IRQ 分配，必须先改 #NM 为「建任务时预分配 xsave 区」——
   独立决策，与锁选型正交。
4. **自旋锁成本被 jemalloc 结构摊平**：per-CPU 缓存让热路径不碰锁；
   批量 fill/flush 把加锁频率降到每 N 次；「锁外分配新 slab、锁内重试」
   把临界区压到 bitmap/list 级。剩余成本仅是短临界区内的中断延迟
   （微秒、有界），同 Linux SLUB。
5. **重回收的上下文约束（2026-12-11 追加）**：`broadcast_invalidate_tlb`
   （`out_surfaces.cpp:317`）内部强制 `enable_interrupt_guard`（把 IF 开回 1）
   并阻塞等全核回报 —— 所以「拆映射 + TLB shootdown + 归还 FPA」这组
   动作**既不能在持 IRQ-safe 锁时做**（会自开中断、破坏临界区），
   **也不能在中断/#NM 上下文做**。这条硬约束直接推出：重回收必须由
   线程上下文的 sweeper kthread 执行（见 §4.7）。

**落地形态：**

```
分配入口
 ├─ 快路径：per-CPU cache 弹栈（无锁；IF=0 / 单所有者，IRQ/异常安全）
 └─ 慢路径补货：spinlock + cli（短临界区；先 cli 再上锁，现状语义不变）
```

→ 两条红线：**① 任何慢路径不得引入 mutex；② 任何自旋锁获取必须已在
关中断临界区内**。本次实现不改 `__wrapped_heap_alloc` 的
`interrupt_guard` 约定、不改 `kalloc/kfree` 签名，只引入无锁快路径与
批量补货。

**与现有锁档案的一致性**：`Docs/LockDiscipline.md` 已把 `hcb_lock`
登记为「**必须 irq-save**」，并写明理由是「`kalloc/kfree` 持它时同核中断会
重入（NVMe CQ ISR → `bq_pop_all` → `operator delete` → `kfree`）」
（该档案 §锁登记表 `hcb_lock` 行）。本节定案与该条一致，不是新增例外。

**落地义务**：Phase 1/2/3 引入新的 bin 锁 / extent 锁时，须在同一 commit 内
在 `Docs/LockDiscipline.md` 锁登记表追加条目，且每条都必须注明
「IRQ-safe、自旋锁、临界区在关中断之下」（宪法 §3.3 硬约束）。

### 4.4 锁序（新增部分的预登记草案）

```
现有：container_lock > qlock > task_lock > sched_lock
新增：bin 锁（每 size class，叶子级，互不嵌套）
      extent/ecache 锁（页级操作，可嵌套调 bin？→ 否：slab 供给走
        「锁外分配、锁内重试」，保证 bin 锁不嵌套 ecache 锁）
映射 jemalloc witness：ecache > edata_cache > bin(leaf)
```
具体登记条目在 Phase 2/3 落地时同 commit 写入
`Docs/LockDiscipline.md`（宪法 §3.3 硬约束）。

### 4.5 版权与代码来源（2026-12-11 定案：功能翻译流派）

**定案：默认重写，不做无脑复制。** jemalloc 是 C，本仓是 C++23 + freestanding
（无 STL/异常/RTTI）；绝大多数文件必然要改锁、错误模型、分配接口，复制反而
改不动。**只有确认「一行都不用改」的纯算法/数据结构才考虑复制并保留
BSD-2-Clause 头**——判据是「复制后不需要任何修改」，不是「改动小」。

实践口径：

1. 先读源理清算法与不变量，再按内核风格重写（命名、KURD、锁、构造纪律）；
2. 重写产物在文件头注明「算法参考 jemalloc v5.3.1 `src/xxx.c`，按本仓
   场景重写」；
3. 纯头文件（如 `div.c` 的 magic 除法表生成、`smoothstep.h` 定点表）若确认
   零改动，才复制并保留 license 头 + 标注来源；
4. 「翻译」不是逐行直译：C 的指针/宏习惯落成 C++ 类型与 RAII guard，但保留
   原算法的说明性注释，便于对照上游。

jemalloc 为 **BSD-2-Clause**：任何复制都要保留版权声明。

### 4.6 测试与验收总表

| 层 | 手段 |
|---|---|
| sc 表 | 宏 vs 运行期一致性 assert + 宿主单测（jemalloc 同款） |
| slab/bitmap | 扩展 `test_kpoolmemmgr` suite + `kpool_bitmap_test` 模式 |
| cache_bin | 新宿主单测（弹栈/压栈/批量 fill/flush/GC 洗出） |
| 碎片率 | 同负载 A/B：flat bitmap vs Phase1（**必须 ≥ 现状，目标优于**） |
| 回归 | `Tools/tcg-trace/tcg-trace.sh` → `RESULT=KSHELL` 且 `REASON=MATCH` |
| 多核 | KVM + `meminfo` 统计核对（Phase 2 后） |

### 4.7 回收执行模型：sweeper kthread（2026-12-11 讨论定案）

**结论**：重回收（拆映射 + TLB shootdown + 归还 FPA）交给 **单个全局
sweeper kthread** 执行；alloc/free 热路径只发压力信号，不自己做重回收。

> **粒度决策（设计方 2026-12-11）**：用**单个全局** sweeper，不用每 CPU 一个。
> 跨核锁争用（扫 per-CPU free-list）是已知代价，但**暂不优化，除非实测证实
> 为瓶颈**再改 per-CPU（affinity 绑定）形态；到那时 §5 #4 的唤醒策略问题才成立。
>
> **与 §4.8 的衔接**：数据域定案 A（复用主窗口）后，数据路径不再有
> 「拆映射 + shootdown」，sweep 收敛为 `detach → free FPA`；此处的
> shootdown 仅调试档隔离区间（§4.9 L4）启用时才保留。

**为什么必须在线程上下文**（三条，均已在代码核实）：

1. `broadcast_invalidate_tlb` 内部强制开中断并阻塞等全核回报 →
   不能持 IRQ-safe 锁调用、不能在中断/#NM 上下文调用（§4.3 第 5 条）。
2. #NM 懒分配失败即斩杀任务（`fpu_switch.cpp:176-182`，注释「#NM 侧走斩杀」），
   没有「等回收再重试」的出口 → 必须**主动/提前**回收，而不能等分配
   失败再抢救。
3. 批量回收把多段 extent 攒进一个 seg 包、一次 shootdown 摊销
   （`broadcast_invalidate_tlb` 本就支持分块），吞吐远好于每次分配
   附带一次 IPI。

**执行模型（`sweep()` 只写一份，两类调用者）：**

```
sweep(deadline):
  1. 持 extent free-list 锁，摘下 ≤N 个 idle extent（detach 批）
  2. 放锁（并断言处于线程上下文 / 可开中断）
  3. 组装 seg 包 → 一次性 broadcast_invalidate_tlb
                   → FreePagesAllocator::free 逐段归还
```

调用者：
- **全局 sweeper kthread**：周期 `kthread_sleep_hres` + 水位线唤醒（主路径）；
- **线程上下文的分配**：压力下可同步调一次 `sweep()` 兜底；
- **中断 / #NM 上下文：只置压力标志 + 唤醒 sweeper，绝不调 `sweep()`。**

**可观测计数（2026-12-11 设计方要求，三个都计上，用于判断何时拆 per-CPU）**：

| 计数 | 含义 | 用途 |
|---|---|---|
| `sweep_duration_us` | 单次 `sweep()` 起止差（累计 / 最大 / 最近） | 全局线程是否跟得上回收节奏 |
| `sweep_lock_wait_ratio` | sweep 内抢 extent/bin 锁等待时间 ÷ sweep 总时间 | 跨核锁争用是否已成瓶颈 |
| `alloc_fail_after_sweep` | sweeper 回收后仍分配失败（FPA 回收滞后）次数 | 回收是否来不及 |
| 附带 `sweep_reclaimed` | 每次归还的 extent/slab 数 | 回收有效性与阈值调参 |

均进 `meminfo`（或 `meminfo -v`），与 §4.10 的软配额/水位观测量并列。

**策略（第一版从简）**：水位线（FPA free bytes 低于阈值）+ 简单老化
（idle 超过 T 归还）；smoothstep/时间 decay 仍后置。

**新增硬约束（落地时写入 `Docs/LockDiscipline.md`）**：任何上下文都不得
在持 IRQ-safe 自旋锁期间调用 `broadcast_invalidate_tlb`（它自开 IF=1）；
`detach → 放锁 → shootdown + free` 的顺序不可颠倒。

**为什么这样反而更简单**：把「上下文二态 + ticker + 内联配额」这些
每 N 次分配都要判的复杂度，换成「一条线程 + 一次性时序约束」；
重回收逻辑只写一份、永远在线程上下文、可被测试同步触发。

---

### 4.8 数据域落位：复用主物理窗口（2026-12-11 定案）

**结论**：堆的**数据域与元数据都走主物理窗口**
`Kspace_phyaddr_access_window`（1GB 大页直映射），不再从
`kspace_vm_table` 圈独立 VA，也不再对每堆做
`enable_VMentry / disable_VMentry`。即前一章讨论里的 **A 方案**。

**依据（均已在代码核实）**：

- `Kspace_phyaddr_access_window` = `[0, dram_top)` → 1GB 对齐高 VA，
  1GB 大页（`init/phase_3b.cpp:281-300`，注释「整段能吃到 1GB 大页」），
  属性 `KSPACE_RW_ACCESS`（WB、global）；`PHYACC_VA(a)=main_window_vbase+a`
  纯加法零开销。
- 元数据 `HCB_ARRAY` 本就经 `PHYACC_VA` 访问（非 TEST_MODE）——数据域并入窗口后
  **元数据与数据同一套寻址**，不再有「数据在圈地、元数据在窗口」的分裂。
- **TLB**：数据与窗口共享 1GB 项，边际≈0；对比 B 的
  `ncpu×16 堆×2MB`（22 核 = 352 条 2MB TLB 项）。
- **消除 MMU 税**：数据路径零页表安装/拆除、零 `broadcast_invalidate_tlb`。

**对 §4.7 sweeper 的影响（重要）**：数据域在窗口里是**常驻映射**，
回收 = 直接 `FreePagesAllocator::free`；sweep 的「拆映射 + shootdown」这一腿
**对数据路径整段消失**（bitmap 等元数据帧同理）。sweep 收敛为
`detach idle extent → free FPA`。仅当调试档启用隔离区间（§4.9 L4）时才恢复 shootdown。

**连带结论**：`kpoolmgr_evolution_v2.1.md` 的 Phase 2
（`install_hcb_pde` 绕过全局页表锁）**对堆数据映射不再需要**——
A 方案下堆根本不碰页表。该 Phase 只对「将来需要独立 VA 的其他子系统」保留。

**落地要点 / 前提**：

- `vbase_ = PHYACC_VA(data_pbase)`；`main_window_vbase` 1GB 对齐 +
  `data_pbase` 2MB 对齐（`align_log2=21`）⇒ 满足 `online()` 的 2MB 对齐断言。
- `find_hcb_by_address` 改为「`phys = ptr − main_window_vbase` → 堆 phys 区间」，
  不再用 VA 区间算 idx。
- 缓存属性一致：窗口 WB 与现 `PG_RW` 的 WB 相同，单一 VA、无别名缓存问题。
- `first_linekd_heap` 已随链接堆退役（`f6de87a`），不存在「首堆随镜像
  固定、不参与窗口搬迁」这条；所有堆都来自 FPA + 主窗口直映射。
- `alloc_flags_t.force_first_linekd_heap` 已随链接堆删除，不再是约束。

**明确接受的代价**：无 MMU #PF 兜底；use-after-free 在直接映射下不再 fault，
而是静默读到已易主的数据。→ 由 §4.9 的软件/插桩层兜，**不以隔离性做选型依据**。

### 4.9 安全护栏分层：放弃 #PF 作为架构依据（2026-12-11 定案）

**前提结论**：A / B **都杜绝不了静默损坏**，所以：
① 不以「防不防静默损坏」做 A/B 选型（数据域已按 §4.8 选 A）；
② 不把 #PF range tripwire 当架构驱动（命中面太窄：只有越过整段映射尾页才炸，
堆内、越邻堆皆静默，且同帧在窗口仍有别名）。

安全性改由下列**分层**兜底，按成本/ROI 排：

| 层 | 手段 | 能抓什么 | 何时 |
|---|---|---|---|
| **L0 生产·软件绊线** | 修 `check_canary`、Debug tail_magic、slab 元数据放尾 | 每分配级小越界（granular，只在 free/下次 alloc 时） | **现在做** |
| **L1 编译期门禁** | `alloc_size/access/nonnull/warn_unused_result` 属性 + 逐类 `-Werror=` + `static_assert` | 静态对象越界、已知大小 memcpy、分配器不变量 | **现在做** |
| **L2 静态分析 CI** | GCC `-fanalyzer`（只扫 `src/memory/` 与分配调用方） | 泄露 / double-free / UAF 模式、部分已知边界 | 中期 |
| **L3 span 类型** | `kalloc` 返回带 size 的 `kpool_span<T>`，元素访问 debug 越界 panic | 把「大小」编码进类型，让静态/运行检查都够得着 | 中期 |
| **L4 KASAN-lite** | 影子内存 + 红区 + quarantine（编译插桩、运行校验） | **运行期偏移堆越界 / UAF**——唯一能覆盖主流形态 | 单独 WP |
| **L5 测试** | 宿主单测 + 随机/属性测试（复用 `-DTEST_MODE` 基建） | 分配器逻辑 bug（如 bitmap shift-64） | 持续 |

**L0 落地（现在）**：

- 删除每分配头后，canary / double-free 的判据全部来自 slab 元数据：
  region 尾部 canary 由 slab 头（或尾位图）记录，free 时核对；
  double-free 靠 region 的 alloc 位 + slab 状态判。
- `check_canary` 当前是**空转**（检测到 0xFF 被改只 `break`，`free()` 忽略返回值）
  —— 必须改成命中即 `FATAL`（Release 计数上报、Debug 可 panic）。
- Debug 加 `tail_magic = imul(ptr, GOLDEN) ^ reg_size`（reg_size 由 slab 元数据取）。
- Phase 1 把 **slab 元数据放每 slab 末尾**：region 越界过最后一个 region
  就踩元数据 → 下次 alloc/free 立即炸（不需要 MMU）。
- size class 分档后 padding 变大（最大到档差），canary 覆盖远好于现在的 ≤7 B。

**L1 落地（现在，沿用宪法 §3.4.1 的「真实缺陷前兆 → 固定为 -Werror」套路）**：

- `kalloc(size)` → `__attribute__((alloc_size(1), warn_unused_result))`；
  `kcalloc_array(n,sz)` → `alloc_size(1,2)`；`mem*` 包装 → `access(...)`；`nonnull`。
- 逐类开并清零后提 error：`-Warray-bounds`、`-Wstringop-overflow`、
  `-Wstringop-overread`、`-Walloc-size-larger-than`、`-Wrestrict`、
  `-Wshift-count-overflow`；先限 `src/memory/`，归零后再考虑全局。
- **现实约束**：这些警告依赖优化，Debug(`-O0`) 基本不出，主要活在 Release/CI 门禁。
- 分配器不变量 `static_assert`：sc 表宏/循环一致、slab LCM 页数整除、
  bitmap 覆盖 = total_bits、类表单调递增（对标 jemalloc `sc.c:228`）。

**边界（写死，防止过度承诺）**：编译期静态分析**堵不住**「`kalloc` 返回块 +
运行期偏移」的越界——堆块大小是运行期事实，不可判定。L1/L2 提高下限与可回归性，
真正的堆越界覆盖靠 L4；「杜绝静默损坏」在裸机 + 运行期大小的世界里做不到。

---

### 4.10 内存预算：仅软配额 + sweeper 压力（2026-12-11 定案）

**前提（FPA 边界，设计方口径）**：`FreePagesAllocator` 故意保持简洁——
**只管理组合的 BCB 数组，不带「保留区 / 优先级 / 策略」概念**。因此预算策略
**全部落在 kemalloc 内部**，FPA 只提供两个只读观测量：
`get_free_bytes()`、`get_total_budget_bytes()`。

**定案（裁剪后只保留两件）**：

1. **只做软配额**（不做硬上限、不在 FPA 做保留区/优先级分流）：
   - 全局软上限：kemalloc 总占用 ≤ `get_total_budget_bytes()` 的比例
     （初值 50~60%，可配）——仅作**泄漏护栏**，不是压力转硬失败。
   - per-CPU 软配额：`soft_cap / ncpu`，**可借用**（空闲核的额度可被忙核临时
     使用），全局仍受软上限约束。既防单核吃独食，又不重蹈「每 CPU 固定 16 堆」。
   - 超软上限：停止扩容 + 催 sweeper 回收；回收后仍不够才 OOM。
2. **sweeper 压力驱动**（接 §4.7 单全局 sweeper）：
   - `get_free_bytes()` 低于低水位 → 唤醒 sweeper，把 idle extent/slab 归还 FPA；
   - 归还后仍不足 → 拒绝增长 → OOM。
   - 低水位是一个 kemalloc 侧常数（`reserve + margin`），**不体现在 FPA 里**。

**明确否决（记理由）**：不在 FPA 内做保留区 / 优先级分流——FPA 故意只认 BCB
数组，加策略会破坏它的简洁。页表 / 用户页的保护改为「**kemalloc 到水位先回收、
再拒绝**」，把物理页让回给 FPA 的其它消费者（页表、用户页、DMA），而不是靠
FPA 预留。

**可观测判据**（接 §5 #4 的「何时调形态」）：§4.7 的三个计数
（`sweep_duration_us` / `sweep_lock_wait_ratio` / `alloc_fail_after_sweep`）
加上 `get_free_bytes()` 长期低于水位的时长、kemalloc 拒绝增长的次数——用它们
判断软配额/水位是否需要调整，以及 sweeper 是否该拆 per-CPU。

---

### 4.11 命名与尺寸边界（2026-12-11 定案）

**命名**：本项目（参考用户态 jemalloc、按内核场景剪枝的分配器）定名
**kemalloc**；本仓的实现代码即 **kemalloc 实现**（用户态 jemalloc 只作只读参考，
不是逐行移植），对外接口仍是 `kpoolmemmgr_t` 的
`kalloc / kfree / realloc`（`kpoolmemmgr_t` 是它的前身/对接口）。

**尺寸三分法**：

| 概念 | 取值 | 行为 |
|---|---|---|
| `KEMALLOC_SMALL_MAX` | **4 KiB** | ≤ 此值 → size-class slab + 位图 + 缓存 |
| 大对象路径 | `>4K 且 ≤KEMALLOC_MAX` | kemalloc 的 extent 路径，**内部调 FPA**，free 仍回 kemalloc（调用方无感） |
| `KEMALLOC_MAX` | **4 MiB**（可配） | 超过 → `kalloc` 返回 `SIZE_TOO_LARGE`；调用方显式用 FPA API |

**大对象路径保留（2026-12-11 设计方决定）**：曾有一版提案要「剪枝大对象、
>8K 一律直通 FPA」，并据此产出 `kemalloc_large_new_audit_draft.md`（大 new 清单）。
设计方对比后决定**保留**上表的大对象路径——`>4K` 仍由 kemalloc extent 内部
调 FPA、free 回 kemalloc，调用方不必逐点改显式 FPA API。该清单的前提不成立，
已随本次撤销；其「自举阶梯（L0/L1 无 FPA）」结论已由代码落地消解
（FPA Init 去 new、link-time heap 退役、FPA+kpool 在 adopt 后即上线）。

**为什么 `KEMALLOC_SMALL_MAX = 4 KiB`**：

1. 4 KiB = 页大小，slab 恒为整页，`slab_size()` 的 LCM 退化为「region 整除页」，
   边界最干净、最好解释。
2. >4K 时 slab 收益很薄（8K 类 = 2 页 / 1 region ≈ 带记账的页粒度 extent），
   交给页粒度 extent 更直接、更省。
3. 8K 的典型用户是 DMA ring / 大缓冲，要物理连续 + 对齐，天然属 FPA。
4. FPU xsave 画布 ≤2432 B、常见结构体 <1K，全在 4K 内，slab 照常覆盖。

（若实测 4–8K 的 alloc/free churn 很热，可把 `SMALL_MAX` 抬到 8K——
这是配置项，不是架构锁。）

**边界可调性（2026-12-11 定案）**：`KEMALLOC_SMALL_MAX` / `KEMALLOC_MAX`
存为 **BSS 变量**，由 `enable()` 读取一次并据此生成 sc 表与查表结构；
`boot_cfg` 可在 `enable()` 之前覆盖默认值。**`enable()` 之后不重算**——
表是生成物，改边界要重建且要求无存活分配，不做这条路径。运行期真正可写的
是**策略参数**（软配额、水位线、冷判阈值），它们不改变结构。

**为什么 `KEMALLOC_MAX = 4 MiB`**：

- 巨型 / 物理连续 / 特殊对齐分配（framebuffer、DMA）适合显式 FPA 控制，
  kemalloc 记账不划算；4 MiB 覆盖常规单次大分配，再大请显式走 FPA API。
- 另注：kemalloc 删除每分配头后，尺寸由 slab/edata 元数据提供；
  4 MiB 仍是更实用的人为护栏（现有 `total_size_` 等 `uint32_t` 字段的
  4 GiB 限制不再是参考点）。

**指针归属纪律（A 方案下尤其重要）**：

- 常规分配只用 `kalloc / kfree`，调用方不感知内部分档；
- DMA / 巨型 / 特殊对齐用**显式命名**的 FPA API（如 `fpa_alloc_contig /
  fpa_free`），**严禁**与 `kalloc / kfree` 交叉配对，Debug 档加 tag 校验；
- A 方案下所有 VA 都在同一 1GB 窗口，**无法靠地址区间判归属** → 靠 API 分离
  + tag，而不是靠区间。

**另议（未写入本节）**：kemalloc 元数据的自举落位——链接堆已删除，
不能再「`first_linekd_heap` 打底」；方向是「FPA 直取、`PHYACC_VA` 直映射、
描述符池、slab 尾位图」，由 `kemalloc::enable` 统一建（见 §4.12），
细节尚待设计方拍板。

---

### 4.12 初始化入口：`kemalloc::enable` 主干初始化（2026-12-11 设计方修正）

**决定**：把 `exec_env_prepare` 里的 `kpoolmemmgr_t::multi_heap_enable()`
调用替换为 **`kemalloc::enable()`**——它只完成 kemalloc 的**主干（trunk）
初始化**：size-class 表、全局元数据（HCB 控制面 / pbase→idx / extent 池）、
软配额与回收参数、online 门。启动代码只认「FPA 就绪 → `kemalloc::enable()`
→ 可分配」，不再感知内部条目。

**表述修正（设计方）**：此前写成「一步到位完全初始化」不准确。kemalloc 的
初始化天然分三段，时机与上下文都不同，`enable()` 只负责第一段：

| 段 | 入口 | 调用点 | 内容 |
|---|---|---|---|
| **主干** | `enable()` | `exec_env_prepare`（FPA::Init 之后） | sc 表、全局元数据、反查表、配额/回收参数、online 门 |
| **per-CPU** | `per_cpu_init(cpu)`（命名待定） | BSP：`enable()` 之后；AP：`APs_bringup` | cache_bin 结构由 FPA exact 分配并挂到该 CPU；未挂载前走慢路径 |
| **sweeper** | `start_background()` | `kthread_ymir`（调度器起来后） | `creat_kthread` + 周期/水位线策略 |

**边界说明**：

- `enable()` 之后即可分配——慢路径可用；per-CPU cache 只是加速层，
  后挂不影响正确性（这也让 BSP 的 per-CPU 初始化可以从 `enable()` 里摘出）。
- **当前 HCB 路径里「槽位是否预 online」属 kpool 现状实现细节，不进
  `enable()` 契约**；kemalloc 自己的「初始堆」问题另议（见 §4.11 另议）。
- sweeper 不能进 `enable()`：此时调度器未起，`creat_kthread` 不可用。

**接口草案**：

```cpp
namespace kemalloc {
    KURD_t enable();                   // 主干：exec_env_prepare
    KURD_t per_cpu_init(uint32_t cpu); // per-CPU cache：BSP / AP bring-up
    KURD_t start_background();         // sweeper：kthread_ymir
    bool   is_enabled();
}
```

迁移期 `kpoolmemmgr_t::multi_heap_enable()` 保留为 `kemalloc::enable()` 的
薄别名；`kalloc / kfree / realloc` 签名与 `KURD_t` 错误模型不变。

**为什么独立入口而不是继续用 `multi_heap_enable`**：

1. 名字已名实不符：`multi_heap_enable` 早就不只「多堆上线」；
2. 调用点唯一（`exec_env_prepare.cpp`），收成一个原子门最省心：
   一个 `KURD_t` 返回、一处 `boot_halt`、一个 `online` 门；
3. bisect 友好：初始化条目增加时，调用点不变。

**不变量（与 S0–S4 启动链对齐，见 §1.1.1）**：

- `enable()` 之前 `kalloc` → `HEAP_NOT_ONLINE`（`operator new` panic）；
- `enable()` 内部**禁止**任何 `operator new` / `kalloc`（自举环）；
- 重复调用返回 `ALREADY_ENABLED`；失败 fail-closed，`boot_halt` 于调用点。

---

### 4.13 落位与库形态（2026-12-11 定案）

**目录**：kemalloc 的全部实现放在 `src/memory/kemalloc/` 新目录，按职责拆
TU（sc / slab / tcache / extent / hooks …）；头文件放
`src/include/memory/kemalloc/`（遵循 `src/include/` 为包含根的纪律）。

**构建**：新增 CMake 静态库（或 OBJECT 库）`kemalloc`，内核镜像与宿主
测试**链接同一份 TU**；两者差异只在一个很薄的**移植层接口**（对标
jemalloc `ehooks`）：

| 接口 | 内核实现 | 宿主测试实现 |
|---|---|---|
| `alloc_pages(size, align_log2)` / `free_pages(base, size)` | `FreePagesAllocator`（`BUDDY_ALLOC_EXACT`） | `mmap` / `free` |
| `lock_t` acquire/release | `spintrylock_*` + 先关中断 | 互斥锁 / no-op |
| 单调时钟（decay/老化用） | `ktime::get_microsecond_stamp` | `clock_gettime` |
| 失败返回 | `KURD_t` | 断言 / errno 风格 |

**库内纪律**：库本体不 `#include` 内核私有头，只依赖移植层与 `abi/`
公共定义；这样同一份 TU 能在 `kernel.elf` 与宿主测试（`src/tests/`
的 `-DTEST_MODE` 基建）里编译运行。

**新旧交替（辞旧条件）**：老 `kpoolmemmgr_HCBv2.cpp`（flat bitmap）保留为
对照/回退，直到 kemalloc 在编译+测试+冷却后**完全顶替**老路径的全部工作，
再单独一笔 commit 删除（Phase 5）。

---

## 5. 待设计方拍板的问题

1. **`data_meta` 8 B 头**【已定案·2026-12-11】彻底删除，全面对齐
   jemalloc：ptr 无前置头，size class 由 slab/edata 元数据反查，Phase 1
   范围相应扩大（见 §4.2 Phase 1、§4.9 L0）。
2. **小/大对象分界值**【已定案·2026-12-11】BSS 可调、`enable()` 期生效：
   `boot_cfg` 可在 enable 前覆盖默认 4 KiB；enable 后不重算表。运行期可写
   的是策略参数（软配额/水位/冷判阈值）（见 §4.11）。
3. **arena/堆形态**【已定案·2026-12-11】采用 jemalloc 式「全局 bins +
   per-CPU 缓存」，废弃每 CPU 16 槽位上限；`find_hcb_by_address` 与
   pbase→idx 形态随之替换（见 §4.2 Phase 3）。
4. **sweeper 粒度已定，锁争用待证伪**：sweeper 采用**单个全局线程**
   （定案，见 §4.7），跨核锁争用暂不处理。判据计数已定并全部计上
   （`sweep_duration_us` / `sweep_lock_wait_ratio` / `alloc_fail_after_sweep`，
   见 §4.7）；瓶颈显现再拆 per-CPU。
5. **代码来源**【已定案·2026-12-11】功能翻译流派：默认重写，不无脑复制；
   仅确认「一行都不用改」的纯算法/数据头才复制并保留 BSD-2-Clause 头
   （C 源 → C++ 场景必然要改锁/错误模型/接口，见 §4.5）。
6. **与 evolution 文档的关系**【已定案·2026-12-11】只管 kemalloc 自己的
   事：不合并 evolution 的 PDE 直管/压力回收；堆数据在 §4.8 下不碰页表。
7. **per-CPU cache 存储位置**【已定案·2026-12-11】由 `per_cpu_init(cpu)`
   用 `BUDDY_ALLOC_EXACT` 向 FPA 分配（此时 FPA 已就绪）；不用静态
   `[ncpu][NBINS]` 数组，也不占 GS slot（见 §4.2 Phase 2、§4.12）。
8. **落位与命名**【已定案·2026-12-11】`src/memory/kemalloc/` 新目录 +
   CMake 静态库 + 薄移植层，内核与宿主测试共用同一份 TU；旧 bitmap 路径
   保留到 kemalloc 完全顶替其全部工作后再辞旧（见 §4.13）。

（原第 9 问「锁模型」已定案，见 §4.3：堆分配 IRQ-safe、一律自旋锁、
临界区在关中断之下。不再列入待拍板。）

（数据域落位 A/B 之争已定案，见 §4.8：复用主物理窗口、放弃 #PF 依据；
安全护栏分层见 §4.9。不再列入待拍板。第 6 问「PDE 直管」对堆数据映射
已失去对象（§4.8 下堆不碰页表），仅剩「其他子系统是否复用」的讨论。）

（内存预算已定案，见 §4.10：只做软配额 + sweeper 压力；FPA 保持只认
BCB 数组的简洁，不在其内做保留区/优先级。不再列入待拍板。）

（kemalloc 的「初始堆」另议：第一个可承载 slab/extent 的堆如何取得、何时
预置，与 §4.12 的 `enable()` 主干初始化分开讨论；当前 kpool 路径里 HCB
槽位是否预 online 不构成 kemalloc 的契约。）

---

*本文为 draft：结论未经编译+测试+冷却不升 spec；
决策依据在 commit message，不在本文。*
