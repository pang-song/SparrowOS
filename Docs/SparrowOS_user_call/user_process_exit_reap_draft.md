# 用户进程 exit / reap 实现标准草案

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 草案 — 2026-12-07
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，随时可被设计方一句话覆盖。
> 决策上下文在 git log；本文件只写 v0.0.0 起「exit 做什么、谁收尸、谁释放资源」。
>
> 关联：
> - `Docs/SparrowOS_user_call/mmap_munmap_exit_v0.0.0_draft.md`（exit 的 ABI 语义）
> - `Docs/SparrowOS_user_call/user_elf_abi_v0.0.0_draft.md`（uexec 实验流程）
> - `Docs/SparrowOS_user_call/process_pcb_draft.md`（PCB `process` 结构）
> - `Docs/Sched/task_v3设计.md`（task / u_ctx / zombie）
> - `src/scheduler/kthread_interfaces.cpp`（kthread_exit / release_kthread）
> - `src/scheduler/task_pool.cpp`（zombie_observe / release）
> - `src/memory/arch/x86_64/AddresSpace.cpp`（CR3 / 页表释放）

---

## 0. 结论（先看这五条）

1. **exit = 逻辑终止**：记录退出码、置 zombie、切走。**不释放正在使用的
   `AddressSpace` / 页表 / 内核栈**——CR3 还指着它，释放等于自杀。
2. **reap = 物理释放**：由父进程（v0.0.0 是 kshell）发起，内核函数
   `release_user_process(tid)` 在任务**已离核**后释放 AS、用户页、blob image、
   `uctx`、PCB/vm、`priv_stack`、task 节点。
3. **zombie 只保留**：`task` 节点、`priv_ctx.rdi`（退出码）、`name`、以及
   **待释放资源的指针**（AS/PCB/uctx 等）。
4. **必须新写 `release_user_process(tid)`**：现有 `release_kthread(tid)` 只释放
   内核栈 + task 节点，漏掉用户 AS / 页 / uctx / PCB。
5. **v0.0.0 的收尸者 = kshell**（`uexec` 命令）；未来多进程由父进程 `wait4`
   触发同一个内核收尸函数，父进程先死则 reparent 到 init/reaper。

---

## 1. 状态机

```
running ──exit──▶ zombie ──reap 开始──▶ dead ──task_pool::release──▶ gone
```

| 状态 | 由谁置 | 含义 |
|---|---|---|
| `zombie` | 退出任务自己（`set_zombie`，`task.cpp:64`） | 不再运行；退出码已写入 `priv_ctx.rdi`；资源待收 |
| `dead` | 收尸者（`set_dead`，`task.cpp:55`，**目前无人调用**） | 已被某个收尸者认领；防止 double-reap |
| gone | `task_pool::release(tid)`（`task_pool.cpp:45`） | 从池里摘除，`~task` 释放 `name` |

> `set_dead()` 现在是死代码；本文件把它定为「收尸认领位」：收尸者在 `task_lock`
> 下把 `zombie → dead`，只有一个收尸者能成功。

---

## 2. exit 路径（class 2 BLOCK）

入口：`int 227`，`rax = ENC(2, 60)`，`rdi = status`。

```
exit_cppenter(frame):
  1. status = frame->rdi                       // 低 8 位是 wait 可见状态
  2. kthread_common_save(frame)                // 保存内核现场到 priv_ctx
  3. 显式确认 priv_ctx.rdi = status            // zombie_observe 靠它取退出码
  4. [v0.0.0] 观测 dump：在释放任何东西之前，把用户页/AS 摘要写 kshell_log/kglog
  5. [future] 关闭 fd 表（v0.0.0 无 fd）
  6. 持 task_lock：set_zombie()                // running/blocked/ready → zombie
  7. 不返回；调调度器切走（next_task_with_routine）
```

**exit 明确不做**：

| 不做 | 原因 |
|---|---|
| 释放 `AddressSpace` / 页表 | CR3 仍指向它；释放后继续执行会 #PF/#GP |
| 释放用户页 / blob image | 页表还映射着；交给 reaper 在离核后统一拆 |
| 释放 `priv_stack` | 退出任务还在用它跑内核代码；切走后才安全 |
| 释放 `task` 节点 | zombie 身份还在；reaper 读退出码 |

> 可选优化（**未来**）：exit 先切到 `gKernelSpace` / 借用的 active_mm，再自拆 AS，
> 像 Linux `exit_mm()`。这需要 AS 切换机制先就绪；v0.0.0 不做，统一交给 reaper。

---

## 3. reap 路径（父进程 / kshell）

新函数：

```cpp
int release_user_process(uint64_t tid);
```

语义与现有 `release_kthread(tid)`（`kthread_interfaces.cpp:714`）同形，但多释放用户资源。

```
release_user_process(tid):
  1. t = task_pool::get_by_tid(tid)             // 不存在 → fail
     p = t->uctx->proc                           // 用户任务必有；null → fail
  2. 持 t->task_lock:
       if (t->state != zombie) fail(TASK_NOT_ZOMBIE)
       if (!t->set_dead())     fail(BAD_STATE)
  3. 等 sched_owner_cpu(t) < 0                  // 必须已离核、离 AS
       有界自旋；仍不满足 → fail(TASK_STILL_ON_CPU)，本轮不释放
  4. exit_code = p->exit_status                 // 与 t->priv_ctx.rdi 同源，先取再释放
  5. 释放用户资源：
       - 遍历 p->vm 的 interval/proxy：撤 PTE、归还匿名页、归还 blob 页
         （用户栈 = 独立 16 KiB interval + 唯一 anon proxy，走同一条归还路径）
       - 销毁 p->as（页表页归还）
       - 释放 p->vm / proxy 节点
       - FreePagesAllocator::free(p->image_pbase, p->image_pages * 4096, exact=true)
       - 释放 uctx（含 xsave_area）
  6. __wrapped_pgs_vfree(t->priv_stack_base, t->priv_stack_pages)
  7. task_pool::release(tid)                    // 摘树，~task 释放 name
  8. delete p
  9. return exit_code
```

### 3.1 顺序理由

- **AS 在离核后释放**：退出任务可能仍在某核的 `g_cpu_running[]` 里；`release_kthread`
  已经用 `sched_owner_cpu` 做这件事，用户收尸照抄。
- **先取退出码再释放**：`priv_ctx` 随 task 一起没了；`zombie_observe` 也是读它。
- **`priv_stack` 最后释放**：它不在用户 AS 的低半区（`stack_alloc` 走内核空间），
  但仍是「退出任务可能还在用」的栈，必须等离核。
- **`task_pool::release` 最后**：它触发 `~task`，之后不能再碰 task 字段。

---

## 4. 资源归属表

| 资源 | exit | zombie 持有 | reap |
|---|---|---|---|
| 退出码 | 写 `priv_ctx.rdi` | ✅ | 读出后随 task 消失 |
| `AddressSpace` / 页表 | ❌ | ✅ 指针 | ✅ 销毁 |
| 用户匿名页 / blob image / 用户栈（16 KiB interval + 唯一 anon proxy） | ❌ | ✅ | ✅ 归还 |
| `uctx` / `xsave_area` | ❌（或仅数据） | ✅ | ✅ 释放 |
| `priv_stack`（内核栈） | ❌ | ✅ | ✅ `__wrapped_pgs_vfree` |
| `task` 节点 / `name` | ❌ | ✅ | ✅ `task_pool::release` |
| fd 表（未来） | ✅ 关闭 | ❌ | ✅ 释放表 |
| PCB / `process_vm_table` / proxies | ❌ | ✅ | ✅ 释放 |

> 一句话：**exit 只动「逻辑状态 + 退出码 + 关闭类操作」，凡是指向当前 AS/栈的
> 物理资源，一律留给 reap。**

---

## 5. 现有函数对照

| 函数 | 位置 | 作用 |
|---|---|---|
| `kthread_exit_cppenter` | `src/scheduler/kthread_interfaces.cpp:307` | 内核线程 exit：保存现场 + `set_zombie` |
| `release_kthread(tid)` | `src/scheduler/kthread_interfaces.cpp:714` | **内核线程收尸**：等离核 → 释放 `priv_stack` → `task_pool::release` |
| `task_pool::release(tid)` | `src/scheduler/task_pool.cpp:45` | 从池里摘除 task，触发 `~task`（释放 `name`） |
| `zombie_observe(tid,&res)` | `src/scheduler/task_pool.cpp:66` | **只观察**：`ZOMBIE_DEAD` 返回 `priv_ctx.rdi` |
| `set_zombie` | `src/scheduler/task.cpp:64` | running/blocked/ready → zombie |
| `set_dead` | `src/scheduler/task.cpp:55` | zombie → dead（当前无人调用，本文件定为收尸认领位） |

> `~task()` 只 `delete[] name`；`uctx` / `vcpu_ctx` / AS 都不释放——所以用户进程
> 必须有 `release_user_process`，不能直接复用 `release_kthread`。

---

## 6. 谁收尸

| 场景 | 收尸者 | 机制 |
|---|---|---|
| v0.0.0 单进程 | **kshell**（`uexec` 命令） | `kthread_sleep_hres` → `zombie_observe` → `release_user_process` |
| 未来多进程 | **父进程** | `wait4` 内部调用 `release_user_process` |
| 父进程先死 | init / 内核 reaper | reparent（后续设计） |
| 内核线程 | kshell / 拥有者 | `release_kthread`（现有） |

`exit` 永远不阻塞等父进程；父进程不 wait 就一直是 zombie（POSIX 语义）。

---

## 7. 并发 / CR3 / TLB 规则

1. **绝不在任务仍可能运行时释放其 AS/栈**：先 `sched_owner_cpu(t) < 0`；
   有界自旋，仍不满足就返回 `TASK_STILL_ON_CPU`，本轮不释放（可重试）。
2. **CR3 规则**：只有当前核 CR3 不是目标 AS 时才能销毁它；收尸者（kshell/内核线程）
   跑在 `gKernelSpace`，满足；退出任务自己不满足，所以不能在 exit 里拆 AS。
3. **TLB/PCID**：E1 单线程先不做跨核 shootdown；SMP 后拆 AS 前必须确保没有其它核
   在用该 AS（`tlb_holding_bitmap` / shootdown 路径）。
4. **double-reap**：`zombie → dead` 在 `task_lock` 下完成；第二个收尸者拿到
   `TASK_NOT_ZOMBIE` / `BAD_STATE`。`task_pool::release` 之后 `get_by_tid` 失败。
5. **`zombie_observe` 的竞态**：它当前在 `task_lock` 下读 `priv_ctx.rdi`；收尸者
   必须在 `dead` 认领后才释放，避免 observe 读到半释放的 task。

---

## 8. v0.0.0 `uexec` 的收尸流程

```
uexec(path, sleep_us):
  ... 加载 + 建 task + task_launch ...
  kthread_sleep_hres(sleep_us)
  zr = ZOMBIE_ALIVE
  code = zombie_observe(tid, &zr)
  if (zr == ZOMBIE_ALIVE):
      dump_running(pcb)            // 先留证
      force_exit(t)                // 置 dead / 走 exit 路径
      (void)zombie_observe(tid, &zr)
  if (zr == ZOMBIE_DEAD):
      release_user_process(tid)    // 释放 AS/页/uctx/PCB/priv_stack/task
  else:
      log fail（tid not found / release fail）
```

- `exit` 路径的 dump 与 `uexec` 的 dump 至少有一个在释放前发生；
- `release_user_process` 返回的 `exit_code` 与 `zombie_observe` 的返回值必须一致
  （都来自 `priv_ctx.rdi`）；不一致 = 实现 bug。

---

## 9. 失败模式

| 现象 | 处理 |
|---|---|
| `release_kthread`/`release_user_process` 在任务仍 on-CPU | 返回 `TASK_STILL_ON_CPU`，不释放，允许重试 |
| 非 zombie 被收尸 | `TASK_NOT_ZOMBIE` |
| double reap | 第二次 `TASK_NOT_ZOMBIE` / `BAD_STATE` / `NOT_FOUND` |
| 调度器在 zombie 后返回 | 现有 `kthread_exit_cppenter` 已 panic |
| AS/页释放失败 | 记错误码/errno 日志；资源泄漏要显式报告，不静默 |

---

## 10. 待拍板

1. `uctx`/`xsave_area` 是 exit 释放（数据-only）还是 reap 释放？（当前：reap，简单安全。）
2. 是否在 exit 路径实现「切 `gKernelSpace` 后自拆 AS」（Linux `exit_mm` 风格）？
   当前不做，统一 reap。
3. `wait4` 的 status 编码（低 8 位 + 信号位）与 reparent 策略。
4. 收尸失败的可重试上限（kshell 侧）。
5. SMP 下 AS 拆解前的 TLB shootdown 时机。
