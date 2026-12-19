# CONSTITUTION.md — SparrowOS 内核工程宪法

> 约束对象：AI（Raven / OpenCode 等），非人类开发者
> 定位：`opencode.jsonc` 的 system prompt 注入文件 —— **只写「必须怎么做」，不写「现状长什么样」**
> 性质：**活宪法** —— 在实践中迭代修宪（编译 / TCG / 踩坑都会改它）；每次修订单独 commit，
> 理由写进 message；本文件不走 draft→spec 冻结
> 沿革：KERNEL_DISCIPLINE.md（2026-07-14 创立）→ CONSTITUTION.md（2026-10-26 更名）
> → 2026-12-18 架构卫生大修宪（顶层目录/统一 build 树/测试分层/AI 时代测试纪律）
> 配套参考（源码树 / 头文件索引 / 链接布局 / 测试清单 / 事故完整复盘）
> → `Docs/KERNEL_REFERENCE.md`，需要时再查，不注入 prompt
> 锁的分法/锁序/登记表 → 独立档案 `Docs/LockDiscipline.md`
> commit 粒度与 message 细则 → 本文 §七；CI/验证入口 → 本文 §八
> 用户态主线（UABI 路线图/版本规划）→ `Docs/SparrowOS_user_call/uabi_versioning_draft.md`，
> 按需读取、不注入 prompt；版本纪律硬约束 → 本文 §九

---

## 零、红线速览

| # | 红线 | 详见 |
|---|------|------|
| 1 | `kernel.elf` / `init.elf` 只用 **g++** 从 `build/kernel/` 产出；非该树/旧 clang 产物禁止用于启动验证 | §1.2 / §1.7 |
| 2 | 零标准库：禁 libc / libc++ / STL | §3.1 |
| 3 | 禁 RTTI、C++ 异常、全局 C++ 构造函数、TLS、PIC、红区、栈保护 | §3.4 |
| 4 | 每个子系统 = CMake OBJECT 库，各自注入 kernel.elf / init.elf | §1.3 |
| 5 | 成熟接口返回 `int` 负 errno（标准 `<cerrno>` 的 `E*`），非成熟内部接口可用 `SRC_LOC()`/`loc_code_t`；禁止自造错误码 | §3.2 |
| 6 | 锁改动必须在同一 commit 内同步 `Docs/LockDiscipline.md`（分法/锁序/登记表） | §3.3 |
| 7 | 头文件 `#pragma once`，包含路径相对 `src/include/` | §2.2 / §2.4 |
| 8 | 接口签名、错误语义契约（负 errno 集合/重试/副作用）、外部依赖由设计方拍板，AI 只出草案 | §5 |
| 9 | 不用 token 压缩类 skill；设计意图与踩坑记录必须落文档/注释 | §6 |
| 10 | 一次交互一个逻辑变更；重构与功能不混 commit；message 只写 what/why/ref | §7 |
| 11 | 每一跳 commit 必须可编译，目标过 TCG 摸到运行时（`RESULT=KSHELL`） | §7.4 |
| 12 | 仓库分工：kernel 仓只放代码与纯工程文档；实机实验报告、机器隐私数据（MAC / 序列号 / IP / 凭据）、寄存器与内存原始采样、日志路径一律进 `real_mechain_test` 仓 | §7.8 |
| 13 | 禁止「清零代替构造」：非平凡类型必须真构造；结构体清零一律 `__builtin_memset(&obj, 0, sizeof obj)`，由 `-Werror=class-memaccess` 兜底 | §3.4 |
| 14 | UABI 版本纪律：major/minor/patch 触发条件、同 major 兼容、新调用只追加不复用；路线图按需读 `uabi_versioning_draft.md`，不注入 prompt | §9 |
| 15 | FPU：调度器接管后内核禁止任何向量寄存器指令；状态只在用户任务 `xsave_area`，`gs_complex_t` 不持 per-CPU 画布；kthread 不提供 RAII 借 FPU 通道 | §3.4.2 |
| 16 | 顶层卫生：编译中间树统一 `build/`、发布产物统一 `out/`；构建链宿主工具归 `host_tools/`（子 CMake 受根 CMake 管辖），开发/取证工具归 `dev_tools/`；禁止新增散落 `build-*` 顶层目录或源码内构建产物 | §1.7 / §2.1 |
| 17 | 测试分层：`tests/host/` 宿主单测、`src/tests/` 只留必链 `kernel.elf` 的内核态测试、运行期 `.tmt`/kshell 脚本统一 `scripts/kshell/`；0 扇出纯逻辑优先现场临时测试、测完即弃 | §2.5 |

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

1. 两个 freestanding 内核镜像**只用 g++（GCC）**。唯一合法构建入口是
   `scripts/build_image.sh`：
   - 固定构建目录 `build/kernel/`、固定生成器 Ninja；
   - `CMAKE_CXX_COMPILER=/usr/bin/g++`；
   - 构建链宿主工具由 `host_tools/CMakeLists.txt`（受根 CMake 管辖）统一
     定义，产物落在 `build/kernel/host_tools/`（`ksym_producer` /
     `ksym_inspect` / `src_loc_dumper` 仍在 `build/kernel/` 根）。
   **TCG/KVM 读取的产物位置**：
   - `build/kernel/kernel.elf`
   - `out/human/init.elf`
   - `out/human/initramfs.img`
2. `build/` 是统一的编译中间树根：`build/kernel/`（g++/Ninja，唯一内核构建树）、
   `build/userland/`、`build/spdb/` 等各自独立；旧 clang++ 的 `build/` 树已删除。
   **禁止**把任何非 `build/kernel/` 产出的 `kernel.elf` / `init.elf` 拷到测试路径当输入
   （测试产物只认 `build/kernel/` + `out/human/`）。
3. 本条只约束这两个镜像；宿主单测（`tests/host/`）用 clang++ 还是 g++ 不受限。
4. 若将来要恢复 clang++，必须**同时**改两处 + 重跑 TCG（只换编译器 = 禁止）：
   - `src/kld.ld`：把 `.ltext` / `.lrodata` / `.ldata` 显式收进对应输出段，
     或给 `.ltext` 独立 RX PT_LOAD，不能留成 orphan；
   - `src/init/phase_3a.cpp` 的 `k_sec_targets` / `sec_name_hit`：
     必须匹配 `.ltext*`（或直接按 PT_LOAD 映射），不能只认 `.text`。

**根因（2026-10-26 TCG 事故）**：clang++ 把函数拆进 `.ltext` → `src/kld.ld` 当 orphan
丢弃 → init Phase 3a 只映射 `.text` → 跳转后首条取指 #PF → 异常链 0x8 → 0xd →
三重故障。完整复盘见 `Docs/KERNEL_REFERENCE.md`。

**启动验证前必检（不过就停）：**

```sh
nm -n build/kernel/kernel.elf | grep -E 'wrmsr_func|_kernel_Init'   # 地址必须落在 .text 输出区间
readelf -SW build/kernel/kernel.elf | grep -E '\.text|\.ltext'      # 出现 .ltext 立即停止测试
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
-fno-rtti -fno-PIC
-mgeneral-regs-only -mno-red-zone -fno-stack-protector
-DKERNEL_MODE -DPGLV_4
-DPRINT_OUT                     # 仅需要 kout 输出的模块
$<$<CONFIG:Debug>:-g -O0 -gdwarf-4>
$<$<CONFIG:Release>:-O2>
```

**`-Werror=class-memaccess` 是强制项（2026-11-18 修宪）**，在
`cmake/compile-options.cmake` 的 `CMAKE_CXX_FLAGS` 里全局设置，覆盖所有
CMake 目标（含宿主工具）；不要在各模块 CMakeLists 里再重复写，也不要
按构建类型关掉。口径与写法见 §3.4.1。

**`-fno-builtin` 已移除（2026-11-18 修宪）。** 理由：它把 `memcpy` /
`memmove` / `memset` / `memcmp` 从编译器视野里摘掉——既不做常量长度内联，
也不报 `-Wrestrict` / `-Wstringop-overflow`。名字标准化之后，这些函数由
`src/arch/x86_64/wheels.asm` 自备（GPR-only、`rep movs/stos`、DF 恒 0），
init / panic / kernel 三镜像同源，不落 libgcc 的 SSE 实现；宿主测试与工具
用 libc 同名符号，语义一致。若将来有镜像不链 `wheels.asm`，必须自行提供
这四个符号，否则在链接期报未定义（优于静默生成 SSE 的 libgcc 版本）。

**例外（2026-10-31 修宪）：`init.elf` 自身的源文件不受 `-mgeneral-regs-only` 约束。**

`init` 是一次性 BSP 的独舞：单核、无调度、无上下文切换，跑完直接把控制权交给
kernel。GPR-only 保护的两件事（FPU 状态要保存、内核态不许碰 FPU）在这里都不成立，
纪律反而挡住向量化等正经手段。

- 构建层：`target_compile_options(init.elf PRIVATE -msse2)` 把 xmm 打开；
  `-mgeneral-regs-only` 在 `x86_kflags` 里原样保留，**OBJECT 库与 kernel.elf 照旧受约束**。
- 前提（缺一不可）：`init_entry.asm` 在 `call init_main` 之前自证并打开 FPU/SSE
  （`clts` / `CR0.EM=0` / `CR4.OSFXSR|OSXMMEXCPT=1` / `fninit`），且 `bsp` 横幅把
  `CR0.TS/EM`、`CR4.OSFXSR/OSXMMEXCPT` 打进日志第一屏。没有这两条，"固件留给我们
  FPU 可用"就是一条未经检查的假设。
- 边界：AVX/ymm **未开**（XCR0 的 YMM 位固件通常没给，动了要自己 `xsetbv`）。
  要开必须单独一笔，并在同一 commit 里补 banner 的 `cr4.osxsave/avx` 判据与真机验证。
- 本例外只覆盖 `init.elf`；`kernel.elf` 侧的 FPU 边界见 §3.4.2（运行时禁止，
  仅 boot 模板生成例外）。

### 1.4 两 ELF 世界

| 镜像 | 入口点 | 链接脚本 | 职责 |
|------|--------|----------|------|
| `init.elf` | `_init_entry` | `src/init/init_v4.ld` | UEFI boot → 探硬件、建页表、加载 kernel.elf |
| `kernel.elf` | `_kernel_Init` | `src/kld.ld` | 运行时内核：调度器、驱动、内存管理 |

两者独立编译、独立链接；kernel.elf 基址由 `PAGE_LEVEL_4 = 0xFFFF800000000000` 映射到高半区。

### 1.5 链接纪律

- `-nostdlib -static -lgcc`
- `-Wl,--build-id=sha1`（内核）
- `--wrap=__stack_chk_fail`（劫持到 panic）
- `kernel.elf` / `init.elf` 只认 `src/kld.ld` / `src/init/init_v4.ld`；其它前代链接脚本已从 git 删除

### 1.6 构建入口与并发禁令

1. **唯一入口是 `scripts/build_image.sh`**。裸 `cmake --build` / 裸 `make`
   属专家模式：能编译，但不保证锁、不保证产物发布位置。
2. **同一项目目录树同一时刻只允许一个构建**：
   - 树锁 `<repo>/.build.lock`，`flock -n`，**fail-fast**，不等待、不重试；
   - loader 共享锁 `<edk2>/.sparrow-loader.lock`；顺序固定为先树锁、后共享锁；
   - 锁范围覆盖 configure → `cmake --build build/kernel --target materials` →
     loader → userland → blob → 打包 → 三大件发布。
3. 构建目录固定 `build/kernel/`，生成器固定 Ninja；输出目录固定
   `out/human/`（human）或由 `--out-dir` 显式指定（CI / 实机）。
4. `scripts/build_image.sh` 是唯一允许合成配置/输出绝对路径的层；
   `initramfs-builder-v2` 与 `boot_cfg_blob_builder` 只接受显式、绝对的输入输出。
5. **CMake 只产字节**：根 CMake 的 `materials` 聚合目标一次并行产出
   `kernel.elf` / `init.elf` / `panic.elf` / `ksym_kernel.ksym` /
   `initramfs-builder-v2` / `boot_cfg_blob_builder`；`scripts/build_image.sh`
   负责消费并打包成三大件，不再在 CMake 里做镜像拼装。

### 1.7 构建树布局与顶层目录卫生（2026-12-18 修宪）

1. 所有编译中间树统一落 `build/`（`[gitignored]`，整目录可删重建）：
   - `build/kernel/` —— 根 CMake 树，唯一内核构建树（g++ / Ninja / Debug|Release）；
   - `build/userland/` —— userland 独立 CMake 工程（与根工程逻辑隔离，**不合并**），
     `build/userland-0.1/` 供单代 `build.sh` 使用；
   - `build/spdb/`、`build/spdb-tester/`、`build/postmortem/`、
     `build/vmcore-inspect/` —— 各自独立 CMake 的宿主工具树，按需生成。
2. `out/` 只放发布产物与运行工作目录（`out/human/`、`out/run-ci/`、
   `out/tcg-trace/`、`out/human_launch/`）；禁止把编译中间树放进 `out/`。
3. **禁止**在顶层新增 `build-*` 目录、在源码树内落 CMake/Makefile 中间产物，
   或把构建产物提交进 git；旧顶层 `build/`（clang++）、`build-gcc/`、
   `build-userland/`、`build-spdb/` 等已于 2026-12-18 清理，不再复活。
4. 宿主工具语义固定：
   - `host_tools/` = 构建链必需宿主工具（子 CMake 受根 CMake 管辖；源码内不留产物）；
   - `dev_tools/` = 开发/验证/取证工具（不参与内核构建）；
   - `scripts/` = 仓库级编排入口（构建/VM/启动）；其中 `scripts/run/` 只放
     `run-ci.sh` / `tcg-trace.sh` / `human_launch.sh` 三个启动脚本，
     `scripts/kshell/` 统一运行期 `.tmt` 与顺序 kshell 脚本。

---

## 二、目录与命名纪律

### 2.1 目录职责（顶层速查，完整树见 KERNEL_REFERENCE）

```
CMakeLists.txt       根 CMake（materials 只产字节；host_tools/ 子 CMake 受其管辖）
scripts/             仓库级编排：build_image.sh / build_bootloader.sh / mk_vm_resources.sh / vm_*；
  scripts/run/       仅 run-ci.sh / tcg-trace.sh / human_launch.sh 三个启动脚本
  scripts/kshell/    运行期 .tmt 与顺序 kshell 脚本统一入口（tmpfs/0.2.0/*.tmt 等）
src/arch/x86_64/     架构相关（boot / core_hardwares / Interrupts / Processor / panic）
src/firmware/        ACPI、UEFI RT 服务
src/include/         全局头文件根（等价于 include 路径的 "/"）
src/init/            init.elf 源码（UEFI 世界；链接脚本 src/init/init_v4.ld）
src/kld.ld           kernel.elf 链接脚本
src/kmods/           内核模块框架
src/memory/          内存管理实现
src/scheduler/       调度器实现
src/utils/           工具实现
src/tests/           只放必然链接进 kernel.elf 的内核特权上下文测试（kthreads）
src/virtualzition_about/  虚拟化相关
host_tools/          构建链必需宿主工具（根 CMake 子目录，子 CMake 定义各 tool）
dev_tools/           开发/验证/取证工具（不参与内核构建）
tests/host/          宿主单测（宿主编译，不受内核工具链约束；一次性单测见 §2.5）
userland/            用户态源码（独立 CMake 工程，按世代分目录）
configs/             入库默认/脚本专用配置（真值）
var/                 [gitignored] 本机/本次实验配置物化
Docs/                唯一文档中心（全部工程文档；不再有小写 docs/）
  one-time-docs/     历史一次性文档归档（仅收已落地的一次性规划/切片记录，见 §6.3）
build/               [gitignored] 统一编译中间树（kernel/userland/spdb/...）
out/                 [gitignored] 发布产物与运行工作目录
```

规则：**架构相关代码进 `arch/x86_64/`，通用实现进对应功能目录**；新目录先问设计方，
不自行开辟层级。**文档只放 `Docs/`**；旧小写 `docs/`、`user_utils/`、`test_set/`、
`Tools/`、`vm_launch_scripts/` 等已清理的顶层目录不得复活。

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

### 2.5 测试分层与 AI 时代测试纪律（2026-12-18 修宪）

1. **三层分工**：
   - `tests/host/` —— 宿主编译单测（直接链接模块源文件，不进映像）；
   - `src/tests/` —— 只放**必然链接进 `kernel.elf`** 的内核特权上下文测试代码
     （当前 kthreads 等），不放宿主编译的一次性单测；
   - `scripts/kshell/` —— 运行期验收脚本统一入口：`.tmt`（`tmpfs/0.2.0/*.tmt`）
     与顺序 kshell 命令脚本不分成两套目录；该目录允许有历史脚本待迭代淘汰，
     但新增/迁移必须落这里。
2. **0 扇出纯逻辑优先现场测试**：AI 现场链接 `src/` 中零扇出源文件生成用户态
   临时测试（`/tmp/opencode/` + `g++ -I src/include` + 参考模型对拍），测完即弃，
   **不把一次性单测/参考模型/大量宿主桩留在仓库**。
3. **持久测试只留长期契约**：只有能长期防退化的契约/回归测试才入库；发现
   一次性测试需要维护大量 shims/stubs 时，应转运行期 kshell 验收或弃用，
   不为“看起来完整”而仓库化临时资产。
4. **禁止数据采样集常驻**：曾经的内存元数据采样 `test_set/` 已删除；同类
   一次性样本/夹具不常驻仓库，需要时现场生成或放外部实机仓。
5. `tests/` / `src/tests/` 不得被裸 `tests/` gitignore 规则整树忽略；新增测试
   源码必须可被 git 看见（宿主编译产物由 `tests/host/.gitignore` 收口）。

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

### 3.2 错误语言：成熟接口负 errno，非成熟接口 SRC_LOC

1. **成熟 / 跨模块 / UABI 接口**统一返回 `int`：成功 `0`（带值接口成功返回非负值），
   失败返回负 errno。数值与符号名唯一锚点为标准 `<cerrno>` 的 `E*`（Linux x86_64 值）；
   既有 UABI 冻结常量 `E*_V` 保持兼容，内核新写直接用标准 `E*`。
2. **禁止自造错误码**：不建模块错误树/事件树，不新增 `OS_*` 自造错误表，不用
   `return -1` 或无契约 errno 穿透；不把 errno 与位置码拼进同一个值。
3. **接口必须声明契约**：每个成熟接口在头文件注释写明成功值含义、可能返回的每个
   负 errno 及触发条件、是否可重试/可修正、失败副作用；下层 errno 到上层契约在
   边界翻译，禁止野 errno 穿透对外契约。
4. **数据/指针接口**统一 `int rc + 出参`，不使用 error pointer（`ERR_PTR/IS_ERR/PTR_ERR`）。
5. **非成熟期内部接口**（bring-up / 语义未定型）可返回 `SRC_LOC()`/`loc_code_t`
   （`0` 成功、非 `0` 位置码）：调用方只判 `!= 0` 或原样上抛，禁止读位置码做语义
   分支；语义定型后独立 commit 升级为负 errno 并补齐契约注释。panic / 早期 init
   fatal 路径可继续用 loc 码定位。
6. 诊断细节不塞返回值：源点 `printk`/`dev_err`/`init_printk` 打上下文，调用方只对
   契约列出的标准 errno 分支；`errno_name()` 用于日志/kshell 符号输出。

### 3.3 锁纪律

> 锁的类型清单、**锁分法**、锁序总表、锁登记表、变更流程 → 独立档案 **`Docs/LockDiscipline.md`**。
> 锁改动频繁，本文只留不可协商的四条，细节一律不在此重复。

1. **先关中断，再上锁**。禁止「先 lock 再 cli」——普通自旋锁不认 CPU，同核中断重入同一把锁
   会自旋等自己（自死锁）。
2. **只用 RAII guard**；IF=0 临界区内不睡眠、不等待、不开中断（`enable_interrupt_guard` 禁入）。
3. 锁序速查：`container_lock > qlock > task_lock > sched_lock`；NVMe `cq_lock > sq_lock`
   （每 SQ 的 `wait_queue.lock` 与 `sq_lock` 不嵌套）。
   跨子系统加锁路径没有成文锁序时，**先补锁序再写代码**，不赌。
4. **锁的任何改动（新增 / 换类型 / 改保护对象 / 改锁序）必须在同一 commit 内同步
   `Docs/LockDiscipline.md`**；档案里找不到痕迹 = 改动未完成。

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
❌ 用清零代替构造（memset / ksetmem_* 落到非平凡类型上）
   → 原始页 / BSS 上的对象必须 placement new，或在 bring-up 显式构造
```

libgcc：允许（整数除法、memcpy 等底层辅助）；`__stack_chk_fail` 只允许经 `--wrap` 劫持到 panic。

#### 3.4.1 「清零 ≠ 构造」与 `-Werror=class-memaccess`（2026-11-18 修宪）

**为什么**：`f3885a9` 起 `list_doubly` 是多态类型，vptr 只在构造函数里写。
「原始内存 + 清零」不再等于「已构造的对象」——NVMe `sqs[]` 的启动期
`#PF cr2=0` 就是 FPA 页 + `ksetmem_8` 之后直接 `push_back` 的后果。
GCC 本来能抓这类错误（`-Wclass-memaccess`），但它只在**类型可见**时生效：
`ksetmem_8(void*, ...)` 在函数签名处就把类型擦掉了，于是 UB 一路静默到运行期。

**强制机制**：`cmake/compile-options.cmake` 全局设置
`-Werror=class-memaccess`（`CMAKE_CXX_FLAGS`，覆盖所有 CMake 目标，包括宿主
工具；模块各自内联的选项里不重复写）。**该类警告 = 构建失败，不可协商。**

**写法（四条，违反即返工）**：

1. **结构体 / 对象清零**一律写 `__builtin_memset(&obj, 0, sizeof obj)`，
   让类型回到编译器视野。**禁止** `ksetmem_8(&obj, ...)`、`memset((void*)&obj, ...)`
   这类把类型擦掉的写法。
2. **裸字节区**（DMA ring、位图数组、FPA 物理页、PHYACC 窗口）才允许
   `ksetmem_8/16/32/64`；调用点注释须能看出这是字节区，不是对象。
3. **非平凡类型**（多态 / 成员带构造函数）：
   - 原始内存或 BSS 上的实例必须 `new (ptr) T()`，或在 bring-up 入口
     显式构造（参照 `NVMe_Controller::pre_init`、`kpoolmemmgr_t::Init`、
     `r8169::kernel::board_create`）；
   - 值初始化临时量再赋值（`obj = T{}`）**不会**复制 vptr（隐式拷贝赋值
     不复制 vptr），只能用于已构造实例的数值复位；
   - 析构同理：先析构，再处理存储。
4. **禁止绕过**：不得新增 `-Wno-class-memaccess` / `#pragma GCC diagnostic
   ignored` / `void*` 强转来压掉该类错误。确需对原始内存清零时，写
   `static_cast<void*>(...)` 并在注释里写明「这是字节区」与大小来源。

**已知正确样例**（改代码前先看）：`Ktemplats.h` 头注「构造纪律」、
`NVMe_init_and_shutdown.cpp::pre_init`、`kpoolmemmgr.cpp`（HCB 数组 /
`first_linekd_heap`）、`r8169_board.cpp::board_create`。

**一般化**：不设全局 `-Werror`（历史噪声多、会淹没真问题）；但任何被确认为
「真实缺陷前兆」的警告类别，必须用 `-Werror=<类别>` 固定下来，并在同一批
清洗中让该类别归零——`class-memaccess` 是第一例，后续按此办理。

#### 3.4.2 FPU / 向量寄存器纪律（2026-12-09 修宪）

**结论：运行时禁止，不是能力缺失。** 时间边界三条，越界即违规：

| 阶段 | 允许？ | 前提 |
|------|--------|------|
| `init.elf`（UEFI 世界） | ✅ | 单线程、无上下文切换、无用户 xstate；FPU 可用性由 `init_entry.asm` 自证并打进横幅（§1.3） |
| `kernel.elf` boot 模板生成 | ✅ | 仅 `fpu::boot_probe_bsp()`：单线程，`CR0.TS=0` 只覆盖生成窗口，结束立刻 `TS=1`；指令限定为 `fninit` / `ldmxcsr` / `xsave{,opt,s}` 这类操作数为内存区的指令 |
| 调度器接管后（含 kthread / 中断 / panic） | ❌ | `CR0.TS` 恒 1；ring0 `#NM` 一律 `panic_v2`。不提供「临时借 FPU」接口，不加 RAII guard |

**为什么 kthread 也不给 RAII guard**（设计方 2026-12-09 拍板，否决该方案）：

1. `CR0.TS` 是**每 CPU**，不是每任务。guard 清 `TS` 后，同核中断/NMI 也在
   `TS=0` 下运行；「ring0 碰 FPU = panic」这条唯一硬检查随之失效。
2. 用户任务运行时 xstate 正在寄存器里。kthread 要用 FPU，必须先把它
   `XSAVES` 回任务区，并让 `switch_out` 知道不能把内核垃圾写回用户区——
   这是调度器级第三态，局部 guard 封不住。
3. guard 区必须全程关中断 + 关抢占，否则中途切走时内核 scratch 无归宿。
4. 收益接近 0：内核热路径的 `memcpy` / `memset` 已是 GPR 版；确需 SIMD 的
   密码学指令同样吃 xmm，逃不掉上面三条。

若将来出现非做不可的内核 SIMD 需求：**新开 WP + 显式调度器级接口**
（`cli` + 关抢占、处理在位用户 xstate、per-CPU scratch 归属、`TS` 复位），
并同步修改本条；不得在模块内用内联汇编或局部 guard 私开通道。

**强制机制（三道，缺一不可）：**

1. **编译期**：`kernel.elf` 与所有内核 OBJECT 库保持 `-mgeneral-regs-only`
   （§1.3 的 `init.elf` 例外不外溢）。
2. **结果期**：`dev_tools/fpu-vector-check/check.sh` 扫描 `kernel.elf`，
   出现 `%xmm` / `%ymm` / `%zmm` / `%k0-7` 操作数即红。
3. **运行期**：`CR0.TS=1` 绊线 + ring0 `#NM` panic；`switch_in` / `switch_out`
   是唯一写 `TS` 的路径（boot 模板生成除外）。

**存储位置**：FPU 状态只存在于两处——用户任务的 `u_ctx_t::xsave_area`
（懒分配 slab，576 / 832 / 2432 B 三档）或当前 CPU 寄存器。
`gs_complex_t` **不持有** per-CPU FPU 画布（2026-12-09 删除 `fpu_area`：
8 KiB 对 AVX-512 过大、对 AMX 不足，且与每任务 slab 方案冲突）。
未开的组件（PKRU / MPX / AMX）连同其配套 CR4 位一起关闭，不留「报了支持
但行为未定义」的灰区。

> 契约来源：`Docs/SparrowOS_user_call/fpu_xstate_storage_draft.md` §5.3 / §5.7。

### 3.5 ASM 纪律

- 后缀 `.asm`，NASM elf64，带 DWARF debug symbols
- 搜索路径：`-I src/ -I src/arch/x86_64/boot/`
- 入口/异常/原子操作的汇编集中在既有文件，不新开“临时 asm”

**DF（方向标志）契约**：

- 内核常态 **DF=0**。`wheels.asm` 的 `memmove` 在重叠后向路径会临时
  `std` + 反向 `rep movsb`，`rep` 后立刻 `cld`（与 Linux
  `arch/x86/lib/memmove_64.S` 的 `MEMMOVE_BYTES` 一致）。
- **每一个会进入 C/C++ 处理体的中断/异常入口，第一条指令必须是 `cld`**
  （Linux `idtentry` 宏同样如此）。原因：中断、NMI 或 `rep movsb`
  中途的 #PF 都可能落在 DF=1 窗口内；入口不清 DF，后续 `rep movs/stos/
  cmps` 会反向执行，属于静默数据损坏。
- 新增入口桩（IDT、FRED、AP、panic 世界）时，`cld` 必须写在宏/公共
  解复用体最前面；只做现场冻结并 `hlt`、不调用 C 代码的早期 32 位桩可
  豁免，但要在注释里写明理由。

---

## 四、已知陷阱（考古已确认，别重踩）

| 陷阱 | 处理 |
|------|------|
| 旧链接脚本 `init.ld` / `linker_for_kernel.ld` / `pid_module.ld` 已删除 | `kernel.elf` 只认 `src/kld.ld`，`init.elf` 只认 `src/init/init_v4.ld`；改链接行为只动这两份 |
| `src/include/init/` 与 `src/include/arch/x86_64/init/` 边界模糊 | 放之前先看同层既有头文件，别重复造 |
| 部分内核模块直接 `#include <efi.h>` | 属欠债，**不扩散**；新代码不引入 EFI 依赖 |
| `PRINT_OUT` 宏只在部分模块定义 | 新模块默认不加，需要输出时问设计方 |
| `outsbmodules/tinySTL` 疑似不活跃 | 不使用、不拆除，等设计方决策 |
| `-fno-use-cxa-atexit`：全局析构永不执行 | 资源释放靠显式调用，不依赖析构 |
| 旧顶层布局已清理（`user_utils/`、`test_set/`、小写 `docs/`、`Tools/`、`vm_launch_scripts/`、根 `kld.ld`/`init_v4.ld`、顶层 `build-*`） | 新路径以 §1.7 / §2.1 为准，不在历史路径上继续加文件；旧文档中的历史路径不回改 |
| `.gitignore` 曾用裸 `tests/` 忽略整树，导致新测试源码被静默吞掉 | 禁止再写无锚点 `tests/`；测试产物只在 `tests/host/.gitignore` 细粒度收口 |
| `build_utils/` 曾是构建工具但名字像构建产物 | 更名 `host_tools/` 并由根 CMake 子 CMake 管辖；开发工具放 `dev_tools/` |

---

## 五、角色边界

| 职责 | 负责方 |
|------|--------|
| 构建配置、接口签名 | 设计方确认，AI 出草案 |
| 模块 CMakeLists.txt | AI 生成，设计方审核 |
| 错误语义契约（负 errno 集合 / 重试 / 失败副作用） | 设计方拍板，AI 按契约实现并补测试 |
| 纪律文档维护 | AI 考古推断 → draft → 设计方确认 → spec（宪法例外：实践驱动，直接修宪） |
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

- **`Docs/` 是唯一文档中心**：小写 `docs/` 已删除，所有工程文档只进 `Docs/`（大写 D）
- 本文件（宪法）= **规则**（system prompt，保持精简；事实性内容一律外链 `KERNEL_REFERENCE.md`）
- `Docs/KERNEL_REFERENCE.md` = **考古事实**（可滞后于代码，随代码同步更新）
- `Docs/LockDiscipline.md` = **锁的唯一总表**（分法/锁序/登记表；锁改动只改它，不改本文件）
- 用户态路线图 = `Docs/SparrowOS_user_call/uabi_versioning_draft.md`（**当前主菜**，按需读取；版本纪律硬约束在本文 §9）
- 设计草案 → `_draft.md`；编译 + 测试 + 冷却后才升 `_spec.md`（生命周期见工作区 `HISTORIAN.md`）
- **`Docs/one-time-docs/` 的特殊性（历史一次性文档归档区）**：
  - 专门接收 `var/architecture_hygiene_plan/` 等未入库的整改规划/一次性方案：一项整改实现落地后，将该规划文档迁入本目录，**实现一个迁入一个**（迁入即从 `var/` 移除，并随落地 work 同一 batch 入库）。
  - 本目录文档是**基于某个历史切片的记录**，只对应其形成时的代码与指标；**不是现行契约、不得作为当前实现/审查依据**。代码树永远在演进，迁入后不要求与现状同步，也不得以「已过时」为由回改其历史内容。
  - 目录名 `one-time-docs` 即用于显式警示上述性质；新规划/新设计草案不得直接写入本目录，仍按 `_draft.md` → 落地 → 归档的路径走。

---

## 七、Git 史官纪律（本项目方言）

> 本章是「史官」的细则：一次 AI 交互怎么落成一个 commit。
> 文档 draft→spec 生命周期归工作区 `HISTORIAN.md`；本章只管 **git 粒度 + message 内容**。
> 前提：AI 生成成本低但慢，库常处于「撕裂不过编译」状态；目标：**原子 · KISS · 粒度可控**。

### 7.1 一次交互 · 一个逻辑变更

| 场景 | 拆 | 合 |
|------|----|----|
| 同期改调度器 + NVMe 驱动 | ✅ 两个 commit | ❌ |
| 同一接口签名改 20 个文件 | ❌ | ✅ 一个 commit |
| 修 bug 顺手重构旁边逻辑 | ✅ 先 refactor，再 bugfix | ❌ |

**判断：** 主题能用一句话说清？能 → 合适；要两段 → 拆；出现「和 / 并且 / 同时」→ 拆。

### 7.2 拆改分离

> 重构不掺功能，功能不掺重构。

```
❌ 同一 commit：把 foo() 从 a.cpp 挪到 b.cpp，又改内部逻辑
✅ commit 1: move foo() from a.cpp to b.cpp       纯移动，不改逻辑
✅ commit 2: refactor foo() to new allocator API  纯重构，不改行为
✅ commit 3: add NUMA-aware allocation in foo()   纯新增
```

每个 commit 只能干一种：搬家不改逻辑 / 改逻辑不搬家 / 修 bug 不改结构。

### 7.3 无格式约束，有内容约束

| 传统规则 | 本项目 |
|----------|--------|
| 标题 ≤ 50 字符、正文 72 列、首字母大写、标题不加句号 | ❌ 不限制 |
| 祈使语气 | 🟡 建议 |
| **正文写 what & why，不写 how** | **✅ 强制** |
| **引用关联 task / issue / bug** | **✅ 强制** |
| **`Fixes:` 指向被修复的 commit** | **✅ 强制（方便 bisect）** |

代码本身证明 how，message 不重复写 how。

### 7.4 bisect-safe 承诺（放权后的新约束）

> 2026-10-26 起 AI 拥有 `git add / commit` 自主权。放权的交换条件就是：**历史里每一跳都站得住**。
> 旧规则「不保证每个 commit 可编译」作废——那是人肉提交时代的说法。

| 级别 | 要求 | 判据 |
|------|------|------|
| **强制** | 每一跳可编译（`kernel.elf` + `init.elf`，g++） | `cmake --build build/kernel --target materials`（或 `scripts/build_image.sh`）零错误 |
| **目标** | 每一跳能摸到运行时 | `scripts/run/run-ci.sh --accel tcg <x.tmt>` 末行 `RESULT=PASS`；或 `scripts/run/tcg-trace.sh` 正常样本 `RESULT=BOOT_OK`（锚点 `##KSH_ABSENT##`） |
| **推荐** | 跑一轮 `.tmt` CI 回归 | `scripts/run/run-ci.sh --accel tcg scripts/kshell/tmpfs/0.2.0/basic.tmt`（SPDB_NET + e1000e，与实体机同源） |

- 某跳确实跑不了 TCG（如纯头文件改动）→ 在 commit message 里写「未跑 TCG + 原因」，不许沉默。
- **禁止**为了「看起来完整」把不可编译中间态留在历史里；做不到就拆更细，或把接口换血压缩进一跳。
- 实验分支若必须保留不可编译中间态：只在**临时分支**上存在，入主线前 squash 成可编译跳。

### 7.5 粒度基准

| 粒度 | 特征 | 处理 |
|------|------|------|
| ❌ 太碎 | 改个变量名就是一个 commit | 交互内积累，不写一行就 commit |
| ✅ 适中 | 一个子系统的一个逻辑变更 | 目标粒度 |
| ❌ 太粗 | 改 5 个子系统，描述要写三大段 | 拆成系列 commit |

```
合适：只看标题就知道在干什么；revert 其中一个不连带丢别的改动
太碎：标题只剩 "rename x to y"；连续三个 commit 标题开头一样
太粗：正文超 30 行；标题写到一半要补 "and refactor"；跨两个不相关子系统
```

### 7.6 KISS 三问

```
✅ 1. 意图是否单一明确？
   2. 只看标题能不能猜出改了啥？
   3. 一段话能不能解释清楚？
❌ 反信号：message 需要画图/列表；reviewer 要读完代码才懂；三天后自己看不懂
```

### 7.7 史官工作流

```
交互开始 → 理解意图 → 判断：单 commit 还是系列？
  ├─ 单一逻辑 → 一个 commit，直接干
  └─ 多逻辑   → 规划顺序：refactor(拆) → core logic → cleanup/docs
```

对应 `opencode.jsonc` 的三条约束：

- 不得同一交互改 A 又改 B 却只交一个 commit
- 不得一个 commit 混重构 + 功能
- 不得用 `update` / `fix` 这种无信息 message

### 7.8 仓库分工：工程 vs 实机（2026-11-04 修宪）

**两个仓，两套内容，不许混。**

| | `kernel`（本仓） | `real_mechain_test` |
|---|---|---|
| 代码 | ✅ 全部 | ❌ |
| 构建 / 工具链 / 测试入口 | ✅ | ❌ |
| 纪律、契约、接口、算法、抽象事故复盘 | ✅ | ❌（可引用，不复述） |
| 实机实验报告（目的/过程/判定） | ❌ | ✅ |
| 机器事实（机型、序列号、端口、MAC、IP、账号、凭据） | ❌ | ✅ |
| 真机寄存器 / 内存原始采样、日志文件路径与哈希 | ❌ | ✅ |
| 固件设置经验（哪一档、什么现象） | ❌ | ✅ |

判定口径不是"含不含 LpVice 三个字"，而是**这份内容能不能脱离具体机器存在**：

- 能 → kernel。例："RTL8168 的寄存器窗口是第一个内存 BAR，BAR0 在
  `Config1.MEMMAP=0` 时是 I/O 窗口"；
- 不能 → `real_mechain_test`。例："某次实机采样里 BAR0 读到 `0x...001`
  （I/O 类型位）、MAC 是 `xx:xx:xx:xx:xx:xx`"——真实值只写在 test 仓，
  kernel 侧连举例都不用真值。

落地细则：

1. **代码里不内嵌机器数据**。不许出现具体 MAC / IP / 序列号 / 机器名做判据；
   探针只判可判定的性质（"是合法单播"而不是"等于某个 MAC"）。需要机器特定
   期望值时，写在 `real_mechain_test` 的 machine.json 或报告里，由人比对。
2. **注释也受约束**。代码注释写机制（"BAR0 报 I/O 类型位"），不写该机器的
   原始读数（例：不写"BAR0 读到 0x...001"，只写"BAR0 的类型位表明是 I/O 空间"）。
3. **跨仓引用用路径 + commit 短哈希**，不复述对方内容：kernel 侧提机器就写
   `real_mechain_test/docs/xxx.md`；实验报告侧提实现就写
   `../kernel/src/...:行号` 与 commit。
4. **同一件事两边都要说时，各说各的那一半**：kernel 说契约与为什么这么写，
   test 仓说这台机器上测到了什么。

违反即视为该 commit 未完成（同 §3.3 锁档案的口径）。历史不做追溯改写，
从本条文生效的那一跳起执行。

---

## 八、CI 工具与验证入口（索引）

> 只列入口与权威文档，参数细节不复述；改工具时同一回合更新对应权威文档。

| 目的 | 入口 | 权威文档 |
|------|------|----------|
| 虚拟机资源 / 机器描述 | `scripts/mk_vm_resources.sh` 生成 `kernel/vm_resources/{OVMF.fd,A.qcow2,machine.cfg}`（不入 git）；`scripts/vm_qemu_args.py` 统一产出 QEMU 参数；`scripts/vm_stage_disk.sh` 派生工作盘 | `Docs/CICD/vm_resources_req.md` |
| 构建内核产物 + 三大件 | `scripts/build_image.sh`（固定 `build/kernel/` + Ninja，CMake `materials` 目标产字节；输出目录由调用方指定；默认 human 为 `out/human/{PlayOSloader.efi,initramfs.img,init.elf}`） | `CMakeLists.txt` / `cmake/` / `scripts/build_image.sh` |
| CI 默认入口（`.tmt`，TCG/KVM 可切） | `scripts/run/run-ci.sh [--accel tcg\|kvm] <x.tmt>`（SPDB_NET + e1000e，同实体机；脚本自带 build_image → 装 A 盘副本 → 推送） | `Docs/CICD/vm_resources_req.md`、`dev_tools/spdb/README.md` |
| TCG 时序取证（默认不起 kshell） | `scripts/run/tcg-trace.sh`（`--selfcheck` 验 ioport80 补丁；默认锚点 `##KSH_ABSENT##`；`--dump-vmcore` / `--mkcore`） | `Docs/Debug/TCG_TRACE_ARSENAL.md` |
| 人类测试路径 | `scripts/run/human_launch.sh <Debug\|Release>`（原 `VMtest.sh`；Debug = TCG + gdb 桩，Release = KVM/TCG） | `Docs/CICD/vm_resources_req.md` |
| 三端同源远程控制 / 批量（TCG / KVM / 真机） | `dev_tools/spdb`（`frontend=2` = SPDB_NET：`spdbd` + `spdb-run`；QEMU 走 `-netdev socket`，真机走 r8169 ↔ tester 网卡） | `dev_tools/spdb/README.md`、`Docs/kshell_v2/SPDB_TESTER_TOOLSET_DRAFT.md` |
| 调度器验收（截停后栈检查） | `dev_tools/wraith/stackcheck.sh` | `Docs/Debug/WRAITH/` |
| 符号表（kshell 符号命令） | `cmake --build build/kernel --target ksym_kernel` → `build/kernel/ksym_kernel.ksym`（v2，kernel-only，格式 `src/include/abi/ksym_file.h`）；检查用 `ksym_inspect` | `Docs/kshell_kernel_symbol_commands_design.md` |
| `src_loc` 位置码解码 | `host_tools/src_loc_decode.py` | `src/include/abi/src_loc.h` |
| 宿主单测 | `tests/host/`（Makefile；宿主编译，产物本地忽略；一次性 0 扇出测试现场生成测完即弃） | 本文 §1.2 第 3 条 / §2.5 |
| 内核态测试 | `src/tests/`（只放随 `kernel.elf` 编译的测试代码） | 本文 §2.5 |
| 构建期宿主工具 | `host_tools/`（根 CMake 的 `add_subdirectory(host_tools)` 管辖，target 定义在其子 CMake） | 本文 §1.7 |
| VM 启动（人类路径） | `scripts/run/human_launch.sh <Debug\|Release>`（先 build 到 `out/human_launch/`，再装 A 盘工作副本） | `Docs/CICD/vm_resources_req.md` |
| 真机安装（LpVice 等） | **必须走机器 profile 管线**：`../real_mechain_test/scripts/build_sparrow_image.sh <machine>` → `scripts/deploy_sparrow_esp.sh <machine> --apply`（机器专属 `/boot.cfg.blob` + `/firmware/rtl8168h-2.fw` 由 `machines/<m>/machine.json` 叠加） | `real_mechain_test/scripts/`、`machines/<m>/machine.json` |
| 真机安装（旧路径，仅限无 profile 的机器） | `../installandtestonthismechain.sh`（拷 `kernel/out/human/initramfs.img`：**不含机器 boot.cfg 与网卡固件**） | 同上 |

**前端默认口径**（2026-12-18 大精简修宪 —— 启动脚本只留 3 个，统一在
`kernel/scripts/run/`，各自 boot.cfg/json 硬编码在 `kernel/configs/`）：

- **CI 默认 = `scripts/run/run-ci.sh`**：输入 `.tmt`，走 `SPDB_NET`
  （`frontend=2`）+ `e1000e`（QEMU `-netdev socket` ↔ `spdbd`），与实体机同源；
  必须能 `--accel tcg|kvm` 自由切换。旧的 `run-script.sh`（SCRIPT 前端）退役。
- **`scripts/run/tcg-trace.sh`**：默认 `kshell.frontend=0` 不起 kshell，
  专抓 TCG 时序相关 bug；正常完成锚点 `##KSH_ABSENT##`（kernel 无 shell 前端时
  直写 COM1），异常为 PANIC / `#WF#` / `#TB#` / 超时 / 超帽。
- **`scripts/run/human_launch.sh`**：人类路径（原 `VMtest.sh`），
  `Debug` = TCG + gdb 桩，`Release` = KVM/TCG 回退；默认 `SCREEN`（frontend=1）。
- 三个脚本都先 `scripts/build_image.sh`（用各自硬编码配置）→
  `scripts/vm_stage_disk.sh` 装进 A 盘工作副本 → 起 QEMU；都通过
  `scripts/vm_qemu_args.py` 读 `vm_resources/machine.cfg`，不手写机器参数。
- 旧 `CI_MAGICBP`（frontend=3）启动脚本入口已砍；`debug_cap` 能力门与 kernel
  侧 SCRIPT/magic-bp 支持代码保留，不再有默认启动入口。

**CI 隔离纪律**（否则污染人类路径 / 母版）：

- 所有启动脚本只动**派生工作副本**：`vm_resources/A.qcow2` 是只读母版，
  `vm_stage_disk.sh` 每次派生 `$WORK/A.work.qcow2` 再写 ESP；不写
  `vm_resources/A.qcow2`、不改 `var/boot.cfg`、不改 `configs/*.cfg/json`。

**「到运行时」的判据锚点**（踩过一次，写死在这里）：`kshell>` 提示符只画到
GOP 屏幕（`src/kshell_v2/kshell_v2_screen.cpp`），**永不入串口**。所以：

- `--stop-on 'kshell>'` 等不到东西，只会白等满 `--timeout`（默认 90 s），
  然后因为分类用的是串口里的 `##KSH_READY##` 而仍然打印 `RESULT=KSHELL`
  —— **末行看着是绿的，实际是超时**（`REASON=TIMEOUT`）。
- shell 启用时（human_launch / run-ci）的唯一可信锚点：串口出现
  `##KSH_READY##`（kernel 侧 `kshell_v2` 显式直写 COM1 的标记）。
- `tcg-trace.sh` 默认 `kshell.frontend=0`（不起 shell），正常完成锚点改为
  `##KSH_ABSENT##`（`kthread_ymir` 无 shell 前端时直写 COM1），末行
  `RESULT=BOOT_OK REASON=MATCH`；异常为 PANIC / `#WF#` / `#TB#` / 超时 / 超帽。
  其默认 `--stop-on` 已含 `PANIC|##KSH_ABSENT##|#WF#|#TB#`。
- 判绿要同时看 `RESULT=...` **和** `REASON=MATCH`；`REASON=TIMEOUT`
  一律按"没确认到运行时/正常终点"处理。交叉验证见
  `Docs/Debug/BUG_ap_bringup_iret_race_incidence.md` §2.1。

---

## 九、用户态主线与 UABI 版本纪律（2026-12-08 修宪）

> 当前工程主菜是**用户态**：在 UABI 草案基础上迭代，逐步完成用户程序跑起来的全链路。
> 本章只写「必须怎么做」；路线图现状（世代表、0.0.x 细分、待拍板）留在草案按需读取。

**指针（按需读取，不注入 prompt）：**

- 路线图 / 版本规划入口：`Docs/SparrowOS_user_call/uabi_versioning_draft.md`
- 用户态设计文档全目录：`Docs/SparrowOS_user_call/`（ABI、ELF 加载、exit/reap、
  fault upcall、进程 PCB 等各自的 `*_draft.md`）
- 原始排序依据：`Docs/Strategy/2026-12-04_单进程单线程优先路线图_draft.md`

**版本纪律（硬约束，源自 `uabi_versioning_draft.md` §1 的共识）：**

1. **三段号 `major.minor.patch` 语义固定**：major = 旧用户程序必须重写（换入口机制、
   class 编码重排、执行模型重写）；minor = 新能力代（新调用族 / 新 ABI 面）；
   patch = 同代兼容增补（新调用 / 新 flag / 行为补齐）。
2. **版本号只管用户可见契约**（调用号、class、寄存器、语义、errno、结构体布局）；
   内部里程碑（FPU 解禁、VFS、线程等）不必然动版本号——「解禁 FPU」本身不是 ABI 变更。
3. **兼容政策**：同一 major 内旧调用语义不变；新调用只追加、编号不复用，废弃返回
   `-ENOSYS`；改某个调用的 class = 破坏性变更（要么 major，要么新 nr）；
   errno 映射 / 结构体字节布局变更 = 破坏性变更。
4. **版本规划文档是 draft**：世代表顺序、待拍板项由设计方拍板，AI 不得自行挪动
   调用的首次版本归属；草案升级为 spec 仍走 编译 + 测试 + 冷却 三关（`HISTORIAN.md`）。
5. **调用号空间与常量命名（2026-12-19 修宪）**：
   - `nr <= 0x1000` 是**刻意 Linux x86_64 兼容区**：编号必须取 Linux 原值，
     `src/include/abi/usercall_abi.h` 中的新调用常量一律命名 `LINUX_NR_<NAME>`，
     不得自造号或挪作私有用途。
   - `nr > 0x1000` 是 **SparrowOS 私有新造调用区**：常量一律命名
     `SPARROW_NR_<NAME>`，新私有调用只在此区追加、编号不复用。
   - 两区不得越界命名或混用；新增 UABI 调用时先定属区再取号，头文件、内核/用户端
     引用与相关文档同步更新。

---

*修宪即提交：条文由设计方拍板，改动理由写进 commit message；本文件不冻结。*
