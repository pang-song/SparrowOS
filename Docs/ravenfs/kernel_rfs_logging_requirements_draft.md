# kernel.elf 的 RavenFS 日志落盘 — 需求模型（草案 v7.11：commit / 复位 / kglog / 环锁整改 / 脏卷恢复 / 启动盐）

> 状态：**draft**（2026-11-07 立；v7 按设计方两条反馈重写，v7.1 落定 P7/P8 + 环境盘；
> v7.2 按设计方 2026-11-07 六条拍板收口：单键启用 / 一 boot 一文件 / 只 reset 卸载 /
> `exit` 守卫 / `mount_by_uuid` / kglog 可选路径；
> v7.5 记录 M3 落地事实：salt 取墙钟微秒 hex、文件打开/句柄钉、P/C 与 drain 触发点；
> v7.6 记录 M4 落地事实：flush 的 close/reopen、shutdown 收尾顺序、kglog 88B 头、
> 关机后的抢屏 + x86 复位兜底；
> v7.7 按设计方 2026-11-10 实机反馈改名：命令面 `shutdown` → `reset`
> （它的终点只是 x86 复位，不断电；本机与 LpVice 实测一致）；
> v7.8 按设计方 2026-11-26 拍板新增 `kglog -t` 文本快照：-t 语法 / 硬编码落点 /
> 不写 .bin / 锁内拷贝瞬时快照 / 复用 ringtext 走链并放宽同步窗口。
> salt 由 init 生成并冻结的管线**本节不定义**，单独拍板；
> v7.9 记录同一日锁纪律整改落地：环锁归环、write_record 原子写、kglog 锁内快照；
> v7.10 记录 2026-11-26 脏卷恢复落地：kernel 日志卷上次会话非正常结束时，挂载后
> 按 dentry 可达集重建 inode 空闲集并重钉目录树节点块；恢复失败拒绝挂载；
> v7.11 记录 2026-11-26 启动盐管线落地（设计方四条拍板）：init 生成并冻结、
> Crockford Base32 × 20、掺 SMBIOS、纯 hash 不透明；kernel 日志放弃撞名探测，
> 仅 init 日志 / panic 转储撞名 +1；见 §4.4）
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
| D5 | **kglog 降级**：内核全局环只做"按需原始转储"，一个命令；默认路径 `default_kglog_path`，可选显式 `<X:><abs>`，创建或截断覆写（D14）。 |
| D6 | **kshell_log 为主**：环形缓冲 + 显式生产/消费游标；单线程；文本落盘；无疏漏。 |
| D7 | I/O 原语信任 `kblk` 的 bio submit + wait。 |
| **D8** | **不默认日志卷存在**：先发现、再挂载；每一步失败都有具名状态与可见输出，kshell 全程照常可用。 |
| **D9** | **先脚手架后固化**：fs 驱动在 `fs` 命令面上用 kshell CI 测绿并冷却，再收口为日志后端；日志层不得成为 fs 的第一个测试用例。 |
| **D10** | **启动自动探测一次 + 允许重试**（P7 已定）：kshell 启动按配置自动走一次 §2 探测，失败不阻塞；此后只靠显式 `log mount` 重试。 |
| **D11** | **`kshell_log.target_uuid` 是单键**：键存在且值非空 = 启用；缺省 / 空串 = 不启用（`DISABLED`）。不另设开关键（设计方 2026-11-07）。 |
| **D12** | **一个 boot 一个常驻日志文件** `kshell_log_<salt>.txt`；`<salt>` 是 init 冻结的启动盐（Crockford Base32 × 20，§4.4），**每次 boot 不同**；同一 boot 内挂载重试**续写同一文件**，不换名。kernel 侧撞名**不探测、直接覆盖**（设计方 2026-11-26 拍板）。 |
| **D13** | **只有 `reset` 卸载日志卷**：删除 `log umount`。持有日志卷租约时，`exit` 拒绝并提示改用 `reset`（设计方 2026-11-07 定规则、2026-11-10 定名）。 |
| **D14** | **`kglog [<X:><abs path>]`**：无参覆写到全局 `default_kglog_path`；有参覆写到指定路径。默认路径借用 kshell_log 卷（`<log-letter>:/sparrowOS_logs/kglog.bin`）；暂不提供修改默认路径的命令。 |
| **D15** | **机制 / 策略分离**：日志层与 `rfs_trimmed` 命令面**共用** `state`（盘符）/ `handles`（句柄）这套会话级数据结构，但"何时挂载、取租约、drain、关机收尾"属 **kshell 日志策略**；`rfs_trimmed` 只提供机制与只读诊断，不替日志层做决定。 |
| **D16** | **新配置键不再登记 `BOOT_CFG_SCHEMA`**（设计方 2026-11-07）：`boot.cfg.blob` 时代新键一律"现场 `find_by_key` 取值 + 自行校验"；schema 是原语不完善时期的过渡层，**旧键保留、不拆、不扩**。 |
| **D17** | **`kglog -t`（文本快照）**（设计方 2026-11-26）：对全局内核环做一次瞬时快照，渲染成纯文本，落点**硬编码** `<log-letter>:/sparrowOS_logs/kglog_<salt>.txt`（与 `kshell_log_<salt>.txt` 同目录、同 salt）；**不接受外部路径参数、不同时写 `.bin`**。快照在写者锁内拷贝，渲染/落盘在锁外（§4.3）。 |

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
3. **日志卷 UUID 必须同时不同于 init 目标卷与 panic 目标卷**（即
   `kshell_log.target_uuid` ∉ {`init.leave_with_log.target_partition_uuid`,
   `panic.dump.target_volume_uuid`}）；任一相同 → 专门状态 `REFUSED_SHARED_VOLUME`，
   **不探测、不挂载、零写入**。该判定在 kshell 启动、任何设备 I/O 之前完成（§2.7）。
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
| `DISABLED` | `kshell_log.target_uuid` 缺失 / 空串 / 格式非法，或 blob 校验失败（`blob_status` 可见） | ✅ | ❌ | 键来源、`blob_status`、未探测原因 |
| `NO_DEVICE` | 开关开，但没有任何块设备携带目标 UUID（含控制器 offline / 无命名空间） | ✅ | ❌ | 目标 UUID、枚举到的设备数 |
| `REFUSED_SHARED_VOLUME` | 配置层命中：日志 UUID 等于 **init 或 panic 目标卷 UUID**（任一） → 主动拒绝，**不枚举、不探测** | ✅ | ❌ | 三条 UUID、命中的是 `init` / `panic` / `both` |
| `MOUNT_FAILED` | 设备存在，strict mount 失败（非 RavenFS / SB 校验失败 / 参数不支持 / scratch 分配失败 / blk 报错） | ✅ | ❌ | 设备标识、错误码/errno、失败阶段 |
| `READY` | 挂载成功，目录可用（`dir_fallback=false`）或退卷根（`dir_fallback=true`） | ✅ | ✅ | 卷 UUID、目录、文件句柄状态 |
| `IO_ERROR` | 曾在 `READY`，运行期 drain / flush / commit 失败 → 停止落盘 | ✅ | ❌（不再写） | 首个错误的错误码/errno、停止时的 P/C、已写字节 |

转移规则：

```
DISABLED ──(键非空 + `log mount`)──> 配置守卫
配置守卫 ──日志 UUID == init/panic 目标──> REFUSED_SHARED_VOLUME   // 先于任何设备 I/O
配置守卫 ──三 UUID 不冲突────────────> 探测
探测 ──无候选──────────────────────> NO_DEVICE
探测 ──有候选, strict mount 失败───> MOUNT_FAILED
探测 ──mount + 目录就绪───────────> READY
READY ──任一 FS I/O 失败──────────> IO_ERROR
NO_DEVICE / MOUNT_FAILED / IO_ERROR
        ──(`log mount` 显式重试)──> 探测        // 唯一允许离开失败态的入口
REFUSED_SHARED_VOLUME                   // 本 boot 内终态：配置不可变，重试也不放行
READY ──(`reset` 内部收尾)──> DISABLED     // 唯一出口；命令面无 log umount
```

- **不自动重试**：可重试失败态（`NO_DEVICE` / `MOUNT_FAILED` / `IO_ERROR`）只靠显式
  `log mount`；避免后台偷偷探测干扰 CI 复现。`REFUSED_SHARED_VOLUME` **不可重试**——
  配置在本 boot 内不变，重试只会重复撞闸。
- **不自动升级**：`NO_DEVICE` 之后即便用户 `nvme online` 了新控制器，也要手动 `log mount`。
- `IO_ERROR` 是终态（本次开机内），因为错误根因未知；只允许降级为"只读状态报告"。
- **`READY` / `IO_ERROR` 都没有命令面卸载路径**（D13）：日志卷的 umount 只发生在
  §7.3 的 `reset` 收尾里。删掉 `log umount` 后，状态机少一条 `READY → DISABLED` 边。

### 2.3 发现（probe）纪律

1. **只读**：只读候选设备的卷首（SB）做 UUID 比对；探测阶段不写任何字节、不建目录、不建文件。
2. **来源**：`kblk` 控制器 / 命名空间枚举清单；候选 = 当前可用的全部命名空间。
3. **顺序**：按枚举序（控制器序 → 命名空间序），**顺序稳定**，便于 CI 复现与日志比对。
4. **单次尝试**：每个候选只读一次 SB；失败直接换下一个，不重试、不退避等待。
5. **守卫先于一切设备 I/O**：配置层先比对三条 UUID（日志 / init / panic）；
   命中任一 → `REFUSED_SHARED_VOLUME`，**连枚举都不做**，更不会把 init/panic 卷的元数据
   读进 scratch。挂载成功后再用**实际 SB UUID** 复查一次（§2.7 第二道闸）。
6. **UUID 为空 / 格式非法** → 配置错误，直接 `DISABLED` 并在状态里标明 `config_invalid`。
7. 探测**不登记为卷**、不占用盘符（与 `porting_decisions.md` D1 的盘符表无耦合）。
8. **按 UUID 找卷只有一份实现**（D15）：统一走
   `rfs_trimmed::mount_volume_by_uuid()`（枚举 → 窗口 → 只读 SB probe → 比对 UUID →
   复用 `mount_volume` 的挂载顺序）。日志层**不自己**枚举 gendisk / GPT / 读 SB——
   否则等于把 §2.3 再写一份，两份 probe 必然漂移。
9. **守卫在配置层先判**：三值都经 `blob_praser` 从 `/boot.cfg.blob` 取——
   `find_by_key()` 判存在，`get_uuid()` 解析成 16 字节再比较；任一相同 →
   `REFUSED_SHARED_VOLUME`，不进入探测。不经过 `BOOT_CFG_SCHEMA` 的 owner 落地。

### 2.4 挂载失败的具名原因（`MOUNT_FAILED` 的 reason）

代码内枚举，`log status` 输出名字，不输出数字：

| reason | 触发 |
|---|---|
| `not_ravenfs` | SB magic / 版本不认 |
| `sb_corrupt` | SB 校验失败 / 字段越界 |
| `uuid_mismatch` | 探测与 mount 之间 UUID 不一致（TOCTOU，按失败处理） |
| `unsupported_ctrl` | mount 参数要求的缓存模式 / ctrl 位 kernel 不支持（K3/K4 未定项） |
| `no_scratch` | 连续 scratch 分配失败（含全部回退档） |
| `blk_error` | 底层 `kblk` bio 报错（带错误码/errno） |
| `guard_conflict` | §2.3 第 5 条的收口位置（应与 `REFUSED_SHARED_VOLUME` 同源；实际挂载前配置层已拦，走到这里说明 SB 复查才发现） |

要求：**任何**一条都不得回滚成"静默当作没有配置"。状态 + 屏幕一行 + 错误码/errno至少一路可见。

### 2.5 挂载成功之后仍可能退化

| 场景 | 处理 |
|---|---|
| `/sparrowOS_logs/` 创建失败 | 退卷根，`READY` + `dir_fallback=true`，状态里注明 |
| 目录存在但不可写（pwrite EIO） | → `IO_ERROR` |
| 文件 `kshell_log_<salt>.txt` 创建 / open 失败 | → `IO_ERROR`（不换名重试） |
| 首次打开时目标名已存在（salt 撞车，常见于无 RTC） | 关句柄 → salt 后缀 +1 → 重开；连续失败 → `IO_ERROR` |
| 同一 boot 内挂载重试（§2.2 的 `log mount`） | 打开**同名**文件 → `lseek(end)` → 从当前 `P` 续写，不截断 |
| 运行期 `sync()` 失败 | → `IO_ERROR`，保留 C 不动 |
| kglog 命令执行失败 | **不改状态**，只报错（kglog 是辅助落点，不配影响主状态机） |

### 2.6 未就绪期间的记录怎么算

- `READY` 之前的 kshell 输出**不进文件**（没有卷可以进），但必须：
  1. 屏幕上正常显示；
  2. 计入 `log status` 的 `records_before_ready` 计数；
  3. 在进入 `READY` 时打印一行"落盘起点 = 当前 P"（避免误以为从开机第一行就有）。
- 这是"无疏漏"的**边界声明**：无疏漏只覆盖 `READY` 之后的生产记录；
  未就绪期间的证据靠屏幕 / 内存环 / kglog（若之后能挂上）承载。
- kglog **不挂在日志状态机上**：无参时目标 = `default_kglog_path`（只有 `READY` 才设过），
  所以非 `READY` 无参必失败；带明确 `<X:><abs>` 时只要该卷已由 `rfs_trimmed` 挂载就能用
  （D14）。命令只报错，不假装成功。

### 2.7 启动期三 UUID 守卫（`REFUSED_SHARED_VOLUME`，专门状态）

> 设计方 2026-11-07：**日志卷坚决不能共用 init 或 panic 使用的卷**。

判定（kshell 启动、任何设备 I/O 之前；三值均取自 `blob_praser`，见下方取值方式）：

```
T = kshell_log.target_uuid
I = init.leave_with_log.target_partition_uuid
P = panic.dump.target_volume_uuid

T 空 / 缺失 / 非法  → DISABLED（config_invalid）
T == I 或 T == P    → REFUSED_SHARED_VOLUME（detail: conflict=init|panic|both）
否则                → 允许进入 §2.2 的探测
```

规则细节：

1. **比较的是解析后的 16 字节**，不是文本：大小写不影响判定；但 `get_uuid` 只接受
   **规范 8-4-4-4-12** 写法（不接受省略连字符 / 花括号 / 其他变体）。
2. **I / P 空或非法 → 不参与比较**（该项本来就没有可命中的卷）；但要在
   `log status` 里显示 `guard_keys=init:absent|invalid|ok,panic:...`，不许静默。
   区分方式：`find_by_key()` 返回 `nullptr` = `absent`；非空但 `get_uuid()` 失败 = `invalid`。
3. **不看 `init.leave_with_log` / `panic.dump` 开关**：卷的身份不因为本次没启用就
   变成普通数据卷。这是保守判定；设计方若要求"只在开关打开时才拒"，再改这一条。
4. `REFUSED_SHARED_VOLUME` 是**本次 boot 的终态**：配置不可变，`log mount` 重试也会
   先撞同一道闸；`log status` 必须能解释原因。
5. **第二道闸（防配置与盘面漂移）**：`mount_volume_by_uuid` 成功返回后，拿
   `volume_slot` 里的 **实际 SB UUID** 再与 I / P 比一次；命中 → 立即 umount 并转
   `REFUSED_SHARED_VOLUME`。正常情况第一道闸已拦，第二道只兜底。
6. **blob 自身校验失败**（`blob_praser` 非 `ok`）→ `find_by_key` 必然全空，按
   `DISABLED` 处理；但 `log status` 要显示 `blob_status=<status_name>`，不能与
   "键本来就没配"混为一谈。

**取值方式（`boot.cfg.blob` 革新后）**：守卫**不再依赖 `BOOT_CFG_SCHEMA` 的 owner 落地**，
直接对 blob 调底层原语：

- blob 来源与 `boot_cfg_load()` 相同：`panic_v2_bbs()->boot_cfg_pa/size`
  → `PHYACC_VA` → `blob_praser cfg((boot_cfg_blob_header*)va, &rc)`；
- 三键一律 `blob_praser::get_uuid(cfg, key, &blob_uuid)`，比较 **16 字节**；
- 只想判存在性时用 `find_by_key()`；注意 value **以 `'\n'` 结束、不是 NUL 结尾**，
  不能当 C 字符串，解析交给 `get_uuid` / `get_int`；
- 因此 `init.leave_with_log.target_partition_uuid` /
  `panic.dump.target_volume_uuid` 的 **owner mask 不需要改** —— 守卫绕开 owner 落地，
  直接读线格式。上一版"扩 owner 为 `INIT|KERNEL`"的方案作废。

补充：

- **新键不进 `BOOT_CFG_SCHEMA`**（D16，设计方 2026-11-07）：`kshell_log.target_uuid`
  不登记、不进 `boot_cfg_t`、不计入 `boot_cfg_report()`。启用条件只有一个：
  blob 里该键存在且 `get_uuid` 成功。schema 是原语不完善时期的过渡层，不扩。
- **旧 schema 保留、不拆**：现有键（含 init / panic 的 UUID）继续走
  `boot_cfg_apply_blob` + owner 落地；只有**新键**走 blob-native。两套读法在同一份
  blob 上并存，互不干扰。
- blob 在 kshell 启动时必须仍可访问：init Phase 2.5 解包页是 `panic_property`，
  kernel 的 `boot_cfg_load()` 已在用同一段；日志初始化复用同一 `pa/size`，不复制字节。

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

用现有 `dev_tools/kshell-ci/`（`run-ci.sh` + `kshell_ci_driver.py` + `KSHELL_CI_CMDS` 命令清单），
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
- **文件名**：`<日志目录>/kshell_log_<salt>.txt`（D12）；一个 boot 一个文件。
- **`<salt>` 语义**（D12 / §4.4）：代表"这一次 boot"，**不是**每次挂载尝试。
  - 来源：init Phase 1a 冻结的启动盐（RTC 秒 + 秒内纳秒 + TSC + HPET + SMBIOS
    身份 → xxh64×2 → Crockford Base32 × 20 字符 = 100 bit）；
  - kernel 侧**不探测撞名**：首开时若目标已存在（同一盐的上一次 boot 残留），
    `truncate(0)` 覆盖；同 boot 内重挂 `lseek(end)` 续写；
  - 撞名 `+1` 只用于 init 日志沉淀与 panic 转储（§4.4）。
- **常驻与续写**：boot 内的日志文件一旦打开，语义上就"常驻"；挂载重试打开同一文件、
  `lseek(end)` 续写。**注意实体约束**：`ravenfs_entity_t` 的唯一 inode 提交点是
  `close()`（`sync()` 不遍历句柄），所以每次 `commit()` 会 close + reopen——
  "常驻"指文件与卷的租约，不指句柄编号恒定（§5.3）。
- **无疏漏**：生产前检查 `P − C` 是否会被新记录追尾；会 → 先 drain 再写。
  绝不覆盖未落盘数据。
- **字符串化与游标分层**（设计方 2026-11-07）：落盘内容**全部是文本**；`P`/`C` 是
  **原始记录**的生产/消费游标，属于另一层实现。文本渲染发生在 drain，`C` 只保证
  "每条原始记录都被渲染过且只渲染一次"，不表示文件里存的是原始字节。
- **前置条件**：状态必须为 `READY`；非 `READY` 时只生产不落盘（§2.6）。

### 4.2 kglog（辅）

- **载体**：从 init 继承到 kernel 的全局内核环（`kernel_ring()`，2 MiB）。
- **不连续落盘**；不关心回绕 / 丢失。
- **命令**：`kglog [<X:><abs path>]`（D14）；无参用 `default_kglog_path`，有参用给定路径。
- **全局变量**：`char* default_kglog_path;`
  - 日志卷进入 `READY` 时指向 `<log-letter>:/sparrowOS_logs/kglog.bin`；
  - 未启用 / 未就绪时为 `nullptr`——无参 `kglog` 只报错，不猜落点；
  - 指向**静态缓冲**（不建全局构造函数，宪法 §3.4）；路径改动由日志初始化显式写入。
  - 暂不提供修改默认路径的命令（设计方 2026-11-07）。
- **文件形态**：沿用 init 的 `[88B header][raw ring]`；创建或**原地截断覆写**
  （`truncate(file, 0)` 后再写，`open` 本身不截断）。
- **盘符来源**：目标卷必须已由 `rfs_trimmed` 挂载并持有盘符；路径里的 `<X:>` 与句柄
  解析走同一套命令级规则。无参时借用 kshell_log 的卷。
- **瞬时生命周期**（与 kshell_log 的根本区别）：`kglog` 每次运行都是
  `open → truncate(0) → pwrite(整段 88B 头 + 原始环) → close`，**不留常驻句柄、
  不取卷租约、不参与 P/C**。`close()` 正好是 entity 的 inode 提交点，所以这一条命令
  返回时文件已经持久化；不需要后续 flush。
- **快照一致性**（设计方 2026-11-26，锁纪律整改）：不再直接从活环 `pwrite`。
  `DmesgRingBuffer_v2::snapshot_valid()` 在 `kernel_ring()->lock` 内一次取出
  「`buff_size / mileage / records` + 有效前缀线性化拷贝」，锁外组装 88B 头并落盘。
  写者（`klog::printk` / IRQ / `init_printk`）继续写环不会撕裂本次输出；
  头里的数字与正文出自同一临界区。暂存缓冲 2 MiB BSS；环更大时报
  `reason=snapshot`，不截断。
- **与 kshell_log 无关**：无参 / 带路径的 `kglog` 不是文本、不参与 `P`/`C`，是独立落点；它失败不改日志
  状态机（§2.5 已有同款口径）。文本形态是另一条命令 `kglog -t`，见 §4.3。

### 4.3 kglog -t（文本快照）

> 设计方 2026-11-26 拍板：`-t` 语法（不用 `--text`）、硬编码落点、不写 `.bin`、
> 锁内拷贝瞬时快照。本节只定义 kernel 侧行为；salt 生成/冻结管线另立条目。

- **命令面**：只认 `kglog -t`（恰好两个 token）。**不接受路径参数**；多一个 token →
  `kglog: usage: kglog -t`。`kglog -t` 与无参 `kglog` 是两条独立命令、两个独立落点，
  不合并执行。
- **载体**：与 §4.2 相同的全局内核环 `kernel_ring()`。
- **落点（硬编码）**：`<log-letter>:/sparrowOS_logs/kglog_<salt>.txt`。
  - `<salt>` 必须与 `kshell_log_<salt>.txt` 用**同一 boot 的同一串文本**，不各自格式化。
  - 路径不对外开放，不存在 `default_kglog_path` 之外的落点选择。
- **前置**：日志卷必须 `READY`（否则 `reason=not_ready` / `volume_not_mounted`），与无参
  `kglog` 同；不做"未就绪时猜落点"。
- **瞬时快照（设计方 2026-11-26）**：**锁内拷贝**——在写者临界区内把环有效窗口
  （`valid = min(mileage, buffSize)` 字节）memcpy 到暂存，**放锁后**再渲染 / pwrite。
  临界区内只做 memcpy：不 I/O、不 printk、不解析、不分配。
  - **落地前提（2026-11-26 已按设计方拍板 A 落地）**：`DmesgRingBuffer_v2::lock`
    已从「无人使用的成员」升为**唯一写者锁 + 快照读锁**；`klog::printk` /
    `init_printk` / init.elf `printk` 全部改走 `write_record()`，私有
    `g_printk_lock` 已删除。`-t` 只需复用 `snapshot_valid()`，不再新增锁。
    详见 `Docs/LockDiscipline.md` §五「`DmesgRingBuffer_v2::lock`」行。
  - 暂存缓冲大小 ≤ `buffSize`（2 MiB）；来源（BSS / `kpoolmemmgr`）实现时择一，本文不冻结。
- **解析（尽可能多，设计方原始要求）**：沿用 `logtext.py` / `ringtext` 的走链规则——
  8B 步进同步找 magic、body 允许跨环尾、`next = mile + 17 + len`、`seq` 必须严格递增
  （回退即停，防上一圈残留）。
  - 与现有 `ringtext` 的差异：同步窗口从 `256 × 8B` 放宽到**有效窗口全长**，
    兑现"尽可能解析最多"；找不到任何完整记录头 → `reason=sync_failed`，
    **不静默产出空文件**。
  - 边界（写进契约，不当 bug 修）：起点那条被回绕啃掉半截的记录必然丢；文本只输出
    "一条连续单调链"，不是"环里所有像记录的东西"。
- **渲染器归属**：`src/init/util/ring_log_text.cpp` 提升为共享 OBJECT 库，
  init.elf / kernel.elf 都链；**不新增第三份走链实现**。头块里"由 init.elf 渲染"
  的来源标签改由调用方传入。
- **文本形态**：与 `kshell_log_<salt>.txt` 同构——`#` 信息块 + 每行
  `[<ts_us>] [<seq>] [<LEVEL  >] <body>`；body 内 CR 丢弃、NUL 写 `\0`、
  末尾无换行才补 `\n`（body 自带换行时一条记录占多行）。
  - `seq` 在记录头里是 **u32**（`accumulate_record_count` 是 u64），长跑会回绕；
    文本按 u32 原值输出，是否需要 `(wrap=N)` 由 §13 待拍板决定。
- **统计以快照为准**：`#` 块里的 `records / mileage / decoded / seq 区间 /
  sync_skipped / truncated / broken` 全部来自**拷贝出的快照**，不是落盘时的活环。
- **覆写语义**：每次 `kglog -t` 都 `open → truncate(0) → pwrite → close`，同名覆盖；
  同 boot 重复调用只保留最后一次快照（设计方 2026-11-26）。
- **生命周期**：不取卷租约、不钉句柄、不参与 `P`/`C`、不改 `default_kglog_path`、
  失败不改日志状态机（同 §4.2）。
- **与 dump 的关系**：`refuse_if_dump_active` 同样拒绝；转储期间日志卷零写。
- **不写 `.bin`**（设计方 2026-11-26）：`-t` 只产文本；需要原始二进制再跑一次无参 `kglog`。
- **成本**：快照 ≤ 2 MiB；文本 ≤ 约 2.8×（≈5.7 MiB）；流式 2 KiB 分块 pwrite；
  另占一份 ≤ 环大小的暂存。

---

### 4.4 启动盐管线（v7.11）

> 设计方 2026-11-26 四条拍板：①字母表 Crockford Base32；②必须掺 SMBIOS；
> ③纯 hash 不透明（不做可排序/可解码的时间前缀）；④唯一性兜底只在真实写入时
> 探测 —— kernel 日志放弃探测直接覆盖，仅 init 日志 / panic 转储撞名 +1。

#### 4.4.1 格式与长度

- 字母表：Crockford Base32（`0-9 A-Z`，剔除 `I/L/O/U`，大小写不敏感），
  **固定 20 字符 = 100 bit**。
- 长度由「名字给盐让路」倒推；rfs_trimmed 只支持 ≤40B 内联名：

| 消费者 | 名字 | 长度 |
|---|---|---|
| kernel kshell_log | `kshell_log_<salt>.txt` | 11+20+4 = **35** |
| kernel kglog | `kglog_<salt>.txt` | 6+20+4 = **30** |
| init 日志沉淀 | `init_log_<salt>.txt` | 9+20+4 = **33** |
| panic 转储 | `Panic_<salt>.vmcore` | 5+1+20+7 = **33** |

- panic 转储名从 `sparrowOS_full_mem_<hex>.vmcore` 改为 `Panic_<salt>.vmcore`
  —— 既给盐腾出长度，也一眼区别于 Linux 的 vmcore。

#### 4.4.2 种子与 hash

- 采样点：init Phase 1a，`smbios_facts_publish()` 末尾（RTC/HPET 已可用、
  SMBIOS 事实刚冻结）。**只采样一次**，写入 `boot_salt.cpp` 的静态。
- 种子字段：`posix_s`（RTC 秒，主熵）+ `nanoseconds`（秒内，TSC/HPET 外推）
  + `tsc`（原始）+ `hpet_us` + `machine_uuid` + `machine_serial`
  + `machine_model` + `board_model`。
- hash：`xxh64_seed0(seed)` 与 `流式 xxh64(seed + 域分隔串)` 拼成 16B digest，
  编码只取前 100 bit。**不用 SHA-256**：盐公开、无对抗，只需雪崩与定长。
- SMBIOS 掺入是**隐私要求**：把 uuid/serial/型号洗成不可逆字节，既跨机区分又
  不把机器原始数据泄进文件名（宪法 §7.8）。SMBIOS 缺失时全零参与、不 fail。

#### 4.4.3 交接与冻结

- 权威值是 `boot_salt_t::text`（20 字符）。**只在 init 编码一次**，三端零重编码，
  避免版本漂移导致文件名对不上。
- 结构 `boot_salt_t`（`abi/boot_salt.h`，48B）：
  `{struct_bytes, layout_version, text[24], digest[16]}`，
  `static_assert(sizeof == 0x30)`。
- 两支交接：
  - 资产 `boot_salt blob 0x30`：init 登记，kernel 在 `platform_facts_report()`
    的同一批认领里拷进 `.bss`（资产表 boot 后即拆），日志后端经
    `boot_salt_kernel()` 读；
  - `panic_bbs_t::boot_salt`（bbs 版本 v11 → **v12**）：init Phase 4 填，
    panic 读。

#### 4.4.4 撞名策略（设计方拍板）

- **kernel 日志（kshell_log / kglog）**：不探测、不 +1。首开时若目标非空
  （同盐上一次 boot 残留），`truncate(0)` 覆盖；同 boot 重挂续写。
  理由：这些日志可多次写入，故意覆盖数据比加一套探测逻辑划算。
- **init 日志沉淀 / panic 转储**：真实写入时探测，撞名 `boot_salt_b32_plus(salt, attempt)`
  （Base32 大端 +1），最多 8 次；绝不覆盖已有转储/日志。
- 理论上「同一秒重启 + 确定性启动路径」可撞盐；TSC/HPET/SMBIOS 降低概率，
  写时探测兜底，无需持久 boot 计数器（init 生成时看不到盘）。

#### 4.4.5 验收（已过）

- `scripts/build_image.sh` 通过；
- 脚本前端 CI（stock QEMU）：init `boot_salt: <20 b32>` 与 kernel
  `log status: file=/sparrowOS_logs/kshell_log_<same>.txt` **同串**，`state=READY`；
- 连续 kill→重启两跳：每跳 READY、盐每跳不同、旧日志文件保留、
  `btree_bad=0`（与 §7.4 脏卷恢复叠加）。

---

## 5. kshell_log 环模型

> 本节只讲**原始记录环**的生产 / 消费；文件里只有 §4.1 的文本。
> `P` / `C` 与"文本已写到文件哪"是两层账，互不替代（D15 的分层口径）。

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
  record_add(len, level, ts)   // ts 由调用点采样传入（环内不采样，2026-12-02）
  putsk(body)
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
- **为什么必须 close**：`ravenfs_entity_t` 的 inode **唯一提交点是 `close()`**
  （析构兜底提交）；`sync()` 不遍历打开句柄。所以"常驻文件"在 commit 窗口内会短暂
  close + reopen——**卷租约不变**，句柄钉需迁移到 reopen 后的新句柄。
- 手动 `log flush` = drain + commit（可继续记录）。
- 关机 = drain + commit + 不再 reopen + unmount。
- commit 任一步失败 → `IO_ERROR`，不再尝试写入。

### 5.4 触发点

| 触发 | 动作 |
|---|---|
| 生产追尾（`P−C+span > buffSize`） | drain |
| 手动 `log flush` | drain + commit |
| `reset` 命令 | drain + commit + unmount |
| 每条命令结束 | 可选：drain（是否加，见 P2） |
| `log mount` 成功 | 打"落盘起点"行，`C = P` |

---

## 6. 控制命令

| 命令 | 语义 | 非 `READY` 时 |
|---|---|---|
| `log status` | 状态机当前态、UUID、设备、目录、`<salt>` / 文件名、P/C、未落盘字节、文件大小、错误码、`records_before_ready`、租约持有者 | **始终可用**，这是唯一必须永远可用的命令 |
| `log mount` | 按配置（或在 `READY`/`IO_ERROR` 前允许一次显式重试）走 §2.2 探测 | 允许，失败就更新状态 |
| `log flush` | drain + commit（close/reopen，可继续记录） | 只报错，不改变状态 |
| `kglog [<X:><abs path>]` | 原始环 → 指定路径；无参 → `default_kglog_path`；截断覆写 | 只报错 |
| `kglog -t` | 内核环球 → 文本快照 → 硬编码 `<log-letter>:/sparrowOS_logs/kglog_<salt>.txt`；同名覆盖 | 只报错（`not_ready`） |

- **删除 `log umount`**（D13）：卸载只发生在 `reset` 收尾（§7.3）；命令面不再提供。
- `log status` 在 `DISABLED` 时也要说明**为什么**没开（键缺失 / 空值 / config_invalid）。
- `log mount` 是危险命令？否 —— 它只读探测 + 正常挂载，不破坏其他卷。
- **`exit` 守卫**：日志卷持租约时，`exit` 拒绝并打印
  `refused: kshell_log holds <X:>; use reset`；无租约时行为不变（§7.6）。

### 6.1 M2 输出契约（M2 落地时报文，供 CI 断言）

M2 只交付状态机 + 卷租约（不开文件、不接环）：

```
[INFO] log status: state=%s reason=%s conflict=%s
[INFO] log status: target=%s blob=%s guard=init:%s,panic:%s
[INFO] log status: volume=%c win=%s label=%s uuid=%s hold=%s      ← 仅有卷时
[INFO] log status: probe=candidates=%u                            ← 目标 UUID 合法时
[INFO] log status: dir=%s fallback=%u                             ← 仅有目录时
[INFO] log status: detail=%s                                      ← 仅有 detail 时
[INFO] log mount: ok state=READY letter=%c win=%s uuid=%s dir=%s hold=%s
[INFO] log mount: ok state=READY (already_ready)
[ERROR] log mount: state=%s reason=%s conflict=%s detail=%s
```

- `reason=-` / `conflict=-` 表示该字段无内容（不用空串，便于逐 token 断言）。
- `blob=%s` 取 `blob_praser::status_name()`（`ok` / `err_file_checksum` / …）。
- `guard=init:absent|invalid|ok,panic:...` 是 §2.7 第 2 条的可观测面，不许静默。
- `candidates=` 是 `mount_volume_by_uuid()` 只读 probe 过的窗口数（机制侧新增
  `mount_result.candidates`，日志层不自己枚举设备，KR-23）。
- 启动自动探测失败时另打一行 `kshell_log: state=... reason=...`（DISABLED 且
  "键本来就没配"时不刷屏）。

### 6.2 M3 输出契约（文件 / 环游标）

M3 在 M2 基础上增加两条 `log status` 行；已有的 M2 行不动：

```
[INFO] log status: file=%s salt=%s open=%u size=%llu handle=%llu
[INFO] log status: ring=P=%llu C=%llu undrained=%llu records=%llu dropped=%llu pre_ready=%llu
```

- `file=` 只在真正走到「开文件」这一步后出现（`salt` 有值）；`salt` 是
  **本 boot 墙钟微秒的 hex**：`posix_s*1e6 + ns/1000`，无 RTC 时从 `0` 起、
  撞名 `+1`，同 boot 重挂复用同一个 salt（D12）。
- `size=` 是**逻辑 EOF（追加偏移）**，不是盘上已提交 inode 的 size；M3 只
  pwrite 数据块，`close()` 提交属 M4。
- `handle=` 是钉在 1024 槽表里的句柄号；`rfs_trimmed handles` 能看到
  `hold=kshell_log` 与同一条路径（KR-21）。
- `ring=` 是原始记录环的两层账：`P` = soul 生产里程，`C` = 下一条未落盘
  记录起点，`records` = 已渲染条数，`dropped` = 因 IO_ERROR / 单条过大被拒
  的条数，`pre_ready` = READY 之前只进环未落盘的条数。
- 启动横幅 READY 行追加 `file=%s size=%llu`（尾部字段，M2 断言不受影响）。

**drain 触发点（P2 已拍板）：**

| 触发 | 实现位置 |
|---|---|
| 每条记录入环前容量闸（KR-07） | `kshell_v2::commit_slice_to_ring()` → `rfs_log_ring_guard(len)` |
| 每条命令结束 | 同上，切片末尾 `rfs_log_ring_slice_done()` |
| 手动 `log flush` | `flush_now()`：drain → commit(reopen) |
| 关机 | `shutdown_finalize()`：drain → commit(不 reopen) |

- 切片逐条入环，所以单条过大的命令天然被「逐记录」拆分；`guard` 只在
  `P−C+span > buffSize` 时同步 drain，drain 失败即 `IO_ERROR` 并拒写。
- 非 READY 时 guard 只放行入环（可回绕）并计 `pre_ready`；`IO_ERROR` 起
  拒写并计 `dropped`（KR-13：停止落盘、不覆盖未落盘数据）。

### 6.3 M4 输出契约（flush / kglog / exit 守卫）

```
[INFO]  log flush: ok state=READY handle=%llu size=%llu
[ERROR] log flush: state=%s reason=%s detail=%s
[INFO]  kglog: ok path=%s bytes=%llu records=%llu
[INFO]  kglog: ok mode=text path=%s decoded=%llu first_seq=%llu last_seq=%llu sync_skipped=%llu truncated=%llu broken=%u
[ERROR] kglog: reason=%s detail=%s
[WARNING] refused: kshell_log holds %c:; use reset
```

- `log flush` 只在 READY 成功；`reason=not_ready|io_error|commit_sync|commit_close|reopen|...`。
  `handle=` 是 **close/reopen 之后的新句柄号**（`close()` 是 inode 提交点，句柄号会变，
  卷租约与文件名不变）。
- `kglog` 的 `path` 原样回显 `<X:><abs>`（无参时回显 `default_kglog_path`）；
  `bytes` = 88B 头 + 环有效前缀，`records` = 落盘时的 `accumulate_record_count`。
- `kglog -t`（§4.3）：`path` 恒为 `<log-letter>:/sparrowOS_logs/kglog_<salt>.txt`；
  `decoded` 是实际渲染条数（可以为 0，但仅在同步成功、确实没有完整记录时）；
  `broken=1` 表示中途断链（断点里程写在文件 `#` 块的 `broken_at=`）。
  `reason` 新增 `snapshot`（快照拷贝失败）/ `sync_failed`（找不到完整记录头）/
  `render`（emit 中止）/ `file_open` / `truncate` / `pwrite` / `close`。
- `exit` 守卫在租约仍被 `kshell_log` 持有时打印拒绝行并**留在命令循环**；
  无租约 / 已 reset 时行为不变。
- `reset` 本身不产生切片输出（它不返回）：日志收尾结果通过串口与
  「抢占 GOP 左上角」的硬编码横幅给出，随后按 `0xCF9 → i8042 0xFE → 三重故障`
  复位，**绝不回到 kshell**。任何收尾失败也只体现在横幅里，不假装成功。

---

## 7. 运行模型

### 7.1 kshell 启动

1. 启动即读 `kshell_log.target_uuid`：缺失 / 空串 → `DISABLED`，**不探测**（D11）。
2. NVMe 未 READY / 控制器 offline 时探测必然 `NO_DEVICE` —— 记录状态，等人工 `log mount`。
3. 先走 §2.7 三 UUID 守卫（命中 → `REFUSED_SHARED_VOLUME`，不探测）→
   `rfs_trimmed::mount_volume_by_uuid()` → 目录（失败退卷根）→
   `volume_hold(letter, kshell_log)`（**取租约**）→ 建/开 `kshell_log_<salt>.txt`
   → `handle_hold(h, kshell_log)`（**钉句柄**）→ 实际 SB UUID 复查（第二道闸）。
4. 打开后保持句柄；`C = P`（只记录就绪之后）；`default_kglog_path` 指向该卷。
5. 任一环节失败 → 状态 + 一行屏幕提示 + 错误码/errno，继续进命令循环；已取的租约/句柄回滚。

### 7.2 运行期

- kshell 每条命令的输出切片写入环 → 按 §5 规则 drain（仅 `READY`）。
- 所有 FS 调用都在 kshell 线程；无 writer kthread、无队列、无跨线程锁。
- 运行期不主动 sync；只有追尾 drain、手动 flush、关机 commit。

### 7.3 复位（命令面 `reset`）

```
① 停止接收新日志
② 若状态 == READY：drain()
③ sync() → close() → sync()   // 提交 inode / fr / SB
④ 释放句柄钉 → 释放卷租约（volume_release）→ entity 析构 / unmount
⑤ flush 设备
⑥ 才允许 NVMe shutdown/offline / UEFI reset（沿用既有路径）
```

非 `READY` 时不 drain / 不 commit；但**只要租约还在**（典型：`IO_ERROR`），
仍执行 ④–⑤（释放句柄钉 / 租约 / umount）再 ⑥ —— 否则 `exit` 守卫会永久
锁死，缺陷比"跳过收尾"更大。

**M4 落地（v7.6）**：⑥ 之后的行为按设计方 2026-11-07 拍板：先用硬编码 GOP
从屏幕左上角打印"长按电源键可安全复位"+ 收尾结果（同时写串口留痕），再按
`0xCF9 → i8042 0xFE → 三重故障` 顺序尝试复位；**任何情况下都不返回 kshell**
（日志卷已卸载，回去只会产生"看似在跑、实际没落盘"的假象）。kernel 里目前
没有可用的 UEFI runtime reset 接线，所以三重故障是最终兜底。

- **执行者**（D15）：①–⑤ 是 **kshell 日志策略**；`rfs_trimmed` 只提供
  `mount_volume_by_uuid` / `volume_release` / `umount` 这些机制，不主动收尾。
- **顺序硬约束**：④ 的 `unpin_fs()` 必须是 umount 的最后一步（已有驱动契约）；
  租约必须先释放，否则 umount 会以 `volume_held` 拒绝自己。
- **这是唯一 umount 点**（D13）；`exit` / 线程结束 / 命令面都不卸载。

### 7.4 kernel 崩溃

- kshell_log 文件可能停在"旧 inode + 已写但未认领的块"；只影响 kernel 日志卷。
- panic.elf 不碰这块卷；strict mount 自己的 init/panic 卷，做全量内存转储。
- **下次挂载自动恢复（v7.10）**：`mount::write_lifecycle(true)` 判定上次会话
  缺干净收据（`max(latest_mount, latest_syn) > latest_umount`）时，kernel 日志卷
  在 mount 后调 `recover_dirty_inode_free_set()`：
  - DFS dentry 可达集（不解析名字）→ 重建 inode 空闲集 fr；
  - 同时把遍历到的 dentry 节点块重新钉成 used（块位图同样会落后）；
  - 原地重写 fr 快照 + 位图 + SB，**不分配新块**；装不下就拒绝挂载。
  - 目的：避免下一次 `alloc_inode` 把 `sparrowOS_logs/` 目录 inode 再发一次
    （实测会覆盖成 REGULAR，随后 `file_open` 报 `RC_ERR_STATE`）。
- 恢复只保结构：旧日志文件的**数据块**仍可能被新分配复用（崩溃后数据可丢，
  结构不坏）；init / panic 不做这次 DFS。
- 宿主取回 kernel 日志卷：只读读已提交部分；必要时重建。
- 未落盘的 kshell 记录仍在内存里，随 panic 全量内存转储一起保存。

### 7.5 init / panic

- init.elf 照旧写自己的卷，退出前干净卸载。
- panic.elf 照旧 strict mount 自己的卷，写全量内存转储。
- 与本课题的 kernel 日志驱动没有共享卷、没有共享挂载状态。

### 7.6 `exit` 守卫

- 日志卷持有租约期间，命令面 `exit` **不退出**：打印
  `refused: kshell_log holds <X:>; use reset`，回到命令循环（D13）。
- 无租约（`DISABLED` / 挂载失败 / 已 reset）→ `exit` 行为不变。
- 目的：防止"卷还钉着、句柄还开着，线程先死"——那会让 `nvme offline/shutdown`
  永久被 `fs_mounted` 拒绝，且文件 inode 停在未提交状态。
- `reset` 内部走 §7.3 收尾后才允许真正退出 / reset。

---

## 8. 功能需求

| 编号 | 需求 |
|---|---|
| **KR-01** | `boot.cfg` 单键 `kshell_log.target_uuid`：值非空 = 启用；缺失 / 空串 = 不启用。 |
| **KR-02** | 启动期探测 + strict mount；**任何**失败只降级为具名状态，不 panic、不阻塞 kshell。 |
| **KR-03** | 配置守卫：日志 UUID 等于 **init 或 panic 任一**目标 UUID → `REFUSED_SHARED_VOLUME`；在配置层判定，不枚举、不读盘。 |
| **KR-04** | 目录 `/sparrowOS_logs/`；缺失则建；建失败退卷根并标记 `dir_fallback`。 |
| **KR-05** | 一个 boot 一个 `kshell_log_<salt>.txt`；`<salt>` 每次 boot 唯一、绝不覆盖；同 boot 重挂续写同名文件。 |
| **KR-06** | kshell_log 必须全部转成可读文本落盘。 |
| **KR-07** | kshell_log 生产/消费游标；生产追尾必须先 drain，绝不覆盖未落盘数据。 |
| **KR-08** | 手动 `log flush`：drain + commit。 |
| **KR-09** | `reset` 命令：drain + commit + 释放租约 + 卸载，再复位；**这是唯一卸载点**。 |
| **KR-10** | `log status`：状态机、P/C、未落盘字节、文件大小、错误状态；**任何状态都可用**。 |
| **KR-11** | `kglog [<X:><abs path>]`：瞬时 `open→truncate→pwrite→close`；无参用 `default_kglog_path`；目标卷未挂载只报错。 |
| **KR-12** | kernel 永不挂载 / 写入 init/panic 卷。 |
| **KR-13** | 任一 FS I/O 失败 → 停止落盘、置 `IO_ERROR`、继续运行；不覆盖未落盘数据。 |
| **KR-14** | 宿主可只读读回 `kshell_*.log` 文本与 `kglog.bin`。 |
| **KR-15** | 所有控制命令在屏幕/键盘路径可用，不依赖串口。 |
| **KR-16** | 探测只读：`NO_DEVICE` / `REFUSED_SHARED_VOLUME` / `MOUNT_FAILED` 三个失败态，盘面必须**零写入**。 |
| **KR-17** | 失败态可显式重试：`log mount` 从任一失败态回到探测；`READY` 后 `C = P`，不产生半截文件。 |
| **KR-18** | 日志层调用面 ⊆ S1 CI 绿色用例面（§3.3），每一处调用可追溯到用例编号。 |
| **KR-19** | 未就绪期间的输出必须屏幕可见并计数，不得假装已落盘。 |
| **KR-20** | 日志卷必须持**卷租约**：`rfs_trimmed` 的 `umount`（含 `--force`）在有租约时以 `volume_held` 拒绝；只有 `reset` 能释放。 |
| **KR-21** | 日志文件句柄必须**钉住**：`rfs_trimmed close` 对钉住句柄报 `handle_held`；`handles --force` 类路径不得关闭它。 |
| **KR-22** | 有租约时 `exit` 拒绝并提示 `reset`；不得让线程先死、卷和 pin 永久挂着。 |
| **KR-23** | 按 UUID 找卷只允许一份实现（`mount_volume_by_uuid`）；日志层不复制设备/GPT/SB 枚举。 |
| **KR-24** | `kglog -t`：只接受该形式；落点硬编码 `<log-letter>:/sparrowOS_logs/kglog_<salt>.txt`；不接受路径参数、不写 `.bin`、不取租约、不钉句柄、不参与 P/C、失败不改状态机。 |
| **KR-25** | `kglog -t` 的文本必须来自**锁内拷贝的瞬时快照**；临界区只 memcpy（无 I/O / 无 printk / 无解析 / 无分配），渲染与 pwrite 一律在锁外。写者锁必须先统一（见 §4.3 落地前提）。 |
| **KR-26** | `kglog -t` 的走链规则与 `logtext.py` / `ringtext` 一致；同步窗口覆盖有效窗口全长；找不到任何完整记录头报 `sync_failed`，不静默产出空文件。 |
| **KR-27** | `kglog_<salt>.txt` 与 `kshell_log_<salt>.txt` 使用同一 boot 的同一 salt 文本；同 boot 重复 `kglog -t` 同名覆盖，只保留最后一次快照。 |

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
| **NR-09** | 失败可见：错误码/errno / printk / status / 屏幕至少一路。 |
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
| R6 | kernel 日志卷崩溃变脏 | 不影响 panic；挂载时按可达集重建 fr + 重钉目录树节点块（§7.4，v7.10）；恢复不了才拒绝挂载 + 宿主重建 |
| R7 | 配置误指 init / panic 卷 | KR-03 硬拒绝（`REFUSED_SHARED_VOLUME`），配置层先判 + SB 复查双闸；§2.7 |
| R8 | kglog 快照尾部 / 撕裂 | 已消除（2026-11-26）：`.bin` 与 `-t` 都走 `snapshot_valid()` 锁内拷贝，锁外渲染/落盘；代价是一次 ≤2 MiB memcpy 的 IF=0 窗口。暂存区不再常驻 BSS：`dump_kernel_ring_file()` 按 `ring->get_soul()->buffSize` 向 FPA 精确分配，写完立即归还（2026-12-09） |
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
| A5 | kglog | 命令生成转储（无参 → `default_kglog_path` 二进制；`-t` → 硬编码 `kglog_<salt>.txt` 文本）；宿主可解析；命令返回后已持久化；`-t` 快照与活环互不污染 |
| A6 | 卷隔离 | kernel 运行前后 panic 卷哈希不变 |
| A7 | 配置守卫 | 日志 UUID 分别等于 init / panic / 两者 → 均 `REFUSED_SHARED_VOLUME`，`conflict=` 正确，且对两个卷零写入、零枚举 |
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
| **M1** | **S1 用例集**：正向 + 负例（设备缺失 / 非 RavenFS / SB 坏 / scratch 不足 / 回滚）全部进 kshell CI | `dev_tools/kshell-ci` 全绿、可无人工复跑；冷却期无回归 → **S1 冻结** |
| **M2** | `rfs_log_backend` 收口 + §2 状态机 + `log status` / `log mount`（**暂不接环**；无 `log umount`） | A8/A11/A12/A13/A14 通过 |
| **M3** | kshell_log 环 + 生产/消费游标 + 文本 drain（**已落地 2026-11-07**） | A2/A3 |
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
| **P5** | kglog 文件是否沿用 init 的 88B 头 + 原始环？ | **是**；复用 `logtext.py`。已定：瞬时 `open→truncate→pwrite→close`，不留句柄（D14/§4.2） |
| **P6** | 关机命令是新增 `shutdown`，还是挂到现有 UEFI/NVMe 路径？ | **已定（D13）**：新增 kshell `reset`（原名 `shutdown`，2026-11-10 改名 —— 它只复位不断电），内部先日志收尾再复位；`exit` 有租约时拒绝 |
| **P7** | 启动时就试一次探测，还是必须人工 `log mount`？ | ~~建议~~ **已定（D10）**：启动自动试一次（失败不阻塞）；保留显式 `log mount` 重试 |
| **P8** | `log status` 是否显示设备 serial？ | **已定：否**——设计方判定过度设计（2026-11-07）。先把环境搭起来再说；状态里只给枚举序号 + 失败 reason |
| **P9** | S1 用例清单放哪？ | `dev_tools/kshell-ci/cases/fs_*.txt` + 一个 `run-fs-ci.sh` 薄封装，作为 S2 的回归入口 |
| **P10** | 日志卷占 1 盘符 + 1 卷位 + 1 句柄，CI 矩阵（干净启动空表 / 字母 A / 4 卷上限 / pin 计数）怎么处理？ | **CI fixture 不写 `kshell_log.target_uuid`**（等价默认关），M1/M2 矩阵不动；专测日志的用例单独一轮开机并显式建状态 |
| **P11** | `reset`（原 `shutdown`）收尾后做什么？只 `EFI_RT_SVS::rt_shutdown()`，还是同时先 `nvme shutdown`？ | 先只做 UEFI reset（日志已 flush/unmount）；NVMe SHN 由既有 `nvme shutdown` 命令单独覆盖，避免一条命令混两个不可逆动作 |
| **P12** | 卷租约是否需要多个持有者（现在设计为单 owner）？ | 单 owner（`kshell_log`）；将来多消费者再升级为 refcount，不预留复杂度 |
| **P13** | `kglog -t` 的盘符按日志卷实际挂载盘符（正常为 `A:`）还是字面常量 `A:`？ | 按实际盘符；字面 `A:` 在日志卷不是第一个挂载时会写错盘 |
| **P14** | `kglog -t` 文本里的 `seq` 是否表现 32 位回绕（`seq=12 (wrap=3)`）？ | 先按 u32 原值输出；真出现回绕再补 wrap 字段，不动现有行格式 |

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
| 挂载点 | `VMtest.sh`、`dev_tools/tcg-trace/tcg-trace.sh`、`dev_tools/kshell-ci/run-ci.sh`（CI 走 qcow2 overlay，raw 模板不被 guest 直写） |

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
| 2026-11-07 | **v7.5 M3 落地**：`kshell_log_<salt>.txt` 在 READY 时建/开并钉句柄；salt = 本 boot 墙钟微秒 hex（无 RTC 从 0 起、撞名 +1、同 boot 重挂复用）；原始环逐条渲染 `[ts] [seq] [LEVEL  ] body` 后 pwrite；drain 触发为「每记录容量闸 + 每命令结束」（P2）；**不**做 commit（`close()` 提交与 shutdown 收尾归 M4），因此 M3 的 A2 只验证「数据块内是可读文本」，盘上 inode 落定要等 M4。 |
| 2026-11-07 | **v7.2 设计方六条拍板 + kglog 更正**：①`kshell_log.target_uuid` 单键、空 = 不启用（D11/KR-01）；②一个 boot 一个 `kshell_log_<salt>.txt`，salt 用启动墙钟保证每 boot 唯一、同 boot 重挂续写（D12/KR-05）；③删除 `log umount`，只有 `shutdown` 卸载（D13/KR-09）；④有租约时 `exit` 拒绝并提示 `shutdown`（KR-22/§7.6）；⑤按 UUID 找卷只留 `mount_volume_by_uuid` 一份实现（KR-23/§2.3）；⑥落盘全文本 + 原始环 P/C 分层，互不替代（§4.1/§5）。另：kglog 改为 `kglog [<X:><abs>]` + 全局 `default_kglog_path`，默认借用日志卷，且为**瞬时 open→truncate→pwrite→close**，与 kshell_log 的常驻模型区分（D14/§4.2/KR-11）。新增卷租约 / 句柄钉（KR-20/21），并记录 entity 的 inode 唯一提交点是 `close()` 这一约束（§5.3）。 |
| 2026-11-07 | **v7.3 双卷守卫加强**：设计方明确"日志卷坚决不能共用 init 或 panic 卷"。①新增专门状态 `REFUSED_SHARED_VOLUME`（取代原 panic-only 的 `REFUSED_GUARD`），覆盖日志 UUID == init / panic 任一目标；②判定提前到 kshell 启动、任何设备 I/O 之前（§2.7），`REFUSED_SHARED_VOLUME` 为本次 boot 终态；③挂载后再用实际 SB UUID 复查（第二道闸）；④记录实现方式：守卫直接走 `boot_blob_praser.hpp` 的 `find_by_key()` / `get_uuid()`，不依赖 `BOOT_CFG_SCHEMA` 的 owner 落地（原扩 owner 方案作废）；⑤新键不再登记 `BOOT_CFG_SCHEMA`——`kshell_log.target_uuid` 现场 `find_by_key`/`get_uuid` 取值，旧 schema 保留不拆不扩（D16）。 |
| 2026-11-07 | **v7.4 M2 落地**：`rfs_log_backend` 收口 —— blob 三 UUID 守卫（配置层 + SB 复查双闸）、`mount_volume_by_uuid` 挂载、`/sparrowOS_logs/` 目录退卷根、`volume_hold(kshell_log)`；命令面 `log status` / `log mount`，`log umount` 不存在。补齐 §6.1 输出契约；机制侧新增 `mount_result.candidates` 供 `NO_DEVICE` 状态显示候选数。本阶段不开文件、不接环（M3）。 |
| 2026-11-07 | **v7.6 M4 落地**：①`log flush` 按 §5.3 顺序 `sync → close(提交 inode) → sync → reopen`，句柄号迁移、卷租约与文件名不变；②`shutdown` = drain → commit（不 reopen）→ 释放句柄钉 → 释放卷租约 → umount → 状态归 `DISABLED`；`IO_ERROR` 下也释放租约（否则 `exit` 守卫永久锁死）；③`exit` 守卫：租约仍被持有 → 打印 `refused: kshell_log holds <X:>; use shutdown` 并留在命令循环；④`kglog [<X:><abs>]`：全局 `kernel_ring()` 按 `[88B leave_with_log_header][环有效前缀]` 瞬时 `open → truncate(0) → pwrite → close`，`default_kglog_path` 指向静态缓冲；⑤关机终点按设计方拍板：硬编码 GOP 左上角横幅 + 串口留痕，随后 `0xCF9 → i8042 0xFE → 三重故障` 复位，**绝不返回 kshell**。新增 `dev_tools/kshell-ci/cases/log_m4.cmds`（9 例）。 |
| 2026-11-10 | **v7.7 命令改名 `shutdown` → `reset`**（设计方实机反馈）：本机与 LpVice 实测都证明收尾动作只是 x86 复位（`0xCF9 → i8042 0xFE → 三重故障`），不会断电；旧名与事实不符，且与 `nvme shutdown`（控制器生命周期）在命令面上撞词。改名范围：命令表条目、handler（`cmd_shutdown` → `cmd_reset`）、横幅首行、`log` 帮助、`exit` 守卫提示（`use reset`）、CI 用例 `LOG-M4-9` 期望串、本文档 D13/KR-09/KR-20/KR-22/P6/§5.4/§7.3/§7.6。收尾序列（drain → commit → 释放句柄钉/租约 → umount → 抢屏 → 复位）与 `shutdown_finalize()` 内部 API 名不变。 |
| 2026-11-26 | **v7.8 设计方拍板 `kglog -t`（文本快照）**：①命令用 `-t`（否决 `--text`）；②落点硬编码 `<log-letter>:/sparrowOS_logs/kglog_<salt>.txt`，不给外部路径；③`-t` 只写 txt、不同时写 `.bin`；④一致性改为**写者锁内拷贝瞬时快照**，临界区压到一次 memcpy（并记录落地前提：`DmesgRingBuffer_v2::lock` 目前不是运行期写者锁，`klog::g_printk_lock` 未导出，必须先统一写者锁）；⑤复用 `ringtext` 走链并放宽同步窗口到有效窗口全长；⑥新增 D17 / §4.3 / KR-24–27 / §6.3 输出契约 / A5 扩展 / R8 改写 / P13、P14。salt 由 init.elf 生成并冻结、经资产交 kernel、经 `panic_bbs` 交 panic 的管线见 **§4.4（v7.11 落地）**。 |
| 2026-11-26 | **v7.9 锁纪律整改落地（设计方拍板 A）**：审计发现全局内核环的三条写路径里，`klog::printk` 用私有 `g_printk_lock`、`init_printk` 完全裸写（且 `kernel_start` 在 `create_first_kthread` 前就 `sti`，"单 BSP"前提已失效）、`kglog` 裸读活环。整改：`DmesgRingBuffer_v2::lock` 升为唯一写者锁 + 快照读锁；`record_add + putsk` 合并为 `write_record()`（一次 irq-save 临界区）；`kglog` 改 `snapshot_valid()` 锁内拷贝后落盘；`panic_printk` 无锁写成显式豁免；`spinlock_cpp_t` ctor 改 `constexpr`、`working_soul{}` 值初始化 → 环对象常量初始化，不再产生 `_GLOBAL__sub_I_ring_log`。`Docs/LockDiscipline.md` §三/§四/§五/§七 同 commit 更新。 |
| 2026-11-26 | **v7.10 脏卷恢复落地（设计方拍板 A）**：inode 写穿 + fr/块位图只 `meta_sync` 落盘 → 掉电后二次分配覆盖活 inode（实测踩坏 `sparrowOS_logs/`）。挂载后按 dentry 可达集重建 fr + 重钉目录树节点块，不分配新块，失败拒绝挂载。详见 `trimmed_dirty_volume_defects_draft.md` D5 与本文 §7.4 / R6。 |
| 2026-11-26 | **v7.11 启动盐管线落地（设计方四条拍板）**：①Crockford Base32 × 20（100 bit）；②掺 SMBIOS 身份；③纯 hash 不透明；④kernel 日志放弃撞名探测（首开 truncate 覆盖），仅 init 日志 / panic 转储撞名 +1。init Phase 1a 生成冻结 → 资产 `boot_salt blob 0x30` 交 kernel + `panic_bbs_t::boot_salt`（bbs v11→v12）交 panic；panic 转储改名 `Panic_<salt>.vmcore`。新增 §4.4、D12 改写、§4.1 `<salt>` 语义改写。 |
