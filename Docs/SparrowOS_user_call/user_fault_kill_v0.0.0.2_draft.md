# 用户态异常斩杀（v0.0.0.2）设计草案

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 状态：draft（未经编译 + 测试 + 冷却，不得当契约）
> 范围：把「ring3 硬件异常 → panic」改成「留证 → 标死 task → 调度走」，
> 并加一套可独立观测的每 CPU 异常计数 + PCB 终止原因。

---

## 1. 目标

v0.0.0 / 0.0.1 里，用户态 #PF / #GP / #UD / #DE 一律 `panic_v2`，一个测试程序
的 bug 会停掉整机。v0.0.0.2 要求：

1. **用户态的失败不等于内核 bug**：异常发生在 ring3 时，只终止那个进程；
2. **留下可查的原因**：PCB 里记录「正常 exit 还是被哪个异常斩杀」；
3. **可独立观测**：每 CPU、每 IDT 异常向量的发生次数，用计数器变化实证异常
   真的发生过，而不是依赖某条日志是否被读到；
4. **从异常上下文接回调度器**：斩杀后不是 iret 回故障指令，也不是停转，
   而是像 `exit` 一样切到下一个任务。

---

## 2. PCB：终止原因（`process::termination`）

```cpp
enum class termination_kind_t : uint8_t {
    running = 0,   // 还在跑
    exited  = 1,   // exit(nr=60)
    fault   = 2,   // ring3 硬件异常被斩杀
};

struct termination_record_t {
    uint8_t  kind;       // termination_kind_t
    uint8_t  vector;     // fault 向量号；exited 时为 0
    uint32_t errcode;    // 硬件错误码（#PF/#GP/#TS；无则 0）
    uint64_t address;    // #PF 的 CR2；其余为 0
    uint64_t rip;        // 故障指令 RIP
};
```

`process` 增加一个 `termination_record_t termination;` 字段；`exit_status`
继续保留，数值约定：

| 场景 | exit_status |
|---|---|
| `exit(n)` | `n`（低 8 位） |
| ring3 异常 | `128 + vector`（借用 shell 的「被信号杀死」编码） |

`128+vec` 只是给人看的便捷值，**权威原因是 `termination.kind`**。取 128+vec
是因为 vec ∈ [0,31]，结果落在 128..159，不溢出 wait 可见的低 8 位。

写点：

- `do_exit()`：`kind = exited`；
- `user_fault_kill()`：`kind = fault` + vector/errcode/address/rip。
- 两处都同步 `priv_ctx.rdi` 与 `uctx->xtd_ctx.rdi`（`zombie_observe` 从
  `priv_ctx.rdi` 取退出码，这与 `do_exit` 的三处单写点一致）。

---

## 3. 每 CPU 异常计数（`exc_stats`）

`src/include/arch/x86_64/Interrupt_system/exc_stats.h` +
`src/arch/x86_64/Interrupts/exc_stats.cpp`：

```cpp
constexpr uint32_t VECTOR_COUNT = 32;

// 存储已溶解进每核 gs_complex_t（GS_complex.h）：
struct exc_stats_t {
    uint64_t count[32];       // 进入该向量的次数（任意 CPL）
    uint64_t user_count[32];  // 其中 CS.RPL == 3
    uint64_t user_kills;      // 用户态异常斩杀总次数
    uint64_t last_tid;        // 最近一次斩杀：task*
    uint64_t last_vector;
    uint64_t last_errcode;
    uint64_t last_rip;
    uint64_t last_cr2;
};
// gs_complex_t::exc_stats —— 每核一份，取代原 excstats::g_cpu[MAX_PROCESSORS_COUNT]
```

- 写入：异常入口 `excstats::count(vec, from_user)`，写本核 `gs_complex_t::exc_stats`，
  per-CPU 无锁自增；越界向量静默丢弃（计数是旁路，不能成为新的故障源）。
- 访问：本核 `get_gs_base()->exc_stats`；跨核按
  `conjucnt_GSs.vbase() + p * GS_COMPLEX_STRIDE` 定位。
- 读取：kshell `excstat` 命令。因为读侧可能看到 64 位字段的半更新快照，
  这是**诊断数据**，不做事务语义；`user_kills` 最后自增，保证看到它变化时
  现场字段已经写完。
- 统计口径只覆盖 0..31（架构异常）；32 以上的软中断/IPI/外部中断不计。

入口覆盖：

| 向量 | 入口 |
|---|---|
| 0 #DE、1 #DB、2 NMI、3 #BP、4 #OF、6 #UD | 各自的 `*_cpp_enter` |
| 8 #DF、10 #TS、13 #GP、14 #PF | 各自的 static handler（IDT 与 FRED 共用） |
| 18 #MC、19 #XM、20 #VE、21 #CP | 各自的 `*_cpp_enter` |

FRED 路由调用同一批函数，因此 FRED 路径自动计数，不重复。

---

## 4. 斩杀路径（`exceptions_handler.cpp::user_fault_kill`）

```
ring3 硬件异常
  → *_cpp_enter
      · excstats::count(vec, from_user=true)
      · CS.RPL==3 → user_fault_kill(tag, vec, frame, errcode, cr2)
         1. wraith::log_exc_frame（黑匣子）
         2. pr_err("[USER-FAULT] ...")（检索锚点；级别从 FATAL 降为 ERROR）
         3. 没有可标死的 PCB → 只能 panic（无法归因）
         4. excstats::record_user_kill(tid, vec, err, rip, cr2)
         5. p->termination = {fault, vec, err, cr2, rip};
            p->exit_status = 128+vec；同步 priv_ctx.rdi / uctx.rdi
         6. task_lock 内 task_event_shift(offline) + set_zombie()
         7. pr_notice("[USER-KILL] ... -> zombie")
         8. get_self_scheduler()->next_task_with_routine()   ← 永不返回
```

**为什么安全**（与 v0.0.0 的「不敢做」相比，条件变了）：

- 故障发生在 ring3 ⇒ 该任务没持任何内核锁，也没有半截内核调用帧要恢复；
- 它和 `kthread exit` 的处境同构：`sched()` 只依赖 `to_run` 的帧与状态，
  `prev` 的栈在交接后不再被读取（`[FIX-H1]` 的「零访问」契约）；
- TSS.rsp0 / IST 在下次陷入时由硬件重新装载，放弃当前异常帧不会泄漏栈。

**仍然 panic**：

- `#DF`：帧已不可信；
- 内核态（RPL==0）异常：真正的主人 bug；
- ring3 异常但拿不到 PCB（内核线程 / uctx 已被拆）：无法归因。

用户态 `#MC` 也走斩杀（模拟器语境：杀掉吃到硬件错误的进程比停整机更符合
本代目标）。真机语义要另开一笔重新评估。

`#BP` 从「cli/hlt 停整机」改为：内核态保持停机，ring3 斩杀。

---

## 5. 观测面

### 5.1 `excstat [reset]`

```
excstat cpu0: user_kills=0
excstat cpu1: user_kills=3
  [0] DE total=1 user=1
  [6] UD total=1 user=1
  [14] PF total=1 user=1
  last-kill: tid=0xffff800202009a10 vec=0(DE) err=0x0 rip=0x401029 cr2=0x0
```

- `reset` 在跑用例前清零，delta 更直观；它只清 `gs_complex_t::exc_stats`
  （count/user_count/user_kills/last_*），**不清** `out_interrupt_count`（硬件中断递送计数）。
- 计数器是硬件事件的旁路证据，与串口日志是否被读无关。

### 5.2 `uexec` 收尾

```
[uexec] tid=8 state=zombie exit=142 after_us=2190
[uexec] time_bank tid=8 init=2565us/1 run_uthread=1229us/1 cur=offline+930us
[uexec] termination tid=8 kind=fault vec=14(PF) err=0x6 addr=0xdead0000 rip=0x40102d status=142
[uexec] reaped tid=8 exit=142 fpa_pages=...->... delta=0
```

正常退出则是 `termination ... kind=exited status=7`。

---

## 6. 验收

新增 `userland/0.0/apps/ufault/ufault.cpp`，同一份源码按 `UF_KIND`
编成三个程序：

| 程序 | 触发 | 向量 |
|---|---|---|
| `ufault_pf` | 写未映射用户地址 `0xdead0000` | 14 #PF |
| `ufault_ud` | `ud2` | 6 #UD |
| `ufault_de` | `div %rcx`，rcx=0 | 0 #DE |
| `ufault_gp` | `cli`（CPL=3 且 IOPL=0） | 13 #GP |

脚本 `scripts/kshell/user_0_0_2.txt`：

```
excstat reset
uexec /tests/ufault_pf 200000
uexec /tests/ufault_ud 200000
uexec /tests/ufault_de 200000
uexec /tests/ufault_gp 200000
excstat
```

判绿：

- 4 条 `termination ... kind=fault`，vec = 14 / 6 / 0 / 13，`status` = 142 / 134 / 128 / 141；
- 4 条 `reaped ... delta=0`；
- `excstat` 对应向量 `user=1`（DE/UD/PF/GP），`user_kills` 之和 = 4；
- 全程无 `PANIC`，脚本 `status=OK failed=0`。

实测（TCG 与 KVM 各一轮）：

```
TCG: [0] DE / [6] UD / [13] GP / [14] PF —— 各 total=1 user=1
KVM: 同上；四轮 after_us ≈ 2 ms
```

`#GP` 用 `cli`（0F FA）：CPL(3) > IOPL(0) → #GP(0)。

**坑（实测）**：最初用 `wbinvd`（0F 09），但在 QEMU TCG 下这条指令不做 CPL
检查，ring3 执行会静默变成 no-op（进程直接走到 exit(0)，`kind=exited`）。
`cli`/`hlt` 这类 QEMU 有显式 privilege check 的指令才是可靠的 #GP 来源。

---

## 7. 已知缺口 / 待拍板

1. **异常计数是按 CPU 的，不是按进程的**。要看「某个进程触发了几次异常」，得靠
   `last-kill` + 每次斩杀前的日志；按进程累计要等 PCB 加异常计数（未做）。
2. **`excstat reset` 是全局清零**，多用户测试并发跑时会互相干扰；
   单进程串行用例不受影响。
3. **`fault` 进程的 `uexec` 仍返回 SUCCESS**：它完成了「运行 → 观察 → 收尸」。
   若要把「异常终止」当 CI 失败，需要在 SCRIPT 判定层加规则（未做）。
4. **`#PF` 仍然不可修复**：本代只是不 panic，没有按需分页 / 用户态 fault upcall
   （见 `ummu_fault_upcall_draft.md`）。
5. **`#MC` 斩杀是模拟器口径**，真机要重新评估（可能应保留 panic 或走 MCE 回收）。
