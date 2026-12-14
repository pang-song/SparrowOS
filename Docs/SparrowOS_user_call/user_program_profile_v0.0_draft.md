# v0.0 世代用户态程序约束（freestanding C++）草案

> 草案 — 2026-12-07
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，随时可被设计方一句话覆盖。
> 决策上下文在 git log；本文件只写 **v0.0 世代**（v0.0.x）用户程序的构建与运行约束。
> 0.1 起解禁 FPU/libc，不在本文范围。
>
> 关联：
> - `Docs/SparrowOS_user_call/uabi_versioning_draft.md`（版本/代际规划）
> - `Docs/SparrowOS_user_call/direct_syscall_abi_draft.md`（rax 编码 / class / 参数寄存器）
> - `Docs/SparrowOS_user_call/mmap_munmap_exit_v0.0.0_draft.md`（v0.0.0 的三个调用）
> - `Docs/SparrowOS_user_call/user_elf_abi_v0.0.0_draft.md`（v0.0.0 的严格 ELF ABI 与加载）
> - `Docs/Sched/task_v3设计.md`（用户入口 / priv_stack / 上下文）

---

## 0. 定位

**v0.0 世代**（v0.0.x）的用户程序 = **ring-3 的 freestanding C++ 程序**：

- 没有 FPU/SSE（`-mgeneral-regs-only`）；
- 没有 libc、没有 TLS、没有动态链接；
- 有 C++ 语言本身（类 / 模板 / constexpr / 命名空间 / placement new / 运算符重载），
  但没有异常、RTTI、STL；
- 链接成 **ET_EXEC 静态 ELF**，满足严格 ELF ABI；
- **加载器不运行 `.init_array`**；程序若有全局构造，自己负责。

这不是退化：它让 v0.0 的测试程序能用 C++ 写，而不是手写汇编，同时把 FPU/libc 留到 0.1。

---

## 1. 编译 profile

### 1.1 必须带

```
-ffreestanding
-nostdlib -static
-fno-exceptions -fno-rtti
-fno-threadsafe-statics -fno-use-cxa-atexit
-fno-stack-protector
-fno-PIC -fno-PIE
-mgeneral-regs-only                 # v0.0 无 FPU/SSE
-fno-asynchronous-unwind-tables -fno-unwind-tables   # 可选，减体积
-lgcc                               # 只借 128 位除法等 builtin
```

### 1.2 **不要**照抄 kernel.elf 的

| 内核 flag / 配置 | 为什么用户程序不能抄 |
|---|---|
| `-mcmodel=kernel` | 用户程序在低半区，必须用默认 small（或 large） |
| `-mno-red-zone` | 用户态 SysV 允许 red zone；内核中断走另一张栈，不会踩 |
| `-DKERNEL_MODE` / `-DPGLV_4` / `-DPRINT_OUT` | 内核专用宏 |
| `kld.ld` / `init.ld` 的链接脚本 | 高半区地址、内核段布局，用户程序要单独写 |
| `--wrap=__stack_chk_fail` | 用户程序关了栈保护，不需要 |

> 可以借鉴的是 **freestanding 纪律**和**严格 ELF 的段对齐规则**，不是内核的地址与宏。

---

## 2. 用户程序自己负责的运行时

`-nostdlib` 下编译器仍会点名一些符号，v0.0 程序必须自己提供（可以抽成一个共享的
`user_runtime` 小库，但语义仍是程序侧）：

| 符号 / 动作 | 说明 |
|---|---|
| `_start` | ELF 入口；对齐栈、必要时跑 `.init_array`、调用户入口、最后 `exit` |
| `memcpy / memset / memmove / memcmp` | GPR 版；不要链内核那份 |
| `exit` shim | `rax = ENC(2, 60); rdi = status; int 227; ud2` |
| `.init_array` | **加载器不跑**；有全局构造就自己遍历 `__init_array_start..end` |
| `operator new/delete` | v0.0 不做 malloc；不用就不提供 |
| `__cxa_guard_*` | `-fno-threadsafe-statics` 消掉 |
| `__cxa_atexit` | `-fno-use-cxa-atexit` 消掉；全局析构不跑 |
| `__stack_chk_fail` | 关了栈保护，不需要 |
| TLS | 不支持；不要用 `thread_local` |

### 2.1 `.init_array` 规则（重点）

- **加载器、内核、priv 入口都不会自动调用 `.init_array`。**
- 程序若定义了带构造函数的全局对象，必须在自己的 `_start` 里显式跑：
  ```cpp
  extern "C" void (*__init_array_start[])();
  extern "C" void (*__init_array_end[])();
  for (auto p = __init_array_start; p != __init_array_end; ++p) (*p)();
  ```
- 不跑 `.init_array` 的程序必须**避免**全局构造函数（沿用内核纪律），否则对象状态未初始化。
- 全局析构（`.fini_array`）默认不跑；v0.0 不提供自动回收。

---

## 3. 链接脚本与严格 ELF ABI

v0.0 用户程序沿用严格 ELF ABI（对用户程序同样生效）：

- `ET_EXEC`、静态、无 `PT_INTERP`；
- 每个 `PT_LOAD`：`Offset/VirtAddr` 4K 对齐（默认脚本），`MemSiz >= FileSiz`，`MemSiz > 0`；
- 段不重叠；`e_entry` 落在可执行段内；
- 加载器运行期再校验一遍（不信文件）。

**脚本分工（2026-12-14 P2 设计方拍板）：**

| 脚本 | 用途 | 布局 |
|---|---|---|
| `userland/0.0/link/user_std.ld` | **默认**，所有普通程序 | 两个 4K 页对齐的 PT_LOAD；无 delta、无 guard page |
| `userland/0.0/link/user_relaxed.ld` | 仅 `ucongruent` / `ucompat` 专项样本 | 只保 `p_offset ≡ p_vaddr (mod 4K)`，段首带 0x180 delta |

宽松脚本不再被任何默认路径引用；加载器仍接受 congruence（兼容旧镜像），
但构建 profile 的默认产物是页对齐布局。

### 3.1 用户链接脚本骨架

```ld
ENTRY(_start)
SECTIONS {
  . = 0x400000 + ALIGN(SIZEOF_HEADERS, 0x1000);   /* 0x401000 / offset 0x1000 */
  .text : { *(.text.start) *(.text*) *(.rodata*) }
  .init_array : { __init_array_start = .; KEEP(*(.init_array*)) __init_array_end = .; }
  .data ALIGN(0x1000) : { *(.data*) *(.got*) __file_data_end = .; }
  .bss : { *(.bss*) *(COMMON) }
}
```

- 用 `-z separate-code` 或显式段保证 RX/RW 分开；
- **不要**复制 `kernel.elf` 的 `.note` LOAD（它有一条 `FileSiz=0x24` 的非 4K 对齐 LOAD，
  严格加载器会拒绝）；
- **已知摩擦**：`FileSiz` / `MemSiz` 不要求 4K 倍数（加载器接受部分页 + BSS 零页）；
  但段首与文件偏移必须页对齐，靠 `ALIGN(0x1000)` + `-z max-page-size=0x1000` 保证；
  链接后必须用 `readelf -lW` + 校验工具确认。
- 纯 `.rodata` 程序可能没有 RW 内容 → 共享 runtime 的 `uabi_rw_anchor`
  （`.bss` 哨兵）保证 RW LOAD 的 `MemSiz > 0`，避免空 LOAD。
- 用户栈由加载器建立（`argc/argv/envp/auxv`），不属于 `PT_LOAD` 契约。

---

## 4. 内存与执行模型

- **没有 malloc**：v0.0 程序用静态数组 + `mmap`（v0.0.0 起）；
- **没有文件**：文件/路径/VFS 不在 v0.0；
- **没有 FPU**：不写 `float/double`，编译器不会用 XMM；
- 内核态 `-mgeneral-regs-only`、用户态也 `-mgeneral-regs-only`——两边都不碰 FPU，
  所以 v0.0 不需要 FPU 的保存/恢复；
- 系统调用只走 `int 227`，参数按 SysV 六寄存器，返回 `rax`（见直接 ABI 文档）。

---

## 5. C++ 能力边界

**可用**：类、继承（无虚析构自动管理）、模板、`constexpr`、命名空间、引用、
placement new、运算符重载、POD、静态数组、函数指针、`__atomic_*`（GPR 整型）。

**不可用 / 受限**：

| 特性 | 原因 |
|---|---|
| 异常 / RTTI | `-fno-exceptions -fno-rtti` |
| STL / `<vector>` / `<string>` | 无标准库 |
| `new` / `delete` | 不提供 allocator；需要就自己实现 |
| `thread_local` / TLS | 不支持 |
| `float` / `double` | `-mgeneral-regs-only`；留到 0.1 |
| 全局构造函数 | 除非 `_start` 自己跑 `.init_array` |
| 动态链接 / `dlopen` | v0.0 无 `PT_INTERP` |

---

## 6. 入口 / 退出 / 系统调用 shim

```cpp
extern "C" void _start() {
    // rsp 由加载器设置；必要时在这里对齐/解析 argc/argv
    // 有全局构造就跑 .init_array
    user_main();
    // exit(status)
    register long rax asm("rax") = (2L << 62) | 60;   // exit, class 2
    register long rdi asm("rdi") = 0;                  // status
    asm volatile("int 227" :: "r"(rax), "r"(rdi) : "memory");
    __builtin_unreachable();
}
```

- `_start` 不接收参数；需要 `argc/argv` 就从入口 `rsp` 读（初始栈契约见加载器文档）。
- `exit` 永不返回；`exit` 之后不得再访存。
- 其他调用按 `direct_syscall_abi_draft.md` 的 class 编码。

---

## 7. 构建与验收示例

```sh
g++ -std=c++23 \
    -ffreestanding -nostdlib -static \
    -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit \
    -fno-stack-protector -fno-PIC -fno-PIE -mgeneral-regs-only \
    -fno-asynchronous-unwind-tables -fno-unwind-tables \
    -T user_std.ld -Wl,--build-id=none \
    prog.cpp runtime.cpp -lgcc -o prog.elf
```

验收：

- `readelf -lW prog.elf`：默认布局下 `PT_LOAD` 的 `p_offset` 与 `p_vaddr`
  都 4K 对齐；宽松脚本样本只要求 `p_offset ≡ p_vaddr (mod 4K)`；
  `MemSiz>=FileSiz`、`MemSiz>0`、页对齐区间不重叠；
- 无 `PT_INTERP`；`e_entry` 在可执行段；
- 加载后跑完 `mmap → 读写 → munmap → exit`，退出码被 reaper 看到。

---

## 8. 与版本路线的关系

| 版本 | 用户程序形态 |
|---|---|
| v0.0.x | **本文件**：freestanding C++，无 FPU/libc/TLS，严格 ELF，静态 |
| 0.1 | 去掉 `-mgeneral-regs-only`（解禁 FPU）、引入 libc + TLS；用户程序可正常编译 |
| 0.2+ | VFS / file-backed mmap |
| 更后 | `PT_INTERP` 动态加载器 |

0.1 是**能力代**，不是 ABI break：v0.0 的系统调用契约继续有效，只是用户程序可以开始
依赖 libc 与 FPU。

---

## 9. 待拍板

1. `user_runtime` 是每个程序自包含，还是抽成一个共享小库？
2. 是否提供 `.init_array` 的**可选** helper（语义仍是程序调用，加载器不代跑）？
3. 用户链接基址固定（如 `0x400000`）还是由链接脚本参数化？
4. v0.0 是否允许 `__atomic_*` 整型原子操作（不引 libatomic）？
5. 严格 ABI 的 `FileSiz` 4K pad 由链接脚本统一模板解决，还是允许加载器对非对齐做兼容？
