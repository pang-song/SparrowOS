# nanosleep（v0.0.0.1）设计草案

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> **实现更新（2026-12-21）**：当前实现按 `syscall_entry_wrapper_contract_draft.md` 的 wrapper 契约，dispatcher 的 class 2 不预存 uctx、直接传 rsp0 帧；`usys_process::nanosleep_prepare` 只校验/换算，`x64_sys_nanosleep` 在 `user_task_sleep_hres(t, frame, us)` 前把默认返回 `0` 写入 `frame->rax`，`kthread_common_save` 再原子保存整帧到 `uctx->xtd_ctx`。正文旧执行路径属于历史记录。

> 状态：draft（未经编译 + 测试 + 冷却，不得当契约）
> 范围：只加一个 class 2 调用，验证「切走 → 时钟唤醒 → 从 uctx 回用户态」的恢复路径；
> 不引入影子栈、不引入用户内存读取、不做信号打断。

---

## 1. ABI

| 项 | 取值 |
|---|---|
| nr | `35`（沿用 Linux x86_64） |
| class | `2`（`SPARROW_SC_BLOCK`） |
| 入口 rax | `35`（`LINUX_NR_NANOSLEEP`，纯 nr；类型表绑定 class BLOCK） |
| 参数 | `rdi = 相对纳秒`（单个 64 位标量） |
| 返回 | `0` = 睡满醒来；`-EINVAL` = 超上限 |
| 上限 | `SPARROW_NANOSLEEP_MAX_NS = 3600 s` |

**为什么不是 timespec 指针**：v0.0.0.1 没有 `copy_from_user` / 用户指针校验 /
缺页 upcall。传指针就得在 `int 227` 的 IF=0 上下文里解引用用户内存——
指针非法时没有安全的失败路径（要么 #PF panic，要么把用户地址当内核地址读）。
所以本版用寄存器标量；用户 shim 自己把 sec/nsec 折成 ns。等 0.1 有了
SHADOW + 用户内存访问原语，再评估是否升级成 `clock_nanosleep` 语义。

**为什么要有上限**：`ddline_us = now_us + ns/1000` 直接加在 `uint64` 微秒上；
上限是防呆（避免"睡到溢出"这种输入），不是 POSIX 语义的一部分。

**不做的事**（写清楚，免得后面误改）：

- 不支持 `EINTR` / `rem` 回填（v0.0.0.1 没有信号）；
- 不做 `clock_nanosleep` / 绝对 deadline；
- `ns == 0` 仍走一次 blocked→唤醒（当作 yield 点），不特判成直接返回。

---

## 2. 执行路径

```
ring3: int $227 (rax=35, rdi=ns)
  → vec_demux_common（保存 15 GPR + iret 帧）
  → user_abi_cpp_enter → user_syscall_dispatch
      · *frame 存进 t->uctx->xtd_ctx；t->choose = u_ctx
      · 查表得到 class=BLOCK(2) → case LINUX_NR_NANOSLEEP
      · do_nanosleep: 校验上限，frame->rax = 0
      · user_task_sleep_hres(t, frame, us)
          → sleep_hres_commit（与 kthread_sleep_hres 共用）
              · kthread_common_save: CS.RPL==3 → 帧写进 uctx
              · set_blocked + on_blockers_queue_bit + task_event_shift(sleep)
              · timer_node{ddline_us=now+us, func=sched_timer_wake_task}
              · arm_if_needed
          → next_task_with_routine()（换栈/换帧，不返回）
  ↓
时钟 ISR: timer_tick → 摘到期节点 → sched_timer_wake_task
      · set_ready + 插入目标核 ready_queue（跨核时补 resched IPI）
  ↓
per_processor_scheduler::sched
      · to_run->choose == u_ctx → area->frame = uctx->xtd_ctx
      · iretq → 用户态 int 227 的下一条指令，rax = 0
```

关键点：**int 227 的内核栈帧被放弃**。用户态的返回现场只存在于 `uctx`，
这与 `exit` 的切走方式同源（TSS.rsp0 每次陷入重新装载，放弃的半截调用帧
不会泄漏）。

---

## 3. 与 `kthread_sleep_hres` 的关系

`kthread_sleep_hres` 是调用号 10 的 kthread 入口：从 `context->rdi` 取微秒，
帧进 `priv_ctx`。本版把「保存 → blocked → 入 deadline 队列 → 切走」抽成
`kthread_interfaces.cpp` 内的 `sleep_hres_commit()`，两条路径共用：

- kthread：`sleep_hres_commit(task, context, context->rdi)`
- 用户：`user_task_sleep_hres(task, frame, us)` → 同一个函数

分流只在 `kthread_common_save` 里按 `CS.RPL` 决定写 `priv_ctx` 还是 `uctx`。
定时器纪律（先置 blocked 再入队、出锁 `arm_if_needed`、回调只做 O(1)
set_ready + 入队）因此只有一份实现，不在 `syscall.cpp` 复制。

---

## 4. 验收

新增 `userland/0.0/apps/nanosleep/nanosleep.cpp`，脚本
`scripts/kshell/user_0_0_1.txt`（`uexec /tests/nanosleep 400000`）。

程序做 4 轮睡眠（3 轮普通调用 + 1 轮内联汇编钉寄存器），每轮醒来校验：

1. 返回值 = 0；
2. `mmap` 匿名页 pattern 与 `.bss` 哨兵数组未被破坏（跨睡眠的存储稳定性）；
3. 钉死的 `rbx`/`r10..r15` 哨兵逐位一致（`uctx` 的 GPR 恢复）。

`uexec` 的第二个参数语义改为**观察窗口上限**（每 2 ms 轮询 `zombie_observe`），
日志新增 `after_us` 与收尸前的 `time_bank`：

```
[NOTICE] [uexec] tid=8 state=zombie exit=7 after_us=80579
[NOTICE] [uexec] time_bank tid=8 init=14us/1 run_uthread=68us/4 offline=0us/4 sleep=80029us/4 cur=run_uthread+481us
[NOTICE] [uexec] reaped tid=8 exit=7 fpa_pages=...->... delta=0
```

`after_us` 是 uexec 从 launch 观察到 zombie 的墙钟；`time_bank` 来自 task 内嵌的
`accumulates_time_bank[] / accumulates_counters_bank[]`（`task_event_shift` 在事件
切换点结算），是更硬的运行凭证：

- `sleep=80029us/4` = 4 次睡眠累计 80.029 ms，直接证明每次 nanosleep 都真的
  阻塞到 deadline 才回来；
- `run_uthread=.../N` = 用户态实际运行切片（N 大于 4 说明中途被 tick 抢占过，
  TCG 下实测 7 次）；
- `cur=run_uthread+481us` = 退出瞬间尚未结算的那一段（`task_event_shift` 只在
  事件切换点结算，zombie 之后没有下一次切换）。

`time_bank` 必须在 `release_user_process` 之前读：reap 会把 task 节点从池里摘掉。

4 × 20 ms 睡眠应当落在 80–95 ms：如果 `nanosleep` 退化成 no-op，`after_us`
会掉到个位数毫秒、`sleep=` 桶也不会出现，即使 `exit=7` 也能判出来。
TCG 因 20 ms tick 粒度实测 `after_us≈90.8 ms`（`sleep=80342us/4`），
KVM 实测 `after_us≈80.6 ms`（`sleep=80029us/4`）。

判绿：

- `status=OK failed=0 unknown=0 parse_err=0`；
- `exit=7` 且 `after_us >= 70000`；
- `time_bank` 出现 `sleep=80xxxus/4`；
- `delta=0`（FPA 回基线，说明 4 次睡眠没有泄漏任何页）；
- 无 `USER-FAULT` / `PANIC`。

---

## 5. 已知缺口

1. **用户态没有时钟调用**，所以「睡满」只能由内核侧的 `after_us` / `time_bank`
   佐证，用户程序无法自证；`clock_gettime`（class 0）是下一步的自然补充。
2. **`pr_notice` 的睡眠日志只进 ring，不上串口**（runtime printk 绑死 ring sink），
   所以串口证据走 `uexec` 的 `out`，不是 `[usys] nanosleep` 行。
3. `ns == 0` 走一次完整 blocked→唤醒，比 Linux 的「立即返回」多一个 tick 量级
   的延迟；本版接受。
4. **仍未做 tick 抢占下的 uctx 往返压测**（M0）：本用例是主动睡眠，不覆盖
   「运行中被 20 ms tick 打断 → resched 写回 uctx → 再恢复」这条路径。
