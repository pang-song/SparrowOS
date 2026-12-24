# 用户态常用轮子与 libc 需求调研（0.1+ 世代草案）

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 草案 — 2026-12-17（同日按设计方拍板修订）。
> **这是调研与建议，不是契约。**
> 未过编译 / 未过测试 / 未冷却，设计方一句话即可覆盖。
> 决策上下文进 git log，本文件只写「查到了什么、建议怎么做、还缺哪个拍板」。
>
> **2026-12-24 设计方修订（覆盖 §8-4 旧决定）**：app 入口统一为经典
> `int main(int argc, char** argv)`；`_start` 从内核已压入的
> `argc/argv/envp/auxv` 初始栈读取 `argc/argv` 传给 `main`，返回值经
> `u_exit(ret)` 收尾（原 `void user_main()` 与 `user_argc/user_argv` 兼容
> 接口已删除）。
>
> **2026-12-17 设计方拍板（已并入本文；§8 列出逐条回答）：**
> 1. **0.0 完全抛弃**：不再维护、不再复用、不再构建；轮子编写与重构**只针对 0.1 及之后的 uelf**。
> 2. 本轮复用轮子除 printf / 统一 `_start` 外，**还包括**：`mem*`/`str*` 字符串原语、
>    **TLS 运行时**（含 `errno`）、**线程/同步封装**。
> 3. 命名 `u*` 前缀与 `userland/0.1/include/` 位置采纳；新增 `u_exit` 作正经析构退出；
>    `main` 采用经典 `int main(int argc, char** argv)` 入口（2026-12-24 修订）；
>    printf **必须支持单/双精度浮点**，采用 C99 语义；
>    TLS 主线程/worker 都用早期 `mmap`，`errno` 走 `__errno_location()` 宏，预留栈保护 TLS 槽；
>    线程封装由调用方显式给 `stack_size`/`gs_size`（0 套默认 8 MiB / 64 KiB），同步头只作内部 API 并带超时版；
>    本轮开 `-fthreadsafe-statics` + `__cxa_guard_*`；**暂不做堆分配**；`u_abort` 用 `ud2`；
>    自检走用户态 TCG app；旧 app 按需迁移（新 app 直接用轮子）。
>
> 关联：
> - `Docs/SparrowOS_user_call/uabi_versioning_draft.md`（0.1 = 运行能力代；1.0 才接 libc）
> - `Docs/SparrowOS_user_call/user_program_profile_v0.0_draft.md`（v0.0 freestanding 约束）
> - `Docs/SparrowOS_user_call/libc_capability_0_1_draft.md`（0.1 的真实 libc 缺口）
> - `Docs/SparrowOS_user_call/console_ring_0_1_draft.md`（fd1/2 `write` 与输出环）
> - `Docs/SparrowOS_user_call/initial_stack_auxv_study_draft.md`（初始栈形状/词表）
> - `Docs/SparrowOS_user_call/tls_fs_gs_0_1_draft.md`（FS/GS 与 TLS 内核面）
> - `Docs/SparrowOS_user_call/futex_pc_acceptance_draft.md`（§1 差距表点名 `printf` 等轮子）
> - `userland/README.md`、`userland/0.1/CMakeLists.txt`、`userland/0.1/runtime/`、`userland/0.1/include/`
> - 考古对照（已抛弃，仅看现状来源）：`userland/0.0/runtime/runtime.cpp`、`userland/0.0/link/user_std.ld`

---

## 0. 一句话结论

0.1 之后每个用户程序都在重复造同一批小轮子。**本轮（只面向 0.1+ uelf；0.0 完全抛弃）
要落地的复用轮子**：

1. **格式化输出轮子**（`uprintf` / `usnprintf` / `uwrite_all`，面向 fd 1/2，后续泛化到任意 fd）；
2. **统一启动/收尾轮子**（`.init_array` → 用户入口 → `.fini_array` / `__cxa_atexit` → `exit`，
   让 C++ 全局对象真正「构造一次、析构一次」）；
3. **字符串/内存原语轮子**（`memcpy/memset/memmove/memcmp` + `strlen/strcmp/strcpy/strchr/...`，
   统一声明与实现，消灭各 app 的手写比较/解析循环）；
4. **TLS 运行时轮子 + `errno`**（0.1 已有 `arch_prctl` 与多线程；用户侧建 `.tdata/.tbss`
   布局、主线程与 worker 的 TLS 块、FS base 装载，并让 `errno` 有线程私有的家）；
5. **线程/同步封装轮子**（在裸 `thread_spawn` / `futex_*` 上封装线程创建/退出/join 与
   mutex/cond/sem 等常用同步原语，替换 `upc_futex` 那类手写信号量）。

本轮之后再按需求强度排：断言/数值解析（可与本轮并行）→ VFS/stdio 薄封装 →
进程/信号/网络。**堆分配（malloc/new）本轮明确不做**（§8-8 拍板），jemalloc 移植评估
见 §6.2。全程坚持「**scaffold，不是第二个 libc**」：
符号与语义尽量贴 Linux/POSIX，但实现只覆盖 SparrowOS 自己确实用到的面，1.0 接 musl
或等价 libc 时能整体替换而不改应用源码的调用形状。

---

## 1. 现状取证（2026-12-17 仓库扫描，仅统计 0.1+ uelf）

> 0.0 目录已按设计方拍板完全抛弃：下述问题只在 0.1+ 修复/重构，不再为 0.0 做任何兼容。

### 1.1 输出：每个 app 自己手写一个 `Out`

- `userland/0.1/apps` 共 **37** 个程序，全部经典 `int main(int argc, char** argv)` 入口。
- **27 个文件**（26 个 app + `include/mmap_mt_test.h`）各自带了 `struct Out`、
  `write_all`、`write_exact` 或 `bool emit` 的变体：
  `mmap_cow_mt / mmap_mt / ufaultin / ufutex_smoke / ummap_* / umt_aff_getcpu /
  upc_futex / uthreads_avx2_stress / uthreads_avx512 / uvfs*`。
- 典型形态相同但互不兼容：
  - `mmap_mt_test.h`：`Out` 固定 360 B，`str/udec/sdec/hex/end`，`end()` 一次 write；
  - `upc_futex/main.cpp`：`Out` 固定 320 B，`ch/str/udec/end`；
  - `uvfs/main.cpp`：不用 `Out`，手写 `bool emit()` + 编译期拼接的 `FAIL_STAGE`；
  - `ufpu_nm` 等：干脆只靠退出码，无文本输出。
- 全部输出都直接调 `user_write(1, ...)`，**没有 short-write 重试的统一语义**
  （`mmap_mt_test.h` 有 `write_all`，`uvfs` 的 `emit` 直接判 short write 为失败）。
- `system` 层 `user_write` 已是全 fd（0.2.0.1 起 fd 1/2 映射 `/stdout.txt`、`/stderr.txt`，
  其它 fd 走 VFS），但用户侧没有任何公共格式化层。

### 1.2 启动/收尾：`_start` 只做了一半

`userland/0.0/runtime/runtime.cpp` 现状：

```cpp
extern "C" void __user_start() {
    for (fn = __init_array_start; fn != __init_array_end; ++fn) (*fn)();
    user_main();
    user_exit(0);      // 原始 exit(60)，class 2
}
// _start: andq $-16,%rsp; xorl %ebp,%ebp; call __user_start; ud2
```

缺口逐条：

| 缺口 | 现状位置 | 后果 |
|---|---|---|
| `.fini_array` 不跑 | `runtime.cpp` 无 `__fini_array_*`；`user_std.ld` 也没显式收 `.fini_array` | C++ 全局析构永不执行 |
| `__cxa_atexit` / `atexit` 不存在 | 0.1 flags 带 `-fno-use-cxa-atexit`，静态析构注册被关掉 | 无法在退出前做有序清理 |
| `preinit_array` 未跑 | `_start` 只遍历 `.init_array` | 标准工具链若产出 preinit 会漏（当前未用） |
| 显式 `user_exit` 绕开收尾 | 37 个 app 共 109 处 `user_exit(`、28 处 `user_exit_group(` | 即使补了析构，测试/应用主动退出时也不跑 |
| 析构顺序/注册表无 | — | 需要 LIFO 顺序与固定容量策略 |
| `argc/argv/envp/auxv` 不读 | `_start` 把入口 `rsp` 直接 `andq` 掉 | 主线程拿不到参数；形状虽已建议冻结（uabi §4.3），词表与实现均未落地 |
| 静态局部线程安全未开 | `-fno-threadsafe-statics` | 多线程下第一次进带静态对象的函数有竞态；0.1 已有线程能力，需正视 |
| 0.1 仍引用 0.0 的 runtime/链接脚本 | `userland/0.1/CMakeLists.txt` 编译 `../0.0/runtime/runtime.cpp`、默认用 `../0.0/link/user_std.ld` | **0.0 已完全抛弃**：0.1 必须拥有自己的 runtime（含入口、syscall shim、轮子）和链接脚本，不再依赖 0.0 任何文件 |

### 1.3 其它基础件

| 能力 | 现状 |
|---|---|
| `memcpy/memset/memmove/memcmp` | 0.0 runtime 里有 GPR 实现，但**头文件没声明**；app 仍自己写循环（`uvfs` 的 `same_bytes`） |
| `strlen/strcmp/strcpy/strchr/...` | 无 |
| `errno` | 无；所有 syscall shim 直接返回 `-errno`，调用方手比 `-EINVAL` 等常量 |
| 断言/abort/退出诊断 | 无；各 app 用 `FAIL_STAGE` 宏 + `exit(5)` 各自拼 |
| TLS 运行时（`thread_local` / `errno`） | 内核侧 `arch_prctl` 已落地、`sparrow_thread_ctx` 已有 `fs_base`；用户侧无 `.tdata/.tbss` 布局、无 per-thread 初始化、无线程入口的 FS 装载（**本轮要做**） |
| 堆（`malloc/free/new/delete`） | 无；app 用静态数组 / `.bss` / `mmap`；`brk` shim 已有（本轮后置） |
| 线程/同步封装 | `user_thread.h` / `user_futex.h` 只提供裸原语；`upc_futex` 等 8 处引用 futex，手写信号量/屏障/join（**本轮要做**） |
| 时间 | 只有 `user_nanosleep`；无 `clock_gettime` 类调用 |
| 随机 | 无；内核 `AT_RANDOM` 未落地（见 `initial_stack_auxv_study_draft.md`） |
| stdio / POSIX 文件封装 | 无；app 直接 `user_openat/read/...`（0.2 的 16 个 syscall 已可用） |

---

## 2. 定位与边界

1. **0.0 完全抛弃**。不再维护、不再构建、不作为轮子的复用来源。0.1+ 的 uelf
   **不再 include / 编译 / 链接 `userland/0.0/` 下的任何文件**；0.1 自建完整
   runtime（入口、syscall shim、链接脚本、全部轮子），历史 0.0 文件保留在仓库
   仅作考古，不参与验收。当前 `userland/0.1/CMakeLists.txt` 对 0.0 runtime 与
   `user_std.ld` 的引用必须在本轮第一跳切断。
2. **scaffold，不是第二个 libc**（uabi §9 的原话）。原则：
   - 不追求 POSIX 完整；没有消费者的功能不写；
   - 公开符号、返回值和字节布局尽量**照 Linux/POSIX 形状**，但实现不走标准库；
   - 与内核 UABI 的边界保持 **Linux 形态**（flag/errno/结构体布局），
     内部实现可自造；1.0 接 musl/glibc 时替换的是这层用户封装，不是内核 ABI。
3. **世代共享方式**：轮子只进入 0.1+ 的 runtime / 头文件，0.1 的
   `ul_0_1_runtime` OBJECT 库事实上已被 0.1 与 0.2 系列测试程序共用
   （`uvfs*` 等 0.2 syscall 测试都在 `userland/0.1/apps/` 下）。本轮轮子放在
   0.1 的 runtime/include 下；将来若出现独立 `userland/0.2/` 目录，再抽
   `userland/common/`（或 `libu/`）并在 CMake 层共享，避免现在大搬家。
   0.0 的 runtime 与头文件不在此共享范围内（已废弃）。
4. **零全局构造**：轮子自身不依赖 `.init_array` 或堆（printf 用调用方/栈缓冲；
   atexit 注册表用静态 BSS），保证它们能在 `_start` 最早期（构造器之前）工作。
5. **无隐式阻塞/无隐式分配**：fprintf 这类接口不得隐藏 `malloc`；`write` 的 short write
   由轮子显式循环；退出清理不依赖析构器里的阻塞 I/O（但允许，由调用方负责）。

---

## 3. 轮子 A：格式化打印（fd 1/2 优先）

### 3.1 为什么先做

- 直接消掉 27 个文件里的手写 `Out`；失败诊断统一成可 grep 的行；
- 不依赖任何内核新调用：`user_write` 已全 fd；
- 0.1 已有 FPU/SSE，而 0.1 后程序必然用浮点，所以**首版就支持单/双精度浮点**
  （§8-3 拍板）；浮点转换自行实现（不链 libm），C99 语义。

### 3.2 建议 API（用户侧头文件，建议 `userland/0.1/include/user_printf.h`）

```c
/* 低层：循环 write 直到写完/真错误；返回写入总字节数或 -errno。 */
long uwrite_all(int fd, const void* buf, unsigned long n);

/* 格式化到用户缓冲（不分配、不写 fd）。
 * C99 snprintf 语义：返回「本应写入的字节数」（不含 NUL，可大于 cap 以检测截断）；
 * 写入部分总是 NUL 结尾（cap>0）。 */
int usnprintf(char* buf, unsigned long cap, const char* fmt, ...);

/* 格式化并写到 fd（栈上小缓冲分块，不分配）。返回写入字节数或 -errno。 */
int ufprintf(int fd, const char* fmt, ...);
int uprintf(const char* fmt, ...);        /* == ufprintf(1, ...) */
int ueprintf(const char* fmt, ...);        /* == ufprintf(2, ...) */

/* 无格式短输出（等价于用户态 puts，不带 libc 的 stdio 缓冲）。 */
int uputs(const char* s);                  /* 写 s + '\n' 到 fd1 */
int ufputs(int fd, const char* s);
```

命名一律 `u` 前缀（与 `user_write`/`user_mmap` 的 `user_` ABI shim 层区分：
`user_*` = 裸 syscall，`u*` = 用户态轮子）。也提供 `va_list` 版本
`uvsnprintf` / `uvfprintf` 供封装使用；`va_list` 用 GCC 内建
`__builtin_va_list / __builtin_va_start` 等，不引 libc 头。

### 3.3 格式语义（首版）

| 支持 | 说明 |
|---|---|
| `%%` | 字面 `%` |
| `%d / %i` | 有符号整型（按 int） |
| `%u / %o / %x / %X` | 无符号整型，八/十六进制 |
| `%c` | 单字节字符 |
| `%s` | NUL 结尾串；精度可截断；`(null)` 约定 |
| `%p` | 指针，固定 `0x` + 小写十六进制（宽度按实现定） |
| `%f / %F / %e / %E / %g / %G` | **首版必须支持单精度/双精度浮点**（`%f` 接收 double，按 C 默认实参提升；`%Lf` 可后补）；处理 NaN/Inf/符号/舍入/精度，C99 语义 |
| 长度修饰 | `h / hh / l / ll / z / t / j`（至少 `l/ll/z`；浮点 `L` 可后补） |
| flags | `-` 左对齐、`0` 零填充、`+`、空格、`#` |
| width / precision | 数字或 `*` |
| **首版不做** | `%n`（安全风险，明确拒绝）、locale、宽字符、`%a/%A`（十六进制浮点可后补） |

浮点格式化规则（2026-12-17 设计方拍板）：
- 单精度 float 经 varargs 默认提升为 double，核心是把 IEEE-754 double 正确转十进制；
  至少覆盖 `%f/%e/%g` 常用形态、`nan/inf`、`-0.0`、精度/宽度/对齐/零填充；
- `usnprintf` / `uvsnprintf` / `ufprintf` 全部采用 **C99 语义**（含截断返回本应长度）；
- 浮点实现自行编写（不链 libm；除法用编译器/手写，注意 `-O0` 与 NaN 比较）；
  舍入采用 round-half-to-even 或明确记录的分档策略，验收用已知位模式样例。

### 3.4 实现要点

- **不分配**：`uvfprintf` 用栈缓冲（如 256 B）边格式化边 flush 到 fd；`usnprintf`
  直接写调用方缓冲。禁止使用静态全局格式化缓冲（多线程共享会串味）。
- **short write**：`uwrite_all` 循环 `user_write(fd, p+done, n-done)`；返回 `<=0`
  时停止并返回已写字节数或负 errno。
- **浮点**：不调 libc `snprintf`/libm；整数/小数部分转换用 u64/u128 或手写大整数，
  `%e/%g` 的指数与有效数字规则按 C99；注意 `-0.0`、`nan`/`inf` 大小写、`#` 与精度边界。
- **整数转换**：不依赖 libgcc 的 128 位除法；`u64` 除法直接用 GCC 生成的无符号
  除法即可（用户态链 `-lgcc`），或手写短除法。注意 `-O0` 下也要正确。
- **输出路径**：`uprintf` 只调 `user_write`，不经过任何缓冲层；0.2 之后 fd1 是
  `/stdout.txt`，语义不变。
- **失败诊断宏**（可选，放在 `user_assert.h`）：

```cpp
#define UFAIL(code, fmt, ...) do { uprintf(fmt "\n", ##__VA_ARGS__); user_exit(code); } while (0)
```

### 3.5 验收

1. 新建用户态 TCG 自检 app（`uprintf_selftest`，§8-10 拍板）：
   `%d/%u/%x/%X/%o/%c/%s/%p`、宽度/精度/左对齐/零填充、`LLONG_MIN`、空串、`(null)`、
   缓冲区恰好/差 1/为 0 的边界；**浮点** `%f/%e/%g` 覆盖 0/-0.0/整数/小数/大数/小数位、
   `nan/inf`、精度/宽度/`#`/`+`/空格、单精度提升、C99 截断返回值；期望串离线用
   宿主机 glibc 生成后内置进自检 app（不要求 guest 跑 libc）。
2. TCG `##KSH_READY##` 不回归；输出与现有手写 `Out` 逐字节一致（先拿 `uvfs`/`upc_futex`
   做影子对照）。
3. 多线程同时 `uprintf` 小行，无交错撕裂（每行在栈上拼好后一次/循环 write；
   不承诺跨线程原子，但不得共享缓冲）。
4. `uwrite_all` 面对 short write（可用模拟 fd 或内核压力场景）能补齐。

---

## 4. 轮子 B：统一 `_start`（构造 / 入口 / 析构）

### 4.1 目标语义

一次 `_start` 应当按固定顺序完成：

```
_start(asm)
  ├─ andq $-16, %rsp；保存入口 rsp（留给未来 argc/argv/envp/auxv）
  ├─ call __user_start
  │    ├─ (可选) .preinit_array 正序
  │    ├─ .init_array 正序                    ← C++ 全局构造
  │    ├─ 调用用户入口 int main(int argc, char** argv)
  │    ├─ 记录返回值
  │    ├─ __cxa_finalize(NULL) 或 atexit 链   ← C++ 全局析构（LIFO）
  │    ├─ .fini_array 逆序                    ← __attribute__((destructor)) 等
  │    ├─ 刷新输出（本设计无缓冲，无需额外 flush）
  │    └─ user_exit_raw(status)               ← exit(60) 原始 syscall
  └─ ud2（不可达兜底）
```

需要新增/明确的组件：

| 组件 | 说明 |
|---|---|
| `__dso_handle` | 每个可执行体一个空符号（`extern "C" void* __dso_handle = 0;` 或链接脚本提供），`__cxa_atexit` 的 `dso` 参数需要它 |
| `__cxa_atexit` | `int __cxa_atexit(void (*fn)(void*), void* arg, void* dso)`：注册进固定容量静态表；满时返回非 0 或按拍板终止 |
| `atexit` | 薄封装到 `__cxa_atexit`（或独立表） |
| `__cxa_finalize` | 按 LIFO 调用匹配 `dso` 的表项（`dso==NULL` 跑全部），跑过标记防重复 |
| `.fini_array` | 链接脚本显式收集，定义 `__fini_array_start/end`；运行时逆序调用 |
| 安全析构顺序 | 全局对象销毁顺序 = 构造逆序（`__cxa_atexit` 天然 LIFO）；`.fini_array` 与 atexit 的相对顺序按 GCC 实际产物对齐并写进注释 |
| 编译选项 | 去掉 `-fno-use-cxa-atexit`（让 GCC 发出 `__cxa_atexit` 注册）；**本轮同时去掉 `-fno-threadsafe-statics`**，实现 `__cxa_guard_acquire/release/abort`（与轮子 E 一起落地，§8-7） |
| 多线程限制 | 析构只在主线程/正常返回或主线程调用优雅退出时执行一次；0.1 的 `exit_group` 全组终止语义**不跑析构**（成员线程可能还在用全局对象），与 Linux `_exit` 一致；文档写明 |

### 4.2 `user_exit` 与优雅退出的边界

当前 `user_exit` / `user_exit_group` 是裸 syscall shim，37 个测试程序直接调用它们。
建议**不要**改变裸 shim 的语义，而是新增：

```cpp
[[noreturn]] void u_exit(int status);        // 正经析构退出：跑析构/atexit，再 user_exit(status)
[[noreturn]] void u_exit_group(int status);  // 先跑析构/atexit，再 user_exit_group(status)
[[noreturn]] void u_abort();                 // 写诊断到 fd2 后 ud2（留 #UD 现场）
```

- **2026-12-17 拍板**：保持「裸 `user_exit` + 新 `u_exit`」双轨；`u_exit` 才是正经
  （跑析构）退出，`user_exit` 语义不变（裸 syscall，对齐 Linux `_exit`）；
- 统一 `_start` 的 `main` 正常返回路径走 `u_exit(ret)`；
- `u_abort()` 按拍板用 **`ud2`**（不直接 `u_exit(134)`）；是否先 `uprintf` 到 fd2 诊断再
  `ud2` 保留（失败断言路径必须有可读诊断）；trap 后由内核按 #UD fault 结算；
- 既有 app 若调用 `user_exit`（裸退出）无析构；需要析构的 app 改调 `u_exit`；
- migration（§8-11）：新 app 直接用轮子，旧 app 按需迁移，不一次性改 27 个文件。

### 4.3 0.1 自建 runtime（0.0 完全抛弃）

设计方已拍板：0.0 完全抛弃，0.1+ 不再复用 `userland/0.0/runtime/runtime.cpp`
或 `userland/0.0/link/user_std.ld`。本轮第一跳把 0.1 从 0.0 解绑：

- `userland/0.1/runtime/` 自建完整 runtime：`crt0.cpp`（新 `_start` + 统一收尾）、
  `syscall_abi.cpp`（从既有 0.1 shim 补齐全部 `user_*` 裸 syscall 与
  `memcpy/memset/memmove/memcmp` 原语、`uabi_rw_anchor`），以及本轮所有轮子；
- `userland/0.1/link/user_std.ld` 独立链接脚本（从旧脚本演化，不再引用 0.0 路径）；
- `userland/0.1/CMakeLists.txt` 删除对 `../0.0/` 的 include / 源文件 / 链接脚本引用；
- 0.0 目录原样留作考古，零构建、零回归要求、不修旧 bug。

### 4.4 链接脚本改动

`userland/0.1/link/user_std.ld`（0.1 自有）需要：

- 新增 `.fini_array` 输出段（只读，放 `:text` 段），定义
  `__fini_array_start` / `__fini_array_end`，`KEEP(*(.fini_array .fini_array.*))`；
- 若支持 `.preinit_array` 同样显式收集（GCC 用户可执行体通常为空）；
- 确认 `.init_array` 已收（现状已有）；注意 `.fini_array` 不能再落成 orphan；
- 为 TLS 运行时预留/定义 `.tdata` 与 `.tbss` 的边界符号
  `__tdata_start/__tdata_end/__tbss_start/__tbss_end`（与 §4.5 TLS 轮子联动，
  不改变两个 PT_LOAD 的页对齐约束：TLS 初始化映像按 PT_LOAD 内数据段放置，
  TLS 块由运行时按线程复制/清零）；
- 若把新段加在 `.text` 的 `*(.text*)` 之后，两 LOAD 页对齐约束不变。

### 4.5 验收

1. 测试程序定义 3 个带构造/析构的全局对象（不同翻译单元最佳），构造顺序正序、
   析构顺序严格逆序，并在析构里用 `uprintf` 打印；`main` 正常返回后
   日志完整；probe 检查退出码。
2. `main` 调 `u_exit(7)` 同样触发析构且 exit=7。
3. `atexit`/`__cxa_atexit` 注册多个回调，LIFO 执行；容量边界用例明确行为。
4. `user_exit(3)` 裸退出不跑析构（若采用双轨方案），验证语义边界。
5. 0.1 全部 app 在新 runtime + 新链接脚本下重新构建通过（严格 ELF ABI 检查仍绿；
   全仓 grep 确认 `userland/0.1` 不再引用 `userland/0.0`）。
6. 无 `-fno-use-cxa-atexit` 下既有 0.1 全部 app 重新链接成功（缺 `__cxa_atexit`
   的话链接期会红，正好把依赖暴露出来）。

---

## 5. 本轮轮子 C/D/E：字符串原语 / TLS 运行时 / 线程同步

### 5.1 轮子 C：字符串/内存原语（`user_string.h`）

统一声明并实现，**0.1 自有 runtime 内一份**（0.0 的有无不再关心）：

- 内存：`memcpy / memmove / memset / memcmp / memchr`（GPR 版，`DF` 契约不变：
  `memmove` 反向路径 `std; rep movsb; cld`；入口/出口保证 `DF=0`）；
- 字符串：`strlen / strnlen / strcmp / strncmp / strcpy / strncpy / strcat /
  strncat / strchr / strrchr / strstr / strspn / strcspn`；
- 数值转换与排序（可同轮或紧随）：`strtol / strtoul / strtoull / atoi`、
  `qsort / bsearch`；
- 头文件名建议 `user_string.h`（内部 `#include` 自足，不依赖 libc 头）；
  `mem*` 符号名必须导出给编译器生成的调用（`extern "C"`），不能只做 inline。

验收：用户态 TCG 自检 app（§8-10）；`uvfs` 的 `same_bytes`、`mmap_mt` 的
`parse_u64_dec/hex` 等手写实现可替换；边界（`n=0`、重叠、未对齐、`INT64_MIN`）自检；
`-O0/-O2` 与 GCC 内建调用均不出现未定义符号。

### 5.2 轮子 D：TLS 运行时 + `errno`

内核能力已具备：`arch_prctl(ARCH_SET_FS)`（nr 158 class 0）、
`sparrow_thread_ctx.fs_base`、每任务 FS base 保存/恢复（见 `tls_fs_gs_0_1_draft.md`）。
缺的是用户侧封装：

1. **链接布局**：0.1 `user_std.ld` 显式收集 `.tdata` / `.tbss`，定义边界符号
   （`__tdata_start/__tdata_end/__tbss_start/__tbss_end`、对齐值 `__tls_align`）；
   x86_64 静态可执行默认 Local-Exec，访问形如 `%fs:-0xNN`，所以线程指针
   （TP）按 **x86_64 TLS Variant II** 放置：TP 指向 TLS 块末端（TCB），
   `.tdata/.tbss` 位于 TP 之前的负偏移。偏移算法**用真实 GCC 产物 +
   `readelf -lW`/`objdump` 校准**，不凭记忆写死。
2. **主线程 TLS（2026-12-17 拍板：早期 `mmap`）**：`_start` 在跑 `.init_array`
   之前用 `user_mmap` 申请 TLS 块（不依赖 `malloc`、不用静态 BSS 上限），拷贝
   `.tdata`、清零 `.tbss`，`arch_prctl(ARCH_SET_FS, tp)`；块大小按 `.tdata/.tbss`
   布局计算页对齐。
3. **worker 线程 TLS**：裸 `user_thread_spawn` 的调用方自己填 `ctx.fs_base`；
   若用轮子 E 的线程封装，由封装按 `gs_size`（默认 64 KiB，见 §5.3）`mmap`
   TLS 块 + 栈并在 trampoline 里设置 FS base 后调用户入口。
   **只给主线程建、不给 worker 建是错误实现**。
4. **`errno`（拍板：`__errno_location()` 宏）**：
   - 提供 `__errno_location()`（返回当前线程 TLS 里的 `int` 地址），头文件用
     `#define errno (*__errno_location())` 展开；每个线程独立、初始 0；
   - **不改变**既有 `user_*` 裸 shim 的「返回 `-errno`」契约（37 个 app 与
     0.2 测试都靠它判负）；POSIX 风格「失败返回 -1 并写 `errno`」留给
     §6.3 的 VFS/stdio 薄封装，在薄封装里做映射；
   - 线程退出/切核不串味（FS base 由内核按任务保存恢复）。
5. **能力表**：头文件 `user_tls.h` 扩展/保留 `arch_prctl` 声明；新增线程 TLS
   契约说明（或并入轮子 E 头）说明线程入口建 TLS 的约定。
6. **栈保护（拍板：本轮预留）**：TLS 布局中预留 `__stack_chk_guard` 槽；后续
   开 `-fstack-protector` 时直接可用（本轮不强制立即打开开关，但槽位与初始化
   契约先定）。
7. **静态局部 guard（拍板：本轮解禁）**：`__cxa_guard_acquire/release/abort`
   随轮子 E 落地，同时去掉 `-fno-threadsafe-statics`（见 §5.3）。

验收（用户态 TCG 自检 app，§8-10）：`thread_local` 普通变量、带构造/析构的
`thread_local`（若工具链需要 `__tls_init` 则支持）；主线程与多个 worker 同时读写
`errno`/TLS 变量互不串（`errno` 经 `__errno_location()` 宏验证）；跨 `nanosleep`
与切核后值保持；不同进程初始值正确（`.tdata` 复制、`.tbss` 清零）；
`__stack_chk_guard` 槽存在且每线程独立可写。

### 5.3 轮子 E：线程/同步封装

现状只有裸 `user_thread_spawn` / `user_futex_wait` / `user_futex_wake`；
`upc_futex`、`mmap_mt_test.h`、`umt_aff_getcpu` 各自手写 `spawn_thread`、
futex 信号量、sense barrier、clear_child_tid join。建议统一封装：

```c
/* user_thread.h（保留裸 user_thread_spawn；新增 u_* 轮子） */
typedef struct u_thread { ... } u_thread;
/* stack_size / gs_size 必须由调用方显式指定；传 0 套默认：
 *   stack_size = 8 MiB，gs_size = 64 KiB（TLS/GS 区）。 */
long u_thread_create(u_thread* th, void (*entry)(void*), void* arg,
                     unsigned long stack_size, unsigned long gs_size,
                     unsigned long cpu_mask);
int  u_thread_join(u_thread* th);
int  u_thread_detach(u_thread* th);

/* user_sync.h —— 内部 API，不冻结为 ABI，允许演进 */
typedef struct { ... } u_mutex;      /* futex 字 8 字节对齐；零初始化可用 */
typedef struct { ... } u_cond;
typedef struct { ... } u_sem;
typedef struct { ... } u_barrier;
void u_mutex_init(u_mutex*);  void u_mutex_lock(u_mutex*);  void u_mutex_unlock(u_mutex*);
void u_cond_init(u_cond*);    void u_cond_wait(u_cond*, u_mutex*);
                              void u_cond_signal(u_cond*);   void u_cond_broadcast(u_cond*);
int  u_cond_timedwait(u_cond*, u_mutex*, unsigned long timeout_us); /* 拍板：有 */
void u_sem_init(u_sem*, unsigned count);
void u_sem_wait(u_sem*); void u_sem_post(u_sem*);
int  u_sem_timedwait(u_sem*, unsigned long timeout_us);             /* 拍板：有 */
void u_barrier_init(u_barrier*, unsigned n); void u_barrier_wait(u_barrier*);
```

实现约束（2026-12-17 拍板已并入）：

- **API 归属**：`u_mutex/u_cond/u_sem/u_barrier` 只作 0.1+ 内部 API，**不冻结为
  ABI**，字段布局允许演进；`u_thread_create` 的两个尺寸字段显式指定
  `stack_size` 与 `gs_size`，传 0 分别取默认 8 MiB / 64 KiB；
- 线程封装负责：`mmap` 栈 + TLS/GS 块、填 `sparrow_thread_ctx`（`rip` 走封装
  trampoline → 设 FS/参数 → 调 `entry(arg)` → 线程退出）、`clear_child_tid`
  + futex join、结束后回收栈/TLS（`munmap`）；CPU 掩码透传；
- 同步原语基于 `user_futex_wait/wake` 与 `__atomic_*`，**零初始化可用**、
  不分配、不引入全局构造；`u_cond` 用 futex 序列号防丢唤醒；超时版
  `u_cond_timedwait` / `u_sem_timedwait` 必须实现（底层 futex `wake_off_us`
  已支持微秒级超时，返回 0/超时码/负 errno 语义写进头注）；
- 线程回调在**线程上下文**的最后动作是线程级 `exit(60)`，不要误用
  `exit_group`；主线程退出语义沿用 0.1 既有线程模型；
- 与轮子 D 的 TLS 自动初始化绑定（封装创建的线程自动有 TLS 和 `errno`）；
  裸 `user_thread_spawn` 仍保留给需要自管栈/没有 TLS 的测试；
- **静态局部 guard（本轮解禁）**：实现 `__cxa_guard_acquire/release/abort`
  （每 guard 8 字节，基于原子 + futex），并去掉 `-fno-threadsafe-statics`；
  多线程同时首次进入带静态局部对象的函数必须只构造一次、无死锁。

验收：`upc_futex` 的手写信号量/barrier/join 可被替换或有等价对照；
mutex 互斥、cond 不丢唤醒、sem 计数、barrier 多轮复用；多线程创建/join
无栈/TLS 泄漏（对照 FPA 页回收，或 mmap/munmap 计数）；join 等待不忙转。

---

## 6. libc 类轮子需求调研与优先级

按「本仓现有 app 的实际痛感 + 0.2/0.4 规划的可预见需求」排序。**P0 = 本轮（0.1+）
做；P1 = 0.2 前补；P2 = 0.4/0.5/1.0。**（0.0 已抛弃，不在任何优先级里。）

### 6.1 P0（本轮复用轮子，均只面向 0.1+ uelf）

| 轮子 | 需求证据 | 依赖 | 对应章节 |
|---|---|---|---|
| 0.1 自建 runtime / 链接脚本（切断 0.0 引用） | 0.1 当前编译 0.0 `runtime.cpp` 与 `user_std.ld`；0.0 已抛弃 | — | §2、§4.3/§4.4 |
| 格式化输出 `uprintf/usnprintf/uwrite_all` | 27 个文件手写 `Out`；`futex_pc_acceptance_draft.md` §1 点名 | `user_write` | §3 |
| 统一 `_start` / `.fini_array` / `__cxa_atexit` / `atexit` / `u_exit` | 0.1 已开 C++ 全局对象但只构造不析构；flags 显式关 cxa_atexit | 链接脚本 | §4 |
| **字符串/内存原语** `mem*/str*` + 数值解析 `strtol/qsort` | `mem*` 无声明、app 手写比较/解析循环 | 无 | §5.1 |
| **TLS 运行时 + `errno`** | 0.1 已有多线程但 `thread_local` 不可用、`errno` 无家可归 | `arch_prctl`、链接脚本、`_start` | §5.2 |
| **线程/同步封装** `u_thread/u_mutex/u_cond/u_sem/u_barrier`（含超时版） | `upc_futex`/`mmap_mt_test.h` 等手写信号量、屏障、join | futex、TLS 运行时 | §5.3 |
| **静态局部 guard** `__cxa_guard_*` + `-fthreadsafe-statics` | 0.1 多线程下 C++ 函数内静态对象；本轮解禁 | futex、原子 | §5.3 |
| 断言/诊断 `uassert/uabort` | 各 app 手写 `FAIL_STAGE`；`ufpu_*` 只有退出码 | printf | 统一失败写 fd2 + `ud2`（拍板） |
| 用户态 TCG 自检 app | §8-10 拍板：轮子测试归用户态 TCG app，不写宿主机单测 | 各轮子 | 命名/SCRIPT 入口在 W2 起逐个定 |

### 6.2 P1（0.2 前 / 与 0.2 并行：基础运行时补齐）

| 轮子 | 需求/理由 | 关键难点 | 备注 |
|---|---|---|---|
| **堆分配 `malloc/free/realloc/calloc` + `operator new/delete`** | 目前 app 只能静态数组/`mmap`；VFS 工具、容器化测试、字符串处理都需要动态大小 | 线程安全（可复用轮子 E 的 `u_mutex` 或原子/futex 锁）；`brk` 已有；对齐/合并/碎片；先做最小 size-class allocator | **2026-12-17 拍板：暂时不支持堆分配**。本轮不做，也不做 `operator new/delete`；后续需要时再开 |
| **外部分配器（jemalloc）移植评估** | `/home/PS/PS_git/jemalloc` 的 dev 分支已有 OS layer（`include/jemalloc/internal/os/{vm,time,mutex,cond,sigmask,cpu,file,process,error,fmt,overcommit}.h` + `os/posix/*` 等分发），把系统接触面集中到了 ~11 个小模块；但**不是「改几个调用」** | ① 必须新增 SparrowOS OS backend（`os/<os>/*` + 各分发器分支），并自备 configure 产物（`jemalloc_internal_defs.h` / `jemalloc_preamble.h` / 公开头，树里只有 `.in`）；② 依赖 `stdio/stdlib/string/strings/ctype/unistd/pthread/signal/sys/mman/sys/time/time/fcntl/math/errno/inttypes` 头与 `abort/atexit/strerror_r/getenv/qsort` 等；③ pthread mutex/key/cond/TLS/TSD、线程退出清理、`pthread_self/equal` 均需兼容层（0.1 本轮才落 TLS/线程轮子）；④ 内核 VM 契约不兼容：现有 `mmap` 拒绝 `MAP_FIXED`（0.2.2 `mmap_validate.h`）、`addr` 只是校验不当 hint 用、无 `MAP_NORESERVE`、无 `madvise`，而 jemalloc `os_vm_commit/decommit` 用 `MAP_FIXED` 原地 commit/decommit、purge 用 `madvise(MADV_DONTNEED)`；⑤ 无 `/proc`、无环境/初始栈 argv/envp、无 `clock_gettime`/`getpid`/CPU 数 syscall，需自定义 overcommit/time/cpu/process backend 并把 decay/background/prof/stats/dss/cxx 等砍掉或补依赖 | **本轮不做**。堆分配整体暂缓（§8-8），更不移植 jemalloc。jemalloc 仅在后续确实需要多 arena/tcache/抗碎片时再评估，前置至少：内核支持 `MAP_FIXED`/in-place reserve-commit-decommit 与 purge 语义（或接受改造 extent allocator）、用户态 pthread/TSD 线程退出清理、时间/CPU 数暴露；成本量级是「一个子系统移植 + 内核 VM 小改」 |
| **时间** | 只有 `nanosleep`；日志时间戳靠 `uexec` 外部加；VFS/文件时间需落时间 | 内核 `clock_gettime` 未实现（见 uabi §5.2 建议）；先用 TSC/RDTSCP 给 monotonic 用户侧近似需内核保证跨核一致 | 与内核调用节奏绑定，先调研 |

### 6.3 P2（0.2 后 / 0.4 / 0.5 / 1.0）

| 轮子 | 触发时点 | 说明 |
|---|---|---|
| POSIX 文件薄封装 `open/read/write/close/lseek/fstat/stat/mkdir/...` | 0.2 VFS 稳定后 | 直接映射到已有 `user_*` shim，返回 `-1` + 设 TLS `errno`；不重造 syscall 语义 |
| `stdio` 子集 `FILE*` / `fprintf/fopen/fclose/fgets/fwrite` | 0.2 有 shell/工具后 | 先做无缓冲或行缓冲薄层；禁止把完整 stdio 缓冲状态机提前塞进 0.1 |
| 进程/信号封装 `fork/execve/wait4/pipe2/signal` | 0.4 多进程代 | 依赖 0.4 ABI（见 uabi §7） |
| 网络 socket 封装 | 0.5 网络代 | 同样先薄封装 |
| 随机 `getrandom` / `AT_RANDOM` 用户侧 | 与 `initial_stack_auxv` / 栈保护联动 | 内熵源由设计方定（RDRAND/RDSEED/TSC 混合，见 libc_capability §7-5） |
| libm 子集 | 有真实消费者再做 | 自行实现 sqrt 等，不链 libm；**浮点格式化已上移本轮 P0（§3）** |
| locale/宽字符/`iconv`/动态链接/完整 libc | 1.0 | 直接转 musl/glibc 兼容路线（uabi §9），不自造 |

### 6.4 明确**不做**（0.9 前保持 scaffold）

- 完整 stdio 缓冲/格式化状态机、locale、宽字符、`printf` 全部扩展；
- 完整 pthread / POSIX 信号状态机 / System V IPC；
- 动态链接器、`PT_INTERP`、`dlopen`；
- 任何「为了像 libc 而像 libc」的兼容桩。没有消费者的 API 不提前占符号——
  1.0 接真 libc 时符号若冲突，反而增加替换成本；
- 任何为 0.0 保留的兼容层或双份 shim（0.0 已抛弃）。

---

## 7. 建议施工切片（供设计方拍板顺序）

**本轮（0.1+ 复用轮子）= W1–W7**；W8+ 为后续（**堆分配暂不做**）。

| 切片 | 内容 | 前置 | 验收 |
|---|---|---|---|
| **W0** | 本调研文档 + 2026-12-17 待拍板逐条回答写入 | — | 已拍板（见 §8） |
| **W1** | 0.1 自建 runtime 骨架：切断 `userland/0.1` 对 `userland/0.0` 的全部引用；0.1 `link/user_std.ld`；`syscall_abi.cpp` 承接全部 `user_*` shim 与 `uabi_rw_anchor`；陈旧 `_start` 迁入 `crt0.cpp` | — | 0.1 全部 app 编译/链接/严格 ELF ABI 检查绿；grep 无 0.0 引用 |
| **W2** | `uwrite_all` + `usnprintf/uvsnprintf` + `uprintf/ueprintf`（**含单/双精度 `%f/%e/%g`、C99 语义**）+ `uassert/uabort`（`u_abort` 用 `ud2`） | W1 | §3.5 的 `uprintf_selftest`（用户态 TCG app）；至少一个既有 app 换用做回归 |
| **W3** | 轮子 C：`user_string.h` + `mem*/str*` + `strtol/qsort` | W1 | 用户态 TCG 自检 app；替换手写 `same_bytes`/解析循环 |
| **W4** | 轮子 B：统一 `_start`（`.init_array` → 经典 `main(argc,argv)` → `__cxa_atexit/atexit` → `.fini_array` 逆序）+ `u_exit`（正经析构） | W1（析构里要能打印则等 W2） | §4.5 用户态 TCG app；0.1 全部 app 重新链接绿 |
| **W5** | 轮子 D：TLS 运行时 + `errno`（链接脚本 `.tdata/.tbss`；主线程早期 `mmap` TLS 块；`__errno_location()` 宏；预留 `__stack_chk_guard` TLS 槽；worker TLS 契约） | W4（`_start` 先建 TLS） | §5.2 用户态 TCG app；多线程 `thread_local`/`errno` 隔离 |
| **W6** | 轮子 E：`u_thread`（显式 `stack_size`/`gs_size`，0→8 MiB/64 KiB）+ `u_mutex/u_cond/u_sem/u_barrier`（内部 API，含 `u_cond_timedwait`/`u_sem_timedwait`）+ `__cxa_guard_*` 并开 `-fthreadsafe-statics`（自动建 TLS） | W5（封装线程自动 TLS） | §5.3 用户态 TCG app；静态局部并发初始化只构造一次；替换/对照 `upc_futex` 手写原语 |
| **W7** | 新 app 直接用轮子；**旧 app 按需迁移**（不一次性改 27 个文件，§8-11） | W2/W3/W5/W6 | 迁移过的 app 输出逐字节一致、行为不回归 |
| **W8（暂缓）** | 堆分配 / `operator new/delete` / 时间 / VFS / stdio 薄封装：**堆分配本轮不做**；后续按 0.2 实际需要逐个开 | 设计方另行拍板 | — |

每个切片单独 commit，message 写清「设计方反馈 / 修正」；跨切片的公共头改动单独
refactor commit，不与功能混在一起（宪法 §7.2）。

---

## 8. 已拍板（2026-12-17 设计方逐条回答，已并入正文）

1. **命名与头文件位置** —— ✅ 采纳：`u*` 前缀；头文件放 `userland/0.1/include/`，
   将来抽 `userland/common/`。
2. **退出双轨** —— ✅ 新增 `u_exit` 表示正经析构退出；`user_exit` 保持裸退出。
3. **printf 首版范围** —— ✅ **必须支持单精度/双精度浮点打印**（`%f/%e/%g` 等，
   0.1 有 FPU）；`usnprintf` 采用 **C99 snprintf 语义**（截断返回本应写入长度）。
   仍不做 `%n` / locale / 宽字符。
4. **入口签名** —— ✅（2026-12-24 修订）采用经典 C++ 入口
   `int main(int argc, char** argv)`：内核初始栈已传 `argc/argv/envp/auxv`，
   `_start` 解析 `argc/argv` 后调用 `main`，返回值走 `u_exit(ret)`；
   不再使用旧 `void user_main()` 与 `user_argc/user_argv`。
5. **TLS 布局细节** —— ✅ 主线程 TLS 块用**早期 `mmap`**（不用静态 BSS 预留）；
   worker TLS 块由轮子 E 分配（`mmap`）；`errno` 采用
   **`__errno_location()` 宏展开**（非 `__thread int`）；**预留
   `-fstack-protector` / `__stack_chk_guard` 的 TLS 槽**。
6. **线程/同步 API** —— ✅ `u_thread` 接管栈+TLS 分配，`stack_size` 和 `gs_size`
   两个字段都显式指定，传 0 套默认值 **8 MiB / 64 KiB**；
   `u_mutex/u_cond/u_sem/u_barrier` **只作内部 API，不冻结 ABI，允许演进**；
   超时版 `u_cond_timedwait` / `u_sem_timedwait` **要做**（底层 futex 支持）。
7. **静态局部 guard** —— ✅ **本轮解禁**：随轮子 E 开 `-fthreadsafe-statics` 并实现
   `__cxa_guard_*`。
8. **堆分配策略（P1）** —— ✅ **暂时不支持堆分配**（本轮及后续 W8 均暂缓；jemalloc
   同样不移植，评估见 §6.2）。
9. **`uabort` 行为** —— ✅ 用 **`ud2`**（留 #UD 现场；不在 `u_abort` 里直接
   `u_exit(134)`）。
10. **轮子测试归属** —— ✅ **用户态 TCG 自检 app**（`u*_selftest` 形态；不写宿主机
    单测；SCRIPT 入口随 app 逐个定）。
11. **旧 app 迁移节奏** —— ✅ 新 app 直接用轮子，**旧 app 按需迁移**（不一次性统一
    替换 27 个文件）。

> 备注：第 6 条原文写作 `stack_size` 和 `gs_size`，本文按此命名记录（TLS/GS 区
> 默认 64 KiB）；实现时若字段语义需要细分，再在 W6 头文件头注校准。
---

## 9. 参考锚点

- 现状代码（仅考古/待切断）：`userland/0.0/runtime/runtime.cpp`、
  `userland/0.0/link/user_std.ld`、`userland/0.1/CMakeLists.txt`（仍在引用 0.0）、
  `userland/0.1/include/{user_tls,user_thread,user_futex,user_cpu,mmap_mt_test}.h`
- 典型重复实现：`userland/0.1/apps/upc_futex/main.cpp`（`struct Out` + 手写信号量）、
  `userland/0.1/apps/mmap_mt/main.cpp` + `include/mmap_mt_test.h`（`Out`/barrier/join）、
  `userland/0.1/apps/uvfs/main.cpp`（`emit`/`FAIL_STAGE`/`same_bytes`）
- 规划与约束：`uabi_versioning_draft.md` §4/§9/§12、`user_program_profile_v0.0_draft.md`
  §2/§6、`libc_capability_0_1_draft.md` §4/§5、`console_ring_0_1_draft.md` §12、
  `initial_stack_auxv_study_draft.md` §4/§5、`tls_fs_gs_0_1_draft.md` §4/§6、
  `futex_pc_acceptance_draft.md` §1、`fpu_0_1_0_roadmap_draft.md` §3
