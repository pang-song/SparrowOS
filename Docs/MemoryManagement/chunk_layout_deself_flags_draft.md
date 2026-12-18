# chunk 去自描述化 + 头部 u64 flags 布局 — 设计草案

> 草案 — 2026-12-17。**这是 draft，不是契约。**
> 本文是给独立执行 agent 的实现任务书：只依赖本文件与仓库现状，不依赖作者上下文。
> 设计方已拍板的方向：
> 1. 删除 `chunk.in_window_pfn` 自描述；窗口内偏移由页索引（基数树）的键路径承载。
> 2. 头部 u64 重新划分：`[0:5] order`、`[6:11] state`、`[12:23] 12-bit 正交 flags`、`[24:63] 保留`（恒 0）。
> 3. 布局常量与 flags/state/order 一律通过 C++ 风格 `constexpr` 常量 + 访问器函数读取/改写，禁止调用方直接碰裸位域。
> 4. 本轮**只做布局/去自描述化与下游接口迁移**；`dirty/writeback/uptodate/accessed` 等正交位的业务消费者（bdev 页缓存等）后续切片再落，本轮只定义位与访问器，`detached` 位在本轮即被使用（见 §6）。

关联文档：

- `Docs/MemoryManagement/content_tree_draft.md`（content_tree / chunk 页元数据定位）
- `Docs/MemoryManagement/h1_5_xarray_draft.md`（XArray 页索引历史设计）
- `Docs/LockDiscipline.md`（本轮不新增锁，不改锁序；见 §8）

当前代码基线参考：

- `src/include/ummu/chunk.h`
- `src/include/ummu/page_index.h`
- `src/include/lib/xarray.h`
- `src/ummu/ummu.cpp`
- `src/vfs/private_file.cpp`
- `src/vfs/inode_host.cpp`
- `src/fs/tmpfs/pages.cpp`
- `src/user/ummu_fault_default.cpp`

---

## 0. 一句话

> **`chunk` 不再记住“我挂在哪一页偏移”；偏移只在 `page_index_t` 的树键/遍历回调里存在。腾出的头部 u64 变成“order/state/flags”元数据字，访问一律走 `constexpr` 常量与成员函数。**

---

## 1. 非目标（本轮不做）

1. 不实现 bdev/address_space 的 dirty 写回、writeback 状态机、kswapd 回收；只预留并定义 flags 位。
2. 不实现 swap-in/swap-out、不改变 `UMMU_CHUNK_SWAPPED / FAULTING / BORROWED` 的原有生命周期语义。
3. 不改锁类型、不加锁、不改 `Docs/LockDiscipline.md` 的锁序；meta/flags 的读写沿用调用方已有的 `content_host_t::lock` / `i_lock` 临界区（见 §8）。
4. 不保留 `in_window_pfn` / `in_window_off()` / `set_in_window_off()` 兼容垫片；目标是一次迁移到位，避免双真相。
5. 不改历史草案（`h1_5_xarray_draft.md` 等）的正文；代码注释同步即可。`content_tree_draft.md` 若与其他工作冲突，本轮不强行大改，仅在本文件记录新真值。

---

## 2. 新的 `chunk` 结构体与元数据字布局

### 2.1 头部 64-bit 布局（唯一真值）

`chunk` 的第一个 8 字节成员是一个元数据字，按小端位编号（GCC x86_64 小端，位号为 LSB=0）：

| 位段 | 宽度 | 含义 |
|---|---:|---|
| `[0:5]` | 6 | `order`：伙伴 order，chunk 覆盖 `2^order` 个连续 4K 页；仅 0..63 有效 |
| `[6:11]` | 6 | `state`：`chunk_state` 枚举（当前 0..3） |
| `[12:23]` | 12 | `flags`：正交状态位，逻辑 bit 0..11（见 §2.3） |
| `[24:63]` | 40 | 保留，**必须恒为 0**；本轮不得读写 |

说明：

- `state` 是**存储/归属状态**（`resident / swapped / faulting / borrowed`），仍按现有代码分支语义使用；`flags` 是与其正交的位（dirty、writeback、locked 等），不得把 dirty 等塞回 `state` 枚举。
- 去掉 `in_window_pfn` 后，chunk **不携带任何窗口偏移**；页索引键是唯一偏移真值。
- 结构体总大小仍保持 `32` 字节：

```
raw_meta       u64  8
real_address   u64  8
map_count      u32  4
pin_count      u32  4
borrow_count   u32  4
                    ----- 28 + padding 4 = 32
```

### 2.2 `chunk.h` 目标形状（执行 agent 按此命名/布局落地）

必须使用 C++ 风格（`enum class` / `namespace` / `inline constexpr` / 成员函数），不要沿用 C 风格宏或裸字段读写：

```cpp
namespace ummu::chunk_meta {
inline constexpr uint64_t kOrderShift = 0;
inline constexpr uint64_t kOrderBits  = 6;
inline constexpr uint64_t kOrderMask  =
    ((1ull << kOrderBits) - 1) << kOrderShift;          // [0:5]

inline constexpr uint64_t kStateShift = 6;
inline constexpr uint64_t kStateBits  = 6;
inline constexpr uint64_t kStateMask  =
    ((1ull << kStateBits) - 1) << kStateShift;          // [6:11]

inline constexpr uint64_t kFlagShift  = 12;
inline constexpr uint64_t kFlagBits   = 12;
inline constexpr uint64_t kFlagMask   =
    ((1ull << kFlagBits) - 1) << kFlagShift;            // [12:23]

inline constexpr uint64_t kReservedShift = 24;
inline constexpr uint64_t kReservedMask  = ~0ull << kReservedShift; // [24:63] must stay 0
} // namespace ummu::chunk_meta

namespace ummu {
enum class chunk_state : uint8_t {
    resident = 0,
    swapped  = 1,
    faulting = 2,
    borrowed = 3,
};

namespace chunk_flags {
inline constexpr uint16_t kDirty     = 1u << 0; // 逻辑 bit 0 -> 字位 12
inline constexpr uint16_t kWriteback = 1u << 1; // 逻辑 bit 1 -> 字位 13
inline constexpr uint16_t kUptodate  = 1u << 2; // 逻辑 bit 2 -> 字位 14
inline constexpr uint16_t kAccessed  = 1u << 3; // 逻辑 bit 3 -> 字位 15
inline constexpr uint16_t kDetached  = 1u << 4; // 逻辑 bit 4 -> 字位 16
inline constexpr uint16_t kUsedMask  =
    kDirty | kWriteback | kUptodate | kAccessed | kDetached;
inline constexpr uint16_t kReservedMask =
    static_cast<uint16_t>(0x0FFFu & ~kUsedMask); // 逻辑 bit 5..11 保留，恒 0
} // namespace chunk_flags
} // namespace ummu

struct chunk {
    /* 元数据字。仅允许本结构的访问器读写；调用方禁止直接碰 raw_meta。
     * 默认值 0 = order 0 / state resident(0) / flags 0。
     * 布局 [0:5] order, [6:11] state, [12:23] flags, [24:63] 保留=0。 */
    uint64_t raw_meta = 0;

    uint64_t real_address = 0;
    uint32_t map_count    = 0;
    uint32_t pin_count    = 0;
    uint32_t borrow_count = 0;

    constexpr uint8_t order() const noexcept
    {
        return static_cast<uint8_t>(
            (raw_meta & ummu::chunk_meta::kOrderMask) >>
            ummu::chunk_meta::kOrderShift);
    }
    constexpr void set_order(uint8_t order) noexcept
    {
        raw_meta = (raw_meta & ~ummu::chunk_meta::kOrderMask) |
                   ((static_cast<uint64_t>(order) <<
                     ummu::chunk_meta::kOrderShift) &
                    ummu::chunk_meta::kOrderMask);
    }

    constexpr ummu::chunk_state state() const noexcept
    {
        return static_cast<ummu::chunk_state>(
            (raw_meta & ummu::chunk_meta::kStateMask) >>
            ummu::chunk_meta::kStateShift);
    }
    constexpr void set_state(ummu::chunk_state s) noexcept
    {
        raw_meta = (raw_meta & ~ummu::chunk_meta::kStateMask) |
                   ((static_cast<uint64_t>(s) <<
                     ummu::chunk_meta::kStateShift) &
                    ummu::chunk_meta::kStateMask);
    }

    constexpr uint16_t flags() const noexcept
    {
        return static_cast<uint16_t>(
            (raw_meta & ummu::chunk_meta::kFlagMask) >>
            ummu::chunk_meta::kFlagShift);
    }
    constexpr bool has_flag(uint16_t flag) const noexcept
    {
        return (flags() & flag) != 0;
    }
    constexpr void add_flag(uint16_t flag) noexcept
    {
        raw_meta |= (static_cast<uint64_t>(flag) <<
                     ummu::chunk_meta::kFlagShift) &
                    ummu::chunk_meta::kFlagMask;
    }
    constexpr void clear_flag(uint16_t flag) noexcept
    {
        raw_meta &= ~((static_cast<uint64_t>(flag) <<
                       ummu::chunk_meta::kFlagShift) &
                      ummu::chunk_meta::kFlagMask);
    }
    constexpr void set_flag(uint16_t flag, bool on) noexcept
    {
        if (on) add_flag(flag); else clear_flag(flag);
    }
};

static_assert(sizeof(chunk) == 32, "chunk packed layout changed");
static_assert(sizeof(chunk*) <= sizeof(uint64_t),
              "chunk.real_address cannot hold a source chunk pointer");
static_assert(ummu::chunk_meta::kOrderMask == 0x3Full, "order bit range drift");
static_assert(ummu::chunk_meta::kStateMask == 0xFC0ull, "state bit range drift");
static_assert(ummu::chunk_meta::kFlagMask  == 0xFFF000ull, "flag bit range drift");
```

实现细节：

- `chunk_borrow_source / chunk_phys_base` 改用 `c.state()` 与 `src->state()`；`real_address` 语义不变。
- 删除 `in_window_off()` / `set_in_window_off()` / `chunk_cmp()`（`chunk_cmp` 当前全仓无调用，旧 RBTree 已退役）。
- 删除旧 `enum ummu_chunk_state_t` 与 `UMMU_CHUNK_*` 常量；统一迁移到 `ummu::chunk_state::*`。
- 访问器都是 `constexpr`/`noexcept`；不做 assert/异常（内核 freestanding）；超出位宽的输入按掩码截断，由调用方保证合法值。
- `state` 的 6 bit 编码中 4..63 预留给未来状态；`flags` 中 `kReservedMask` 的位禁止置 1；测试必须断言保留位为 0。
- `chunk` 无用户自定义构造/析构；`new chunk{}` 仍合法，并得到 `raw_meta=0`（state=resident、order=0、flags=0）。

### 2.3 12-bit 正交 flags 分配

| 逻辑 bit | 字位 | 常量 | 含义 / 使用约定 |
|---:|---:|---|---|
| 0 | 12 | `chunk_flags::kDirty` | 页内容相对背衬已修改、待回写（bdev/RavenFS 消费；本轮只定义） |
| 1 | 13 | `chunk_flags::kWriteback` | 写回 I/O 在途；持有期间不得释放/驱逐该 chunk（bdev/RavenFS 消费；本轮只定义） |
| 2 | 14 | `chunk_flags::kUptodate` | 页内容已完整有效；读取/填充成功后置位，读失败不置位（本轮只定义） |
| 3 | 15 | `chunk_flags::kAccessed` | 访问/热度提示（未来 reclaim/LRU 政策消费；本轮只定义） |
| 4 | 16 | `chunk_flags::kDetached` | 记录已从所属 `page_index` 摘除但仍存活（被 pin/延迟退休）；**本轮即使用**（见 §6） |
| 5..11 | 17..23 | `chunk_flags::kReservedMask` | 保留，恒 0；启用前必须先改本文件并明确消费者/测试 |

> 2026-12-17 设计方拍板：删除 `kLocked` 位。不设 per-chunk 锁位；页/树互斥由 `content_host_t::lock` / content_tree 锁 + `state` / `kWriteback` / `pin_count` 承担。

---

## 3. `XArray` 与 `page_index_t` 的键接口（关键前提）

### 3.1 为什么要改

当前 `XArray` 的键来自 entry 自身：

- `XArray::insert(T* entry, unsigned order)` 内部调用 `KeyOf::key(*entry)`；
- `XArray::walk` 只把 `T&` 传给回调，不传 `entry_start`；
- `find(index)` 只返回 `T*`，不返回 entry 的起始 key（多 order 时起点可能早于 `index`）。

去掉 `in_window_pfn` 后，**偏移必须由树 API 携带**。否则 `insert` 无法知道放哪个键，遍历几何也无法计算。这一节是本改动的 API 契约，必须与 `chunk.h` 同一 commit 落地。

### 3.2 目标 `Ktemplats::XArray<T>` API

将通用 XArray 改成显式键 API，删除 `KeyOf` 模板参数（全仓只有 `page_index.h` 与 `tests/host/xarray_test.cpp` 使用 XArray；一并迁移）：

```cpp
template <typename T>
class XArray {
public:
    // 显式键插入；key 单位为树索引（page_index 负责把字节偏移 >> 12）。
    bool insert(T* entry, uint64_t key, unsigned order);

    // 查找覆盖 index 的 entry；out_key 返回该 entry 的起始 key（多 order 为起点）。
    T* find(uint64_t index) const;
    T* find_with_key(uint64_t index, uint64_t* out_key) const;

    // 按起点 key 删整块；返回被摘下的 entry。
    T* erase(uint64_t index);

    template <typename Fn>
    void for_each(Fn fn) const;              // fn(uint64_t entry_start_key, T&)

    template <typename Fn>
    void for_each_range(uint64_t start, uint64_t len, Fn fn) const; // 同上

    void clear();
    uint64_t nr_entries() const;
    bool empty() const;
    unsigned height() const;
};
```

实现要求：

- `insert(entry, key, order)` 使用传入 `key` 做现有 `valid_order` / `find_conflict` / 对齐/节点扩展逻辑；冲突/失败时树不变。
- `for_each` 回调收到的 key 是 entry 的**起始索引**（`walk()` 里现有 `entry_start` 变量）；多 order 的 sibling 槽不会重复回调；`for_each_range` 命中范围内任意索引时，回调仍传 entry 起始 key（不是请求的 start）。
- 回调允许在内部 delete entry（现有 XArray 契约）；回调返回后不再解引用 entry；key 按值传递，删除 entry 不影响 key。
- `find_with_key` 必须返回 entry 起始索引；沿路径下降时记录 `base`，若命中 sibling 用 head 槽计算 `entry_start = base + (head << node->shift)`。找不到返回 `nullptr`，且不修改 `*out_key`（或设为 0，二选一并写注释；调用方不得依赖 miss 时的值）。
- `xarray_test.cpp` 迁移为 `XArray<rec>`：所有 `insert(&r, order)` 改为 `insert(&r, r.key, order)`；回调签名改为 `(uint64_t key, rec& r)`（用不到 key 也要显式接收）；原有测试断言全绿。

### 3.3 目标 `page_index_t` API

`src/include/ummu/page_index.h` 删除 `chunk_key`；`impl_` 改为 `Ktemplats::XArray<chunk>`。对外仍用**字节偏移**（4K 对齐），内部换算 `off >> 12`：

```cpp
struct page_index_t {
    chunk* find(uint64_t off);
    const chunk* find(uint64_t off) const;

    /* 返回覆盖 off 的 chunk，并把该 entry 的实际起始字节偏移写入 *out_off。
     * off 参数与 out_off 均为字节偏移；out_off 指向 chunk 基址（4K 对齐）。 */
    chunk* find_with_key(uint64_t off, uint64_t* out_off);
    const chunk* find_with_key(uint64_t off, uint64_t* out_off) const;

    /* 插入：off 必须是 4K 对齐的 chunk 基址；c->order() 参与多 index 覆盖。
     * 失败（键冲突/分配失败/非法对齐）返回 false，树不变。 */
    bool insert(uint64_t off, chunk* c);

    chunk* erase(uint64_t off);
    void clear();
    uint64_t nr_entries() const;

    /* 回调参数：chunk 起始字节偏移（已由 key << 12 换算），chunk&。返回 false 提前停止。 */
    template <typename Fn> void for_each(Fn fn);
    template <typename Fn> void for_each_range(uint64_t start, uint64_t len, Fn fn);
    bool has_conflict(uint64_t off, unsigned order) const;
};
```

注意：

- `for_each` / `for_each_range` 所有现有调用方都必须改成新回调签名 `(uint64_t off, chunk& c)`；不要保留旧单参数重载，避免遗漏或默默丢 key。
- 插入后再修改 `c->order()` 是禁止的（XArray 键覆盖范围会与树槽不符）；需要改 order 必须先 erase 再 insert。
- `content_host_tree()` 布局约定与 `content_tree` 内联不变；`page_index_t` 仍不自带锁，调用方持 `content_host_t::lock`。
- 可保留 `find(off)` 为 `find_with_key(off, nullptr)` 的薄包装。

---

## 4. 下游逐文件迁移清单

> 通用替换规则（先按规则做，再逐文件处理语义点）：

1. `c->state` / `c.state` 读 → `c->state()` / `c.state()`。
2. `c->state = x` → `c->set_state(ummu::chunk_state::x)`；旧枚举 `UMMU_CHUNK_RESIDENT / SWAPPED / FAULTING / BORROWED` 分别换成 `ummu::chunk_state::resident / swapped / faulting / borrowed`。
3. `c->order` / `c.order` 读 → `c->order()` / `c.order()`；赋值 → `c->set_order(0)` / `c->set_order(static_cast<uint8_t>(o))` 等。
4. `nc->set_in_window_off(off); ... pages.insert(nc);` → 删除 set 调用，改为 `pages.insert(off, nc);`。
5. `pages.for_each([&](chunk& c) { ... })` → `pages.for_each([&](uint64_t off, chunk& c) { ... })`；`erase(c.in_window_off())` 改为收集/使用 `off`（或 `keys[i]`）。
6. `chunk_cmp` / `chunk_key` / `in_window_pfn` / `in_window_off` / `set_in_window_off` 全仓最终零残留（`grep` 验收见 §9）。
7. 不得顺手改其他无关字段类型/命名；不改 `real_address` / `map_count` / `pin_count` / `borrow_count` 语义。

### 4.1 `src/include/ummu/chunk.h`

按 §2 重写头部、枚举、访问器；更新文件头注释说明“窗口偏移归 `page_index` 键，不在 chunk 内”；保留/更新 `chunk_borrow_source`、`chunk_phys_base`、`chunk_map_count_add/sub`；删除 `chunk_cmp`。

### 4.2 `src/include/ummu/page_index.h`

按 §3.3 重写。删除 `chunk_key` 与旧 `insert(chunk*)`。

### 4.3 `src/include/lib/xarray.h`

按 §3.2 改造通用容器；同步 `tests/host/xarray_test.cpp`。XArray 文件头注释中“KeyOf 约定 / entry 进树后 key 必须保持不变”要改为“显式 key / entry 进树后其 key 不可变”。

### 4.4 `src/ummu/ummu.cpp`

当前关键位置与改法（按符号定位，行号会随改动漂移）：

- `retire_chunk()`：`c->state == UMMU_CHUNK_RESIDENT` → `c->state() == ummu::chunk_state::resident`；`c->order` 两次读 → `c->order()`。
- `pure_mem_release()`：`tree.pages.for_each([&](chunk& c) { ... })` → 新回调 `(uint64_t off, chunk& c)`（off 不使用，显式 `(void)off;` 防警告）；`retire_chunk(&c, true)` 在回调里 delete c 是现有允许行为；key 是值，不影响删除安全。
- `pure_mem_chunk_load_or_found()`：
  - `hit->state` → `hit->state()`；
  - `new chunk{}` 后删除 `set_in_window_off(base)`；`c->set_order(static_cast<uint8_t>(o)); c->set_state(ummu::chunk_state::resident);`
  - `p->tree.pages.insert(c)` → `p->tree.pages.insert(base, c)`。
- `ummu_chunk_put()`（**关键语义点**）：
  - 当前靠 `pages.find(c->in_window_off())` 判断 BORROWED alias 是否已从树摘除；
  - 改为检查 `c->has_flag(ummu::chunk_flags::kDetached)`（见 §6）。条件变为：`c->state()==borrowed && pin_count==0 && map_count==0 && c->has_flag(kDetached)`。
  - 不允许再通过 chunk 自身取 offset 查树。
- `ummu_faultin_page()`：`c->order` → `c->order()`；`c->state` → `c->state()`；`req->c` 等字段不变；对 `borrow_map_commit` 回调签名保持现状（实现侧改用 detached flag，见 §6）。
- `ummu_host_scan_resident()`：`pages.for_each_range(scan_from, off_hi - scan_from, [&](uint64_t off, chunk& c) { ... })`；删除 `const uint64_t off = c.in_window_off();`，直接使用回调的 `off`；`c.order`/`c.state` 用访问器；`out[n].off = off` 语义不变。
- `host_unmap_collect_locked()`：回调 `(uint64_t c_lo, chunk& c)`，几何用 `c_lo` / `c.order()` / `c.state()`；写入 `t.chunk_off = c_lo`。
- `ummu_host_unmap_range_filtered()` 的计数 lambda（约在 1114 附近）：同样用回调 key 做 `c_lo` 与 `c.order()`。
- `ummu_interval_unmap_range()`：这里当前把 `chunk` **按值拷贝**到 `chunk batch[]`（用于锁外快照）。去掉自带 offset 后，必须改成带键快照，例如：
  ```cpp
  struct interval_chunk_snap { uint64_t off; chunk c; };
  interval_chunk_snap batch[kIntervalChunkBatch];
  tree->pages.for_each([&](uint64_t off, chunk& c) { ... batch[n++] = {off, c}; ... });
  ```
  geometry 用 `batch[i].off` 和 `batch[i].c.order()`；`unmap_sub_chunk_map_count(host, c_lo, cleared)` 仍用 `c_lo`（现为 key）。
- `ummu_proxy_sweep_holes()`：遍历回调 `(uint64_t off, chunk& c)`；收集 `victims` 同时收集 `victim_keys`；`proxy_rmap_covers(host, off)`；erase 用对应 key；如摘除的是 BORROWED，按 §6 在锁内置 `kDetached`（即便随后锁外走 `retire_borrowed` 也保持不变量）。

### 4.5 `src/vfs/private_file.cpp`

这是语义依赖最重的文件，逐点处理：

- `classify_pf_hit` / 各处状态判断：全部改 `state()` + `ummu::chunk_state::*`；`order()` 同理。
- `private_file_borrow_alias()`：
  - 源查找 `sc` 后原检查 `sc->in_window_off() == src_off` → 改用 `src->tree.pages.find_with_key(src_off, &found_off)` 并校验 `found_off == src_off`（同时保留 `order()==0`）；或明确省略为 `order()==0`+`find` 覆盖语义，推荐 `find_with_key`。
  - 删除 `alias->set_in_window_off(off)`；改 `alias->set_state(borrowed); alias->set_order(0);`
  - `pf->tree.pages.insert(alias)` → `insert(off, alias)`。
  - `alias->borrow_count = 0; map_count = 0; pin_count = 0;` 保留（flags 默认 0）。
- `private_file_drop_borrowed_range()`：
  - 遍历回调 `(uint64_t c_lo, chunk& c)`，`c.order()`；收集 `victims[]` 时同时收集 `keys[]`；`erase(keys[i])`。
  - 对 `pin_count != 0 || map_count != 0` 的延迟退休 alias，在锁内 `c->add_flag(ummu::chunk_flags::kDetached)`（必须在 host.lock 内）；立即归还/删除的 alias 加不加均可，为统一也可加。
- `private_file_load_impl()`：
  - 删除 `nc->set_in_window_off(off)`，改 `nc->set_state(resident); nc->set_order(0);`
  - `pf->tree.pages.insert(nc)` → `insert(off, nc)`。
- `private_file_release()`：
  - 遍历回调 `(uint64_t key, chunk& c)`，收集 `batch[]` 与 `batch_keys[]`；erase 用 `batch_keys[i]`。
  - 延迟退休 BORROWED（pin/map 非零）锁内置 `kDetached`；释放 RESIDENT 计算 `kPageSize << c->order()`。
  - 注意 `pf->tree.pages.clear()` 前所有 chunk 已摘；不依赖 chunk 偏移。
- `private_file_retire_borrowed()`：状态用访问器；不需要 offset；不变更 detached 语义（记录随后 delete）。
- `private_file_borrow_map_commit()`（**关键语义点**）：
  - 原 `chunk* live = pf->tree.pages.find(c->in_window_off()); if (live != c) return false;`
  - 改为在已有 `h->lock` 临界区内检查 `c->has_flag(ummu::chunk_flags::kDetached)`：命中则 `return false;`；其余状态/借闸校验保持。
  - 这要求所有摘 BORROWED alias 的路径都在同一 `host.lock` 下置 `kDetached`（§6 清单）。
- `private_file_chunk_cow_break()`：
  - 状态/order 访问器；源 resident 查找的 `sc->in_window_off() == src_off` 同 borrow_alias（改用 `find_with_key` 或保留 `order()==0` 语义并补 key 校验）。
  - `nc->set_state(resident); nc->set_order(0);`；`pf->tree.pages.insert(off, nc)`。
  - **回滚细节**：提交路径先 `erase(off)` 再 `insert(nc)`；若 `insert(nc)` 失败要 `insert(cur)` 把 alias 放回，此时不得给 `cur` 置 `kDetached`；只有在 `insert(nc)` 成功、alias 真正离树后才在锁内按延迟退休路径给 `cur` 置 `kDetached`（见 `retire_detached_alias_locked` 改造）。
- `private_file_premap_borrow()`（约 1264 行）：
  - 原用 `sc->in_window_off()` 计算 `c_lo`；`ummu_resident_snap` 已有 `snaps[i].off`（`ummu.h:281`），改为 `const uint64_t c_lo = snaps[i].off;`；`sc->state()/order()`。
  - `ummu_chunk_put` 消费扫描 pin 的路径不变。
- 其余 `find()` 调用：`find()` 仍返回覆盖 off 的 `chunk*`，状态访问器替换即可；若需要精确起点（当前仅上述两处）用 `find_with_key`。

### 4.6 `src/vfs/inode_host.cpp`

- `chunk_load_or_found()`：`hit->state()` / `again->state()`；`nc->set_order(0); nc->set_state(resident)`；删除 `set_in_window_off`；`pages.insert(off, nc)`。
- `chunk_lookup_resident()`：`hit->state()`。
- `vfs_inode_premap_resident()`：
  - 遍历 `ummu_host_scan_resident` 的 `snaps[i]`：`c->state()`、`c->order()`；`c_lo` 改为 `snaps[i].off`（已有字段），不再调用 `c->in_window_off()`；`cbytes`/`c_hi` 计算不变。
  - `ummu_chunk_put(host, c, 0)` 不变。

### 4.7 `src/fs/tmpfs/pages.cpp`

- 所有 `state`/`order` 访问器替换；`find_pin_locked`、`tmpfs_chunk_get`、`release_chunk`、`pages_write` 状态检查。
- `tmpfs_chunk_get()`：删除 `nc->set_in_window_off(page_off)`；`nc->set_order(0); nc->set_state(resident);`；`ino->tree.pages.insert(nc)`（within_size 与普通分支两处）→ `insert(page_off, nc)`。
- `erase_chunks_ge()` / `erase_chunks_in()`：
  - 回调 `(uint64_t off, chunk& c)`；比较 `off < start_off` / `off ∈ [start,end)`；
  - 增加本地 `uint64_t keys[kEraseBatch/ cap]`，收集 `out[i]=&c`, `keys[i]=off`；随后 `out[i] = ino->tree.pages.erase(keys[i])`（函数签名目前返回 chunk*，保持；调用方只在 out 里用 chunk*）。注意 cap 是参数，可用固定局部数组并断言 cap ≤ kEraseBatch/相应上限；或改签名同时输出 keys；选择最小改动且不越界，文档要求明确：使用 `uint64_t key` 数组大小与 out/ cap 一致（按调用点 cap 最大 `kEraseBatch=16`）。
- `zero_range` / `tmpfs_read/write` 等只按 `page_off` find，不依赖 chunk offset；只需访问器替换。
- `tmpfs_fallocate` / `tmpfs_truncate` 等状态访问器替换。

### 4.8 `src/user/ummu_fault_default.cpp`

- `present_write_target_valid()`：`state()` / `order()`；`chunk_borrow_source` 返回值状态访问器。其余不变。

### 4.9 测试文件

所有测试按通用规则迁移，重点：

- `tests/host/xarray_test.cpp`：按 §3.2 改 XArray 模板实例与全部 insert/回调调用；ASAN+UBSAN 命令见 §9。
- `tests/host/premap_resident_host_test.cpp`：
  - `insert_chunk()`：不再 `set_in_window_off`；参数 `off` 传给 `pages.insert(off,c)`；`c->set_order(0); c->set_state(st);`
  - `clear_tree()` 回调接收 key 并 `erase(key)`；
  - 直接 `new chunk{}` 的 r/n 构造：`insert(0, r)` / `insert(kPage, n)`；状态赋值改 `set_state(...)`；
  - 新增 `test_chunk_meta_layout()`（见 §7）并在 `main()` 调用。
- `tests/host/s3a_borrow_host_test.cpp`：构造 `src/owned/alias` 改用 `insert(0, ...)` / `insert(kPage, ...)` / `insert(...)`，状态/order 访问器；遍历 clear 用 key；所有 `->state` 检查改 `->state()==...`。
- `tests/host/s3b_cow_host_test.cpp`、`tests/host/s4_closeout_host_test.cpp`、`tests/host/tmpfs_host_test.cpp`、`tests/host/inode_private_link_host_test.cpp`：状态/order 读取改访问器；测试代码里对 chunk 手工 `src0->state = UMMU_CHUNK_FAULTING` 之类的赋值改 `set_state(...)`；如涉及遍历/插入/erase 则按 key API 迁移。
- 提醒：这些文件里也有 `UMMU_CHUNK_*` 枚举引用；全部替换，不能只编译到的文件改一半。

### 4.10 可能被遗漏的静态检查

- `src/include/ummu/ummu.h`、`src/include/ummu/host.h` 注释提到 `state == UMMU_CHUNK_RESIDENT`、`in_window_off` 等：本轮至少更新触碰到的注释，避免误导；不改 API 签名。
- `src/include/ummu/host.h` 不动结构体字段；`content_host_ops` 保持现状（bdev 的 `evict/sync` 不在本轮）。

---

## 5. 偏移身份替代方案（所有 `for_each` 调用点逐项确认）

执行 agent 必须逐个确认下列文件不再出现 `in_window_off()`；以下列出所有当前使用点（基于 2026-12-17 扫描）：

| 文件 | 原用法 | 新做法 |
|---|---|---|
| `src/fs/tmpfs/pages.cpp`（`erase_chunks_ge`/`erase_chunks_in`） | 遍历取 `c.in_window_off()` 比较并 erase | 回调 key 比较；收集 key 数组；按 key erase |
| `src/vfs/private_file.cpp`（`drop_borrowed_range`） | 遍历取 `c.in_window_off()` 算交集/erase | 回调 key，收集 `(chunk*,key)`，按 key erase |
| `src/vfs/private_file.cpp`（`release`） | 遍历取 `batch[i]->in_window_off()` erase | 回调 key，收集 key 数组，按 key erase |
| `src/vfs/private_file.cpp`（`borrow_alias`/`cow_break` 源精确检查） | `sc->in_window_off() == src_off` | `pages.find_with_key(src_off, &found_off)` 校验 `found_off == src_off` |
| `src/vfs/private_file.cpp`（`premap_borrow`） | `sc->in_window_off()` 算 c_lo | 用 `snaps[i].off` |
| `src/vfs/private_file.cpp`（`borrow_map_commit`） | `find(c->in_window_off()) == c` | 检查 `kDetached` flag |
| `src/vfs/inode_host.cpp`（`premap_resident`） | `c->in_window_off()` 算 c_lo | 用 `snaps[i].off` |
| `src/ummu/ummu.cpp`（`ummu_chunk_put`） | `find(c->in_window_off())` 判 orphan | 检查 `kDetached` flag |
| `src/ummu/ummu.cpp`（`ummu_host_scan_resident`） | 回调里 `c.in_window_off()` 赋 `out[n].off` | 直接用遍历 key `off` |
| `src/ummu/ummu.cpp`（`host_unmap_collect_locked`、filtered count） | `c.in_window_off()` 算 `c_lo` | 直接用遍历 key |
| `src/ummu/ummu.cpp`（`ummu_interval_unmap_range`） | 按值 `chunk batch[]` + `c.in_window_off()` | 改为 `{uint64_t off; chunk c;}` 快照结构 |
| `src/ummu/ummu.cpp`（`ummu_proxy_sweep_holes`） | `proxy_rmap_covers(c.in_window_off())` + erase | 遍历 key + keys 数组 |
| `tests/host/premap_resident_host_test.cpp` / `s3a_borrow_host_test.cpp` | 测试遍历/erase | 同上按 key |

`ummu_host_scan_resident()` 的 `ummu_resident_snap` 已经有 `off` 字段（纯输出值，位于独立快照结构，不是 chunk 自描述），本轮继续使用并把它作为下游 premap 的偏移来源。

---

## 6. `kDetached` 位的精确契约（本轮必须落地）

### 6.1 为什么需要

去自描述后，下面两处只有 `chunk*` 而没有可信 offset（且 chunk 可能已经不在树里），无法再 `pages.find(chunk自身 offset)`：

1. `ummu_chunk_put()` 的 BORROWED 延迟退休判定；
2. `private_file_borrow_map_commit()` 的 live alias 二次校验。

统一用 `chunk_flags::kDetached` 表达“记录已经从所属页索引摘除”。

### 6.2 置位规则

- **只能**在持有对应 `page_index` 的 `content_host_t::lock` 临界区内、且确认 `erase` 成功（或记录确定不会再被重新插回）后调用 `c->add_flag(ummu::chunk_flags::kDetached)`。
- 置位后不得清除、不得重新 `insert` 该记录；若代码在 `erase` 后因失败要回滚 `insert` 原记录（`private_file_chunk_cow_break` 的失败分支），**回滚前不得置位**。
- 必须覆盖的摘除点：
  1. `private_file_drop_borrowed_range()`：erase 成功的 BORROWED alias；若仍在树外存活（延迟退休），置位；
  2. `private_file_release()`：erase 成功的 BORROWED alias（尤其 `pin/map` 非零延迟退休者）置位；
  3. `private_file_chunk_cow_break()`：`insert(nc)` 成功后退出的 alias 若 `pin_count>0` 走 `orphan_borrowed++` 路径，置位；`pin_count==0` 立即退还/删除者也建议置位（保证不变量）；回滚失败分支不置位；
  4. `ummu_proxy_sweep_holes()`：摘除 BORROWED 并走 `retire_borrowed` 时置位（虽然该路径已筛选 pin/map/borrow 为 0，仍保持不变量一致）。
- 其他路径如果摘除 BORROWED alias，也必须遵守此规则；全仓 `UMMU_CHUNK_BORROWED`/`chunk_state::borrowed` 的 `erase` 点要逐一检查。

### 6.3 消费规则

- `ummu_chunk_put(host, c, pte_new)` 在 `host->lock` 内：
  ```cpp
  if (c->state() == ummu::chunk_state::borrowed &&
      c->pin_count == 0 && c->map_count == 0 &&
      c->has_flag(ummu::chunk_flags::kDetached)) {
      orphan = c;
  }
  ```
  锁外仍按现有路径 `host->ops->retire_borrowed(host, orphan)` 或 delete。
- `private_file_borrow_map_commit(h, c, pte_new)` 在 `h->lock` 内：
  - 先检查 `c->state()==borrowed`、`!c->has_flag(kDetached)`、`classify_pf_hit(c)==borrowed`、源 inode 借闸 `i_borrow_hold == 0`；
  - 不再调用 `pf->tree.pages.find(c->in_window_off())`。
- `kDetached` 仅对“已离树但仍存活”的记录有意义；对仍在树中的普通 chunk 必须为 0（测试可断言）。

---

## 7. 必须新增的布局测试

在 `tests/host/premap_resident_host_test.cpp` 增加 `test_chunk_meta_layout()`，由 `main()` 调用，至少覆盖：

1. `sizeof(chunk) == 32` 编译期已由 static_assert 保证；
2. 新建 `chunk c{}`：`order()==0`、`state()==resident`、`flags()==0`、`raw_meta==0`；
3. 逐位设置：
   - `set_order(0x3F)` 后 `order()==0x3F`，且 `state()/flags()` 不变；`set_order(0)`；
   - 对 `resident/swapped/faulting/borrowed` 四个状态往返，且不影响 order/flags；
   - 遍历 `chunk_flags::kDirty/kWriteback/kUptodate/kAccessed/kDetached`：`add_flag` 后 `has_flag` 为真且其他位不变；`set_flag(flag,false)`/`clear_flag` 后为假；
   - `flags()` 不泄漏 `order/state` 位；`raw_meta >> 24 == 0` 始终成立（保留位为零）；
4. 断言 `chunk_flags::kReservedMask` 非零且 `kUsedMask | kReservedMask == 0x0FFF`（可按实现常量校验）。

注意：以上是运行期断言；`static_assert` 的位段掩码校验按 §2.2 放在 `chunk.h`。

---

## 8. 锁与并发纪律（不得改变）

- 原有约定：`chunk` 的页树/状态/flags 修改由所属 host 的 `content_host_t::lock` 保护（`ummu_chunk_put`、private_file 的 erase/insert、`inode_host`、tmpfs chunk helper 都在该锁内或持锁短临界区）；`state/order/flags` 的读改写必须保持原有锁边界，**不得**为了访问器新增/外提锁。
- 新建 chunk 在入树前（锁外）初始化 `set_order/set_state` 允许；入树后修改 `order` 禁止；`state`/`flags` 的修改按调用点既有锁保护。
- 不新增锁类型、不改 `Docs/LockDiscipline.md` 中的锁序；`kDetached` 置位与 `erase` 同锁内完成，保证与 `ummu_chunk_put`/`borrow_map_commit` 的 `host->lock` 互斥。
- `chunk` 仍是 32 字节、POD/可平凡拷贝；`ummu_interval_unmap_range` 的带键快照 `chunk c` 值拷贝是安全的（无指针自身引用），但不得复制后在 chunk 上找偏移。

---

## 9. 验收清单与执行顺序

### 9.1 建议执行顺序（同一逻辑变更，单 commit；若需拆，必须保持每一跳可编译）

1. 改 `chunk.h`：布局/常量/枚举/访问器/删除自描述接口/`chunk_cmp`。
2. 改 `xarray.h` + `page_index.h`：显式 key API + key-aware 遍历/`find_with_key`。
3. 机械迁移核心实现：`ummu.cpp`、`private_file.cpp`、`inode_host.cpp`、`tmpfs/pages.cpp`、`ummu_fault_default.cpp`（同时落地 `kDetached` 置位/消费规则与 key 快照）。
4. 迁移测试：`xarray_test.cpp`、`premap_resident_host_test.cpp`、`s3a_borrow_host_test.cpp`、`s3b_cow_host_test.cpp`、`s4_closeout_host_test.cpp`、`tmpfs_host_test.cpp`、`inode_private_link_host_test.cpp`。
5. 新增 `test_chunk_meta_layout()`；全仓 grep 清零；编译/测试/TCG 验证。

### 9.2 搜索清零验收

执行后以下 grep 应只剩本文档或历史文档（源码树必须为空）：

```sh
grep -rn "in_window_pfn\|in_window_off\|set_in_window_off\|chunk_key\|chunk_cmp" src --include='*.h' --include='*.cpp'
grep -rn "UMMU_CHUNK_" src --include='*.h' --include='*.cpp'
grep -rn "chunk_flags::kReservedMask\|raw_meta" src --include='*.h' --include='*.cpp'
```

还要确认没有绕过访问器直接写 `raw_meta`：除 `chunk.h` 访问器实现外，源码不得出现 `raw_meta =` / `raw_meta |=` 等直接操作（测试读取 `raw_meta` 断言保留位零除外）。

### 9.3 构建与宿主测试

按仓库纪律执行：

```sh
# 通用宿主单测（Makefile 目标按当前仓库实际 target）
make -C tests/host run_vfs_host run_tmpfs_host \
  run_premap_resident_host run_s3a_borrow_host \
  run_s3b_cow_host run_s4_closeout_host
make -C tests/host inode_private_link_host_test

# xarray 单测需 ASAN+UBSAN（编译命令来自 xarray_test.cpp 文件头）
g++ -std=c++23 -O2 -g -fno-omit-frame-pointer \
  -fsanitize=address,undefined -I src/include \
  tests/host/xarray_test.cpp -o /tmp/opencode/xarray_test
/tmp/opencode/xarray_test

# 内核镜像构建（唯一入口，g++，禁止 build/ clang++）
scripts/build_image.sh
```

判据：

- 上述宿主测试全部 PASS（含新 `chunk_meta_layout`）；`xarray_test` 打印 `##XARRAY_*_PASS##` 且 ASAN/UBSAN 零报告；
- `scripts/build_image.sh` EXIT=0，产物 `build/kernel/kernel.elf` / `out/human/init.elf` 正常；
- 无 FPU/向量回归（`dev_tools/fpu-vector-check/check.sh` 视当前仓库入口执行）；
- 按宪法 §7.4 跑一次 TCG 冒烟，目标 `RESULT=KSHELL REASON=MATCH`（若环境具备）；提交 message 写清“本跳为结构性迁移、无用户态行为变化”。

### 9.4 提交粒度

本轮是一个逻辑变更：**“chunk 去自描述化 + 显式键页索引 + 头部 flags 布局”**。建议一个 commit（拆分会造成中间态不可编译：去掉字段与改 tree API 无法单独存在）。commit message 必须记录设计方决策来源：删除 `in_window_pfn`、12-bit flags 规划、`kDetached` 替代离树反查；并写明 `Dirty/Writeback/Uptodate/Accessed` 本轮仅定义位、无消费者。
