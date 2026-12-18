# 线程 CPU 掩码 · uexec 主线程掩码 · TSC_AUX/RDPID 取核设计草案

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 草案 — 2026-12-15（v2：设计方已确认 1-3，getcpu 改走架构绑定；实现收口与实测见 §7）
> **这是 draft，不是契约；只是本次工具改动的设计，不是施工授权。**
> 未过编译 / 未过测试 / 未冷却；设计方一句话即可覆盖。
> 本轮只写文档；设计方审核通过后再派子代理实现并验证。
>
> 定位：为「单进程多线程 file-backed mmap + 跨核 TLB shootdown / 精准点名 IPI」
> 测试（见 `Docs/SparrowOS_user_call/mmap_mt_smp_tlb_shootdown_test_draft.md`）
> 准备工具：
> 1. `thread_spawn` 暴露 **创建期 CPU 亲和掩码**（直接改 ABI 结构 + 更新受影响点）；
> 2. kshell `uexec` 支持 **`--mt_cpu_mask 0x<hex>`** 指定主线程掩码；
> 3. **不新增 getcpu 系统调用**；内核把逻辑 CPU 号写入 `IA32_TSC_AUX`，
>    用户态用 `RDPID`（无则 `RDTSCP`）直接读当前核。
>
> 关联文档：
> - `Docs/SparrowOS_user_call/spawn_thread_process_draft.md`（0.1 线程创建）
> - `Docs/SparrowOS_user_call/direct_syscall_abi_draft.md`（class 语义）
> - `Docs/SparrowOS_user_call/uabi_versioning_draft.md`（版本纪律）
> - `Docs/SparrowOS_user_call/console_ring_0_1_draft.md`（uexec 命令/输出约定）
> - `Docs/SparrowOS_user_call/mmap_mt_smp_tlb_shootdown_test_draft.md`（下游测试）

---

## 0. 本轮决策摘要

| # | 决策 | 口径 |
|---|---|---|
| D1 | `thread_spawn` 加 u64 CPU 掩码 | `sparrow_thread_ctx` 末尾直接追加 `uint64_t cpu_mask`（`sizeof` 168→176），**不加兼容 flag**；受影响的静态断言/调用点/文档全部改掉 |
| D2 | 掩码语义 | 完全复用 `task::affinity` / `creat_kthread` / `creat_user_process`：`0` = 不限制、**不继承 leader 掩码**；高位出 `[0, logical_processor_count)` → `-EINVAL`；`launch_pid` 必须落在掩码内（非 0 掩码：当前核在掩码内用当前核，否则最低置位核） |
| D3 | `uexec --mt_cpu_mask` | `uexec <path> <timeout_us> --mt_cpu_mask 0x<hex>` 或 `uexec --mt_cpu_mask 0x<hex> <path> <timeout_us>`（位置前后都接受）；**必须 `0x`/`0X` 前缀，不允许裸串**；`0` = 不限制；校验/落点同 D2 |
| D4 | 取当前核：架构绑定，无 getcpu syscall | 内核在 BSP/AP 启动路径把逻辑 CPU 号写入 `IA32_TSC_AUX`（MSR `0xC0000103`）；用户态 shim 用 `RDPID` 读（CPUID 不支持时回退 `RDTSCP`）。**取消原 class 0 getcpu(309) 方案**；不新增 syscall/nr、不需要 user_mem strict 写 |
| D5 | 不在本笔做 | 运行期 `sched_setaffinity`、CPU 热插拔、NUMA 节点、TLB shootdown 本体、跨核 IPI |

---

## 1. 当前事实（代码真值）

### 1.1 `thread_spawn` 与 `task::affinity`

- `sparrow_thread_ctx`（`src/include/abi/usercall_abi.h:111`）是 21 个 `uint64_t`
  == 168 B，末尾 `uint32_t flags; uint32_t reserved;`；**无 CPU 掩码**。
- `do_thread_spawn`（`src/user/syscall.cpp`）只读 168 B，接受
  `SPARROW_SPAWN_DETACHED (0x1)` / `SPARROW_SPAWN_IMMEDIATE (0x2)`；
  `task tmp` 不设 `affinity`（默认 0）；固定
  `user_task_launch(t, 0, kick_immediate)`（CPU0）。
- 调度器已有创建期亲和：
  - `task::affinity`（`src/include/Scheduler/task.h:113`）：u64 位图，位 i 允许
    CPU i，0 = 无约束；创建期写入、发布后只读；
  - `scheduler_valid_cpu_mask()` / `task_allows_cpu()` / `task_pick_cpu()`
    （`src/scheduler/per_processor_scheduler.cpp:357-379`）；
  - `creat_kthread`（`kthread_interfaces.cpp:906-931`）与 `creat_user_process`
    （`process_create.cpp:235-278`）先拒绝高位掩码再写 `task::affinity`；
  - `task_launch` / `user_task_launch` 再校验 `launch_pid ∈ affinity`
    （`LAUNCH_CPU_NOT_IN_AFFINITY`）。

### 1.2 `uexec`

- kshell `uexec <path> <timeout_us>`（`src/scheduler/sched_kshell_commands.cpp:351`）
  只认 `tokens[1]=path`、`tokens[2]=timeout_us`。
- `user_uexec_run`（`src/user/uexec.cpp:358`）硬编码
  `pkg.affinity = 0`、`pkg.launch_pid = fast_get_processor_id()`。
- `creat_user_process` 已支持 `pkg.affinity`（高位校验 + 写 leader task；
  launch 时 user_task_launch 校验 `launch_pid ∈ affinity`）。

### 1.3 逻辑 CPU 号与 MSR/TSC_AUX

- `fast_get_processor_id()`（`src/arch/x86_64/Processor/fast_get_ids.asm`）读 per-CPU
  GS 槽 `slots[1][31:0]`；BSP=0，AP 由 `APs_bringup.cpp` 第二遍扫描分配
  pid=1.. 并写进 `gs_complex_t::slots[PROCESSOR_ID_GS_INDEX]`。
- `IA32_TSC_AUX = 0xC0000103` 已在
  `src/include/arch/x86_64/abi/msr_offsets_definitions.h:203` 定义；全仓目前
  **无任何读写点**，也没有 `RDPID/RDTSCP` 用户 helper。
- 每核启动路径：
  - `ap_init_one_by_one()`（`src/arch/x86_64/Processor/APs_bringup.cpp`）是 BSP
    的 AP 编排函数；第二遍扫描处（约 line 112）给 BSP 设 pid=0；
  - `ap_bootstrap_init()`（同文件）才是 **AP 每核入口**：`x2apic_core_init` →
    查 `g_gs_by_apicid` → 写 `IA32_GS_BASE/KERNEL_GS_BASE` → 加载 GDT/TSS →
    checkpoints → FPU。写 TSC_AUX 应放在 GS_BASE 装好之后、checkpoint 之前。
- `processor_baseline.inc` 的 CR4 基线是读-改-写，**未显式清 CR4.TSD**；若用
  RDTSCP 需保证 CPL3 允许执行（`CR4.TSD=0`）。

---

## 2. `thread_spawn` CPU 掩码设计（D1/D2）

### 2.1 ABI 结构直接扩展

设计方已拍板直接改结构体大小，不做 flag 门控：

```c
struct sparrow_thread_ctx {
    /* ...既有 20 个 u64 不变... */
    uint32_t flags;
    uint32_t reserved;
    uint64_t cpu_mask;   /* 新增：偏移 168；sizeof == 22 * sizeof(uint64_t) */
};
static_assert(sizeof(sparrow_thread_ctx) == 22 * sizeof(uint64_t),
              "sparrow_thread_ctx layout is ABI");
```

- 字段追加在末尾，既有字段偏移不变；`reserved` 仍必须为 0。
- `cpu_mask` 含义：位 i = 允许 CPU i；`0` = 无约束（**不继承 leader 掩码**，设计方确认）。
- flag 仍只有 `SPARROW_SPAWN_DETACHED (0x1)` / `SPARROW_SPAWN_IMMEDIATE (0x2)`；
  不新增 `HAS_CPU_MASK`。
- 受牵连点（实现时全部改掉）：
  - `abi_layout_test` / host 文档里 `sizeof/offsetof(sparrow_thread_ctx)` 断言；
  - 所有直接填 `sparrow_thread_ctx` 的 userland app（`{}` 初始化自动扩到 176B，
    检查是否有手写 `sizeof`/字节布局假设）；
  - `spawn_thread_process_draft.md` §3.2/§3.7 结构定义与说明；
  - 内核 `do_thread_spawn` 的 `read_span` 长度改为 `sizeof(sparrow_thread_ctx)`
    （多读 8B；不再读旧 168B 前缀）。

### 2.2 校验与写入

在 `do_thread_spawn` 中、任何 `u_ctx_t` / 内核栈 / `task_pool::commit` 之前：

1. 读完整 `sparrow_thread_ctx`（176 B）；校验 flags 白名单与 `reserved == 0`；
2. 掩码校验：

```cpp
if (sc.cpu_mask & ~scheduler_valid_cpu_mask()) return -EINVAL_V;
```

与 `creat_kthread` / `creat_user_process` 的 `AFFINITY_MASK_INVALID` 口径一致：
只有 `[0, logical_processor_count)` 位有意义；`0` 永远合法。

3. 在离线构造 `task tmp` 时写入 `tmp.affinity = sc.cpu_mask`（在 `commit` 前；
   调度器发布后只读）。

### 2.3 初始落点选择（满足 `launch_pid ∈ affinity`）

`user_task_launch` 会拒绝 `affinity != 0` 且 `pid` 不在掩码内，因此：

- `cpu_mask == 0`：**保持现状** `launch_pid = 0`（CPU0），既有行为回归不变；
- `cpu_mask != 0`：取 `task_pick_cpu(&tmp, fast_get_processor_id(), 0)` 的语义：
  - 调用者当前核在掩码内 → 当前核；
  - 否则 → 掩码最低置位核（`__builtin_ctzll(mask)`）。

`SPAWN_IMMEDIATE` 只影响入队后是否定向踢目标核（`user_task_launch` 既有逻辑），
与落点正交。之后调度器 ready_queue 领走/偷取全部遵守 affinity 硬约束。

### 2.4 用户态 shim

- `userland/0.1/runtime/thread_spawn.cpp`：签名不变；结构体随新头文件变大；
  app 只需 `sparrow_thread_ctx ctx{}; ctx.rip=...; ctx.cpu_mask = 1ull << cpu;`。
- `userland/0.1/include/user_thread.h` 注释补 `cpu_mask` 语义。
- 0.0 runtime 不动（0.0 无 thread_spawn）。

---

## 3. `uexec --mt_cpu_mask` 设计（D3）

### 3.1 命令语法与解析

```text
uexec <view_abs_path> <timeout_us> --mt_cpu_mask 0x<hex>
uexec --mt_cpu_mask 0x<hex> <view_abs_path> <timeout_us>
```

- 旧形式 `uexec <path> <timeout_us>` 不变（等价 mask=0）。
- 选项位置：**前后都接受**；实现可顺序扫描 token，标志 token 后紧跟 mask，
  其余恰好两个位置参数（path 在前、timeout 在后）；重复标志/未知 `--xx` 拒绝。
- hex 严格：**必须 `0x`/`0X` 前缀，不允许裸串**；前缀后 1..16 个十六进制数字，
  超 64 位/空/非法字符 → 命令失败。
- 值 `0` 合法 = 不限制（与 `task::affinity` 一致）。
- 帮助文本同步为上述 usage。

示例：

```text
uexec /tests/umt_aff 5000000 --mt_cpu_mask 0x3f
uexec --mt_cpu_mask 0x81 /tests/umt_aff 5000000
```

### 3.2 内核侧透传

- `user_uexec_run` 增加掩码参数（旧两参调用兼容，例如默认参数
  `uint64_t mt_cpu_mask = 0` 或新增 `_masked` 包装；实现任选，不破坏现有调用点）。
- `cmd_uexec` 解析出 mask 后传入；创建前可自行或依赖 `creat_user_process` 校验
  `mask & ~scheduler_valid_cpu_mask()` → 失败 EINVAL。
- 落点：
  - mask == 0：`pkg.launch_pid = fast_get_processor_id()`（保持现状）；
  - mask != 0：当前 kshell 核在掩码内用当前核，否则最低置位核；
  - `pkg.affinity = mt_cpu_mask`。
- 成功日志建议带出：`[uexec] launched tid=%llu cpu=%u affinity=0x%llx`。
- kshell 命令帮助表同步更新。

---

## 4. 取当前核：IA32_TSC_AUX + RDPID/RDTSCP（D4，替代 getcpu syscall）

设计方提出用 `IA32_TSC_AUX` 架构绑定替代 class 0 getcpu syscall；**采纳**。
这是 Linux 同类做法（TSC_AUX 存 CPU/节点编号供 RDPID/RDTSCP 读），
比新增 syscall 干净：

- 用户态 1 条指令即可读当前逻辑核，无 syscall 开销；
- 不需要新 nr/class、不需要 `user_mem::write_u32` strict、没有 EFAULT 指针语义；
- 不依赖 TLS/GS，内核态/用户态读同一 MSR，永远不会与调度器迁移后的核号不一致
  （TSC_AUX 是 per-logical-CPU MSR，核迁移后读到的就是新核的值）。

### 4.1 内核写入时机与值

值统一为 **逻辑 CPU 号**（与 `fast_get_processor_id()` 相同，BSP=0，AP=1..N-1）。

- 辅助函数（建议 `arch/x86_64` 共享）：
  `void tsc_aux_set_logical_cpu(uint32_t cpu)` → `wrmsr_func(IA32_TSC_AUX, cpu)`。
  需先确认 CPU 支持 `RDPID`（CPUID.7.0:ECX[22]）或 `RDTSCP`
  （CPUID.80000001H:EDX[27]）；两者都无时不写该 MSR（避免 #GP），
  并在启动 banner 标明能力。
- **BSP**：在 `APs_bringup.cpp::ap_init_one_by_one()` 第二遍扫描给 BSP 设
  pid=0 处（或更早的 kernel_start 单核段）写 `IA32_TSC_AUX = 0`；
  必须早于任何用户任务可能被调度。
- **AP**：实际每核入口是 `APs_bringup.cpp::ap_bootstrap_init()`（不是 BSP 的
  `ap_init_one_by_one`）：在写 `IA32_GS_BASE` 之后、`longmode_enter_checkpoint`
  之前，取 `self->slots[PROCESSOR_ID_GS_INDEX] & 0xffffffff`（即 bsp 分配的 pid）
  写入 `IA32_TSC_AUX`。放在 checkpoint 前保证 BSP 返回时所有 AP 已写好；
  任何后续用户线程在该核上跑 RDPID 都得到正确值。
- **CR4.TSD**：使用 RDTSCP 回退时需保证 `CR4.TSD=0`（否则 CPL3 RDTSCP #GP）。
  建议在 `processor_baseline.inc` 的 `CR4_BASE_CLR` 显式加入 TSD 位（bit2），
  两个核的基线统一清掉；RDPID 不受 TSD 影响。
- CPU 热插拔/休眠恢复不在本笔范围；若将来有，需在恢复路径重写。

### 4.2 用户态 shim（0.1 私有 runtime）

不新增 syscall/nr/class；只在 0.1 userland 提供内联/asm helper：

- 头：`userland/0.1/include/user_cpu.h`（include `user_runtime.h`/ABI 常量）
- 源：`userland/0.1/runtime/cpu_id.cpp`（加入 `ul_0_1_runtime`）

接口：

```c
/* 返回当前所在逻辑 CPU 号（0..N-1）；失败/不支持返回 (unsigned)-1。 */
unsigned user_cpu_id(void);
```

实现：
1. 首次调用检测 CPUID：
   - `CPUID.7.0:ECX[22]` 有 RDPID → 走 `rdpid`；
   - 否则 `CPUID.80000001H:EDX[27]` 有 RDTSCP → 走 `rdtscp` 取 `ECX`；
   - 都无 → 返回 `(unsigned)-1`（helper 内可缓存能力检测结果；用普通 static
     整数/原子，不引入构造或 TLS）。
2. `RDPID` 输出到通用寄存器，不破坏 flags；`RDTSCP` clobber eax/edx/ecx
   （inline asm 按 caller-saved 声明）。返回低 32 位 CPU 号。
3. 不读/不写用户指针、不睡眠、无锁，纯用户态指令，任意线程/中断上下文可用
   （测试里热循环直接调用）。

保留 `getcpu` syscall 方案作废：`SPARROW_NR_GETCPU` 不新增、class 0 不变、
`user_mem::write_u32` 不新增。若将来实机发现存在既无 RDPID 又无 RDTSCP 的
目标机，再单独评估 fallback 调用，不在本笔预埋。

---

## 5. 验收与测试计划（实现阶段执行）

### 5.1 宿主/纯逻辑单测

- `thread_spawn` 掩码校验与落点选择建议抽纯 helper（如
  `thread_spawn_mask_valid(mask, valid_mask)` / `pick_launch_pid(mask, cur_cpu, valid)`）：
  覆盖 mask=0、合法位、高位越界、全 1；当前核在/不在掩码内时选核；
- `uexec` hex 解析纯 helper：`0x3f`/`0X3F` 合法；裸 `3f` 拒绝；空/超 64 位/
  非法字符/重复 flag 拒绝；
- `run_abi_layout` 更新 `sparrow_thread_ctx` sizeof=176 / `cpu_mask` 偏移 168。

### 5.2 用户态验证程序（0.1 app `umt_aff_getcpu`）

- 依赖 `user_thread.h` / `user_cpu.h`，无 libc/STL。
- 主程序：
  1. 调 `user_cpu_id()`：返回 `0..logical_cpu_count-1`（不是 `(unsigned)-1`）；
     在 uexec 指定掩码下校验值落在 leader 掩码内；
  2. 在多个 worker 上验证 `user_cpu_id()`：每个 worker 在 `ctx.cpu_mask = 1ull<<k`
     下反复读 `user_cpu_id()`（夹 `nanosleep`/futex/读写循环制造抢占后重查），
     断言每次都是 k；全部核（如 8 核 KVM 下 k=0..7）各跑一个 pin 线程；
  3. 负例：`cpu_mask = 1ull << 63`（超出 online 核）→ `thread_spawn` 返回 `-EINVAL`；
     未知 flags → `-EINVAL`；`cpu_mask=0` 线程允许在任意核运行（不强制等于某核）；
  4. 若 CPUID 同时支持 RDPID/RDTSCP，可分别验证两条实现路径结果一致；
     无 RDPID 环境至少走 RDTSCP 通过。
  5. 全过 `MT_AFF_ALL_OK` + exit(0)，失败 `MT_AFF_FAIL <stage>` + exit(5)。
- 启动与断言：
  - `uexec /tests/umt_aff_getcpu 5000000 --mt_cpu_mask 0x3f`（或前置写法）；
  - 8 核 KVM `run-script.sh --mode kvm --smp 8` 多次独立 boot 重复；
  - TCG 冒烟：若 TCG 不支持 RDPID/RDTSCP，helper 返回 `-1` 的明确失败
    （报告实际能力，不静默通过；8 核 KVM 是主验收档）；
  - 回归：`uthreads_smoke` / `ufutex_smoke` / `upc_futex` / `u4_*` 等
    既有线程 SCRIPT 不退化；`thread_spawn` mask=0 旧行为不变。
- 内核启动 banner/日志加一行 `tsc_aux=rdpid|rdtscp|none cpu=<n>` 证据。

### 5.3 构建与门禁

- `make -C tests/host run_abi_layout run_vfs_host run_tmpfs_host`
- `scripts/build_image.sh`（EXIT=0 零新警告）
- `dev_tools/fpu-vector-check/check.sh`
- `dev_tools/tcg-trace/tcg-trace.sh --stop-on '##KSH_READY##'`
- 新 SCRIPT TCG + 8 核 KVM 多轮通过，无 PANIC、线程/内存收尸无泄漏。

---

## 6. 实现文件清单（预估）

- `src/include/abi/usercall_abi.h`：`sparrow_thread_ctx.cpu_mask` + static_assert
- `src/user/syscall.cpp`：`do_thread_spawn` 读 176B、掩码校验、写 `tmp.affinity`、
  落点选择（不新增 getcpu）
- `src/include/user/uexec.h`、`src/user/uexec.cpp`：掩码参数/透传/日志
- `src/scheduler/sched_kshell_commands.cpp`：`uexec --mt_cpu_mask` 解析 + usage
- `src/arch/x86_64/Processor/APs_bringup.cpp`（或独立 helper）：
  BSP 写 TSC_AUX=0；AP `ap_bootstrap_init` GS_BASE 后写 TSC_AUX=pid；
  CPUID 能力探测 + banner
- `src/arch/x86_64/boot/processor_baseline.inc`：`CR4_BASE_CLR` 显式清 TSD
- `userland/0.1/runtime/thread_spawn.cpp`（无需改签名，仅结构体随头长大）、
  新 `userland/0.1/runtime/cpu_id.cpp`、新 `userland/0.1/include/user_cpu.h`、
  `userland/0.1/CMakeLists.txt`（runtime 源 + 新 app）
- 测试：新 0.1 app、`scripts/kshell/*.txt`、`configs/initramfs_config.json`
  （及忽略的 `var/initramfs_config.json`）、`tests/host/*`
- 文档：`spawn_thread_process_draft.md`、`uabi_versioning_draft.md`（仅
  thread_spawn 结构/uexec 参数行为；getcpu 未新增不变）、本文件收口记录、
  `KERNEL_REFERENCE.md`（若索引变化）

---

## 7. 已确认 / 剩余确认点

已确认（2026-12-15 设计方）：
1. `thread_spawn` 掩码 `0` = 不限制、不继承 leader；
2. 直接改结构体大小，不保留旧 168B 兼容；受影响点一并更新；
3. `uexec --mt_cpu_mask` 前后位置都接受；hex 必须 `0x` 前缀、不允许裸串；`0` 不限制；
4. 取当前核采纳 `IA32_TSC_AUX` + 用户态 `RDPID`/`RDTSCP` 的架构绑定办法，
   取消 class 0 getcpu syscall 方案。

### 7.1 实现收口记录（2026-12-15）

设计方最终拍板已全部按上表落地（仍为 draft，待在主线 commit 后冷却）：

1. **TSC_AUX 写入口**：按最小改动硬编码在 `src/arch/x86_64/Processor/APs_bringup.cpp`
   （`tsc_aux_init_this_cpu()`：CPUID 探测 + `wrmsr_func(IA32_TSC_AUX, cpu)` +
   `init_printk("[cpu] tsc_aux=rdpid|rdtscp|none cpu=%u")`）。
   - BSP：`ap_init_one_by_one()` 第二遍扫描给 BSP slot 写 pid=0 处调用（`cpu=0`），
     早于任何用户任务可能被调度。
   - AP：实际每核入口是 **`local_processor_manage.cpp::ap_bootstrap_init()`**（草案
     上文写成 `APs_bringup.cpp::ap_bootstrap_init` 是文件名笔误）；在写 GS_BASE/
     KERNEL_GS_BASE、加载 GDT/TSS 之后、`longmode_enter_checkpoint` 之前调用
     `tsc_aux_init_this_cpu(self->slots[PROCESSOR_ID_GS_INDEX] & 0xffffffff)`。
   - CPUID 门：`CPUID.7.0:ECX[22]`（RDPID）优先、否则 `CPUID.80000001H:EDX[27]`
     （RDTSCP）；两者都无 → 不写 MSR、日志 `none`。
2. **CR4.TSD**：`processor_baseline.inc` 新增 `CR4_TSD (1 << 2)` 并加入
   `CR4_BASE_CLR`（BSP/AP 共用），显式保证 CPL3 可执行 RDTSCP。未发现其他置
   TSD 或影响 TSC 的路径（`CR0.TS` 是 FPU 懒切换位，与 TSD 无关）。
3. **`user_cpu_id()`**：`userland/0.1/include/user_cpu.h` +
   `userland/0.1/runtime/cpu_id.cpp`（源列表已加入 `ul_0_1_runtime`）；首次 CPUID
   探测缓存进普通静态整数（BSS，零构造/TLS/锁），有 RDPID 走 `rdpid`（64 位
   GPR），否则 `rdtscp` 取 ECX，都无返回 `(unsigned)-1`。0.0 runtime 未动；
   **未新增 syscall/nr/class**（`getcpu`/309/`write_u32` 均不存在）。
4. **`thread_spawn` 掩码**：
   - `src/include/abi/usercall_abi.h`：`sparrow_thread_ctx` 末尾 `uint64_t cpu_mask`
     （偏移 168，`sizeof == 22 * 8 == 176 B`，两条 static_assert）；flag 只有
     `SPAWN_DETACHED=0x1` / `SPAWN_IMMEDIATE=0x2`，无兼容 flag。
   - `src/user/syscall.cpp::do_thread_spawn`：读完整 `sizeof(sparrow_thread_ctx)`，
     flags 白名单 + `reserved==0`，`cpu_mask & ~scheduler_valid_cpu_mask()` →
     `-EINVAL`；离线构造 `task tmp` 时写 `tmp.affinity = sc.cpu_mask`（commit 前）；
     落点 `mask==0` 保持 CPU0，非 0 用 `user/cpu_mask.h::pick_thread_launch_cpu`
     （当前核在掩码内用当前核，否则最低置位核，等价 `task_pick_cpu` 语义）。
   - 全仓 `sparrow_thread_ctx` 收口：所有用户态 app 都是 `ctx{}` 零初始化（无手写
     sizeof/字节布局假设），仅需重新编译；`abi_layout_test` 新增 sizeof/offset/
     flag 断言；`user_thread.h`/`thread_spawn.cpp` 注释同步。
5. **`uexec --mt_cpu_mask`**：纯解析在 `src/include/user/uexec_args.h`
   （`parse_hex_mask`/`parse_args`：前后位置、重复 flag/未知 `--` 拒绝、必须
   `0x`/`0X` 前缀 1..16 位 hex、0 合法）；`sched_kshell_commands.cpp::cmd_uexec`
   接入并把 usage/命令帮助表改成可选参数形式；`user_uexec_run` 增加默认参数
   `uint64_t mt_cpu_mask = 0`（旧两参调用兼容），`pkg.affinity=mt_cpu_mask`，
   launch_pid 按 `pick_uexec_cpu` 选择；成功日志
   `[uexec] launched tid=... cpu=... affinity=0x%llx`。纯逻辑统一在
   `src/include/user/cpu_mask.h`（`mask_valid`/`pick_cpu`/落点包装）。
6. **测试接入**：新 0.1 app `umt_aff_getcpu`（`ul01_app` + initramfs config 两处
   同步）与新 SCRIPT `scripts/kshell/mt_aff_smoke.txt`（同 boot 顺序跑后置/前置
   两种 flag 写法）；宿主单测新增 `tests/host/cpu_mask_util_test.cpp`（Makefile
   `run_cpu_mask_util`）。

### 7.2 实际验证结果（2026-12-15）

- 宿主单测：`make -C tests/host run_abi_layout run_vfs_host run_tmpfs_host run_cpu_mask_util`
  全绿：`abi_layout_test pass=191 fail=0`（`sizeof(sparrow_thread_ctx)=176`、
  `cpu_mask` 偏移 168）、`vfs_host_test pass=342 fail=0`、
  `tmpfs_host_test pass=3129 fail=0`、`cpu_mask_util_test pass=43 fail=0`。
- 构建：`scripts/build_image.sh` **EXIT=0**，无新增编译警告（仅既有的
  `userland/0.0/runtime/runtime.cpp` warning 与 `var/boot.cfg` 本机覆盖提醒）。
- `dev_tools/fpu-vector-check/check.sh`：`OK ... 命中 0 条`（RC=0）。
- `dev_tools/tcg-trace/tcg-trace.sh --stop-on '##KSH_READY##'`：
  `RESULT=KSHELL REASON=MATCH`。
- **8 核 KVM 实跑（本机 Intel Ultra 7 155H，host 暴露 RDPID+RDTSCP）**：
  `dev_tools/kshell-ci/run-script.sh --mode kvm --smp 8 --script /scripts/mt_aff_smoke.txt`
  **5 次独立 boot 全绿**（每次 2 条 uexec = 后置/前置写法）：
  - 每次两次均 `MT_AFF_ALL_OK`、`[uexec] launched ... affinity=0x3f`、
    `reaped ... exit=0`，无 PANIC/USER-FAULT；
  - `MT_AFF_FEAT rdpid=1 rdtscp=1` + `MT_AFF_FEAT_BOTH_MATCH`（两指令读到的
    TSC_AUX 一致）；
  - 每次运行 8 行 `MT_AFF_WORKER k=0..7 cpu=k checks=8` 全部 pin 成功
    （每 boot 共 16 行，两次运行均 8/8）；`MT_AFF_ANY` mask=0 worker 合法返回
    （各次观测到不同 CPU，如 0/5/3），负例 `badmask=-22 badflags=-22 badflags_arg=-22`。
- **TCG 实跑（`--mode tcg --smp 8`，stock QEMU `-cpu max`）**：
  `MT_AFF_FEAT rdpid=1 rdtscp=1`、`MT_AFF_FEAT_BOTH_MATCH`；两次 uexec 均
  `MT_AFF_ALL_OK`、8 个 worker 全 == k、负例 -22，`##SCRIPT_DONE## status=OK`。
  （本机 QEMU TCG 同时暴露 RDPID 与 RDTSCP；未出现 `user_cpu_id()==-1`。）
- **既有 SCRIPT 回归（KVM 8 核）**：`uthreads_smoke`、`futex_smoke`、
  `futex_pc`（`/tests/upc_futex`）、`u4_terminate`（u4_exitgroup/fault/pfault）、
  `vfs_mmap_smoke` 全部 `RESULT=OK failed=0`、无 PANIC/USER-FAULT；旧两参
  `uexec` 调用与 `thread_spawn` mask=0 旧行为保持不变。
- 说明：本机 `var/boot.cfg` 设 `log.uart=0`，`[cpu] tsc_aux=...` 日志落内核环
  （走 `init_printk` 正常路径），未直接进 `run-script` 串口；写 MSR 的正确性由
  8 核上每核 `user_cpu_id()==k` 与两指令一致性反证（若未写/#GP 则直接失败/panic）。

### 7.3 未解风险 / 明确不在本笔

- 运行期 `sched_setaffinity`、CPU 热插拔/休眠恢复重写、TLB shootdown 本体、
  跨核 IPI 仍不做；若将来支持热插拔/休眠，恢复路径必须重写 TSC_AUX。
- 用户态 app 需重编译（结构体 168→176），这是设计方拍板的直接 ABI 改动。
- `mt_aff_smoke` 假定 `--smp 8` 与 `--mt_cpu_mask 0x3f`（测试脚本契约）；
  非 8 核环境运行需相应调整 mask/worker 数。
