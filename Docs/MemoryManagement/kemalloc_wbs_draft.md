# kemalloc 实施 WBS（draft）

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 依据：`Docs/MemoryManagement/kemalloc_design_draft.md`（2026-12-11）
> 范围裁剪：设计文档 §4.9「安全护栏分层」**不做**；sweeper **做**，且逻辑落在
> 同一份 TU 内。
> 性质：**执行计划，非契约**——随实施修正；决策依据在 commit message。

---

## 0. 范围

**做**

- kemalloc 主干：sc 表、slab 分档、全局 bins、extent/大对象、软配额与水位。
- per-CPU 快路径（宿主测试用 per-thread 等价物）。
- sweeper：逻辑与状态机在 TU 内，线程宿主经移植层。
- **同一份 TU 双态**：`kernel.elf` 与宿主集成测试链接同一个库。
- 两个里程碑测试：用户态整单元集成测试、内核态 KVM 系统测试。
- 内核替换 kemalloc、跑通后辞旧。

**不做**

- 设计文档 §4.9 全部（canary / tail_magic / `-Werror` 门禁 / KASAN-lite /
  span 类型）——生产不为越界检测增加复杂度，检测责任下放测试期。
- evolution 文档的 PDE 直管 / 压力回收。
- FPA 改造（FPA 只作为页后端）。
- 用户态 allocator 产品化（宿主测试只做验证，不发货）。

---

## 1. 关键设计（WBS 的前置约束）

### 1.1 同 TU 双态：移植层（`kemalloc::os`）

TU 本体只依赖一个很薄的移植层，禁止直接 include 内核私有头、禁止内联汇编 /
特权指令（CI 用 grep 兜）。

| 原语 | 内核实现 | 宿主实现 |
|---|---|---|
| `alloc_pages(size, align_log2)` / `free_pages(base, size)` | FPA `BUDDY_ALLOC_EXACT` | `mmap` / `munmap`（对齐由 `align` 保证） |
| `lock_t`（acquire/release/try） | `spintrylock_*` | `pthread_mutex_t` |
| `irq_save()` / `irq_restore(tok)` | `cli` / `sti`（保存 IF） | no-op（约定测试不发送信号） |
| `cpu_id()` | `fast_get_processor_id()`（GS） | 线程创建时分配的固定 slot（0..N-1，N = 测试线程数参数） |
| `now_us()` | `ktime::get_microsecond_stamp` | `clock_gettime(CLOCK_MONOTONIC)` |
| `thread_start(fn, arg, name)` / `sleep_us()` | `creat_kthread` / `kthread_sleep_hres` | `pthread_create` / `nanosleep` |
| `fatal(msg)` | `panic_v2` | `abort()` + 打印 |
| `log(msg)` | `pr_info` | `fprintf(stderr)` |

构建：CMake 静态库 `kemalloc`；`tests/host/` 用宿主 flags 链接它，内核镜像用
内核 flags 链接它。同一份 `.cpp` 不得有 `#ifdef KERNEL` 分支（**除**移植层）。

### 1.2 用户态没有真 `cli` —— 处理方案（PM 决策）

内核 `cli` 承担两件事：

1. 防**同核中断重入**同一把锁（自死锁）；
2. 让 per-CPU 无锁 cache 的「本核独占」假设成立。

宿主环境没有中断。三类潜在威胁里，**异步信号重入按约定不模拟**（设计方
保证测试期不发送 kill/信号），只处理**线程抢占**与**其他线程并发**：

| 威胁 | 宿主对策 | 说明 |
|---|---|---|
| 异步信号重入（等价中断） | **不模拟**：宿主 `irq_save` 为 no-op；测试环境约定不发送 kill/信号 | 该类重入死锁只能由内核侧 / KVM 覆盖 |
| 线程抢占 | 锁用 `pthread_mutex`；per-thread cache 用**线程终生固定**的 slot | 被抢占不会让别的线程碰到本线程 cache |
| 跨线程并发 | 慢路径 mutex 串行；快路径每线程独立 | 「真并行」只在快路径成立，慢路径串行是预期 |

**关键点：per-CPU 的宿主等价物是 per-thread 固定 id，不是 `sched_getcpu()`。**
若用当前核号，线程迁移会让两个线程共用同一 slot，破坏无锁假设。
槽位数 = 测试线程数，由测试 TU 的参数指定（每个线程假扮一个 cpu_id）。

**对用户态集成测试的影响（必须写进测试设计）**：

- 「真并行」判据分两类：
  - **扩展性**：每线程独立 size class / cache 命中时，吞吐随线程数近线性；
  - **正确性**：所有线程猛打同一 size class（高争用），允许串行，但**不得**
    出现数据结构损坏、丢失对象、双重释放、free-list 环。
- 宿主 mutex 与内核自旋语义不同：**宿主全绿 ≠ 内核全绿**，内核侧必须另跑
  KVM 压测（M3）。
- 调试门禁：
  - TSan 抓数据竞争（自定义原子需 `__tsan_*` 注解或宏）；ASan/UBSan 抓
    UAF/越界；分配页走 `mmap`，ASan 不接管，靠自建 poison/pattern。
  - 临界区内禁止 sleep/再分配：thread-local `in_critical` 计数 + 断言。
  - 锁序检查器：记录持锁 rank，逆序获取即 abort。

### 1.3 sweeper 在 TU 内

- TU 内：`sweep_state`、`sweep_step(deadline)`、`start_background()` 的循环体、
  四个计数（`sweep_duration_us` / `sweep_lock_wait_ratio` /
  `alloc_fail_after_sweep` / `sweep_reclaimed`）。
- 线程创建与睡眠经移植层（`os::thread_start` / `os::sleep_us`）：内核接
  `creat_kthread` + `kthread_sleep_hres`，宿主接 `pthread_create` + `nanosleep`。
- 宿主测试用**真实条件变量**（`pthread_cond`）做信号等待 + 可配短阈值；
  边界条件（等号、刚过期、提前醒来）由 `sweep_step(now_us)` 纯函数入口直接
  喂时间戳覆盖，**不引入假时钟抽象**。
  - 2026-12-12 定案 A：sweeper 阻塞等 `notify_pressure()`，无周期睡眠、
    无超时；内核用 `block_if_equal_slot`，宿主用 `pthread_cond_wait`。
  - 理由：阈值是运行期可写的策略参数；事件驱动避免空闲唤醒，且
    `block_if_equal_slot` 无丢唤醒窗口（`kthread_sleep_hres` 不能被
    `wakeup_thread` 提前唤醒，不能直接拼「signal+timeout」）。

---

## 2. WBS

> 每个 WP 一个可编译、可 review 的提交；跨阶段不混提交。

### Phase 0 — 基建与双态骨架

| WP | 内容 | 交付 | 验收 |
|---|---|---|---|
| 0.1 | `src/memory/kemalloc/` 目录、CMake 静态库、头文件位 | 空 TU 双态编译通过 | kernel flags + host flags 均过 |
| 0.2 | 定义移植层接口（§1.1 全表） | `kemalloc/port.h` | 接口评审通过 |
| 0.3 | 内核移植层实现 | FPA/spinlock+cli/GS/ktime/kthread 映射 | 空壳库能在 kernel.elf 链接 |
| 0.4 | 宿主移植层实现 | mmap / pthread / thread_local / clock；`irq_save` 为 no-op | 宿主 smoke 跑通 |
| 0.5 | 双编译 CI + 纪律检查 | CI 同一 TU 两套 flags；grep 禁特权指令/内核私有头 | CI 绿 |
| 0.6 | 测试基建 | 不变量检查器、poison/pattern、可喂时间戳的 `sweep_step(now_us)` 入口 | 单测可用 |

### Phase 1 — 主干与 sc/slab

| WP | 内容 | 验收 |
|---|---|---|
| 1.1 | sc 表生成（`sc_boot` 式 + 宏/循环一致性 assert） | 表一致性单测 |
| 1.2 | 边界参数 BSS + `boot_cfg` override（enable 前生效） | 边界用例 |
| 1.3 | slab 布局（LCM 页、尾元数据、region bitmap） | 布局断言 |
| 1.4 | 无头分配：`addr→slab→region` 反查、alloc/free/realloc | 单线程正确性 |
| 1.5 | 单线程宿主单测（含对齐、跨档 realloc、零/超限） | 全绿 |
| 1.6 | 不变量检查接入 + 随机扰动 | 0 违规 |

### Phase 2 — per-CPU 快路径

| WP | 内容 | 验收 |
|---|---|---|
| 2.1 | `cache_bin_t` 结构 | 单测 |
| 2.2 | per-thread slot（内核 FPA exact / 宿主 mmap）+ `per_cpu_init`；槽位数取线程数参数 | 槽位隔离 |
| 2.3 | 批量 fill/flush + 锁外补货、锁内重试 | 争用测试 |
| 2.4 | 快慢路径合流，删除全局扫描 | 路径计数符合预期 |
| 2.5 | 锁序登记 `Docs/LockDiscipline.md` | 档案同步 |

### Phase 3 — extent / 大对象

| WP | 内容 | 验收 |
|---|---|---|
| 3.1 | extent 元数据 + 页对齐段 | 单测 |
| 3.2 | 按页数分档 free-list + `fb` bitmap | 分配/回收正确 |
| 3.3 | split/merge/coalesce | 合并率统计 |
| 3.4 | 页后端接 `os::alloc_pages` | 内核/宿主同源 |
| 3.5 | 大小混合压测 | 无损坏、碎片可接受 |

### Phase 4 — sweeper（TU 内）

| WP | 内容 | 验收 |
|---|---|---|
| 4.1 | `sweep_step` 状态机（摘批→放锁→free） | 确定性单测 |
| 4.2 | 冷判/水位策略 + 配置（含 ms 级测试档阈值） | 阈值用例 |
| 4.3 | 四个计数 + 导出接口（`meminfo` 可读） | 计数非零且守恒 |
| 4.4 | `start_background()` + 移植层线程 + `notify_pressure()`/`wait_signal()` | 内核/宿主均可起停；信号可唤醒 |
| 4.5 | 接入点：内核 `kthread_ymir`；宿主 cond 等待线程显式起停 | 两侧各跑通 |

### Phase 5 — 用户态整单元集成测试（**里程碑 M1**）

| WP | 内容 | 验收 |
|---|---|---|
| 5.1 | 压测 harness：8/16/32 线程，alloc/free/realloc 混合、随机种子 | 可重复 |
| 5.2 | 内容完整性：per-thread pattern，free 前核对；跨线程 free | 0 损坏 |
| 5.3 | 不变量巡检：每 N 次操作校验 bitmap / free-list / slab 账 | 0 违规 |
| 5.4 | 争用测试：快路径扩展性 + 同档高争用正确性 | 扩展性达标；高争用 0 损坏 |
| 5.5 | ASan/TSan/UBSan + TSan 注解 | 全干净 |
| 5.6 | 报告与门禁脚本 | CI 可复跑 |

**M1 判据**：8 线程、每线程 ≥1e6 次混合操作，ASan/TSan/UBSan 全干净；
不变量巡检 0 违规；内容核对 0 损坏；快路径吞吐随线程数单调上升。

### Phase 6 — 内核替换（**里程碑 M2**）

| WP | 内容 | 验收 |
|---|---|---|
| 6.1 | 静态库接入 `kernel.elf` | 构建零错误 |
| 6.2 | `kemalloc::enable()` 替换 `multi_heap_enable` 调用点（薄别名过渡） | 启动到 `##KSH_READY##` |
| 6.3 | `per_cpu_init` 接入 BSP / `APs_bringup` | 多核可用 |
| 6.4 | sweeper 接入 `kthread_ymir`，替换旧 `kpool_sweeper` | 线程存在、计数可读 |
| 6.5 | 旧 `kalloc/kfree/realloc` 签名转接 kemalloc | 调用方零改动 |
| 6.6 | TCG 冒烟 + `dev_tools/kshell-ci/run-script.sh` | `RESULT=KSHELL` 且 `REASON=MATCH`；CI 绿 |
| 6.7 | 锁档案、设计文档、WBS 同步 | 文档随代码 |
| 6.8 | **extent 空闲老化回收（强制）**：extent free-list 带 idle 时间戳，sweeper 摘 idle span → 解映射/归还 FPA；用真实内核 `get_free_bytes` 触发 | M3 前内存压力下页不滞留 |
| 6.9 | **sweeper 唤醒接线（A 案）**：内核 `block_if_equal_slot` + `notify_pressure()`（OOM/慢路径触发）；宿主 `pthread_cond`；KURD/错误路径与停止/回收句柄 | 内核侧无周期轮询；停止可 join |

**M2 判据**：TCG 到 `##KSH_READY##`；kshell-ci `status=OK failed=0`；
`meminfo` 计数可读；旧 `run_kpool_suite` 语义等价用例全绿。

### Phase 7 — 内核系统测试（**里程碑 M3**）

| WP | 内容 | 验收 |
|---|---|---|
| 7.1 | KVM 8 线程运行环境 | 稳定启动 |
| 7.2 | `uexec` 多线程 AVX2 FPU 烤机：每线程独立 `mmap` 一块内存，FPU 矩阵乘法 30 s | 进程跑满 30 s 不崩 |
| 7.3 | 观测：panic、sweeper 四计数、`alloc_fail_after_sweep`、泄漏 | 无 panic、无泄漏、计数合理 |
| 7.4 | mmap/munmap 高频 churn 压测 **`mem_access_proxy_t` 页表 RBTree**；判据取前后 `meminfo` 对比（不做 kshell 巡检命令；时序复杂场景用 KVM 上的 SPDB 调试手段） | meminfo 前后无泄漏/异常增长 |
| 7.5 | 内存压力 + `#NM` 懒分配回归 | 不杀任务、不 OOM 崩溃 |

**M3 判据**：KVM 8 线程 30 s 烤机零 panic；sweeper 四计数可读；
前后 `meminfo` 对比无泄漏/异常增长（RBTree 一致性由 churn 压测 + meminfo
体现，不做专门巡检命令）；内存压力下 `#NM` 懒分配不被杀。

### Phase 8 — 辞旧（**里程碑 M4**）

| WP | 内容 | 验收 |
|---|---|---|
| 8.1 | 冻结期（冷却，观察 TCG/KVM 回归） | 回归门禁已过；冷却观察继续 |
| 8.2 | 删除旧 flat bitmap 路径与 `kpool_sweeper` | ✅ `67db800` / `f26372d`，构建/测试全绿 |
| 8.3 | 文档 `_draft.md` → `_spec.md`（编译+测试+冷却） | ⬜ 待冷却，不提前升 spec |

---

## 3. 里程碑总表

| 里程碑 | 内容 | 门禁 |
|---|---|---|
| **M0** | 双态骨架 + 移植层 | 同一 TU 两套 flags 编译、宿主 smoke 过 |
| **M1** | 用户态整单元集成测试 | 多线程真并行、0 损坏、ASan/TSan 干净 |
| **M2** | 内核替换 | TCG `##KSH_READY##` + kshell-ci 绿 |
| **M3** | KVM 系统测试 | 8 线程 FPU 烤机 30 s + 前后 meminfo 判据 |
| **M4** | 辞旧 | 旧路径删除，三关齐 |

---

## 4. 测试矩阵

| 层 | 手段 | 抓什么 |
|---|---|---|
| 宿主单线程 | 边界/对齐/realloc/超限 | 逻辑错误 |
| 宿主多线程 | 8/16/32 线程混合压测 + 跨线程 free | 数据竞争、结构损坏 |
| 宿主不变量 | bitmap/free-list/slab 账巡检 | 静默账目分叉 |
| 宿主 san | ASan / TSan / UBSan | UAF、越界、竞争 |
| TCG | `tcg-trace.sh` + kshell-ci | 启动链、运行时回归 |
| KVM | 8 线程 AVX2 FPU + mmap churn | 真实并行、页表 RBTree、#NM（判据=meminfo 前后对比） |
| 计量 | `meminfo` / sweeper 四计数 | 回收与配额行为 |

---

## 5. 风险与对策

| 风险 | 对策 |
|---|---|
| 同一 TU 出现内核/宿主条件编译漂移 | 只允许移植层有 `#ifdef`；CI 双编译 + 代码评审 |
| 宿主 mutex 通过但内核自旋不通过 | M3 必须跑 KVM 真实多核；不以宿主结果替代 |
| per-thread id 与线程迁移 | id 线程终生固定，不用 `sched_getcpu()` |
| 宿主不模拟信号重入 | 约定测试期不发信号；该类死锁由内核/KVM 覆盖；保留临界区重入断言 |
| 4.9 不做 → 生产无护栏 | 明确接受；测试期 ASan/不变量巡检补位 |
| sweeper 线程创建时机（内核调度器未起） | `enable` 不建线程；`start_background` 由 `kthread_ymir` 调 |
| decommission 后回退困难 | 旧路径保留到 M4；冻结期后再删 |

---

## 6. 已确认（2026-12-11）

1. 宿主 `irq_save` **不做信号屏蔽**：宿主侧为 no-op；测试环境约定不发送
   kill/信号干扰（设计方保证）。代价：信号重入死锁不在宿主测试覆盖范围，
   该类问题由内核侧 / KVM 覆盖。
2. `cpu_id` 槽位：**每个测试线程假扮一个 cpu_id**，槽位数 = 测试线程数；
   宿主测试 TU 通过参数指定线程数。内核侧槽位上限仍为 ncpu。
3. KVM 的 RBTree 一致性：**不做 kshell 巡检命令**；用前后 `meminfo` 观测
   对比。涉及时序控制的复杂场景，考虑 KVM 上用 SPDB 调试手段。

---

## 7. 实施进度（2026-12-12）

### 7.1 里程碑

| 里程碑 | 状态 | 证据 |
|---|---|---|
| M0 双态骨架 | ✅ | `bc0b380`；同一 TU 两套 flags 编译 |
| M1 用户态整单元集成测试 | ✅ | `ea7326a`；`m1-full` 8 线程 × 1e6 = 8,000,000 op，`corruption=0 unexpected=0 oom=0`，`slab=0 / slab_alloc=0 / ext_live=0`；ASan/UBSan、TSan 零报告 |
| M2 内核替换 | ⬜ | 待开工 |
| M3 KVM 系统测试 | ✅ | `e1e284f`；8 vCPU KVM，`uthreads_avx2_stress` 30.3s，8 线程全 zombie exit=60，无 PANIC/#PF/#GP/#UD；2x 诊断第二轮 used 仅 +5120B（+2.7%），FPA 增量与 heap 容量一致 |
| M4 辞旧 | ✅（代码） | `67db800` + `f26372d`；旧 HCB/bitmap/测试删除，`kpoolmemmgr_t` 收缩为 facade；M1/TCG/kshell-ci/KVM M3 复跑绿。**spec 升级待冷却** |

代码位置：核心 `src/memory/kemalloc/`、头文件 `src/include/memory/kemalloc/`、
宿主移植层与测试 `tests/host/kemalloc/`。

### 7.1.1 M3 验收记录（2026-12-12）

- 程序：`userland/0.1/apps/uthreads_avx2_stress`（8 线程 AVX2 GEMM + 每轮
  mmap/munmap churn，压 `mem_access_proxy_t` 页表 RBTree）。
- 命令：`run-script.sh --mode kvm --smp 8 --script /scripts/m3_kemalloc.txt`
  与 `m3_kemalloc_2x.txt`，均 `status=OK failed=0`。
- 记录：`threads total=8 zombie=8`；`reaped exit=60 after_us≈30.3s`；
  `obs anon cur=0`；无 PANIC/#PF/#GP/#UD。
- meminfo（单轮）：before heap online=11/used=73600；after online=35/used=176000
  —— 增量是 per-CPU cache 保留的 region/slab，不是对象泄漏。
- meminfo（2x）：used 73600 → 192640 → 197760；第二轮 +5120B（+2.7%），
  FPA used 第二轮增量 73728B 与 heap total 增量一致，无单调对象泄漏。

### 7.2 已落地能力

- sc 表（4K 默认、8K 可配）、slab 分档、无 `data_meta` 反查；
- 侧表元数据池 + page→span 哈希（`meta_pool` / `pagemap`）；
- per-CPU cache、每 class bin 锁、批量补货/清空；
- extent 大对象（页粒度、split/merge、按页数分档 free-list）；
- `guard.h` 统一 RAII（无裸 `lock_guard`）；
- sweeper：`sweep_step(now_us)` + `start/stop_background` + 四计数；
- M1 集成测试：混合 alloc/free/realloc、跨线程 free、pattern 校验、
  drain + validate + snapshot 零泄漏。

### 7.3 与设计的偏差 / 待拍板

1. **per-CPU cache 使用每 CPU 叶子锁**【已拍板·2026-12-12】接受。
   sweeper 要 flush 别的 CPU 的 cache，必须有并发安全边界；不为「完全无锁」
   引入 owner-driven 协议。已登记 `Docs/LockDiscipline.md`。
2. **extent 空闲链暂不回收**【已拍板·2026-12-12：接真内核必须实现】：
   `extent::free` 把 span 挂在按页数分档的 free-list 上；sweeper 目前只
   flush cache。M2 接内核时必须补「idle extent 老化 → 归还 FPA」，否则
   M3 内存压力下页会被分配器扣住。已列为 WP6.8（强制）。
3. **extent 上限 4 MiB 定长分档**（`MAX_PAGES=1024`）；`set_max` 已钳制到
   4 MiB 并在头文件注明。要支持更大需换分档结构。
4. **跨 CPU double-free 延迟检测**：同一 cache 内立即报；跨线程到 flush 才由
   位图检出，M1 不依赖即时报错。
5. **sweeper 唤醒模型**【已拍板·2026-12-12：A】sweeper 阻塞等
   `notify_pressure()`，无周期睡眠、无超时；内核用 `block_if_equal_slot`，
   宿主用 `pthread_cond`。宿主 detached 线程在 M2 换成可 join 的 kthread 句柄；
   外部消费者（FPA/页表）的 notify 调用"到时候有必要再加"。
6. **`alloc_fail_after_sweep` 正常路径为 0**：只有 OOM 兜底触发 sweep 后仍
   失败才计数；M3 需用注入/压力场景验证非零路径。

### 7.3.1 M4 辞旧记录（2026-12-12）

- 删除 `kpoolmemmgr_HCBv2.cpp`、`test_kpoolmemmgr/`、`kpool_bitmap_test.cpp`；
  `src/memory/CMakeLists.txt` / `tests/host/Makefile` 同步。
- `kpoolmemmgr_t` 收缩为 facade：`kalloc/kfree/realloc/clear` → kemalloc；
  `multi_heap_enable` → `kemalloc::enable`；`get_usage` → kemalloc snapshot。
- 复跑：M1 三档、内核 flags、`build_image.sh`、TCG `##KSH_READY##`、
  kshell-ci TCG、KVM 8 核 M3 30s 全部绿。
- `Docs/LockDiscipline.md` 删除 `hcb_lock` 行并修正页表锁序；旧 HCB 文档
  保留为历史，不再作为现行实现依据。

### 7.4 M3 剩余风险

- `mem_access_proxy_t` RBTree 目前只有「不崩 + anon cur=0 + 前后稳定」判据，
  没有直接读取节点计数；若要硬证据，需在 meminfo 暴露 RBTree 节点数（未做）。
- 单轮 after 的 heap used/total 会因 per-CPU cache 保留而高于空载；判泄漏应看
  多轮增量，不是单轮绝对值（已在 M3 记录中按 2x 判）。
- 2x 脚本出现 `out_records evicted=2`（输出环满被淘汰），不影响 status；若将来
  需要完整日志，需扩大环或降低输出频率。
- M4 代码辞旧已完成（`67db800`/`f26372d`）；`_draft.md` → `_spec.md` 仍需冷却期。

---

*本文件为执行计划 draft：里程碑与验收口径由设计方拍板；决策依据在 commit message。*
