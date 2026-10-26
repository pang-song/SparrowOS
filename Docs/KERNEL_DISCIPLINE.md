# KERNEL_DISCIPLINE.md — SparrowOS 内核工程纪律

> 约束对象：AI（Raven / OpenCode 等），非人类开发者
> 定位：`opencode.jsonc` 的 system prompt 注入文件 —— **只写「必须怎么做」，不写「现状长什么样」**
> 配套参考（源码树 / 头文件索引 / 链接布局 / 测试清单 / 事故完整复盘）
> → `Docs/KERNEL_REFERENCE.md`，需要时再查，不注入 prompt
> 状态：draft（等待确认）— 2026-10-26

---

## 零、红线速览

| # | 红线 | 详见 |
|---|------|------|
| 1 | `kernel.elf` / `init.elf` 只用 **g++** 构建；`build/`（clang++）禁止用于启动验证 | §1.2 |
| 2 | 零标准库：禁 libc / libc++ / STL | §3.1 |
| 3 | 禁 RTTI、C++ 异常、全局 C++ 构造函数、TLS、PIC、红区、栈保护 | §3.4 |
| 4 | 每个子系统 = CMake OBJECT 库，各自注入 kernel.elf / init.elf | §1.3 |
| 5 | 内核函数一律返回 `KURD_t`（uint64_t 五层编码），不自造错误码 | §3.2 |
| 6 | 头文件 `#pragma once`，包含路径相对 `src/include/` | §2.2 / §2.4 |
| 7 | 接口签名、KURD 拓扑、外部依赖由设计方拍板，AI 只出草案 | §5 |
| 8 | 不用 token 压缩类 skill；设计意图与踩坑记录必须落文档/注释 | §6 |

---

## 一、构建纪律

### 1.1 工具链

| 工具 | 要求 |
|------|------|
| CMake | ≥ 3.15 |
| C | C23（`-std=c23`） |
| C++ | C++23（`-std=c++23`） |
| 编译器 | **GCC g++（强制，见 §1.2）** |
| 汇编 | NASM，`-f elf64`，带 DWARF |
| 外部库 | gnu-efi（`outsbmodules/` submodule） |

### 1.2 编译器纪律 — kernel.elf / init.elf 一律用 g++

1. 两个 freestanding 内核镜像**只用 g++（GCC）**；现成构建目录 `build-gcc/`。
2. `build/` 当前是 clang++ 配置：**禁止**用于 TCG/QEMU 启动验证，也禁止把它的
   `kernel.elf` / `init.elf` 拷到源码根目录当测试输入。
3. 本条只约束这两个镜像；宿主单测（`src/tests/`）用 clang++ 还是 g++ 不受限。
4. 若将来要恢复 clang++，必须**同时**改两处 + 重跑 TCG（只换编译器 = 禁止）：
   - `kld.ld`：把 `.ltext` / `.lrodata` / `.ldata` 显式收进对应输出段，
     或给 `.ltext` 独立 RX PT_LOAD，不能留成 orphan；
   - `src/init/phase_3a.cpp` 的 `k_sec_targets` / `sec_name_hit`：
     必须匹配 `.ltext*`（或直接按 PT_LOAD 映射），不能只认 `.text`。

**根因（2026-10-26 TCG 事故）**：clang++ 把函数拆进 `.ltext` → `kld.ld` 当 orphan
丢弃 → init Phase 3a 只映射 `.text` → 跳转后首条取指 #PF → 异常链 0x8 → 0xd →
三重故障。完整复盘见 `Docs/KERNEL_REFERENCE.md`。

**启动验证前必检（不过就停）：**

```sh
nm -n kernel.elf | grep -E 'wrmsr_func|_kernel_Init'   # 地址必须落在 .text 输出区间
readelf -SW kernel.elf | grep -E '\.text|\.ltext'      # 出现 .ltext 立即停止测试
```

### 1.3 模块化构建

```
每个子系统 = CMake OBJECT 库 → 注入 kernel.elf / init.elf
src/<module>/CMakeLists.txt 定义 Xxx_module OBJECT 库
根 CMakeLists.txt 用 add_subdirectory() + $<TARGET_OBJECTS:Xxx_module> 组装
```

**每个 OBJECT 库必须带的编译选项：**

```
-nostdlib -ffreestanding
-fno-use-cxa-atexit -fno-exceptions -fno-threadsafe-statics
-fno-builtin -fno-rtti -fno-PIC
-mgeneral-regs-only -mno-red-zone -fno-stack-protector
-DKERNEL_MODE -DPGLV_4
-DPRINT_OUT                     # 仅需要 kout 输出的模块
$<$<CONFIG:Debug>:-g -O0 -gdwarf-4>
$<$<CONFIG:Release>:-O2>
```

### 1.4 两 ELF 世界

| 镜像 | 入口点 | 链接脚本 | 职责 |
|------|--------|----------|------|
| `init.elf` | `_init_entry` | `init.ld` | UEFI boot → 探硬件、建页表、加载 kernel.elf |
| `kernel.elf` | `_kernel_Init` | `kld.ld` | 运行时内核：调度器、驱动、内存管理 |

两者独立编译、独立链接；kernel.elf 基址由 `PAGE_LEVEL_4 = 0xFFFF800000000000` 映射到高半区。

### 1.5 链接纪律

- `-nostdlib -static -lgcc`
- `-Wl,--build-id=sha1`（内核）
- `--wrap=__stack_chk_fail`（劫持到 panic）
- `.ld` 一律放仓库根；模块级自建（如 `pid_module.ld`）属特例

---

## 二、目录与命名纪律

### 2.1 目录职责（顶层速查，完整树见 KERNEL_REFERENCE）

```
src/arch/x86_64/     架构相关（boot / core_hardwares / Interrupts / Processor / panic）
src/firmware/        ACPI、UEFI RT 服务
src/include/         全局头文件根（等价于 include 路径的 "/"）
src/init/            init.elf 源码（UEFI 世界）
src/kmods/           内核模块框架
src/memory/          内存管理实现
src/scheduler/       调度器实现
src/tests/           测试（宿主编译，不受内核工具链约束）
src/utils/           工具实现
src/virtualzition_about/  虚拟化相关
```

规则：**架构相关代码进 `arch/x86_64/`，通用实现进对应功能目录**；新目录先问设计方，
不自行开辟层级。

### 2.2 头文件路径

全局头文件根 = `src/include/`，所有包含都相对它写：

```cpp
#include "Scheduler/task.h"              // → src/include/Scheduler/task.h
#include "arch/x86_64/abi/base.h"        // → src/include/arch/x86_64/abi/base.h
#include "util/lock.h"                   // → src/include/util/lock.h
#include "memory/AddresSpace.h"          // → src/include/memory/AddresSpace.h
```

### 2.3 命名约定

| 项目 | 风格 | 示例 |
|------|------|------|
| 文件/目录 | snake_case | `per_processor_scheduler.cpp` |
| 类名 | PascalCase（历史遗留允许混写） | `NVMe_Controller`, `per_processor_scheduler` |
| 方法/字段 | snake_case | `set_ready()`, `belonged_processor_id` |
| 常量/宏 | UPPER_SNAKE_CASE | `LOCKED`, `BQ_ID_INVALID`, `PGLV_4` |
| 枚举/枚举值 | 混合 | `event_type_t { init, run_kthread, wait_io }` |
| 命名空间 | 单层小写 / 嵌套 | `NVMe::`, `HPET::regs::`, `Ktemplats::` |

**不改既有命名风格**：新代码跟随所在文件，不借改动顺手重命名。

### 2.4 头文件规范

```
#pragma once          ← 强制，不用 #ifndef 守卫
#include <...>         ← 系统头（极少）
#include "..."           ← 项目头，相对 src/include/
```

---

## 三、编码纪律

### 3.1 零标准库依赖

SparrowOS 是 freestanding 内核，**禁 libc / libc++ / STL**：

| 标准特性 | 替代 |
|----------|------|
| `malloc`/`free` | `kpoolmemmgr` |
| `<vector>` / 链表 | `Ktemplats::list_doubly`, `rb_map`, `sparse_table_2level` |
| `<mutex>` | `spinlock_cpp_t` 等（§3.3） |
| `<string>` | 裸指针 + 长度 |
| `new`/`delete` | placement new（`src/init/init_heap_v3.cpp`） |
| `<iostream>` | `kout` / `printk` 栈 |
| 异常 / RTTI | 编译期已禁（§3.4） |

### 3.2 KURD 错误模型

```
module_code → in_module_location → event_code → result → reason
```

内核函数一律返回 `KURD_t`（`uint64_t` 编码）。**模块拓扑由设计方编排，AI 只按拓扑
生成枚举**，不自造 module_code / event_code / reason。详见 `Docs/ModuleErrorTree.md`
与 `src/include/abi/os_error_definitions.h`。

### 3.3 锁纪律

锁类型（`src/include/util/lock.h`）：

```
spinlock_cpp_t                       简单自旋锁
spinrwlock_cpp_t                     读写锁
interrupt_guard                      进入关中断，退出还原
enable_interrupt_guard               对偶：进入开中断（RPC 等待段）
spinlock_interrupt_about_guard       先 cli 再 lock；退出先 unlock 再还原 IF
spinrwlock_interrupt_about_{read,write}_guard   同上，读写两版
spintrylock / spintrylock_*_guard    trylock 变体
```

**硬规则：**

- 临界区一律「先关中断，再上锁」。**禁止**「先 lock 再 cli」——普通自旋锁不认 CPU，
  同核中断重入同一把锁会自旋等自己（自死锁）。
- `reentrant_spinlock_cpp_t` / `reentrant_*_guard` 已弃用（commit c4a7438），不再新增调用点。
- 持有 IF=0 临界区时，不得用 `enable_interrupt_guard` 去开中断。

**已知锁序约束：**

```
bq_lock (RW) > qlock (per-BQ) > task_lock > sched_lock
cq_wq_lock > sq_lock                // NVMe
wq_lock → task_lock                 // block_queue，两方向统一
```

新锁必须先落锁序文档再写代码；拿不准就上报，不靠“应该不会死锁”赌。

### 3.4 禁止清单

```
❌ RTTI（dynamic_cast / typeid）
❌ C++ 异常（try / catch / throw）
❌ 栈保护（-fstack-protector）
❌ 线程局部存储（TLS）
❌ PIC / PIE
❌ 红区（必须 -mno-red-zone）
❌ libc / libc++ 标准库函数
❌ 全局 C++ 构造函数（静态初始化顺序未定义）
   → 用 placement new 手动初始化全局对象
```

libgcc：允许（整数除法、memcpy 等底层辅助）；`__stack_chk_fail` 只允许经 `--wrap` 劫持到 panic。

### 3.5 ASM 纪律

- 后缀 `.asm`，NASM elf64，带 DWARF debug symbols
- 搜索路径：`-I src/ -I src/arch/x86_64/boot/`
- 入口/异常/原子操作的汇编集中在既有文件，不新开“临时 asm”

---

## 四、已知陷阱（考古已确认，别重踩）

| 陷阱 | 处理 |
|------|------|
| `linker_for_kernel.ld` 存在但**未使用** | 改链接行为只动 `kld.ld` / `init.ld` |
| `init_v4.ld` 已存在但**未接入构建**（`cmake/link-options.cmake` 仍用 `init.ld`） | 启动验证只认构建实际引用的脚本，不混用 |
| `src/include/init/` 与 `src/include/arch/x86_64/init/` 边界模糊 | 放之前先看同层既有头文件，别重复造 |
| 部分内核模块直接 `#include <efi.h>` | 属欠债，**不扩散**；新代码不引入 EFI 依赖 |
| `PRINT_OUT` 宏只在部分模块定义 | 新模块默认不加，需要输出时问设计方 |
| `outsbmodules/tinySTL` 疑似不活跃 | 不使用、不拆除，等设计方决策 |
| `-fno-use-cxa-atexit`：全局析构永不执行 | 资源释放靠显式调用，不依赖析构 |

---

## 五、角色边界

| 职责 | 负责方 |
|------|--------|
| 构建配置、接口签名 | 设计方确认，AI 出草案 |
| 模块 CMakeLists.txt | AI 生成，设计方审核 |
| KURD 错误树拓扑 | 设计方编排，AI 生成枚举代码 |
| 纪律文档维护 | AI 考古推断 → draft → 设计方确认 → spec |
| 外部依赖决策 | 设计方拍板 |

设计方否决后不争论，把否决理由写进 commit message。

---

## 六、AI 协作纪律

> 约束对象：AI（Raven / OpenCode 等），非人类开发者。

### 6.1 拒绝 token 压缩类 skill

本项目的维护/重构与学习性开发中，**一律拒绝 token 压缩类 skill**（caveman、ADHD
类降效/压缩等）。省 token 不利于人机思维上下文对齐：维护工作的本质是对齐设计意图、
历史决策、踩坑记录，压缩即丢弃对齐材料，偏差难以察觉。本项目看重内部设计与维护者
视角，不是只看结果（许愿式编程）。

### 6.2 思维可见性

代码与文档应能体现推理过程与设计意图，便于设计方审查思路；不追求「最小改动、最短
输出」。设计意图、决策依据、踩坑记录要落到文档/注释里，而不是只留在对话里。

### 6.3 文档定位

- 本文件 = **规则**（system prompt，保持精简；事实性内容一律外链 `KERNEL_REFERENCE.md`）
- `Docs/KERNEL_REFERENCE.md` = **考古事实**（可滞后于代码，随代码同步更新）
- 设计草案 → `_draft.md`；编译 + 测试 + 冷却后才升 `_spec.md`（生命周期见工作区 `HISTORIAN.md`）

---

*所有纪律点均需设计方确认后升为 spec。*
