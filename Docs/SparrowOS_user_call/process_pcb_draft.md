# 用户进程 PCB（`process`）设计草案 — v0.0.0 基线

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 草案 — 2026-12-07
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，随时可被设计方一句话覆盖。
> 决策上下文在 git log；本文件只写 v0.0.0 的最小 PCB 字段与推导。
>
> 关联：
> - `Docs/SparrowOS_user_call/user_elf_abi_v0.0.0_draft.md`（加载器 / 用户栈 / uexec）
> - `Docs/SparrowOS_user_call/user_process_exit_reap_draft.md`（exit / reap 资源边界）
> - `Docs/SparrowOS_user_call/mmap_munmap_exit_v0.0.0_draft.md`（首批调用）
> - `Docs/SparrowOS_user_call/uabi_versioning_draft.md`（能力代际）
> - `src/include/Scheduler/task.h`（TCB：调度上下文 / priv_stack / uctx）
> - `src/include/ummu/process_vm_table.h`（VMA + interval/proxy）

---

## 0. 定位与命名

### 0.1 为什么叫 `process`，为什么是 `struct`

- 这是 **PCB（进程控制块）**，按命名惯例叫 `process`；
- 它是**数据优先**的对象：默认成员全 public，只描述「这个进程持有什么」，
  不承载行为；
- 功能优先的模块（如 `memory/` 下的管理器）才用 `class` 封装不变量与接口。
  本结构体不提供方法，资源的建立/销毁由 loader / syscall / reaper 这些
  **功能方**按显式顺序操作。

### 0.2 与 `task` 的边界

`task` 已经是完整的 **TCB**（tid、调度状态、`priv_ctx`、`priv_stack`、
`u_ctx_t`、timer、affinity），所以 `process` **不重复**这些字段：

| 归属 | 内容 |
|---|---|
| `task`（TCB） | 执行流、调度、内核栈、用户 `uctx`（含 `process*` 反指）、状态机 |
| `process`（PCB） | 进程身份、地址空间、VMA 表、解包镜像、用户栈、退出码 |

v0.0.0 是 **1 process = 1 task**，但结构体按「process 可以有多 task」预留：
`main_task` 当前是唯一 TCB，未来线程列表另加。

---

## 1. 从 v0.0.0 最小功能反推字段

只列 v0.0.0 真正会发生的动作：

| 动作 | 需要 PCB 提供什么 |
|---|---|
| `uexec` 创建进程 | 进程身份（`pid`）、唯一 TCB（`main_task`） |
| ELF 加载 | 地址空间（`as`）、VMA 表（`vm`）、解包镜像（`image_*`） |
| 建立用户栈 | 栈区间（`stack_vbase`、`stack_pages`） |
| `mmap` 选地址 | **不需要 PCB 字段**：由 `process_vm_table::alloc_available_space` 从空洞里吞 |
| `munmap` | 通过 `vm` 找 interval；不需要额外字段 |
| `exit` | 退出码（`exit_status`） |
| reap | 上述全部资源的释放句柄 |
| 观测 / 日志 | `pid`、`main_task`、`exit_status`、`image_*`、`stack_*` |

由此得到 **10 个字段**，没有一个是 v0.0.0 用不上的。用户 VA 的分配状态
（上次分配到哪、还剩哪些洞）**不放 PCB**，由 `process_vm_table` 自己吞。

---

## 2. 结构体（v0.0.0 基线）

```cpp
#pragma once
#include <stdint.h>

#include "memory/memory_base.h"      // vaddr_t

class AddressSpace;
class process_vm_table;
class task;

// 数据优先的 PCB：只描述进程持有什么，不承载行为。
// v0.0.0 = 1 process : 1 task（main_task 是唯一 TCB）。
struct process {
    // ── 身份 ──
    uint64_t pid           = 0;       // v0.0.0: = main_task->get_tid()
    task*    main_task     = nullptr; // 唯一 TCB；解绑/回收前始终有效

    // ── 地址空间 ──
    AddressSpace*     as   = nullptr; // 拥有；reap 时销毁（先撤映射）
    process_vm_table* vm   = nullptr; // 拥有；PT_LOAD + 栈 + mmap 的 interval/proxy
                                      // 用户 VA 的空洞分配由 vm->alloc_available_space() 吞噬

    // ── 解包镜像（文件 proxy 的背衬）──
    phyaddr_t image_pbase  = 0;       // FPA exact 物理基址；PHYACC_VA 访问
    uint64_t  image_size   = 0;       // 文件字节数
    uint64_t  image_pages  = 0;       // 4K 页数（exact 释放用）

    // ── 用户栈（独立 16 KiB interval + 唯一 anon proxy）──
    vaddr_t  stack_vbase   = 0;       // [stack_vbase, stack_vbase + 16K)
    uint64_t stack_pages   = 0;       // v0.0.0 固定 4

    // ── 退出 ──
    uint64_t exit_status   = 0;       // exit(rdi)；低 8 位为 wait 可见状态
};
```

- `sizeof(process) == 80`（x86_64，全 8 字节对齐，无内部空洞）。
- 无方法、无用户构造函数；`process{}` 得到全零/空指针。
- **不得按值拷贝**：这些指针是独占所有权，拷贝 = 双释放。
  分配一律 `new process{}`（或 placement new）；释放一律由 `release_user_process`
  单点完成。

---

## 3. 字段逐条

| 字段 | 写者 | 所有权 / 生命周期 |
|---|---|---|
| `pid` | `uexec` 创建时 | 纯身份；v0.0.0 取 `main_task->get_tid()`，不单独发号 |
| `main_task` | `uexec` | **借用/拥有**；task 由 `task_pool` 管理，reap 时 `task_pool::release` |
| `as` | loader | **拥有**；reap 时先按 interval 撤映射，再销毁 |
| `vm` | loader | **拥有**；reap 时清 interval/proxy，再释放表 |
| `image_pbase` | loader | **拥有**；FPA exact 分配，`FreePagesAllocator::free(..., exact=true)` 释放 |
| `image_size` | loader | 只读；严格 ABI 校验、dump 用 |
| `image_pages` | loader | 只读；exact 释放用 |
| `stack_vbase` | loader | 仅记录；栈页由 `vm` 里的 interval/proxy 拥有 |
| `stack_pages` | loader | 只读；v0.0.0 = 4 |
| `exit_status` | `exit` 路径 | 纯数据；reap 读取后随 PCB 消失 |

### 3.1 退出码的单写点

`exit(status)` 必须**同时**写两处，且只在一个函数里写：

1. `process->exit_status = status`（PCB 的正式记录）；
2. `main_task->priv_ctx.rdi = status`（`zombie_observe` 读这里，现有接口约定）。

不变量：`process->exit_status == main_task->priv_ctx.rdi`（在 zombie 期间）。
两处漂移 = 实现 bug。

### 3.2 `vm` 与 `as` 的关系

`process_vm_table::address_space` 已经能反指 AS。本结构体仍显式保留 `as`，
因为它是进程身份的一部分；不变量：

```
process->vm->address_space == process->as
```

### 3.3 镜像地址的口径

镜像走 **FPA exact + `PHYACC_VA`**：

- 分配：`FreePagesAllocator::alloc(size, BUDDY_ALLOC_EXACT, page_state_t::user_file, kurd)`
  返回的 `phyaddr_t` 直接存 `image_pbase`；
- 访问：`(void*)PHYACC_VA(image_pbase)`，无需额外 kernel VA 映射；
- 文件 proxy 的物理页号直接由 `(image_pbase >> 12) + i` 推出，**不经过**
  `AddressSpace::vaddr_to_paddr`（它拒绝高半区 VA，也不接受物理地址）；
- 释放：`FreePagesAllocator::free(image_pbase, image_pages * 4096, true)`，
  `exact=true` 必须与分配时的 `BUDDY_ALLOC_EXACT` 配对。

> 这也是为什么 PCB 存 `phyaddr_t` 而不是 `void*`：背衬本身就是物理页，
> `PHYACC_VA` 只是访问手段，不进所有权字段。

### 3.4 用户 VA 分配：交给 `process_vm_table` 吞

不在 PCB 里维护 `mmap_cursor`。`process_vm_table` 自己就是 VA 分配器：

```cpp
// src/include/ummu/process_vm_table.h
inline constexpr uint64_t USER_VA_ARENA_BOTTOM = 0x0000000000010000ull; // 64 KiB
inline constexpr uint64_t USER_VA_ARENA_TOP    = 0x0000800000000000ull; // 低半区顶（不含）

// 不自带锁：调用方持本表写锁，并在同一临界区完成 insert_interval。
uint64_t alloc_available_space(uint64_t size, uint64_t align = 0x1000);
```

算法照 `kspace_vm_table_t::alloc_available_space` 的思路：

1. 快路径：从 `last_alloc_end_`（上次分配末尾）向上对齐；
2. 次选：从**最高 interval 的 vend** 之后继续向上吞；
3. 兜底：从 `USER_VA_ARENA_BOTTOM` 重扫窗口内空洞（`munmap` 后复用低地址）；
4. 每次从起点向上跳过重叠 interval，返回第一个装得下的洞；
5. 找到后更新 `last_alloc_end_`，返回基址；**不插入**。

使用方：

- 用户栈：`vbase = vm->alloc_available_space(16K, 4K)` → 建 interval + 唯一 anon proxy → insert；
- `mmap`：`vbase = vm->alloc_available_space(npages*4K, 4K)` → 建 anon interval/proxy → insert；
- `PT_LOAD`：**不经过分配器**，直接按 `p_vaddr` 插入（ET_EXEC 固定地址）。

这样 `process` 只持 `vm` 一个句柄，分配状态（`last_alloc_end_`、空洞）全在
`process_vm_table` 里；`munmap` 删 interval 后，下一次 alloc 的回退扫描自然能复用空洞。

---

## 4. 生命周期

```
uexec:
  p = new process{}
  p->main_task = task::basic_constructor(...)
  p->pid       = p->main_task->get_tid()
  p->as        = new AddressSpace{}; as->second_stage_init()
  p->vm        = new process_vm_table{}; p->vm->address_space = p->as
  p->image_pbase = FreePagesAllocator::alloc(file_size, BUDDY_ALLOC_EXACT,
                                             page_state_t::user_file, kurd)
  p->image_size  = file_size;  p->image_pages = ceil(file_size / 4K)
  p->stack_vbase = p->vm->alloc_available_space(16K, 4K)
  p->stack_pages = 4
  // 建 16K interval + 唯一 anon proxy → p->vm->insert_interval
  main_task->uctx->proc = p
  launch(main_task)

exit:
  p = main_task->uctx->proc
  p->exit_status = status
  main_task->priv_ctx.rdi = status
  set_zombie(); 切走

reap（kshell / 未来父进程）:
  t = get_by_tid(tid);  p = t->uctx->proc
  set_dead() 认领
  等 sched_owner_cpu(t) < 0
  按 p->vm 的 interval/proxy 撤 PTE、还匿名页、还 blob 页
  销毁 p->as
  释放 p->vm
  FreePagesAllocator::free(p->image_pbase, p->image_pages * 4096, /*exact=*/true)
  释放 uctx（在 task 上）
  __wrapped_pgs_vfree(t->priv_stack_base, t->priv_stack_pages)
  task_pool::release(tid)
  delete p
```

---

## 5. 配套改动：`u_ctx_t` 反指针

syscall / exit 在**当前 task 上下文**里运行，必须能找到它所属的 process。
反指针放在 **`u_ctx_t`**（不是 `task`）：只有用户执行流才有 `u_ctx`，
内核线程的 `task->uctx == nullptr`，语义天然正确。

```cpp
// src/include/Scheduler/task.h
struct process;

struct u_ctx_t {
    x64_standard_context_v2 xtd_ctx;
    AddressSpace* as;
    process*      proc = nullptr;   // 所属 PCB；用户任务恒非空
    ...
};
```

- `kthread` 不走 `u_ctx`，`uctx == nullptr` → 没有进程；
- `uexec` 分配 `u_ctx_t` 后置 `uctx->proc = p`；
- syscall / exit：`process* p = current_task->uctx->proc;`
- `release_user_process` 在释放 `uctx` 前使用它；最后由 reap 释放整个 `u_ctx_t`；
- 未来多线程：每个线程的 `uctx->proc` 指向**同一个** `process`。

没有这条反指，`mmap`/`munmap`/`exit` 只能在当前 task 里反查进程，
会引入每次 syscall 遍历进程表或额外全局变量。

---

## 6. 明确**不**放进 v0.0.0 PCB 的字段

| 字段 | 为什么现在不加 |
|---|---|
| `process_state_t state` | v0.0.0 1:1，`task` 状态机是唯一真值；多线程代再加进程级状态 |
| `parent` / `parent_pid` | v0.0.0 收尸者是 kshell（内核线程，不是 process）；`wait4` 代再加 |
| `fd_table` | v0.0.0 没有 `read/write/open` |
| `thread_list` | v0.0.0 单线程；0.3 线程代再加 |
| `refcount` | v0.0.0 没有共享 process 引用 |
| `name` / `image_path` | 日志用 `task->name` + 加载阶段的临时路径；不长期持有 |
| `next` / 进程表链 | v0.0.0 由 kshell 直接持有 `process*`；进程表在 0.4 多进程代再加 |
| `cr3` / 页表根 | 由 `as` 持有 |
| `uctx` / `priv_stack` | 属于 TCB；`uctx` 内新增 `process* proc` 反指 |
| `mmap_cursor` / VA 分配状态 | 由 `process_vm_table` 自己吞（`last_alloc_end_` + 空洞扫描），PCB 只持 `vm` |

> 原则：**能被现有对象唯一表达的，不复制到 PCB。** 数据优先 ≠ 字段堆砌。

---

## 7. 落位（已定）

```
src/include/Scheduler/process.h
```

理由：与 `task` 同层，避免为单个数据头新开顶层目录（宪法 §2.1 新目录需设计方批准）。
等 0.4 多进程代出现真正的进程子系统（进程表 / `wait4` / reparent），再考虑
`src/include/process/` 或独立模块。

---

## 8. 已定决策与剩余待拍板

已定：

| 项 | 结论 |
|---|---|
| 头文件落位 | `src/include/Scheduler/process.h` |
| `pid` | 复用主线程 `tid`（与 Linux 主线程语义一致），不独立发号 |
| 镜像分配 | **FPA exact + `PHYACC_VA`**；PCB 存 `phyaddr_t image_pbase` |
| 用户 VA 分配 | **交给 `process_vm_table::alloc_available_space`**（照 kspace 空洞分配），PCB **不存** `mmap_cursor` |
| 进程反指 | 放在 **`u_ctx_t::proc`**，不放 `task` |

剩余待拍板：

1. **VA 分配窗**：`USER_VA_ARENA_BOTTOM = 64 KiB`、
   `USER_VA_ARENA_TOP = 低半区顶` 是否合适？是否需要为未来栈增长预留高地址分区？
2. **分配器与插入的原子性**：`alloc_available_space` 不自带锁，调用方须持写锁
   并在同一临界区 `insert_interval`；v0.0.0 单线程，先把这条纪律写死在注释里。
3. **`image_size == 0`**：是否允许（纯 bss 程序仍需 ELF 头，实际上 `image_size > 0`）；
   若为 0，`image_pbase = 0` 与「无镜像」如何区分？建议 loader 直接拒绝空文件。
