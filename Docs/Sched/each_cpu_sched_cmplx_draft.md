# `each_cpu_sched_cmplx` — 每核调度域结构体收归 设计草案

> 状态：**draft（非契约，可随时覆盖）** — 2026-12-09
> 参与者：设计方（PS）决策 / AI（Raven）调研与方案
> 本文只写最终设计结论；博弈过程与否决理由进 git commit message（`HISTORIAN.md` §一.3）

---

## 0. 一句话目标

把**调度器业务**的每核状态从「4096 定长 .bss 数组 + 各自独立的 FPA 数组 + 散落指针」
收归成**一个每核大结构体数组** `each_cpu_sched_cmplx[logical_processor_count]`，
用 FPA exact 一次性分配、永不释放（**明确不支持 CPU 热插拔**）。

### 0.1 设计方裁决记录（2026-12-09，五条）

| # | 裁决 | 落点 |
|---|---|---|
| 1 | 命名 `each_cpu_rt_private` → **`each_cpu_sched_cmplx`** | 全文 / §2 |
| 2 | 只溶解**调度器业务**；其它 per-processor 结构功能边界清晰就不动 | §1.1 收 / §1.2 不收 |
| 3 | 早期异常**只能空指针跳过**，其唯一后果**有且仅有 panic** | §1.3 |
| 4 | `AddressSpace::tlb_holding_bitmap` 是 AddressSpace 自己的成员，**不收** | §1.2 |
| 5 | `each_cpu_at(pid)` 越界 **0 容忍，直接 panic**（WRAITH `G8` 的"只记录不 panic"作废） | §7 |

---

## 1. 范围

### 1.1 收（调度器业务，边界同属 `src/scheduler/` + `Scheduler/sched_handoff.h`）

| 溶解对象 | 现状 | 现位置 |
|---|---|---|
| `per_processor_scheduler sched` | **已溶入** `each_cpu_sched_cmplx::sched`（首字段），FPA exact + 逐核 placement new + `placed_init`（跳 2 落地） | 结构体 `Scheduler/each_cpu_sched_cmplx.h`；分配与逐核构造在 `per_processor_scheduler.cpp::sched_handoff_init()`（原 `kinit.cpp:219-235` 分配段已删） |
| `sched_commit_area commit` | `g_sched_commit[]`，FPA exact + memset | `per_processor_scheduler.cpp:139, 247-258` |
| `task* volatile running` | **`.bss[4096]`，32 KiB** | `per_processor_scheduler.cpp:89`（声明 `sched_handoff.h:34`） |
| `task* volatile leaving` | **`.bss[4096]`，32 KiB** | `per_processor_scheduler.cpp:90`（`sched_handoff.h:43`） |
| `volatile uint8_t in_sched` | **`.bss[4096]`，4 KiB** | `per_processor_scheduler.cpp:91`（`sched_handoff.h:47`） |
| `g_sched_ncpu`（核数快照） | 全局标量 | `per_processor_scheduler.cpp:92`（`sched_handoff.h:50`） |

### 1.2 不收（功能边界清晰，不动 —— 设计方 2026-12-09 裁决）

| 对象 | 为什么不动 |
|---|---|
| `ktime::per_cpu_timer_base`（`g_timer_bases[]`） | **设计方裁决不收**，留在 ktime。`Docs/Sched/per_cpu_timer_draft.md` §九.2 已定项（"与 `global_schedulers` 同命运、不挂 `per_processor_scheduler`、不新增 GS 槽"）**原样有效，本次不改判** |
| ~~`excstats::g_cpu[4096]`~~ → 已溶入 `gs_complex_t::exc_stats` | 本任务改判：异常统计随 GS 复合体走（每核 560 B），不再保留全局数组；不属于调度器域 |
| `AddressSpace::tlb_holding_bitmap` | **设计方裁决不收** —— 它是 `AddressSpace` 自己的成员（每实例一份），语义是"哪些核欠我一次失效"，不是 per-CPU 私有 |
| `HCB_ARRAY`、`fpa statistics_arr`、`kspace_pagetable_statistics`、`g_panic_slots`、`global_pt_blackboxes`、NVMe `sqs/cqs`、`gs_complex_t`、hdstacks | 已是正确形态（指针 + 启动期按 `logical_processor_count` 分配），缺的只是一两行边界断言，不是重构 |
| `g_gs_by_apicid[]` | 索引键是 **x2APIC ID** 不是 pid，与本结构不同域 |

> 调研全景（含 memory / 驱动 / utils 的逐条清单与越界清单）见本轮调研记录；
> 本文件只落**已拍板的设计**，不复述调研过程。

### 1.3 早期异常策略（设计方 2026-12-09 裁决）

**早期异常的唯一后果有且仅有一个：panic。**

- 能跳过的地方（访问器发现结构体未就绪）→ 空指针跳过；
- 跳不过的地方（例如异常路径里要重调度）→ 就让它 panic，**不为早期异常做兜底/双份存储**。
- 本次范围下实测**无早期窗口**：异常/IRQ 路径对调度侧数据的唯一引用是
  `user_fault.cpp:119/206` 的 `get_self_scheduler()->next_task_with_routine()`，
  而 ring3 斩杀远晚于 `kernel_start`；`g_cpu_running/leaving/in_sched`、
  `g_sched_commit`、`global_schedulers` 在异常/IRQ 路径**零引用**。
  （`exc_stats` 已溶入 `gs_complex_t`，其初始化随 GS 复合体在 IDT 之前完成，
  不像原方案那样有 IDT 早于 FPA 的窗口 —— 问题消解。）

---

## 2. 结构体

```cpp
// src/include/Scheduler/each_cpu_sched_cmplx.h   （只声明，不新增 .cpp，不动 CMake）
struct each_cpu_sched_cmplx {
    per_processor_scheduler   sched;      // 溶解 global_schedulers[pid]；alignas(64)
    sched_commit_area         commit;     // ⚠️ frame 必须保持是首字段（见 §9.1）
    task* volatile            running;    // 溶解 g_cpu_running[pid]
    task* volatile            leaving;    // 溶解 g_cpu_leaving[pid]
    volatile uint8_t          in_sched;   // 溶解 g_cpu_in_sched[pid]
};

static each_cpu_sched_cmplx* g_each_cpu_sched_cmplx;   // .bss 只留指针
static uint32_t              g_each_cpu_sched_cmplx_ncpu;   // 取代 g_sched_ncpu
```

- **`sched_commit_area` 从 `per_processor_scheduler.cpp` 内部挪进本头文件**（它是本结构的
  一个成员，必须对成员声明可见）；`per_processor_scheduler` 仍留在
  `per_processor_scheduler.h`，本头 include 它 —— **不产生循环包含**
  （`per_processor_scheduler.h` 不 include 本头）。
- `g_sched_ncpu` 更名为 `g_each_cpu_sched_cmplx_ncpu`（全局快照，非每核字段）。
- `sched_commit_area::sched` 字段 v1 **保留**（`sched_commit_publish:202` 用它取
  `sched_lock`），不动它 = 少改一行；后续可选清理。

### 2.1 访问器

```cpp
// 本核（热路径）：GS 槽 6 → &g_each_cpu_sched_cmplx[fast_get_processor_id()]
inline each_cpu_sched_cmplx& each_cpu_self();
// 跨核：上界 = g_each_cpu_sched_cmplx_ncpu，越界直接 panic（0 容忍，见 §7）
each_cpu_sched_cmplx& each_cpu_at(uint32_t pid);
```

**GS 槽位**（`src/include/arch/x86_64/abi/GS_Slots_index_definitions.h`，现用 0~5）：

| 槽 | 语义 | 变化 |
|---|---|---|
| 5 `PROCESSOR_SCHEDULER_GS_INDEX` | `per_processor_scheduler*` | **语义不变**，值改为 `&g_each_cpu_sched_cmplx[pid].sched` ⇒ `get_self_scheduler()`（`per_processor_scheduler.cpp:597-599`）**函数体与 13 个调用点零改动** |
| **6 `EACH_CPU_SCHED_CMPLX_GS_INDEX`（新增）** | `each_cpu_sched_cmplx*` | 给 `commit` / `running` / `leaving` / `in_sched` 的本核快路径用 |

备选（不推荐）：只开槽 6，`get_self_scheduler()` 改成 `&read_gs_u64(6)->sched`
——省一个槽，代价是热路径多一次解引用 + 改一个被 13 处调用的函数。

写入点**只有两处**：`kinit.cpp:238`（BSP）与 `kinit.cpp:351`（AP 自己的 GS 落地），
两处各写 5、6 两个槽。

---

## 3. 分配（设计方 2026-12-09 裁决：FPA exact、不释放、不支持热插拔）

抄 `kinit.cpp:219-235` / `time.cpp:181-201` 的既有范式：

```cpp
const uint64_t bytes = (uint64_t)n * sizeof(each_cpu_sched_cmplx);
const uint64_t pages = (bytes + 0xFFFull) >> 12;
phyaddr_t pbase = FreePagesAllocator::alloc(pages << 12, BUDDY_ALLOC_EXACT,
                                            page_state_t::kernel_pinned, kurd);
g_each_cpu_sched_cmplx = reinterpret_cast<each_cpu_sched_cmplx*>(PHYACC_VA(pbase));
__builtin_memset(g_each_cpu_sched_cmplx, 0, pages << 12);   // 只清字节区
for (uint32_t i = 0; i < n; ++i)
    new (&g_each_cpu_sched_cmplx[i]) each_cpu_sched_cmplx();  // 非平凡类型必须真构造
```

- **不登记独立 VM 区间**，走主窗口 `PHYACC_VA`（与 NVMe DMA 数组、`g_sched_commit` 同源）；
- **没有 free 路径**：`page_state_t::kernel_pinned` 维持到 panic。
  **"明确不支持 CPU 热插拔"写进 struct 头注**，否则后人会以为是漏了释放；
- `n` 沿用 `sched_handoff_init()` 的 fail-fast：`n==0 || n>MAX_PROCESSORS_COUNT → MAX`，
  `n > 64 → init_fatal::halt`（affinity u64 掩码限制，`per_processor_scheduler.cpp:238-239`）；
- `per_processor_scheduler` 含 `spinlock_cpp_t` / `task idle` / `ready_queue`（`ListIntrusive`，非平凡）
  ⇒ **必须 placement new**，禁止只 memset（宪法 §3.4.1）。

---

## 4. 初始化时序

现状（`kinit.cpp`，均在 AP 启动前；跳 2 落地后的实际形态）：

```
:222      sched_handoff_init()  → alloc each_cpu_sched_cmplx + 逐核 placement new
                                 + placed_init(cx->stacks_ptr, i) + 提交栈领地 + 记 ncpu
                                 （原 :219-235 的 global_schedulers 分配段已并入此处）
:226-230  gs_u64_write(slot6, &each_cpu_at(self))
           → gs_u64_write(slot5, &each_cpu_self().sched)   ← 槽 6 必须先落（槽 5 值经它取）
:234      ktime::timer_base_init()        ← 不动（§1.2）
:345-347  AP 侧同样先写 slot6 再写 slot5（ap_init 内，位置不变）
```

`:219-238` 已合并成一次 `sched_handoff_init()`（分配 → 逐核 placement new +
`placed_init` → 提交栈领地 → 记 ncpu；写槽留在 `kinit.cpp` 的调用点之后），
timer 与 AP 侧位置不变。**调用时机完全不变 ⇒ 无新的时序风险。**
⚠️ 槽 5 / 槽 6 在两处写入点内**顺序对调**（6 先 5 后）：槽 5 的值改走
`each_cpu_self()`（读槽 6），先写 6 才读得到本核结构体指针。

---

## 5. 溶解映射（旧 → 新）

| 旧访问 | 新访问 | 位置 |
|---|---|---|
| `global_schedulers[pid]` / `get_other_scheduler(pid)` | `each_cpu_at(pid).sched`（**已落地**：`get_other_scheduler` 体内只此一句，上界 panic 由 `each_cpu_at` 承担，不另加一层兜底） | `per_processor_scheduler.cpp::get_other_scheduler`（跳 2；原 `:626-629` 零上界洞随之消解，见 §7） |
| `get_self_scheduler()` | 不变（槽 5） | `per_processor_scheduler.cpp:597` |
| `&g_sched_commit[cidx]` | `&each_cpu_self().commit` | `:447`（原 `cidx = self_cpu < g_sched_ncpu ? : 0` 静默回绕 → 消失） |
| `g_cpu_running[i]` | `each_cpu_at(i).running`（跨核扫）/ `each_cpu_self().running`（本核） | `:177/:261/:325/:533-534`、`sched_kshell_commands.cpp:73` |
| `g_cpu_leaving[i]` | 同上 | `:193/:212/:262/:326/:338/:520` |
| `g_cpu_in_sched[i]` | 同上 | `:194/:213/:263/:539/:621`、`kthread_interfaces.cpp:256/264` |
| `g_sched_ncpu` | `g_each_cpu_sched_cmplx_ncpu` | `:234/:323/:334/:446`、`sched_kshell_commands.cpp:68` |

**跨文件调用点只有两个**：`src/scheduler/sched_kshell_commands.cpp` 与
`src/scheduler/kthread_interfaces.cpp`；其余全在 `per_processor_scheduler.cpp` 内。
（`get_other_scheduler` 的跨文件调用点另在 `bq_system.cpp` / `kthread_interfaces.cpp` /
`user_task.cpp` —— 跳 2 起它们全都经 `each_cpu_at()` 的同一条上界。）

`MAX_PROCESSORS_COUNT` 的 `< MAX` 门在收归后**多数自然消失**：本核访问走 GS 槽
（无需索引，无需边界），跨核访问统一走 `each_cpu_at()`（一个上界）。

---

## 6. 提交拆分（bisect-safe，宪法 §7）

| 跳 | 内容 | 每跳验证 |
|---|---|---|
| **1** | 新头文件 + FPA 分配 + 槽 6 + ncpu 改名；溶解 `sched_commit_area` + `running/leaving/in_sched`（`sched_commit_publish` 一个函数内三者联动，必须同跳） | `build/kernel` + `run-script.sh --mode kvm --script /scripts/smoke.txt` + **`fpu_0_1_0_{nm,mf,xm}`**（交接路径强相关） |
| **2** | 溶解 `global_schedulers`（`get_other_scheduler` 收口 + 上界落地） | 同上 + `affinity_stress.txt`（跨核选核） |
| **3** | 收尾：删 `.bss` 三数组与 `g_sched_commit` 残留、删 `MAX_PROCESSORS_COUNT` 余留引用、文档同步 | 同跳 1 |

**同 commit 必须同步 `Docs/LockDiscipline.md`**（宪法红线 6）：`:87` 那行明确写着
"`sched_commit_publish` 在 `prev->task_lock` 内完成…清 `g_cpu_leaving`"——
跳 1 改了 `g_cpu_leaving` 的宿主，跳 2 让 `sched_lock` 换宿主（数组元素 → 结构体成员），
两跳都要碰该行。

---

## 7. 越界处置（设计方 2026-12-09 裁决：**0 容忍，直接 panic**）

`each_cpu_at(pid)` 的上界 = `g_each_cpu_sched_cmplx_ncpu`，**越界不兜底、不降级、不只记录，
直接 `panic_with_kurd(...)` fail-fast**。

- pid 来自 `task::belonged_processor_id`，可被踩坏；越界后原本会「链链表 + 取放
  `sched_lock`」写野内存（WRAITH `P3/MS-11`）。0 容忍 = 把「索引被踩」当场定性为真 bug，
  宁可 panic 也不静默损坏。
- 与 §1.3 同一口径：**早期/坏数据的唯一后果就是 panic**，不做任何兜底分支。
- WRAITH 补丁 `G8` 的"只记录不 panic"建议**按本裁决作废**（不再落地）。
- 现状零上界（`per_processor_scheduler.cpp:626-629`）随之补上 —— 这是收归的一部分，
  不是可选项。

---

## 8. 风险与硬约束

| # | 约束 | 依据 |
|---|---|---|
| 9.1 | **`sched_commit_area::frame 必须是首字段`**（asm `r12 = &area` → `mov rsp, r12` 直接把 `&area` 当帧指针）。嵌进大结构体不破坏它（成员内偏移不变），但**禁止重排 `sched_commit_area` 内部字段** | `yield.asm:166-182` |
| 9.2 | `sched_commit_publish` 运行在 4 KiB 提交栈上，**禁止任何堆分配**；经 GS 槽 6 取结构体指针不涉及分配，合规 | `per_processor_scheduler.cpp:151-154` |
| 9.3 | `ktime` 的 4 处 `g_timer_bases == nullptr` 守卫（`time.cpp:227/281/307/329`）**不受影响**（timer 不收） | §1.2 |
| 9.4 | 本结构**不在** `gs_complex_t` 里：后者是 init.elf 所有的 ABI 容器（`phase_3b.cpp:247` 分配），内核每核私有状态另起 FPA 数组 + GS 快指针，边界干净 | `GS_complex.h` |
| 9.5 | 提交栈领地 `commit_stack_territory`（`per_processor_scheduler.cpp:266-316`）仍需独立 VA 映射（有 guard 页），**不并入**本结构的物理分配 | 同左 |

---

## 9. 收益

- `.bss` 减 **68 KiB**（三数组 4096 项 → ncpu 项，实践中 ncpu ≤ 64）；
- 每核调度域状态从 4 个载体（2 个 FPA 数组 + 1 个 .bss 数组 + 指针）→ **1 个数组、1 个指针、1 个 GS 槽**；
- 跨核索引从 6 处散落上界 → **1 个 `each_cpu_at()`**，`get_other_scheduler` 零上界洞（WRAITH `P3/MS-11`）随收归消解；
- `cidx` 静默回绕（`:446`）、`g_sched_ncpu ?: MAX` 退化扫描（`:323/:334`）等防御分支一并消失。

---

## 10. 实施状态

| 跳 | commit | 状态 |
|---|---|---|
| 1 | `1118681` | **已落地**：新头文件 + 槽 6 + `commit/running/leaving/in_sched` 溶解；build 零错误，KVM `smoke` + `fpu_0_1_0_{nm,mf,xm}` 全 `RESULT=OK` |
| 2 | `3a64c36` | **已落地**：`sched` 首字段 + `global_schedulers` 全部痕迹溶解 + `get_other_scheduler` 收口到 `each_cpu_at()`（0 容忍上界）；build 零错误零警告，KVM `smoke` / `user_0_0_0` / `fpu_0_1_0_{nm,mf,xm}` 五条全 `RESULT=OK` 且 `##SCRIPT_DONE## status=OK failed=0 unknown=0 parse_err=0`，五份串口 `PANIC` 计数全 0；`affinity_stress.txt` 未打进 initramfs（`configs/initramfs_config.json` 未列，归跳 4），本轮按指定的 5 条清单验证 |
| 3 | `cdebabd` | **已落地**：收尾三件事 —— `dev_tools/` 符号名同步（跳 1/2 删了 `g_cpu_running[]` / `g_sched_ncpu`，按符号查表的工具已断）、`sched_commit_area::cpu` 死字段清理（只写无读者，`frame` 仍首字段、其余字段未动）、文档同步；build 零错误零警告，KVM `smoke` / `user_0_0_0` / `fpu_0_1_0_{nm,mf,xm}` 五条全 `RESULT=OK` 且 `##SCRIPT_DONE## status=OK failed=0 unknown=0 parse_err=0`，五份串口 `PANIC` 计数全 0；`dev_tools/postmortem/selftest.py` 自检 `SELFTEST OK`（见 §10.1） |

### 10.1 跳 3 的工具处理结论与遗留债务（2026-12-09）

**关键事实**：`g_each_cpu_sched_cmplx` 是**运行期指针**（.bss 只存 8 字节，值 = FPA
分配的数组基址），不像原 `g_cpu_running[]` 那样链接期就有元素地址 —— 所以不能按
"改字符串"处理，必须「先解引用指针拿基址，再按 `offsetof(each_cpu_sched_cmplx, running)`
+ `i * sizeof(each_cpu_sched_cmplx)` 求每核字段地址」。

**A 项处理结论（逐工具）：**

| 工具 | 改法 |
|---|---|
| `dev_tools/postmortem/pm-dump.cpp` | include `Scheduler/each_cpu_sched_cmplx.h`，用 `offsetof` / `sizeof`（编译期布局，与写入方同一份头，不硬编码偏移）；`read_threads` 先读 8 字节指针值再逐核走页表。新增 `--print-layout`（不读输入、不查符号，只打编译期布局 JSON），**不新增构建目标、不动 CMake** |
| `dev_tools/postmortem/selftest.py` | 合成转储改为「.bss 写指针 + 数组页 + task 独占页」，页数与偏移全部来自 `pm-dump --print-layout`（同源，不硬编码）；符号缺失显式 `SystemExit` |
| `dev_tools/postmortem/stage_3.py` | 只改措辞（docstring 的 A 路描述 + 一条 warn 文案），判据与产物不变 —— 它只消费 `facts.json`，不自己查符号 |
| `dev_tools/wraith/wraith-stackcheck.py` | gdb 直接读 `g_each_cpu_sched_cmplx[i].running`（DWARF 算偏移，与 C++ 同源）；ncpu 改读 `g_each_cpu_sched_cmplx_ncpu`。**读不到 → 显式 `route_a=unavailable` + `VERDICT=FAIL`**，绝不拿 0 当"没在跑"静默放过双调度；`g_each_cpu_sched_cmplx == 0`（数组未分配的早期）如实报 `early` 并说明 INV-A 空真 |
| `dev_tools/postmortem/README.md` / `dev_tools/wraith/README.md` | 当前态符号名同步（`g_cpu_running` → `g_each_cpu_sched_cmplx` / `each_cpu_sched_cmplx::running`） |

**顺带修掉的既有欠账（与收归无关，但不修自检就跑不绿）**：`selftest.py` 里 task 的
手写偏移在 `1243633`（2026-12-08 剪 `u_ctx_t` 字段）之后就已错位 —— 合成 task 全是 0、
stage 3 的 name/rsp 断言必挂。本跳一并改成从 `pm-dump --print-layout` 同源取值
（`task` 的 `size` / 各字段偏移 / iret rip/cs/rsp），并把 task 从槽位页挪出独占一页
（`sizeof(task)` 已到 1 KiB 量级，塞不进槽位页尾）。

**遗留债务（超出跳 3 范围，未动）：**

- `Docs/Postmortem/postmortem_automation_draft.md` 的 A 路描述仍写 `g_cpu_running[]`；
- `Docs/Sched/per_cpu_timer_draft.md` §十 时间线里还有三处 `g_cpu_in_sched[cpu]` 旧名
  （§九.2 第 2 条的"与 `global_schedulers` 同命运"已按跳 3 改成"与每核调度域结构体同法"，
  **ktime 的设计结论一字未动**）；
- `Docs/Debug/sched_handoff_commit_fix_draft.md` 的 `sched_commit_area` 草图仍含 `cpu`
  字段与更早的 2048 B 栈形态（历史 draft）；
- `Docs/Debug/WRAITH/*` 按史官纪律**不改写** —— 里面的 `g_cpu_running[]` 是当时的事实。

### 10.2 收归后 A/B 验证（KVM，同一 uelf SCRIPT 前端，2026-12-09）

**设置**：A = `2489f0d`（改动前构建，串口留档 `/tmp/opencode/ab/A/`）；
B = 跳 3 完成后（`/tmp/opencode/ab/B/`）。两侧同为
`dev_tools/kshell-ci/run-script.sh --mode kvm`，**同一组脚本**
`fpu_0_1_0_{nm,mf,xm}.txt` + `smoke.txt`；比对脚本 `/tmp/opencode/ab/ab_compare.sh`
（两级判据：硬门 + 观察项）。

**硬门结果 —— `AB_RESULT=PASS`（4/4）**：

| 脚本 | verdict | 关键行为行 | PANIC(A/B) |
|---|---|---|---|
| `fpu_0_1_0_nm` | OK / OK | **IDENTICAL**（6 行） | 0 / 0 |
| `fpu_0_1_0_mf` | OK / OK | **IDENTICAL**（6 行） | 0 / 0 |
| `fpu_0_1_0_xm` | OK / OK | **IDENTICAL**（6 行） | 0 / 0 |
| `smoke` | OK / OK | **IDENTICAL** | 0 / 0 |

逐字一致的语义行：`exit=7` / `exit=144` / `exit=147`、`kind=fault vec=16(MF)` /
`vec=19(XM)`、`lazy allocs 0→1` + `bytes=832`、`fpa_pages … delta=-640`、
`status=OK failed=0 unknown=0 parse_err=0`。

**比对方法的两条教训（写死，别再踩）**：

1. **天然抖动字段必须归一化**：`after_us`（KVM 原生时序）、`fpa_pages` 绝对值、
   `SCRIPT_DONE` 的 `out_bytes` 同一份镜像跑多遍就不同。首轮把它们纳入硬门，
   三份 fpu 全报 DIFF —— 那是**比对工具的问题，不是回归**（判据修订后才 PASS）。
2. **资源计数不能作 A/B 判据**：B 侧**同一份镜像连跑三遍**，
   FPA `calls: alloc` = 38 / 40 / 40、`heaps online` = 3 / 4 / 4、
   heap `alloc` = 450 / 450 / 461 —— **运行间噪声 ≥ 预期效应**。
   所以「收归把 3 次 FPA 分配合并成 2 次、`alloc` 应少 1」这个预期收益
   **用 `meminfo` 抽样测不出来**，要换判据（vminfo 逐条区间 / 逐次分配打点）。
   两侧稳定的只有 `budget` 与 heap `used=85865`。

**范围声明**：本 A/B 只证明**行为等价**（交接 / FPU 切换 / 异常斩杀 / 资源回收全不变），
不测性能（KVM 原生时序抖动大，`after_us` 20141~20204 同镜像内就漂）。
`.bss` 减 68 KiB 是编译期确定值，未做独立复测。

