# /bin ELF 的 fork/exec 依赖调研（2026-12-05）

> 性质：**实测调研 / 兼容面评估**，不是契约。样本是当前开发机 `/bin`。
> 目的：量化「有多少程序会撞上 SparrowOS 想用 `process_spawn` 替换掉的 fork/exec」。
> 复现脚本：`Docs/SparrowOS_user_call/assets/elf_fork_exec_survey.py`（无外部依赖）。

---

## 0. 结论

| 指标 | 数量 | 占比 |
|---|---|---|
| `/bin` 下唯一可执行 ELF | 3756 | — |
| 静态链接（无 `PT_INTERP`） | **6** | 0.16% |
| 动态链接 | 3750 | 99.84% |
| **直接依赖 fork/exec**（符号或 raw syscall 模式） | **436** | **11.61%** |
| — 其中 fork/vfork | 367 | 9.77% |
| — 其中 exec* | 372 | 9.90% |
| — 同时用 fork + exec（经典 fork+exec） | **303** | 8.07% |
| — 只用 fork | 64 | 1.70% |
| — 只用 exec | 69 | 1.84% |
| `posix_spawn*`（spawn 风格，最接近 `process_spawn`） | 107 | 2.85% |
| — 只用 spawn（不碰 fork/exec） | 61 | 1.62% |
| `system` / `popen`（libc 内部用 fork+exec） | 181 | 4.82% |
| — 只用 system/popen（不直接碰 fork/exec） | 124 | 3.30% |
| `direct ∪ spawn ∪ indirect` | 612 | 16.29% |
| `clone` 符号（可能是线程，不一定是 fork） | 12 | 0.32% |
| `syscall` 符号（未知具体 syscall） | 189 | 5.03% |
| 含 `syscall` 指令（粗糙上限） | 658 | 17.52% |
| 非 ELF 的 shebang 脚本 | **722** | — |

**一句话：如果目标是「广泛跑现有 `/bin` 程序」，fork 是绕不过去的硬墙（约 11.6% 直接依赖）；
如果目标是「精选静态程序」，真正的硬骨头只有 `busybox` 一个（4/6 静态程序碰 fork/exec）。**

---

## 1. 方法

- 路径：`/bin`（Arch 上 `-> usr/bin`，实际是整个 `/usr/bin`）。
- 按 `(st_dev, st_ino)` 去重 symlink；只统计 ELF32/64 little-endian。
- 直接解析 `.dynsym` / `.symtab`：
  - `st_shndx == 0` → 导入/未定义符号；
  - 否则 → 已定义符号。
- 类别：
  - **direct**：`fork`、`vfork`、`exec*`、`forkpty` 符号，或 x86-64 raw syscall 模式
    （`mov eax/rax, 56/57/58/59; syscall`）。
  - **spawn**：`posix_spawn` / `posix_spawnp`。
  - **indirect**：`system` / `popen` / `wordexp`（libc 内部用 fork+exec）。
  - **clone**：`clone` / `clone3`（可能是线程）。
  - **raw**：`syscall` / `__syscall` 符号（具体 syscall 未知）。
- 对 executable section 扫描 `0f 05`（`syscall` 指令）作为「硬编码 syscall」的粗糙上限。

**局限（必须记住）：**

1. 符号存在 ≠ 运行时会调用。对动态程序，它是**加载期 ABI 依赖**（lazy binding 可能推迟到首次调用）；
   对静态程序，符号表可能被 strip，只能靠 raw pattern。
2. `clone` 可能是 `pthread_create`，不是 fork。
3. raw pattern 只覆盖 x86-64 的几种常见指令序列，编译器可能用别的形式。
4. 动态程序真正执行 fork/exec 的是 libc，不是二进制本身；但二进制必须能解析这些符号。

---

## 2. 静态链接的 6 个

| 程序 | 类型 | fork/vfork | exec* | 说明 |
|---|---|---|---|---|
| `busybox` | ET_EXEC 静态、stripped | ✅（vfork） | ✅（execve） | **最关键的硬骨头**：每个 applet 都靠 vfork+execve |
| `docker-init` | ET_EXEC 静态、stripped | ✅ | ✅ | tini，exec 子进程 |
| `ld.so` | ET_DYN 静态 loader | ❌ | ✅ | 动态链接器，exec 程序 |
| `containerd-shim-runc-v2` | ET_EXEC 静态（Go） | ✅（clone） | ❌ | 容器 runtime，对 SparrowOS 无意义 |
| `sln` | ET_DYN 静态 PIE | ❌ | ❌ | 不碰 fork/exec |
| `ldconfig` | ET_DYN 静态 PIE | ❌ | ❌ | 不碰 fork/exec |

**结论：6 个静态程序里 4 个碰 fork/exec，但真正相关的只有 `busybox`。**
`busybox` 是 stripped 静态，符号表为空，但 disassembly 里能稳定看到
`vfork`（clone 58）和 `execve`（59）的 raw syscall 模式。

> `busybox` 的 `vfork` 语义（父进程阻塞、共享地址空间直到 exec/exit）不是
> `process_spawn` 能直接替代的。要跑它，要么内核提供 vfork/execve，
> 要么用 SparrowOS libc 重新编译 busybox，并把 vfork 映射到某种「spawn + 父等待」原语，
> 要么放弃 busybox、改用自写 applet。

---

## 3. 722 个脚本

`/bin` 下还有 **722 个 shebang 脚本**（不是 ELF）：

| 解释器 | 数量 |
|---|---|
| `/bin/sh` | 333 |
| `/usr/bin/env` | 133 |
| `/usr/bin/python` | 92 |
| `/usr/bin/perl` | 55 |
| `/usr/bin/python3.14` | 38 |
| `/bin/bash` | 38 |
| `/usr/bin/bash` | 15 |
| `/usr/bin/python3` | 13 |
| 其它 | 5 |

这些脚本本身不「硬编码 fork/exec」，但它们依赖解释器；而 `bash`/`sh` 自己就导入
`fork` + `execve`。所以脚本的兼容性最终取决于 **shell 是否能在 spawn 模型上工作**。
一个 spawn 化的 shell 可以用 `process_spawn` 跑外部命令，但现有 bash 不行。

---

## 4. 什么撞上「最想替换的东西」

按冲突程度排序：

| 类别 | 数量 | 与 `process_spawn` 的关系 |
|---|---|---|
| **fork + exec 都要** | **303** | 经典模式，正是 `process_spawn` 想替代的；但 `fork` 本身无法用 spawn 实现 |
| **只用 fork** | 64 | 守护进程/后台 worker；spawn 不能复制当前进程 |
| **只用 exec** | 69 | 替换自身映像；v1 不做 in-place exec，需单独原语 |
| **posix_spawn** | 107 | **天然兼容**：libc 可直接用 `process_spawn` 实现；61 个只用 spawn |
| **system/popen** | 181 | libc 可用 `process_spawn` + spawn 化 shell 实现；124 个只用它们 |
| **clone** | 12 | 可能是线程，不一定是 fork；需逐个人工确认 |
| **raw syscall** | 189 | 未知；可能包含 fork/exec，也可能只是 `getrandom`/`rseq` |

**关键区分：**

- `process_spawn` 能替代的是 **“先有完整新映像，再运行”** 的场景；
- 它替代不了 **`fork`（复制当前进程）** 和 **`execve`（原地替换自身）**。
- 303 个 fork+exec 程序里，`fork` 之后通常马上 `exec`；理论上可以改写成 spawn，
  但二进制里写的是 fork/exec，不改程序就得提供 fork/exec。
- `posix_spawn` 才是「spawn 风格」的 API；107 个程序已经用它，是 compat 的甜点区。

---

## 5. 对 SparrowOS 的含义

### 5.1 如果目标是「跑精选静态程序」

- `sln` / `ldconfig`：不碰 fork/exec，直接能跑。
- `busybox`：需要专门决策（patch / 重编译 / 放弃）。
- `docker-init` / `containerd-shim` / `ld.so`：对 SparrowOS 的 v1 目标不重要。
- 所以静态兼容面不是数量问题，而是 **busybox 一个问题**。

### 5.2 如果目标是「广泛跑现有动态程序」

- 必须先有动态链接器（`PT_INTERP` / `ld.so`）——这比 fork/exec 更大。
- 然后 libc 必须解析 436 个程序的 fork/exec 符号。
- `posix_spawn` / `system` / `popen` 可以由 libc 映射到 `process_spawn`；
- **`fork` 和 in-place `execve` 不能**。要么内核补一个 fork-like 原语
  （全量复制或 COW），要么这些程序不改就跑不了。
- 这与「不做 fork / 不做 COW」的路线直接冲突。**广泛兼容和 no-fork 不可兼得**，
  需要设计方明确取舍。

### 5.3 建议

1. **v1 明确只承诺「spawn 风格 + 精选静态程序」**，不承诺现有 `/bin` 广泛兼容。
2. 自写/重编译的 initramfs 程序一律走 `posix_spawn` 形状（或私有 `process_spawn`），
   不引入 fork/exec。
3. 把 `busybox` 单独列为「兼容性试验田」：
   - 若保留：需要 vfork/execve 的内核支持或 libc 垫片；
   - 若放弃：静态兼容面只剩 `sln`/`ldconfig` 级工具，必须自写 coreutils。
4. 若将来要广泛兼容：先做动态链接器，再评估是否为 `fork` 补一个「非 COW 的全量复制」
   兼容原语（慢但语义对），或者接受「这些程序不支持」。
5. 不要把 `system/popen` 当成 fork/exec 的硬依赖：它们可以由 spawn + shell 实现，
   124 个 indirect-only 程序是潜在可兼容的。

---

## 6. 复现

```sh
python3 Docs/SparrowOS_user_call/assets/elf_fork_exec_survey.py /bin
```

脚本无外部依赖；会输出去重后的可执行 ELF 数、静态/动态、direct/spawn/indirect/clone/raw、
静态程序明细、脚本解释器分布。
