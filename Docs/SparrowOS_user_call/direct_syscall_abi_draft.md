# SparrowOS 直接系统调用层 ABI 草案

> 草案 — 2026-12-07（2026-12-19 按 `syscall_nr_class_table_draft.md` 同步：去 class 位）
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，随时可被设计方一句话覆盖。
> 决策上下文在 git log；本文件只写「直接系统调用层」这一层的 ABI 规则。
>
> 关联：
> - `Docs/SparrowOS_user_call/mmap_munmap_exit_v0.0.0_draft.md`（第一批调用：mmap / munmap / exit v0.0.0）
> - `Docs/Sched/task_v3设计.md`（priv_ctx / priv_stack / 竖直切换）
> - `Docs/SparrowOS_user_call/ummu_fault_upcall_draft.md`（#PF upcall 的同类竖直切换）
> - `Docs/LockDiscipline.md` §3.4.1（raw body vs priv shadow）
> - `Docs/CONSTITUTION.md` §3.5（DF=0、入口 cld）

---

## 0. 定位

本文只定「**怎么调**」：调用号编码、参数寄存器、返回与 errno、执行分类、寄存器/栈契约。
「调什么、语义是什么」见各调用的独立草案（如 `mmap_munmap_exit_v0.0.0_draft.md`）。

「直接系统调用层」= 用户态**不经过 libc** 直接发 `int 227` 的那一层。libc/用户 shim 的职责，
就是把 SysV 函数调用翻译成这里的编码。

```
用户源码:   ssize_t r = write(1, buf, n);
                 │  (SysV 函数调用)
                 ▼
用户 shim:  rax = LINUX_NR_WRITE;        // 1：rax[63:0] 就是完整 nr
            rdi=1; rsi=buf; rdx=n;
            int 227
                 │
                 ▼
内核:       rax=nr → 查 rodata 调用类型表得 class → 走对应执行路径 → rax = 结果
```

---

## 1. `rax` 编码：整个 64 位都是调用号，class 由 rodata 表绑定

```
 63                                                              0
┌─────────────────────────────────────────────────────────────────┐
│                         call number (nr)                        │
│                            64 bits                              │
└─────────────────────────────────────────────────────────────────┘
```

2026-12-19 起 `rax[63:0]` 整体是调用号，不再把 class 塞进高位；调用类型仍保留，
但变成「每个 nr 绑死一个 class」，由 `src/user/syscall.cpp` **私有**的 8 KiB
rodata 表（唯一数据结构，仅该文件 dispatcher/影子门消费）按 nr 直接索引：

- 表项 `uint8_t`：`bits[1:0]` = class；`bits[7:2]` 保留当前恒 0；
- 未使用槽位填 `3`（`SPARROW_SC_RSVD`）保护，越界 / 保留一律 `-ENOSYS`；
- 旧编码（高位带 class）不再解析，旧值是巨大 nr → 越界 → `-ENOSYS`；
- 查表由 `syscall.cpp` 文件内私有 helper 完成；表类型/对象与 helper 不进入
  `usercall_abi.h`。`SPARROW_RAX_*` 别名与 `CLASS_SHIFT/NR_MASK/enc` 已删除，
  用户 shim 直接用 `LINUX_NR_*` / `SPARROW_NR_*`。
- 完整契约见 `Docs/SparrowOS_user_call/syscall_nr_class_table_draft.md`。

### 1.1 分类取值

| class | 名字 | 含义 |
|---|---|---|
| `0` | `SPARROW_SC_FAST` | 在特权上下文里**快速处理**：有界、不切影子、不睡眠、不阻塞 |
| `1` | `SPARROW_SC_SHADOW` | **切换到特权影子上下文**执行：可抢占、可分配、可缺页，**可用内核线程阻塞原语** |
| `2` | `SPARROW_SC_BLOCK` | 在特权上下文里**直接操作调度器**：yield / sleep / exit（不经过等待队列） |
| `3` | reserved | 保留；当前一律 `-ENOSYS` |

### 1.2 入口示例

| 调用 | nr | class（表绑定） | 入口 `rax` |
|---|---|---|---|
| `mmap` | 9 | 1 SHADOW | `0x0000000000000009` |
| `nanosleep` | 35 | 2 BLOCK | `0x0000000000000023` |
| `arch_prctl` | 158 | 0 FAST | `0x000000000000009E` |
| 未使用 / 越界 | — | 3 RSVD | 任意未绑定 nr → `-ENOSYS` |

**调用方不再编码 class。** 同一个 nr 只有一种合法调用类型，由内核查表得到；
裸 Linux 编号（如 `rax=9`）现在就是 `mmap` 的正确入口，不存在「传错 class」这一错误类。

---

## 2. 参数寄存器：SysV x86_64 的 6 个

| 参数 | 1 | 2 | 3 | 4 | 5 | 6 |
|---|---|---|---|---|---|---|
| 寄存器 | `rdi` | `rsi` | `rdx` | `rcx` | `r8` | `r9` |

- **第 4 个是 `rcx`，不是 Linux syscall 的 `r10`。** 理由：我们走 `int 227`，`int` 不会像
  `syscall` 那样破坏 `rcx`/`r11`；目标是「Unix 源兼容、重编译」，不是二进制兼容 Linux syscall ABI。
  将来若改走 `syscall`，第 4 参数要换回 `r10`，那是一次 ABI 版本升级，不偷偷改。
- 参数**全是标量**。超过 6 个参数的调用，把参数打包进用户态结构体，用 6 个寄存器之一传指针；
  指针必须经 `copy_from_user`（指针纪律随具体调用草案给出）。
- 参数寄存器是 SysV 的 caller-saved，**调用后不保证保留**（见 §5）。

---

## 3. 返回与 errno

- 返回寄存器：`rax`。
- 成功：非负值（`0 .. INT64_MAX`）。
- 失败：`-errno`，落在 `[-4095, -1]`（Unix 硬契约）。
- `rax` 只承载返回结果（入口也只承载纯 nr）；要重试由 shim 重新填原 nr。
- `errno` 数值逐字照抄 `asm-generic/errno-base.h` + `errno.h`。
- 全系统**只有 dispatcher 一处**做 handler 结果到对外 `rax` 的归一化；
  handler 直接返回负 errno（`-EINVAL` 等）并遵守 §2.3 契约注释，不得自造数值码
  （本文件 §3 已声明这条边界）。
- 不回返的调用（`exit` / `exit_group`）：没有 `rax` 语义，永不回到用户态。

---

## 4. 分类的语义契约

class 是**调用身份的一部分**，不是用户可选的加速开关，也不再由 `rax` 传入：
每个 nr 在 rodata 调用类型表里绑死唯一 class，dispatcher 入口查表一次后分流，
不存在「调用方传错 class」的 `-EINVAL` 分支。表内未使用槽位为 `RSVD(3)`、越界 nr
同样 fail-closed 到 `-ENOSYS`；不因某个默认值就放行。

### 4.1 `SPARROW_SC_FAST`（class 0）

- 在**当前特权上下文**里跑完，**不切影子**。
- 硬约束：有界时间、不睡眠、不阻塞等待、不做可能长期阻塞的 I/O；分配仅限有界且不触发缺页。
- 违反 = 内核 bug（该调用本应是 class 1/2），调试期 `panic`，不静默降级。
- 典型：`getpid` / `gettid` / `getuid` / `clock_gettime` / `arch_prctl` / `sparrow_abi_version`。

### 4.2 `SPARROW_SC_SHADOW`（class 1）

- 入口**切换到特权影子上下文**（`priv_stack`，IF=1，可被时钟抢占）后执行。
- 允许：分配、缺页、页缓存 I/O，以及**内核线程阻塞原语**（等待队列、完成量、
  NVMe block/wakeup 那一套）——这些原语假定内核线程上下文，只有 SHADOW 提供。
- 与 #PF upcall 共用 task v3 的竖直切换机制（`atomic_load` / `priv_ctx`）。
- 典型：`mmap` / `munmap` / `mprotect` / `brk` / `close`、`read` / `write`、
  `poll/ppoll`、`futex_wake`、动态加载类。

### 4.3 `SPARROW_SC_BLOCK`（class 2）

- 在特权上下文里做**直接调度器操作**：`sched_yield`、`nanosleep`/`precise_sleep`
  （deadline 队列）、`futex_wait`（私有 `0x1002`）、`exit`/`exit_group`。
- **不得**使用 `block_if_equal` 那套「内核线程阻塞原语」——它们假定唤醒后要恢复
  内核续体、跑在 `priv_stack` 上；raw 特权上下文给不了。凡是需要在唤醒后继续执行
  内核代码的排队等待，必须归 class 1 SHADOW（`read`/`write`/`poll` 即属此类，
  `futex_wake` 因要同步 cancel 定时器也归 class 1）。
- class 2 可以**拥有自己的等待队列**（例如 futex 桶），前提是：
  入队后直接按 nanosleep 的方式保存用户帧并切走，**唤醒后不恢复内核续体**，
  由唤醒方/超时回调完成摘链和返回值写入。违反这条 = 内核 bug。
- 不切影子；唤醒后沿保存的用户调用帧返回（`exit` 除外）。
- 允许有界分配；若某调用需要大量可抢占工作，应归 class 1 而不是 2。

### 4.4 `SPARROW_SC_RSVD`（class 3）

- 保留。当前一律 `-ENOSYS`，限流记一条日志；不得复用为其它语义。

> class 的分配是**编译期 ABI 属性**：表作为私有唯一数据结构定义在
> `src/user/syscall.cpp`，只有该文件消费；头文件只共享 `SPARROW_SC_*` / nr 常量。
> 改某个 nr 的 class = ABI break（按宪法 §9 处理）。

---

## 5. 寄存器、栈、标志

| 项 | 规则 |
|---|---|
| 入口指令 | `int 227`（机器码 `CD E3`，2 字节）；**不接** `syscall/sysret` |
| 返回地址 | `int` 压入的是**下一条指令**地址；返回即继续。若未来需要重启，重启点 = `frame->rip -= 2` |
| 调用者保存 | `rax`（返回值）、`rcx`、`r11`，以及 SysV 的 caller-saved（`rdi/rsi/rdx/r8/r9/r10`）**可能被破坏** |
| 被调用者保存 | `rbx`、`rbp`、`r12–r15`、`rsp` **必须保留** |
| 栈对齐 | 用户在 `int` 时刻 `rsp` 按 SysV 16 字节对齐；内核返回时原样恢复 |
| 方向标志 | 用户入口 `DF=0`；内核每个 C/ASM 入口第一条 `cld`（宪法 §3.5）；返回的 RFLAGS 由用户帧恢复 |
| 中断 | `int 227` 门 DPL=3；用户→内核栈由 TSS.RSP0 切换（v3 随后切 `priv_stack`） |

> `rcx` 同时是「第 4 参数」和「声明被破坏的 caller-saved」：**输入时是参数，返回后不保证保留**。
> 这与 SysV 一致，不是例外。

---

## 6. 调用号空间

- `nr` 64 位（`rax[63:0]` 全宽）。已实现的调用**沿用 Linux x86_64 编号**（便于对账/diff）。
- **分区约束（宪法 §9，2026-12-19）**：`nr <= 0x1000` 是刻意 Linux x86_64 兼容区，
  编号取 Linux 原值，常量命名 `LINUX_NR_<NAME>`；`nr > 0x1000` 是 SparrowOS 私有
  新造调用区，常量命名 `SPARROW_NR_<NAME>`。两区不得越界命名或混用。
- **编号只追加、不复用**；废弃的返回 `-ENOSYS`，不改语义。
- class 不再是寄存器位；`mmap` 的 nr 是 9、入口 `rax` 就是 `9`，class 由表项绑定为 SHADOW。
- 探测类调用 `sparrow_abi_version`（原建议 `0x1000`；按宪法 §9 若落地需另取 `> 0x1000` 私有号）固定 class 0；它返回已实现 nr 位图，
  **不返回 class**（class 由 rodata 表静态决定）。

---

## 7. 与 #PF upcall 的关系（别混两条返回语义）

| | 直接系统调用 | 用户态 #PF upcall |
|---|---|---|
| 入口 | `int 227` | `#PF` 异常 |
| 保存的 RIP | **下一条指令** | **故障指令本身** |
| 返回行为 | 继续执行 | 重试故障指令 |
| 重启点 | `frame->rip -= 2`（若需要） | 不需要调整 RIP |
| class 概念 | rax 纯 nr 查 rodata 类型表得到 class | 由 VMA 的 `fault` 回调决定 |

两者共用 task v3 的「用户→内核竖直切换」与 `priv_ctx`/`priv_stack`，但返回语义相反，必须分开写。

---

## 8. 初始分类建议（待设计方拍板）

> 下表是**建议**，不是契约。每个 nr 的 class 一旦定下就是 ABI 的一部分。
> 例外：futex 两项（`futex_wait 0x1002` class 2、`futex_wake 0x1003` class 1）
> 已随 `futex_0_1_draft.md` 拍板。

| class | 建议调用 |
|---|---|
| 0 FAST | `getpid`(39)、`gettid`(186)、`getppid`(110)、`getuid/getgid/geteuid/getegid`(102/104/107/108)、`clock_gettime`(228)、`clock_getres`(229)、`arch_prctl`(158)、`sparrow_abi_version`(0x1000) |
| 1 SHADOW | `mmap`(9)、`munmap`(11)、`mprotect`(10)、`brk`(12)、`close`(3)、`read`(0)、`write`(1)、`poll/ppoll`(7/271)、`futex_wake`(0x1003)、`sparrow_klog_write`(0x1001)、`sparrow_thread_spawn`(0x1020) / `process_spawn`(0x1021) |
| 2 BLOCK | `sched_yield`(24)、`nanosleep`(35)、`clock_nanosleep`(230)、`precise_sleep`（私有，nr 待定）、`futex_wait`(0x1002)、`exit`(60)、`exit_group`(231) |
| 3 RSVD | — |

边界说明：
- **需要在唤醒后恢复内核续体的排队等待，一律 class 1 SHADOW**：
  那套 `block_if_equal` 原语假定内核线程上下文（`priv_stack`），raw 特权上下文给不了。
  `read`/`write`/`poll` 属此类；`futex_wake` 因要跨核 `timer_cancel_sync`（IF=1）也归此类。
- class 2 除了 `yield` / `sleep` / `exit`，还可以做**自持等待队列、唤醒后不恢复内核续体**
  的直接调度操作（`futex_wait` 即此型：入桶后按 nanosleep 切走，唤醒侧摘链并写返回帧）。
- `close` 归 class 1：最后一个引用可能触发对象销毁/释放；不是纯有界快路径。
- `exit`/`exit_group` 归 class 2 且永不返回。

---

## 9. 待拍板

1. class 2 是否允许「有界分配」？（当前建议：允许；大块/可抢占工作仍归 class 1。）
2. `precise_sleep` 的 nr 与私有段归属（`> 0x1000` 哪一段）。
3. `read`/`write` 是否再拆出「非阻塞快速版本」？当前统一 class 1 SHADOW
   （阻塞原语只能在影子上下文用）。
4. `sparrow_abi_version` 是否需要额外返回「class 表版本号」，以便用户 shim 校验自己编的表没过期。
5. `int 227` 是否保留 `rcx` 作为第 4 参数，还是未来换 `syscall` 时统一改 `r10` 并升 ABI 版本。
6. class 2 的边界确认：当前只留 yield / sleep / exit 这类直接调度器操作；
   是否还有别的调用能不走等待队列、直接归 class 2？
