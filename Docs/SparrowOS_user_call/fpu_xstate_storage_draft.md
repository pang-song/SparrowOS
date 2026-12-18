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
2. **保存只走 XSAVE 族**：`XSAVES`（压缩格式）→ `XSAVEOPT` → `XSAVE`，
   同一接口后面换指令。**`FXSAVE` 从实现中删除**——不是"不优先"，是错：
   一旦 `XCR0.AVX=1`，`FXSAVE/FXRSTOR` 只覆盖 legacy 512 B，YMM 高半会丢。
3. **每任务区按「压缩格式最大尺寸」分配，但懒分配**：从没碰过 FPU 的任务 0 字节。
4. **保存急切、恢复按需、分配懒**：用过 FPU 的任务**切出即 `XSAVES`**
   （迁移安全的最低成本实现），切入时「有区就 `XRSTOR`」；从未用过的任务
   只切 `CR0.TS`，0 字节 0 周期。`TS` 同时充当内核绊线。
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
| S0 `FXSAVE` 固定 512 B | 512 B | 50 cyc（实测） | **错**：`XCR0.AVX=1` 后只存 legacy 512 B，YMM 高半丢失 → 已删除 |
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

### 5.0 启动门槛（2026-12-08 方向）

**硬门槛：缺一项就 `init_fatal::halt(SRC_LOC())`，不让它「降级跑起来」。**

| 能力 | CPUID | 为什么必须有 |
|---|---|---|
| SSE2 | `1:EDX[26]` | x86-64 架构基线 |
| FXSR | `1:EDX[24]` | `CR4.OSFXSR` 的前提 |
| XSAVE | `1:ECX[26]` | 唯一可用的保存族（见 §4） |
| AVX | `1:ECX[28]` | 设备矩阵地板之上；隐含 XSAVE，但仍显式检查 |
| **AVX2** | `7.0:EBX[5]` | **项目设备矩阵的硬地板** |
| SMEP | `7.0:EBX[7]` | CR4 基线静态置位；不满足会 #GP |
| SMAP | `7.0:EBX[20]` | 同上；内核访问用户页必须 `stac/clac` |

- 位置：**`init.elf` Phase 0，identity 横幅之后、建页表之前**。那里还能用
  `init_printk` 把缺哪一项打清楚，`init_fatal::halt(SRC_LOC())` 收尸；
  放到 kernel init 再查，等于先建完页表才发现不需要建。
- `kernel.elf` 启动期**再断言一次**（同一组位）：kernel 将来可能被别的 loader
  装载，不能假设 init 已经查过。
- 声明 AVX2 为地板是**项目范围决定**，不是硬件事实：x86-64 官方基线只到 SSE2。
  代价是 `-cpu qemu64` 这类调试档跑不起来。
- **没有运行时逃生门**：CR0/CR4 基线是**静态宏**（`processor_baseline.inc`），
  在 asm 入口直接写死；`boot.cfg` 开关救不了「CR4 位不存在」的 #GP。
  要跑更老的硬件只能改宏重编 —— 这正是它作为硬门槛而不是配置项的原因。

**动态探查（不设门槛）**：AVX-512 是否开，只看
`CPUID.7.0:EBX[16]`（AVX512F）与 `CPUID.0DH.0:EAX` 的 bit5/6/7；
有就三个一起开（不可只开一半），没有就停在 P2。探到的结果只影响
`XCR0` 与缓冲区 size class，不影响任何代码路径的选择。

### 5.1 boot（一次）

1. 读 `CPUID.0DH.0` / `0DH.1` / 逐组件，得到：
   `user_xcr0`（所有用户位）、`cmp_size`（压缩最大）、各组件大小/对齐。
   结果写进 **kernel `.bss` 的全局模板**（`g_fpu.xcr0` / `g_fpu.area_size` 等），
   这是 BSP 的唯一写者，之后对 AP 与用户态都只读。
2. `XCR0 = (CPUID.0DH.0:EAX) & FPU_MASK`，其中
   `FPU_MASK = bit0|bit1|bit2|bit5|bit6|bit7`（bits 5,6,7 仅在 CPUID 报支持时取）。
   `XSETBV` 前确认 `CR4.OSXSAVE=1`；`IA32_XSS = 0`；`CR4.PKE = 0`。
   实测收益：一台 CET 能力机若沿用固件/前 OS 留下的 `XSS=CET_U|CET_S`，
   `XSAVES` 会多算 40 B；置 0 后压缩区正好等于用户组件之和。
3. `CR0.MP=1 / EM=0 / NE=1`；`CR4.OSFXSR|OSXMMEXCPT`（**不置 `PKE`**，PKRU 已剪枝）；
   `TS` 交给切换逻辑。
4. 选保存方式：`XSAVES` → `XSAVEOPT` → `XSAVE`（存成函数指针或标志，不在热路径分支）。
   **没有 `FXSAVE` 分支**；缓冲区容量按所选格式取（压缩 `cmp_size` / 标准 `std_size`）。
5. 生成**初始模板**：`FNINIT` + `LDMXCSR(0x1F80)` + 用**运行时同一条**保存指令
   （`XSAVES` 或 `XSAVE`，模板用 `XSAVE` 也行）写进模板区。
   不要手写 512 B 的 FXSAVE 布局，让它由硬件生成。
6. 自检：`XGETBV(0) == FPU_MASK`，`CPUID.0DH.0:EBX` 与按剪枝掩码算出的标准尺寸一致
   （P2=832 / P3=2688），写进第一屏日志。
7. **AP 的加载方式（2026-12-08 拍板，最偷懒版）**：AP 不自己探测，
   直接读 BSP 写好的 `g_fpu.xcr0` → `XSETBV` → 断言
   `XGETBV(0) == g_fpu.xcr0`，并顺带断言
   `(CPUID.0DH.0:EAX & FPU_MASK) == g_fpu.xcr0`（同型号异构核的掩护）。
   顺序约束：模板必须在 `APs_bringup` 之前发布（release store），
   AP 侧在启动握手后读取（acquire），否则 AP 会读到 0。
   **用户态暂时沿用这个动态值**：不做 per-task `XCR0`（`u_ctx_t` 里也没有该字段）。

### 5.2 每任务字段

`u_ctx_t`（`src/include/Scheduler/task.h`）只保留三项：

```
fs_base     // TLS 基址（arch_prctl(ARCH_SET_FS)）
xsave_area  // 64 B 对齐；nullptr = 从未用过 FPU
xsave_size  // 该区容量（按全局档位；AMX 分层时才逐任务不同）
```

**不放 `xcr0_mask` / `cr4_mask` / `drs[8]` / `gs_base`**（2026-12-08 剪枝）：

- `XCR0`、`CR4` 是**每 CPU** 的控制寄存器，不是每任务状态；任务迁移时不会跟着走，
  存一份每任务副本只会制造「看起来保存了」的假象。`XCR0` 由 boot 一次定全局，
  `CR4` 固定位 boot 设好，SMAP 这类临时位用 `stac/clac` 原地开关。
- 用户 GS base 恒 0（不实现 `ARCH_SET_GS`），`swapgs` 只交换内核/用户 GS base。
- `DR` 在支持调试/断点之前无人写，`drs[8]` 是 64 B/任务的死重量。

「是否用过 FPU」不额外存标志位：切出时读 `CR0.TS` 即可判定（见 §5.3）。

### 5.3 切换策略：保存急切、恢复按需、分配懒

三条不变量：

- **I1** 某个任务的状态只可能在两处：它的内核区，或当前 CPU 的寄存器。
- **I2** 用过 FPU 的任务切出时，状态必须已经落到它的区（迁移安全）。
- **I3** 内核任何时刻 `CR0.TS=1`，除非正在运行一个已把状态装入寄存器的用户任务。

```
switch_in(t):
    if t.xstate_ptr != null:        # 以前用过 FPU
        XRSTOR(S) t.xstate_ptr
        CR0.TS = 0
    else:                           # 从未用过
        CR0.TS = 1                  # 第一条 FPU 指令再 #NM

switch_out(t):
    if CR0.TS == 0:                 # 这一片里 FPU 真被用过
        XSAVES t.xstate_ptr
    CR0.TS = 1                      # 无论存没存，切出即上绊线
```

**为什么不能像早期草案那样「owner 跟踪、切回来不 XRSTOR」**：
任务可能被唤醒到另一颗 CPU。留在本核寄存器里的状态对另一颗核不可见；
若等「下一个需要 FPU 的人先存旧的」，就会把陈旧寄存器写回同一个任务的区，
**覆盖掉它在另一颗核上的新状态**。所以「用过就存」才是迁移安全的最低成本实现。
（0.3 若 profiling 证明切换成本有意义，再考虑「切出位置可预知」时的延迟保存；
那需要调度器在 dequeue 时就知道下次落点，属于优化不属于地基。）

**为什么切入「有区就装」而不是一律靠 #NM**：
`#NM` 是一次异常（数百 cycles），`XRSTOR` 约 45 cycles。已经用过 FPU 的任务
大概率继续用，装比异常便宜；真正的懒只留给「从未用过」的任务。

**为什么切出无条件 `TS=1`**：
`TS` 不只是懒加载开关，还是**内核绊线**——内核线程或中断若意外执行 SSE，
会在 `#NM` 里立刻暴露成 panic，而不是静默改坏用户寄存器。
这是「能力最大化」必须配的安全网：用户态拿到了全部 xstate，内核就必须
证明自己一根 XMM 都没碰。

成本：

| 切换 | 代价 |
|---|---|
| 从未用过 FPU 的任务 ⇄ 任意 | 0（只切 `TS`） |
| 用过 FPU ⇄ 用过 FPU | `XSAVES` + `XRSTOR` ≈ 105 cyc |
| 用过 FPU → 从未用过 | `XSAVES` ≈ 60 cyc |
| 内核线程 ⇄ 内核线程 | 0 |

0.1 单用户线程：用户任务只在 exit / nanosleep 时切出，全程最多两次 `XSAVES`。

### 5.3.1 内核侧边界：运行时禁止，不借给 kthread

（2026-12-09 设计方拍板；硬约束落在宪法 §3.4.2）

- **`init.elf` 与 `kernel.elf` boot 模板生成允许 FPU**：前者单线程、无用户
  xstate；后者只在 `boot_probe_bsp()` 内短暂 `TS=0`，生成完立刻 `TS=1`。
- **调度器接管后禁止**：`TS` 恒 1，kthread / 中断 / panic 一律 GPR-only；
  ring0 `#NM` = `panic_v2`。**不提供 kthread RAII 借用接口。**
- 原因：`TS` 是每 CPU（不是每任务）；用户 xstate 可能正在寄存器里；guard
  区必须关中断 + 关抢占；内核 SIMD 收益接近 0。要开必须走调度器级 WP，
  不能在局部 guard 里私开（详见宪法 §3.4.2）。
- **状态位置只有两处**：`u_ctx_t::xsave_area` 或当前 CPU 寄存器。
  `gs_complex_t` **不持有** per-CPU FPU 画布——原 `fpu_area[8192]` 已删除：
  8 KiB 对 AVX-512 压缩区（2432 B）过大，对 AMX（TILEDATA 单组件 8192 B）
  又不足，且与每任务 slab 方案职责冲突。

### 5.4 `#NM` 处理

- **先看 CS**：ring0 的 `#NM` 只有一个含义——内核代码碰了 FPU → `panic_v2`。
  这条断言是 I3 绊线的落点，也是"能力最大化"下唯一能守住内核纯净的硬检查
  （宪法 §3.4.2）。
- ring3：
  - 有区 → `XRSTOR`；
  - 无区 → 分配（size class = `cmp_size`）→ 从模板 `memcpy` → `XRSTOR`；
  - 清 `TS`，`iret` 重试被中断的那条指令。
- 若 `IA32_XFD_ERR` 非 0：那是 AMX 未授权，不是懒分配 → 走权限/斩杀路径
  （本代不开 AMX，只留判据）。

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
- 任务退出：**先把整区清零**（`__builtin_memset`，这是裸字节区，不是对象），
  再回 slab；重新分配时仍从模板重灌，不信任旧内容。
  退出不是高频路径，清零成本可忽略；它挡的是「残留 state 被调试/转储捞走」
  这类与泄漏有关的问题，不只是正确性。
- 内核线程不分配，也不借用（无 RAII / 临时 `TS=0` 通道）；`u_ctx_t` 的
  `xcr0_mask/fs_base/xsave_area` 字段直接启用（已有）。

### 5.7 能力最大化配套的两条守卫

1. **内核不得出现向量指令**（硬门禁）：`kernel.elf` 反汇编中不允许出现
   `xmm/ymm/zmm/k` 寄存器操作数。`-mgeneral-regs-only` 是编译期约束，
   反汇编扫描是**结果期**约束——它能抓到"某个模块漏了选项"或"链接进来的
   libgcc 特化"这类编译期管不到的情况。加进 CI，失败即红。
   - 放行集合只有 boot 期生成初始模板的 `FNINIT` / `LDMXCSR` / `XSAVES`，
     在单线程、`TS=0` 下执行一次；`init.elf` 不在本门禁范围内，其 FPU 许可
     见宪法 §1.3 / §3.4.2。除这两处之外，内核任何形式的向量寄存器使用
     （含 kthread 局部 guard）一律红。
2. **`XCR0` 每核一致**：迁移要求所有 CPU 的 `XCR0` 相同。boot 每核各设一次，
   并断言 `XGETBV(0) == FPU_MASK`；不一致就是 bug，不是性能问题。

### 5.8 CR0 / CR4 基线（`processor_baseline.inc`）

BSP 与 AP 共用一份宏，读-改-写（不写常量，保留本文件不拥有的位，例如
`CR4.FRED` bit32）。实测值：`CR0=0x80050033`、`CR4=0x3606e8`（KVM/MTL，
SMEP/SMAP 开、FSGSBASE 关；关闭前为 `0x3706e8`）。

| 寄存器 | 置 1 | 清 0 | 理由 |
|---|---|---|---|
| CR0 | PE MP NE WP AM PG | EM TS | 有 FPU；内核也受只读页约束；`TS` 由切换逻辑按任务管理 |
| CR4 | DE PAE MCE PGE OSFXSR OSXMMEXCPT PCIDE OSXSAVE **SMEP SMAP** | PSE PCE UMIP LA57 **FSGSBASE** PKE | SSE/xstate 可用；内核不许执行/访问用户页 |

**FSGSBASE 为什么关（2026-12-09 设计方拍板）**：`GS_complex.h::get_gs_base()` 与
`scheduler/yield.asm` 原用 `rdgsbase`，所以历史上这个位被迫打开——代价是用户态也能
`WRFSBASE` 静默改 base。现在两处都改成 `RDMSR IA32_GS_BASE`（读的是同一架构状态），
于是可以统一关闭：用户态写 FS/GS base 只剩 `arch_prctl` 一条内核校验过的路径
（低频操作，不差这一次 syscall），并且只接受低规范半区地址。
谁要重开，必须同时把内核读 base 改回 `RDGSBASE`，不能只改 CR4。

> **SDM 口径（容易被二手资料带偏，这里写死）**：`CR4.FSGSBASE` **不是**
> "只允许 CPL3"的开关。Vol 3A 2-19 只写"Enables the instructions
> RDFSBASE/RDGSBASE/WRFSBASE/WRGSBASE"；Vol 2B 4-543 的 64 位 #UD 条件
> 只有三条——LOCK 前缀、`CR4.FSGSBASE=0`、`CPUID.7.0:EBX[0]=0`，**没有 CPL**。
> 也就是说 CPL0 执行这四条同样受该位约束。"用户态可用"是这个位存在的
> *动机*（CPL0 本来就能走 `RDMSR/WRMSR IA32_FS_BASE`），不是它的语义边界。
> 推论：要禁掉用户态 `WRFSBASE`，正确做法是先把内核读 base 的路径改成 `RDMSR`，
> 再清这个位；只清位不改内核会立刻 `#UD`（2026-12-08 KVM 实测，
> `RIP=0xffff8000000287a3`）。

**开启 SMEP/SMAP 暴露出的真实 bug（已修）**：`init/kernel_mmu.cpp` 的
**2MB / 1GB 叶子**把 U/S 位硬编码为 1（user），只有 4KB 叶子按
`acc.is_kernel` 计算。`.text` 正好 2MB 对齐、`.bss` 12MB，都走大页 ⇒
内核代码/数据在页表里是「用户可访问」。SMEP 一开，取指立刻 `#PF`
（`err=0x11`，`RIP=CR2=0xffff8000000153e3`）；SMAP 一开，写 `.bss`
立刻 `#PF`（`err=0x3`，`CR2=0xffff800000866860`）。两处叶子已改为
`!acc.is_kernel`。这不是「SMEP 太严」，是页表权限本来就错了。

---

## 6. 时空预算

| 场景 | P2（AVX 档） | P3（AVX-512 档） |
|---|---|---|
| 整个生命周期不用 FPU | 0 B / 0 cyc | 0 B / 0 cyc |
| 内核线程之间切换 | 0 B / 0 cyc | 0 B / 0 cyc |
| 首次使用 FPU（分配 + 模板） | 832 B / 一次 `#NM` | 2432 B / 一次 `#NM` |
| 用过 FPU 的任务切出 | 0 / ~60 cyc | 0 / ~55 cyc |
| 切回用过 FPU 的任务 | 0 / ~45 cyc | 0 / ~45 cyc |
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
`dev_tools/spdb/README.md` 固化，不再重复。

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
3. ~~`XSAVES` vs `XSAVEOPT` 优先级~~ —— 已拍板：**有 `XSAVES` 就用 `XSAVES`**，
   不做「按状态大小分流」。`XSAVEOPT` 只作为无 `XSAVES` 时的兜底（如 TCG）。
4. ~~懒分配时机~~ —— 已拍板：**首次 `#NM`**。不做 ELF 浮点段预判：
   预判要解析段表、仍可能误判（库函数里才出现浮点），异常只付一次。
5. ~~退出后是否清零~~ —— 已拍板：**清零**。exit 不是高频路径（0.1 单进程），
   挡的是「残留 state 被调试/转储捞走」，模板重灌只保证正确性、不保证保密。
6. ~~FPU 异常策略~~ —— 已拍板：**斩杀**。0.1 无信号投递；`#MF`/`#XM` 走
   `user_fault_kill`，`termination` 记向量，纪律与 `#PF` 斩杀一致。
7. ~~SMP 的 `XCR0` 一致性~~ —— 已拍板（最偷懒版）：boot 探测完写 kernel `.bss`
   的全局 `xcr0` 模板；AP 直接 `XSETBV` 该模板再断言 `XGETBV(0)` 与
   `CPUID.0D.0 & FPU_MASK` 都等于它。用户态暂时沿用该动态值，不做 per-task `XCR0`。
