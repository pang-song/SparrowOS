# kernel.elf 的 RavenFS 日志落盘 — 需求模型（草案 v7.1：无卷降级 + 先脚手架后固化）

> 状态：**draft**（2026-11-07 立；v7 按设计方两条反馈重写，v7.1 落定 P7/P8 + 环境盘）
> 定位：**直接移植 `src/init/ravenfs` 裁剪核心**，kshell 线程单线程独占 FS。
> 双卷隔离：kernel 日志卷与 init/panic 卷物理分离；kernel 永不写 panic 卷。
> **无卷可退**：日志卷缺失 / 设备不在 / 挂载失败都是**正常降级状态**，不是错误假设。
> **顺序纪律**：先用 kshell CI 把 fs 驱动测绿，再固化为 kshell 日志基础设施。
> 真值边界：盘面结构 / 布局仍在 `../ravenfs/`；本文不复制。
> 机器专属信息（具体盘符 / UUID / 分区）归 `real_mechain_test`。

---

## 0. 已定方向

| # | 决策 |
|---|---|
| D1 | 直接移植裁剪驱动，复用 `ravenfs_module`，不重写算法。 |
| D2 | **双卷隔离**：init/panic 用它们自己的卷；kernel 用独立日志卷；互不挂载。 |
| D3 | 不担心突然断电；按正常关机设计。 |
| D4 | 关机必须先平稳卸载 kernel 日志卷，再 shutdown / offline 块设备。 |
| D5 | **kglog 降级**：内核全局环只做"按需原始转储"，一个命令，固定路径，创建或覆盖。 |
| D6 | **kshell_log 为主**：环形缓冲 + 显式生产/消费游标；单线程；文本落盘；无疏漏。 |
| D7 | I/O 原语信任 `kblk` 的 bio submit + wait。 |
| **D8** | **不默认日志卷存在**：先发现、再挂载；每一步失败都有具名状态与可见输出，kshell 全程照常可用。 |
| **D9** | **先脚手架后固化**：fs 驱动在 `fs` 命令面上用 kshell CI 测绿并冷却，再收口为日志后端；日志层不得成为 fs 的第一个测试用例。 |
| **D10** | **启动自动探测一次 + 允许重试**（P7 已定）：kshell 启动按配置自动走一次 §2 探测，失败不阻塞；此后只靠显式 `log mount` 重试。 |

---

## 1. 双卷架构

```
┌─────────────────────────────┐        ┌─────────────────────────────┐
│ init / panic 卷             │        │ kernel 日志卷（可能不存在） │
├─────────────────────────────┤        ├─────────────────────────────┤
│ 写入者：init.elf、panic.elf │        │ 写入者：仅 kernel.elf       │
│ 内容：init 启动日志、       │        │ 内容：kshell_log 文本、     │
│       panic 全量内存转储    │        │       kglog 原始转储        │
│ kernel：绝不挂载、不写      │        │ panic：不挂载、不写         │
│ panic 挂载：strict          │        │ 崩溃后：宿主只读 / 重建     │
└─────────────────────────────┘        └─────────────────────────────┘
```

硬不变量：

1. kernel 不得挂载 / 写入 init/panic 卷。
2. init/panic 不得挂载 kernel 日志卷。
3. 两个目标 UUID 必须不同；相同 → kernel 拒绝挂载日志卷并报错。
4. kernel 日志卷损坏不得影响 panic.elf 的挂载与转储。
5. **日志卷不存在是合法运行态**：任何缺失 / 失败都不得 panic、不得阻塞 kshell、
   不得改动其他块设备（探测只读）。

---

## 2. 日志卷获得：发现 → 挂载 → 降级状态机

### 2.1 为什么单列一章

"有卷可写"不是前提，是**一次可能失败的操作**。本章把"怎么找卷 / 找不到算什么 /
挂上了又坏了算什么"写成显式状态机，供代码、`log status`、CI 用例三方共用同一套名字。

### 2.2 状态定义（唯一真值表）

| 状态 | 含义 | kshell 可用 | 会写盘 | `log status` 至少显示 |
|---|---|---|---|---|
| `DISABLED` | `boot.cfg` 开关关 / 无配置 | ✅ | ❌ | 开关来源、未探测原因 |
| `NO_DEVICE` | 开关开，但没有任何块设备携带目标 UUID（含控制器 offline / 无命名空间） | ✅ | ❌ | 目标 UUID、枚举到的设备数 |
| `REFUSED_GUARD` | UUID 命中，但等于 init/panic 目标 → 主动拒绝 | ✅ | ❌ | 两条 UUID、守卫命中 |
| `MOUNT_FAILED` | 设备存在，strict mount 失败（非 RavenFS / SB 校验失败 / 参数不支持 / scratch 分配失败 / blk 报错） | ✅ | ❌ | 设备标识、KURD、失败阶段 |
| `READY` | 挂载成功，目录可用（`dir_fallback=false`）或退卷根（`dir_fallback=true`） | ✅ | ✅ | 卷 UUID、目录、文件句柄状态 |
| `IO_ERROR` | 曾在 `READY`，运行期 drain / flush / commit 失败 → 停止落盘 | ✅ | ❌（不再写） | 首个错误的 KURD、停止时的 P/C、已写字节 |

转移规则：

```
DISABLED ──(配置开 + `log mount`)──> 探测
探测 ──无候选──────────────────────> NO_DEVICE
探测 ──UUID 命中但 == panic 目标────> REFUSED_GUARD
探测 ──有候选, strict mount 失败───> MOUNT_FAILED
探测 ──mount + 目录就绪───────────> READY
READY ──任一 FS I/O 失败──────────> IO_ERROR
NO_DEVICE / REFUSED_GUARD / MOUNT_FAILED / IO_ERROR
        ──(`log mount` 显式重试)──> 探测        // 唯一允许离开失败态的入口
READY ──(`log umount`)──────────> DISABLED     // 主动收工，或关机流程用
```

- **不自动重试**：失败态只靠显式 `log mount` 重试；避免后台偷偷探测干扰 CI 复现。
- **不自动升级**：`NO_DEVICE` 之后即便用户 `nvme online` 了新控制器，也要手动 `log mount`。
- `IO_ERROR` 是终态（本次开机内），因为错误根因未知；只允许降级为"只读状态报告"。

### 2.3 发现（probe）纪律

1. **只读**：只读候选设备的卷首（SB）做 UUID 比对；探测阶段不写任何字节、不建目录、不建文件。
2. **来源**：`kblk` 控制器 / 命名空间枚举清单；候选 = 当前可用的全部命名空间。
3. **顺序**：按枚举序（控制器序 → 命名空间序），**顺序稳定**，便于 CI 复现与日志比对。
4. **单次尝试**：每个候选只读一次 SB；失败直接换下一个，不重试、不退避等待。
5. **守卫优先于挂载**：先比对 UUID 再决定是否调用 mount；命中 panic 目标 → `REFUSED_GUARD`，
   连 mount 都不试（避免把 panic 卷的元数据读进 scratch 后产生任何意外写窗口）。
6. **UUID 为空 / 格式非法** → 配置错误，直接 `DISABLED` 并在状态里标明 `config_invalid`。
7. 探测**不登记为卷**、不占用盘符（与 `porting_decisions.md` D1 的盘符表无耦合）。

### 2.4 挂载失败的具名原因（`MOUNT_FAILED` 的 reason）

代码内枚举，`log status` 输出名字，不输出数字：

| reason | 触发 |
|---|---|
| `not_ravenfs` | SB magic / 版本不认 |
| `sb_corrupt` | SB 校验失败 / 字段越界 |
| `uuid_mismatch` | 探测与 mount 之间 UUID 不一致（TOCTOU，按失败处理） |
| `unsupported_ctrl` | mount 参数要求的缓存模式 / ctrl 位 kernel 不支持（K3/K4 未定项） |
| `no_scratch` | 连续 scratch 分配失败（含全部回退档） |
| `blk_error` | 底层 `kblk` bio 报错（带 KURD） |
| `guard_conflict` | §2.3 第 5 条的收口位置（应与 `REFUSED_GUARD` 同源） |

要求：**任何**一条都不得回滚成"静默当作没有配置"。状态 + 屏幕一行 + KURD 至少一路可见。

### 2.5 挂载成功之后仍可能退化

| 场景 | 处理 |
|---|---|
| `/sparrowOS_logs/` 创建失败 | 退卷根，`READY` + `dir_fallback=true`，状态里注明 |
| 目录存在但不可写（pwrite EIO） | → `IO_ERROR` |
| 文件 `kshell_<boot>.log` 创建 / open 失败 | → `IO_ERROR`（不换名重试） |
| 运行期 `sync()` 失败 | → `IO_ERROR`，保留 C 不动 |
| kglog 命令执行失败 | **不改状态**，只报错（kglog 是辅助落点，不配影响主状态机） |

### 2.6 未就绪期间的记录怎么算

- `READY` 之前的 kshell 输出**不进文件**（没有卷可以进），但必须：
  1. 屏幕上正常显示；
  2. 计入 `log status` 的 `records_before_ready` 计数；
  3. 在进入 `READY` 时打印一行"落盘起点 = 当前 P"（避免误以为从开机第一行就有）。
- 这是"无疏漏"的**边界声明**：无疏漏只覆盖 `READY` 之后的生产记录；
  未就绪期间的证据靠屏幕 / 内存环 / kglog（若之后能挂上）承载。
- kglog 在非 `READY` 状态同样不可用（它也写同一个卷）；命令只报错，不假装成功。

---

## 3. 实施顺序：先 fs 脚手架，后固化为日志基础设施

> 设计方原话（2026-11-07）："我们肯定是一来先用 kshell 这个 CI 框架把 fs 驱动测试好了，
> 再将其固化为 kshell 里面的 log 基础设施。"

### 3.1 三阶段，不许跳

| 阶段 | 做什么 | 允许的代码面 | 退出条件 |
|---|---|---|---|
| **S1 fs 验证** | 在 `fs` 命令面上跑通 attach / format / ls / mkdir / write / cat / rm / sync / detach 与全部失败路径 | **只有 `fs` 命令 + 驱动垫片**，日志层代码一行不写 | kshell CI 全绿 + TCG 一轮 + 冷却期无回归 |
| **S2 收口** | 把 S1 已验证的调用子集收成 `rfs_log_backend`（open / append / sync / close / unmount + 只读探测） | 日志层只调用"CI 有对应用例"的 FS 入口 | 调用面 ⊆ CI 绿色用例面（可逐条对照） |
| **S3 日志基础设施** | 环、drain、commit、kglog、关机顺序、双卷守卫 | 新增代码只在日志侧，不回头改 FS 语义 | 本文 §11 验收 |

### 3.2 S1 的 CI 用例集（fs 侧，先于日志）

用现有 `Tools/kshell-ci/`（`run-ci.sh` + `kshell_ci_driver.py` + `KSHELL_CI_CMDS` 命令清单），
把每条 fs 命令的**成功与失败**都变成可复跑用例：

| 类别 | 用例（示意） |
|---|---|
| 正向 | attach 可识别卷 → ls 根 → mkdir → write → cat 回读 → rm → sync → detach |
| 幂等 | 重复 attach / detach 的行为固定；重复 mkdir 报同名 |
| 负例·设备 | UUID 不存在 / 控制器 offline / 命名空间缺失 → `NO_DEVICE` 语义 |
| 负例·盘面 | 未格式化分区 / 非 RavenFS 分区 / SB 被改坏 → `not_ravenfs` / `sb_corrupt` |
| 负例·资源 | scratch 分配失败档位（可注入）→ `no_scratch`，不 panic |
| 持久化 | write → sync → detach → 重新 attach → 回读一致 |
| 回滚 | mount 中途失败 → 无残留文件 / 无半截目录 / 盘面只读无写 |

要求：

- 每条用例判"屏幕文本 + 返回码/状态"，**不靠人眼看**；
- 用例清单进仓库（作为 `KSHELL_CI_CMDS` 的固定清单），日志阶段直接复用为回归；
- 负例优先于正向的数量：失败路径是本次反馈的重点，不测就等于没写。

### 3.3 "固化"的判据（防止 S2 偷偷扩张 FS 面）

1. `rfs_log_backend` 的每个方法都标注它依赖的 S1 用例编号（代码注释 + 本节表）。
2. 日志层发现 FS 缺能力 → **回到 S1 补用例**，不许在日志层就地打补丁绕过。
3. S2 之后 FS 算法不变；日志层只做"顺序 + 缓冲 + 文本渲染"。
4. 双卷隔离守卫（§1 第 3 条）属 S2 的发现逻辑，可在 S3 前单独提交。

### 3.4 与本草案其余章节的关系

§4–§7 描述的是 **S2/S3 的目标形态**，不构成 S1 的开工许可。
S1 阶段出现"接口不够用"时，改 `porting_decisions.md` 的待定项，不回改本文。

---

## 4. kshell 层：两个落点

### 4.1 kshell_log（主）

- **载体**：kshell 自己的环形缓冲（现有 `DmesgRingBuffer_v2` 会话环）。
- **生产者**：kshell 线程（单线程单例，无 SMP、无锁）。
- **消费者**：同一个 kshell 线程里的落盘逻辑。
- **游标**：
  - `P` = 生产里程（环 soul 的 `accumulate_mileage`）；
  - `C` = 消费里程（下一条未落盘记录的起点）。
  - 不变量：`0 ≤ P − C ≤ buffSize`。
- **落盘形态**：**全部可读文本**，逐条
  `[<ts_us>] [<seq>] [<LEVEL  >] <body>\n`。
- **无疏漏**：生产前检查 `P − C` 是否会被新记录追尾；会 → 先 drain 再写。
  绝不覆盖未落盘数据。
- **前置条件**：状态必须为 `READY`；非 `READY` 时只生产不落盘（§2.6）。

### 4.2 kglog（辅）

- **载体**：从 init 继承到 kernel 的全局内核环（`kernel_ring()`，2 MiB）。
- **不连续落盘**；不关心回绕 / 丢失。
- **一个命令**：把**原始缓冲区**按预设路径创建或原地覆写。
- 固定路径（建议）：`/sparrowOS_logs/kglog.bin`。
- 文件形态（建议）：沿用 init 的 `[88B header][raw ring]`，宿主 `logtext.py` 可直接读。
- 状态要求：`READY`；否则只报错（§2.6）。

---

## 5. kshell_log 环模型

### 5.1 生产

```
emit(record):
  span = 对齐 + 17B 头 + body + 可能的跨尾跳转   // 保守上界
  if state != READY: 只入环 + 屏幕, 计数, return   // 不落盘、不报错刷屏
  if P - C + span > buffSize:
      drain()                                   // 先落盘，腾空间
      if drain 失败:
          标记错误 (→ IO_ERROR)；本条不写；计数丢弃
          return
  record_add(len, level); putsk(body)
  P = soul->accumulate_mileage
```

- 单线程保证：`P` 在 `drain` 期间不会变。
- 环满时**不覆盖**未落盘数据；宁可丢弃新记录并报错，也不破坏"无疏漏"。

### 5.2 消费（drain）

```
drain():
  if state != READY: return（未就绪没有可写的目标）
  P_end = P
  while C < P_end:
      在 C 处按 8B 对齐读 17B 头
      读 body（允许跨环尾）
      render_text(ts, seq, level, body) -> 2KiB 输出缓冲
      pwrite(file, buf, n)
      C = 下一条记录起点
  若 pwrite 失败：保持 C 不动，标记错误，停止 drain，状态置 IO_ERROR
```

- 消费者不需要 magic 扫描：`C` 永远指向一条完整记录的开头
  （生产者保证先 drain 再覆盖）。
- 文本渲染流式进行，不整条记录入内存。

### 5.3 提交（commit）

drain 只把数据块写进文件，不提交 inode。手动刷 / 关机时需要提交：

```
commit():
  sync()        // 新分配落位图
  close(file)   // 提交 inode（size）
  sync()        // 提交 fr / SB
  若还要继续记录：重新 open + lseek(end)
```

- 顺序不能反：先位图、再 inode、最后 SB。
- 手动 `log flush` = drain + commit（可继续记录）。
- 关机 = drain + commit + 不再 reopen + unmount。
- commit 任一步失败 → `IO_ERROR`，不再尝试写入。

### 5.4 触发点

| 触发 | 动作 |
|---|---|
| 生产追尾（`P−C+span > buffSize`） | drain |
| 手动 `log flush` | drain + commit |
| 关机命令 | drain + commit + unmount |
| 每条命令结束 | 可选：drain（是否加，见 P2） |
| `log mount` 成功 | 打"落盘起点"行，`C = P` |

---

## 6. 控制命令

| 命令 | 语义 | 非 `READY` 时 |
|---|---|---|
| `log status` | 状态机当前态、UUID、设备、目录、P/C、未落盘字节、文件大小、错误 KURD、`records_before_ready` | **始终可用**，这是唯一必须永远可用的命令 |
| `log mount` | 按配置（或在 `READY`/`IO_ERROR` 前允许一次显式重试）走 §2.2 探测 | 允许，失败就更新状态 |
| `log umount` | drain + commit + unmount → `DISABLED` | 允许，幂等成功 |
| `log flush` | drain + commit | 只报错，不改变状态 |
| `kglog` | 原始环 → `/sparrowOS_logs/kglog.bin` | 只报错 |

- 屏幕 / 键盘路径必须可用（KR-15），不依赖串口。
- `log status` 在 `DISABLED` 时也要说明**为什么**没开（开关关 / config_invalid）。
- `log mount` 是危险命令？否 —— 它只读探测 + 正常挂载，不破坏其他卷；`log umount` 也不是，
  但关机命令继续沿用 confirm。

---

## 7. 运行模型

### 7.1 kshell 启动

1. 启动即进入 `DISABLED` 或尝试一次探测（取决于 `boot.cfg` 开关），**不阻塞启动**。
2. NVMe 未 READY / 控制器 offline 时探测必然 `NO_DEVICE` —— 记录状态，等人工 `log mount`。
3. 探测成功 → 守卫检查 → strict mount → 目录（失败退卷根）→ 建 `kshell_<boot>.log`。
4. 打开后保持句柄；`C = P`（只记录就绪之后）。
5. 任一环节失败 → 状态 + 一行屏幕提示 + KURD，继续进命令循环。

### 7.2 运行期

- kshell 每条命令的输出切片写入环 → 按 §5 规则 drain（仅 `READY`）。
- 所有 FS 调用都在 kshell 线程；无 writer kthread、无队列、无跨线程锁。
- 运行期不主动 sync；只有追尾 drain、手动 flush、关机 commit。

### 7.3 关机

```
① 停止接收新日志
② 若状态 == READY：drain()
③ sync() → close() → sync()   // 提交 inode / fr / SB
④ entity 析构 / unmount
⑤ flush 设备
⑥ 才允许 NVMe shutdown/offline / UEFI reset
```

非 `READY` 时跳过 ②③④，直接 ⑤。

### 7.4 kernel 崩溃

- kshell_log 文件可能停在"旧 inode + 已写但未认领的块"；只影响 kernel 日志卷。
- panic.elf 不碰这块卷；strict mount 自己的 init/panic 卷，做全量内存转储。
- 宿主取回 kernel 日志卷：只读读已提交部分；必要时重建。
- 未落盘的 kshell 记录仍在内存里，随 panic 全量内存转储一起保存。

### 7.5 init / panic

- init.elf 照旧写自己的卷，退出前干净卸载。
- panic.elf 照旧 strict mount 自己的卷，写全量内存转储。
- 与本课题的 kernel 日志驱动没有共享卷、没有共享挂载状态。

---

## 8. 功能需求

| 编号 | 需求 |
|---|---|
| **KR-01** | `boot.cfg` 提供独立开关与 kernel 日志卷 UUID；默认关。 |
| **KR-02** | 启动期探测 + strict mount；**任何**失败只降级为具名状态，不 panic、不阻塞 kshell。 |
| **KR-03** | 配置守卫：kernel 日志 UUID == panic 目标 UUID → `REFUSED_GUARD`，连 mount 都不试。 |
| **KR-04** | 目录 `/sparrowOS_logs/`；缺失则建；建失败退卷根并标记 `dir_fallback`。 |
| **KR-05** | kshell 日志文件每轮唯一，绝不覆盖。 |
| **KR-06** | kshell_log 必须全部转成可读文本落盘。 |
| **KR-07** | kshell_log 生产/消费游标；生产追尾必须先 drain，绝不覆盖未落盘数据。 |
| **KR-08** | 手动 `log flush`：drain + commit。 |
| **KR-09** | 关机命令：drain + commit + 卸载，再关块设备。 |
| **KR-10** | `log status`：状态机、P/C、未落盘字节、文件大小、错误状态；**任何状态都可用**。 |
| **KR-11** | `kglog`：原始环缓冲按固定路径创建/覆写；非 `READY` 只报错。 |
| **KR-12** | kernel 永不挂载 / 写入 init/panic 卷。 |
| **KR-13** | 任一 FS I/O 失败 → 停止落盘、置 `IO_ERROR`、继续运行；不覆盖未落盘数据。 |
| **KR-14** | 宿主可只读读回 `kshell_*.log` 文本与 `kglog.bin`。 |
| **KR-15** | 所有控制命令在屏幕/键盘路径可用，不依赖串口。 |
| **KR-16** | 探测只读：`NO_DEVICE` / `REFUSED_GUARD` / `MOUNT_FAILED` 三个失败态，盘面必须**零写入**。 |
| **KR-17** | 失败态可显式重试：`log mount` 从任一失败态回到探测；`READY` 后 `C = P`，不产生半截文件。 |
| **KR-18** | 日志层调用面 ⊆ S1 CI 绿色用例面（§3.3），每一处调用可追溯到用例编号。 |
| **KR-19** | 未就绪期间的输出必须屏幕可见并计数，不得假装已落盘。 |

---

## 9. 非功能需求

| 编号 | 需求 |
|---|---|
| **NR-01** | FS 单线程：probe / mount / pwrite / close / sync 只在 kshell 线程。 |
| **NR-02** | 无 writer kthread、无跨线程日志队列。 |
| **NR-03** | 生产追尾时 drain 是同步的；kshell 命令延迟包含落盘时间（可接受）。 |
| **NR-04** | 内存有界：环 + RFS scratch + 元数据有上限。 |
| **NR-05** | 卷隔离是硬不变量。 |
| **NR-06** | 文本渲染流式，不整条/整环入内存。 |
| **NR-07** | 可测试：宿主 fake device + TCG + kshell CI + 实机一轮。 |
| **NR-08** | 不复制上游核心；盘面真值只引 `../ravenfs/`。 |
| **NR-09** | 失败可见：KURD / printk / status / 屏幕至少一路。 |
| **NR-10** | 探测成本有界：候选数 × 一次 SB 读，无重试、无退避、无超时等待。 |
| **NR-11** | S1 用例集进仓库并可无人工干预复跑（kshell CI 命令清单）。 |

---

## 10. 风险

| # | 风险 | 处理 |
|---|---|---|
| R1 | 核心依赖 init 方言 `blk::device` | 写 `blk::device` over `kblk` 适配器 |
| R2 | 64 KiB 环频繁追尾 → 频繁同步写盘 | 可调大环；或每命令结束主动 drain（P2） |
| R3 | 单条记录超过环容量 | 生产端拆分；或拒绝并报错（P3） |
| R4 | drain 失败后环满 | 停止新记录并报错；不覆盖未落盘数据 |
| R5 | 运行期 extent 树 / 位图窗口写入 | 只影响 kernel 日志卷；必要时限制 direct-only |
| R6 | kernel 日志卷崩溃变脏 | 不影响 panic；宿主只读或重建 |
| R7 | 配置误指同一卷 | KR-03 硬拒绝 |
| R8 | kglog 快照尾部不一致 | 接受；kglog 不要求完整性 |
| R9 | 关机路径分散 | 统一收尾钩子 / 关机命令内显式调用 |
| R10 | 无串口 | `log status` 走屏幕；关机打确认行 |
| **R11** | **在 fs 未测稳前就接日志层 → 故障归因混乱** | **§3 S1 闸门：CI 全绿 + 冷却才进 S2** |
| **R12** | 探测写到不该写的盘（panic 卷 / 未格式化分区） | 探测只读 + UUID 守卫先于 mount；KR-16 |
| **R13** | 失败态被静默当作"没配" | 具名状态 + `records_before_ready` + 屏幕行；KR-02/KR-19 |
| **R14** | 自动重试打乱 CI 复现 | 只有显式 `log mount` 能离开失败态 |

---

## 11. 验收

| # | 验收 | 判据 |
|---|---|---|
| A1 | TCG 正常路径 | 两块卷 → 挂日志卷 → 跑命令 → `log flush` → 关机 → 宿主读回 |
| A2 | kshell 文本完整 | 盘上文本与前端输出逐条一致；无截断、无乱序 |
| A3 | 无疏漏 | 构造超过环容量的输出：生产追尾自动 drain；最终文本完整 |
| A4 | 手动 flush | flush 后宿主能读到当前进度；继续记录不重复 |
| A5 | kglog | 命令生成固定路径原始转储；可被宿主工具解析 |
| A6 | 卷隔离 | kernel 运行前后 panic 卷哈希不变 |
| A7 | 配置守卫 | 两 UUID 相同 → `REFUSED_GUARD`，且对 panic 卷零写入 |
| A8 | 负例·无设备 | 开关开但无目标 UUID / 控制器 offline → kshell 正常，`log status=NO_DEVICE` |
| A9 | 关机顺序 | 日志卷先 drain+commit+unmount，再 NVMe shutdown |
| A10 | 实机 | 一轮正常关机 + 宿主读回两块盘 |
| **A11** | **负例·挂载失败** | 设备存在但非 RavenFS / SB 损坏 → `MOUNT_FAILED` + 具名 reason，其他命令不受影响 |
| **A12** | **失败后重试** | `no device`（offline）→ `nvme online` → `log mount` → `READY`；起始 `C = P`，无半截文件 |
| **A13** | **失败态零写入** | 用只读镜像跑 A8/A11，前后镜像哈希一致 |
| **A14** | **顺序纪律** | S2 之前代码里无日志落盘调用；S2 后调用面逐条能对上 S1 用例编号 |
| **A15** | **S1 回归** | `fs` 用例清单在 S2/S3 阶段继续全绿（日志改动不破坏 fs） |

---

## 12. 里程碑

| 阶段 | 产出 | 退出条件 |
|---|---|---|
| **M0** | fs 命令面 + `kblk`→`blk::device` 垫片 + strict mount（`fs` 命令可挂实验卷） | TCG 下 `fs attach` + `fs ls` 成功 |
| **M1** | **S1 用例集**：正向 + 负例（设备缺失 / 非 RavenFS / SB 坏 / scratch 不足 / 回滚）全部进 kshell CI | `Tools/kshell-ci` 全绿、可无人工复跑；冷却期无回归 → **S1 冻结** |
| **M2** | `rfs_log_backend` 收口 + §2 状态机 + `log status` / `log mount` / `log umount`（**暂不接环**） | A8/A11/A12/A13/A14 通过 |
| **M3** | kshell_log 环 + 生产/消费游标 + 文本 drain | A2/A3 |
| **M4** | 手动 flush + 关机 commit + kglog 命令 | A4/A5/A9 |
| **M5** | 双卷隔离守卫复核 + 崩溃回归 | A6/A7 |
| **M6** | 实机接入 + 宿主校验 | A10 |

> M2 之前**不写**日志落盘代码；M2 的验收全部围绕"失败路径正确"，而不是"能写文件"。

---

## 13. 剩余待拍板

| # | 问题 | 建议 |
|---|---|---|
| **P1** | kshell 环保持现有 64 KiB，还是调大？ | 先 64 KiB；追尾频繁再调到 256 KiB（只占 BSS） |
| **P2** | 除追尾/手动/关机外，是否每条命令结束都主动 drain？ | **是**：命令边界天然是持久化点，且能减少追尾；代价是每条命令一次同步写 |
| **P3** | 单条记录超过环容量怎么办？ | 生产端拆成多条连续记录；不拒绝 |
| **P4** | `log flush` 是否执行完整 commit（close/reopen）？ | **是**；否则宿主看不到当前进度 |
| **P5** | kglog 文件是否沿用 init 的 88B 头 + 原始环？ | **是**；复用 `logtext.py` |
| **P6** | 关机命令是新增 `shutdown`，还是挂到现有 UEFI/NVMe 路径？ | 新增 kshell `shutdown`，内部先日志收尾再调 UEFI/NVMe |
| **P7** | 启动时就试一次探测，还是必须人工 `log mount`？ | ~~建议~~ **已定（D10）**：启动自动试一次（失败不阻塞）；保留显式 `log mount` 重试 |
| **P8** | `log status` 是否显示设备 serial？ | **已定：否**——设计方判定过度设计（2026-11-07）。先把环境搭起来再说；状态里只给枚举序号 + 失败 reason |
| **P9** | S1 用例清单放哪？ | `Tools/kshell-ci/cases/fs_*.txt` + 一个 `run-fs-ci.sh` 薄封装，作为 S2 的回归入口 |

---

## 14. 附录：挂载后常驻内存（裁剪驱动事实）

| 常驻对象 | 大小 | 说明 |
|---|---:|---|
| `RavenSuperblock sb` | 4096 B | Primary SB 整块副本 |
| `io::scratch_` | **1 MiB（目标）** | 物理连续 DMA 中转；拿不到按 512K/256K/64K 回退，全失败 → `no_scratch` |
| `blk_allocator::win_mem_` | 4096 B | 单页位图窗口；惰性分配 |
| `fr_allocator` 主从双红黑树 | 随空闲区间数 | 1024 inode 最坏约 115 KB |
| `iplane::ext_[]` | 24 B × 容量 | direct 态 1 条，起步 8 条 |
| `name_plane::ext_[]` | 24 B × 容量 | 空态 0 条 |
| `pending_frees` | 24 B × 条目 | append-only 日志通常为 0 |
| 已打开文件表 | 每句柄约 0.8–1 KB | 日志场景通常 1 个句柄 |

不常驻：全量位图、dentry 树节点、inode 缓存、extent/name 树节点、fr 快照原文。
基线约：**1 MiB scratch + 4 KiB SB + 4 KiB 位图窗 + 小数组 + 1 个句柄**。
未挂载 / 失败态常驻：状态机结构 + 配置副本（几十字节），scratch 不分配。

---

## 15. VM 环境盘（已落地，2026-11-07）

日志卷的 VM 侧物理前提：**第五块 NVMe NS**，与 init/panic 卷（`cafed00d`）不同盘。

| 项 | 值 |
|---|---|
| 映像 | `<BASE>/VMresources/rfs-kernel.img`，8 GiB，稀疏文件 |
| 格式 | RavenFS **v2.0**（`mkfs.ravenfs` 当前唯一格式），label `kernel_log` |
| 生成 | `<BASE>/mk-rfs-kernel-ns.sh`（`mk-ravenfs-ns.sh` 的薄封装，`--force` 重建换 UUID） |
| serial | `0xdead0005`（既有：`beefdead` ESP / `deadbeef` root / `cafed00d` init·panic 卷 / `0xdead0004` blktest） |
| 块大小 | 4Kn（`logical_block_size=4096,physical_block_size=4096`），同 `cafed00d` 形态 |
| 挂载点 | `VMtest.sh`、`Tools/tcg-trace/tcg-trace.sh`、`Tools/kshell-ci/run-ci.sh`（CI 走 qcow2 overlay，raw 模板不被 guest 直写） |

- 已验证：`tcg-trace.sh` 五盘下 `RESULT=KSHELL`；kshell `nvme list` 见
  `idx=4 serial=0xdead0005 capacity_lbas=2097152`（= 8 GiB / 4 KiB）。
- UUID 是本机测试值，建完看 `mk-rfs-kernel-ns.sh --info`；真机侧的卷 UUID 归 `real_mechain_test`。
- CI 里 raw 模板不被写：每轮 overlay 从干净模板起（`rfs-kernel.ci.qcow2`）。
  TCG 人类路径直接挂 raw，模板会被 guest 写脏 → 需要干净盘时
  `./mk-rfs-kernel-ns.sh --force` 重建。

---

## 变更记录

| 日期 | 变更 |
|---|---|
| 2026-11-07 | v1–v3：日志总线、checkpoint API、断电持久化建模。 |
| 2026-11-07 | v4 大砍：直接移植 + 两个落点 + 正常关机 + panic 容忍 mount。 |
| 2026-11-07 | v5 双卷隔离：删除 T1；新增卷隔离硬不变量。 |
| 2026-11-07 | v6 kshell 层细化：kglog 降级为按需原始转储；kshell_log 改为单线程环形 + 生产/消费游标 + 追尾 drain + 文本落盘；删除 writer kthread / 队列。 |
| 2026-11-07 | **v7 按设计方反馈**：①取消"日志卷默认存在"假设——新增 §2 发现/挂载/降级状态机（`DISABLED` / `NO_DEVICE` / `REFUSED_GUARD` / `MOUNT_FAILED` / `READY` / `IO_ERROR`）、具名失败 reason、失败态零写入与显式重试（KR-02/16/17/19、A8/A11/A12/A13）；②新增 §3 实施顺序——先用 `fs` 命令面在 kshell CI 上把驱动测绿并冷却（S1），再收口为 `rfs_log_backend`（S2），最后固化日志基础设施（S3），并把"调用面 ⊆ CI 绿色用例面"写成硬判据（KR-18、A14/A15、M0–M2）。 |
| 2026-11-07 | **v7.1 设计方拍板 + 环境落地**：P7 定为 D10（启动自动探测一次 + 显式重试）；P8 否决（serial 展示属过度设计，先搭环境）；新增 §15 VM 环境盘——第五块 NVMe NS `0xdead0005`（8GiB RavenFS v2.0，`mk-rfs-kernel-ns.sh` 生成），已接入 `VMtest.sh` / `tcg-trace.sh` / `run-ci.sh` 三处并验证（`RESULT=KSHELL`，`nvme list` 见 idx4、capacity 2097152×4K）。 |
