# 全量 FPU 能力下的 xstate 存储选型（草案）

> 草案 — 2026-12-08。**选型建议，不是契约。** 未过编译 / 未过测试 / 未冷却。
> 决策依据进 git log；机器实测数据在 `real_mechain_test/data/`（§七 分工）。
>
> 前提（设计方已定）：**用户态 CPUID 能看到的能力全部释放**，不做「报支持但用不了」。
> 本文件只回答：在这个前提下，xstate 的**保存/恢复存储**怎么选最省空间、最省时间。

---

## 0. 结论

1. **`XCR0` 剪枝到 FPU 相关位**：`{0,1,2}` + `{5,6,7}`（x87/SSE/AVX/AVX-512）。
   PKRU、MPX、AMX 一律不开（2026-12-08 设计方拍板：PKRU 找不到真实用户，
   虽然它离 UMMU 的轻量扩展很近；AMX 消费级预计不落地）。
   剪枝不是「假能力妥协」而是**能力边界声明**：未开的组件令其指令/状态一起
   不成立（`CR4.PKE=0` 时 `WRPKRU` 直接 `#UD`），不留下「报了支持但行为未定义」的灰区。
2. **保存用 `XSAVES`（压缩格式）+ `XRSTOR(S)`**；无 `XSAVES` 时退 `XSAVEOPT`，
   再退 `XSAVE`。`FXSAVE`（512 B，只覆盖 x87+SSE）不能作为主路径。
3. **每任务区按「压缩格式最大尺寸」分配，但懒分配**：从没碰过 FPU 的任务 0 字节。
4. **切换用 owner 跟踪**：状态已经在硬件里的那个任务，切回来只清 `CR0.TS`，
   不 `XRSTOR`。单用户线程 0.1 的常态切换成本因此是 **0**。
5. **将来开 AMX 时用 `XFD` 分层**：`TILEDATA` 单组件 8 KiB，是大头；
   只在任务被授予 AMX 时才扩区。本代不开，结构保留。
6. **`IA32_XSS = 0`**：PT / CET_U / CET_S / UINTR 这些监督态组件不进用户任务区。

这样一来，FPU 能力的代价是**能力上限**，不是**每任务的固定开销**：
真正付钱的是「这个任务用了多少状态」× 「切换了多少次」。

---

## 1. 「能力」与「状态」要分开算

用户态 CPUID 报的东西不是一类：

| 类别 | 例子 | 对存储的影响 |
|---|---|---|
| **无状态指令扩展** | AES-NI、SHA、GFNI、VAES、AVX-VNNI、MOVDIRI | 无。放行 = `CR4`/`XCR0` 位对，**不占每任务空间** |
| **有状态组件（`XCR0`）** | x87、SSE、AVX、AVX-512 | 每任务要存；本文件的主体 |
| **剪枝掉的有状态组件** | MPX、PKRU、AMX | 不开 `XCR0` 位，也不开配套 `CR4` 位 |
| **监督态组件（`IA32_XSS`）** | PT、CET_U、CET_S、UINTR、LBR? | 归内核/线程模型，不进用户任务区 |
| **执行模型变更** | CET 影子栈、UINTR、AMX 权限 | 不只是「存状态」，要单独一代决策；**不在 0.1** |

所以本代的范围是：**`XCR0 = CPUID.0DH.0` 的用户位 ∩ {0,1,2,5,6,7}**，
`CR4.PKE = 0`，`IA32_XSS = 0`。CET/UINTR 是执行模型，不是存储选型问题。

剪枝的具体落点：

| 组件 | 位 | 处理 |
|---|---|---|
| x87 / SSE / AVX | 0,1,2 | 开 |
| AVX-512（opmask / ZMM_Hi256 / Hi16_ZMM） | 5,6,7 | 有则三个一起开（不可只开一半） |
| MPX（BNDREG/BNDCSR） | 3,4 | 不开（已废弃，两台机也没有） |
| PKRU | 9 | 不开；`CR4.PKE=0`，`RDPKRU/WRPKRU` → `#UD` |
| AMX（TILECFG/TILEDATA） | 17,18 | 不开；结构保留 |

---

## 2. 硬件结构（SDM 依据）

| 项 | 位置 | 要点 |
|---|---|---|
| 支持的组件 | `CPUID.0DH.0:EDX:EAX` | 用户组件；监督组件在 `CPUID.0DH.1:EDX:ECX` |
| 组件 i 的细节 | `CPUID.0DH.i`（i≥2） | `EAX`=大小；`EBX`=标准格式偏移（监督态为 0）；`ECX[0]`=是否监督态；`ECX[1]`=压缩格式是否 64 B 对齐 |
| 标准格式大小 | `CPUID.0DH.0:EBX` | 只由 `XCR0` 决定，**不随实际使用变化** |
| 压缩格式 | SDM Vol 1 §13.4.3 | 只放 `XSTATE_BV` 置位的组件；`XCOMP_BV[63]=1` |
| 区域对齐 | §13.4 | **64 B 对齐，否则 `#GP`** |
| 指令 | `XSAVE/XRSTOR`、`XSAVEOPT`、`XSAVEC`、`XSAVES/XRSTORS` | `XSAVES/XRSTORS` 仅 CPL0 |
| 能力探测 | `CPUID.0DH.1:EAX` | bit0 `XSAVEOPT` / bit1 `XSAVEC` / bit2 `XGETBV(ECX=1)` / bit3 `XSAVES` / bit4 `XFD` |
| XFD | `IA32_XFD=1C4H`、`IA32_XFD_ERR=1C5H` | 逐任务关掉某组件，用它 → `#NM` |

**关键结论**：标准格式的写入量是固定的（按 `XCR0` 算），
压缩格式的写入量只与 `XSTATE_BV`（本任务真正初始化过的组件）相关。
「全量开 `XCR0`」不会让一个只用 SSE 的任务多写 AVX-512 的 1536 B。

---

## 3. 能力档位与尺寸（按 `XCR0` 位集定义，与具体机器无关）

| 档 | `XCR0` 位 | 标准格式 | 压缩格式 | 4 KiB 页可放 |
|---|---|---|---|---|
| P1 | 0,1（x87,SSE） | 576 B | 576 B | 7 |
| **P2** | 0,1,2（+AVX） | **832 B** | **832 B** | 4 |
| **P3** | P2 + 5,6,7（+AVX-512） | **2688 B** | **2432 B** | 1 |

剪枝前（含 PKRU）P2 标准格式是 2696 B——PKRU 的 8 字节落在偏移 2688，
把整个标准区从 832 撑到 2696；剪掉后 P2 的标准区与压缩区同为 832 B。
P3 同理：标准 2688（Hi16_ZMM 结束于 2687），压缩 2432。

- P3 的压缩区比 P2 多 1600 B（opmask 64 + ZMM_Hi256 512 + Hi16_ZMM 1024），
  但标准区只多 1856 B——两者都远小于「含 PKRU」时的 2696 假象。
- 若将来开 AMX：`TILEDATA` 单组件 8192 B，占全部预算 75%，**必须分层**。本代不开。
- 压缩尺寸 = 576（legacy 512 + header 64）+ Σ 组件大小（按 `ECX[1]` 决定是否需要 64 B 对齐）。
- **不能拿标准偏移当压缩偏移**：标准布局有空洞（实测 P3 的 opmask 在 1088，
  而不是紧随 AVX 的 832，中间为 MPX 预留），压缩格式必须按大小累加。
- P2 / P3 的组件尺寸已在两台机实测（`real_mechain_test/data/xstate_*_20261208.md`），
  但那些实测的 `XCR0` 含 PKRU；表中数字是**按剪枝掩码重新累加**的结果。
- P5 的具体值以 `CPUID.0DH.n` 实测为准（AMX 机的组件偏移与 P3 不同）。

---

## 4. 方案对比

| 方案 | 空间/任务 | 时间 | 问题 |
|---|---|---|---|
| S0 `FXSAVE` 固定 512 B | 512 B | 50 cyc（实测） | **丢 ZMM/opmask/PKRU** → 全量能力不成立 |
| S1 `XSAVE` 标准格式 | 576–10.9 KiB | 62 cyc（实测，2696 B） | 字节数固定；AMX 机每线程 10.9 KiB |
| S2 `XSAVEOPT` | 同 S1（区不被写满但有上限） | 与组件脏情况相关 | 缓冲仍按标准格式上限；宽度大 |
| **S3 `XSAVES` 压缩 + 懒分配** | P2 840 / P3 2440 / P5 10.4 KiB | 写入量 ∝ 实际组件 | AMX 仍需分层 |
| **S4 = S3 + `XFD` 分层** | P3 2440；AMX 任务才 10.4 KiB | 同 S3 | 需要 `CPUID.0DH.1:EAX[4]` |

**推荐 S4，0.1 在 P2/P3 机器上等价于 S3（两台都没有 AMX）。**

补充：若将来发现「缓冲区容量」比「一次切换的字节数」更贵（线程数大），
可以加 S3.5：`XSAVES` 到 per-CPU 最大暂存区 → 只把实际用到的字节
（由 `XCOMP_BV` 算）拷进任务区。实测 `memcpy 840 B ≈ 19 cyc`，
适合线程多、状态稀疏的场景；0.1 不做。

---

## 5. 推荐架构

### 5.1 boot（一次）

1. 读 `CPUID.0DH.0` / `0DH.1` / 逐组件，得到：
   `user_xcr0`（所有用户位）、`cmp_size`（压缩最大）、各组件大小/对齐。
2. `XCR0 = (CPUID.0DH.0:EAX) & FPU_MASK`，其中
   `FPU_MASK = bit0|bit1|bit2|bit5|bit6|bit7`（bits 5,6,7 仅在 CPUID 报支持时取）。
   `XSETBV` 前确认 `CR4.OSXSAVE=1`；`IA32_XSS = 0`；`CR4.PKE = 0`。
   实测收益：一台 CET 能力机若沿用固件/前 OS 留下的 `XSS=CET_U|CET_S`，
   `XSAVES` 会多算 40 B；置 0 后压缩区正好等于用户组件之和。
3. `CR0.MP=1 / EM=0 / NE=1`；`CR4.OSFXSR|OSXMMEXCPT`（**不置 `PKE`**，PKRU 已剪枝）；
   `TS` 交给切换逻辑。
4. 选保存方式：`XSAVES` → `XSAVEOPT` → `XSAVE`（存成函数指针或标志，不在热路径分支）。
5. 生成**初始模板**：`FNINIT` + `LDMXCSR(0x1F80)` + `XSAVES` 到模板区
   （不要手写 512 B 的 FXSAVE 布局，让它由硬件生成）。
6. 自检：`XGETBV(0) == FPU_MASK`，`CPUID.0DH.0:EBX` 与按剪枝掩码算出的标准尺寸一致
   （P2=832 / P3=2688），写进第一屏日志。

### 5.2 每任务字段

```
xstate_ptr   // 64 B 对齐；null = 从未用过 FPU
xstate_cap   // 容量（按档位，AMX 授权后变大）
xstate_flags // FPU_LIVE（硬件里是本任务的） / AMX_GRANTED
```

### 5.3 切换（owner 跟踪）

```
switch_to(next):
    if next.xstate_flags & FPU_LIVE:      # 状态就在硬件里
        CR0.TS = 0                         # 什么都不做
    else if next.xstate_ptr == null:       # 从未用过 FPU
        CR0.TS = 1                         # 等到第一条 FPU 指令再 #NM
    else:
        XRSTOR(S) next.xstate_ptr
        next.flags |= FPU_LIVE; CR0.TS = 0

    若 prev 是 FPU_LIVE 且 prev != next:
        XSAVES prev.xstate_ptr
        prev.flags &= ~FPU_LIVE
```

- 单用户线程 0.1：用户任务 `FPU_LIVE` 一直为真，切到内核线程再切回来，
  既没有 `XSAVES` 也没有 `XRSTOR`——**零成本**。
- 只有「两个都用 FPU 的执行流真正交替」时才付 ~110 cycles（`XSAVE+FXRSTOR` 实测）。

### 5.4 `#NM` 处理（懒分配）

- 分配区（size class = `cmp_size`）→ 从模板 `memcpy` 初始化 →
  `XRSTOR(S)` → 清 `TS` → 记 `FPU_LIVE` → `iret` 重试指令。
- 若 `IA32_XFD_ERR` 非 0：这是 AMX 未授权，不是懒分配 → 走权限/斩杀路径。

### 5.5 AMX 分层（P5）

- 任务创建时容量 = P4 的压缩尺寸（≈2.5 KiB），**不含 TILECFG/TILEDATA**。
- `arch_prctl(ARCH_REQ_XCOMP_PERM, XFEATURE_XTILEDATA)` 时：
  1. 先把当前状态 `XSAVES` 到旧区；
  2. 分配大区（≈10.4 KiB），拷贝旧内容（`XCOMP_BV` 自描述，偏移不变）；
  3. 打开 `XCR0.TILEDATA` 与任务的 `XFD` 位；
  4. `XRSTOR` 回硬件，释放旧区。
- 未授权任务碰 AMX → `#NM`，`IA32_XFD_ERR` 指出组件 → 按「缺权限」处理。

### 5.6 分配器与生命周期

- 按 size class（576/832/2432）做 64 B 对齐的 slab；
  一个 4 KiB 页切 4 个 832 B，避免「一个任务一页」的浪费。
- 任务退出：区回 slab；**重新分配时一律从模板重灌**，不信任旧内容（防跨进程泄漏）。
- 内核线程不分配；`u_ctx_t` 的 `xcr0_mask/fs_base/xsave_area` 字段直接启用（已有）。

---

## 6. 时空预算

| 场景 | P2（AVX 档） | P3（AVX-512 档） |
|---|---|---|
| 不用 FPU 的任务 | 0 B / 0 cyc | 0 B / 0 cyc |
| 只核内核线程间切换 | 0 B / 0 cyc | 0 B / 0 cyc |
| 用 FPU、但只有一个执行流 | 832 B / 0 cyc | 2432 B / 0 cyc |
| 两个 FPU 执行流交替 | 832 B / ~110 cyc/切 | 2432 B / ~100 cyc/切 |
| 100 个线程都碰 FPU | 81 KiB | 238 KiB |

> 上表的切换成本取自两台测试机用户态实测的 `XSAVE+FXRSTOR`
> （P2 110 / P3 100 cycles）；`XSAVES` 走压缩格式、写入字节更少，
> 真实值应在内核态实测后回填（不写死估计）。

### 6.1 验证矩阵（2026-12-08 修正：走实体机 + SPDB，不在 LpVice 上部署 KVM）

| 档 | 载体 | 实测 `XCR0` | 保存方式 | 覆盖点 |
|---|---|---|---|---|
| **P2** | QEMU/TCG `-cpu max` | `0x7` | **XSAVEOPT** | 懒分配、owner 跟踪、`#NM`/`#MF`、模板、标准格式兜底 |
| **P3** | LpVice 实体机 + SPDB | `0xE7` | **XSAVES**（压缩） | 压缩格式、AVX-512 组件、真实 `XSAVES` 成本与 `#NM` 时序 |

为什么不部署 KVM：

- LpVice 实机 + SPDB 链路已经跑通，成本低于在实机装 KVM、配 host CPU 透传；
- P3 + `XSAVES` 本来就是「只有真机才有的路径」，KVM 只是多一层间接；
- TCG 的 `CPUID.0DH.1` 没有 `XSAVES`（`TCG_XSAVE_FEATURES` 只有
  `XSAVEOPT|XGETBV1`），所以 TCG 天然只能验 P2 + 兜底链；
  boot 日志必须能看出「选了 XSAVEOPT 而不是 XSAVES」，这是一条硬判据。

入口：

- 一键（造镜像 → 推 ESP → 重启 → 拉起 `spdbd` → TUI）：
  `../real_mechain_test/scripts/lpvice_spdb_shell.sh`
- 单条命令：`spdb-run <kshell 命令>`；输出跟随用 `spdb-tail`。
- **PSLaptop 是主控**，重启即失去 AI 会话，不作为 SUT；它只当 tester。

SPDB 的前置（tester 网卡 MTU 9000、`spdbd` 的 `cap_net_raw`）已在
`Tools/spdb/README.md` 固化，不再重复。

---

## 7. 0.1 落地边界

必须做：

- `XCR0` 全用户位 + 模板生成 + 自检日志；
- 每任务懒分配 + owner 跟踪 + `XSAVES/XRSTOR`；
- `#NM`(7) 与 `#MF`(16) 的 IDT 入口与斩杀路径（`#XM`(19) 已有）；
- 修 `bsp_identity.cpp` 的 `cr4.avx` 误读（应为 `XGETBV` 的 bit 2）。

明确不做：

- CET / UINTR / PT（`IA32_XSS` 保持 0）；
- PKRU / MPX / AMX（`XCR0` 剪枝；`CR4.PKE=0`；AMX 只留结构）；
- `XFD`（两台测试机都没有；`CPUID.0DH.1:EAX[4]=0`）；
- S3.5 的「二次压缩拷贝」。

---

## 8. 待拍板

1. ~~AMX 提前还是等机器~~ —— 已拍板：不开（消费级预计 AVX-512 封顶），
   只留字段与分层结构，`ARCH_REQ_XCOMP_PERM` / `XFD` 等真有 AMX 机器再实现。
2. ~~PKRU 是否启用~~ —— 已拍板：不开。PKRU 理论上贴近 UMMU 的轻量扩展，
   但找不到真实用户；`XCR0.PKRU=0` + `CR4.PKE=0`，`WRPKRU` 直接 `#UD`。
3. **`XSAVES` 与 `XSAVEOPT` 的优先级**：两者都支持时（P2/P3）建议 `XSAVES`
   （省字节）；若实测 `XSAVES` 因压缩计算反而更慢，是否改为「大状态用 `XSAVES`、
   小状态用 `XSAVEOPT`」?
4. **懒分配时机**：`#NM` 首次触发，还是任务创建时按 ELF 是否含浮点段预判？
   前者简单、后者省一次异常；建议前者。
5. **退出后是否清零区**：模板重灌已能防泄漏，是否还需要显式清零（防 DMA/调试残留）？
6. **FPU 异常策略**：`#MF` / `#XM` 全斩杀，还是给用户态投递（0.1 无信号 → 只能斩杀）。
7. **`XCR0` 在 SMP 上的一致性**：每核 `XCR0` 必须相同（迁移要求），
   在哪个阶段统一设置、如何自检？（建议 boot 每核各自设一次 + 一致性断言。）
