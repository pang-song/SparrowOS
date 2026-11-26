# 调度器交接提交修复（方案 B 落地）—— draft

> **状态：draft（2026-11-05）**。已过编译 + TCG 批量验证（数字见 §6），**未过长期冷却**，
> 也还没在 KVM / 真实机长跑。设计方确认前不升 `_spec.md`。
> 问题档案（根因静态审查 + reprov4 取证）：`Docs/Debug/sched_handoff_stack_race_static_review.md`。
> 发病率测量（同镜像四臂）：`Docs/Debug/BUG_ap_bringup_iret_race_incidence.md`。

---

## 0. 一句话

`sched()` 把「prev 不再拥有本核」这件事**发布得太早**：发布之后本核仍要读自己的旧栈帧
（`to_run` 等局部）并 `call` 到 iret（压返回地址/溢出入参），而 prev 此时已可被别核偷走。
修复把**发布动作搬到「已经不在旧栈上」之后**：每核静态 iret 帧 + 静态提交栈 + `cli` 到 `iretq`
+ `g_cpu_leaving[]` 登记。发布之后本核对旧栈**零读写**。

---

## 1. 五个 panic 样本（TCG 默认档，带 vmcore + 寄存器上下文）

抓取命令（每个样本 8.1 GB 物理转储 + 1.0 GB 虚拟视角 core + `.vmcore.regs` 全 CPU 寄存器）：

```sh
cd /home/PS/PS_git/OS_pj_uefi/kernel
QEMU_BIN=/home/PS/PS_git/qemu/build/qemu-system-x86_64 \
  Tools/tcg-trace/tcg-trace.sh --tag fx003 --timeout 45 --dump-vmcore --mkcore
```

产物：`/mnt/huge_data/sparrowos_debug/traces/fx{003,004,005,007,008}.{serial,trace,vmcore,vmcore.regs,core}`；
同批还有 3 个绿轮（`fx001/fx002/fx006`）作对照。

| 样本 | 首爆 | Trace 现场 | 页面走查（CR3=`0x314000`） |
|---|---|---|---|
| `fx003` | `#GP` @ `0xffff80000005766e`（`idt_style_load` 的 `iretq`） | `check_exception new 0xe`→`0xd`；SP=`0xffff80031c621950` | 该地址起 5 个槽 = **iret 帧**：`rip=0xffff80031c621d70`、`cs=0x4e205d654d564e5b`、`rflags=0x6973203a32362053`…… 小端即 ASCII **`"[NVMe] S26: size=0 zeros, sector_size=1\n"`** ⇒ 帧被新属主的 kout 文本覆盖 |
| `fx004` | `#PF` @ `0xffff80000005756a`（`atomic_load_from` 的 `mov 0xf0(%rax)`） | `CR2=0xf0`、`RDI/RAX=0` | `this`（= `sched()` 的局部 `to_run`）从**旧栈槽**重载成 **0** |
| `fx005` | 同上 | `CR2=0xf0`；另一核 `rip=0x0` | 同上 |
| `fx007` | 同上 | `CR2=0x5d2b361`；另一核也 `#PF` | `to_run` 重载成 `0x5d2b271`（野指针） |
| `fx008` | 同上 | `CR2=0x1d71` | `to_run` 重载成 `0x1c81` |

读法（`0xffff80031c…` = kthread 栈页区）：

- **1/5**：`snap`（iret 帧）在发布之后被 prev 栈的新属主覆盖 —— 新属主恰好在这片栈上打
  `[NVMe] …` 的 kout 缓冲，直接盖掉 `cs/rflags`；
- **4/5**：不是帧被盖，而是 `sched()` **自己的局部变量**在发布之后从旧栈重载时被盖 ——
  `to_run` 变成 0/野指针，`atomic_load_from` 第一句 `this->choose`（偏移 `0xf0`）就 #PF。

⇒ **只把 `snap` 搬出旧栈不够**。发布之后 `sched()` 仍在**读**旧栈（局部变量重载）、
`call atomic_load_from` 仍在**写**旧栈（返回地址 + 被调用者把入参溢出到 `-0x8(%rbp)`）。
必须让发布发生的时刻，本核已经不在旧栈上。

对比 `reprov4`（10-28 样本）：那次是 `iretq` 读到被覆盖帧跳野 RIP（`0x0200…`）。
本轮 `fx003` 是同一族的“帧被文本覆盖”变体，`fx004/007/008` 是更早一步的“局部变量被覆盖”变体。

---

## 2. 旧实现的三处写/读点（都在发布之后）

```cpp
// 旧 per_processor_scheduler.cpp::sched() 尾部
g_cpu_running[self_cpu] = to_run;      // ← 发布（prev 立刻可被偷）
insert_ready_task(prev);               // ← 发布
g_cpu_in_sched[self_cpu] = 0;          // ← 门提前清（同核中断可重入旧栈）
to_run->atomic_load_from(&snap);       // ← call 压返回地址到旧栈 + 形参溢出到旧栈
                                       //   + 被调用者重载 this/ctx 也从旧栈读
// snap 本身也在旧栈上，iretq 从旧栈读帧
```

三处都指向同一条不变量：**发布之后本核不得再触碰旧栈**（审查报告 §3.4）。

---

## 3. 修复（方案 B：在新栈上提交）

### 3.1 新增每核静态提交区

```cpp
struct sched_commit_area {
    x64_standard_context_v2 frame;   // 必须是首字段：asm 用 &area 当帧指针
    uint8_t  stack[2048] __attribute__((aligned(16)));  // 发布函数专用栈
    per_processor_scheduler* sched;
    task*    prev;
    task*    to_run;
    uint32_t cpu;
    uint32_t need_publish;
};
```

### 3.2 新顺序（`sched()` 尾部）

1. 在 `to_run->task_lock` 内把 `priv_ctx` 快照进 **`area->frame`（静态区）**（不再是栈上 `snap`）；
2. 交接段：`g_cpu_leaving[cpu] = prev`（声明「本核还在 prev 栈上」）→ `cli`；
3. `sched_commit_and_iret(area, 静态栈顶)`（asm）：`mov rsp, 静态栈` → `call sched_commit_publish`
   → `mov rsp, &area->frame` → 弹 15 个 GPR + `add rsp,8` → `iretq`；
4. `sched_commit_publish()` 在**静态栈**上做原来的发布：`g_cpu_running[cpu]=to_run`、
   `wake_pending` 补投、`g_cpu_leaving[cpu]=nullptr`、`g_cpu_in_sched[cpu]=0`；
5. `iretq` 恢复 RFLAGS（IF 在这里回来）。

`prev == to_run` / `prev == nullptr` 仍走就地落地路径（此时没有“换栈”语义，别核无法认领，
旧栈无并发写者），只是帧改成静态区。

### 3.3 `g_cpu_leaving[]`：把「正在离开」变成可判定状态

| 判定函数 | 旧语义 | 新语义 |
|---|---|---|
| `sched_owner_cpu(t)` | `g_cpu_running[i]==t` | 或 `g_cpu_leaving[i]==t` |
| `sched_running_off_cpu(t, self)` | 同上（跳过 self） | 同上 |

- `try_take`：prev 在 leaving 期间会被延后入队尾（原来只看 running，发布一清就立即放行）；
- `release_kthread`（F5）：等到 leaving 清空才算「离开栈」。清空发生在静态栈上，
  所以那一刻 prev 的栈确实无人使用 ⇒ 与主竞态同根的**栈 UAF 窗口关闭**。

### 3.4 为什么这样能同时关掉三个出口

| 出口 | 关法 |
|---|---|
| 跨核偷取覆盖 iret 帧 / sched 局部 | 发布发生在静态栈上；帧在静态区；发布后不再 call/读旧栈 |
| 同核中断在「清门→iret」之间重入 sched（§3.5） | `cli` 一直保持到 `iretq`，帧里的 RFLAGS 恢复 IF |
| F5 回收者把「登记已清」当「已离开栈」 | 新增 leaving：清登记 ≠ 离开栈，leaving 清空才等于离开 |

NMI/#MC 走 IST（当前 ist=3/2），不写旧栈；但它们若在窗口内触发仍会看到中间态，
本轮未处理（见 §7）。

---

## 4. 改动文件

| 文件 | 改动 |
|---|---|
| `src/scheduler/per_processor_scheduler.cpp` | 提交区 + `sched_commit_publish()` + `sched()` 尾部重写 + leaving 参与判定 + 初始化 |
| `src/scheduler/yield.asm` | 新增 `sched_commit_and_iret`（`extern sched_commit_publish`） |
| `src/include/Scheduler/sched_handoff.h` | 新增 `g_cpu_leaving[]`，更新两条判定函数的语义注释 |

无锁类型/锁序变更（`Docs/LockDiscipline.md` 无需改）：提交段仍只用 `prev->task_lock`、
`sched_lock`，且二者不嵌套，顺序与旧实现一致；差别只是外层 `IF=0` 贯穿到 `iretq`。

---

## 5. 与既有 F1–F5 的关系

- F2（锁内快照）：保留，且快照目的地从栈改为静态帧；
- F3（调度门）：门仍在，清除点从「iret 前」搬到「静态栈上、发布之后」；
- F4（`g_cpu_running` + wake_pending）：语义保留，写入时机后移；
- F5（`release_kthread` 有界等待）：判据从 «owner<0» 修正为 «owner<0 且 leaving 非本任务»。

---

## 6. 验证

| 项 | 结果 |
|---|---|
| 编译 | `make kernel_resources` 全绿（g++） |
| 单轮冒烟 | `fixsmoke1` → `##KSH_READY##`，6s |
| **TCG 默认档 100 轮（`fchk001..100`）** | **0 / 100 命中（0%，Wilson95% [0, 3.7]）**，100/100 精确 `##KSH_READY##`、100/100 `[AP wake] AP5`、零 `#WF#`/`PANIC`、零 `S1 BAD-TO-RUN`/`N1 WILD-THIS`/`R1 BAD-FRAME`；单轮 6–7s（与修复前绿轮同） |
| 修复前同档 100 轮（对照） | 71/100 = 71.0%（`tcr`，见发病率报告）—— **Fisher 精确检验 p ≈ 1.3e-30** |
| **KVM 100 轮（`fkv001..100`）** | **0 / 100**，100/100 精确锚点 + AP5、零 `#WF#`/`PANIC`（修复前基线也是 0/400，此处只证不回归） |
| 注入放大（审查报告 §8.1，`SCHED_HANDOFF_TEST_WIDEN`） | 未做 |

样本与台账：`/mnt/huge_data/sparrowos_debug/traces/fchkNNN.serial`、`fkvNNN.serial`；
逐轮记录 `$SPARROW_DEBUG_STORE/incidence/tcg_fchk.tsv`、`kvm_fkv.tsv`。

---

## 7. 未决 / 风险

1. **提交栈只有 2 KiB**：`sched_commit_publish()` 只做登记与入队；若其中触发 panic，
   panic 路径是否换到独立 panic 栈需要确认（`panic_v2` 有 big stack，但没在本路径实测）。
2. **NMI/#MC 不认 `cli`**：窗口内到达的 NMI 若调用 `resched()` 仍可能在旧栈上重入。
   这一条是旧实现遗留，本方案未关闭（当前 NMI ist=3、#MC ist=2，不压旧栈栈顶，但会读 GS 状态）。
3. **`g_cpu_leaving` 的可见性**：与 `g_cpu_running` 同款「自持原子标量」口径（对齐指针，
   无显式 barrier）。若后续发现需要序，按 `g_cpu_running` 的同一套补。
4. **leaving 让 `try_take` 多一次延后**：相当于把 prev 的「可偷时刻」推迟了几十纳秒；
   对 bringup 窗口是可接受的代价，但需要观察有没有新的“空转”或饥饿现象（100 轮未出现）。
5. 本修复只处理交接；DFS 递归上界（审查报告 §3.7）是独立问题，未动。

---

## 8. [方案 C] 把 ready_queue 节点分配移出静态提交栈（2026-11-26）

**现场（32 GB vmcore + Intel PT 实证）**：`iretq` @ `sched_commit_and_iret` 触发
`#GP(cs=1)`，panic 槽 `will=kernel_context cause #GP`，`rsp=area+0x80`。
PT 环：`sched_commit_and_iret` → `sched_commit_publish` → `insert_ready_task` →
`push_back` → `allocate_node` → `operator new` → `kalloc` → `alloc_heap` →
`FreePagesAllocator::alloc` → `BCB_fnd_DeepFirst::dfs_find_free`，帧里残留
`BCB_fnd_DeepFirst::default_success` 地址 → FUP 回到 `iretq`。该链在 2 KiB 提交栈上
实测 ≥ 2112 B，最先踩的就是紧随栈底的 iret 帧（`frame+0x80`）。只有「堆里没有现成
块、必须走 FPA + DFS」时才超，故间歇。

**修法**：`sched()` 在 **prev 的 32 KiB 内核栈上、所有自旋锁之外、`cli` 之前**用
`list_doubly::prepare_node()` 预分配节点；`sched_commit_publish()` 在提交栈上只调用
`link_prepared_back()` 链接（零分配）。`need_publish` 时无条件准备（`wake_pending`
只能在 `prev->task_lock` 内判定），publish 没用到就把节点留作本核下一次的
`ready_spare`（提交栈上不 free，释放路径同样可能变深）。

**提交区/栈的存放（设计方口径）**：BSS 只保留 `static sched_commit_area* g_sched_commit`
指针；本体在首次调度前（`sched_handoff_init`）按 `logical_processor_count` 用
`__wrapped_pgs_valloc` 堆分配。每核的提交栈不再内联在结构里，而是
`stack_alloc(&kurd, 1)` 单独给 1 个 4 KiB 可用页——`stack_alloc` 在可用页低端
自带一个未映射 guard page，`stack_top = base + 4 KiB`，栈向下踩穿即 `#PF
(not-present)`，不会再静默改写 `frame`。

**新增 API（`Ktemplats::list_doubly`）**：`node_handle`（= `node` 的公开别名）、
`prepare_node(val)`、`prepared_set_value(n,val)`、`link_prepared_back(n)`、
`discard_prepared(n)`；既有 `push_*` / `pop_*` / `clear` 语义不变。
`frame` 仍为偏移 0，asm 的 `rdi=&area` / `rsi=stack_top` 约定不变。

**未做**：只砍了这一条最深分配链；`set_ready`/`g_cpu_running`/门闩逻辑与锁序未变。
**残余**：每核最多一个 spare 节点在 `ready_spare` 中跨调度存续（有界，随 scheduler
对象常驻，不随 ready_queue 析构释放）；跨核 `insert_ready_task` 仍走原分配路径。

