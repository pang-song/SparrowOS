# NVMe 命令构造层（三端共用）设计草案

> 草案 — 2026-11-05
> 状态：第一刀（构造层抽出）已落地并过编译 + TCG；切分层 / 代理层尚未开始。
> 契约依据：`~/Documents/05-硬件与OS规范/NVMe/`
>   · NVM Express Base Specification Rev 2.2（2025.03.11 Ratified）
>   · NVM Express NVM Command Set Specification Rev 1.1（2024.08.05 Ratified）

---

## 1. 定位

NVMe 驱动拆三层，本次只落最底层：

```
L2  代理 / 视图层    线性变换 + 能力遮蔽 + 块大小适配        （未开始）
L1  命令编译层       io_request → 1..N 条设备命令 + PRP 计划  （未开始）
L0  命令构造层       「命令语义」→ submit_command_common 位布局（本次）
    传输层           SQ/CQ/doorbell/中断/flying slots         （既有的两套驱动）
```

L0 是**纯函数**：输入操作码 + 字段，输出 64 字节命令；不校验、不分配、不碰
寄存器、不决定 CID、不决定队列、不决定 PRP 形态。CID 由提交端填，构造层永远留 0。

## 2. 三端共用的含义

「三端」= kernel.elf / init.elf / panic.elf。实际拓扑是：

| 端 | 驱动本体 | 命令构造层 |
|---|---|---|
| kernel.elf | `src/arch/x86_64/core_hardwares/NVMe/`（中断+调度+锁） | 共用 |
| init.elf | `src/init/core_hardwares/nvme_*.cpp`（轮询，平台钩子注入） | 共用 |
| panic.elf | 与 init 共用 `nvme_boot_module` 的同一批 .o | 共用 |

共用方式是**源文件级**：同一批 `cmd_*.cpp` 被两个 OBJECT 库各编译一次
（`NVMe_module` 与 `nvme_boot_module`），不共享目标文件，也不改两端各自的
工具链纪律。驱动本体（队列、寄存器、中断）仍然互不相干，不借这次重构合并。

## 3. 文件与词汇表

```
src/include/arch/x86_64/core_hardwares/NVMe/cmd_build.h   声明 + 全部位域 union
src/arch/x86_64/core_hardwares/NVMe/cmd_admin_identify.cpp
                                    cmd_admin_features.cpp
                                    cmd_admin_queue.cpp
                                    cmd_io_rw.cpp
                                    cmd_io_maint.cpp
```

内核驱动侧的调用形态（第二刀后）：

```
second_stage_init / offline
    → cmd_submit_and_process(0, NVMe::cmd::identify(...))     ← 一跳直连
        → asynchronized_cmd_submit → SQ/CQ/doorbell/中断
```

纯转发的成员包装（`Identify_cmd.cpp` 的 `do_identify` + 5 个 `identify_*`、
`get_features_cmd` / `set_features_cmd`）已删除；`get_set_features.cpp` 里
装配 feature CDW11 的便捷包装保留（它有语义，不是转发）。`create/delete_io_*`、
`hmb_alloc/hmb_free` 持有资源语义，也不动。

词汇表（`io_cdw12_t` / `wz_cdw12_t` / `dsm_range_t` / `create_*_cdw11_t` …）
只允许存在于 `cmd_build.h`。原先 `io_queue_cmd.h` 的两张 CDW11 位域与
`io_rwc.cpp` / `io_fdw.cpp` 内各自抄的 CDW12/DSM 位域已全部删除——两份实现
抄写漂移是这类代码最容易腐烂的地方。

## 4. 规范依据（逐条核对过）

| 命令 | 出处 | 关键字段 |
|---|---|---|
| Identify | Base 2.2 Fig 307/308/309 | CDW10[7:0]=CNS，[31:16]=CNTID；CDW11[31:24]=CSI |
| Get Features | Base 2.2 Fig 192/193 | CDW10[7:0]=FID，[10:8]=SEL |
| Set Features | Base 2.2 Fig 383/384 | CDW10[7:0]=FID，[31]=SV |
| HMB（Set Features 扩展） | Base 2.2 Fig 448-452 | CDW11 EHM / 12 HSIZE / 13 HMDLLA / 14 HMDLUA / 15 HMDLEC |
| Create I/O CQ | Base 2.2 Fig 475/476 | CDW10 QID+QSIZE(0's based)；CDW11 PC[0] IEN[1] IV[31:16] |
| Create I/O SQ | Base 2.2 Fig 478/479/480 | CDW10 QID+QSIZE；CDW11 PC[0] QPRIO[2:1] CQID[31:16] |
| Delete I/O SQ / CQ | Base 2.2 Fig 485 / 483 | CDW10 QID |
| AER | Base 2.2 §5.1.2 | 所有命令特定字段 reserved |
| Read / Write | NVM CS 1.1 Fig 52/53、69/70 | CDW10/11=SLBA；CDW12 NLB[15:0] NLB=0's based，FUA[30] LR[31] |
| Compare | NVM CS 1.1 Fig 25/26 | CDW12[23:20] reserved、PRINFO.PRACT 必须 0 |
| Write Zeroes | NVM CS 1.1 Fig 81/82 | DEAC[25] NSZ[23] DTYPE[22:20] CETYPE[19:16] |
| Dataset Management | NVM CS 1.1 Fig 43/44/45/46 | NR=0's based；CDW11 AD[2] IDW[1] IDR[0] |
| Flush | NVM CS 1.1 | 仅 NSID |

## 5. 行为等价声明

本次是**纯重构**：`git diff` 里每一处调用点的位布局与重构前逐字节一致。
唯一的“语义变化”是两份重复定义被删除，没有命令字段被改写。

验证：

- `make kernel_resources`（g++）：kernel.elf / init.elf / panic.elf 全过；
- `dev_tools/tcg-trace/tcg-trace.sh --tag nvme_cmdbuild` → `RESULT=KSHELL`，6s；
- 该次启动挂了 3 个 NVMe 控制器，init.elf 用共享构造层完成了
  Identify → 建队列 → GPT 读 → RavenFS 挂载（serial 日志 `nvme2n1` 命中卷）。

## 5b. 第二刀：init/shutdown 调用点收敛（同一次交互的后续）

改动：
- 删除 `Identify_cmd.cpp`（整个文件只有纯转发包装），`NVMe_surface.h` 撤掉
  5 个 `identify_*` 与 `get/set_features_cmd` 声明；
- `second_stage_init` / `offline` 的调用点改为直接
  `cmd_submit_and_process(0, NVMe::cmd::...)`；
- `get_set_features.cpp` 的 10 个 feature 便捷包装同样直连构造层。

验证（2026-11-05）：
- `make kernel_resources`：三个 ELF 全过；
- `dev_tools/tcg-trace/tcg-trace.sh --tag nvme_init_converge` → `RESULT=KSHELL`；
- **gdb 取证**（kernel 的 NVMe 日志不进串口，只能走 gdb）：
  在 `NVMe::cmd::identify` 入口断，三个控制器提交的入参是
  `nsid=0 cns=0x1 cntid=0 prp1=<各控制器 admin buffer PA>`——与重构前
  逐字段一致（64B 返回结构走 sret 占 rdi，参数整体右移一位，打印时已修正）。

### 阻塞项：admin identify 超时是**既有问题**，不是重构引入

同判据在 **基线 `HEAD~1`（b9d09b8，重构前）** 上复现一模一样：

| | 重构前基线 | 当前树 |
|---|---|---|
| identify 提交 | 3 次，参数正确 | 3 次，参数正确 |
| `command_result_t.result_type` | **1 = timeout** | **1 = timeout** |
| `device_init` 返回 | FAIL(8)/ERROR(4) | FAIL(8)/ERROR(4) |

即 `cmd_submit_and_process` 等不到 admin CQE（`status=0xe31` 是 timeout 下的
未定义字段，不参与判定）。环境：TCG + 发行版 QEMU + 3 个 NVMe 控制器
（`dev_tools/kshell-ci/run-ci.sh`）。同一台 VM 里 init.elf 的轮询驱动认盘、挂 RavenFS
都正常 → 问题落在 kernel 侧的完成通知链（MSI-X 投递 / admin CQ 中断消费），
**与命令构造层无关**。这条单独排查，不混进本刀。

因此本刀的运行时证据只覆盖到「构造层入参正确」；`io_queue_init` 往后
（`set_features` / `create_io_cq/sq`）在该环境里跑不到——它们与基线同因被上游的
identify 超时挡住。

### shutdown 路径（offline / hmb_free / delete_io_*）

运行时**未触发**：`broadcast_shutdown()` 在树里没有调用方，kshell 也没有
offline 命令，`offline()` 在 `state != CTRL_READY` 时直接早退。本刀对 shutdown
侧只做了编译级验证 + 与 init 侧同形（`cmd_submit_and_process(0, NVMe::cmd::...)`）。
要在运行时验它，得先给 shutdown 一条可达路径——单独一件事。

基线 worktree 留在 `/tmp/opencode/nvme_baseline`（`git worktree`，含被
`.gitignore` 排除的 `cmake/*.cmake`、`outsbmodules/gnu-efi`、
`src/console/assets/*.bin` 补件），要清理就 `git worktree remove --force`。

## 6. 未决项（按严重度）

0. **kernel 侧 admin identify 超时**（既有，见 §5b）：完成通知链断在
   MSI-X 投递 / admin CQ 中断消费，卡住整个 kernel NVMe init。
1. **init/panic 侧 DSM 的 LLB 少一块**（历史实现传 `blocks - 1`）。
   规范明确 LLB 是 **1-based**（NVM CS 1.1 §3.3.3），kernel 侧传 `blocks`
   是对的。本次按“重构不改行为”保持两端原样，修正必须单独一笔。
2. **切分层（L1）尚未实现**：kernel 侧 READ/WRITE 仍直接拒绝超
   `one_time_*_limit` 的请求（`io_rwc.cpp`），NLB 16-bit 上限也仍由每个调用点
   自己检查。下一步按设计把“超大传输 → 多条连续命令”收进编译层。
3. **AER 仍绕过正常提交路径**（直接写 `sq_ring`），构造层只是让它不再手拼字段。
4. **kernel 侧 BlockDevice 仍是低级 C 结构**，代理 / 工厂 / 同步-异步-批量
   提交原语都还在设计阶段。
5. 宿主侧还没有针对 L0 的单元测试（`tests/host/` 允许宿主编译）；纯函数已经
   具备这个条件，可在下一刀补位域快照测试。
