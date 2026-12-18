# H1.5 content_tree 基数树基座换血 — 调研与设计报告（draft）

> 状态：**草案；H1.5-a..d 已落地，e 文档收尾（2026-12-12）**；本文做调研、方案权衡与迁移设计，落地记录见 §6.5。
> 日期：2026-12-12
> 参考实现：`/mnt/huge_data/custom-kernel/linux-vfio/src/linux-7.3.5/`
> - `lib/xarray.c`
> - `include/linux/xarray.h`
> - `Documentation/core-api/xarray.rst`
> - `include/linux/generic-radix-tree.h`（对照项）
> 前置基线：H1 六跳已本地提交，H1-b/c/d 各 27/27 KVM 回归通过。
> 关联：`Docs/MemoryManagement/content_tree_draft.md` §3.1 / §3.2 / §10。

---

## 0. 结论先行

1. **值得现在换。** H1 已经把 `pages` 从 proxy 抽成 `content_tree`，调用面收敛到少数几个点；
   此时换基座只动容器与 chunk 生命周期，不动 host / binding / rmap 语义。等 vfs 0.2.2 再换，
   反而要把 H2 的池化、class、统一遍历先建在 RBTree 上再整体返工。
2. **大 order 的表示：推荐 Linux 的中间路线**——不是「占满所有叶子指针」，也不是「只占头部」，
   而是 **在 order 对应的层上占 `2^(order % 6)` 个槽位，首个槽放真指针，其余槽放 sibling 编码**。
   这样 `find(off)` 仍是 O(树高)、迭代仍是一次一条、元数据不随 `2^order` 膨胀。
   两种极端方案的利弊见 §4。
3. **轮子放 `Ktemplats`**，但建议单独头文件 `src/include/lib/xarray.h`（namespace `Ktemplats`），
   不塞进已经很大的 `Ktemplats.h`。容器**不拥有 entry**，槽位存 `T*`；entry 生命周期归调用方。
   这样 `content_tree` 的 chunk 由 UMMU 显式分配/释放，RavenFS 元数据缓存也能直接复用。
4. **H1.5 分 6 跳**：轮子 + 宿主单测 → 适配层（RB 后端）→ chunk 指针化 → 释放路径单一化 →
   后端换 XArray → 文档/锁档案收尾。每跳可编译，b 之后每跳跑 27/27 KVM。
5. **H1.5 不引入 RCU、marks、retry entry、split**。原子性全部由调用方的 `host.lock` 负责；
   空节点即时释放与剪枝都在这把锁内完成。marks / RCU 留给 H2 或真实写回需求出现时再加。
6. **路径压缩分两种，不能混为一谈**（§9 补充调研）：
   - **空节点剪枝 / 根收缩**：RCU 影响几乎为零，**H1.5 直接做**；
   - **Patricia / ART 式前缀路径压缩**：会破坏 XArray「槽位单写即可读」的 RCU 前提，
     未来 RCU 化成本**高**，**H1.5 不做**；
   - 若稀疏窗口实测确实需要，优先在 H2 做 **lazy expansion（单 entry 短路）**，
     它可以用「节点不可变 + 单指针发布 + 延迟回收」兼容 RCU，而不是前缀压缩。

---

## 1. 现状与为什么是现在

### 1.1 H1 之后的形状

```cpp
struct content_tree {
    uint64_t nr_chunks = 0;          // 尚未维护
    uint8_t  klass = 0;
    content_host_t* host = nullptr;
    content_tree* reg_next = nullptr;
    Ktemplats::RBTree<chunk, chunk_cmp> pages;   // 拥有式，一 chunk 一节点
};
```

- `content_host_t::lock` 目前一把锁保护 `tree.pages` + `rmap` + `window_size` + `refcount`。
- 树节点在锁内 `new`/`delete`，属于 `LockDiscipline.md` §3.4.1 已登记的受控例外。
- 页记录键是 `chunk.in_window_off`（窗口内 4K 偏移），`order` 字段已存在，但当前实际恒 0。
- 消费面只有五类：
  1. `ummu_fault_default` / `pure_mem_fault`：`find(off)`、`insert(chunk)`；
  2. `syscall.cpp`：`proxy_read_chunks` 顺序遍历 + `unmap_interval_ptes` 批量撤 PTE；
  3. `process_teardown` / `ummu_release_proxy_impl`：遍历 `pages` 释放物理页、`clear()`；
  4. `ummu.cpp` 回收路径：`erase(key)`；
  5. `content_tree_draft.md` 规划的 kswapd：全树遍历 + 候选筛选。

### 1.2 原草案的时机 vs 本次决定

`content_tree_draft.md` §3.1 原定「阶段 A：RBTree → vfs 0.2.2 稳定 → 阶段 B：换基数树」。
**本次设计方决定提前到 H1.5**，理由：

- H1 正在做底层换血，`pages` 的调用面刚收拢；此时换容器不牵动 host/rmap/binding。
- H2 的池化、class、统一遍历如果先建在 RBTree 上，基数树落地时要再动一次遍历与回收路径。
- 轮子进 `Ktemplats` 后，RavenFS 元数据面缓存可以直接复用，越早稳定越省事。

**代价**：`content_tree_draft.md` §3.1 的阶段表要改写；原本用「vfs 0.2.2 实测 RB 基线」做准入，
现在改为「H1.5 宿主单测 + KVM 27/27 + 内存实测」。本文 §8 把这条列为需拍板的文档修订。

### 1.3 H1.5 的硬约束

- **零用户可见行为变化**：0.0/0.1 全部用户测试（AVX-512 除外）逐项与 H1 基线一致。
- 不改 UABI、不改 binding/rmap 语义、不改 PTE 安装时机。
- 所有 git 操作本地，不 push。

---

## 2. Linux XArray 解剖：哪些是骨架，哪些是外设

### 2.1 骨架

Linux XArray 是一棵 **64 叉基数树**（`XA_CHUNK_SHIFT = 6`）：

```c
struct xarray {
    spinlock_t xa_lock;
    gfp_t      xa_flags;
    void __rcu *xa_head;      /* 直接 entry，或 tagged node 指针 */
};

struct xa_node {              /* 约 576 B，一页 4K 放 7 个 */
    unsigned char shift;      /* 每个 slot 覆盖的索引位数 */
    unsigned char offset;     /* 本节点在父节点里的槽位 */
    unsigned char count;      /* 非 NULL slot 数（含 sibling / node） */
    unsigned char nr_values;  /* 真 entry + sibling 数 */
    struct xa_node __rcu *parent;
    struct xarray *array;
    union { struct list_head private_list; struct rcu_head rcu_head; };
    void __rcu *slots[XA_CHUNK_SIZE];          /* 64 个槽 */
    unsigned long marks[XA_MAX_MARKS][XA_MARK_LONGS];
};
```

- 空树 `xa_head == NULL`；只有一个 entry 且索引为 0 时，entry 可以直接挂在 `xa_head`。
- 需要更多索引时，`xas_expand()` 在头顶逐层加节点，每层 `shift += 6`。
- 节点自带 `parent` 与 `offset`，删除空节点、向上回缩、根收缩都靠它们。
- `count` 是「非空槽数」，空节点即 `count == 0`，这是剪枝的判据。

### 2.2 入口编码（pointer tagging）

Linux 用指针低 2 位区分三类东西（`xarray.h` 1256–1294）：

```c
xa_mk_node(node)      = (void *)((unsigned long)node | 2);   /* 节点 */
xa_mk_sibling(offset) = (void *)((offset << 2) | 2);         /* sibling，offset 0..62 */
/* 普通 entry 指针低 2 位为 0 */
```

- `xa_is_node(e)`：`(e & 3) == 2 && e > 4096`；
- `xa_is_sibling(e)`：`(e & 3) == 2 && e < xa_mk_sibling(63)`；
- sibling 的数值就是「同一节点内，真 entry 所在的槽号」。

内核 `chunk*` / `node*` 都至少 8 字节对齐，低 2 位恒 0，这套编码可以直接搬。
x86_64 上 `ptr | 2` 仍是 canonical 地址（只动低位，不动 bit 47 的符号扩展），
解引用前 `& ~3` 即可。

### 2.3 多 index（大 order）表示——最关键的一段

Linux 的多 index 不是「把所有叶子槽都填满」，而是 **在 order 对齐的层上占一段槽**：

```c
static inline void xas_set_order(xas, index, order) {
    xas->xa_index = (index >> order) << order;          /* 向下对齐 */
    xas->xa_shift = order - (order % XA_CHUNK_SHIFT);   /* 目标层 */
    xas->xa_sibs  = (1 << (order % XA_CHUNK_SHIFT)) - 1;/* 同层额外槽数 */
}
```

`xas_store()` 在目标层从 `head_off` 到 `head_off + xa_sibs` 写：

- 第一个槽放**真 entry 指针**；
- 后续槽放 `xa_mk_sibling(head_off)`，只是「指向首槽」的 2 字节级编码。

`xas_descend()` / `xas_reload()` 遇到 sibling 时跳到首槽取真指针，所以
**范围内任意索引查到的都是同一个 entry**。文档原文：

> "Once stored to, looking up any index in the range will return the same entry...
> tying 512 entries together will save over 4kB."
> —— `Documentation/core-api/xarray.rst` 460–505

具体展开（`XA_CHUNK_SHIFT = 6`）：

| chunk order | 覆盖页数 | 目标层 shift | 占槽数 | 说明 |
|---:|---:|---:|---:|---|
| 0 | 1 | 0 | 1 | 普通叶子 entry |
| 3 | 8 | 0 | 8 | 叶子节点内 1 真 + 7 sibling |
| 5 | 32 | 0 | 32 | 叶子节点内 1 真 + 31 sibling |
| 6 | 64 | 6 | 1 | 直接挂在 shift=6 节点的一个槽 |
| 9 | 512 | 6 | 8 | 8 个槽，每槽覆盖 64 页 |
| 11 | 2048 | 6 | 32 | 32 个槽 |
| 12 | 4096 | 12 | 1 | 直接挂在 shift=12 节点的一个槽 |
| 18 | 262144 | 18 | 1 | 直接挂在 shift=18 节点的一个槽 |

也就是说：**order ≥ 6 时，大 chunk 不会去占 2^order 个叶子指针**，
它只占 order 对齐层的最多 64 个槽，槽内只有一个是真指针。

### 2.4 创建、扩展、删除、剪枝

- `xas_create()`：从根向下补节点，直到 `shift == xa_shift`；已有 entry / sibling 会提前停。
- `xas_expand()`：按「本次操作覆盖的最大索引」决定加几层，不是只看起始索引。
- `xas_store()`：写目标层一段槽；`entry == NULL` 时从首槽向后清到 sibling 链结束。
- `xas_delete_node()` / `xas_shrink()`：`count == 0` 的节点摘掉并释放；
  根只剩一个子节点且位于 slot 0 时，根下沉一层。
- 冲突检测：`xas_find_conflict()` 沿索引路径走，遇到祖先层的真 entry/sibling 即冲突；
  到目标层再扫该段槽位。

### 2.5 遍历

- `xas_find()` 返回下一个**非 sibling** entry；多 index entry 只返回一次。
- `xas_for_each()` 是 O(n) 游标；遍历期间**不得 insert/erase**（本文沿用）。
- `xa_for_each()` 是 O(n·log n) 的简化封装，不在锁内时用。

### 2.6 锁与内存分配

- Linux 用 `xa_lock` 保护所有修改；读侧可走 RCU，因此节点释放要 `call_rcu`。
- 节点分配用 `kmem_cache`，`xas_nomem()` 支持「锁外预分配、回锁重试」。
- **H1.5 不抄 RCU**：所有读写都持 `host.lock`，节点可以即时 `delete`；
  换来的约束是「任何读者不得无锁遍历」，这一点在 H1.5 的调用面里已经成立。

### 2.7 可剪枝清单

| Linux 部件 | H1.5 | 理由 |
|---|---|---|
| 64 叉节点 / `shift` / `parent` / `offset` / `count` | **保留** | 骨架；剪枝靠 `count` |
| sibling 编码 + 多 index | **保留** | 大 order 的核心 |
| 根直接 entry / `xa_head` | **可延后** | 省 576 B 小树开销；v1 统一「有 entry 就有节点」更简单 |
| `marks[3]` | **删除** | dirty/writeback 还没接；chunk.state 暂够用 |
| RCU / `xa_head` 的 `__rcu` / `call_rcu` | **删除** | 全锁保护，节点即时释放 |
| `XA_RETRY_ENTRY` / `XA_ZERO_ENTRY` / value entry / errno entry | **删除** | 只存 `T*` |
| `xas_nomem` 锁外预分配 | **H1.5 先不做** | 沿用 §3.4.1 受控例外；H2 再优化 |
| `xas_split()` / `xas_try_split()` | **不做** | `chunk` v1 生命周期内不拆分（`content_tree_draft.md` §3.2） |
| `private_list` / `array` 反指 / `nr_values` | **删除** | 无 kswapd 候选链、无 marks 时不需要 |
| `generic-radix-tree.h` 的定长页数组 | **不采用** | 不支持 order 多 index，且按字节偏移索引，语义不贴页缓存 |

---

## 3. 目标接口：`page_index` 适配层

H1.5 不应该让调用方直接看见 XArray 节点形状。先定义一个薄适配层（先 RB 后端，后 XArray 后端）：

```cpp
// src/include/ummu/page_index.h
struct page_index_t {
    chunk* find(uint64_t off) const;                 // 返回覆盖 off 的 chunk（含多页 chunk）
    bool   insert(chunk* c);                         // key = c->in_window_off，order = c->order
    chunk* erase(uint64_t off);                      // 删除覆盖 off 的整块，返回被删 entry
    void   clear();                                  // 只摘链/释放节点，不释放 chunk
    template <typename Fn> void for_each(Fn fn);      // 按 in_window_off 升序，每条一次
    uint64_t nr_entries() const;
};
```

- `find(off)` 的语义沿用 `content_tree_draft.md` §3.1：**覆盖**，不是精确键相等。
- `insert` 必须做重叠检测；冲突返回 `false`，树一位不动。
- `erase(off)` 删除覆盖 off 的整块（v1 chunk 不拆分）。
- 遍历期间禁止 insert/erase；要删先收集，沿用 `proxy_read_chunks` 现有模式。
- `clear()` 不拥有 chunk；`content_tree` 的释放路径负责遍历并释放 chunk。

这样 H1.5-b 可以把所有调用点先改到 `page_index_t`，后端仍是 RBTree，行为零变；
H1.5-d 只换后端，调用点不再动。

---

## 4. 大 order：两种极端 vs Linux 中间路线

### 4.1 方案 A：占满所有叶子槽

把 order N 的 chunk 在 2^N 个 4K 叶子槽里都放同一个指针（或 sibling）。

**优点**
- `find(off)` 永远在叶子层，路径固定，最直观。
- 范围擦除 = 扫叶子，逻辑简单。

**缺点**
- 元数据按 `2^N` 膨胀。order 9（2 MiB）= 512 槽 = 8 个叶子节点 ≈ 4.2 KiB 节点内存，
  只为一个 chunk；order 12（16 MiB）= 4096 槽 = 64 个叶子节点 ≈ 34 KiB。
- 插入/擦除要写/清 `2^N` 个槽，大块操作成本线性于块大小，而不是线性于元数据。
- 迭代时必须去重，否则一个 chunk 被访问 `2^N` 次。
- 大量大 chunk 时，树的节点数由地址覆盖范围决定，而不是由 chunk 数决定。

结论：**不可取**，只适合「order 恒 0」的退化实现。

### 4.2 方案 B：只占头部槽

树里只存 chunk 起始键，`chunk.order` 记录覆盖范围；`find(off)` 需要自己找覆盖者。

**优点**
- 元数据最省：一个 chunk 一个槽，节点数只随 chunk 数增长。
- 迭代天然每条一次，不需要 sibling 去重。
- 树核心最简单，没有多 index 状态。

**缺点**
- `find(off)` 不再 O(树高)。由于不知道 off 落在哪个 order 的块里，只能从最大 order
  向下对齐探测：`off & ~((1<<k)-1)`，k 从 MAX_ORDER 递减到 0。最坏 `MAX_ORDER+1` 次树查找；
  若 MAX_ORDER=12，就是 13 次 × 树高。缺页是热路径，这个代价直接落在用户态 #PF 上。
- 与 `page_index_t::find(off)` 的「覆盖」契约不匹配。要么改契约（所有调用方自己探测），
  要么在适配层里实现探测（把复杂度藏起来但没消失）。
- 冲突检测 / 范围擦除 / truncate / punch 都要做「找覆盖者」的探测；
  与大 chunk 部分重叠的插入很难判。
- 将来 kswapd 按范围扫描（`for_each_range(start, len)`）需要额外索引才能跳过空洞；
  只靠头部键要么扫全表，要么再建一层摘要。
- marks / 范围状态（dirty/writeback）无法按范围打标，除非每个 4K 都存。

结论：**树本身简单，但把复杂度推给了所有调用方和最热的缺页路径**，不推荐。

### 4.3 方案 C：Linux 式「order 对齐层多槽 + sibling」

- order < 6：在叶子节点里占 `2^order` 个槽，首槽真指针，其余 sibling；
- order ≥ 6：在 `shift = order - order%6` 的节点上占 `2^(order%6)` 个槽，首槽真指针，其余 sibling；
- `find(off)` 逐层下降，遇到 sibling 跳回首槽，**永远 O(树高)**；
- 迭代跳过 sibling，**每条 entry 只返回一次**；
- 擦除从首槽向后清 sibling 链；节点 `count == 0` 时摘除并向上回缩；
- 冲突检测沿路径走：祖先层遇到真 entry/sibling 即冲突，到目标层扫该段槽。

**优点**
- 大 order 元数据只占「目标层最多 64 个槽」，且其中只有 1 个真指针；
  order 9 只占 8 槽（文档原话：tie 512 entries 省 4 KiB 以上）。
- 查表、插入、删除、迭代的复杂度都是树高或槽数，不随 `2^order` 膨胀。
- 与 `find(off)` 的覆盖语义天然一致，调用方不需要知道 order 探测。
- 将来加 marks、范围状态、split 都有现成位置（目标层那段槽）。
- 与 Linux 行为对齐，审查成本低。

**缺点**
- 树核心要处理 sibling 编码、目标层计算、冲突检测、范围清除，代码比 B 多；
  但全部封在轮子里，且有宿主混沌测试兜底。
- order 变化（自适应降 order）要「擦整块 + 按新 order 重插」，不能原地改；
  B 也一样，只是 C 要清 sibling 链。
- order ≥ 6 时，低层节点可能不存在，`find` 要在目标层直接返回；
  实现时要把「下降停止条件」写清楚（`xa_shift > node->shift` 即停）。

### 4.4 对比表

| 维度 | A 全叶子 | B 只头部 | C Linux 多槽 + sibling |
|---|---|---|---|
| `find(off)` | O(树高) | O(MAX_ORDER × 树高) | **O(树高)** |
| 插入/擦除 order N | O(2^N) | O(树高) | **O(树高 + 2^(N%6))** |
| 迭代去重 | 要 | 不要 | **自动跳过 sibling** |
| 元数据（order 9） | ~8 个叶子节点 | 1 槽 | **8 槽（1 真 + 7 sibling）** |
| 元数据（order 12） | ~64 个叶子节点 | 1 槽 | **1 槽** |
| 冲突检测 | 扫 2^N 槽 | 探测多个对齐点 | **沿路径 + 目标层扫一段** |
| 范围擦除 | 扫 2^N 槽 | 探测 + 逐块删 | **清 sibling 链** |
| 调用方复杂度 | 低 | **高（探测逻辑外溢）** | 低（封装在轮子） |
| 树核心复杂度 | 低 | 低 | 中 |
| 未来 marks/split | 位置太多 | 无位置 | **目标层有位置** |
| 缺页热路径 | 可 | **差** | **好** |

### 4.5 推荐

**推荐方案 C**，并且**照搬 Linux 的 `xa_shift / xa_sibs` 语义**，不做「只占头部」的简化。
理由按优先级：

1. **缺页是热路径**。`find(off)` 必须一次到位，不能每次缺页做 13 次树查找。
2. **接口契约已经写好**。`content_tree_draft.md` §3.1 的 `find(off)` 就是「返回覆盖 off 的 chunk」；
   B 会让这个契约名存实亡，或者把复杂度塞进适配层。
3. **元数据没有牺牲**。C 在大 order 下只占目标层少数槽，order 12 甚至只占 1 槽；
   真正占内存的是「chunk 数 × 树高节点」，不是「order 大小」。
4. **迭代语义干净**。sibling 一跳，kswapd / writeback / teardown 都每条一次。
5. **为 H2 留位置**。marks、dirty 范围、未来 split 都落在目标层那段槽上；
   B 没有这个结构位置。

**唯一需要设计方确认的取舍**：`order` 上限。若未来真的出现 order ≥ 24（64 GiB 级 chunk），
目标层 `2^(order%6)` 仍最多 64 槽，不会爆炸；限制只来自索引位宽与窗口大小。
H1.5 建议支持到 `order ≤ 60`（`uint8_t` 字段的合法范围），实际测试覆盖 0 / 3 / 6 / 9 / 12 / 18。

---

## 5. `Ktemplats::XArray` 轮子设计

### 5.1 定位与所有权

```cpp
// src/include/lib/xarray.h
namespace Ktemplats {

template <typename T, typename KeyOf>
class XArray {
    // T* 非拥有；KeyOf::get(const T&) -> uint64_t
};
}
```

- **不拥有 entry**：`insert(T* e)` 只把指针挂进树；`erase()` / `clear()` 只摘链、释放节点，
  不 `delete` entry。entry 生命周期由调用方管（`content_tree` 用 kemalloc 分配 chunk）。
- 这样同一个轮子可以服务：
  - `content_tree`：`XArray<chunk, chunk_key>`；
  - RavenFS 元数据缓存：`XArray<meta, meta_key>`；
  - 临时索引：调用方自己决定 entry 从哪来。
- 若将来需要「拥有式」变体，再加一层 `OwningXArray<T>` 包装，不在 v1 混进同一个模板。

### 5.2 API 草案

```cpp
template <typename T, typename KeyOf>
class XArray {
public:
    static constexpr unsigned kShift = 6;
    static constexpr uint64_t kFanout = 1ull << kShift;

    T*       find(uint64_t index) const;          // 覆盖 index 的 entry
    T*       find_conflict(uint64_t index, unsigned order) const;
    bool     insert(T* entry, unsigned order);    // key 必须 order 对齐；冲突返回 false
    T*       erase(uint64_t index);               // 删除覆盖 index 的整块
    void     clear();                             // 摘链 + 释放全部节点
    uint64_t nr_entries() const;

    template <typename Fn> void for_each(Fn fn) const;
    template <typename Fn> void for_each_range(uint64_t start, uint64_t len, Fn fn) const;

    unsigned height() const;                      // 测试/诊断：根 shift / 6
};
```

- `insert` 的 key 从 `KeyOf::get(*entry)` 取；要求 `key % (1<<order) == 0`，
  否则返回 `false`（调用方 bug，不应静默对齐）。
- `find_conflict` 供调试/断言；正常 `insert` 内部自己调。
- `for_each` 按索引升序；回调参数 `T&`。遍历期间不得修改树。
- `nr_entries` 维护真 entry 数（不含 sibling），用于 `content_tree.nr_chunks`。

### 5.3 节点与编码

```cpp
struct Node {
    Node*    parent;
    uint8_t  shift;     // 本节点每个 slot 覆盖的索引位数；叶子 = 0
    uint8_t  offset;    // 在父节点里的槽号
    uint16_t count;     // 非空槽数（node / entry / sibling 都算）
    uint32_t _pad;
    void*    slots[64];
};
// sizeof = 8 + 4 + 4 + 512 = 528 B（比 Linux 少 marks / array / rcu_head）
```

入口编码沿用 Linux：

```cpp
static bool is_node(void* e)    { return ((uintptr_t)e & 3) == 2 && (uintptr_t)e > 4096; }
static bool is_sibling(void* e) { return ((uintptr_t)e & 3) == 2 && (uintptr_t)e <= 254; }
static Node* to_node(void* e)   { return (Node*)((uintptr_t)e & ~3ull); }
static unsigned sib_off(void* e){ return (unsigned)((uintptr_t)e >> 2); }
static void* mk_sibling(unsigned off) { return (void*)(((uintptr_t)off << 2) | 2); }
```

- `T*` entry 必须至少 4 字节对齐（实际 8 字节），低 2 位为 0。
- 静态断言：`alignof(T) >= 4`；`Node` 对齐 ≥ 8。
- 节点指针 tagged 后仍是 canonical，解引用前 mask。

### 5.4 关键算法

| 操作 | 要点 |
|---|---|
| `find(index)` | 从根下降：`off = (index >> node->shift) & 63`；空 → null；node → 下降；sibling → 取 `sib_off` 槽的真指针；普通 entry → 返回 |
| `find_conflict(index, order)` | 沿路径下降；祖先层遇到 entry/sibling 即冲突；到 `target_shift = order - order%6` 的节点后扫 `head_off..head_off+sibs`，任一非空即冲突 |
| `insert(entry, order)` | 1) 计算 `target_shift / sibs / head_off`；2) 必要时扩根到 `target_shift` 且覆盖范围末尾；3) 逐层补节点到目标层；4) 写首槽真指针 + 后续 sibling；5) 更新路径上每层 `count` |
| `erase(index)` | 1) 下降到 entry；sibling 跳首槽；2) 从首槽向后清，直到下一个 sibling 不再指向同一首槽；3) 逐层 `count -= cleared`；4) `count == 0` 的节点摘除并释放；5) 根只有 slot 0 一个子节点时根下沉一层 |
| `expand` | 旧根作为新根 slot 0 的子节点；新根 `shift = old_shift + 6`；按**范围末尾**判断要加几层，不只看起始索引 |
| `shrink` | 根 `shift > 0`、`count == 1`、`slot[0]` 是节点 → 用子节点替换根，`shift -= 6`，重复 |
| `clear` | 递归释放节点；不碰 entry；迭代/递归深度 ≤ 11（64 位索引 / 6） |
| `for_each` | DFS 按 slot 顺序；跳过 sibling；节点 `count == 0` 直接跳过 |

**插入失败原子性**：先把到目标层所需的节点全部 `new` 出来（最多约 11 个），
链接前若失败则全部 `delete`，树保持原状。不要边链接边分配，否则失败会留下半棵树。

**`erase` 不需要 order 参数**：从首槽向后扫 sibling 即可确定该多 index entry 的
完整范围；v1 chunk 不拆分，sibling 链就是整块。

### 5.5 锁边界

轮子**不自带锁**，与 `RBTree` 一致，由调用方决定：

- `content_tree`：所有 `find/insert/erase/for_each/clear` 都在 `content_host_t::lock` 内；
- `clear()` 也在锁内；释放 chunk 的物理页可以在锁内标记、锁外做实际 free（沿用现有两段式）；
- TLB 刷新、PTE 批量写继续放在锁外，避免 IF=0 临界区拉长；
- **没有 RCU**：节点 `delete` 立即发生，任何读者必须持同一把锁。H1.5 的调用面目前满足；
  H2 kswapd 若要无锁扫描，必须另立 WP 加 RCU，不在本次范围。

节点在锁内 `new`/`delete` 沿用 `LockDiscipline.md` §3.4.1 的受控例外：
入口 IF=0、irq-save guard、kemalloc 不睡眠、不递归、不在 raw #PF body 内。
`host.lock` 之下会取 kemalloc 的 bin/extent 锁，需要在锁档案里补一句
`host.lock > kemalloc bin/extent`（与现有 RBTree 节点分配相同，不是新增层级）。

### 5.6 分配与失败

- 内核：`new Node{}`（全局 `operator new` 已接 kemalloc）；失败会 panic，
  与现有 `RBTree` 节点分配行为一致，H1.5 不改变 OOM 语义。
- 宿主测试：普通 `new/delete`，ASAN/UBSAN 可查泄漏与越界。
- 若 H2 需要「可恢复的 ENOMEM」，给轮子加 `try_insert` + 预分配钩子；
  H1.5 不做，避免把接口撑大。

### 5.7 宿主单测判据

新增 `tests/host/xarray_test.cpp`（g++ + ASAN/UBSAN，不需要内核）：

1. **边界**：空树、单条、index 0、63、64、`1<<32`、order 0/3/5/6/9/11/12/18。
2. **多 index 语义**：范围内任意索引 `find` 都返回同一 entry；范围外返回 null。
3. **冲突**：重叠 insert 必须 `false` 且树不变；相邻不重叠必须成功。
4. **擦除**：擦范围内任意索引都删除整块；擦除后 `find` 全范围 null。
5. **剪枝**：大量插入后删除，`height()` 回落；空树 `height()==0` 且无泄漏。
6. **迭代**：与 `std::map<uint64_t, T*>` oracle 对拍；每条 entry 只出现一次；
   `for_each_range` 与区间过滤一致。
7. **混沌**：100 万次随机 insert/find/erase/iterate（order 随机 0..12），
   逐 op 对账 + 周期性全树自检；ASAN 零报告。
8. **哨兵**：节点/entry 前后写 sentinel，检查越界写。

通过判据：退出码 0，stdout 出现 `##XARRAY_UNIT_PASS## ##XARRAY_CHAOS_PASS## ops=1000000`。

---

## 6. `content_tree` 接入设计

### 6.1 结构与所有权

```cpp
struct content_tree {
    uint64_t       nr_chunks = 0;
    uint8_t        klass = 0;
    content_host_t* host = nullptr;
    content_tree*  reg_next = nullptr;
    page_index_t   pages;          // 后端可换；H1.5 最终 = XArray<chunk, chunk_key>
};
```

- `chunk` 改为**单独分配**（`new chunk{}` / kemalloc），`pages` 存 `chunk*`。
  这与 `content_tree_draft.md` §4「chunk 与描述符分开分配」一致。
- `content_tree` 析构/释放路径：遍历 `pages` → 释放 anon 物理页 → `delete chunk` → `pages.clear()`。
  注意顺序：先拿 entry 指针做物理释放，再清树；`clear()` 不碰 chunk。
- `nr_chunks` 由 `insert` / `erase` 同步维护，可用于快速判空。

### 6.2 调用点改写

| 位置 | 现在 | H1.5 |
|---|---|---|
| `pure_mem_fault` | `find(probe)` 返回 `chunk*`；`insert(c)` 传值 | `find` 不变；`insert(new chunk{...})` 传指针 |
| `proxy_read_chunks` | 遍历 `pages.begin()/end()` 拷 `chunk` 值 | `pages.for_each` 或游标；锁内拷 `chunk` 值到 batch（仍不拷指针） |
| `unmap_interval_ptes` | 同上 | 同上 |
| `ummu_release_proxy_impl` | `pages.clear()` 前遍历释放物理页 | 遍历释放物理页 + `delete chunk`，再 `clear()` |
| `ummu.cpp` 回收 | `pages.erase(key)` | `pages.erase(off)` 删整块 |
| teardown | `host->tree->pages` 遍历 | 走 `page_index_t` 接口 |
| kswapd（未来） | 未接 | `for_each` + 候选过滤；同锁 |

### 6.3 分跳计划（bisect-safe）

| 跳 | 内容 | 验证 |
|---|---|---|
| **H1.5-a** | 新增 `lib/xarray.h` + `tests/host/xarray_test.cpp`；无内核消费者 | 宿主单测 ASAN/UBSAN + 混沌 1M；`build/kernel` 零错 |
| **H1.5-b** | 新增 `page_index_t` 适配层，后端仍 RBTree；所有调用点改走适配层 | KVM 27/27；TCG `user_0_0_0..7` |
| **H1.5-c1** | chunk 改指针所有权（RB 后端）：`pages` 存 `chunk*`，分配点、find/insert、遍历/批量读全部指针化；释放点只补最小 `delete chunk`，不重构顺序 | KVM 27/27；重点 `ummu_kill` / teardown / mmap-munmap |
| **H1.5-c2** | 释放路径单一化：`retire_chunk()` / `retire_node()` 抽象，统一「物理页回收 → chunk delete → tree clear」顺序，为未来 RCU 留单入口 | KVM 27/27；泄漏/注册表归零检查 |
| **H1.5-d** | 适配层后端切换 XArray；删 `content_tree` 里的 RBTree | KVM 27/27；TCG 短用例；内存/注册表归零检查 |
| **H1.5-e** | 文档与锁档案收尾：`content_tree_draft.md` §3.1/§10、`LockDiscipline.md`、本文状态 | `build/kernel` 零错；文档 diff 审阅 |

每跳都必须可编译；b/c1/c2/d 每跳跑完整 27 条 KVM（长烤机 KVM 权威，不用 TCG 代替）。
若 d 失败，revert 只回 d，b/c1/c2 仍绿，bisect 落点清晰。

### 6.4 为什么不把 XArray 直接塞进 H1.5-b

- 适配层先立在 RBTree 上，能把「调用面改造」与「容器换血」两种变更分开；
  混在一起失败时无法判断是接口语义还是树实现。
- chunk 改指针所有权（c）也会改变遍历与释放路径，先独立一跳验证，再换后端。

### 6.5 落地记录（2026-12-12）

H1.5-a..d 已按 §6.3 的拆跳落到本地 master（未 push），e 跳只做文档收尾：

| 跳 | commit | 内容 |
|---|---|---|
| **H1.5-a** | `54e974a` | 新增 `Ktemplats::XArray`（多 order + sibling + 剪枝）；无内核消费者，先上宿主单测 |
| **H1.5-b** | `255358e` | 新增 `page_index_t` 适配层，后端仍 RBTree；所有调用点改走适配层 |
| **H1.5-c1** | `ccfc7dd` | chunk 改 `chunk*` 独立分配（RB 后端）；分配点、find/insert、遍历/批量读全部指针化 |
| **H1.5-c2** | `0a1c8cd` | `retire_chunk()` 统一回收路径；统一「物理页回收 → chunk delete → tree clear」顺序 |
| **H1.5-d** | `4b4f9b3` | `page_index` 后端切换 `XArray<chunk, chunk_key>`；XArray walk 支持提前停止；节点释放走 `retire_node()`（无 RCU 字段） |

**验证证据：**

- **宿主单测**：`tests/host/xarray_test.cpp`，g++ + ASAN/UBSAN；seeds `12345` / `1` 的 100 万次混沌全 PASS。
- **KVM**：b / c1 / c2 / d 每跳 KVM 27/27。c2 首次跑出现 `user_0_0_4` 失败，定位为 harness 的
  `##SCRIPT_DONE` 截断竞态（非树实现问题），单条重跑 OK。
- **TCG**：d 跳 `user_0_0_0..7` 短用例 8/8 `RESULT=OK`。
- **d 跳**：XArray walk 支持提前停止（供 `proxy_read_chunks` / `unmap_interval_ptes` 等中途退出），
  节点释放集中到 `retire_node()`，未加 `rcu_head`。

**实际实现与计划的偏差（记录用，不改设计结论）：**

1. `retire_node()` 的抽象最终在 **d 跳**才落到 XArray 内部（统一节点释放单入口）；
   **c2 只做了 `retire_chunk()`**，即 chunk 级回收单一化，不涉及树节点。
2. `page_index_t` 在 **c1 就已存 `chunk*`**（指针化），d 跳只换后端实现，不再动所有权与调用点。
3. 上述偏差都是「把节点生命周期与 chunk 生命周期分开落地」的自然结果，不改变 §8.2 的决策。

---

## 7. 验收判据（已达成 / 记录项）

> H1.5-a..d 已落地（2026-12-12）；本节按「已达成 / 记录项」归档，e 跳只补文档。

### 7.1 功能（已达成）

- 0.0/0.1 用户测试（AVX-512 除外）与 H1 基线逐项一致：b / c1 / c2 / d 每跳 KVM 27/27 `RESULT=OK`
  （c2 的 `user_0_0_4` 为 harness `##SCRIPT_DONE` 截断竞态，单条重跑 OK）。
- `ummu_kill` / `u4_terminate` / `uthreads_smoke*` / `m3_kemalloc*` 无回归。
- 进程退出后：chunk 全释放、`pages.nr_entries()==0`、注册表 live 归零。
- d 跳 `user_0_0_0..7` TCG 短用例 8/8 `RESULT=OK`；KVM 27/27 仍为权威判据。

### 7.2 容器（已达成）

- 宿主单测边界 + 混沌 100 万次（a 跳 seeds 1..5；最终轮 seeds `12345` / `1`）+ ASAN/UBSAN 零报告。
- 剪枝后 `height()` 回落；空树无节点；`clear()` 后无泄漏。
- 同一 entry 在范围内任意索引只返回一次；迭代顺序与 `std::map` 一致。

### 7.3 性能/内存（记录项）

- 对比 H1 基线：`/proc` 若有统计则记录；否则用内核计数器记录
  resident chunk 数、树节点数、`sizeof(Node)`、峰值。
- 稀疏大窗口（1 TiB 只碰 1000 页）**仍按计划只记录节点数/内存/树高**，
  H1.5 未加任何压缩；这是基数树的已知弱项，若明显差于 RBTree，留作 H2 评估
  lazy expansion 的依据（§9），不阻塞功能。

---

## 8. 风险与开放决策

### 8.1 风险

| # | 风险 | 止损 |
|---|---|---|
| R1 | 多 index / sibling 实现错，`find` 漏页或返回错块 | 宿主混沌 1M + 范围内随机索引 + oracle 对拍；KVM 27/27 |
| R2 | 删除时 sibling 链清不干净，残留幽灵 entry | 擦除后全范围 `find` 必 null；节点 `count` 自检 |
| R3 | 空节点不剪枝，稀疏窗口树越来越高 | `count==0` 摘除 + 根下沉；`height()` 测试 |
| R4 | 锁内分配路径触发 kemalloc 睡眠/递归 | 沿用 §3.4.1 五条件；`host.lock > kemalloc` 写进锁档案 |
| R5 | 无 RCU 导致未来 kswapd 无锁读悬空 | H1.5 明确所有读者持锁；H2 要无锁读就另立 WP 加 RCU |
| R6 | chunk 改指针后释放路径漏 `delete`，或 double free | 释放路径单一入口；ASAN 宿主 + `ummu_kill` 压测 |
| R7 | 稀疏 1 TiB 窗口节点内存高于 RBTree | 记录实测；必要时后续加路径压缩/更小节点，不在 H1.5 做 |
| R8 | 适配层抽象漏掉调用点，d 跳才发现 | b 跳全量 grep + 编译期禁止直接摸 `pages` 内部 |
| R9 | order 自适应变化时未按整块重插 | `insert` 要求对齐；`chunk.order` 变更走 erase + insert |
| R10 | 与原草案「vfs 0.2.2 后换」冲突，文档不同步 | H1.5-e 同一批改 `content_tree_draft.md` §3.1/§10 |

### 8.2 已拍板（2026-12-12，设计方）

| # | 项 | 决策 |
|---|---|---|
| 1 | 大 order 表示 | **照抄 Linux**：order 对齐层多槽 + sibling；首槽真指针，其余 sibling。不做「只占头部」。 |
| 2 | 轮子所有权 | `XArray<T>` **存非拥有 `T*`**；entry / chunk 生命周期归调用方。 |
| 3 | 轮子位置 | **独立头文件** `src/include/lib/xarray.h`，namespace `Ktemplats`。 |
| 4 | 跳数 | **确认拆成两跳**：`H1.5-c1` chunk 指针化、`H1.5-c2` 释放路径单一化；总计 a/b/c1/c2/d/e 六跳。 |
| 5 | order 上限 / 测试范围 | 覆盖 **0/3/5/6/9/11/12/18** 足够；**order 18 = 1 GiB hugepage** 是实际能遇到的最大值，不再放大。 |
| 6 | 稀疏窗口压缩 | H1.5 **只做剪枝 / 根收缩**，不做前缀压缩；**记录节点数/内存/树高**。若实测明显差于 RBTree，**H2 再评估 lazy expansion**，不在 H1.5 内加压缩。 |
| 7 | 文档修订 | **必然改**：`content_tree_draft.md` §3.1 的阶段 B 提前到 H1.5，§10/§11/§14 同步。 |
| 8 | RCU 预留 | **不提前预留任何 RCU 字段**（不加 `rcu_head`）；但战略上为 RCU 保持实现简单：`shift` 发布后不可变、结构变化走单指针发布、释放集中到 `retire_node()`。**实际落地：XArray 私有 `retire_node()` 即时 delete，未加 `rcu_head`。** |

### 8.3 由决策导出的硬约束

- 时机：**提前到 H1.5**，不再等 vfs 0.2.2。
- 原子性：**锁内保护，不做 RCU**；H1.5 不引入 `rcu_head`、retired 链、marks。
- 轮子：**进 `Ktemplats` 复用**，RavenFS 元数据面缓存是目标用户之一。
- H1.5 不改 UABI、不改用户可见行为。
- 节点 `shift` 一旦发布不得原地修改；所有结构变化只通过父槽单指针发布。
- 节点释放只走 `retire_node()` 单一入口；H1.5 内部直接 `delete`，未来 RCU 化只改轮子内部。
- 未来 RCU 化时，chunk entry 也需要延迟释放；非拥有式轮子要求调用方提供 retire 语义或引用计数。

---

## 9. 补充调研：路径压缩对未来 RCU 化的影响

> 本节回答「加路径压缩会不会把未来的 RCU 进化堵死」。结论先说：
> **真正的 Patricia / ART 式前缀压缩影响很大，不建议 H1.5 加；
> 空节点剪枝 / 根收缩影响几乎为零，已经包含在设计里；
> 若稀疏窗口确实需要进一步压缩，优先考虑 lazy expansion，而不是前缀压缩。**

### 9.1 先把「路径压缩」拆成三种东西

| 名称 | 做什么 | 是否改变已发布节点的内容 |
|---|---|---|
| **剪枝 / 根收缩**（pruning） | `count == 0` 的节点摘掉；根只剩 slot 0 一个子节点时根下沉 | 只改父指针 / 根指针，不改 `shift` 或前缀 |
| **lazy expansion**（惰性展开） | 只有一个 entry 的路径不建中间节点；entry 可以挂在较高层的槽，查找时比对完整键/范围；发生碰撞才展开 | 新节点全是新分配；旧节点不改 |
| **前缀路径压缩**（Patricia / ART） | 删除只有一个子节点的内部节点，把被删节点的前缀拼到子节点；查找时比对/跳过前缀 | **要改已发布节点的前缀 / `shift`**，或整条路径 COW |

日常口语里的「路径压缩」通常指第三种。它和前两种的 RCU 代价不是一个量级。

### 9.2 XArray 现在的 RCU 为什么不难

Linux XArray 的读侧无锁，靠的是三条很硬的不变量：

1. **节点的 `shift` 发布后不变**。查找只靠 `(index >> node->shift) & 63` 逐层下降，
   不需要任何版本号、前缀校验或重试。
2. **修改是单槽原子发布**。`xas_store()` 用 `rcu_assign_pointer()` 改一个 slot；
   读侧看到旧指针或新指针，不会看到「半个节点」。
3. **删除分两段**。先从树上摘指针，节点本身 `call_rcu()` 延迟到 grace period 之后才释放；
   已经走进旧节点的读者可以继续走完。

扩展（`xas_expand`）、根收缩（`xas_shrink`）、删空节点（`xas_delete_node`）都满足这三条：
它们只做「一次指针发布 + 延迟释放」，所以 Linux 在 RCU 下做这些操作毫无压力。
**剪枝 / 根收缩本身不是路径压缩，也不会增加 RCU 难度。**

### 9.3 真前缀压缩为什么破坏这些不变量

ART 的 ROWEX 论文在 §4.2 把问题说得很直白：

> "The main difficulty with path compression is that it is not possible to install
> a new node and truncate the prefix in a single operation. As a consequence,
> a reader may see the intermediate state."

展开成我们的场景：

- 在一条压缩边上插入第二个键，需要 **拆分** 这条边：新建分支节点、缩短原节点的前缀、
  把原节点挂到新分支下面。这是「改前缀 + 改父子关系 + 可能改 `shift`」的多步操作，
  不是一次 slot 写。
- 删除一个键后 **合并** 一元链，同样要改前缀、改父指针、可能释放多个节点。
- 如果原地改已发布节点的 `prefix_len` / `shift`，RCU 的 grace period **救不了**：
  grace period 只保证「旧节点在被释放前没人用」，不保证「读者看到的前缀是自洽的」。
  读者可能已经读了旧前缀、又读了新子指针，走到错误分支。
- 要修，只有两条路：
  1. **全路径 COW**：把受影响的路径整段复制，构建好新子树，最后用一个父指针原子发布，
     旧节点延迟释放。RCU 友好，但每次结构变更都要复制路径、分配多个节点；
     删除合并也要复制，写放大明显。
  2. **原地更新 + 版本/层级校验**：ART ROWEX 的做法。把 prefix 和 length 打包进
     一个可原子写的 8 字节 header，再给节点加一个发布后不变的 `level`，
     读者发现 `level` 对不上就重试或回退到叶子比对。这会把我们简单的
     `find()` 变成「可能重试的遍历」，并引入新的内存序约束。
- 再叠加我们的 **多 order / sibling**：一条压缩边里可能包着一个 order 9 的 entry，
  它的 sibling 链占 8 个槽。拆分这条边时，必须把大 entry 重新物化到 order 对齐层，
  还要保证 sibling 链和冲突检测不被拆坏。状态组合比 order 0 的 ART 多得多。

### 9.4 Linux 的选择本身就是证据

- Linux XArray / radix tree 明确 **不做路径压缩**，只做扩展、根收缩、删空节点。
  `Documentation/core-api/xarray.rst` 说它「efficient when indices are densely clustered」，
  但即便如此，也没有为了稀疏索引去加 Patricia 压缩。
- Matthew Wilcox 的 XArray 演讲把 radix tree 的特征列为
  **"Grow/shrink, but never rebalanced, RCU-safe"**；「never rebalanced」正是它 RCU 简单的根源。
- ART 论文也承认：**对短整数键，路径压缩往往反而增加空间开销**；
  它主要收益在长键、共享前缀、字符串键。我们的键是 4K 页偏移，属于短整数、密集分布，
  收益天然比字符串索引小。

### 9.5 对我们的实际收益量化（粗估）

- **密集页缓存**（RavenFS / tmpfs 的常态）：64 叉树几乎每层都有多个孩子，
  一元链很少，路径压缩能省的内层节点有限；反而给每次查找加前缀比对。
- **稀疏大窗口**（1 TiB 只碰 1000 页）：键空间 2^28 个页索引，树高约 5。
  随机 1000 页大约产生 4k 个节点、约 2 MiB 节点内存（每节点 528 B）。
  Patricia 压缩能把一元链折掉，量级可能降到一半左右；lazy expansion 也能做到类似效果。
  但这是「1000 页占用 1 TiB 窗口」的极端场景，不是 0.0/0.1 的常态。
- **写路径**：缺页插入通常落在已有分支上；前缀压缩只在碰撞/拆分时增加工作，
  但删除合并会变复杂。H1.5 的 chunk 生命周期内不拆分（`content_tree_draft.md` §3.2），
  合并/拆分需求本来就少，收益进一步打折。

### 9.6 三条路线的 RCU 代价对比

| 路线 | 读路径改动 | 写路径改动 | 未来 RCU 化成本 | H1.5 建议 |
|---|---|---|---|---|
| 剪枝 / 根收缩 | 无 | 无（只摘空节点 / 根下沉） | **低**：加 `retire_node()` 延迟释放即可 | **做** |
| lazy expansion | 槽位多一种 shortcut 类型；查找比对完整键/范围 | 碰撞时构建新子树并单指针发布；删除剩一条时回退为 shortcut | **中**：节点不可变 + 单指针发布 + 延迟回收；要处理 shortcut 与多 order 的交互 | **先测，必要时 H2 做** |
| Patricia 前缀压缩 | 每层比对/跳过前缀；可能需要重试 | 拆分/合并压缩边；原地改前缀或全路径 COW | **高**：要么全路径 COW（写放大），要么 level/retry（读路径复杂化） | **不做** |

### 9.7 如果将来要加压缩，推荐 lazy expansion 而不是前缀压缩

lazy expansion 的 RCU 友好版本可以这样约束：

1. **节点发布后不可变**：`shift`、槽位数组、shortcut 头都不在原地改。
2. **结构变化 = 构建新子树 + 一个父槽原子发布**：
   - 插入第二个键到 shortcut 槽：在锁外/锁内构建包含旧 entry 与新 entry 的新子树，
     最后一次 `rcu_assign_pointer(parent_slot, new_subtree)` 发布；
   - 删除后只剩一个 entry：把父槽替换为指向该 entry 的 shortcut；
   - 旧节点/旧 shortcut 进 retired 链，grace period 后释放。
3. **查找不重试**：shortcut 里带完整键或 `[start, start+2^order)` 范围，
   查到时比对一次；不匹配返回 null。没有「读到中间态再重试」。
4. **多 order**：shortcut 记录 entry 的起始键与 order；展开时把大 entry 放回
   order 对齐层并生成 sibling 链。这是主要测试成本。

它仍然不是免费的：shortcut 类型、覆盖范围比对、展开/回退、与 sibling 的交互，
都要单独设计和混沌测试。所以不建议塞进 H1.5 的「零行为变化」跳里。

### 9.8 对 H1.5 的最终建议

1. **H1.5 只做剪枝 + 根收缩**，不做 Patricia 前缀压缩，也不做 lazy expansion。
2. **节点 `shift` 发布后不可变**，所有结构变化只通过「父槽单指针发布」完成；
   这条从第一天就守住，未来 RCU 才不用返工。
3. **释放集中到 `retire_node()` 抽象**：H1.5 内部直接 `delete`；未来 RCU 化时把它改成
   `call_rcu()` / retired 链，只改轮子内部，不动 content_tree 调用方。
   不要求在 H1.5 就给节点加 `rcu_head` 字段（16 B）；先留好单一释放入口，
   未来加字段或 wrapper 都属于轮子内部布局变更。
4. **H1.5-d/e 记录稀疏窗口实测**（节点数、节点内存、树高）。若确实不可接受，
   在 H2 单独立项做 lazy expansion；不要回头改 H1.5 的树核心。
5. 如果设计方仍要求 H1.5 内加压缩：**选 lazy expansion，不选前缀压缩**；
   并接受它不再是「零行为变化」跳，需要单独的 WP 和混沌测试。

---

## 10. 参考

### 10.1 Linux 源码

- `lib/xarray.c`
  - `xas_start` / `xas_descend` / `xas_load`：182–253
  - `xa_node_free` / `xas_nomem`：256–357
  - `xas_max` / `xas_expand`：410–630
  - `xas_create` / `xas_create_range`：640–760
  - `xas_store`：771–856
  - `xas_find` / `xas_find_conflict`：1381–1600
- `include/linux/xarray.h`
  - `XA_CHUNK_SHIFT/SIZE/MASK`：1153–1159
  - `struct xa_node`：1164–1185
  - `xa_mk_node` / `xa_mk_sibling` / `xa_is_node` / `xa_is_sibling`：1256–1294
  - `XA_STATE_ORDER` / `xas_set_order`：1410–1420
- `Documentation/core-api/xarray.rst`
  - 多 index 语义：460–505
  - 范围 tie 省内存：约 460 行
- `include/linux/generic-radix-tree.h`（对照：定长页数组、无 order 支持，不采用）

### 10.2 本仓

- `Docs/MemoryManagement/content_tree_draft.md` §3.1/§3.2/§4/§10
- `Docs/MemoryManagement/h1_de_proxy_draft.md`
- `Docs/LockDiscipline.md` §3.3/§3.4.1
- `src/include/ummu/content_tree.h`、`src/include/ummu/chunk.h`
- `src/include/lib/Ktemplats.h`（RBTree 现状）
- `tests/host/rbtree_intrusive_test.cpp`（宿主混沌测试范式）

### 10.3 外部资料（路径压缩 / RCU）

- V. Leis et al., *The Adaptive Radix Tree: ARTful Indexing for Main-Memory Databases*,
  §E "Collapsing Inner Nodes"（lazy expansion vs path compression；短整数键上压缩可能反而费空间）。
- V. Leis et al., *The ART of Practical Synchronization*（ROWEX），§4.2 "ROWEX for ART"：
  原话「安装新节点与截断前缀无法在单个操作里完成，读者可能看到中间态」；
  用 `level` + 原子打包 prefix/length 解决。
- M. Wilcox, *Replacing the Radix Tree*（LCA 2018）：
  radix tree 的特征是「grow/shrink, never rebalanced, RCU-safe」。
- Linux XArray 文档：XArray 适合密集索引，靠 RCU 无锁查找；
  不采用 Patricia 前缀压缩。
