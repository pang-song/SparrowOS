# 0.2 世代：VFS 与「RavenFS 2.0 再征服再咬合运动」— 设计草案

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 草案 — 2026-12-11 初稿 / 2026-12-12 修订（切片重排 + 接口宿主驱动原则） /
> **2026-12-13 修订（bdev 页缓存前移到 0.2.2.5 + 0.2.3 真压力回收；OOM-killer 移出 0.2，放 0.4）**。
> **2026-12-13 二次修订（回归分两层：机制不变量永绿 / 政策项可退役；字段与算法稳定性预言外置为独立台账）**。
> **2026-12-13 三次修订（目标修正：tmpfs 按完全体交付，`rename/unlink/rmdir/link/symlink/readlink`
> 与全局 dcache 均为 0.2.0 必选；新增 §1.3 人机协作与「不赶进度」纪律）**。
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，设计方一句话即可覆盖。
> 决策上下文进 git log；本文件只写「0.2 要做什么、怎么分层、按什么顺序」。
>
> 上位文档：`uabi_versioning_draft.md`（0.2 = VFS / RavenFS 2.0 世代）。
> 关联：
> - `Docs/SparrowOS_user_call/uabi_versioning_draft.md`（世代表与 ABI 面）
> - `Docs/MemoryManagement/2026-12-04_对象化页面回收_draft.md`（对象化回收 / rmap / swap 反查）
> - `Docs/MemoryManagement/LRU_SWAP设计演进记录.md`（旧 swap 草案，历史保留）
> - `Docs/MemoryManagement/content_tree_draft.md`（页元数据唯一真值；ops 钩子见本仓 `ummu/host.h`）
> - `Docs/ravenfs/README.md`（RavenFS 真值在外部仓）
> - 外部 audit 探针真值：`../ravenfs/audit/`（只读独立校验器，8 个系统调用，可裁剪移植）
> - 外部挂载模式契约：`../ravenfs/Docs/runtime_tech/01_mount_mode_contract.md`（mmap 后端 = 内核页缓存 offload）
> - `Docs/ravenfs/porting_decisions.md`、`Docs/ravenfs/allocator_port_wheels_draft.md`
> - 外部真值：`../ravenfs/Docs/disk_layout_v2.0.md`、`../ravenfs/include/disk_struct_v2.0.h`
> - 外部教材：`../ravenfs/Docs/linux/ravenfs-linux-ko-defects.md`（D-1～D-18）
> - `Docs/SparrowOS_user_call/ummu_proxy_binding_draft.md`（proxy/binding）
> - `Docs/vfs/vfs_stability_ledger_draft.md`（字段/算法稳定性台账：会过期的判断 + 复核触发；**非契约**，见本文件 §17）
> - `Docs/vfs/vfs_0_2_0_tmpfs_struct_draft.md`（0.2.0 完全体 tmpfs 的
>   sb / inode / dcache / fd 形状与功能矩阵；本文件决定切片，该文件决定形状）
> - `Docs/vfs/tmpfs_test_cmd_draft.md`（0.2.0 的 `tmpfs_test`
>   隔离测试命令：私有 view、持久上下文、预分配测试 fd 表；测试夹具，非契约）
> - `Docs/Strategy/2026-12-04_单进程单线程优先路线图_draft.md`（M2–M7）

---

## 0. 一句话

**VFS 的 inode/dentry 形状由宿主后端（tmpfs / RavenFS / dev / proc）驱动，VFS 只做中立的
对象面与路径解析，不把某个后端的形状绑架成全局契约；再把这个中立面先落到「tmpfs 溶解
initramfs」，把 swap 拆成「原盘块设备换出」与「文件系统上 swapfile」两刀，RavenFS 的
再征服再咬合放在机制都验过之后，/dev、/proc 收尾证明多样性。**

顺序不是按「哪个最酷」，而是按「哪个最便宜地把接口证伪、且不把未定项混进同一跳」：

```
0.2.0   VFS core + tmpfs（零载荷，kshell 驱动）+ 契约矩阵前置
0.2.1   tmpfs 溶解 initramfs 为根（退役运行期 initramfs_lookup）
0.2.2   对象页模型 + rmap + tmpfs file-backed mmap + msync
0.2.2.5 块设备 inode + bdev address_space（fault/dirty/sync/evict/msync/fsync）
        + 读写 mmap + 移植 audit 探针（只建机制，不施压）
0.2.3   内存压力与回收：kswapd + 水位 + 原盘 swap 后端 + anon 换出
        + bdev 干净页丢弃/脏页写回 + 真压力测试（只施压，不造机制）
0.2.4   RavenFS 2.0「再征服」只读挂载
0.2.5   RavenFS 2.0 完全体（再征服再咬合主战场）
0.2.6   swap 硬化：swapfile over RavenFS
0.2.7   /dev + /proc 多样性
```

四条关键重排理由：

- **tmpfs 不是消耗品，是第一个真实的交付物**：它一落地就要把 initramfs 溶解成根、替掉
  运行期 `initramfs_lookup`，所以紧跟 VFS 骨架（0.2.1），不是收尾。
- **bdev 页缓存前移到 0.2.2.5，且读写 mmap 一步到位**：块设备是「文件页缓存」最便宜的真
  后端——只考 `fault → 块 I/O → 页框` 一条链，没有 inode/extent/dentry 的千层套路。把
  读写 mmap 与 `sync/evict` 钩子一起落地，就能立刻拿 RavenFS 仓里成熟、只读、系统调用面
  极小的 `audit`（`../ravenfs/audit/`）当 guest 载荷，跑出报告，把「inode 的 mmap 能力 +
  address_space 的页框加载」一次证伪。这一步把旧的「0.2.4 文件页缓存」整块吸收，故旧
  0.2.4 消解。
- **0.2.3 只做「施压」这一件事**：页缓存的读写/回写机制已在 0.2.2.5 建好，0.2.3 只加
  kswapd + 水位 + 原盘 swap 后端 + 压力场景，把三类页（tmpfs/`pure_mem_t` anon、bdev 干净、
  bdev 脏）在同一个 shrinker 下各自走对政策。**OOM-killer 移出 0.2、放 0.4**（依赖多进程
  与 RSS 记账，见 `uabi_versioning_draft.md` 多进程世代）；0.2.3 的测试止于 swap 容量内，
  只证「压力下回收正确」，不证「杀伤」。
- **swap 的「必须最后」只来自 RavenFS extent 依赖**（旧稿 §10.1 的 swapfile-over-VFS）。
  第一刀换成 kblk 原盘窗口作后端后，这个依赖消失；原盘 swap 只依赖对象页 + rmap + 块层，
  比 RavenFS 便宜，理应前移。extent / 零分配 / 无递归那些硬约束留给 0.2.6 第二刀。

---

## 1. 范围与术语

### 1.1 术语

| 术语 | 本文含义 |
|---|---|
| **VFS** | 内核对象面：`mount / inode / dentry / file / superblock` + fops/iops + 路径解析 |
| **RavenFS 2.0 再征服再咬合运动** | 见 §6.1：不是简单接线，是「完全体驱动再征服」+「VFS 与 RavenFS 双向咬合」的合称 |
| **再征服** | 把用户态 god 原型 + Linux KO 的经验，重新落成内核侧完全体驱动；环境与算法的双重移植 |
| **咬合** | VFS 内部形状与 RavenFS 的 inode/extent/dentry 结构互相适配，不把任一方硬塞进对方的模子 |
| **tmpfs** | RAM-backed 文件系统；initramfs 溶解后的根；页可回收/可换出（swap 开且未 pin 时） |
| **tpmfs** | **已确认 = tmpfs（RAM-backed）**（2026-12-11 设计方口径）；本文不再保留 TPM 解释 |
| **特殊设备** | `/dev/null`、`/dev/zero`、`/dev/console` 等无页背衬 inode |
| **/proc** | 合成文件系统：读取时生成内容，不落盘、不占页 |
| **swapfile** | 普通大文件作为 swap 后端；槽 → 文件偏移，经 extent map 解析 |
| **bdev 页缓存** | 块设备 inode 的 address_space；读页从 kblk 抓、脏页写回、干净页可丢弃；读写 mmap 的背衬 |
| **audit 探针** | 从 `../ravenfs/audit/` 裁剪移植进 guest 的只读校验器；是验证载荷，不是 VFS 契约 |

> 机器事实（swapfile 的具体路径、容量、所在文件系统类型与 magic、实测数据）
> 记在 `real_mechain_test`，**本仓不嵌**（宪法 §7.8）。本文件只写机制与判据。

### 1.2 明确不做（0.2）

- 多进程 / `fork` / `clone` / `execve`（0.4）；
- **OOM-killer**（依赖多进程与 RSS 记账，0.4）；0.2.3 只验压力下回收正确，不验杀伤；
- 动态链接 / libc（1.0）；
- 网络文件系统 / socket（0.5）；
- **完整挂载命名空间**（`clone`/`unshare` 的 per-process mount ns、mount propagation）：
  0.2 不做；但 **0.2.0 起 mount 表归属 `vfs_view_t`**（view = 命名空间对象的雏形）：
  `tmpfs_test` 用私有 view 挂新 tmpfs 作自己的 `/`；0.2.1 起 `kshell` 持
  `kshell_view`，`uexec` 把调用者/kshell 的 view 引用传给用户进程。0.4 再补
  clone/unshare/传播；0.2 不暴露用户可创建的 ns。
- ~~完整 dentry 缓存 / 符号链接~~ → **已修正为 0.2.0 必选（2026-12-13）**：全局 dcache
  （正项/负项、引用计数、失效与回收）、符号链接、硬链接、`. `/`..` 都不后置，见 §1.3 与 §11。
  理由：RavenFS 既然按「完全体」验收，tmpfs 必须以同等能力交付；命名空间操作（rename/link）
  正是 dcache 失效语义的试金石，越晚做越贵。
- 信号投递；
- 日志型文件系统事务（RavenFS 自身有审计/fsck，VFS 不另造日志）；
- TPM 密封文件系统（`tpmfs` 已确认为 tmpfs，非 TPM）；
- **xattr 整族砍掉（2026-12-13 拍板）**：`setxattr/getxattr/listxattr/removexattr` 不在 0.2
  范围，调用一律 `-ENOSYS`；契约矩阵不设 xattr 行，后端也不预留字段。将来要加按 UABI
  新调用追加，不复用编号。
- **`O_TMPFILE` 不做（2026-12-13 拍板）**：`openat(..., O_TMPFILE)` 一律 `-EOPNOTSUPP`，
  不建匿名 inode、不设未链接生命周期。理由：它把 `openat` 拖进「分配 inode / 可能落盘」的
  语义，与 `openat` 的 SHADOW class 直接冲突（§13 R22），收益不抵复杂度。真要做时按 UABI
  新调用或 class 变更流程另起，不偷偷复活。

### 1.3 协作风格：长期硬仗，不赶进度

**0.2 的期望不是「多快跑完切片」，而是人机协作把每个数据结构、每个算法的思路都理顺。**
因此进度纪律反过来约束「快」：

1. **每跳可编译是底线，不是目标。** 目标是一个切片结束时，设计方能不看代码就复述出它的
   形状、不变量、失败路径；做不到就等于没做完。
2. **数据结构 / 算法先 draft 后代码。** 先写清：键与身份、生命周期、并发与锁、失败与回滚、
   与既有无冲突的证明；设计方审核通过再落代码。禁止「先跑起来，文档后补」。
3. **一个切片允许停留多轮交互。** 切片完成判据 = 数据结构理顺 + 机制测试绿 + 冷却，
   **不是时间、不是 commit 数**。不做「今天必须交几刀」的配额。
4. **不把困难项降级成 TODO。** `rename`/`unlink`/`link`/dcache 失效这类难点，正面设计、
   正面测试；不许用「先上线后补」换进度（见 §13 R20）。
5. **一次交互一个逻辑变更**（宪法 §7.1/§7.2 照旧）：拆改分离，重构不掺功能。
6. **否决即记录**：设计方否决的方案，理由进 commit；AI 不争论、不偷偷绕回。
7. **遇到未拍板项先问，不自行扩/缩范围。** 主张「先拆小」时须给出理由，由设计方裁决。
8. **回归按 §16 两层执行**：机制不变量永绿，政策项做取舍记录；不为「绿」牺牲正确性，
   也不为「新增」悄悄退役测试。
9. **复核台账随切片走**：每切片开始扫 `vfs_stability_ledger_draft.md` 的复核触发列（§17）。

> 一句话：**慢是可以的，含糊是不行的。** 宁可一个切片多聊两轮，也不留一个「先这样」的
> 数据结构等以后重写。

---

## 2. 分层：三层，别混

0.2 最容易翻车的地方，是把「对象索引」「页缓存」「物理账本」揉成一份真相。

| 层 | 归属 | 内容 | 不负责 |
|---|---|---|---|
| **逻辑对象层** | VFS / host + content_tree（`content_tree_draft.md`） | inode、file、dentry、mount；host 持有 content_tree，对象内页偏移 → 页状态 | 物理帧分配 |
| **页缓存层** | 每个 mapping（inode / anon object） | resident / cached / dirty / writeback / swapped；引用计数；回收候选链 | 全局物理页所有权 |
| **物理账本层** | `page_frame_state_mgr` | 每 4K 帧的**类型**（free / kernel / user）；分配状态 | 「这页属于哪个文件」 |

**硬规则**：`page_frame_state_mgr.pages_arr` 只做物理账本，**不得**再承担归属语义；
归属由 host 持有的 content_tree 承担。违反即双重真相（对象化草案 R7；页元数据真值见
`Docs/MemoryManagement/content_tree_draft.md`）。

### 2.1 fd → handle → object

采用 `对象化页面回收` 草案的结论：

```
fd（每进程小整数） → handle（全局 64 位，永不复用） → object
```

- `fd` 保持 POSIX 小整数，`close` 后可复用；
- `handle` 用**双射置换**生成（`splitmix64` 或 keyed Feistel），不查重、不可猜测、天然分片；
- `close(fd)` 只释放 fd 槽；对象在引用计数归零时销毁。

**0.2.0 的起点**：现有 `process::out[2]` 已经是「每进程两个输出对象」的雏形。
fd 表直接由它泛化，**不另起一套打开文件表**。

---

## 3. VFS 对象模型（最小）

### 3.1 四件套

```
superblock（一个挂载的文件系统实例）
  └── inode（文件/目录/设备；iops + 元数据 + mapping）
        └── dentry（名字 → inode；0.2 先不做完整缓存）
file（一次 open：fd 指向它；offset + flags + fops + refcount）
```

- **inode**：类型（普通/目录/设备/合成）、大小、权限、时间、`content_tree`（页缓存真值，
  见 `content_tree_draft.md`；inode 即 host，`INODE` class）、`iops`（lookup/create/unlink/truncate/...）。
- **dentry / dcache**：0.2.0 即做**全局 dentry 哈希缓存**——键 `(parent inode, name)`，
  含正项 / 负项、引用计数、父链、挂载点标记与回收。dcache 是后端 `lookup` 之上的**缓存**，
  **不是真相源**（RavenFS 的 dentry B+ 树、tmpfs 的内存目录树仍是各自真相）。
  `rename / unlink / rmdir / link` 必须做 dcache 的失效与键迁移；`. `/`..`、符号链接
  在 0.2.0 一并落地（§1.3）。
- **file**：`f_pos`、`f_flags`、`f_op`、引用计数；`read/write/lseek` 只改 `file`，不改进程全局。
- **mount**：每个 `vfs_view_t` 一张挂载表 + 一个根挂载；0.2.0 的 `tmpfs_test` 用
  私有 view 挂一个全新 tmpfs 作 `/`，不碰系统/其他命令；0.2.1 起 `kshell_view`
  挂 initramfs 溶解根，`uexec` 传 view 给用户进程。0.2 不做 `unshare`/传播。

**接口来源（2026-12-12 定）**：inode / dentry 的字段与 iops 语义**由宿主后端驱动**——
tmpfs 需要什么、RavenFS 的 256B packed inode / extent / dentry 树需要什么、/dev 与 /proc
需要什么，三者共同定义接口；VFS 不预设一套「通用」形状再让后端削足适履，只提供中立的
对象容器、引用计数与路径解析。**谁有能力，谁参与定义接口**（细则见 §4）。

### 3.2 fops / iops 分离

| 操作 | 走谁 | 例子 |
|---|---|---|
| `read/write/lseek/fsync/mmap/fallocate` | `file->f_op` | 普通文件、设备、/proc |
| `statfs` | `superblock->s_op` | 各后端（只读汇总） |
| `lookup/create/truncate/stat/getdents` | `inode->i_op` | RavenFS、tmpfs |
| `unlink/rmdir/rename/link/symlink/readlink/mkdir/mknod` | `inode->i_op` | RavenFS、tmpfs（0.2.0 必选） |
| 路径解析（含 `.`/`..`/符号链接） | VFS 核心 + dcache | 绝对/相对路径 |

**设备与 /proc 只实现 fops，不实现页缓存**：`read/write` 在 syscall 层不分支，
由 `f_op` 决定「拷贝用户缓冲」还是「抓页」。

**`O_TMPFILE` 不做**：`openat(..., O_TMPFILE)` 统一 `-EOPNOTSUPP`（§1.2），不设匿名
inode 生命周期，也不留 `linkat(AT_EMPTY_PATH)` 的后门。

### 3.3 路径解析（0.2.0 完整面：dcache + `.`/`..` + 符号链接）

- 绝对路径 `"/a/b"` + 相对路径（`AT_FDCWD` + cwd；`chdir/getcwd` 0.2.0 一并落地）；
- 逐段 `lookup`：每段**先查 dcache（含负项）**，未命中再调后端 `i_op->lookup` 并回填；
- `. `/`..` 按目录语义解析：`..` 以 dentry 父链为准，跨挂载点回到挂载根；
- 符号链接按 `MAXSYMLINKS` 上限解析，支持绝对/相对目标；`O_NOFOLLOW` /
  `AT_SYMLINK_NOFOLLOW` 生效；环检测返回 `-ELOOP`；
- **唯一可观测语义**：dcache 命中与否不得改变结果。失效点必须与后端真相同事务
  （见 §13 R19）；负项只是缓存，不得当作「不存在」的证明。

---

## 4. 后端契约矩阵（多样性纪律）

VFS 存在的意义是**多样性**；而保证多样性的唯一工程手段，是让多个后端在接口冻结前
就参与定义接口。规则：

1. 每个 VFS 操作列出至少两个后端的实现方式；
2. **只有一个后端能实现的格子，标「待观察」，不许直接写进契约**；
3. RavenFS 不能成为接口的唯一证人；
4. **接口由宿主驱动，不由 VFS 绑架**（2026-12-12 定）：inode / dentry 的字段、iops 语义、
   错误码，由后端（tmpfs / RavenFS / dev / proc）的真实能力共同定义；VFS 只做中立容器与
   路径解析，不先造一套「通用形状」再让后端适配。后端能做的，接口必须留出位置；后端做
   不到的，不假装有。
5. **形状输入必须最先，实现可以最后**：RavenFS 驱动最后落地（0.2.4/0.2.5），但它的磁盘
   形状（256B packed inode、`st_ino = idx+1`、四形态 extent、dentry B+ 树）必须在 0.2.0
   冻结 VFS core 之前，作为**设计输入**逐行过一遍本矩阵。真值现成：
   `src/include/init/trimmed_ravenfs_driver.hpp`（可 mount/read/write/truncate 的裁剪版驱动
   语义）+ `../ravenfs/include/disk_struct_v2.0.h`。咬合是设计期动作，不是实现期。

| 操作 | RavenFS 2.0 | tmpfs | /dev（设备） | /proc（合成） |
|---|---|---|---|---|
| `mount` | 读 superblock / 根 inode | 创建空根 | 挂 devtmpfs 式内存树 | 挂 procfs |
| `lookup` | 目录 B+ 树 / dentry 树 | 内存 dentry | 固定表 | 固定表（按名生成） |
| `rename/link/symlink` | 目录项迁移 + name data plane 更新 | 内存 dentry 移动 / 新建 | `-EROFS` | `-EROFS` |
| `unlink/rmdir` | B+ 树删除 + inode 引用减 | dentry 释放 + inode 引用减 | `-EROFS` | `-EROFS` |
| `read` | extent / inline / direct 经页缓存 | 内存页 | fops 直接拷贝 | fops 生成文本 |
| `write` | extent 分配 + 页缓存脏页 | 内存页 | null/zero 丢弃；console 接输出环 | 只读（`-EACCES`/`-EROFS`） |
| `mmap` | file-backed，经页缓存 | file-backed，经页缓存 | 0.2 先 `-ENODEV`（待拍板） | `-ENODEV` |
| `truncate` | 释放 extent / 洞 | 释放页 | `-EINVAL` | `-EINVAL` |
| `fallocate` | extent 预分配 / 打洞 | 预留页或 no-op 返回 0 | `-EOPNOTSUPP` | `-EOPNOTSUPP` |
| `statfs` | SB 计数（块 / 可用 / inode） | 内存计数 | 固定表 | 生成 |
| `fsync` | 元数据 + 数据落盘 | 无操作返回 0（或 `-EINVAL`） | 无操作 | 无操作 |
| `stat` | 256B packed inode | 内存 inode | 固定 mode | 生成字段 |
| `getdents64` | 目录树遍历 | 内存 dentry | 固定表 | 固定表 |
| `ioctl` | `-ENOTTY` 起步，按需 | `-ENOTTY` | 设备私有 | `-ENOTTY` |

**`O_TMPFILE` 不进矩阵**：统一 `-EOPNOTSUPP`（2026-12-13 拍板不做，见 §1.2）。

**tmpfs 列的 0.2.0 运行时证人（2026-12-14）**

| 操作 | 证人（`.tmt` / 宿主） |
|---|---|
| `mount` / `statfs` | `data.tmt`（限额/ENOSPC/计数回落）、`tmpfs_host_test` |
| `lookup` / `getdents64` | `getdents.tmt`、`namespace.tmt`、`path.tmt` |
| `rename/link/symlink` | `rename.tmt`、`namespace.tmt`、`path.tmt` |
| `unlink/rmdir` | `namespace.tmt`、`errors.tmt` |
| `read/write` | `basic.tmt`、`data.tmt`、`path.tmt` |
| `truncate` / `fallocate` | `data.tmt` |
| `fsync` / `ioctl` | `data.tmt` |
| `stat` | `data.tmt` / `namespace.tmt` 的 `fstat`；路径 `stat` 属 0.2.0.x（`newfstatat`） |
| `mknod`（空桩） | `data.tmt`（设备节点 open `-ENODEV`） |
| `mmap` | **0.2.2 已取证（2026-12-15）**：tmpfs file-backed `MAP_PRIVATE` + `MAP_SHARED` 均落地（与 `read/write/pread/pwrite` 共用 `content_tree` 页缓存；`MAP_SHARED` 绑 inode host、`MAP_PRIVATE` 绑 `private_file_t`；`munmap`/`mprotect`/truncate/punch 失效与 map_count 由宿主/SCRIPT 验收）。运行时证人：宿主 `vfs_host_test`/`tmpfs_host_test`（022 phase1/2/3）、SCRIPT `vfs_mmap_smoke`（`ummap_file` + 5 个 kill 条目）；`msync` 不在本版 |

**落地要求**：0.2.0 先用 tmpfs 把「行」跑通；0.2.2.5 用 bdev 页缓存补「文件页/读写 mmap」
这一行并让 audit 当证人；0.2.4/0.2.5 用 RavenFS 把同一批行跑通；0.2.7 用 /dev、/proc 把
「怪后端」也跑通。任何一行的语义只对 RavenFS 成立，都要在合并前重新讨论。

**bdev 是第三个真后端（0.2.2.5）**：块设备 inode 自带 address_space，`fault` 从 kblk 读页、
`sync` 回写脏页、`evict` 丢弃干净页、支持读写 `mmap`。它比 tmpfs 更接近文件页缓存的真实
形态（背衬在盘上），又比 RavenFS 便宜（无 extent/dentry）；同时给 `read`/`mmap` 两行补上
「tmpfs 之外」的第二个证人。它跑通后，RavenFS 只需替换「offset → 物理块」的寻址层即可
复用同一条 fault/回写路径。

---

## 5. 页缓存与 content_tree / host

> 页元数据的唯一真值与形态**以 `Docs/MemoryManagement/content_tree_draft.md` 为准**；
> 本节只写 VFS 侧怎么用它，**不重复定义** host / content_tree。

### 5.1 唯一抓页路径

```
read/write（普通文件） ─┐
mmap file-backed      ─┼─→ host->ops->fault(object_offset) → chunk（命中/缺页抓取）→ PTE
缺页 #PF              ─┘
```

- **不允许** `mmap` 自己再写一套抓页逻辑（路线图 R2）；
- 文件页与匿名页共用同一套 content_tree 页状态机与回收候选链；
- 读命中页缓存不发第二笔块 I/O；dirty 页由回写路径落盘。

### 5.2 页状态

```
free → allocated → (resident) → dirty → writeback → clean
                        │
                        └→ swapped（PTE 换成 swap entry）
```

状态位至少：`locked / uptodate / dirty / writeback / swapped / referenced`。
等待用既有两段式阻塞（`bq_system`），不忙等；`page->lock` 内不发起 I/O、不睡眠。

### 5.3 元数据形态

> 已定：**以 `Docs/MemoryManagement/content_tree_draft.md` 为准**，本节只做摘要，不重复定义。

- 页元数据真值 = **content_tree**（host 持有、池化）；物理帧账本仍在 `page_frame_state_mgr`。
- 页索引：H1.5 已把 content_tree 页索引换成 `Ktemplats::XArray`（2026-12-12），vfs 0.2 直接使用 XArray，不再等 0.2.2（content_tree_draft §3.1）。
- 索引键以 **4K** 为最小叶子；抓取/回写可用 **32K** 聚合（双桶），但不改索引键。
- 回收候选链挂在 content_tree 上，kswapd 遍历池中 host，再扫候选链（content_tree_draft §9）。
- 旧稿「每对象红黑树 + 固定帧数组两套并存」的待拍板**作废**：统一到 content_tree。

### 5.4 粒度

- 索引/脏跟踪以 **4K** 为最小叶子；
- 抓取/回写/驱逐可用 **32K 对象单元**聚合（双桶），减少 NVMe 命令数（先前实测：
  QD1 固定成本 ~60µs，数据边际 ~0.198µs/KiB，「少发命令」是主要收益）；
- 双桶转换用「驱逐 + 缩边」，不搬数据；
- **v1 必须埋 live 率指标**，否则无法判断 32K 桶是否值得。

### 5.5 回收钩子与内存压力（0.2.2.5 建机制 / 0.2.3 施压）

页元数据真值仍以 `content_tree_draft.md` 为准；本节只定 VFS 侧「谁调谁」。

**钩子已在宿主接口里，不是新造**：`content_host_ops`（`src/include/ummu/host.h`）已有
`fault / evict / sync / truncate`；`chunk`（`src/include/ummu/chunk.h`）已有
`RESIDENT / SWAPPED / FAULTING` 状态与 `map_count / pin_count`；`content_tree` 有全局
存活链 `reg_next`（`ummu.cpp` 注释里的 kswapd 遍历口径）。0.2.2.5 的工作是把
`evict/sync` 从空桩（`ummu.cpp` "H1 单一后端"）定契约并接上实现。

回收政策按**背衬类型**分，不按 file/anon 名义：

| 页类 | 背衬 | `evict` | `sync` |
|---|---|---|---|
| tmpfs（shmem）页、`pure_mem_t` anon 页 | RAM | 换出到 swap | 不适用 |
| bdev 页缓存 | kblk | 干净→丢弃；脏→先 `sync` 再丢 | 脏页写回 kblk |

kswapd 的收缩入口只做「挑 victim + 调 `evict`」，不关心底层是 swap 还是磁盘：

```
kswapd_shrink(nr):
  遍历 content_tree 存活链（reg_next）
  → 每 host 取候选链游标，挑 victim chunk
  → 跳过 SWAPPED / FAULTING / pin_count>0 / writeback 中
  → host->ops->evict(h, c)
```

**硬约束（违反即停）**：

1. **回收路径零分配**：swap slot 与写回 bio buffer 在 swapon/挂载时预分配并 pin，回收途中
   不得进堆、不得触发分配（沿用 §10.6 的零分配口径）。
2. **不持页锁跨 I/O**：命中脏页先置 `writeback` 态、放锁、发 I/O，完成再清位；kswapd
   跳过 writeback 中的页（§5.2）。
3. **`pin_count>0` 不可回收**（`fault` 的 get-or-fill + pin 语义，`host.h`）。
4. 锁序先成文再写代码（宪法 §3.3）：`swap_area.lock / host.lock / 块层` 的先后顺序进
   `Docs/LockDiscipline.md`。

---

## 6. RavenFS 2.0「再征服再咬合运动」

### 6.1 定性

这不是「给 VFS 接一个 RavenFS 驱动」的接线活。它是一场**运动**，由两个动作组成：

| 动作 | 含义 | 反面教材 |
|---|---|---|
| **再征服** | 把用户态 god 原型 + Linux KO 的全部经验，重新落成内核侧**完全体驱动**；四形态融合、按脏写回、owner 语义、st_ino 契约都要带过来 | 简单接线 → 丢能力（D-5/D-6/D-16 就是「移植降级」） |
| **咬合** | VFS 的 inode/dentry/file 形状与 RavenFS 的 256B packed inode、extent、dentry 树、name/inode 数据面**互相适配**，两边重新设计磨合 | 把 RavenFS 硬塞进 Linux inode 模子，或让 RavenFS 的怪癖泄漏进 VFS 契约 |

「净室重构」指的是：**内部形状从第一性原理 + 外部契约推导，不照抄 Linux 的内部结构**。
旧 Linux KO 是**缺陷台账**，不是模板。

### 6.2 再征服：驱动侧

- 真值在外部仓：`Docs/disk_layout_v2.0.md`、`include/disk_struct_v2.0.h`；
- 移植性质是**环境移植**（分配器 / 容器 / 块 I/O 后端 / 去 libc·mmap），不是算法移植；
- 算法真值在用户态 `juvenile_god/`，内核侧要补的是垫片；
- 分配器缺的轮子见 `Docs/ravenfs/allocator_port_wheels_draft.md`（侵入式红黑树 / 元素池 / 锁）；
- **四形态叶内 extent 融合必须带**（D-5），inline→direct 迁移必须试 direct（D-6），
  mdata 脏行「最后引用释放即回写」必须带（D-16）。

### 6.3 咬合：VFS 侧

咬合的方向是**宿主驱动**（§4 规则 4）：由 RavenFS 的真实结构决定 inode/dentry 需要哪些
字段与 iops，VFS 侧配合，而不是把 VFS 的模子反过来规定 RavenFS。

| RavenFS 结构 | VFS 对应 | 咬合要点 |
|---|---|---|
| 256B packed inode（REG/LNK/CHR/BLK/FIFO/SOCK） | VFS inode 类型 | 设备节点是**磁盘格式原生支持**，不是外挂；mode 直接映射 |
| 根 inode 索引 ≡ 0 / `st_ino = idx+1` | `i_ino` / `st_ino` | **ABI，不可漂移**（D-10 的教训；v2.0 §8.7 已定） |
| 目录 B+ 树 + dentry 树 + name data plane | `lookup` / `getdents64` | dcache 是 RavenFS 目录树**之上**的缓存：命中不落地，miss 才落 B+ 树；rename/unlink 同步失效 |
| inline / direct / extent 三形态 | `read/write` / `truncate` | 不让 Linux `iomap` 形状反过来规定 RavenFS 的 extent |
| inode data plane / 分配器 | 环境移植 | 分配器水位、fr 快照、锁序按 SparrowOS 的 `sleep_sync` 重接 |
| mount options | VFS mount | 读写同构（D-9 教训）：能接受的参数必须能回读 |

### 6.4 净室重构的边界

| 抄 | 不抄 |
|---|---|
| 外部契约：syscall ABI、`struct stat` 布局、`st_nlink` POSIX 语义、owner 语义、`O_*` flags | Linux 内部形状：superblock ops 的层层回调、`address_space_operations` 巨型回调表、`struct page` 全局数组 |
| 缺陷台账里的**语义教训**（D-10/D-12/D-17/D-4） | 为了「像 Linux」而保留的偶然复杂度 |
| RavenFS 自己的磁盘结构（v2.0 真值） | 把 RavenFS 结构复制进 VFS 头文件 |

内部形状由 SparrowOS 的对象模型决定：`fd→handle→object`、对象持有页状态、
每对象回收候选链。Linux 只提供**外部行为**的参照。

### 6.5 缺陷台账作为教材（D-1～D-18）

> 这些是 Linux KO 的历史缺陷，**不是 SparrowOS 的缺陷**。逐条当检查表：
> 再征服时不能重犯；VFS 契约不能重犯。

| 编号 | 缺陷（一句） | 类别 | 对 0.2 的处置 |
|---|---|---|---|
| D-1 | 无 sb 级性能计数器 / 无出口 | 可观测性 | `/proc` 计数器和 RavenFS 统计同时立项 |
| D-2 | 位图分片器全量常驻 + 全量回写 | 内存/写放大 | 按需 CHUNK；swap 位图只驻内存 |
| D-3 | mount/umount 时间戳不回写 | 元数据正确性 | mount 契约：时间戳落盘 |
| D-4 | `O_DIRECT` 故意留白 | 能力缺口 | 0.2 显式 `-EOPNOTSUPP`，不假装支持 |
| D-5 | 移植丢掉叶内 extent 四形态融合 | 移植降级 | 再征服必须带 |
| D-6 | inline→extent 不试 direct | 元数据膨胀 | 移植对照项 |
| D-7 | 分配 hint 不持久化 | 局部性 | 分配器 v2 已消解；移植确认 |
| D-8 | 元数据/数据共用分配 hint | 碎片 | 独立 best-fit；移植确认 |
| D-9 | 挂载参数只进不出 | 接口完整性 | mount options 读写同构 |
| **D-10** | **`i_ino`/`st_ino` 契约从未定义** | **ABI** | **v2.0 §8.7 `st_ino = idx+1`；VFS 透传；验收** |
| D-11 | 计数器只在 debugfs `0700` | 可观测性 | `/proc` 公开面；权限可读 |
| **D-12** | **目录 `st_nlink` 不符 POSIX** | **契约语义** | **`fstat` 验收：直属子目录数 + 2** |
| D-13 | name heap 粒度灾难 / 空堆泄露 | 空间放大 | 用 v2.0 设计；保留审计面 |
| D-14 | `hard_alloc` 尾挖方向与融合/锚定相反 | 分配方向 | v2.0 已改头挖；移植确认 |
| D-15 | block 位图全量写回 | 写放大 | 按脏写；swap 位图不落盘 |
| D-16 | mdata 脏行回写触发缺口 | 回写时机 | 最后引用释放即回写；与页缓存 writeback 对齐 |
| **D-17** | **新 inode owner 取父目录而非创建者** | **权限契约** | **create/mkdir/mknod 按创建者；owner 矩阵验收** |
| D-18 | dump「计数→拷贝」TOCTOU | 并发正确性 | 快照一次取全；swap extent 表同构 |

### 6.6 接口面

| VFS 操作 | RavenFS 侧 |
|---|---|
| `mount` | 读 superblock / 根 inode / 校验 |
| `lookup` | 目录项查找（B+ 树） |
| `read/write` | extent 映射 → 块 I/O；经页缓存 |
| `truncate` | 截断 extent / 释放块 |
| `punch_hole` | 打洞（页缓存同步失效） |
| `fsync` | 回写 dirty 页 + 元数据落盘 |
| `fstat` | inode 元数据（`st_ino`/`st_nlink`/owner 按契约） |

### 6.7 验收

1. **只读挂载**：superblock、根 inode、`lookup`、`read` 能跑；`st_ino = idx+1`。
2. **完全体**：建文件 → 写 → truncate/punch → `fsync` → 卸载 → 重挂载 → 读回一致。
3. **契约**：`st_nlink`（D-12）、owner（D-17）、`O_DIRECT` 显式拒绝（D-4）、
   `st_ino` 不漂移（D-10）四条专项通过。
4. **移植不降级**：四形态融合（D-5）、inline→direct（D-6）、脏行回写（D-16）有对照测试。
5. **异常掉电模拟**后 fsck-lite（外部仓只读审计）通过。

---

## 7. tmpfs 与 initramfs 溶解

### 7.1 目标

现状（B6 已收口）：init.elf 交付 v2 镜像（`header.version == 1`，inode/dentry 树），
内核在 `kernel_start` 中把它溶解为 **tmpfs** 根并挂成 **`kshell_view` 的根 `/`**；
`uexec` 把调用者/kshell 的 `vfs_view_t` 引用传给新进程，用户 `openat` 与 kshell 走
同一个根视图。B4 溶解后归还原始 initramfs 物理页，**运行期只有 VFS 一条查找路径**
（boot/init raw lookup 仅保留于 §7.2 列表）。`tmpfs_test` 仍可另建私有 view 做隔离回归。

### 7.2 最终形态与保留范围（B6 收口）

1. **B3 起** initramfs v2 在 `kernel_start` 中溶解进 tmpfs 根；**B5 起**运行期消费者
   全部走 VFS：
   - uexec / `elf_image`（`/tests/*` ELF 加载；H-5 三宿主懒加载经 VFS inode）；
   - kshell script（`/scripts/*` 经 VFS 打开/读取）；
   - netdev / r8169 固件（`/firmware/rtl8168h-2.fw` 经 VFS 读取；profile 未打包时
     保持 ENOENT 语义）。
2. **boot/init 世界保留 v2 raw lookup**（`initramfs_lookup` + 物理窗口 VA），仅以下
   四处，全部发生在 VFS 可用或溶解完成之前：
   - `phase_3a`：`/kernel.elf`（短命借用，Phase 3a 内拷出四段 / 低半段 / 蹦床 / 字库与身份元数据）；
   - `phase_4_panic_prepare`：`/panic.elf`（原位借读，PT_LOAD 拷入 `panic_property` 页）；
   - `init_boot_cfg`：`/boot.cfg.blob`（Phase 2.5 解包到专属 `panic_property` 页）；
   - `rh_config`：`/raw_hampper_reasearch.cfg`（原位借读解析成 `g_rh_cfg` POD）。
3. **`/ksym_kernel.ksym` 不进入 VFS**：kernel `ksym_private_init()` 在 `mem_init()`
   返回后（溶解/B4 释放之前）从原始 initramfs v2 raw lookup 取出该文件，一次性复制到
   私有连续 `kernel_persisit` 区间；kernel `.bss` 静态私有结构记录 pbase/bytes/vbase/state，
   失败 fail-closed（`init_fatal::halt`）。`x86_vecs_deliver_mgr` 的
   `ksymmanager::name_at` 校验保留；kshell 符号命令查同一私有区间，不读 VFS。
4. **`/boot.cfg.blob` 不进入 VFS**：Phase 2.5 已把 blob 解包到专属 `panic_property`
   页，`panic_bbs_t.boot_cfg_pa / boot_cfg_size` 是唯一权威（init/kernel/panic 共用同一
   物理基址，不另立资产双权威）。
5. **init.elf 借用/部分复制规则**：`/kernel.elf` 只做短命借用并拷出高半四段 + 低半段/
   蹦床 + 字库/身份元数据（不回写 `p_paddr`、不留 `kimg` 资产）；`/panic.elf` 无整文件
   副本；`/raw_hampper_reasearch.cfg` 无副本；仅 `/boot.cfg.blob` 与 `/ksym_kernel.ksym`
   落成各自专属持久页/区间。
6. **B4 已归还原始 initramfs 页**：溶解成功后经 `FreePagesAllocator::free_range` 归还；
   `initramfs movable` 资产静态条目保留但为 boot-only / dangling after B4 release，
   运行期不得再访问。原始镜像内 `/boot.cfg.blob` 与 `/ksym_kernel.ksym` 的 VFS 路径必须
   返回 `ENOENT`；其余路径（`/tests/*`、`/scripts/*`、`/firmware/*`、`/kernel.elf`、
   `/panic.elf`、`/raw_hampper_reasearch.cfg` 等）溶解后可见。
7. **运行期 grep 判绿范围**：
   - 运行期消费者（`src/user/{elf_image,uexec}.cpp`、`src/kshell_v2/kshell_v2_script.cpp`、
     `src/net/netdev_bringup.cpp`、`src/arch/x86_64/core_hardwares/r8169/r8169_kshell_commands.cpp`）
     无 `initramfs_lookup` / `asset_names::initramfs` 引用；
   - 全仓 `initramfs_lookup` 仅剩解析器本体、init boot 期四处（`phase_3a` /
     `phase_4_panic_prepare` / `init_boot_cfg` / `rh_config`）以及 kernel 的
     `kptrace.cpp::ksym_private_init`（B4 前一次性读取）；
   - 旧 v0 兼容分支、`src/include/initramfs/fs_format.h`、旧
     `build_utils/initramfs_builder` 已在 B6 删除，`initramfs_validate` 只接受
     `version == 1`。

### 7.3 tmpfs 的 swap 语义

- tmpfs 页本质是匿名页（shmem），**可回收、可换出**；
- swap 未开启时 pin 在内存（启动早期必须如此）；
- tmpfs 需要大小上限与 `ENOSPC` 语义；不能无限吃内存；
- `tpmfs` 已确认就是 tmpfs，不存在「TPM 密封」分支。

---

## 8. 特殊设备与 /dev

### 8.1 最小集合

| 设备 | 主/次 | 语义 |
|---|---|---|
| `/dev/null` | 1,3 | 写丢弃；读返回 0（EOF） |
| `/dev/zero` | 1,5 | 读返回零页；写丢弃 |
| `/dev/console` | 5,1 | 接当前输出环（fd 1/2 的同一后端） |
| `/dev/random`（待定） | 1,8 | 读返回熵（RDRAND/TSC 混合）；是否本轮做待拍板 |

### 8.2 实现约束

- 特殊设备是 **inode + fops**，不是「if (path == "/dev/null")」的 syscall 分支；
- 无页缓存、不可 mmap（或 mmap 返回 `-ENODEV`，待拍板）；
- 读写直接操作用户缓冲（安全读写原语已有：`src/user/user_mem.cpp`）；
- RavenFS v2.0 的 inode 类型原生含 `CHR/BLK`，所以 `/dev` 的字符/块设备
  在磁盘格式上就有位置，不是 VFS 外挂。

### 8.3 与 BAR/GOP 的关系

BAR/GOP 是**非页背衬 host**（不建 content_tree，见 `content_tree_draft.md` C8），可 mmap；
特殊设备是 fops，不走 mmap。
两者同属「无页缓存」，但不是同一实现，分属不同战役（BAR/GOP 可后置）。

---

## 9. /proc 计数器系统

### 9.1 定位

`/proc` 是**合成文件系统**：inode 不落盘，`read` 时按需生成文本。
它复用 VFS 的 `inode/file/fops`，但不进页缓存、不可写、不可 mmap。

### 9.2 最小文件集（建议）

| 文件 | 内容 | 数据源 |
|---|---|---|
| `/proc/meminfo` | MemTotal/Free/Available/Buffers/Cached/SwapCached/SwapTotal/SwapFree/Dirty/Writeback | `page_frame_state_mgr`、FPA、页缓存、swap |
| `/proc/vmstat` | pgfault/pgswapin/pgswapout/kswapd_steal/... | 各子系统计数器 |
| `/proc/uptime` | 启动秒数 | 时间子系统 |
| `/proc/self/status` | pid/tid/线程数/AS 大小 | `process`/`task` |
| `/proc/mounts` | 挂载表 | VFS mount |
| `/proc/self/cmdline` | argv（若 0.2 有 argv） | 初始栈 |

### 9.3 纪律

- **计数器只有一个写者、一个真相**：子系统自己维护计数，/proc 只读汇总；
  不允许 /proc 自己遍历对象树现算（慢且不一致）；
- 输出用**迭代器**（类似 `seq_file`）分块生成，不一次性拼大缓冲；
- `meminfo` 的字段口径写死（例如 `Cached` 是否含 tmpfs、`SwapCached` 定义），
  否则测试无法比对；
- 现有 kshell `meminfo` 与 `/proc/meminfo` 必须共用同一数据源，不允许两套统计；
- 这同时吸收 D-1/D-11 的教训：**可观测性从第一天就在 kshell 有出口**（swap 第一刀即靠它
  核对），`/proc` 只是把同一数据源搬到公开 ABI 面（0.2.7）。

---

## 10. 页回收、内存压力与 swap（0.2.3 主战场；拆两刀）

> 2026-12-13 重排：0.2.3 从「单纯原盘 swap」升级为「真内存压力回收」。它不只换出 anon 页，
> 还要在同一 shrinker 下处理 **bdev 页缓存**：干净页丢弃、脏页写回。三条路径共用一个对象页
> 状态机与 rmap（R13），差异只在「槽 → LBA / extent / kblk 页」的寻址层。
>
> 2026-12-12 背景：旧稿把 swap 整体放在 0.2 末尾，理由是「swapfile over VFS 依赖
> RavenFS extent」。第一刀把后端换成 **kblk 原盘窗口**，这个依赖消失——原盘 swap 只依赖
> 对象页 + rmap + 块层，可以紧随页缓存落地并在 kshell 里压测干净。文件系统上 swapfile
> 的 extent / 零分配 / 无递归硬约束，才留给 RavenFS 之后的第二刀。
>
> **OOM-killer 不在本刀**：它依赖多进程与 RSS 记账，放 0.4；0.2.3 的压力测试止于 swap
> 容量内，只验「回收正确」，不验「杀伤」。
>
> **swap 机制细节独立成 `Docs/MemoryManagement/swap_design_draft.md`**（chunk 内槽编码、
> 状态机、无反查表、passive-first）；本节只写切片、验收与不可协商的约束。

### 10.0 两刀划分

| 刀 | 切片 | 后端 | 关键约束 | 依赖 |
|---|---|---|---|---|
| 第一刀：原盘 swap | 0.2.3 | `kblk::block_device` 窗口（整盘或分区窗口） | 无 FS、无 extent、无递归 | 对象页 + rmap + 块层 |
| 第二刀：swapfile over RavenFS | 0.2.6 | 普通大文件，经 extent map 落到块层 | extent 预解析、零分配、pin、无递归 | 第一刀 + RavenFS 完全体 |

第一刀的价值：用最便宜的换出对象（tmpfs 匿名页）+ 最便宜的换出地（原盘窗口）把
swap-out/in、slot、kswapd、rmap、TLB shootdown 全部验干净，**不让 extent 与 FS 锁参与**；
第二刀只补「文件 → extent → 块层」的映射与递归/pin 纪律。

**0.2.3 除了 anon 换出，还负责 bdev 页缓存回收**（矩阵见 §5.5）：干净页直接丢弃，
脏页先 `sync` 回写 kblk 再丢。swap 只处理 RAM 背衬页；块背衬页走丢弃/写回，二者共用同一
对象页状态机与 rmap。

### 10.1 第二刀的目标形态：swapfile over VFS

- swap 后端是**普通大文件**，不是分区；`swapon(path)` 打开文件、校验、建槽位；
- **槽 = 文件内偏移**（`slot * slot_size`），经 RavenFS extent map 解析成块 I/O；
- swap 文件**不进页缓存**：swap 页若被缓存，等于没换出，还会递归；
  走「预解析 extent + 直接块 I/O」的旁路。

> 第一刀（0.2.3）不走这条：后端直接是 `kblk::block_device` 窗口，槽 = 窗口内 LBA，
> 没有文件、没有 extent，天然无递归。

### 10.2 槽粒度（重新评估）

旧 `LRU_SWAP设计演进记录.md` 定 **32K 槽**，原因是 `page_cache_node_t` 的约束。
0.2 的页缓存元数据已按 4K 一条，这个约束可能已消失：

| 粒度 | 16G 槽数 | 位图 | 优点 | 缺点 |
|---|---|---|---|---|
| 4K | 4,194,304 | 512 KiB | 无写放大、精确 | swap 命令数 ×8 |
| 32K | 524,288 | 64 KiB | 命令数少 | 部分换出写放大 |

**建议**：先 **4K 保正确性**，32K 聚合作为 patch（与页缓存双桶同源）。
（待拍板；若沿用 32K，需写明「4K 物理页如何映射进 32K 槽」。）

### 10.3 关键结构（摘要）

> 机制细节独立成 **`Docs/MemoryManagement/swap_design_draft.md`**；本节只留与切片相关的结论。

- **不建全局 `swap_slot_table`**：换出位置编码进 `chunk.real_address`，换入沿
  `VA → binding → pages.find(off)` 找回 chunk，I/O cookie 带 `chunk*`。全局只留
  swap 空间分配器（**`swap_space` 外部包装 `BCB_fnd_V5`**，2 bit/4K）做分配 + 对账，
  不是反查表。
- `swap_area`（0.2.3 单 area）= 后端窗口 + `area_id` + `slot_shift` + `swap_space`
  （`BCB_fnd_V5` 管槽）+ lock + 统计。
- 槽 4K；多页 chunk（`2^order`）占连续槽，一次 kblk I/O；要不到连续段就降级。

### 10.4 chunk 状态机（摘要）

- 状态：`RESIDENT / SWAPPED / FAULTING / SWAP_IN`；**`SWAP_OUT` 用 flag**（页仍 resident 可读）。
- 换入只有**被动**热路径（#PF 发现 SWAPPED 才换回）；没有主动批量找回的热路径需求。
- 等待点：`content_tree` 增加一个 per-tree 页等待队列；不在 `host.lock` 里睡眠。
- `retire_chunk` 按 state 分身（RESIDENT 还帧 / SWAPPED 还槽）；`swapoff` 可选、0.2 不做。

### 10.5 rmap 是硬前置

- 匿名页换出前必须找到所有映射它的 `(AS, VMA, VA)`；文件页 `truncate/驱除` 也要 unmap；
- rmap 挂在对象页节点上，是**数据结构要求**，不是并发要求（E1 单线程也要有）；
- 采用 `对象化页面回收` §7.5 的「映射登记 + MMU 回调」：对象持有 `vm_mapping` 区间树，
  MMU 提供 `for_each_pte/query_ad/clear_young/unmap_or_swap`；
- A/D 策略建议：平时软件 `referenced` 位近似，回收扫描抽检硬件 A 位（混合）。

### 10.6 swap on RavenFS：四条硬约束（第二刀）

当 swapfile 位于被移植的文件系统（本机开发场景就是 RavenFS）上时，swap I/O 与文件系统
共用同一套内存/块 I/O/锁：

1. **swap 路径零分配**：extent 表在 `swapon` 时解析完；换出/换入不得再走
   inode 查找、B+ 树遍历、页缓存分配。否则「为了换出一页而分配一页」。
2. **不递归进页缓存**：swap 文件的页不得占用页缓存；swap 元数据（extent 表、
   slot_bitmap）必须 pin，绝不能被换出。
3. **锁序成文**：`swap_area->lock` 与 VFS/inode/块层锁序写进 `Docs/LockDiscipline.md`；
   禁止在持有 swap 锁时调用可能睡眠的 FS 路径。
4. **swapfile 不可变**：`swapon` 期间文件不得 truncate / 重分配 / 改元数据；
   extent 表在 `swapon` 时快照，之后只读。违反则 extent 表失效 → 数据损坏。

> 若 RavenFS 自身需要的元数据页被换出，会形成「换入需要先换入」的死锁。
> 因此 RavenFS 的元数据（inode/B+ 树节点/日志）必须 pin，或 swap 只允许换出
> 数据页。这一条要在 **0.2.5 完全体落地时就定**，不能等 0.2.6 swapfile 接上再补。

### 10.7 swap 准入 / pin 规则

不可换出：内核栈、页表页、DMA/块 I/O 描述符、`kblk`/NVMe 驱动元数据、swap 元数据、
RavenFS 元数据、中断/panic 路径使用的页、`mlock` 页（若实现）。

### 10.8 并发与回收

- E1/0.2 先**单 kswapd**；多 kswapd 留到 0.4 多核压力出现再拆（对象化草案 §13-10）；
- 每个对象一条 CLOCK/LRU 候选链 + 每对象游标，避免全树重扫；
- 扫描预算：每轮回收有上限；超过预算让出，不长时间占 CPU；
- 唤醒：低水位触发 kswapd；高水位停止；水位口径与 `/proc/meminfo` 一致。

### 10.9 验收（0.2.3 = 真压力回收，不通过就停）

0.2.3 是「内存压力」这一刀，验收必须同时覆盖三类页在同一个 shrinker 下的回收政策
（矩阵见 §5.5）。标「二刀」的项随 0.2.6 补验。**OOM 不在本刀验**（0.4）。

1. **anon 换出（tmpfs + `pure_mem_t`）**：把两类冷页吃到超过物理内存 → 换出到原盘窗口 →
   再访问校验和一致；chunk 的槽编码与 `slot_bitmap` 双向一致，swapoff 后全部归还。
2. **bdev 干净页丢弃**：只读 bdev 页缓存吃到超内存 → kswapd 丢弃干净页 → 再 fault 从 kblk
   重读，内容一致（证明「丢弃」不是「换出」）。
3. **bdev 脏页写回**：读写 mmap 写脏超过内存 → kswapd `sync` 写回 kblk → drop → 重读校验和
   一致；`Dirty/Writeback` 计数正确回落。
4. **混合压力**：anon + tmpfs + bdev-dirty 同时存在，三类页分别走对政策；无「换入需换入」
   递归；kswapd 回收途中零分配（§5.5 硬约束 1）。
5. **无递归/无死锁**：swap 压力下同时读文件，不出现换入递归；原盘 swap 天然无递归，
   二刀在 RavenFS 上重验。
6. **计数器口径**：`SwapTotal/SwapFree/SwapCached`、`Cached/Dirty/Writeback` 与实际一致；
   `vmstat` 有 `pswpin/pswpout`。第一刀用 kshell `meminfo` 核对，0.2.7 再收口到 `/proc`。
7. **边界**：压力测试**止于 swap 容量内，不触发 OOM**（OOM 0.4）；OOM 相关项不在本刀。
8. **回归**：0.0/0.1/0.2 前序切片全绿；TCG `##KSH_READY##`；无 PANIC。

**二刀（0.2.6）补验**：

- swapfile 多 extent（不连续）时仍正确；extent 在 `swapon` 一次解析完；
- `Cached` 不因 swap I/O 增长（swap 页不进页缓存；0.2.2.5 页缓存落地后才可判）；
- RavenFS 上重验无递归/无死锁。

### 10.10 机器事实边界

本机开发用的 swapfile（路径、容量、所在文件系统类型、extent 分布、实测 IOPS）
属于机器事实，记 `real_mechain_test`；本仓只保留机制、判据与「swapfile 落在
被移植 FS 上」这一抽象约束。

---

## 11. 0.2 切片（2026-12-13 重排）

| 切片 | 内容 | 前置 | 判绿 |
|---|---|---|---|
| **0.2.0** | VFS core + **tmpfs 完全体**（零载荷）+ **全局 dcache** + **fd→`file_t*` 引用计数**（D13，无 handle 层）+ 0..255 普通 fd 表（0/1/2 分别装 `/stdin.txt`、`/stdout.txt`、`/stderr.txt`，D-3）+ **`vfs_view_t` 隔离**（`tmpfs_test` 私有 view、显式 `mount /` 挂新 tmpfs；命令内预分配 `file_t*[256]` 测试 fd 表、SPDB 逐条驱动，见独立文档）；内核 API 面：`open/read/write/close/lseek/fstat/mkdir/rmdir/unlink/rename/link/symlink/readlink/getdents64/chdir/getcwd/truncate/fallocate/statfs/mknod(空桩)`；**准入前置：用 trimmed driver 语义过 §4 矩阵** | 0.1 | **2026-12-14 已过（内核 API + `tmpfs_test`）**：读写 RAM 文件；目录建/删/移/链全语义；rename 跨目录 + dcache 失效正确；符号链接解析与环检测；`fallocate` 预留/打洞语义；`statfs` 计数与后端一致；fd 复用无泄漏；`tmpfs_test` 挂/卸后 view 计数归零；10 套 `.tmt` 全绿；SCRIPT `tmpfs_smoke`/`vfs_smoke` 全绿；契约矩阵 tmpfs 列除 `mmap`（0.2.2）外均有运行时证人；矩阵已按 RavenFS 形状过一遍。**syscall 边界**：用户 syscall 目前只接 `openat/read/write/close/lseek/fstat/chdir/getcwd`；`mkdir/rmdir/unlink/rename/link/symlink/readlink/getdents64/truncate/fallocate/statfs/mknod` 仍是内核 API，0.2.0.x 再接 |
| **0.2.1** | tmpfs 溶解 initramfs 为根；`kshell_view` 持有该根；`uexec` 把 view 传给用户进程；运行期查表走 VFS | 0.2.0 | kshell 经 VFS 读 `/tests`、`/scripts`；用户进程与 kshell 同根；运行期 `initramfs_lookup` 只剩 boot/init 消费者 |
| **0.2.2** | tmpfs file-backed `mmap`（`MAP_PRIVATE`→`private_file_t`，`MAP_SHARED`→inode 页缓存）+ 基于现有 `content_tree/chunk/binding/rmap` 的映射反查 / PTE+TLB 失效 / `map_count` 记账 + 文件背衬 `munmap`/`mprotect`（**校准：放弃对象页模型提法；`msync` 移出本版，后续切片再议**） | 0.2.1 | **2026-12-15 判绿（draft 记录）**：mmap 与 read/write/pread/pwrite 同数据（private 隔离 / shared 共享页缓存）；允许映射超过文件最后页、访问越 EOF 页走 #PF kill（SIGBUS 下位替代）；多 VA/多 binding 共享 chunk 与 map_count 对称，unmap/truncate/punch 只撤对应 PTE+TLB 后释放帧（物理帧复用安全），close/unlink 后映射由 host.refcount 保活；宿主 `run_abi_layout/run_vfs_host/run_tmpfs_host` 全绿、`build_image.sh` EXIT=0、FPU 检查 0 命中、TCG `RESULT=KSHELL REASON=MATCH`、SCRIPT `vfs_mmap_smoke`（主通过 + 5 kill 条目）及 VFS/0.0/0.1 既有回归全绿、SPDB `.tmt` 10 套 `RESULT=PASS`；收口细节与未跑项见 `vfs_0.2.2_tmpfs_mmap.md` §5.4–§5.7 |
| **0.2.2.5** | **块设备 inode + bdev address_space（`fault/dirty/sync/evict/msync/fsync`）+ 读写 `mmap` + 移植 audit 探针；只建机制，脏页仅在 msync/close 回写、不主动驱逐；mknod 设备节点接线（0.2.0 空桩在此转真）** | 0.2.2 | audit 在好盘上 `pass`、变异盘上命中 BAD，且与 host audit 报告逐项一致；页框按 audit 实际触页懒加载（非整盘）；`mmap` 写 → `msync` → 重读一致 |
| **0.2.3** | **内存压力与回收**：kswapd + 水位 + 原盘 swap 后端 + anon 换出（tmpfs/`pure_mem_t`）+ bdev 干净页丢弃/脏页写回；三类页同一个 shrinker | 0.2.2.5 | §10.9：真压力下三类页政策正确、校验和一致、零分配、无递归；**不触发 OOM**（OOM 0.4） |
| **0.2.4** | RavenFS 2.0「再征服」只读挂载：superblock / 根 inode / `lookup` / `read` | 0.2.3 | 能列根目录、读文件；`st_ino = idx+1` |
| **0.2.5** | RavenFS 2.0 完全体：write/truncate/punch/fsync + D-5/D-6/D-16 对照 | 0.2.4 | 卸载重挂读回一致；fsck-lite 过；契约四项过 |
| **0.2.6** | swap 硬化：swapfile over RavenFS（extent 预解析、零分配、pin、无递归） | 0.2.3 + 0.2.5 | §10.9 二刀全过（含多 extent、无递归） |
| **0.2.7** | 多样性：`/dev` 字符/块设备 + `/proc` 计数器 | 0.2.0 | `/dev/*` 语义正确；`/proc/meminfo` 与 kshell 同源；契约矩阵「/dev、/proc 列」全绿 |

> **0.2.0.x 超小补课（2026-12-13 拍板）**：`ftruncate` / `newfstatat` / `pread/pwrite`
> 不在 0.2.0 主切片，放到 0.2.0.x 补；权限检查同样 0.2.0.x 补（前提是凭据来源就绪）。
> `mknod` 在 0.2.0 是空桩，**0.2.2.5 必须接线实现**（底座已有 NVMe 驱动）。

> **为什么 0.2.0 就要 tmpfs 完全体 + 全局 dcache（2026-12-13 目标修正）**：RavenFS 按「完全体」
> 验收，tmpfs 若只做 VFS 方便的子集，契约矩阵就成了「RavenFS 单证人」，直接违反 §4 规则 3。
> 而 `rename/unlink/link` 是 dcache 失效语义的试金石：先做「最简单的后端 + 最难的命名空间
> 操作」，能把「缓存与后端真相如何同步」在零块 I/O、零 extent 的条件下彻底谈清楚；晚做只会
> 让 dst 分支长进每个调用点。代价是 0.2.0 变大——这是**有意为之**，见 §1.3「不赶进度」。
>
> **为什么 tmpfs 紧跟 VFS 骨架、且先溶解 initramfs**：tmpfs 的第一个真实交付物就是
> 把 initramfs 溶解成根、替掉运行期 `initramfs_lookup`；它同时是最便宜的后端，能把
> VFS 每一行契约在没有块 I/O、没有 extent、没有锁竞争的情况下跑一遍。
>
> **为什么 bdev 页缓存前移到 0.2.2.5、且读写 mmap 一步到位**：块设备是「文件页缓存」最
> 便宜的真后端——只考 `fault → 块 I/O → 页框` 一条链，没有 extent/dentry。读写 mmap +
> `sync/evict` 钩子一起落地后，就能把 RavenFS 仓里成熟、只读、系统调用面极小的 `audit`
> （`../ravenfs/audit/`）裁成 guest 载荷，直接拿报告验证「inode 的 mmap + address_space
> 的页框加载」。旧的「0.2.4 文件页缓存」被本切片整块吸收，故旧 0.2.4 消解。
>
> **为什么 0.2.3 只施压、不造机制**：机制（fault/dirty/sync/evict/msync）已在 0.2.2.5
> 建好；0.2.3 只加 kswapd + 水位 + 原盘 swap 后端 + 压力场景，把三类页在同一个 shrinker
> 下齐验。**OOM-killer 移出 0.2（放 0.4）**：它依赖多进程与 RSS 记账（`uabi` 多进程世代），
> 0.2.3 只保证压力下回收正确、测试止于 swap 容量内不触发 OOM。
>
> **为什么 RavenFS 排在机制之后**：机制（tmpfs / bdev 页缓存 / swap）先证伪 VFS 的中立面，
> RavenFS 最后上场接受契约；它的形状已在 0.2.0 前作为**设计输入**过矩阵（§4 规则 5），
> 实现可以最后。
>
> **为什么 /dev、/proc 收尾**：它们是多样性验证，依赖的核心面此时已稳定；唯一被提前需要
> 的是计数器，直接用已存在的 kshell `meminfo`（与 `/proc/meminfo` 同源，§9.3），`/proc`
> 收口留到这一刀。
>
> **页索引结构的前置与替换**：content_tree 作为 vfs 0.2 的地基（见
> `Docs/MemoryManagement/content_tree_draft.md`），第一版页索引先用红黑树把对象页 / rmap
> 语义跑对；**已在 H1.5 完成**从红黑树到 `Ktemplats::XArray` 的替换（不再等本表 0.2.2），
> 纯性能替换，host / kswapd / 接口不变，准入指标见该草案 §3.1。
>
> **0.2.0 之前的地基重构 `H1`（解 proxy）**：抽离 `mem_access_proxy_t`，binding 直连
> `content_host_t`，页元数据进 `content_tree`，只落 `pure_mem_t` 后端；用户可见行为零变化，
> 不占 UABI 号。它是本表 0.2.0 的前体，施工与验收见
> `Docs/MemoryManagement/h1_de_proxy_draft.md`。

---

## 12. ABI 面

调用清单与 class 归属见 `uabi_versioning_draft.md` §5.2 / §10（建议，待拍板）。
本文件只补实现约束：

- `fsync/msync`、bdev 脏页写回会等块 I/O → **class 2 BLOCK**（可睡眠），不能进 SHADOW 影子栈；
- **0.2.0 新增调用（2026-12-13 拍板）**：`fallocate` / `statfs` 必选；
  `mkdir/rmdir/unlink/rename/link/symlink/truncate/mknod/fallocate` 会改元数据、在 RavenFS
  上可能等块 I/O → **建议 class 2 BLOCK**；`readlink/getdents64/chdir/getcwd/statfs` 只在
  内存面 → SHADOW（最终归属由 `uabi` §5.2 拍板）；
- **`O_TMPFILE` 不做**：`openat` 保持 SHADOW 不变，`O_TMPFILE` 标志一律 `-EOPNOTSUPP`
  （2026-12-13 拍板，§1.2）；因此不存在「同一 nr 两个 class」的冲突；
- **xattr 整族不在 0.2**：`-ENOSYS`，不占 UABI 编号，后端不预留字段；
- 设备与 /proc 的 `read/write` 与普通文件**同一 syscall 面**，由 fops 分派；
- syscall 边界保持 Linux 形态（flag/errno/短读写/`struct stat` 布局），内核内部自造；
- 块设备 inode 的读写 `mmap` 走与普通文件**同一套 fault/回写路径**（只是背衬换成 kblk），
  不另开抓页分支。audit 探针需要的 syscall 面 = `open / fstat / lseek / read(gap) /
  mmap / munmap / close / write`；逻辑块大小出口建议走 `fstat.st_blksize`（省
  `ioctl(BLKSSZGET)`，见 §14）。

---

## 13. 风险与止损

| # | 风险 | 止损 |
|---|---|---|
| R1 | 页缓存与 mmap 两套抓页 | 发现 mmap 绕过页缓存 → 停，统一到 mapping |
| R2 | RavenFS 成为 VFS 接口的唯一证人 | 契约矩阵出现「只有 RavenFS 能实现」的格子 → 停，找 tmpfs/dev/proc 反证 |
| R3 | 净室重构变成「照抄 Linux 内部形状」 | 出现只因为「Linux 有」而存在的结构 → 停，回到外部契约 |
| R4 | swap 在 RavenFS 上递归/死锁 | 元数据 pin + swap 路径零分配 + 锁序成文；做不到就先只在 RAM-backed 文件上验证 |
| R5 | 固定元数据数组退化成 `struct page` | 稀疏场景元数据超预算 → 切对象树（对象化草案 R 条件） |
| R6 | /proc 与 kshell 两套统计 | 出现第二个数据源 → 停，收敛到一个计数器模块 |
| R7 | 设备语义撕成 syscall 分支 | 出现 `if (path)` → 停，改为 fops |
| R8 | initramfs 两条查表路径长期并存 | 设退役点；grep 到直接调用即返工 |
| R9 | 32K 槽与 4K 页映射不清 | 先 4K；32K 聚合必须写清槽内页偏移 |
| R10 | 再征服丢能力（D-5/D-6/D-16 重演） | 缺陷对照表逐条有测试，缺一条不判绿 |
| R11 | VFS 被 tmpfs 形状绑架，RavenFS 来了只能硬塞 | 冻结 core 前用 trimmed driver 过 §4 矩阵；出现「只因为 tmpfs 方便」的字段 → 停 |
| R12 | 把 boot/init 消费者也强行改 VFS | `initramfs_lookup` 退役只针对运行期；boot 期取 `/kernel.elf`、`/panic.elf`、`/raw_hampper_reasearch.cfg`、`/boot.cfg.blob` 必须留 v2 raw lookup（§7.2）。`/ksym_kernel.ksym` 不走 VFS、也不走资产：kernel `ksym_private_init()` 在 `mem_init()` 后从原始 initramfs v2 raw lookup 复制到私有 `kernel_persisit` 区间（`.bss` 私有结构），失败 fail-closed；`/boot.cfg.blob` 同样不溶解（bbs 为唯一权威），B4 后原镜像页已归还 |
| R13 | 原盘 swap 与文件页缓存两套换出路径不一致 | 共用同一对象页状态机与 rmap；差异只在「槽 → LBA / extent / kblk 页」的寻址层 |
| R14 | 大范围 mmap（audit 整盘映射）触发整盘页框/页表预分配 | 文件 mmap 必须 **稀疏 VMA + 缺页按需**；`mmap` 只登记区间，不得预填帧或整段建页表；验收看「触页数 ≪ 设备页数」 |
| R15 | kswapd 回收途中自己分配 / 递归进被回收对象 | 回收路径零分配（slot/bio buffer 预分配 pin）+ 不持页锁跨 I/O + 跳过 pin/writeback；违反即停 |
| R16 | bdev 写回与原盘 swap 同盘 alias / 锁序倒置 | 两个 kblk 窗口地址不重叠；`swap_area.lock / host.lock / 块层` 锁序先写进 `LockDiscipline.md` 再落代码 |
| R17 | 移植 audit 时把 std 容器/libc 完整带进来，等于偷偷上 1.0 | 只许 audit-rt（极小 string/vector/sort/hash/printf + arena）与本文件 8 个 syscall；不链 libc/libc++ |
| R18 | 0.2.2.5 的「建机制」被顺手做成「主动驱逐」，与 0.2.3 施压混跳 | 0.2.2.5 脏页只在 `msync/close` 回写、不启 kswapd；压力路径整体留 0.2.3 |
| R19 | dcache 与后端真相脱钩：`rename/unlink` 后缓存未失效 → 读到陈旧对象 / 幽灵路径 | 失效与后端变更同事务；正项/负项迁移、跨目录 rename、`link` 后双路径解析各有专项测试；出现第二条查找路径即停 |
| R20 | 为「先跑起来」把 `rename/link/dcache` 降级成 TODO | 0.2.0 验收清单硬性包含它们；缺一项不判绿；不许用切片表外挂「后续补」（§1.3 第 4 条） |
| R21 | tmpfs「完全体」被做成缩水版（只实现 VFS 顺手的那几行） | 以 §4 矩阵反向要求：tmpfs 每个操作都要能被 RavenFS 对应项反证；缺格标「待观察」不许进契约 |
| R22 | `O_TMPFILE` 被顺手实现，借 `openat` 的 SHADOW class 偷做分配/落盘 | 已拍板不做：一律 `-EOPNOTSUPP`；出现匿名 inode / 未链接生命周期分支即返工 |
| R23 | 「顺便加个 xattr」把砍掉的范围又拖回来 | 0.2 一律 `-ENOSYS`；出现 xattr 字段/调用即视为范围溢出，先回草案 |

---

## 14. 待拍板

**已定（2026-12-13）**

- **OOM-killer 移出 0.2，放 0.4**：依赖多进程 + RSS 记账；0.2.3 只验「压力下回收正确」，
  测试止于 swap 容量内。
- **bdev 页缓存与读写 mmap 进 0.2.2.5**：只建机制（fault/dirty/sync/evict/msync/fsync），
  不主动驱逐；压力回收留 0.2.3。旧 0.2.4 文件页缓存消解。
- **swap 第一刀（0.2.3）就以 tmpfs / `pure_mem_t` anon 页为换出对象**；第二刀（0.2.6）
  才面对 RavenFS extent。
- ~~特殊设备可 mmap 吗~~ → **块设备（bdev）允许读写 mmap**；`/dev/zero` 等字符设备仍需
  下面第 4 条单独拍。
- **不建全局 `swap_slot_table`**：换出位置编码进 `chunk.real_address`，换入沿
  `VA → binding → pages.find` 找回 chunk，I/O cookie 带 `chunk*`；全局只留 `slot_bitmap`
  （见 §10.3）。
- **回归不再一律要求「老测试必绿」**：分机制不变量（永绿）与政策取舍（可退役）两层，
  交互项与互斥项必须显式决策后再回归（见 §16 附录 A）。
- **字段/算法稳定性预言外置**：独立的 `vfs_stability_ledger_draft.md` 记「哪些稳、哪些短命、
  到期谁复核」；性质是会过期的 draft，不是契约（见 §17 附录 B）。
- **0.2.0 目标修正（2026-12-13）**：tmpfs 按**完全体**交付，`rename/unlink/rmdir/link/
  symlink/readlink` 与**全局 dcache** 均为 0.2.0 必选，不后置、不降级为 TODO。
- **协作纪律入文（2026-12-13）**：0.2 是长期硬仗，不赶进度；每个数据结构/算法先 draft 后
  代码，允许单切片多轮交互，完成判据是「理顺 + 测试绿 + 冷却」而非时间（§1.3）。
- **tmpfs「完全体」边界（2026-12-13）**：`fallocate` / `statfs` 算 **0.2.0 必选**；
  `xattr` 整族**砍掉、不在 0.2**（`-ENOSYS`）；`O_TMPFILE` **拍板不做**（`-EOPNOTSUPP`）。
  二者都不占编号、不留字段，将来另起不偷偷复活。

**仍待拍板**

1. **页缓存元数据形态**：固定 4K 数组 + 对象树（建议），还是纯对象树？
2. **swap 槽粒度**：先 4K（建议）还是沿用旧 32K？
3. **`/dev/random`** 是否进 0.2？熵源用 RDRAND/TSC 混合？
4. **字符设备可 mmap 吗**：`/dev/zero` 允许 `MAP_PRIVATE` 匿名式映射，还是统一 `-ENODEV`？
5. **RavenFS 元数据 pin 策略**：全部 pin，还是只 pin B+ 树/日志、数据页可换？
6. **/proc 最小文件集**：§9.2 是否照此冻结？
7. **kswapd 水位**：低/高水位按物理内存百分比还是固定值？
8. **swap 槽分配结构**：`slot_bitmap` + 连续段扫描（建议，够 0.2 用），还是
   类 RavenFS 的 free-runs 树（大 swapfile / 大量多页 chunk 再上）？
9. **RavenFS 只读挂载的验收边界**：0.2.4 是否只要求「根目录 + 普通文件读」，
   多级路径 / 符号链接 / `getdents64` 是否也在 0.2.4 一次验通（dcache 已在 0.2.0 落地）？
10. **逻辑块大小出口**：`fstat.st_blksize`（建议，省一个 ioctl）还是实现
    `ioctl(BLKSSZGET)`？audit 引导门 F1（`world_base_lba × lba == 4096`）依赖它。
11. **audit 移植的运行时形态**：保留 `std::string/vector/sort` 只补运行时，还是换成
    `audit-rt` 自有容器（更彻底去 std，但多改一层）？
12. **`pread`**：内核现在补，还是 audit 侧用 `lseek + read` 垫？
13. **audit 报告回传**：只走串口，还是落文件供 host 与现有 `audit` 报告逐项 diff
    （建议后者，交叉验证更硬）？
14. **页等待队列的落点**：在 `content_tree` 加一个 `bq`/wait_queue 字段（建议，per-tree
    粗粒度），还是别的粒度？`FAULTING / SWAP_IN / SWAPOUT` 的等待者都睡这里。
15. **`chunk.flags` / 新 state 落地**：按 §10.4 草案改 `src/include/ummu/chunk.h` +
    `content_tree.h`（加 wait 字段），还是先在 draft 冻结一轮？

---

## 15. 参考

- `Docs/SparrowOS_user_call/uabi_versioning_draft.md`
- `Docs/MemoryManagement/2026-12-04_对象化页面回收_draft.md`
- `Docs/MemoryManagement/content_tree_draft.md`（页元数据真值；回收候选链 / kswapd 口径）
- `Docs/MemoryManagement/swap_design_draft.md`（swap 机制独立草案：chunk 内槽编码 / 状态机 / 无反查表）
- `Docs/MemoryManagement/LRU_SWAP设计演进记录.md`（历史）
- `Docs/ravenfs/README.md`、`porting_decisions.md`、`allocator_port_wheels_draft.md`
- 外部：`../ravenfs/Docs/disk_layout_v2.0.md`、`../ravenfs/include/disk_struct_v2.0.h`
- 外部 audit 探针：`../ravenfs/audit/`（只读独立校验器，8 系统调用，可裁剪移植）
- 外部挂载模式契约：`../ravenfs/Docs/runtime_tech/01_mount_mode_contract.md`
  （mmap 后端 = 内核页缓存 offload；god 类 offload 模式的依据）
- 外部教材：`../ravenfs/Docs/linux/ravenfs-linux-ko-defects.md`
- `Docs/SparrowOS_user_call/ummu_proxy_binding_draft.md`
- `Docs/Strategy/2026-12-04_单进程单线程优先路线图_draft.md`
- `Docs/LockDiscipline.md`（锁序必须同步：swap / host / 块层）
- 代码真值（形状输入 / 复用基建）：`src/include/init/trimmed_ravenfs_driver.hpp`
  （裁剪版 RavenFS 驱动语义）、`src/include/block_device.hpp` + `src/block/`（kblk 块层，
  原盘 swap 与 bdev 页缓存后端）、`src/include/ummu/host.h`（`content_host_ops` 的
  `fault/evict/sync/truncate` 钩子）、`src/include/ummu/chunk.h`（chunk 状态 /
  `map_count` / `pin_count`）、`src/include/init/initramfs_lookup.h`（退役范围判定）

---

## 16. 附录 A · 回归分层（机制不变量 / 政策取舍）

> 2026-12-13 定：**不再写「老功能一律必须回归绿」**。0.2 世代会持续加功能（swap 的写回 /
> 换出 / 丢弃就是例子），老功能可能被新功能合法取代或互斥。回归项按「与新增的关系」分三类，
> 测试按「是不是机制不变量」分两层。

**两层测试**

| 层 | 内容 | 纪律 |
|---|---|---|
| **机制不变量** | 回收路径零分配、不持页锁跨 I/O、`pin_count>0` 不可回收、对象页状态转移合法、身份键全局唯一、**dcache 失效与后端真相一致 / rename 键迁移原子** | **永远必须绿**；改红即返工 |
| **政策取舍** | 干净页丢弃 vs 换出、压力下先回收哪类页、`msync/close` 的回写时机、swap 槽粒度 | **可被新功能替代**；替代必须显式决策并记录 |

**三类老功能**

```
独立老功能            → 必须绿，无条件
与新增有交互的老功能   → 先做交互决策（谁让谁、是否互斥），决策进 commit，再跑
被新功能取代的老功能   → 允许退役，commit 写明「哪条被哪条替代、为什么」
```

**判据**：

- 机制不变量变红 = **停工**，不接受"新功能优先"的说辞；
- 政策项变红 = 先写取舍决策，再决定「修测试」还是「退役测试」，不许悄悄删；
- 禁止用一句「老测试必绿」把政策演进误判成回归失败。

> 机制不变量散落在 §5.5 硬约束、§10.4 状态机、§12 ABI 四条；政策项集中在 §5.5 回收矩阵、
> §10.9 验收、§11 切片判绿。写新切片时先判断它属于哪层，再谈"回归"。

---

## 17. 附录 B · 稳定性台账（指针）

字段稳定性、算法稳定性、结构寿命的预言**不在本文件维护**，独立成册：

- `Docs/vfs/vfs_stability_ledger_draft.md`
- 性质：**draft-only、会过期的判断**，不是契约；一句话可覆盖。
- 用法：本文件决定「做什么、怎么切、怎么验收」；台账只回答「这条能撑多久、到期谁复核」。
- 冲突时以本文件的切片/验收口径为准；台账作仲裁参考，不作否决依据。
