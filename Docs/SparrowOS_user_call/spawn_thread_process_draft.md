# 线程创建原语（sparrow_thread_spawn）设计草案

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 草案 — 2026-12-10（重写：真正内核多线程提前到 0.1；exit 先做线程语义；exit_group 待信号系统）
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，随时可被设计方一句话覆盖。
> 决策上下文在 git log；本文件只写「当前讨论到哪」。
>
> 配套：`Docs/SparrowOS_user_call/direct_syscall_abi_draft.md`（直接系统调用层 ABI）
> 终止 / 信号骨架（exit_group / uthread_kill 的机制）：`Docs/SparrowOS_user_call/user_terminate_signal_draft.md`
> FPU：`Docs/SparrowOS_user_call/fpu_xstate_storage_draft.md`（§5.3/§5.4）、`fpu_0_1_0_roadmap_draft.md`
> TLS：`Docs/SparrowOS_user_call/tls_fs_gs_0_1_draft.md`
> 版本：`Docs/SparrowOS_user_call/uabi_versioning_draft.md`
>
> 本稿取代 2026-11-30 版的两处旧结论：
> 1. `thread_spawn` 不再等 **0.3**，作为 **0.1** 的能力代落地（设计方 2026-12-10 拍板）；
> 2. 不再假设「先单线程把 process 做圆，线程以后再说」——线程与进程模型**同一轮**改到位。

---

## 0. 本轮决策摘要（先看这张表）

| # | 决策 | 含义 |
|---|---|---|
| D1 | **真内核多线程** | 一个 `process` 持有 N 个 `task`，共享 `AddressSpace`；不再用 kthread / 协程假扮线程 |
| D2 | **0.1 世代** | FS/GS/FPU 均已解禁；`thread_ctx` **不含** FPU 字段，FPU 初态由内核负责（§4） |
| D3 | **FPU 首次触碰 = 架构复位态** | 不是「memset 0」：`FNINIT` + `MXCSR=0x1F80` + XMM/AVX 清零，复用既有模板（§4） |
| D4 | **exit(60) 先落地线程语义** | 只把**调用线程**置 zombie；退出码记在该线程；**最后一个线程退出**才宣布 `process` zombie（§7） |
| D5 | **exit_group(231) 走 terminate 骨架** | 单线程等价 `exit`；多线程向同组广播 terminate pending（机制见 `user_terminate_signal_draft.md`，§7.4）；完整 signal 仍属后续能力代 |
| D6 | **调用号 0x1020** | class 1 SHADOW；不借废弃号、不用超大号（§2） |
| D7 | **签名冻结** | `int sparrow_thread_spawn(const struct thread_ctx*, uint32_t flags)` 不变；只追加字段 |

---

## 1. 动机

设计方拍板：**既然要玩多线程，就一次把执行模型做对。**

原子创建（而非 `fork`/`clone` 语义拼盘）消掉两个原罪：

1. **`fork` + `execve` 之间的危险窗口**：子进程在 `execve` 成功前拥有父的完整内存与 fd。
2. **`fork` 必须 COW**：地址空间复制是 v1 最贵、最容易出并发 bug 的一块。

线程则不同：共享 AS、不复制内存。它真正贵的是 **per-thread 上下文**（FS/GS、FPU、内核栈）
与 **进程生命周期**（1:1 → 1:N、收尸、AS 引用计数）。这几块 0.1 已经具备一半（FPU/TLS
切换已落地），剩下的正是本稿要补的。

---

## 2. 原语与调用号

```c
// nr = 0x1020, class 1 SHADOW
int sparrow_thread_spawn(const struct thread_ctx* ctx, uint32_t flags);
```

- **旧进程原语**（`0x1021 sparrow_process_spawn`）本轮不动，仍按后面的能力代推进。
- `exit` / `exit_group` / `wait4` 沿用 Unix 编号（60 / 231 / 61），语义见 §7。
- 线程 join **不新增调用**：`clear_child_tid` + `futex(WAIT/WAKE)`，与 Linux 同构；
  futex 的落地时点见 §8、§11。

### 2.1 为什么是 `0x1020`，不是“超大号 / 废弃号转生”

- 私有段 `> 0x1000` 早已约定（`direct_syscall_abi_draft.md` §6 / 宪法 §9），本稿沿用。
- 版本纪律：`uabi_versioning_draft.md` §1.1「新调用只追加、编号不复用；废弃返回 `-ENOSYS`」。
  **借废弃号转生 = 破坏旧程序的 `-ENOSYS` 契约**，不可取。
- 超大号有实际代价：观测账本 `task_obs.nr_bitmap_printed_0_127` 全量覆盖 [0, OBS_NR_MAX)，对外只打印 [0,127] 子集
  （`src/user/uexec.cpp:274`），`sparrow_abi_version` 也按位图返回。号一大，位图直接失效。
- 结论：**`0x1020`，class 1 SHADOW**。class 选择理由：spawn 要分配内存、可能缺页、
  走内核线程阻塞原语，符合 SHADOW 边界（`direct_syscall_abi_draft.md` §4.2）。

---

## 3. `thread_ctx`：用户态 ABI 结构

### 3.1 为什么不暴露 `x64_standard_context_v2`

（保持旧结论）内部帧是 union（IDT/FRED 二选一）、带内核私有字段、缺 `fs_base/gs_base/
clear_child_tid`，且会随内部重构变成 ABI break。**定义稳定结构，内核翻译。**

### 3.2 结构定义（提案）

```c
struct thread_ctx {
    uint64_t rip;              // 必填，user canonical
    uint64_t rsp;              // 必填，user canonical 且落在已映射区
    uint64_t fs_base;          // TLS；0 合法；非 0 在 user 区
    uint64_t gs_base;          // 用户 GS base；0 合法；非 0 在 user 区（0.1 已支持）
    uint64_t clear_child_tid;  // 0 = 无；线程退出时清零 + futex 唤醒
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint32_t flags;            // SPAWN_DETACHED / SPAWN_IMMEDIATE（§3.7）
    uint32_t reserved;         // 必须 0
    uint64_t cpu_mask;         // 创建期 CPU 亲和掩码（偏移 168；0 = 不限制）
};
```

- **`cpu_mask`（2026-12-15 追加，`sizeof == 22 * 8 == 176 B`）**：位 i = 允许
  CPU i；`0` = 不限制、不继承 leader 掩码；只有 `[0, logical_processor_count)`
  位有意义，高位为 1 → `-EINVAL`（与 `creat_kthread` / `creat_user_process`
  同口径）。初次落点：mask==0 保持 CPU0；非 0 时当前核在掩码内用当前核，否则
  最低置位核（保证 `launch_pid ∈ affinity`）。直接改结构体大小，不做旧 168 B
  兼容；用户程序重新编译即可（`{}` 初始化自动扩到 176 B）。详见
  `thread_cpu_mask_getcpu_draft.md` §2。
- 全部 GPR 可设：支持「原子上下文指派」与协程迁移。
- **`rflags` 不在结构里**：入口写死 `0x202`（沿用旧拍板，理由见 §3.4）。
- **不带 `stack_base` / `stack_size`**：用户栈归进程运行时，内核只校验 `rsp` 在 user 区。
- **不带 FPU**：新线程 FPU 初态由内核保证（§4）。
- 结构定长、字段只追加不改；`reserved` 必须为 0。

### 3.3 内核翻译函数

```c
void task_build_user_entry_frame(task* t,
                                 const struct thread_ctx* u,
                                 bool fred_mode);
//  IDT 模式：填 idtctx.iret.{rip,rsp}，rflags 写死 INIT_DEFAULT_RFLAGS(0x202)；
//            强制 cs=user_cs、ss=user_ss；num.vec = USER_ABI_ENTER(227)。
//  FRED 模式：填 fred.{rip,rsp}，rflags 同样写死；设 type 等私有位。
//  两种模式都填 uctx->{fs_base,gs_base}；xsave_area/xsave_size 保持 0（懒分配，§4）。
```

IDT/FRED 差异只在这一处消化，用户态永远只认 `thread_ctx`。

### 3.4 rflags 入口定死 `0x202`

（沿用 2026-11-30 拍板）入口 rflags 恒为 `0x202`：bit1 恒 1 + IF=1，IOPL/VM/NT/RF/TF/DF/AC
及算术位全 0。理由：IF/IOPL 是终身承诺而非初始值，CPL3 的 `popf` 改不动它们；用掩码过滤
收益为零。代价是 `thread_ctx` 不能复活已停线程的完整现场，v1 不做 checkpoint-restore。

### 3.5 FS / GS：0.1 起都支持

> 本条取代 2026-11-30 的「v1 强制 `gs_base == 0`」。

现状：`tls::switch_out/switch_in`（`src/scheduler/tls_switch.cpp`）已在调度交接点逐任务
加载 `IA32_FS_BASE` 与 `IA32_KERNEL_GS_BASE`，和 `fpu::switch_in/out` 同址。
`arch_prctl` 的 `ARCH_SET_GS` 已有实现（`tls_fs_gs_0_1_draft.md` §6）。

因此 `thread_ctx.fs_base` / `gs_base` 都是**真实输入**：

- 非 0 时必须在 user canonical 区（§3.6）；
- 新线程首次切入由 `tls::switch_in` 无条件写入两个 MSR；
- 内核态 `swapgs` 之后，用户 GS base 位于 `IA32_KERNEL_GS_BASE`，代码不得碰
  `IA32_GS_BASE`（那是内核每核 base）。

### 3.6 地址校验

- `rip` / `rsp`：canonical + user 区间 + 非 0。
- `fs_base` / `gs_base`：非 0 时在 user 区间。
- **不在 syscall 里 walk 页表**：首访 `#PF` 交给缺页处理。

### 3.7 启动策略 flags（`SPAWN_IMMEDIATE`）

`flags` 有两个位置（syscall 的 rsi 与结构内 `thread_ctx.flags`），内核两处都接受，
沿用 `SPAWN_DETACHED` 的既有口径。目前两位：

| 位 | 名字 | 语义 |
|---|---|---|
| `0x1` | `SPAWN_DETACHED` | 与创建者无 join 关系（v1 只记录，join 待 futex） |
| `0x2` | `SPAWN_IMMEDIATE` | 入队后立刻踢目标核（定向 resched IPI） |

**与落点正交**：线程发布到 `launch_pid`（`cpu_mask == 0` 时保持 CPU0；非 0
时当前核在掩码内用当前核、否则掩码最低置位核；见 §3.2 `cpu_mask`），本标志只
决定"放好之后要不要马上叫醒那颗核"。缺省 0 = 只入 ready_queue，等目标核下一个
调度点认领 —— 与 0.1 之前的行为逐字节一致。

为什么需要它：目标核可能正 `sti; hlt` 在 `common_idle`，也可能正跑长任务；
`ready_queue` 入队本身不会踢核，不开这个位就要白等一个时钟 tick。反过来，
同核启动不投 IPI（调用者返回路径迟早经过调度点）。

内核侧对应 `Scheduler::LAUNCH_PREEMPT`（`kthread_creating_package.launch_flags`
/ `user_process_creating_package.launch_flags`），两条创建路径共用同一实现
（`task_publish_ready`，见 `src/scheduler/kthread_interfaces.cpp`）。

**为什么不做"创建时挑空闲核"**：探测别核是否空闲是跨核竞态投机（扫到的
"空闲"在入队前就可能失效），且会破坏 `launch_pid` 的强语义 —— 调用方明确
指定落点时不该被"优化"挪走。落点与唤醒是两个独立问题，分开给两个旋钮。

---

## 4. FPU 初始状态：内核承诺「架构复位态」

### 4.1 承诺原文（写进 ABI 文档的措辞）

> 新线程**从未使用 FPU**。它第一次执行浮点/向量指令时，内核交付一份架构复位态：
>
> - x87：控制字 `0x037F`、状态字/标记字清零、数据寄存器全 0（`FNINIT` 语义）；
> - SSE：`MXCSR = 0x1F80`（异常全屏蔽、默认舍入、FTZ/DAZ 关），XMM 全 0；
> - 已启用的 AVX / AVX-512 组件：对应寄存器全 0。
>
> 该状态与「任务刚被创建」一致，**不继承创建者，也不继承上一个占用寄存器文件的任务**。

### 4.2 为什么不是字面「全 0」

MXCSR 的复位值是 `0x1F80`，不是 0。把整个 xsave 区 memset 0 会得到 MXCSR=0（所有异常
不屏蔽、舍入模式错误），行为与架构复位态不同。既有实现已经用模板解决：

- `g_template_area` 由 `FNINIT` + `LDMXCSR(0x1F80)` + 与热路径同族的 `XSAVE(S)` 生成
  （`src/arch/x86_64/core_hardwares/x86_arch/fpu_xstate.cpp:57-58,260-270`）；
- `nm_restore()` 首次 `#NM` 分配区后 `area_flush_to_template()`，再 `XRSTOR`
  （`src/scheduler/fpu_switch.cpp:152-198`）；
- `xsave_area == nullptr` 是「从未用过 FPU」的唯一判据，不额外存标志位。

### 4.3 与宪法 §3.4.2 的关系

- 内核全程 GPR-only，`CR0.TS` 恒 1；ring0 `#NM` = `panic_v2`。
- 只有 `switch_in/out`、`nm_restore` 写 `TS`（boot 模板生成除外）。
- 线程数增加**不改变**这条边界：每个用户线程各自懒分配、各自 `XSAVES/XRSTOR`；
  kthread 仍不借用 FPU。

### 4.4 为什么 FPU 不进 `thread_ctx`

FPU 状态是**执行产物**，不是创建参数。用户态没有合法理由指定新线程的 XMM 初值；
把它放进 ABI 只会多一类攻击面与 ABI 兼容负担。需要恢复现场的场景（checkpoint）属 v2。

---

## 5. 进程 / 线程模型：1:1 → 1:N

这是本稿与旧稿最大的结构性变化。

### 5.1 `process` 新增/改造

```c
struct process {
    // 身份
    uint64_t pid;              // = leader 的 tid（保留旧语义）
    uint64_t tgid;             // 线程组 id；v1 等于 pid
    task*    leader;           // 原 main_task；线程组首线程
    // 线程集合
    task*    threads;          // 侵入式链表（或固定上限数组，见 §11）
    uint32_t thread_count;     // 原子；0 → process zombie
    // 地址空间
    AddressSpace* as;          // 引用计数由线程持有（§5.3）
    ...
};
```

- `pid == tgid == leader->get_tid()`，v1 不引入独立 pid 命名空间。
- `main_task` 字段重命名/替换为 `leader`；`process_teardown` 不再只认一个 task。
- `exit_status` 语义：**使 `thread_count` 归零的那个线程**写入退出码；`exit_group`
  由调用者写入（§7）。

### 5.2 `task` 改造

- 新增 `process* proc` 反指（放 `task` 或 `u_ctx_t` 均可；现 `u_ctx_t::proc` 已存在）。
- 新增线程状态/退出码/`clear_child_tid` 快照。
- TCB（`task`、`uctx`、`priv_stack`、`name`、xsave 区）是**每线程**资源；
  AS/VM/image/out_ring 是**每进程**资源。
- `priv_stack_base/pages` 每个用户线程独立分配（§6）。

### 5.3 `AddressSpace` 引用计数（硬前置）

`AddressSpace` 当前没有 refcount（`src/include/memory/AddresSpace.h`）。
多线程共享 AS 后必须补：

- 每个用户线程持有一个 AS 引用；
- 线程退出释放自己的引用；
- **最后一个引用**释放时才允许 `~AddressSpace()`；
- 进程收尸路径仍可做最终销毁，但必须断言 `refcount == 0`。

没有这一步，先退出的线程可能把另一个核还在跑的 AS 析构掉。

### 5.4 `task_pool` 两阶段提交

现有 `task_pool::spawn()`（`src/scheduler/task_pool.cpp:37`）**先取号、后插入**，属于
「先可见、后构造」：

- 新增 detached 构造路径（只构造不插入），或
- 把「取号 + 插入」推迟到 commit 的同一临界区。

`g_next_tid.add_ka(1)` 只保证取号原子，不保证构造原子。

### 5.5 线程回收的特殊性

**线程不能释放自己**：它正运行在自己的内核栈上。

- 线程 exit → `set_dead()` / zombie，离开 CPU；
- 已死线程的 TCB 由**另一个线程**或进程收尸者回收；
- 最后一个线程退出 → 宣布 `process` zombie → 现有 `release_user_process` 收尾；
- 收尸遍历时必须跳过仍在 CPU 上 / 尚未离核的 task（沿用现有「离核」握手判据）。

---

## 6. 线程侧必须先补齐的上下文（现状核对）

| # | 内容 | 现状 | 本轮动作 |
|---|---|---|---|
| 1 | `IA32_FS_BASE` / `IA32_KERNEL_GS_BASE` 逐任务加载 | ✅ `tls_switch.cpp` | 无（新线程初始值由 §3.5 写入） |
| 2 | FPU 初值 = 复位态 + 懒分配 | ✅ `fpu_switch.cpp` + 模板 | 无（§4 只写契约） |
| 3 | 每线程内核栈 `priv_stack_base` | ⚠️ 字段在，spawn 侧要分配 | **补** |
| 4 | `AddressSpace` 引用计数 | ❌ 无 refcount | **补**（§5.3） |
| 5 | `clear_child_tid` 写 + futex 唤醒 | ❌ | **补**（顺序：先写后唤醒） |
| 6 | FPU owner / 首上 CPU | ✅ 切换路径已按 `CR0.TS` 判定 | 无 |
| 7 | 失败回滚（镜像页/PCB/AS/VMA/栈/task 全还） | ✅ `creat_user_process` 先例 | 复用 |

> 注意：`clear_child_tid` 的写必须在**切走之前**完成，再 `futex_wake`。顺序错了就是丢唤醒。

---

## 7. `exit` / `exit_group`：分阶段语义

### 7.1 阶段表

| 阶段 | `exit(60)` | `exit_group(231)` | process zombie |
|---|---|---|---|
| **T1（本稿）** | 退**当前线程** | 单线程 = `exit`；多线程走 terminate 骨架广播（见 §7.4 / terminate 草案） | 最后一个线程退出时 |
| **T2（信号系统）** | 不变 | 向同组所有线程投递终止请求，跨核生效 | 全组退出后 |
| **T3** | 不变 | 完整 group 语义（含阻塞在不可中断点的线程） | 全组退出后 |

### 7.2 T1：`exit` 只退当前线程

```
do_thread_exit(t, status):
  1) t->exit_status = status
  2) if (t->clear_child_tid != 0):
        写 0 到用户地址（copy_to_user 语义）
        futex_wake(t->clear_child_tid)          # 先写后唤醒
  3) 从 process->threads 摘除 / 标记 dead（持 task_lock）
  4) if (--process->thread_count == 0):
        process->exit_status = status
        process->state = zombie                  # 唯一宣布点
      else:
        不碰 process 的退出码 / 状态
  5) 释放本线程 AS 引用；set_dead；切走
```

**关键区分**（当前 `do_exit` 是错的，必须拆）：

- 现实现 `src/user/syscall.cpp:951-959` 直接写 `p->exit_status` 并 `t->set_zombie()`，
  在 1:N 下会导致**一个线程退出就终结整个进程**；
- T1 必须拆成 `do_thread_exit()` 与 `do_exit_group()` 两个入口，`do_exit` 仅作兼容包装。

> **外部请求的退出（`exit_group` 广播 / `uthread_kill`）不直接调 `do_thread_exit`。**
> 它们先置 pending，再由 victim 在受控交付点（回用户态前 / 阻塞唤醒后 /
> `sched()` resume 重定向）自己调 `do_thread_exit` 完成结算。分层与落点见
> `Docs/SparrowOS_user_call/user_terminate_signal_draft.md` §5–§6。
> 特别注意：`sched()` 选任务处对 user 候选**不能**就地 `set_zombie`——
> 会漏 `thread_count` / AS 引用结算。

### 7.3 process zombie 的判定

- 唯一判据：`process->thread_count == 0`（原子递减）。
- 宣布点唯一：最后一个执行 `do_thread_exit` 的线程。
- 其余线程退出**不得**改 `process->state` / `process->exit_status`。
- 竞态：两个线程同时退出 → 递减必须原子，只有一个能看到 0；另一个直接走线程回收。

### 7.4 T1 的 `exit_group`（机制见 terminate 草案）

musl 的 `exit()` 最终走 `exit_group`。真语义 = 向每个 sibling 投递「终止」pending，
让阻塞在 `read`/`futex`/`nanosleep` 的线程也能被唤醒并退出——这正是信号骨架的
一个特例（组定向 terminate），不能靠「调度器扫一圈置 dead」硬来（会在任意指令
边界撕裂用户态）。

本稿把该机制独立成
`Docs/SparrowOS_user_call/user_terminate_signal_draft.md`（发送 / 权限 / 交付 /
结算四层）。落地路径收敛为：

- **单线程进程**：`exit_group == exit`，直接复用 `do_thread_exit`（当前 `14e9b17`
  在单线程下仍正确）；
- **多线程进程**：`do_exit_group` 广播 `send_pending(TERMINATE)` 到 `p->threads`
  （含唤醒），再走 `do_thread_exit`；组退出码单写点在广播时钉死（见 terminate
  草案 §7.2，修正本文件 §7.2「最后者写」与「调用者写」的冲突）。

> 因此 `exit_group` 的真语义**不再笼统推迟到「信号系统全面落地之后」**，而是
> 以 terminate 骨架先行落地；完整 signal（掩码 / handler / 排队）仍是后续能力代。

### 7.5 线程 join（`clear_child_tid`）

- 非 detached 线程：退出时清 `clear_child_tid` 指向的用户字，并 `futex_wake`；
  joiner 在 futex 上等待该地址。
- detached 线程：退出直接回收，不保留可 join 状态。
- **futex 依赖**见 §8：若 T1 还没有 futex，join 只能退化为「轮询 `clear_child_tid` +
  `nanosleep`」，验收降级。

### 7.6 ring3 致命 fault = 组终止（2026-12-10 设计方提出）

一条线程 ring3 致命异常（`#PF/#GP/#UD/...` 默认动作）是**进程级事件**：同组
所有线程必须一起终止，等价 `exit_group`。当前 `user_fault.cpp`（`d1948c4`）
是**线程级**结算，只退当前线程、兄弟继续跑；其头注把「任一线程 fault 即整组
fault」标为「属 T2」，本稿提前。

实现不再是「最后退出者写终止原因」，而是复用 **priv_ctx 影子落地**（#PF handler
已是范式，`exceptions_handler.cpp:197-207`）：异常上下文只做最小捕获 + 配
`priv_ctx`，`atomic_load` 落到 priv_stack 后调共享的 `do_group_terminate`
（与 `exit_group` 同一核心：权威锁进程终止 `termination=fault`、`exit_status=128+vec`
置 `termination_locked`、向兄弟广播 terminate pending + 唤醒、`do_thread_exit`）。
最后一个线程只置 `p->zombie`，不许覆盖 fault 终止信息。详见
`Docs/SparrowOS_user_call/user_terminate_signal_draft.md` §7.6。

要点：fault 是 terminate 广播机制的第一个真实测试驱动（一条线程空指针即可
触发），优先于 `exit_group` 做端到端验收；复用现有通用跳板
（`user_syscall_shadow_entry` / `ummu_fault_entry_stub`），`clear_child_tid`
由 `do_thread_exit` 自动补齐。

---

## 8. 落地顺序与验收

### 8.1 顺序

```
T0  进程模型 1:N 地基
    process: leader/threads/tgid/thread_count；AS refcount；
    task_pool 两阶段提交；process_teardown 遍历线程
      ↓
T1  thread_spawn(0x1020) + exit 线程语义
    per-thread 内核栈；clear_child_tid；最后一个线程才 process zombie
      ↓
T2  信号系统
    cross-CPU 异步终止；exit_group 真语义
      ↓
T3  futex / join 正式化（若 T1 未落）
```

### 8.2 T1 验收判据

1. pid 1 起两个线程，共享 AS，`write` 交错输出（`out_ring` 自旋锁保证可序列化）。
2. 线程 A `exit`，线程 B 继续运行；进程**不**变 zombie。
3. 线程 B 退出后，进程才 zombie，退出码按 §7.2 的规则。
4. `clear_child_tid` + 等待（futex 或轮询）能观察到线程退出。
5. 新线程首条 FPU 指令触发**恰好一次** `#NM` 懒分配；x87 控制字 `0x037F`、
   `MXCSR=0x1F80`、XMM 为 0（可由用户程序自检）。
6. 两线程 `fs_base` / `gs_base` 各自独立，切换不串。
7. 失败路径：spawn 参数坏 / 内核栈分配失败 → 返回 errno，`thread_count`、内存、
   task 池均无增长。
8. AS 引用计数：一个线程退出、另一个仍在跑时，AS **不得**被析构（KVM 双核压测）。

### 8.3 版本归属

- `thread_spawn` 首次版本：**0.1.0**（本稿把原 0.3 提前）。
- `SPAWN_IMMEDIATE`：**patch 级增补**（新 flag；缺省 0 时语义不变，不破坏
  既有用户程序）。
- `futex`：若 T1 需要真 join，则随线程进 0.1.x；否则仍在后续能力代（§11 待拍板）。
- `exit_group` 真语义：不新增老版本号，作为 0.1 之后的语义加深（单线程不可观测）。

---

## 9. 与 Unix 的语义分歧（故意如此）

| Unix | SparrowOS | 影响 |
|---|---|---|
| `fork()` 复制内存 | **不提供** | 守护进程用 `process_spawn + SPAWN_DETACHED` |
| `execve` 换映像 | **不提供** | shell 的 `exec cmd` 改成 `spawn + wait` |
| `clone` 一个调用管两种 | 拆成 `thread_spawn` / `process_spawn` | 语义清晰，牺牲 clone flag 兼容 |
| `exit` = 退线程 | **一致**（T1 就做对） | 这是本轮重点 |
| `exit_group` = 退全组 | **分阶段**（信号系统后完整） | 多线程程序 T1 暂不依赖 |

---

## 10. 代码锚点

| 内容 | 位置 |
|---|---|
| `int 227` 向量常量 | `src/include/arch/x86_64/Interrupt_system/fixed_interrupt_vectors.h:43` |
| 入口门 DPL=3 / 软中断挂表 | `src/arch/x86_64/Interrupts/x86_vecs_deliver_mgr.cpp:156,229` |
| 中断帧结构 | `src/include/arch/x86_64/abi/pt_regs.h:112` |
| per-task 用户上下文袋 | `src/include/Scheduler/task.h`（`u_ctx_t`） |
| 当前 `do_exit`（T1 要拆） | `src/user/syscall.cpp:945-974` |
| 进程 PCB（1:1 假设） | `src/include/Scheduler/process.h:43-81` |
| 进程收尸（只认 `main_task`） | `src/scheduler/process_teardown.cpp:159-194` |
| task 池（先取号后插入） | `src/scheduler/task_pool.cpp:37-41` |
| AS（无 refcount） | `src/include/memory/AddresSpace.h:191` |
| FPU 懒分配 + 模板 | `src/scheduler/fpu_switch.cpp:152-198`；`fpu_xstate.cpp:57-58,260-270` |
| FS/GS 逐任务切换 | `src/scheduler/tls_switch.cpp` |
| 用户输出环（per-process） | `src/include/Scheduler/out_ring.h` |
| 内核内部进程创建先例 | `src/include/user/process_create.h`、`src/user/process_create.cpp` |

---

## 11. 待设计方拍板

1. **线程集合结构**：侵入式链表 vs 固定上限数组（后者简单、可静态分配，但限制线程数）。
2. **futex 是否随 T1 一起落**：决定 join 走 futex 还是轮询。
3. **`exit_group` 多线程行为**：已定——走 terminate 骨架广播，不再「只退调用线程 / 返回 `-ENOSYS`」；实现分层见 `user_terminate_signal_draft.md`（抢占交付 A/B 与组退出码字段仍待拍板）。
4. **线程退出码**：是否需要 per-thread `exit_status` 暴露给用户（join 返回值），
   还是只保留 `clear_child_tid` 的「已退出」信号。
5. **`thread_count` 上限 / 资源配额**：内核栈默认大小（沿用现行还是按线程档位）。
6. **pid/tid 是否继续共用 `g_next_tid`**（当前单一来源）。
7. **符号表 / `ps` 展示**：多线程后按 tgid 聚合还是逐 tid 列出。
