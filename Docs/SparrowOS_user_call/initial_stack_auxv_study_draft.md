# 用户进程初始栈与 auxv — 研究草案

> 草案 — 2026-12-09。**这是调研/教学文档，不是契约。** 未过编译 / 未过测试 / 未冷却，
> 设计方一句话即可覆盖。决策上下文进 git log。
>
> 定位：回答「用户程序启动瞬间，栈上到底应该放什么、按什么顺序、谁读它」，
> 并把结论映射到 SparrowOS 现有的 `process_map_stack` / `ummu_interval_t` / 懒分配之上。
>
> 关联：
> - `Docs/SparrowOS_user_call/linux_static_exec_load_study_draft.md` §4.9 / §4.10（已有初探）
> - `Docs/SparrowOS_user_call/libc_capability_0_1_draft.md` §4（0.1 缺口清单）
> - `Docs/SparrowOS_user_call/user_elf_abi_v0.0.0_draft.md`（ELF 加载约束）
> - 外部：System V AMD64 psABI；Linux `fs/binfmt_elf.c:create_elf_tables`；
>   musl `crt/x86_64/crt1.s`、`src/env/__libc_start_main.c`、`src/env/__init_tls.c`、
>   `src/env/__init_ssp.c`；glibc `sysdeps/x86_64/start.S`、`csu/libc-start.c`

---

## 0. 一句话

执行 `execve` 的进程拿到控制权时，内核**只给了它两样东西**：一组寄存器 + 一块栈。
寄存器里没有「参数个数」，也没有「我是谁」——所有这些信息必须按固定格式**预先摆在栈上**，
由用户态启动代码（`_start`）自己读。这块被摆好的栈，就是「初始栈」（initial stack / arg block），
里面装的元数据就是 `argc / argv / envp / auxv`。

SparrowOS 现在只做了「栈这块内存从哪来」（VMA + 懒分配），**没有往里摆任何东西**。
所以它只能跑「不读栈」的手写 `_start`；一旦跑真 libc 程序就会在 `__init_tls` 里死，
且现场离根因很远。

---

## 1. 为什么需要它：内核与用户的唯一信息通道

`execve` 之后内核不能「调用」用户函数，只能设置 rip/rsp 然后 iret。所以：

```
内核知道的：入口地址、程序头在哪、页大小、UID、随机种子……
用户态需要的：同样这些
中间没有函数调用，没有共享内存，只有栈。
```

寄存器被 ABI 严格约束（见 §2），不能随便拿来传业务数据；栈是**唯一可扩展**的通道。
这就是为什么初始栈的布局是 ABI 的一部分，而不是实现细节。

### 1.1 启动的因果链

```
creat_user_process()
  → ELF 段映射（PT_LOAD 的 VMA，PTE 留空）
  → 栈 VMA（8 MiB，PTE 留空）
  → 【缺失】在栈顶写入 argc/argv/envp/auxv，返回新 rsp
  → user_task_init(entry, rsp) → ring3
      → _start: 读 [rsp] = argc, rsp+8 = argv, 扫到 envp, 再扫到 auxv
      → __libc_start_main → __init_libc(envp, auxv)
                            → __init_tls   （要 AT_PHDR/AT_PHENT/AT_PHNUM）
                            → __init_ssp   （要 AT_RANDOM）
      → main() → exit()
```

---

## 2. 入口寄存器与 CPU 状态契约

### 2.1 psABI 规定（AMD64 System V）

| 项 | 约定 |
|---|---|
| `%rsp` | 指向 `argc` 所在字；**16 字节对齐** |
| `%rdx` | 动态链接时 = 传给 `atexit` 的 `rtld_fini`；**静态 exec 时内核置 0** |
| `%rbp` | ABI 未规定（musl 的 `_start` 会主动清零） |
| 其余 GPR | ABI 未规定；Linux 通过 `ELF_PLAT_INIT` 全部清 0 |
| `%rflags` | `DF=0`（串操作正方向）、`IF=1`；Linux 用 `0x202` |
| x87 / SSE | 默认状态：x87 CW = `0x037F`，MXCSR = `0x1F80` |
| 段寄存器 | CS/SS 指向 ring3 代码/数据段；FS/GS base 无要求（见 TLS 文档） |

> 注意：ABI 只保证「在 `call` 指令处 rsp 16 对齐」。`_start` 里 `pop argc`
> 会让 rsp 偏移 8，所以 glibc/musl 的 `_start` 都会再 `and $-16, %rsp` 做防御。
> 内核仍然应该把初始 rsp 摆成 16 对齐。

### 2.2 SparrowOS 现状（代码锚点）

- `src/scheduler/user_task.cpp:63-73`：`__builtin_memset(&u->xtd_ctx, 0, ...)` 已把所有 GPR 清零
  （等价 `ELF_PLAT_INIT`），`rflags = INIT_DEFAULT_RFLAGS = 0x202`
  （`src/include/Scheduler/scheduler_types.h:187`）。
- `src/scheduler/user_task.cpp:72`：`iret.rsp = stack_top`，**目前就是唯一的栈约定**。
- `src/user/process_map.cpp:325`：`*stack_top = vbase + USER_STACK_SZ - 16`，
  即「8 MiB VMA 顶端再退 16 字节」，栈上是零页。

结论：寄存器侧已经符合 ABI，**缺的只有栈内容**。

---

## 3. 内存布局

### 3.1 总体图（低地址在下）

```
        高地址（栈 VMA 顶端 + 0x800000）
        ┌──────────────────────────────┐
        │ argv[0] 字符串 "\0"            │  ← 字符串区（最高）
        │ envp[0] 字符串 …              │
        │ "x86_64" 平台串               │
        ├──────────────────────────────┤
        │ AT_RANDOM 16 字节（16B 对齐）   │
        ├──────────────────────────────┤
        │ auxv[0] = {type, val}         │  16 字节/项
        │ auxv[1]                        │
        │ …                              │
        │ auxv[n] = {AT_NULL, 0}        │  ← 必须存在
        ├──────────────────────────────┤
        │ envp[n-1] 指针                │
        │ …                              │
        │ NULL (8 字节)                 │  ← envp 结束标志
        ├──────────────────────────────┤
        │ argv[argc-1] 指针             │
        │ …                              │
        │ argv[0] 指针                   │
        │ NULL (8 字节)                 │  ← argv 结束标志
        ├──────────────────────────────┤
        │ argc (8 字节)                 │  ← 初始 %rsp
        └──────────────────────────────┘
        低地址（栈 VMA 底端 + 0）
```

### 3.2 三条不变量

1. **字符串总在指针上方**：指针值是绝对地址，指向更高地址的字符串；
2. **`argc` 是最低的那个字**，`%rsp` 指向它；
3. **auxv 在 envp 的 NULL 之后**，用 `{AT_NULL, 0}` 结束——没有长度字段，只能顺序扫到 NULL。

### 3.3 谁指向谁

```
%rsp ──► argc
          argv[0] ──────────────┐
          argv[1]               │
          NULL                  │
          envp[0] ────┐         │
          NULL        │         │
          auxv[AT_EXECFN] ───┐  │
          auxv[AT_PLATFORM] ─┼──┼──► "x86_64"
          auxv[AT_RANDOM] ──┐│  │
          {AT_NULL,0}       ││  │
                            ││  └──► "/bin/hello\n"
                            │└─────► …（argv/envp 字符串）
                            └──────► 16 字节随机
```

同一段字符串可以被多个指针共享（例如 `argv[0]` 与 `AT_EXECFN` 指向同一份路径串），
不要求逐份复制。

---

## 4. 逐项拆解

### 4.1 `argc`（8 字节）

参数个数，`unsigned long`。必须 ≥ 0。Linux 允许 0（罕见），musl 也只要求 `(*rsp)` 可读。

### 4.2 `argv[]`（每个 8 字节 + 结尾 NULL）

- `argc` 个指针，每个指向一个 NUL 结尾字符串；
- 紧接着一个 **NULL 指针**（值为 0）作结束标志；
- `argv[argc]` 必须是 NULL（C 标准要求 `argv[argc]==NULL`）。

v1 建议：`argc = 1`，`argv[0] = path`。这样 `__progname` / `program_invocation_name` 不为空。

### 4.3 `envp[]`（每个 8 字节 + 结尾 NULL）

- 结构同上，元素形如 `"KEY=VALUE"`；
- **可以为空**：只放一个 NULL 即可（envp 数组长度为 0）；
- 没有 count 字段，靠 NULL 结尾。

v1 建议：空环境（只写 NULL）。真环境变量留给 `process_spawn`（0.4）的 `envp` 参数。

### 4.4 `auxv[]`（每项 16 字节：`{uint64 a_type; uint64 a_val;}`）

```c
typedef struct {
    uint64_t a_type;   // AT_* 类型码
    uint64_t a_val;    // 值（整数或用户态绝对地址）
} Elf64_auxv_t;
```

- 没有长度字段，**顺序遍历直到 `a_type == AT_NULL(0)`**；
- 类型码顺序任意，但 `AT_NULL` 必须是最后一项；
- 同一类型不应重复出现。

### 4.5 字符串区

- 每串 NUL 结尾，无长度字段；
- 存放位置：`argv[]` / `envp[]` / `AT_EXECFN` / `AT_PLATFORM` 指向的所有串；
- 彼此之间不需要对齐，也不需要按顺序；
- 可以复用同一份（`AT_EXECFN` 与 `argv[0]` 同址即可）。

### 4.6 `AT_RANDOM`：16 字节独立副本

- **不是指针指向内核缓冲区**，而是内核在栈上放 16 字节随机数，`a_val` 指向它；
- musl 用它初始化栈保护 canary（`__init_ssp`）；
- 建议 16 字节对齐（Linux 在 `create_elf_tables` 里会向下取整对齐）；
- 熵源待拍板（`libc_capability_0_1_draft.md` §7-5：RDRAND / RDSEED / TSC 混合）。

---

## 5. auxv 全表（0.1 相关）

类型码取自 `elf.h`（与 Linux 一致）。

### 5.1 必给（musl/glibc 静态启动会读）

| type | 值 | 含义 | 谁读 / 缺了会怎样 |
|---|---|---|---|
| `AT_PHDR` (3) | 程序头表运行时地址 | 由 `e_phoff` 换算（见 §6.2） | `__init_tls` 找 `PT_TLS`；0 → 空指针解引用 |
| `AT_PHENT` (4) | `sizeof(Elf64_Phdr)` = **56** | 程序头项大小 | 同上 |
| `AT_PHNUM` (5) | `e_phnum` | 程序头项数 | 同上 |
| `AT_PAGESZ` (6) | **4096** | 系统页大小 | `libc.page_size`；0 → 所有页运算错 |
| `AT_ENTRY` (9) | `e_entry` | 主程序入口 | 启动/回溯用 |
| `AT_UID` (11) | 0 | 真实 uid | 权限判定 |
| `AT_EUID` (12) | 0 | 有效 uid | 同上 |
| `AT_GID` (13) | 0 | 真实 gid | 同上 |
| `AT_EGID` (14) | 0 | 有效 gid | 同上 |
| `AT_SECURE` (23) | 0 | 是否 setuid 场景 | 0 = 普通进程；缺省按 0 处理 |
| `AT_RANDOM` (25) | 栈上 16 字节地址 | canary 种子 | 缺 → canary 退化为弱值 |
| `AT_EXECFN` (31) | 路径串地址 | `/proc/self/exe` 类用途 | glibc 用；musl 少用 |
| `AT_NULL` (0) | 0 | 结束标志 | 缺 → 扫越界 |

### 5.2 建议给（稳妥 / glibc 会用）

| type | 值 | 含义 | 备注 |
|---|---|---|---|
| `AT_BASE` (7) | **0** | 解释器加载基址 | 静态程序恒 0；`-static-pie` 也不是解释器 |
| `AT_FLAGS` (8) | 0 | 处理器特定 flag | 一般 0 |
| `AT_HWCAP` (16) | 0 或 CPUID 能力 | 硬件能力位 | x86 上 Linux 取 `CPUID.1:EDX`；给 0 可行（glibc 走基线实现） |
| `AT_HWCAP2` (26) | 0 | 扩展能力位 | Linux 取 `CPUID.80000001:EDX` |
| `AT_CLKTCK` (17) | **100** | `sysconf(_SC_CLK_TCK)` | 0 → 可能除零 |
| `AT_PLATFORM` (15) | `"x86_64"` 串地址 | 平台名 | glibc 的 hwcaps 目录选择；建议给 |
| `AT_SYSINFO_EHDR` (33) | 0 | vDSO 基址 | 暂无 vDSO，给 0（或不给） |
| `AT_MINSIGSTKSZ` (51) | 不给 | 信号栈最小值 | 0.1 无信号，省略 |

### 5.3 暂不适用

| type | 原因 |
|---|---|
| `AT_EXECFD` (2) | 用 fd 传可执行体，未采用 |
| `AT_NOTELF` (10) / `AT_IGNORE` (1) | 过时/占位 |
| `AT_RSEQ_FEATURE_SIZE` (27) / `AT_RSEQ_ALIGN` (28) | rseq 在 0.1 返回 `-ENOSYS`，给了反而误导 |
| `AT_BASE_PLATFORM` (24) | 仅解释器平台名 |
| `AT_HWCAP3` 等新码 | 超出 0.1 需求 |

> 判断依据同 `libc_capability_0_1_draft.md` §5.2：**清单只是起点，必须用真实 musl 产物实测**。
> 如果实测发现某个版本还要某个 type，再补；`AT_NULL` 保证向后兼容。

---

## 6. 计算顺序与对齐

### 6.1 伪代码（从栈顶向下退）

```c
// 输入：vma_top（栈 VMA 顶端，独占）、argc、argv 字符串、env 字符串
// 输出：rsp

uint64_t sp = vma_top;

// 1) 字符串区：从顶往下依次写，记录每个串的运行时地址
for (i = 0; i < argc; ++i) {
    sp -= strlen(argv[i]) + 1;
    write_user(sp, argv[i], strlen(argv[i]) + 1);
    argv_ptr[i] = sp;
}
for (i = 0; i < envc; ++i) { ... 同理 ... }
sp -= strlen(platform) + 1;  write_user(sp, platform, ...); platform_ptr = sp;
// execfn 可直接复用 argv[0] 的地址，不必另写

// 2) AT_RANDOM 16 字节，向下取整到 16 对齐
sp = (sp - 16) & ~15ull;
write_user(sp, random16, 16);
random_ptr = sp;

// 3) auxv 数组（含 AT_NULL）
sp -= (auxc + 1) * 16;
write_auxv(sp, ...);

// 4) 指针数组 + argc 整块，最后向下取整到 16
uint64_t block = 8 /*argc*/ + (argc + 1) * 8 /*argv+NULL*/
               + (envc + 1) * 8 /*envp+NULL*/;
sp = (sp - block) & ~15ull;
rsp = sp;
write_user(rsp + 0,             &argc, 8);
write_user(rsp + 8,             argv_ptr, argc * 8);
write_user(rsp + 8 + argc*8,    zero, 8);            // argv NULL
write_user(rsp + 16 + argc*8,   env_ptr, envc * 8);  // envp 紧随
write_user(rsp + 16 + (argc+envc)*8, zero, 8);       // envp NULL
// 注意：auxv 必须在指针块之上，上面第 3 步已经放了
```

关键点：**先算地址再写内容**。因为指针值是绝对地址，布局必须先确定
（或写两次：先占位、后回填）。

### 6.2 `AT_PHDR` 的算法（Linux `fs/binfmt_elf.c`）

```c
// 找到包含程序头表的 PT_LOAD：
for each PT_LOAD seg:
    if (seg.p_offset <= e_phoff && e_phoff < seg.p_offset + seg.p_filesz)
        phdr_addr = e_phoff - seg.p_offset + seg.p_vaddr;
// 没有段覆盖 → 0（用户态不能依赖）
```

前提：**包含 `e_phoff` 的那一页必须真的映射进用户地址空间**。正常 `ET_EXEC`
链接脚本的第一个 RX 段覆盖 offset 0，所以 `phdr_addr` 有效。

### 6.3 对齐与不变量（写完自检）

```
① rsp % 16 == 0
② *(uint64*)rsp == argc
③ argv 数组以 0 结尾，且 argv[argc-1] 可读
④ envp 数组以 0 结尾
⑤ auxv 找到 AT_NULL
⑥ 所有指针落在 [vma_base, vma_top) 内
⑦ 没有指针指向未映射页（栈顶页已驻留）
⑧ 写入总字节数 ≤ 已驻留页数 × 4096
```

### 6.4 边界检查（内核必须做）

| 检查 | 原因 |
|---|---|
| `argc + envc` 上限（Linux `MAX_ARG_STRINGS` = 0x7FFFFFFF） | 防恶意/损坏的 ELF 元数据 |
| 字符串总字节上限 | 防止把 8 MiB 栈塞满，`ENOMEM` |
| 指针运算用 `uint64_t` 且检查回绕 | 低于 `vma_base` 即失败 |
| `e_phoff`/`e_phnum` 合法 | 已由 `elf_validate` 保证（`src/user/elf_image.cpp:55-57`） |

---

## 7. 一个完整数值例子

假设：

```
USER_VA_ARENA_TOP = 0x0000800000000000         （4 级页表用户上限）
USER_STACK_SZ     = 0x00800000                  （8 MiB）
vma_base          = 0x00007FFFFF800000
vma_top           = 0x0000800000000000
argc = 1, argv[0] = "/bin/hello"（10 字符 + NUL = 11 字节）
envc = 0
platform = "x86_64"（7 字节）
auxc = 13 个真实项 + AT_NULL = 14 项
```

从顶向下：

| 写入内容 | 长度 | 地址（hex） |
|---|---|---|
| `"/bin/hello\0"` | 11 | `0x00007FFFFFFFFFF5` |
| `"x86_64\0"` | 7 | `0x00007FFFFFFFFFEE` |
| `AT_RANDOM`（16 B，向下对齐） | 16 | `0x00007FFFFFFFFFD0` |
| `auxv`（14 × 16） | 224 = 0xE0 | `0x00007FFFFFFFFEF0` |
| 指针块（argc + argv + NULL + envp NULL = 4 字） | 32 = 0x20 | `0x00007FFFFFFFFED0` |

最终 `rsp = 0x00007FFFFFFFFED0`，内容：

```
rsp + 0x00 : 0x0000000000000001                  argc
rsp + 0x08 : 0x00007FFFFFFFFFF5                  argv[0] → "/bin/hello"
rsp + 0x10 : 0x0000000000000000                  argv NULL
rsp + 0x18 : 0x0000000000000000                  envp NULL（envp 为空）
rsp + 0x20 : {AT_PHDR, phdr_addr}
rsp + 0x30 : {AT_PHENT, 56}
             …（其余 auxv，共 14 项 × 16 = 0xE0 字节）…
rsp + 0xF0 : {AT_NULL, 0}
rsp + 0x100: 16 字节随机
rsp + 0x110: "x86_64\0"
rsp + 0x117: "/bin/hello\0"
rsp + 0x122: 对齐空洞 / VMA 顶端
```

> 说明：`rsp+0x100` 就是 `0x00007FFFFFFFFFD0`；`rsp+0x110` 是 `0x...FFEE`，
> 两者之间 14 字节是字符串放置留下的空洞，合法且常见。
> 这个例子里所有数据都在**栈顶最后 2 页**内，所以只需预置 1–2 页。

---

## 8. libc 启动代码怎么消费它

### 8.1 musl（静态）

`crt/x86_64/crt1.s` 类似：

```asm
_start:
    xor  %ebp, %ebp
    mov  %rdx, %r9          # rtld_fini
    pop  %rsi               # argc
    mov  %rsp, %rdx         # argv
    and  $-16, %rsp
    push %rax
    push %rsp
    xor  %r8d, %r8d
    xor  %ecx, %ecx
    lea  main(%rip), %rdi
    call __libc_start_main@PLT
```

`__libc_start_main` → `__init_libc(envp, pn)`：

- 计算 `envp = argv + argc + 1`，`auxv = envp + envc + 1`；
- `__init_tls`：在 auxv 里找 `AT_PHDR/AT_PHENT/AT_PHNUM`，解析 `PT_TLS`，
  自己 `mmap` TLS 块并设置 `%fs`（走 `arch_prctl`）；
- `__init_ssp`：读 `AT_RANDOM` 的前 8 字节当 canary。

→ 所以 `AT_PHDR` 为 0 = 找不到程序头 = TLS 初始化失败 = 必然崩。

### 8.2 glibc（静态）

`sysdeps/x86_64/start.S` 类似，`__libc_start_main` 读 `%rsp` 拿 argc/argv，
再扫 envp/auxv；额外会读 `AT_PLATFORM`、`AT_HWCAP`、`AT_CLKTCK`、
`AT_SECURE`、`AT_MINSIGSTKSZ`（2.34+）。

### 8.3 对 SparrowOS 的直接启示

- 0.1 的**验收程序**应该是真静态 musl 程序，不是手写 `_start`；
- `AT_PHDR` 的有效性是硬前提，不能被「段映射」漏掉；
- `-static-pie`（ET_DYN）当前加载器**不支持**（`src/user/elf_image.cpp:48`
  只接受 `ET_EXEC`），0.1 用 `-static` 即可，写进用户程序约束。

---

## 9. SparrowOS 落地路径

### 9.1 新函数（建议签名）

```cpp
// src/include/user/process_map.h
struct initial_stack_spec {
    const char* path;              // argv[0] + AT_EXECFN
    const char* const* argv;       // 可空 → 默认 {path}
    uint32_t argc;
    const char* const* envp;       // 可空 → 空环境
    uint32_t envc;
    uint64_t at_phdr;              // elf 侧算好传入
    uint64_t at_entry;
    uint32_t at_phnum;
};

KURD_t process_build_initial_stack(process* p,
                                   const initial_stack_spec& spec,
                                   uint64_t* stack_top_out);
```

调用点：`src/user/process_create.cpp:191` 之后、`launch_process` 之前。
`at_phdr` 需要 `elf_image` 多带一个字段（现在只存 `entry` / `segs`，
`e_phoff/phnum` 在 `elf_validate` 里读完就丢了，见 `src/include/user/elf_image.h:37-44`）。

### 9.2 关键约束：创建线程跑在内核自己的 AS 里

`creat_user_process` 在 kshell 会话线程里跑，**不能直接往目标进程的用户 VA 写**
（那是另一个 CR3）。ELF 段加载正是因此把文件内容放在 FPA 物理页里、经
`PHYACC_VA(pbase)` 写、PTE 留空给 `#PF` 补（`src/user/process_map.cpp:88-120`）。

初始栈有两种落地方式：

**方案 A（推荐，与段加载同构）**：

```
1. 先按 §6.1 算出布局（全部地址都是纯算术，不需要写）
2. 找出覆盖 [rsp, vma_top) 的页数 N（通常 1–2 页）
3. 对每一页：
     ummu_proxy_fetch_page(stack_proxy, off, write=1, &paddr, &cache)
     → FPA exact 单页 + 插 chunk（页内为零）
     用 PHYACC_VA(paddr) 写入该页的对应字节（跨页时按页拆开写）
4. 用 process->as->enable_low_half_vm_interval(vm_interval{vpn, ppn, npages=1, access=iv->prot})
   把这一页 PTE 挂上（该函数走 pml4_phybase + PHYACC，不要求 AS 是当前 CR3，
   见 src/memory/arch/x86_64/AddresSpace_lowhalf.cpp:526）
5. 剩余 8 MiB 仍由 anon lazy proxy 负责，#PF 正常接管
```

优点：不需要新增进程级资源、不需要换 CR3、页记账仍走 proxy（退出时统一释放）。

**方案 B（blob 子窗口）**：把内容写进一块 FPA 页，作为 blob proxy 绑定在栈顶子窗口，
其余窗口绑 anon lazy。`ummu_bind` 已支持子窗口与 `proxy_off`（`src/include/ummu/ummu.h:136`）。
缺点：要给 PCB 增加「栈镜像」字段并在 teardown 释放，等于多一套镜像生命周期。

> 无论哪种方案，**写入必须按 4K 页拆分**：`PHYACC_VA(paddr)` 只保证单页连续，
> 跨页写会踩到未映射的物理地址。

### 9.3 与懒分配共存

- 8 MiB VMA、`stack_vbase`、`#PF` handler 全部不变；
- 只是栈顶 N 页从「首次触碰补页」变成「创建时预置」；
- `stack_pages` 语义（区间页数）不变，建议另加 `stack_resident_pages` 便于观测。

### 9.4 失败回滚

任何一步失败都要走 `process_release_resources`（同现有 `creat_user_process` 的失败路径），
已 fetch 的 anon 页由 proxy refcount 归零统一释放。

---

## 10. 坑清单

| # | 坑 | 说明 |
|---|---|---|
| 1 | `AT_PHDR` 指向未映射页 | 必须确认包含 `e_phoff` 的 `PT_LOAD` 已建 interval；当前加载器会映射，但不要假设 |
| 2 | `-static-pie` 跑不了 | `elf_validate` 只接受 `ET_EXEC`；真 PIE 要 `load_bias`，是另一跳 |
| 3 | 字符串跨页 | 写入要按页拆；读取侧 libc 也允许跨页，不要人为限制 |
| 4 | `rsp` 不对齐 | 必须以 `(sp - block) & ~15` 收尾，且 `argc` 在最低字 |
| 5 | 忘了 `AT_NULL` | libc 会扫到栈顶之外 |
| 6 | `envp` 忘了 NULL | 没有 count，必须显式 8 字节 0 |
| 7 | `argc` 与指针块不一致 | 自检 §6.3 ②③④ |
| 8 | 内核态直接写用户 VA | 创建线程不在目标 AS，会写到内核地址或别的进程 |
| 9 | 页面内容零页假象 | 懒分配页是全 0，于是 `argc=0`、auxv 直接 `AT_NULL`，崩溃点很远 |
| 10 | `AT_RANDOM` 未 16 对齐 | 不致命，但 Linux 对此有约定，跟随更稳 |
| 11 | `AT_EXECFN` 指向内核串 | 必须在栈上放一份用户可读副本（或复用 `argv[0]` 地址） |
| 12 | 忘记录 `arg_start/arg_end` | 只用 `/proc/self/cmdline` 时才会暴露，0.1 可后补 |
| 13 | 大 argv 塞爆栈 | 必须先算总量再 fetch，超限返回 `ENOMEM` |
| 14 | `AT_HWCAP` 乱填 | 和真实 CPUID 不符会让 glibc 选错 IFUNC；宁可给 0 |

---

## 11. 验证设计

### 11.1 用户态自检程序（0.1 世代，不依赖 libc）

`userland/0.1/apps/ustack_auxv`：`_start` 直接用汇编读 `%rsp`，逐条校验：

```
1. *rsp == argc，且 argv[argc] == NULL
2. envp 扫到 NULL
3. auxv 扫到 AT_NULL，且各项存在（AT_PAGESZ==4096、AT_PHENT==56、
   AT_PHNUM>0、AT_PHDR!=0、AT_ENTRY!=0、AT_RANDOM!=0、AT_UID==0…）
4. 每个指针都落在 [栈底, 栈顶) 且可读（逐字节求和防优化掉）
5. rsp % 16 == 0
失败 → exit(0x80 | 失败项编号)；全过 → exit(7)
```

> 说明：0.1 还没有 `write`，只能用 exit code 表达结果——沿用现有
> `ufpu_nm` 的 `exit(7)` 口径。等 `write` 落地后改为打印。

### 11.2 内核侧取证

- 启动日志打印：`[uproc] stack rsp=0x… argc=… auxc=… resident=N pages`；
- kshell 可加 `auxv <path>`：在 launch 之前把构造好的栈用 `PHYACC_VA` dump 出来
  （只在调试构建保留）；
- 与 §7 的例子对照，逐字核对 `rsp+0..0x20` 和 auxv 首项。

### 11.3 真实程序

| 测试 | 判据 |
|---|---|
| 静态 musl `hello`（`-static`，ET_EXEC） | exit 0，无 `#PF` / PANIC |
| 静态 musl `printf("%d", 42)` | 输出走 `write(1)`（需 0.1 的 `write`） |
| 负例：故意不给 `AT_PHDR` | 必须在 `__init_tls` 处崩，且 `#PF` 现场 CR2 指向空指针——证明该字段是硬前提 |
| 负例：`argc` 位置错 8 字节 | 必须崩在 `_start` 附近——证明布局敏感 |

### 11.4 三组环境

TCG 必须过（纯内存布局，与硬件无关）；KVM 顺带；LpVice 可选。
判据锚点沿用 `##KSH_READY##` + 脚本终局。

---

## 12. 与「栈 VMA + 懒分配」的关系（回答常见误区）

| 问题 | 回答 |
|---|---|
| 我已经建了 8 MiB interval，是不是栈就就绪了？ | 不是。interval 只回答「这块 VA 归你、缺页找谁要」，不回答「栈上有什么」 |
| 懒分配能不能顺便把内容补上？ | 不能。懒分配是「零页 + 首次触碰补」，没有任何内容来源；内容必须由创建者预先算出并写入 |
| 必须整段预置吗？ | 不用。只预置栈顶 1–2 页（`rsp` 到 VMA 顶端），其余 8 MiB 继续懒 |
| 预置页会不会破坏懒分配语义？ | 不会。预置页走同一个 anon proxy 的 `fetch_page` + 手工挂 PTE，后续 `#PF` 对已映射页不再触发 |
| `stack_top` 还是 `vma_top - 16` 吗？ | 不是。新 `stack_top = rsp`（16 对齐，指向 `argc`）。旧值只适用于空栈 |

---

## 13. 待拍板 / 待核实

1. **`argc`/`envp` 的 v1 策略**：建议 `argc=1`（`argv[0]=path`）、`envp` 空；参数化留给 0.4。
2. **`AT_RANDOM` 熵源**：RDRAND / RDSEED / TSC 混合，安全等级由设计方定（同
   `libc_capability_0_1_draft.md` §7-5）。
3. **`AT_HWCAP` 给 0 还是真实 CPUID**：建议先 0，避免与 boot 探测不一致。
4. **是否给 `AT_PLATFORM`**：建议给 `"x86_64"`（零成本，glibc 兼容）。
5. **`AT_SYSINFO_EHDR`**：暂无 vDSO，给 0 还是省略？建议省略，等 vDSO 落地再给。
6. **落地方案 A 还是 B**（§9.2）：建议 A（不新增 PCB 资源）。
7. **是否本轮补 `elf_image` 的 `at_phdr/phnum` 字段**：必须，否则算不出 `AT_PHDR`。
8. **`/proc/self/cmdline` 的 `arg_start/arg_end` 记录**：0.1 可不做，等 VFS。
9. **`-static-pie` 支持**：确认 0.1 只发 `-static`（ET_EXEC）；PIE 单独一拍。

---

## 14. 参考

- System V AMD64 psABI（`Initial Stack and Register State`）
- Linux `fs/binfmt_elf.c`：`create_elf_tables`、`load_elf_binary`
- Linux `arch/x86/include/asm/elf.h`：`ELF_PLAT_INIT`、`ELF_HWCAP/ELF_HWCAP2`
- glibc `sysdeps/x86_64/start.S`、`csu/libc-start.c`、`elf/dl-auxv` 相关
- musl `crt/x86_64/crt1.s`、`src/env/__libc_start_main.c`、`src/env/__init_tls.c`、
  `src/env/__init_ssp.c`
- 本项目：`linux_static_exec_load_study_draft.md` §4.9/§4.10、
  `libc_capability_0_1_draft.md` §4/§5、`user_elf_abi_v0.0.0_draft.md`
