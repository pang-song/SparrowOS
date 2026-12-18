# H1 — 解 proxy 重构（de-proxy）迁移草案

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 草案 — 2026-12-12。**这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，设计方一句话即可覆盖。
> 决策上下文进 git log；本文件只写「H1 做什么、怎么拆、怎么验收、守住哪些不变量」。
>
> **定位**：H1 是 `content_tree_draft.md` §10 迁移第 1 步的独立施工文档，也是
> `vfs_0_2_draft.md` 的 **0.2.0 之前的必要前体**。它**不改 UABI 版本号**——
> `mem_access_proxy_t` 是内核内部形状，用户完全看不见（见 `uabi_versioning_draft.md`
> §0/§9：「内部里程碑不动版本号」）。
>
> **锚点**：`H1`（Host step 1）。后续迁移步沿用代号 `H2 / H3 / H4 / H5`，与
> `content_tree_draft.md` §10 的第 1–5 步一一对应。人机协作只说「现在在 H1-a/b/c」即可。
>
> **引用**：
> - `Docs/MemoryManagement/content_tree_draft.md`（content host / content_tree / chunk 的目标态；
>   本文件是它迁移第 1 步的展开）
> - `Docs/vfs/vfs_0_2_draft.md`（0.2 世代路线图；H1 是 0.2.0 之前的前体）
> - `Docs/SparrowOS_user_call/uabi_versioning_draft.md`（UABI 号与内部代际的分离口径）
> - `Docs/SparrowOS_user_call/ummu_proxy_binding_draft.md`（proxy / binding 的现存模型）
> - `Docs/LockDiscipline.md`（锁序 / 锁分法，H1 新增锁必须同步）

---

## 0. 一句话

> **把 `mem_access_proxy_t` 这层中间壳整体抽掉：`ummu_interval_t` 的子窗口 binding 直接指向
> `content_host_t`；页元数据搬进 `content_tree`；H1 只落一个后端 `pure_mem_t`；
> 对用户可见行为零变化。**

它的验收判据不是「新功能跑通」，而是「**旧功能一模一样**」：0.0 / 0.1 世代全部用户态
测试程序（AVX-512 那个除外）逐项回归通过。

---

## 1. 背景与定位

### 1.1 现状（H1 之前）

```
ummu_interval_t ──bindings──> proxy_node_t ──proxy──> mem_access_proxy_t
                                                        ├── flags (ANON / FILE)
                                                        ├── window_size / blob_pbase / copy_*
                                                        ├── pages  (RBTree<in_window_chunk>)
                                                        ├── rmap   (反查链)
                                                        └── lock
```

- `mem_access_proxy_t` 是「映射对象 ≈ vm_object / address_space」：既当背衬身份，又当页持有者，
  还管共享/反查。语义被反复稀释（正是 `content_tree_draft.md` §1.1 要退役 `vm_object` 的原因）。
- 物理页记账在 `page_frame_state_mgr`；但「这页属于谁」散落在 proxy 里，没有单一真值结构。
- `proxy_pool_t` 是全局**固定容量 FPA 槽池**（`UMMU_PROXY_POOL_CAPACITY = 16384`）。
  kemalloc 落地后，这个「定容池 + 池耗尽」问题由通用分配器接管（`content_tree_draft.md` §4）。

### 1.2 目标（H1 之后）

```
ummu_interval_t ──bindings──> binding ──host──> content_host_t
                                                   ├── tree ──> content_tree
                                                   │              ├── pages (page_index_t)
                                                   │              ├── nr_chunks / klass
                                                   │              ├── host 反指
                                                   │              └── lock
                                                   ├── rmap    (反查链)
                                                   ├── refcount / klass / ops
                                                   └── lock
                                       pure_mem_t = content_host_t（内嵌）+ H1 桥接字段
```

- 一个 `content_tree` 恰好一个 host，一个 host 恰好一棵树（`content_tree_draft.md` C2）。
- **页元数据真值 = `content_tree`**；物理帧账本仍在 `page_frame_state_mgr`。
- `content_host_ops->fault(off, out)` **只产 chunk**；装 PTE / `map_count++` / 登记 rmap / TLB
  仍归 UMMU / #PF（C11）。
- H1 只实现 `pure_mem_t` 一个后端；`Inode` / `private_file_t` / `block` 留到 0.2 及之后。

### 1.3 为什么是「H1」而不是一个 UABI 版本

- `vfs_0_2_draft.md` 的 0.2.0 需要 `content_tree + host` 作为页缓存地基；H1 先把这层地基
  在**没有任何 VFS**的前提下单独落稳。
- 它不新增调用、不改 class、不改 errno、不改结构体布局 → **不占 UABI 号**（`uabi_versioning_draft.md`
  §0 / §9）。0.1 的版本号烂账不去补，0.2.0 也不背一个「其实没有 VFS 的 pre」的锅。
- 命名沿用内部迁移跳 `H1`，与 `content_tree_draft.md` §10 第 1 步对齐。

---

## 2. 范围

### 2.1 做（In scope）

| # | 内容 |
|---|---|
| 1 | 抽离 `mem_access_proxy_t`：binding 直连 `content_host_t`；删除 `proxy_pool_t` 定容槽池 |
| 2 | 落地 `content_tree`：`pages` 真值 + `host` 反指 + 全局存活链注册表（供将来 kswapd 遍历） |
| 3 | 落地 `content_host_t` + `content_host_ops`（H1 只用 `fault`，其它为空桩） |
| 4 | 落地 `pure_mem_t` 唯一后端：三种纯内存模式（IMAGE / SEED / ZERO，见 §4） |
| 5 | uelf 装载改用「每 PT_LOAD ≤ 2 个 pure_mem_t」表达（映射数学不变，见 §4） |
| 6 | 同步 `Docs/LockDiscipline.md`（新增注册表锁、tree 锁语义变更） |

### 2.2 不做（Out of scope，明确留给后续）

| 不做 | 去向 |
|---|---|
| `Inode` / `private_file_t` / `block` host | 0.2（随 VFS / 页缓存） |
| `evict` / `sync` / `truncate` 的真实实现 | 0.2.x（swap / 回写） |
| kswapd 实际遍历与回收 | 0.2.6+ |
| `chunk` 基数树换装（`page_index_t` 内部） | `H4`（vfs 0.2.2 稳定后） |
| CoW / fork 懒共享 | 0.4 |
| 页缓存（文件 inode 背衬） | 0.2 |
| 改 uelf 装载的映射数学（delta / congruence / 文件-碎屑-匿名切分公式） | **永不做**：H1 只换容器，不换算法 |

---

## 3. 三小跳拆分（H1-a / H1-b / H1-c）

> 原则：**数据层切换是原子的，提交层不是**。`content_tree` 是单一真值（C1），
> 所以**禁止新旧双写**（shadow double-write 立刻变成两份真值）。能做的只有：
> 「结构先立（机械搬运 / 无行为变化）」→「机器先跑（新结构被全部回归压过）」→
> 「边界翻转（一击，删旧壳）」。每一跳都必须**可编译 + 过 TCG + 回归全绿**（宪法 §7.4）。

### 3.1 H1-a —「抽树」

**目标**：把页元数据从 proxy 里机械抽出成 `content_tree`，行为零变。

- 新增 `content_tree`（`pages` + `nr_chunks` + `klass` + `host` 反指 + `lock`）。
  结构来源 = 现在 `mem_access_proxy_t::pages`（`RBTree<chunk>`）与 `::lock`。
  `rmap` 暂留在 host 侧（H1-b 归位）。
- `mem_access_proxy_t` 内嵌一棵 `content_tree tree;`；`proxy->pages` → `proxy->tree.pages`。
  **H1 采用单 host 锁**：`proxy->lock` 继续同时保护 `tree.pages` 与 `rmap`（当前两者本就同锁，
  拆锁会引入并发行为差）。`content_tree.lock` 延后到 H2（真正出现多树独立生命周期时）再拆。
- `chunk` 统一命名（`in_window_chunk` → `chunk`，`page_node` 已退役，见 `content_tree_draft.md` §1.1）。
- `content_tree.nr_chunks` / `klass` / `host` 为占位字段，H1-a **不维护、不读取**；H1-b 起用并
  在槽复用时显式复位。
- **不新增分类、不改 fault 逻辑、不改装载公式**。

**判据**：`build/kernel` 零错；TCG `RESULT=KSHELL` / `REASON=MATCH`；0.0/0.1 回归逐项与基线一致。
**风险**：低。这是纯结构与指针改名。

### 3.2 H1-b —「立 host + 立 ops + 立池」

**目标**：把 `mem_access_proxy_t` 改造成「内嵌 `content_host_t` 的具体 host」；新的机器
（`ops->fault` 分派 + 全局 `content_tree` 注册表）第一次真正被回归压过。
**本跳不翻转、不改名、不换分配器**，语义与 H1-a 完全一致，便于定位新机制的锅。

- `mem_access_proxy_t` 保留类型名；新增内嵌 `content_host_t host`。
  `content_host_t` 持 `tree*`、`window_size`、`rmap`、`refcount`、`klass`、`ops`、`lock`；
  原先这四者（window_size / rmap / refcount / lock）从 proxy 顶层移入 `host`。
  `host.tree = &proxy.tree`（内嵌值，非空）。
- 新增 `content_host_ops`（函数指针表，非虚函数）：
  - `fault(host, off, out_chunk)`：把现有 `ummu_proxy_fetch_page` 的 anon / blob 分支 +
    文件尾 copy 前缀搬进 ops，**行为逐字等价**（blob 仍不建 chunk；anon 仍懒分配）。
  - `evict` / `sync` / `truncate`：**空桩**（H1 无 swap / 无回写）。
- **全局 content_tree 存活链注册表**（H1 的「池」）：
  - 侵入式存活链（`content_tree::reg_next`）+ 全局自旋锁；host 创建时入链、释放前出链。
  - 供将来 kswapd「遍历所有活树」；H1 暂无遍历者，但结构先立、生命周期先跑。
  - 注册表锁与 `host.lock` **不嵌套**。
- binding（`proxy_node_t`）此跳**仍持具体 `mem_access_proxy_t*`**；`fault_default` 改为调
  `host.ops->fault`，teardown 改为遍历 `host.tree.pages`。
- **仍用固定 `proxy_pool_t` 槽池**；host / chunk 的 kemalloc 化留给 H1-c。

**判据**：同 H1-a。额外确认：注册表 live 计数在进程退出后归零（无树泄漏）。
**风险**：中。ops 分派与注册表生命周期是 H1 唯一的新机制，所以单独一跳、被全回归覆盖。

### 3.3 H1-c —「边界翻转」（原子语义跳）

**目标**：binding 的指针类型从「具体 proxy」翻成「抽象 `content_host_t*`」；fault / teardown /
bind / split / sweep 全走 host/tree；`process_map` 改「≤2 host + 三模式」。
**本跳不换分配器**：仍用固定槽池作为 host 存储（`g_pool->alloc` 返回 proxy 槽，binding 指向
`&proxy->host`）。**这一跳主要是「改指针类型 + 改构造方式」**，逻辑已在 H1-b 验证。
**类型改名（proxy→host 概念族）不在此跳**，按决策 2 留独立一笔。

- `proxy_node_t.proxy` → `content_host_t* host`（`proxy_off` 暂留名，改名随命名笔）。
- `find_binding(vaddr)` 返回 binding；`ummu_bind` 接收 `content_host_t*`。
- `fault_default`：`find_binding` → `host->ops->fault(...)` → 装 PTE（不变）。
- `process_teardown`：遍历 `host->tree->pages` 撤 PTE（统一走 tree，不再认 proxy）。
- `process_map`：每 PT_LOAD 构造 **≤ 2 个 host**（§4）：`ummu_host_image_create`（front）+
  `ummu_host_seed_create` / `ummu_host_zero_create`（back）。栈用 `ummu_host_zero_create`。
- 新增 `ummu_host_{image,seed,zero}_create` / `ummu_host_put`；内部仍 `g_pool->alloc`。
- `pure_mem_fault` 的 copy 前缀**只在 `off == 0` 执行**（SEED host 覆盖整段 back，off>0 是零页）。
- 具体 host 的 raw 背衬**不拥有**（不释放 image，见 §6.2）。
- 结构名 `mem_access_proxy_t` 仍在（作为唯一后端的具体类型）；改名到 `pure_mem_t` 属
  **命名收敛一笔**（决策 2）。

**判据**：同 H1-a/b；重点覆盖「可写段 + 大镜像」的退出回收（行为差 §6.1）。
**回滚**：本跳失败 → revert 本跳，H1-b 仍绿、新机器仍在，bisect 精确落点。

### 3.4 H1-d —「分配器换血」（固定槽池 → kemalloc）

**目标**：删掉 `proxy_pool_t` / `proxy_slot_t` / `UMMU_PROXY_POOL_CAPACITY` 与 `ummu_init` 的
FPA 大槽池；host 改 `new`（= kemalloc）按需分配，refcount 归零即 `delete`。
与 H1-c 分开，是因为**「语义翻转」与「分配器替换」是两种变更**，混在一起 bisect 会失焦。

- `ummu_host_*_create` 内 `new mem_access_proxy_t{}`（真构造）替代 `g_pool->alloc`；
  `ummu_host_put` 归零后 `pages.clear()` + `tree_registry_remove` + `delete`。
- refcount 增减改在 `host->lock` 临界区内做（保持「单写者」既有假设）；
  `proxy_pool_t::ref/unref/lookup_ref/snapshot_used` 退役；`ummu_pool()` 退役。
- 保留注册表 `g_registry_lock` 语义不变（叶锁、不与 host.lock 嵌套）。

**判据**：同 H1-c；额外做「连跑多进程 / 大量 mmap-munmap」无泄漏、注册表 live 归零。

### 3.5 四跳关系图

```
基线（H0：proxy 中心）
   │  H1-a 抽树（机械，行为零变）
   ▼
proxy + content_tree（嵌）
   │  H1-b 立 host + 立 ops + 立注册表（具体类型绑定）
   ▼
host + content_host_ops + 注册表（行为零变）
   │  H1-c 翻转（抽象绑定 + process_map 两 host）——语义大跳
   ▼
host 直连 binding（行为零变）
   │  H1-d 分配器换血（固定槽池 → new/kemalloc）
   ▼
H1 完成 → 进入 H2（池化/class/统一遍历的真实消费者，随 0.2）
```

---

## 4. uelf 装载模型（H1 = 两种 host、三种纯内存模式）

### 4.1 映射数学不变

H1 **原样沿用** `src/user/process_map.cpp::map_one_segment()` 的公式，不重推：

```
delta      = p_vaddr & 0xFFF
map_start  = p_vaddr - delta              // VMA / 绑定基址（页对齐）
map_off    = p_offset - delta             // 该页在镜像里的偏移（页对齐）
span_file  = (filesz == 0) ? 0 : delta + filesz
full_file  = span_file & ~0xFFF           // 整页文件部分（字节）
partial    = span_file - full_file        // 文件尾不足一页（0..4095）
anon_start = (partial != 0) ? full_file + 4K : full_file
pages      = (delta + memsz + 0xFFF) >> 12
seg_bytes  = pages * 4K
```

### 4.2 两种 host、三种纯内存模式（已定：2 段）

每 PT_LOAD **至多 2 个 `pure_mem_t`**：一个 front（文件整页）+ 一个 back（文件尾碎屑 + 纯匿名合并）。

| host | 区间 | `pure_mem_t` 模式 | fault 行为 |
|---|---|---|---|
| **front**（文件整页） | `[map_start, +full_file)`（仅 `full_file>0`） | `PM_IMAGE` | `real_address = raw_pbase + off`，**原地映射解包镜像**，不分配 |
| **back**（碎屑 + 匿名） | `[map_start+full_file, +seg_bytes)`（若 `full_file<seg_bytes`） | `PM_SEED`（`partial>0`）/ `PM_ZERO`（`partial==0`） | 首页（`partial>0`）分配零页 + 从 `seed_pbase` 拷 `seed_bytes`(=partial) 字节；其余偏移懒分配零页 |

- `PM_IMAGE`：`raw_pbase = image_pbase + map_off`，`window_size = full_file`。**不拥有**镜像。
- `PM_SEED`：`window_size = seg_bytes - full_file`；host 偏移 `0` 的 chunk 带
  `seed_pbase = image_pbase + map_off + full_file`、`seed_bytes = partial`；偏移 `>0` 走零页。
- `PM_ZERO`：懒零页；栈 / brk / mmap anon / 纯 BSS 同款。

> 为什么 2 段就够：`middle`（碎屑）与 `back`（匿名）物理连续，语义上就是「anon 段首页带 seed」，
> 用**同一个 host 的偏移 0 特例**表达即可，不必再拆第三个 host。这也是
> `content_tree_draft.md` §7.2 `seed_private_file` 的思路雏形。

### 4.3 三个必须钉死的前提

1. **碎屑永远最多一页（congruence）**：`elf_image.cpp` 强制 `p_offset ≡ p_vaddr (mod 4K)`，
   故 `partial < 4K`，seed 只落在 back host 的**偏移 0 首页**。
   **若将来放松 congruence，seed 会跨多页、甚至映射数学整体失效**——改动 congruence 必须重评本节。
2. **可写 PT_LOAD 也原地映射镜像**：H1 不区分 R/W，写段直接写进解包镜像。安全前提是
   「一次运行一次解包，镜像在进程退出后由 PCB 释放」——所以写坏镜像无害（设计方已拍板：
   暂时不搞私有复制等复杂业务）。
3. **`pure_mem_t` 在 H1 是「桥」**：目标态（`content_tree_draft.md` §7）是
   front(只读)→`Inode`、RW→`private_file_t`、BSS→`pure_mem_t`；H1 只有一个后端，
   于是 IMAGE / SEED / ZERO 全塞进 `pure_mem_t` 的 `backing_kind`。
   **0.2 再把 IMAGE→Inode/`private_file_t`、SEED→`private_file_t`，ZERO 留 pure_mem_t。**

### 4.4 已定：2 段（不再是可选项）

- **决策（2026-12-12）**：H1 直接按 2 段落地（front `PM_IMAGE` + back `PM_SEED`/`PM_ZERO`），
  不再保留 3 段版本。
- 优点：少一次 bind、少一个 host 生命周期、更贴近 §7.2 的播种思路。
- 代价：back host 的 `fault` 要按 `off` 判断「是否在 seed 首页」（`off == 0` 且 `partial>0`）。
- 边界：`full_file == 0`（纯 BSS / `filesz==0`）时只有一个 `PM_ZERO` 的 back host；
  `full_file == seg_bytes`（无匿名尾巴）时只有一个 `PM_IMAGE` front host。

### 4.5 chunk 记录：首次 fault 建（已定）

- 现在：blob 页**不建 chunk**，`fetch_page` 现算 paddr，teardown 靠 `delete AS` 收尾。
- H1：IMAGE / SEED / ZERO **一律在首次 fault 时建 chunk**（`content_tree` 是真值的直接体现）。
- **决策（2026-12-12）**：首次 fault 建，不在装载期一次性建全部 chunk——装载期省掉一笔
  「铺页记录」的耦合，也守住「fault 产 chunk」的懒语义。
- 后果：`process_teardown` 的「撤 PTE」会真正遍历并 disable IMAGE 页的 PTE（以前交给 AS 销毁）。
  逻辑等价，但**这是路径变化，回归必须专测**（§6.1）。

---

## 5. 不变量（H1 期间必须守住）

| # | 不变量 | 说明 |
|---|---|---|
| C1 | 单宿主互斥 | 一个物理页全局只属一棵 `content_tree`。H1 无共享/CPW，天然成立 |
| C2 | host 唯一 | 一树一 host，一 host 一树；H1 无 `tree == nullptr` 的 host |
| C4 | 共享与反查在 host | rmap 挂 host；H1 单进程/线程共享 AS，沿用现有反查语义 |
| C6 | 描述符与 chunk 分离 | 注册表管「有几棵树」，chunk 存储管「有几块」 |
| C11 | fault 只产 chunk | `fault` 不装 PTE、不 `map_count++`、不登记 rmap；这些归 UMMU/#PF |

> H1 只「单一后端」，C10（class/ops 一致性）尚无区分度：`klass` 字段先统一置 `CONTENT_ANON`，
> 真实区分靠 `pure_mem_t.backing_kind`；0.2 拆分后端时再让 class 与 ops 各自自洽。

---

## 6. 已知行为差与风险

### 6.1 与 H1 前的三处差异（都要回归覆盖）

| # | 差异 | 处置 |
|---|---|---|
| D1 | IMAGE 页从「无 chunk」变成「有 chunk」 | 专测「可写段 + 大镜像」退出回收；确认无 PTE 泄漏、无 double-free |
| D2 | `process_teardown` 改为遍历 `tree->pages` 撤 PTE | 覆盖：多段、部分映射、未映射页（bss 懒页）三种 |
| D3 | 删除定容槽池，host 走 kemalloc | 覆盖：大量进程连跑（host 反复 alloc/free），确认无泄漏 / 无惰性回收悬空 |

### 6.2 所有权边界：`image_pbase` 不归 host

- `pure_mem_t.raw_pbase`（IMAGE）/ `seed_pbase`（SEED）指向 PCB 的解包镜像。
- **host 绝不释放它**（现在 `blob_pbase` 就是这个规矩）；镜像由 `process_release_resources`
  在「unbind host → 删 AS → 释放 image」的既有顺序里归还。
- 顺序一旦反了就是 UAF。H1-c 要复核 `src/scheduler/process_teardown.cpp` 的第 4 步顺序。

### 6.3 分配与锁（宪法 §3.3 / §3.4、草案 §4）

- `chunk` / host 走 `new`（= kemalloc）；**必须在 `tree.lock` 之外分配**，再进锁插入
  （沿用 `ummu_proxy_fetch_page` 慢路径的「锁外分配、回锁插入」）。
- **#PF 里建 chunk 属既有「受控例外」**（现在 `pages.insert` 已在 #PF 内 new 红黑树节点），
  H1 沿用，不新开分配口子；不引入「fault 里分配整页都禁止」的新规。
- 新增「content_tree 注册表锁」；锁序建议 `vm.lock > tree.lock`，**注册表锁与 `tree.lock` 不嵌套**。
  **决策（2026-12-12）：先一把全局锁**；未来若实测生命周期变化成为瓶颈点，再分片。
  H1 落地时必须同步 `Docs/LockDiscipline.md`（锁分法 / 锁序 / 登记表），否则该 commit 视为未完成。

### 6.4 风险表

| # | 风险 | 止损 |
|---|---|---|
| H1-R1 | 搬家漏掉某条 rmap / teardown 路径 | 以 `ummu_proxy_binding_draft.md` 已落地项为清单逐条迁移 |
| H1-R2 | IMAGE 页建 chunk 后 teardown 与 AS 销毁重复回收 | D1 专项回归；teardown 统一只经 tree |
| H1-R3 | `raw_pbase` 被 host 误释放 | 代码评审 + 明确「host 不拥有 raw 背衬」注释 |
| H1-R4 | 注册表 live 计数泄漏（树未出链） | 每进程退出后断言 live==0；连跑压测 |
| H1-R5 | 锁序变更未同步锁档案 | commit 检查 `Docs/LockDiscipline.md` 在同一 commit |
| H1-R6 | 放松 congruence 后碎屑跨页、映射数学失效 | §4.3 前提写死；改动 congruence 必须重评 H1 装载模型 |

---

## 7. 验收标准

### 7.1 功能回归（硬判据）

1. **基线矩阵**：H1 开工前，跑一遍 0.0 / 0.1 世代全部用户态测试程序（**排除 AVX-512 那个**，
   符合宪法 §3.4.2 未开 YMM），记录「用例 × 期望结果」。
2. **逐项相同**：H1-a / H1-b / H1-c 每跳之后，矩阵结果与基线**逐项一致**（不新增失败、不改变输出）。
3. 无 PANIC；串口出现 `##KSH_READY##`；TCG 末行 `RESULT=KSHELL` 且 `REASON=MATCH`。
4. **回归必须串行**：同一时刻只跑一个 QEMU 用例。并发跑会把时序敏感的
   `uthreads_*` / `m3_kemalloc*` 压成 TIMEOUT/PANIC，制造假失败（本项目已踩过）。
5. **长烤机（`m3_kemalloc*`、`uthreads_*_stress`）以 KVM 8 核为准**（脚本头即注明）；
   TCG 下必须给足 wall 超时（≥ 600s/条），否则「TIMEOUT」不代表死锁。判定时先看
   串口是否已打出 `[uexec] launched` 与本条命令的进度，再区分「慢」与「卡」。

### 7.2 结构验收（每跳）

| 跳 | 额外验收 |
|---|---|
| H1-a | `content_tree` 独立存在；`chunk` 命名统一；无行为差 |
| H1-b | 全局注册表 live 计数随进程创建/退出增减、归零；`ops->fault` 覆盖全部回归 |
| H1-c | 全仓 grep 不到 `mem_access_proxy_t` / `proxy_pool_t` / `proxy_slot_t`；`ummu/` 只留 host/tree/binding |

### 7.3 文档同步（同一 commit）

- `Docs/LockDiscipline.md`：注册表锁、tree 锁语义。
- `Docs/MemoryManagement/content_tree_draft.md` §10：把「搬家」标为已落地 / H1 完成。
- 本文件：三跳状态改为 ✅，并补「实际交付 / 与计划的偏差」。

---

## 8. 涉及文件（预估）

| 文件 | 角色 |
|---|---|
| `src/include/ummu/proxy.h` | 拆 / 删：`mem_access_proxy_t` → `pure_mem_t`；`proxy_node_t` → `binding` |
| `src/include/ummu/proxy_pool.h` | **删除**（定容槽池退役） |
| `src/include/ummu/chunk.h` | `in_window_chunk` → `chunk`（保留 `order`） |
| `src/include/ummu/interval.h` | `find_binding` 返回 host/binding |
| `src/include/ummu/ummu.h` | 伞头与 API：`ummu_bind` / `fetch` / `put` 改 host 语义 |
| `src/ummu/ummu.cpp` | 建/绑/取/放/teardown 改 host + tree |
| `src/user/process_map.cpp` | 每 PT_LOAD 构造 ≤ 2 个 `pure_mem_t`（§4） |
| `src/user/ummu_fault_default.cpp` | 走 `host->ops->fault`；SEED 拷贝 |
| `src/scheduler/process_teardown.cpp` | 遍历 `tree->pages` 撤 PTE；镜像所有权顺序 |
| `src/user/process_create.h` / `process_map.h` | 类型/前向声明 |
| `Docs/LockDiscipline.md` | 锁变更同步 |

> 注（已定 2026-12-12）：`proxy_node_t` → `binding`、`src/include/ummu/proxy.h` → `host.h` /
> `content_tree.h` 的命名收敛**单独一笔**，不塞进 H1-c 语义跳。

---

## 9. 与 content_tree_draft.md §10 的对应

| §10 步 | H1 代号 | 本文件落点 | 何时 |
|---|---|---|---|
| 第 1 步「搬家」 | **H1** | 全文 | 本轮 |
| 第 2 步「池化 + class + 统一遍历」 | H2 | 引 `content_tree_draft.md` §4 / §8 / §9 | 0.2 前后 |
| 第 3 步「uelf 播种 + swap 分派」 | H3 | 引 §7.2 / §12 | 0.2 |
| 第 4 步「页索引换基数树」 | H4 | 引 §3.1 | vfs 0.2.2 稳定后 |
| 第 5 步「CoW 懒共享」 | H5 | 引 §7.1 | 0.4 |

---

## 10. 已定决策（2026-12-12）

| # | 项 | 决策 | 影响 |
|---|---|---|---|
| 1 | uelf 段数 | **直接 2 段**：front `PM_IMAGE` + back `PM_SEED`/`PM_ZERO` | §4.2 / §4.4；`process_map` 每 PT_LOAD ≤ 2 个 host |
| 2 | 命名收敛时机 | **独立一笔**：`mem_access_proxy_t`→`pure_mem_t`、`proxy_node_t`→`binding`、`proxy.h`→`host.h` 不塞进 H1-c | §8 |
| 3 | 注册表锁粒度 | **先一把全局锁**；生命周期变化实测成瓶颈后再分片 | §6.3 |
| 4 | IMAGE 页建 chunk 时机 | **首次 fault**；装载期不铺页记录（省掉一笔耦合） | §4.5 |
| 5 | `pure_mem_t.backing_kind` 编码 | **枚举**（`PM_IMAGE`/`PM_SEED`/`PM_ZERO`）；因为 `pure_mem_t` 很快收敛为**纯内存**，文件背衬段迁到 `private_file_t` | §4.2 / §4.3 |

> 本节五项已由设计方拍板，不再是「待拍板」。后续 H2–H5 的待定项回到各自文档
> （`content_tree_draft.md` §14 / `vfs_0_2_draft.md` §14）。