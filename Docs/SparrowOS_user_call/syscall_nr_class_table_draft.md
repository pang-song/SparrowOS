# 调用号去 class 位 + rodata 调用类型表 ABI 草案

> 草案 — 2026-12-19
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，设计方一句话即可覆盖。
> 决策上下文进 git log；本文件只记录当前设计结论与待拍板项。
>
> 关联：
> - `Docs/SparrowOS_user_call/direct_syscall_abi_draft.md`（§1 `rax` 编码、§4 分类语义）
> - `Docs/SparrowOS_user_call/syscall_entry_wrapper_contract_draft.md`（入口 wrapper 与 class 2 返回契约）
> - `Docs/SparrowOS_user_call/uabi_versioning_draft.md`（版本纪律）
> - `Docs/CONSTITUTION.md` §9（调用号分区与 `LINUX_NR_` / `SPARROW_NR_` 命名）

---

## 0. 一句话结论

**调用号寄存器 `rax[63:0]` 全部是调用号（nr），不再在寄存器里编码 class。**
调用类型（`FAST` / `SHADOW` / `BLOCK` / `RSVD`）仍然存在，但变成「每个 nr 绑死一个属性」，
由内核 **`src/user/syscall.cpp` 内私有**的 `.rodata` 表（唯一数据结构）按 nr 直接索引查得：

- 表索引 = 调用号 `nr`（不是压缩序号）；
- 表项 = `uint8_t`，1 字节：
  - `bits[1:0]`：调用类型（class）；
  - `bits[7:2]`：暂时保留，当前恒为 0，后续扩展用；
- 未使用的 nr 一律填 `3`（`SPARROW_SC_RSVD`）作保护性哨兵，不能落成默认 `0`（`FAST`）。

这是一次 **ABI 级破坏性变更**：内核与用户态 shim 都要改，旧程序若仍往 `rax` 高位塞 class 位，
会被当作一个巨大的 nr 查表 → 越界 / 未使用 → `-ENOSYS`。

---

## 1. 为什么要去掉寄存器里的 class 位

现状（`direct_syscall_abi_draft.md` §1）：

```
 63      62 61                                              0
┌──────────┬─────────────────────────────────────────────────┐
│  class   │              call number (nr)                   │
│  2 bits  │                 62 bits                         │
└──────────┴─────────────────────────────────────────────────┘
```

问题：

1. **class 是编译期 ABI 属性，却让每次调用都携带一遍。** 同一个 nr 的 class 不会因为
   调用点不同而变化，把它放进 `rax[63:62]` 只是把表信息重复编码到寄存器。
2. **裸 Linux 编号被当成错误。** 现状下 `rax = 9` 会被解析成 `class=0, nr=9`，
   而 `mmap(9)` 真实是 `class 1 SHADOW`，因此被 dispatcher 判成
   `class != expected -> -EINVAL`。Linux 兼容调用本来应当让 `rax` 就是 Linux 原号，
   不该要求调用方额外抬高位。
3. **class 校验逻辑散落在多处。** `user_syscall_shadow_try` 先看高位 class 再查表；
   每个 `case` 里再重复 `if (cls != SPARROW_SC_...) -> -EINVAL`。class 集中到表里后，
   dispatcher 入口查一次表即可，每个 nr 的绑定关系由表唯一表达。
4. **`rax` 的地址空间被白白切掉 2 位。** 虽然当前用不到 62 位以上，但 ABI 设计上
   没必要把「调用号」和「调用类型」挤在同一个寄存器字段里。

---

## 2. 新 ABI 编码

### 2.1 `rax`：纯 64 位调用号

```
 63                                                              0
┌─────────────────────────────────────────────────────────────────┐
│                         call number (nr)                        │
│                            64 bits                              │
└─────────────────────────────────────────────────────────────────┘
```

- 入口：`rax` = nr（完整 64 位，无 class 位、无掩码）。
- 返回：`rax` = 非负结果 / `-errno`，语义不变。
- 参数寄存器与返回语义保持现状：`rdi/rsi/rdx/rcx/r8/r9`，返回 `rax`。
- **调用方不再编码 class**；同一个 nr 只有一种合法调用类型。

### 2.2 编码常量清理

`usercall_abi.h` 中原有的编码设施全部退出 ABI 语义：

| 旧设施 | 处理 |
|---|---|
| `SPARROW_SYSCALL_CLASS_SHIFT = 62` | 删除 |
| `SPARROW_SYSCALL_NR_MASK` | 删除（nr 不再被掩码） |
| `sparrow_syscall_class(rax)` | 删除；改为 `syscall.cpp` 私有按 nr 查表的 `syscall_class_of(nr)` |
| `sparrow_syscall_enc(cls, nr)` | 删除；入口值就是 nr，不存在「编码」 |
| `sparrow_syscall_nr(rax)` | 删除（`rax` 本身就是完整 nr） |
| `SPARROW_RAX_<NAME>` | **统一删除该套别名**；用户 shim 与内核直接使用 `LINUX_NR_*` / `SPARROW_NR_*` 常量 |

> 核对：`SPARROW_NR_*` / `LINUX_NR_*` 的常量名与分区规则仍按宪法 §9：
> `nr <= 0x1000` 用 `LINUX_NR_`，`nr > 0x1000` 用 `SPARROW_NR_`。

### 2.3 调用类型取值（不变）

| 编码 | 名字 | 语义 |
|---|---|---|
| `0` | `SPARROW_SC_FAST` | 当前特权上下文有界快路径 |
| `1` | `SPARROW_SC_SHADOW` | 特权影子上下文（`priv_stack`，IF=1） |
| `2` | `SPARROW_SC_BLOCK` | 直接调度器操作（exit / yield / sleep 一类） |
| `3` | `SPARROW_SC_RSVD` | 保留 / 未使用槽位的保护值 → `-ENOSYS` |

语义本身不变（见 `direct_syscall_abi_draft.md` §4）；变化的只是「这个属性从哪里查」。

---

## 3. rodata 调用类型表

### 3.1 表结构（私有数据结构，仅 `src/user/syscall.cpp`）

```cpp
/* 定义在 src/user/syscall.cpp 文件内匿名命名空间（私有、唯一数据结构）：
 * 类型名与对象名固定为 sparrow_syscall_class_table_t / SPARROW_SYSCALL_CLASS_TABLE，
 * 不放入 abi/usercall_abi.h，不由内核其他模块引用，也不暴露给用户侧。 */
inline constexpr uint32_t SPARROW_SYSCALL_CLASS_TABLE_SIZE = 0x2000;  /* 8 KiB */

/* GCC C++ 前端不允许 constexpr lambda 直接返回局部数组（0918e3b2 同坑），
 * 用只含数组的平凡结构包一层；内存布局仍是 rodata 中 0x2000 字节数组
 * （kernel.elf 中为 LOCAL OBJECT），下标写法 SPARROW_SYSCALL_CLASS_TABLE[nr] 不变。 */
struct sparrow_syscall_class_table_t {
    uint8_t entry[SPARROW_SYSCALL_CLASS_TABLE_SIZE];
    constexpr uint8_t operator[](uint64_t nr) const { return entry[nr]; }
};

inline constexpr sparrow_syscall_class_table_t SPARROW_SYSCALL_CLASS_TABLE = [] {
    sparrow_syscall_class_table_t t{};
    for (uint32_t i = 0; i < SPARROW_SYSCALL_CLASS_TABLE_SIZE; ++i)
        t.entry[i] = static_cast<uint8_t>(SPARROW_SC_RSVD);   /* 未使用槽位保护性哨兵 */
    /* ... 已定义 nr 逐项覆盖为真实 class ... */
    return t;
}();

/* 仅本文件消费：越界 nr 安全 fail-closed 为 RSVD，不越界读表。 */
inline constexpr uint64_t syscall_class_of(uint64_t nr)
{
    if (nr >= SPARROW_SYSCALL_CLASS_TABLE_SIZE) return SPARROW_SC_RSVD;
    return static_cast<uint64_t>(SPARROW_SYSCALL_CLASS_TABLE[nr] & 0x3u);
}
```

规则：

1. **索引就是 nr**：`entry = table[nr]`，不做任何偏移映射或压缩。
2. **先做边界检查**：`nr >= 表长度` → `-ENOSYS`，绝不对表做越界读。
   64 位 `nr` 任意值都必须安全 fail-closed。
3. **低 2 位解出 class**：`cls = entry & 0x3`。
4. **未使用槽位填 `3`**：`cls == 3` → `-ENOSYS`。这是保护性设计：
   若误用默认零填充，未定义调用会落到 class 0 `FAST` 直通路径；填 3 则一律拒绝。
5. **高 6 位 `[7:2]` 当前全部为 0**：现阶段内核读侧只取低 2 位；表值可由编译期
   `static_assert` 保证高 6 位为 0。未来启用 `[7:2]` 的语义另行立项，不在本稿定义。
6. **表放 `.rodata`**：内核只读，运行期不可改写；使用方拿稳定地址直接索引。

### 3.2 表长与覆盖范围

- 表长**固定上限 8 KiB**：`syscall.cpp` 内 `SPARROW_SYSCALL_CLASS_TABLE_SIZE = 0x2000`（8192 项），
  索引 `nr ∈ [0, 0x1FFF]`；直接索引，无分支 / 无二分查找。
- 分区（与宪法 §9 的 `<= 0x1000` / `> 0x1000` 一致）：
  - `[0, 0x1000]`（即 `[0, 4k]`）：Linux x86_64 兼容区，仅实际使用的 nr 填真实 class，
    其余填 3；
  - `[0x1001, 0x1FFF]`（即 `(4k, 8k)`，`4k+1 .. 8k-1`）：SparrowOS 私有区，当前有效项
    （`FUTEX_WAIT=0x1002`、`FUTEX_WAKE=0x1003`、`THREAD_SPAWN=0x1020`）填真实 class，
    其余填 3。
- 任何新调用 nr 都必须落在 `[0, 0x1FFF]` 内；越界 nr 一律 `-ENOSYS`。
  **不采用稀疏大号**，不因新增 nr 动态扩表；定义 nr 常量时用 `static_assert(nr < 表长)` 兜底。

### 3.3 构造纪律（避免默认 0 陷阱）

不要用「只写有效项、其余默认 0」的数组初始化；那会让空洞变成 `FAST`。
实际实现按 §3.1 的 lambda 先把整张表填成 `SPARROW_SC_RSVD`，再逐项覆盖有效 nr；
表定义与 `syscall_class_of(nr)` 都在 `src/user/syscall.cpp` 匿名命名空间内，
`static_assert` 同文件强制所有表项高 6 位为 0。

---

## 4. 内核侧改动面

### 4.1 dispatcher 入口

`src/user/syscall.cpp` 的入口 `user_abi_cpp_enter_v2`：

- 删除 `sparrow_syscall_class(entry_rax)` / `sparrow_syscall_nr(entry_rax)` 的旧拆包；
  `nr = frame->rax` 即完整 nr。
- 入口统一查表：
  - `nr >= 表长` → `-ENOSYS`（可限流告警，沿用旧未知 nr 日志口径）；
  - `cls = syscall_class_of(nr)`（私有 helper 查表取低 2 位；越界直接 RSVD）；
  - `cls == SPARROW_SC_RSVD` → `-ENOSYS`。
- 删除所有 `case` 里的 `if (cls != SPARROW_SC_...) -> -EINVAL` 重复校验：
  nr → class 已由表绑死，调用方无法再传错 class。
- 入口经 `syscall_entry_fn_of(nr)` 取表项 `direct_fun_entry`，按 `cls` 分流执行路径：
  - class 0（FAST）/ class 2（BLOCK）：直接传 `rsp0` 上的 `frame` 调 `fn(frame)`；
    wrapper 签名统一为 `syscall_entry_fn_t = void (*)(x64_standard_context_v2*)`
    （`x64_sys_*` wrapper）；
  - class 1（SHADOW）：先把 `*frame` 保存为 `uctx->xtd_ctx`，再在影子入口以
    `fn(nullptr)` 调 wrapper。
- 分流来源从「寄存器高位」变成「表项低位」。
- 日志中不再打印调用方传入的 `class`；保留 `nr`，必要时打印 `表查到的 class` 以便诊断。

### 4.2 SHADOW 入口门

`shadow_nr_handled(nr)`：

- 旧逻辑：先 `sparrow_syscall_class(entry_rax) != SHADOW` 返回 false，再查
  `SHADOW_TABLE`。
- 新逻辑：`nr` 为纯调用号；`syscall_class_of(nr) == SHADOW` 且表项
  `syscall_entry_fn_of(nr) != nullptr`（原 `SHADOW_TABLE` 已并入统一入口表）才接管。
- `user_syscall_shadow_main` 中 `nr` 直接取 `uctx->xtd_ctx.rax`（不再掩码），影子业务体以
  `fn(nullptr)` 调 `x64_sys_*` wrapper。

### 4.3 其他内核引用

已确认直接受影响的点（实现时全部同步）：

- `src/user/syscall.cpp`：入口 `user_abi_cpp_enter_v2`、`user_syscall_shadow_main`、
  `syscall_entry_fn_of`、`shadow_nr_handled` 全部按纯 nr 查表（原 `SHADOW_TABLE` /
  `user_syscall_shadow_try` / `user_syscall_dispatch` 已收口），移除高位 class 解析。
- `src/include/user/user_obs.h`：只使用 `LINUX_NR_*` / `SPARROW_NR_*` 常量，不受位宽影响，
  但需检查是否还有假定 `rax` 带 class 的地方。
- 若 `user_abi_cpp_enter` 或 asm 入口有注释/常量提及 `rax[63:62]`，同步更新。
- `tests/host/abi_layout_test.cpp`：删除 `CLAS_SHIFT` / `NR_MASK` / `enc()` 断言，
  新增表项与 nr 的绑定断言、未使用槽位 == 3、边界越界行为。

### 4.4 表的存放与消费边界（设计方 2026-12-20 修正）

- **唯一落点**：`sparrow_syscall_class_table_t` 与 `SPARROW_SYSCALL_CLASS_TABLE` 定义
  在 `src/user/syscall.cpp` 文件内匿名命名空间，是**内核私有数据结构**；表在
  `kernel.elf` 中为 `.rodata` 的 LOCAL OBJECT（8192 B）。
- **唯一消费者**：仅 `src/user/syscall.cpp` 自己的入口门 / dispatcher 经文件内
  `syscall_class_of(nr)` 消费该表。
- **`abi/usercall_abi.h` 不暴露表**：头文件只保留 `SPARROW_SC_*` 与
  `LINUX_NR_*` / `SPARROW_NR_*` 常量；不定义表类型、表对象或查询 helper。
- **用户侧不查表**：用户 shim 只用纯 nr 常量；宿主 `abi_layout_test.cpp` 只复核
  公共常量取值，不再引用私有表。

---

## 5. 用户态与工具链改动面

### 5.1 用户运行时 shim

现状用户 shim 通过 `SPARROW_RAX_*` 拿编码后的入口值（如
`userland/0.1/runtime/syscall_abi.cpp`、`arch_prctl.cpp`、`futex.cpp`、
`thread_spawn.cpp`，以及 `userland/0.1/include/user_runtime.h` 的 `UABI_SYS_*` 别名）。

改动：

- **统一删除 `SPARROW_RAX_*` 别名**；各 runtime shim 直接使用 `LINUX_NR_*` /
  `SPARROW_NR_*` 常量作为 `rax` 入口值。
- 入口值变为**纯 nr**：例如 `write` 从 `0x4000000000000001` 变成 `LINUX_NR_WRITE`
  （值 `1`），`mmap` 从 `0x4000000000000009` 变成 `LINUX_NR_MMAP`（值 `9`），
  `nanosleep` 从 `0x8000000000000023` 变成 `LINUX_NR_NANOSLEEP`（值 `35`）。
- 后续新增 shim 不再需要「查 class、左移 62、或 nr」的模板注释；`syscall6(nr, ...)`
  第一个参数就是 nr。
- `userland/0.1/include/user_runtime.h` 的 `UABI_SYS_*` 若保留则直接等于对应
  `LINUX_NR_*` / `SPARROW_NR_*`；`user_futex.h` 等文件里「class 2 / class 1」注释改为
  「由调用类型表绑定为 BLOCK / SHADOW」。
- 由于入口编码改变，**所有既有用户二进制/固件镜像必须用新头文件重编**；
  旧二进制里带 class 高位的 `rax` 将查表失败（越界或未使用槽）→ `-ENOSYS`。

### 5.2 ABI 版本归属

- 去除 `rax` 高位 class 编码属于**入口编码不向后兼容**（调用语义/返回/errno 不变）：
  在当前 0.2.2.5 维护期、无对外独立旧二进制、同仓同步重编的前提下，经设计方拍板
  **维持版本号不变**；若将来存在外部旧程序/冻结镜像，此类编码重排必须按宪法 §9 抬 major。
  详见 §6 第 1 条。

---

## 6. 已拍板项与遗留讨论

1. **版本号归属（已定）**：维持 **0.2.2.5 不变**，本次定位为「维护期内部 ABI 编码整顿」：
   不新增调用能力，不改调用的参数/返回/errno/副作用语义，只去掉入口 `rax` 的 class 位。
   当前处于 0.2.2.5、无对外发布的独立旧用户二进制，内核与用户态同仓同步重编，
   因此暂不变更版本号；**不保留旧编码兼容期，不做双解析**，旧入口编码一律
   `-ENOSYS`。若将来出现外部旧程序/冻结镜像，此类编码重排必须按宪法 §9 抬 major。
   措辞统一为「调用语义不变、入口编码不向后兼容」，不写成「patch 兼容」。
2. **表长/上限策略（已定）**：表长上限 **8 KiB（`0x2000` 项，索引 `0..0x1FFF`）**；
   `[0, 4k]`（`0..0x1000`）为 Linux 兼容区，`(4k, 8k)`（`0x1001..0x1FFF`）为
   SparrowOS 私有区；不采用稀疏大号，越界 nr 一律 `-ENOSYS`。
3. **表的定义方式（已定，2026-12-20 设计方修正）**：表**不放** `usercall_abi.h`，
   专放 `src/user/syscall.cpp` 内匿名命名空间作为私有数据结构（`sparrow_syscall_class_table_t`
   `SPARROW_SYSCALL_CLASS_TABLE` 为唯一数据结构）；只有 `syscall.cpp` 可消费该表，
   头文件只留公共常量，用户侧不查表。
4. **`SPARROW_RAX_*` 别名去留（已定）**：采用后者 —— 统一改名，删除 `SPARROW_RAX_*`，
   用户 shim 直接用 `SPARROW_NR_*` / `LINUX_NR_*` 常量。
5. **`[7:2]` 保留位的读侧纪律（已定）**：保留位当前全 0；本版在 `syscall.cpp` 内用
   编译期 `static_assert` 强制所有表项高 6 位为 0，读侧只取 `[1:0]`。将来启用
   `[7:2]` 时另立规则并走 ABI 版本处理。
6. **未使用 nr 的行为确认（已定）**：改掉旧口径、采用新口径 —— 表内空洞（填 3）、
   `cls == 3`、越界 nr 一律 `-ENOSYS`；新模型下不存在「调用方传错 class -> `-EINVAL`」。
7. **观测账本（遗留讨论）**：`task_obs.nr_bitmap_printed_0_127` 全量覆盖 [0, OBS_NR_MAX)，对外只打印 [0,127] 子集；`0x1002/0x1020`
   等私有 nr 本来就不在 bitmap 内。本变更不改该限制，是否另立切片扩展观测位图另行讨论。

---

## 7. 实施 WBS（PM 推进表）

> 目标：完成「调用号去 class 位 + rodata 调用类型表」ABI 改造，内核与用户态同仓同步重编，
> 行为/调用语义不变、入口编码不向后兼容；以 `run-ci`（TCG）通过 0.2.2 与 0.2.2.5 的
> kshell 验收为收口判据。当前版本仍为 0.2.2.5。

### 7.1 工作流与并行泳道

```
W0 取基线/冻结契约（本草案）
        │
        ▼
W1 ABI 头文件与宿主断言 ── 阻塞 K1/U1（先定表与 helper 的唯一真值）
        │
        ├── K1 内核泳道（syscall.cpp：shadow_try / shadow_main / dispatch）
        │
        └── U1 用户态泳道（user_runtime.h / runtime shims / 注释与 APP 引用）
                  │
                  ▼
I1 合流：同一原子 commit（新内核只认纯 nr，旧用户态入口必须同步切换，
   不留「内核新编码 + 用户态旧编码」的不可运行中间跳）
        │
        ├── T1 宿主/构建/静态门禁
        ├── T2 run-ci TCG：0.2.2 kshell 验收
        └── T3 run-ci TCG：0.2.2.5 kshell 验收
                  │
                  ▼
D1 文档同步 + 归档收口（判定 draft→spec 仍须冷却）
```

并行纪律：

- **K1 与 U1 文件集不重叠，可同时开发**：K1 只动 `src/user/syscall.cpp`（及必要的内核
  注释）；U1 只动 `userland/0.1/**`。两侧都以 W1 的 `usercall_abi.h` 表/常量/helper 为准，
  不各自复制表或编码规则。
- **合流必须原子**：因入口编码与解码同时翻转，K1/U1 的代码改动在同一个 commit 落地；
  不拆成「内核先改、用户态后补」两个可运行跳（否则中间跳调用全 `-ENOSYS`）。
- **PM 检查点**：W1 完成后核对表覆盖所有已定义 nr；I1 后先跑 T1，再并行推进 T2/T3
  的回归（同一构建产物，串行占 VM 资源，但失败定位互不阻塞）。

### 7.2 任务分解

| WBS | 泳道 | 内容 / 文件 | 完成判据 |
|---|---|---|---|
| **W0** | 文档 | 本草案定稿：纯 64 位 nr、8K 表、`inline constexpr` 共享、删 `SPARROW_RAX_*`、保留位全 0、未使用/越界 `-ENOSYS`、版本维持 0.2.2.5 | 设计方拍板项写入 §6；本 WBS 提交 |
| **W1** | ABI 契约（阻塞） | `src/include/abi/usercall_abi.h`：删除 `CLASS_SHIFT/NR_MASK/sparrow_syscall_class/enc/nr` 与 `SPARROW_RAX_*`，仅保留 `SPARROW_SC_*` 与纯 nr 常量；内核私有表移至 `src/user/syscall.cpp` 匿名命名空间（唯一数据结构，`sparrow_syscall_class_table_t` / `SPARROW_SYSCALL_CLASS_TABLE`，`static_assert` 表项高 6 位为 0）。`tests/host/abi_layout_test.cpp` 改为复核公共常量取值，不引用私有表 | 宿主 `make -C tests/host run_abi_layout` 全绿；`kernel.elf` 中表为 `.rodata` LOCAL OBJECT 8192 B |
| **K1** | 内核（与 U1 并行） | `src/user/syscall.cpp`：定义私有表与文件内 helper；入口 `user_abi_cpp_enter_v2` 以 `frame->rax` 为完整 nr，经 `syscall_entry_fn_of` 取 `syscall_entry_fn_t` wrapper，按表 class 分流（越界/`cls==RSVD` → `-ENOSYS`），删除所有逐 case `cls != ... -> -EINVAL`；`shadow_nr_handled` 查 class 表 + 表项；`user_syscall_shadow_main` 以 `fn(nullptr)` 调 wrapper；同步日志/注释去掉 `rax[63:62]` 描述 | `cmake --build build/kernel --target materials` 通过；无残留 `sparrow_syscall_class/nr/enc` 旧拆包 |
| **U1** | 用户态（与 K1 并行） | `userland/0.1/include/user_runtime.h` 的 `UABI_SYS_*` 直接等于 `LINUX_NR_*` / `SPARROW_NR_*`；`runtime/arch_prctl.cpp`、`futex.cpp`、`thread_spawn.cpp`、`syscall_abi.cpp` 与 `include/user_futex.h` 等改用纯 nr 常量并删除 `SPARROW_RAX_*`/旧 class 注释 | `userland/0.1/build.sh` 全量用户程序编译 + `check_elf.sh` 通过；`grep SPARROW_RAX_` 零命中 |
| **I1** | 合流 | K1 + U1 + W1 同一原子 commit；记录「调用语义不变、入口编码不向后兼容」 | commit 可编译；内核/用户态编码一致 |
| **T1** | 验证（宿主/静态） | `make -C tests/host run_abi_layout`；相关宿主回归（`run_vfs_host`、`run_tmpfs_host`、`run_bdev_vfs_host`、`run_bdev_host` 等受影响面）；`dev_tools/fpu-vector-check/check.sh` | 全绿；内核产物 `.rodata` 含表且无向量指令违规 |
| **T2** | 验证（run-ci TCG，0.2.2） | `scripts/run/run-ci.sh --accel tcg` 驱动 0.2.2 VFS file-backed mmap kshell 验收：主通过 `/tests/ummap_file`（`UMMAP_ALL_OK`，exit=0）与 trunc/eof/kill 负例（期望 `fault vec=14(PF)`）、`/tests/uvfs_ns` 回归（`UVFS_NS_ALL_OK`）；用 `run` + `wait` 收尸并核对 `reaped exit`、无 `PANIC` | 对应测试程序全部按既有判据通过；末行 `RESULT=PASS` 且无 PANIC |
| **T3** | 验证（run-ci TCG，0.2.2.5） | `scripts/run/run-ci.sh --accel tcg` 驱动 0.2.2.5 kshell 验收：`/tests/ubdev_vfs_smoke`（`UBDEV_VFS_SMOKE_OK`，覆盖 mknod/ioctl/msync/MAP_NORESERVE）、`/tests/ubdev_node_smoke`（`UBDEV_NODE_SMOKE_OK`，`/dev/nvme*` + bdevstat）；真实第二盘 rw 项（`ubdev_rw_smoke`）按环境具备测试盘时执行并记录 | 所有可执行项按既有判据通过；`bdevstat` 计数符合预期；无 PANIC/USER-FAULT |
| **D1** | 文档/收口 | 同步 `direct_syscall_abi_draft.md` §1/§4、`syscall_shadow_0_1_draft.md`、`nanosleep_*.md`、`uthreads_avx512_m7t_note.md`、`futex_pc_acceptance_draft.md`、`vfs_*.md` 等旧编码/旧 `SPARROW_RAX_*` 引用；记录验收结果与遗留（`[7:2]` 保留位、观测位图扩展） | 文档不再把 `rax[63:62]` 当现行契约；验收记录入 commit/草案；draft 不提前升 spec（等冷却） |

**WBS 状态（2026-12-20）**：W0 / W1 / K1 / U1 / I1 / T1 / T2 / T3 / D1 已全部完成
（代码与测试见 `67bde09d`，run-ci 携带 `/tests` 见 `fdba0fd2`；2026-12-20 按设计方要求把调用类型表收敛为 `syscall.cpp` 私有唯一数据结构，公共头不再暴露表）。本轮 T3 的
`ubdev_rw_smoke` / `bdev_nosync_observe` / `bdev_eof_kill` 依赖第二块隔离测试盘
（`bdev.test.device=/dev/nvme1n1`），当前 run-ci 单盘环境未具备该测试盘，未在本轮执行；
0.2.2.5 的 syscall 面由已通过的 `ubdev_vfs_smoke`（mknod/ioctl/msync/MAP_NORESERVE）
与 `ubdev_node_smoke`（块设备 open/fstat/pread/pwrite/fsync/ioctl + bdevstat）覆盖。

### 7.3 验收命令基线（按现有工具）

```bash
# 宿主 ABI 契约
make -C tests/host run_abi_layout

# 内核材料 + 用户态独立构建（用户态也可在 K1 并行期单独跑 userland/0.1/build.sh）
cmake --build build/kernel --target materials
userland/0.1/build.sh

# 静态 FPU/向量门禁
dev_tools/fpu-vector-check/check.sh

# run-ci TCG 通用命令面（具体测试程序以 run <path> + wait <tid> 收尸，
# 宿主解析 RUN tid=.. 与 WAIT/reaped 输出；0.2.2 与 0.2.2.5 分别见 T2/T3）
scripts/run/run-ci.sh --accel tcg --cmd 'meminfo'
```

> 注：`scripts/kshell/*.txt` 中部分历史脚本仍写已退役的 `uexec`；本 WBS 不把恢复旧脚本
> 当作改造前提，验收走现行 `run-ci` 的 `run`/`wait`/`bdevstat` 命令面；测试程序名与
> 判据沿用各版本草案（`vfs_0.2.2_tmpfs_mmap.md`、`vfs_0.2.2.5_bdev_inode_draft.md`）。

### 7.4 验收记录（2026-12-20，TCG）

**T1 宿主与静态门禁**

- `abi_layout_test`: pass=209 fail=0（`##ABI_LAYOUT_PASS##`），复核公共 class/nr 常量；
  私有调用类型表只在 `src/user/syscall.cpp` 内由同文件 `static_assert` 约束。
- `vfs_host_test` 342/0、`tmpfs_host_test` 3129/0、`bdev_host_test` 401/0、
  `bdev_vfs_host_test` 147/0。
- `cmake --build build/kernel --target materials` 通过；`SPARROW_SYSCALL_CLASS_TABLE`
  在 `syscall.cpp` 匿名命名空间内为 `.rodata` LOCAL OBJECT（8192 B，`kernel.elf` 符号名带
  `(anonymous namespace)`）；`dev_tools/fpu-vector-check/check.sh` 0 命中。
- `userland/0.1/build.sh` 全量用户程序编译 + `check_elf.sh` 通过。

**T2 run-ci TCG 0.2.2 kshell 验收（PASS）**

`scripts/run/run-ci.sh --accel tcg`（同一 boot 串行 `run`+`wait`，leader tid 12..18）：

| 程序 | 结果 |
|---|---|
| `/tests/ummap_file` | exit=0，`UMMAP_ALL_OK` |
| `/tests/ummap_trunc_kill` | `termination kind=fault vec=14(PF) status=142`，reaped exit=142，`UMMAP_KILL_TRUNC_ARMED` |
| `/tests/ummap_eof_kill` | 同上，`UMMAP_KILL_EOF_ARMED` |
| `/tests/ummap_shared_eof_kill` | 同上，`UMMAP_KILL_SHARED_EOF_ARMED` |
| `/tests/ummap_shared_offset_kill` | 同上，`UMMAP_KILL_SHARED_OFF_ARMED` |
| `/tests/ummap_shared_trunc_reuse_kill` | 同上，`UMMAP_KILL_SHARED_TRUNC_REUSE_ARMED` |
| `/tests/uvfs_ns` | exit=0，`UVFS_NS_S1..S4_OK` + `UVFS_NS_ALL_OK` |

末行 `RESULT=PASS ACCEL=tcg`，串口无 `PANIC` / `USER-FAULT`。

**T3 run-ci TCG 0.2.2.5 kshell 验收（PASS，缺第二盘项除外）**

`scripts/run/run-ci.sh --accel tcg`：

- `/tests/ubdev_vfs_smoke`：exit=0，`UBDEV_VFS_SMOKE_OK`（mknod / ioctl / msync /
  MAP_NORESERVE / mprotect）；
- `/tests/ubdev_node_smoke`：exit=0，`UBDEV_NODE_SMOKE_OK`，扫描
  `nvme0n1` / `nvme0n1p1`（3906/12 页级），`bdevstat` 前后计数正常
  （writeback_attempts=2 / pages=2 / failures=0，fsync_calls=2，dirty_chunks=0）；
- 末行 `RESULT=PASS ACCEL=tcg`，串口无 `PANIC` / `USER-FAULT`。
- 未执行项：`ubdev_rw_smoke` / `bdev_nosync_observe` / `bdev_eof_kill`（需第二块隔离
  测试盘，见上方 WBS 状态说明）。

**私有表收口后复跑（2026-12-20）**：`run-ci --accel tcg` 复跑 `/tests/ummap_file`
（wait 12，`UMMAP_ALL_OK`）与 `/tests/ubdev_vfs_smoke`（wait 13，
`UBDEV_VFS_SMOKE_OK`）均 PASS，串口无 PANIC/USER-FAULT；`abi_layout_test` 209/0。
