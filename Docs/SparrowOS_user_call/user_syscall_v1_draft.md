# 用户态系统调用 v1 子集 设计草案

> 草案 — 2026-11-30
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，随时可被设计方一句话覆盖。
> 决策上下文在 git log；本文件只写「当前讨论到哪」。
>
> 配套：`Docs/SparrowOS_user_call/spawn_thread_process_draft.md`（进程/线程创建原语）
> 路线图：`Docs/Strategy/2026-12-04_单进程单线程优先路线图_draft.md` ——
> **E1** 以 `mmap`/VFS/页缓存为主；`pipe2`/`futex`/线程属 **E2**；
> 完整 `sparrow_process_spawn`/`wait4` 属 **E3**，E1 不暴露。
> 编号参照源：`linux-7.3.5/arch/x86/entry/syscalls/syscall_64.tbl`
> errno 参照源：`linux-7.3.5/include/uapi/asm-generic/errno-base.h`、`errno.h`

---

## 0. 定位

SparrowOS 不追求 Linux 二进制兼容，目标是 **Unix 源兼容**：
同一份 POSIX 形状的用户程序，重编译后能跑。为此只保留四件事：

1. 相同的**系统调用编号**；
2. 相同的**寄存器传参约定**；
3. 相同的**结构体字节布局**（暴露出去的 uapi 子集）；
4. 相同的 **errno 数值**。

内部实现（KURD 错误码、调度器、内存管理）保持 SparrowOS 自己的形状，**不向 ABI 渗透**。

### 0.1 v1 的对象宇宙（关键边界）

**v1 只处理内存型对象。没有 inode，没有 dentry，没有 path 解析。**

| 对象 | v1 形态 |
|---|---|
| 控制台 | fd 0/1/2，由加载器预开 |
| 管道 | 内核环形缓冲 + 两个等待队列 |
| 匿名内存 | `AddressSpace` 的低半区映射 |
| 共享匿名内存 | 同一物理页映射进多个 AS（Tier C 可选） |
| 定时器 | `ktime` + 阻塞队列 |
| 程序来源 | initramfs 扁平表（`/init`、`/bin/sh`…），不是文件系统 |

推论：**任何绕不开 VFS 的调用，v1 一律 `-ENOSYS`**。这不是偷懒，是为了把「进程/线程/内存/时钟」四条主线和「文件系统」这条支线解耦，各自独立推进。

---

## 1. ABI 元规则（先于任何调用清单）

| 项 | 规定 | 理由 |
|---|---|---|
| 入口 | 只用 `int 227`（`USER_ABI_ENTER`），不接 `syscall/sysret` | 已有设计；硬件自动完成栈切换 |
| 编号寄存器 | `rax` | Linux 同构 |
| 参数寄存器 | `rdi, rsi, rdx, r10, r8, r9`（依次第 1–6 个） | Linux 同构 |
| 返回寄存器 | `rax` | Linux 同构 |
| clobber 声明 | 对外声明 `rcx` / `r11` 被破坏 | `int` 实际保留它们，但为将来换 `syscall` 留门 |
| 返回值 | 成功 = 非负值；失败 = `-errno`，落在 `[-4095, -1]` | Unix 硬契约 |
| errno 数值 | 逐字照抄 `asm-generic/errno-base.h` + `errno.h` | errno 是 ABI 的一部分 |
| 编号分配 | 已实现的调用沿用 Linux x86_64 编号；私有调用进 `0x1000+` | 可直接对账、diff |
| 编号稳定性 | **只追加，不复用**；废弃的返回 `-ENOSYS`，不改语义 | 迭代不破坏旧用户程序 |
| 结构体 | 暴露的 uapi 结构逐字节照抄 Linux | 用户态可拿 Linux 头文件编译 |

### 1.1 KURD → errno 的唯一转换点

宪法 §3.2 要求内核函数返回 `KURD_t`。系统调用**边界**是 ABI，返回 `-errno`。

```
handler（内部）  →  KURD_t
dispatcher（唯一）→  kurd_to_errno()  →  int64_t（-errno 或非负结果）
```

**全系统只有 dispatcher 一处产生 errno。** 任何 handler 自己拼 `-EINVAL` 都算违规——否则 errno 语义会随实现漂移，无法审计。

### 1.2 指针纪律

- 所有用户指针必须经 `copy_from_user` / `copy_to_user`，按当前任务的 `AddressSpace` 做区间检查。
- 禁止裸解引用。哪怕 v1 只有内核页表，也要走这两个函数——否则将来开 SMAP 要全量重写。
- 失败一律 `-EFAULT`，不 panic。

### 1.3 重启语义

`int 227` 的机器码是 `CD E3`，**2 字节**。中断帧里的 RIP 已指向下一条指令。

- v1 没有信号投递，因此**不做自动重启**，`read` 只会在「有数据 / EOF / 真错误」三种情况下返回。
- 若将来引入 `ERESTARTSYS`，重启点固定为 `frame->rip -= 2`。这个数字写死在这里，不留给下一个人猜。

### 1.4 未实现调用的行为

- 编号未实现 → `-ENOSYS`。
- **限流记一条日志**（同一个编号只记一次），用于发现 libc 在探测哪个调用。
- 绝不「猜一个近似实现」返回成功。

---

## 2. v1 调用清单（提案）

> 编号全部为 Linux x86_64 编号，已对 `syscall_64.tbl` 核对。

### Tier A — 最小闭环（10 个）

先证明「入口 / 返回 / 拷贝 / 阻塞 / 唤醒 / 时钟」六件事。

| nr | 名字 | v1 语义 | 内核落点 |
|---|---|---|---|
| 0 | `read` | 只认 fd 0 / 管道读端；无数据则阻塞 | i8042 事件 → 阻塞队列唤醒 |
| 1 | `write` | 只认 fd 1/2 / 管道写端；允许短写 | `kout` / textConsole |
| 3 | `close` | 释放 fd 表项；最后一个引用时销毁对象 | per-task fd 表 |
| 24 | `sched_yield` | 主动让出 | 现有 `int 226` 路径 |
| 39 | `getpid` | 返回线程组 id | task |
| 186 | `gettid` | 返回当前线程 id | task |
| 60 | `exit` | 终止**当前线程** | 调度器 set_dead / zombie |
| 231 | `exit_group` | 终止**整个进程** | 同上 + 组内广播 |
| 228 | `clock_gettime` | `CLOCK_MONOTONIC` / `CLOCK_REALTIME` | `ktime` + `wall_clock_point_t` |
| 35 | `nanosleep` | 阻塞到指定相对时间 | `ktime` 每核 deadline 队列（`kthread_sleep_hres`）|

**判据**：静态程序 `write(1, "hello\n")` 后 `nanosleep(1s)`。

### Tier B — 让 libc 能初始化（10 + 平凡项）

| nr | 名字 | v1 语义 | 备注 |
|---|---|---|---|
| 9 | `mmap` | **只支持** `MAP_PRIVATE|MAP_ANONYMOUS`（Tier C 加 `MAP_SHARED|MAP_ANONYMOUS`） | `AddressSpace::enable_low_half_vm_interval` |
| 11 | `munmap` | 释放区间 | 同上 |
| 10 | `mprotect` | 改权限（guard page / RELRO） | 同上 |
| 12 | `brk` | 堆顶伸缩 | 单独一段 VM |
| 158 | `arch_prctl` | 只做 `ARCH_SET_FS(0x1002)` / `ARCH_GET_FS(0x1003)` | **TLS 必需** |
| 229 | `clock_getres` | 返回粒度 | 常量即可 |
| 230 | `clock_nanosleep` | 支持 `TIMER_ABSTIME` | 复用 nanosleep |
| 218 | `set_tid_address` | 记录 clear_child_tid | 线程退出时清零 + futex 唤醒 |
| 102/104/107/108 | `getuid/getgid/geteuid/getegid` | 恒返 0 | libc 启动会摸 |
| 110 | `getppid` | 返回父 pid | |
| 63 | `uname` | `sysname="SparrowOS"` 等 | 版本探测 |

**判据**：musl 静态编译的 hello-world + `malloc` + TLS 能跑。

> 建议：v1 **不自己写 libc**，直接移植 musl，只把 `syscall` 内联汇编换成 `int $227`。
> 上面的清单恰好就是 musl 的启动序列所需。glibc 不碰——它启动期要摸 `rt_sigaction` / `rseq` / `prlimit64` / `getrandom` 一大串。

### Tier C — 内存型 IPC（v1.5）

| nr | 名字 | 备注 |
|---|---|---|
| 293 | `pipe2` | 纯内存对象，是「阻塞/唤醒/短读/EOF」最便宜的靶子；shell 管道前提 |
| 292 | `dup3` | 重定向必需（`2>&1`） |
| 72 | `fcntl` | **只做** `F_GETFD/F_SETFD/F_DUPFD/F_GETFL/F_SETFL(O_NONBLOCK)` |
| 7 | `poll`（或 271 `ppoll`） | 管道 + 控制台等待入口 |
| 202 | `futex` | **只做** `WAIT/WAKE/WAIT_BITSET`；pthread join 前提 |

可选加分：`319 memfd_create` + `77 ftruncate` + `8 lseek` —— 在无 VFS 前提下拿到「内存文件」语义，复用 fd 层测 `pread/pwrite/mmap MAP_SHARED`。

### 明确不进 v1

| 调用 | 原因 |
|---|---|
| `open/openat/stat/readlink/chdir/getcwd` | 必须有 VFS；这是「内存宇宙」的另一侧 |
| `socket/connect/send/recv` | 需要网络栈；SpDB 走私有调用 |
| `rt_sigaction/rt_sigprocmask/rt_sigreturn` | 异步语义 + 用户栈信号帧 + 现场恢复，仅次于进程的第二块硬骨头。v1 一律 `-ENOSYS`；副作用：Ctrl-C 打断不了程序 |
| `select/epoll_*` | v1 只有控制台，`poll` 够用 |
| `shmget/shmat` | 用 `mmap MAP_SHARED|MAP_ANONYMOUS` 替代，不做 SysV IPC |
| `ioctl` | 只做白名单（`TCGETS/TCSETS/TIOCGWINSZ`）让 `isatty()` 可用，其余 `-ENOTTY` |
| `fork/execve` | 见 `spawn_thread_process_draft.md`：用原子 `process_spawn` 替代 |
| `rseq/prlimit64/getrandom` | glibc 才需要；musl 可缺 |

### 明确不从 Linux 抄的东西

1. **历史沉积**：`open` vs `openat`、`stat` vs `newfstatat` vs `statx`、`dup` vs `dup3` —— 只实现现代单一形式（`openat` / `newfstatat` / `dup3` / `pipe2` / `ppoll`）。编号沿用是为了「同名同号」，不是为了背包袱。
2. **`/proc`、`/sys` 伪文件系统**：信息暴露走显式调用，不绕成文件。
3. **300+ 的调用面**：迭代靠 `-ENOSYS` + 特性位，不靠一次铺满。
4. **vDSO**：v1 不做，`clock_gettime` 走真陷入。
5. **32 位 compat / x32**：不做。

---

## 3. 私有调用段（`0x1000+`）

| 段 | 用途 |
|---|---|
| `0x1000–0x100F` | 自描述 / 调试 |
| `0x1010–0x101F` | 虚拟化 |
| `0x1020–0x102F` | 进程 / 线程 |

v1 落地：

| nr | 名字 | 说明 |
|---|---|---|
| `0x1000` | `sparrow_abi_version` | 返回 ABI 主次版本 + **已实现调用位图** |
| `0x1001` | `sparrow_klog_write` | 直接进环形日志（调试用） |
| `0x1002` / `0x1003` | `spdb_send` / `spdb_recv` | 以太网 SpDB 流，替代 socket |
| `0x1010` / `0x1011` | `vcpu_create` / `vcpu_run` | 后续虚拟化 |
| `0x1020` | `sparrow_thread_spawn` | 见配套草案 |
| `0x1021` | `sparrow_process_spawn` | 见配套草案 |

`sparrow_abi_version` 是「边实现边迭代」的关键：用户库**运行时探测**，不靠编译期假设。

---

## 4. 落地前必须先有的四块内核设施

1. **`copy_from_user` / `copy_to_user`** —— 按 `AddressSpace` 区间检查，统一 `-EFAULT`。
2. **per-task fd 表** —— v1 固定 64 项 + 引用计数足够；0/1/2 由加载器预开成 console 对象。对象带类型标签：`console | pipe_read | pipe_write`。
3. **dispatch 表** —— `syscall_table[nr]`，越界/空槽 → `-ENOSYS`；参数从 `x64_standard_context_v2` 取（入口帧已完整）。
4. **阻塞 + 唤醒接线** —— `read` 在控制台上必须能睡（`block_if_equal` + 两段式唤醒），i8042 事件负责唤醒。这条线不通，`read` 只能忙等。

> 现状锚点：`user_abi_cpp_enter` 目前是空桩（`src/arch/x86_64/Interrupts/exceptions_handler.cpp:142`）。
> 入口门 DPL=3 已装好（`src/arch/x86_64/Interrupts/x86_vecs_deliver_mgr.cpp:156`），
> 软中断表也挂了（同文件 `:229`）。缺的是分发与具体调用。

### 4.1 初始栈与 auxv（与 spawn 共享的契约）

用户初始栈布局（高地址 → 低地址）：

```
[strings] [padding] [AT_NULL] [auxv…] [NULL] [envp…] [NULL] [argv…] [argc]
```

- `AT_PAGESZ`、`AT_ENTRY`、`AT_RANDOM`、`AT_PHDR`（静态可省）、`AT_UID` 必须给；
- `AT_RANDOM` 供 musl 的栈保护种子；
- 16 字节对齐；
- 详细字段与校验见 `spawn_thread_process_draft.md` §4。

---

## 5. errno 子集（v1 可能返回的）

| errno | 触发场景 |
|---|---|
| `EFAULT` | 用户指针越界 / 不可读 |
| `EINVAL` | 参数非法（flags 冲突、未知 clock id 等） |
| `ENOSYS` | 未实现的编号 |
| `EBADF` | fd 越界 / 类型不符（管道读端写了） |
| `EAGAIN` | `O_NONBLOCK` 下无数据 |
| `ENOENT` | initramfs 查不到程序（process_spawn） |
| `ENOEXEC` | ELF 非法（非 x86-64 / 非静态 / 段越界） |
| `E2BIG` | argv/envp 总量超限 |
| `ENOMEM` | 地址空间 / 栈 / 内核栈分配失败 |
| `ECHILD` | `wait4` 无子进程 |
| `ESRCH` | 目标 tid/pid 不存在 |
| `ETIMEDOUT` | 定时类调用超时 |
| `EOPNOTSUPP` | 合法的但 v1 不支持的扩展标志 |
| `ENOTTY` | ioctl 不在白名单 |

映射表在 `kurd_to_errno()` 里，header-only 常量 + 一张 switch，便于逐条审。

---

## 6. ABI 探测程序（把 initramfs 变成 ABI CI）

用户态程序 `initramfs:/tests/sysprobe`：

```
对 v1 每个编号依次调用（传最小合法参数）
→ "nr=9   mmap    PASS"
→ "nr=202 futex   ENOSYS"
→ "nr=0   read    EFAULT"
```

与 `Tools/kshell-ci` / TCG 串口输出比对，作为**系统调用一致性回归**：

- 新增调用 → 探测程序加一行；
- 改 errno 映射 → diff 立刻可见；
- 换 `copy_from_user` 实现 → `EFAULT` 用例兜住。

这是「重打 initramfs 便宜」这一前提最直接的兑现。

---

## 7. 验收判据

| 阶段 | 判据 | 不通过就停 |
|---|---|---|
| Tier A | 静态程序 `write` + `nanosleep`，串口可见 | 入口/返回/阻塞任一不通 |
| Tier B | musl 静态 hello-world + malloc + TLS | `arch_prctl` / `mmap` 语义错 |
| Tier C | `ls \| wc` 形态的两进程管道 | `pipe2` / `poll` / 阻塞唤醒有丢失 |
| 全程 | `sysprobe` 输出无意外 `ENOSYS` | 编号/errno 漂移 |

---

## 8. 待设计方拍板

1. fd 表规模（提案：64）。
2. 是否 v1 就引入 `memfd_create`（把「内存文件」纳入对象宇宙）。
3. `ioctl` 白名单是否含 `TIOCGWINSZ`（影响 shell 宽度）。
4. Tier C 是否在 v1 冻结前必须完成，还是允许 v1 只到 Tier B。
5. 是否采用 musl 作为 v1 的事实标准 libc（影响「验收」定义）。
