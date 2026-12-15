# 单进程多线程 file-backed mmap + 跨核 TLB shootdown / 精准点名 IPI 测试设计草案

> 草案 — 2026-12-15
> **这是 draft，不是契约；只是测试与前置机制的设计构思，不是施工授权。**
> 未过编译 / 未过测试 / 未冷却；设计方一句话即可覆盖。
> 本轮只做设计，不写内核/用户态测试代码，不提交 git。
>
> 定位：面向 0.2.2 文件背衬 mmap（`MAP_PRIVATE` / `MAP_SHARED`）在
> **单进程多线程（共享同一 `AddressSpace`）**下的并发验收，以及
> **用户态 AddressSpace 的精准点名 TLB shootdown IPI**（含 8 核 KVM
> 多轮混沌复现）测试设计。放置于 `Docs/SparrowOS_user_call/` 的理由：
> 这是用户可见 mmap/UABI 语义在 0.1 线程与 0.2.2 文件映射上的验收设计，
> 与 `futex_pc_acceptance_draft.md`、`vfs_0.2.2_tmpfs_mmap.md` 同属一类。
>
> 上游/权威（只引用、不覆盖）：
> - `Docs/CONSTITUTION.md`（§1 构建、§3.3 锁、§7 git/仓库分工、§8 验证入口、§9 版本纪律）
> - `Docs/LockDiscipline.md`（锁序、`AddressSpace::lock` / `host.lock` / `vm.lock` / `i_rwsem` / `threads_lock`）
> - `Docs/SparrowOS_user_call/vfs_0.2.2_tmpfs_mmap.md`（0.2.2 实现事实、§5.6/§5.7 判绿记录、R-07 边界）
> - `Docs/SparrowOS_user_call/spawn_thread_process_draft.md`、`futex_0_1_draft.md`、
>   `futex_pc_acceptance_draft.md`、`user_terminate_signal_draft.md`
> - `Docs/SparrowOS_user_call/uabi_versioning_draft.md`（新增调用的 patch/minor 纪律）
> - `Docs/MemoryManagement/TLB-shootdown-v4-IPI-RPC规范.md`、
>   `TLB_shootdown_PCID_model_implementation.md`、`swap_design_draft.md` §6/§12
> - `Docs/MemoryManagement/MMU压测落地设计.md`（T-stale / T-shootdown 判据先例）
>
> 代码真值（以仓库 HEAD `838caceb` 为准）：
> `src/include/memory/AddresSpace.h`、`src/memory/arch/x86_64/AddresSpace*.cpp`、
> `src/ummu/ummu.cpp`、`src/fs/tmpfs/pages.cpp`、`src/user/syscall.cpp`、
> `src/user/ummu_fault_default.cpp`、`src/arch/x86_64/Interrupts/exceptions_handler.cpp`、
> `src/user/group_terminate.cpp`、`src/user/process_create.cpp`、`src/user/uexec.cpp`、
> `src/scheduler/{user_task.cpp,user_process.cpp,process_teardown.cpp,per_processor_scheduler.cpp}`、
> `src/arch/x86_64/Interrupts/x86_vecs_deliver_mgr.cpp`、
> `Tools/kshell-ci/run-script.sh`、`Tools/kvm-run/kvm-run.sh`。

---

## 0. 一句话结论

- 需求里的“同一个区间被 `MAP_PRIVATE` 3 次 + `MAP_SHARED` 3 次”在 Linux VA
  语义下**不能是同一个虚拟地址**（VMA 不可重叠，且当前 `mmap` 拒绝 `MAP_FIXED`）；
  应落实为**同一个 fd 的同一文件偏移区间被映射到 6 个互不重叠的独立 VA**。
- 推荐拓扑：**6 个独立 VA（3 private + 3 shared）+ 6 个工作线程各持一个映射作为
  主映射**；共享 VA 在全线程热点阶段被多核同时访问，用来制造真正的
  **同 AS、跨核、基于同一物理页的陈旧 TLB 观测点**。
- **当前内核没有任何用户态跨核 TLB shootdown 接线**：
  `invalidate_low_half_range` / `protect_low_half_range` 只在调用者本核做
  `invlpg`（当前 AS）或 `INVPCID type 3` / `CR4.PGE` 整刷（本地非当前 AS）；
  `utlb_invalidate` / `utlb_invalidate_ipis` 与 `tlb_holding_bitmap` 是**有实现但
  无调用者**的遗留件。单进程多线程同 AS 跑在多个核上时，同 AS 兄弟线程的远端 TLB
  不会被失效 —— 这是本次测试的头号“先红”点。
- **精准点名 IPI** 需要先补内核最小机制（per-AS 活跃/持有 CPU 集合、代际/切换
  竞态协议、远端失效 handler、ACK、锁与 IF=1 约束、AS 拆除清理 PCID 缓存），
  测试侧需要**可观测的 per-CPU 计数/目标掩码**才能区分“精准点名”与“广播/整刷”；
  单靠用户态功能和时延只能证明“有效”，不能严格证明“精准”。
- 另有一条硬事实影响测试拓扑：**ring3 致命 fault 当前触发整组终止**
  （`user_fault_kill` → `group_terminate_main` → `do_group_terminate`），
  所以 EOF/truncate 越界、RO 写保护 fault、munmap 后访问等 **kill 类用例必须
  拆成独立 `uexec` 进程条目**，不能和 6 个正常工作线程混在同一进程里。

---

## 1. 当前代码已有事实（考古真值）

> 本节只写“现在代码是什么样”，不把设计目标混进来。后面 §2/§3 才写目标与缺口。

### 1.1 单进程多线程与 AddressSpace 共享

| 事实 | 代码依据 |
|---|---|
| 线程原语 `thread_spawn`：nr `0x1020`、class 1 SHADOW；参数为 `sparrow_thread_ctx*` + flags（`SPAWN_DETACHED=0x1`、`SPAWN_IMMEDIATE=0x2`） | `src/include/abi/usercall_abi.h`；`src/user/syscall.cpp::do_thread_spawn` |
| `thread_spawn` 只校验 `rip/rsp/fs/gs/clear_child_tid` 的用户低半区合法性，**不**分配用户栈（由用户态 `mmap` 提供）；内核为每线程分配 `uctx` + 独立 `priv_stack` | `do_thread_spawn`；`user_task.cpp` |
| 新线程 `u->as = p->as`、`u->proc = p`；创建成功后在 `threads_lock` 内 `p->as->add_ref()` 并 `u->as_ref_held=true` | `do_thread_spawn` |
| `thread_spawn`（2026-12-15 起）`sparrow_thread_ctx.cpu_mask` 写入 `task::affinity`；mask==0 初始落点保持 CPU0，非 0 取掩码内当前核/最低置位核；kshell `uexec --mt_cpu_mask 0x<hex>` 指定主线程掩码 | `do_thread_spawn` 末段；`user/uexec.cpp`；`thread_cpu_mask_getcpu_draft.md` §2/§3 |
| 调度器允许跨核迁移：`sched()` 的 `try_take` 在本核队列空时遍历其它 CPU 的 `ready_queue` 偷取任务；`task_allows_cpu` 对 `affinity==0` 恒真；任务被调度到时更新 `belonged_processor_id=self_cpu` | `src/scheduler/per_processor_scheduler.cpp` |
| `task::affinity`（u64 掩码，0 = 无约束）**存在且调度器强制检查**；但只有内核创建路径（`creat_kthread` / `creat_user_process`）能写入，**当前没有用户态 affinity syscall，也没有运行期修改入口**（注释明确“本跳不做运行期 setaffinity”） | `src/include/Scheduler/task.h`；`src/include/Scheduler/kthread_abi.h`；`user_task.cpp:199`；`kthread_interfaces.cpp`；`sched_kshell_commands.cpp` 的 `affinity_stress` |
| 每个线程持有 AS 引用：`user_task_init` 给 leader `add_ref`（0→1），`thread_spawn` 再加；`do_thread_exit` 释放本线程引用；`release_user_process` 遍历线程链兜底 `put_ref`，并检查 `ref_count()==0` 才 `delete p->as` | `user_task.cpp`；`syscall.cpp::do_thread_exit`；`process_teardown.cpp` |
| 线程退出语义（`exit(60)`）：本线程置 zombie、`thread_count` 原子递减，最后一个线程才把 `process` 置 zombie；退出前若有 `clear_child_tid` 则写 0 + `futex_wake` | `syscall.cpp::do_thread_exit` |
| 收尸（`uexec` → `release_user_process`）：等待链上所有 task 的 `sched_owner_cpu(q) < 0`（已离核），再逐个 `zombie→dead`，最后 `process_release_resources` | `user_process.cpp`；`process_teardown.cpp` |
| 任务切换点：`per_processor_scheduler::sched()` 在切到用户任务前调用 `shift_addresSpace(to_run->uctx->as)`（非用户切 `gKernelSpace`）；真正 publish/换帧在每核提交栈 `sched_commit_publish`；FPU/TLS 在换人点切 | `per_processor_scheduler.cpp`；`AddresSpace.cpp::shift_addresSpace` |
| 当前“AS 活跃核”只有 `AddressSpace::tlb_holding_bitmap`：在 `shift_addresSpace` 加载/缓存命中时 `tlb_on_set()`，PCID 槽被 LRU 逐出时 `invpcid type=1` + `tlb_on_clear()`；语义是 **PCID 缓存持有（cached 或 online）**，不是“正在运行”，且只在加载/逐出时更新 | `AddresSpace.cpp`；`AddresSpace.h`；`TLB_shootdown_PCID_model_implementation.md` |
| **生命周期缺口（代码事实）**：`release_user_process` 只等 task 离核，不清各核 `gs->pcid_complex.entries[1..5]` 中指向该 AS 的条目，也不对其它核做 TLB/PCID 失效；`process_teardown` 直接 `delete p->as` 并释放页表页。CPU 上缓存的 PCID TLB 条目与 `entries[].addrSpace` 指针可在 AS 销毁后悬空；后续该核加载 >5 个 AS 触发 LRU 逐出时会 `victim_as->tlb_on_clear()` 访问已释放对象 | `user_process.cpp`；`process_teardown.cpp`；`AddresSpace.cpp:~370` |
| 现有线程验收：`uthreads_smoke`、`uthreads_smoke_5x`、`uthreads_avx2_stress`、`ufutex_smoke`、`upc_futex`；`futex_pc_acceptance_draft.md` 有 KVM/TCG 8 核 `upc_futex` 记录（built-in frontend=4，`run-script.sh --mode kvm --smp 8`） | `userland/0.1/apps/`；`scripts/kshell/`；`futex_pc_acceptance_draft.md` §10 |

### 1.2 0.2.2 file-backed mmap 现有语义

| 事实 | 代码依据 |
|---|---|
| `MAP_PRIVATE` 文件映射背后是每映射独立的 `private_file_t`（懒播种、写不回源 inode）；`MAP_SHARED` 直接绑 `&src_inode->host` 的 inode 页缓存 | `syscall.cpp::mmap_install`；`vfs/private_file.cpp`；`vfs/inode_host.cpp`；`vfs_0.2.2_tmpfs_mmap.md` §5.6 |
| 同一 inode 的多个 `MAP_SHARED` 映射共享同一 `content_tree.pages` chunk；`host.rmap` 记录所有 binding | `vfs_0.2.2_tmpfs_mmap.md` §5.6 |
| `MAP_PRIVATE` 映射之间以及和源文件互不共享：私有映射已播种页不随源 `write` / `truncate` / `punch` 变化（R-02 明示版本边界：`private_file_t` 无 source→private 反查链）；未触页首次缺页时读源当前内容 | `vfs_0.2.2_tmpfs_mmap.md` R-02；`private_file.cpp` |
| `truncate` 缩小 / `fallocate(PUNCH_HOLE|KEEP_SIZE)`：先改 `i_size`，再 `ummu_host_unmap_range(&ino->host, ...)` 反查 host.rmap 上**所有 binding**（因此包含所有 `MAP_SHARED` 映射），清对应 PTE + TLB 失效 + 扣 `chunk.map_count`，最后才释放/零化帧 | `fs/tmpfs/pages.cpp::tmpfs_truncate` / `punch_hole`；`ummu.cpp::ummu_host_unmap_range` |
| `munmap` 整段/部分：split interval 后在 vm 锁外 `ummu_interval_unmap_range` 清 PTE + TLB 失效，再出表/解绑/teardown sweep | `syscall.cpp::do_munmap`；`ummu.cpp::ummu_interval_unmap_range` |
| `mprotect` 文件背衬：split 改 interval->prot，放 vm 锁后调 `AddressSpace::protect_low_half_range` 改已驻留 PTE 权限位并本地 invlpg | `syscall.cpp::do_mprotect`；`AddresSpace_lowhalf.cpp::protect_low_half_range` |
| `mmap` 拒绝 `MAP_SHARED|MAP_ANONYMOUS`（`-EOPNOTSUPP`）和 `MAP_FIXED`（`-EOPNOTSUPP`）；`mmap(NULL, ...)` 由 `process_vm_table::alloc_available_space` 选不重叠 VA | `src/user/mmap_validate.h`；`syscall.cpp::mmap_check/mmap_reserve_va` |
| `mmap` / `ftruncate` / `fallocate` 当前在 class 1 SHADOW 表（priv_stack、**IF=1**）；`mprotect` / `munmap` / `brk` / `thread_spawn` 仍在 **int-227 直通路径（IF=0、每核 RSP0 栈）** | `syscall.cpp::SHADOW_TABLE` 与 `user_syscall_shadow_try` 注释；`user_syscall_dispatch` |
| 0.2.2 用户态验收 `ummap_file` 覆盖单线程 private/shared 非 kill 全项；kill 类各自独立进程（`ummap_*_kill`），判据 `termination kind=fault vec=14 status=142`；§5.7 明确**跨 AS/多核 IPI shootdown 未做** | `userland/0.1/apps/ummap_file/main.cpp`；`scripts/kshell/vfs_mmap_smoke.txt`；`vfs_0.2.2_tmpfs_mmap.md` §5.7 |

### 1.3 TLB 失效与 AddressSpace 代码现状（关键缺口）

`invalidate_low_half_range(vpn, npages)`（`AddresSpace_lowhalf.cpp:899`）：

1. 校验范围后读**本核** CR3，比较 `align_down(cr3,4K) == pml4_phybase`。
2. 若相等（`is_current=true`）：持 `AddressSpace::lock` 写锁，**只在本核**逐页 `invlpg`。
3. 否则（非当前 AS）：调用 `flush_other_context_tlb()`，**仍只在本核**执行
   `INVPCID type=3`（all-context）或关中断清/恢复 `CR4.PGE`（无 INVPCID 兜底）。

`protect_low_half_range(vpn, npages, access)`（同文件:962）：

- 在 `AddressSpace::lock` 写锁内逐页原地改 PTE；
- 若本核 CR3 是该 AS，逐页本地 `invlpg`；否则锁外本地 `flush_other_context_tlb()`。
- 注释写“INVPCID type 2”，实现调用的 `flush_other_context_tlb()` 实际是 type 3（注释漂移，以代码为准）。

调用链事实：

- `ummu_interval_unmap_range` / `ummu_host_unmap_range` 的 `unmap_pte_segment_run`
  先 `disable_low_half_vm_interval` 清 PTE，再调 `as->invalidate_low_half_range(vpn, seg)`；
  **每段只对调用者本核做失效，没有任何远端核动作**。
- `do_munmap` 与 `do_mprotect` 在 IF=0 直通路径；`ummu_host_unmap_range`
  （truncate/punch）从 `ftruncate`/`fallocate` shadow（IF=1）进入，且持有
  `i_rwsem`（写独占）；`process_teardown` 从 kshell 线程（IF=1）进入。
- **单进程多线程同 AS 的核心问题**：任意线程执行 `munmap`/`mprotect`/`truncate`/`punch`
  时，它自己所在核 CR3 就是该 AS，于是 `is_current=true`，只做本核 `invlpg`；
  其它核上正在运行同一 AS、同一 VA 的兄弟线程 TLB 完全不失效。非当前 AS 分支也只是
  在调用者本核做整刷，刷错核且粒度是 all-context。

遗留的“按 AS 精准点名”代码（**目前无调用者**）：

- `AddressSpace::tlb_holding_bitmap`（`AddresSpace.h:220`，4096 bits，按 CPU 置位） +
  `tlb_on_set/clear` + `shift_addresSpace` PCID 槽管理。
- `utlb_invalidate(uspace_tlb_shutdown_infopak*)`（`AddresSpace.cpp:395`）：目标核执行，
  扫描本核 PCID entries[1..5] 找 `target_space`，按 `pak->tlb_pak` 逐页 `INVPCID type=0`，
  返回 1 online / 2 cached / 3 未命中。
- `utlb_invalidate_ipis(pak)`（同文件:430）：快照 `tlb_holding_bitmap`，本核直调后，
  对其余位循环 `returnable_ipi_send(utlb_invalidate)`，50ms deadline 超时 panic。
- 事实核查：`grep` 全仓只有上述定义/声明，**没有任何调用点**（`invalidate_low_half_range`、
  `protect_low_half_range`、`ummu*.cpp`、`tmpfs/pages.cpp` 均未调用）。
- 遗留件的已知问题（不能直接当“已可用”）：`utlb_invalidate` 无 CPUID 能力门直接执行
  `invpcid`（TCG `-cpu max` 无该指令会 `#UD`）；只扫描 slots 1..5；
  `shift_addresSpace` LRU 逐出同样无条件执行 `invpcid type=1`；
  `tlb_holding_bitmap` 语义是 PCID 缓存占用而非“正在运行该 AS”；
  发送端在 `utlb_invalidate_ipis` 里以阻塞 RPC 等回执，且没有与 AS 切换/销毁的
  并发协议；50ms 超时直接 panic。
- 相关平台事实：`processor_baseline.inc` 已置 `CR4.PCIDE`（bit17）；用户 AS 使用
  PCID 1..5 的每核 LRU 缓存；`shift_addresSpace` 切到用户 AS 时若命中缓存只换 CR3
  不清 TLB，若新分配槽则对旧 victim 的 PCID 做 invpcid type=1。
- IPI 传输事实：`returnable_ipi_send` / `fly_ipi_send` 基于 per-CPU 16B
  `local_ipi_complex` 槽 + `IPI_RETURNABLE(253)` / `IPI_RUNAWAY(254)`；
  **硬断言调用入口 IF=1**（`ipi_rpc_context_assert`），等待段用 `enable_interrupt_guard`
  保持 IF=1；单次 RPC 100ms 超时；busy 返回 2；handler 应无锁/无分配/不等待（v4 R1–R7）。
  内核态 TLB 已有 `broadcast_invalidate_tlb`（`out_surfaces.cpp`，走
  `remote_invalidate_seg` + returnable IPI）——那是 **kernel VA / PCID 0 的全局广播**，
  不是用户 AS 的定点失效。

### 1.4 用户 fault 与终止语义（直接影响测试隔离）

- ring3 #PF raw 入口 `exceptions_handler.cpp::page_fault_handler` 中
  `classify_ring3_pf`：
  - **P=1 一律不可懒补页**，按 errcode 给 tag：`PF-cow` / `PF-wronly` / `PF-ifetch` /
    `PF-prot` / `PF-rsvd` → `user_fault_kill`。
  - P=0 时若 VMA 全无权限、无绑定、三振（同 (cr2,rip) >3 次）→ kill；否则进 priv shadow
    `ummu_fault_default`（取页/映射失败也 `ummu_fault_kill_current`）。
- `user_fault_kill` / `user_fault_kill_from_uctx` 均走：
  `user_prepare_group_terminate_redirect` → `group_terminate_main` →
  `do_group_terminate`：向同组所有线程广播 `SIGNAL_TERMINATE`，**整组终止**；
  发起者写进程 termination（`kind=fault`, `vector=14`，status=128+vec=142）。
  （`user_fault.cpp` 顶部旧注释仍写“T1 线程级结算”，与实际调用路径不一致，以代码路径为准。）
- `exit_group(231)` 与 fatal fault 共用 `do_group_terminate`；`exit(60)` 才是线程级退出。
- 因此测试里**任何“预期触发致命 fault”的线程都必须独占一个进程**，否则会杀死同进程
  正常线程，污染其他测试结果。

### 1.5 KVM/TCG 运行链现状

| 工具 | 现状事实 |
|---|---|
| `Tools/kshell-ci/run-script.sh` | `--mode tcg|kvm`、`--script /scripts/xxx.txt`、`--smp N`、`--timeout SEC`、`--work DIR`、`--tag NAME`、`--echo UART|NONE|DBGCON|SCREEN`、`--review ...`、`--finish NONE|RESET`；默认 tcg `-cpu max`，kvm `-enable-kvm -cpu host,+invtsc`；固定 `-m 4096`；ESP/initramfs 都复制到 `$WORK`，不改 `VMresources/efi_partion.img`；判绿看串口 `##SCRIPT_DONE## status=OK failed=0 unknown=0 parse_err=0`（注意：**只看这个不够**，`uexec` 收尸返回成功不代表用户进程 exit=0，宿主必须解析用户输出/退出码/termination）；产物 `$WORK/<tag>.serial`、`$WORK/<tag>.qemu.log`。 |
| `Tools/kvm-run/kvm-run.sh` | 单次 KVM 抓取器，默认 `--smp 6`，`-accel kvm -cpu host,+invtsc`，需 patched QEMU（ioport80 魔法断点）+ QMP；会直接 `stage_esp` 写共享 `VMresources/efi_partion.img`（不是隔离副本）；适合异常 vmcore/ring 打捞，不适合常规可重复 8 核回归。 |
| `Tools/tcg-trace/tcg-trace.sh` | TCG `-cpu max,+x2apic`，默认 `SMP=6`；适合复现竞态/无 INVPCID 回退；同样会写共享 ESP；慢。 |
| `VMtest.sh` | 硬编码 `-smp 6`、`-cpu max,+x2apic`，KVM 路径需 `sudo`，非 CI 入口。 |
| 8 核先例 | `futex_pc_acceptance_draft.md` §10：`run-script.sh --mode kvm --script /scripts/futex_pc_x5.txt --smp 8 --review NONE --work ...`，TCG/KVM 8 核均通过。 |
| 内核 CPU 数上限 | `MAX_PROCESSORS_COUNT=64`；`task::affinity` 是 u64，调度侧 `n>64` fail-fast。8 核完全在支持范围。 |
| 用户输出通道 | 当前 `uexec` 在收尸后把 `/stdout.txt`、`/stderr.txt` 内容用 `out.print(NOTICE, "%s", buf)` 原样重放到 kshell 切片（不再是旧的 hex desc 格式）；脚本前端 `kshell.script.echo=UART` 时这些行进串口文件；默认 `review=UART` 会在结尾再倒一遍大日志，回归宜 `--echo UART --review NONE`。 |

### 1.6 用户态注入接口与现有脚本约束

- `user_runtime.h` 已提供 `user_mmap/munmap/mprotect/nanosleep/write/openat/read/close/lseek/fstat/pread/pwrite/ftruncate/fallocate/statfs/unlink/...`；`user_thread.h` 提供 `user_thread_spawn`；`user_futex.h` 提供 `user_futex_wait/wake`。
- `uexec <path> <timeout_us>` **没有 argv/环境变量传递**（初始栈形状/auxv 尚未落地）；测试程序的轮数/种子只能编译期常量、从 `/rdtsc` 派生，或读取打包进 initramfs 的固定文件（本轮不建议为此造 UABI）。
- SCRIPT 前端语法：一行一条命令，不支持变量/分支/循环/引号/续行。
- `futex_wait` 是 64 位字、8 字节对齐；`clear_child_tid` 退出 join 需要 8 字节对齐 u64。

---

## 2. 测试目标、拓扑与判据设计

### 2.1 “同一区间 private×3 + shared×3”的拓扑选择

需求原文：“同一个区间，被 mmap_private 3 次，同时又被 mmap_shared 3 次”。

事实约束：

- Linux/本内核 VMA 不允许重叠；本内核 `mmap` 只支持 `addr=nullptr` 分配空洞，`MAP_FIXED` 返回 `-EOPNOTSUPP`。
- 因此**同一 VA 同时挂 6 个映射不可实现**；“同一个区间”应理解为**同一个 fd 的同一文件偏移区间 `[0, L)`**，被独立映射到 6 个不同的 VA。

候选拓扑：

| 拓扑 | 形状 | 优点 | 缺点 |
|---|---|---|---|
| **T-A（推荐）** | 6 个映射 ↔ 6 个工作线程：`P0,P1,P2`（MAP_PRIVATE）分别由 T0/T1/T2 主用，`S0,S1,S2`（MAP_SHARED）分别由 T3/T4/T5 主用；6 个 VA 互不重叠，全部映射同一 fd 的同一 offset/length | 精确对应“private×3 + shared×3 + 6 线程”；每线程有明确主映射职责；shared 映射都指向同一 inode host，truncate/punch 的 host-wide 失效天然命中多个线程 VA | 单线程对“自己独占的 VA”做 munmap/mprotect 不会让别的线程同 VA 命中；跨核失效要靠共享文件操作或让其它线程也访问该共享 VA 来制造 |
| **T-B** | 3 对线程，每线程同时持有 private+shared 各一块（共 6 个或 12 个映射），另设读取者 | 每线程同时覆盖两类语义 | 需要 12 映射（超出原文 6）或减少独立 owner；职责不够单一，bookkeeping 更复杂 |

**推荐 T-A**，并在 T-A 上叠加“跨核热点”规则：

- 每个线程的**主映射**只由自己做 owner 级操作（private 私有写、mprotect、部分 munmap/重映射等）。
- **所有工作线程都允许读取 `S0,S1,S2`**（同一进程同一 AS，这是合法的共享内存访问），
  在跨核 TLB 阶段由 6 个线程同时访问同一批 shared VA 的同一页，制造“同一 AS 在多核
  同时持有该页 TLB”的现场；由一个轮值 mutator 对文件执行 `truncate`/`punch`/`mprotect`
  打在其中一个 shared VA 上。
- private×3 的隔离判定：三个 private 映射互相独立、且写不回源文件；任一线程私有写后，
  其它 private 映射与 `pread(fd)` 读到的仍是原值/各自私有值。

> 说明：原文“同一个区间被 mmap_private 3 次”在 T-A 里就是同一文件 offset/length 被
> 3 个独立 `MAP_PRIVATE` 映射到 3 个 VA；3 个 `private_file_t` 各自独立，不共享私有页，
> 这是 0.2.2 已落地语义（`mmap_install` 为每次 private mmap 创建新 `private_file_t`）。

### 2.2 测试要覆盖的行为清单

分三层，**层间解耦以保证先绿/先红清晰**：

**L1 — 数据语义与线程生命周期（不依赖跨核 shootdown）**

1. 6 映射建立：同一 fd、同 offset/length，3 private + 3 shared 均成功、页对齐、VA 两两不重叠。
2. private 语义：各 P 初始读到文件 pattern；写自己的 P 后本映射可见；其它 P 和源文件
   `pread` 不变；源 `write` 后已播种私有页不变；私有映射间互不可见。
3. shared 语义：S3/S4/S5 任一写，其他 shared 映射及 `pread` 可见；写 shared 不扩展 `i_size`。
4. 文件操作与映射：`truncate` 保留页、`punch` 洞读 0（在 i_size 内）、`mprotect` R↔RW、
   部分 `munmap` 后其余页保留、`close/unlink` 后映射存活（至少单线程阶段回归）。
5. 6 线程创建/运行/退出/收尸：`clear_child_tid` join、线程级 `exit(60)`、最后线程退出后
   进程 zombie、`uexec` reaped、无 PANIC/无泄漏。

**L2 — 跨核 TLB 正确性（非致命路径 + 独立 kill 路径）**

1. **非致命、可重复的 stale-TLB 主判据：shared 映射 + `PUNCH_HOLE`（在 `i_size` 内）**
   - 所有线程先在多核上读共享页 V（暖 TLB），然后停手/屏障；
   - mutator 执行 `fallocate(fd, PUNCH_HOLE|KEEP_SIZE, V*4096, 4096)`；
   - mutator 立即写/分配足够的 tmpfs 页（可另建文件写 32 页 0xA5/pattern，或直接写
     本文件其它页）迫使被释放的物理帧被 FPA 复用；
   - 释放在屏障上的读者线程，重新读 S0/S1/S2 的页 V：
     - **正确**（有跨核 shootdown）：PTE 已撤且远端 TLB 已失效 → 重新缺页，按
       `punch_hole` 语义在 `off < i_size` 懒分配零页 → 读到全 0；
     - **错误**（当前仅本核 invlpg）：远端核 TLB 仍指向旧物理帧 → 可能读到旧 pattern A
       或复用帧的新 pattern B → 打印 `MMAP_MT_FAIL stale_punch ...`。
   - 该路径**不会触发致命 fault**（P=0、VMA/绑定存在、off < i_size，懒缺页可恢复），
     可作为 6 线程主程序里的核心循环。
2. **跨核 mprotect R→RW 权限 stale 判据（主程序内安全做法：屏障隔离写）**
   - 共享页 M 先 `mprotect(PROT_READ)`（此时无写者）；
   - 所有线程读 M 暖 TLB；
   - 屏障；仅 mutator 执行 `mprotect(M, PROT_READ|PROT_WRITE)`；
   - mprotect 返回后屏障；各线程写自己在该页的独占字节并读回：
     - **正确**：远端 TLB 被失效/刷新 → 新 PTE 是 RW → 写成功；
     - **错误**：远端 TLB 仍缓存旧 R 权限 → 写触发 P=1 #PF（`PF-wronly`）→
       `user_fault_kill` 整组终止（测试表现为未打印 ALL_OK、串口出现 USER-FAULT/PF-wronly）。
   - 注意：不能在 mprotect 进行中并发写（正确内核也可能在 syscall 完成前的窗口里看到
     R PTE 而合法 fault kill 整组）；必须用屏障让“读暖页 → mprotect → 写”串行分段。
3. **跨核 `munmap` / `mprotect RW→R` / `truncate` 缩小的致命判据（独立 kill 进程）**
   - 因为正确内核下这些操作后访问会触发致命 fault 整组终止，全部拆成独立 `uexec` 条目：
     - `mmap_mt_trunc_kill`：读者线程暖 TLB 后，mutator `ftruncate` 小于页 V，随后
       读者访问旧 VA 页 V → 期望整组 `kind=fault vec=14 status=142`；
       **错误（无 shootdown）**：读者可能经旧 TLB 继续读旧/复用帧，不 fault，进程正常
       结束或打印 stale fail → 宿主判红。
     - `mmap_mt_mprotect_kill`：共享页 RW 暖 TLB 后，mutator mprotect R；屏障后原写线程
       写 → 正确 kernel 期望 #PF（present=1, PF-wronly）→ 组终止 fault vec=14；
       错误 kernel（旧 TLB 仍 RW）写成功 → 打印 FAIL/正常退出 → 宿主判红。
     - `mmap_mt_munmap_kill`：读者暖 TLB 后，mutator 对同一 shared VA 做部分/整段 munmap；
       读者访问 → 正确 kernel 无 VMA → #PF kill (fault vec=14)；错误 kernel 旧 TLB 仍
       可读 → 不 fault/打印 FAIL。
   - 每个 kill 进程必须先打印 `<NAME>_ARMED`，并**绝不打印 ALL_OK**；宿主断言：
     `[uexec] termination tid=... kind=fault vec=14(PF) ... status=142` 且
     `reaped ... exit=142`，且无 `MMAP_MT_FAIL`（该标记表示“旧 TLB 让错误访问通过了”）。

**L3 — 用户态 AddressSpace 精准点名 `ipi_shutdown`**

见 §2.3。L3 既需要功能正确性，也需要内核观测证据；没有观测证据时只能作为
“正确性通过 + 间接证据”，不得伪装成严格证明。

### 2.3 精准点名 `ipi_shutdown` 的验收设计

#### a) 现状定位（据实）

- 当前代码**既不是 broadcast，也不是真正 targeted**：
  - 同 AS 多核场景走的是 `is_current=true` 分支 → **只在本核 invlpg**，远端核
    根本不发 IPI；
  - 非当前 AS 场景走本核 `INVPCID type 3` / `CR4.PGE` all-context，**仍在本核**；
  - 遗留 `utlb_invalidate_ipis` 有 targeted 形状但未接线、无能力门、无并发/生命周期协议。
- 因此在测试路线图上，**必须先红**：
  - 跨核 punch stale 测试在 8 核 KVM 下应当失败（读到旧/复用数据）——“当前无跨核
    shootdown”的直接证明；
  - 精准点名测试在基础设施补齐前无法给出“目标核=1/2、无关核=0”的计数证据，
    应显式标 `BLOCKED/INCONCLUSIVE`，不做假绿。

#### b) 补齐 targeted shootdown 后如何验收“精准点名”

需要的语义：对一个 `AddressSpace* as` 的 `[va, va+len)` 失效请求：

1. 本核若持有/缓存该 AS，做本地失效（能按 VA/PCID 精确则精确）；
2. 只向 `as` 的活跃/持有 CPU 集合中的**其它 CPU** 发送定向 IPI；不在集合中的 CPU
   不得收到该 AS 的失效 IPI；
3. 所有目标核完成远端失效并回执后，才允许释放被 unmap 的物理帧（ACK 前提，见
   `swap_design_draft.md` §6/§12 同样结论：fire-and-forget 不可接受）；
4. 目标核 handler 不得依赖发送方持有的锁，不得长时间阻塞。

可观测设计（建议，最终是否进生产由设计方拍板，见 §6）：

- **per-CPU TLB shootdown 专用计数**：在 dedicated handler 内原子自增，不和通用
  `out_int_count[253]` 混用（后者还包含 `timer_cancel_sync`、调度 RPC 等其它
  returnable IPI，无法区分）。最小字段：
  - `utlb_ipi_handled[cpu]`（该 CPU 执行过多少次数用户 AS TLB 失效 IPI handler）；
  - 可选 `utlb_ipi_miss[cpu]`（handler 在该 CPU 未找到目标 AS/PCID 的空操作次数）；
  - 全局/按 AS 的 `utlb_shootdown_total`、`last_target_mask`（64-bit）、
    `last_range_pages`、`last_epoch`（最后发出的目标集合/范围；用于宿主对照）。
- **只读 kshell 查询命令**（建议 `tlbstat`，SAFE/WARNING 视设计方）：
  打印每核 `utlb_ipi_handled`、累计 shootdown 次数、最后一次目标掩码/页数；
  可加 `reset` 子命令（测试脚本在 `uexec` 前后各取一次 delta）。
  现有 `out_int_count` 只能看通用向量总计数，不足以证明“只打目标核”。
- 这些字段有明确消费者（宿主断言脚本 + kshell `tlbstat`），不违反“无消费者不预埋”；
  但 `last_target_mask` 这类诊断字段是否进生产还是只在测试/调试构建存在，需设计方拍板。

验收判定（理想矩阵）：

| 观察 | 期望 |
|---|---|
| 功能正确性 | 跨核 punch/mprotect/truncate/munmap 全部正确（§2.2 L2） |
| 目标核计数 delta | 等于本次 shootdown 目标集合中除本核外的核数（每个目标核 handler 计数 +1/次；多次操作按次数累加） |
| 非目标核计数 delta | **严格为 0**（使用专用 handler 计数，不受调度 IPI 干扰） |
| 目标掩码 | kshell `tlbstat` 记录的 `last_target_mask` 仅包含真正持有该 AS 的核；当只让线程跑在核 0/1、屏蔽核 4..7 时不包含 4..7 |
| 无关核不受干扰 | 作为辅助证据：非目标核上的长循环/时间戳计数不应因该 shootdown 出现 IPI（主证据仍是每核 handler 计数严格 0） |
| 负对照（灵敏度） | 临时把实现改成 broadcast/all-context（或跳过 shootdown）时，上述精准断言/功能断言必须变红——否则测试无灵敏度 |

**间接证据局限（必须写进报告）**：

- 没有硬件性能计数器/PMU 时，时延、进度快慢只能作为辅助，不能单独证明“没有误伤”；
  调度迁移、中断、缓存噪声都能造成时延抖动。
- 每核 handler 计数能证明“handler 在哪些 CPU 执行”，但依赖内核计数器实现正确且
  专用（不被其它 IPI 混计）；它是软件自报，不是硬件级 proof。
- 若所有 8 个核都曾加载过该 AS（PCID 缓存或运行过），目标的“活跃集合”本来就可能是
  全 8 核，此时“targeted”与“broadcast”在目标集合上不可区分。要真正证明精准，
  必须制造**确定不会加载该 AS 的非目标核**（见 §3.4 的 affinity/隔离问题）。
- 计数器读的原子性：handler 在 IF=0 叶子上下文递增，建议 `__atomic_add_fetch`
  按 CPU 独占槽（无跨核共享拥堵）；shooter 的快照/最后掩码写需要与读取方约定
  seqlock 或双缓冲/原子发布，避免撕裂。计数不清零而是取 delta 更稳。

---

## 3. 内核缺口与前置依赖清单（设计，不写代码）

### 3.1 单进程多线程 AS 生命周期（补齐前测试能暴露的问题）

1. **PCID 缓存 / AS 销毁**：`release_user_process` 等所有 task 离核后直接
   `delete p->as`，但各核 `pcid_complex.entries[1..5]` 可能仍有指向它的条目，
   TLB 也可能仍有该 AS 的缓存条目（PCID 1..5）。在重复 `uexec`/多进程同 boot 场景下，
   这会在后续某次 PCID LRU 逐出时 `victim_as->tlb_on_clear()` 解引用已释放内存，
   或让新 AS 复用页表帧后命中旧 TLB。需要在 AS 销毁前对持有该 AS 的核做定向
   清理（或强制逐出/失效），并清空 per-CPU PCID 槽中的悬空 `addrSpace` 指针。
2. **AS 活跃核跟踪**：`tlb_holding_bitmap` 当前只由 `shift_addresSpace` 维护，
   且语义是“PCID 缓存占用”。用于 shootdown 目标集合时需明确：
   - 若按“可能有 TLB 条目”口径，则 cached（已切走但 PCID 槽保留）的核也必须命中，
     否则切回该 AS 时会命中陈旧条目；
   - 若按“当前 CR3 = AS”口径，则必须在每次切走/切回与 PCID 槽淘汰时精确更新，
     并配合 epoch 处理切换竞态。
   建议明确成 per-AS `active_or_cached_cpu_mask` + epoch（见 §3.3）。
3. **线程退出/收尸与 AS 引用**：现有 `u_ctx_t::as_ref_held` / `threads_lock` /
   `process_release_resources` 结构基本完整；测试要验证 6 线程分别/同时退出、
   last-thread 置 zombie、reap 后 `ref_count==0` 且无 PCID 残留。

### 3.2 跨核 TLB 缺口（精确到符号）

- `AddressSpace::invalidate_low_half_range`（`AddresSpace_lowhalf.cpp:899`）与
  `protect_low_half_range`（:962）：
  - 当前 AS 分支只在本地 `invlpg`；
  - 非当前 AS 分支只在本地 `flush_other_context_tlb`（all-context）；
  - 两者都没有读取/广播到其它核，也没有使用遗留的 `utlb_invalidate_ipis`。
- 调用方上下文差异：
  - `do_munmap`、`do_mprotect` 在 **IF=0 int-227 直通路径**；
  - `do_ftruncate` / `do_fallocate` 在 IF=1 shadow，且持 `i_rwsem` 写独占；
  - `process_teardown` 在 kshell 线程 IF=1；
  - `ummu_interval_unmap_range` / `ummu_host_unmap_range` 的 `unmap_pte_segment_run`
    逐 PD 段调 `invalidate_low_half_range`，目前无批量、无远端 ACK。
- `returnable_ipi_send` 的 v4 约束：入口必须 IF=1、不得持任何 IF=0 自旋锁；
  handler 必须叶子（无锁/无分配/不等待）。当前 `AddressSpace::lock` 是自旋读写锁
  （latch `cli`），若在持锁期间调 RPC 会违反 IF=1 断言且破坏锁语义；因此
  “清 PTE/改 prot + TLB 失效”必须重新分成可在锁外发 IPI 的协议阶段。
- 影响：任何单进程多线程在多核上运行、并由任一核执行 `munmap/mprotect/truncate/punch`
  修改共享 AS 的 PTE 时，兄弟核的旧 TLB 都可能继续：
  - 读写已释放/被复用的物理帧（破坏数据隔离、隐私、数据一致，甚至踩内核页表帧）；
  - 保留旧权限（R→RW 升级后无故 #PF 杀整组；RW→R 降级后仍可写）；
  - 在 truncate 缩小后继续访问已释放帧而不触发 #PF kill。
- 0.2.2 文档 R-07 已明确列出“单核/当前 AS invlpg + 非当前 AS INVPCID/CR4.PGE 兜底”，
  并注明跨 AS IPI shootdown 未做；本次测试把这个缺口从“单地址空间内多线程”角度正式暴露。

### 3.3 实现精准点名 shootdown 的最小机制（概念设计，不写代码）

1. **per-AS 目标集合 + 代际**
   - 每个 `AddressSpace` 持有原子位图 `active_cpu_mask`（可扩展现有
     `tlb_holding_bitmap`/新增字段；8 核场景 64-bit 足够，但代码按
     `MAX_PROCESSORS_COUNT` 分字更稳）与 `tlb_epoch`。
   - `shift_addresSpace` 在加载/缓存命中该 AS 时（在 CR3 写之前或受保护的临界区）
     置位并检查 `tlb_epoch`：若本核缓存的 PCID TLB 版本落后于 AS epoch，先对本核
     该 PCID 做 `INVPCID type 1`（或能力兜底）再加载，保证“迟到加载者”不会拿到过期条目。
   - PCID 槽逐出时清 `active_cpu_mask` 对应位（在对本核做 invpcid 之后），并清
     `entries[slot].addrSpace`。
   - epoch 递增与 PTE 修改之间的顺序需明确内存序（建议在 AS 锁内修改 PTE 并
     release-store 递增 epoch，加载侧 acquire 读 epoch + 位图置位；或使用
     per-AS shootdown 锁串行化 PTE 修改与切换检查）。
2. **失效协议（以范围为单位批量，不逐页发 IPI）**
   - 在 AS 锁内：写 PTE / 改 prot / 收集范围；递增 `tlb_epoch`；记录/快照目标掩码；
     释放 AS 锁（不能在持 IF=0 锁时发 IPI）。
   - 本核：若当前 CR3 是本 AS 按范围 `invlpg`；否则按该 AS 在本核 PCID 槽做
     `INVPCID type 0`（精确 VA+PCID）或 `type 1`/all-context 兜底。本核处理完后再发远端。
   - 远端：对快照掩码中除本核外的每个 CPU，用 `returnable_ipi_send`（或一个固定
     低延迟 dedicated IPI 向量）发送“失效 AS 的 VA 范围”请求；handler：
     - 找到本核 PCID 槽中该 AS：
       - 若该 PCID 正是当前 CR3：按 VA 范围 `invlpg`（大范围分块，单次 handler
         有界，避免阻塞中断过久）；或直接 `INVPCID type 1` 清该 PCID（取舍由设计方定，
         测试可接受整 AS 清但要能证明只清目标 AS）；
       - 若在 cached 槽：`INVPCID type 0`（逐 VA+PCID）或 `type 1`（整 PCID）；
     - 若本核已无该 AS 槽（已逐出）：空操作返回并计数 `miss`；
     - handler 全程 IF=0、无锁、无分配、不等待（v4 R5）。
   - 若实现只支持 `INVPCID type 0` 且 CPU 无 INVPCID（TCG / `-cpu host,-invpcid`）：
     需设计明确的兜底（在目标核上 `invlpg` 仅对当前 CR3 有效，cached 槽无法逐 VA
     精确清；退化为目标核 all-context `CR4.PGE` 或 reload CR3；这仍然是“只打目标核”，
     但粒度不是全机广播）。**不能**保留“无 INVPCID 直接 #UD”。
   - ACK：`returnable_ipi_send` 的 slot 完成天然提供单核 ACK；发送方循环处理 BUSY
     （每轮重试 + 重 kick，v4 R6），全部目标 ACK 后才返回给上层放行物理帧释放。
     超时策略沿用现有框架（deadline + panic 或可恢复错误）需设计方拍板。
3. **竞态清单（必须在实现评审里逐条回答）**
   - **迟到切换**：PTE 已改/已发 IPI 后，另一核才 `shift_addresSpace` 到该 AS；
     epoch 检查必须在加载 CR3 之前发现落后并清该 PCID，或加载后立刻补 flush；
   - **切换中**：某核正在切出/切入该 AS，位图与 epoch 的读写顺序不能丢目标；
   - **并行 shootdown**：两个线程同时修改同一 AS 的不同区间/同一区间：
     需要 per-AS shootdown 串行化（睡眠锁/自旋+重试/epoch 合并均可）避免 IPI
     互相抢占 slot 造成 BUSY 饥饿或漏 flush；
   - **与 #PF 补页并发**：一核缺页 map 页（`enable_low_half_vm_interval`）同时另一核
     unmap/truncate 该页；`vm.lock`/`host.lock`/`AS.lock` 的现有两级释放顺序不能破坏，
     且补页成功后的 PTE 不能被已发出的旧 shootdown 误清（epoch/范围匹配）；
   - **锁序与 IF=1**：不得持 `AddressSpace::lock` / `host.lock` / `vm.lock` / 任何
     `*_interrupt_about_guard` 调 `returnable_ipi_send`；`i_rwsem` 是睡眠锁，若保持
     持有需确认 IPI handler 不取 `i_rwsem`/任意 VFS 锁（handler 必须完全不解锁序链）；
   - **IF=0 调用者**：`mprotect`/`munmap` 目前在 int-227 直通 IF=0，不能直接调 v4 RPC；
     需把这两个 syscall 迁到 SHADOW_TABLE（IF=1 priv_stack）或保证失效 RPC 在可切换
     IF=1 的线程上下文执行；迁移会带来可抢占/睡眠语义变化，需单独评审；
   - **AS 销毁**：`release_user_process` 在 `delete p->as` 前必须清掉所有核的 PCID
     槽/TLB 中该 AS（定向 shootdown 或逐核清理），并确保不再有核使用该 `pml4_phybase`；
     同时清理 `active_cpu_mask` 与遗留位图；
   - **地址范围拆分**：`unmap_pte_segment_run` 当前按 512 PTE 段逐段发失效；新实现
     应把连续范围合并为一次带 `[vpn, npages)` 的 shootdown，减少 IPI 次数并避免
     handler 超时；
   - **能力门**：有/无 INVPCID、PCIDE、2MB/1GB（当前用户映射只用 4K）路径的差异。

### 3.4 线程 pin/affinity 能力现状与测试影响

- **现状（2026-12-15 起已补创建期约束）**：`task::affinity` 字段与调度器
  enforcement 已存在（`task_allows_cpu`、`try_take` 拒绝非法核、`task_pick_cpu`
  按掩码选核）；用户 `thread_spawn` 现通过 `sparrow_thread_ctx.cpu_mask` 写
  `task::affinity`，kshell `uexec` 现支持 `--mt_cpu_mask 0x<hex>` 指定主线程掩码；
  取当前核走 `IA32_TSC_AUX` + `user_cpu_id()`。仍不支持运行期 setaffinity
  （`kthread_abi.h` 口径不变）。
- **对测试的硬影响**：
  - 6 个线程初始全排 CPU0，靠调度器偷取分散；8 核下大概率铺到多核，但**不保证**
    哪些核、也不保证某个核从未加载该 AS。
  - 要严格验证“精准点名、不误伤无关核”，必须有至少一个**确定不持有该 AS 的非目标核**；
    否则目标掩码可能就是全 8 核，targeted 与 broadcast 不可区分。
- **候选方案（需设计方拍板，不自行实现）**：
  - **A. 用户态运行期 `sched_setaffinity` 类新调用**（patch 级新 nr，class 1 SHADOW；
    按 `uabi_versioning_draft.md` 只追加不复用；需要内核安全地原子改 `task::affinity`，
    调度器读侧当前假定只读，必须补同步/注释与 LockDiscipline 评估）。最通用，
    但扩大了 UABI 面。
  - **B. 创建期约束**：给 `thread_spawn` 增加 affinity（会改 `sparrow_thread_ctx`
    布局或追加新字段/新 flag+新调用；结构体布局是 ABI，需按版本纪律评估）；
    或让 `thread_spawn` 继承 leader 的 `p->leader->affinity`，并给 kshell `uexec`
    增加测试用 affinity 参数/新 kshell 命令（不改用户 UABI，只改内核测试入口；
    `process_create` 已有 `pkg.affinity` 接线）。这能实现“整个进程 pin 到核 0..3，
    核 4..7 一定不加载该 AS”，足以验证 precision。
  - **C. 不改接口，纯靠 8 核调度铺开**：接受目标掩码可能覆盖全部核；precision
    断言在“目标掩码=全核”时标记 `INCONCLUSIVE`，不伪造通过；只做功能正确性 +
    “目标是位图的一个子集时其余核计数为 0”的弱断言。可行但证据力弱、结果不稳定。
  - **D. 多进程/内核线程负对照**：等 0.4 多进程后，用第二个进程在非目标核上跑
    独立 AS 做负对照；当前单进程范围内不把第二进程当主矩阵（且 `uexec` 是同步
    命令，并发启动第二个用户进程当前没有用户可见原语）。
- **推荐**：先与设计方确认 B（最小、不动用户 ABI）或 A（长期正确 API）；在未拍板前，
  矩阵中把 precision 精度项标 `INCOMING/BLOCKED`，功能正确性项照跑。
- **2026-12-15 更新**：设计方已拍板并落地创建期约束（方案 B 的变体）：
  `thread_spawn` 的 `sparrow_thread_ctx` 追加 `cpu_mask`，kshell `uexec`
  支持 `--mt_cpu_mask 0x<hex>` 指定主线程掩码；取当前核改走 `IA32_TSC_AUX` +
  用户态 `user_cpu_id()`（RDPID/RDTSCP），**未新增 getcpu syscall**。实现与
  验收见 `thread_cpu_mask_getcpu_draft.md` 与 8 核 KVM `mt_aff_smoke` 记录。
  运行期 `sched_setaffinity` / TLB shootdown 本体仍不在本笔。

### 3.5 8 核 KVM 运行链前置

- 当前 `run-script.sh` 支持 `--mode kvm --smp 8 --script ... --work ... --echo UART
  --review NONE`，用 stock QEMU + `-cpu host,+invtsc` + 4 GiB；已由 futex 验收证明
  可跑 8 核。它目前缺：`--cpu` 覆盖（测试无 INVPCID 两档需要 `host,+invtsc,-invpcid`
  或 TCG `-cpu max`）、`--mem` 可选覆盖、批量独立 boot/归档/超时汇总 wrapper、
  专用断言脚本（按 `MMAP_MT_*` markers 和 termination/reaped 行判绿）。
- 新测试 wrapper 设计（仅设计，不写代码）：
  `Tools/kshell-ci/run-mmap-mt.sh`（或扩展现有脚本）接口建议：
  - `--mode kvm|tcg`（默认 kvm；KVM 前置检查 `/dev/kvm` 可读写 + `QEMU_BIN` 可运行）；
  - `--smp 8`（强制校验必须=8 才是主矩阵；其他值报错或标非验收）；
  - `--cpu 'host,+invtsc'` / `'host,+invtsc,-invpcid'` / `max`（透传/扩展 run-script）；
  - `--rounds N`：**注意当前用户程序无 argv**，建议首版以编译期常量矩阵或宿主
    循环 `uexec`/boot 实现；等初始栈/auxv 后再开放程序参数；
  - `--boots B`：独立 QEMU 启动次数（每次 fresh workdir，fresh ESP/initramfs 副本）；
  - `--seed MODE`：`random`（记录每 boot 打印的 seed）或 `fixed`（编译期 seed 复现）；
  - `--out-dir DIR`：归档 `boot-XX/{serial,qemu.log,verdict.txt,seed}` 与汇总
    `summary.tsv`；失败 boot 全部保留，不覆盖；
  - `--timeout`：单 boot 墙钟超时；超时/挂死标 FAIL/HANG 并保留 serial；
  - 每个 boot 调 `run-script.sh --work <boot_dir>/work --tag boot --echo UART
    --review NONE --mode ... --smp 8 --script /scripts/mmap_mt.txt --timeout ...`，
    然后宿主解析 `<work>/boot.serial`：`##SCRIPT_DONE##` 仅作为内核脚本完成锚点，
    还必须断言用户程序 markers / `[uexec] reaped ... exit=0` / 期望 fault kill 条目，
    并检查无 `PANIC`、无意外 `USER-FAULT`；最后汇总 PASS/FAIL/INCONCLUSIVE 计数。
- KVM CPU 档位：`-cpu host,+invtsc` 是内核 TSC 硬要求（`tsc_regist` 要求
  invariant TSC + TSC-deadline）；是否带 INVPCID 取决于宿主 CPU 与 QEMU 透传；
  无 INVPCID 档用 `host,+invtsc,-invpcid`（保留 invtsc）或 TCG `-cpu max`
  （`vfs_0.2.2_tmpfs_mmap.md` §5.7 记录 TCG `-cpu max` 不暴露 INVPCID）。

---

## 4. 详细测试方案

### 4.1 新程序与脚本清单（建议命名）

| 名称 | 类型 | 职责 | 判据锚点 |
|---|---|---|---|
| `userland/0.1/apps/mmap_mt/main.cpp` → `/tests/mmap_mt` | 主非致命程序 | 6 线程 + 6 映射（3 private + 3 shared）+ 语义/跨核 punch/mprotect/remap 循环 + 线程 join/收尾对账 | `MMAP_MT_START` / `MMAP_MT_HEARTBEAT` / `MMAP_MT_SUMMARY` / `MMAP_MT_ALL_OK`；失败 `MMAP_MT_FAIL` + exit=5 |
| `mmap_mt_trunc_kill` | 独立 kill 程序 | 跨核 truncate 缩小后旧 VA 访问，期望整组 #PF kill | `MMAP_MT_TRUNC_ARMED` + `termination kind=fault vec=14 status=142` + `reaped exit=142`；无 ALL_OK |
| `mmap_mt_mprotect_kill` | 独立 kill 程序 | 跨核 mprotect RW→R 后原写线程写，期望 #PF kill | `MMAP_MT_MPROT_ARMED` + fault vec=14 status=142 |
| `mmap_mt_munmap_kill` | 独立 kill 程序 | 跨核 munmap 后读者访问，期望 #PF kill | `MMAP_MT_MUNMAP_ARMED` + fault vec=14 status=142 |
| `scripts/kshell/mmap_mt_smoke.txt` | SCRIPT | 单 boot 快速：meminfo → `uexec /tests/mmap_mt 30000000` → 3 个 kill 条目 → meminfo | `##SCRIPT_DONE## status=OK` + 宿主 markers |
| `scripts/kshell/mmap_mt_x5.txt` | SCRIPT | 同一 boot 连跑 5 次主程序 + meminfo 对账（泄漏收敛，参照 `uthreads_smoke_mem.txt`/`futex_pc_x5.txt`） | 5 次 ALL_OK，FPA/page-table 收敛，HEAP used 回落 |
| `Tools/kshell-ci/run-mmap-mt.sh` | 新 host wrapper（设计） | 多次独立 8 核 KVM boot、日志归档、marker/termination 断言汇总 | 汇总 `RESULT=PASS|FAIL` |

> 不修改已有 `userland/0.1/apps/ummap_file` 与既有 kill 程序；新测试独立 app，
> 通过 `userland/0.1/CMakeLists.txt`、`configs/initramfs_config.json` 后续接入（本轮不实现）。
> 注意 `var/initramfs_config.json` 是构建副本，不要手工改错文件。

### 4.2 主程序 `mmap_mt`：布局与线程

**文件与映射布局**

- 文件路径 `/mmap_mt.bin`（临时在 view 根），`openat(AT_FDCWD, path, O_CREAT|O_RDWR|O_TRUNC, 0644)`，保持一个 fd 全线程共用（同一进程 fd 表）。
- 文件内容：`PAGES = 16` 页 = 64 KiB，初值 `byte(seed, off)`（确定性伪随机），先 `pwrite` 写满；`i_size = 64 KiB`。
- 6 个映射全部 `user_mmap(nullptr, 16*4096, PROT_READ|PROT_WRITE, flags, fd, 0)`：
  - `P0,P1,P2`：`MAP_PRIVATE`；`S0,S1,S2`：`MAP_SHARED`；6 个 VA 记录到全局表，校验页对齐、两两不重叠。
  - 不依赖 `MAP_FIXED`（当前不支持）。
- 控制块：一个匿名 `MAP_PRIVATE|MAP_ANONYMOUS` 区域（例如 4 页），同进程线程天然共享；按 64B 对齐放置：
  - 每线程 `status`（错误码/失败阶段）、`phase_done`、`join_word[6]`（alignas(8) u64，初值 1，作 `clear_child_tid`）；
  - 全局 `round`, `barrier_gen`, `arrive_count`, `release_gen`, `seed_state`, `per_thread_errors`；
  - 所有跨线程同步用原子 + futex（8 字节对齐 u64）；短临界窗口用原子自旋，长等待用 `futex_wait` 带超时（例如 2 s）防死锁。
- 用户栈：每个 worker `user_mmap(nullptr, 64*1024, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0)`；`ctx.rsp = base + 64K - 16`（16B 对齐），`rip` 指向 asm trampoline，`rdi` 传线程索引，`clear_child_tid = &join_word[i]`，`flags = SPAWN_IMMEDIATE`（或 0，主程序可配置）。
- 线程数：6 worker（T0..T5）+ 主控线程（leader，负责建文件/映射/spawn/收尾，也可在跨核阶段参与协调；不计入 6 worker）。总可运行线程 7，留出至少 1 个核供“非目标核”矩阵。

**线程固定职责**

| 线程 | 主映射 | 常规职责 | 跨核阶段角色 |
|---|---|---|---|
| T0 | P0（private） | 私有读写隔离、源文件不受影响、P0 局部 mprotect R↔RW / 部分 munmap+remap | 读 S0..S2（暖 TLB / 校验） |
| T1 | P1（private） | 同 T0，独立私有值不与 P0/T0 共享 | 读 S0..S2 |
| T2 | P2（private） | 同 T0，验证源 `write`/`punch`/`truncate` 不改已播种私有页 | 读 S0..S2 |
| T3 | S0（shared） | shared 写/读一致（与 `pread`、S1/S2 交叉验证）、S0 局部 mprotect/munmap+remap | 按轮次轮值 mutator 或读者 |
| T4 | S1（shared） | 同 T3，写不同字节槽避免并发同字节竞争 | 轮值 |
| T5 | S2（shared） | 同 T3 | 轮值 |

- 主程序开始时打印 `MMAP_MT_START seed=0x... rounds=<n> pages=16`。
- 每轮（或每 N 轮）打印紧凑 heartbeat（如 `MMAP_MT_HEARTBEAT round=... ok_reads=... punch=...`），
  不要每字节打印以免串口/日志爆炸；失败立即可诊断。
- 收尾：主线程等 6 个 `join_word[i]` 经 `clear_child_tid` 变 0（futex wait 循环 + 超时），
  检查每个 worker 上报的错误计数为 0，调 `user_munmap` 6 个映射、`close(fd)`、`unlink(path)`，
  `statfs("/")` 与基线对比 `f_bfree/f_ffree`（注意 stdout 也占 tmpfs 页：打印应该放在
  statfs 对账之后，或像 `ummap_file` 一样先收集结果最后打印）；最后打印
  `MMAP_MT_SUMMARY ...` 和 `MMAP_MT_ALL_OK`，`user_exit_group(0)`。
  若有错误：打印 `MMAP_MT_FAIL <stage> round=%llu thread=%u seed=0x%llx`，
  `user_exit_group(5)`（或先汇总再一次退出）。

### 4.3 每轮操作序列（主程序非致命）

建议每轮结构（round = 0..R-1，R 编译期默认 200；smoke 可 20）：

1. **B0 全线程 barrier**：开始新轮。
2. **语义阶段（串行/分区，不产生未定义竞争）**：
   - 私有线程 T0..T2：
     - 读自己 P 的若干页（跨 16 页抽样/全页校验初值或自己上轮写入值）；
     - 写自己的独占 pattern 到指定页（每轮换页）；立刻读回校验；
     - `pread(fd, ...)` 抽样验证源文件未被私有写污染（注意：若同轮 shared 阶段会写文件，
       需区分“文件初始 pattern / 最新 shared 写 pattern”，建议把源文件校验放在 shared
       写之前或让 private 校验只针对未写区域；更干净：语义阶段先做 private 隔离校验，
       再做 shared 一致性写入）。
     - 读取另一个 private mapping 的对应位置，验证未看到自己的写（隔离）。
   - Shared 线程 T3..T5：
     - 每轮由指定 writer（轮转 `round % 3`）写自己的独占 byte slot（每页给每个线程
       保留独立 64B slot，避免同字节写竞争）；写后 barrier；其他线程从自己的 S VA 和
       `pread(fd, ...)` 读取同一 slot 验证一致；验证 `fstat.st_size` 不被映射写改变。
     - 每 K 轮（例如每 8 轮）在 shared 页上做一次“先写新 pattern，再 `mprotect(R)`，
       读校验，再 `mprotect(RW)`”的权限往返；这些操作在其它线程不动该页的屏障段内做。
3. **跨核 Punch 阶段（每轮都做，核心 stale-TLB 判据）**：
   - 选 victim page `V = 2 + (round % 8)`（保证 `V` 页在 `i_size` 内且不是控制页/栈）。
   - 确保 `S0,S1,S2` 的页 V 已驻留且内容为已知 pattern A：若上轮 punch 成零页，
     本阶段先由 mutator `pwrite` 或通过 shared 映射写回 pattern A 并让所有读者读一遍
     暖 TLB。
   - **暖 TLB 窗口**：6 个线程同时用 volatile 读循环读 S0/S1/S2 页 V（每线程读多页/多字节，
     `asm volatile("" ::: "memory")`），运行足够长（例如每线程 2000 次读或 TSC 校准的
     1-2 ms）；主/屏障确认至少读者已跑过。为了降低被抢占换出 TLB，此窗口可用忙等待
     原子屏障，避免线程睡眠。
   - 屏障 `PUNCH_PRE`：所有线程停止访问 V。
   - 轮值 mutator（例如 `T3 + round % 3` 或主线程按轮次）：调用
     `user_fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, V*4096, 4096)`；
     返回后立即用另一临时文件 `/mmap_mt_scratch`（或本文件未 mapped 区域，注意不要
     影响 V 页）写入足够多页（例如 32 页 pattern B = 0xA5^page），以极高概率让 FPA
     复用刚刚归还的帧（对照现有 `ummap_shared_trunc_reuse_kill` 的做法）；随后释放
     `release_gen`。
   - 读者重新读取 S0/S1/S2 页 V 的前若干字节：
     - 正确：**全 0**；
     - 错误：出现 pattern A 或 B → `MMAP_MT_FAIL stale_punch round=... thread=... value=...`（exit 5）。
     这里读者会触发合法懒缺页补零页；这也是“多线程并发同页 #PF”额外压力。
   - 下一轮开始前由 mutator 通过 `pwrite` 或 shared 映射把 V 页恢复为 pattern A（`i_size`
     不变；`pwrite` 走页缓存创建/写页）。
4. **跨核 mprotect R→RW 阶段（每轮或每 4 轮）**：
   - 选定共享页 M（例如页 1，避免与 punch 的 V 冲突）；若当前是 RW，先
     `mprotect(S0+M, PROT_READ)`（包括 S1/S2 同一文件 offset 的对应页也一起 R，或只用
     S0 做跨核目标页，其他线程读 S0+M 暖 TLB；注意 `mprotect` 只改对应 VA 的 PTE，
     同一 inode 页在其它 VA 的 PTE 权限独立，所以要让读者用同一个 VA S0+M 才测得
     该 VA 的跨核 shootdown）。推荐：**所有 6 线程都读/写同一个 shared VA S0+M**
     （同一 VA，不同 CPU 的 TLB 条目）：
     - 先 `mprotect(S0+M, PROT_READ)`；
     - 屏障后所有线程读但只读；暖 TLB；
     - 屏障；仅 mutator `mprotect(S0+M, PROT_READ|PROT_WRITE)`；
     - 返回后屏障；每个线程写自己独占字节（64B slot）并立即读回校验；
     - 正确应全部成功；错误旧 R TLB → P=1 #PF → 整组 fault 终止（宿主判红）。
   - 恢复该页权限 RW（如需下轮）。
5. **Owner 局部 MM 操作（每 4/8 轮，避开共享热点页）**：
   - 私有线程在自己的 P 映射上做 `mprotect` 单页 R→RW、部分 `munmap`（挖一页）后
     对该文件 offset 重新 `mmap` 到新 VA 并校验；不与其他线程访问同一 VA 并发。
   - Shared 线程在自己的 S 映射上做局部 `munmap`+remap（用独立文件区域/非 V 页），
     测试多核并发修改同一 AS 的页表（不同 VA）与 `map_count`/interval 记账不撕裂。
6. **每轮末尾 barrier**：汇总错误、更新 `round`。

- 选做：每 N 轮让一个线程 `nanosleep` 1ms/让出 CPU，制造调度迁移；但不要在暖 TLB→
  punch→验证窗口里睡眠（避免把 TLB 状态换掉降低复现率）。

### 4.4 独立 kill 程序形状

都以 `mmap_mt` 的文件/线程脚手架为模板（1 主 + 2~4 线程，共享 AS）：

- `mmap_mt_trunc_kill`：
  - 建 8 页文件并填 pattern；1 个 shared 映射 S；读者线程（至少 1，最好 2~3）在
    屏障前持续读页 V 暖 TLB；`printf MMAP_MT_TRUNC_ARMED`（用 `user_write`）；
  - 屏障后 mutator `user_ftruncate(fd, 4096)`（保留页 0，截掉页 V≥2）；随后写
    scratch 页迫使复用；屏障放开读者重读 V。
  - 正确：访问 off>=i_size 页 → `inode_host_chunk_load_or_found` 拒绝 →
    `ummu_fault_kill_current` → 组终止 `fault vec=14 status=142`，宿主看到
    `reaped exit=142`。错误（无远端 shootdown）：读者经旧 TLB 读到旧/复用数据，
    程序打印 `MMAP_MT_FAIL stale_trunc` 或自行退出 0 → 宿主判红。
  - 注意读者可能在 truncate 前看到旧值属于正常；判据只在 mutator 完成并屏障后的
    重读阶段；但也必须保证“正确 kernel 一定 kill”，所以读者打开后第一次访问 V 即触发，
    不要先做会打印 ALL_OK 的事。
- `mmap_mt_mprotect_kill`：同 VA S0+M 先 RW 暖 TLB（让写者所在核缓存 RW），屏障后
  mutator `mprotect(S0+M, PROT_READ)`，返回后释放写者写 M → 正确 kernel P=1
  `PF-wronly` kill 组（fault vec=14 status=142）；错误 kernel 旧 RW TLB 写成功 →
  `MMAP_MT_FAIL stale_mprotect`。注意 warm 阶段用“写者读一次”即可缓存 RW TLB；
  不要在 mprotect 期间写。
- `mmap_mt_munmap_kill`：读者暖 TLB S0+V；mutator `munmap(S0+V页)`（或整段 S0）；
  释放读者访问 V → 正确无 VMA #PF kill 组（fault vec=14 status=142）；错误旧 TLB
  读成功 → FAIL。
- 已存在的 `ummap_*_kill` 保持回归，不重复实现同类单线程用例。

### 4.5 混沌控制、复现与防误判

- **轮数/时间**：主程序编译期常量默认 `MT_ROUNDS=200`（每个 marker 阶段可配置 K）；
  smoke 构建可用 `MT_ROUNDS=20`。每轮含 3~6 次屏障 + 1 次 punch + 若干读取；
  KVM 8 核预计单次 uexec 数秒级，留 30 s uexec timeout（`uexec /tests/mmap_mt 30000000`）。
- **种子**：`seed = MT_SEED_BASE ^ rdtsc() ^ (pid?)`（pid 不可见；用 rdtsc 足够）；
  程序打印 seed；PRNG（xorshift64*）决定轮值 mutator、victim page、操作顺序、读取
  offset/长度。默认随机种子用于混沌复现；失败日志带 seed。固定复现：重编译时
  `-DMT_SEED=0x...` 或（若未来支持 argv/配置）从外部注入；host wrapper `--seed fixed`
  可调用固定 seed 构建（设计项）。
- **避免编译器优化掉读**：所有映射访问经 `volatile` 指针或在读后加
  `asm volatile("" ::: "memory")`；校验循环把读值异或/累加到 `volatile` sink；
  不要把整个循环优化成空。校验必须检查读到的完整字节/关键 sentinel，不只打印。
- **避免误用未就绪映射**：所有映射成功（返回值 >0 且页对齐）后才 spawn 线程；
  线程入口先等 setup barrier；任何初始化失败在 leader 打印 `MMAP_MT_FAIL setup_*`
  并 `exit_group(5)`，不要创建半就绪线程。
- **避免 barrier 假死**：futex 等待带 2s 超时；barrier 使用单调递增 generation +
  sense reversal，等待谓词不满足才 wait；超时线程置全局 abort 标志并
  `exit_group(5)`；host 有 qemu timeout 兜底。
- **防竞争导致的“假 PASS”**：
  - punch/mprotect stale 测试的暖 TLB 与屏障必须在**同一轮、同一 VA、同一页**上，
    读者读的是 mutator 修改的那个 VA（或该文件页在 shared host 上所有 binding 都被
    反查失效——punch/truncate 是 host-wide，可以读到 S0/S1/S2 任意 VA，但 mprotect/munmap
    只影响指定 VA，所以 mprotect/munmap 测试必须让读者读被操作的那个 VA）。
  - 记录每线程/每轮失败（不要只打印一次就覆盖）；`MMAP_MT_FAIL` 立即带轮/线程/
    victim page/读到值，方便定位是旧 A 还是复用 B。
  - 若线程数/核数定位导致所有线程恰好同核，stale 测试可能假绿；在 host 侧/内核
    观测侧检查“同轮至少两个不同 CPU 持有该 AS”（用 `tlbstat` 的 per-CPU 计数或
    affinity pin；未达成时本 boot 标 `INCONCLUSIVE`，不能算 PASS）。
- **不把 kill 混入主程序**：主程序所有访问都在合法映射且满足权限/EOF，不能出现
  预期 #PF kill；所有预期 kill 在独立 app/script 条目，按 `uexec` 收尸记录判。

### 4.6 判据、标记与日志

**成功定义（主程序）**

- 单 boot 脚本：`##SCRIPT_DONE## status=OK cmds=N failed=0 unknown=0 parse_err=0`；
- 串口/uexec dump 的 `/stdout.txt` 含且仅含一次 `MMAP_MT_ALL_OK`；
- `[uexec] reaped tid=... exit=0` 且 `[uexec] termination ... kind=exited status=0`；
- 无 `MMAP_MT_FAIL`、无 `USER-FAULT`（主程序条目内）、无 `PANIC`、无超时
  （`REASON` 是 DONE/MATCH，而非 TIMEOUT）；
- 汇总 `MMAP_MT_SUMMARY` 的 rounds/read_ops/punch_ops/protect_ops/unmap_ops 与配置一致；
- 每个 kill 条目：打印对应 `*_ARMED`，`uexec` 记录
  `termination kind=fault vec=14(PF) ... status=142` + `reaped exit=142`，
  且**没有** `MMAP_MT_FAIL`/`MMAP_MT_ALL_OK`（若出现说明旧 TLB 让错误访问通过）。

**失败定义**

任意一项：`MMAP_MT_FAIL`、exit != 0、kill 条目未按期望 fault 终止或出现 FAIL、
`PANIC`、`USER-FAULT`（非期望 kill 条目）、QEMU 超时/HANG、脚本 `failed>0`、
`memory/leak` 对账失败、`tlbstat` precision 断言失败（当启用 precision 主矩阵时）。

**日志捕获与归档**

- host wrapper 为每个独立 boot 保存 `<out-dir>/boot-XX/{serial.log,qemu.log,verdict.txt}`
  （以及失败时可选 vmcore/ring 若接 `kvm-run` 风格取证）；每份 serial 原样保留，
  汇总 `summary.tsv` 记录 boot、seed、rounds、PASS/FAIL/INCONCLUSIVE、原因、
  关键 marker 行 grep 结果、耗时。
- 程序打印尽量紧凑：启动行、每 10% 心跳、summ、成功/失败标志；避免逐轮刷屏导致
  `kshell` 内存日志仓 256KiB 上限淘汰关键行（`SCRIPT_FRONTEND_DRAFT` §2.4）。
  若每轮需要诊断，只在失败时打印详情。

### 4.7 8 核 KVM 运行矩阵与重复策略

**必须矩阵（主验收）**

| 维度 | 取值 | 判据 |
|---|---|---|
| 加速 | KVM（`-enable-kvm`） | 环境检查 `/dev/kvm`；宿主 CPU 满足 TSC 门（`host,+invtsc`） |
| 核数 | **`--smp 8`**（必须；非 8 仅作调试） | 串口脚本可打印/宿主确认；每轮 stale 测试需多核参与证据 |
| 内存 | 默认 4096 MiB（run-script 现有）；若压力页数增大再评估 `--mem 8192` | 不 OOM；tmpfs max_pages 足够 |
| CPU 型号档 1 | `host,+invtsc`（默认 KVM） | 记录 guest CPUID 是否含 INVPCID；有则走 INVPCID 路径 |
| CPU 型号档 2 | `host,+invtsc,-invpcid`（需 run-script 支持 `--cpu`）或 TCG `-cpu max` | 验证无 INVPCID 回退路径（须有明确能力门，不 #UD）；主验收仍以 KVM 8 核为准 |
| 脚本 | `/scripts/mmap_mt_smoke.txt`（单 boot 主程序 + kill 条目） + `/scripts/mmap_mt_x5.txt`（单 boot 重复 5 次，泄漏对账） | host marker 断言 + termination/reaped + meminfo 收敛 |
| 重复次数 | 冒烟：20 轮 × 5 次独立 boot；验收：200 轮 × ≥20 次独立 boot（可 soak 到 50 boot） | 记录每 boot PASS/FAIL，**任何一次 FAIL 即整体 FAIL**；成功率与失败样本保留 |
| fresh 环境 | 每次 boot 新 `$WORK`（run-script 自己复制 ESP/initramfs 副本；tmpfs 只在内存） | 不复用污染磁盘；若用 `kvm-run` 必须改成副本，不能用其默认写共享 ESP 路径 |

**结果解释**：当前无跨核 shootdown 时，8 核主程序的 punch/mprotect 轮次预期会红
（stale 读到 A/B 或误 kill）；不能因偶发单次通过就判绿，必须有多次独立 boot 的
失败复现率记录。

### 4.8 “先红后绿”切片与验收路线图

| 切片 | 内容 | 当前预期 | 何时可绿 |
|---|---|---|---|
| S0 | 单线程/单核（`--smp 1` 或串行化）6 映射语义、map_count/statfs 无泄漏 | **绿**（0.2.2 已存在基础） | 直接可做基线 |
| S1 | 6 线程 + 6 映射，L1 语义：private 隔离、shared 一致、join/退出收尸；**不含**跨核 stale 轮次 | **大概率绿**（但可能暴露并发锁/记账新 bug；需实测） | 补齐必要锁/并发缺陷后 |
| S2 | 8 核 + 跨核 punch stale（非致命）与跨核 mprotect R→RW | **红**（仅本核 invlpg，远端核旧 TLB） | 接入 per-AS 跨核 shootdown + 远端 handler/ACK 后 |
| S3 | kill 三类（truncate/mprotect/munmap）独立进程，8 核 | **红**（正确性依赖 S2；当前可能不 kill 或误通过） | S2 绿后按期望 fault 判绿 |
| S4 | precision：per-CPU handler 计数 + `last_target_mask` + 非目标核计数=0 + 负对照 | **BLOCKED/红**（无 targeted 接线、无观测接口、无 pin 隔离） | 内核 targeted 机制 + 观测接口 + affinity/隔离方案拍板后 |
| S5 | 8 核 KVM 多 boot 重复（200 轮 × 20 boot）+ 泄漏收敛 + 冷却 | **红**（直到 S2–S4 绿） | S2–S4 全绿且重复无回退后 |

切片原则：**先验证功能正确性（S0/S1/S2），再做 precision 观测（S4），最后做
多 boot 混沌矩阵（S5）**；S2/S3 红是需求缺口证据，不得靠放宽判据“变绿”。

---

## 5. 观测、取证与仓库分工（按宪法 §7.8）

### 5.1 仓库边界

- **kernel 仓（本文所在）**只放：测试契约/设计、代码、工程性说明、观测接口契约
  （若设计方批准加 kshell 只读命令/计数，其代码与文档在 kernel 仓）。
- **不往 kernel 仓放**：具体机器型号/CPU 型号/序列号/MAC/IP、KVM 实跑原始日志路径/
  日志内容、原始采样值、失败率统计表、实机寄存器 dump。实机实验报告与原始日志归档
  归 `real_mechain_test` 仓（KVM 自动化输出目录按现有脚本惯例放
  `SPARROW_DEBUG_STORE` 或 wrapper `--out-dir`，仅在设计文档里写相对接口/目录语义，
  不把本机实测数据写回 kernel 仓）。
- 测试程序/脚本本身在 kernel 仓（属于工程资产）；其运行产物（serial/summary/
  vmcore）不进 kernel 仓。

### 5.2 建议的最小内核观测集合（需设计方拍板）

按“无消费者不添加”原则，只为本次测试/诊断服务且明确消费者：

| 建议 | 消费者 | 性质/备注 |
|---|---|---|
| dedicated user-TLB shootdown handler 内每核 `utlb_ipi_handled[cpu]` 原子计数 | 宿主断言脚本经 kshell `tlbstat` 读取 delta | 标准 OS 统计，可论证生产合法；**不能**复用通用 `out_int_count[253]`（混计调度/定时器 RPC） |
| 可选 `utlb_ipi_miss[cpu]`（目标核已无该 AS/PCID） | 诊断/精度脚本 | 排查目标掩码过期/切换竞态 |
| 全局/AS `utlb_shootdown_total`、`last_target_mask`、`last_range_pages`、`last_epoch` | 宿主断言脚本/kernel 调试 | 属于诊断/测试可见性；建议至少 `last_target_mask` 允许证明精准；是否只在调试构建/测试配置暴露请设计方定 |
| kshell `tlbstat [reset]` 只读查询 | SCRIPT 前后快照 + 宿主解析 | 生产诊断命令 SAFE 级，不涉及写状态（reset 可只清统计）；需在 `Docs/kshell_v2` 命令表登记 |
| 测试故障注入/可调等待等 | 仅测试程序自身错误路径/超时 | 不新增内核字段；已有 `ummu_inject` 等不用于本设计 |

统计原则：handler 内的计数用每核独占字段原子加，锁自由、无分配、无打印；
发送端汇总字段注意并发发布（建议每 AS 用 seqlock/双槽/原子写，避免多线程同时
shootdown 时读撕裂）；所有统计字段在 `LockDiscipline.md` / 结构注释中标注单写者/
原子性。

---

## 6. 开放问题 / 需设计方拍板清单

1. **精准点名的观测接口是否进生产**：dedicated per-CPU handler 计数、全局/AS
   `last_target_mask`、`last_epoch`、kshell `tlbstat` 是否允许作为生产代码/命令存在？
   若否，是否做编译期测试开关（Debug/test build）？最小可接受集合是哪几项？
2. **线程 pin / affinity API**：是否新增用户可见 `sched_setaffinity`（新 nr，patch
   级 ABI 追加；需评估可变 affinity 的调度器同步与版本文档）；还是只在创建期
   让 `thread_spawn` 继承 leader 的 `task::affinity` 并给 `uexec`/kshell 增加测试用
   affinity 参数（不改用户 ABI）？这直接决定 S4 能否确定性地制造非目标核。
3. **非目标核负对照是否允许超出“单进程多线程”范围**：是否接受第二进程/内核
   kthread 作为无关 AS 负对照（当前单进程范围外且 `uexec` 同步、第二用户进程无
   用户可见创建原语）；还是只接受“pin 留空核 + 目标掩码计数”的方案？
4. **kill 类用例拆分口径**：确认 EOF/truncate/mprotect/munmap 致命 fault 必须独立
   `uexec` 条目（受当前 group_terminate 整组终止语义约束）；是否希望主程序里保留
   任何“预期 kill”入口（例如通过线程隔离/信号未来能力）还是全部独立进程？
5. **targeted shootdown 的最小语义与范围**：
   - 目标集合按“当前 CR3=AS”还是“PCID 缓存持有（含 cached）”计算？
   - 远端 handler 允许的粒度：逐 VA invlpg / INVPCID type 0（按 PCID+VA）/
     PCID type 1 / 无 INVPCID 时目标核 all-context 兜底——哪些接受？
   - 是否要求与 `AddressSpace::lock` 锁外分两阶段 + epoch；是否同意把
     `mprotect`/`munmap` 迁入 SHADOW_TABLE（IF=1）以调用可中断 RPC？
   - 超时/ACK 失败策略：panic（沿用现有 50ms/500ms）还是返回错误/重试？
6. **AS 销毁清理 PCID/TLB 的生命周期缺口是否纳入本轮前置**：`release_user_process`
   删除 AS 前是否必须定向清所有核 PCID 缓存/TLB（与重复 `uexec`/多 boot 泄漏相关）？
7. **测试运行参数注入方式**：当前无 argv/auxv，`--rounds/--seed` 是走编译期常量变体、
   还是暂时由多 boot/多 `uexec` 代替、还是等初始栈/auxv 落地？是否接受为测试在
   initramfs 放固定配置文件（由 app 读取）这种方式？
8. **8 核 KVM 矩阵资源与档位**：`host,+invtsc,-invpcid` 档是否必须作为门禁
   （还是 TCG `-cpu max` 仅辅助）？`run-script.sh` 是否允许加 `--cpu`/`--mem` 选项
   或由新 wrapper 复制一份启动逻辑？验收重复次数（如 200 轮 × 20 boot）是否合适？
9. **验收判据强度**：L3 precision 在非目标核无法确定保证时，是否接受标
   `INCONCLUSIVE` 而非 PASS；负对照（临时破坏 shootdown/改成 broadcast）是否作为
   必跑的测试灵敏度检查（可能需要在测试分支/patch 中做，需设计方同意流程）。

---

## 7. 附：关键代码符号索引（供实现者核对）

- 线程/AS：
  - `src/user/syscall.cpp::do_thread_spawn`、`do_thread_exit`、`do_exit_group`
  - `src/scheduler/user_task.cpp::user_task_init`、`user_task_launch`、`task_build_user_entry_frame`
  - `src/scheduler/user_process.cpp::release_user_process`
  - `src/scheduler/process_teardown.cpp::process_release_resources`
  - `src/scheduler/per_processor_scheduler.cpp::sched` / `sched_commit_publish` / `try_take`
  - `src/include/Scheduler/task.h::u_ctx_t`（`as_ref_held`）、`task::affinity`
- TLB / mm：
  - `src/memory/arch/x86_64/AddresSpace.cpp::shift_addresSpace`、`tlb_on_set/clear`、
    `utlb_invalidate`、`utlb_invalidate_ipis`（**dead code**）
  - `src/memory/arch/x86_64/AddresSpace_lowhalf.cpp::invalidate_low_half_range`、
    `protect_low_half_range`、`flush_other_context_tlb`、`cpu_has_invpcid`
  - `src/ummu/ummu.cpp::ummu_interval_unmap_range`、`ummu_host_unmap_range`、
    `unmap_pte_segment_run`
  - `src/fs/tmpfs/pages.cpp::tmpfs_truncate`、`punch_hole`、`unmap_host_pages`
- fault / 组终止：
  - `src/arch/x86_64/Interrupts/exceptions_handler.cpp::classify_ring3_pf`、`page_fault_handler`
  - `src/user/ummu_fault_default.cpp::ummu_fault_default`
  - `src/user/group_terminate.cpp::do_group_terminate`、`group_terminate_main`
- 调度 / IPI：
  - `src/arch/x86_64/Interrupts/x86_vecs_deliver_mgr.cpp::returnable_ipi_send`、
    `fly_ipi_send`、`send_resched_ipi`
  - `src/memory/out_surfaces.cpp::broadcast_invalidate_tlb`（**kernel VA 全局**，非用户 AS）
  - `src/include/arch/x86_64/Interrupt_system/fixed_interrupt_vectors.h`（向量 251/253/254）
- 工具：
  - `Tools/kshell-ci/run-script.sh`（stock QEMU，KVM/TCG，`--smp`）
  - `Tools/kshell-ci/uexec_assert.py`（注意：其文档/解析仍按旧 hex desc 格式，当前
    `uexec.cpp::dump_std_file` 已改用 `[uexec] stdout:` 纯文本重放；新测试需新增/更新
    断言脚本按新格式和 markers 判定）
  - `Tools/kvm-run/kvm-run.sh`（patched QEMU vmcore/ring 抓取，会写共享 ESP）
