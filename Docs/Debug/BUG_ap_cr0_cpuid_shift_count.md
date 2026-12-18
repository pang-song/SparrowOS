# BUG：AP 引导把 `CPUID.0B.01.EAX`（SHIFT_COUNT）写进 CR0 —— 拓扑位宽奇偶埋雷

> 状态：**已修复**（kernel `eea38a6` 修 CR0；`99bce11` 更正注释里的实测数值）
> 发现：2026-11-03 LpVice（Dell Vostro 3400 / i5-1135G7 / 4C8T / Tiger Lake）首次实机启动
> 证据：8.3 GB 全量内存转储 + `SMP=4` 确定性复现（见 §5）
> 关联：`Docs/Debug/BUG_ap_bringup_iret_race.md`（另一条 AP 竞态，**不是**同一问题）、
> `real_mechain_test/logs/2026-11-04_vmcore_analysis.md`（转储取证全文）、
> `real_mechain_test/docs/03_ops_lessons.md` #22
> 分级：`[已证]` / `[待查]` / `[已否]`（项目惯例）

---

## 0. 一句话

AP 引导段用 `CPUID.(EAX=0B,ECX=1)` 的 EAX（**SHIFT_COUNT**，一个"右移几位"的位宽量）
整值写进 `CR0`。而这个值的 **bit0 恰好是 `CR0.PE`**。位宽为偶数时 `PE` 被清零，
随后置 `PG` 触发 `#GP(0)`，AP 永远进不了长模式。

**奇偶决定生死**：LpVice 实测 **4（偶）** ⇒ 必死；PSLaptop 实测 **7**、QEMU `-smp 6` 实测 **3**
（奇）⇒ 恰好活着。这就是"以前怎么都测不出来"的全部原因 —— 不是覆盖率，是参数抽签。

---

## 1. SDM 里那个 EAX 到底是什么

> 手册：`325462-091-sdm-vol-1-2abcd-3abcd-4-v2.pdf`（Combined Volumes 1/2A/2B/2C/2D/3A/3B/3C/3D/4，Rev.091，2026-04）
> 字段定义在 **Vol.1 Ch.21 "PROCESSOR IDENTIFICATION AND FEATURE DETERMINATION"**，
> 条目 `CPUID.0BH — Extended Topology`，**Table 21-31**（p.21-39）；
> 拓扑叠加算法在 **Vol.3A §11.9.2 "Hierarchical Mapping of CPUID Extended Topology Leaf"**（p.11-37）。

### 1.1 字段原文（Table 21-31）

| 寄存器 | 字段 | SDM 原文（摘） |
|---|---|---|
| `EAX[4:0]` | `SHIFT_COUNT` | "The number of bits that the x2APIC ID must be shifted to the right to address instances of the **next higher-scoped domain**." |
| `EAX[31:5]` | Reserved | — |
| `EBX[15:0]` | `NEXT_LEVEL_NUM_LP` | "The number of logical processors across all instances of this domain within the next higher-scoped domain … **software must not use this field to enumerate processor topology**." |
| `ECX[7:0]` | `LEVEL_NUM` | 输入 sub-leaf 索引 |
| `ECX[15:8]` | `DOMAIN_TYPE` | 0=Invalid，1=Logical Processor，2=Core，3-255 reserved（Table 21-32） |
| `EDX[31:0]` | `X2APIC_ID` | 本逻辑处理器的 x2APIC ID |

sub-leaf 0 = **Logical Processor** 域（SMT 层），sub-leaf 1 = **Core** 域，
再往上依次是 module/tile/die…，直到 `EBX[15:0] == 0` 表示枚举结束。

### 1.2 「0 是合法值」—— SDM 自己写明了

Table 21-31 对 `SHIFT_COUNT` 还有一句：

> "When logical processor is not supported by the processor, the value of this field at the
> Logical Processor domain sub-leaf may be returned as **either 0** (no allocated bits in the
> x2APIC ID) **or 1** (one allocated bit in the x2APIC ID); software should plan accordingly."

Vol.3A §11.9.2 的 Example 11-16 更是直接把它当循环判据：

> ```c
> if (EAX[4:0] != 0) // A Shift Value of 0 indicates this domain does not exist.
>                    // (Such as no SMT_ID, which is required entry at sub-leaf 0.)
> ```

也就是说：**`0` 是这条字段的正常取值**（单线程核、或该域不存在），
`SHIFT_COUNT` 从来就**没有**"bit0 恒为 1"的保证 —— 恰恰相反，0 是最常见的偶数。

### 1.3 它是「累计位宽」，不是「每核线程数」

Example 11-17：

> ```c
> for (m = 0; m < N; m++) { cumulative_width[m] = CPUID.0BH.m:EAX[4:0]; }
> BitWidth[0] = cumulative_width[0];
> for (m = 1; m < N; m++) { BitWidth[m] = cumulative_width[m] - cumulative_width[m-1]; }
> ```

所以 `0B.01.EAX` 的语义是「要把 x2APIC ID 右移多少位才能切出 package 号」，
即**下两层的累计位宽**。它只要"够用"就行：任何 ≥ ⌈log2(封装内逻辑处理器数)⌉ 的右移
都能得到唯一的 package ID，硬件**允许多给几位余量**。

> 常见的误读：「4C8T 就是每核 2 线程，所以 EAX=1」—— 那是 sub-leaf **0** 的值（本例=1）；
> sub-leaf **1** 是累计到 package 的位宽。本机实测 `0B.01.EAX = 4`、`EBX = 8`
> （`log2(8)=3`），**两者并不自洽**，说明 EAX 是独立上报的位宽量，不能反推。
> PSLaptop（Ultra 7 155H，22 逻辑核）就更离谱：`EAX = 7`、`EBX = 22`。

### 1.4 CR0 的位布局（为什么偶数会致命）

```
CR0: 31    30    29    16   5   4   3   2   1   0
     PG    CD    NW    WP  NE  ET  TS  EM  MP  PE
```

- `PE`（bit0）= 保护模式使能；`PG`（bit31）= 分页使能。
- SDM：**置 `PG` 时必须 `PE=1`**，否则 `#GP(0)`。
- `SHIFT_COUNT` 与 CR0 的任何一位都**没有任何架构关系**。把它整值写进 CR0，
  等于随机改写 PE/MP/EM/TS/ET/NE/WP/AM 的一组位。

即便位宽是奇数（PE 侥幸保住），也会连带污染其它位（见 §3.4 的 `EM` 副作用）。

---

## 2. 爆炸链条（代码判据）

```
AP 收到 SIPI
  └─ .ap_start (16-bit)          : 置 PE=1 进保护模式                      ✔
      └─ .ap_start_pe (32-bit)   : cpuid(0B,1) → EAX = SHIFT_COUNT
                                    mov cr0, eax        ← 整值覆盖 CR0
      └─ 置 PG 前又 or (1<<31)   : PE=0 & PG=1 ⇒ #GP(0)                    ✘
  └─ AP 死在引导段，永远不会进 ap_init / 长模式
        └─ APs_bringup: longmode checkpoint 超时 → return fatal（静默）
              └─ kinit: 只打一行 "...Failed maybe code bug"，继续跑
                    └─ create_first_kthread 向死核发 IPI，100 ms 无人消费
                          └─ panic_v2(kurd = 0xd00000003000003f) → 全量转储
```

这是典型的**二次伤害**：真正的根因（引导段）被三处静默吞掉，最终以
"AP start failed / IPI 超时"的假象收场（处置策略是否 fail-closed 见 §6.1）。

---

## 3. 为什么 TCG / KVM / PSLaptop 实体机都没测出来

### 3.1 前提：只有 AP 走这段代码

`.ap_start_pe` 位于 `SECTION .ap_bootstrap_text`，只有被 SIPI 唤醒的 AP 会执行；
BSP 走 `.kernel_Init` 完全不同的路径。所以 **BSP 一切正常**，系统能起、
init 能落盘、甚至一半的 CPU 能用 —— bug 只在"多核到岗"这一步显形。

### 3.2 实测：同一条 CPUID，四处答案不同

探针 = 直接执行 `CPUID.(EAX=0B,ECX=1)` 读原值（脚本见 §5.3），
两端口径完全一致（Linux 静态二进制 / 实模式 boot sector）。

| # | 环境 | 拓扑 | `0B.01 EAX` | bit0=PE | 后果 |
|---|---|---|---|---|---|
| 1 | **LpVice 真机**（i5-1135G7, TGL） | 4C/8T | **4** | 0 | **AP 掉实模式 → panic + 8.3 GB 转储** |
| 2 | PSLaptop 真机（Ultra 7 155H, MTL） | 6P+8E+2LPE = 16C/22T | **7** | 1 | CR0←7，PE 保住 → 正常 |
| 3 | VMtest.sh **Debug**（`-cpu max,+x2apic`） | `-smp 6`（6 socket×1C×1T） | **3** | 1 | 正常 |
| 4 | VMtest.sh **Release**（KVM `-cpu host`） | `-smp 6` | **3** | 1 | 正常（**不透传宿主的 7**） |
| 5 | tcg-trace 默认 | `-smp 6` | **3** | 1 | 正常 |
| 6 | tcg-trace | `-smp 8,sockets=1,cores=4,threads=2` | **3** | 1 | 正常 |
| 7 | tcg-trace | `-smp 2` | **1** | 1 | 正常 |
| 8 | tcg-trace | **`-smp 4`** | **2** | **0** | **确定性 PANIC（与 #1 同一遗言）** |

### 3.3 为什么 QEMU 那几行是 1/2/3

QEMU 的拓扑叶按 `-smp` **现算**，实测规律 ≈ `ceil(log2(cpus))`：

| `-smp` | 2 | 4 | 6 | 8 (=1skt/4core/2thr) |
|---|---|---|---|---|
| `0B.01 EAX` | 1 | 2 | 3 | 3 |

- **TCG**（`-cpu max`）：直接吃这套算式；
- **KVM**（`-cpu host`）：QEMU 仍会按 `-smp` **重写** 0B/1F 拓扑叶，
  **不会**把宿主真实的 7 透传进 guest —— 这就是为什么"KVM 也测不出来"。

### 3.4 PSLaptop 的"绿"是纯运气（顺带一颗二级雷）

MTL 上报 7 = `0b111` ⇒ `CR0 ← PE|MP|EM`：

- `PE=1` ⇒ 不炸（这条 bug 被掩盖）；
- 但 **`EM(bit2)=1`** ⇒ `CR0.EM` 会让 x87/SSE 指令走"协处理器不存在"路径（`#UD`/`#NM`）。
  后续 `.ap_start_64` 只 `or` 了 `NE` 与 `WP`，**没有清 EM**，
  于是 AP 是带着 `EM=1` 进长模式的。目前内核 `-mgeneral-regs-only`（无 SSE），
  所以没暴露；一旦 AP 上要用向量寄存器，这就是第二颗雷。

修复后 CR0 只 `or PE`，不再产生任何副作用位。

### 3.5 结论（可复用的工程教训）

1. **换机器 = 换 CPUID 答案。** 同一份 `kernel.elf` 在 A 机到 kshell、在 B 机必 panic，
   完全正常 —— 因为判据是这条位宽量的奇偶，与"核数多少 / 机器强弱 / 开没开 SMT"无关。
2. **"在别的机器上跑通过"不构成证据**，只能说明那条路径**在那台机器的参数下**没被触发。
3. **CI 的默认拓扑是抽签结果**：`-smp 6` 恰好是奇数（3），把 bug 掩盖了整整九个月
   （`b1f709a`，2026-01-25 引入）。要证伪必须在**会踩中的参数**上跑（`SMP=4`）。

---

## 4. 代码：修复前 / 修复后

### 4.1 修复前（`git show eea38a6^:src/arch/x86_64/boot/kernel_entry.asm`）

```asm
 86  AP_realmode_start:
 87  .ap_start:
 88  align 0x1000
 89  bits 16
 90  cli
 91      mov eax, [assigned_processor_id]
 92      mov [realmode_enter_checkpoint+check_point.success_word], eax
 93
 94      ; 加载GDT
 95      lgdt [gdt_descriptor]
 96      ; 设置CR0寄存器，启用保护模式
 97      mov eax, cr0
 98      or eax, 1                           ; Set PE (Protection Enable) bit
 99
100      mov cr0, eax
101
102      ; 长跳转到保护模式代码段
103      jmp 0x8:.ap_start_pe                ; 使用代码段选择子0x08 (代码段在GDT中的偏移)
104
105  .ap_start_pe:
106  bits 32
107      ; 设置数据段寄存器
108      mov ax, 0x10                        ; 数据段选择子0x10 (数据段在GDT中的偏移)
109      mov ds, ax
110      mov es, ax
111      mov fs, ax
112      mov gs, ax
113      mov ss, ax
114      mov esp, init_stack_end
115      mov eax, 0xB                        ; ← 想读 x2APIC id（EDX）
116      mov ecx, 1                          ;   sub-leaf 1 = Core 域
117      cpuid                               ;   EAX := SHIFT_COUNT（本次 4）
118      mov [pemode_enter_checkpoint+check_point.success_word], edx
119      lidt [idt_descriptor_pe]
120      mov cr0, eax                        ; ← ★ BUG：CR0 := 4 ⇒ PE=0
121      mov eax, cr4
122      or eax, 1<<5
123      and eax, ~(((1 << 12)))
124      and eax, ~(((1 << 4)))
125      mov cr4, eax
126      mov eax, [assigned_cr3]
127      mov cr3, eax
128      mov ecx, 0xC0000080
129      rdmsr
130      or eax, (1<<11)|(1<<8)|1
131      wrmsr
132      mov eax, cr0                        ; 此时读回的还是 PE=0 的 CR0
133      or eax, (1<<31)                     ; 置 PG
134      mov cr0, eax                        ; ← ★ #GP(0)：PG=1 而 PE=0
135      jmp 0x18:.ap_start_64
136  ; 32个中断处理例程
137
138  .ap_start_64:
139  bits 64
```

要点：

- 第 100 行 `mov cr0, eax`（16 位段）是**正确**的：先读 CR0 再 `or PE`；
  第 120 行把同样的套路写坏了 —— 它没有重新读 CR0，而是直接吃了 117 行 cpuid 的 EAX。
- 118 行 `...success_word, edx` 用的却是**同一条 cpuid 的 EDX**（x2APIC id），
  说明这 4 行的本意就是「取本核 id」，根本没打算动 CR0。
- 缺陷自 `b1f709a`（2026-01-25，`src/kernel_entry.asm`）起就存在，
  **不是本轮回归**，属长期潜伏。

### 4.2 修复后（HEAD，`src/arch/x86_64/boot/kernel_entry.asm`）

```asm
105  .ap_start_pe:
106  bits 32
107      ; 设置数据段寄存器
108      mov ax, 0x10
109      mov ds, ax
110      mov es, ax
111      mov fs, ax
112      mov gs, ax
113      mov ss, ax
114      mov esp, init_stack_end
115      mov eax, 0xB                        ; 只用来读 EDX（x2APIC id）
116      mov ecx, 1
117      cpuid
118      mov [pemode_enter_checkpoint+check_point.success_word], edx
119      lidt [idt_descriptor_pe]
120      ; ── CR0 必须重新读，不能沿用上面的 cpuid 结果 ─────────────────────
121      ; CPUID.0B.01 的 EAX 是 SHIFT_COUNT（把 x2APIC ID 右移到 package 的位数，
122      ; SDM Vol.1 Ch.21 Table 21-31），与 CR0 无任何关系；它的 bit0 恰是 CR0.PE。
123      ; 实测：LpVice i5-1135G7(4C8T)=4（偶）→ PE 被清；
124      ;       PSLaptop Ultra7-155H(22T)=7、QEMU -smp 6=3（奇）→ 侥幸保住 PE。
125      ; 随后 :134 置 PG 时 PE=0 且 PG=1 → #GP(0)，AP 永远进不了长模式。
126      ; （2026-11-03 LpVice 取证：AP 栈实模式异常帧 IP=0x407b 正落在置 PG 的那条
127      ;   mov cr0 上；详见 Docs/Debug/BUG_ap_cr0_cpuid_shift_count.md）
128      mov eax, cr0
129      or eax, 1                           ; 保住/重置 PE，别让 cpuid 的 EAX 生效
130      mov cr0, eax
131      mov eax, cr4
132      or eax, 1<<5
133      and eax, ~(((1 << 12)))
134      and eax, ~(((1 << 4)))
135      mov cr4, eax
136      mov eax, [assigned_cr3]
137      mov cr3, eax
138      mov ecx, 0xC0000080
139      rdmsr
140      or eax, (1<<11)|(1<<8)|1
141      wrmsr
142      mov eax, cr0
143      or eax, (1<<31)
144      mov cr0, eax                        ; PE=1 & PG=1 ⇒ 合法
145      jmp 0x18:.ap_start_64
```

### 4.3 补丁（`eea38a6`）

```diff
@@ -117,6 +117,15 @@ bits 32
     cpuid
     mov [pemode_enter_checkpoint+check_point.success_word], edx
     lidt [idt_descriptor_pe]
+    ; ── CR0 必须重新读，不能沿用上面的 cpuid 结果 ─────────────────────
+    ; （注释：SHIFT_COUNT 与 CR0 无关、bit0 恰是 PE、实测值 4/7/3、#GP 落点）
+    mov eax, cr0
+    or eax, 1                           ; 保住/重置 PE，别让 cpuid 的 EAX 生效
     mov cr0, eax
     mov eax, cr4
```

**修法的选择**：不是"删掉这行"，而是"重新读 CR0 再 `or PE`"。
理由：`cpuid` 之后 CR0 的真实值必须保留（`CD/NW` 缓存控制、`EM` 状态等），
用常量写死（`mov eax,1`）会把 BSP 已经设定的位再次冲掉。

### 4.4 反汇编对照（`objdump -d --section=.ap_bootstrap_text kernel.elf`）

修复前（`eea38a6^` 构建，与 vmcore 同构）：

```
403a: 0f a2                 cpuid
403c: 89 15 10 60 00 00     mov %edx,0x6010(%rip)     # checkpoint
4042: 0f 01 1d d8 62 00 00  lidt
4049: 0f 22 c0              mov %rax,%cr0             ← ★ 吃 cpuid 的 EAX
...
4073: 0f 20 c0              mov %cr0,%rax
4076: 0d 00 00 00 80        or  $0x80000000,%eax      # PG
407b: 0f 22 c0              mov %rax,%cr0             ← ★ PE=0 & PG=1 ⇒ #GP
```

修复后：

```
403a: 0f a2                 cpuid
403c: 89 15 10 60 00 00     mov %edx,0x6010(%rip)
4042: 0f 01 1d d8 62 00 00  lidt
4049: 0f 20 c0              mov %cr0,%rax             ← ★ 重新读 CR0
404c: 83 c8 01              or  $0x1,%eax             # PE
404f: 0f 22 c0              mov %rax,%cr0
```

### 4.5 vmcore 里的对照（8.3 GB 转储，PA/偏移见取证报告 §7）

| 项 | 值 | 含义 |
|---|---|---|
| AP 初始栈 `PA 0x0000affa` | `7b 40 08 00 86 00`（IP `0x407b`, CS `0x0008`, FLAGS `0x0086`） | 实模式异常帧，**正好落在修复前的置 PG 指令** |
| `pemode_enter_checkpoint`（PA `0x00006010`） | `sw=2, flags=3, exc=5` | 进过保护模式、发生了 #GP |
| `longmode_enter_checkpoint` | 全 0 | 从未进长模式 |
| `g_wake_send_tsc[1..7]` | 只有 `[1]` 非 0 | 只给 pid1 发过 SIPI（后续全停） |
| bbs `will` | `create_first_kthread: AP start failed kurd=0xd00000003000003f` | 最终遗言（不是根因） |

---

## 5. 判据与回归入口

### 5.1 唯一判据

```
CPUID.(EAX=0B,ECX=1).EAX & 1  == 0   ⇒ 这条 bug 必然触发（AP 必死）
CPUID.(EAX=0B,ECX=1).EAX & 1  == 1   ⇒ 这条 bug 被掩盖（AP 侥幸活）
```

### 5.2 TCG 回归：`SMP=4`（确定性）+ `SMP=6`（对照）

```sh
cd kernel
SMP=4 dev_tools/tcg-trace/tcg-trace.sh --stop-on '##KSH_READY##'   # 期望 KSHELL
SMP=6 dev_tools/tcg-trace/tcg-trace.sh --stop-on '##KSH_READY##'   # 期望 KSHELL（对照）
```

2026-11-04 实测（修复前代码 `git show eea38a6^` 构建）：

| 命令 | 结果 | 遗言 |
|---|---|---|
| `SMP=4` 修复前 | `RESULT=PANIC`（TIMEOUT 90s） | `will: create_first_kthread: AP start failed kurd=0xd00000003000003f`，`logical_cpus=4`，`whistle_x2apic_id=0` —— 与 LpVice 转储**一字不差** |
| `SMP=4` 修复后 | `RESULT=KSHELL`（6 s） | — |
| `SMP=6` / `SMP=2` 修复后 | `RESULT=KSHELL` | — |

> ⚠️ 只跑默认 `-smp 6` 的"绿"**不能**说明 AP 引导正常（EAX=3，奇）。

### 5.3 探针（可复现，已入库）

```sh
# 真机（静态二进制，任意 Linux 发行版可跑）
gcc -O1 -static -o probe real_mechain_test/scripts/cpuid_topology_probe.c
scp probe <host>:/tmp/ && ssh <host> /tmp/probe

# QEMU（不需要 guest OS：实模式 boot sector 直接打 COM1）
nasm -f bin real_mechain_test/scripts/cpuid_topology_probe16.asm -o probe16.img
qemu-system-x86_64 -display none -serial stdio -no-reboot \
    -cpu max,+x2apic -smp 4 -drive format=raw,file=probe16.img
```

输出示例（LpVice）：

```
max basic leaf = 0x0000001b
leaf 0xB (extended topology):
  CPUID.0000000b.00  EAX=00000001  EBX=00000002  ECX=00000100  EDX=00000000  EAX&1=1  type=1
  CPUID.0000000b.01  EAX=00000004  EBX=00000008  ECX=00000201  EDX=00000000  EAX&1=0  type=2   ← 死因
```

---

## 6. 遗留 / 未定位

### 6.1 失败处置策略（待设计方裁定）

`APs_bringup.cpp:372-376` 超时后 `return fatal`（不打印、不 halt），
`kinit.cpp:263-266` 只打一行继续跑，直到 `fly_ipi_send` 超时才 panic。
本次教训：**这条"degraded 继续"把"引导段掉实模式"伪装成了"IPI 没响应"**，
让取证多绕了一大圈。要么 fail-closed（第一现场 panic），要么真降级
（`logical_processor_count=1` 并跳过 AP），不要留"半 SMP"状态。

### 6.2 `[待查]` 一条不稳定性

修复前曾用 `-smp 8,sockets=1,cores=4,threads=2` 跑出过 `AP #PF in kernel_context`
（AP 已进长模式，与该 CR0 bug 的死法不同）。同拓扑实测 `EAX=3`（奇，不触发），
**修复前重跑同拓扑为 KSHELL** ⇒ 属另一条未定位的不稳定现象，勿与本 bug 混为一谈。

### 6.3 `EM` 副作用（§3.4）

"奇数"机器上 AP 会带着 `CR0.EM=1` 进长模式。当前靠 `-mgeneral-regs-only` 兜住；
一旦 AP 侧要用 SSE/AVX，需先显式清 `CR0.EM`（或确认 init 已清、且此处不再污染）。

---

## 7. 参考

| 项 | 位置 |
|---|---|
| SDM 字段定义 | `325462-091-sdm-vol-1-2abcd-3abcd-4-v2.pdf` Vol.1 Ch.21 `CPUID.0BH` Table 21-31/21-32（p.21-39/21-40） |
| SDM 拓扑叠加算法 | 同上 Vol.3A §11.9.2，Example 11-16 / 11-17（p.11-37） |
| SDM 1FH（hybrid 首选） | 同上 Vol.1 Table 21-70（p.21-71） |
| 修复提交 | kernel `eea38a6`（修 CR0）；注释数值更正 `99bce11`（改注释，无行为变化） |
| 转储取证全文 | `real_mechain_test/logs/2026-11-04_vmcore_analysis.md` |
| 实机实验记录 | `real_mechain_test/logs/2026-11-04_lpvice_run1.md` |
| 回归约定 | `Docs/KERNEL_REFERENCE.md` §五「TCG 拓扑回归」 |
| 跨机器教训 | `real_mechain_test/docs/03_ops_lessons.md` #22 |
