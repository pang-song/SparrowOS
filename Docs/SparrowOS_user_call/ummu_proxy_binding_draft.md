# UMMU proxy / binding 模型与 0.0.2 根基草案（方案 B）

> 草案 — 2026-12-08
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，随时可被设计方一句话覆盖。
> 决策上下文在 git log；本文件只写「方案 B 的模型、不变量、操作与验收」。
>
> 决策来源（2026-12-08 设计方）：
> 1. **采用方案 B**：`proxy` 与 VMA（`ummu_interval_t`）解耦，一个 proxy 可被任意多个
>    VMA / 进程通过 binding 共享；mprotect **只切 VMA 与 binding，不切 proxy**。
> 2. 权限只属于 `ummu_interval_t::prot`；proxy / binding 不带 R/W/X。
> 3. 空洞判定不新增字段：用 `proxy.rmap` 的窗口并集求补集（「绝对空隙」），
>    驻留 chunk 不得落在空隙里；孤儿页在变孤儿的那次操作内释放，绝不交给 swap。
>
> 关联：
> - `Docs/SparrowOS_user_call/ummu_fault_upcall_draft.md`（#PF upcall / fetch_page / 默认 handler）
> - `Docs/SparrowOS_user_call/mmap_munmap_exit_v0.0.0_draft.md`（mmap/munmap 首批调用）
> - `Docs/SparrowOS_user_call/uabi_versioning_draft.md`（0.0.2 = mprotect / brk / 部分 munmap）
> - `Docs/SparrowOS_user_call/linux_static_exec_load_study_draft.md`（§4.13 / §4.14：file + anon + COW 语义）
> - `Docs/LockDiscipline.md`（锁分法 / 锁序；本文件的锁改动必须同步该档案）

---

## 0. 一句话

> **proxy 是背衬对象，interval 是 VMA（权限唯一来源），binding 是两者之间的子窗口映射。**
> mprotect / 部分 munmap 只切 VMA 与 binding；proxy 的生命周期靠 refcount；
> 页的正确性靠「驻留 chunk 集合 ⊆ rmap 窗口并集」。

A 方案（proxy ⊆ 单个 VMA、切分时要拆 proxy）被否决。B 的代价不是拆 proxy，
而是维护 **binding 子窗口 + refcount + 空洞清扫**；这三样在后面 fork / COW /
shared file mmap / swap 里都要用，属于一次投入长期复用。

---

## 1. 三层对象（沿用现有结构，不新增大类）

```
process_vm_table（每进程 VMA 表）
  └ ummu_interval_t        一段连续 VA，**持 prot**，bindings 升序
       └ proxy_node_t      binding：[vbase, vbase+bytes) ⊂ interval
                             → proxy 窗口 [proxy_off, proxy_off+bytes)
  mem_access_proxy_t       背衬对象：窗口 [0, window_size)，持 pages / rmap
```

| 对象 | 现有字段 | 语义 |
|---|---|---|
| `ummu_interval_t` | `vbase/vend/prot/bindings/fault/owner_slot` | VMA；**权限唯一来源** |
| `proxy_node_t` | `vbase/bytes/proxy_off/proxy/owner_interval/by_vma/by_proxy` | 一次子窗口映射；双侵入链（interval 有序链 + proxy 反查链） |
| `mem_access_proxy_t` | `flags/refcount/window_size/source_inode/in_inode_base/slot_index/blob_pbase/copy_pbase/copy_bytes/pages/rmap/lock` | 背衬对象；无虚拟地址、**无权限** |
| `chunk` | `in_window_off/real_address/order/state/map_count/pin_count` | 窗口内页记录（驻留 / 换出 / FAULTING） |

### 1.1 现状对照（哪些已经设计好、哪些还没接线）

| 设计点 | 现状 | 本文件要求 |
|---|---|---|
| `proxy_node_t.proxy_off` | 存在，但 `ummu_bind` 恒写 0 | 正式启用：binding 可以是 proxy 的任意子窗口 |
| `mem_access_proxy_t.refcount` | 仅 `create` 置 1、`destroy` 减 1；`bind` 不增减 | bind/unbind 各增减一个「绑定引用」；归零释放 |
| `mem_access_proxy_t.rmap` | 已存在，`bind` 插入 / `unbind` 摘除 | 作为「覆盖集合」的**唯一权威**，用于空洞判定 |
| `chunk.map_count` | 字段存在，已由 #PF 建 PTE 时按「实际新增 PTE」++（`ummu_chunk_put`） | 撤 PTE 时 -- 尚未接线（teardown 整体销毁，不做逐页回扣）；供 reclaim 判定「当前是否映射」 |
| `AddressSpace::protect_low_half_range` | **不存在** | 新增：按范围改 present PTE 的 access 位（保留 ppn） |
| `ummu_interval_teardown` | 按 interval 收集 proxy 并 destroy | 改为只 unbind；proxy 在最后一个引用归零时回收 |
| `ummu_bind` | 不校验 `proxy_off + bytes`、不增 ref | 增加 `proxy_off` 参数 + 范围校验 + ref++ |

---

## 2. 硬不变量

违反任意一条 = 该 commit 未完成。

- **I1 权限唯一来源**：R/W/X 只存在于 `ummu_interval_t::prot`。proxy / binding /
  chunk 不携带任何访问权限。
- **I2 binding ⊆ interval**：`iv.vbase ≤ b.vbase && b.vbase + b.bytes ≤ iv.vend`。
- **I3 binding ⊆ proxy 窗口**：`b.proxy_off + b.bytes ≤ b.proxy->window_size`。
- **I4 多对多共享**：一个 interval 可以绑多个 proxy；一个 proxy 可以被任意多个
  interval（跨进程亦可）通过各自的 binding 引用。binding 节点**不跨 interval 共享**。
- **I5 refcount**：`refcount = 创建引用(1) + 绑定引用(N) + 快照引用(M)`；只有归零
  才允许 `pages.clear()` + 归还池槽。
- **I6 无孤儿页**：任一时刻，proxy 的驻留 chunk 集合必须 ⊆ rmap 窗口并集
  （记作 `C`）。即 `[0, window_size) \ C`（记作 `H`，绝对空隙）内不得有 chunk。
- **I7 页身份**：一个 chunk 对应 proxy 窗口内的一个 4K 偏移；v0 一页一 host。
  共享靠「同一 proxy 被多次绑定」，不靠多个 chunk 指向同一 paddr。
- **I8 VMA 内 binding 有序不重叠**：`bindings` 按 `vbase` 升序；同 interval 内
  相邻 binding 不重叠（切分负责保持）。
- **I9 一个 interval 一个 prot**：全区间统一；要出现两种 prot，必须切成两个 interval。
- **I10 没有 binding 就没有 PTE**：PTE 只由「binding + interval->prot」产生；
  binding 摘除后，对应 VA 的 PTE 必须先撤掉。

---

## 3. refcount 生命周期

### 3.1 引用种类

| 引用 | 谁持有 | 何时增 | 何时减 |
|---|---|---|---|
| 创建引用 | `ummu_proxy_*_create` 的调用方（loader / mmap / stack） | create 后 `refcount=1` | bind 成功后显式 `ummu_proxy_put()`；失败路径同样 put |
| 绑定引用 | 每个 `proxy_node_t` | `ummu_bind` | unbind / 切分删除该节点 |
| 快照引用 | `proxy_pool_t::lookup_ref`（诊断 / 未来迁移） | lookup_ref | 对应 put |

**注意**：`create` 返回值本身不是「绑定」，必须显式释放创建引用；否则 teardown
后 refcount 永远不会归零，proxy 池慢性泄漏。这是 B 方案最容易漏的一处，
每个 create → bind 站点（`process_map.cpp` 三段、`process_map_stack`、
`syscall.cpp` mmap）都要逐个核对。

### 3.2 状态迁移

```
create        ref=1
bind          ref++
bind 失败回滚  ref--（回到 create 引用）
put（创建方）  ref--
unbind        ref--
ref==0        → 释放 anon 物理页 → pages.clear() → pool.free(slot)
```

- `ummu_proxy_put(p)`：放弃一个非绑定引用；归零时走释放。
- `ummu_bind` / `ummu_unbind*`：内部维护绑定引用，调用方不用手工加。
- `proxy_pool_t::free` 仍要求 `refcount==0 && rmap.empty() && pages.empty()`；
  「归零释放」路径负责把 pages 清干净（归零 ⇒ 无 binding ⇒ 无 PTE ⇒ 全部是
  空洞，见 §7）。

---

## 4. binding 操作

### 4.1 bind（带子窗口）

```
ummu_bind(iv, proxy, vbase, bytes, proxy_off, kurd)
  校验 I2 / I3 / vbase+bytes 不溢出
  分配 proxy_node_t（kpool）
  插入 iv->bindings（按 vbase 升序；调用方持 vm 写锁）
  proxy ref++（池锁）
  持 proxy->lock：rmap.push_back(node)
  失败：逆序回滚（摘链、ref--、delete node）
```

现有调用点传 `proxy_off = 0`。

### 4.2 unbind

- 单节点：从 `iv->bindings` 摘除 → 持 `proxy->lock` 从 `rmap` 摘除 → ref-- →
  delete node；ref 归零则释放。
- `ummu_unbind_all(iv)`：循环单节点；**不再**收集 proxy 去 destroy。

### 4.3 split（单切点，核心原语）

对 binding `b: [V, V+B)`、`proxy_off = p`、切点 `X`（页对齐，`V < X < V+B`）：

```
左：vbase=V,     bytes=X-V,       proxy_off=p,           proxy=P  （原地改 b）
右：vbase=X,     bytes=V+B-X,     proxy_off=p+(X-V),     proxy=P  （新建，ref++）
```

- 不修改 `window_size`、不搬 chunk、不复制物理页；
- 若 `X == V` 或 `X == V+B`，不切；
- 右节点的 `proxy_off` 是 B 方案正式启用的字段。

### 4.4 split（三分）

mprotect 在 interval 中间时，先按 `a` 切一次，再对右侧按 `b` 切一次，得到
`[V,a)`、`[a,b)`、`[b,V+B)` 三段。每段各自 interval + 各自 prot；binding 用
§4.3 的公式逐段调整。**三段拼起来仍覆盖原范围，`C` 不变，不产生空洞。**

---

## 5. mprotect（0.0.2）

### 5.1 参数与校验

- `addr` 必须页对齐，否则 `-EINVAL`；
- `len` 向上取整到页；`len == 0` → 成功 no-op；
- `prot` 只取 R/W/X 三位，其余位忽略（与 Linux 一致）；
- **W+X 允许**（设计方 2026-12-08）：x86 PTE 的 W 与 X 是两个独立位，
  0.0.2 不做安全策略，`ummu_interval_t::prot` / PTE 照实设置；
  注意 ELF 加载器对 `p_flags` 的 W^X 拒绝**保持不变**，仅 mprotect 放开；
- **范围含空洞 → `-ENOMEM`**（设计方 2026-12-08，POSIX 口径）：
  `[addr, addr+len)` 必须被 VMA 完全覆盖；任一页没有 VMA 就整笔失败，
  不做「跳过空洞」的半成功。

### 5.2 流程

```
for 每个与 [addr, addr+len) 相交的 interval iv:
    改写区间 m = [max(iv.vbase, addr), min(iv.vend, addr+len))
    if m == iv 全区间:
        直接改 iv->prot
    else:
        split iv at m.start 与 m.end（§4.4）
        把 m 对应 interval 的 prot 设为新值
// 元数据完成后（放 vm 写锁）
for 每个被改写的 m:
    as->protect_low_half_range(m.vbase>>12, npages, m.prot)   // 只改 access 位
    按 AS 需要 flush / shootdown
```

### 5.3 已有 PTE 的处理

**不要**用 `enable_low_half_vm_interval` 重映射来「改权限」——它需要 paddr，而
blob 页不在 `proxy.pages` 里（§10.3）。新增：

```
AddressSpace::protect_low_half_range(uint64_t vpn, uint64_t npages, pgaccess access)
  - 遍历范围内 present PTE，仅改写权限/缓存位，保留 ppn；
  - 不分配页、不改 VMA；
  - 由调用方决定 flush / shootdown 范围。
```

### 5.4 合并（推迟）

切分后不合并相邻同 prot 的 interval。正确性无损，只是 VMA 数增加。
`vma_merge` 等 VFS 成熟后再做，不混进 0.0.2。

### 5.5 0.0.2 的映射种类范围

mprotect / 部分 munmap 在 0.0.2 只支持 **anon 背衬**的 VMA：

- 用户栈（`process_map_stack` 的懒 anon proxy）；
- mmap 匿名段；
- PT_LOAD 的匿名尾巴（BSS / 文件后零页）以及文件尾的私有边界页
  （`copy_pbase/copy_bytes` 那个 anon proxy）。

只要目标范围触及 `UMMU_PROXY_FILE`（blob 整页文件背衬）的 binding，
整笔返回 `-EINVAL`，不静默半支持。file-backed 的 mprotect / 部分 munmap
留到 0.0.3 / 0.2 页缓存把文件页记进 `proxy.pages` 之后。

注意：一个 PT_LOAD interval 往往同时含 blob binding 和 anon tail binding，
所以对 PT_LOAD 做 mprotect/部分 munmap 时，范围必须只落在 anon 尾巴上；
跨到 blob 部分就整笔 `-EINVAL`。

---

## 6. 部分 munmap（0.0.2）

```
1. 按 §4.4 把目标范围从 interval 中切出来（得到待删 interval D）
2. 对 D 的每个 VA 页：
     - 若该页已驻留（能找到对应 chunk）：chunk.map_count--
     - 撤 PTE（disable_low_half_vm_interval 的范围版）
3. ummu_unbind_all(D)              // binding ref--
4. ummu_proxy_sweep_holes(proxy)   // 见 §7；把因此产生的孤儿页立即释放
5. 销毁 D 的 interval 对象
```

注意顺序：**先撤 PTE，再 unbind，再 sweep 释放页**。反过来会留下指向已释放
物理页的 PTE。

0.0.2 只对 anon 背衬执行（§5.5）；范围触及 blob binding 时直接 `-EINVAL`，
不进入上述流程。

---

## 7. 空洞与页状态（B 方案的核心补充）

### 7.1 定义

对 proxy `P`：

```
C = ∪  [node.proxy_off, node.proxy_off + node.bytes)   for node in P.rmap
H = [0, P.window_size) \ C                              // 绝对空隙
```

`C` 是「有主人的偏移集合」；`H` 是没有任何 binding 覆盖的偏移。
`P.rmap` 是全局反查链（跨 interval、跨进程），所以 `C/H` 天然全局正确。

### 7.2 三种页状态

| 状态 | 判定 | 含义 | 回收动作 |
|---|---|---|---|
| 已映射 | `off ∈ C && chunk.map_count > 0` | 有 PTE 指向 | 正常 swap / COW |
| 有主未映射 | `off ∈ C && chunk.map_count == 0` | 有 binding 覆盖，当前没装 PTE（别的 VMA/进程可能装） | 可换出，换回后仍能被 #PF 找到 |
| **孤儿** | `off ∉ C`（即 `off ∈ H`） | **没有任何 binding 覆盖** | **立即释放，禁止 swap** |

### 7.3 为什么孤儿不能 swap

换出的前提是「将来还能换回」。孤儿没有任何 binding，**没有任何路径能再缺页
到该偏移**。脏页写进 swap 后永远不会被读回——不是占物理页，是**永久占 swap
槽**。所以必须先释放，而不是让 swap 扫描器去猜。

### 7.4 sweep 算法

```
ummu_proxy_sweep_holes(proxy):
    # proxy->lock 内：收集 + 求并集
    intervals = [ (n.proxy_off, n.proxy_off + n.bytes) for n in proxy.rmap ]
    sort intervals by begin; merge overlaps
    holes = complement(intervals, 0, proxy.window_size)

    victims = [ c for c in proxy.pages if c.in_window_off ∈ holes ]
    # 擦除 pages 必须在收集之后（RBTree 不支持边遍历边 erase）
    for c in victims: proxy.pages.erase(c)
    # 物理页释放：anon 逐页 FreePagesAllocator::free；
    # 文件 chunk（将来记账）只丢记录，不释放 backing
```

复杂度 `O(k log k + |victims|)`，`k = rmap.size()`。

### 7.5 调用时机

- **unbind / interval 收缩 / 部分 munmap 之后**立即调用：孤儿在产生的那次操作
  内被释放，swap 扫描永远看不到 `H` 内的页；
- **swap / reclaim 扫描入口**再调用一次（或 assert `H` 内无 chunk）作为防御；
- **bind 不产生空洞**（只缩小 `H`），不需要 sweep；
- **mprotect 的 split 不改变 `C`**，理论上不需要 sweep，可顺手 assert。

### 7.6 文件背衬

blob / inode 页当前不进 `proxy.pages`（`fetch_page` 直接返回背衬地址），
因此「孤儿 chunk」问题只存在于 anon。将来若给文件页记账，同样遵守 I6：
chunk ⊆ C；空洞内的文件 chunk 只丢记录，backing 不动。

---

## 8. `map_count`

- 定义：当前有多少个 PTE 映射到这个 chunk（跨 VMA / 跨进程累计）。
- 维护点：
  - `#PF` 成功 `enable_low_half_vm_interval` 后 `++`；
  - 部分 munmap 撤 PTE 时 `--`；
  - 进程 teardown 直接销毁 AS，可不维护（没有后续读者）。
- 用途：reclaim 判断「有主未映射」；**不**用于空洞判定（空洞只看 `C`）。

---

## 9. 锁序与并发

沿用并明确（改动须同步 `Docs/LockDiscipline.md`）：

```
process_vm_table.lock  >  mem_access_proxy_t.lock
取 proxy.lock 必须 spinlock_interrupt_about_guard（先关中断；pages 树的 insert 可在该临界区内分配，属受控例外）
```

- `refcount` 增减走池锁；**池锁与 proxy.lock 不嵌套**：bind 先改 interval 链，
  再 `ref++`（池锁），再持 `proxy->lock` 推 rmap；失败反向回滚。
- 刷 TLB 两段式：持 proxy.lock 收集 (AS*, vaddr) → 放锁 → 逐 AS 持锁 invalidate。
- 0.0.x 假设：一个进程只有一个用户线程，interval 的切分/删除只可能来自该任务
  自己的 syscall，#PF 不会与之并发；因此 `ctx->interval` 裸指针暂时安全。
  **0.3 多线程共享 AS 时必须给 interval 增加 pin / 引用计数**（记入 §12）。

---

## 10. teardown

```
process_release_resources:
  for each interval (pop_first_interval):
      ummu_unbind_all(iv)        // 绑定 ref--；最后一个可能触发 proxy 释放
      destroy interval
  destroy AddressSpace
  free image_pbase
```

- 不再按 interval「收集 proxy 再 destroy」；`MAX_BOUND_PROXIES` 去重逻辑删除。
- proxy 归零释放的顺序：物理页 → pages.clear() → 池槽。若 AS 仍持有 PTE，
  必须先销毁 AS 或先撤 PTE（当前 teardown 是销毁 AS 兜底）。

---

## 11. 接口草案（签名，待设计方确认）

```cpp
/* bind 支持子窗口；proxy_off 默认 0 的调用点不变语义 */
KURD_t ummu_bind(ummu_interval_t* iv, mem_access_proxy_t* proxy,
                 uint64_t vbase, uint64_t bytes, uint64_t proxy_off, KURD_t& kurd);

KURD_t ummu_unbind_node(proxy_node_t* node, KURD_t& kurd);   // 单节点
KURD_t ummu_unbind_all(ummu_interval_t* iv, KURD_t& kurd);   // 现有，行为改为只 unbind

/* 放弃一个非绑定引用（创建 / 快照）；归零释放。
 * 公开的唯一释放入口；ummu_proxy_destroy 退化为内部释放 helper。 */
KURD_t ummu_proxy_put(mem_access_proxy_t* proxy, KURD_t& kurd);

/* 空洞清扫：按 rmap 并集求补集，释放空洞内 chunk */
void ummu_proxy_sweep_holes(mem_access_proxy_t* proxy);

/* interval 切分：在 X 处一分为二；返回右半（调用方持 vm 写锁） */
ummu_interval_t* ummu_interval_split(ummu_interval_t* iv, uint64_t X, KURD_t& kurd);

/* 页表属性范围改写 */
KURD_t AddressSpace::protect_low_half_range(uint64_t vpn, uint64_t npages,
                                            pgaccess access);
```

KURD 事件 / reason 编号（新增 `PROXY_REF_UNDERFLOW`、`BIND_WINDOW_OOB`、
`MPROTECT_*` 等）**待设计方编排**，本文不自造枚举。

---

## 12. 0.0.2 验收清单

| # | 用例 | 期望 |
|---|---|---|
| 1 | 同一 proxy 被两个 interval 绑定，mprotect 其中一个 | 另一个 binding/proxy 不变；页内容不变 |
| 2 | mprotect 覆盖多个相邻 VMA | 每个 VMA 各自 prot；边界不被误伤 |
| 3 | mprotect 只覆盖 VMA 前缀 / 中段 / 后缀 | 正确三分，binding 的 `proxy_off` 正确 |
| 4 | mprotect 后访问：写只读页 | #PF 斩杀（`PF-prot`），不静默写 |
| 5 | 部分 munmap 后访问被删范围 | 缺页 → 无 VMA → `PF-user` 斩杀 |
| 6 | 部分 munmap 产生空洞 | 空洞内 anon 页被释放（FPA 账目下降），不进 swap |
| 7 | 部分 munmap 共享 proxy 的一段 | 另一 binding 仍可读写；页不被误释放 |
| 8 | brk 增长后写入 / 收缩后访问；页内增长、跨页增长、mprotect 切过 heap 后再增长 | 增长页零初始化；收缩后访问斩杀；顶部 prot 不被错误继承（见 §15） |
| 9 | 现有 0.0.0 / 0.0.1 回归 | `uhello/ustack/ucompat/ucongruent/ufault_*/nanosleep` 全绿 |
| 10 | mprotect 范围含未映射页 | `-ENOMEM`，不部分生效 |
| 11 | mprotect 设 `PROT_READ\|PROT_WRITE\|PROT_EXEC` | 成功；写与执行都可用（0.0.2 不限制 W+X） |
| 12 | 对 PT_LOAD 文件页（blob）做 mprotect / 部分 munmap | `-EINVAL`（0.0.2 范围外） |

---

## 13. 决策记录与仍待定

### 13.1 已拍板（设计方 2026-12-08）

| # | 问题 | 决策 | 落地位置 |
|---|---|---|---|
| 1 | mprotect 范围含空洞 | **`-ENOMEM`**：范围必须被 VMA 完全覆盖，不跳过空洞 | §5.1 |
| 2 | mprotect 是否允许 W+X | **允许**：x86 W/X 是独立位，0.0.2 不做安全策略；ELF 加载器的 W^X 检查不变 | §5.1 |
| 3 | VMA 合并 | 0.0.2 **只切不并**；合并等 VFS 成熟后再做 | §5.4 |
| 4 | mprotect / 部分 munmap 的映射范围 | 0.0.2 只做 **anon 背衬**：用户栈、mmap 匿名段、PT_LOAD 匿名尾巴（含文件尾边界页）；触及 blob binding 整笔 `-EINVAL` | §5.5 / §6 |
| 5 | 快照引用与孤儿页 | 保持原文：快照只持对象句柄；`C` 为空时 sweep 清掉所有页 | §7 |
| 6 | 多线程共享 AS 的计数 | `proxy.refcount` 已统计所有 AS 的 `ummu_interval_t` 窗口引用；多线程单进程共享一个 AS，**不新增 per-AS 计数**；interval 裸指针的并发安全留到 0.3 在锁纪律里处理 | §9 |
| 7 | put / destroy 命名 | 公开语义用 **`ummu_proxy_put`**；`ummu_proxy_destroy` 退化为内部释放 | §3 / §11 |
| 8 | refcount 归零时的页释放位置 | 沿用现有 destroy 风格：`proxy->lock` 内释放 anon 页并 `pages.clear()`，再还槽。proxy 是固定槽池、长期结构只复用不真正回收，不做锁外收集优化 | §3.2 / §10 |

### 13.2 仍待定

1. 多线程（0.3）下 interval 切分与 #PF 裸指针的并发方案（pin / 引用计数 /
   vm 锁串行化）——按 13.1 第 6 条，不在 proxy refcount 里加 per-AS 计数。
2. file-backed VMA 的 mprotect / 部分 munmap：等页缓存把文件页记进
   `proxy.pages` 之后再开。
3. `vma_merge` 的具体时机（VFS 成熟后）。
4. refcount 归零时若仍有快照引用（M>0），由快照自己负责 put；若快照泄漏，
   proxy 槽会一直占着（可接受，槽池是长期结构）。

---

## 14. 与后续代际的关系

- **0.0.3 页缓存骨架 / 0.2 VFS**：`proxy` 已删除，其 role（背衬 + 共享 + 反查）
  由 `Docs/MemoryManagement/content_tree_draft.md` 的 **host + content_tree** 承接；
  `vm_object` 命名随之退役。file chunk 记账落在 host 的 content_tree 里。
- **fork / COW（0.4）**：页粒度 clone-proxy 或共享页身份，binding/refcount/
  `map_count` / `pin_count` 复用；孤儿规则不变。
- **swap（0.2+）**：reclaim 只处理 `off ∈ C` 的页；`H` 内页由 sweep 负责，
  永不进入 swap。`chunk.state = SWAPPED` 的编码在此代落地。
- **shared file mmap**：同一 proxy 被多 AS 绑定，`C` 跨进程求并集，本文件的
  不变量直接适用。

---

## 15. brk / heap 的三层窗口增长

> 0.0.2 的 brk 实现依据。`sbrk` 是 libc 包装（`old + inc` 后调 `brk`），
> 内核只实现 `brk(addr)`；`addr` 是**新的绝对 program break**，不是增量。
>
> **实现状态（2026-12-08，已落地 `e17c4cf`）**：PCB 增加 `start_brk`/`brk`；
> `process_map_segments` 末尾设初值；增长优先扩顶段，顶段非 RW / 堆空时
> **新建独立 lazy anon proxy**（`window_size = TOP - old_vend`），而不是复用
> 旧 proxy 的窗口——语义等价、避免跨段 `proxy_off`，后续可再优化为复用。
> 用户栈从 0.0.2 起固定落在 `USER_VA_ARENA_TOP - 8MiB`，把低地址空洞留给
> mmap/brk（否则栈会压在 `start_brk` 上）。

### 15.1 三层窗口

heap 是纯匿名、只向上长，所以把「上界」和「当前大小」分成三层：

```
start_brk                     brk (= process.brk)
    │                              │
    │←──── binding.bytes ─────────→│      ← 跟着 brk 缓慢增长（只改 bytes）
    │                              │
    │←──────── proxy.window_size ──────────────────────────────→│
    │                              │      ← 创建时一次到顶，永不修改
    ├── interval [vbase, vend) ────┤      ← vbase 不动，只改 vend
```

| 层 | 字段 | 取值 | 是否随 brk 变 |
|---|---|---|---|
| 用户可见 | `process.brk` | 用户请求的**精确字节地址** | ✅ |
| VMA | `heap_iv.vend` | `align_up(process.brk)` | ✅（页粒度） |
| 映射窗口 | `top_binding.bytes` | `heap_iv.vend - top_binding.vbase` | ✅（页粒度） |
| 背衬上界 | `proxy.window_size` | `USER_VA_ARENA_TOP - 段起点`（一次设定） | ❌ |

**为什么页粒度**：`interval.vend` / `binding.bytes` 必须是页对齐（VMA / PTE 粒度）；
用户传入的 `brk` 可以非页对齐，内核记录精确值，映射向上取整到页。
最后那个不满一页的部分被映射、但逻辑上超出 break（Linux 同语义，程序不应访问）。

### 15.2 不变量（§2 的补充）

- **H1**：`start_brk ≤ process.brk < USER_VA_ARENA_TOP`；`start_brk` 由加载器
  设为 `align_up(max(p_vaddr + p_memsz))`，终生不变。
- **H2**：heap 顶段存在时，`heap_iv.vend == align_up(process.brk)`。
- **H3**：heap 顶 binding 满足 `binding.vbase + binding.bytes == heap_iv.vend`。
- **H4**：`binding.proxy_off + binding.bytes ≤ proxy.window_size`（I3 的特例）。
- **H5**：`proxy.window_size` 创建后**永不修改**；因此其它路径无锁读它仍然安全。

### 15.3 PCB 字段

`process`（或 PCB）新增：

```cpp
uint64_t start_brk = 0;   // 页对齐，加载器设定
uint64_t brk       = 0;   // 用户可见的精确 break（可非页对齐）
```

`process_map_segments` 成功后：`start_brk = brk = align_up(max(segs[i].vend))`。
初始不建 heap interval / proxy；堆为空时 `brk(0)` 返回 `start_brk`。

### 15.4 增长

```
sys_brk(addr):
    if addr == 0: return process.brk            // 查询（Linux 原始系统调用语义）
    if addr < start_brk || addr >= TOP: return -ENOMEM

    need_vend = align_up(addr)
    if need_vend == 当前 vend:                   // 页内增长
        process.brk = addr; return addr

    if 顶段存在:
        检查后邻 interval（vbase >= 当前 vend）的 vbase >= need_vend，否则 -ENOMEM
        if 顶段 prot 是 heap 默认 RW:
            heap_iv.vend      = need_vend
            top_binding.bytes = need_vend - top_binding.vbase
        else:
            // 顶段被 mprotect 改过权限，不能继承 → 新建一段 RW
            new_iv = interval_create(当前 vend, need_vend - 当前 vend, RW)
            proxy_off = top_binding.proxy_off + top_binding.bytes   // 接着原窗口
            bind(new_iv, top_binding.proxy, 当前 vend,
                 need_vend - 当前 vend, proxy_off)                 // ref++
    else:                                        // 堆为空：首次增长
        create proxy(ANON lazy, window_size = TOP - start_brk)
        iv = interval_create(start_brk, need_vend - start_brk, RW)
        bind(iv, proxy, start_brk, need_vend - start_brk, proxy_off = 0)

    process.brk = addr
    return addr                                  // 成功返回新 brk
```

- **不建任何 PTE**：增长仍然是懒的，首次访问才触发 `#PF → fetch_page`。
- 页内增长（`align_up` 不变）只改 `process.brk`，VMA/binding 不动。
- 冲突检查在 `need_vend` 与后邻 VMA 之间做；撞上就 `-ENOMEM`（glibc 会退回 mmap）。

### 15.5 收缩

```
new < 当前 brk:
    need_vend = align_up(new)
    // 1) 先撤 PTE
    if need_vend < 顶段 vend:
        disable PTE [need_vend, 顶段 vend)
    // 2) 从顶向下删整段（mprotect / munmap 可能制造多段）
    while 存在 interval 且其 vbase >= need_vend:
        disable 其全部 PTE
        ummu_unbind_all(iv)          // 绑定 ref--；可能触发 proxy 释放
        destroy interval
    // 3) 处理跨过 need_vend 的那一段
    if 顶段 vbase < need_vend < 顶段 vend:
        disable PTE [need_vend, 顶段 vend)
        top_binding.bytes = need_vend - top_binding.vbase
        iv.vend = need_vend
    // 4) 释放变孤儿的页
    for 受影响的 proxy: ummu_proxy_sweep_holes(proxy)
    process.brk = new
```

- 顺序固定：**撤 PTE → 改/删 VMA 与 binding → sweep 释放页**；反过来会留下悬空 PTE。
- 缩回 `start_brk`：binding `bytes == 0` 不合法（`ummu_bind` 要求 > 0），
  直接 unbind + 销毁 interval + `ummu_proxy_put`；下次增长重建（窗口重新
  `TOP - start_brk`）。
- 收缩后内容不保留：被 sweep 的页下次缺页得到**新的零页**（与 Linux shrink 语义一致）。

### 15.6 mprotect 切过 heap 之后再增长

- 增长只作用于**最顶部**那段；
- 顶段 prot 不是 heap 默认 RW（例如 `PROT_NONE` / `PROT_READ`）时，**不扩它**，
  而是在 `[old_vend, need_vend)` 新建 RW interval，并复用同一个 proxy 的窗口
  （`proxy_off = 顶 binding 末尾偏移`）。这样新页拿到 RW，不继承保护属性；
- 相邻同 prot 段可留待后续 merge，不在 0.0.2 做。

### 15.7 与 munmap 打洞的关系

- `process.brk` 只表示 `[start_brk, brk)` 这个逻辑上界；`munmap` 可以在其中打洞，
  brk 的语义不因此改变（洞就是洞，访问照样缺页 → 无 VMA → 斩杀）。
- 收缩时「从顶向下删段」按实际存在的 interval 走，遇到洞就跳过；
  增长时若 `old_vend` 处没有顶段（顶部被 munmap 掉），按 §15.4 的「堆为空 / 新建段」
  分支处理。

### 15.8 锁与原子性

- `brk` 是 class 1 SHADOW 调用（可分配、可缺页），入口持 `process_vm_table.lock` 写锁
  做 VMA / binding 变更；
- `process.brk`、`interval.vend`、`binding.bytes` 在**同一临界区**更新；
- `binding.bytes` 会被 `proxy.rmap` 的覆盖计算（sweep / reclaim）读取，
  0.0.x 依赖「单用户线程、无并发读者」；0.3 多线程后需要补 interval pin /
  引用计数（§13 待办 6）；
- PTE 撤除与 TLB flush 在元数据变更之前完成；两段式（收集 → 放锁 → 刷）不变。

### 15.9 与 §12 验收的对应

除 §12 第 8 条外，brk 额外覆盖：

| # | 用例 | 期望 |
|---|---|---|
| 8a | `brk` 非页对齐增长（页内） | 只改 `process.brk`，不建 VMA/页 |
| 8b | 跨页增长后写入 | 新页零初始化；`vend` 与 `bytes` 同步 |
| 8c | 收缩到页中间 | 只改 `process.brk`；页不撤 |
| 8d | 收缩跨页后访问尾部 | 缺页斩杀；FPA 页数下降（sweep 生效） |
| 8e | `mprotect(PROT_NONE)` 顶部一段后再增长 | 新段 RW；保护段不被扩张 |
| 8f | 堆缩回 `start_brk` 再增长 | interval/proxy 重建；旧内容不保留 |
| 8g | `brk` 增长撞上 mmap 区 | `-ENOMEM`，不破坏既有映射 |

---

## 16. 落地状态（2026-12-08）

按本草案已落地并通过 TCG 验证（提交 `c9f94d6`、`e17c4cf`）：

| 部分 | 状态 |
|---|---|
| refcount（创建/绑定/快照）与 `ummu_proxy_put` | ✅ |
| binding 子窗口 `proxy_off` + `ummu_interval_split` | ✅ |
| `ummu_proxy_sweep_holes`（rmap 并集求补集） | ✅ |
| `AddressSpace::protect_low_half_range` | ✅ |
| mprotect（跨 VMA 三分、空洞 -ENOMEM、允许 W+X、仅 anon 背衬） | ✅ |
| 部分 munmap（split + 撤 PTE + unbind + sweep） | ✅ |
| brk（§15 三层窗口，增长/收缩/重建） | ✅ |
| 用户栈固定 VA 顶端（给 brk/mmap 让路） | ✅ |

验收程序：`/tests/umem`（单进程存活，exit=7，obs feat=0x2f；
mmap/munmap/mprotect/brk/exit 全覆盖）、`/tests/ufault_prot`、
`/tests/ufault_hole`（均 vec14 斩杀）；`user_0_0_0..7` 全绿。

### 16.1 本代明确未做（记入后续）

1. **`chunk.map_count` 单向接线**：孤儿回收仍完全由「rmap 覆盖集合」决定；
   建 PTE 侧已按实际新增计数（2026-12-12，`ummu_chunk_put`），撤 PTE 侧未回扣。
   swap/reclaim 落地前必须补上撤计数（否则 map_count 只增不减）。
2. **x86 无「禁止读」位**：`PROT_NONE` / 纯 `PROT_WRITE` 的读保护不生效；
   本代 mprotect 实际只改 RW / X / US / cache。要真 PROT_NONE，需要在
   mprotect 时撤 PTE、VMA prot 记 NONE，缺页走 `PF-prot-none` 斩杀。
3. **mmap 仍自底向上分配**：brk 从 PT_LOAD 末尾向上，两者可能在空洞里相遇；
   brk 撞上已有 VMA 时返回 `-ENOMEM`（Linux 语义），但当前分配策略可能让
   mmap 先占 `start_brk`。后续应改成「mmap 自栈下方 top-down」，把中间
   双向增长做成 Linux 同构。
4. **mprotect/部分 munmap 仍只支持 anon 背衬**；file/blob 返回 `-EINVAL`，
   等页缓存把文件页记进 `proxy.pages`（0.0.3/0.2）。
5. **VMA 合并未做**（只切不并）；相邻同 prot 的 interval 会保留。
6. `ummu_interval_teardown_sweep` 的存活判定依赖 0.0.x 单用户线程；
   0.3 多线程需把「refcount 归零判定」并入池锁原子操作。
