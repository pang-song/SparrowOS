# RavenFS 移植 — 设计迷雾解析与决策台账

> 立此 2026-09-25。**kernel 侧移植决策的唯一落点**。
> 真值红线（同本目录 `README.md`）：RavenFS 结构 / 布局真值在独立仓 `../ravenfs/`；
> 本文只记 **kernel 侧移植的决策与缺口**，不复制 ravenfs 设计（副本必漂移）。
> 定位：把"从原型到可堪一用 fs 命令"之间的迷雾，落成**逐条可勾的决策台账**。
> 纪律：**一点一点定**——一次只定一条；定了的写死（附理由），未定的只留问题、不预答。

---

## 0. 坐标（本文在哪儿说话）

三层切分（坐标借自 `ravenfs/Docs/concept_iface_design.md` §0）：

| 层 | 内容 | 本文涉及 |
|---|---|---|
| 概念层 | 文件系统必须具备的能力 / 对象关系（平台无关） | 引用上游，不重定义 |
| 接口层 | 上帝类暴露的方法签名 + 语义 + 失败路径 | **决策对象**（补完 / 映射） |
| 平台层 | kernel：kshell 命令面 / BlockDevice / 锁 / 分配器 / KURD | **决策对象**（垫片契约） |

- **移植性质 = 环境移植**（同本目录 README）：算法已在用户态原型 `ravenfs/juvenile_god/`
  实现并测试；kernel 侧要补的是**垫片层**（I/O 后端 / 分配器 / 容器 / 去 libc·mmap）+ **命令面**。
- **v0 目标**：在 kernel 里用 `fs` 命令**操一个 RavenFS 卷**（列目录 / 建 / 写 / 读 / 删），
  作为 SparrowOS 的 **fs 验证脚手架**。
- **v0 明确不做**：路径解析 / VFS 抽象 / 从 root 挂载（留待 Linux VFS 研究透之后，另立批次）。

---

## 1. 决策台账

> 状态：**已定** = 写死；**待定** = 留问题；**阻塞** = 不定就走不动。

| # | 项 | 状态 | 决策 / 问题落点 |
|---|---|---|---|
| **D1** | **命名空间模型** | **已定** | **Windows 式盘符、不可挂载**。详见 §2。 |
| D2 | 盘符表细节（字母集 / 当前盘 / attach·detach / 卷表项字段 / 与 initfs 关系） | 待定 | §3.1 |
| D3 | `fs` 命令集与语法（含风控 / 输出面） | 待定 | §3.2 |
| K1 | I/O shim 契约（LBA / 物理连续 / MPS / MDTS / 字节粒度 RMW） | 待定·阻塞 | §3.3 |
| K2 | 错误传播断层（原型 `void read_block` ↔ kernel `KURD_t`；`RC_*`↔`KURD` 翻译边界） | 待定 | §3.3 |
| K3 | kernel 版挂载参数结构 + ctrl 位取舍 | 待定 | §3.3 |
| K4 | 缓存模式（`no_cache` / `self_reliat` 未实装 / mmap 后端） | 待定·阻塞 | §3.3 |
| K5 | 锁纪律（god 类无 inode 级锁；dmesg 后台转储并发） | 待定 | §3.3 |
| K6 | 持久化边界（`fs_sync`；不能靠析构全量 flush） | 待定 | §3.3 |
| K7 | libc / STL 剥离清单（`-ffreestanding -fno-exceptions -fno-rtti -nostdlib`） | 待定 | §3.3 |
| P1 | 起点：谁 mkfs / 实验分区从哪来（host 工具 vs kernel 内实现） | 待定 | §3.4 |
| U1–U6 | 上游未决（继承 `concept_iface_design` §5：时间戳 / 目录 nlink / rename 原子性 / readdir 游标 / …） | 待定 | §3.5 |

---

## 2. D1（已定）：Windows 式不可挂载盘符

### 2.1 决策原文

> **fs 相关命令先走 Windows 的不可挂载盘符**，作为 SparrowOS 前期 fs 验证脚手架；
> **后面把 Linux VFS 研究清楚后，再谈从 root 开始挂载。**

### 2.2 语义界定

- **卷以盘符直接寻址**：一个 RavenFS 卷 ↔ 一个盘符（形如 `X:`）。命令以**盘符为第一类参数**，
  不经过任何目录树。
- **"不可挂载"** = 该盘符**不参与任何目录挂载**：卷不挂进 `/` 或任何父目录，
  没有挂载点、没有父 inode、不产生 `..` 跨卷语义。
  （对照：Windows 盘符本就是卷的直接命名；把卷挂进 NTFS 目录树是**可选**的 mount point 机制，
  这里 v0 明确不用。）
- **驱动对象**：盘符 → kernel 内 `RavenFS_juvenile` 实例（+ 其 `BlockDevice`）的绑定。

### 2.3 为什么这样能解耦（决策理由，供审查）

1. **不碰 path / VFS**：与 `ravenfs/Docs/plan.md` 明令的"拒绝提前抽象 / VFS 边界留待 Phase 2 弑神"
   一致。v0 只需 god 类已公开的 `root_dir_*` 面，**路径层零工作量**。
2. **命令面干净**：`fs` 语法 = `盘符 + 动作 + 参数`，无歧义、无解析器。
3. **盘符表可退化**：未来接 VFS 时，卷表不过是"挂载表"的一列——
   盘符要么保留为 `vol_id`，要么被挂载点取代；**不需要重写命令面**，只加一层映射。

### 2.4 保留什么 / 牺牲什么

- **保留**：多卷并存；每卷独立生命周期（attach / detach）；命令面向宿主表达直观。
- **牺牲**：跨卷路径（无）；`.` `..` 的卷语义（无）；统一的树遍历（无）。
  以上全部**推迟到 VFS 批次**，v0 不偿。

### 2.5 待展开的子问题（进 §3.1，不含在 D1 内）

- 盘符字母集 / 大小写 / 上限；"当前盘"概念是否需要；attach/detach 与命令的对应；
  卷表项字段（盘符 → 设备 / 参数 / 实例指针 / 状态）；
  **initfs（`init_fs_t`）是否也纳入盘符表**（还是保持独立）。

---

## 3. 待裁决（逐条展开，未定，不预答）

### 3.1 D2 — 盘符表
- 字母集（只大写？`A:`–`Z:` 全开？预留？）、大小写敏感性、默认"当前盘"是否引入。
- attach / detach / 枚举 的入口与语义（attach 失败回滚；detach 前的 flush）。
- 卷表项字段：`{盘符, BlockDevice*, RavenFS_juvenile*, 挂载参数, 状态}` —— 是否加引用计数。
- 与 `init_fs_t` 的关系：共表 / 分表 / 暂不管。

### 3.2 D3 — `fs` 命令集与语法
- 候选动作：`list / format / attach / detach / ls / mkdir / rmdir / cat / echo / rm / stat / df / sync / audit`。
  —— v0 最小子集待划。
- 语法形态候选：A `fs ls X:`（盘符当参数） vs B `fs -v X: ls`（盘符当选项）。
- 风控：`command_risk_level_t` + `confirm` 回调 —— `format / rm / detach` 归属（对齐 kshell_v2 契约）。
- 输出面：走 `exec_log_slice`（一次运行一个原子输出单元）；错误码如何呈现（`RC_*` 文本化）。
- 与 `b587ed9` 新增的 `usage/detail` 帮助文本表对接（每个动作一条中文 usage）。

### 3.3 K 系列 — 环境垫片契约（kernel 侧新增）
- **K1 I/O shim（阻塞项）**：4K FS_block → LBA 换算（`lba_size_log2` 512e=9 / 4Kn=12）；
  缓冲**物理连续 + MPS 对齐**约束（`v_to_phyaddrtraslation`）；`one_time_*_limit`(MDTS) 切分；
  **字节粒度 → RMW**；bounce buffer 归属（页帧分配器）。→ 需要一层 `ravenfs_io_shim` 契约。
- **K2 错误传播**：原型 `read_block/write_block/inode_read/inode_write` 返回 **`void`**（无错误通道），
  仅 `read_buff/write_buff` 有 `RC_ERR_IO`；kernel 一切走 `KURD_t`。
  → 定"IO 失败在哪层上抛 / `RC_*`↔`KURD` 在哪层翻译 / void 接口是否改签名"。
- **K3 挂载参数**：`ravenfs_mount_device_t{int fd; is_device_direct; ...}` 是 host 味。
  → 定 kernel 版结构；`God_CTRL_WORD` 的 `MMAP_BACKEND/BLOCK_CACHE/INODE_CACHE` 位**哪些放弃**。
- **K4 缓存模式（阻塞项）**：原型 `mdata_piece` 的 `self_reliat` **未实装（ctor 直接拒绝）**，
  "直写 + 开块缓存"挂载必失败；kernel 又无 host mmap 后端。
  → 先定 v0 走 `no_cache` 直读 还是别的；否则 mount 走不通。
- **K5 锁纪律**：god 类算子无 inode 级锁（`concept_iface_design` §2 / `linux_vfs_iface_spec` §7）；
  一旦 dmesg 后台转储（`spdb_roadmap` 1.5）与 `fs` 命令并发 —— 定锁粒度。
- **K6 持久化边界**：原型只有析构全量 flush 位图；kernel 不能靠析构（panic / 断电）。
  → `fs_sync` 语义 + 触发点。
- **K7 libc/STL 剥离**：清单见 §6；已备 seam 见 §6.2。定"逐个替换 vs 写薄 shim 头"。

### 3.4 P1 — 起点（格式化与设备来源）
- 谁写盘面：host 工具 `mkfs.ravenfs`（纯 POSIX：`getopt_long`/`uuid`/`unistd`）预格式化实验分区，
  还是 kernel 内实现 mkfs（新工程）？
- 实验分区从哪来（NVMe namespace / 分区编号 / 几何对齐 ≥4K）。

### 3.5 U 系列 — 继承上游未决（实现对应命令前须冻结）
来源 `ravenfs/Docs/concept_iface_design.md` §5 / §9（上游冻结清单全空）：
- U1 时间戳**更新触发点**（D1）；U2 时间戳**字段语义** `{秒,ns}` 确认（D2）；
- **U3 目录 nlink 语义冲突**：盘上 `size+2` vs Linux `2+子目录数`（D3，旗舰不良定义）；
- U4 `dir_rename` 原子性边界（D4）；U5 symlink 长度上限（D4b）；
- U6 readdir 游标失效策略（D5）；U7 rename 预算化分裂（D6）；U8 rename 成环防护（§8）。
- 概念接口缺口 I1–I8（`dir_link`/`dir_rename`/`dir_get_parent`/`dir_enum_*`/`symlink_*`/
  `inode_getattr·setattr`/`fs_statfs`/`fs_sync`）—— **已设计、未落地**。

---

## 4. 原型自身未实现面（非决策，属"待补实现"）

逐函数对过 `ravenfs/juvenile_god/*.cpp`：以下**有声明、无实现**——

- `root_dir_readdir` / `dir_readdir` / `root_dir_readdir_interval` / `dir_readdir_interval`
  → **`fs ls` 的直接拦路虎**（连 root_dir 都列不出来）。
- `df_extentify`（声明在头，无定义）。

> 这不属"决策迷雾"，属"填坑清单"；但 `fs ls` 之前必须先补 readdir 家族。

---

## 5. 冻结清单（v0，勾满才算可堪一用）

- [ ] D2 盘符表细节
- [ ] D3 `fs` 命令集与语法 + 风控
- [ ] K1 I/O shim 契约
- [ ] K2 错误传播边界
- [ ] K3 kernel 版挂载参数 + ctrl 位取舍
- [ ] K4 缓存模式
- [ ] K5 锁纪律
- [ ] K6 `fs_sync` 边界
- [ ] K7 libc/STL 剥离
- [ ] P1 格式化 / 设备来源
- [ ] U1–U8 上游未决中 **v0 命令会触及的子集**
- [ ] （实现）readdir 家族 + `df_extentify`

---

## 6. 附：环境垫片现状（事实，非决策）

### 6.1 原型对外依赖（须剥离）
`<vector> <list> <algorithm> <atomic> <mutex> <shared_mutex> <chrono>/<ctime>`
`<cstdio> <cstring> <cstdlib> <new>` + POSIX `mmap/munmap/msync/pread/pwrite/fcntl/unistd/aligned_alloc`。

### 6.2 kernel 已备 seam / 约束
- 编译：`-ffreestanding -fno-exceptions -fno-rtti -nostdlib`，C++23，`-mcmodel=large`。
- 分配：全局 `operator new/delete` → `kpoolmemmgr`（`src/memory/out_surfaces.cpp`）
  → `std::vector/list` 理论可用。
- 锁：`<mutex>/<shared_mutex>` **必须**换 kernel `src/include/util/lock.h`
  （ravenfs 仓 `include/util/lock.h` 已是"去掉 cli/sti 的用户态版"，移植缝早已留好）。
- 块后端：`BlockDevice`（`src/include/block_device.h`）`ops.read/write(sector,count,buf,flags)`；
  NVMe 实现 `NVMe_Controller::read/write`（`io_rwc.cpp`）—— **物理连续 + MPS 对齐**、走 `KURD_t`。
- 命令面：`kshell_v2`（`src/include/shell/kshell_v2.h`）——静态命令表 / 红黑树 / 风控 / `exec_log_slice`。
- kernel 既有 fs：`init_fs_t`（initramfs，block-group 布局，自有 `CreateFile/OpenFile/ReadFile`）——
  与 RavenFS **两套模型，暂无 VFS 抽象层**（见 §3.1 末尾）。

---

## 变更记录

| 日期 | 变更 |
|---|---|
| 2026-09-25 | 立文；定 **D1 = Windows 式不可挂载盘符**（v0 脚手架）；其余列待定。 |
