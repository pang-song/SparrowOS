# BUG：AP 引导 checkpoint 1ms 预算把「刚到」判成「没到」→ 半 SMP → panic

> 状态：**已修复**（修复跨 3 笔：596b754 初修 → 宽限统一 → 失败立即停机；
> 只改 `APs_bringup.cpp` 与本档案）
> 发现：2026-11-04 TCG（`-smp 6`，默认拓扑）启动偶发 PANIC
> 症状：`will: create_first_kthread: AP start failed kurd=0xd0000000300003f`
> 关联：`Docs/Debug/BUG_ap_cr0_cpuid_shift_count.md`（另一个 AP 引导事故，
> **CR0 修复已部署**，本条是同一遗言下的**不同**根因）、
> `Docs/Debug/TCG_TRACE_ARSENAL.md`（取证工具）、
> `Docs/KERNEL_REFERENCE.md` §五「TCG 拓扑回归」

---

## 0. 一句话

`ap_init_one_by_one()` 给每个 checkpoint 只留 **1ms**（`wait_for_checkpoint(1000, ...)`），
而 TCG 下 AP 从 SIPI 到 `longmode_enter_checkpoint` 的时间本身就压在 1ms 边界上。
BSP 到期时 AP 只差几条指令就写 checkpoint，于是**健康的 AP 被误判为失败**，
bring-up 立刻 abort（后续 AP 不再 SIPI），最终 `create_first_kthread` 对未到岗的
pid2 发 runaway IPI、100ms 无人消费 → panic。

---

## 1. KURD 解码（`0xd00000003000003f`）

按 `KURD_t` 位域（`src/include/abi/os_error_definitions.h`）手算：

| 字段 | 值 | 含义 |
|---|---|---|
| `result` | `0xF` | `FATAL` |
| `reason` | `3` | `fly_ipi_send()` 返回 3 = **TIMEOUT**（`x86_vecs_deliver_mgr.cpp:852`） |
| `in_module_location` | `0` | — |
| `module_code` | `3` | `INTERRUPT` |
| `event_code` | `0` | — |
| `level` | `5` | `FATAL` |
| `domain` | `1` | `CORE_MODULE` |

> 该值在 `kinit.cpp:100-108` 由 `fly_ipi_send()` 的返回值填 `reason` 后发动。
> 注意 `src_loc_decode.py` 不适用：它不是 `SRC_LOC()` 编码，是 KURD 五层（这里只四层非零）。

---

## 2. 证据链

### 2.1 复现（TCG，SMP=6，默认）

`dev_tools/tcg-trace/tcg-trace.sh` 单跑约 **1/6** 命中 PANIC；宿主加 2 个 `yes` 后显形率上升。
A/B 已排除工作区 r8169 WIP（stash 后同样 PANIC）。

### 2.2 串口：超时瞬间 `got == want`

给三个原本静默的失败分支补上诊断后（本次修复一并保留），失败样本 `apdbg302.serial`：

```
[1052464] [401] APs_bringup: SIPI to APIC 1 (id=1) icr=0x100004604
[1063244] [402] APs_bringup: longmode timeout for pid 1 (want=0xfffffffe got=0xfffffffe flags=0x0)
[1065231] [403] [APDBG] ap_init enter apicid=1 pid=1
[1070608] [404] x86_smp_processors_container::AP_Init_one_by_one Failed maybe code bug
...
[panic]   will: create_first_kthread: AP start failed kurd=0xd00000003000003f
```

`icr=0x100004604` 证明 SIPI 是**定向**的（dest=1、shorthand=0、vector=4）——不是广播，
也不是 CPUID 拓扑位宽问题。`want == got` 是决定性证据：AP1 **已经**写到了
`longmode_enter_checkpoint`，只是落在 deadline 之后。

### 2.3 vmcore：AP1 活着、并且真的消费了 pid1 的 IPI

失败样本 `apdbg302`（QMP `dump-guest-memory`）+ `vmcore.regs`：

| CPU | RIP | GS base | 说明 |
|---|---|---|---|
| CPU#1 | `park_self_slot()` | `0xffff800002ca1000`（pid1） | AP1 已进内核、被 panic 门闩停住 |
| CPU#2..5 | `park_self_slot()` | `0x2ca6000/0x2cab000/0x2cb0000/0x2cb5000` | 见 §5 未决观察 |

`.trace` 里 CPU#1 有 `Servicing hardware INT=0xfe`（IPI_RUNAWAY）→ 说明
`create_first_kthread` 对 **pid1 的 IPI 是成功的**，panic 发生在下一轮（pid2）；
而 pid2..5 在 `ap_init_one_by_one` abort 后从未收到 SIPI，自然 100ms 无人消费。

`0xfe` 之后的 `v=e2`（`int 226`，kthread 交出执行流）进一步说明 AP1 已正常进调度器。

---

## 3. 爆炸链

```
AP1 在 1ms deadline 后几十 µs 才写 longmode_enter_checkpoint
  └─ wait_for_checkpoint() 已返回 CHECKPOINT_TIMEOUT（got 其实已等于 want）
      └─ ap_init_one_by_one() 返回 fatal，循环 abort —— 剩余 AP 不再 SIPI
          └─ kinit 只打印 "Failed maybe code bug" 继续跑（半 SMP）
              └─ create_first_kthread: pid1 IPI 成功，pid2 无核消费 → 100ms TIMEOUT
                  └─ panic_v2(kurd=0xd00000003000003f) → panic.elf 全量转储
```

与 `BUG_ap_cr0_cpuid_shift_count.md` §2 的链条形状相同（二次伤害），
但**第一现场不同**：CR0 事故是 AP 掉回实模式（`pemode` 前死）；
本事故 AP 已进长模式，纯粹是**观察窗口太短**。

---

## 4. 修复

只动 `src/arch/x86_64/Processor/APs_bringup.cpp`：

1. **每阶段预算统一放宽到 100ms（所有环境，2026-11-04 设计方定）**：
   `stage_budget_us = 100000`，用于 realmode / pemode / longmode 三跳；
   `init_finish` 维持 2s。宽限**不做环境分叉**——健康 AP 到岗是 µs 量级，
   放宽只影响失败判定延迟；裸机冷启动同样不该被 1ms 误判；分叉会产生
   「TCG 绿、裸机红」的差异。初版曾写成 `(g_env == ENV_TCG) ? 100000 : 1000`，
   按设计方裁定的「所有环境的测试宽限」统一掉了。
2. **到期后迟到重检**：`wait_for_checkpoint()` 在 deadline 循环退出后再 `observe()`
   一次（与 `ipi_wait_lo()` 的 R6「迟到消费重检」同款），把「deadline 与写入只差
   几条指令」的边界竞态关掉。
3. **失败分支补诊断**：pemode/longmode/init_finish 原本超时静默返回，现打印
   `want/got/flags` —— 本次取证全靠它一句话定位。

> 失败处置（2026-11-04 设计方裁定，本事件后续 commit）：AP 初始化失败**第一时间**
> 走 kernel.elf 的失败停机手续（`panic_v2`）——不再 `return fatal` + kinit 继续跑
> （那条路会形成半 SMP，再被 `create_first_kthread` 的 runaway IPI 超时二次伤害）。
> 因此 `ap_init_one_by_one` 不再返回失败 KURD（正常返回 == 全部 AP 到岗）；
> `PARTIAL_SUCCESS` 与「realmode 超时跳过此 AP」路径一并移除；前置检查
> （4K 对齐 / `gAnalyzer` 空）同样立即停机。

---

## 5. 验证

| 项 | 结果 |
|---|---|
| `make kernel_resources` | 零错误（仅既存 warning） |
| `.ltext` 自检 / 符号落点 | 无 `.ltext`；`_kernel_Init`/`wrmsr_func` 均在 `.text` |
| TCG `SMP=6` | `RESULT=KSHELL` |
| TCG `SMP=4`（回归入口） | `RESULT=KSHELL` |
| TCG `SMP=8`（对照） | `RESULT=KSHELL` |
| 宿主负载 2×`yes` + SMP=6 连跑 25 | **25/25 `RESULT=KSHELL`**（修复前同环境约 1/3 即 PANIC） |

---

## 6. 未决观察（留给设计方）

修复后不再出现误判，但取证过程中留下一条**未解释**的现象，如实记录：

失败样本里 `ap_init_one_by_one` 只发出 **一次** SIPI（`icr=0x100004604`，定向 APIC 1），
然而 panic 之后串口又出现：

```
[1264515] [410] [APDBG] ap_init enter apicid=3 pid=3
[1264711] [411] [APDBG] ap_init enter apicid=4 pid=4
[1265891] [412] [APDBG] ap_init enter apicid=5 pid=5
```

即 AP3/4/5 在 panic 广播（`broadcast_halt` + NMI all-but-self）之后开始执行
内核引导段。怀疑与 QEMU 对「wait-for-SIPI 状态下收到固定 IPI/NMI」的处理有关，
或与 panic 世界切换有关；**不影响本次修复的判据**（本次判据是超时瞬间 `got == want`），
但若后续要做「AP 卡死」类取证，需要先解释这条现象。

> `[APDBG] ap_init enter ...` 是取证期临时探针（已从工作树移除，不在本 commit 内）。
