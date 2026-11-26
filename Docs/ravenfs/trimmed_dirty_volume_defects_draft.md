# 脏卷 / 碎片卷兼容缺陷清单（实验前发现）

> 状态：**draft**（2026-11-15 立）
> 发现场合：rfs_trimmed 用户态「模拟全量内存转储」压测的**前置环境搭建**
> 结论性质：**实验尚未完成，下列缺陷在转储写入之前就已暴露**；现场已暂停
> 设计方口径（2026-11-15）：这些是**缺陷 / 能力升级**，不是测试花招；
> rfs_trimmed 必须硬性兼容 `/mnt/huge_data` 这类真实脏卷和未来更极端的场景。

---

## 0. 一句话结论

| # | 域 | 缺陷 | 后果 |
|---|---|---|---|
| **D1** | `rfs_admin` | 递归注入（`cpin`）一次挂载完成；删除只能一条路径一次挂载，无批量入口 | 删 48,570 个文件 = 48,570 次挂载，实测 **18 分 55 秒** |
| **D2** | `ravenfs` god / `rfs_admin` | 删除后 dentry B+tree **不收缩**（子目录尤甚）：根内部节点只剩 1 孩子 | audit 直接 `btree_bad=1`，基线不干净 |
| **D3** | `rfs_trimmed` | inode 数据面映射树硬限 4096 条 extent | 真实脏卷（4,949 条）**挂载失败 `RC_ERR_STATE`** |
| **D4** | `rfs_trimmed` | `data_start_` 把可分配区钉在物理尾部（fr 区尾 + inode 平面物理上界） | 卷上 9.4 GiB 空闲，驱动只认 **16.2 MiB** |
| **D5** | `rfs_trimmed` | inode 写穿 + fr/块位图只在 `meta_sync` 落盘 → 掉电后盘上仍把活 inode/块标空闲 | 下次挂载再分配会覆盖活 inode（实测踩坏 `sparrowOS_logs/`） |

D1/D2 属于 **rfs_admin / god**；D3/D4 属于 **trimmed 驱动**。四者都必须在
“脏卷压测”继续之前修掉，否则测试跑的不是数据面，而是挂载闸门。

---

## 1. 测试夹具与已完成的准备工作（供复现）

| 项 | 值 |
|---|---|
| 镜像 | `/mnt/huge_data/rfs_stress/frag.img`，20 GiB，RavenFS v2.0，4Kn |
| mkfs | `ravenfs/mkfs/mkfs.ravenfs -f frag.img` |
| 灌入 | `rfs_admin frag.img cpin "/mnt/huge_data/GTAV Source" /dirty/gtav` |
| 灌入规模 | 138,772 个文件 / 17.9 GB，**28.0 秒**（一次挂载，~4,955 文件/s） |
| 随机删除 | 48,570 个文件（35%），释放 6.50 GiB，**18 分 55 秒** |
| 剩余空闲 | 2,476,412 块 = 9.447 GiB |
| 空闲 run | **31,544 个**，平均 78.5 块（314 KiB） |
| 最大 run | 745,561 块 = 2.844 GiB（未用过的物理尾） |

删除前后 `df`：

```
cpin 后 : free=745,502  blocks  used=4,497,377  used_ratio=85.78%
删 35%  : free=2,476,412 blocks  used=2,766,467  used_ratio=52.77%
```

> 夹具本身没问题；问题都出在“删除”和“脏卷挂载”两条路径上。

---

## 2. D1 —— `rfs_admin` 删除没有批量能力（能力集不对称）

### 2.1 现象

同一挂载生命周期内，注入可以递归，删除不行：

| 命令 | 递归 | 一次进程挂载数 |
|---|---|---|
| `cpin <hostdir> <fspath>` | ✅ 整棵树 | **1** |
| `rm <path>` / `rm -r <dir>` | 目录可递归，但只收**一个**顶层路径 | **1 次 / 每路径** |

证据（`tools/rfs_admin/rfs_admin.cpp`）：

```cpp
// L2252  cmd_rm：只允许一个 path
} else if (path.empty()) {
    path = a;
} else {
    errf("rm: 多余参数 %s", a.c_str());   // 第二个路径直接拒绝
    return 2;
}
```

`main()` 一次只派发一条命令（L2959 起），没有 batch / stdin 入口。

### 2.2 代价（实测）

| 操作 | 调用次数 | 耗时 | 单位成本 |
|---|---|---|---|
| `cpin` 138,772 文件 | 1 | 28.0 s | — |
| `rm` 48,570 文件 | 48,570 | **18 min 55 s** | ~23 ms/文件 |

每次 `rm` 的固定成本 = 读 SB + 位图流式自检 + inode 数据面装载（4,987 片）
+ fr 快照装载（48,571 条）+ 退出时 sync / fr 回写 / SB 生命周期戳 / flush。
**重复挂载占了总时间的 99% 以上。**

### 2.3 修复建议

给 `rfs_admin` 加批量删除入口，复用现有单条删除的查找 / 权限 / 递归逻辑：

```bash
rfs_admin img rm --batch <path-list-file>
rfs_admin img rm --stdin            # 每行一个 path
rfs_admin img rm --batch list -r    # 每行可指向目录，按 -r 递归
```

契约建议：

- **一次挂载**内循环删除；挂载/卸载仍由 `main()` 现有路径负责，不新增锁协议；
- 逐条应用与 `rm` 完全相同的路径校验（拒绝 `/`、拒绝 `..`）；
- 失败策略显式：默认 `continue`（记录失败路径与 `RC_*`），`--fail-fast` 可选；
- 进度：每 N 条（默认 1000）往 stderr 打一行（本次事故的直接教训）；
- 退出码：0 = 全部成功；1 = 有失败条目；2 = 用法/挂载失败；
- 顺序保证：文件清单可以乱序；工具内部按路径排序或直接按给定顺序执行，
  但**不得**因父目录先删而把子条目误报为失败（父目录 `-r` 删除后，
  后续子路径按 `NOT_FOUND` 静默跳过即可）。

### 2.4 验收

- 同一份 48,570 条清单：批量删除耗时 **≤ 10 秒**（目标：秒级）；
- 删除结果与逐条删除**逐 inode 等价**（`audit` 前后 bad 集合一致，`df` 一致）；
- 中断（Ctrl-C）后镜像仍可挂载、audit 无新增 bad。

### 2.5 修复状态（2026-11-15，待冷却）

`tools/rfs_admin/rfs_admin.cpp` 已实现批量/递归删除入口，单条 `rm` 与批量共用
同一 `rm_one()`（路径校验 / 权限 / 递归逻辑不分叉）：

| 接口 | 说明 |
|---|---|
| `rm --batch <list>` / `rm --batch=<list>` | 每行一个路径；一次挂载内循环 |
| `rm --stdin` | 清单来自 stdin |
| `-r` / `-R` / `--recursive` | 清单条目可指向目录，按目录整棵删除 |
| `--shred` | 与单条 `rm` 同一语义 |
| `--fail-fast` | 首个失败即停；默认 `continue` |
| `--progress N` | 每 N 条打一行 stderr（默认 1000，0=关闭） |

- 失败条目逐条打印 `path: RC_*`；退出码 `0/1/2`（全部成功/有失败或被中断/
  用法或挂载失败）。
- 父目录先删：后续子路径按 `NOT_FOUND` **静默跳过**并计入 `skipped`
  （通过“已整棵删除目录”前缀集合判定，不吞真实的拼写错误）。
- **Ctrl-C 安全**：批量模式安装 SIGINT/SIGTERM 处理器，只置标志，循环在
  条目边界退出，`main()` 正常 `close_fs()` 提交位图/fr/SB；`rm_recursive`
  也检查同一标志，避免整棵递归期间无法中断。

实测（本机，128 MiB / 1 GiB 卷）：

| 场景 | 结果 |
|---|---|
| 400 文件：逐条 `rm` | 0.638 s（400 次挂载） |
| 400 文件：`rm --batch` | **0.003 s** |
| 10,000 文件：`rm --batch` | **0.015 s**，audit PASS |
| 批量 vs 逐条（300×128 KiB） | `ls -lR` / `df` / `audit` **逐字节一致** |
| 4,000 文件 shred 中途 SIGINT | 已删 775 条后优雅退出，重挂载 audit **bad=0** |

回归脚本：`tools/rfs_admin/selftest_batch_rm.sh <build_dir>`（23 项 PASS，
覆盖等价性、父先删跳过、fail-fast/continue/用法错误、SIGINT 提交）。

> 接口形态按 §2.3 的 `--batch` / `--stdin` **两者都提供**，待设计方拍板
> （§7 第 1 条）后再决定是否收窄。

---

## 3. D2 —— 删除后 dentry B+tree 不收缩（子目录）

### 3.1 现象

在**只有 `rfs_admin` 删除**、trimmed 尚未参与的镜像上，`audit` 已经报错：

```
[AUDIT][BAD] tree=dentry inum=303 blk=3962 根内部仅 1 孩子（待收缩）
[AUDIT][SUM] ... btree_bad=1 ...
[AUDIT] VERDICT: FAIL
```

时间线（128 MiB 小卷复现，`t3.img`）：

| 步骤 | audit |
|---|---|
| mkfs | PASS |
| `cpin` 500 文件 / 2 个子目录 | `total_bad=0` PASS |
| 随机 `rm` 260 个文件 | **`btree_bad=1`** FAIL |
| （trimmed 未介入） | 同上 |

### 3.2 根因

`dir_rm_dentry()` 的收尾调用用错了根：

```cpp
// juvenile_god/root_dir.cpp:372
/* 阶段二收尾：合并路径可能留下“根内部节点 entry_count==1”
 * 的残留形态（根不置 need_balance），统一收缩。 */
try_root_shrink(root_dentry_blk);
```

`root_dentry_blk` 是**类成员**，含义是 *根目录（inode 0）* 的 dentry 树根
（`ravenfs_juvenile.cpp:594` 挂载时赋值）；而 `dir_rm_dentry(inode_idx, ...)`
删除的是 **`inode_idx` 这棵子目录树**。正确的根是函数里已经取到的局部量
`dentry_root_idx`。

连带缺陷：`dentry_root_shrink()`（`juvenile_god/dentry_balance.cpp:401`）
无条件执行 `root_dentry_blk = child_blk;`。当它被用于子目录（`inode_idx != 0`）
时，会把“根目录”的内存缓存指向子目录的新根 —— 后续对根目录的操作会读错树。

### 3.3 修复建议

1. `root_dir.cpp:372` → `try_root_shrink(dentry_root_idx);`
2. `dentry_root_shrink()` 只在 `root_inode_idx == RFS_ROOT_INODE_IDX` 时更新
   类成员 `root_dentry_blk`；其余情况只写目标 inode 的 `data_root`。
3. 顺带审计其它“只对根目录成立”的成员缓存（`root_dentry_blk` 的写入点：
   `dentry_split.cpp:356`、`dentry_balance.cpp:401`），确认都带 inode 判定。

### 3.4 验收

- 同一份随机删除清单：`audit --verbose` **`btree_bad=0`**；
- 对子目录树构造“根内部 2 孩子 → 删到 1 孩子”的定向用例，删除后立即 audit；
- 收缩后根目录自身仍可正常 `ls` / `lookup`（验证成员缓存未被污染）；
- 删除 → 重挂载 → audit 仍为 0。

### 3.5 修复状态（2026-11-15，待冷却）

根因已按 §3.3 修正：

| 位置 | 修正 |
|---|---|
| `juvenile_god/root_dir.cpp` | 收尾收缩改用局部量 `dentry_root_idx`（被删目录自己的树根） |
| `juvenile_god/dentry_balance.cpp` | `dentry_root_shrink` 仅当 `root_inode_idx == RFS_ROOT_INODE_IDX` 时写 `root_dentry_blk` |
| `juvenile_god/dentry_split.cpp` | `dentry_new_root_inner` 同上（§3.3 第 3 条顺带审计结果） |

回归：`tests/test_root_dir_delete.cpp` 新增 **Phase 2D**（子目录 500 条 →
乱序删 400 → 根不得残留“内部仅 1 孩子” → 删空收缩为根叶 → audit 全净 →
重挂载）。offload / nocache / selfreliat 三后端 PASS；旧代码在该用例
`btree_bad=1` 定向失败。`frag.img` 全量清单复验待设计方安排。

---

## 4. D3 —— trimmed：inode 数据面映射树硬限 4096 条

### 4.1 现象

`frag.img` 上 trimmed 挂载直接失败：

```
ravenfs: iplane tree too many extents (>4096) pieces=4987
space: 失败 res=12        # RC_ERR_STATE
```

### 4.2 根因

`src/init/ravenfs/rfs_iplane.cpp`（HEAD）：

```cpp
if (n_ >= 4096) return RC_ERR_STATE;   /* 规模防御（O(n²) 物理重叠校验） */
```

- 真实 god 卷的 inode 平面会随文件数增长，并在**与数据写入交错**的情况下
  一块块扩容；`cpin` 138,772 个文件后得到 `pieces=4987`，映射树 **4,949 条
  extent**（几乎一片一段）。
- 该卷完全合法：`sbinfo` magic/crc/fr 全 OK，`inode_data_ctl=tree base=119496`。
- 限制的动机是后面的 O(n²) 物理重叠校验；但 4096 这个数是按 1024 inode
  （32 片）卷拍的，不是盘面契约。

### 4.3 实测

| 改动 | 结果 |
|---|---|
| 原样 | 挂载失败，`RC_ERR_STATE` |
| 上限 4096 → 1M | 挂载成功：`inode data plane mode=tree extents=4949 pieces=4987`，**挂载耗时 3.0 秒**（含 4,949² ≈ 1,200 万次重叠比较） |

结论：**4096 不是正确性边界，只是性能边界**；而 O(n²) 使性能边界被误当成
正确性边界。

### 4.4 修复建议

1. 上限按盘面规模给：至少 `total_blocks / 2`（每个 extent 最少 2 块），
   或明确的工程上限（如 `1 << 20`）+ 失败日志；
2. 物理重叠校验改为 **按 phys 排序后线性扫描**，复杂度 O(n log n)；
   避免 `1M²` 的 O(n²) 陷阱（排序可用堆分配 + 自写 heapsort，保持内核侧
   无 STL 依赖）；
3. 保留“逻辑稠密 / 偶对齐 / 长度偶 / 物理不越位图区”的逐条校验。

### 4.5 验收

- `pieces=4987` 的 `frag.img` 挂载成功，耗时 ≤ 100 ms（无 O(n²)）；
- 构造 `pieces=1M` 的合成映射（宿主单测）不炸栈/不超时；
- 原有 W7.5 用例（direct/tree 两态、fr grow）全回归；
- 损坏样本（洞、乱序、越界、奇长度、奇物理）仍逐项拒绝。

---

## 5. D4 —— trimmed：`data_start_` 把可分配区钉在物理尾部

### 5.1 现象

`frag.img` 上挂载成功后，trimmed 自己报告的可分配区：

```
geom total=5242879 bm=[5242719,5242879) data_start=5235398 data_end=5242719
space: free=4146 blocks (16.2 MiB) largest_run=4130 blocks (16.1 MiB)
```

而卷面真实空闲（`rfs_admin df`）：**2,476,412 块 = 9.447 GiB**。
**99.8% 的空闲空间被驱动单方面弃用。**

### 5.2 根因（两处叠加）

`src/init/ravenfs/rfs_alloc.cpp`（HEAD L59–63）：

```cpp
const uint64_t floor = (m->g.inode_plane_end != 0) ? m->g.inode_plane_end : 1;
uint64_t ds = floor;
const uint64_t fr_end = m->fr_alloc_.region_base() + m->fr_alloc_.region_blocks();
if (fr_end > ds) ds = fr_end;                /* 当前 fr 区：扫描起点保守上界 */
if (ds < m->g.root_dentry_blk + 2) ds = m->g.root_dentry_blk + 2;
```

1. **fr 快照区**：`fr_end` 被计入扫描起点。fr 区是可搬迁元数据（每次容量变化
   都可能换区），把它钉进 `data_start_` 后，它下面的空闲块永远扫不到。
   代码上方的注释本身写着“fr 快照区不再计入 / 不能永久钉死”，**注释与实现相反**。
2. **inode 平面物理上界**：`g.inode_plane_end` 是
   `max(phys + length)`（`rfs_internal.h:46`）。tree 态 inode 平面的映射块
   散落全盘时，这个“物理上界”会落在**接近盘尾**的位置 —— 本例 5,235,398。
   于是整块数据区 [66, 5,235,398) 全部变成“不可分配”。

### 5.3 复现与量化

| 镜像 | 卷面空闲 | trimmed 认为可分配 | 备注 |
|---|---|---|---|
| `frag.img` 20 GiB（tree 平面） | 9.447 GiB | **16.2 MiB** | 上面两处叠加 |
| `t2.img` 128 MiB（direct 平面，fr 区在 26,972） | 108.9 MiB | **14.4 MiB** | 仅 fr 区问题 |
| `t2.img` 写完 10 MiB 后 | 108.9 MiB | **4.4 MiB** | 之后无法再分配 |
| `t2.img` 去掉 fr 项后（实验补丁） | 108.9 MiB | **108.9 MiB** | 80 MiB 转储 PASS、hash 对拍一致 |
| `frag.img` 去掉 fr 项后（实验补丁） | 9.447 GiB | 仍只有 16.2 MiB | 第二处（inode 平面物理上界）未修 |

### 5.4 修复方向（建议：位图权威）

盘面位图是块归属的**唯一权威**：inode 平面片、fr 快照区、dentry 节点在分配时
都已被 `mark_range(used)` 点亮，分配器本来就不会二次发放。因此：

- `meta_floor_` 只保护**不可搬迁**的最底层结构（根 dentry：`root_dentry_blk + 2`；
  必要时含 0 块 SB 区），不再使用 `inode_plane_end`；
- `data_start_ = meta_floor_`；**不计入** fr 区，也不计入 inode 平面物理上界；
- `fr_alloc_` 的换区/回收继续依赖位图与既有 `free_run` 纪律；
- 保留 `free_run` / `occupy_tail` 的 `>= meta_floor_` 防呆。

> **拍板更新（2026-11-18，§7 第 3 条）**：`meta_floor_` 最终取值进一步收窄为
> **`1`（只保块 0 SB 区）**——上面初版保留的 `root_dentry + 2` 被宿主自测证伪：
> 根树增长/建新根会搬家（w3 建新根到 7078、w75 1024 文件后到 74），重挂载后
> 地址 floor 跳到中高地址，位图明明空闲、best-fit 落下去却被守卫按「位图漏标」
> 打成 `RC_ERR_STATE`（整个分配器瘫痪，w3c/w75 全套级联失败）。根 dentry 的块
> 改由下面安全验收第 1b 条接管。

必须同时加的**安全验收**（防止把“位图漏标”变成踩元数据）：

1. 挂载时断言 inode 平面每条 extent 的物理块在位图中**均为 used**；
1b. 挂载时断言**根 dentry 叶（`root_dentry_blk` 起 2 块）在位图中均为 used**
   （接替被拍掉的地址 floor 保护，2026-11-18 追加）；
2. 挂载时断言 fr 快照区当前占用的块**均为 used**；
3. `audit` 的 `unprot` / `leak` 在脏卷上保持 0；
4. 写满测试：分配到大文件后 `free_blocks` 单调递减、无块二次发放
   （用文件内容 hash + audit 双重验证）。

### 5.5 验收

- `frag.img`：`space` 报告的 `free_blocks` 与 `rfs_admin df` 一致（±位图/元数据块）；
- 8 GiB 模拟转储在 3 万个小洞上完成：`largest_run` 2.844 GiB，
  extent 数应为千级；写入后 `audit` 无新增 bad；
- 回归：W2/W5/W6/W7.5 宿主套件、64 MiB 单窗卷、`m1/m2` 黑盒全 PASS；
- 失败路径：卷真满时仍返回 `RC_ERR_NO_BLOCK`，且不越界写位图区/结构区。

---

## 5A. D5 —— 掉电后 fr / 块位图落后 → 二次分配覆盖活元数据（2026-11-26 修复）

### 5A.1 现象

kernel 日志卷（`rfs_trimmed`）在第二次启动时自动挂载失败：

```
log status: state=IO_ERROR reason=file_open detail=STATE
```

用 audit 看同一份卷：

```
[AUDIT][UNPROT_INO] inode 1 可达但位图未亮
[AUDIT][UNPROT_INO] inode 2 可达但位图未亮
[AUDIT][UNPROT_BLK] 块区间 [68, +2) 没有被保护
```

`fr` 快照仍是 `base=1 len=1023`（inode 1..1023 全空闲），但
`/sparrowOS_logs`（ino 1，DIR）与其中的日志文件（ino 2）都还在。

### 5A.2 根因

- inode 写入（`inode_write` → `write_piece_dma`）是**即时写穿**；
- inode 空闲集（fr）与块位图只在 `meta_sync()`（`log flush` / `reset` /
  umount）落盘；
- 掉电/强杀 → 盘面 fr 仍把本会话分配的 inode 标空闲。下一次挂载的
  `dentry_create` 走 `alloc_inode` 拿到 **ino 1（目录本身）**，把目录 inode
  覆盖成 REGULAR（目录的 size++ 也写进这个错 inode，于是 size=1）；
  `open_log_file` 看到 size=1 触发换 salt 重试，第二次 `resolve_dir` 发现
  ino 1 已不是目录 → `RC_ERR_STATE`。
- 同一根因也适用于**块位图**：崩溃会话分配的 dentry 节点块（上例块 68）
  在盘面仍标空闲，恢复后新建文件的数据块分配会把它踩掉。

复现要点：任一次 `--log-dev` 跑完直接 kill QEMU（没有 `reset`），把这次
overlay 转成 raw 再挂载一次即可稳定复现。

### 5A.3 修复（设计方 2026-11-26 拍板：挂载时按可达集重建 fr）

- `mount::write_lifecycle(true)` 在墙钟判断之前记录
  `unclean_prev_ = max(latest_mount, latest_syn) > latest_umount`；
- kernel 日志卷挂载后调 `ravenfs_entity_t::recover_dirty_inode_free_set()`：
  - `dentry_for_each_entry()` DFS 全部目录树（不解析名字，长名目录也能走），
    同时用 `mount::blk_mark_used()` 把每个 dentry 节点块重新钉成 used；
  - `fr_allocator::rebuild_from_used()` 以可达 inode 位图重建空闲区间；
  - `fr_allocator::sync()` **原地**重写快照 + 位图 + SB。
- **不分配任何新块**：空闲区间装不进旧快照区（需要换区）→
  `RC_ERR_NOT_SUPPORTED`，拒绝挂载，交宿主重建；绝不在掉电后的旧位图上换区。
- init / panic 不调用：panic 现场不做全树遍历（R6 语义不变）。

### 5A.4 边界与残留风险

- 恢复只保证**命名空间结构**（目录树、inode）不被覆盖；旧日志文件的**数据块**
  仍可能被新分配复用（设计已接受"崩溃后数据可能被覆盖"）。结构面
  `btree_bad/inode_bad` 在恢复后保持 0。
- 每次非正常结束后的**下一跳**都会再做一次恢复；被 kill 的那次会话最后创建的
  文件 inode 仍会短暂出现在"可达 ∧ fr 空闲"集合里（下次挂载修复）。
- 超大卷（> 8M inode）、目录树 > 20000 节点、目录嵌套 > 64 层：拒绝恢复
  （`RC_ERR_NOT_SUPPORTED`），由宿主 fsck / 重建处理。
- 块位图仍需在下次 `meta_sync` 时落盘；恢复过程本身已把 dentry 节点块写进
  常驻位图并随 `sync()` 落盘。

### 5A.5 验收

- 第一跳（干净卷）：挂载 READY，日志文件正常；
- 第二跳（上一跳被 kill，unclean）：`state=READY`，目录树 `btree_bad=0`，
  历史日志文件仍在；
- 连续多次 kill → 重启：每跳 READY，目录树结构不退化（inode 号单调增长）；
- 宿主回归：`ravenfs_trimmed_selftest <fresh64MiB.img> w75` PASS。

---

## 6. 实验现场状态（暂停）

| 项 | 状态 |
|---|---|
| 脏卷夹具 | ✅ 已就绪（`/mnt/huge_data/rfs_stress/frag.img`，24 GB 目录） |
| 转储写入 | ⛔ 未执行（被 D3 + D4 挡住） |
| audit 基线 | ⚠️ 有 D2 造成的 `btree_bad=1`（删除路径，非 trimmed） |
| 工作区实验补丁 | 未提交：`rfs_alloc.cpp`（去 fr 项）、`rfs_iplane.cpp`（上限 1M + 诊断日志）、`src/tests/ravenfs_trimmed_selftest.cpp`（`memdump` / `space` 模式） |

实验补丁只用于取证，**不作为修复提交**；正式修复按本文 D1–D4 的验收重做。

---

## 7. 待设计方拍板

1. D1 批量删除的接口形态：`--batch <file>` / `--stdin` / 两者都要？
2. D2 修复是否只改 `root_dir.cpp` + `dentry_root_shrink` 两处，还是顺带清理
   `root_dentry_blk` 成员缓存的全部写入点？
3. D4 的 `meta_floor_` 最终取值：~~仅 `root_dentry_blk + 2`，还是保留一个
   “低地址保护区”（例如前 1 MiB）？~~ **已拍板（2026-11-18）：取 `1`（只保
   块 0 SB 区）**，根 dentry 改入 §5.4 断言第 3 条——两个候选都会钉地址，
   而根会搬家（见 §5.4 拍板更新）。**✅ 关闭**
4. D3 的工程上限取值与是否引入排序（影响内核侧堆与代码量）。

---

## 8. 复现命令（最小集）

```bash
R=/home/PS/PS_git/OS_pj_uefi/ravenfs
A=$R/build_v20/tools/rfs_admin/rfs_admin

# D2：删除后树不收缩
truncate -s 128M /tmp/t.img && $R/mkfs/mkfs.ravenfs -f /tmp/t.img
$A /tmp/t.img cpin /path/to/tree /dirty
$A /tmp/t.img audit            # PASS
while read -r p; do $A /tmp/t.img rm "/dirty$p"; done < file-list
$A /tmp/t.img audit --verbose  # [AUDIT][BAD] ... 根内部仅 1 孩子（待收缩）

# D3/D4：trimmed 挂载脏卷（宿主构建：逐个列出 .cpp，勿带 rfs_platform_init.cpp）
g++ -std=c++23 -DUSER_MODE -O2 -I kernel/src/include -I $R/include \
    kernel/src/tests/ravenfs_trimmed_selftest.cpp \
    kernel/src/init/ravenfs/rfs_io.cpp \
    kernel/src/init/ravenfs/rfs_mount.cpp \
    kernel/src/init/ravenfs/rfs_alloc.cpp \
    kernel/src/init/ravenfs/rfs_iplane.cpp \
    kernel/src/init/ravenfs/rfs_dentry.cpp \
    kernel/src/init/ravenfs/rfs_nameplane.cpp \
    kernel/src/init/ravenfs/rfs_file.cpp \
    kernel/src/init/ravenfs/rfs_extent.cpp \
    kernel/src/init/ravenfs/entity.cpp \
    kernel/src/utils/crc32.cpp \
    -o /tmp/rfs_selftest
/tmp/rfs_selftest /mnt/huge_data/rfs_stress/frag.img space
```
