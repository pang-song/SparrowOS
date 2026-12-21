# kthread ABI 入口统一 wrapper 与架构无关业务层草案

> 草案 — 2026-12-21
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，设计方一句话即可覆盖。
> 决策上下文进 git log；本文件只记录当前设计结论与待拍板项。
>
> 关联：
> - `Docs/SparrowOS_user_call/syscall_entry_wrapper_contract_draft.md`（用户态 wrapper + class-2 返回契约，本稿的参照物）
> - `Docs/SparrowOS_user_call/direct_syscall_abi_draft.md`（class 语义）
> - `Docs/Sched/block_if_equal_pointer_draft.md` / `Docs/Sched/wait_queue_intrusive_draft.md`
> - `Docs/Sched/kthread_kill_draft.md`（自愿点：阻塞前判 `SIGNAL_KILL`）
> - `src/include/Scheduler/kthread_abi.h`
> - `src/include/Scheduler/scheduler_types.h`（`kthread_call_num`）
> - `src/scheduler/kthread_interfaces.cpp` / `src/scheduler/yield.asm`

---

## 0. 一句话结论

**设计方 2026-12-21 提出**：kthread ABI 的表内调用既然都走 int 226 陷入、
以“阻塞切走 / 不返回”为主语义（类似用户态的 class 2 / BLOCK），也应当像用户态
系统调用那样分成两层：

1. **架构 wrapper 层**（x86_64，表项类型保持 `void (*)(x64_standard_context_v2*)`）：
   认识 `frame` 布局（IDT / FRED）、按调用号解参、写 `frame->rax`、构造阻塞提交所需的
   当前上下文句柄；
2. **架构无关业务层**（`src/scheduler/`）：任务状态机、锁、谓词判定、入队/挂 timer、
   `SIGNAL_KILL` 自愿点、`kill_waiter_on_death`、就绪/切走编排；**不出现
   `x64_standard_context_v2` / `pt_regs` 类型**，参数全部是声明好的普通类型。

调用号（`kthread_call_num`）、寄存器传参约定、asm stub（`yield.asm`）与表结构
**不因本重构改变**：这是纯分层整理，不改 ABI。

2026-12-21 已按本稿完成实现落地（§5 全量表项一次落地，落地记录见 §8）。

---

## 1. 现状与问题

`kthread_call_cpp_enter(frame)` 按 `frame->rax` 查 `kthread_call_table`，
表项签名统一为：

```cpp
using kthread_call_fn = void (*)(x64_standard_context_v2*);
```

表内 12 个槽位（空洞显式 `nullptr`）：

| 调用号 | 名称 | 当前入口 | 现状 |
|---|---|---|---|
| 0 | `exit` | `kthread_exit_cppenter` | 解参/状态机/保存全在一处；`[[noreturn]]` |
| 1 | `sleep` 退役 | `nullptr` | 编号不复用 |
| 2 | `yield` | `kthread_yield_true_enter` | 同上；同任务就地落地时函数会**返回** |
| 3 | `WAIT` 未落地 | `nullptr` | 留空 |
| 4 | `block` | `kthread_self_blocked_cppenter` | 同上；永不返回 |
| 5,6 | 旧句柄版退役 | `nullptr` | 编号不复用 |
| 7 | `block_if_equal` | `block_if_equal_cppenter` → `block_if_equal_commit(context, 类型化参数)` | 已有半边解参分离 |
| 8 | `block_if_equal_tagged` | `block_if_equal_tagged_cppenter` → 同上 | 同上，另校验 `wait_kind` |
| 9 | `block_if_equal_slot` | `block_if_equal_slot_cppenter` → `block_if_equal_slot_commit(context, ...)` | 同上 |
| 10 | `sleep_hres` | `kthread_sleep_hres_cppenter` → `sleep_hres_commit(task*, context, us)` | 取参留在入口 |
| 11 | `wait_task_dead` | `kthread_wait_task_dead_cppenter` → `wait_task_dead_commit(context, target)` | 已有半边解参分离 |

虽然表项签名已经统一为 `(frame*)`，但 `kthread_interfaces.cpp` 里的
“实际业务函数”仍接收 `x64_standard_context_v2*`：

- `block_if_equal_commit` / `block_if_equal_slot_commit` / `wait_task_dead_commit`
  既用 `context` 做返回值（`context->rax = 0/1/2`），又把它传给
  `kthread_common_save(context, true, self)` 与 `panic_v2(context, ...)`；
- `kthread_yield_true_enter` / `kthread_exit_cppenter` /
  `kthread_self_blocked_cppenter` / `kthread_sleep_hres_cppenter` 直接读
  `context->rdi` 或在函数体内取 `GS` 当前任务并保存现场；
- 状态机、锁序、等待队列、定时器、自愿点这些**纯调度逻辑**与 `frame` 的寄存器
  布局、IDT/FRED 差异、`CS.RPL` 分流混在一起。

结果：

- 业务逻辑被 `pt_regs` 布局绑死（换 FRED/其他入口布局会波及状态机代码）；
- 无法脱离真实中断帧对业务层做类型化 review / 测试；
- “哪个调用号从哪几个寄存器取参、默认返回值何时写入”散落在各 commit 函数里，
  没有集中契约。

---

## 2. 与用户态 syscall wrapper 的对应关系和差异

本稿套用 `syscall_entry_wrapper_contract_draft.md` 的**分层思想**与 class-2 **形态**，
但以下差异必须显式保留，不能机械照搬：

### 2.1 帧是内核帧，不是用户帧

- int 226 进入时是 ring0 内核帧（`CS.RPL == 0`），保存目标是 `priv_ctx`；
- 唯一从用户 class-2 路径进入同一套保存原语的是 `user_task_sleep_hres`：
  它由用户 `nanosleep` wrapper 以用户帧调用，`kthread_common_save` 内部按
  `CS.RPL == 3` 分流到 `uctx`；
- 这个 `CS.RPL` 分流、IDT/FRED 帧布局差异、`uctx` 复制细节属于**架构保存原语**，
  只存于架构层，业务层不得感知。

### 2.2 没有 class 0/1/2 分派，也不需要可空 `uf`

- 表内所有调用都走同一个 `KTHREAD_CALL` 软中断向量，不存在 shadow 执行体或
  `uf == nullptr` 的 GS 解析分支；表入口收到的 `frame` 恒非空；
- `kthread_abi.h` 中同时声明的非 trap 接口（`kthread_init`、`task_launch`、
  `user_task_init`、`user_task_launch`、`task_build_user_entry_frame`、
  `creat_kthread`、`wakeup_thread`、`zombie_observe`、`release_kthread`、
  `request_kill`、`release_user_process`、`resched`、`save_user_frame_to_uctx`
  等）本来就是普通 C 调用，签名已类型化，**不在本次分层范围内**。

### 2.3 “都是 class 2” = 套用 class-2 的 void wrapper 形态，不是所有路径都永不返回

表内调用统一采用“wrapper 返回 `void`、结果写 `frame->rax`”的形态，但与用户态
class 2 一致的是“**快路径返回、慢路径保存并切走后永不返回**”，各调用快路径仍各有
返回值：

| 调用号 | 快路径（返回） | 慢路径（切走，永不返回） |
|---|---|---|
| 2 `yield` | `next_task_with_routine()` 若同任务就地落地会返回，由 ivec 继续 iret；`frame->rax` 不被约定消费 | 切到别的任务，原 C 续体放弃 |
| 4 `block` | 无（总是进入阻塞） | 保存 `priv_ctx`、`set_blocked`（或命中斩杀 `set_zombie`）后切走 |
| 7/8/9 `block_if_equal*` | 谓词已翻：`frame->rax = 0`，正常返回 | 锁内先写 `frame->rax = 1` 并 `kthread_common_save`，`set_blocked` + 入队后切走；醒来后 `priv_ctx.rax` 为 1（或唤醒侧覆盖） |
| 10 `sleep_hres` | 无（总是进入阻塞） | 保存 `priv_ctx`、挂本核 deadline 队列、`set_blocked` 后切走；到点唤醒后 `rax` 为 0 |
| 11 `wait_task_dead` | 目标已死：`frame->rax = 1`；已有等待者：`frame->rax = 2` | 先写 `frame->rax = 0`、登记 waiter 后保存、`set_blocked` 并切走；死亡唤醒返回 0 |
| 0 `exit` | 无（`[[noreturn]]`） | 保存 `priv_ctx`、`set_zombie`、`kill_waiter_on_death` 后切走；若调度器折返则 panic |

约束：

- 慢路径在任务对唤醒者可见（进入等待队列 / 入 timer 队列 / `set_blocked`）**之前**
  必须完成 `priv_ctx` 保存且其中 `rax` 已含默认返回码；
- 快路径直接改 `frame->rax` 并返回，由异常入口 asm iret 回原调用点继续；
- 唤醒侧对 `priv_ctx.rax` 的既有覆盖约定（如 `bq_flush_pending` 写 `priv_ctx.rax = 1`、
  `wake_pending_rax`）属于调度器返回契约，本重构**不改变其语义**，只把它作为
  架构 wrapper 返回契约的一部分写明。

### 2.4 调用号是冻结 ABI

`kthread_call_num` 的空洞（1/3/5/6）继续留空不复用；本重构不动编号、不动
`yield.asm` 的传参寄存器约定、不动 `kthread_call_table` 的槽位布局。

---

## 3. 分层与 seam 设计

### 3.1 两个硬约束决定了 seam 不能只是“业务函数返回是否阻塞”

1. **锁原子性**：`block_if_equal_commit` 在 `q->lock` 一个临界区内完成
   “读谓词 → 写默认返回 → `kthread_common_save` → 判 `SIGNAL_KILL` →
   `set_blocked` → 入队”；`block_if_equal_slot_commit` 在调用方 `lk` 内完成
   “读谓词 → 检查空槽 → 保存 → `set_blocked`”。如果业务层判完谓词就返回、
   让 wrapper 再保存/切走，中间必然放锁，产生丢唤醒或第二个等待者覆盖槽位的
   窗口。
2. **保存必须在“可被唤醒”之前**：保存与默认返回写入是同一动作；若先入队/
   `set_blocked` 再保存，唤醒侧可能先写 `priv_ctx.rax` 又被旧 `frame` 覆盖。

因此业务层不能接收 `x64_standard_context_v2*`，但**必须能在持锁临界区内部**
触发“保存当前现场并暂存返回码”，并在出锁后触发“切走”。

### 3.2 建议形态：架构无关的当前上下文提交句柄（待拍板）

业务层接收一个不透明/纯接口的“当前调用上下文”句柄，例如：

```cpp
// 架构无关接口（示意，命名待定）
struct kthread_ctx_ops {
    // 把当前执行现场（由架构层持有）连同默认返回码保存到当前任务的
    // priv_ctx（内核帧）或 uctx（用户帧），幂等于 task->choose 切换。
    void save_current(uint64_t default_ret);
    // 正常返回：把快路径返回值写入调用帧的返回槽（架构层决定是 frame->rax）。
    void return_now(uint64_t ret);
    // 甩掉当前栈切换下一任务。仅 yield 同任务就地落地会正常返回；
    // 其它调用方若观察到返回，必须自行 panic。
    void switch_out();
};
```

架构 wrapper 负责构造该句柄的实现实例（内部持有 `frame` 指针，调用
`kthread_common_save` 与 `scheduler->next_task_with_routine()`），业务 core 只
通过句柄与架构保存原语交互。

示意（`block_if_equal` 系列）：

```cpp
// src/scheduler/ 业务层：无 pt_regs / frame 类型
void block_if_equal_core(task_wait_queue* q,
                         uint64_t* check_address,
                         uint64_t block_token,
                         task::event_type_t wait_type,
                         uint8_t wait_kind,
                         kthread_ctx_ops& ctx)
{
    task* self = kthread_current_task();   // 架构无关的当前任务访问器
    if (q == nullptr)
        kthread_panic("block_if_equal: null wait queue");

    bool should_block = false;
    bool killed = false;
    {
        spinlock_interrupt_about_guard g(q->lock);
        if (*check_address == block_token) {
            ctx.save_current(1);           // 锁内、set_blocked 之前
            {
                spinlock_interrupt_about_guard h(self->task_lock);
                if (self->has_pending(SIGNAL_KILL)) {
                    if (!self->set_zombie()) panic_state_failed(...);
                    killed = true;
                } else {
                    if (!self->set_blocked()) panic_state_failed(...);
                    self->task_event_shift(wait_type);
                    self->on_blockers_queue_bit = true;
                    self->wait_kind = wait_kind;
                    if (!q->inner.push_back(*self)) panic_v2(...);
                    should_block = true;
                }
            }
        } else {
            ctx.return_now(0);
        }
    }
    if (killed) { kill_waiter_on_death(self); ctx.switch_out(); }
    if (should_block) ctx.switch_out();
}
```

对应架构 wrapper（`src/arch/x86_64/` 一侧或 scheduler 的 x86 适配文件）只做：

```cpp
void x64_kthread_block_if_equal(x64_standard_context_v2* frame)
{
    kthread_ctx_ops ctx = x64_make_kthread_ctx(frame);   // 内部仅保存 frame 指针
    block_if_equal_core((task_wait_queue*)frame->rdi,
                        (uint64_t*)frame->rsi,
                        frame->rdx,
                        (task::event_type_t)frame->rcx,
                        (uint8_t)sync_wait_kind_t::wait_generic,
                        ctx);
}
```

`panic_v2(frame, ...)` 目前需要 `frame` 指针。设计方 2026-12-21 拍板：业务层的
`panic_v2` 直接把 `frame` 填 `nullptr`（panic 采样到调用瞬间的 `rsp/rip` 即可接受），
不经句柄做 panic 适配，避免业务层接触帧类型。

> 设计方 2026-12-21 拍板：seam 采用 **`kthread_ctx_ops` 接口**（上述
> 不透明上下文句柄 / ops 形式，不是业务层模板参数或回调注入）。
> 约束：业务层不出现 `x64_standard_context_v2`；保存可在业务层锁临界区内部
> 调用；快路径返回值写入与慢路径切走都由架构层实现。

### 3.3 当前任务访问器

业务层需要 `task* self`、`per_processor_scheduler*`、`ktime` 队列等。现状
各处直接 `read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX)` 或
`get_self_scheduler()`。`current_task_from_gs()` / `x64_current_uctx_frame()`
这类 GS 解析归架构层；业务层可调架构无关访问器（如 `kthread_current_task()`），
其 x86 实现在架构层。`kthread_common_save` / `save_user_frame_to_uctx` 作为
架构保存原语保持在原处，但不应被业务 core 直接包含在头文件依赖里。

### 3.4 架构保存原语与中断路径的共用

- `kthread_common_save(frame, expect_running, task)` 仍被 `resched`（抢占中断）、
  `sleep_hres` 阻塞提交、`block_if_equal*`、`wait_task_dead`、`exit`、`block`、
  `yield` 共用，内部按 `CS.RPL` 分流 `uctx` / `priv_ctx`；
- 定时器唤醒回调、`bq_flush_pending`、`wake_pending` 等唤醒侧路径不属于表内
  wrapper，本重构不改它们；它们对 `priv_ctx.rax` 的写入约定在 wrapper 契约中
  注明对应调用号即可。

---

## 4. 文件与命名规划（示意）

设计方 2026-12-21 拍板：**架构绑定层一个源文件，架构无关业务层一个源文件**；
命名沿用 `kthread_*_core` / `block_if_equal_core` / `x64_kthread_*` 风格。

- 架构绑定层（单个源文件，放 `src/arch/x86_64/` 侧，具体路径实施时定）：
  - x64 wrapper：`x64_kthread_exit` / `x64_kthread_yield` /
    `x64_kthread_block` / `x64_kthread_block_if_equal` /
    `x64_kthread_block_if_equal_tagged` / `x64_kthread_block_if_equal_slot` /
    `x64_kthread_sleep_hres` / `x64_kthread_wait_task_dead`；
  - `kthread_ctx_ops` 实现、当前任务访问器 x86 实现、`kthread_call_table`
    与 `kthread_call_cpp_enter` 的入口侧；
  - 表项继续引用统一签名 `void (*)(x64_standard_context_v2*)` 的函数。
- 架构无关业务层（单个源文件，`src/scheduler/` 侧，如
  `kthread_core.cpp`，具体路径实施时定）：
  - `kthread_exit_core` / `kthread_yield_core` / `kthread_block_core` /
    `block_if_equal_core` / `block_if_equal_slot_core` /
    `sleep_hres_core`（或 `sleep_hres_commit` 的类型化改造）/
    `wait_task_dead_core`；
  - 业务层文件不再 `#include "arch/x86_64/abi/pt_regs.h"`（当前
    `kthread_abi.h` 因 `user_task_sleep_hres` 和部分声明带 frame 参数而引入，
    改造后剩余需要 frame 的公共声明应归架构头，不扩散到业务层头文件）。

`yield` 与 `exit` 的 asm stub 不变。`kthread_call_table` 保持槽位与 `static_assert`
布局校验不变。

---

## 5. 建议实现拆分（后续 commit，本稿不落地）

1. **业务层脱帧与 seam 落地（先 7/8/9/11）**：引入上下文句柄/ops 与
   `current_task` 访问器；把 `block_if_equal*_commit`、`wait_task_dead_commit`
   改成纯业务 core + x64 wrapper（这两族已有解参半边，改动最小、能直接验证
   seam 不破坏 `q->lock`/`lk` 原子性）。验证 `src/scheduler/` 业务代码不再出现
   `x64_standard_context_v2`。
2. **其余表内调用拆分（2/4/10/0）**：`yield`、`block`、`sleep_hres`、`exit`
   拆成 x64 wrapper + 业务 core；`user_task_sleep_hres` 保持用户 class-2 入口
   不变（用户帧 → `uctx` 分流仍在 `kthread_common_save`）；明确 `yield` 可能
   就地返回、`exit` `[[noreturn]]` 的契约注释。
3. **头文件收口**：`kthread_abi.h` 中带 `x64_standard_context_v2*` 的声明
   （如 `user_task_sleep_hres`）归到架构适配头/由架构 wrapper 包含，业务层只
   看类型化接口；清理业务层对 `pt_regs.h` 的包含。
4. **测试与文档**：不搞额外测试集，按平常使用路径验证即可（编译 `materials` +
   常规 run-ci 使用场景）；`fpu-vector-check` 0 命中；同步更新本稿与关联 draft。

---

## 6. 待设计方拍板项

无。迁移按 2026-12-21 设计方指示一次性收完全部表项（见 §8）。

（seam 形式、core 命名与单源文件落点、`panic_v2(nullptr, ...)` 写法、
测试策略已于 §7 拍板。）

---

## 7. 已拍板项（2026-12-21）

1. **seam 形式**：采用 `kthread_ctx_ops` 接口（§3.2 的不透明上下文句柄 / ops
   形式，非模板/回调注入）。
2. **业务 core 命名与落点**：接受 `kthread_*_core` / `block_if_equal_core` /
   `x64_kthread_*` 命名；架构绑定层一个源文件、架构无关业务层一个源文件
   （具体路径实施时定）。
3. **业务层 panic 写法**：业务层 `panic_v2` 的 `frame` 填 `nullptr`；接受 panic
   采样到调用瞬间的 `rsp/rip`（不保留原中断帧取证）。
4. **测试策略**：不搞过多测试/额外测试夹具，按平常使用即可测试；
   新接口/命名照常补必要文档注释，不补宿主单测。


---

## 8. 实现落地记录（2026-12-21）

- **架构无关业务层**：`src/scheduler/kthread_core.cpp` +
  `src/include/Scheduler/kthread_core.h`，声明 `kthread_ctx_ops` 与
  `kthread_exit_core` / `kthread_yield_core` / `kthread_block_core` /
  `block_if_equal_core` / `block_if_equal_slot_core` / `sleep_hres_core` /
  `wait_task_dead_core`；不含 `x64_standard_context_v2` / `pt_regs` 类型。
- **x86_64 架构绑定层**：`src/arch/x86_64/Interrupts/kthread_abi_x64.cpp` +
  `src/include/arch/x86_64/abi/kthread_abi_x64.h`，含 `kthread_ctx_ops` 的
  x64 实现、`x64_kthread_*` wrapper、`kthread_call_table` /
  `kthread_call_cpp_enter` 入口与 `user_task_sleep_hres`；
  `kthread_common_save` / `resched` / `save_user_frame_to_uctx` 仍在
  `src/scheduler/kthread_interfaces.cpp`（原保存原语与普通 C 接口不变）。
- **头文件收口**：`src/include/Scheduler/kthread_abi.h` 去掉 `pt_regs.h`
  直接包含；带帧参数的 `user_task_sleep_hres` / `resched` /
  `save_user_frame_to_uctx` 声明移入 `kthread_abi_x64.h`，引用方同步。
- **返回值一致性**：`kthread_ctx_ops::save_current(default_ret)` 先把默认
  返回码写入 `frame->rax` 再调 `kthread_common_save`，保持与拆分前逐字节
  一致的内核调用号 `rax`（`sleep_hres` 内核帧保留 10、用户帧保留调用方预置值）。
- **`switch_out()` 返回约定**：`yield` 同任务就地落地会正常返回；其它 core
  在 `switch_out()` 后自行 `panic_v2(nullptr, ...)`。
- **构建 / 静态检查**：`scripts/build_image.sh` 成功；`fpu-vector-check` 0 命中。
- **系统测试（TCG + SPDB_NET，`run` + `wait` 顺序）**：
  - `sleep_hres 1000 10`、`timer_selftest`、`kill_test wait 50000` PASS；
  - `/tests/ufutex_smoke`：9 场景 PASS，`FS_PASS`，wait exit=7；
  - `/tests/uthreads_smoke`：`main-exit` / `worker0-exit` / `worker1-exit`，wait exit=0；
  - `/tests/utls_runtime_selftest`：`UTLS_RUNTIME_SELFTEST_OK`，wait exit=0；
  - `/tests/ubdev_vfs_smoke`：`UBDEV_VFS_SMOKE_OK`，wait exit=0；
  - 全程无串口 PANIC。
