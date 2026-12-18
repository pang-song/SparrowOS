# SparrowOS 内核模块（kmods）路线 · 草案 v0

> **状态**：草案（2026-09-19 立）——待审，未定稿。
> **定位**：**运行时的「代码脐带」**，与 SpDB（运行时的「IO 脐带」，见 `../ravenfs/spdb_roadmap.md`）并列。
> **取代**：`../kmods_plan/`（已 `git rm`）。旧案 = `-static-pie` 模块 + `.kmod_meta` + **函数指针符号表** + 「符号 `name` → 指针变量 `_name`，一切调用走 `_name(args)`」的纪律。
> 作废理由：那是 **agent 前时代为「省内核代码量」所做的超前过度设计**——本质是手搓一个迷你动态链接器 + 给全代码库强加命名纪律。
> 现在 agent 把写码/维护成本打平，**该约束不再成立 → 翻回经典路径**。原则：*当为「少写代码」而发明的捷径失去理由，就回到标准、well-understood、不聪明的那条路。*

---

## 0. 一句话路线

模块 = **ET_REL 可重定位目标**（`ld -r` 产物）；内核侧 loader 干「链接器的活」（分配 VA、铺段、**应用重定位**、解析符号）。
**无 PIE、无动态链接器、无逐调用函数指针。** 即 Linux `.ko` 的经典路线。

> 旧案担心的「跨二进制映像的函数调用问题」**是真的**；但 ET_REL 用**重定位直接补位移字段**解决，**根本不需要指针间接**——药方错了，不是问题错了。

---

## 1. 钉死的决策

| 项 | 决定 | 备注 |
|----|------|------|
| 模块格式 | **ET_REL**（`gcc -c` / `ld -r`），非 PIE、非 dso | 内核解析 + 重定位 |
| 调用模型 | 内核符号**按名字引用**，loader 补重定位 | 废除 `_name` 指针纪律 |
| 编译纪律 | `-mcmodel=kernel -fno-pic -fno-stack-protector -ffreestanding -nostdlib` | 见 §3 |
| 符号面 | 内核侧 **`EXPORT_SYMBOL` 白名单**，模块按名引用 | 不得暴露整张 `ksymbols.bin` |
| 版本 | **vermagic / ABI 戳**，不符拒载 | 防旧模块糊新内核 |
| 元数据段 | 保留**极简** `.kmod_info`（magic/name/vermagic/init/exit） | 见 §3、§7 |

---

## 2. 模块生命周期 & 内核 loader 职责

**装载（load）**
1. 解 ELF64 **ET_REL**（复用 `phase_3a` 的 ELF 解析原语）。
2. 在**模块 VA 区**分配连续 VA；按段铺 `.text`(RX) / `.rodata`(RO) / `.data`·`.bss`(RW)。
3. **符号解析**：模块本地符号 + 内核导出表（name→addr）。
4. **应用重定位**（有限几种，见 §4）。
5. icache/一致性处理 → 调 **module init**。
6. init 里登记：`kshell_v2::command_register_table()` / `command_register()`（**命令表存的是裸函数指针直指本模块 `.text`**——这正是卸载难点，见 §5）。

**卸载（unload）**
1. **引用计数**：忙 → **拒绝 rmmod**（不硬拆）。
2. 调 **module exit**（模块自行注销：`command_unregister()` / 停 IRQ / 停 DMA）。
3. unmap → 释放 VA/PA → **TLB shootdown**（复用 `broadcast_invalidate_tlb`）。

---

## 3. 格式与段约定

- 段：`.text`(RX)、`.rodata`(RO)、`.data`/`.bss`(RW)。
- **`__init` / `__exit`** 约定 + `module_init(m)` / `module_exit(m)` 宏（init/exit 符号名进 `.kmod_info`）。
- `.kmod_info`（极简元数据）：
  ```
  struct kmod_info { uint32 magic; uint16 abi_ver; char name[]; char vermagic[]; /* init/exit 符号名 */ }
  ```
  - **不必**放「需求符号表」——**未定义符号已在 ELF symtab 里**（重定位项引用之），手列是冗余。
  - 「模块导出符号表」（模块反向导出给别的模块）**v0–v2 不做**，留给需要模块间依赖时。

---

## 4. 符号与 ABI

- **导出白名单**：一张 `ksymtab`（name→addr）作为**内核对外 ABI 面**；只导出稳定接口，不导出内部实现符号。
- 反查能力：**`ksymmanager` 现在只有 `addr→name`（二分，`get_entry_near_addr`）；模块重定位要 `name→addr`** → 需补一个按名索引（boot 期建，或树/哈希）。**这是明确的待办。**
- 重定位类型（预计集合）：`R_X86_64_PC32` / `R_X86_64_PLT32` / `R_X86_64_64` / `R_X86_64_32S`，视编译方式而定——先用最小集，按编译器实际产物收敛。

---

## 5. 卸载安全（**本轮真正的难关，与格式无关**）

- 命令树节点是**裸函数指针**；`command_unregister()` 只删节点，**不保证**没有 in-flight `execute()` / IRQ handler / 回调 / `block_device` ops 仍攥着它。
- 硬要求：**refcount + 忙则拒绝**。真实内核都这么做，别想"强制拆"。
- **命令树动态增删须与 `main_loop` 串行**（`kshell_v2.h` 已标注：加锁留待模块时代）→ 加载/卸载点自保证串行，或引入锁。
- **资源型模块**（e1000e = 毕业考）：teardown 顺序 = **停环 → 屏蔽 MSI-X → 回收 DMA → （卸载）TLB shootdown → 拆 exec 页**；错序 = `#GP`（可被 `FAULT_FREEZE` 抓个正着）。

---

## 6. 分阶段（v0 → v4）

| 阶段 | 内容 | 是否碰重定位 |
|------|------|:---:|
| **v0 静态伪模块** | 驱动编进 `kernel.elf`，但**注册/注销由 `insmod`/`rmmod` 命令运行期控制**。先证「生命周期 + CI 闭环」 | ❌（解耦） |
| **v1 内核 loader** | ET_REL 解析 + 段装载(W^X) + 符号解析 + 重定位 + init/exit。**可加载 + 注册；暂不卸载** | ✅ |
| **v2 卸载与引用计数** | refcount、busy 拒绝、unmap + TLB shootdown | ✅ |
| **v3 资源型驱动模块** | IRQ/DMA teardown 协议；**e1000e 当毕业考** | ✅ |
| **v4 kexec / 温重启** | 换新镜像重启（**≠ 热更新**）；另立评估 | — |

> **顺序纪律**：**别先造通用框架**。先拿**最小模块**（**不是 e1000e**）验闭环；e1000e 是逼出 teardown 协议的**毕业考**，不是「第一课」。
> **v0 的价值**：把两个硬问题（**重定位 ↔ 生命周期**）**彻底解耦**——先在完全不碰重定位的前提下把生命周期 + CI 跑熟，再换真·动态加载。

**项目落点**：
- **ravenfs_juvenile 移植** → 可作模块（FS + `block_device` ops = 注册回调 → **需 v2 卸载安全**；重定位 v1 起可用）。
- **e1000e** → **v3 毕业考**。

---

## 7. 复用面（内核已有）

- **命令注册/注销**：`kshell_v2::command_register/_unregister/_register_table` 已实现（runtime RBTree，erase）。`kshell_v2.h` 已明写「**模块时代**」「动态增删」「红黑树选型正是为了动态性」「加锁留待模块时代」。
- **ELF 解析**：`src/init/phase_3a.cpp`（ELF64 段/节装载）。
- **符号表**：`ksymmanager`（`kptrace.h/cpp`）——按 `abi/ksym_file.h` v2 解释 `/ksym_kernel.ksym`（kernel-only，主表按地址升序 + 唯一名 + `name_order`）；地址→名字可用，名字→地址需走 `name_order`（尚未封装成命令）。**模块链接不许用这张调试表**，仍按 §「EXPORT_SYMBOL 白名单」另做。
- **TLB**：`broadcast_invalidate_tlb`（shootdown v4，可中断）。
- **重启原语**：`UefiRunTimeServices` / `legacy_reboot`（v4 底座）。
- **CI 面**：魔法断点前端 + `dev_tools/kshell-ci`（**模块注册的命令自动变 CI 可注入**）。

---

## 8. 风险 / 待定（钉死前不做大动作）

1. **`name→addr` 符号反查**：`ksymmanager` 现无——补索引的形态（boot 期建哈希 / 按名排序表）待定。
2. **模块 VA 区选址**：专用窗口 vs `kspace_vm_table->alloc_available_space()`；且须考虑 W^X 与现有页权限设施（`pgaccess.is_executable`）的配合。
3. **模块内存分配器**：VA/PA 来源（FPA + kspace_vm_table）与释放路径。
4. **一致性**：icache（若有自修改）/ TLB；跨核可见性。
5. **并发**：命令树动态增删 vs `main_loop`（锁 or 串行点）。
6. **per-CPU 段**：v0–v2 不做。
7. **kexec ≠ 热更新**：运行时 live patching（函数重定向 + 状态迁移）是**研究级**独立课题，**明确不并入本路线**。

---

## 9. 非目标（先把边界画死）

- **不模块化核心**：sched / mm / IRQ / 页表——那是微内核次元，另一场仗。模块边界只划在**驱动 / 文件系统 / 可插拔策略**。
- **不做** PIE / 动态链接 / 函数指针符号表 / `_name` 纪律。
- **不把** kexec 等同热更新。

---

## 10. CI 接法（与 `Docs/CICD/kshell_magic_port.md` 对接）

- `insmod` / `rmmod` 作为 kshell 命令（`command_risk_level_t::DANGEROUS`，走 confirm 门）。
- 模块注册的命令 → 直接进 CI 命令清单 → **无人值守：加载 → 跑命令验 → 卸载**。
- 冒烟位固定塞：**未知命令 / 被拒危险命令**（空 run 用例，防 `read_memory(...,0)` 类回归）+ **卸载后访问**（`FAULT_FREEZE` 抓悬垂）。
