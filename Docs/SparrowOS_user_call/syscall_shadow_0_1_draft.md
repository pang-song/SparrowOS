# class 1 SHADOW 系统调用影子入口（0.1 草案）

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> **实现更新（2026-12-21）**：当前实现按 `syscall_entry_wrapper_contract_draft.md` 的 wrapper 契约，class 1 入口直接 iret 到 `user_syscall_shadow_main`，入口 rsp = `priv_stack` 顶 - 72；影子业务体以 `fn(nullptr)` 调 `x64_sys_*` wrapper，wrapper 经 GS 取 `&task->uctx->xtd_ctx`；旧 `user_syscall_dispatch` 等名称属历史记录。

> 草案 — 2026-12-10。**不是契约。** 未过完整回归 / 未冷却，设计方一句话即可覆盖。
> 决策上下文进 git log。
>
> 定位：把 `direct_syscall_abi_draft.md` §4.2 的 class 1 SHADOW 从「文档承诺」
> 落成真实执行路径。第一个用户是 `write`；M3 的环满阻塞依赖它。
>
> 参照实现：`#PF` upcall（`exceptions_handler.cpp` 的 priv shadow 段 +
> `ummu_fault_entry.asm` + `ummu_fault_terminal.cpp`）。

---

## 1. 目标与边界

### 1.1 本阶段要的

- `int 227` 的 **class 1** 入口不再在 `TSS.rsp0`、IF=0 上直接跑完；
  而是：保存用户帧 → 配置 `priv_ctx` → `atomic_load()` 无脑跳到
  `priv_stack` 上的入口 → 影子内部跑业务（IF=1，可被时钟抢占）→
  影子**不返回**，直接 `choose=u_ctx` + `atomic_load()` 恢复用户帧。
- 影子内可用内核线程阻塞原语（等待队列 / `block_if_equal`），
  这是 M3「环满阻塞」的地基。

### 1.2 本阶段不做的

- 不一次性把 `mmap/mprotect/munmap/brk` 全切到影子。先只切 `write`，
  其余 class 1 继续走旧直通路径；验证无回归后再整体切换（M3.1）。
- 不在本阶段加 `out_ring` 等待队列 / 阻塞语义（那是 M3.2）。
- 不做 FPU/FS/GS/TLS 在影子入口的保存（与现有 `#PF` 一致，仍归后续）。

---

## 2. 五步配方（与 #PF 同构）

入口 `user_abi_cpp_enter` 按 `frame->rax` 的完整 nr 查 rodata 调用类型表得到 class 后，对 `write` 走：

1. **临界区内保存 uctx**（此时 `int 227` 刚进来，IF=0）：
   ```cpp
   t->uctx->xtd_ctx = *frame;      // 用户 GPR + iret 帧
   ```
   不需要 `task_lock`：本核正在跑该任务，IF=0 期间不会被调度走。

2. **配置 priv_ctx**（整个结构体先 `__builtin_memset` 清零，再填）：
   ```cpp
   t->priv_ctx.rdi = (uint64_t)t;                          // 第 1 参：task*
   t->priv_ctx.rsi = (uint64_t)&user_syscall_shadow_main;   // 第 2 参：入口
   t->priv_ctx.core_ctx.idtctx.iret.rip =
       (uint64_t)&user_syscall_shadow_entry;               // asm 胶水
   t->priv_ctx.core_ctx.idtctx.iret.rsp =
       t->priv_stack_base + ((uint64_t)t->priv_stack_pages << 12) - 64;
   t->priv_ctx.core_ctx.idtctx.iret.cs = K_cs_idx << 3;
   t->priv_ctx.core_ctx.idtctx.iret.ss = K_ds_ss_idx << 3;
   t->priv_ctx.core_ctx.idtctx.iret.rflags = INIT_DEFAULT_RFLAGS;  // IF=1
   ```

3. **选择 priv_ctx**：
   ```cpp
   t->choose = task::ctx_choose::priv;
   ```

4. **无脑跳过去**：
   ```cpp
   t->atomic_load();   // 不返回：priv 分支 shift_addresSpace(gKernelSpace) + iret
   panic_v2(...);      // 仅当 atomic_load 违约返回
   ```
   与 `#PF` 完全一致；不经过 `sched()`，不挑下一个任务。

5. **影子内部不返回，直接恢复 uctx**（在 `user_syscall_shadow_main` 末尾）：
   ```cpp
   t->uctx->xtd_ctx.rax = (uint64_t)ret;
   t->choose = task::ctx_choose::u_ctx;
   t->atomic_load();   // u_ctx 分支：shift_addresSpace(user AS) + iret
   panic_v2(...);      // 违约返回
   ```

---

## 3. asm 胶水

`user_syscall_shadow_entry`（NASM，放 `arch/x86_64/Interrupts/`）：

```asm
user_syscall_shadow_entry:
    cld                 ; priv_ctx iret 不经异常入口宏，必须自己清 DF
    push rbp
    mov rbp, rsp
    add rsp, 8          ; SysV 对齐（与 ummu_fault_entry_stub 同法）
    mov rax, rsi        ; 入口地址
    call rax            ; 契约 noreturn
    ud2                 ; 违约返回 = 硬停，绝不带半截现场跑随机字节
```

栈对齐依据与 `ummu_fault_entry.asm` 同一段推导，不改。

---

## 4. 业务层：影子内怎么跑

`[[noreturn]] void user_syscall_shadow_main(task* t)`：

1. `p = t->uctx->proc`；防御判空 → 走既有 panic 路径。
2. `uf = &t->uctx->xtd_ctx`（用户帧的**唯一副本**；影子内不得再写它，
   除非是最终的 `rax` 返回值）。
3. `obs_note_syscall(t, nr)`（与旧 dispatcher 同口径）。
4. `ret = shadow_dispatch(t, p, uf)`。
5. 写 `uf->rax = ret`，`choose=u_ctx`，`atomic_load()` 回用户。

`shadow_dispatch` 本阶段只支持 `write`：读 `uf->rdi/rsi/rdx`，调用现有
`do_write`。其他 nr 不应到达；到达即 `-ENOSYS` 并记一条告警（说明入口门
没拦住，属内核 bug 线索）。

> 关键：旧 `user_syscall_dispatch` 开头的 `t->uctx->xtd_ctx = *frame`
> **不能在影子路径执行**——那会把用户帧覆盖成影子内核帧。因此 class 1
> 影子路径完全绕开 `user_syscall_dispatch`。

---

## 5. 抢占、阻塞、恢复

- 影子内 IF=1，可被时钟/中断抢占。抢占时 `kthread_common_save` 看到
  `CS.RPL==0`，把**内核影子帧**存进 `priv_ctx`，不碰 `uctx`。
- `block_if_equal` 在影子内合法：它保存 `priv_ctx`、置 blocked、`sched()`
  切走；唤醒后 `atomic_load_from(priv_ctx)` 回到影子内部继续。
- 因此 M3.2 的环满阻塞**不需要另造恢复机制**，只需在 `do_write` 里调用
  等待原语，然后照常走第 5 步回用户。

---

## 6. 风险与判据

| # | 风险 | 处置 |
|---|---|---|
| R1 | 保存 uctx 与跳转之间被抢占 | 入口 IF=0，且不调 `sched()`；临界区只有赋值 + `atomic_load` |
| R2 | 影子返回路径误用 rsp0 帧 | 影子末尾只认 `uctx->xtd_ctx`；asm `ud2` 兜底 |
| R3 | 抢占把内核帧写进 uctx | `kthread_common_save` 已按 `CS.RPL` 分流；影子 CS=ring0 |
| R4 | 影子内直接解引用用户指针 | 业务只走 `user_mem::read_span`（物理窗口）；不在影子内碰用户 VA |
| R5 | 一次性切所有 class 1 引发回归 | M3.0 只切 `write`；M3.1 再整体切换并跑全量回归 |
| R6 | 栈溢出 | `priv_stack` 4 页（16 KiB），影子只用小栈；asm 只压 rbp |
| R7 | GS/CR3 切换错误 | 完全复用 `atomic_load` 的既有两条分支，不自写换栈/换 CR3 |

### 分阶段验收

- **M3.0（本阶段）**：`write` 走影子；`console_ring_0_1`、`_m2` 两个脚本
  全绿；`uhello`/`nanosleep` 回归全绿；无 PANIC。
- **M3.1**：`mmap/mprotect/munmap/brk` 全部切影子，跑既有用户程序脚本。
- **M3.2**：`out_ring` 加 `waiters`/`space_gen`/`block_if_equal`，
  `stat_blocks` 有真实计数；环满写者阻塞、drain 后继续。

---

## 7. 代码锚点

- `src/arch/x86_64/Interrupts/exceptions_handler.cpp`（`user_abi_cpp_enter`、
  priv shadow 段）
- `src/arch/x86_64/Interrupts/ummu_fault_entry.asm`（胶水范式）
- `src/arch/x86_64/Interrupts/ummu_fault_terminal.cpp`（`choose=u_ctx` +
  `atomic_load` 恢复范式）
- `src/scheduler/task.cpp`（`atomic_load` / `atomic_load_from`）
- `src/scheduler/kthread_interfaces.cpp`（`kthread_common_save` 的 CS.RPL 分流）
- `src/scheduler/user_task.cpp`（`priv_stack` 4 页分配）
- `src/user/syscall.cpp`（现有 `do_write`、`user_syscall_dispatch`）

---

## 8. 实现状态（2026-12-10，M3.0）

已落地：

- `write` 走 `priv_stack` 影子入口；M3.0 门只放 `write`，其余 class 1
  仍走旧直通路径（M3.1 放开）。
- 新增 `user_syscall_shadow_entry.asm`（`cld` + SysV 对齐 + `call; ud2`）。
- `task_obs.shadow_count` 记录进入影子的次数，`uexec` 的 obs 行新增
  `sh=<n>`，作为串口可见的验收锚点。

实测（TCG，`sh` 计数与预期逐一对上）：

| 程序 | 用户 write 次数 | `sh=` |
|---|---|---|
| `uwrite`（fd1/fd2/fd3） | 3 | 3 |
| `uwrite_seq` | 3 | 3 |
| `uwrite_big`（1 次 20000B，内核拆 3 desc） | 1 | 1 |
| `ubadptr` | 1 | 1 |
| `uexitgroup` | 1 | 1 |
| `uhello` / `nanosleep` | 0 | 0 |

回归：`console_ring_0_1`、`console_ring_0_1_m2`、`user_0_0_0`（uhello）、
`user_0_0_1`（nanosleep）全部 `RESULT=OK`，0 PANIC。

已知偏离：

- `obs cycles` 在影子路径为 0：旧的 rdtsc 包裹在 `user_syscall_dispatch`
  里，影子路径绕开了它。计时应在后续移进 `user_syscall_shadow_main`。
- 只切 `write`；`mmap/mprotect/munmap/brk` 仍是旧路径（M3.1）。
- ~~尚未加等待队列 / 阻塞~~ → M3.2 已落地，见下。

### 8.1 M3.2（2026-12-10）：环满阻塞

- `out_ring` 内嵌 `task_wait_queue waiters`；`space_gen`
  作为唤醒 token。
- 写者：环满且 `written==0` → 读 token、`stat_blocks++`、**释放 ring 锁**，
  再 `block_if_equal(&waiters, &space_gen, token, wait_io)`；醒来重试。
  已写 >0 仍按 POSIX short write。
- 消费者：`tail++` / `space_gen++` 后**先释放 ring 锁**，再取
  `waiters.lock` 做 `bq_pop_all`，出锁 `bq_flush_pending`。
  ring 锁与 waiters 锁从不嵌套。
- `stat_blocks` 现在有真实计数。

实测：

| 环境 | `writes` | `bytes` | `blocks` | `sh` | 结果 |
|---|---|---|---|---|---|
| TCG flood（300×1B） | 300 | 300 | **0** | 300 | OK，时序上没顶满环 |
| KVM flood（同脚本） | 300 | 300 | **1** | 300 | OK，阻塞一次后正确唤醒 |

结论：阻塞/唤醒路径在 KVM 上实测成立；TCG 因写者慢于 1 ms drain 未触发
环满，属时序而非功能缺失。后续若要 TCG 也稳定触发，需要可控消费者
（例如测试专用的 drain 延迟），不在 M3.2 范围。
