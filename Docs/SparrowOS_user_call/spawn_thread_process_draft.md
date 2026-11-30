# 进程 / 线程创建原语（process_spawn · thread_spawn）设计草案

> 草案 — 2026-11-30
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，随时可被设计方一句话覆盖。
> 决策上下文在 git log；本文件只写「当前讨论到哪」。
>
> 配套：`Docs/SparrowOS_user_call/user_syscall_v1_draft.md`（v1 调用子集与 ABI 元规则）

---

## 0. 动机

设计方提出：**既然要玩多进程，就用「单接口原子创建」和「线程的原子上下文指派」，绕过 `fork` / `execve`。**

这个方向成立，因为它消掉了 `fork` 模型的两个原罪：

1. **`fork` + `execve` 之间有一段危险窗口**：子进程在 `execve` 成功前拥有父进程的完整内存与 fd。`execve` 失败 = 子进程带着半套状态活着（历史上大量提权漏洞的温床）。
2. **`fork` 必须 COW**：地址空间复制是 v1 最贵、最容易出并发 bug 的一块。

原子创建把「构造」与「可见」合并成一个提交点，于是：

- 返回正数 ⇒ 子进程已完整构造并进入 ready；
- 返回负数 ⇒ 什么也没发生（无 pid 泄漏、无僵尸、无内存泄漏）；
- **不存在「子进程已存在但还没 exec」的中间态**；
- **完全不需要 COW**。

同时，仓库已有 `initramfs` 扁平表（`src/include/initramfs/fs_format.h`、`src/init/initramfs_lookup.cpp`），kernel 启动信息包里也带 `initramfs_file`（`src/include/abi/boot.h:69`）。因此「程序来源」不需要 VFS——`process_spawn` 的路径解析就是一次查表。

---

## 1. 成本轴：为什么不能按「有没有文件系统」排序

早期讨论曾把 `clone/execve` 排在低优先级，理由是「要 VFS」。这个理由在 initramfs 前提下不成立。真正的成本轴是 **地址空间构建**，不是存储：

| 编号 | 能力 | 真实成本 | 决定因素 |
|---|---|---|---|
| P0 | initramfs 查表 | ≈0 | 已有纯函数 |
| P1 | ELF 加载 + 用户栈/auxv 铺设 | 中 | pid 1 反正也要 |
| P2 | bootstrap 装载（内核→用户，无旧映像） | 低 | 不需要拆旧 AS |
| P3 | 用户态 `execve`（替换自身映像） | 中 | 「失败时旧映像必须完好」 |
| P4 | `clone(CLONE_VM\|CLONE_VFORK)` | 低 | 共享页表，不碰 COW |
| P5 | `fork`（无 CLONE_VM） | 高 | 必须写时拷贝 |
| P6 | `wait4` + 僵尸回收 + 退出码 | 中 | 与进程创建成对 |
| P7 | 线程 | 中 | per-thread TLS/FPU + 共享 AS |

两个结论：

- `execve` 贵在建地址空间；`process_spawn` 把 P1–P3 合成一次提交，**用户态永远看不到 P3 的窗口**。
- `fork` 贵在 COW；原子创建**完全绕开 P5**，所以 `fork` 可以无限期推迟。

---

## 2. 两个原语，不是两个 flag

线程与进程的差别不是「共享不共享内存」一个开关，而是**要不要新建地址空间**。把两者塞进一个 `clone` 会让 flag 组合爆炸，并让内核同时承担两种失败模式。

```c
// 0x1020  创建线程：共享调用者 AS，ctx 原样落进新 task
int sparrow_thread_spawn(const struct thread_ctx* ctx, uint32_t flags);

// 0x1021  创建进程：新 AS + 从 initramfs 装载映像 + 原子提交
int sparrow_process_spawn(const struct spawn_req* req);
```

`exit` / `exit_group` / `wait4` 沿用 Unix 编号（60 / 231 / 61）：
- `exit(60)` = 退当前线程；
- `exit_group(231)` = 退整个进程；
- `wait4(61)` = 收进程退出码；
- 线程 join 不需要新调用：`clear_child_tid` + `futex(WAIT/WAKE)`，与 Linux 同构。

**所以真正新增的私有调用只有两个。**

---

## 3. `thread_ctx`：用户态 ABI 结构

### 3.1 为什么不直接暴露 `x64_standard_context_v2`

`src/include/arch/x86_64/abi/pt_regs.h:112` 的 `x64_standard_context_v2` 不能当 ABI：

1. **它是 union**：
   ```c
   union { fred_complex fred; idt_core_ctx idtctx; } core_ctx;
   ```
   用户按 `idtctx.iret.*` 填，机器一跑在 FRED 模式下，有效字段就是 `fred.*`，而且 `fred.cs/ss` 是 **16 位位域**而不是 64 位。填错 → `ERET` 时 CS/SS/RIP 全错 → **内核态 #GP → panic**。
2. **带内核私有字段**：`idtctx.num.vec`、`fred.errcode/type/vec/reserved*`。用户态不该能写。
3. **缺 ABI 需要的东西**：没有 `fs_base` / `gs_base`（它们只在 `u_ctx_t` 里）、没有 `clear_child_tid`、没有栈界、没有 flags。
4. **它是内部实现**：IDT→FRED 重构或帧加字段都会变成 ABI break。

**结论：定义稳定的 `thread_ctx`，内核翻译。** 设计方要的「选择性加载 rip/rflags/rsp」逻辑不变，只是作用在自己的结构上。

### 3.2 结构定义（提案）

```c
struct thread_ctx {
    uint64_t rip;              // 必填，user canonical
    uint64_t rsp;              // 必填，user canonical 且落在已映射区
    uint64_t rflags;           // 掩码校验，见 §3.4
    uint64_t fs_base;          // TLS；0 合法；非 0 必须在 user 区
    uint64_t gs_base;          // v1 必须 0，见 §3.5
    uint64_t clear_child_tid;  // 0 = 无；退出时清零 + futex 唤醒
    uint64_t stack_base;       // 可选，记账 / 未来 guard
    uint64_t stack_size;       // 可选
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint32_t flags;            // SPAWN_DETACHED 等
    uint32_t reserved;         // 必须 0
};
```

- 全部 GPR 可设：这就是「原子上下文指派」的完整含义，顺带支持协程迁移 / 上下文恢复。
- 新线程的约定起点由运行时 trampoline 决定（例如 `rdi` 放入参），内核不替它做主。
- 结构定长、字段只追加不改；`reserved` 必须为 0（未来扩展用）。

### 3.3 内核翻译函数（唯一入口）

```c
void task_build_user_entry_frame(task* t,
                                 const struct thread_ctx* u,
                                 bool fred_mode);
//  IDT 模式：填 idtctx.iret.{rip,rflags,rsp}；强制 cs=user_cs、ss=user_ss；
//            num.vec = USER_ABI_ENTER(227)；reserved 清零。
//  FRED 模式：填 fred.{rip,rflags,rsp} 并设 type 等私有位。
//  两种模式都填 uctx->{fs_base,gs_base,xcr0_mask,cr4_mask}。
```

IDT/FRED 双路径在这一处消化，**用户态永远只认 `thread_ctx`**。

### 3.4 rflags：掩码，不是「发现非法就报错」

`iretq` 到 CPL3 对 RFLAGS 的危险位是**静默生效**的：

| 位 | 用户传 1 的后果 |
|---|---|
| IOPL (12–13) | 用户获得 `in/out` 端口特权 → **完整提权** |
| IF (9) | 用户 IF=0 ⇒ 该 CPU 定时器中断被屏蔽 ⇒ 该线程不被抢占，**饿死整机** |
| VM (17) | long mode 非法 → `iretq` 在**内核态** #GP → panic |
| NT (14) / RF (16) | 任务链 / 重启语义未定义 |
| TF (8) | 第一条指令后 #DB；v1 无信号投递，等于随机崩 |

做法：

```c
#define U_RFLAGS_ALLOWED  0x200AD7ull  // CF|PF|AF|ZF|SF|OF|IF|ID|bit1
#define U_RFLAGS_FORCE    0x0202ull    // bit1 恒 1，IF 恒 1
rflags = (user & U_RFLAGS_ALLOWED) | U_RFLAGS_FORCE;
```

- **TF / DF / AC 先清掉**，等有信号/单步调试再加；
- IOPL 被 ALLOWED 排除，自然归零——这是**安全边界**，必须写注释；
- 掩码而非拒绝，是为了不被未来 CPU 特性位误伤。

### 3.5 v1 的 `gs_base` 强制 0

入口已按 `CS.RPL` 做 `swapgs`（`src/arch/x86_64/Interrupts/Sysdef_exception_entries.asm:89`），机制上支持用户 GS base。但是：

- 全仓只有 `src/init/init_init.cpp:405-406` 与 `src/arch/x86_64/Processor/local_processor_manage.cpp:70-71` 写过 `IA32_GS_BASE` / `IA32_KERNEL_GS_BASE`；
- **task 切换路径没有任何一处加载 per-task GS/FS base**（`u_ctx_t` 字段已声明，未被使用）；
- `x86_vecs_deliver_mgr.cpp:487` 直接 `rdmsr(IA32_GS_BASE)` 取内核 GS 结构，当前假设「进内核时 GS 已是内核值」。

所以 v1 强制 `gs_base == 0`，只支持 `fs_base`（TLS）。支持用户 GS 需要先在上下文切换里补 `IA32_KERNEL_GS_BASE = uctx->gs_base`，那是独立一笔，不和 spawn 混。

### 3.6 地址校验

- `rip` / `rsp`：canonical（bit47..63 符号扩展；LA57 则 bit56..63）+ user 区间 + 非 0。
- **不在 syscall 里 walk 页表**（慢且会变）：首访 #PF 交给缺页处理。
- `fs_base` / `gs_base`：非 0 时必须在 user 区间（早失败优于让用户拿到诡异故障地址）。

---

## 4. `process_spawn`：请求结构

```c
struct spawn_req {
    const char*              path;        // initramfs 扁平路径，如 "/bin/sh"
    const void*              image;       // 可选：直接给 blob（用户态 loader）
    uint64_t                 image_size;
    const char* const*       argv;
    const char* const*       envp;
    const struct fd_action*  fd_actions;  // 关键：重定向也是原子事务的一部分
    uint32_t                 fd_action_count;
    uint32_t                 flags;       // SPAWN_DETACHED / SPAWN_FROM_BLOB
    uint64_t                 stack_size;  // 0 = 默认
};

struct fd_action {                        // 与 posix_spawn 的 file_actions 同构
    uint32_t action;                      // DUP2 | CLOSE | OPEN_CONSOLE
    int32_t  fd;
    int64_t  arg;
};
```

### 4.1 为什么 `fd_actions` 是必需项

没有它，「在子进程跑起来之前把 1 号 fd 接到管道」就只能靠「创建但挂起 → 配置 → 放行」，**那就破了原子性**。把它放进请求，`ls | wc` 在无 fork 世界里即可实现：

```
p = pipe2();
process_spawn("/bin/ls", { fd_action: DUP2(1, p.w) }, ...);
process_spawn("/bin/wc", { fd_action: DUP2(0, p.r) }, ...);
```

### 4.2 路径解析

`path` 交给退化解析器：只接受 `/` 开头的绝对路径，无目录、无符号链接、`.`/`..` 拒绝、只读；实现即 `initramfs_lookup`。

**ABI 保持 POSIX 形状**（`path` 参数名与语义不变），换的只是解析器。将来 VFS 落地时替换实现，不动 ABI。

> 建议把 `initramfs_lookup` 从 `src/init/` 提升为共享模块（格式头 `src/include/initramfs/fs_format.h` 已在共享区，函数本身无堆纯函数）。那个 `PHYACC_VA` 地址空间语义的坑抄两遍必然分叉。

### 4.3 装载校验

非 x86-64、非静态（有 `PT_INTERP`）、`p_align` 非法、段重叠、越界 → 一律 `-ENOEXEC`，**绝不 panic**。initramfs 里的 blob 是可以被构建脚本打错的。

v1 **只支持静态链接**。动态链接器要 `open("/lib/ld-musl.so")`，那才会逼出 mini-VFS——这是 initramfs 救不了的唯一一处。

---

## 5. 原子性：两阶段提交 + 提交前 copy-in

### 5.1 协议

```
prepare（全部在影子对象里，对外不可见）:
  copy_in(path, argv[], envp[], ctx, fd_actions)   ← 任何 EFAULT 在此返回，零副作用
  kalloc(task) / kalloc(u_ctx) / kalloc(kernel_stack) / kalloc(xsave)
  AS = new AddressSpace(); AS->second_stage_init()
  ELF load → map PT_LOAD → 铺 argv/envp/auxv → 建初始栈 → 建帧
  （CR3 从未装载过该 AS → 失败时析构安全，见 AddressSpace 析构注释）

commit（持 task_pool 锁，一次性）:
  分配 pid/tid → 挂父子链 → 插入池 → 状态 ready → 核间入队

return pid
```

任一 prepare 步骤失败 → 同一套 teardown → 返回 errno；pid 未被占、池里无残留、内存全还。

### 5.2 提交前必须 copy 完所有用户指针

commit 之后，子线程/子进程可能**在另一个 CPU 上立刻运行**，甚至在父进程从 syscall 返回前就退出。因此 commit 之后**禁止再读父进程的 `argv` 指针**——所有用户内存必须在 commit 前落进内核副本或子进程 AS。

### 5.3 pid 分配与池插入必须在同一把锁里

两核同时 spawn 不能撞 pid。现有 `task_pool::spawn()`（`src/scheduler/task_pool.cpp:36`）**先取号再插入**，属于「先可见、后构造」，与两阶段提交冲突。需要：

- 新增 detached 构造路径（不插入池），或
- 把插入推迟到 commit，并在同一临界区内完成「取号 + 插入」。

（`g_next_tid.add_ka(1)` 本身是原子的，但「原子取号」不等于「原子构造」。）

### 5.4 CR3 只在 commit 之后、首次运行之前装载

这样 prepare 失败的路径永远不会让一个半成品 AS 进过 CR3，`~AddressSpace` 的「CR3 还装着就别析构」警告不会触发。

---

## 6. 线程侧必须先补齐的四块上下文切换

「原子上下文指派」只完成一半；另一半是**切换时真正加载**：

1. **`IA32_FS_BASE`**：切进用户线程时 `wrmsr(IA32_FS_BASE, uctx->fs_base)`。现在没有加载点。
2. **FPU 初值不是 memset 0**：新线程要干净状态——`fninit` + `ldmxcsr 0x1F80` + XSAVE 出初始镜像。直接清零会得到 MXCSR=0（不符合 reset 值），且违反宪法 §3.4「清零 ≠ 构造」。
3. **内核栈**：每个用户线程都要 `priv_stack_base`（syscall/中断在里面跑），spawn 时一并分配，别等第一次陷入才发现没有栈。
4. **`AddressSpace` 引用计数**：所有线程共享一个 AS，当前类里**没有 refcount 字段**（`src/include/memory/AddresSpace.h:191`）。最后一个线程退出、且无人仍在该 AS 上运行时才能销毁——否则别的 CPU 还在跑就析构。这是 spawn/exit 的硬 bug，必须先补。

另外：

- `clear_child_tid` 的写必须在切走之前完成，且之后 `futex_wake`；顺序错了就是丢唤醒。
- `SPAWN_DETACHED` 线程退出直接回收；非 detached 线程靠 `clear_child_tid` join；进程必须走 zombie + `wait4`。
- FPU owner 跟踪（`gs->fpu_state`）要覆盖新线程的首次上 CPU。

---

## 7. 与 Unix 的语义分歧（故意如此，写死）

| Unix | SparrowOS v1 | 影响 |
|---|---|---|
| `fork()` 复制内存 | **不提供** | 守护进程 `fork+setsid` 写法不能直接移植；用 `process_spawn + SPAWN_DETACHED` |
| `execve` 换映像 | **不提供** | shell 的 `exec cmd` 改成 `spawn + wait`；进程永远不能「变成」别的程序 |
| `clone` 一个调用管两种 | 拆成 `thread_spawn` / `process_spawn` | 语义更清晰，牺牲 clone flag 兼容性 |
| `fork` 后子进程继承 fd | 通过 `fd_actions` **显式**传递 | 更安全，但「隐式继承」的程序要改 |

这些是**故意**的。别哪天有人提「我们补个 fork 吧」——那是 v2 的 COW 账，不是 v1 的债。

---

## 8. 落地顺序

| 阶段 | 内容 | 前置 |
|---|---|---|
| M2 | initramfs 查表 + ELF loader + bootstrap 装载 pid 1 | Tier A |
| **S1** | `thread_spawn` | M2 + §6 四块上下文切换 |
| **S2** | `process_spawn` + `fd_actions` + `wait4` | S1（复用 ctx builder）+ loader |

先线程后进程：`thread_spawn` 只需在**已有 AS** 里落一个 ctx，把「原子上下文指派 + FS_BASE + FPU + 内核栈 + AS refcount」在最小场景验证掉；`process_spawn` 复用它的帧构建，再叠加 AS/loader。反过来做，进程创建和 loader 的 bug 会混在一起。

### 验收判据

- **S1**：pid 1 起两个线程，各自 `write` 交错输出，`clear_child_tid` + futex join 成功；一个线程被 `exit` 终止不影响另一个。
- **S2**：用户 shell 用 `process_spawn` + `wait4` 跑 `/bin/ls`；`fd_action` 把 stdout 接进管道，父进程读到内容。
- **失败路径**：给 `process_spawn` 一个不存在的路径 / 坏 ELF，必须返回 `-ENOENT` / `-ENOEXEC`，且 `getpid` 计数、内存占用、线程数均无增长。

---

## 9. 代码锚点

| 内容 | 位置 |
|---|---|
| `int 227` 向量常量 | `src/include/arch/x86_64/Interrupt_system/fixed_interrupt_vectors.h:43` |
| 入口门 DPL=3 / 软中断挂表 | `src/arch/x86_64/Interrupts/x86_vecs_deliver_mgr.cpp:156,229` |
| 入口 C++ 空桩 | `src/arch/x86_64/Interrupts/exceptions_handler.cpp:142` |
| 中断帧结构 | `src/include/arch/x86_64/abi/pt_regs.h:112` |
| per-task 用户上下文袋 | `src/include/Scheduler/task.h`（`u_ctx_t`） |
| task 池 | `src/include/Scheduler/task_pool.h`、`src/scheduler/task_pool.cpp:36` |
| 地址空间 | `src/include/memory/AddresSpace.h:191` |
| initramfs 格式 / 查表 | `src/include/initramfs/fs_format.h`、`src/init/initramfs_lookup.cpp` |
| kernel 侧 initramfs 句柄 | `src/include/abi/boot.h:69` |
| 用户 GS 入口 swapgs | `src/arch/x86_64/Interrupts/Sysdef_exception_entries.asm:89` |
| 阻塞唤醒两段式 | `src/include/Scheduler/bq_system.h` |

---

## 10. 待设计方拍板

1. `thread_ctx` 是否一次性给全 GPR，还是 v1 只给 `rip/rsp/rflags/fs_base` + `rdi/rsi`（更小的 ABI 面）。
2. `process_spawn` 返回 pid 还是「进程句柄」（后者便于未来的 pid 复用防护）。
3. v1 是否支持 `SPAWN_FROM_BLOB`（用户态 loader），还是只认 `path`。
4. `SPAWN_SUSPENDED` 要不要——它与原子性冲突，建议 v1 不要。
5. `fd_action` v1 的动作集合（提案：`DUP2` / `CLOSE` / `OPEN_CONSOLE`）。
6. 默认用户栈大小与内核栈大小。
7. pid / tid 是否共用同一计数器（当前 `g_next_tid` 单一来源）。
8. 是否把 `initramfs_lookup` 提升为 kernel/init 共享模块（涉及搬家 commit）。
