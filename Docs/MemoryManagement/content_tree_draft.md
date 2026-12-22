# content_tree / content_host：匿名内存与页缓存的统一页元数据真值 — 设计草案

> 草案 — 2026-12-12（host-centric 修订：原 owner-centric 版更名）。**这是 draft，不是契约。**
> 未过编译 / 未过测试 / 未冷却，设计方一句话即可覆盖。决策上下文进 git log；
> 本文件只写「content_tree 与 content host 是什么、守哪些不变量、怎么和现有对象咬合」。
>
> 决策来源（2026-12-12 设计方，按提出顺序累加）：
> 1. `mem_access_proxy_t.pages`（`Ktemplats::RBTree<chunk,...>`）才是真正的页持有者，
>    且同时装匿名内存与页缓存——升格为**唯一**页元数据真值 `content_tree`。
> 2. `content_tree` 用**全局存活链注册**，kswapd **只遍历注册表里所有活树**；每棵树带 class。
>    描述符与 chunk 的内存**走 kemalloc 按需分配**（不再定容预分配大数组，见决策 11）。
> 3. 核心不变量：任意时刻任意两个 `content_tree` 之间任意 `chunk` **互斥**
>    （一个物理页全局只属于一棵树）。
> 4. `content_tree` 由**控制位 + host 反指**提示 kswapd「换出还是写回」；host 是背衬对象，
>    **以 `Inode` 为主，不排除其它类型**（如无文件背衬的纯匿名 `pure_mem_t`、有 inode 背衬的
>    私有 `private_file_t`）。
> 5. **删除 `mem_access_proxy_t`**：`ummu_interval_t` 的 binding **直连 host**（以 Inode 为主，
>    不排除其它背衬类型）。共享层与反查层由 host 负责——host 用侵入链反查挂在其上的
>    `ummu_interval_t`。
> 6. **一个 content_tree 只有一个 host**：不同 host 绑不同业务，共享/反查由 host 承担。
> 7. **CoW / fork = 0.4 研究项**；当前世代 C1 严格，fork 用**整段 eager 复制**，不做影子。
> 8. **uelf 装载**：只读段 node 直连 inode；RW 文件背衬段指向一个**独立的 host 类型**
>    `private_file_t`（有 inode 背衬，class=`PRIVATE_FILE`），装载期**单次读**播种（不填源
>    inode 页缓存）；只有纯 BSS 才走 `pure_mem_t`（无文件背衬）。
> 9. **页索引结构 = 基数树**；分两阶段：content_tree 先用现有红黑树把 host / 池 / class /
>    统一遍历 / rmap 语义跑对，**H1.5 已提前把 `pages` 内部换成基数树（`Ktemplats::XArray`）**
>    （host / kswapd / 接口不变，见 §3.1）。
> 10. **命名（2026-12-12）**：背衬持有者的概念族统一用 **host**（`content_host_t` /
>    `content_host_ops`），避免与「文件属主（uid owner）」撞名；页记录统一叫 **`chunk`**。
> 11. **分配走 kemalloc（2026-12-12）**：content_tree 描述符与 chunk 都由
>    `kemalloc`（jemalloc 剪枝移植）分配——小对象走 size-class slab、大对象走页粒度
>    extent、按需增长，**没有定容池、没有「池耗尽」这个独立问题**（耗尽 = kemalloc
>    `out_of_memory` → 负 errno）。kemalloc 正是为此前「大租户 chunk」需求移植的。
> 12. **回收策略分 tree / ops 两层（2026-12-21 设计方拍板）**：`content_host_ops`
>    仍按**宿主类型**绑定、不按 fs 绑定；每棵树在 `content_tree` 上带 publish 前
>    定值、之后只读的 `reclaim_policy`（文件背衬 `writeback_drop` / RAM 背衬
>    `swapout`），同时声明脏页写回还是换出与 clean 页同行口径。树级回收统一由
>    `content_host_ops::mem_wiring` 驱动（内部用公共 CLOCK 近似 helper 做候选扫描），
>    外部只负责压力/预算/生命周期与外围锁、读写信号量；`private_file_t` 的
>    `BORROWED` alias 记录本身不参与换出（源主会被遍历到）；被借用源页
>    `borrow_count>0` 与 `map_count>0` 页同样可回收，前者最后尝试 swapout、后者走 unmap-first。
>
> 关联：
> - `Docs/MemoryManagement/2026-12-04_对象化页面回收_draft.md`（host / handle / rmap /
>   kswapd 的母本；本文件是它的 host 化 + 池化收敛。**该文的 `vm_object` 命名已退役**，
>   统一改称 host + content_tree / `content_host_ops`）
> - `Docs/SparrowOS_user_call/ummu_proxy_binding_draft.md`（`proxy.pages` / `rmap` / 孤儿 sweep
>   是前身；本文件删除 proxy）
> - `Docs/vfs/vfs_0_2_draft.md`（VFS 只持 content_tree 引用；§5 页缓存形态
>   以本文件为准）
> - `Docs/SparrowOS_user_call/user_elf_abi_v0.0.0_draft.md`、
>   `Docs/SparrowOS_user_call/linux_static_exec_load_study_draft.md`（uelf 装载语义）
> - `Docs/MemoryManagement/LRU_SWAP设计演进记录.md`（历史）
> - `Docs/LockDiscipline.md`（锁序 / 锁分法，改动必须同步）

---

## 0. 一句话

> **content host（背衬宿主，以 Inode 为主，不排除其它类型）是「背衬 + 共享 + 反查」的持有者，
> 独占一棵 content_tree；content_tree 是页元数据的唯一真值，装「对象内偏移 → chunk」+
> 每树 `reclaim_policy`，匿名与文件共用、只靠 class 区分宿主类别；kswapd 遍历注册表里所有活树，
> 经宿主类型绑定的 `mem_wiring` 按 `reclaim_policy` 执行换出/写回；
> 一个物理页全局只属于一棵树；VMA 的 binding 直连 host，不再经过 proxy。**

它顶替 Linux `address_space` + `struct page` 中心模型的「对象侧」那一半；
物理页的规范身份与分配状态仍归 `page_frame_state_mgr` / 物理分配器，不由 content_tree 冒充。

---

## 1. 术语与定位

| 术语 | 本文含义 |
|---|---|
| **content host** | 背衬宿主，**以 `Inode` 为主，不排除其它类型**（`pure_mem_t` 无文件背衬的纯匿名、`private_file_t` 有 inode 背衬的私有）；独占一棵 content_tree，持共享/反查/策略 |
| **content_tree** | 页元数据树：`object_offset(4K) → chunk`，带 class + host 反指 |
| **class** | host 种类：`ANON / PRIVATE_FILE / INODE / BLOCK`（§8）；**回收策略看 tree.reclaim_policy + host 类型 ops（mem_wiring），不看 class** |
| **chunk** | 一「块」页记录（可 1 页或多页，见 §3.2）：偏移、物理地址/swap 槽、`order`、state、map_count、pin_count |
| **binding** | `ummu_interval_t` ↔ host 的一次窗口映射（带 host 内偏移），双侵入链 |
| **池（注册表）** | content_tree 的全局**存活链注册表**（供 kswapd 遍历）；描述符与 chunk 的内存本身走 **kemalloc** 按需分配（§4） |
| **原型 / 影子** | CoW 关系，**只存在于池外的 host 侧**；池里的树不记录（0.4 才用） |
| **文件属主（uid）** | 权限语义的 owner；**与 host 无关**，文档里不写裸词 “owner” |

对照 Linux（只取行为，不抄内部形状）：

| Linux | 本模型 |
|---|---|
| `address_space` / `inode->i_mapping` | class=INODE 的 content_tree（host = Inode） |
| 匿名页的 `anon_vma` + 页索引 | class=ANON 的 content_tree（host = pure_mem_t） |
| `vm_area_struct->vm_file` / anon 映射 | binding 直连 host（无 proxy 中间层） |
| `i_mmap` / `anon_vma_chain`（rmap） | host 上的侵入反查链 |
| `address_space->a_ops`（readpage/writepage/…） | `content_host_ops`（§3） |
| `struct page` 的「对象侧」（映射/回收状态） | `chunk` |
| `struct page` 的「物理侧」（分配/引用） | `page_frame_state_mgr`，**不在本结构** |
| LRU 链 + kswapd 扫 `struct page` | kswapd 遍历池中 content_tree 的候选链 |

### 1.1 命名纪律与别名

- **host 概念族**：`content_host_t` / `content_host_ops` / `host->ops` / `binding.host` /
  `binding.host_off`。文中一律写「content host / 背衬宿主」，**不写裸词 “owner”**；
  权限语义写「文件属主（uid）」。
- **`vm_object` 命名退役**：历史占位概念，语义被反复稀释。替代关系：

  | 旧 | 新 |
  |---|---|
  | `vm_object`（泛指背衬对象） | **content host** |
  | `vm_object` 的页索引 | **content_tree** |
  | `vm_object_ops` | **content_host_ops** |
  | `struct page`（对象侧） | **chunk** |

- **`chunk` 统一命名**：`in_window_chunk` 与 `page_node` **都是旧名，统一为 `chunk`**
  （别名表：`in_window_chunk ≡ page_node ≡ chunk`）。不再分叉。
- 历史文档（如 `page_v2设计演进记录.md`）里的 `struct page` 仅作 Linux 对照/历史记录保留，
  不算泄露。

---

## 2. 四层职责（别混）

| 层 | 归属 | 负责 | 不负责 |
|---|---|---|---|
| VMA | `ummu_interval_t` | 权限 `prot`、绑定窗口、缺页入口 | 背衬、页状态 |
| **host** | `Inode` 为主，`pure_mem_t` / `private_file_t` 等 | 背衬身份、**共享**（多 binding）、**反查**（rmap 链）、宿主类型机制 ops、refcount（每树策略由 `content_tree.reclaim_policy` 声明） | 具体页记录 |
| **页元数据真值** | **content_tree（池化）** | `object_offset → chunk`、state、map/pin、class、回收候选链 | 物理帧分配、共享/反查 |
| 物理账本 | `page_frame_state_mgr` | 每 4K 帧的类型（free/kernel/user）与分配状态 | 「这页属于哪个 host」 |

**硬规则**：`page_frame_state_mgr` 不得承担归属语义；**归属的唯一真值是 content_tree**。
host 不直接摸页记录，只通过自己的 content_tree；VMA 不直接摸背衬，只通过 binding→host。

---

## 3. host 与 content_tree（草案）

```cpp
enum content_class_t : uint8_t {
    CONTENT_ANON         = 0,  // 纯匿名：无任何文件背衬，只懒分配（host = pure_mem_t）
    CONTENT_PRIVATE_FILE = 1,  // 私有文件背衬：uelf RW 写段，有 inode 背衬（host = private_file_t）
    CONTENT_INODE        = 2,  // 文件页缓存（tmpfs / RavenFS 的 Inode）
    CONTENT_BLOCK        = 3,  // 块设备 inode 窗口
};

// 每棵树的回收策略（2026-12-21 拍板）：publish 前由宿主/后端写一次，之后只读。
// 与 class 正交（class 说「宿主是什么」，本字段说「这棵树怎么回收」）。
enum content_reclaim_policy_t : uint8_t {
    CONTENT_RECLAIM_WRITEBACK_DROP = 0, // 文件背衬：clean 丢弃；dirty sync 成功后丢弃
    CONTENT_RECLAIM_SWAPOUT        = 1, // RAM 背衬：RESIDENT(clean/dirty) 换出，保留 SWAPPED 记录
};

// mem_wiring 结果（2026-12-21）：外部据此推进预算、识别空转树/推进游标。
struct content_mem_wiring_result {
    uint32_t reclaimed_pages; // 本次实际回收的 4K 页数（含 2^order 折算），严格 <= budget_pages
    uint32_t scanned_chunks;  // 本次检查过的 chunk 数（scanned 大而 reclaimed=0 = 空转）
};

// 机制表：函数指针表，不用 RTTI / 不做动态分派形状；**按宿主类型绑定，不按 fs 绑定**。
// 命名 = content_host_ops（**不沿用 vm_object_ops**，见 §1.1）。
// 实际定义见 src/include/ummu/host.h（`content_mem_wiring_result` 也在 host.h）；
// mem_wiring 为末尾可选槽（阶段 2 先落槽与 errno 契约，阶段 5 各宿主实现）。
struct content_host_ops {
    // 产出/取回 off 所在的 chunk：必要时从背衬读入并填 chunk。
    // 实际旧名 chunk_load_or_found（fault 只是文档简称；**只负责 chunk**——
    // 装 PTE、map_count、登记 rmap 是 MMU/#PF 的事（§5 C11））。
    // 2026-12-12 起返回**页索引里的真身指针并 pin_count+1**（get-or-fill + pin），
    // 调用方写完 PTE 后必须 ummu_chunk_put(host, c, pte_new) 补 map_count 并解 pin。
    int (*chunk_load_or_found)(content_host_t* h, uint64_t off, chunk** out);
    // 树级回收统一入口（2026-12-21 拍板；阶段 2 槽为可选/暂 nullptr）：
    // 外部只安排压力/预算/生命周期与外围锁、读写信号量；本回调内部用公共
    // CLOCK 近似 helper 按 tree.reclaim_policy + 本宿主 eligibility 选 victim，
    // 单页动作走 sync/drop 或 swap-out。调用方不持 host.lock/i_lock/vm.lock/AS；
    // 线程态可睡眠；最多回收 budget_pages 个 4K 页并在 out 写
    // reclaimed_pages/scanned_chunks；负 errno 契约见 host.h（-EINVAL/-ENOMEM/
    // -EBUSY/-EIO/-EOPNOTSUPP，已回收部分保留）。
    int (*mem_wiring)(content_host_t* h, uint32_t budget_pages,
                      content_mem_wiring_result* out);
    // 旧 evict 槽（单 chunk 回收）：2026-12-22 阶段 2 为兼容既有 bdev/测试保留，
    // TODO(阶段 5) 迁移调用者后删除或降为 mem_wiring 内部单 chunk drop helper；
    // 不再作为 kswapd 的树级分派入口。
    int (*evict)(content_host_t* h, uint64_t off, chunk* c);
    // 写回机制：file 脏页落盘（RavenFS/bdev）；tmpfs 无 writeback（走 swapout）。
    int (*sync)(content_host_t* h, uint64_t off, chunk* c);
};

// 描述符（**实际布局** src/include/ummu/content_tree.h，2026-12-22 阶段 2）：
// class + 每树策略 + host 反指 + 页索引 + page_wait/CLOCK 游标。真正重量在 chunk（§4）。
// content_tree 由宿主内联，无自带树锁：pages/clock_cursor_off 由 host.lock 保护，
// page_seq/page_wait.inner 由 page_wait.lock（task_wait_queue::lock）保护。
struct content_tree {
    uint64_t nr_chunks = 0;        // H1-a 起不维护（保留字段；新代码用 pages.nr_entries()）
    uint8_t  klass = CONTENT_ANON; // 宿主种类
    uint8_t  reclaim_policy = CONTENT_RECLAIM_SWAPOUT; // publish 前定值，之后只读
    uint8_t  _pad[6];
    content_host_t* host = nullptr;   // 非拥有反指：kswapd 据此取 ops（§5 C3）
    // 存活链分桶（§4）：reg_next 是桶内侵入指针，reg_bucket 删除时定位桶。
    content_tree* reg_next = nullptr;
    uint32_t reg_bucket = 0;
    uint32_t _reg_pad = 0;
    // 页索引：object_offset → chunk，**藏在 page_index 接口后面**（§3.1）。
    page_index_t pages;
    // 0.2.3 阶段 2（R2/R3）新增；order 与上述既有字段保持偏移不变：
    uint64_t page_seq = 0;         // 等待谓词代次；page_wait.lock 保护（序数法）
    uint64_t clock_cursor_off = 0; // per-tree CLOCK 游标：4K 对齐 host 偏移（host.lock）
    task_wait_queue page_wait;     // per-tree 等待队列；锁实体 = page_wait.lock
};

// host 基类：Inode 为主，pure_mem_t / private_file_t 等其它背衬也内嵌它（或继承它）。
// **base 不持有 content_tree**；树由具体宿主自己内联（v0: pure_mem_t::tree），
// 非页背衬 host 没有树（§5 C8）。
struct content_host_t {
    uint64_t               window_size = 0;
    proxy_rmap_list_t      rmap;             // 反查：谁映射了我（侵入链，by_proxy hooks；不是 by_vma）
    uint64_t               refcount = 0;     // binding 持有数
    uint8_t                klass = CONTENT_ANON;
    // swapin FPA 分配口径（2026-12-22 阶段 2 落地）：默认 user_anonymous，
    // 文件/inode 宿主创建时置 user_file；swap 引擎按此字段不按 class 猜。
    page_state_t           page_state = page_state_t::user_anonymous;
    const content_host_ops* ops = nullptr;
    spinlock_cpp_t         lock;             // 保护宿主内联树的 pages / clock_cursor_off / rmap / window_size
};
```

- `chunk` 是页记录（旧 `in_window_chunk` / `page_node` 统一改名）。**class 不进 chunk**。
- **多 order 已落地（2026-12-12）**：anon 缺页默认 order=3（32 KiB），按窗口/邻块/
  FPA 连续页三类约束逐级降级；页索引键单位改为 4 KiB 页号，`chunk.order` 即覆盖
  页数的对数。A/B 验收见 `anon_prefetch_order_ab_draft.md`。
- **宿主布局纪律（2026-12-12 整改）**：`content_host_t` 是宿主对象的**头子对象**，
  必须位于具体宿主（`pure_mem_t` / `private_file_t` / `Inode`）的**偏移 0**；
  `content_host_t` 里**不得**再放 `pure_mem_t* proxy` 之类的具体类型反指。ops 回调
  拿到 `content_host_t*` 后第一步就按 class 回投具体类型：
  `pure_mem_t* p = host_as_pure_mem(h);`（实现见 `ummu/host.h`，配
  `static_assert(offsetof(pure_mem_t, host) == 0)`）。理由：宿主身份由对象布局
  唯一决定，多存一个反指既冗余又可能失效，而且其它宿主类型无法共用同一字段。
- **树归宿主（2026-12-13 拍板）**：`content_host_t` **不存 `content_tree*`**。
  树是具体宿主自己的成员：v0 的 `pure_mem_t` 内联 `content_tree tree`，随宿主
  构造/析构；非页背衬 host 没有树（C8）。挂分桶存活链的时序由宿主创建路径显式
  决定——`host_alloc_raw` 只接 `tree.host` 反指，`ummu_host_*_create` 把
  flags / window_size / ops 填完后的最后一跳才 `host_publish` 挂链，避免 kswapd
  看到半初始化宿主。释放顺序：清空 `pages` → 摘链（`tree_registry_remove`）→
  `delete` 宿主（内联树随之析构）。kswapd 逐桶遍历，经 `tree->host` 反查宿主，
  不依赖宿主对象布局。
- **pure_mem_t 是纯匿名宿主**：不含 `source_inode` / `in_inode_base`；文件/inode 背衬
  属 `private_file_t` / `Inode`。当前 image/seed 装载仍复用 `pure_mem_t` 的
  `blob_pbase` / `copy_*` 字段，属过渡态，待 `private_file_t` 落地后迁走。
- host 是「背衬对象」的总称，**以 `Inode` 为主，不排除其它类型**。各类型内嵌 `content_host_t`
  再加自己的业务字段：
  - **`Inode`（主）**：文件页缓存。磁盘 inode 号、RavenFS 256B packed inode / tmpfs 内存 inode、
    权限语义（D-17，注意是**文件属主 uid**，不是 host）；class = `INODE`（块设备 inode 为 `BLOCK`）。
  - **`pure_mem_t`**：**无任何文件背衬**的纯匿名（mmap anon / 栈 / brk / BSS）。**只做懒分配**，
    没有源 inode、没有 copy 语义；class = `ANON`。
  - **`private_file_t`**：**有 inode 背衬**的私有写段（uelf RW）。持源 inode 引用，装载期播种；
    播种后 chunk 为私有 `RESIDENT`，源 inode 仅用于回填 / 0.4 升级 / 诊断；
    class = `PRIVATE_FILE`。**S2 起** `inode_t` 增加侵入式反指链 `i_private_files`
    （节点为 `private_file_t::i_src_link`，hooks 用 `offsetof` 回投；创建成功后入链、
    release 时幂等摘链、inode 销毁时链非空拒绝销毁）。链复用源 inode 的 `i_lock`
    保护，供源 truncate / punch / 回收失效路径经
    `vfs_private_invalidate_borrowed_range` 找到所有私有映射；S2 尚无借用 alias，
    该入口对 owned 私有页为 no-op（D4 宽松政策保留已 CoW 页）。**S3a（2026-12-15）**：
    只读 `MAP_PRIVATE` 可建 `state=BORROWED` 别名（`real_address` 存源 chunk*，
    源 chunk `borrow_count++`；alias 自身 `borrow_count=0`、`map_count` 只记私有
    PTE）；源失效/释放经反指链调 `ummu_host_unmap_range_filtered(BORROWED)` 撤 PTE
    并删 alias/还 `borrow_count--`，owned 私有页保留；源 chunk 释放前检查
    `borrow_count==0 && pin_count==0`，BORROWED 绝不 FPA free 源帧。
    **S3b（2026-12-15）**：写 fault/`user_mem for_write` 经 `content_host_ops::chunk_cow_break`
    把 alias 替换成 owned RESIDENT 私有页（锁外复制、源临时 pin、`i_lock >
    source.host.lock > private.host.lock` 提交；失败回滚不泄漏）；present 写
    fault 仅对可写私有文件 VMA 放行，旧只读 alias PTE 按 disable→invalidate→
    enable 替换并对称记 map_count；新 owned 页不再依赖源 inode（D4 保留）。
    **S4（2026-12-15）**：BORROWED alias 延迟退休——CoW 替换/源失效摘除时若
    `pin_count>0`，alias 先从树摘除但保留源 `borrow_count` 与 `orphan_borrowed`
    计数，末 pin 经 `ummu_chunk_put` 归零回调 `retire_borrowed` 才 `borrow_count--`
    并 delete；`private_file_release` 遇 pinned orphan 置 `release_pending` 延迟
    finalize（source inode 引用保活到末回调）。`mprotect` 私有转可写先
    `filtered unmap BORROWED` 撤借用 PTE（保留 owned PTE）再 protect。punch/
    truncate/release 通过 `inode_t::i_borrow_hold`（`i_lock` 保护）关借闸，与
    alias 建立串行；源 chunk 仍只在 `borrow_count==0 && pin_count==0` 释放。
    `host.refcount` 归零原子判定，ANON/PRIVATE 归零后拒绝 `ummu_host_get` 回升。
  - 将来若出现别的背衬（如显存窗口），继续加 host 类型，不硬塞进上面几种。

### 3.1 页索引结构选型（已定：基数树，H1.5 落地）

**决策（2026-12-12）**：content_tree 的页索引最终形态用**基数树（radix / xarray 式）**。
理由：键是**密集 4K 页偏移整数**，基数树 O(键位宽) 查找、无重平衡、随机删 = 清槽 O(1)，
比红黑树更贴「页缓存 + 随机回收」的语义，也比 B+ 更适合随机换出（B+ 删要 memmove 叶子）。

**落地时机（2026-12-12 H1.5 修订）：提前到 H1.5，不再等 vfs 0.2.2。**
H1 已用 RBTree 过渡；H1.5 把 `pages` 换成 `Ktemplats::XArray`
（Linux 式多 order 槽 + sibling，空节点剪枝 + 根收缩；不做前缀路径压缩）。
H1.5-a..d 已完成：page_index_t 后端 = Ktemplats::XArray<chunk, chunk_key>；RBTree 仅作为 H1 历史阶段。

| 阶段 | 时机 | 页索引实现 | 目的 |
|---|---|---|---|
| A | H1（已完成） | 现有 `RBTree` | 先把 host 唯一 / 池 / class / 统一遍历 / rmap 语义跑对 |
| B | **H1.5** | `Ktemplats::XArray` | H1 底层换血后直接替换，避免 H2 再返工 |

> 原「阶段 B 排到 vfs 0.2.2 稳定之后」作废。提前的理由与风险见
> `Docs/MemoryManagement/h1_5_xarray_draft.md`。

**关键：`pages` 必须藏在页索引接口后面**，host / kswapd 只依赖接口、不依赖树的内部形状，
否则 H1.5 换后端会牵动全身。最小接口：

```cpp
struct page_index_ops {
    chunk* find(uint64_t off);              // 返回覆盖 off 的 chunk（含多页 chunk，§3.2）
    chunk* insert_or_get(uint64_t off);     // 缺页/播种建记录
    bool   erase(uint64_t off);             // 回收/truncate（按覆盖 chunk 的起始偏移）
    // 顺序/范围遍历：writeback / truncate / punch / readahead / msync / 孤儿 sweep。
    // 语义 = 遍历快照/游标：**回调期间不得 erase/insert**；要删先 collect 到临时表再删
    // （参照 proxy sweep 栽过的「边遍历边 erase」）。erase-during-walk = 未定义。
    void   for_each_range(uint64_t start, uint64_t len,
                          void (*fn)(chunk*, void*), void* ctx);
};
```

H1.5 的准入（达不到就不合入，或回退）：
- 宿主单测：边界 + 多 order 语义 + 冲突 + 剪枝 + 100 万次随机混沌，ASAN/UBSAN 零报告；
- KVM：0.0/0.1 回归 27/27 `RESULT=OK`，与 H1 基线逐项一致；
- 稀疏大窗口（1 TiB 只碰 1000 页）的节点数 / 内存 / 树高**记录实测**；
  不作为硬门槛，若明显差于 RBTree，留到 H2 评估 lazy expansion（`h1_5_xarray_draft.md` §9）。
指标口径见 `对象化回收_draft.md` §11。

### 3.2 chunk 粒度与 `order`（刻意对抗「页固定 4K」的刻板印象）

`chunk` **不是**「一页 = 一条」的硬绑定。`chunk.order` 表示它覆盖 `2^order` 个连续 4K 页
（即 `order=0` 一页、`order=3` 八页 = 32 KiB）。索引键 = **chunk 起始偏移**，`find(off)`
返回**覆盖 off 的那个 chunk**。

- **当前 0.2**：allocator 尚只会单页，默认 `order=0`（一页一 chunk）。
- **将来 uelf 匿名内存**：默认按 **`order=3`（32 KiB）** 粒度分配，并**自适应下降**——
  尾部不足一整块、邻接已加载 chunk 更细、或周边粒度更小时，自动降 order（最小 0），
  避免碎片与尾浪费。
  - **首版已落地（2026-12-12）**：`pure_mem_fault` 的 anon 慢路径按 order 3→0 试探；
    降级判据三类：窗口右界不足、页索引里 `[base, base+2^order 页)` 与已有 chunk
    相交（相邻 chunk 禁止交集）、FPA exact 拿不到 2^order 连续页。
    `chunk.order` 同时参与页索引：键单位 = 4 KiB 页号，entry 覆盖 2^order 页。
    A/B 方法与实测见 `anon_prefetch_order_ab_draft.md`。
- 为什么保留 `order`：**页大小固定是 Linux 的刻板印象**；SparrowOS 想让分配粒度随
  「尾部余量 / 周边已加载粒度」弹性自适应，chunk 是承载这一弹性的记录。
- **map_count = 覆盖该 chunk 范围内所有 PTE 的总数**（按页累计）：某页装上一个 PTE 就 +1，
  撤一个就 −1；共享（多 VA / 多进程）下**无固定上限**（可 > 2^order）。它是「要不要 unmap」
  的快路径，**定位 PTE 靠 rmap，不靠 map_count**。
- **pin_count = 按 chunk 计**：pin 是对整段物理连续区的一次占用；`pin_count > 0` 时整个 chunk
  不得迁移 / 换出 / 释放（DMA 要的正是这段连续）。
- **chunk 生命周期内不拆分**（v1）：truncate / punch 以 chunk 为整块释放；需要细粒度截断的区域
  应分配 `order=0`。这样 map_count / pin_count 不必在生命周期中被拆分重分配。
  （将来若确需拆分，单独立项，见 R10。）

---

## 4. 分配与遍历（走 kemalloc）

- **内存来源 = kemalloc**（`src/include/memory/kemalloc/kemalloc.h`）：
  - `chunk` 是小对象 → **size-class slab**（`alloc`）；`content_tree` 是宿主
    内联成员，不单独分配（2026-12-13）；
  - 大块（未来多页 chunk 的成组元数据等）→ **页粒度 extent**；
  - 按需增长，**没有定容池、也没有「池耗尽」这个独立问题**：kemalloc 返回
    `status::out_of_memory`，内核 shim 映射成负 errno。
  这正是当初移植 kemalloc（jemalloc 剪枝）要解决的「大租户 chunk」需求。
- **提前分桶的注册表**（2026-12-13，设计方拍板）：宿主**内联**的 `content_tree`
  进入**全局侵入式存活链**，链头是桶数组；分片数由 boot.cfg `ummu.tree.shards`
  决定（缺省 64，1..4096，按 2 的幂向上取整）。桶数组 + 每桶锁在 `kernel_start`
  单线程 `new[]` 分配，`.bss` 只存发布指针 / 分片数 / 掩码 / PRNG 状态。插入时
  随机选桶，`try_lock` 失败就退让到相邻桶（有限次后退回阻塞锁）；删除按
  `content_tree::reg_bucket` 精确定位。树地址不稳定也没关系——kswapd 只走链，
  不按下标。

  > 为什么**提前**分桶而不是动态扩容（对齐 Linux inode / dentry hash 的做法）：
  > 分片数在 boot 一次定死，用户态路径不再承担注册表内存分配；每桶独立锁把
  > 插入/摘除的争用摊开，kswapd 也能逐桶取快照而不是拿一把全局锁扫全表。
  > 反证边界：活树极少（单进程 0.0.x）时多出来的只是空链，代价可忽略；
  > 若将来实测「桶锁退让率过高」，先调 `ummu.tree.shards`，再考虑换 RCU。
  > **树本身不再单独分配**：它是宿主的成员，registry 只负责把内联树挂/摘链。
- **chunk 与描述符分开分配**：chunk 是重度项（每 resident 块一个），独立走 kemalloc slab；
  不塞进任何定容数组。
- **分配不得在 content_tree 锁内做**（沿用宪法「禁止 IF=0 进堆」）：先在锁外
  `kemalloc::alloc` 出 chunk，再进树锁插入；失败（`out_of_memory`）→ 缺页返回 `-ENOMEM`。
- **遍历预算**：kswapd 遍历 = O(活树数) 起跳；必须有「每树游标 + 全局每轮上限 + 让出」三件套
  （对象化草案 R1/R9）。注册表只统一入口，不免费。

---

## 5. 核心不变量

违反任意一条 = 该 commit 未完成。

- **C1 单宿主互斥**：任一时刻，一个物理页（paddr）在所有 content_tree 的 chunk 里最多出现
  一次；换出后一个 swap 槽全局只被一个 chunk 记。**当前世代严格**，CoW 的例外留到 0.4（§7）。
- **C2 host 唯一**：一棵 content_tree 恰好一个 host；一个 host 恰好一棵 content_tree
  （非页背衬 host 例外：`tree == nullptr`，见 C8）。
- **C3 host 反指允许 / CoW 血统禁止**：
  - content_tree → host 的**非拥有反指**是允许且必需的（kswapd 取 ops）；
  - **原型 / 影子 / CoW 血统**一律不进池：池的遍历与回收不得依赖父子关系。
- **C4 共享与反查在 host**：谁把本树页映射进 PTE，谁就登记在**本 host 的 rmap**；
  换出 / unmap 靠它改到所有 PTE。影子（0.4）对共享页的登记挂在**原型 host**。
- **C5 生命周期链 binding → host → tree**：
  - binding 持 host 引用（`host.refcount++`）；host 持 tree 引用；
  - tree → host 是非拥有反指，仅 `host` 存活期间有效；
  - host refcount 归零 → 释放 tree（清 chunks、按 state 释放物理页/swap 槽）→ host 回收。
- **C6 描述符与 chunk 分离**：注册表（+ kemalloc）管「有几棵树」，chunk 存储管「有几块」。
- **C7 class 稳定**：class 表示 host 种类，一次设定不因换出/换入改变（ANON 换出再换入仍 ANON）；
  跨类迁移（如 anon 转 file）视为新树，不做原地改类。**回收策略看 tree.reclaim_policy 与
  host 类型 ops（mem_wiring），不看 class**；`reclaim_policy` 在 publish 前定值、之后只读。
- **C8 非页背衬 host**：BAR / GOP / 纯设备 fops **不建 content_tree（`tree == nullptr`）**，
  但仍**必须有 `rmap` + binding**——它们同样要被 unmap（teardown 靠 rmap 找 PTE），
  只是没有页记录。**`tree` 可空、`rmap` 不可空**。
- **C9 播种不填源缓存**：`PRIVATE_FILE` 播种单次读、不回填源 inode 页缓存（§7.2，策略）。
- **C10 class / policy / ops 一致性**：class 与 ops 必须由 host 在**同一处**一起设置且互相自洽；
  `reclaim_policy` 在树 publish 前由具体后端写好、之后只读。文件背衬（RavenFS / bdev）
  用 `CONTENT_RECLAIM_WRITEBACK_DROP` 且 `sync` 必须非空；RAM 背衬（`pure_mem_t` /
  `private_file_t` / tmpfs）用 `CONTENT_RECLAIM_SWAPOUT`。同一 `CONTENT_INODE` class 下
  tmpfs 与 RavenFS 的策略差别只由各自树的 `reclaim_policy` 表达，**不得**按 fs 分裂
  `content_host_ops` 表或按 class 猜策略；`mem_wiring` 必须是宿主类型自有的执行入口。
  出现「policy=writeback_drop 但 sync 为空」或「class=INODE 就假定走 swap」即违约。
- **C11 fault 只产 chunk，不碰 MMU**：`host->ops->fault(off, out)` 只负责**产出/取回**覆盖 off 的
  chunk（可能阻塞做块 I/O 或换入）；**装 PTE、`map_count++`、登记 rmap、TLB** 全部由
  UMMU/#PF 做。host 不反向耦合页表。

> C1 是结构性简单的来源：一页只属一棵树，回收/换出/写回都不必处理「同页挂多对象」的歧义。
> 代价是 fork/COW 靠「host 多引用同一棵树」或「eager 复制」表达，见 §7。

---

## 6. 共享、绑定与生命周期

- **共享 = 多个 `ummu_interval_t` 的 binding 指向同一 host**。C1 仍成立：同一棵树，不是两树争页。
- `proxy_node_t` 演化为 **binding 节点**（名字可保留以减少改动）：把 `proxy*` 换成
  `content_host_t* host`，`proxy_off` → `host_off`；两条侵入链不变：
  - `by_vma`：挂在 interval 的 `bindings`（按 vbase 升序）；
  - `by_host`：挂在 host 的 `rmap`（反查）。
- `find_binding(vaddr)`：找 binding → `host + host_off` → 宿主内联树的 `pages.find(host_off)` 查 chunk。
  `window_size` 校验改读 `host->window_size`。
- **refcount**：`ummu_bind` 增 host 引用、`unbind` 减；host 归零释放 tree，tree 清空后还池。
  非页背衬 host（C8）归零只需清 rmap。
- **`Inode` 生命周期**：binding 持 host 引用，防止 inode 被回收而 VMA 还挂着；inode 自身的
  VFS 引用（打开、页缓存）与 binding 引用并存，二者都不为零时 inode 不销毁。
  **2026-12-22 起**销毁受「inode 销毁公共不变量」约束（`src/include/vfs/vfs_types.h`）：
  gate 后不可再取得 inode/host 引用或新增 pin/borrow；`private_file_t` 计入 `i_count`；
  进入 `destroy_inode` 前 `tree.pages` 必须收口为空（RESIDENT 帧归还、SWAPPED 槽归还、
  BORROWED alias 退休），违反即带诊断 assert/panic。推进与缺口见
  `Docs/vfs/vfs_0.2.3_phase9_lpvice_draft.md` §2 9C-不变量。

---

## 7. CoW / fork 与 uelf 装载

### 7.1 CoW / fork（0.4 研究项，当前不做）

- **当前世代 C1 严格**：fork 用**整段 eager 复制**——子侧新建 host + 空树，把父侧每个
  resident chunk（按 order 整块）复制成新的物理页、在子树建 chunk（C1：新页只属子树）。
  正确、简单、昂贵。
- **0.4 再研究**懒 COW：影子树读穿透原型、写分配私有 chunk；换出原型共享页时靠
  「原型 host 的 rmap 登记共享者 host」做**两级反查**。届时需明确 C1 的放松方式。
- 现在**不**为 0.4 预留「影子/血统」字段（C3），但 **chunk.state 预留扩展位**：现有
  `RESIDENT / SWAPPED / FAULTING`，0.4 可加 shared/read-only 状态，不把编码钉死（R8）。
- 只保证 `private_file_t` 的播种式装载能原地升级为懒 COW。

### 7.2 uelf 装载模型（正式 VFS 世代，tmpfs / RavenFS 通用）

| PT_LOAD 段 | 映射到 | 机制 |
|---|---|---|
| R-X / R-- 纯读 | **inode**（host，class=INODE） | binding 直连 inode，只读共享其 content_tree |
| RW 文件背衬（p_filesz > 0） | **private_file_t（class=PRIVATE_FILE，有 inode 背衬）** | 装载期单次读播种，见下 |
| 纯 BSS（p_filesz = 0） | **pure_mem_t（class=ANON，无文件背衬）** | 零页，懒分配（future order=3 自适应，§3.2） |

**写段播种（`seed_private_file`，装载期函数；host = private_file_t）**：
1. 新建 `private_file_t`（class=PRIVATE_FILE），记录**源 inode 引用**，`window_size = align_up(p_memsz)`；
2. 对 `[0, p_filesz)` 逐块（future 按 order 自适应）：调 `src_inode->host.ops->fault(off)` 取源
   chunk → memcpy 进新物理页 → 在本树建 `RESIDENT` chunk；源 chunk**不**回填/不 pin（C9 单次读）；
3. `[p_filesz, p_memsz)` 补零页（BSS）；
4. 播种后 chunk 均为私有；源 inode 引用保留用于回填 / 0.4 懒 COW 升级 / 诊断，**当前不参与
   共享反查**（共享/反查仍只走本 host 的 rmap）。

**为什么通用**：播种只调 `src_inode->host.ops->fault(off)`。tmpfs inode 命中是 shmem memcpy、
miss 就地生成；RavenFS inode miss 走自己的 extent + 块 I/O + 页缓存。播种方不认 FS 细节。
**前提**：`fault` 必须是 `content_host_ops` 的一行，tmpfs / RavenFS 都实现（§12 契约矩阵）。

**代价与约束**：
- eager 播种 = exec 时立刻吃下 `p_memsz` 的 RAM；`private_file_t` 必须有 size 上限与 `ENOSPC`
  语义，否则 exec 大程序即 OOM。
- RavenFS 源块 miss 触发块 I/O（甚至换入）；装载期不在 swap 路径，安全，但指标要区分「exec 期
  块 I/O」与「缺页尖峰」。
- 只读段**绝不**播种复制：直连 inode，省内存、保共享。
- 源 inode 生命周期：0.2 仅在「可执行文件未删除」前提下成立；unlink-but-mapped 需要 VFS 支持
  「无 dentry 存活 inode」，留到后续（R9）。

---

## 8. class 字段（host 种类）、回收策略与 mem_wiring

| class | host | 背衬 | 默认 `reclaim_policy`（由树字段决定） |
|---|---|---|---|
| `ANON` | pure_mem_t | 无任何文件背衬（纯匿名） | `swapout` |
| `PRIVATE_FILE` | private_file_t | 有 inode 背衬的私有写段（uelf RW），播种后 chunk 为私有 | `swapout`（仅 owned RESIDENT；跳过 `state==BORROWED` 的别名记录） |
| `INODE` | Inode | tmpfs 内存 / RavenFS 磁盘 | tmpfs 设 `swapout`；RavenFS 设 `writeback_drop` |
| `BLOCK` | Inode | 块设备窗口 | `writeback_drop`（首轮可暂不回收） |

- class 定 host 种类，**不用于挑回收策略**；`content_host_ops` 按宿主类型绑定、
  **不按 fs 绑定**。同一 `CONTENT_INODE` class 下 tmpfs 与 RavenFS 的差别由每棵树
  `reclaim_policy` 声明：`swapout` 走换出，`writeback_drop` clean 丢弃 / dirty 先
  `sync` 再丢。C10 强制 class / policy / ops 自洽。
- `reclaim_policy` 在树 publish 前写一次、之后只读；kswapd 与通用 helper 读它，
  不反向查 fs 类型或 sb 私有字段。
- 树级回收统一入口 = `content_host_ops::mem_wiring`：外部只安排压力/预算/生命周期
  与外围锁、读写信号量；回调内部通过公共 CLOCK 近似 helper 扫 `kAccessed` + per-tree
  游标（`content_tree::clock_cursor_off`，host.lock 保护）选 victim，按 `reclaim_policy`
  与宿主 eligibility 执行单页回收（`sync`+drop 或 swap-out）。`sync` 保留为写回机制；
  旧 `evict` 单 chunk 槽与 `mem_wiring` 语义重叠，阶段 2 暂保留兼容（既有 bdev/测试），
  阶段 5 收口（不再作为 kswapd 的树级入口）。
- **阶段 2 已落字段/接口（2026-12-22）**：`content_tree` 增 `reclaim_policy`
  （`content_reclaim_policy_t`：`CONTENT_RECLAIM_WRITEBACK_DROP=0` /
  `CONTENT_RECLAIM_SWAPOUT=1`，默认 swapout，publish 前由各宿主定值）、`page_seq`、
  `page_wait`、`clock_cursor_off`；`content_host_t` 增 `page_state`（默认
  `user_anonymous`，inode host 置 `user_file`）；`content_host_ops` 末尾增可选
  `mem_wiring` 槽 + `content_mem_wiring_result{reclaimed_pages, scanned_chunks}`（实际
  字段名 `scanned_chunks`）；既有宿主阶段 2 尚未填该槽（nullptr），不改变回收行为。
  `chunk.h` 增状态判定/kAccessed helpers（`chunk_is_*`、`chunk_state_invariant_ok`、
  `chunk_mark_accessed`/`chunk_clear_accessed`）。0.2.2.5 既有回收流程不变。
- 各宿主 eligibility 硬规则：
  - `private_file_t` 只换出自己真正拥有的 owned RESIDENT 私有页；`state==BORROWED`
    的 alias 记录（`real_address` 为源 chunk*，不拥有帧）一律跳过，撤销/归还 borrow
    归源 inode 的失效路径；源主会在其自身树中被遍历到；
  - 源 inode 的 `mem_wiring`（例如 tmpfs）**不跳过** `borrow_count > 0` 的 chunk：
    被只读借用的源页即使 `map_count != 0` 也必须可回收，只是在 `swapout` 候选中最后
    尝试；换出前必须解除/失效 alias 的映射与引用（不能回收仍被 alias 映射的源帧）；
  - 任何宿主都跳过 `pin_count > 0`、在途 `kOnDma`（写回/换出/换入）与 `FAULTING`；
    **不按 `map_count` 跳过**：`map_count > 0` 页同样必须回收，回收前走 unmap-first +
    同步 TLB shootdown（rmap 保活 → 拆 PTE → 等 ACK → 再写盘/翻状态/放帧）。
- `PRIVATE_FILE` 单独成 host 类型 + class：它**有 inode 背衬**（源 inode），与无背衬的
  `pure_mem_t` 是两种 host；分开也让 `/proc/meminfo` 能把「私有文件背衬写段」与「纯匿名」
  分开统计，便于验收 eager 播种的代价。
- 反模式：**不允许**用 class 反推权限或映射关系（权限只在 VMA；映射只在 rmap）。

---

## 9. kswapd 统一遍历与 mem_wiring 契约

```
外部（kswapd / 压力驱动 / 宿主类型 shrinker）:
  low watermark 唤醒，high watermark 停止；无压力不调用 mem_wiring
  target = max(0, high_free_pages - free_pages)   // 全局本轮最多只要这么多 4K 页
  remaining = target
  while remaining > 0:
      按回收优先级轮次（见下）选树；每树轮转、一次只给一小批
      budget = min(remaining, batch_pages)        // 严禁传 tree 页数或固定树配额
      host = tree->host   // 先取生命周期引用保活
      安排外围锁 / 读写信号量（按宿主类型契约；不持 host.lock）
      rc = host->ops->mem_wiring(host, budget, &res)  // res.reclaimed_pages <= budget
      // 释放外围锁；remaining -= res.reclaimed_pages；必要时让出
      重新采样 free_pages；target <= 0 立即停止
      res.scanned_chunks 大而 reclaimed_pages==0 的树本轮跳过，推进其游标
宿主 mem_wiring（宿主类型实现，内部公共 CLOCK helper）:
  switch (tree.reclaim_policy):
    CONTENT_RECLAIM_SWAPOUT:
        候选 eligibility：RESIDENT && real_address!=0 && pin_count==0 && !kOnDma
          && !FAULTING；只跳过 state==BORROWED 的别名记录；
          不按 map_count 跳过（映射页必须走 unmap-first + 同步 shootdown）
          + 宿主自身规则（private_file 跳过 BORROWED alias；被借用源页最后尝试）
        公共 CLOCK 近似扫 kAccessed/per-tree 游标 → 选 victim → 放锁
        → unmap-first（若 map_count>0 或存在 alias 映射）→ swapout_async/wait
        → 锁内翻 SWAPPED、放帧、wake
    CONTENT_RECLAIM_WRITEBACK_DROP:
        eligibility 同样跳过 BORROWED 别名 / 在途 kOnDma / pin / FAULTING；
        clean → 摘 chunk + 放帧丢弃；dirty → sync 回写成功后 drop；
        映射页同样先 unmap-first，不按 map_count 跳过；失败保留 kDirty 不丢帧
```

**全局预算与停止条件（2026-12-21 拍板）**：

- **无压力不调用**：只在低水位触发，回到高水位立即停止；不做空闲期/定时“顺手回收”。
  `target = max(0, high - free)`（按 4K 页计），一次临时压力只回收缺口那么多，
  31 GiB DRAM / 16 GiB swap 不可能因某棵树大就把它十几 GiB 冷页全换出去。
- **`budget_pages` 是全局缺口上限的一部分，不是每树配额**：外部每次传
  `min(remaining_target, batch)`，`mem_wiring` 严格不超过 `budget_pages`（多页 chunk
  按 `2^order` 个 4K 页折算；整块回收需 `2^order <=` 剩余预算，否则跳过/下批）。
  禁止“每树扫一轮能换多少换多少”。
- **分批轮转**：每树每次给一小批（如 32/64 页）后轮转到下一棵树，换完一轮重采
  `free` 水位；只有“本轮仅剩这一棵可回收树”时才允许它吃掉剩余预算。

**回收优先级（不花 swap 槽的先做）**：

1. `writeback_drop` 树的 **clean 文件页**：直接 drop（0 写盘、0 swap 槽）；
2. `writeback_drop` 树的 **dirty 文件页**：`sync` 写回成功后 drop；
3. `swapout` 树（tmpfs / anon / private owned 页）：最后才换出。

外部按 `tree.reclaim_policy`（树元数据，不查 fs）分轮次即可：先把 `writeback_drop`
树排在 `swapout` 树之前，树内 clean 先于 dirty 由 `mem_wiring` 自己处理；避免有
干净/可再生文件页时先把 16 GiB swap 槽用光。

**swap 槽预算与 OOSwap 语义**：

- `mem_wiring` 的 swapout 分支必须把可用 swap 槽纳入预算（建议留低水位余量），
  一次换出不超过当前可用槽（且按 `2^order` 连续槽检查）。
- 某 chunk 要不到槽：**页保持 RESIDENT、不产生半换出**；`mem_wiring` 返回已回收的
  部分结果并把该页记为未回收（内部错误可为 `-ENOSPC` 但不得杀进程）。外部看到
  swapout 分支持续 0 产出就停止空转换出轮。
- **OOSwap 不是独立 kill 事件**：swap 满只表示这个页换不出去/匿名回收能力耗尽；
  真正的 OOM 判定是“RAM free 低于阈值且所有可回收途径（含 swap）都无法满足分配/
  水位”。0.2.x 暂不实现 OOM-killer，压力测试仍止于 RAM+swap 容量内；但语义上
  不得出现“先 OOSwap 杀一轮、还没到 OOM”的路径。

**防同一棵树被反复薅**：

- per-tree CLOCK 游标只前进/轮转，**不得每次调用都从 `pages.for_each` 头重扫**；
- 刚 fault / 刚换入 / 命中的页置 `kAccessed` 取得二次机会（写者前置项见下）；
- `content_mem_wiring_result.scanned_chunks` 让外部识别“扫很多但回收 0（全被
  `kAccessed`/pin/borrow/map_count 挡住）”的树，本轮跳过并把游标推进，避免死磕。

- 选候选**不按物理地址线性扫**（那是 `struct page` 的做法），按每树游标 +
  公共 CLOCK helper 近似 + `mem_wiring` 的宿主 eligibility 过滤；CLOCK / 候选 chain
  的通用循环不应在各宿主 callback 复制一份，宿主 callback 只负责本类型的过滤规则
  与单页动作（swapout 或 sync+drop）。
- **CLOCK 引用位口径**：`kAccessed` 必须由访问路径（fault/map/读写命中等）置位，
  由公共 CLOCK helper 在二次机会扫描时清除并决定是否降级；当前仓库中 `kAccessed`
  尚无写者，这是实现前置项，不能只写 `mem_wiring` 而不接置位路径。
- **锁 / 读写信号量归属（2026-12-21 拍板）**：外部只安排外围锁或读写信号量，
  `mem_wiring` 内部用短临界区取 `host.lock`；任何情况下 **外部不持 `host.lock`
  跨回调**，回调内也不持 `host.lock` 睡眠或发 I/O。若外部是通用 kswapd，它不能
  按 class 硬猜某个宿主需要 `i_rwsem`：要么宿主类型提供外围 reclaim lock/unlock
  钩子，要么按子系统拆 shrinker（VFS inode shrinker 自己持 `i_rwsem` 调 inode
  `mem_wiring`，anon/private 不需要 rwsem）。`i_rwsem` 不得跨整段 `mem_wiring`
  块 I/O 长持；外围锁只覆盖候选收集/状态切换窗口，I/O 由 chunk pin / `kWriteback`
  / `SWAPOUT` latch 保护（或 trylock+版本复核）。
- 映射页 `map_count > 0` **照样必须被回收，不得按 map_count 跳过**；但不能先 free
  后报错（会留悬空 PTE → UAF）：必须先完成 unmap-first（rmap 收集/保活 → 逐 AS 拆
  PTE → 同步 TLB shootdown 等全部 ACK）再写盘/翻状态/放帧。唯一跳过的是
  `state==BORROWED` 的别名记录本身；被借用源页 `borrow_count>0` 最后尝试 swapout。
- 与旧 `evict` 槽的关系：`mem_wiring` 是树级唯一外部回收驱动；`sync` 留作写回机制；
  现有 `content_host_ops::evict`（当前仅 bdev 实现、语义是文件页 drop）不再作为
  kswapd 的树级分派入口，规划收口为 `mem_wiring` 内部单 chunk drop helper 或删除。
- 存活链已分桶（§4）：遍历 = 逐桶扫 `head`，每桶只持本桶锁取快照（或以后换
  RCU），**不把全部桶锁一起拿**；桶数固定，遍历预算仍按「每树游标 + 全局每轮
  上限 + 让出」三件套（对象化草案 R1/R9）。
- 水位、预算、单/多 kswapd 沿用对象化草案 §6/§13（E1 单 kswapd）。

### 9.1 阶段 2 落地字段与接口（2026-12-22；R2/R3 推荐口径）

- **字段（实际名）**：`content_tree::reclaim_policy`（`uint8_t`，枚举
  `content_reclaim_policy_t`，publish 前定值）、`content_tree::page_seq` +
  `content_tree::page_wait`（`task_wait_queue`，锁实体 `page_wait.lock`）、
  `content_tree::clock_cursor_off`（4K 对齐 host 字节偏移，0=从头；
  `host.lock` 保护）。`content_tree::nr_chunks` 为 H1-a 保留字段，不维护；
  chunk 数用 `tree.pages.nr_entries()`。
- **等待/唤醒协议（R2）**：等待者先持 `tree->page_wait.lock` 读 `page_seq` 快照，
  放锁后在 `host->lock` 查 chunk 状态；busy/SWAPPED+on_dma/FAULTING 时再以
  `block_if_equal(&tree->page_wait, &tree->page_seq, snap, wait_other)` 进入
  「判谓词 + 入队」同一临界区（`page_wait.lock` 内）；状态变化方在改变
  chunk ready/busy 状态后调 `content_page_wake_all(tree)`（已落地于
  `src/ummu/ummu.cpp`）：锁内 `++page_seq` 一次 + `bq_pop_all`，出锁
  `bq_flush_pending`（>64 等待者分批），失败回滚路径同样调用。
  `page_wait.lock` 与 `host.lock`/`vm.lock`/`i_lock`/AS 锁互不嵌套。
- **`kAccessed` 写者/清位（R3.2）**：`chunk.h` 提供 `chunk_mark_accessed` /
  `chunk_clear_accessed` / `chunk_accessed` 入口；写者须持 `host.lock`。阶段 2
  仅落入口与 `ummu_harvest_pte_ad` 的 A/D 摘要回写；fault/读写/换入等访问路径
  置位接线已在阶段 5/6 完成（见 §9.2/§9.3），CLOCK 二次机会在公共 helper 实现时
  在 `host.lock` 内用 `chunk_clear_accessed` 清位。
- **PTE A/D 收割（R3.3，已落接口骨架）**：
  - `AddressSpace::scan_clear_pte_ad(vpn, npages, out_vpns, out_bits, cap,
    cursor, out_count)`：AS 写锁内以原子 CAS 清 4K present PTE 的 A/D 并合并
    并发置位；`out_bits` 为 `PTE_AD_ACCESSED(1)` / `PTE_AD_DIRTY(2)`；
    大页/5 级返回 `-EOPNOTSUPP`（已清部分保留），出锁后 `invalidate_low_half_range`
    等 ACK；零分配。
  - `ummu_harvest_pte_ad(host, off_lo, off_hi, stat*)`：
    `ummu_pte_ad_stat{scanned_pages, accessed_pages, dirty_pages, updated_chunks}`；
    固定栈批次快照 rmap（不 `new[]`），放 `host.lock` 调 AS，再回 `host.lock`
    换算 host 偏移写 `kAccessed`（A）/`kDirty`（D）；大页/TLB 错误归并 `-EIO`
    且部分完成保留；零堆分配。当前阶段 2 对 `BORROWED` alias 先按 alias 自身
    摘要保留（源 chunk 回写与 R1 保活/`bind_id` 游标留阶段 5/6 TODO）。
    既有 `ummu_mark_dirty_from_ptes` 暂保持原实现（阶段 5 可改走 D-only 复用）。
- **`mem_wiring` 契约（host.h）**：`out` 可为非空，`budget_pages==0` 幂等；
  返回 0 / 负 errno（`-EINVAL/-ENOMEM/-EBUSY/-EIO/-EOPNOTSUPP`）；最多回收
  `budget_pages` 个 4K 页（多页按 `2^order` 折算），部分完成写入 `out`；
  `scanned_chunks` 大而 `reclaimed_pages==0` 供外部跳过并推进游标。

### 9.2 阶段 5 落地（2026-12-22：宿主 mem_wiring + 换出/换入 + unmap-first）

- **reclaim_policy 定值**：`pure_mem_t`（`host_alloc_raw`/`ummu_host_zero_create`）、
  `private_file_t`、tmpfs inode 在 publish 前显式写 `swapout`；bdev shared inode
  （以及后续 RavenFS inode）写 `writeback_drop`；`page_state` 同步定值
  （pure/private `user_anonymous`，inode/bdev `user_file`）。
- **公共回收 helper**：`ummu_host_mem_wiring_common(h, budget_pages, out)`（声明于
  `ummu.h`，各宿主 `mem_wiring` 槽转调）：
  - 公共 CLOCK：`clk_pick_next_locked` 在 `host.lock` 内按 per-tree
    `clock_cursor_off` 取下一个条目并推进到 chunk 末尾；到尾部回绕 0 结束本批，
    下一批从头部继续（不回头重扫同一批）；`kAccessed==1` 二次机会清位并跳过本轮；
  - 选 victim 前对候选区间调 `ummu_harvest_pte_ad` 收割 PTE A/D（未映射页靠
    软件摘要）；`BORROWED` 别名记录、`pin_count>0`、`kOnDma`、`FAULTING`
    一律跳过；**不按 `map_count` 跳过**；
  - 映射页走硬 unmap-first：`ummu_host_unmap_first` 反复零分配
    `ummu_host_unmap_range_filtered(OWNED)`（disable → `invalidate_low_half_range`
    同步等全部 ACK）直到该 chunk `map_count==0`；随后 swapout/engine 或 drop
    在 `host.lock` 内复核（清除窗口内复发映射/脏位则回滚放弃）；
  - `swapout`：普通页先扫（phase 0），budget 仍有剩余才扫 `borrow_count>0` 的源页
    （phase 1，最后尝试）；源页换出前调 `ops->reclaim_unborrow` 关借闸 + 既有
    `vfs_private_invalidate_borrowed_range` 撤 alias PTE/归还 borrow，复核
    `borrow_count==0` 才继续（仍有在途 pin/map 时安全延迟，不换出仍被 alias
    映射的源帧）；无槽/引擎失败保持 RESIDENT（PTE 已拆但下次 fault 重装）；
  - `writeback_drop`：clean 直接摘树放帧；dirty 经现有 `ops->sync`（`chunk_dma_begin`
    + 清 kDirty → 锁外 sync → 写回后再收割 PTE D → 仍干净才摘树放帧）；失败恢复
    kDirty 保留帧/记录；缺 `sync` 返回 `-EOPNOTSUPP`；
  - 全路径回收零堆分配（固定栈批次 + swap 引擎预分配池；`ummu_chunk_release` 释放）。
- **被动换入/等待**：`ummu_host_wait_page_ready(host, off)` 按 R2 page_wait 序数法
  统一分派：RESIDENT&&!kOnDma（置 kAccessed 后返回）/ BORROWED（返回由私有路径
  处理）/ SWAPPED（policy=swapout 时经 `swap_engine_swapin_sync` 调引擎两阶段
  async/wait，失败保持 SWAPPED+槽并唤醒；policy≠swapout 防御 `-EFAULT`）/
  `FAULTING` 或 `kOnDma`（`block_if_equal` 宿 `page_wait` 后重查）；IF=0 返回
  `-EAGAIN`。`pure_mem`、tmpfs、inode host（含 bdev）、`private_file` 的
  load/fault/read/write/read_kernel/CoW 路径全部接入；访问/新建/换入成功置
  `kAccessed`（R3.2 写者）。
- **私有借用 R2.5**：源页 SWAPPED 时 `private_file_borrow_alias` 不建 alias，读取
  回退私有播种 `vfs_inode_read_kernel`（源 `tmpfs_read_kernel` 对已有逻辑页被动
  换入，不占新逻辑容量）；已存在 alias 的源若为坏记录仍 `-EFAULT`。
- **阶段 5 边界（阶段 6 已补齐，见下 §9.3）**：阶段 5 当时 rmap/unmap-first 快照按
  「单 AS/稳定绑定」口径使用 skip 游标；阶段 6 已落 R1 `binding.bind_id`/AS 回收引用
  保活、teardown drain、源页借用别名 gate+latch 与共享 tmpfs 单 latch 并发换入。测试覆盖见
  `swap_engine_test_draft.md` §阶段5/§阶段6。

### 9.3 阶段 6 落地（2026-12-22：多 AS/多岛并发、teardown 保活、源借用竞态）

- **R1 保活/版本**：`binding_t` 增 `bind_id`（全局单调、0 保留）、不可变 `owner_vm`
  （回指 `process_vm_table`）与 `prot` 模板；`ummu_bind` / `ummu_interval_split`（跨切点
  左半缩短+新右节点）/ `ummu_binding_resize`（brk 扩绑）在 `vm.lock(write) > host.lock`
  内更新几何并递增 `bind_id`。`AddressSpace` 增无锁单字原子 `reclaim_state`
  （bit63 dying + refs）：`as_try_get_reclaim` / `as_put_reclaim` / `as_begin_destroy` /
  `as_reclaim_refs`；`process_release_resources` 先置 dying，拆完 interval 后在
  `purge_pcid_caches_before_destroy`/delete AS 与 delete vm 之前无锁 drain refs==0。
- **零分配 rmap 快照**：`ummu_host_rmap_snapshot(host, chunk_off, chunk_bytes, filter,
  cursor, out, cap)` 在 `host.lock` 内按 `bind_id` 升序选/拷贝最多 cap 条（输出项已持 AS
  回收引用），过滤 chunk 状态/区间交集，`BORROWED` 经 `chunk_phys_base` 解源 ppn；
  不保留 binding/interval 裸指针。`ummu_host_unmap_range_filtered` / `ummu_interval_unmap_range`
  / `ummu_mark_dirty_from_ptes` / `ummu_harvest_pte_ad` 改为 `bind_id` 游标 + AS 引用保活；
  TLB ACK 后复核 binding 版本（`rmap_binding_version_ok_locked`），版本变化多轮重采；
  `map_count` 扣减校验快照 chunk 身份（绝不扣到替换后的新 chunk）。`ummu_interval_unmap_range`
  使用 `node->prot` 而非无锁读 interval。
- **mem_wiring 先 latch 再 unmap-first**：`ummu_host_mem_wiring_common` 选中 victim 后先
  `chunk_dma_begin(resident)`（被借用源页由 `ops->reclaim_unborrow` 在 `i_borrow_hold`
  闸门内撤 alias + 直接拿源 latch，返回 `out_dma_gen`；闸门释放前新 alias 复查源 `!kOnDma`），
  再 `ummu_host_unmap_first`（全部 AS PTE disable + `invalidate_low_half_range` 同步等 ACK）；
  ACK 后锁内复核同一 chunk/latch/pin==1/map_count==0/borrow==0，再走
  `swap_engine_swapout_latched_sync`。clean writeback_drop 在 latch 内摘树；dirty 在 latch
  内清 kDirty→sync→再收割 D→无新脏才摘树释放；失败恢复 kDirty 并清 latch+wake。
- **源 alias 与 swapin 竞态**：`private_file_borrow_alias` / `classify_pf_hit` /
  `pf_cow_pin_source` 拒绝源 chunk `kOnDma`；alias 被 pin 时 `drop_borrowed_range` 仍只
  detach/orphan 保留 borrow_count，`inode_host_reclaim_unborrow` 复核 borrow_count==0 才拿
  latch 并返回 -EBUSY，源页保持 RESIDENT；pin 归零后 `retire_borrowed` 归还 borrow_count。
- **共享 tmpfs 并发换入单赢家**：`ummu_host_wait_page_ready` 在 `host.lock` 内对
  SWAPPED&&!on_dma 直接 `chunk_dma_begin(swapped,&gen)` 抢 latch，赢家调用
  `swap_engine_swapin_latched_sync`（引擎 latched 入口不重复 begin；失败清 latch+wake_all），
  其余等待者看到 `on_dma` 后按序数法睡 `page_wait`（`block_if_equal` 判谓词+入队同临界区），
  醒来重查；不会再出现「输家 -EBUSY 误报/lost wake」窗口。`ummu_host_scan_resident` 跳过
  `kOnDma` 防 premap 在换出窗口重装 PTE。

---

### 9.4 阶段 7 落地（2026-12-22：水位 + kswapd + vm_stat，R4/R5）

- **水位/压力源（R4）**：`FreePagesAllocator` 增原子 `g_fpa_free_pages`（4K 页，
  alloc/free/free_range 成功路径按实际占用/归还页数更新；Init 末尾按 BCB 实测基线）；
  `get_free_pages()/get_total_pages()/get_free_bytes()` 为唯一 free/水位/观测同源。
  `memory/vm_pressure` 在 boot（kernel_start 早期）读 boot.cfg 去中心化旋钮
  `vm.watermark.low_pct` / `vm.watermark.high_pct`（缺省 10/20；1..99；非法或
  low>=high 回退默认）换算固定页数。FPA alloc 成功**释放 bcb.lock 后**调
  `vm_pressure_notify_if_low`：仅 free<=low 时在 `vm_pressure_state::q.lock` 内
  bump seq + `bq_pop_all`、出锁 `bq_flush_pending`（IF=0/IRQ 安全，不睡眠/不分配）。
  等待者同锁读 free+seq 再 `block_if_equal`，无丢唤醒窗口；free 增加不通知，high
  停止由 kswapd 每批重采 free 判断。**alloc 失败不递归回收/不睡眠**：返回
  `-ENOMEM/-EBUSY`；`#PF` raw body 与 IF=0 上下文不调 reclaim/shootdown。
- **树快照保活**：`ummu_tree_registry_scan`（`ummu.cursor`）逐桶持锁扫描，桶锁内
  仅做 `host_ref` 短取引用（唯一允许的 `g_tree_registry[b].lock > host.lock` 边；
  dying/ANON/PRIVATE 0→1 拒绝；INODE/BLOCK 0 活态），放桶锁后调用方处理并
  `ummu_host_put`。`vfs_inode_try_destroy` 在 `host.lock` 内先置 `host.dying=1`，
  封死 unpublish 前 0→1 回升 UAF 窗口。`clock_cursor_off` 仍由 `mem_wiring` 在
  `host.lock` 内推进（不回头重扫）。
- **kswapd（`src/ummu/kswapd.cpp`）**：架构无关单线程 `creat_kthread("kswapd")`，
  `vm_pressure_wait_low` 阻塞；`kswapd_shrink_cycle` 每批重采 free，`target=high-free`，
  `budget=min(target, 32)` 为全局缺口上限非每树配额；一次 batch 快照最多 8 个宿主，
  逐宿主重采水位并调 `mem_wiring`，失败/空转不 panic；`scanned_chunks>=8 且
  reclaimed==0` 记本轮跳过；到 high 立即停；每宿主后 `kthread_yield`；一整轮无
  产出且仍 free<=low 时等下一次压力事件（seq 变化），不忙等/无超时轮询。零分配
  （栈批 + 预分配 swap 池），不调 FPA alloc，free 不 notify，无自触发循环。
  **启动策略（偏差/选型）**：不在无 swap 的默认 boot 建线程（不扰动基线启动）；
  kshell `swapon` 成功后惰性 `kswapd_start()`，并提供 `kswapd start|stat` 运行期
  控制/观测命令；测试与运行期 `kswapdtest` 显式调用 `kswapd_start`/水位测试钩子
  `vm_pressure_test_set_watermarks`（不改 boot.cfg）。
- **vm_stat（R5）**：`memory/vm_stat` 原子计数与 `vm_stat_snapshot_read`；
  `chunk_account.h` 集中 Cached/Dirty（INODE/BLOCK RESIDENT 计 Cached；Dirty 跨
  全部内容树）、`chunk_dma_begin/end` 计 RESIDENT 出站 Writeback；swap 引擎同
  storage.lock 更新 SwapTotal/SwapFree/pswpin/pswpout；`mem_wiring` 成功出口计
  `kswapd_steal`；`SwapCached` 恒 0（换入即还槽）。`meminfo` 追加 `=== VM ===`
  （既有三段顺序/键不变），新增 `vmstat` 与 `swapcheck`（BCB 位图/free_slots/
  inflight/io_pool + vm_stat 对账）。
- **阶段 8 游标修正（2026-12-22，`49bf0125`）**：`kswapd_shrink_cycle` 每个收缩
  周期起始把 `g_tree_cursor.after=nullptr` 且 `buckets_left=shards`（保留当前
  `bucket` 起点做跨周期桶轮转），保证一个版本周期完整走遍全部宿主桶一次。上一
  周期若因达到 high / 预算提前返回而停在桶中途，旧行为下一周期沿 mid-bucket
  `after` 只续扫剩余桶，新发布到已扫描桶的宿主（尤其唯一可回收树）会被漏掉，
  收缩无产出后回等待，导致低水位持续无第二次唤醒。宿主
  `phase7_kswapd_host_test::test_new_host_not_missed_after_aborted_rotation` 以
  48 轮中止轮次+新发布宿主回归锁定。

---

## 10. 与现有模块的衔接 / 迁移

| 现有 | 新角色 |
|---|---|
| `mem_access_proxy_t` | **删除**；其 role 拆给 host（Inode 为主，pure_mem_t / private_file_t…） |
| `mem_access_proxy_t.pages`（RBTree<chunk>） | 迁入 host 独占的 `content_tree.pages` |
| `mem_access_proxy_t.rmap` | 迁为 host 的 `rmap`（C4） |
| `proxy_pool_t` / `slot_index` | 删除；稳定 handle 仅用于**打开文件/inode**（fd→handle→file），匿名无 fd |
| `ummu_interval_t.bindings` + `proxy_node_t` | binding 直连 host（`host*` + `host_off`） |
| `ummu/chunk.h` 的 `in_window_chunk` | 改名 `chunk`，作为 content_tree 页记录（保留 `order`） |
| `page_frame_state_mgr` | 保持物理账本；归属交给 content_tree |
| `对象化回收_draft.md` 的 object/handle/rmap | 沿用；「对象页索引」由 content_tree 承接 |
| `vfs_0_2_draft.md` §5 | 页缓存形态以本文件为准；`inode->content_tree` 即文件页缓存 |
| swap（原盘 / swapfile） | `SWAPPED` chunk 槽编码 + `swap_slot_table` 反查沿用对象化草案 §7 |

迁移分步（**大改，独立阶段，不塞进 vfs 0.2 的切片**，每步可编译 + 过 TCG，宪法 §7.4）：
1. **搬家（H1，详见 `Docs/MemoryManagement/h1_de_proxy_draft.md`）**：binding 直连 host；
   `pages`/`rmap` 从 proxy 搬到各 host 类型（Inode 为主，pure_mem_t / private_file_t…）；
   删除 `proxy_pool_t`。行为不变，分 H1-a/b/c 三小跳落地。
2. **池化 + class + 统一遍历**：宿主内联 content_tree 并挂入分桶存活链，host 反指 + ops，kswapd 逐桶遍历。
3. **uelf 播种 + swap 分派**：`seed_private_file` + `private_file_t`（PRIVATE_FILE），
   swap 按 ops 分派。
4. **（H1.5）页索引换基数树**：只换 `page_index_t` 内部实现（§3.1），
   host / kswapd / 接口不变；以 §3.1 的准入作判据（详见 `h1_5_xarray_draft.md`）。
   已于 H1.5 完成（commits `54e974a`/`255358e`/`ccfc7dd`/`0a1c8cd`/`4b4f9b3`）。
5. （0.4）CoW 懒共享 / 两级反查。

---

## 11. 与 0.0.x / 0.2 的关系

- 这是**地基**改动：0.0.x 已落地的 `proxy.pages + rmap + sweep` 是前身；落地后 vfs 0.2 的
  页缓存 / swap / 对象回收都建在 content_tree + host 上。
- 因此它**不写进 `vfs_0_2_draft.md`**，而作为独立前置；vfs 0.2 §5 只留指针。
- 建议定位为「host/content_tree 重构阶段」（编号待设计方定），在 vfs 0.2 页缓存切片之前完成
  迁移第 1–3 步；**第 4 步（换基数树）已提前到 H1.5**，作为独立基座替换跳，
  不再等 vfs 0.2.2。

---

## 12. 契约矩阵增行（多样性纪律）

| 操作 | RavenFS inode | tmpfs inode | pure_mem_t | private_file_t |
|---|---|---|---|---|
| `reclaim_policy` | `writeback_drop` | `swapout` | `swapout` | `swapout` |
| `fault(off)` 取/造 chunk | extent→块 I/O→页缓存 | shmem 命中/生成 | 零页（懒分配） | 未播种块从源 inode 取；已播种返回自有 chunk |
| `mem_wiring` 回收 | clean 丢 / dirty sync 后丢 | RESIDENT 换出到 swap（映射页 unmap-first；被借用源页最后尝试） | 换出到 swap | 仅 owned RESIDENT 换出；跳过 `state==BORROWED` 别名记录 |
| `sync` 写回 | ✅ | 无（返回 0/`-EINVAL`） | 无 | 无（写段是私有副本） |
| `truncate` | 释放 extent | 释放 chunk | 释放 chunk | 释放 chunk |

**只读段直连 inode、写段播种**都只用 `fault` 一行，因此 tmpfs / RavenFS 通用；
任何一格只对一种后端成立，合并前重新讨论。

---

## 13. 风险与反证

| # | 风险 | 止损 |
|---|---|---|
| R1 | eager 播种把 exec 变成大内存占用 | `private_file_t` size 上限 + ENOSPC；实测 exec 峰值超预算 → 0.4 提前上懒 COW |
| R2 | 注册表遍历让 kswapd 全树扫描，成本随树数线性恶化 | 每树游标 + 存活链 + 全局预算；扫描/回收比恶化 → 加候选链 |
| R3 | 删除 proxy 时遗漏某条绑定/反查路径 | 以 `ummu_proxy_binding_draft.md` §16 已落地项为清单逐条迁移 |
| R4 | host 反指与 CoW 血统混淆 | C3 明确：反指允许、血统禁止；出现「池按父子回收」→ 停 |
| R5 | class 被用来反推权限/映射 | 出现「按 class 判 prot」→ 停，权限只在 VMA |
| R6 | 搬掉 proxy 时破坏 handle / 打开文件语义 | handle 只管打开文件/inode，匿名无 handle；迁移前定死 §14.2 第 1 条 |
| R7 | 又变成第二种「全局 paddr→host 表」 | 不做 paddr 索引；C1 靠结构性单宿主，不靠全局反查表 |
| R8 | chunk.state 被 0.4 的共享/只读需求撑爆 | state 预留扩展位，不把编码钉死；0.4 加 shared/read-only 状态 |
| R9 | `private_file_t` 的源 inode 在 unlink-but-mapped 时悬空 | 0.2 仅「文件未删除」前提成立；无 dentry 存活 inode 留 VFS 后续 |
| R10 | 多页 chunk 被迫拆分（细粒度 truncate/punch）时 map_count / pin_count 需重分配 | v1 chunk 不拆分、truncate 按整块；出现拆需求 → 该区域改 order=0 或单独立项 |
| R11 | `reclaim_policy` 与 fs 事实漂移，或实现者又按 class/fs 猜策略 | publish 前由具体后端定值、之后只读；C10 强制 class/policy/ops 自洽；审查发现按 fs 分裂 ops 表或按 class 猜 swap → 停 |
| R12 | 外部错持 `host.lock`/`i_rwsem` 跨 `mem_wiring` I/O 造成死锁或长阻塞 | 契约写明外部只安排外围锁/读写信号量、`host.lock` 绝不跨回调持有；通用 kswapd 不硬取 `i_rwsem`；块 I/O 只用 chunk pin/latch 保护 |
| R13 | 低压力下一棵树被过度换出，swap 槽先于 OOM 耗尽（OOSwap） | 只在低/高水位间按 `target=high-free` 回收、`budget` 是全局缺口上限而非每树配额、分批轮转；回收优先级 clean file → dirty file → swapout；swap 槽纳入预算、无槽页留 RESIDENT、OOSwap 不单独杀进程（OOM 只看 RAM+swap 是否真耗尽） |

---

## 14. 待拍板与已定

### 14.1 已定（2026-12-12）

| # | 项 | 决策 |
|---|---|---|
| 1 | ops 形态 | **函数指针表**（不用虚函数）；命名 **`content_host_ops`**，**不沿用 `vm_object_ops`** |
| 2 | host 抽象 | `content_host_t` **内嵌**进 `Inode` / `pure_mem_t` / `private_file_t`（不继承） |
| 3 | 命名 | 背衬持有者概念族 = **host**；页记录 = **chunk**；不再用裸词 owner / `in_window_chunk` / `page_node` |
| 4 | 分配器 | `chunk` 走 **kemalloc**（size-class slab / extent，按需增长）；`content_tree` 是**宿主内联成员**，不单独分配；不再讨论「每树 slab vs 全局池」，也没有定容池耗尽问题 |
| 5 | 耗尽语义 | kemalloc 返回 `status::out_of_memory` → 内核 shim 映射负 errno；缺页分配失败 → `-ENOMEM` |
| 6 | 多页 chunk 计数 | `map_count` = 覆盖 chunk 的 PTE 总数（按页累计，共享下无上限）；`pin_count` 按 chunk 计；v1 chunk 不拆分、truncate 按整块 |
| 7 | 页索引切换时机 | **提前到 H1.5**（`h1_5_xarray_draft.md`）；原「vfs 0.2.2 稳定后」作废。**H1.5 已落地（a..d，2026-12-12）。** |
| 8 | 基数树大 order | **Linux 式多槽 + sibling**；首槽真指针，其余 sibling；不做「只占头部」。**H1.5 已落地（d 跳）。** |
| 9 | 基数树轮子 | `Ktemplats::XArray`，独立 `src/include/lib/xarray.h`，**存非拥有 `T*`** |
| 10 | 路径压缩 | H1.5 **只做空节点剪枝 / 根收缩**，不做前缀压缩；稀疏窗口实测记录，H2 再评估 lazy expansion |
| 11 | RCU 预留 | H1.5 **不加任何 RCU 字段**；节点 `shift` 发布后不可变、结构变化单指针发布、释放集中到 `retire_node()` |
| 12 | 存活链分桶（2026-12-13） | **提前分桶**：boot.cfg `ummu.tree.shards`（缺省 64，1..4096，向上取 2 的幂）；桶数组 + 每桶锁在 `kernel_start` 用 `new[]` 分配，`.bss` 只存发布指针；插入随机选桶 + `try_lock` 失败退让到相邻桶；删除按 `reg_bucket` 定位。 |
| 13 | 树归宿主（2026-12-13） | `content_host_t` **不存 `content_tree*`**；具体宿主内联树（v0: `pure_mem_t::tree`）。`host_alloc_raw` 只接反指，字段填完后 `host_publish` 才挂分桶链；释放时清 `pages` → 摘链 → `delete` 宿主。 |
| 14 | 回收策略字段（2026-12-21） | `content_tree` 新增 `reclaim_policy`（`writeback_drop` / `swapout`），publish 前定值、之后只读；`content_host_ops` 仍按宿主类型绑定、不按 fs 绑定；tmpfs 与 RavenFS 同 `CONTENT_INODE` class，靠各自树的 policy 区分，不给 tmpfs 单列 class。 |
| 15 | 树级回收入口 `mem_wiring`（2026-12-21） | `content_host_ops::mem_wiring(h, budget_pages, &res)`（`res: reclaimed_pages/scanned_chunks`）为唯一树级回收驱动；内部用公共 CLOCK helper，宿主类型只管 eligibility 与单页动作；外部安排压力/预算/生命周期与外围锁/读写信号量；`sync` 留作写回机制，旧 `evict` 槽收口；只跳过 `state==BORROWED` 的别名记录，被借用源页 `borrow_count>0` 最后尝试 swapout；`map_count>0` 页照样必须回收（unmap-first + 同步 TLB shootdown，绝不按 map_count 跳过）。 |
| 16 | 全局预算与停止条件（2026-12-21） | 低水位唤醒、高水位停止，无压力不调用；`target = max(0, high_free - free)`；`budget_pages = min(remaining_target, batch)` 是全局缺口上限不是每树配额；`mem_wiring` 严格不超预算（多页 chunk 按 4K 折算）；分批轮转树并每轮后重采水位。 |
| 17 | 回收优先级 / 防过度换出（2026-12-21） | 按 `tree.reclaim_policy` 轮次：clean 文件页 drop → dirty 文件页 sync+drop → `swapout` 最后；swap 槽纳入预算（无槽页留 RESIDENT、不杀进程，OOSwap 不是独立 kill 事件，OOM 看 RAM+swap 真耗尽）；per-tree 游标不回头重扫、`kAccessed` 二次机会、`scanned_chunks` 大而回收 0 的树本轮跳过并推进游标。 |
| 18 | 阶段 2 元数据/接口布局（2026-12-22，按 research R2/R3 推荐） | `content_tree` 增 `uint8_t reclaim_policy`（`CONTENT_RECLAIM_WRITEBACK_DROP=0`/`CONTENT_RECLAIM_SWAPOUT=1`，默认 swapout、publish 前定值）、`uint64_t page_seq`、`task_wait_queue page_wait`、`uint64_t clock_cursor_off`；无自带树锁（pages/cursor 归 `host.lock`，seq/queue 归 `page_wait.lock`）。`page_wait.lock` = `task_wait_queue::lock` 实体，与 host.lock/vm.lock/i_lock/AS 互不嵌套；`content_page_wake_all(tree)` 锁内 bump seq 一次+pop、出锁 flush。`content_host_t` 增 `page_state`（默认 anon，inode 置 user_file）。 |
| 19 | 阶段 2 `mem_wiring` 槽与旧 `evict`（2026-12-22） | `content_host_ops` 末尾追加可选 `mem_wiring(h, budget_pages, out)`：外部不持 host.lock/可睡眠；跳过 BORROWED 别名/pin/on_dma/FAULTING，不按 map_count 跳过；`out` 写 `reclaimed_pages<=budget_pages`/`scanned_chunks`；负 errno 契约见 host.h（-EINVAL/-ENOMEM/-EBUSY/-EIO/-EOPNOTSUPP，部分保留）。旧 `evict` 继续保留给既有 bdev/测试，阶段 5 收口删除或降为内部 helper（TODO）。 |
| 20 | 阶段 2 PTE A/D 收割与 kAccessed 入口（2026-12-22，按 research R3） | `AddressSpace::scan_clear_pte_ad(vpn,npages,out_vpns,out_bits,cap,cursor,out_count)`：AS 写锁内原子 CAS 清 A/D（合并并发置位），位掩码 `PTE_AD_ACCESSED=1`/`PTE_AD_DIRTY=2`，大页 `-EOPNOTSUPP`、出锁 TLB 失效、零分配。`ummu_harvest_pte_ad(host,off_lo,off_hi,stat*)`：固定栈零分配 rmap 分批 + AS 扫描 + 摘要回写，错误归并 `-EIO` 部分完成；阶段 2 BORROWED alias 先写自身摘要（源回写/R1 保活留 TODO 阶段5/6）。`chunk.h` 增 `chunk_is_*`/`chunk_state_invariant_ok`/`chunk_mark_accessed`/`chunk_clear_accessed`。 |
| 21 | 阶段 4 统一释放分派（2026-12-22） | chunk 删除统一走 `ummu_chunk_release`（`src/ummu/chunk_release.cpp`）：调用方短持 `host.lock` 摘链后锁外分派——RESIDENT 放帧（可选宿主回调，如 tmpfs）、SWAPPED 经 `swap_engine_release_slot_for_area` → `swap_storage_t::release_swapped_slot` 还槽并更新计数（绝不把槽编码交 FPA）、BORROWED 仅经 `retire_borrowed` 归还 borrow_count 后 delete、`kOnDma`/`FAULTING` 返回 `deferred_busy`；`ummu_chunk_release_wait(host, off)` 仅线程态 IF=1 经 `page_wait` 序数法等待（IF=0 返回 `-EAGAIN`）。覆盖 pure release/sweep、tmpfs、private_file、bdev、writeback 释放点；锁内不做 FPA/storage lock/睡眠。 |

### 14.2 待拍板

1. **handle 来源**：删除 proxy 后，`fd→handle` 仅绑定打开文件/inode（匿名无 fd），确认？
2. **CLOCK 细节**：字段/接口已按 research R3 收口并落阶段 2（`clock_cursor_off`、
   `kAccessed` helpers、`scan_clear_pte_ad`/`ummu_harvest_pte_ad`）；访问路径置位接线、
   `BORROWED` 源摘要回写与 CLOCK 公共 helper 的实际回收轮次留阶段 5/6 实现验证。
3. **迁移顺序**：是否按 §10 的第 1–5 步拆跳？阶段编号怎么定？
4. **基数树 H1.5 的量化记录口径**（§3.1）：宿主混沌与 KVM 27/27 已是硬判据；
   稀疏窗口的节点数 / 内存 / 树高只记录、不设硬门槛，H2 再决定是否上 lazy expansion。
   （2026-12-12 设计方拍板：H1.5 不引入前缀压缩。）

> 原 14.2 第 4 条（tmpfs inode 走 INODE+swap 还是单列 class）已于 2026-12-21
> 随第 14 条拍板关闭：同 class，策略由每树 `reclaim_policy` 声明。

---

## 15. 参考

- `Docs/MemoryManagement/2026-12-04_对象化页面回收_draft.md`
- `Docs/SparrowOS_user_call/ummu_proxy_binding_draft.md`
- `Docs/vfs/vfs_0_2_draft.md`
- `Docs/SparrowOS_user_call/user_elf_abi_v0.0.0_draft.md`、
  `Docs/SparrowOS_user_call/linux_static_exec_load_study_draft.md`
- `Docs/MemoryManagement/LRU_SWAP设计演进记录.md`（历史）
- 分配器：`Docs/MemoryManagement/kemalloc_design_draft.md`、
  `Docs/MemoryManagement/kemalloc_wbs_draft.md`、`src/include/memory/kemalloc/kemalloc.h`
  （chunk / 描述符的分配来源）
- 代码前身：`src/include/ummu/proxy.h`（`mem_access_proxy_t.pages`/`rmap`）、
  `src/include/ummu/chunk.h`（`in_window_chunk` → 改名 `chunk`）、`src/include/ummu/interval.h`
  （`bindings` / `find_binding`）、`src/include/ummu/proxy_pool.h`（将被删除）
- `Docs/LockDiscipline.md`（content_tree / host 锁纳入锁序，必须同步）
