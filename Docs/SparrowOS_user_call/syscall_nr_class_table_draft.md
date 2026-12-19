# 调用号去 class 位 + rodata 调用类型表 ABI 草案

> 草案 — 2026-12-19
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，设计方一句话即可覆盖。
> 决策上下文进 git log；本文件只记录当前设计结论与待拍板项。
>
> 关联：
> - `Docs/SparrowOS_user_call/direct_syscall_abi_draft.md`（§1 `rax` 编码、§4 分类语义）
> - `Docs/SparrowOS_user_call/uabi_versioning_draft.md`（版本纪律）
> - `Docs/CONSTITUTION.md` §9（调用号分区与 `LINUX_NR_` / `SPARROW_NR_` 命名）

---

## 0. 一句话结论

**调用号寄存器 `rax[63:0]` 全部是调用号（nr），不再在寄存器里编码 class。**
调用类型（`FAST` / `SHADOW` / `BLOCK` / `RSVD`）仍然存在，但变成「每个 nr 绑死一个属性」，
由内核 `.rodata` 里一张按 nr 直接索引的 `uint8_t` 表查得：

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
| `sparrow_syscall_class(rax)` | 删除；改为按 nr 查表的 `sparrow_syscall_class_of(nr)` |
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

### 3.1 表结构

```c
/* 表在 abi/usercall_abi.h 内以 inline constexpr 共享定义（kernel / user 两端同源） */
inline constexpr uint32_t SPARROW_SYSCALL_CLASS_TABLE_SIZE = 0x2000;  /* 8 KiB */
inline constexpr uint8_t  SPARROW_SYSCALL_CLASS_TABLE[SPARROW_SYSCALL_CLASS_TABLE_SIZE];

/* 每个表项 1 字节：
 *   bits[1:0] = class (SPARROW_SC_*)
 *   bits[7:2] = 保留，当前恒 0
 */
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

- 表长**固定上限 8 KiB**：`SPARROW_SYSCALL_CLASS_TABLE_SIZE = 0x2000`（8192 项），
  索引 `nr ∈ [0, 0x1FFF]`；直接索引，无分支 / 无二分查找。
- 分区（与宪法 §9 的 `<= 0x1000` / `> 0x1000` 一致）：
  - `[0, 0x1000]`（即 `[0, 4k]`）：Linux x86_64 兼容区，仅实际使用的 nr 填真实 class，
    其余填 3；
  - `[0x1001, 0x1FFF]`（即 `(4k, 8k)`，`4k+1 .. 8k-1`）：SparrowOS 私有区，当前有效项
    （`FUTEX_WAIT=0x1002`、`FUTEX_WAKE=0x1003`、`THREAD_SPAWN=0x1020`）填真实 class，
    其余填 3。
- 任何新调用 nr 都必须落在 `[0, 0x1FFF]` 内；越界 nr 一律 `-ENOSYS`。
  **不采用稀疏大号**，不因新增 nr 动态扩表；定义 nr 常量时用 `static_assert(nr < 表长)` 兜底。

### 3.3 建议的表构造方式（避免默认 0 陷阱）

不要用「只写有效项、其余默认 0」的 C 数组初始化；那会让空洞变成 `FAST`。建议用编译期
填充 helper 把整张表先填成 `SPARROW_SC_RSVD`，再逐项覆盖有效 nr：

```cpp
constexpr uint8_t kRsvd = SPARROW_SC_RSVD;

inline constexpr uint8_t SPARROW_SYSCALL_CLASS_TABLE[SPARROW_SYSCALL_CLASS_TABLE_SIZE] = [] {
    uint8_t t[SPARROW_SYSCALL_CLASS_TABLE_SIZE];
    for (auto& e : t) e = kRsvd;      // 未使用 nr 的保护性哨兵
    t[LINUX_NR_WRITE]       = SPARROW_SC_SHADOW;
    t[LINUX_NR_MMAP]        = SPARROW_SC_SHADOW;
    /* ... */
    t[LINUX_NR_NANOSLEEP]   = SPARROW_SC_BLOCK;
    t[LINUX_NR_EXIT]        = SPARROW_SC_BLOCK;
    t[LINUX_NR_EXIT_GROUP]  = SPARROW_SC_BLOCK;
    t[LINUX_NR_ARCH_PRCTL]  = SPARROW_SC_FAST;
    t[SPARROW_NR_FUTEX_WAIT] = SPARROW_SC_BLOCK;
    t[SPARROW_NR_FUTEX_WAKE] = SPARROW_SC_SHADOW;
    t[SPARROW_NR_THREAD_SPAWN] = SPARROW_SC_SHADOW;
    return t;
}();
```

（上面是形态示意，不是本稿要求一次写死的实现；逐项值应与现有 dispatcher 中各 `case`
的 expected class 一一核对。）

---

## 4. 内核侧改动面

### 4.1 dispatcher 入口

`src/user/syscall.cpp` 的 `user_syscall_dispatch`：

- 删除 `sparrow_syscall_class(entry_rax)` / `sparrow_syscall_nr(entry_rax)` 的旧拆包；
  `nr = frame->rax` 即完整 nr。
- 入口统一查表：
  - `nr >= 表长` → `-ENOSYS`（可限流告警，沿用旧未知 nr 日志口径）；
  - `entry = table[nr]`，`cls = entry & 0x3`；
  - `cls == SPARROW_SC_RSVD` → `-ENOSYS`。
- 删除所有 `case` 里的 `if (cls != SPARROW_SC_...) -> -EINVAL` 重复校验：
  nr → class 已由表绑死，调用方无法再传错 class。
- dispatcher 仍按 `cls` 分流执行路径（FAST 当前直通、SHADOW 影子入口、BLOCK 直通），
  但来源从「寄存器高位」变成「表项低位」。
- 日志中不再打印调用方传入的 `class`；保留 `nr`，必要时打印 `表查到的 class` 以便诊断。

### 4.2 SHADOW 入口门

`user_syscall_shadow_try`：

- 旧逻辑：先 `sparrow_syscall_class(entry_rax) != SHADOW` 返回 false，再查
  `SHADOW_TABLE`。
- 新逻辑：`nr = frame->rax` → 查 class 表得到 `cls`；只有 `cls == SHADOW` 且
  `shadow_nr_handled(nr)` 才接管。
- `user_syscall_shadow_main` 中 `nr` 直接取 `uf->rax`（不再掩码）。

### 4.3 其他内核引用

已确认直接受影响的点（实现时全部同步）：

- `src/user/syscall.cpp`：`SHADOW_TABLE` / `user_syscall_shadow_try` / `shadow_main` /
  `user_syscall_dispatch` 全部移除高位 class 解析。
- `src/include/user/user_obs.h`：只使用 `LINUX_NR_*` / `SPARROW_NR_*` 常量，不受位宽影响，
  但需检查是否还有假定 `rax` 带 class 的地方。
- 若 `user_abi_cpp_enter` 或 asm 入口有注释/常量提及 `rax[63:62]`，同步更新。
- `tests/host/abi_layout_test.cpp`：删除 `CLAS_SHIFT` / `NR_MASK` / `enc()` 断言，
  新增表项与 nr 的绑定断言、未使用槽位 == 3、边界越界行为。

### 4.4 表本身的存放与共享

表定义在 `src/include/abi/usercall_abi.h`（与 `LINUX_NR_*` / `SPARROW_NR_*` 同源），
以 `inline constexpr` 数组共享；内核只读引用，链接落 `.rodata`。用户侧包含同一头文件
只做编译期断言（表项绑定、高 6 位为 0 等），**不需要**运行时查表。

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
3. **表的定义方式（已定）**：采用前者 —— `usercall_abi.h` 内 `inline constexpr` 共享表
   （两端同源）；用户侧只做编译期断言，不运行时查表。
4. **`SPARROW_RAX_*` 别名去留（已定）**：采用后者 —— 统一改名，删除 `SPARROW_RAX_*`，
   用户 shim 直接用 `SPARROW_NR_*` / `LINUX_NR_*` 常量。
5. **`[7:2]` 保留位的读侧纪律（已定）**：保留位当前全 0；本版用编译期 `static_assert`
   强制所有表项高 6 位为 0，内核读侧只取 `[1:0]`。将来启用 `[7:2]` 时另立规则并走
   ABI 版本处理。
6. **未使用 nr 的行为确认（已定）**：改掉旧口径、采用新口径 —— 表内空洞（填 3）、
   `cls == 3`、越界 nr 一律 `-ENOSYS`；新模型下不存在「调用方传错 class -> `-EINVAL`」。
7. **观测账本（遗留讨论）**：`task_obs.nr_bitmap_printed_0_127` 全量覆盖 [0, OBS_NR_MAX)，对外只打印 [0,127] 子集；`0x1002/0x1020`
   等私有 nr 本来就不在 bitmap 内。本变更不改该限制，是否另立切片扩展观测位图另行讨论。

---

## 7. 实现顺序建议（落地时拆 commit）

1. **文档 + 头文件契约**：本草案定稿；`usercall_abi.h` 去掉编码设施、加表与查询 helper；
   宿主 `abi_layout_test.cpp` 补表项断言（先红后绿）。
2. **内核 dispatcher 切表**：`user_syscall_shadow_try` / `user_syscall_dispatch` 改查表，
   删除逐 case class 校验；编译 `materials` 通过。
3. **用户态 shim**：同步 `UABI_SYS_*` / 各 runtime 文件与注释；重编用户态程序与镜像。
4. **回归**：宿主 ABI 测试 + TCG `.tmt` / kshell 验收（至少覆盖 FAST/SHADOW/BLOCK
   各一个代表调用、未使用 nr、越界 nr、`exit_group`）。
5. **文档同步**：`direct_syscall_abi_draft.md` §1/§4、`syscall_shadow_0_1_draft.md`
   等引用旧编码的段落随本变更同步（草稿生命周期内允许直接覆盖）。
