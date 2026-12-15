# mmap 预映射与 MAP_PRIVATE 文件 CoW 实现规划草案

> 草案 — 2026-12-15
> **这是 draft，不是契约；只是规划，不是施工授权。**
> 未过编译 / 未过测试 / 未冷却；设计方一句话即可覆盖。
>
> 关联：
> - `Docs/SparrowOS_user_call/vfs_0.2.2_tmpfs_mmap.md`（0.2.2 file-backed mmap 现状与 D1–D8）
> - `Docs/MemoryManagement/content_tree_draft.md`（content_tree / chunk / order / 不拆分现状）
> - `Docs/MemoryManagement/swap_design_draft.md`（0.2.3 chunk 换出/换入与 `pin_count` 语义）
> - `Docs/SparrowOS_user_call/ummu_proxy_binding_draft.md`（rmap / 孤儿页 / interval split）
> - `Docs/SparrowOS_user_call/user_mem_faultin_draft.md`（`user_mem` 同步补页）
> - Linux 对照：`/mnt/huge_data/custom-kernel/linux-vfio/src/linux-7.3.5/`
>   - `include/linux/fs.h` `address_space->i_mmap`（private + shared 映射树）
>   - `mm/memory.c` `unmap_mapping_pages()` / `should_zap_folio()` / `do_fault()`
>   - `mm/truncate.c` `truncate_pagecache()` / `truncate_pagecache_range()`
>   - `mm/filemap.c` `filemap_fault()`（越 EOF → SIGBUS）
>
> 代码真值（现状）：
> - `src/include/vfs/inode.h`、`src/include/vfs/private_file.h`、`src/include/vfs/vfs_types.h`
> - `src/vfs/inode_host.cpp`、`src/vfs/private_file.cpp`
> - `src/include/ummu/{host.h,chunk.h,content_tree.h,page_index.h,ummu.h,ensure.h,fault.h}`
> - `src/ummu/ummu.cpp`、`src/user/ummu_fault_default.cpp`
> - `src/user/syscall.cpp`、`src/user/mmap_validate.h`
> - `src/memory/arch/x86_64/AddresSpace_lowhalf.cpp`
> - `src/fs/tmpfs/pages.cpp`

---

## 0. 设计方拍板与范围

### 0.1 已拍板决策

| # | 决策 | 口径 |
|---|---|---|
| **D1** | `pure_mem_chunk_load_or_found` 的 `order 3→0` 策略不改 | 现有 anon 缺页预取（`Docs/MemoryManagement/anon_prefetch_order_ab_draft.md`）保持原样；本次不动 anon 路径 |
| **D2** | `MAP_SHARED` 文件映射在 `mmap` 时提前映射 inode 已驻留 chunk | 只映射 inode 页缓存里现成 `RESIDENT` chunk；不分配新页、不读盘、不触发 `page_miss_alloc`/`readpage`；miss 仍由 #PF 兜底 |
| **D3** | `MAP_PRIVATE` 文件映射采用「源 inode 页只读罩 + 写时 CoW」 | 源 inode 已驻留且整页有效的页：在 `private_file_t` 中以**借用/别名记录**只读映射源帧；首次写触发 CoW，分配私有帧复制一次并改指向私有帧；非驻留/不满足整页条件的页仍走现有 `private_file_t` 懒播种复制路径 |
| **D4** | **宽松政策（设计方拍板）**：已 CoW 的私有页在源文件 `truncate` 后**遗弃源文件归属但保留** | 源 inode `truncate` 缩小 / `punch_hole` / page-cache 失效时，只撤「未 CoW、仍借用源 inode 帧」的 PTE 并断开借用；**已 CoW 的 `private_file_t` 自有页不撤、不释放、内容保留**，即使源文件已缩短到该页之下。未 CoW 的借用页被撤后再次访问 → 走 #PF，由现有 `private_file_t` EOF 判定拒绝（当前无 SIGBUS，沿用 `ummu_fault_kill_current` 杀进程口径） |
| **D5** | `inode_t` 增加反指 `private_file_t` 的侵入式链表 | 作为源 inode 失效时找到所有 `private_file_t` 的权威入口；不采用「源 inode 不反查、只靠 #PF」的无反查方案（已确认安全上不可行） |
| **D6** | 本次不做 fork / 匿名页 COW / 通用 shared_page_t 身份 | 仅做 file-backed `MAP_PRIVATE`（`private_file_t`）的借用与 CoW；匿名 `pure_mem_t`、`MAP_SHARED` 写时 CoW（不适用）、fork COW 留后续 |
| **D7** | `BORROWED` 别名的表达：复用 `chunk.real_address` 存**源 chunk 指针**；`chunk` 新增独立 `borrow_count` 字段；`alias.map_count` 只记 private host 自己的 PTE 数，**不**继承进源 chunk 的 `map_count` | `state = UMMU_CHUNK_BORROWED` 时 `real_address` 不再是 paddr；通过 `chunk_borrow_source()` / `chunk_phys_base()` 统一解码。源 chunk 的 `borrow_count > 0` 表示有别名借用，禁止迁移/回收/换出/释放；源 `map_count` 仍只记直接 MAP_SHARED 的 PTE 数 |

### 0.2 明确不做

- 不改 `pure_mem_chunk_load_or_found` / anon 预取 order / `ummu_anon_max_order_*`。
- 不把 `chunk.order` 改成非 2 的幂，不引入居中 9 页预取。
- 不实现 `mmap` 的写时提前分配（`MAP_PRIVATE` 可写页只有在写 fault 时才分配私有帧）。
- 不实现信号投递；越 EOF 失败继续走现有 #PF kill 口径（`ummu_fault_kill_current`）。
- 不实现 fork COW / 匿名共享页身份（`ummu.h` 待拍板 B 的通用 `shared_page_t`）；本草案用 `private_file_t` 的借用别名记录解决文件私有映射的局部借用。
- 不实现 `msync` / 回写（沿用 0.2.2 D5）。
- 不改 `MAP_FIXED` / `MAP_SHARED|MAP_ANONYMOUS` 等既有拒绝面。

---

## 1. 现状与问题

### 1.1 当前路径

1. **`MAP_SHARED` 文件映射**
   - `mmap_install` 直接绑定 `src_inode->host`（`CONTENT_INODE`），`host_off = offset`；
   - 首次访问才由 `ummu_fault_default` → `inode_host_chunk_load_or_found` 建/找 inode chunk 并映射 PTE；
   - 已 resident 的 inode chunk 不会在 `mmap` 时提前装 PTE，用户必须各付一次 #PF。

2. **`MAP_PRIVATE` 文件映射**
   - `mmap_install` 创建 `private_file_t`（`CONTENT_PRIVATE_FILE`，`mode=PRIVATE_FILE_USER_MAP`），绑定到 `private_file_t.host`；
   - 首次缺页由 `private_file_chunk_load_or_found` 分配一页私有帧，经 `vfs_inode_read_kernel` 从源 inode 复制内容，插入 private tree；
   - 即使源 inode 页已在页缓存中，也会复制一份；只读映射 / 从未写过的页也吃私有帧；
   - 源 inode 与 `private_file_t` 之间没有反向链接；`private_file_t` 只单向持 `source_inode` 引用。

3. **源 inode 失效**
   - `tmpfs_truncate` 缩小：改 `i_size` → `ummu_host_unmap_range(&ino->host, ...)` 撤 MAP_SHARED PTEs → `release_all_ge` 释放 inode chunk；
   - `punch_hole`：同样只处理直接绑定到 inode host 的映射；
   - `private_file_t` 的私有页当前都是自有副本，因此源 truncate 不影响它们；一旦引入借用源页，这条路径必须新增对 `private_file_t` 的处理。

### 1.2 采用借用模型后必须解决的三个缺口

| 缺口 | 说明 |
|---|---|
| **借用页归属** | `private_file_t` 的 PTE 可能指向源 inode chunk 的 paddr（只读）。当前 `chunk` 是单宿主拥有、`ummu_interval_unmap_range` 只按 binding host 树找 chunk；如果不给借用页一个私有侧记录，munmap/teardown/map_count/失效全部找不到它 |
| **源 inode 失效能找到私有映射** | 源 inode `truncate` / `punch_hole` / 未来 `evict/swap-out` 前必须撤掉借用 PTE；需要 inode→`private_file_t` 反查（D5） |
| **写 fault / 保序** | 当前 `classify_ring3_pf` 对 present 写 fault 一律杀 `PF-cow`；需要合法私有文件 CoW 入口，并处理 PTE 从只读借用页替换为可写私有页时的 `map_count`/TLB/并发 |

---

## 2. 目标行为矩阵

### 2.1 `MAP_SHARED` 提前映射

| 项 | 目标行为 |
|---|---|
| 触发时机 | `mmap_install` 成功 `ummu_bind` 之后，返回用户前 |
| 扫描范围 | inode host 页树中落在 binding 窗口 `[host_off, host_off + bytes)` 内、且页偏移 `< i_size` 的 **RESIDENT** chunk |
| 映射权限 | `interval->prot`（SHARED 可写页 RW；只读页 RO） |
| 非驻留页 | 跳过，不分配、不读盘、不换入；后续访问走正常 #PF |
| `map_count` | 走既有 `ummu_chunk_map`（`pte_new` 记账、消费 pin） |
| 失败语义 | 单页/块映射失败不把整个 mmap 判失败：已映射保留，未映射页走 #PF 兜底；不得泄漏 pin 或半更新 map_count |
| 与 truncate 并发 | 源 inode 的 `i_size`/chunk 状态都按既有 `host.lock` / `i_lock` 口径复核；提前映射的页与 #PF 补出的页等价 |

### 2.2 `MAP_PRIVATE` 只读罩 + 写时 CoW

适用对象：`private_file_t`（含 `PRIVATE_FILE_USER_MAP` 与既存 ELF 路径中经 `private_file_t` 的映射；但 ELF 的 partial tail/BSS 尾页按 §2.4 回退）。

#### 读缺页 / `mmap` 提前罩

1. 计算 `page_off = (vaddr - vbase + binding.host_off) & ~0xFFF`；
2. EOF 校验沿用现有 `private_file` 口径（`USER_MAP` 用 `file_bytes` 与源当前 `i_size` 的较小值；越有效页 → 失败 kill）；
3. **仅当**满足以下条件才使用源页借用：
   - `host->klass == CONTENT_PRIVATE_FILE`；
   - 该页完整落在 `file_bytes` 内（`page_off + 4096 <= file_bytes`）；最后 partial 页 / BSS 尾页回退私有复制；
   - 源 inode 该页当前存在 **RESIDENT** chunk（非 SWAPPED/FAULTING），且可 pin 借用；
   - 模式/权限允许覆盖（`mmap` 提前罩按 VMA prot 读权限；PTE 永远映射为只读——即使 VMA prot 可写）；
4. 创建 `private_file_t` 树内的**借用别名 chunk**（§3.2）：
   - 指向源 inode chunk 的 paddr；
   - 记录源 chunk 借用引用（源 chunk `borrow_count++`）；
   - `state = UMMU_CHUNK_BORROWED`；
5. 用 `ummu_chunk_map` 把该页映射到私有 VMA：
   - `req.host = &private_file->host`（记账落 alias）；
   - `req.c = alias`；
   - `prot` 强制清 `is_writeable`（保持可读/可执行位）；
6. 不满足借用条件（源页不在内存、partial 页、等）：
   - 保持现有路径：分配私有帧 + `vfs_inode_read_kernel` 播种 + 插入私有 RESIDENT chunk；
   - **不**为了「罩源页」而主动分配/回填源 inode 页缓存（沿用 D13/C9 现状）。

#### 写缺页

1. **PTE 不存在（P=0, W=1）**：
   - 对 `private_file_t`，直接走 CoW 复制路径：从源 inode 取内容（resident 借用源则 pin 后复制；否则 `vfs_inode_read_kernel`），分配私有帧、复制 `min(4096, file_bytes - page_off)` 字节、其余清零，插入私有 RESIDENT chunk，映射为可写；
   - 不走「先借用只读页再二次 fault」。
2. **PTE 存在且写保护（P=1, W=1）**：
   - 当前 `classify_ring3_pf` 的 `PF-cow` 分支只对 `private_file_t` 可写 VMA 打开；
   - 找到该页 alias（`state == BORROWED`）；
   - 锁外分配私有帧并复制源 paddr（或 `read_kernel` 兜底），创建私有 RESIDENT chunk；
   - 在 `private_file_t` 树中把该偏移的 alias 替换为私有 chunk（失败回滚）；
   - 撤旧 PTE + 本地/远端 TLB 失效，再映射新私有帧可写（或原子替换 PTE 后失效；实现时按 AddressSpace 能力选最简安全路径）；
   - 旧 alias 的 `map_count` 扣减、新 chunk 的 `map_count` 增加；释放 alias 持有的源借用引用（源 chunk `borrow_count--`）；
   - 若竞争/页已被别的线程 CoW：重新查树验证状态，复用胜者帧/失败回滚，不重复计费。
3. **`user_mem` 内核写拷贝路径**：
   - `write_span` 遇到 private 映射的可写 VMA 但 PTE 只读借用时，不能只按「PTE RW=0 → EFAULT」返回；
   - 需要调用同一个私有 CoW 核心（`ummu_ensure_page(..., for_write=true)` 分派）后再重试拷贝。

#### 写后状态

- 该页的 `private_file_t` 记录变为自有 RESIDENT chunk；PTE 可写；
- 源 inode 页缓存内容不受影响（写只进私有帧）；
- 之后再访问该页不再依赖源 inode；源 inode 后续写入/换出/截断不影响它（D4）。

### 2.3 源 inode 失效与 D4 宽松政策

| 源操作 | 对 `private_file_t` 的处理 | 对已 CoW 页 |
|---|---|---|
| `truncate` 缩小 | 对 `[round_up(new_size, 4K), window 末尾)` 内的 **BORROWED** alias：撤 PTE + TLB 失效、删 alias 记录、源 chunk `borrow_count--` | **保留 PTE 与私有帧/记录**，内容继续可读可写（宽松政策）；即使位于新 EOF 之后也不 kill |
| `truncate` 缩小最后部分页 `[new_size, page_end)` | 源 inode 继续按既有逻辑零化源页尾；借用别名只读映射源页，若该页仍是源页且保留在页内则看到零尾（不额外改 alias） | 保留私有页（私有页在 CoW 时已按旧内容复制） |
| `fallocate(PUNCH_HOLE)` | 对与 `[off, off+len)` 相交的 BORROWED alias：撤 PTE、删 alias；后续读缺页按新内容/洞走正常路径 | **保留**（与 Linux hole-punch 一致） |
| page cache invalidate / 未来 `evict`/swap-out | 释放/换出源 chunk 前，对该源页范围撤 BORROWED alias 的 PTE 并断借用；已 CoW 页无关 | **保留** |
| 源 inode 销毁/释放 | `private_file_t` 持 `vfs_inode_get(source)` 引用，源 inode 不会在 private_file 存活时销毁；反指链表在 `private_file_release` 摘除 | 不受影响 |

被撤的借用页再次访问时：由于 alias 记录已删且 `inode` 源页已不在/越 EOF，`private_file_chunk_load_or_found` 走缺页失败（越 EOF）或重新播种路径；不读旧物理帧。

### 2.4 partial 页 / BSS / ELF 边界

- 整页借用条件：`page_off + 4096 <= file_bytes`。
- 最后一页不足 4096、`file_bytes` 页内尾巴、`ELF_TAIL` 的 BSS/尾零页：**一律回退现有私有复制路径**，避免把源 inode 页中 `file_bytes` 之后的字节暴露给私有映射；
- 对 `PRIVATE_FILE_USER_MAP` 的整页有效页（源页尾由 tmpfs 保证零）后续可按需放宽，但首版保守不做。

### 2.5 `mprotect`

私有映射的 VMA prot 可以改：

- 改成只读：对私有页和借用 alias 都可直接将 PTE 改为 RO（已有 `protect_low_half_range` 路径）；
- **改成可写**：不能对整个范围 blanket `protect_low_half_range(RW)`，否则借用 alias 的 PTE 会变成可直接写源 inode 页：
  - 方案（首版取此）：
    1. 元数据 split/更新 `interval->prot`；
    2. 对 `private_file_t` host 上该范围只撤 **BORROWED** alias 的 PTE（保留 COW 自有页 PTE）；
    3. 对剩余已映射 PTE（自有页）`protect_low_half_range(newprot)`；
    4. 后续访问：读 fault 重新罩只读 alias，写 fault 走 §2.2 CoW；
  - 不引入 per-PTE 混合权限扫描的复杂原地改权。

---

## 3. 数据结构与接口规划

### 3.1 `inode_t` 增加 `private_file_t` 侵入式反指链

在 `src/include/vfs/inode.h`：

```cpp
struct private_file_t;
struct private_file_src_hooks;

struct inode_t {
    ...
    /* 反指：所有以本 inode 为 source_inode 的 private_file_t。
     * 保护锁 / 锁序见 §5 与 LockDiscipline。 */
    Ktemplats::ListIntrusive<private_file_t, private_file_src_hooks>
        i_private_files;
};
```

在 `private_file.h`（或独立 fwd 头，避免 `inode.h ←→ private_file.h` 循环）：

```cpp
struct private_file_t {
    content_host_t host;
    content_tree   tree;
    struct inode_t* source_inode;
    uint64_t        source_off;
    uint64_t        file_bytes;
    private_file_mode_t mode;

    /* 挂在 source_inode->i_private_files 上的节点 */
    Ktemplats::ListIntrusiveNode i_src_link;

    ...
};
```

- 节点值初始化 `{}` 即未入链（`ListIntrusiveNode::linked=false`，构造纪律：`new private_file_t{}` 保持不变）；
- 钩子用 `offsetof(private_file_t, i_src_link)` 回投，沿用项目 intrusive hooks 范式；
- **链保护锁（已定）**：复用 `inode_t::i_lock`（不新增 `i_private_lock` 字段）。`i_lock` 已保护 `i_size/i_nlink/i_flags/时间` 且既有锁序为 `i_lock > host.lock`；`i_private_files` 的 link/unlink/短快照都在 `i_lock` 内完成，锁内不做 unmap/分配/睡眠；
- **注册**：`vfs_private_file_create` 在 `vfs_inode_get(src)`、对象字段填好、publish tree 成功后，持 `src->i_lock` 入链；若任一步失败逆序回滚（摘链/去发布/put/delete）；
- **注销**：`private_file_release` 在 `delete pf` 之前、`vfs_inode_put(src)` 之前持 `src->i_lock` 摘链；必须幂等（未入链时 erase 返回 false 不报错）；
- **inode 销毁防御**：`vfs_inode_try_destroy` 检查 `i_private_files.empty()`；正常因 `private_file_t` 持有源 inode 引用而必为空，非空视为账目违约（日志/拒绝销毁，不静默漏链）。

### 3.2 `chunk` 借用状态与字段（已落头文件）

`src/include/ummu/chunk.h` 已按 D7 增加：

- `ummu_chunk_state_t` 增加：
  ```cpp
  UMMU_CHUNK_BORROWED = 3,   /* private_file_t 借用源 inode 页（只读别名） */
  ```
- `real_address` 语义扩展：`BORROWED` 时**存源 inode chunk 指针**（`uint64_t` 装指针，非拥有反指），不再存 paddr；其它状态口径不变（`RESIDENT=paddr`、`SWAPPED=槽位编码待定`）；
- `struct chunk` 新增独立字段：
  ```cpp
  uint32_t borrow_count = 0;   /* 源 chunk 的借用引用计数 */
  ```
  `sizeof(chunk)` 从 24B 增至 32B；同步 `static_assert(sizeof(chunk) == 32)` 与指针宽度断言；所有 `new chunk{}` 值初始化，构造纪律不变；
- 集中解码辅助（禁止调用点直接按 `BORROWED` 状态 cast `real_address`）：
  ```cpp
  inline chunk* chunk_borrow_source(const chunk& c) noexcept;
  inline uint64_t chunk_phys_base(const chunk& c) noexcept;
  ```
  - `chunk_borrow_source`：仅 `BORROWED` 且 `real_address != 0` 时返回源 `chunk*`，否则 `nullptr`；
  - `chunk_phys_base`：`BORROWED` 时解到源 chunk；源非 `RESIDENT` 返回 0（调用方按坏 chunk 处理）；其它状态返回 `real_address`。

借用语义（D7）：

- 别名 `order` 首版固定为 `0`；源 inode chunk 首版也要求 `order == 0`（当前 inode host 全部 order=0）。遇到源 `order != 0` 或源非 `RESIDENT`：**回退私有复制路径，不创建 alias**；
- `BORROWED` 记录**不拥有**物理帧：
  - `retire_chunk` / `private_file_release` / hole sweep 遇到 `BORROWED` 绝不能对 `real_address` 调 FPA free；
  - 释放/退休 alias 时：锁内对源 chunk `borrow_count--`，然后 `delete c`；
- 创建 alias 时：锁内对源 chunk `borrow_count++`；alias 自身 `borrow_count` 保持 0；
- `borrow_count > 0` 的源 chunk：不得迁移/回收/换出/释放；源 `truncate`/`punch_hole`/invalidate/未来 swap-out **必须先**通过 §3.3/§4.4 失效路径清掉 alias（撤 PTE、删 alias、`borrow_count--`），再释放源帧；
- 源 inode 页被删除前若仍有 alias，必须中止/等待/重试失效，禁止先 free 后报错（见 §5 并发）；
- `borrow_count` 与 `pin_count` 分离：
  - `pin_count` 仍只表示 DMA pin + #PF 在途映射 pin；
  - `borrow_count` 只表示 alias 借用生命周期，`release_all_ge`/swap 回收/`ummu_proxy_sweep_holes` 都要检查 `borrow_count > 0`。

`map_count` 记账口径（D7）：

| 字段 | 口径 |
|---|---|
| 别名 `alias.map_count` | private host 侧实际映射该 alias 的 PTE 数（由 alias 自己的 map/unmap 对称维护；用于 private host 的 munmap/teardown/filtered unmap/sweep） |
| 源 chunk `map_count` | 源 inode host 直接映射（MAP_SHARED）的 PTE 数，保持现状；**不继承** alias 的 PTE 数 |
| 源 chunk `borrow_count` | 当前存在的 BORROWED 别名数（借用生命周期引用，不等于 PTE 数） |

不把 alias PTE 数叠加进源 `map_count` 的理由：`map_count` 当前是 host-scoped 记账，和 `ummu_chunk_map` / `ummu_host_unmap_range` / `ummu_interval_unmap_range` 的 cleared/new 成对；跨 host 同步需要同时持 private/source 两把 `host.lock` 且 alias 没有 source host 反指，首版无消费者，反而增加锁序与漏扣风险。若未来 swap/reclaim 需要源物理帧「总 mapcount」，再独立引入 `borrow_map_count` 或走 shared_page 身份，不混入 `source.map_count`。

### 3.3 UMMU 宿主面新增接口

#### 3.3.1 `content_host_ops` 新增非分配 resident 查询

```cpp
/* 只查现成 RESIDENT chunk 并 pin（或返回借用引用）；绝不分配 / readpage /
 * swap-in；洞或非驻留返回 nullptr 并写错误 KURD。
 * 成功返回的 pin 由调用方消费（映射或 ummu_chunk_put(..., 0)）。 */
chunk* (*chunk_lookup_resident)(content_host_t* h, uint64_t off,
                                KURD_t* out_kurd);
```

- 实现：
  - `inode_host_chunk_lookup_resident`：`host.lock` 内 `tree.pages.find(off)`，仅 `RESIDENT && real_address!=0` 才 `pin_count++`，不触碰 `page_miss_alloc`/`readpage`/i_size 分配；
  - `private_file_host_chunk_lookup_resident`：查 private tree 自己的 RESIDENT/ BORROWED（首版主要给扫描/诊断用；借用源页查的是 inode host）；
- `g_inode_host_ops` / `g_private_file_host_ops` 初始化更新；可选槽为 `nullptr` 时调用方按「不支持」降级（保持旧 host 兼容）。

#### 3.3.2 批量扫描 resident（mmap 提前映射用）

在 UMMU 提供通用 helper（可选放 `ummu.h`）：

```cpp
struct ummu_resident_snap {
    uint64_t off;      /* host 窗口偏移（4K 对齐） */
    uint64_t bytes;    /* chunk 覆盖字节数（2^order * 4K） */
    chunk*   c;        /* 已 pin 的 chunk，由调用方消费 */
};

/* 锁内扫描 [off_lo, off_hi) 的 RESIDENT chunk，最多 cap 条；
 * 返回本次条数；c 已 pin；cursor 用于分批继续。 */
uint32_t ummu_host_scan_resident(content_host_t* h,
                                 uint64_t off_lo, uint64_t off_hi,
                                 uint64_t* cursor,
                                 ummu_resident_snap* out, uint32_t cap,
                                 KURD_t* out_kurd);
```

- 实现基于 `content_host_tree(h)->pages.for_each_range()`，锁内只做快照+pin；锁外调用方映射；
- 映射时必须复核 `h->ops->range_ok` / inode `i_size` 快照，避免扫到 truncate 边缘；
- 失败/跳过页必须 `ummu_chunk_put(h, c, 0)` 或解 pin，禁止漏 pin。

#### 3.3.3 带过滤的宿主范围撤 PTE

现有 `ummu_host_unmap_range(host, off_lo, off_hi)` 会清宿主树里所有 resident chunk 的 PTE；私有映射不能直接用它，否则会误撤 COW 自有页（违反 D4）。

新增（或扩展内部 helper + 公开包装）：

```cpp
enum ummu_unmap_chunk_filter_t {
    UMMU_UNMAP_ALL       = 0,
    UMMU_UNMAP_BORROWED  = 1,   /* 只撤 state == UMMU_CHUNK_BORROWED */
    UMMU_UNMAP_OWNED     = 2,   /* 只撤 state == UMMU_CHUNK_RESIDENT（自有页） */
};

KURD_t ummu_host_unmap_range_filtered(content_host_t* host,
                                      uint64_t off_lo, uint64_t off_hi,
                                      ummu_unmap_chunk_filter_t filter,
                                      ummu_unmap_result* res);
```

- 沿用 `ummu_host_unmap_range` 的「锁内计数/收集快照 → 锁外 AS 清 PTE + TLB → 锁内扣 map_count」结构；
- 只对符合 filter 的 chunk 收集几何；`BORROWED` alias 的 `map_count` 与源 chunk 的 `borrow_count` 分别记账；
- 现有 `ummu_host_unmap_range` 可保留为 `UMMU_UNMAP_ALL` 的兼容包装，避免大面积改调用点。

#### 3.3.4 私有 CoW 宿主回调

在 `content_host_ops` 追加（末尾保持旧结构体初始化兼容）：

```cpp
/* 仅 CONTENT_PRIVATE_FILE 需要：把 page_off 的借用页 CoW 成自有页。
 * 成功返回新的私有 RESIDENT chunk（已 pin，映射后由调用方消费）；
 * 失败返回 nullptr + 错误 KURD（不产生 pin）。
 * 调用方不持 host.lock；内部可分配/复制/睡眠。 */
chunk* (*chunk_cow_break)(content_host_t* h, uint64_t off,
                          KURD_t* out_kurd);
```

- 实现放 `src/vfs/private_file.cpp`，或拆到独立 `src/vfs/private_file_cow.cpp`（保持文件职责清晰）；
- 内部流程见 §4.3；
- 对非 private_file host 槽为空；其他 host 不为空时也按 `INVALID_PARAM` 拒绝；
- 如果实现选择把 CoW 全部收在 `private_file_t` 内部而不是 via ops，可改为 UMMU 新函数 `ummu_private_cow_break()` + 显式 klass 检查；**不要**让 UMMU 反向 include VFS 私有结构——通过 `content_host_ops` 回调更符合现有层次。

### 3.4 `private_file_t` 侧新增内部 helper

（可直接 export 给 `user/syscall.cpp` 和 `fs/tmpfs/pages.cpp` 调用的 VFS 函数放 `vfs/private_file.h` / `vfs/inode_read.h` 附近，放 VFS 新头亦可）

1. **源 inode 失效遍历入口**：

```cpp
/* 源 inode 释放/失效前调用：对 [src_off_lo, src_off_hi) 内的借用页
 * 撤借 PTE + 删除 alias；COW 自有页一律保留（D4 宽松政策）。
 * 调用方已改好源 i_size/洞几何，且在任何源帧 free/release 之前调用。 */
KURD_t vfs_private_invalidate_borrowed_range(inode_t* src,
                                             uint64_t src_off_lo,
                                             uint64_t src_off_hi);
```

内部对 `src->i_private_files` 快照遍历，每个 `private_file_t`：
- 将源偏移窗口平移为 `pf` 窗口：`pf_lo = max(0, src_off_lo - pf->source_off)`（注意 `src_off_lo < source_off` 的夹取）及对应 `pf_hi`；
- 调 `ummu_host_unmap_range_filtered(&pf->host, pf_lo, pf_hi, UMMU_UNMAP_BORROWED, ...)`；
- 锁内收集/摘除 BORROWED alias 并释放源借用引用（`borrow_count--`）；有失败时不得继续释放源帧（返回错误让 truncate/release 中止或按既有口径处理，禁止先释放后报错）。

2. **`private_file` 提前罩范围**（供 `mmap_install` 调）：

```cpp
/* 对源 inode 在 [pf->source_off, source_off+file_bytes) 内现成 RESIDENT
 * 且满足整页条件的页，在 pf 树里建 BORROWED alias 并映射只读 PTE。
 * 非驻留/partial 页跳过（留给 #PF 懒路径）。 */
KURD_t vfs_private_premap_resident(private_file_t* pf,
                                   AddressSpace* as,
                                   uint64_t vbase, uint64_t bytes,
                                   uint64_t vend, pgaccess prot);
```

3. **`MAP_SHARED` 提前映射**（供 `mmap_install` 调，放 `user/syscall.cpp` 或 `vfs` helper）：

```cpp
/* 扫描 inode host 现成 RESIDENT chunk，在 binding 窗口内提前装 PTE。
 * 不分配/不读盘；单页失败跳过，由 #PF 兜底。 */
KURD_t vfs_inode_premap_resident(AddressSpace* as, ummu_interval_t* iv,
                                 content_host_t* host, uint64_t host_off,
                                 uint64_t bytes, uint64_t vend, pgaccess prot);
```

### 3.5 故障路径与 `ummu_faultin_page`

- `ummu_faultin_req` 建议增加故障原因布尔（不改外部 ABI，仅内部结构）：
  ```cpp
  bool write_fault = false;   /* #PF W=1 / user_mem for_write */
  ```
- `ummu_faultin_page`：
  - 取物理基址统一走 `chunk_phys_base(*c)`（禁止直接 `c->real_address` 解 BORROWED）；源页非 RESIDENT 视为坏 chunk（`ensure_efault_kurd` 口径）；
  - 若 `req->host->klass == CONTENT_PRIVATE_FILE` 且 `write_fault`：
    - 优先走 `host->ops->chunk_cow_break(host, off, &k)`；
    - 成功后按普通 RESIDENT chunk 映射可写 PTE；
  - 否则走 `chunk_load_or_found`，映射时若 `c->state == BORROWED` 强制 `prot.is_writeable = 0`；
  - 失败仍返回错误 KURD；pin 消费规则保持「进入映射阶段后必消费一次」。
- `user/ummu_fault_default.cpp`：
  - `ummu_fault_default` 传入 `write = ummu_pf_is_write(ctx->errcode)`；
  - `ummu_ensure_page` 传入 `write = for_write`；
  - 对 `P=1 && W=1` 的 `classify_ring3_pf`：
    - 仅当 VMA `prot.is_writeable` 且绑定 host 为 `CONTENT_PRIVATE_FILE` 时放行到 handler；
    - 由 handler 验证页是 BORROWED alias 并执行 CoW；验证失败再走 `ummu_fault_kill_current`（日志 tag 维持 `PF-cow`/`PF-wronly` 区分）；
    - 其他 VMA/私有 host 的情况仍维持原 kill 行为。
- `AddressSpace` 能力：
  - CoW 替换 PTE 需要从「旧 alias 只读 present」变为「新私有帧可写 present」；
  - 复用既有 `disable_low_half_vm_interval` + `invalidate_low_half_range` 再 `enable_low_half_vm_interval`（实现简单、已有 TLB 失效）；
  - 记清 `pte_cleared`/`pte_new` 统计，旧 alias `map_count--`，新私有 chunk `map_count++`；
  - 若竞争窗口导致其他线程已替换为私有页，重查树后返回胜者/走正常 `chunk_load_or_found`。

---

## 4. 关键流程

### 4.1 `mmap_install` 后提前映射

```
mmap_check → reserve_va → mmap_install:
  bind host (INODE for SHARED / private_file_t for PRIVATE)
  ├─ MAP_SHARED:
  │    vfs_inode_premap_resident(as, iv, &inode->host, offset, bytes, vend, prot)
  │      scan resident chunks (pin) → clip to binding/vend/i_size
  │      → ummu_chunk_map(prot)
  └─ MAP_PRIVATE:
       vfs_private_premap_resident(pf, as, vbase, bytes, vend, prot)
         scan source inode host resident chunks (pin)
         → for each full page in file_bytes:
             create BORROWED alias in pf tree (source borrow_count++)
             ummu_chunk_map(req.host=&pf->host, c=alias, prot with write=0)
  return vbase
```

- 提前映射失败不回滚整个 mmap（不改变可成功映射语义）；每个 page 失败只取消该页 PTE 并还 pin；后续 #PF 正常补页；
- 注意 `mmap_install` 现为 `shadow` 上下文（IF=1），可睡眠分配，但不能在持有 `vm.lock` 内做扫描/映射（现有 reserve 已出锁；bind/映射中不引入 `vm.lock > AS.lock`）；
- `iv->fault` 依然设 `ummu_fault_default`。

### 4.2 `private_file` 读缺页

```
ummu_fault_default / ummu_ensure_page(read)
  find binding/interval snapshot host
  host->ops->chunk_load_or_found(host, off, &k):
    fast hit tree.pages.find(off):
      RESIDENT owned  → pin++ 返回（现有路径）
      BORROWED alias  → pin++ 返回（已有借用页）
      SWAPPED/FAULTING→ 现有 TODO H-6 错误
    miss:
      EOF 校验（现有 USER_MAP/ELF_TAIL 逻辑）
      若 overlay 条件满足（整页 ∈ file_bytes && source resident）:
        source chunk lookup_resident + pin/borrow
        new BORROWED alias; insert tree (竞争复核/失败回滚)
        return alias
      else:
        现有私有帧分配 + read_kernel 播种 + insert RESIDENT
  ummu_faultin_page:
    c->state == BORROWED → 清 writeable 后按正常 chunk 几何映射
    c->state == RESIDENT → 正常映射
```

### 4.3 写缺页 CoW

```
ummu_fault_default / ummu_ensure_page(write)
  classify: VMA writable + host=PRIVATE_FILE → 允许进 handler
  host->ops->chunk_cow_break(host, off, &k):
    [快速路径] 锁内查 off:
      - 无 chunk / 已 RESIDENT owned: 若 owned 直接 pin 返回（PTE 可能要写）
      - BORROWED alias: 记下 alias + chunk_borrow_source(*alias) + 源文件字节上限；
        源 chunk 取临时 pin；放锁
    [分配复制] 分配 order=0 user_anonymous 帧，清零；
      复制源内容：
        - 若 alias/源 resident 可读：从源 paddr 拷 min(4096,file_bytes-off) 字节
        - 否则 vfs_inode_read_kernel 兜底；页尾零
      构造 RESIDENT 私有 chunk
    [锁内提交] 复核 off 仍是同一 alias：
      - 是 → erase alias，insert 新 owned chunk；新 chunk pin=1；
             释放 alias 的源借用引用（源 chunk borrow_count--；源临时 pin 放锁后 put）
      - 否（竞争变 owned）→ 释放本地帧/记录，pin 胜者返回
    [失败] 释放本地帧/记录；不产生 pin；返回错误
  ummu_faultin_page:
    has_present == true（原 alias PTE 存在）:
      disable old PTE + invalidate TLB（扣 alias map_count）
    enable new PTE writable（新 chunk pte_new++，消费 pin）
  resume 用户重试
```

- **map_count 账目**：旧 alias `map_count--`、新私有 chunk `map_count++`；禁止把 alias 的 map_count 留给已删除记录；
- **不丢写**：先完成帧复制/替换记录，再替换 PTE；任何一步失败保留原 alias/PTE（或按既有 #PF 失败 kill），不留下「记录已消失但 PTE 仍指源帧」；
- **并发**：多线程同时写同一页，锁内复核 alias 身份；只有一个成功替换，其他释放自己帧并复用胜者；不能双计 map_count；`pinned` 源 chunk 临时 pin 保证复制窗口源帧不被 swap/free（§5）。
- **`user_mem write_span`**：走同一 `chunk_cow_break` 核心，成功后再按新 PTE 重写；失败 `-EFAULT`（不 kill，保持 user_mem 口径）。

### 4.4 源 inode `truncate` / `punch_hole` / invalidation

`tmpfs_truncate` 缩小顺序（在现有 D2 顺序上扩展）：

1. 锁内更新 `i_size = new_size`（现有）；
2. `unmap_host_pages(ino, keep_end, UINT64_MAX)`：清直接绑在 inode host 上的 `MAP_SHARED` PTE（现有）；
3. **新增**：`vfs_private_invalidate_borrowed_range(ino, keep_end, UINT64_MAX)`：
   - 遍历 `ino->i_private_files` 反指链；
   - 每个 `private_file_t` 调 `ummu_host_unmap_range_filtered(&pf->host, pf_lo, pf_hi, UMMU_UNMAP_BORROWED, ...)`；
   - 删除该范围的 BORROWED alias 记录并释放源借用引用（`borrow_count--`）；
   - **保留** RESIDENT 私有 COW 页（D4）；
4. `release_all_ge(ino, keep_end)`：此时 BORROWED alias 已全部断开，源 chunk 可释放；若仍有 `borrow_count > 0 || pin_count > 0` 的源 chunk，必须先等待/跳过重试（不得 UAF）；
5. 最后部分页零化（现有）。

`fallocate(PUNCH_HOLE)`：

- 在 `release_range` / 零化边缘之前，调用同一 `vfs_private_invalidate_borrowed_range(ino, hole_lo, hole_hi)`；
- 对直接绑定 inode host 的 shared PTE 仍用现有 `ummu_host_unmap_range` 清；
- COW 私有页保留；
- 若实现选择整个页范围撤借用（页对齐 round-out），需在文档/测试明确边界；首版按「与 hole 字节区间相交的页都撤借用」保守执行，后续可收紧边缘页保留（源页仅零化时 PTE 仍有效也可，但保守撤更简单）。

`private_file_release`：

- 先从 `source_inode->i_private_files` 摘链（保护锁内）；
- 遍历 pf tree 释放：RESIDENT 释放 FPA 帧；BORROWED 不 free 帧、只释放源借用引用（`borrow_count--`）；
- 最后 `vfs_inode_put(source)`、`delete pf`。

### 4.5 `mprotect`

- 沿用现有 `do_mprotect` 的 metadata split 流程；
- 若目标 `newprot.is_writeable == true` 且区间包含 `CONTENT_PRIVATE_FILE` 映射：
  - 对相应 host 调 `ummu_host_unmap_range_filtered(&pf->host, off_lo, off_hi, UMMU_UNMAP_BORROWED, ...)` 撤借用 PTE（保留 COW owned PTE）；
  - 再对 owned PTE 走 `protect_low_half_range(newprot)`；
- `newprot` 只读：按现有 `protect_low_half_range` 即可（借用 alias 本来就是 RO，可从写变 RO）；
- 不要对 private host 的借用页做「原地改成 RW」。

---

## 5. 锁与生命周期纪律（必须同 commit 同步 LockDiscipline）

本草案新增/涉及的锁关系必须先在 `Docs/LockDiscipline.md` 登记，再写代码：

1. **inode 私有反指链锁（复用 `i_lock`，不新增锁字段）**：
   - `i_lock` 同时保护 `i_private_files` 链的 link/unlink 与短快照；
   - 遍历时不能在持锁下做 unmap/分配/睡眠：`i_lock` 内取快照并对每个 `private_file_t` 取 `ummu_host_get()` 临时引用（嵌套 `host.lock`，锁序 `i_lock > source_inode.host.lock > private_file.host.lock`；与既有 `i_lock > host.lock` 同向），放锁后再逐个处理，处理后 `ummu_host_put`；
   - 快照数组有上限时溢出需继续安全遍历（分批 cursor / 重新取快照），不得漏掉某个 `private_file_t`；
   - `private_file_release` 摘链后，其他线程的快照临时引用保证调用 unmap 时对象仍存活。

2. **锁序（必须登记到 LockDiscipline）**：
   - `vm.lock`（process_vm_table） > `i_lock`（源 inode） > `source_inode.host.lock` > `private_file.host.lock`；
   - `AddressSpace::lock` 是叶锁：**禁止与任何 `i_lock` / `host.lock` 同时持有**；现有模式是「先取 host.lock 做快照/记账 → 放锁 → 调 AS → 放 AS → 再取 host.lock 扣账」；
   - 禁止持 `host.lock` 调 `AddressSpace`/FPA/kemalloc/read_kernel；
   - 不得持 `vm.lock` 调 `ummu_host_unmap_range` / `protect_low_half_range`（沿用现要求：放 vm 锁后再调 AS）；
   - **禁止**在持 `private_file.host.lock` 时再取 `source_inode.host.lock`（与上序相反）；需要双 host 锁时按 source → private 方向，且复制/清零/FPA 分配等重活都在取锁之前完成；
   - 现有非借用路径（anon / shared / owned private）不会同时取 source 与 private 两把 host.lock；新代码不得破坏 `i_lock > host.lock` 既有方向。

3. **借用建立、CoW、源失效的互斥协议（关键，防 truncate/punch 与新 alias 竞态）**：

   三个事实：
   - `borrow_count` 归源 chunk，受 `source_inode.host.lock` 保护；
   - alias 记录在 `private_file.tree.pages`，受 `private_file.host.lock` 保护；
   - 借用是否允许取决于源 `i_size`（truncate）与源页是否存在（punch/evict）。

   **a) Alias 建立 / 提前罩（读缺页或 mmap premap）**：
   ```
   分配 alias 记录（锁外 new chunk{}）
   i_lock (source)
     ├─ 复核 source i_size / file_bytes / EOF（target 页仍有效）
     ├─ source.host.lock：lookup source chunk 必须 RESIDENT && order==0
     │    borrow_count++
     └─ private.host.lock：二次查树无冲突 → insert alias (state=BORROWED)
   释放 private.host.lock → source.host.lock → i_lock
   ```
   - 任一步失败逆序回滚（insert 失败则 source borrow_count--，记录删除）；
   - `i_lock` 包住「EOF 复核 + source 借用 + alias 入树」，与 truncate 的 `i_lock` 内 `i_size` 更新串行：truncate 更新后新 alias 要么看到新 i_size 拒绝，要么在此之前已完成入树可被失效遍历看到；
   - 此路径锁内只做查找/计数/树插入，不分配/不复制/不调 AS。

   **b) 源 `truncate` 缩小**：
   1. 现有 `i_lock` 内更新 `i_size = new_size`（与 alias 建立串行）；
   2. 现有 `ummu_host_unmap_range(&ino->host, keep_end, ...)` 清直接 MAP_SHARED PTE；
   3. `vfs_private_invalidate_borrowed_range(ino, keep_end, UINT64_MAX)`：反指链快照（`i_lock` + `ummu_host_get`）→ 逐个 `private_file` 清 BORROWED alias PTE/删 alias/`borrow_count--` → 全部完成后确认目标范围无借用残留；失败则不得进入第 4 步（按现有 D2 口径在释放帧前失败/中止，禁止先 free 后报错）；
   4. 源 `release_all_ge`：此时目标范围 alias 已断；若仍有 `borrow_count > 0 || pin_count > 0` 的源 chunk（异常/并发），必须等待/重试或放弃本次释放，不得 free；
   - `i_size` 已生效后新 alias 不可能在截断范围建立（步骤 a 复核）。

   **c) 源 `punch_hole` / page-cache invalidate / 未来 `evict`**：
   - 这些操作不一定改 `i_size`，新 alias 可能在失效期间建立 → 先在 `source.host.lock` 内**摘链或标记不可借用**目标源 chunk（首版建议先从 inode 页树摘链，记录本身延迟释放）；
   - 摘链后新 alias lookup 失败 → 回退私有复制/洞路径，不会绑定到即将释放的源页；
   - 已有 alias 仍持有源 `chunk*` 且 `borrow_count > 0`，源记录不得释放；随后走反指链撤 PTE、删 alias、`borrow_count--`；最后 `borrow_count == 0` 且 `pin_count == 0` 才 free 源 chunk；
   - 失败时保留已摘链记录/延迟释放队列或回滚，禁止先 free。

   **d) CoW 替换 / alias 退休 / `munmap`**：
   - CoW 复制在锁外完成（源 chunk 临时 `pin_count++` 保活；`borrow_count` 仍 >0 直至替换提交）；
   - 提交时按锁序 `source.host.lock > private.host.lock`：复核 alias 身份 → 替换为自有 RESIDENT chunk → `source.borrow_count--`（alias 自身保持 0）；
   - 纯 munmap/interval unmap 只清 PTE 并扣 `alias.map_count`；alias 记录退休/源失效时再在 `source.host.lock > private.host.lock` 内删记录并 `borrow_count--`；
   - `private_file_release` 遍历自有/借用记录：BORROWED 记录收集后按 source → private 锁序释放 borrow_count，不 free 源帧；
   - `BORROWED` 记录的 `pin_count` 仍只记 #PF 在途映射 pin；映射前 pin、失败 resume/put 配对，不拿 borrow_count 代替 pin_count。

4. **`BORROWED` 路径的 `real_address` 审计（实现者必须逐点改）**：
   - `ummu_faultin_page` 物理基址走 `chunk_phys_base`；
   - `ummu_interval_unmap_range` / `host_unmap_collect_locked` / `ummu_host_unmap_range` / `ummu_host_unmap_range_filtered` 不能只认 `state==RESIDENT`，`BORROWED` 也要按其别名几何清 PTE、扣 alias.map_count；
   - `retire_chunk` / `private_file_release` / `ummu_proxy_sweep_holes` 对 `BORROWED` 不调 FPA free，只按协议释放 borrow_count；
   - `private_file_chunk_load_or_found` 命中 BORROWED 需验证源仍 RESIDENT；
   - `chunk_phys_base` 返回 0 / 源非 RESIDENT 按坏 chunk 处理（失败 kill/EFAULT，不静默 map paddr 0）。

5. **TLB**：
   - CoW 替换 present PTE 必须失效 TLB（当前 AS 逐页 invlpg / 非当前 AS INVPCID 口径沿用 `AddressSpace::invalidate_low_half_range`）；
   - 源 truncate/punch 撤 PTE 后同样必须 `invalidate_low_half_range`（已有 `ummu_host_unmap_range` 结构）。

6. **构造纪律**：
   - `chunk` / `private_file_t` / `inode_t` 新增字段均靠 `{}` 值初始化与真构造，不得 memset 非平凡对象；
   - `ListIntrusiveNode` 初始 `linked=false`；失败回滚摘链并清状态；
   - 新增字段后检查所有 `static_assert(sizeof(...))` / `offsetof` 布局断言。

---

## 6. 错误语义与 KURD

- 复用现有 UMMU FETCH_PAGE KURD 拓扑，不新增 module/event/reason 拓扑（除非设计方后续拍板）；
- 新错误场景映射：
  - `chunk_lookup_resident` 不支持/参数错 → 现有 `INVALID_PARAM`；
  - 非驻留 → `PAGE_NOT_BACKED`（调用方按 miss 降级）；
  - CoW 分配失败 → `PAGE_ALLOC_FAILED`；
  - 源读取失败 → 现有 `PAGE_NOT_BACKED`/`PAGE_ALLOC_FAILED` 口径；
  - 越 EOF → 现有 `PAGE_BAD_OFFSET` → `ummu_fault_kill_current`。
- 提前映射失败：不返回错误给 `mmap`（best-effort），由后续 #PF 暴露真实错误；记录（可选 debug 统计）但不得静默泄漏资源。

---

## 7. 实施切片（每跳可编译 + 可跑 TCG）

> 遵循 §七 史官纪律：拆改分离、每跳可编译、commit message 记录设计方决策/否决理由。
> 本次先只提交文档；施工按以下顺序独立提交。

| 切片 | 内容 | 验收 / 不混入 |
|---|---|---|
| **S0** | 本文档 + `LockDiscipline.md` 草案条目 | 文档；不改代码 |
| **S1** | `MAP_SHARED` 提前映射：`chunk_lookup_resident` / `ummu_host_scan_resident` + `mmap_install` shared 分支调用 | 只做 shared；不动 private/COW；TCG MM-04/05/LF-01/02 回归；新增“已写页 mmap shared 后无 #PF / 内容一致” |
| **S2** | `inode_t::i_private_files` 反指链 + `private_file_t` 注册/注销 + `vfs_private_invalidate_borrowed_range` 骨架（无 borrowed 时 no-op） | 只做链与失效框架；TMPFS host 测试创建/释放 private_file 链空、inode truncate 后仍无泄漏；TCG regress |
| **S3a** | `chunk` BORROWED 状态/字段 + `chunk_lookup_resident` + `ummu_host_unmap_range_filtered` + `private_file_t` 借用 alias 生命周期（仅读路径/只读 VMA 启用） | 只读 MAP_PRIVATE/ELF ro 罩源页；写 VMA 暂时继续走原私有复制路径；验证读缺页少一次复制/内容一致；`private_file_release` BORROWED 不 free 源帧 |
| **S3b** | `chunk_cow_break` + 写 fault 放行 + PTE 替换/TLB/map_count + `user_mem write_span` 分派 | 可写 MAP_PRIVATE 的 CoW；munmap/truncate/punch/mprotect 全链路；验证源文件不变、COW 页内容保留、无 UAF |
| **S4** | `mprotect` 私有映射可写处理 + 源 truncate/punch/reclaim 过滤失效完善 + ELF/partial 边界收口 | 全矩阵测试；更新 `vfs_0.2.2_tmpfs_mmap.md` 状态表/本 draft 冷却后评估升 spec |
| **S5**（可选，0.2.3 联动） | 源 inode 页 swap-out/evict 前调用 `vfs_private_invalidate_borrowed_range`；`borrow_count` / `pin_count` 与 swap 状态机对接 | 与 swap 草案 H-6 合并评审；本版不提前实现 swap 状态机 |

**禁止混 commit**：S1 的 shared 预映射不能夹带 private 借用；S2 的链表不能顺带改 CoW 行为；S3a 读罩不能提前把写 VMA 打开成可写借用页。

---

## 8. 验收矩阵（拟）

### 8.1 宿主单测（`src/tests`）

- `chunk_lookup_resident`：仅 RESIDENT 返回并 pin；洞/非驻留返回 nullptr 不分配；pin 配对释放；
- `inode i_private_files`：create 多条 private_file 入链、release 摘链；inode destroy 时链空断言；
- `ummu_host_unmap_range_filtered`：造 owned + borrowed 两类 chunk 的 fake AS，`BORROWED` filter 只清 alias PTE/扣 alias map_count，不动 owned；`ALL` 行为与旧接口一致；
- `chunk` 布局 `static_assert` 与构造/值初始化；
- `BORROWED` release/retire 不调 FPA free，源 chunk `borrow_count--` 对称归还；`private_file_release` 不误 free 源帧。

### 8.2 TCG 用户态（扩展 `/tests/ummap_file` 或新增）

| ID | 场景 | 判据 |
|---|---|---|
| MP-01 | 写文件 → `mmap MAP_SHARED` → 立即读映射 | 内容正确；`execstat`/PF 计数显示已有页无需 #PF（或无 PF 路径；按可用计数手段断言） |
| MP-02 | `mmap MAP_SHARED` 后源 `truncate` 缩小，旧映射访问越界页 | 旧 PTE 被撤，访问走失败 kill / 不 UAF；保留页仍可读写 |
| MP-03 | 写文件并确保源页已 resident → `mmap MAP_PRIVATE PROT_READ/READWRITE` → 读 | 读到源内容；不分配私有帧（观测 `private_file`/anon 计数或 PF 统计）；源页仍 resident |
| MP-04 | `MAP_PRIVATE PROT_WRITE` → 读（借用）→ 写（CoW） | 映射读到新值；`pread` 源文件旧值；源 inode chunk 内容未变；私有帧数量 +1；再次写不再 CoW |
| MP-05 | `MAP_PRIVATE PROT_WRITE` 直接写未映射页 | 一次 write fault 完成 CoW（不出现先借用再 fault 的异常）；源不变 |
| MP-06 | 源页不在页缓存（稀疏/新文件未写）`MAP_PRIVATE` 读/写 | 回落现有私有播种；写后源不变；不主动回填源页缓存 |
| MP-07 | `MAP_PRIVATE` 读罩页被源 `truncate` 缩到页下 | 借 PTE 撤；再次访问被 kill（SIGBUS 下位）；不读旧帧、不 UAF |
| MP-08 | `MAP_PRIVATE` 页先写（CoW）→ 源 `truncate` 缩到页下 → 再读该映射 | **宽松策略**：仍可读到 CoW 数据，进程不被 kill；源截断后新映射/新 fault 遵循新 EOF |
| MP-09 | `punch_hole` 对 borrow 页/CoW 页 | borrow 页失效后读洞为零（i_size 内）；CoW 页保留私改值 |
| MP-10 | `mprotect` 私有只读→读写 | 借用 PTE 不被改成可写源页（或已撤）；写触发 CoW；源不变 |
| MP-11 | 多 VMA / 多次映射同一源 inode | 一处 CoW 不影响另一处；truncate 撤借用不影响任何 COW 页 |
| MP-12 | `munmap` / 进程退出 / unlink+close 后 | 无泄漏（FPA 计数、chunk 数、inode refcount、private_file 链）；无 PANIC |
| MP-13 | 多线程同时写同一借用页（若 0.4 前有测试条件则跑） | 只生成一个私有帧，PTE 一致，map_count 对称，无重复释放 |

### 8.3 门禁

- `scripts/build_image.sh`：EXIT=0（g++）；
- TCG `Tools/tcg-trace/tcg-trace.sh --stop-on '##KSH_READY##'`：`RESULT=KSHELL` + `REASON=MATCH`；
- SCRIPT `Tools/kshell-ci/run-script.sh`：`##SCRIPT_DONE##`、`status=OK/failed=0`；
- 宿主 `run_vfs_host` / `run_tmpfs_host` / `run_abi_layout` 全 PASS；
- `Tools/fpu-vector-check/check.sh` 命中 0；
- 既有 mmap/tmpfs/vfs smoke 回归不退化；
- **纯文档 S0 不跑构建/TCG，commit message 写明原因**。

---

## 9. 风险与待解问题

| # | 风险 / 待拍板 | 止损 / 处理 |
|---|---|---|
| R1 | `chunk` 结构增字段（`borrow_count`）从 24B 变 32B，影响打包布局/所有构造点 | 已同步 `static_assert(sizeof(chunk) == 32)` 与指针宽度断言；全集 `new chunk{}` 值初始化；`-Werror=class-memaccess` 兜底 |
| R2 | `BORROWED` 仍要参与现有 `ummu_interval_unmap_range` / `ummu_proxy_sweep_holes` / `ummu_host_unmap_range` / release 全路径分支 | 每个 `chunk.state` 分支审计清单；BORROWED 一律不 free 物理帧；host 测试覆盖 |
| R3 | inode 反指链与 `private_file_release` 并发 | 复用 `i_lock` 保护链 + 快照时 `ummu_host_get` 临时引用；锁序进 LockDiscipline；release 摘链后才 put/delete |
| R4 | 源 inode `truncate` / `punch_hole` 释放源帧时，新 alias 建立或 CoW 正在复制源 paddr | 按 §5.3 协议：alias 建立在 `i_lock > source.host.lock > private.host.lock` 内串行并复核 i_size；punch/reclaim 先摘链使源页不可借用；CoW 临时 pin + 源 `borrow_count>0`；释放前必须 `borrow_count==0 && pin_count==0`，先撤 PTE 后 free |
| R5 | `BORROWED` 的 `real_address` 存源 `chunk*` 后，任何漏分支的 `real_address` 读取会把指针当 paddr/槽编码 | 统一走 `chunk_borrow_source()` / `chunk_phys_base()`；审计 `ummu.cpp`（faultin/unmap/retire/sweep/put）、`private_file.cpp`、`tmpfs/pages.cpp`；测试覆盖 BORROWED 的 munmap/truncate/release/fault |
| R6 | PTE 替换窗口 TLB / map_count 漏账 | 统一走 `disable_low_half_vm_interval`（记 pte_cleared）→ invalidate → `enable_low_half_vm_interval`（记 pte_new），两侧分别扣/加；失败不丢写、不删旧记录 |
| R7 | ELF 尾页/partial 页误罩导致泄漏源文件尾字节 | 只有当整页落在 `file_bytes` 内才借用；partial/ELF_TAIL 回退复制；测试覆盖 100B 文件尾零 |
| R8 | `mprotect` blanket 改权写坏源页 | 私有可写 mprotect 先撤借用 PTE（filtered unmap），再保护 owned；测试 MP-10 |
| R9 | `user_mem write_span` 绕过 #PF 直接写私有借用页 | `ummu_ensure_page(for_write)` / write_span 复用 `chunk_cow_break`；MP-05/写入路径覆盖 |
| R10 | `truncate` 宽松策略与 Linux 默认不同（Linux truncate even_cows=1 会撤 COW 页） | 本文按设计方 D4 拍板执行；测试 MP-08 固定该差异；如后续需对齐 Linux 可把策略参数化 `keep_cows_on_truncate` |
| R11 | 提前映射大量 resident chunk 导致 `mmap` 延迟 | 只扫现成 resident；可后续加页数/批量上限；单页失败跳过；先正确性后性能 |
| R12 | 源页被 `write()`/MAP_SHARED 改写时借用页看到新内容 | MAP_PRIVATE 语义对映射后源文件修改允许（Linux 同款：未 CoW 的 file 页共享页缓存）；写入只读源页物理帧不可行；CoW 后隔离；测试记录该语义边界 |

---

## 10. 后续文档更新

- 本草案实现过程中，每完成一个切片同步更新：
  - `Docs/LockDiscipline.md`（新锁/锁序）；
  - `Docs/SparrowOS_user_call/vfs_0.2.2_tmpfs_mmap.md` 的现状/矩阵（或新开 0.2.3 相关节）；
  - `Docs/MemoryManagement/content_tree_draft.md`（`chunk` 新状态/借用字段口径）；
  - 若涉及 0.2.3 swap：`Docs/MemoryManagement/swap_design_draft.md`（borrow_count / 失效前置）。
- 全部切片过编译 + 测试 + 冷却后，再按 `HISTORIAN.md` 评估是否升 `_spec.md`；未冷却前保持本文为 draft。

---

## 11. 开工前审计结论（2026-12-15）

已无必须设计方继续拍板的字段或方向，可进入 S1 施工；剩余均属实现者必须遵守的纪律：

| 项 | 状态 |
|---|---|
| `chunk.state` 新增 `BORROWED`、`real_address` 存源 chunk 指针、`borrow_count` 字段 | ✅ 已落 `src/include/ummu/chunk.h`（32B，helper 集中解码） |
| `alias.map_count` 与源 `map_count` 口径 | ✅ D7：alias 只记 private PTE；源 `map_count` 不继承；源 `borrow_count` 管借用生命周期 |
| `inode_t -> private_file_t` 反指链 | ✅ D5：`ListIntrusive`，复用 `i_lock` 保护/串行，不新增锁字段 |
| 源 truncate / punch / reclaim 的宽松政策 | ✅ D4：COW 自有页保留；BORROWED alias 撤 PTE/删记录/`borrow_count--` |
| 新 alias 与源失效竞态 | ✅ §5.3 协议：alias 建立 `i_lock > source.host.lock > private.host.lock` 串行复核 i_size；punch/reclaim 先摘链使不可借用；源 chunk 释放前必须 `borrow_count==0 && pin_count==0` |
| 写 fault / present 写 fault / `user_mem write_span` | 实现者按 §3.5 / §4.2–4.3 接 `chunk_cow_break` 与 PTE 替换流程；注意旧 alias map_count 扣减、TLB 失效、竞争复核 |
| partial 页 / ELF 尾页 | 实现者按 §2.4 仅整页 `page_off+4K <= file_bytes` 借用，其余回退私有复制 |
| `mprotect` 私有改可写 | 实现者按 §2.5 先 filtered unmap BORROWED，再 protect owned |
| `BORROWED` 全路径审计 | 实现者按 §5.4 清单逐点改，禁止漏分支把 `real_address` 指针当 paddr/槽编码 |

> 实现者叮嘱：本文件是 draft；S1–S4 每跳均需过编译、跑对应宿主单测与 TCG/SCRIPT 门禁，并在 `LockDiscipline.md` 同步登记 `i_lock > source.host.lock > private.host.lock` 及“禁止持 private_host.lock 再取 source_host.lock”的约束后，才能提交代码。


---

## 12. S4 收口记录与冷却事项（2026-12-15）

> 本节只记当前 draft 的完成状态；未过冷却，**本文件保持 `_draft.md`，不改名 `_spec.md`**。

- **S4 实现要点**：
  - `mprotect` 私有转可写：`do_mprotect` 在 `vm.lock` 内仅用 `ummu_interval_snapshot_private_bindings` 取 private binding host 偏移 + `ummu_host_get`；放 `vm.lock` 后逐项 `ummu_host_unmap_range_filtered(BORROWED)`（清借用 PTE、保留 owned PTE）再 `protect_low_half_range`；filtered 失败段跳过 protect，绝不把借用 alias 原地改 RW；只读路径继续原地 protect。
  - 源失效与借闸：`inode_t::i_borrow_hold`（`i_lock` 保护）在 punch/truncate/release 窗口阻断新 alias；`punch_hole` 顺序为关闸→撤共享 PTE→撤借用 alias→释放整页→统一零化 `[off,end)`（被 pin 守卫暂留的源页也被零化，后续 punch 可重试释放）；owned 页 D4 保留。源 chunk 仍只在 `borrow_count==0 && pin_count==0` 摘除/释放。
  - 延迟退休：被 CoW/失效/释放摘除的 BORROWED alias 若 `pin_count>0` 不 delete、不归还 `borrow_count`，挂 `orphan_borrowed`；`ummu_chunk_put` 在 `host.lock` 内把末 pin 归零并确认 alias 不在树后，锁外调既有 `retire_borrowed` 归还 borrow 并 delete。`private_file_release` 遇 pinned orphan 置 `release_pending` 延迟 finalize。`host_ref` 对非 INODE 宿主拒绝 `refcount 0→1`，`host_unref` 原子归零判定封死 S2 回升窗口。
  - present 写 fault：owned winner 且 PTE 仍只读时补 `invalidate_low_half_range`；`AddressSpace::enable_*` 的 `pte_new` 改为「原 PTE 不存在或物理页变化」覆盖口径，权限原位刷新不重复计 `map_count`；多 PTE alias 删除前用 `filtered unmap` 清干净。
  - partial/ELF：严格 `page_off + 4096 <= file_bytes`（且不越源 i_size）才借用；partial/ELF_TAIL 尾页/BSS 回退私有复制，100B 文件尾零不泄漏源尾后字节。
- **验收**：宿主 8 组单测全 PASS（新增 `run_s4_closeout_host pass=485`）；`scripts/build_image.sh` EXIT=0；TCG SCRIPT 新 `vfs_mmap_s4_smoke` + 既有 `vfs_mmap_smoke/premap_smoke/borrow_smoke/cow_smoke` 全 `status=OK failed=0`、kill 判据匹配、无 PANIC；KVM 复验 s4 通过。详见 WBS §4。
- **待冷却/后续**：保持 draft；若后续接入 0.2.3 swap，需把 `borrow_count/pin_count` 与 evict/swap-out 状态机联动（S5）。多绑定高并发 remap 与直接 `chunk_cow_break` 的极端交错尚未做长时压测。
