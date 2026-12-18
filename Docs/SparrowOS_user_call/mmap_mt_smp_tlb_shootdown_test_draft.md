# 单进程多线程 file-backed mmap + 跨核 TLB shootdown / 精准点名 IPI 测试设计草案

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 草案 — 2026-12-15（v3：v2 拓扑 + §6 九项开放问题已由设计方拍板锁定）
> **这是 draft，不是契约；只是测试与前置机制的设计构思，不是施工授权。**
> 未过编译 / 未过测试 / 未冷却；设计方一句话即可覆盖。
> 本轮只做测试与内核前置机制的设计；下游测试程序与 TLB shootdown 实现均未开工。
>
> 定位：面向 0.2.2 文件背衬 mmap（`MAP_PRIVATE` / `MAP_SHARED`）在
> **单进程多线程（共享同一 `AddressSpace`）**下的并发验收，以及
> **用户态 AddressSpace 的精准点名 TLB shootdown IPI**（含 8 核 KVM 多轮混沌复现）。
> 本测试与 0.2.2 已完成的单线程功能验收/脚本（`vfs_mmap_smoke.txt`）并存，是**第二份**测试。
>
> 工具前置已落地（commit `57f7e877`）：
> - `thread_spawn` 创建期 `cpu_mask`（`sparrow_thread_ctx` 176 B，偏移 168）
> - `uexec --mt_cpu_mask 0x<hex>`（主线程 leader 掩码）
> - `user_cpu_id()`：内核写 `IA32_TSC_AUX`（逻辑 CPU 号）+ 用户态 `RDPID`/`RDTSCP`
>   （`userland/0.1/include/user_cpu.h`）；`CR4.TSD=0`；未新增 getcpu syscall
>
> 上游/权威（只引用、不覆盖）：
> - `Docs/SparrowOS_user_call/thread_cpu_mask_getcpu_draft.md`（工具契约与实测）
> - `Docs/vfs/vfs_0.2.2_tmpfs_mmap.md`（0.2.2 实现事实与 R-07 边界）
> - `Docs/SparrowOS_user_call/spawn_thread_process_draft.md`、`futex_0_1_draft.md`、
>   `futex_pc_acceptance_draft.md`、`user_terminate_signal_draft.md`
> - `Docs/SparrowOS_user_call/uabi_versioning_draft.md`
> - `Docs/MemoryManagement/TLB-shootdown-v4-IPI-RPC规范.md`、
>   `TLB_shootdown_PCID_model_implementation.md`、`swap_design_draft.md` §6/§12
> - `Docs/LockDiscipline.md`、`Docs/CONSTITUTION.md`
>
> 代码真值（以当前 HEAD 为准）：
> `src/include/abi/usercall_abi.h`、`src/user/syscall.cpp`、
> `src/include/user/{cpu_mask.h,uexec_args.h,uexec.h}`、
> `src/arch/x86_64/Processor/{APs_bringup.cpp,local_processor_manage.cpp}`、
> `src/memory/arch/x86_64/AddresSpace*.cpp`、`src/ummu/ummu.cpp`、
> `src/fs/tmpfs/pages.cpp`、`src/user/ummu_fault_default.cpp`、
> `src/user/group_terminate.cpp`、`src/scheduler/{user_process.cpp,process_teardown.cpp,per_processor_scheduler.cpp}`、
> `userland/0.1/{include/user_cpu.h,runtime/cpu_id.cpp,apps/umt_aff_getcpu/main.cpp}`、
> `dev_tools/kshell-ci/run-script.sh`、`dev_tools/kvm-run/kvm-run.sh`。

---

## 0. 一句话结论

- **拓扑**：同一个 fd、同一个文件偏移区间 **`[0, 16KiB)`（4 页）**，映射到 **6 个互不重叠
  的不同 VA 基址**：`P0,P1,P2 = MAP_PRIVATE ×3`，`S0,S1,S2 = MAP_SHARED ×3`；
  6 个工作线程 `T0..T5` 各持一个主映射，**线程创建期掩码固定为 `1ull << k`（核 0..5）**；
  主线程用 `uexec --mt_cpu_mask 0x3f` 限制在核 0..5；**8 核 KVM** 下核 6、7 永不运行该
  用户 AS，天然作为“精准点名不误伤无关核”的负对照。
- **工具就绪**：线程 pin 不再靠碰调度器偷取，而是 `sparrow_thread_ctx.cpu_mask` +
  `uexec --mt_cpu_mask 0x3f`；每线程用 `user_cpu_id()` 自证“我在掩码指定的核上”
  （8 核 KVM 已验证 8/8 pin）。
- **当前内核仍无用户态跨核 TLB shootdown**：
  `invalidate_low_half_range` / `protect_low_half_range` 只在调用者本核做 `invlpg`
  （当前 AS）或本核 `INVPCID type 3`/`CR4.PGE` 整刷；同 AS 兄弟线程在其他核上的陈旧
  TLB 完全不失效。遗留 `tlb_holding_bitmap`/`utlb_invalidate_ipis` 仍是无调用者代码。
- **非致命主判据**：`PUNCH_HOLE`（`i_size` 内一页）→ 回收帧 → 强制 FPA 复用 → 6 个
  核上读者重读应得零页；旧 TLB 会读到旧/复用 pattern。这是主程序可多轮重复的判据。
- **`mprotect R→RW`** 跨核权限判据：屏障分段“读暖 R TLB → mprotect → 写”；旧 R TLB
  写触发 `present=1 #PF` → 整组终止。
- **kill 类场景必须独立 `uexec` 进程**：truncate 缩小 / mprotect RW→R 后写 / munmap
  后访问会触发整组终止；当前 ring3 fatal fault 走 `do_group_terminate`。
- **精准点名 IPI**：功能正确性≠精准；需先补 per-AS 目标集合/代际协议、远端 handler
  与 ACK、IF=1 路径与观测（dedicated per-CPU 计数 + `last_target_mask` + `tlbstat`）。
  本测试设计给出“先红后绿”路线与 8 核负对照判据。

---

## 1. 当前代码事实（考古真值）

### 1.1 单进程多线程与 AddressSpace 共享

| 事实 | 代码依据 |
|---|---|
| `thread_spawn`（nr `0x1020`，class 1 SHADOW）创建真内核线程，共享 `process::as`，每线程持 AS 引用（`u_ctx_t::as_ref_held`） | `src/user/syscall.cpp::do_thread_spawn` |
| `sparrow_thread_ctx` 当前 176 B（22×u64），末尾 `uint64_t cpu_mask`（偏移 168）；`0`=不限制、不继承 leader | `src/include/abi/usercall_abi.h` |
| `thread_spawn` 掩码校验高位（`scheduler_valid_cpu_mask`），写入 `task::affinity`；mask==0 落 CPU0，非 0 选当前核（若在掩码内）否则最低置位核；`SPAWN_IMMEDIATE` 只控制入队后踢核 | `src/user/syscall.cpp`、`src/include/user/cpu_mask.h` |
| 调度器按 `task::affinity` 硬约束入队/偷取；**创建后不可改**（无运行期 setaffinity） | `src/scheduler/per_processor_scheduler.cpp` |
| `thread` 退出：`exit(60)` 线程级；最后一线程退出把 process 置 zombie；ring3 致命 fault/`exit_group` 走 `do_group_terminate` 整组终止 | `src/user/syscall.cpp`、`src/user/group_terminate.cpp` |
| `uexec` 主线程支持 `--mt_cpu_mask 0x<hex>`（前后位置均可，严格 0x 前缀），透传 `pkg.affinity` 并按同规则选 `launch_pid` | `src/scheduler/sched_kshell_commands.cpp`、`src/user/uexec.cpp`、`src/include/user/uexec_args.h` |
| `user_cpu_id()`：BSP/AP 把逻辑 CPU 号写 `IA32_TSC_AUX`；用户态 RDPID 优先、RDTSCP 回退、都无返回 `(unsigned)-1` | `src/arch/x86_64/Processor/APs_bringup.cpp`、`local_processor_manage.cpp`、`userland/0.1/runtime/cpu_id.cpp` |
| `CR4.TSD` 已在 BSP/AP 共用基线中显式清零；RDPID/RDTSCP 能力由 CPUID 探测 | `src/arch/x86_64/boot/processor_baseline.inc` |
| `uexec` 无 argv/auxv（只有 path/timeout/可选 mask）；SCRIPT 一行一条命令、无变量/分支/循环 | 现有 kshell/uexec 实现 |

### 1.2 0.2.2 file-backed mmap 现有语义

- `mmap` 文件 `MAP_PRIVATE`：每次映射新建独立 `private_file_t(USER_MAP)`，懒播种、写不回源；
  `MAP_SHARED`：直绑 `inode_t` 页缓存 host（`host_off=offset`、`bytes=映射长度`），与
  `read/write/pread` 共享 chunk；不预建 PTE/chunk，缺页统一 `chunk_load_or_found`。
- 允许映射超过文件最后页/空文件/offset>=i_size；越 EOF 整页缺页走 `ummu_fault_kill_current`。
- `munmap`/`mprotect` 文件背衬支持整段/部分；`truncate` 缩小与 `punch_hole` 走
  `ummu_host_unmap_range`（rmap 反查全部 binding → 清 PTE/TLB 扣 `map_count` → 释放帧）。
- 单进程单线程功能验收已由 `vfs_mmap_smoke.txt`（6 条，含 5 个 kill）与 SPDB 10 套覆盖；
  **跨核旧 TLB 问题未覆盖**。

### 1.3 TLB / IPI 现状与关键缺口

- `AddressSpace::invalidate_low_half_range` / `protect_low_half_range`：
  - 本核 CR3 == 该 AS：只在本核逐页 `invlpg`；
  - 非当前 AS：只在本核 `INVPCID type 3` / `CR4.PGE` all-context 兜底（带 CPUID 能力门）。
- **单进程多线程同 AS 多核时**：执行 `munmap/mprotect/truncate/punch` 的线程所在核满足
  `is_current=true`，只刷本核；**其他核上同 AS 兄弟线程的陈旧 TLB 不失效**。
- 遗留件（**无调用者**）：
  - `tlb_holding_bitmap` + `tlb_on_set/clear` + `shift_addresSpace` PCID 槽管理；
    语义是 PCID 缓存占用（cached 或 online），非“当前正在运行”，仅 4096 bits；
  - `utlb_invalidate` / `utlb_invalidate_ipis`（`AddresSpace.cpp`）：有 targeted IPI 形状，
    但无条件执行 `invpcid`（无能力门）、只扫 slots 1..5、阻塞 RPC 50ms 超时 panic、
    没有与 AS 切换/销毁的并发协议。
- `returnable_ipi_send` / `fly_ipi_send`：per-CPU 16B 槽 + `IPI_RETURNABLE(253)` /
  `IPI_RUNAWAY(254)`；**入口硬断言 IF=1**，不允许在持 IF=0 自旋锁时调用；
  handler 应无锁/无分配/不等待（v4 R1–R7）。内核 `broadcast_invalidate_tlb` 是 kernel VA/
  PCID 0 全局广播，不是用户 AS 定点失效。
- 调用上下文差异：
  - `mprotect` / `munmap` 目前仍在 int-227 **IF=0 直通路径**（`do_mprotect`/`do_munmap`）；
    `ftruncate`/`fallocate` 在 IF=1 SHADOW；`process_teardown` 在 kshell 线程 IF=1。
  - 接入 IF=1 的 returnable IPI 前，需把 mprotect/munmap 迁入 SHADOW_TABLE 或把
    “改 PTE + 发 IPI”拆成可在锁外执行的两阶段。
- **AS 销毁生命周期缺口**：`release_user_process` 只保证 task 离核后 `delete p->as`，
  未清理各核 `pcid_complex.entries[1..5]` 中悬空的 AS 指针/TLB；后续 LRU 逐出可能踩
  已释放对象。多轮 6 线程重复 `uexec` 会放大这个风险。

### 1.4 用户 fault 与终止语义（测试隔离硬约束）

- ring3 #PF：`P=1` 一律 kill（`PF-cow`/`PF-wronly`/`PF-ifetch`/`PF-prot`/`PF-rsvd`）；
  `P=0` 无 VMA/无权限/三振/补页失败 → `user_fault_kill`。
- `user_fault_kill` / `user_fault_kill_from_uctx` → `group_terminate_main` →
  `do_group_terminate`，**整组终止**；发起者写 termination `kind=fault, vector=14,
  status=142`。
- 因此任何预期触发致命 fault 的场景必须独占一个 `uexec` 进程，不能混在主 6 线程程序里。

### 1.5 KVM/TCG 运行链与 8 核工具现状

| 工具 | 现状 |
|---|---|
| `dev_tools/kshell-ci/run-script.sh` | `--mode tcg\|kvm`、`--script`、`--smp N`、`--timeout`、`--work`、`--tag`、`--echo UART\|NONE\|...`、`--review NONE\|UART`、`--finish`；kvm 默认 `-enable-kvm -cpu host,+invtsc`、`-m 4096`；ESP/initramfs 复制隔离；判据看串口 `##SCRIPT_DONE## status=OK failed=0 unknown=0 parse_err=0`，**还需宿主解析用户输出/退出状态/fault 证据**；产物 `$WORK/<tag>.serial`、`.qemu.log`。 |
| 8 核 KVM 先例 | `futex_pc_acceptance_draft.md` §10；本次工具验收 `mt_aff_smoke` 8 核 KVM 5 次 boot 全 OK，8 核 RDPID/RDTSCP 均暴露（本机）。 |
| 8 核 TCG 先例 | `mt_aff_smoke` 在 `--mode tcg --smp 8` 也通过（本机 `-cpu max` 同时有 RDPID/RDTSCP）。 |
| `dev_tools/kvm-run/kvm-run.sh` | 单次 KVM 抓取（默认 `--smp 6`），需 patched QEMU + QMP，会写共享 ESP；只适合异常 vmcore 打捞，不适合常规回归。 |
| `dev_tools/tcg-trace/tcg-trace.sh` | TCG 冒烟/取证，默认 `SMP=6`；慢，可做无 INVPCID 回退验证。 |
| `uexec` 输出 | 收尸前把 `/stdout.txt`、`/stderr.txt` 重放到 kshell 切片；SCRIPT 前端 `kshell.script.echo=UART` 时进串口；回归宜 `--echo UART --review NONE`。 |
| 线程/取核现成能力 | `user_thread_spawn`（0.1）、`user_futex_wait/wake`、`user_cpu_id()`；`mt_aff_smoke.txt` 已证明 `--mt_cpu_mask` + 每线程 `1ull<<k` 可把 8 个 worker 稳定 pin 到 0..7 且反复 `user_cpu_id()==k`。 |

---

## 2. 测试目标、拓扑与判据设计

### 2.1 拓扑：同一文件 `[0,16KiB)` × 6 个不同 VA

需求：“一个文件区间被映射到多个不同的 VA 基址，比如 `[0,16KiB)`；单进程 6 线程、8 核”。

- 文件：`/mt_mmap`（或建在根 tmpfs），`i_size = 16 KiB = 4 页`；初始每字节
  `byte(seed, off)` 确定性 pattern（先 `pwrite` 写满）。
- 6 个映射全部：
  `user_mmap(nullptr, 16*1024, PROT_READ|PROT_WRITE, flags, fd, 0)`
  - `P0,P1,P2`：`MAP_PRIVATE`；
  - `S0,S1,S2`：`MAP_SHARED`；
  - 校验返回页对齐、6 个 VA 两两不重叠；`P*` 的 `private_file_t` 各自独立，
    `S*` 共享同一 `inode_t` host 与同一批物理 chunk。
- 6 个工作线程 `T0..T5`：
  - `T0..T2` 主用 `P0..P2`（private 语义 owner）；
  - `T3..T5` 主用 `S0..S2`（shared 语义 owner）；
  - 线程栈：每个 worker 用匿名 `mmap` 64 KiB；`clear_child_tid` + futex join；
  - 掩码：`ctx.cpu_mask = 1ull << k`（`k = worker 编号 0..5`），
    `flags = SPARROW_SPAWN_IMMEDIATE`（或 0，按测试需要）；每线程启动后先
    `user_cpu_id() == k` 自检，失败打印 `MMAP_MT_FAIL pin`。
  - 主线程：`uexec /tests/mmap_mt <timeout> --mt_cpu_mask 0x3f`，主线程也只在核 0..5；
    **核 6、7 永不运行本进程的用户线程**（8 核 KVM 下），用于精准点名负对照。
- 为什么 6 线程各绑核 0..5：
  - 6 个 worker 永远同时在 6 个真实核上，能稳定制造“同 AS、多核、同页”的陈旧 TLB；
  - 主线程可落在 0..5 中任一核（不固定），总活跃用户核 ≤ 6；
  - 核 6、7 空闲/内核线程运行，不持有本 AS，若 targeted shootdown 误广播到它们，
    per-CPU handler 计数会暴露。

### 2.2 各线程职责（每轮都做）

- **所有线程共同热页**：在跨核阶段，6 个线程都通过自己的 `S?` 以及公共 `S0/S1/S2`
  访问同一批 shared 页（同一 inode 页缓存），使用 `volatile`/`asm volatile("":::"memory")`
  防优化掉读。
- **`T0..T2`（private owner）**：
  - 读自己的 `Pk` 验证初始 pattern / 上轮恢复值；
  - 写自己的 `Pk` 独占字节区（如 32B），验证本映射可见；
  - 验证其它 `Pj` 与 `pread(fd)` 仍为原值（互不可见、写不回源）；
  - 按轮次做 own-VA `mprotect` R↔RW（恢复后继续写）与 own-VA 部分 `munmap`/重映射
    （只在本线程独占 VA 上做，避免影响其他线程）。
- **`T3..T5`（shared owner）**：
  - 写各自独占 slot（同一页 0 中每组 32B，互不重叠），并通过 `S0/S1/S2` 与 `pread`
    交叉验证彼此可见；
  - 验证写 shared 不扩展 `i_size`（写页内偏移不越过 16KiB，`fstat` 仍 16KiB）；
  - 参与 cross-core punch / mprotect / 精准 shootdown 阶段。
- **轮值 mutator**：每轮由 `round % 6` 选一个 worker 负责发操作
  （`fallocate(PUNCH_HOLE)`、`mprotect`、可选 `ftruncate` 留 kill 进程），
  其余 5 线程在屏障上等待/热 TLB。

### 2.3 每轮跨核 TLB 阶段（主程序，非致命、可重复）

主循环每轮依次做 A/B/C 三个非致命阶段，任意失败即 `MMAP_MT_FAIL <stage>` 并
`exit_group(5)`（只有测试自身逻辑失败才退出，不是内核 fault）：

**A. 跨核 `PUNCH_HOLE` stale 判据（核心）**

1. 选目标页 `V = 1 + (round % 3)`（页 1/2/3，`i_size` 内，避开页 0 的常驻 slot 区）；
   先用 `pwrite` 把文件页 V 写成确定 pattern A（确保该页驻留）。
2. 所有 6 线程通过 `S0/S1/S2` 对页 V 做多轮读（暖 TLB；`asm volatile` 阻止优化）。
3. 屏障。
4. 轮值 mutator 在该文件 `fd` 上执行
   `fallocate(fd, FALLOC_FL_PUNCH_HOLE|FALLOC_FL_KEEP_SIZE, V*4096, 4096)`；
   随后立刻在另一文件写入 32 页新 pattern B（`0x5A` 填充），迫使 FPA 复用刚释放的帧。
5. 屏障（所有线程看到操作完成）。
6. 所有线程重新读 `S0/S1/S2` 的页 V 的前若干字节：
   - **正确**（跨核 shootdown 生效）：PTE 已撤 + TLB 失效 → 重新缺页，`off < i_size`
     懒分配零页 → 读值全 0；
   - **错误**（仅本核刷）：远端核 TLB 仍指向旧物理帧 → 读到 pattern A 或复用帧
     pattern B（内容非 0）→ `MMAP_MT_FAIL punch_stale_pipeline...`。
   - 若只有一部分线程看到非 0，打印线程号/值便于取证。
7. 结束时用 `pwrite` 恢复页 V 为 pattern A（供下一轮暖页）。

**B. 跨核 `mprotect R→RW` 权限 stale 判据**

1. 选共享映射 `SM = S0`（或轮转 `S0/S1/S2`，注意 mprotect 是 per-VA）；屏障后
   由 mutator 对 `SM` 整段 `mprotect(PROT_READ)`，再屏障确认所有核当前只读。
2. 所有 6 线程通过 `SM` 读页 V 暖 TLB（此时 PTE R）。
3. 屏障；仅 mutator 执行 `mprotect(SM, PROT_READ|PROT_WRITE)`；
4. 屏障（所有线程知道 mprotect 已返回）。
5. 所有线程在 `SM` 页 V 的各自独占字节上写值并读回：
   - **正确**（远端 TLB 刷新）：新 PTE RW，写成功；
   - **错误**（旧 R TLB 残留）：写触发 `present=1 #PF` → `user_fault_kill` 整组终止
     → 宿主看到 `termination kind=fault vec=14 status=142` 而非 `MMAP_MT_ALL_OK`（红）。
   - 注意不能在第 4 步之前并发写，否则正确内核也可能合法杀组，造成误判。

**C. 同数据多 VA / 私有隔离 / 线程本地检查**

- 每轮重复 §2.2 的私有/shared 数据校验、`prear/pwrite` 一致性、`user_cpu_id()` 自检；
- 可每 N 轮做一次 `close(fd)` 后再 `openat` 重开（或仅在 L1 单独阶段做，
  避免每轮文件描述符管理噪声；主循环保持 fd 不变）。

### 2.4 独立 kill 用例（每个独占进程，SCRIPT 独立条目）

任何可能触发 #PF kill 的场景**不放进主程序**：

| 程序（建议名） | 流程（6 线程 + 8 核同拓扑或至少 2 核） | 正确内核判据 |
|---|---|---|
| `ummap_mt_trunc_kill` | 6 线程（3P+3S 同样 16KiB 映射，或至少 shared 读者×多核）先在核 0..5 暖 TLB 读页 V；屏障；mutator `ftruncate(fd, V*4096)`（缩小到 V 之前）；写新文件 32 页 pattern B 迫使帧复用；屏障；所有线程访问旧 VA 页 V | 被撤 PTE/TLB → 访问 `off>=i_size` #PF kill：`UMMAP_MT_TRUNC_ARMED` 后无 FAIL，`termination kind=fault vec=14 status=142` |
| `ummap_mt_mprotect_kill` | 共享 `SM` RW 暖 TLB 读/写？先暖 RW TLB；屏障；mutator `mprotect(SM, PROT_READ)`；屏障；所有线程写 `SM` | 正确刷新 → PTE R 写触发 `present=1 #PF`（PF-wronly）→ fault 142 |
| `ummap_mt_munmap_kill` | 所有线程暖 TLB 读 `S1`；屏障；mutator `munmap(S1, 16KiB)`；屏障；所有线程访问 `S1` | 正确清除 VMA+TLB → 无 VMA #PF kill → fault 142 |

每个程序启动后先打印 `UMMAP_MT_*_ARMED`；若错误内核让访问“通过”（旧 TLB 生效），
则打印 `UMMAP_MT_FAIL <stage>` + exit(5)，宿主必须判红。
宿主断言：serial 出现 ARMED、`termination kind=fault vec=14(PF) status=142`、
`uexec reaped exit=142`、无 `UMMAP_MT_FAIL`、无 PANIC。

### 2.5 精准点名 `ipi_shutdown` 的验收设计

#### a) 现状（据实）

- 当前实现**既不是 targeted，也没有跨核 shootdown**：同 AS 多核走本核 `invlpg`；
  非当前 AS 只做本核 all-context 刷新；遗留 `utlb_invalidate_ipis` 未接线且有缺陷。
- 因此在路线图上：**跨核 punch/mprotect 测试在 8 核 KVM 下当前应红**；
  **精准点名测试在 TLB shootdown + 观测实现前为 `BLOCKED/INCONCLUSIVE`**，不得假绿。

#### b) 目标语义（测试要验收的内核契约）

对一个 `AddressSpace* as` 的 `[va, va+len)` 失效请求：

1. 本核若持有/缓存该 AS，做本地失效；
2. 只向该 AS 活跃/持有 PCID 的**其它 CPU** 集合发定向 IPI；集合外的 CPU 不得收到；
3. 所有目标核完成远端失效并 ACK 后，才允许上层释放物理帧（fire-and-forget 不可接受）；
4. handler 叶子执行（IF=0、无锁、无分配、不等待），不依赖发送方持有的锁。

#### c) 观测设计（生产字段 + kshell 只读查询；已拍板见 §6）

- **per-CPU 专用计数**（不复用通用 `out_int_count[253]`，避免与调度/定时器 RPC 混计）：
  - `utlb_ipi_handled[cpu]`：该 CPU 执行用户 AS TLB 失效 handler 的次数；
  - 可选 `utlb_ipi_miss[cpu]`：handler 未找到目标 AS/PCID 的空操作次数；
  - `utlb_shootdown_total`、`last_target_mask`（64-bit）、`last_range_pages`、`last_epoch`。
- **kshell 只读查询**（建议 `tlbstat [reset]`，SAFE/WARNING 由设计方定）：
  打印每核计数/最后一次目标掩码/范围页数；测试脚本在操作前后取 delta。
- 计数器由 handler 按 CPU 独占槽 `__atomic_add_fetch`；`last_*` 用 seqlock/双缓冲或原子
  发布避免撕裂；不清零、取 delta。

#### d) 8 核精准点名判据（结合本拓扑）

本拓扑下 `T0..T5` 固定掩码核 0..5，主线程也限制 0x3f，**核 6、7 不运行本 AS**：

| 观察 | 期望 |
|---|---|
| 功能正确性 | §2.3/§2.4 全绿（punch/mprotect/truncate/munmap 跨核生效） |
| 目标核计数 | 每次操作后，真正目标集合（除本核外）每核 `utlb_ipi_handled` delta 符合预期（如 1 次/核或批量声明次数） |
| 非目标核计数 | 核 6、7 的 `utlb_ipi_handled` delta **严格为 0**；若广播/全核刷则 >0，判红 |
| `last_target_mask` | 只包含持有该 AS 的核（子集 `0x3f`），**不含 `0x40/0x80`**；当前核处理方式（本核本地 invlpg 不计 target mask 或按实现说明）在结果注释中写清 |
| 无关核负对照 | **不做**第二进程/其它 AS 负对照（设计方拍板）；仅用核 6/7 不运行本 AS 的基础负对照 |
| 灵敏度 | 临时把实现改成 broadcast 或跳过 shootdown，测试必须变红（否则判据无灵敏度） |

局限：软件自报计数不是硬件级证明；无 PMU 时延仅作辅助；若所有 8 核都加载过该 AS
则 target mask 可能是全 8 核，无法区分 targeted/broadcast——所以本拓扑特意把核心
限制在 0..5 并保留 6/7 作为确定非目标核。

---

## 3. 内核前置缺口与最小实现设计（不写代码）

### 3.1 单进程多线程 AS 生命周期

1. **PCID/AS 销毁清理（必须前置，设计方拍板）**：当前 `release_user_process` 未清各核
   `pcid_complex.entries[1..5]` 中悬空 AS 指针与 TLB；AS 销毁后后续 LRU 逐出/新 AS
   复用可能踩释放对象。**必须作为本测试前置/同一批实现**：AS 销毁前对持有核定向清理
   （或强制逐出/失效）并清空各核 PCID 槽中的 AS 指针。
2. **AS 活跃集合（设计方拍板：缓存持有口径）**：采用“PCID 缓存持有（cached+online）”
   作为 shootdown 目标集合：
   - cached 核也必须收到失效（否则切回 AS 时命中旧条目）；
   - 建议 `active_or_cached_cpu_mask`（可扩展现有 `tlb_holding_bitmap`）+ `tlb_epoch`；
   - `shift_addresSpace` 加载/命中/逐出时维护位图与槽；切回前比较 epoch，落后则先
     `INVPCID type 1`/能力兜底刷新本核 PCID。
3. **6 线程退出/收尸**：验证 `clear_child_tid`/futex join、线程级 exit、last-thread
   zombie、`thread_count`/`as.ref_count` 归零、`release_user_process` 无泄漏/无 PCID 残留。

### 3.2 跨核 TLB 缺口（精确到符号）

- `AddressSpace::invalidate_low_half_range`、`protect_low_half_range`
  （`src/memory/arch/x86_64/AddresSpace_lowhalf.cpp`）：当前只本地刷；
  `ummu_interval_unmap_range`/`ummu_host_unmap_range` 逐段调用它们，无远端 ACK。
- `mprotect`/`munmap` 在 IF=0 直通路径，`returnable_ipi_send` 硬断言 IF=1：
  **设计方拍板：把 `mprotect` / `munmap` 迁入 `SHADOW_TABLE`（相对低频调用）**；
  配套确保锁与 IPI 两阶段不嵌套（PTE 修改在锁内，放锁后发/等 IPI）；
  `AddressSpace::lock` 是自旋锁，持锁发 RPC 会破坏锁语义/断言。
- 影响（本测试会直接暴露）：远端核旧 TLB 可读写已释放/复用帧、保留旧权限、
  truncate 后不 fault。

### 3.3 最小精准点名 shootdown 机制（概念）

1. **per-AS 目标集合 + epoch**：
   - AS 持有原子位图 `active_cpu_mask`（按 MAX_PROCESSORS_COUNT 分字）与 `tlb_epoch`；
   - `shift_addresSpace` 写 CR3 前/受保护临界区置位并 acquire 检查 epoch，落后则本核
     刷该 PCID；PCID 槽逐出时清位并清 `addrSpace`；
   - epoch 递增与 PTE 修改内存序：PTE 修改在 AS 锁内，release-store epoch；加载侧
     acquire 读 epoch + 位图置位；或用 per-AS shootdown 锁串行化修改与切换检查。
2. **批量失效协议（按 VA 范围，不逐页 IPI）**：
   - AS 锁内：改 PTE/prot、快照目标掩码与范围、递增 epoch；放锁（IF=1 路径）；
   - 本核：按范围 `invlpg` 或按 PCID `INVPCID type 0/1`；
   - 远端：对快照掩码除本核外每个 CPU 发 `returnable_ipi_send`（或 dedicated 低延迟
     向量）；handler 找本核该 AS 的 PCID 槽：
     - 当前 CR3：按范围 `invlpg`（分段有界）或整 PCID `INVPCID type 1`；
     - cached 槽：`INVPCID type 0/1` 清对应 AS；
     - 无该 AS 槽：空操作 + `miss` 计数；
     - 全程 IF=0、无锁、无分配、不等待（v4 R5）。
   - 远端失效粒度（设计方拍板）：**优先精确范围**（当前 CR3 用 `invlpg`、cached 槽用
     `INVPCID type 0` 逐 VA+PCID）；无 INVPCID 时允许目标核 all-context
     `CR4.PGE`/reload CR3 整刷兜底（**不能 #UD**；仍是“只打目标核”，粒度退化但边界
     仅限无能力 CPU；本测试主档固定 `-cpu host,+invtsc`）。
   - ACK/超时（设计方拍板）：沿用 `returnable_ipi_send` slot 单核 ACK；BUSY 重试+重 kick；
     **超时 panic**；全部目标 ACK 后才返回给上层释放帧。
3. **竞态清单**：迟到切换、切换中、并行 shootdown（slot BUSY 饥饿/漏 flush）、
   与 #PF 补页并发、AS 销毁与 shootdown 并发、mprotect/munmap 迁入 IF=1 后与原锁序
   的兼容（`vm.lock`/`host.lock`/`i_rwsem`/`AS::lock`）。

---

## 4. 详细测试方案

### 4.1 程序与脚本清单（建议命名）

| 名称 | 类型 | 作用 |
|---|---|---|
| `/tests/mmap_mt` | 0.1 app（6 worker + main） | 主程序：16KiB × 6VA（3P+3S），6 线程 pin 核 0..5，多轮 L1/L2 非致命（punch/mprotect/data/join），输出 `MMAP_MT_ALL_OK` |
| `/tests/ummap_mt_trunc_kill` | 独立 kill app | truncate 缩小 + 帧复用后访问旧 VA → 期望 #PF kill |
| `/tests/ummap_mt_mprotect_kill` | 独立 kill app | mprotect RW→R 后远端写 → 期望 PF-wronly kill |
| `/tests/ummap_mt_munmap_kill` | 独立 kill app | munmap 后远端访问 → 期望 #PF kill |
| `scripts/kshell/mmap_mt_smoke.txt` | SCRIPT | 1 条主程序 + 3 条 kill（`uexec` 行；主程序带 `--mt_cpu_mask 0x3f`） |
| `dev_tools/kshell-ci/run-mmap-mt.sh`（设计） | host wrapper（后续实现） | 多次独立 8 核 KVM boot、归档 serial/qemu.log、marker/termination/负对照断言汇总 `RESULT=PASS\|FAIL` |

- initramfs 配置按现有模式同步 `configs/initramfs_config.json`（及忽略的
  `var/initramfs_config.json`），把配置文件一并打包。
- **轮次/种子/拓扑参数（设计方拍板，复用 boot_cfg_blob 管线）**：
  - 源配置按 `boot_cfg_blob_builder` 的输入格式编辑：`configs/mmap_mt.cfg`
    （`key = value # comment`，键名字符集 `A-Za-z0-9._-`、值可打印 ASCII）；
  - 构建期调用现有 `host_tools/boot_cfg_blob_builder/boot_cfg_blob_builder
    --in <repo>/configs/mmap_mt.cfg --out <repo>/var/mmap_mt.cfg.blob`
    （与 `/boot.cfg.blob` 同一 `text_cfg` 解析/排序/canonical/blob 封装算法），
    产物作为 `/tests/mmap_mt.cfg.blob` 打进 initramfs；
  - 用户态测试程序经 VFS 读入该 blob 文件后，**直接复用现有解析器**
    `src/boot_cfg_praser/boot_blob_praser.cpp`（`blob_praser::find_by_key/find`，只读、
    无 libc/STL/堆/异常；与 `boot_cfg_view` 同一份解析代码），不另写第二套配置解析；
  - 键建议：`test.mmap_mt.rounds`、`test.mmap_mt.seed`、`test.mmap_mt.pages`、
    `test.mmap_mt.main_cpu_mask`、`test.mmap_mt.worker_cpu_base` 等（数值十进制或
    由测试按有界切片解析；缺失/损坏按解析失败明确报错/默认值回退，不静默）；不依赖 argv/auxv；
  - 若后续要在不重打包的情况下换配置，可再扩展 `uexec --test_cfg <view_path>`；
    本草案最小实现即固定 blob 路径。

### 4.2 主程序详细时序

1. **建立**：建 `/mt_mmap`（16KiB 写 pattern）、`/mt_reuse`（用于 FPA 复用，按需写）；
   6 个 `mmap`（3P+3S），校验 6 VA 两两不重叠/页对齐；主线程 `user_cpu_id()` 校验 `<6`。
2. **启动 6 worker**：各自分配 64KiB 栈，`ctx.cpu_mask = 1ull << k`，
   `ctx.clear_child_tid = &slots[k].child_tid`，入口先 `user_cpu_id()==k`；
   共享控制区（屏障/轮次/错误计数/映射表）放匿名共享/普通 BSS（同 AS 多线程共享地址
   空间，BSS 全局变量即可）。
3. **屏障原语**：主线程不用复杂锁；用共享 `futex` 字 + `user_futex_wait/wake` 实现
   sense barrier（6 worker 到达/离开），保证每轮阶段 A/B 的严格先后。
4. **每轮**：
   - C 阶段：各 worker 私有/shared 数据校验 + 写各自 slot + `pread` 交叉验证 +
     own-VA mprotect（按轮次）；
   - A 阶段：选页 V，恢复 pattern A，热 TLB，屏障，mutator `PUNCH_HOLE` + 写 `/mt_reuse`
     32 页 pattern B，屏障，全员验证读 0；
   - B 阶段：选 `SM`，mprotect R，全员读暖，屏障，mutator mprotect RW，屏障，
     全员写各自独占字节并读回；
   - `user_cpu_id()` 抽查每次仍 == k。
5. **收尾**：worker 写结果然后 `user_exit(0)`；主线程 futex join 全部 `child_tid`；
   校验错误计数 0；`munmap` 6 映射、`close`/`unlink` 文件；`statfs` 基线对账
   （注意 stdout 输出会消耗 tmpfs 页，可最后统一输出或将输出写 stderr/在基线外）；
   打印 `MMAP_MT_ALL_OK` 并 `exit(0)`；失败 `MMAP_MT_FAIL <stage>` + `exit_group(5)`。

### 4.3 混沌控制与防误判

- 线程 pin 由 `cpu_mask` 保证（创建期固定，调度器硬约束）；每轮 `user_cpu_id()` 自证，
  不满足立即失败。
- 所有暖 TLB 读用 `volatile`/`asm volatile("":::"memory")`，防止编译器消除。
- A/B 阶段用屏障严格分段，避免“正确内核在 mprotect 完成前观察到 R 权限而合法杀组”
  的误判；A 阶段 punch 后必须等 mutator 发操作完成才放读者。
- FPA 复用不保证必然命中刚释放帧；即使未复用，旧 TLB 读到旧 pattern A（非 0）也会
  触发 FAIL，因此无需断言“必然复用”；写 `/mt_reuse` 只是为了增加复用场景覆盖。
- 多轮中每轮恢复文件页 V pattern，避免前轮 punch 导致后轮状态漂移；屏障重置每轮状态。
- 轮次/种子固定可复现；多 boot 提供真实调度/中断混沌；失败报告记录轮次、阶段、线程号、
  期望/实际字节摘要。

### 4.4 判据与日志标记

- 主程序：`MMAP_MT_START ...`、`MMAP_MT_ROUND n`（可选每轮/每 N 轮心跳）、
  `MMAP_MT_FAIL <stage>`、`MMAP_MT_ALL_OK`、`exit=0`。
- kill 程序：`UMMAP_MT_<NAME>_ARMED`、无 `UMMAP_MT_FAIL`、
  `termination kind=fault vec=14(PF) ... status=142`、`reaped exit=142`。
- 宿主判绿（wrapper）：每个 boot 串口无 PANIC、无 USER-FAULT（除 kill 条目预期
  fault 外）、主程序 ALL_OK 且 reaped exit=0、三个 kill 条目均 fault 142、无 FAIL 标记。
- 精准点名测试（待 shootdown 观测落地后）：在 `tlbstat` 取 delta，目标核计数符合、
  核 6/7 计数严格 0、`last_target_mask & ~0x3f == 0`。

### 4.5 8 核 KVM 运行矩阵与重复策略

| 项 | 设置 |
|---|---|
| 主档（必须，固定 CPU 模型） | `run-script.sh --mode kvm --smp 8 --script /scripts/mmap_mt_smoke.txt --echo UART --review NONE`；固定 `-cpu host,+invtsc`（本机已验证 RDPID/RDTSCP 均暴露；主线程 `--mt_cpu_mask 0x3f`，worker mask=1<<k, k=0..5）。**不把 `-invpcid` 作为门禁档**；无 INVPCID 兜底仅作实现鲁棒性验证，非本测试必跑档。 |
| 配置 | 固定 boot_cfg_blob 配置文件 `/tests/mmap_mt.cfg.blob`（源 `configs/mmap_mt.cfg`，见 §4.1）；验收用 `test.mmap_mt.rounds=200`，bring-up 用 `rounds=8` 档（改源配置文件重编译/重打包）。 |
| 重复策略 | 先 bring-up：8 轮 × 5 次独立 boot；验收：**200 轮 × 20 次独立 boot**（每次 fresh ESP/initramfs 副本；记录每次 serial/qemu.log 与通过率；失败即停并保存现场） |
| TCG 冒烟 | `--mode tcg --smp 8` 主脚本；验证 host 无关逻辑；若 TCG 无 RDPID/RDTSCP，`user_cpu_id()` 返回 `-1` 应明确失败；主验收仍 8 核 KVM |
| 回归定位（设计方拍板） | 新建 `run-mmap-mt.sh`，但**测试过于昂贵，不纳入默认回归**（显式手动/定时执行） |
| 负对照灵敏度 | 临时实现 broadcast/跳过 shootdown，对应断言必须变红（手动/临时分支验证，不入主线） |
| 日志取证 | kernel 仓只放设计/测试程序；实跑原始 serial、失败率、机器信息归档到 `real_mechain_test`（按宪法 §7.8） |

### 4.6 “先红后绿”切片路线

| 切片 | 内容 | 当前预期 | 变绿条件 |
|---|---|---|---|
| S0 | 工具前置（thread_spawn mask / uexec mask / user_cpu_id） | ✅ 已绿（`57f7e877`、mt_aff_smoke 8 核 KVM 通过） | — |
| S1 | `mmap_mt` L1（6VA/3P+3S 数据语义、pin、join、无 shootdown 操作） | 可绿（需新程序实现） | 程序落地 + 8 核 KVM |
| S2 | L2 跨核 punch stale（非致命）+ mprotect R↔RW | **红**（仅本核 invlpg） | per-AS 跨核 shootdown + 远端 handler/ACK |
| S3 | kill 三类（truncate/mprotect/munmap） | **红**（依赖 S2） | S2 绿后按 fault142 判绿 |
| S4 | 精准点名观测（tlbstat 计数 + mask 6/7 负对照） | **BLOCKED/红**（观测与 targeted 未落地） | S2 + 观测接口 + 8 核验证 |
| S5 | 8 核 KVM 多 boot 重复（200 轮 × 20 boot）+ 泄漏/收尸 + AS 销毁 PCID 清理 | 红直到 S2–S4 绿 | 全绿且无回退 |

---

## 5. 观测、取证与仓库分工（宪法 §7.8）

- **kernel 仓**：测试设计/契约、用户态与内核测试代码、可复现脚本、工程性证据；
  不放实机原始寄存器/内存采样/机器 MAC/IP/序列号/具体机器日志路径。
- **real_mechain_test 仓**：8 核实机/KVM 实验报告、原始 serial/vmcore 路径与哈希、
  失败率统计、机器 profile。
- 观测集合（设计方拍板：**进入生产**，且 kshell 可观察计数器）：
  per-CPU `utlb_ipi_handled/miss`、`last_target_mask/last_range_pages/last_epoch`、
  kshell `tlbstat`（只读查询，可带 reset 子命令）；有明确消费者（wrapper 断言 + 测试 +
  人工排障），不预埋无消费者字段。

---

## 6. 设计方已拍板（2026-12-15，本轮锁定）

| # | 事项 | 拍板结论 |
|---|---|---|
| 1 | TLB shootdown 观测字段 | **进入生产**；dedicated per-CPU handler 计数 + `last_target_mask`/`last_range_pages`/`last_epoch`，且 kshell 可观察计数器（`tlbstat`，含 reset 子命令） |
| 2 | 目标集合口径 | **PCID 缓存持有（cached+online）**；cached 核也必须收到定向失效 |
| 3 | 远端失效粒度 | **优先精确范围**（当前 CR3 `invlpg` / cached `INVPCID type 0`）；无 INVPCID 允许目标核 all-context 兜底（不能 #UD），不作为主验收必跑档 |
| 4 | ACK/超时 | 沿用 `returnable_ipi_send` slot 单核 ACK；BUSY 重试+重 kick；**超时 panic**；全部 ACK 后才释放帧 |
| 5 | IF=1 路径 | **`mprotect` / `munmap` 迁入 `SHADOW_TABLE`**（相对低频调用） |
| 6 | AS 销毁前清理各核 PCID 槽/TLB | **必须作为前置**（与本测试/同一批实现） |
| 7 | 第二进程/其它 AS 负对照 | **暂不做、不考虑**；仅用核 6/7 不运行本 AS 做基础负对照 |
| 8 | 验收规模 / CPU 档 / 回归 | 固定 CPU 模型（KVM `-cpu host,+invtsc`）；200 轮 × 20 独立 boot 验收（bring-up 8 轮×5 boot）；新建 `run-mmap-mt.sh` 但**测试过贵不纳入默认回归**；`-invpcid` 不作门禁档 |
| 9 | 轮次/种子/配置传递 | **复用 `boot_cfg_blob_builder` 原始输入格式与 blob 输出格式**：源 `configs/mmap_mt.cfg`（`key = value` 文本）→ 构建期经 `boot_cfg_blob_builder` 生成 blob → 打包进 initramfs（`/tests/mmap_mt.cfg.blob`）→ 测试程序 VFS 读入并用现有 `blob_praser` 解析（同一份 `text_cfg`/blob 代码，不另立解析器）；键用 `test.mmap_mt.*` |

> 以上为 2026-12-15 设计方对 v2 草案 §6 全部开放问题的答复；后续实现按此表执行。
> 第 9 项按设计方补充：配置文件源文本使用 `boot_cfg_blob_builder` 输入格式，构建产物
> 用其 blob 输出格式，消费者复用 `blob_praser`；不再另造文本配置解析格式。

---

## 7. 附：关键代码符号索引

- `thread_spawn` 掩码/落点：`src/user/syscall.cpp::do_thread_spawn`、
  `src/include/user/cpu_mask.h`、`src/include/abi/usercall_abi.h::sparrow_thread_ctx`
- `uexec` 掩码：`src/scheduler/sched_kshell_commands.cpp::cmd_uexec`、
  `src/include/user/uexec_args.h`、`src/user/uexec.cpp::user_uexec_run`
- TSC_AUX / 取核：`src/arch/x86_64/Processor/APs_bringup.cpp::tsc_aux_init_this_cpu`、
  `src/arch/x86_64/Processor/local_processor_manage.cpp::ap_bootstrap_init`、
  `src/arch/x86_64/boot/processor_baseline.inc`、
  `userland/0.1/runtime/cpu_id.cpp::user_cpu_id`
- mmap/munmap/mprotect/truncate/punch：`src/user/syscall.cpp`、
  `src/ummu/ummu.cpp::ummu_{interval,host}_unmap_range`、`src/fs/tmpfs/pages.cpp`
- TLB/AS：`src/memory/arch/x86_64/AddresSpace_lowhalf.cpp`（`invalidate_low_half_range` /
  `protect_low_half_range`）、`src/memory/arch/x86_64/AddresSpace.cpp`
  （`shift_addresSpace`、遗留 `utlb_invalidate*`）、`src/include/memory/AddresSpace.h`
  （`tlb_holding_bitmap`）
- IPI：`src/arch/x86_64/Interrupts/x86_vecs_deliver_mgr.cpp`（`returnable_ipi_send`）、
  `Docs/MemoryManagement/TLB-shootdown-v4-IPI-RPC规范.md`
- 终止语义：`src/user/ummu_fault_default.cpp`、`src/user/group_terminate.cpp`、
  `src/arch/x86_64/Interrupts/exceptions_handler.cpp`
- 运行链：`dev_tools/kshell-ci/run-script.sh`、`scripts/kshell/mt_aff_smoke.txt`、
  `scripts/kshell/vfs_mmap_smoke.txt`、`userland/0.1/apps/umt_aff_getcpu/main.cpp`

---

## 8. 实现与验证收口记录（2026-12-15，draft 同步）

> 本节记录测试程序/配置管线/脚本/wrapper 的落地状态与实测证据；仍为 draft。
> 20×200 压测中暴露的内核偶发 panic 如实记为遗留风险（不假绿）。

### 8.1 交付物与实现位置

| 交付物 | 路径 | 说明 |
|---|---|---|
| 源配置 | `configs/mmap_mt.cfg` | `boot_cfg_blob_builder` 源形态（`key = value # comment`），键：`test.mmap_mt.{rounds,seed,pages,main_cpu_mask,worker_cpu_base}`；默认 `rounds=8`（bring-up），验收改 `rounds=200` |
| 配置 blob | `var/mmap_mt.cfg.blob` → `/tests/mmap_mt.cfg.blob` | `scripts/build_image.sh` 复用现有 `boot_cfg_blob_builder` 生成（支持 `--mmap-mt-cfg ABS`，默认 `configs/mmap_mt.cfg`）；`configs/initramfs_config.json` 收录 |
| 主程序 | `userland/0.1/apps/mmap_mt/main.cpp` → `/tests/mmap_mt` | 6 worker pin 核 0..5 + 主线程 `--mt_cpu_mask 0x3f`；VFS 读 blob 并用现有 `src/boot_cfg_praser/boot_blob_praser.cpp`（同一源直接编进 userland OBJECT 库 `ul_0_1_boot_blob_praser`，无第二份解析器）；缺/坏 blob 输出 `MMAP_MT_FAIL cfg_*` + `exit_group(5)`；A/B/C 三阶段、可选心跳 `MMAP_MT_ROUND n`、`MMAP_MT_ALL_OK` |
| 三个 kill 程序 | `userland/0.1/apps/ummap_mt_{trunc,mprotect,munmap}_kill/main.cpp` | 各独立 uexec 进程，6 worker pin 核 0..5；ARMED → 屏障 → mutator 操作 → 远端访问；正确内核 `fault vec=14(PF) status=142` / `reaped exit=142`；错误内核 worker 打 `UMMAP_MT_FAIL *_stale` + `exit_group(5)` |
| 共用测试头 | `userland/0.1/include/mmap_mt_test.h` | 无 libc 输出、futex sense barrier、futex join、64KiB 栈 + thread_spawn、确定性 pattern A、pwrite/pread 精确循环 |
| SCRIPT | `scripts/kshell/mmap_mt_smoke.txt` | `tlbstat reset` → 主程序 uexec（120s timeout） → `tlbstat` → 三个 kill uexec |
| 宿主 wrapper | `dev_tools/kshell-ci/run-mmap-mt.sh` | 显式验收（**不纳入默认回归**）；多次独立 8 核 KVM boot；归档 serial/qemu.log；断言 marker/termination/reaped/tlbstat 负对照；失败即停 |

实现相关 commit（本地，未 push）：
- `96282a8e` build/tests: add mmap_mt boot_cfg_blob config pipeline
- `3d45caa0` userland: add mmap_mt multi-thread cross-core TLB test main
- `f33f27a4` userland: add three independent mmap_mt cross-core TLB kill tests
- `07b4a400` userland: fix mmap_mt worker entry stack alignment and barrier futex waits
- `876b2f0c` test/kshell-ci: add mmap_mt SCRIPT smoke and explicit host wrapper
- `2b86e4a4` scheduler/futex: retry timer_cancel_sync before waking waiters（验证中抓到 `futex_wait: duplicate timer node`；wake 忽略 cancel failed 会遗留 `timer_node.queued`）
- `f7302197` memory: reject invalid AddressSpace pointer in shift_addresSpace（防损坏指针落进 text 只留 cr2/rip）
- `81c6172d` userland: harden mmap_mt shared faults and kill-test completion（setup 预触达共享页、A3 票号串行、kill 主线程不再抢打 `survived` FAIL）
- `4086e5f1` userland: build mmap_mt test apps GPR-only（四个测试二进制 `objdump` 向量指令数 0）
- `3dad1bd9` userland: keep mmap_mt barrier/join futex waits unbounded（短超时导致每等待都武装 timer_node，跨核 cancel IPI 拖慢 200 轮；回到无限 futex wait）

### 8.2 配置切档方法

1. bring-up（仓库默认 `configs/mmap_mt.cfg`）：`test.mmap_mt.rounds = 8`；
2. 验收档：把 `rounds` 改为 `200` 后执行 `scripts/build_image.sh`（或临时配置
   `scripts/build_image.sh --mmap-mt-cfg /abs/path/rounds200.cfg`，再切回默认重打包）；
3. blob 由 `boot_cfg_blob_builder` 生成到 `var/mmap_mt.cfg.blob`，打包路径
   `/tests/mmap_mt.cfg.blob`；测试程序经 VFS `openat/fstat/read` 读完 blob，
   先校验 `header.file_bytes == 实际文件长度`，再交给 `blob_praser` 校验
   magic/checksum/排序/记录并 `find()` 取键；任何缺失/损坏/越界都明确 FAIL。

### 8.3 wrapper 用法

```text
dev_tools/kshell-ci/run-mmap-mt.sh [--boots N] [--fast] [--timeout SEC]
                                [--work DIR] [--expect-rounds N]
```

- 默认 `--boots 5`、`--fast`=单 boot；每次调用 `run-script.sh --mode kvm
  --smp 8 --script /scripts/mmap_mt_smoke.txt --echo UART --review NONE
  --finish NONE`，CPU 模型固定由 `run-script.sh` 选 `-cpu host,+invtsc`；
- 归档 `bootN.serial`、`bootN.qemu.log`、`bootN.run-script.log` 到 `--work`
  （默认 `out/mmap-mt/run-<时间戳>`）；成功后会回收 1GiB ESP 副本，失败保留现场；
- 断言：无 PANIC / `MMAP_MT_FAIL` / `UMMAP_MT_FAIL`；`##SCRIPT_DONE##
  status=OK failed=0 unknown=0 parse_err=0`；主程序 START/ALL_OK、ROUND 次数
  == rounds、termination exited status=0、reaped exit=0；三个 kill ARMED +
  fault vec=14(PF) status=142 + reaped exit=142；tlbstat 单快照：
  `shootdown_total>0`、`last_target_mask != 0` 且 `& ~0x3f == 0`、
  核 6/7 handled/miss 严格 0、目标核 0..5 handled>0（rounds>=6 时逐核）。
- 对 `uexec` stdout 的 512B 分块插入的 `\r\n[NOTICE] ` 记录前缀做归一化，
  避免用户行被切在 marker 中间。

### 8.4 实测结果（本机 8 核 KVM，固定 `-cpu host,+invtsc`）

- `scripts/build_image.sh`：成功（g++ / Ninja / build/kernel + userland）；
  FPU 检查 `dev_tools/fpu-vector-check/check.sh`：命中 0 条。
- 宿主单测：`run_abi_layout` 191 pass、`run_vfs_host` 342 pass、
  `run_tmpfs_host` 3129 pass、`run_cpu_mask_util` 43 pass、`run_text_cfg`
  97291 pass，全 fail=0（未改解析器，回归确认）。
- TCG 冒烟：`dev_tools/tcg-trace/tcg-trace.sh --stop-on '##KSH_READY##'` →
  `RESULT=KSHELL REASON=MATCH`。
- bring-up 档（rounds=8）：wrapper `--boots 5 --expect-rounds 8` **5/5 PASS**；
  每次串口证据：`MMAP_MT_ALL_OK` + `termination kind=exited status=0` +
  `reaped exit=0`；三个 kill 均 `kind=fault vec=14(PF) ... status=142` +
  `reaped exit=142`；tlbstat 例：`shootdown_total=78 last_target_mask=0x3d`，
  `utlb_cpu0..5 handled>0 miss=0`，`utlb_cpu6/7 handled=0 miss=0`。
- 验收档（rounds=200）：单 boot `--fast --expect-rounds 200` **PASS**，串口证据：
  `shootdown_total=1038 last_target_mask=0x3b`，
  `handled0..5=[838,868,865,873,873,873]`，`handled6/7=0/0`，`miss=0`，
  主程序 ALL_OK、3 kill fault142；另一次 200 轮单 boot 在此前基础上也通过。
- 既有回归（8 核 KVM）：`vfs_mmap_smoke.txt` `status=OK failed=0`（包含
  `UMMAP_ALL_OK` 与 5 个 kill fault142）；`mt_aff_smoke.txt` `status=OK
  failed=0`（2 次 `MT_AFF_ALL_OK`）。

### 8.5 遗留风险 / 未完成项（如实报告）

1. **20 次 × 200 轮连续 boot 尚未稳定全绿**：本轮反复压测中除通过若干次
   （单次 200 轮 PASS、连续 11 次 200 轮中前 11 次 PASS 等）外，多次在不同
   boot 偶发**内核 panic**（不是测试断言 FAIL）：
   - `shift_addresSpace` 收到落在 kernel text 内的 AS 指针（`cr2` 指向 text；
     已加 `f7302197` 防御早停，仍属 task/uctx 内存损坏症状）；
   - `ListIntrusive<task>::unlink_node`（ready_queue 节点链指针被写成 text 地址）；
   - `fpu::switch_in` `xrstor` #GP（即使把测试二进制改为 GPR-only、零向量指令后
     仍在一次 200 轮压测出现，说明不是测试程序 FPU 使用本身）；
   - 一次 `user_context fault without a valid process (vec=14)`，用户 RIP
     `0x500047b50`（疑似任务上下文损坏）。
   这些 panic 均保存在对应 work 目录 serial（按 §5 不入 kernel 仓），指向
   SMP 调度/任务生命周期/内存一致性方向的潜在内核缺陷，超出本测试交付范围，
   需后续独立定位修复；当前 wrapper 会如实 FAIL，未伪造通过。
2. 测试侧为降低与判据无关的噪声：setup 预触达共享页、A3 按票号串行重读、
   kill 主线程 join 后原地等待组终止；每核仍以自身 TLB/PTE 判断 stale，
   wrong-kernel 灵敏度保持不变。
3. `shift_addresSpace` 的防御不变量与 futex `timer_cancel_sync` 重试已分别
   独立 commit；内核 20×200 修复未完成前，默认回归不应纳入本 wrapper。
4. 本机 `var/boot.cfg` 为既有本地覆盖（与 `configs/boot.cfg.default` 不同，
   构建脚本会 warn）；`var/initramfs_config.json` 与 `configs/initramfs_config.json`
   保持同步（`var/` 被 gitignore，不入库）。
