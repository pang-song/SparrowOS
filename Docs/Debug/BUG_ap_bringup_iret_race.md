# BUG：AP bringup / 调度器 iret 帧竞态（野 RIP 冻结，TCG 高暴露）

> 状态：**已定位表象、根因未修**（2026-10-28 记录）
> 发现场景：trimmed RavenFS M1 验证（分支 `init/trimmed-ravenfs`）系统测试
> 影响：TCG 启动偶发（约 1/6 基线，init 执行变长后可达 ~50%）在 `#WF#` 冻结，
> 未到 `##KSH_READY##`；**与 FS 无关**（纯空转可复现）
> 关联既有记录：`Docs/Sched/调度器待测清单.md` S-71（🟡）、
> `Docs/Debug/WRAITH/WRAITH.md` F2 / MS-6、`Docs/Sched/调度器压测落地设计.md` G-F/TEAR
> **后续审查**（2026-10-28）：根因已收敛为调度器交接段 publish-before-iret，
> 含 vmcore 地址级取证、修复候选与验收方案 →
> `Docs/Debug/sched_handoff_stack_race_static_review.md`。本文保留为表象/测量记录。

---

## 1. 症状

- 串口最后一条业务日志固定为 `[AP wake] AP5: ... latency=0 ns`，紧接着出现
  `#WF#`（`Sysdef_exception_entries.asm` 的取证冻结钩子：在 #PF/#GP 入口打印
  `#WF#` → `outb(0x80,0xDB)` 魔法断点 → `cli;hlt`）。
- `Tools/tcg-trace/tcg-trace.sh` 结果：`RESULT=FAULT REASON=MAGICBP`，未到
  `##KSH_READY##`。
- 异常向量两类都出现过：`check_exception old: 0xffffffff new 0xd`（#GP）与
  `new 0xe`（#PF）。

## 2. 现场（两例代表性证据）

### 2.1 W5 全量系统测试的一例（#GP，内核函数内）

`/mnt/huge_data/sparrowos_debug/traces/w5r6.trace`：

```
check_exception old: 0xffffffff new 0xd        <- #GP
  v=0d e=0000 i=0 cpl=0 IP=0008:ffff8000000537de SP=0010:ffff80031c6215f0
  RAX=3500000000000000 RDI=3500000000000000 RCX=0000000000000004
  R12=ffff800002c41000 CR3=0000000000313000
```

- `PC=0xffff8000000537de` → `addr2line`：`task::atomic_load_from(x64_standard_context_v2*)`
  （`src/scheduler/task.cpp:132`）。
- 参数寄存器 `RDI=0x3500000000000000`：**ctx 指针是垃圾值**（非空、非规范地址）。
- 即"调度器从一个已损坏/撕裂的 task 上下文里取 iret 帧"。

### 2.2 纯空转对照的一例（#GP，野跳转，无任何 FS 代码）

`/mnt/huge_data/sparrowos_debug/traces/sp42_6.trace`：

```
check_exception old: 0xffffffff new 0xd
  v=0d e=0000 i=0 cpl=0 IP=0008:0200000000000000 SP=0010:ffff80031c6267a0
  RAX=0000000007010000
```

- `RIP=0x0200000000000000` 是**野跳转地址**（`addr2line` 无符号），
  正是"撕裂 iret 帧 → 野 RIP/RSP"的典型产物（见 S-71 / WRAITH F2 的描述）。
- 该轮 init 端只执行了挂载+空转，**没有执行任何 FS 写路径**（见 §4.2）。

## 3. 触发条件（关键结论）

**触发因子是 init 侧的执行时长（虚拟时间），不是任何具体业务代码。**

| 条件 | 测量 | 结果 |
|---|---|---|
| master 基线（a386ced，W1 挂载探针 sink） | 6 轮 | **1/6 FAULT** |
| 分支 W5 全量（54ec270：dentry/entity/inline-direct 写 + 回读） | 11 轮 | **6/11 FAULT**（≈55%） |
| 分支 W5 但**跳过 W5 段**（只 W1/W3/W4 挂载与小 I/O） | 6 轮 | **0/6 FAULT** |
| 分支 W5 **只写不回读**（保留 2MiB 写） | 6 轮 | 2/6 FAULT |
| **纯空转** 200M 次（≈764ms 虚拟时间，无 FS 代码） | 1 轮 | FAULT |
| **纯空转** 42M 次（≈160ms，与 W5 阶段时长对齐） | 6 轮 | **2/6 FAULT** |

时长标定方法：init 串口日志自带 μs 时间戳；`DIAG spin begin/end` 两条日志的差值
即虚拟时长（200M 次 ≈ 764ms ⇒ 42M 次 ≈ 160ms）。

⇒ 纯空转即可复现 ⇒ **不是 trimmed RavenFS 引入的 bug**；RavenFS 只是把 init
拉长到更容易踩中的时长。基线 1/6 说明该竞态在正常启动里也偶发。

## 4. 复现步骤

### 4.1 环境

- 仓库 worktree：`/home/PS/PS_git/OS_pj_uefi/kernel-rfs-port`（分支 `init/trimmed-ravenfs`）
- 镜像：`/home/PS/PS_git/OS_pj_uefi/VMresources/ravenfs-data-rfsport.img`
  （UUID 固定 `73677232-1dff-4e88-b205-c95a75ac6177`；每轮前重建保证 fresh）
- 工具：`Tools/tcg-trace/tcg-trace.sh`（TCG，`--timeout 300`）

```sh
# 每轮重建测试卷（fresh：W3 探针要求 /init.log 不存在）
RAVENFS_NS_UUID=73677232-1dff-4e88-b205-c95a75ac6177 \
RAVENFS_NS_IMG=/home/PS/PS_git/OS_pj_uefi/VMresources/ravenfs-data-rfsport.img \
  /home/PS/PS_git/OS_pj_uefi/mk-ravenfs-ns.sh --force

# 跑一轮（结果看 RESULT=；串口看 #WF# 前最后一条日志）
RAVENFS_NS=/home/PS/PS_git/OS_pj_uefi/VMresources/ravenfs-data-rfsport.img \
  Tools/tcg-trace/tcg-trace.sh --timeout 300 --tag repro

# 需要完整现场时加：--dump-vmcore --mkcore（生成 .core / .map-report.txt）
```

- 期望：多数轮次 `RESULT=KSHELL`；偶发 `RESULT=FAULT REASON=MAGICBP`，
  串口 `#WF#` 紧跟 `[AP wake] AP5`。
- 冻结率随 init 时长升高；静默期（跳过业务段）可降到 0/6。

### 4.2 最小复现（纯空转，不含 FS）

在 `src/init/util/leave_with_log_sink.cpp` 里：
1. 把 W5 段短路（例如 `bool w5_ok = false;`）；
2. 在 `return -1;` 之前插入：

```cpp
rfs::platform_log("ravenfs sink: DIAG spin begin");
volatile uint64_t spin = 0;
const uint64_t kN = 42000000ull;              /* ≈160ms 虚拟时间（见 §3 标定） */
for (uint64_t i = 0; i < kN; ++i) spin = spin + i;
if (spin == 0xFFFFFFFFFFFFFFFFull)
    rfs::platform_log("ravenfs sink: DIAG spin %lu", (unsigned long)spin);
rfs::platform_log("ravenfs sink: DIAG spin end");
```

3. `make init.elf -j"$(nproc)" && make initramfs`
4. 按 §4.1 连跑 6 轮。

> 该对照在隔离 worktree（`git worktree add ../kernel-diag --detach 54ec270`）里
> 做过，避免污染主工作树；实验后已删除。

## 5. 已排除项

| 假设 | 排除依据 |
|---|---|
| trimmed RavenFS 内存破坏（堆/栈/DMA 越界） | 纯空转（零 FS 代码）可复现同族异常；宿主 ASan/UBSan 全程零报告；FS 写+回读每轮成功 |
| init 侧 DMA 重复释放/页账本污染 | 释放路径均有 `valid()` 保护并清零；同族异常在无 FS 空转轮出现 |
| 确定性故障（固定代码路径） | 同二进制、同镜像、同参数下结果在 KSHELL/FAULT 间跳变；冻结率随时长单调 |
| 与磁盘/镜像内容相关 | 每轮 fresh mkfs；基线与空转轮都复现 |

## 6. 根因假设（待验证）

> **2026-10-28 更新**：本节假设已由 `sched_handoff_stack_race_static_review.md`
> 的 vmcore 取证收敛为**已确认**的调度器交接窗口竞态（publish-before-iret）；
> 下面是当时的排查顺序，保留作历史记录。

按仓库既有记录，最贴合的是**调度器 iret 帧撕裂**：

- `Docs/Debug/WRAITH/WRAITH.md` F2 / MS-6：`sched()` 在 `to_run->task_lock` 内
  快照 `priv_ctx`，锁外经 `atomic_load_from(&snap)` 落地，用于消除与
  `kthread_common_save` 整结构体赋值的撕裂。
- `Docs/Sched/调度器待测清单.md` S-71：`atomic_load_from` iret 帧完整性，状态
  仍是 🟡（无野 RIP/RSP 的验证缺口）。
- 本次两例现场正好覆盖这两种表现：ctx 指针垃圾（`0x3500…`）与野 RIP
 （`0x0200000000000000`）。

**进一步怀疑点**（建议排查顺序）：

1. AP 启动与 `kthread_common_save`/`sched()` 的时序窗口：AP 首次被调度时
   `priv_ctx` 是否已完成整帧初始化（撕裂 vs 未初始化）。
2. `atomic_load_from` 的目录：它读的是 `x64_standard_context_v2*`；若该指针来自
   尚未初始化/正被改写的 task 槽位，会表现为随机 ctx。
3. AP bringup 与定时器/IPI 的交互：冻结总是紧跟在 `[AP wake] AP5` 之后，说明
   时间窗口在 AP 全部唤醒后的首次调度；虚拟时间（HPET/TSC）偏移可能改变竞态窗口。
4. TCG 与 KVM 的差异：~~目前只在 TCG 复现；建议用 `Tools/kvm-run/kvm-run.sh` 做
   对照（若 KVM 不复现，则为 TCG 时序敏感）~~ → **已实测，见 §7**：KVM 0/400 不复现，
   TCG 71/100 复现，且 71% 里大半由 `-d in_asm` 落盘放大（去档 2/100）。

## 7. KVM 对照与发病率（2026-11-05 实测，详见测量报告）

完整口径、判据体检与统计检验见 **`Docs/Debug/BUG_ap_bringup_iret_race_incidence.md`**；
这里只留结论表，避免同一批数字在两处各写一遍。

| 臂 | 命中 / 轮 | 发病率 | Wilson95% |
|---|---|---|---|
| TCG 默认档（`-d in_asm,…`） | 71 / 100 | 71.0% | [61.5, 79.0] |
| TCG 去 `in_asm`（`D_CATS=int`） | 2 / 100 | 2.0% | [0.6, 7.0] |
| KVM 基线（`kvr`+`kvb`） | 0 / 400 | 0% | [0, 0.95] |
| KVM 绑 2 核扰动（`taskset -c 0,1`） | 0 / 100 | 0% | [0, 3.7] |

- 同一工作树 / 同一镜像 / 同一 `boot.cfg` / SMP=6；KVM 400 轮全部精确命中
  `##KSH_READY##` 并走完 `[AP wake] AP5`（不是"早退假绿"）。
- **判据红线**：到 kshell 只认串口硬编码 `##KSH_READY##`，`kshell>` 提示符不入串口；
  `kvm-run.sh` 的 `RESULT=` 不可信（它按 `kshell>` 判、默认 `--stop-on` 也没锚点）。
- 由此：**真机（与 KVM 同档位）几乎见不到本 bug 是符合数据的**，不是"运气好"；
  但也**不能**因此认为它只存在于 TCG —— 去掉 trace 放大后仍有 2% 的基线命中。
- **2026-11-05 修复已落地**：交接发布搬到静态提交栈（方案 B），修后 TCG 默认档
  100/100 全绿（修前 71/100）、KVM 100/100 全绿。设计/证据/未决项见
  `Docs/Debug/sched_handoff_commit_fix_draft.md`。

## 8. 建议下一步

1. 用 `--dump-vmcore --mkcore` 抓故障样本，检查故障 vCPU 的 iret 帧与 task 槽位
   内存（确认撕裂点）。
2. 在 AP bringup / 首次调度路径加最小取证（不改变时序的静态标记），确认
   `priv_ctx` 的初始化完成点。
3. 按 S-71 的验收面（iret RIP≠0、无野 RSP、GS↔state 一致）补一条压测用例，
   把本次场景固定成回归测试。
4. 在修复前，涉及长 init 的启动验证（如 trimmed RavenFS M1/M2）按"多轮取
   KSHELL 且业务标记全绿"口径验收，不把该竞态混入 FS 的 WBS。

---

## 附：原始测量记录索引

| 样本 | 位置 |
|---|---|
| W5 全量 FAULT 串口 | `/mnt/huge_data/sparrowos_debug/traces/w5*.serial`、`w5r*.serial` |
| W5 全量 FAULT trace（#GP@task::atomic_load_from） | `traces/w5r6.trace` |
| 纯空转 42M FAULT（野 RIP） | `traces/sp42_6.trace` |
| 纯空转 42M KSHELL 对照 | `traces/sp42_2..5.serial` |
| 跳过 W5 段全绿对照 | `traces/diag*.serial` |
| master 基线 | `/home/PS/PS_git/OS_pj_uefi/kernel` 下 `--tag mbase*` |
