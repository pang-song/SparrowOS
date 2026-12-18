# kthread 斩杀 —— 远程 kill_pending + 自裁设计草案

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 状态：**draft（未实现，设计方拍板前不承诺）**
> 起点：2026-12-10。设计方提出"要不要给 kthread 设计信号系统，至少做到斩杀"。
> 一句话结论：**v1 只做「远程置 kill_pending + victim 到调度点自裁」，且只允许内核实体杀内核实体。不做通用 signal、不做用户互杀、不远程 set_zombie。**
> 相关：`Docs/Sched/task_v2设计.md`、`Docs/Sched/task_state_machine_uml.puml`、`Docs/SparrowOS_user_call/process_pcb_draft.md`、`src/include/Scheduler/task.h`、`src/scheduler/kthread_interfaces.cpp`、`src/scheduler/per_processor_scheduler.cpp`

---

## 一、动机与 v1 范围

现有内核只有"自我了断"（`kthread_exit` / `kthread_self_blocked` / `user_fault_kill` / `do_thread_exit`），没有"外部请求某个执行实体退出"的机制。想让 kthread 可被回收、可被监督者终结（例如一个初始化线程卡死、一个 worker 需要下线），必须先有斩杀。

v1 明确只做以下这一条链路：

```
killer（内核实体） --置位--> target.kill_pending --victim 到调度点自检--> victim 自己 set_zombie
```

**不做**：

- 通用信号（阻塞掩码、handler、排队、信号帧投递）；
- 用户线程互杀（pthread_cancel 级，涉取消点 / 清理 / `clear_child_tid` / TLS 析构）；
- 远程直接把 `running` 任务改成 `zombie`（见 §四.4）；
- 对"永久阻塞且无人唤醒"或"中断关闭的自旋"任务的立即斩杀（见 §六）。

---

## 二、两条正交的轴：存储 vs 身份

这是本设计最核心的一条，先钉死：

| 轴 | 载体 | 决定什么 |
|----|------|----------|
| **存储 / 路由轴** | `task::uctx`（`task.h:16-39`） | `atomic_load` 加载谁、有无 AS、`shift_addresSpace` 怎么走、FPU / FS / GS 碰不碰 |
| **身份 / 策略轴** | 新增 `task::task_class` | 这个执行实体属于谁、能不能被谁杀 |

**为什么 `uctx == nullptr` 判不了身份**（设计方 2026-12-10 指出的关键点）：

| 执行实体 | `uctx` | 真实身份 | 仅看 `uctx` 判出 |
|---|---|---|---|
| 普通 kthread（NVMe 初始化线程等） | `nullptr` | KERNEL | KERNEL ✅ |
| 用户线程 | 非空 | USER | USER ✅ |
| **用户实体借用内核执行上下文** | `nullptr` | USER | **KERNEL ❌** |
| 用户线程陷入 syscall 期间（同一 task） | 非空 | USER | USER ✅ |

第三行就是"逃不掉"的场景：用户实体可以借内核执行上下文跑，`uctx` 会把它误判成内核线程。因此**身份必须是创建时声明、终生不变的显式字段**，kill 策略只认它，绝不看 `uctx`。

反向约束同样成立：`uctx` 的既有用法（`fpu_switch.cpp`、`tls_switch.cpp`、`shift_addresSpace` 分流等）**不应**改成看 `task_class`——那两件事必须各管各的。

---

## 三、字段设计

放在 `task` 上，跟随 `task::affinity` 的现成模式（`task.h:69-80`）：

```cpp
// 执行实体身份：创建时由创建者声明，终生只读。
// 与 uctx 正交——用户实体可以借用内核执行上下文（uctx==nullptr），
// 身份仍是 user；kill 策略只认本字段，绝不看 uctx。
enum class task_class_t : uint8_t {
    unset  = 0,   // 未声明 → 视为不可杀（fail-safe）
    kernel = 1,   // 内核执行实体（驱动线程、内核守护）
    user   = 2,   // 用户执行实体（哪怕当前用内核上下文跑）
};
task_class_t task_class = task_class_t::unset;

// 远程斩杀请求。唯一写者是 killer，唯一读者是 victim 自己（拥有核）在调度点自检。
// 2026-12-10 起已并入统一位图（不再单独占 bool）：
uint32_t pending_signals = 0;   // bit1 = SIGNAL_KILL（Scheduler/pending_signal.h）
```

> **已落地（2026-12-10，terminate 草案 §10 c1）**：`kill_pending` 已并入
> `task::pending_signals` 的 `SIGNAL_KILL` 位。kernel 目标只收该位；用户
> terminate 用 `SIGNAL_TERMINATE`，两者共用存储、各自判定，不并存两套。
> 存储与分派见 `Docs/SparrowOS_user_call/user_terminate_signal_draft.md` §3。
> `request_kill` 保留 kernel/kernel 策略谓词（本轮不扩用户 kill）。

### 写入口（已定 2026-12-10）：不扩创建包，三个创建函数各自写死

`kthread_creating_package` **不加** `task_class` 字段。身份由创建函数内部直接写，不要求每个调用点传参：

| 创建入口 | 写入值 | 备注 |
|---|---|---|
| `creat_kthread` | `kernel` | v1 内核子系统专用；不加参数 |
| `user_task_init` / `thread_spawn` | `user` | 用户进程 / 用户线程 |
| `idle_specified_constructor` | `unset` | `idle` 永不可杀 |

- **迁移影响消失**：`creat_kthread` 的全部调用点（`kthread_ymir` / `kinit` / NVMe / r8169 / e1000e / i8042 / PortDriver / kshell 岗等）**不需要改**，boot 不会因漏声明而断。
- **保留拷贝纪律**：写入仍必须发生在 `task_pool::spawn()` 之后（`task.h:77-79`），默认值 `unset`，否则拷贝进树节点会复制成两份语义。
- **fail-safe 仍成立**：`unset` 的任务（`idle`，或未来不经这三个入口创建的任务）由 `task_launch` / `kthread_init` 拒绝启动 / 不可杀。
- **已知简化（记下，不提前设计）**：`creat_kthread` 硬编码 `kernel` 意味着"用户实体借用内核执行上下文"目前**无法**经 `creat_kthread` 表达。若将来真出现该需求，再给 `creat_kthread` 加显式声明参数或另开入口——本版不做。

---

## 四、v1 契约（可验收）

1. **谁能置位**：v1 只有内核实体。检查是**成对谓词** `kill_allowed(killer, target)`，不是只查 target：

   ```
   kill_allowed(k, t) :=
          t.task_class == kernel
       && k.task_class == kernel
       && &t != &idle
       && t != k
   ```

   注意是"发起时刻调用者身份"——即 `current_task()->task_class`。

   v1 里 killer 恒为 `kill_test` 的调用者（kshell_engine，`kernel`），victim 是它自己刚 spawn 的（`kernel`），所以这条谓词实际退化成"target 是 kernel && 不是 idle && 不是自己"。保留成对谓词是为了将来开通用 kill 时不用返工。

2. **置位条件**：`kill_allowed` 通过后在 `target->task_lock` 下写 `target->pending_signals |= SIGNAL_KILL`。若此时 `target` 正 `running`（登记在某核），出锁后补发一发定向 `resched_ipi` 到其登记核（`sched_owner_cpu`），把生效点从"下一个 20 ms 定时心跳"压到"立刻进入 `sched()`"。`ready` 不投（迟早被选中时自裁）；`blocked` 不投（IPI 叫不醒，只能等自然唤醒，见 §6）；同核不投。与 `bq_flush_pending`（`bq_system.cpp:118-123`）同一范式。

3. **生效点 = victim 的下一个调度点**，v1 只认两处（详见 §五）：
   - 阻塞原语入口：命中则不 block，直接 `set_zombie()` + 切走；
   - `sched()` 选到候选、`set_running()` **之前**：命中则 `set_zombie()`（`ready→zombie` 合法，见 `task.cpp:64`）、跳过该候选继续选。

4. **绝不远程 `set_zombie`。** 远程只置位；`set_zombie()` 只能由当前拥有该任务的核、在该任务自己的栈上调用。原因：`set_zombie()` 接受 `running`（`task.cpp:66`），若别核把一个正在 `running` 的任务改成 `zombie`，拥有核下次 `set_blocked()` / `set_ready()` 会失败 → `panic make_kthreads_set_state_fatal()`（`kthread_interfaces.cpp:315-316/346-347`）。

5. **回收仍走既有路径**：victim 自裁后，kthread 由 `release_kthread()` 回收（它已处理"仍登记在 running 就自旋等离核"，`kthread_interfaces.cpp:773-783`）。killer 绝不去 free 别人的栈。

6. **终止记账（v1 不做）**：设计方 2026-12-10 拍板——v1 只考虑 kthread，`termination_kind_t` 增 `killed`、`exit_status` 用 `128 + 信号号` 这套口径留到 uthread 时再谈。kthread 无 PCB；v1 里"被杀"的证据由 shell 侧 `##KILL_TEST_DONE##` / `KILL_OK` / `KILL_TIMEOUT` 提供，不需要 PCB 记账。可选的诊断增强：`ps` 增一列 `kill_pending`，让人一眼看出"已请求、尚未到点"。

---

## 五、检查点详解

### 5.1 kthread 阻塞原语入口（自愿点）

`kthread_self_blocked_cppenter`（`kthread_interfaces.cpp:339`）、`kthread_sleep_hres`、`block_if_equal` / `_tagged` / `_slot` 的实现在真正入队/挂定时器之前先自检 `kill_pending`：

- 命中 → 不阻塞，`set_zombie()` + `next_task_with_routine()`；
- 该检查在 `task_lock` 内做，与 killer 的写互斥。

这是 kthread 唯一的"自愿"调度点。一个从不调用任何阻塞原语的 kthread 永远不会自愿，见 §六。

### 5.2 `sched()` 选中候选之后、`set_running()` 之前

位置：`per_processor_scheduler.cpp:468-469` 之间（`to_run->task_lock` 内、`set_running()` 之前）。

- 命中 → `to_run->set_zombie()`，然后**跳过该候选继续选下一个**；
- 此时任务还在 `ready_queue` 里被弹出、尚未 `set_running`、尚未写 GS 槽、尚未进提交栈，失败无任何需要回滚的状态；
- 代价：每次选任务在 `task_lock` 内多一次 load。可接受。

这是**最优落点**，也是为什么机制不能塞进 `atomic_load_from`（见 §七）。

### 5.3 本检查点是 kthread 专属，**不可平移到 uthread**（2026-12-10 补）

本节两个自裁点的「命中后 `set_zombie()`」只对 kthread 成立：kthread 无进程结算、
`release_kthread()` 兜底。**user 线程不能照搬**，否则会漏掉
`--process->thread_count` / AS `put_ref` / `clear_child_tid`，导致 process
永远变不了 zombie、AS 引用泄漏。

- `sched()` 选任务前的检查（§5.2）对 **user 候选** 只能做「veto + 重定向」，
  不能就地 `do_thread_exit`：`do_thread_exit()` 结尾 `next_task_with_routine()`
  不返回，在提交帧里递归换栈会撕掉提交区（与 §七 同因）。
- user 的交付与结算分层、四段式（发送 / 权限 / 交付 / 结算）与 resume 重定向，
  见 `Docs/SparrowOS_user_call/user_terminate_signal_draft.md`。
- 结论：本文的「观察模式」可复用；「`set_zombie` 动作」只属于 kthread。

---

## 六、诚实边界（v1 明确不做，写死防止误解）

1. **永久阻塞且无人唤醒的 kthread 不会死。** `kill_pending` 置位后它到不了调度点。这是"到点自裁"语义的必然结果，不是 bug。要"立即杀阻塞线程"需在等待队列做取消（`on_blockers_queue_bit` / 定时器节点回收），单列一版。
2. **中断关掉的自旋（`cli` / IF=0）不会死。** IF=1 的自旋**能**被杀（时钟抢占把它送进 `sched()`，见 §5.2）；`cli` 的自旋到不了任何调度点，要杀它需栈手术 / NMI 注入，属第二层，本版不做（对应 §8.5 的 `if0` 场景）。
3. **被杀线程若死在 `on_blockers_queue_bit == true` 期间**不允许——自裁点都在入队之前，天然回避；若实现上出现该组合，视为实现错误（panic 留证）。

---

## 七、顺带纠正的事实：`atomic_load_from` 不能做自裁点

设计方最初设想"在 `task::atomic_load_from` 第一件事做信号处理、标记 zombie 后返回"。核对代码后确认不可行：

- `atomic_load_from` / `atomic_load` 的执行者是**调度器**，不是被调度的任务本身；
- 唯一调用点 `per_processor_scheduler.cpp:551`，此时已 `cli`、已切提交栈、`to_run` 已 `set_running()`（`:469`）并写入 GS 槽（`:472`）；
- 函数体结尾 `iretq` / FRED load，**不返回**。

在它里面"标记 zombie 后返回"等于回到提交段，让调度器 `iretq` 进一个已死任务，或中途回滚提交序列，会撕掉 FIX-F2 / FIX-H1 的"进提交栈后不再碰 prev 栈"。

真正"任务自执行、且能干净地不再回用户态"的落点是 `task::atomic_load()`（`syscall.cpp:1424/1486`、`ummu_fault_terminal.cpp:65`、`exceptions_handler.cpp:210`）——那是**用户线程**未来的信号投递点，不是本版 kthread 斩杀点。

---

## 八、验收工具（kshell 命令与前端选择）

v1 的端到端验证靠三条 kshell 命令。它们的定位和前端依赖必须写死，避免"demo 能跑 = CI 绿线"的误判。

### 8.1 `sleep <us>` —— 脚本节拍原语

- 后端是 `kthread_sleep_hres(us)`：kshell 本体就是 `kshell_engine` kthread（`kthread_ymir.cpp:59-64`），走内核高精度睡眠，**不是**用户态 nanosleep syscall（后者服务 `u_ctx` 任务，kshell 到不了那条路径）。
- 与既有 `sleep_hres [req_us] [iters]`（`sched_kshell_commands.cpp:129`）分工：
  - `sleep_hres` = 时延探针（循环 + min/avg/max 统计）；
  - `sleep` = 一次节拍，回显 `SLEEP done us=<实际>`。
- 语义：`sleep 0` = no-op 成功；非数字 token = fail（脚本 `failed=` 可抓）；上限建议 60 s（探针那条只到 1 s，节拍器应放宽）。
- 价值：给 SCRIPT 前端补上显式时序控制（现在只能靠 `review_wait_ms`）。

### 8.2 `kill_test spin <ms>` —— IF=1 死循环 victim

- 验证的是 **§5.2（`sched()` 选任务时的 kill_pending 检查）**，不是 §5.1（阻塞自愿点）。原理：IF=1 → 时钟中断抢占 → `resched` → `set_ready` 入队 → `sched()` 选到它 → 检查命中 → 自裁。比"阻塞型 victim"更能证明抢占路径可达调度点。
- IF 默认就是 1（`INIT_DEFAULT_RFLAGS = 0x202`，`kthread_interfaces.cpp:694`），无需显式 `sti`；测试体注释里写明"IF=1 是本 demo 前提"。
- victim 约束：不持任何锁、不在关键路径、名字固定 `kill_test_victim`、`task_class = kernel`。
- 可选对照组 `kill_test if0`（`cli` 死循环）用于验证 §6 边界"杀不掉"——会霸占核，默认不进常规脚本。

### 8.3 `kill_k <tid>` —— v1 不做（设计方 2026-12-10 拍板）

自足模式内部已经解决了"发现 tid"，`kill_k <tid>` 那条"依赖反馈式前端 + tid 解析 + 白名单"的链路整体砍掉。省掉的东西：

- SPDB（frontend=2）/ MAGICBP（frontend=3）的反馈依赖；
- 名字前缀 `kill_test` 白名单（`kill_allowed` 只查 `task_class == kernel`，而所有驱动线程都是 kernel，不加白名单就是"手滑杀 NVMe"的按钮）；
- "`kill_k` 完整链路进不了 `run-script.sh` 默认绿线"这条 CI 取舍。

将来若要交互式任意杀（`kill_k <tid>`），单独开一版：届时需反馈式前端、`kill_allowed` 白名单、以及"预期失败"记账——本版不碰。

### 8.4 `kill_test` 自足模式 —— v1 唯一的斩杀验收命令

设计方 2026-12-10 拍板：v1 kshell **只有 `kill_test`，且只有自足模式**。一条命令、零反馈、硬判据。

流程：

```
spawn victim（场景） → 存 tid
→ nanosleep(arm_us)              // 定时放行；顺带当 sleep 节拍用
→ 内部置 kill_pending（同一条 kill 路径，无外部接口）
→ 每 poll_us 轮询 zombie_observe  // 细粒度睡眠轮询
→ KILL_OK / KILL_TIMEOUT → release_kthread
→ ##KILL_TEST_DONE## status=OK|TIMEOUT after_us=<实际>
```

脚本形态：`kill_test spin 300000`（arm 300 ms）。

### 8.5 羔羊场景矩阵（每次迭代 = 一个场景，同一命令设计重写）

| 场景 | 羔羊行为 | 验证 | 预期 |
|---|---|---|---|
| `spin` | IF=1 纯自旋（默认） | §5.2 调度点检查（时钟抢占 → `sched()` 选中 → 命中） | KILL_OK |
| `sleep` | 循环 `kthread_sleep_hres` | §5.1 阻塞自愿点（自检在真正 block 之前）/ 唤醒后 §5.2 | KILL_OK |
| `queue` | e1000e `send_frame_async` + `tx_wait_on`（mask TXDW 后真阻塞在 TX 等待槽） | §6 边界：阻塞态自己到不了调度点；killer 放行 TXDW → ISR reclaim 唤醒 → §5.2 自裁 | KILL_OK（`blocks=1 / wakeups=0`） |
| `if0` | `cli` 纯自旋（pin 到非 kshell 核） | §6 边界（IF=0 挡住时钟抢占，永远到不了调度点） | **KILL_TIMEOUT（预期）**，`failed++`，**默认不进 CI** |

- `queue` 用真实 e1000e TX 等待槽（不是合成队列）：`kill_test queue` 前必须先 `e1000e online`，脚本走 `--nic e1000e`。它验证的是"阻塞态任务被杀前一定先被唤醒出队"，`wakeups=0` 正是 B 抢在 `tx_wait_on` 返回前完成自裁的证据。TCG/KVM-only（QEMU 82574L 模型；真机 I219 无模型）。
- `if0` 的失败按 `failed++` 记（§十.6），跑完永久占住一颗核，只手动跑；`ncpu<2` 直接拒绝。
- **`if0` 残留风险**：pin 依赖"kshell 不会被调度到被占核"。kshell 用 per-CPU 定时器睡眠，正常留在原核，但理论上仍可被迁移到被占核而一起冻死——故仅手动、单次运行。
- 迭代纪律：每个新场景 = 独立 commit，只换 victim 函数 + 场景名 + 预期判据，不改 `kill_test` 骨架。

**实现状态（2026-12-10）**：`spin` / `sleep` / `queue` / `if0` 四场景均已落地并 TCG 验证，各自独立 commit。v1 kshell 仍只有 `kill_test`（自足模式）这一个斩杀命令。

---

## 九、实施切分（拍板后按此拆 commit）

1. **字段 + 写入口**：`task_class` / `kill_pending` 字段、三个创建入口的写入（`creat_kthread`→`kernel`、`user_task_init`/`thread_spawn`→`user`、`idle_specified_constructor`→`unset`）、`task_launch` / `kthread_init` 的 `unset` 拒绝校验。**不需要改 `creat_kthread` 的任何调用点。**
2. **自裁检查点**：阻塞原语入口 + `sched()` 选任务前的 `kill_pending` 自检与 `set_zombie` 跳过逻辑。
3. **内部置位接口**：`kill_pending` 的成对谓词 + 置位接口（`kill_test` 内部调用；**v1 不开外部/shell 级 kill，不开用户 syscall**）。
4. **验收工具**：`sleep <us>` 与 `kill_test <场景> <arm_us> [poll_us]` 两条 kshell 命令（`sched_kshell_commands.cpp` 表）；`kill_test` 先只带 `spin` 场景。
5. **场景迭代**：`sleep` → `queue` → `if0`，每个独立 commit（见 §8.5）。

---

## 十、待设计方拍板

1. `task_class` 的取值 —— **已定**：只留 `unset / kernel / user` 三档，暂时不细分。
2. `unset` 的处理 —— **已定**：`task_launch` 直接拒绝启动（fail-safe：漏声明的线程起不来，不静默成为"默认可杀"）。
3. `termination_kind_t::killed` 的 `exit_status` 口径 —— **已定：v1 不做**。第一版只考虑 kthread，uthread 时再谈。
4. `kill_test` 是否自足 —— **已定**：v1 唯一模式就是自足（无开关）；`kill_k <tid>` 整条砍掉（§8.3）。
5. `kill_test` 的轮询粒度 `poll_us` 默认值 —— **已定**：2000 µs（与 `uexec` 一致）。
6. `if0` 场景"预期失败"的记账方式 —— **已定**：`failed++`（`if0` 默认不进 CI 脚本，人工跑时超时就按普通失败记）。

---

*本文件为 draft，拍板前随时可覆盖；历史与决策理由以 git commit 为准。*
