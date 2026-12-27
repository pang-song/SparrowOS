# SparrowOS UABI 版本规划草案（内部能力代际）

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 草案 — 2026-12-11 重写（原版 2026-12-07）
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，随时可被设计方一句话覆盖。
> 决策上下文在 git log；本文件只写「版本号怎么编、能力按什么顺序上、每代实际交付了什么」。
>
> **2026-12-11 重写原因**：原表把 0.1 写成「libc 能力代」、0.3 写成「线程/futex」，
> 与 git 实际交付脱节（0.1 已经完成 FPU / TLS / 输出 / 线程 / futex）；0.0.3 的页缓存骨架
> 未落地，被 0.2 吸收。本次按实际重写，并把 0.2 之后的规划按设计方 2026-12-11 拍板落到表里。
>
> 关联：
> - `Docs/SparrowOS_user_call/direct_syscall_abi_draft.md`（直接系统调用层 ABI）
> - `Docs/SparrowOS_user_call/mmap_munmap_exit_v0.0.0_draft.md`（0.0.0 的首批调用）
> - `Docs/SparrowOS_user_call/user_program_profile_v0.0_draft.md`（v0.0 用户程序约束）
> - `Docs/SparrowOS_user_call/user_elf_abi_v0.0.0_draft.md`（v0.0.0 ELF ABI + 加载约束）
> - `Docs/SparrowOS_user_call/user_process_exit_reap_draft.md`（exit/reap 实现标准）
> - `Docs/SparrowOS_user_call/ummu_proxy_binding_draft.md`（proxy/binding 模型，0.0.2 mprotect/部分 munmap 根基）
> - `Docs/SparrowOS_user_call/fpu_xstate_storage_draft.md`（0.1 FPU 存储与切换）
> - `Docs/SparrowOS_user_call/tls_fs_gs_0_1_draft.md`（0.1 TLS）
> - `Docs/SparrowOS_user_call/spawn_thread_process_draft.md`（0.1 线程 / 0.4 进程）
> - `Docs/SparrowOS_user_call/futex_0_1_draft.md`（0.1 futex）
> - `Docs/SparrowOS_user_call/console_ring_0_1_draft.md`（0.1 write / 输出环）
> - `Docs/SparrowOS_user_call/initial_stack_auxv_study_draft.md`（初始栈，**未落地**）
> - `Docs/SparrowOS_user_call/elf_fork_exec_survey_draft.md`（0.4 双轨制的实测依据）
> - `Docs/vfs/vfs_0_2_draft.md`（0.2 世代实现草案：VFS/页缓存/RavenFS/tmpfs/swap）
> - `Docs/Strategy/2026-12-04_单进程单线程优先路线图_draft.md`（E1/E2/E3 的原始排序）
> - `Docs/ravenfs/README.md`（RavenFS 真值在独立仓，内核侧现状）
> - `Docs/Sched/task_v3设计.md`（执行模型）

---

## 0. 定位：版本号管 ABI，代际管路线

必须分开两个东西：

| | 管什么 | 何时动 |
|---|---|---|
| **UABI 版本号** | 用户程序能依赖的契约（调用号、class、寄存器、语义、errno、结构体布局） | 只有**用户可见契约**变化才动 |
| **能力代际** | 内部里程碑（FPU、VFS、线程、进程、网络） | 按工程顺序推进，**不一定**动版本号 |

直接后果：**「解禁 FPU」本身不是 ABI 变更**。`mmap/munmap/exit` 的契约没变，
所以不能为了 FPU 单开一个 minor。它和 TLS、输出、线程、futex 同属 0.1 的
「运行能力代」——其中真正扩了 ABI 的是 `arch_prctl` / `write` / `exit_group` /
`thread_spawn` / `futex`。

---

## 1. 三段号语义

```
major . minor . patch
  │       │       └── 兼容增补：新调用 / 新 flag / 语义不变的行为补齐
  │       └────────── 能力代：新调用族 / 新执行模型 / 新 ABI 面
  └────────────────── 架构代际：颠覆级变化（换入口机制、换 class 编码、执行模型重写）
```

| 位 | 触发条件 | 例子 |
|---|---|---|
| `major` | 旧用户程序**必须重写**才能跑 | 从 `int 227` 换 `syscall`；class 编码重排；进程模型重写 |
| `minor` | 新增一类能力，旧调用语义不变 | VFS 代、进程代、网络代 |
| `patch` | 同一能力代内的兼容增补 | 新调用、新 flag、部分 munmap、懒分配 |

### 1.1 兼容政策

- **同一 major 内，旧调用语义不变**；
- **新调用只追加，编号不复用**；废弃返回 `-ENOSYS`；
- **改某个调用的 class = 破坏性变更**（要么 major，要么新 nr）；
- **errno 映射、结构体字节布局变更 = 破坏性变更**；
- 用户程序可通过 `sparrow_abi_version` 探测版本与已实现位图（**尚未实现**，见 §11）。

### 1.2 minor 跳号规则（2026-12-11 增补）

- **minor 是代际标签，允许跳号**：能力被更早世代吸收时，原编号标记为「空号」，不重新分配。
- 原因：大量既有文档/commit 用「0.4 = 进程代」做锚点；把 0.4 改回 0.3 会让全部引用失锚。
  跳号是一次性成本，重编号是长期成本。
- 空号在 §6 明确登记；任何「复用空号」的提议都要单独拍板并改本节。

---

## 2. 世代表（2026-12-11 重写）

> 核心原则：**MM 先啃；VFS 不再等 libc；线程被 0.1 提前吃掉；进程与网络分开。**

| 版本 | 名字 | 核心命题 | 新增 ABI 面 | 状态 |
|---|---|---|---|---|
| **0.0** | UMMU | 地址空间与页记录：mmap/munmap/exit → 懒分配 → VMA 增补 | `mmap/munmap/exit`(0.0.0)、`mprotect/brk/部分 munmap`(0.0.2) | ✅ 0.0.0–0.0.2 落地 |
| **0.1** | **运行能力代**（原「libc 能力代」改名） | 让用户程序真正跑起来：FPU + TLS + 输出 + 线程 + futex | `arch_prctl`、`write`、`exit_group`、`thread_spawn`、`futex_wait/wake` | ✅ 落地（libc 启动链除外） |
| **0.2** | **VFS / RavenFS 2.0** | 文件对象 + 页缓存 + 路径最小面 + RavenFS 完全体 + initramfs 溶解 + 特殊设备 + **swap（末尾）** | `openat/read/write/close/lseek/fstat/fsync/getdents64`、file-backed `mmap`、设备节点、`swapon/swapoff` | 🚧 本文规划（实现见 `vfs_0_2_draft.md`） |
| **0.3** | （空号） | 原「单进程多线程」被 0.1 提前完成 | — | ⏭️ 跳过，不重新分配 |
| **0.4** | **多进程** | clone/exec/process_spawn 双轨制 + 进程/线程间信号量 | `clone`、`execve`、`process_spawn`、`wait4`、`pipe2`、`sem_*` | 规划 |
| **0.5** | **网络栈**（待拍板） | L3/L4 最小面 + socket fd | `socket/bind/connect/sendto/recvfrom/poll` | 待拍板（见 §8） |
| **1.0** | **Linux 兼容** | 动态链接器 + libc 全面转向 Linux 语义 | — | 远期 |

### 2.1 关键顺序变化与理由

1. **VFS 从「libc 之后」提前到 0.2**：原 §2.1 的理由是「压 VFS 要用 shell/工具，绕不开 musl，
   musl 绕不开 FPU」。0.1 已经交付 FPU/TLS/线程/futex，测试件可以全部 freestanding +
   多线程，这个前置已消失。**0.1 的价值正是「证明不靠 libc 也能把底层全链路跑通」**。
2. **0.1 从「libc 能力代」改名「运行能力代」**：实际交付的是运行所需的底层能力，
   不是 libc 本身。初始栈/auxv 和 libc 启动链都未落地（§4.2）。名字改了，内容才诚实。
3. **0.3 被 0.1 吸收**：`thread_spawn` / `exit_group` / 组终止 / `futex` 都已在 0.1 完成，
   原 0.3「单进程多线程」不再需要独立世代。
4. **0.4 保持编号**：进程代沿用既有文档的「0.4」锚点（见 §1.2）。
5. **网络栈放 0.5 的前提是 0.4 的 fd 表与多进程**：socket 本质是「带协议的 fd」，
   没有 fd 表和进程回收，socket 生命周期无处安放。

---

## 3. 0.0 世代（UMMU）—— 实际交付

> 0.0 的用户程序按 `user_program_profile_v0.0_draft.md` 构建：
> freestanding C++，无 FPU/libc/TLS，严格 ELF ABI，静态链接。
> 加载器与严格 ELF ABI 见 `user_elf_abi_v0.0.0_draft.md`。

| 版本 | 实际内容 | 关键提交 | 状态 |
|---|---|---|---|
| **0.0.0** | `int 227` 分发器、`mmap`（立即分配匿名）、`munmap`（整段）、`exit`（zombie + 收尸）、UMMU 实体层 + 用户 VA 空洞分配器、`uexec`、用户 fault 兜底 | `8312110`、`d9b29e5`、`ee37298` | ✅ |
| **0.0.1** | 匿名 mmap 懒分配 + 用户 `#PF` upcall；用户栈 8 MiB 区间 + `#PF` 懒分配；PT_LOAD 懒分配 | `b5a37f7`、`52907f7`、`7736af3`、`b8443a8` | ✅ |
| **0.0.2** | `mprotect`、`brk`、部分 `munmap`（按页拆分）；proxy 共享/refcount + split/sweep/protect | `c9f94d6`、`e17c4cf` | ✅ |
| **0.0.3** | host / content_tree 抽象 + 页缓存骨架（RAM-backed 伪文件） | — | ❌ **未落地，被 0.2.0 吸收** |

### 3.1 0.0.3 的去向（重写说明）

- 现状：`proxy` 曾是「背衬对象」的雏形，但**没有独立的页缓存索引**。
  **`vm_object` 命名已退役**，该角色由
  `Docs/MemoryManagement/content_tree_draft.md` 的 **host（背衬持有者）+ content_tree
  （池化页元数据）** 承接。
- 结论：原 0.0.3 的「RAM-backed 伪文件 + 页缓存骨架」不做成独立世代，
  **并入 0.2.0**（VFS 骨架的第一步）。理由：页缓存的自然宿主是 inode/file，
  先有 RAM-backed file 再换 backing，比先造一个没有消费者的抽象更实在。
- **0.2.0 之前有一个不改 UABI 的内部重构跳 `H1`（解 proxy）**：抽离 `mem_access_proxy_t`，
  binding 直连 `content_host_t`，页元数据进 `content_tree`，只落 `pure_mem_t` 后端，
  用户可见行为零变化。施工与验收见 `Docs/MemoryManagement/h1_de_proxy_draft.md`；
  它不占版本号（§0 / §9）。
- **H1.5（content_tree 页索引 RBTree -> XArray）同样是不改 UABI 的内部基座跳，不升 major/minor。**
  施工与验收见 `Docs/MemoryManagement/h1_5_xarray_draft.md`；用户可见行为零变化。

---

## 4. 0.1 世代（运行能力代）—— 实际交付

### 4.1 已落地清单

| 能力 | 关键提交 | 交付内容 |
|---|---|---|
| **FPU 解禁** | `1ec22c3`、`386aca5`、`fc8b9f9` | boot 探测/XCR0 剪枝/全局模板；每任务 xstate 懒分配；`XSAVES/XRSTOR` 切换；`#NM`/`#MF` 入口与斩杀；内核无向量指令门禁 |
| **TLS（FS/GS）** | `4ed43b7`、`4caf84f`、`163bbfb` | `arch_prctl` SET/GET FS/GS；逐 task 保存恢复 base；FSGSBASE 统一关闭 |
| **输出环 `write`** | `8aa0f18`、`22f84bf`、`1b18a9a` | fd 1/2 → 双 out ring；class 1 SHADOW 影子入口；环满阻塞与 drain 唤醒 |
| **`exit_group`** | `14e9b17` | `exit_group(231)` 复用 `do_exit` |
| **线程 1:N** | `cfd0855`、`8eaed3c`、`9c4ea7f` | `thread_spawn(0x1020)`；共享 AS；AddressSpace 引用计数；task_pool 两阶段提交 |
| **线程级退出** | `db86b5d`、`d1948c4` | `exit(60)` 改为线程语义；ring3 fault 改为线程级结算 |
| **组终止** | `64ab2a0`、`8d4b249`、`ac83568`、`c555b9c` | `exit_group` 与 ring3 致命 fault 同源；主动唤醒睡眠者；`#PF` ummu kill 出口 |
| **futex** | `5e32a9a`、`3eafb9b`、`7e78a75`、`b3b8205` | `futex_wait`(0x1002, class 2) / `futex_wake`(0x1003, class 1)；64 位字；侵入式等待队列；TCG/KVM/实机验收 |

> **2026-12-15 线程 CPU 掩码 + 取当前核（同代补票，不改调用号/class）**：
> - `thread_spawn`（nr 0x1020，class 1 SHADOW）的 `sparrow_thread_ctx` 末尾
>   追加 `uint64_t cpu_mask`（偏移 168，`sizeof` 168→176 B）；设计方拍板直接
>   改结构体大小、**不做旧 168 B 兼容 flag**，旧用户程序须重新编译（`{}` 零
>   初始化自动扩至 176 B）。`cpu_mask` 位 i = 允许 CPU i；0 = 不限制、不继承
>   leader 掩码；高位出 online 核 → `-EINVAL`；flag 仍只有 `SPAWN_DETACHED=1`
>   / `SPAWN_IMMEDIATE=2`，不新增 flag。实现见 `src/user/syscall.cpp`
>   `do_thread_spawn`；设计见 `thread_cpu_mask_getcpu_draft.md` §2。
> - kshell 进程启动命令支持可选 `--mt_cpu_mask 0x<hex>`（前后位置都接受；hex 必须
>   `0x`/`0X` 前缀，1..16 位；0 = 不限制）；`pkg.affinity` 透传、`launch_pid` 按
>   掩码内当前核/最低置位核选。原 `uexec --mt_cpu_mask` 已于 2026-12-18 跳 4
>   随命令退役，现由 `run ... --mt_cpu_mask` 继承。**不改用户 UABI 调用签名**。
> - 取当前核改走架构绑定：内核把逻辑 CPU 号写入每核 `IA32_TSC_AUX`，用户态
>   0.1 新增 `user_cpu_id()`（RDPID，缺失回退 RDTSCP；两者都无返回 `-1`），
>   `CR4_BASE_CLR` 显式清 TSD。**未新增 getcpu 系统调用**：`nr=309` /
>   `class 0 getcpu` / `user_mem::write_u32` 均未引入，调用号/class 表不变。
>   设计见 `thread_cpu_mask_getcpu_draft.md` §4。

### 4.2 明确未落地 / 延后

| 项 | 状态 | 去向 |
|---|---|---|
| **初始栈 + auxv** | ❌ 只有研究草案（`initial_stack_auxv_study_draft.md`），全仓无 `auxv` 实现 | **0.2 纳入**（2026-12-18 设计方决定）：由 kshell 群岛方案 D2 落地 Linux 初始栈契约（argv + envp + auxv，见 §4.3 与 `kshell_archipelago_multiproc_draft.md` §6） |
| **libc 启动链 / 静态 musl** | ❌ 未验证 | 1.0 |
| **动态链接 / `PT_INTERP`** | ❌ 不支持（`elf_validate` 只接受 `ET_EXEC`） | 1.0 |
| **信号投递** | ❌ 只有 fault 斩杀，没有 `rt_sigaction` 语义 | 0.4 之后 |
| **stdin / `read`** | ❌ 无输入源；`write` 只有 fd 1/2 | 0.2 随 VFS |

### 4.3 初始栈：形状 + Linux auxv 契约（2026-12-11 冻结形状；2026-12-18 扩到词表）

**栈帧形状**：

```
rsp 16 对齐；[rsp] = argc；argv[] + NULL；envp[] + NULL；auxv[] 以 {AT_NULL, 0} 结尾
```

2026-12-11 只冻结形状、词表暂留 `AT_NULL`；**2026-12-18 设计方决定 D2 细化到 Linux
auxv 契约**：栈上同时铺 args 和环境变量（envp 数据源由 kshell 提供），auxv 按 Linux
x86_64 词表补齐 `AT_PHDR/AT_PHENT/AT_PHNUM/AT_PAGESZ/AT_ENTRY/AT_UID..AT_EGID/
AT_SECURE/AT_RANDOM/AT_EXECFN/AT_BASE/AT_FLAGS/AT_HWCAP/AT_HWCAP2/AT_CLKTCK/
AT_PLATFORM/AT_NULL`。完整词表、失败口径与实现接口见
`Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md` §6（draft）。

---

## 5. 0.2 世代（VFS / RavenFS 2.0）

### 5.1 核心命题

**把「文件」变成一等对象**：用户程序通过 VFS 访问 RavenFS、initramfs、特殊设备；
页缓存成为 `read/write` 与 file-backed `mmap` 的**唯一抓页路径**；initramfs 从
「私有 blob + 查表」溶解成 VFS 中的一个早期挂载点。

### 5.2 ABI 面（建议，待设计方拍板）

> 编号沿用 Linux x86_64；class 归属按 `direct_syscall_abi_draft.md` 的语义选。
> 这张表是**建议清单**，不是已拍板的首次版本归属（宪法 §9：首次版本归属由设计方定）。

| 调用 | Linux nr | class 建议 | 说明 |
|---|---|---|---|
| `openat` | 257 | SHADOW | `AT_FDCWD` + 绝对路径先行；目录项后补 |
| `read` | 0 | SHADOW | 先文件；stdin 待输入源 |
| `write` | 1 | SHADOW | 从 fd 1/2 扩到任意 fd |
| `close` | 3 | SHADOW | |
| `lseek` | 8 | SHADOW | `SEEK_SET/CUR/END` |
| `fstat` / `newfstatat` | 5 / 262 | SHADOW | `struct stat` 字节布局按 Linux |
| `getdents64` | 217 | SHADOW | 依赖最小目录项 |
| `mkdir` / `rmdir` / `unlink` | 83 / 84 / 87 | SHADOW | 元数据改动；RavenFS 可能落盘（0.2.0.2 改：原建议 BLOCK，见下注） |
| `rename` / `link` / `symlink` | 82 / 86 / 88 | SHADOW | 命名空间；dcache 失效与键迁移（0.2.0.2 改） |
| `readlink` | 89 | SHADOW | RavenFS 目标可能需读 inode（0.2.0.2 改） |
| `chdir` / `getcwd` | 80 / 79 | SHADOW | 只改进程侧状态 |
| `truncate` | 76 | SHADOW | 释放 extent（0.2.0.2 改） |
| `mknod` | 133 | BLOCK | 设备节点（权限补课批次，不在 0.2.0.2） |
| `fallocate` | 285 | SHADOW | 预分配 / 打洞（0.2.0.2 改） |
| `statfs` | 137 | SHADOW | 只读汇总 |
| `fsync` | 74 | SHADOW | 真落盘，可睡眠（0.2.0.2 改） |
| `msync` | 26 | BLOCK | file-backed `mmap` 回写（0.2.2，不在 0.2.0.2） |
| file-backed `mmap` | 9（复用） | SHADOW | `MAP_SHARED/MAP_PRIVATE`，`MAP_ANONYMOUS` 保持不变 |

> `write` 的 class 已经是 SHADOW；`fsync/msync` 会等块 I/O，**原建议**走 BLOCK（可睡眠），
> 不塞进 SHADOW 的影子栈。xattr 整族不在 0.2（`-ENOSYS`）；`O_TMPFILE` 拍板不做
> （`openat` 带该标志返回 `-EOPNOTSUPP`）。二者都不占编号。
>
> **0.2.0.2 修正（D-d，2026-12-14，覆盖上表 BLOCK 建议）**：VFS 系列统一 class 1
> SHADOW。理由：RavenFS 的 dir/inode 元数据操作要失效对应 dcache 缓存、直接改磁盘，
> 元数据面也可能有 IO 阻塞；`mkdir/rmdir/unlink/rename/link/symlink/readlink/truncate/
> fallocate/fsync` 都会在 VFS 里拿 `kmutex`/`krwlock`/`i_rwsem`。class 2 BLOCK 分支
> 跑在 `user_syscall_dispatch`（int 227 的 IF=0 临界区）里，IF=0 下睡眠违反锁纪律
> §3.3 —— 因此不按「能否阻塞」选 BLOCK，而是统一走 priv_stack 影子上下文（IF=1）。
> 纯内存 tmpfs 理论上够 class 0 FAST，但**不为 tmpfs 单开 class 0 直通**：同一调用在
> RavenFS 上要落盘，为单一后端开第二条 class 路径就是额外复杂度；将来有测量数据证明
> VFS 接线是主要瓶颈，再单独讨论降级。本版 16 个调用**全部 SHADOW**，且按 D-a
> **权限不强制**（mode/uid/gid 只落字段、不参与判定），不产生权限契约。
> `mknod`(133) 与 `msync`(26) 不属本版 16 个，class 建议保持不变。

> **0.2.2 mmap 行为记录（2026-12-15，patch 内兼容增补；复用 nr=9 class=1 SHADOW）**：
> - **文件背衬 `MAP_PRIVATE` 落地**：`mmap` 允许无 `MAP_ANONYMOUS` 的
>   `MAP_PRIVATE` 文件映射（`fd>=0` + `offset` 页对齐，绑 `private_file_t` 私有
>   窗口；写不回源 inode、已播种私有页不随源写变化）。匿名 `MAP_PRIVATE` 语义不变。
> - **文件背衬 `MAP_SHARED` 落地（第四阶段）**：文件 `MAP_SHARED` 允许，直接绑
>   `inode_t` 页缓存 host（`host_off=offset`、`bytes=对齐后映射长度`）；与
>   `read/write/pread/pwrite` 共用同一页缓存 chunk（`write(fd)` 后映射可见；映射写
>   后 `pread`/另一 `MAP_SHARED` 映射可见）；写映射不扩展 `i_size`；`close`/`unlink`
>   后映射由 binding 持 `host.refcount` 保活，`munmap`/teardown 后 inode 才可销毁；
>   `truncate` 缩小 / `fallocate(PUNCH_HOLE|KEEP_SIZE)` 经 `host.rmap` 反查全部
>   shared binding，先撤 PTE/TLB 扣 `map_count` 再释放帧；`MAP_SHARED|MAP_ANONYMOUS`
>   仍 `-EOPNOTSUPP`。
> - **errno 口径**：`length==0` / 未知 prot/flags / 未对齐 offset / anon fd 或 offset
>   不等价 / 目录 fd → `-EINVAL`；长度或页数溢出 / hint 越界或无 VA 空洞 → `-ENOMEM`；
>   坏 fd / 非 anon 且 `fd==-1` → `-EBADF`；设备等特殊 inode → `-ENODEV`；
>   `PROT_READ` 对不可读 fd（`O_WRONLY`）→ `-EACCES`（`MAP_PRIVATE+PROT_WRITE`
>   不要求 fd 可写；`MAP_SHARED+PROT_WRITE` 需 fd 可写，`O_RDONLY` → `-EACCES`）；
>   `MAP_FIXED` / 未实现位按矩阵 `-EOPNOTSUPP`/`-EINVAL`。
> - **映射边界**：允许映射超过文件最后页（空文件 / `offset>=i_size` 仅建 VMA，
>   `file_bytes=0`；shared 绑 inode host 由 `range_page_ok` 允许）；访问落在
>   `page_off >= align_up(有效文件字节)` / `off >= i_size` 的不存在文件页走缺页
>   失败 kill（既有 #PF 口径）；最后部分页 `[i_size, page_end)` 尾零。
>   源 truncate 后已播种 **private** 私有页/PTE 不回查（版本边界），未播种的被截页
>   访问 kill；shared 映射被截页先失效后释放（访问越 EOF 页 kill）。
> - **munmap / mprotect 文件背衬**：整段/部分 `munmap` 与 `mprotect` 对文件背衬
>   放行（`munmap` 清 PTE/TLB + 扣 `map_count` + private 孤儿页回收、inode 共享页
>   缓存保留；`mprotect` split + 改 PTE prot，失败不半改元数据）。
> - **`msync` 仍不在 0.2.2**：不新增常量/shim/分派，保持移出本版（后续切片再议）；
>   文件背衬 `mmap` 调用号/nr 不新增，全部复用既有 `mmap`(9)/`munmap`(11)/
>   `mprotect`(10) class 1 SHADOW。

> **0.2.2.5 块设备 inode + bdev 页缓存兼容增补（2026-12-17，patch 内，无 major
> 变更；ref `vfs_0.2.2.5_bdev_inode_draft.md` §0.4/§4）**：
> - 新增/接线调用号（编号沿用 Linux x86_64，只追加不复用）：
>   - `mknod(path, mode, dev)` = 133（class 1 SHADOW；dev 32-bit，超范围 -EINVAL）；
>   - `msync(addr, length, flags)` = 26（class 1 SHADOW；**覆盖本表早先的
>     BLOCK 建议**：回写要等块 I/O，按 D-d 会睡眠的 VFS 调用不得走 class 2
>     IF=0 分支）；
>   - `ioctl(fd, cmd, arg)` = 16（class 1 SHADOW；cmd 低 32 位；arg 用户指针）。
> - 常量（`abi/usercall_abi.h`）：`SPARROW_S_ISBLK` 判定；`USER_MAP_NORESERVE`
>   = 0x4000（接受但无 overcommit 操作，anon/file 均接受，未知位仍 -EINVAL）；
>   `MS_ASYNC=1` / `MS_INVALIDATE=2` / `MS_SYNC=4`；`BLKSSZGET=0x1268`、
>   `BLKGETSIZE64=0x80081272`（0.2.2.5 唯一块设备 ioctl 白名单，其余含旧
>   `BLKGETSIZE` 一律 -ENOTTY，推迟 0.2.7）。
> - `mmap`(9) 复用不放新 nr：文件背衬放开 `S_IFBLK`（`MAP_SHARED` 绑共享
>   bdev inode 页缓存；`MAP_PRIVATE` 仍走 `private_file_t` 不回写源设备）。
> - 行为兼容：`open` 未登记 rdev → -ENODEV、`O_TRUNC` 块设备 → -EINVAL；
>   `msync` 对 tmpfs/private/anon no-op 成功，对 bdev shared 同步回写
>   （`MS_ASYNC` 本跳按同步完成，无异步 worker；`MS_INVALIDATE` 同步成功后
>   丢弃干净 resident 页）；`close` 仅在最后 file 引用释放时触发可选
>   `f_op->release` 回写。旧 0.2.0/0.2.1/0.2.2 调用语义不变。

### 5.3 子系统范围

1. **VFS 对象面（最小）**
   - `mount / inode / file / dentry` 四件套；`file` 持 offset + fops + refcount。
   - 路径解析：**先绝对路径 + 单挂载点**；`.`/`..`/符号链接在 0.2.4 前可拒绝或简化。
   - 不做完整 dentry 缓存；先保证 `openat` 能走通目录，不追求性能。
2. **页缓存**
   - `(mapping, index) → page` 索引；`read/write` 与 `mmap` 共用同一份页。
   - 读命中不发第二笔块 I/O；写后 `msync/fsync` 落盘。
   - 页状态机（locked/uptodate/dirty/writeback）+ 等待队列；锁序进 `Docs/LockDiscipline.md`。
3. **RavenFS 2.0（内核侧完全体）— 再征服再咬合运动**
   - 磁盘布局/结构真值以外部 `ravenfs/` 仓的 `Docs/disk_layout_v2.0.md` /
     `include/disk_struct_v2.0.h` 为准，**本仓只写移植与接线**。
   - **再征服**：把用户态 god 原型 + Linux KO 经验重新落成内核侧完全体驱动
     （四形态 extent 融合、按脏写回、owner/st_inode 契约都要带过来），
     不是简单接线、不是移植降级。
   - **咬合**：VFS 的 inode/dentry/file 形状与 RavenFS 的 256B packed inode、
     extent、dentry 树双向适配，不把任一方硬塞进对方的模子。
   - 移植性质是**环境移植**（分配器/容器/IO 后端/去 libc·mmap），不是算法移植。
   - 旧 Linux KO 的 D-1～D-18 缺陷台账是**检查表**，不是模板；逐条见 `vfs_0_2_draft.md` §6.5。
4. **initramfs 溶解**
   - 现状：init.elf 交付一段连续物理区间 + `file_entry` 表，内核走私有 `initramfs_lookup`。
   - 目标：内核把这段区间解析成**早期内存文件系统**（ramfs/tmpfs 形态）挂到 `/`，
     `run`/`wait`（原 `uexec`）与用户 `openat` 走同一条 VFS 路径；`initramfs_lookup` 退役。
   - 兼容：过渡期允许「旧 blob 解析一次进 inode」；但**不允许长期保留两条查表路径**。
5. **特殊设备战役**
   - `/dev/null`、`/dev/zero`、`/dev/console` 等：无页背衬的 inode + 私有 fops，
     共用同一套 fd/syscall 面，不另开系统调用。
   - BAR/GOP 的非页背衬 host（原 M5）与此同源但不同战役，可后置到 0.2.4 之后。
   - 具体清单（是否含 `/dev/random`、`/dev/tty`）待拍板。

### 5.4 建议切片（0.2.x，待拍板）

| 切片 | 内容 | 前置 |
|---|---|---|
| **0.2.0** | VFS core + tmpfs + fd→handle→object + `process::out[2]` 泛化 fd 表 + `openat/read/write/close/lseek/fstat` | 0.1 |
| **0.2.1** | 页缓存 + 块设备文件 + file-backed `mmap` + `msync` | 0.2.0 |
| **0.2.2** | RavenFS 2.0 只读挂载（superblock / 根 inode / `lookup` / `read`） | 0.2.1 |
| **0.2.3** | RavenFS 2.0 完全体（write/truncate/punch/fsync + 缺陷对照） | 0.2.2 |
| **0.2.4** | `/dev` 字符/块设备 + `/proc` 计数器 + `getdents64` / `.`/`..` | 0.2.0 |
| **0.2.5** | initramfs 溶解为 tmpfs 根 | 0.2.0 |
| **0.2.6** | swap 核心：`swapon/off`、swapfile extent、slot 分配、swap-out/in、kswapd、rmap | 0.2.1–0.2.3 |
| **0.2.7** | swap 硬化：RavenFS 多 extent、无递归、pin 规则、指标与 `/proc` 联动 | 0.2.6 |

> **进度权威入口（2026-12-27 注）**：上表是 0.2.x 的**建议首次版本**（规划口径，不因实现排期回写）；
> 当前实际切片排期/验收范围以 `Docs/vfs/vfs_0_2_draft.md` §11「0.2 切片（2026-12-13 重排）」与
> `Docs/vfs/vfs_stability_ledger_draft.md` §5「0.2.3 验收状态」为准（切片验收口径可能与本表建议版本号不同，
> 例如 0.2.3 当前切片为内存压力/回收与原盘 swap、RavenFS 只读/完全体后移，0.2.6 为 swap 硬化；
> 该差异由设计方拍板，**不移动本表“建议首次版本”，也不改任何 ABI 归属**）。

> 顺序理由（2026-12-11 设计方确认）：**tmpfs 先行**，用最便宜的后端把 VFS 契约证伪；
> **RavenFS 2.0 再征服再咬合运动**随后上场，只读先上、完全体后上；`/dev`、`/proc`
> 做多样性验证；initramfs 溶解为 tmpfs 根；**swap 收尾**。
> 详细实现见 `vfs_0_2_draft.md`。

### 5.5 明确不做（0.2）

- 多进程 / `fork` / `clone` / `execve`（0.4）；
- 动态链接 / libc（1.0）；
- 完整 dentry 缓存 / 符号链接 / 挂载命名空间；
- 网络文件系统；
- 信号投递。

> 注：**swap 不在「不做」之列**——已拍板放 0.2 末尾（0.2.6–0.2.7），实现见 `vfs_0_2_draft.md` §10。

### 5.6 验收（不通过就停）

1. **RavenFS 往返**：挂载 → 建文件 → 写 → truncate/punch → `fsync` → 卸载 → 重挂载 →
   读回一致；异常掉电模拟后 fsck-lite 通过。
2. **页缓存唯一路径**：读文件命中页缓存不发第二笔块 I/O；`mmap(MAP_SHARED)` 与 `read`
   看到同一份数据；`msync` 后落盘。
3. **initramfs 单一路径**：`run /tests/...` 与用户 `openat("/tests/...")` 走同一套 VFS；
   全仓 grep 不到第二条查表路径。
4. **特殊设备**：`/dev/null` 写丢弃、读返回 0；`/dev/zero` 读零；`/dev/console` 接当前输出环。
5. **freestanding 世代**：0.2 用户程序不链 libc，构建与 0.0/0.1 世代隔离；
   0.0/0.1 回归不挂。
6. **既有门禁**：TCG 过 `##KSH_READY##`；策略脚本 `RESULT=OK`；无 PANIC。

### 5.7 风险 / 止损

| # | 风险 | 止损 |
|---|---|---|
| R1 | 页缓存和 `mmap` 各有一套抓页逻辑 | 发现 `mmap` 绕过页缓存 → 停，统一到 content_tree |
| R2 | 同时做「VFS 抽象 + RavenFS 算法 + 页缓存」三件套，0.2 永不结束 | 每切片独立验收；连续两切片在补 FS 功能而非打通链路 → 砍范围 |
| R3 | initramfs 溶解后旧镜像起不来 | 保留「旧 blob 一次性解析」过渡，但设明确退役点 |
| R4 | 特殊设备把 `read/write` 语义撕成两套 | 设备只实现 fops，syscall 面不分支 |
| R5 | RavenFS 内核侧移植低估分配器/容器缺口 | 先按 `Docs/ravenfs/allocator_port_wheels_draft.md` 补齐轮子，再接线 |

---

## 6. 0.3 空号登记

- 原 0.3「单进程多线程」的能力已由 0.1 交付：`thread_spawn` / `exit_group` /
  组终止 / `futex` 全部落地。
- 因此 **0.3 标记为空号，不重新分配**（§1.2）。
- 若 0.2 与 0.4 之间需要插入能力（例如回收硬化），优先用 `0.2.x` patch；
  确需独立 minor 时，单独拍板是否复用 0.3，并同步修改本节与所有引用。

---

## 7. 0.4 世代（多进程）

### 7.1 核心命题

**原子进程创建 + POSIX 兼容双轨**。0.1 解决了「一个 AS 里多个线程」；0.4 解决
「多个 AS + fd 传递 + 回收」，并用两条轨道覆盖「原生」与「Linux 兼容」两种写法。

### 7.2 双轨制

| 轨道 | 原语 | 定位 | 验收 |
|---|---|---|---|
| **A 原生轨** | `process_spawn` + `wait4` + `pipe2` + fd actions | 无 fork/execve，原子创建；SparrowOS 自有程序的默认路径 | spawn 一个程序 → 管道接 stdout → `wait4` 收尸；连跑无泄漏 |
| **B 兼容轨** | `clone`（含 `CLONE_VM/CLONE_THREAD/CLONE_FILES/CLONE_FS`）+ `execve` | 面向 Linux 程序与 libc；`fork` 先做**全量复制**（非 COW）保语义，COW 后置 | `clone` 建线程/进程；`execve` 原地换映像；`fork` 全量复制后父子独立 |

> 依据：`elf_fork_exec_survey_draft.md` 实测——广泛跑现有 `/bin` 时 fork 是硬墙
> （约 11.6% 直接依赖）；原生 `process_spawn` 覆盖 `posix_spawn/system/popen` 形状，
> 但 `fork` 与原地 `execve` 必须由内核补轨道 B。双轨制是「不放弃原生优势，也不假装
> fork 不存在」的折中。

### 7.3 进程/线程间信号量

- 0.1 的 futex 已经在用户态自建出 mutex/empty/full 信号量（`futex_pc_acceptance_draft.md`）；
  0.4 要把它变成**跨进程可用**：
  - 匿名信号量：放在 `MAP_SHARED` 的 file-backed 映射上（依赖 0.2 的 file-backed mmap）；
  - 命名信号量：VFS 命名空间下的对象（如 `/dev/shm` 或专用 namespace），待拍板；
  - 内核只提供 futex 等待/唤醒，不在内核新造 `sem_t` 状态机；`sem_*` 是用户态封装。
- 明确不做：System V `semget/semop/semctl`（实测可由 futex 信号量替代，非 0.4 必需）。

### 7.4 0.4 ABI 面（建议，待拍板）

`clone`、`execve`、`process_spawn`（私有 nr）、`wait4`、`pipe2`、`dup3`、`fcntl`（最小）、
`poll`（最小）、`sem_*`（用户态库，不一定进 syscall）。

### 7.5 明确不做（0.4）

- 完整信号投递 / `rt_sigaction`（继续推迟）；
- COW（先全量复制）；
- 动态链接（1.0）；
- 完整 `epoll`（网络代再谈）。

---

## 8. 0.5 世代（网络栈）—— 待拍板

### 8.1 为什么放这里

- 网络栈需要 **fd 表（0.2）** 与 **多进程生命周期（0.4）**：socket 是「带协议的 fd」，
  `close`/进程退出/`dup` 都要正确回收。
- 现有基础：`r8169` 驱动 + `src/net/netdev_bringup.cpp` + SPDB（自定义 L2 协议，
  tester ↔ 目标机）。SPDB 已经证明「网卡 → 收发包 → 用户态」这条链路可跑。
- 但 SPDB 是私有 L2，不是 IP。0.5 的第一跳应是**在现有 netdev 上长出 L3**，
  而不是重写驱动。

### 8.2 建议范围（最小可验收）

| 层 | 内容 | 明确不做 |
|---|---|---|
| L2 | 复用 r8169/netdev；ARP | VLAN / 多网卡绑定 |
| L3 | IPv4（收/发/转发不做）、ICMP echo | IPv6、分片重组（可先拒绝） |
| L4 | UDP | TCP（状态机太大，后置）、SCTP |
| Socket | `AF_INET/SOCK_DGRAM`：`socket/bind/connect/sendto/recvfrom/close` + `poll` | `epoll`、`SO_*` 全量、非阻塞全套 |
| 命名 | 仍用 freestanding socket shim，不引入 libc | 动态链接 |

**判据**：两块 QEMU/实机互 ping（ICMP）；UDP 回显；`poll` 能等多路 fd；
`##KSH_READY##` 与脚本 `RESULT=OK` 不回归。

### 8.3 竞争候选：swap / 回收（已拍板，2026-12-11）

**设计方拍板：swap 放 0.2 的末尾**（0.2.6–0.2.7），不再与 0.5 竞争。
实现草案见 `vfs_0_2_draft.md` §10；0.5 不再包含 swap 的排序问题。

因此 0.5 的候选收敛为「网络栈」本身；若 0.5 开工前发现 0.2 的页缓存/回收仍有
硬缺口，按 `0.2.x` patch 补，不占用 0.5。

### 8.4 0.5 待拍板

1. 0.5 是否确定按「网络栈」开工？
2. 首版是否只做 UDP + ICMP，TCP 留 0.6/1.0？
3. socket ABI 是否现在就按 Linux `sockaddr_in` / `struct msghdr` 布局锚定（建议：是）。
4. 是否复用 SPDB 的收包路径，还是另起 `netdev` 收包队列？

---

## 9. 1.0 世代（Linux 兼容）

- 动态链接器（`PT_INTERP` / `ld.so`）+ libc 全面转向 Linux 语义；
- 0.9 之前保持「freestanding runtime 可丢弃」的定位：自有 runtime 是 scaffold，
  不追求 POSIX 完整，避免长成第二个 libc；
- 迁移到 1.0 时，**syscall 边界已经是 Linux 形态**（见 §10），变化主要在用户态封装，
  力争不触发 major。

---

## 10. 调用首次出现表（建议，待设计方拍板）

> 编号与 class 由设计方按拓扑拍板；本表只记录「当前建议」，不是契约。

| 调用 | 建议首次版本 |
|---|---|
| `mmap` / `munmap` / `exit` | 0.0.0 |
| `mprotect` / `brk` / 部分 `munmap` | 0.0.2 |
| `arch_prctl` / `write` / `exit_group` | 0.1 |
| `thread_spawn` / `futex_wait` / `futex_wake` | 0.1 |
| `openat` / `read` / `close` / `lseek` / `fstat` / `getdents64` / `fsync` | 0.2 |
| `mkdir` / `rmdir` / `unlink` / `rename` / `link` / `symlink` / `readlink` / `chdir` / `getcwd` / `truncate` / `mknod` | 0.2 |
| `fallocate` / `statfs` | 0.2 |
| file-backed `mmap` / `msync` | 0.2 |
| `clone` / `execve` / `process_spawn` / `wait4` / `pipe2` | 0.4 |
| `socket` / `bind` / `connect` / `sendto` / `recvfrom` / `poll` | 0.5（若拍板） |

> 表里只是**首次出现**的版本；调用一经发布，后续版本保持兼容。

---

## 11. 版本探测（现状）

- `sparrow_abi_version`（原建议私有 nr `0x1000`；该号按宪法 §9 属 Linux 兼容区，
  若实现需另取 `> 0x1000` 私有号，class 0）**尚未实现**；
  当前 `src/include/abi/usercall_abi.h` 只有调用常量，没有版本探测调用。
- 用户 shim/头文件按本表静态编码每个 nr 的 class；class 不通过运行时查询。
- 待实现时再定：返回 `major.minor.patch` + 已实现调用位图，是否额外返回 class 表版本号。

---

## 12. 兼容政策（不变）

- 同一 major 内，旧调用语义不变；
- 新调用只追加，编号不复用；废弃返回 `-ENOSYS`；
- 改调用 class = 破坏性变更（要么 major，要么新 nr）；
- errno 映射 / 结构体字节布局变更 = 破坏性变更；
- **syscall 边界从 0.2 起保持 Linux 形态**：即使没有 libc，`openat/read/write` 的
  flag、errno、短读写、`EINTR`、`struct stat/dirent` 布局也按 Linux 锚定。
  内核内部抽象（inode/dentry/file/host/content_tree）可以自造，ABI 边界不自造。

---

## 13. 待拍板（2026-12-11）

1. **0.2 ABI 面**：§5.2 的调用清单与 class 归属是否照此冻结？
2. **0.2 切片**：§5.4 的 0.2.0–0.2.7 顺序是否按此推进？
3. **initramfs 溶解形态**：保留 `file_entry` blob 作为「一次性解析源」，还是直接换
   cpio/tar？退役点定在哪一跳？
4. **特殊设备清单**：`/dev/null`、`/dev/zero`、`/dev/console` 之外，是否本轮加
   `/dev/random`、`/dev/tty`？
5. **初始栈形状**：§4.3 的「只冻结形状、词表留空」是否拍板？
6. **0.3 空号**：确认不复用；swap 已拍板放 0.2 末尾（0.2.6–0.2.7），不再作为 0.3 候选。
7. **0.4 双轨**：`fork` 先全量复制、COW 后置，是否接受？
8. **0.5 网络栈**：范围见 §8.4。
9. **`sparrow_abi_version`**：是否在 0.2 一并落地？
10. **0.2 实现细节**：页缓存元数据形态、swap 槽粒度、`tpmfs` 实指等，见
    `vfs_0_2_draft.md` §14。

---

## 14. 参考

- `Docs/Strategy/2026-12-04_单进程单线程优先路线图_draft.md`（E1/E2/E3、M0–M7）
- `Docs/SparrowOS_user_call/direct_syscall_abi_draft.md`
- `Docs/SparrowOS_user_call/mmap_munmap_exit_v0.0.0_draft.md`
- `Docs/SparrowOS_user_call/ummu_proxy_binding_draft.md`
- `Docs/SparrowOS_user_call/fpu_xstate_storage_draft.md`
- `Docs/SparrowOS_user_call/tls_fs_gs_0_1_draft.md`
- `Docs/SparrowOS_user_call/spawn_thread_process_draft.md`
- `Docs/SparrowOS_user_call/futex_0_1_draft.md`
- `Docs/SparrowOS_user_call/console_ring_0_1_draft.md`
- `Docs/SparrowOS_user_call/initial_stack_auxv_study_draft.md`
- `Docs/SparrowOS_user_call/elf_fork_exec_survey_draft.md`
- `Docs/ravenfs/README.md`、`Docs/ravenfs/porting_decisions.md`
- `Docs/Sched/task_v3设计.md`
