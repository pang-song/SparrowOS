# 内核错误处理范式重构草案 —— 成熟期统一负 errno

> draft — 2026-12-19（代码迁移已落库，文档收口见末节执行记录）
> 性质：大重构蓝本，未经设计方逐条拍板的部分不构成契约；第 8 节列出的待决项
> 拍板后，按 `_draft.md → _spec.md` 冻结流程升级。
> 范围：`src/`（kernel.elf / init.elf / panic 镜像及其公共头）、`host_tools/`、
> `dev_tools/`、`tests/host/`、`scripts/kshell/` 与受影响文档。
> 本文档记录从旧 64 位错误描述符体系迁移到负 errno 的完整设计与执行记录。

---

## 0. 目标与红线

设计方结论：

1. **大道至简**：成熟期错误语言**只用负 errno**（数值照抄 Linux x86_64），与 AI 与
   人类工程师的共同直觉对齐。
2. **完全不自造错误码**：旧错误定义表里的 `OS_*` 自造码、旧 64 位错误描述符与旧
   错误事件树全部退役；不用 C++ exception。
3. **接口必须声明契约**：每个成熟接口在头文件写明「会返回哪些负 errno、各表示什么
   语义、是否可重试、失败副作用」，供调用方制定策略。
4. **非成熟期可用 err_loc**：仍在 bring-up / 语义未定型的内部接口可返回源码位置码
   （复用现有 `src_loc` 机制）；语义定型后升级为负 errno。

一句话形态：

```
成熟接口：  int rc = 0 / -EXXX（带数据的接口成功返回非负值），契约写在头注释
非成熟接口：loc_code_t rc = SRC_LOC()（0 成功 / 非 0 位置码），调用方只判 != 0
禁止：      自造数值错误码、旧错误事件树、旧 64 位错误描述符、OS_*、
            把 errno 与位置码拼进一个值
```

---

## 1. 现状证据（动手前的事实基线）

以下为 2026-12-19 对工作树的 grep 口径统计（启发式，非门禁结论）：

### 1.1 旧错误描述符体系的使用面与语义厚度严重不匹配

- 迁移前 `src/` 中约 **150 个文件**使用旧 64 位错误描述符类型，约 **401 个函数
  签名**返回该类型，**95 处 kshell handler** 用它作返回值，74 篇 `Docs/` 提到
  该旧术语。
- 旧体系错误构造调用约 **268 处**；各类 `namespace ... REASONS` 约 **104 个**。
- 真正**读取旧描述符字段做业务分支**的生产代码只有个位数：
  - `src/user/kshell_proc_commands.cpp:125,139` 与
    `src/scheduler/sched_kshell_commands.cpp:541`：`reason == TASK_STILL_ON_CPU`
    做收尸重试（三份重复逻辑，本质是「稍后重试」）；
  - `src/arch/x86_64/core_hardwares/NVMe/nvme_kshell_commands.cpp:609,646`：
    `reason == fs_mounted` 仅用于多打印一句解释（决策已由失败返回做出）；
  - `tests/host/premap_resident_host_test.cpp:163,226`：仅宿主单测断言 reason。
  - `uproc.cpp` 的 `errno_name()` switch 与 `phase_4_panic_prepare.cpp` 的 switch
    均与旧错误树无关（分别是 VFS errno 表、`kernel_font_meta::reason`）。
- 写而不读的字段：`event_code` / `module_code` / `in_module_location` / `level` /
  `domain` / `free_to_use`；`RETRY` 只赋值无消费、`SUCCESS_BUT_SIDE_AFFECTS` 只赋值
  无消费、`PARTIAL_SUCCESS` 零赋值。
- 诊断解码几乎不存在：旧描述符转文本函数只翻 level/result/domain/module_code，
  `event` 打十六进制，**没有 reason 名字表**；旧描述符打印函数全仓 1 个调用点，
  panic 路径 0 调用；`host_tools/`、`dev_tools/`、`scripts/` 无任何旧描述符解码工具
  （对照 `src_loc` 有 `host_tools/src_loc_decode.py`）。
- 旧错误树在机器侧从未被按 `module → location → event` 分派或查表，本质是
  「数值命名约定 + 64 位返回容器 + 可选的失败标签」。

### 1.2 旧错误定义与新范式其实都很小

- 旧错误定义表的 `OS_*` 自造码在全树仅 **56 处 / 7 个文件**：
  `fs/bdev/bdev_registry.cpp`(15)、`memory/out_surfaces.cpp`(11)、
  `memory/arch/x86_64/AddresSpace_lowhalf.cpp`(9)、
  `arch/x86_64/core_hardwares/x86_arch/DMAR.cpp`(9)、`include/fs/bdev/bdev.h`(8)，
  以及 `Meteor_Lake_MC.h`(3)、`utils/util.cpp`(1)。
- **init.elf 已经是无旧错误树世界**：`src/init/` 全程使用 `loc_code_t` + `SRC_LOC()`，
  宿主端由 `src_loc_decode.py` 解码。这证明 err_loc 与成熟错误语言并存可行。
- 用户态/VFS 侧已经在用负 errno：`src/include/abi/usercall_abi.h` 定义了 34 个
  `E*_V` 常量（数值即 Linux x86_64），VFS/user 源码大量直接使用它们；
  syscall 对外返回本就是「非负 / -errno」。
- 少数把旧描述符当「64 位载荷通道」而非树语义的地方：
  - NVMe `command_result_t.cmd_spcify` 存旧描述符 raw，`make_not_success_*` /
    `raw_analyze` 只做往返；
  - 调度器 `release_kthread` / `zombie_observe` 等返回 raw 旧描述符；
  - `free_to_use` 塞内层失败 raw（`scheduler/user_process.cpp:98`）。

结论：重构的主要成本在**扫接口签名与补契约**，不在错误语义设计；树本身
没有机器消费者，删掉后认知账本显著下降。

---

## 2. 目标错误语言

### 2.1 唯一 errno 表（设计方 2026-12-19 修正：直接依赖标准库）

- **不再新建 `abi/errno.h` 自造总表**；直接 `#include <cerrno>`（C++ 源/头）或
  `<errno.h>`（纯 C 源），使用标准 `E*` 宏。freestanding 下可 include，本项目
  **刻意选择依靠标准库**的 errno 定义，不自造数值/名字表。
- **数值唯一锚点**：标准 `<cerrno>`（Linux x86_64 值），不发明任何新数值/
  新名字段。
- **UABI 冻结常量**：`src/include/abi/usercall_abi.h` 里既有 34 个 `E*_V` 公开
  常量保持不变以兼容用户态冻结 ABI；迁移后的内核代码新写负 errno 直接用标准
  `E*` 宏，不新增 `E*_V` 常量。
- **禁止**：`return -1`、未声明 errno 穿透、`-ENOSYS` 用作普通失败
  （只用于真实未实现调用）、自造数值码。
- errno 表表达不了的诊断细节 → 不塞返回值，改为：
  1. 在失败点用 `printk`/`dev_err`/`init_printk` 打上下文（数值 + 文本）；
  2. 用调用者可分支的标准 errno（如 `-EBUSY` / `-EAGAIN` / `-EOPNOTSUPP`）；
  3. 需要附加状态时用出参 / 返回结构字段，不自造码。

### 2.2 两档接口语言与升级规则

| 档位 | 返回类型 | 允许语义 | 调用方规则 | 适用面 |
|---|---|---|---|---|
| **非成熟期** | `loc_code_t`（`0` 成功 / 非 0 位置码，构造用 `SRC_LOC()`） | 仅「成功/失败 + 出错位置」 | 只允许 `!= 0` 判失败、原样上抛；**禁止**读位置码做语义分支 | 开发期内部接口、bring-up、实验驱动；不进 UABI、不长期跨模块暴露 |
| **成熟期** | `int`：`0` 成功 / `-EXXX` 失败；带值接口成功值必须非负 | 契约声明的标准 errno 语义 | 只可对头文件列出的 errno 分支；按契约决定重试/传播/转换 | 所有稳定接口、跨模块接口、UABI |

- 位置码复用现有 `src/include/abi/src_loc.h`（路径 hash44 + 行号 20 bit 压 u64），
  直接沿用 `SRC_LOC()` / `loc_code_t`，不新建第二套位置编码。宿主解码沿用
  `srcloc.json` + `src_loc_decode.py`。
- **升级（非成熟 → 成熟）**：
  - 独立 commit 把返回类型改为 `int`，同 commit 补齐契约注释与调用方分支；
  - 不允许同一接口混用两种语言，不允许把位置码与 errno 编码进同一个值；
  - 升级条件对齐 draft→spec 精神：编译过 + 测试过 + 语义冷却稳定。
- 失败即停机的路径（panic / 早期 init fatal）可继续用位置码定位；成熟期常规
  控制流用 errno，位置靠日志/栈/符号。

### 2.3 成熟接口契约纪律

每个成熟/跨模块接口在声明处**必须**用注释声明：

1. 成功返回值（`0` 或非负值含义）；
2. 每个可能返回的负 errno 及其语义触发条件；
3. 是否 retryable（如 `-EBUSY` / `-EAGAIN`）、是否 caller-correctable
   （如 `-EINVAL` / `-EFAULT`）；
4. 失败副作用（是否回滚干净、是否可能部分生效——禁止靠「成功但带子码」偷偷表达）。

模板：

```cpp
/*
 * 语义：<一句话>
 * 返回：
 *   0        成功
 *   -EINVAL  参数非法：<具体条件>
 *   -ENOMEM  内存/配额不足，无副作用
 *   -EBUSY   目标仍被占用；retryable，可稍后重试
 * 失败副作用：全部回滚 / 无（若部分失败必须显式写明）
 */
int foo(...);
```

配套规则：

- 契约里没列的 errno 视为实现违约，测试应抓；接口变更 errno 集合 = 接口变更。
- 下层 errno 到上层契约做**边界翻译**（如底层 `-EIO` 上层只承诺 `-ENOENT/-EINVAL`
  时在适配层映射，并保留源点日志），禁止野 errno 穿透对外契约。
- 关键 API 是否加 `[[nodiscard]]` 可另议（Linux 用 `__must_check` 的思路）。
- 数据/指针型接口惯例（已拍板，见 §8）：默认 `int rc + 出参`，不引 Linux 式
  error pointer；同一模块不混用。

---

## 3. 存量特殊语义点的落地映射

| 现位置 | 现语义 | 新方案 |
|---|---|---|
| `kshell_proc_commands.cpp:125,139`、`sched_kshell_commands.cpp:541`、`scheduler/user_process.cpp:83` | `TASK_STILL_ON_CPU` 重试收尸 | 返回 `-EBUSY`，契约标 retryable；三份重复重试封装收敛为一个 helper |
| `nvme_kshell_commands.cpp:609,646` | offline/shutdown 被 FS 挂载拒绝 | 返回 `-EBUSY`；`offline()/shutdown()` 失败点 `printk` 具体原因（含 pin 计数）；kshell 打印 `-EBUSY` 符号名，不建 `offline_results::fail_reasons` 树 |
| `UMMU_FETCH_PAGE_NOT_BACKED`（ummu/vfs 大量生产、生产消费只看失败、宿主测试断言 reason） | 「页未 backing」 | 语义映射到标准 errno（`-ENOENT` 或 `-EFAULT` 二者择一并写入契约）；宿主测试改为断言 errno |
| NVMe `command_result_t.cmd_spcify` 塞 raw 旧描述符 | 命令未到控制器的错误透传 | 已改为 `not_success_errno` + `err_fields.err` 负 errno；`NVMe_surface.h` 提供 `make_not_success_errno`/`command_result_is_error`/`command_result_errno`；硬件状态字段保持原语义 |
| 调度器 raw 错误返回 / `zombie_observe` | 跨 kthread 生命周期错误通道 | 接口返回 `int` + 出参（如 `bool`/观察结果结构）表达「成功且结果」；`free_to_use` 塞内层 raw 改用出参或日志 |
| `SUCCESS_BUT_SIDE_AFFECTS` / `RETRY` / `PARTIAL_SUCCESS` | 无分支消费者或仅赋值 | 不保留编码：成功带副作用用出参说明；需重试语义直接 `-EAGAIN/-EBUSY` |
| kshell handler 旧错误描述符（95 处） | 命令返回 | 新 handler 签名 `int`（`0` 成功，`<0` 失败）；`kshell_v2` 统计改 `< 0` 判失败；`errno_name(int)` 供 kshell/printk 打符号名 |
| 旧描述符字段解码打印函数 | 字段解码打印 | 打印 `errno_name(-rc)` + 数值，需要时在源点打上下文；旧打印函数整体退役 |
| `OS_*` 自造码 56 处 | 旧错误表 | 逐调用点按语义映射到标准 errno，不做 1:1 机械翻译；`OS_EARLY_RETURN` 这类哨兵单独消除；删旧错误定义文件 |

---

## 4. 分阶段迁移路线（每跳可编译、可 bisect）

总原则：**先立新语言与防回潮门禁 → 公共返回面与适配层 → 按子系统自底向上扫 →
最后删旧世界**。禁止一次性全仓替换；禁止把重构与功能改动混 commit。

### Phase 0：基础设施与纪律（小 commit 系列，独立可编译）

1. errno 来源：按设计方最终决定直接 `#include <cerrno>`，不自建 `abi/errno.h`；
   `usercall_abi.h` 的公开 `E*_V` 名与数值保持不变。
2. 规范正文（本 draft）：两档语言定义与升级条件；契约注释模板与边界翻译规则；
   禁止自造码 / `return -1` / 野 errno 穿透。
3. 位置码沿用 `SRC_LOC()` / `loc_code_t`（机制复用 `src_loc.h`）。
4. `dev_tools/hygiene-check` 加**半冻结棘轮**：新增/迁移中的代码禁止新增旧错误
   描述符类型、旧构造/解码函数、`NS::FAIL_REASONS`、`OS_*` 自造宏、新 `*_EVENTS`
   树；存量以基线白名单冻结，只减不增。接入 run-ci preflight。
5. 设计方拍板后修订 `Docs/CONSTITUTION.md` §3.2 / §5 与红线 #5；旧错误树蓝图
   标注废弃待删，最终按史官纪律由 commit message 记录历史，不另写历史文档。

### Phase 1：公共返回面与过渡适配

1. **kshell handler 公共面**：`src/include/shell/kshell_v2.h` 定义新 `int` handler
   类型；加过渡适配器兼容未迁移 handler；随后按 `*_kshell_commands.cpp` 逐文件改
   `int`（每文件/每组一个 commit，每跳编译过）。
2. **调度器跨接口 raw 错误返回**：从最小闭环
   `zombie_observe`/`release_kthread`/`release_user_process` 改 `int` + 出参，同步
   改调用方（`NVMe_init_thread`、`kshell_proc_commands`、`sched_kshell_commands`、
   `process_teardown` 等）；顺手把 `TASK_STILL_ON_CPU` 分支落 `-EBUSY` 作为第一个
   契约样板，重试封装收敛。
3. **`errno_name` 公共化**：从 `src/user/uproc.cpp` 提升到通用层，kshell 失败输出
   打印 `-ENOENT` 这类符号名；日志不再依赖 reason 表。

### Phase 2：按子系统自底向上迁移

每子系统按「叶子接口 → 中间层 → 上层/kshell」顺序；每个 commit 只含一个逻辑
变更，接口签名 + 头契约注释 + 同模块调用方在同 commit 内保持可编译；跨模块调用方
由接口先提供适配再删。

建议顺序与要点：

1. **scheduler release 闭环 + `kshell_proc_commands`**（试点头号候选）：覆盖唯一
   真实 reason 分支与 raw 通道，样板价值最高；
2. **`fs/bdev` + `fs/tmpfs`**：消掉大部分 `OS_*`（56 处中 23 处），产出 `-ERRNO`
   契约样板；同步 NVMe `offline/shutdown` 的 `-EBUSY`；
3. **`memory`**（量最大）：`out_surfaces` / `AddresSpace*` / `KspacMapMgr*` /
   `FreePagesAllocator*` / `kpoolmemmgr` 等；`FreePagesAllocator::alloc(..., ...)`
   类出参改 `int rc`；消剩余 `OS_*`；
4. **`user` + `ummu` + `vfs`**：边界包装改负 errno；`UMMU_FETCH_PAGE_NOT_BACKED`
   归并标准 errno；`uproc` 仍保留 errno 表作为唯一命名源；
5. **`arch/x86_64`**（含 NVMe / r8169 / e1000e / PCIe / 中断 / Processor）：
   硬件 bring-up 且语义未定的内部接口可保留 `SRC_LOC()`/`loc_code_t`；稳定且被依赖
   的接口升负 errno；NVMe `command_result_t` 单独 commit 改 `not_success_errno`；
6. **`net`、`console`、`debug`、`firmware` 等收尾**，更新对应 `tests/host` 中
   引用旧错误描述符的宿主单测（改为断言具体 errno/loc）。

迁移手法硬约束：

- 纯搬家/重命名与行为改写分开 commit；
- 过渡适配器必须是显式、可删的薄层，禁止永久双轨；
- 每跳 `scripts/build_image.sh` + TCG 冒烟达标；每子系统迁完跑对应宿主单测与一条
  `.tmt`（`scripts/run/run-ci.sh --accel tcg <x.tmt>`）回归；
- 涉及接口/语义决策的改动，按史官纪律在 commit message 记录设计方反馈与理由。

### Phase 3：删除旧世界

1. 删 `src/include/abi/os_error_definitions.h`、`src/os_error_definitions.cpp`，
   从 CMake/模块对象库移除引用（清 57 处 include）。
2. 删各模块旧错误树头/命名空间：`scheduler_types.h` 的 `*_EVENTS`、内存各
   `FAIL_REASONS`、`vfsmodule_err_definitions.h`、NVMe `NVMe_events`、HPET/DMAR
   等旧错误定义，以及其余模块的旧错误树。
3. 删旧错误描述符转文本/打印/panic 辅助函数与 `printk.cpp` 内旧字段名表。
4. 删全部过渡适配器；`hygiene-check` 棘轮升级为硬禁止旧错误体系关键字与 `OS_*`
   自造码。
5. 文档收口：删 `Docs/ModuleErrorTree.md`；更新 `KERNEL_REFERENCE.md`、
   `CONSTITUTION.md`、`README.md` 与 `Docs/` 活文档引用。
6. 清 `tests/host` 白名单与 CMake 源项，最后跑全量 CI 基线。

---

## 5. 验证、门禁与诊断替代

- **编译/运行时**：每跳 kernel.elf/init.elf g++ 零错；目标 TCG 到 `KSH_READY` 或
  `BOOT_OK` 且 `REASON=MATCH`。
- **静态门禁**（`dev_tools/hygiene-check` 接入 run-ci preflight）：
  - 新增/修改文件禁止旧错误描述符类型、旧构造/解码函数、`FAIL_REASONS`、`OS_*`、
    新 `*_EVENTS`；`src/` 下由旧错误体系关键字门禁检查 0 出现；
  - 可后续加「头文件公开函数声明须含返回契约注释块」的弱校验（先人工审，
    不急着上正则 hack）。
- **契约测试**：成熟接口错误路径显式断言具体负 errno（不只断非零）；宿主单测只需
  链接对应模块源，不受内核工具链约束。
- **诊断能力不降级**：源点 `printk` 上下文 + `errno_name` 符号输出 + panic /
  vmcore / fullmemdump + `src_loc` 在非成熟/init 的保留。旧描述符的
  event/module/level 字段此前从未被机器消费，删除不损失任何现有自动化分析能力。

---

## 6. 影响面清单（便于拆 commit）

| 范畴 | 位置 | 备注 |
|---|---|---|
| 旧错误定义与类型 | `src/include/abi/os_error_definitions.h`、`src/os_error_definitions.cpp` | 57 处 include，分阶段归零后已删除 |
| 旧错误树头/命名空间 | `include/Scheduler/scheduler_types.h`、`include/memory/*.h`、`include/vfs/vfsmodule_err_definitions.h`、`include/arch/...` 各硬件头 | 含大量 `constexpr uint16_t` reason，已删除 |
| 旧描述符签名主体 | 150 个文件、~401 处返回旧描述符/raw | 已按子系统迁移为负 errno / 位置码 |
| kshell handler | 95 处 handler + `kshell_v2.h` `kshell_v2_handler_t` | 已改为 `int` 返回（0 成功 / 负 errno） |
| 旧描述符载荷通道 | NVMe `command_result_t`、调度器 raw 返回 / `free_to_use` | 已迁移 |
| 日志打印层 | `src/log/printk.{h,cpp}`、`include/log/printk.h`、`errno_name` | 公共 errno 名表 |
| 宿主测试 | `tests/host/` 引用旧描述符的测试文件 | 已随对应模块迁移 |
| 文档 | `CONSTITUTION.md`、`KERNEL_REFERENCE.md`、`ModuleErrorTree.md`、`README.md` 及 `Docs/` 全目录 | Wave 8 收口完成 |

---

## 7. 不做的事

- 不引入 C++ exception / RTTI 等已禁特性；不引入第二套自定义错误码体系。
- 不把 errno 扩展成「模块 + 事件 + 位置」复合编码（避免新瓶装旧酒）。
- 不为了「统一」去改 UABI 已冻结的公开 errno 数值与名字（`E*_V` 保持兼容）。
- 不强制成熟接口携带位置码；`loc_code_t` 只服务非成熟期开发，不进入对外契约。
- 不把重构与功能/性能优化混在同一 commit。

---

## 8. 已拍板事项与验收标准（2026-12-19）

| # | 问题 | 设计方决定 |
|---|---|---|
| 1 | errno 常量命名 | **依赖标准库**：直接 `#include <cerrno>`（freestanding 可用），不自建 errno 表；既有 UABI `E*_V` 冻结常量保持兼容，内核新写用标准 `E*` |
| 2 | 数据/指针接口惯例 | **A**：默认 `int rc + 出参`，不引 error pointer（不用 `ERR_PTR/IS_ERR/PTR_ERR`） |
| 3 | err_loc 对外命名 | **A**：直接沿用 `SRC_LOC()` / `loc_code_t`，机制与叫法都不动 |
| 4 | 第一刀试点 | 由 PM 按路线执行（scheduler release → kshell_proc_commands 优先） |
| 5 | UMMU 语义映射 | 到时候再说（实施该模块时按当时语义现场拍板） |
| 6 | 契约注释门禁 | 仅人审模板（起步） |

其余事项设计方不再逐条回答，按本文路线执行即可。**总验收标准**：

```sh
# 仅限 src/ 下头文件与源文件；由 hygiene-check 的旧错误体系关键字门禁检查必须 0 出现
python3 dev_tools/hygiene-check/check.py   # -> HYGIENE PASS
```

最终代码语言以 `int rc + 出参` 负 errno 为成熟接口，非成熟内部接口可保留
`SRC_LOC()`/`loc_code_t`；旧错误定义文件与全部旧错误树已从 `src/` 删除。

---

*（按 HISTORIAN / CONSTITUTION §七 拆分 commit；本文档保留在 Docs 作为本次
大役的统一蓝本，成熟后按需升级为 `_spec.md`。）*

---

## 执行记录（Wave 7 收尾，2026-12-19）

- **src 迁移 7 跳**（已全部落库）：
  1. `f7546bb5` scheduler
  2. `ee0bb5a7` user/ummu
  3. `5645950c` memory
  4. `c3348ee0` fs/vfs
  5. `761ae884` arch/x86_64 核心接口
  6. `c9c734c9` arch/x86_64 驱动（NVMe/e1000e/r8169/PCIe/i8042）
  7. `f12610da` kshell/printk/console/init 收尾并删除 `os_error_definitions`
- **总验收门禁**：`src/` 下头文件与源文件的旧错误体系关键字门禁检查 → 0 出现
  （`dev_tools/hygiene-check/check.py` → `HYGIENE PASS`）。
- **Wave 7 提交**：
  - `5ac79a63` `tests/host` 迁移到负 errno / 新接口契约（16 个引用旧描述符的测试
    文件 + printk/ring 测试与 Makefile 同步；`tests/host` 内已无旧错误体系依赖）。
  - `2da87c5e` `dev_tools/hygiene-check` 新增针对 `src/` 的旧错误体系关键字与
    旧错误定义防回潮门禁 + README/selftest。
  - 文档收口（Wave 7 commit）：`Docs/CONSTITUTION.md` §3.2/红线 #5/#8/§5/§8 改为
    负 errno 新范式；`Docs/KERNEL_REFERENCE.md` 同步；删除
    `Docs/ModuleErrorTree.md`、`Docs/error_code_struct_doc.txt`；本执行记录追加。
- **宿主测试状态**：`make -C tests/host` 相关 target 全部构建通过并可运行通过；
  tmpfs(3129)/s4(485)/bdev_host(401)/vfs(342)/s1(221)/s3a(223)/s3b(215)/BCB_fold(10445 用例)/BCB_ctor/BCB_16g(小 ops 冒烟)/kshell_v2_framework(41)/printk_ring(12)/ring_v2(10)/init_printk(11)/ring_bind(2)/vprintkv2(35)/init_mem_pipeline unit(334)/wheels 等均 PASS。
  注：`shell_screen_host_test` target 引用的源文件与 `shims/` 已不在树内（历史遗留，与错误语言迁移无关），不纳入本轮可运行目标。
- **hygiene 状态**：`python3 dev_tools/hygiene-check/check.py` → `HYGIENE PASS`（10 项全 PASS）；`selftest.py` → PASS。
- **内核产物**：`cmake --build build/kernel --target materials -j22` 零错误（未改 `src/` 行为语义）。

---

## 执行记录（Wave 8 文档库收口，2026-12-19）

- **范围**：`Docs/` 全目录 + 顶层 `README.md`，清除旧错误体系术语残留并按当前
  负 errno 代码现状对齐活契约/设计说明；历史 worklog / BUG 复盘 / 旧 draft 只做
  中性化改写，不重写历史叙事。
- **重点改写**：
  - `README.md` §2.2 改为负 errno 两档错误语言，文档索引去掉已删除的错误树蓝图，
    改指向本文档。
  - `Docs/KERNEL_REFERENCE.md` §八 改为「旧错误体系退役后」的错误语言现状。
  - `Docs/Drivers/NVMe/command_result_discipline.md` 按当前 `NVMe/base.h` 与
    `NVMe_surface.h` 重写：`not_success_errno` + `err_fields.err` 负 errno 通道、
    `make_not_success_errno` / `command_result_is_error` / `command_result_errno`
    生产/消费/桥接契约，删除旧桥接协议与旧返回类型示例。
  - 本文档标题与正文去除旧术语字面量，保留全部设计决定、映射、阶段、验收方式
    与 Wave 7 执行记录，并追加本 Wave 8 记录。
- **验收**：`Docs/` 与 `README.md` 的旧错误体系关键字检索 0 命中；
  `Docs/` 内不再有指向已删除错误树蓝图/旧错误定义文件的坏链接；
  未改动 `src/` 代码语义。
- **提交**：文档收口 commit（见 git log，本记录所在 commit）。
