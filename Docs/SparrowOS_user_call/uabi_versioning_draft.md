# SparrowOS UABI 版本规划草案（内部能力代际）

> 草案 — 2026-12-07
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，随时可被设计方一句话覆盖。
> 决策上下文在 git log；本文件只写「版本号怎么编、能力按什么顺序上」。
>
> 关联：
> - `Docs/SparrowOS_user_call/direct_syscall_abi_draft.md`（直接系统调用层 ABI）
> - `Docs/SparrowOS_user_call/mmap_munmap_exit_v0.0.0_draft.md`（0.0.0 的首批调用）
> - `Docs/SparrowOS_user_call/user_program_profile_v0.0_draft.md`（v0.0 用户程序约束）
> - `Docs/SparrowOS_user_call/user_elf_abi_v0.0.0_draft.md`（v0.0.0 ELF ABI + 加载约束）
> - `Docs/SparrowOS_user_call/user_process_exit_reap_draft.md`（exit/reap 实现标准）
- `Docs/SparrowOS_user_call/ummu_proxy_binding_draft.md`（proxy/binding 模型，0.0.2 mprotect/部分 munmap 根基）
> - `Docs/Strategy/2026-12-04_单进程单线程优先路线图_draft.md`（E1/E2/E3 的原始排序）
> - `Docs/Sched/task_v3设计.md`（执行模型）

---

## 0. 定位：版本号管 ABI，代际管路线

必须分开两个东西：

| | 管什么 | 何时动 |
|---|---|---|
| **UABI 版本号** | 用户程序能依赖的契约（调用号、class、寄存器、语义、errno、结构体布局） | 只有**用户可见契约**变化才动 |
| **能力代际** | 内部里程碑（FPU、VFS、线程、进程） | 按工程顺序推进，**不一定**动版本号 |

直接后果：**「解禁 FPU」本身不是 ABI 变更**。`mmap/munmap/exit` 的契约没变，
所以不能为了 FPU 单开一个 minor。把它并进「**libc 能力代**」（FPU + TLS + 启动期调用）
——那一代才真的扩了 ABI。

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
| `minor` | 新增一类能力，旧调用语义不变 | libc 能力代、VFS 代、线程代、进程代 |
| `patch` | 同一能力代内的兼容增补 | 新调用、新 flag、部分 munmap、懒分配 |

### 1.1 兼容政策

- **同一 major 内，旧调用语义不变**；
- **新调用只追加，编号不复用**；废弃返回 `-ENOSYS`；
- **改某个调用的 class = 破坏性变更**（要么 major，要么新 nr）；
- **errno 映射、结构体字节布局变更 = 破坏性变更**；
- 用户程序可通过 `sparrow_abi_version` 探测版本与已实现位图。

---

## 2. 世代表（推荐路线）

> 核心原则：**MM 先啃，但不把 UMMU 和 VFS 塞进同一代。**

| 版本 | 名字 | 核心命题 | 新增 ABI 面 | 明确不做 |
|---|---|---|---|---|
| **0.0** | UMMU | 地址空间与页记录：mmap/munmap/exit → 懒分配 → VMA 增补 → 页缓存骨架 | `mmap/munmap/exit`(0.0.0)、`mprotect/brk`(0.0.2) | VFS / 文件背衬 / FPU 解禁 / 线程 |
| **0.1** | libc 能力 | 让真实编译程序能跑：FPU + TLS + 启动期调用 | `arch_prctl`、`set_tid_address`、`getuid...` 等 | VFS / 线程 |
| **0.2** | VFS 最小面 | 文件对象 + 页缓存 + 路径最小面 | `openat/read/write/close/lseek/fstat`、file-backed `mmap` | 完整 dentry / 多进程 |
| **0.3** | 单进程多线程 | 共享 AS 的线程生命周期 | `thread_spawn`、`futex`、`join` | 多进程 / fork |
| **0.4** | 多进程 | 原子进程创建 + fd 传递 + 回收 | `process_spawn`、`wait4`、`pipe2` | fork / COW / 信号 |
| **1.0** | 颠覆级 | 当前架构发生颠覆级变化后再上 major | — | — |

### 2.1 为什么 0.0 不绑 VFS

1. **VFS 的可测试性依赖 libc/FPU**：真正压 VFS 要用 shell/工具，绕不开 musl，而 musl 绕不开 FPU。
2. **页缓存是 UMMU 的自然延伸**：0.0.3 先在 RAM-backed 伪文件上把 `vm_object + 页缓存骨架` 跑对，
   0.2 的 VFS 只是换 backing，不会出现三套抓页逻辑。
3. **符合「先 MM 后 FS」的历史类比**：Linux 0.01 的 FS 也极简；真正的 VFS 抽象是后面长出来的。
   「先啃最难的 MM」不等于「MM + VFS 同一版」。

### 2.2 为什么 FPU 放 0.1 而不是 0.0

- 0.0 的测试程序全部用 `-mno-sse` / 手写汇编，不碰 musl；
- 0.1 不是「FPU 代」，而是「libc 能力代」：FPU 只是其中一项内核能力，
  同一代还要补 TLS（`arch_prctl`）、启动期探测调用；
- E1 单用户线程下 FPU 落地很便宜（内核 `-mgeneral-regs-only`，物理寄存器可保持用户态），
  不会拖慢 0.0。

---

## 3. `0.0.x` 细分（UMMU 代）

> v0.0 世代的用户程序一律按 `user_program_profile_v0.0_draft.md` 构建：
> **freestanding C++，无 FPU/libc/TLS**，严格 ELF ABI，静态链接。
> 0.0.0 的加载器与严格 ELF ABI 见 `user_elf_abi_v0.0.0_draft.md`；
> exit/reap 的资源边界见 `user_process_exit_reap_draft.md`。

| 版本 | 内容 | 验收要点 |
|---|---|---|
| **0.0.0** | `mmap`（立即分配匿名）、`munmap`（整段）、`exit`（zombie + 收尸） | 见 `mmap_munmap_exit_v0.0.0_draft.md` |
| **0.0.1** | 匿名 mmap 与**用户栈区间**的懒分配（#PF upcall）；栈区间上限扩到 **8 MiB** | mmap 大段只碰少量页 → 只占少量物理页；栈从 16 KiB 起按需向下扩到 8 MiB |
| **0.0.2** | `mprotect`、`brk`、部分 `munmap`（按页拆分）；先落 proxy refcount + binding 子窗口 + 空洞清扫（见 `ummu_proxy_binding_draft.md`）。**2026-12-08 已落地**（`c9f94d6`、`e17c4cf`） | mprotect 后写触发保护；brk 伸缩正确；`/tests/umem` exit=7 |
| **0.0.3** | `vm_object` 抽象 + 页缓存骨架（RAM-backed 伪文件） | 两个执行流并发读写同一伪文件，页只抓一次 |

> 0.0.1 起才引入「按需映射」；0.0.0 的契约不受影响（对用户程序不可见）。
> 0.0.0 的用户栈是**固定 16 KiB、4 页 eager**；0.0.1 把同一栈区间的上限扩到
> 8 MiB 并改为 #PF 懒分配——用户程序仍只看到「向下增长的栈」。

---

## 4. 调用首次出现表（初步）

| 调用 | 首次版本 |
|---|---|
| `mmap` / `munmap` / `exit` | 0.0.0 |
| `mprotect` / `brk` | 0.0.2 |
| `arch_prctl` / `set_tid_address` | 0.1.0 |
| `openat` / `read` / `write` / `close` / `lseek` / `fstat` | 0.2.0 |
| file-backed `mmap` | 0.2.0 |
| `thread_spawn` / `futex` | 0.3.0 |
| `process_spawn` / `wait4` / `pipe2` | 0.4.0 |

> 表里只是**首次出现**的版本；调用一经发布，后续版本保持兼容。

---

## 5. 版本探测

- `sparrow_abi_version`（私有 nr `0x1000`，class 0）返回 `major.minor.patch` + 已实现调用位图。
- 用户 shim/头文件按本表静态编码每个 nr 的 class；**class 不通过运行时查询**。
- 版本号用于「头文件是否过期」的运行时校验；class 表版本号是否也要暴露，见待拍板。

---

## 6. 待拍板

1. VFS 放 0.2，还是提前到 `0.0.4`（UMMU 之后、libc 之前）？
2. 0.1「libc 能力代」的完整调用清单（TLS/启动期到底需要哪些）。
3. 页缓存骨架放 0.0.3 还是并入 0.2.0？
4. `sparrow_abi_version` 是否额外返回 class 表版本号。
5. 0.0.1 的懒分配是否算 patch（兼容增补），还是 minor（能力代）？按本文语义是 **patch**。

---

## 7. 参考

- `Docs/Strategy/2026-12-04_单进程单线程优先路线图_draft.md`（E1/E2/E3）
- `Docs/SparrowOS_user_call/direct_syscall_abi_draft.md`
- `Docs/SparrowOS_user_call/mmap_munmap_exit_v0.0.0_draft.md`
- `Docs/Sched/task_v3设计.md`
