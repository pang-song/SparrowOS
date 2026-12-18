# VFS 0.2.2 — tmpfs file-backed mmap + 映射反查/失效（规划草案）

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 草案 — 2026-12-15。**这是 draft，不是契约；只是规划，不是施工授权。**
> 未过编译 / 未过测试 / 未冷却；设计方一句话即可覆盖。
>
> **范围校准（2026-12-15 设计方拍板）**：
> 1. **0.2.2 不考虑 `msync`**。真 swap 属 **0.2.3**，0.2.2 不规划、不实现、不验收
>    `msync` / swap / 换出换入状态机；`msync` 移出本版规划（后续切片再议）。
> 2. **彻底放弃「对象页模型」这个提法/设计目标**。内核风格是：**ABI 行为尽可能对齐 Linux，
>    但底层数据结构必须完全基于当前内核的事实重新设计**（`content_tree` / `chunk` /
>    `content_host_t` / `binding_t` / `host.rmap`），不复活旧的 `vm_object` / `struct page`
>    对象页模型或照搬旧《对象化页面回收》的设计形状。
> 3. 0.2.2 的范围收敛为：**tmpfs file-backed mmap（先 `MAP_PRIVATE` 后 `MAP_SHARED`）
>    + 支撑 mmap 生命周期所需的映射反查 / PTE 失效 / TLB 失效 / 映射记账**。
>
> 上游（只引用、不改写）：
> - `Docs/vfs/vfs_0_2_draft.md` §4/§5/§11/§12/§13（0.2 切片与风险；0.2.2 原始一行中
>   「对象页模型」「msync」按上述校准暂不沿用）
> - `Docs/MemoryManagement/uelf_three_host_lazy_load_draft.md`（H-1..H-5 三宿主与 D1–D15）
> - `Docs/MemoryManagement/content_tree_draft.md`（当前 host/content_tree/chunk/binding 事实）
> - `Docs/vfs/vfs_0_2_0_tmpfs_struct_draft.md`（tmpfs inode/页真相口径）
> - `Docs/SparrowOS_user_call/mmap_munmap_exit_v0.0.0_draft.md`（v0.0 匿名 mmap 契约）
> - `Docs/SparrowOS_user_call/uabi_versioning_draft.md` §5.2 / §9（mmap 调用面与版本纪律）
> - `Docs/vfs/vfs_0.2.0.2_usercall_draft.md`（D-d：VFS 系列 class 统一 SHADOW）
> - `Docs/SparrowOS_user_call/linux_static_exec_load_study_draft.md` §4.13–4.15（Linux 行为对照）
> - `Docs/LockDiscipline.md`（锁序；任何锁改动必须同 commit 同步）
>
> 代码真值（本文的“现状”以这些文件为准）：
> - `src/include/ummu/{host.h,chunk.h,content_tree.h,interval.h,ummu.h,ensure.h}`
> - `src/include/ummu/process_vm_table.h`、`src/ummu/ummu.cpp`
> - `src/vfs/inode_host.cpp`、`src/vfs/private_file.cpp`、`src/vfs/inode_read.cpp`
> - `src/fs/tmpfs/pages.cpp`、`src/include/fs/tmpfs/tmpfs_pages.h`
> - `src/user/syscall.cpp`、`src/user/process_map.cpp`、`src/include/abi/usercall_abi.h`
> - `src/scheduler/process_teardown.cpp`、`src/memory/arch/x86_64/AddresSpace_lowhalf.cpp`

---

## 0. 定位、范围与边界

### 0.1 0.2.2 要做什么

1. **tmpfs file-backed `mmap`**（按设计方 D4 顺序：**先 `MAP_PRIVATE`，再 `MAP_SHARED`**）：
   - `MAP_PRIVATE`：背后绑定 **`private_file_t`**（私有窗口，懒播种、写不回源 inode；
     未来 0.2.3 可换出，但 0.2.2 不实现换出）；
   - `MAP_SHARED`：背后绑定 **`inode_t`（`Inode` host）**页缓存；
   - `mmap` 只建 interval + binding，不预建 PTE/chunk；首次访问统一走
     `host->ops->chunk_load_or_found`（唯一抓页路径，`vfs_0_2_draft.md` R2/R14）。
2. **文件映射的生命周期与失效**：
   - `munmap`（整段/部分）对文件背衬可用，撤 PTE + 失效 TLB + 解绑；
   - `truncate` 缩小、`fallocate(PUNCH_HOLE)` 释放页之前，必须反查所有挂在该 host 上的
     binding，先清对应 PTE、失效 TLB，最后才释放 chunk 物理帧（防 UAF）；
   - 维护 `chunk.map_count` 与 host 引用的精确记账（详见 §2/§3）。
3. **数据结构的底线**：只使用当前内核已有事实（`content_tree.pages`、`chunk`、
   `binding_t`、`host.rmap`、`process_vm_table` 等），不引入“对象页模型”那套新对象层。

### 0.2 明确不做（不属于 0.2.2）

| 不做 | 归属 | 原因 |
|---|---|---|
| `msync`（nr=26）/ 回写契约 | **移出 0.2.2**，后续切片再议 | 设计方 2026-12-15 拍板：0.2.2 完全不考虑 msync |
| swap-out / 换入 / `SWAP_IN` / `page_wait` / `evict` / kswapd | **0.2.3**（H-6） | 真 swap 只有 0.2.3 才做；0.2.2 的 `private_file_t` 只是可换出的宿主类型，不含换出状态机 |
| bdev address_space（块设备读页 / 脏页回写 / 干净页丢弃 / `sync`/`evict`） | **0.2.2.5** | `vfs_0_2_draft.md` §11 已独立切片 |
| RavenFS 2.0 挂载 / file-backed mmap 真 I/O | **0.2.4 / 0.2.5** | tmpfs 是 0.2.2 的唯一真后端；RavenFS 只作形状参考 |
| `fork` / COW / 多进程共享匿名内存 | **0.4** | `MAP_PRIVATE` 走 `private_file_t` 私有页（非 COW），不引入 fork/COW |
| `/dev`、`/proc` mmap | **0.2.7**（字符设备待拍板） | `vfs_0_2_draft.md` §4 矩阵：0.2 先 `-ENODEV` |
| `chunk` 的 `DIRTY / WRITEBACK / SWAPOUT / REFERENCED / UPTODATE` 状态位 | **0.2.2.5 / 0.2.3** | 0.2.2 没有消费它们的路径；不预埋无消费者字段（台账纪律） |

### 0.3 版本与 ABI 边界

- file-backed `mmap` **复用已有 nr=9 / class=1 SHADOW**，不新增调用号；0.2 世代内的行为补齐，
  旧的 `MAP_ANONYMOUS` 语义保持不变。
- 0.2.2 **不新增 `msync` 常量/shim/分派**。
- `munmap`(11) / `mprotect`(10) 维持既有 class 1 SHADOW；`mprotect` 文件背衬纳入 0.2.2（D8）。
- 不新增结构体。

---

## 1. 当前事实（代码真值）

### 1.1 已落地前置（H-1..H-5）

- `content_class_t` = `ANON / PRIVATE_FILE / INODE / BLOCK`（`ummu/host.h`）。
- 三个宿主：
  - `pure_mem_t`（ANON）：纯匿名零页懒分配；
  - `private_file_t`（PRIVATE_FILE，`vfs/private_file.cpp`）：源 inode 私有窗口；
    经 `vfs_inode_read_kernel` 懒播种（不分配源页、不回填源缓存、不写回源 inode）；
    `file_bytes` 之外零填充；持源 inode 的 `vfs_inode_get`；非驻留当前返回 `PAGE_NOT_BACKED`
    （TODO H-6 swap，不在 0.2.2）；
  - `inode_t`（INODE）：文件页缓存宿主；`inode_host.cpp` 的 `chunk_load_or_found`
    优先调 `i_op->page_miss_alloc`（tmpfs 稀疏页懒分配 + `max_pages` 记账），
    否则 `readpage` 回退；`range_ok` 按 `i_size` 快照，**严格** `off+len <= i_size`。
- `content_host_ops` 当前只有：`chunk_load_or_found` / `release` / `range_ok`
  （旧稿写的 `fault/evict/sync/truncate` **不是**当前接口）。
- `binding_t` = `vbase / bytes / host_off / host / owner_interval`；
  `host.rmap` 是绑定级反查侵入链；`process_vm_table` 有 `address_space` 反指；
  `ummu_interval_split` 会按 VA 切分 interval 并拆分跨切点 binding（含 host_ref / rmap 迁移）。
- `tmpfs` 页路径（`pages.cpp`）：
  - `read` 洞填零不分配；`write` / `fallocate` / inode host `#PF` 走 `create=true` 懒分配；
  - `max_pages` 记逻辑页总量（resident + swapped 口径）；#PF 只按 touch 计费；
  - `truncate` 缩小先改 `i_size`，再 `release_all_ge(keep_end = align_up(new_size))`，
    并零化最后部分页的 `[new_size, page_end)`；
  - `fallocate(0)` / `KEEP_SIZE` 真实逐页分配清零；`PUNCH_HOLE|KEEP_SIZE` 释放整页并零化边缘；
  - `read_kernel` 洞填 0，不分配、不插树；非驻留返回 `-EIO`（TODO H-6）。
- `process_release_resources`（`process_teardown.cpp::unmap_interval_pages`）已按通用
  `content_host_tree()` 遍历所有宿主撤 PTE；teardown 后才 `vfs_inode_put(image_inode)`。

### 1.2 当前缺口（直接挡 0.2.2）

| 缺口 | 代码位置 | 影响 |
|---|---|---|
| `mmap` 只支持 `MAP_PRIVATE\|MAP_ANONYMOUS` | `syscall.cpp::mmap_check/mmap_install` | 拒绝无 `MAP_ANONYMOUS`、`fd != -1`、`offset != 0`、`MAP_SHARED`、`MAP_FIXED`；只造 zero host |
| `munmap` / `mprotect` 整笔拒绝文件背衬 | `syscall.cpp::host_is_file_backed` | 任何 `CONTENT_INODE` / `CONTENT_PRIVATE_FILE` binding 命中 → `-EINVAL` |
| `unmap_interval_ptes` 跳过非 ANON | `syscall.cpp` | 放开 munmap 后文件背衬 PTE 也不会被撤 |
| 空洞清扫只服务 ANON | `ummu.cpp::ummu_proxy_sweep_holes` `klass != CONTENT_ANON` 直接返回 | 部分 unmap 文件映射的宿主窗口/私有 chunk 生命周期未定义 |
| `truncate` 缩小不撤 PTE/TLB | `pages.cpp::tmpfs_truncate` | chunk 帧先被释放，旧 PTE/TLB 可能仍指向该帧 → UAF |
| `punch_hole` 不撤 PTE/TLB | `pages.cpp::punch_hole` → `release_range` | `fallocate(PUNCH_HOLE)` 与映射并存同样 UAF |
| `chunk.map_count` 只增不减 | 仅 `ummu.cpp::ummu_chunk_put` 有 `map_count += pte_new`，全仓无递减 | 映射记账不可信，rmap/失效后无法判断页是否仍被 PTE 映射 |
| 无 `range_page_ok` | `host.h` / `inode_host.cpp` | 用户 mmap 的页对齐 `length` 覆盖最后部分页时被 `ummu_bind` 的 `range_ok` 拒绝 |

### 1.3 文档与代码漂移（规划以代码真值校正，不照搬旧稿）

- `vfs_0_2_draft.md` §5.5 说 `content_host_ops` 已有 `fault/evict/sync/truncate`；
  实际是 `chunk_load_or_found/release/range_ok`。0.2.2 只新增设计方已批的回调，不复活旧名。
- `vfs_0_2_draft.md` §10.5 建议的 `vm_mapping` / `mmu_mapping_ops` / `for_each_pte` /
  `clear_young` / `unmap_or_swap` **未落地**；当前只有 `binding_t` + `host.rmap` +
  `process_vm_table.address_space`。0.2.2 的映射反查应基于这些现有事实设计，不新造旧稿的对象层。
- `vfs_0_2_draft.md` §15.1 的 tmpfs `mmap` 格写「待观察（0.2.2 取证）」；本文即该格规划。

---

## 2. 设计方已拍板 / 已给方向（2026-12-15）

> 本节四条对应上一版草案 §5.1 中被设计方回答的部分；记录为方向已给，具体施工/内部结构
> 由 AI 按当前内核事实收口（见 §5）。

| # | 已定方向 | 展开口径 | 边界 |
|---|---|---|---|
| **D1** | `content_host_ops` 新增更宽松的 **`range_page_ok`** 回调 | 解决 `inode_host_range_ok` 对页对齐 mmap 窗口的硬拒绝：`ummu_bind` 先走 `range_ok`，失败后再走可选的 `range_page_ok`；结合 D7，inode host 的页粒度校验**只校验 `off` 页对齐与 `off+len` 无溢出，不按 `i_size` 截断窗口**（允许映射最后部分页，也允许映射超过文件最后页；越 EOF 页由缺页失败杀进程） | 只解决 binding 范围；不改变 `chunk_load_or_found` 对 `off >= i_size` 的拒绝；`private_file_t` 仍走自身 `window_size` 的 `range_ok` |
| **D2** | `truncate` 缩小：**先改 `i_size` → 沿 rmap 反查 binding → 调整/撤 PTE → 失效 TLB → 最后释放 chunk 帧** | 在 `tmpfs_truncate` 缩小流程中插入映射失效段；`release_all_ge` 必须发生在这之后；`punch_hole` 释放整页同序 | 仍以当前 `content_tree/chunk/binding/rmap` 实现，不引入 per-page 对象模型；`truncate` 扩大只改 `i_size`（稀疏洞）；不处理 `private_file_t` 私有页的源 truncate 失效（见 §5 默认口径） |
| **D3** | tmpfs `fallocate` 遵守 Linux 惯例：**真实分配资源** | 保持现状：`mode 0` / `KEEP_SIZE` 逐页真实分配清零并计 `max_pages`，`ENOSPC` 在写前判定；`PUNCH_HOLE\|KEEP_SIZE` 释放整页 + 零化边缘 + 释放前清映射 PTE/TLB | `ZERO_RANGE` 等仍 `-EOPNOTSUPP`；不做延迟预留/no-op 假实现 |
| **D4** | 分阶段：**先 `MAP_PRIVATE`，再 `MAP_SHARED`**；`MAP_PRIVATE` 背后 binding **`private_file_t`**（可被换出），`MAP_SHARED` binding **`Inode`** 页缓存 | `MAP_PRIVATE`：全窗口由 `private_file_t` 懒播种，写不回源 inode；`MAP_SHARED`：直连 `inode_t` host，写就是写页缓存 | 0.2.2 不实现换出/换入（D5：真 swap 仅 0.2.3）；`MAP_PRIVATE` 只读也绑 `private_file_t`（不共享页缓存）是已定取舍 |
| **D5** | **真 swap 只有 0.2.3**；**0.2.2 完全不考虑 `msync`** | 本版范围删去 msync、swap-out/in、`evict`、`sync`/dirty 状态机；`chunk` 不加 H-6/0.2.2.5 的 flags | `private_file_t` 只保留“未来可换出”的宿主类型，不写换入换出代码/测试 |
| **D6** | **彻底放弃「对象页模型」**；ABI 行为对齐 Linux，底层数据结构基于当前内核事实新设计 | 0.2.2 的“映射反查/失效”直接建立在 `content_tree.pages` / `chunk` / `content_host_t` / `binding_t` / `host.rmap` / `process_vm_table` 上，不新建对象层/旧式页模型 | 不再把「对象页模型 + rmap」当作独立设计目标；rmap 只作为 mmap 生命周期与 truncate/punch 防 UAF 的必要机制 |
| **D7** | **允许 `mmap` 映射超过文件最后页**（按 Linux 虚拟映射行为）；访问到文件最后页之后的页 → **抓住就杀头** | `mmap` 只建 VMA/binding，不因超出 `i_size` 拒绝；合法文件页（含最后部分页尾零）正常访问；一旦 `#PF` 落在 `page_off >= i_size` 的不存在文件页，走现有 `ummu_fault_default` 失败出口 → `ummu_fault_kill_current` → `user_fault_kill_from_uctx`（与 `exit_group` 共享组终止核心），作为 **SIGBUS 的下位替代** | 不引入信号投递；`range_page_ok` 不再用 `i_size` 截断绑定窗口；`MAP_SHARED` 的 Inode host 由 `chunk_load_or_found` 的 `off >= i_size` 拒绝自然触发 kill；`MAP_PRIVATE` 的 `private_file_t` 需区分「ELF BSS 尾零填充」与「用户文件映射越 EOF 杀进程」（见 R-02） |
| **D8** | **`mprotect` 文件背衬纳入 0.2.2** | 放开 `mprotect` 对 `CONTENT_INODE` / `CONTENT_PRIVATE_FILE` 的整笔 `-EINVAL`；复用既有 interval split + `protect_low_half_range` 改 PTE prot，对 private/shared 均生效 | 失败不得半改元数据；W^X 仍沿用既有口径（不新增强制） |

---

## 3. 目标功能矩阵（0.2.2）

> - `TBD` 项已按 §5 默认口径收敛；实现前若发现影响 ABI 外部行为再单独请示。
> - 所有 file-backed 映射：**mmap 只建 interval/binding，不预建 PTE/chunk**；
>   首次访问统一走 `chunk_load_or_found`（R2/R14）。

### 3.1 `mmap` 行为矩阵

| ID | 映射形态 / 输入 | 目标语义 | 宿主要点 |
|---|---|---|---|
| MM-01 | `MAP_PRIVATE\|MAP_ANONYMOUS`（既有） | 回归不变：懒零页；`fd == -1`、`offset == 0`；`MAP_SHARED\|ANONYMOUS` 仍 `-EOPNOTSUPP` | `pure_mem_t` |
| MM-02 | 文件 `MAP_PRIVATE`（只读 prot） | 成功；窗口绑 `private_file_t`（D4）；首次读按源 inode 懒播种；私有内容不回写源 inode | `private_file_t` + `range_ok(window_size)` |
| MM-03 | 文件 `MAP_PRIVATE`（可写） | 成功；PTE RW；写只进私有 chunk；源 fd 的 `read` 不变；已播种私有页不随源写变化 | `private_file_t` |
| MM-04 | 文件 `MAP_SHARED`（只读） | 成功；绑 `inode_t` host（D4）；与 `read()` 共享同一页缓存；`write(fd)` 后映射可见 | `inode_t` + `range_page_ok` |
| MM-05 | 文件 `MAP_SHARED`（可写） | 成功；PTE RW；写直接进 tmpfs 页缓存；`read()/pread()` 与另一 `MAP_SHARED` 映射可见；不自动扩展 `i_size` | `inode_t` |
| MM-06 | `offset != 0` | offset 必须页对齐；`host_off = offset`；映射内容 == `pread(offset)` | `private_file_t::source_off` / `inode_t::host_off` |
| MM-07 | 非页对齐文件最后部分页 | 最后一页内 `[i_size, align_up(i_size))` 读必须为 0；`range_page_ok` 允许窗口覆盖该页；不可泄漏尾后字节 | `inode_t` + tmpfs 页尾零化 |
| MM-08 | 稀疏文件 / 大文件只 touch 少量页 | mmap 后 PTE/chunk 全空；首次访问 #PF 懒分配零页；`nr_pages` 只增 touch 页；触达 `max_pages` 上限则失败且不污染树、不半分配 | `tmpfs_page_miss_alloc` + H-3 |
| MM-09 | 映射超过文件最后页 / 空文件 / `offset >= i_size` | **允许映射超过文件最后页**（Linux 虚拟映射行为，D7）：`mmap` 成功返回 VMA，不预建 PTE/chunk；最后部分页内 `[i_size, page_end)` 尾零合法；访问到 `page_off >= i_size` 的不存在文件页 → `#PF` 失败走现有 `ummu_fault_kill_current` 杀当前进程（SIGBUS 下位替代，无信号投递） | `range_page_ok` 不按 `i_size` 截断窗口；`inode_t` 的 `chunk_load_or_found` 仍以 `off >= i_size` 拒绝 → #PF kill；`private_file_t` 对用户文件映射需同样在越过有效文件页时报错杀进程（与 ELF BSS 零填充区分） |
| MM-10 | `MAP_SHARED\|MAP_ANONYMOUS` | 0.2.2 继续 `-EOPNOTSUPP` | — |
| MM-11 | `MAP_FIXED` / `MAP_FIXED_NOREPLACE` / 其它 flags | 0.2.2 仍 `-EOPNOTSUPP`（`MAP_FIXED`）/ 未知位 `-EINVAL`；`addr` 只作页对齐提示；`MAP_FIXED_NOREPLACE` 等未实现位按未知/不支持明确拒绝 | `mmap_check` |
| MM-12 | `fd` 类型与打开模式 | 仅普通 REG 文件可 file-backed mmap；目录/设备/特殊 inode 返回明确负 errno（目录 `-EINVAL`/设备 `-ENODEV`/坏 fd `-EBADF`）；`PROT_READ` 需读模式、`MAP_SHARED + PROT_WRITE` 需写模式，否则 `-EACCES`（按 Linux 访问模式规则，不涉及 uid/gid 权限补课） | VFS fd/file |
| MM-13 | `PROT_NONE / PROT_EXEC / W+X` | 延续 v0.0.2 prot 位白名单（仅 R/W/X 位，未知位 `-EINVAL`，允许 W+X；本轮不做 W^X 强制）；ELF `PT_LOAD` 行为不变 | `pgaccess` / PTE |
| MM-14 | 参数边界 | `length==0` → `-EINVAL`；`length`/`offset+length` 溢出或越用户低半区/无 VA 空洞 → `-ENOMEM`；offset 非页对齐 → `-EINVAL`；`fd==-1` 且非 anon → `-EBADF` | `mmap_check` / VA 分配 |

### 3.2 映射生命周期 / 失效 / 一致性矩阵

| ID | 操作 / 场景 | 目标语义 | 备注 |
|---|---|---|---|
| LF-01 | `munmap` 整段文件映射 | 撤全部 PTE + 失效 TLB；解绑 binding；`inode_t` 页缓存 chunk 保留（共享缓存）；`private_file_t` 私有 chunk 回收；`map_count` 精确扣减；移除 interval | 通用清 PTE 路径覆盖所有 klass |
| LF-02 | 部分 `munmap`（文件映射中间挖洞） | 按页切 interval/binding；被删 PTE 撤除 + TLB；保留段 `host_off` 随切分正确偏移；`inode_t` 共享缓存 chunk 保留、`private_file_t` 空洞处私有 chunk 在撤 PTE 后回收（或按现有 sweep 可行性收口） | 需改 `unmap_interval_ptes` 与 sweep 的 non-ANON 分支 |
| LF-03 | 同一文件多个 VA 同时映射 | 共享映射同一文件页指向同一 host chunk（未 touch 前不建）；一处写另一处可见；unmap 一处只清该 VMA 的 PTE，另一处仍有效；`map_count` 等于实际 PTE 数 | `vfs_0_2_draft` 0.2.2 判据「多映射 unmap 正确」 |
| LF-04 | 多进程/多线程跨 AS 映射同一 inode | 0.2.2 至少验收单地址空间多 VMA；结构上用 `owner_interval->owner_slot->address_space` 可反查其他 AS；若验收纳入跨 AS，统一走现有 AS 锁 + `invlpg`（当前 AS）/INVPCID type 3（非当前 AS）路径，不新造额外锁 | 先保证生命周期正确；跨 AS 的完整 IPI shootdown 沿用当前内存子系统既有口径 |
| LF-05 | `truncate` 缩小 | 顺序固定：先改 `i_size=new_size` → 反查 host 的所有 binding → 对 `>= align_up(new_size)` 的页清 PTE + 失效 TLB → 最后 `release_all_ge` 归还帧；最后部分页 `[new_size, page_end)` 清零；旧映射访问被截页失败（#PF 走现有 kill 口径） | D2；顺序不可颠倒 |
| LF-06 | `truncate` 缩小后仍映射的保留页 | `[0,new_size)` 仍可读写；最后部分页保留映射但页尾为 0；已被撤 PTE 的越界页再次访问按 #PF 错误/杀进程处理，不得读到旧帧 | D2 |
| LF-07 | `truncate` 后帧复用安全 | 验收需证明旧 VA 在物理帧被复用到别处之后**不会**读到新帧内容（先撤 PTE/TLB 后 free） | D2 的核心验收 |
| LF-08 | `fallocate(PUNCH_HOLE\|KEEP_SIZE)` | 遵守 Linux：释放整页 + 零化边缘；**释放前先清映射 PTE/TLB**；`i_size` 不变；之后映射与 `pread` 都读 0 | D3；同序于 D2 |
| LF-09 | `fallocate(0)` / `KEEP_SIZE` | 真实分配缺失页清零 + `max_pages` 计费；`ENOSPC` 写前判定；已驻留页复用、不重复计费 | D3 / H-3 |
| LF-10 | `close(fd)` 后映射仍存活 | binding 持 `host.refcount`（Inode）或 `private_file_t` 持源 inode 引用，映射不随 fd close 失效；`munmap`/teardown 后 inode 才可销毁 | D8 / H-5 |
| LF-11 | `unlink` 已映射文件 + close | `i_nlink=0` 后由 host.refcount/映射引用保活；仍可读写映射；last munmap/teardown 后释放 chunk/inode，无泄漏 | H-5 生命周期 |
| LF-12 | 进程退出收尸 | generic `unmap_interval_pages` 对文件宿主同样撤 PTE/解绑/释放私有页/还 inode 引用；无泄漏 | 现有 teardown + map_count 修复 |
| LF-13 | rmap 与 `map_count` | 基于 `host.rmap` binding 几何 + `content_tree.pages` 现有结构反查；`ummu_chunk_put` 累加、unmap/truncate/sweep/teardown 对应扣减；不新建 per-page 对象模型 | D6；实现细节见 §5 |
| LF-14 | `mprotect` 文件背衬 | 本轮纳入（D8）：放开 `mprotect` 文件背衬；复用 `protect_low_half_range` 只改 PTE prot + 既有 interval split；对 private/shared 均可改权限；失败保持元数据不变 | D8 |
| LF-15 | `read/write/pread/pwrite` 与 mmap 一致 | `MAP_SHARED` 与 `read/write` 同一 `content_tree` 页；`MAP_PRIVATE` 与源 read 隔离；`write` 截断/扩展与映射按 VFS `i_rwsem` 串行；`O_APPEND` 不影响 mmap | — |

### 3.3 系统调用 / ABI 面矩阵

| 调用 | 0.2.2 目标面 | 当前状态 | 备注 |
|---|---|---|---|
| `mmap`(nr=9, class 1 SHADOW) | 扩展 file-backed（先 `MAP_PRIVATE` 后 `MAP_SHARED`）；anon 路径保持 | 仅 anon private；file/shared/fixed 拒绝 | D1/D4 |
| `munmap`(nr=11, class 1 SHADOW) | 文件背衬整段与部分 unmap；通用清 PTE + TLB + map_count 扣减 | 文件背衬整笔 `-EINVAL`；PTE 清理跳过非 ANON | LF-01/02 |
| `mprotect`(nr=10, class 1 SHADOW) | 开放文件背衬（D8，同 LF-14） | 文件背衬整笔 `-EINVAL` | D8 |
| `truncate`(76) / `ftruncate`(77) / `fallocate`(285) | 保持现有 VFS 语义 + 新增映射失效前置 | 已接线；无 PTE 失效 | D2/D3 |
| `read/write/pread/pwrite/lseek/fstat` | 与 mmap 同页缓存或隔离，回归不退化 | 已接线 | LF-15 |
| `close`(3) / `unlink`(87) | 映射生命周期解耦（引用保活） | 已有 fd/inode 生命周期 | LF-10/11 |
| `msync`(26) | **不在 0.2.2** | 未接入 | D5：完全不考虑，不占本版 ABI 面 |

---

## 4. 验收测试规划

> 原则：**唯一抓页路径**（缺页走 `chunk_load_or_found`，不出现第二套抓页逻辑）；
> mmap 只建 binding 不预填 PTE/chunk；未实现/移出的能力不写“通过”。

### 4.1 门禁（每跳）

| 门禁 | 判据 |
|---|---|
| `make -C tests/host run_abi_layout` / `run_vfs_host` / `run_tmpfs_host` | 全绿；新增 `range_page_ok`、truncate/punch 失效调用顺序（stub 计数）、map_count 加减对称断言 |
| `scripts/build_image.sh` | EXIT=0，零新警告（g++；`build/kernel/` + `out/human/`） |
| `dev_tools/fpu-vector-check/check.sh` | 命中 0 条 |
| TCG `dev_tools/tcg-trace/tcg-trace.sh --stop-on '##KSH_READY##'` | 末行 `RESULT=KSHELL` 且 `REASON=MATCH` |
| SCRIPT `dev_tools/kshell-ci/run-script.sh` | `##SCRIPT_DONE##`、`status=OK`、`failed=0/unknown=0/parse_err=0`、无 PANIC |
| 既有回归 | `user_0_0_0`、`vfs_ns_smoke`（S1–S4）、`vfs_smoke`、`tmpfs_smoke`、`ufaultin`、`ucompat`/`ucongruent` 不退化 |
| SPDB `.tmt` 10 套 | 全 `RESULT=PASS failed=0`（若动到 truncate/fallocate 内核面必须重跑） |

### 4.2 用户态验收程序规划

建议一个 0.2.2 mmap 专测程序（名字待定，如 `/tests/ummap_file`；也可在 `uvfs_ns` 追加
S5 段，矩阵不变）。只依赖已有 syscall shim，不引 libc/STL；失败 `exit(5)` +
`UMMAP_FAIL <stage>`，全过 `UMMAP_ALL_OK` + `exit(0)`。

#### 分组 A：`MAP_PRIVATE`（先做，D4 第一刀）

| ID | 步骤 | 通过判据 |
|---|---|---|
| T-MM-02 | 建文件写 payload → `mmap(MAP_PRIVATE, PROT_READ)` → 读映射 → `munmap` | 读到相同内容；页对齐返回；munmap 成功 |
| T-MM-03 | `MAP_PRIVATE, PROT_READ\|PROT_WRITE` 后写映射 | 映射读回私改值；`pread(fd)` 原值不变；源页缓存未被改 |
| T-MM-06 | `offset=4096` 映射第二页 | 内容 == `pread(4096)`；不与第一页混 |
| T-MM-07 | 文件 100 字节，映射 4096 字节 | `[0,100)` 一致；`[100,4096)` 逐字节全 0 |
| T-MM-08 | 稀疏大文件只 touch 少量页；另做 max_pages 边界失败 | `nr_pages` 只按 touch 增长；超限缺页失败、不污染树、不半分配、不 panic |
| T-MM-14 | 参数/边界负例（length=0、溢出、非对齐 offset、坏 fd、目录 fd、未支持 flags、只读/只写模式不匹配） | 返回约定负 errno，不崩、不泄漏 |

#### 分组 B：`MAP_SHARED`（后做，D4 第二刀）

| ID | 步骤 | 通过判据 |
|---|---|---|
| T-MM-04 | `write(fd)` → `mmap(MAP_SHARED, PROT_READ)`；再 `write(fd)` 改已映射页 | 初始读到内容；修改后映射读到新值 |
| T-MM-05 | `mmap(MAP_SHARED, PROT_READ\|PROT_WRITE)` 写映射 → `pread` 与另一 `MAP_SHARED` 读回 | 两路都看到新值；映射写不扩展 `i_size` |
| T-MM-15 | `mprotect` 文件背衬（D8） | 权限变更生效，失败不改半截元数据 |
| T-MM-09 | 映射超过最后文件页 / 空文件 / `offset >= i_size`（D7） | `mmap` 成功返回页对齐 VA；最后部分页尾零可读；**访问 `page_off >= i_size` 的不存在文件页时进程被 #PF 杀头**（独立 SCRIPT/harness 条目判被 kill，不接受读到零页）；空文件/offset>=i_size 同理 |

#### 分组 C：失效 / rmap / 生命周期

| ID | 步骤 | 通过判据 |
|---|---|---|
| T-MM-10 | 多页文件 + 映射读写 → `truncate` 缩小到第 1 页内 → ①读保留页 ②访问被截页 ③分配/写脏新文件迫使物理帧复用后访问旧 VA | ①正常/尾零；②访问失败（按 0.2.x kill 口径）；③**绝不读到复用帧的新内容**，证明先撤 PTE/TLB 再 free |
| T-MM-11 | 映射已驻留页后 `fallocate(PUNCH_HOLE\|KEEP_SIZE)` 整页范围 | 映射与 `pread` 都读 0；`i_size` 不变；无 UAF；`nr_pages` 回落 |
| T-MM-12 | 整段 `munmap` / 部分挖洞 / 同文件两 VA 多映射 | 删除范围不再可读；保留范围仍可读写；`map_count`/帧/host 引用无泄漏 |
| T-MM-13 | 映射后 `close(fd)`；映射后 `unlink` 再 `close`；继续读映射；再 `munmap`/退出 | 映射期间数据正确；fd close 不解除映射；结束后 `nr_pages`/host 引用归零、无泄漏 |
| T-MM-16 | 宿主单测：`range_page_ok` 边界；`tmpfs_truncate`/`punch_hole` 先失效后 release 的顺序；`map_count` 对称；`release`/teardown 无帧泄漏 | `run_tmpfs_host` / `run_vfs_host` 全绿 |

#### 分组 D：回归

| ID | 检查 |
|---|---|
| T-REG-01 | `uexec` ELF：只读段共享 Inode 页缓存；尾碎屑页 `private_file_t` 零填充；RW 段私有写不回源；`ucompat`/`ucongruent` 不崩 |
| T-REG-02 | 匿名 mmap / mprotect / 部分 munmap / brk / #PF 回归（`uhello`/`umem`/`ufaultin` 等） |
| T-REG-03 | `vfs_ns_smoke` S1–S4、`vfs_smoke`、`tmpfs_smoke`、SPDB `.tmt` 10 套全绿 |
| T-REG-04 | `process_teardown` 文件背衬 interval 撤 PTE / 私有页释放无泄漏（日志/计数 + host 测试） |

---

## 5. 未定义点的收口方式（设计方不再逐条回答的工程项）

> 状态：
> - **§5.1 的四条方向（D1–D4）已由设计方回答**（见 §2），不再列为待答；
> - **原 §5.2 的绝大多数工程项设计方不打算回答**：不再阻塞在“等拍板”上，由实现规划
>   按**当前内核事实 + Linux ABI 行为对齐**自行收口，并在实现时写进 draft/commit；
>   真正可能改变外部行为、需要再请示的仅在 §5.3 保留。
> - **msync / swap 已由 D5 定边界**，从待定义清单删除。

### 5.1 已由设计方回答（不再重问）

- D1 `range_page_ok`：更宽松页粒度回调（只解决 mmap 尾页整页绑定时的 `ummu_bind` 拒绝）。
- D2 `truncate` 缩小：先 `i_size` → rmap 反查 binding → 改/撤 PTE → 失效 TLB → 最后释放 chunk 帧。
- D3 `fallocate`：遵守 Linux 惯例，真实分配资源；PUNCH_HOLE 释放前同样先失效映射。
- D4 先 `MAP_PRIVATE`（`private_file_t`）后 `MAP_SHARED`（`Inode`）。

### 5.2 设计方不逐条回答 → AI 按当前内核事实自行收口（默认方案）

| # | 工程项 | 默认收口（实现规划基准） |
|---|---|---|
| R-01 | `range_page_ok` 细语义（U-01 剩余子点，结合 D7） | 仅 inode host 提供；`ummu_bind` 先 `range_ok` 后 `range_page_ok` 回退；要求 `off` 页对齐（bind 本身已要求）、`off+len` 无溢出；**不按 `i_size` 截断窗口**（D7：空文件/超过最后页也允许映射，越 EOF 页由缺页失败杀进程）；`private_file_t` 不提供；不改变 `ummu_interval_split` 的既有几何（split 只切已合法窗口） |
| R-02 | EOF / 最后页 / 越界（D7 落地） | **`mmap` 允许映射超过文件最后页**：`range_page_ok` 对 inode host 只校验页对齐/溢出（不按 `i_size` 截断）；`mmap` 阶段不预建 PTE/chunk；最后部分页合法且 `[i_size, page_end)` 尾零；访问 `page_off >= i_size` 页时 `chunk_load_or_found` 返回错误（Inode：`off >= i_size`；private_file：用户文件映射需在有效文件页之外返回错误）→ 既有 `ummu_fault_default` → `ummu_fault_kill_current` 杀进程（SIGBUS 下位替代）；`MAP_SHARED` 映射内写不扩展 `i_size`；`truncate` 后旧映射访问越 EOF 页同样 #PF 失败杀进程；**注意**：`private_file_t` 现有 `file_bytes` 之外返回零页是 ELF PT_LOAD 的 BSS/尾零语义，用户文件 `MAP_PRIVATE` 越 EOF 必须与其区分（例如宿主带显式标志/上限，由实现方案定），不能在用户越 EOF 时静默给零页；`private_file_t` 源 truncate 对已播种私有页不反查（无 source→private 反查链，不回写、不 UAF；记版本边界） |
| R-03 | mmap flags / fd / 权限（U-08） | 沿用 §3.1 MM-11/12/13/14 默认：仅 REG；`MAP_FIXED` 本轮仍 `-EOPNOTSUPP`；未知 flags `-EINVAL`；按 Linux 访问模式检查 `PROT_READ`/`MAP_SHARED+PROT_WRITE` 与 fd 打开模式，不涉及 uid/gid 权限补课；`PROT` 位白名单沿用 v0.0.2 |
| R-04 | rmap 形态（U-05，基于当前事实，不建对象页模型） | 直接用现有 `host.rmap` 侵入链表（binding 级反查）+ `binding_t.host_off/vbase/bytes` + `content_tree.pages`（chunk 树/`real_address`）实现按 host 偏移范围的 PTE 撤销；不引入 per-page `vm_mapping` 树/旧对象层；需要找 AS 时用 `owner_interval->owner_slot->address_space` |
| R-05 | `chunk.map_count` 记账 | 保持字段现有语义（当前 PTE 数）：`ummu_chunk_put` 累加保持；新增统一“撤 PTE 计数”出口（`AddressSpace` 清表/反查路径返回实际清掉的 PTE 数），在 munmap / truncate / punch / teardown 中精确扣减；`ummu_interval_split` 不改变现有 PTE 数；验收要求 map_count 对称归零 |
| R-06 | 锁序 / 并发（U-13，按 LockDiscipline 扩展） | 所有 VFS 数据面仍守 `i_rwsem`（truncate/fallocate write 独占）；映射失效路径：`i_rwsem` 持有下，持 `host.lock` 收集 binding 快照 → 放 `host.lock` → 对 AS 调 `disable/protect/清表`（AS 叶锁，不嵌套 `vm.lock`/`host.lock`）→ 失效 TLB → 最后回到 `host.lock` 摘 chunk/锁外 free；不持 `host.lock` 睡眠/分配/调 AS；新增边写进 `Docs/LockDiscipline.md`（同 commit）。并发 `munmap` 的极端竞争按现有单用户线程模型 + AS 对象存活边界处理，不引入新全局锁 |
| R-07 | 跨 AS TLB（U-10） | 0.2.2 验收先覆盖单地址空间多 VMA；结构上通过 `owner_slot->address_space` 反查所有 AS。TLB 失效：当前 AS 逐页 `invlpg`；非当前 AS 复用现有 `protect_low_half_range` 的 INVPCID type 3 all-context 口径（不新造 IPI/RPC）；若后续加入多 AS 压测再升级 shootdown |
| R-08 | `munmap`/sweep/`mprotect` 范围（U-07） | `munmap` 必须支持文件背衬整段/部分；`unmap_interval_ptes` 改为按 `content_host_tree()` 遍历所有 klass 撤 PTE；sweep：inode 共享页缓存 chunk 保留（只扣 map_count，不当作 orphan），private_file 空洞 orphan 在撤 PTE 后回收；`mprotect` 按 D8 纳入文件背衬（复用 `protect_low_half_range` 改 PTE prot + 既有 interval split），失败不半改元数据 |
| R-09 | 状态位 / `content_host_ops` / KURD（U-12） | 0.2.2 不添加 `DIRTY/WRITEBACK/REFCOUNT` 等无消费者字段，不添加 `evict/sync` 空桩；`content_host_ops` 仅按 D1 增 `range_page_ok`；失败返回沿用现有 errno/KURD 测试期口径（`TODO(0.2 收尾 KURD 统一编排清算)`），不自造新拓扑；`truncate` 失效失败时不得“先 free 后报错”，报告错误并保持安全顺序（实现时定最小回滚） |
| R-10 | 测试编排/观测（U-15） | 负例（访问被截页被杀）放独立 SCRIPT 条目/harness 判 exit；UAF 证明用“截断后复用/写脏物理帧再访问旧 VA，断言读不到新内容”；`nr_pages`/帧泄漏沿用现有 statfs/宿主计数；测试程序名与是否并入 `uvfs_ns` 在实现前按现有 `uexec` 布局二选一，不新增生产观测字段 |

### 5.3 已由本轮新增拍板关闭的选项

- `mprotect` 文件背衬：**纳入 0.2.2**（D8，已答）。
- 映射超过文件最后页：**允许映射，访问越过 EOF 页杀进程**（D7，已答；`ummu_fault_default` →
  `ummu_fault_kill_current` / `user_fault_kill_from_uctx` 作为 SIGBUS 下位替代，与 `exit_group`
  共享组终止核心；不引入信号投递）。

仅剩实现期文档同步清单（实现时同 commit 处理，无需设计方回答）：
`vfs_0_2_draft.md` 判绿记录、`uabi_versioning_draft.md`（仅 mmap 行为记录；msync 保持移出）、
`LockDiscipline.md`（rmap/AS 失效锁边）、`uelf_three_host_lazy_load_draft.md`（range_page_ok/边界）、
`mmap_munmap_exit_v0.0.0_draft.md`（file-backed 扩展边界）、`KERNEL_REFERENCE.md` 索引（若涉及）。

### 5.4 第一阶段实现收口记录（2026-12-15，draft 同步）

> 对应 §6 第 2 步：宿主契约 + 失效基础，**不接 syscall 的 file-backed mmap**。

- **R-01 `range_page_ok`**：`content_host_ops` 末尾新增可选
  `bool (*range_page_ok)(content_host_t*, uint64_t off, uint64_t len)`；
  `pure_mem_t` / `private_file_t` 显式置空；仅 `inode_t` 实现（只查 `off` 4K
  对齐与 `off+len` 无溢出，不按 `i_size` 截断）。`ummu_bind` 先走 `range_ok`，
  失败后再试 `range_page_ok`，均失败仍返回原 `OUT_OF_RANGE` KURD。
- **R-02 private_file 模式**：新增显式 `private_file_mode_t`
  `{ PRIVATE_FILE_ELF_TAIL = 0, PRIVATE_FILE_USER_MAP = 1 }`；工厂
  `vfs_private_file_create(src, source_off, file_bytes, window_bytes, mode, kurd)`
  所有调用点显式传 mode（ELF loader 传 `ELF_TAIL` 保持既有 BSS 尾零语义）。
  `USER_MAP` 下 `chunk_load_or_found` 对 `off >= align_up(file_bytes)` 的整页
  返回错误（`PAGE_BAD_OFFSET`），最后部分页 `[file_bytes, page_end)` 仍零
  填充合法；窗口边界仍由 `range_ok(window_size)` 校验。
- **R-05 map_count**：`chunk.h` 提供对称 `chunk_map_count_add / _sub`；
  `AddressSpace::disable_low_half_vm_interval` 增加可选 `vm_unmap_stats_t*`
  （`pte_cleared` = 实际清掉的 present 4K PTE 数，大页按覆盖页数折算），
  默认参数保持旧调用点语义；`ummu_chunk_put` 用 add；munmap/teardown/
  truncate/punch/rmap 失效统一用 `ummu_interval_unmap_range` /
  `ummu_host_unmap_range` 按 `pte_cleared` 扣 `map_count`；orphan sweep 额外
  跳过 `map_count != 0` 的页。`ummu_interval_split` 不改变 map_count。
- **R-06/R-07 失效反查 API**：
  - `ummu_interval_unmap_range(as, iv, va_from, va_to, ummu_unmap_result*)`：
    按 interval binding/host chunk 几何清 PTE、扣 map_count、失效 TLB；供
    `syscall.cpp::unmap_interval_ptes` 与 `process_teardown.cpp::
    unmap_interval_pages` 共用（teardown 路径补上 TLB 失效）。
  - `ummu_host_unmap_range(host, host_off_start, host_off_end,
    ummu_unmap_result*)`：`i_rwsem` 持有下持 `host.lock` 只拷 binding/chunk
    值快照（不调 AS、不分配），放锁后按页对齐求交逐项清 PTE + TLB，回
    `host.lock` 按实际 `pte_cleared` 扣 `map_count`；`host_off_end == UINT64_MAX`
    表示无上界；快照不保留 `binding_t*`，生命周期边界为 0.2.2 单用户线程 +
    `i_rwsem` 写独占。
  - TLB 失效统一走新 `AddressSpace::invalidate_low_half_range`：当前 AS 逐页
    `invlpg` / 非当前 AS `INVPCID type 3`（与 `protect_low_half_range` 同
    口径，无新 IPI/RPC）。
- **D2/D3 truncate / punch 顺序**：`tmpfs_truncate` 缩小改为
  `i_size=new_size` → `ummu_host_unmap_range(keep_end, UINT64_MAX)` → 成功才
  `release_all_ge(keep_end)` → 尾页零化；清表失败返回 `-EIO` 且**不释放帧**
  （i_size 已生效，越界页由缺页拒绝）。`punch_hole` 在 `release_range` 前先
  对 `[first_full, last_full_end)` 做同款失效（失败同样不释放）；边缘零化与
  `fallocate(0)/KEEP_SIZE` 真分配语义保持不变。
- **测试**：`run_tmpfs_host` 增加 `range_page_ok` 边界、`private_file`
  ELF/USER_MAP 越 EOF/空文件行为、truncate/punch「先失效后 release」hook
  顺序、map_count 映射/失效对称、interval 统一出口（teardown 计数）与
  `ummu_bind` 回退用例；宿主桩用假 `AddressSpace` 模拟 PTE 表并统计
  `pte_new/pte_cleared/disable/invalidate` 调用。

### 5.5 第二阶段实现收口记录（2026-12-15，draft 同步）

> 对应 §6 第 3 步：**syscall 接入文件背衬 MAP_PRIVATE + munmap/mprotect 文件背衬
> 通用化 + sweep 收口 + 用户态分组 A/C 验收**。本阶段**不实现 MAP_SHARED 文件
> 背衬**（仍 -EOPNOTSUPP），`msync` 保持移出（无常量/shim/分派）。

- **mmap 校验与顺序（D4 第一刀 / MM-11/12/13/14）**：纯参数/文件模式校验抽到
  `src/include/user/mmap_validate.h`（宿主可测），`syscall.cpp::mmap_check` 只做
  pgaccess 映射与日志；顺序固定为：
  1. `length==0 → -EINVAL`；`length`/页数溢出 → `-ENOMEM`；
  2. `prot` 白名单仅 R/W/X（未知位 `-EINVAL`，允许 W+X）；
  3. `flags` 白名单仅 SHARED/PRIVATE/FIXED/ANONYMOUS（未知位 `-EINVAL`）；
  4. PRIVATE/SHARED 必须恰好一个（同时有/都没有 `-EINVAL`）；
  5. `offset` 非页对齐 → `-EINVAL`；
  6. `fd` 基础校验：anon 必须 `fd==-1 && offset==0`（否则 `-EINVAL`）；
     file 的 fd 必须可表达为非负 int（`-1`/负值/越界 → `-EBADF`）；
  7. `MAP_FIXED → -EOPNOTSUPP`；`MAP_SHARED`（anon 或文件）→ `-EOPNOTSUPP`；
  8. `addr` hint 非页对齐 → `-EINVAL`，越用户低半区 / 长度跨界 → `-ENOMEM`。
  随后文件路径在 `do_mmap` 里经 `vfs_fd_get` 取临时 `file_t` 引用（坏 fd /
  表项不存在 → `-EBADF`；锁纪律见下），用 `usys_mmap::check_file` 判：
  `SPARROW_S_ISREG(i_mode)` 才允许；目录 → `-EINVAL`；设备/其他特殊 → `-ENODEV`；
  `PROT_READ` 需 fd 可读（`O_RDONLY`/`O_RDWR`），否则 `-EACCES`；
  `MAP_SHARED+PROT_WRITE` 需 fd 可写（本阶段 shared 已先拒，规则写全供下一阶段用），
  否则 `-EACCES`；`MAP_PRIVATE+PROT_WRITE` 按 Linux **不要求** fd 可写（写只进
  私有副本）。不涉及 uid/gid 权限补课。
  **mmap 进 SHADOW_TABLE**：文件背衬要取 `process::fd_lock`（`kmutex`，可睡眠），
  不能在旧 IF=0 直通路径跑，故 `mmap` 与既有 VFS 调用一样走 priv shadow（IF=1）；
  `vfs_fd_get` 内部拿放 `fd_lock` 后即返回，随后才取 `i_lock` 建 private host，
  不新增嵌套锁边。临时 file 引用跨 `mmap_reserve_va/mmap_install` 持有，
  `private_file_create` 自取 inode 引用后才 `vfs_file_put`。
- **mmap 安装与回滚（RR-02/D7）**：文件 `MAP_PRIVATE` 按
  `source_off=offset`、`file_bytes=min(bytes, max(0, i_size-offset))`（`i_lock`
  快照）、`window_bytes=bytes`、`host_off=0` 建 `private_file_t`
  （`PRIVATE_FILE_USER_MAP`），只建 interval + binding，不预建 PTE/chunk，
  `fault=ummu_fault_default`；失败路径先 interval teardown/erase，再
  `ummu_host_put` 放弃创建引用（工厂自身失败已回滚 inode ref）。
  `vfs_private_file_create` 放宽 `USER_MAP && file_bytes==0`：允许 `source_off >
  src_size`（空文件 / `offset>=i_size` 映射），仍校验 4K 对齐/窗口/无溢出；
  `ELF_TAIL` 与 `file_bytes>0` 的既有 `source_off+file_bytes <= i_size` 约束不变。
  `private_file::chunk_load_or_found` 的 USER_MAP 模式保留「已驻留私有页走快路径、
  不做 source→private 反查/失效」的 R-02 版本边界；**未驻留页**缺页时按
  `min(mmap 时 file_bytes 快照, max(0, 当前 i_size - source_off))` 判定越 EOF：
  整页越 EOF → `PAGE_BAD_OFFSET` 错误 KURD → 既有 `ummu_fault_default` →
  `ummu_fault_kill_current`（SIGBUS 下位替代）；最后部分页 `[seed, page_end)` 零填充。
  因此源 truncate 后：已播种页/PTE 保留旧私有内容（版本边界），未播种的被截页
  访问走 #PF kill。
- **munmap 文件背衬通用化（LF-01/02）**：`do_munmap` 去掉第一遍的
  `host_is_file_backed` 整笔 `-EINVAL` 拒绝（仅保留段数预检）；整段/部分挖洞
  都走 `ummu_interval_split`（binding 跨切点时右半 `host_off` 平移、rmap 双归属、
  host refcount 对称）→ `unmap_interval_ptes`（`ummu_interval_unmap_range`，
  全部 klass 按 host 树 chunk 几何清 PTE + TLB 失效 + 精确扣 `map_count`）→
  erase + `ummu_interval_teardown_sweep`。
- **sweep 收口（R-08）**：`ummu_proxy_sweep_holes` 不再只服务 ANON：
  · `CONTENT_INODE`：共享页缓存，**直接返回、不释放任何 chunk**；
  · `CONTENT_PRIVATE_FILE`：允许回收不再被任何 binding 覆盖且
    `pin_count==0 && map_count==0` 的私有 chunk：锁内摘链，锁外统一
    `retire_chunk`（仅 RESIDENT 帧 `FreePagesAllocator::free`，不把非驻留槽编码
    当帧 free），**不产生 tmpfs 计费动作、不回扣 anon obs**；
  · `CONTENT_ANON`：保持帧 free + delete + `obs_anon_free`。
  `ummu_interval_teardown_sweep` 仍在 unbind 前快照 survivor（按 host 归并绑定数、
  以 `refcount > bind_count` 判存活），部分 munmap 后存活 private_file host 的
  空洞 chunk 在 PTE 撤除后立即回收；整段 munmap 最后一个 unbind 触发
  `private_file_release`（私有 chunk 帧 + 源 inode 引用归还）。teardown 路径
  同样经 `ummu_interval_unmap_range` 清 PTE/TLB 后再 unbind/release。
- **mprotect 文件背衬（D8/LF-14）**：去掉 `host_is_file_backed` 整笔 `-EINVAL`
  拒绝，保留两遍式（第一遍整段覆盖性 + 段数预检；第二遍 split + 改
  `interval->prot` + 收集范围），PTE 刷新仍放 vm 锁外用
  `protect_low_half_range` 原位改权限；private/shared 均适用，失败不半改元数据。
  未驻留页将来 #PF 直接取新的 `interval->prot`。
- **TCG TLB 失效兜底（验收发现）**：第一阶段非当前 AS 的
  `invalidate_low_half_range` / `protect_low_half_range` 直接执行 `invpcid`；
  TCG `-cpu max` 未暴露 INVPCID 时 #UD → panic（旧 `vfs_ns_smoke` 也触发）。
  现按 CPUID.7.0:EBX[10] 能力门：有 INVPCID 用 type 3；无则关中断下清
  `CR4.PGE` 再恢复触发当前逻辑处理器整 TLB 刷新（语义等价单核 all-context）。
  不改锁序、不加新锁；单机多核跨 AS shootdown 仍沿用既有口径（R-07）。
- **测试**：
  - 宿主：`run_vfs_host` 新增 `mmap_validate`（flags/prot/offset/fd 顺序、
    文件 REG/DIR/CHR 与打开模式、MAP_PRIVATE 读只读 fd 允许写）；`run_tmpfs_host`
    新增 022 phase2（3 页 private host split host_off 0/4096/8192、mprotect fake
    PTE prot 只改中页、mid partial unmap + teardown_sweep 回收孤儿帧且保留左右
    chunk、inode sweep 不丢页缓存、USER_MAP `file_bytes=0 + source_off>i_size`
    允许/ELF 拒绝、源 truncate 后未驻留页越 EOF/保留页尾零）。
  - 用户态：新增 `userland/0.1/apps/{ummap_file,ummap_trunc_kill,ummap_eof_kill}`
    + `scripts/kshell/vfs_mmap_smoke.txt` + initramfs 配置；`ummap_file` 覆盖
    T-MM-02/03/06/07/10①/11/12/13/14 与 mprotect 文件背衬，全过打印
    `UMMAP_ALL_OK` + exit(0)，失败 `UMMAP_FAIL <stage>` + exit(5)；两个 kill 程序
    在独立 SCRIPT 条目判 `termination kind=fault vec=14(PF) status=142`。
    `run-script.sh` 默认只跑 `/scripts/smoke.txt`，本验收显式传
    `--script /scripts/vfs_mmap_smoke.txt`（脚本已随 initramfs 打包）。
  - 新 `umem` 回归：4c 文件背衬 mprotect 旧断言（必须 -EINVAL）随 D8 改为
    `mprotect(.text, P, R|X)==0`（保持可执行）；脚本注释同步。
  - T-MM-10② 的物理帧复用证明（LF-07）：共享映射路径尚未实现（本阶段仅 private），
    且 R-02 明确 private_file 源 truncate 不反查已播种私有页，故用户态复用场景
    留待 `MAP_SHARED` 阶段；宿主单测已锁 truncate/punch「先失效后 release」顺序。
  - T-MM-11 在 `MAP_PRIVATE` 下的适用变体：源页写驻留后映射未 touch，punch 后
    源页释放（`nr_pages` 回落）、pread 与首次缺页映射都读 0；已播种私有页不随
    源 punch 改变（与源 truncate 同一版本边界）。

### 5.6 第三阶段/第四阶段实现收口记录（2026-12-15，draft 同步）

> 对应 §6 第 3 步后半收口 + 第 4 步（文件背衬 **MAP_SHARED** 绑 inode 页缓存）
> 与第 5 步初的文档判绿记录。**仍不实现 msync / swap / chunk 状态位 / bdev /
> fork COW / 新结构体**；`msync` 继续不在 0.2.2。

- **mmap 校验（D4 第二刀 / MM-04/05/10/12/14）**：
  - `mmap_validate.h` 的 `plan` 新增 `bool shared`；`validate_args` 放行文件
    `MAP_SHARED`（`want_shared && is_anon` 仍 `-EOPNOTSUPP`；`MAP_SHARED|MAP_ANONYMOUS`
    仍拒绝），`MAP_FIXED` 仍 `-EOPNOTSUPP`，其余 flags/prot/offset/fd 顺序与
    second-stage 相同；
  - `check_file` 的 `MAP_SHARED+PROT_WRITE` 需 fd 写模式规则本阶段真正生效
    （`O_RDONLY + MAP_SHARED + PROT_WRITE` → `-EACCES`；`PROT_READ` 仍需读模式；
    `MAP_PRIVATE+PROT_WRITE` 仍不要求 fd 可写）。
- **mmap 安装与引用归属（D4 第二刀 / LF-10/11）**：
  - `syscall.cpp::mmap_install` 重构 host 创建引用归属：`anon`/文件 `MAP_PRIVATE`
    创建宿主（`refcount=1` 创建引用，`have_create_ref=true`），bind 成功后
    `ummu_host_put` 放弃创建引用，bind 失败也 put 回滚；
  - 文件 `MAP_SHARED` 直接绑 `&src_inode->host`（`host_off=offset`、
    `bytes=plan.bytes`、`vbase=vbase`），**不建 `private_file_t`、不造 zero host、
    也没有创建引用**；bind 的成功/失败路径都**绝不**调 `ummu_host_put`（否则会把
    唯一的绑定引用扣掉或触发 inode_host_release）；
  - 绑定只让 `host.refcount +1`（不额外 `vfs_inode_get`）；fd close/unlink 后映射
    存活依赖这一绑定引用，`munmap`/teardown 的最后一个 unbind 归零后经
    `inode_host_release → vfs_inode_try_destroy` 才销毁 inode（LF-10/11）；
  - `mmap` 仍只建 interval + binding，不预建 PTE/chunk；首触统一走
    `chunk_load_or_found`。
- **shared 语义与失效（D2/D3/D7 / LF-05..08/13..15）**：
  - 共享页缓存：`MAP_SHARED` 与 `read/write/pread/pwrite` 共用 `inode_t`
    `content_tree.pages` 同一 chunk；`write(fd)` 后映射可见，映射写后 pread /
    另一 shared 映射可见；`O_APPEND` 不参与 mmap 路径；
  - 越 EOF（D7）：`range_page_ok` 允许映射超过最后页/空文件/`offset>=i_size`；
    `inode_host_chunk_load_or_found` 的 `off >= i_size` 拒绝触发 #PF 失败 →
    `ummu_fault_kill_current`；最后部分页 `[i_size, page_end)` 尾零合法；
    shared 映射写只写页缓存（fault 仅 `off < i_size` 成功），**不扩展 `i_size`**；
  - 同一 inode 多个 VA/多 binding 共享 chunk；`chunk.map_count` 按实际 present
    PTE 数经 `ummu_chunk_map` 加、`ummu_interval_unmap_range` /
    `ummu_host_unmap_range` 按 `pte_cleared` 减；unmap 一处只撤该 VMA PTE；
  - `truncate` 缩小 / `punch_hole` 经 `ummu_host_unmap_range` 反查 inode host
    `rmap` 上的全部 shared binding：先撤 PTE + 失效 TLB + 扣 `map_count`，最后
    才 `release_all_ge`/`release_range` 归还帧（帧复用安全 LF-07）；之后访问被截
    页走 #PF kill，punch 后 `off < i_size` 的页重新缺页懒分配零页；
  - `CONTENT_INODE` 的 sweep 仍直接返回（共享页缓存不当 orphan 回收）；
    `CONTENT_PRIVATE_FILE` 的既有 sweep 与 R-02 版本边界（源 truncate 不反查已
    播种私有页）**保持不变**。
- **用户态验收（§4.2 分组 B + C + D）**：
  - `userland/0.1/apps/ummap_file` 在既有分组 A/C 上扩展 shared 非 kill 全项：
    T-MM-04/05/06/07/09(允许建 VMA)/11/12/13/15（private 原有项保留）；覆盖
    write(fd)→映射可见、映射写→pread/另一映射一致、映射写不扩展 i_size、offset
    映射、100B 尾零、空文件/offset>=i_size mmap 成功、PUNCH_HOLE 整页+边缘零化
    与 `nr_pages` 回落、整段/部分 unmap + 同文件两 VA 共享一致、close/unlink 后
    映射读写与 statfs 零泄漏、shared mprotect 生效/含洞失败不半改；T-MM-14 更新
    `MAP_SHARED` 文件允许、`MAP_SHARED|ANON` 仍 `-EOPNOTSUPP`、fd 模式负例；
  - 新增独立 kill 程序（每个独立 SCRIPT 条目判 `termination kind=fault
    vec=14(PF) status=142` + `reaped exit=142`）：
    · `ummap_shared_eof_kill`：100B 文件 shared 映射 8192，先验头/尾零，访问第 2 页
      → #PF kill；
    · `ummap_shared_offset_kill`：`offset=4096 >= i_size` shared 映射，访问首页
      → #PF kill（覆盖空文件/offset>=i_size 同一 `off>=i_size` 拒绝路径；空文件
      mmap 成功另由 `ummap_file` 覆盖）；
    · `ummap_shared_trunc_reuse_kill`（T-MM-10②③/LF-07）：shared 3 页触达 →
      `ftruncate(100)` → 保留页头/尾零正常 → 新建文件写 32 页 `0x5A` 迫使 FPA
      复用物理帧 → 访问旧 VA 第 2 页：若读到 `0x5A` 打印 `UMMAP_FAIL reuse_leak`，
      正确行为是被 #PF kill；
  - `scripts/kshell/vfs_mmap_smoke.txt` 扩充为 6 条 `uexec`（主通过 + private/
    shared kill 各条目）；`configs/initramfs_config.json` 与运行副本
    `var/initramfs_config.json` 同步新增 3 个程序；`userland/0.1/CMakeLists.txt`
    新增三个 target。
- **宿主单测（T-MM-16 扩展）**：
  - `run_vfs_host`：`mmap_validate` 放行文件 `MAP_SHARED` 并校验 `plan.shared`；
    shared anon 仍 `-EOPNOTSUPP`；shared file bad fd/未对齐 offset/fixed 负例；
  - `run_tmpfs_host` 新增 022 phase3（shared inode host）：同 inode 两个 interval/
    两 VA 绑同一 chunk（同指针、同内容）、两 binding 各映射同 chunk 时
    `map_count==2`；truncate 只撤/扣被截页 PTE（存活页双 PTE 保留）、punch 只撤
    被 punch 页在两条 binding 上的 PTE 并扣 `map_count`；逐 interval unmap 使
    `map_count` 精确归零；unbind 后 `host.refcount` 归零且 inode 由 file/i_count
    保活；空文件 shared binding 允许建立但缺页加载失败。

### 5.7 全量回归与判绿记录（2026-12-15，第四阶段收尾）

> 以下为实跑输出摘要（按实际执行记录；未跑项单列，不伪造）。

| 门禁 / 回归 | 命令 | 结果 |
|---|---|---|
| 宿主单测 | `make -C tests/host run_abi_layout run_vfs_host run_tmpfs_host` | 全绿：`abi_layout_test pass=178 fail=0`、`vfs_host_test pass=342 fail=0`、`tmpfs_host_test pass=3129 fail=0` |
| 构建 | `scripts/build_image.sh` | `EXIT=0`，零新警告；kernel/init/userland/initramfs 全产出 |
| FPU 扫描 | `dev_tools/fpu-vector-check/check.sh` | `无向量寄存器操作数…命中 0 条` |
| TCG 冒烟 | `dev_tools/tcg-trace/tcg-trace.sh --stop-on '##KSH_READY##'` | `RESULT=KSHELL REASON=MATCH` |
| 0.2.2 SCRIPT | `dev_tools/kshell-ci/run-script.sh --script /scripts/vfs_mmap_smoke.txt` | `status=OK cmds=6 failed=0 unknown=0 parse_err=0`；`ummap_file` exit=0 输出 `UMMAP_ALL_OK`；5 个 kill 条目全部 `kind=fault vec=14(PF) status=142` 且 `reaped exit=142`（含 `ummap_shared_trunc_reuse_kill` 未出现 `UMMAP_FAIL`） |
| VFS/内存回归 | SCRIPT `vfs_ns_smoke`、`vfs_smoke`、`tmpfs_smoke`、`ufaultin`、`user_0_0_6`、`user_0_0_0` | 全部 `##SCRIPT_DONE## status=OK failed=0 unknown=0 parse_err=0`；`ufaultin` exit=0、`uhello/umem` exit=7 |
| T-REG-01/02 | SCRIPT `user_0_0_4`（ucompat）、`user_0_0_5`（ucongruent） | 全部 `status=OK failed=0`，两进程均 exit=7 |
| SPDB `.tmt` 10 套 | 临时 QEMU SPDB frontend=2 + `tmpfs_test_spdb.py` 跑 `scripts/kshell/tmpfs/0.2.0/*.tmt` | 10/10 `RESULT=PASS failed=0`：basic(23)、churn(488)、cwd(50)、data(139)、errors(337)、getdents(37)、namespace(69)、path(50)、prune(44)、rename(102) passed；无 root/实机需求（QEMU socket 后端） |

- 未验证/边界：跨 AS 多进程同 inode MAP_SHARED 的 IPI shootdown 未做（R-07 沿用
  现有单核/当前 AS `invlpg` + 非当前 AS INVPCID/CR4.PGE 兜底口径）；真机/实网 SPDB
  iface 路径未跑（环境无特网卡/权限）；`msync` / swap / bdev / fork COW 按 §0.2
  边界不在本版。
- 保持 draft：本文件不升 spec；编译+测试+冷却后再按 HISTORIAN 讨论冻结。

---

### 5.8 MAP_PRIVATE 只读借用 / 写时 CoW / S4 收口现状（2026-12-15）

> 代码真值：`src/vfs/private_file.cpp`、`src/ummu/ummu.cpp`、`src/user/syscall.cpp`、
> `src/fs/tmpfs/pages.cpp`、`src/user/ummu_fault_default.cpp`、`src/user/user_mem.cpp`。
> 对应草案：`Docs/SparrowOS_user_call/mmap_premap_cow_draft.md`（仍为 draft，待冷却）。

| 切片 | 已落地行为 | 验收 |
|---|---|---|
| S1 `MAP_SHARED` 提前映射 | mmap bind 后扫描 inode 现成 RESIDENT chunk（不分配/不读盘）装 PTE，miss 走 #PF | 宿主 `run_premap_resident_host`；TCG `vfs_mmap_premap_smoke` |
| S2 inode→private_file 反指链 | `inode_t::i_private_files`（`i_lock` 保护）、`vfs_private_invalidate_borrowed_range` 快照 + `ummu_host_get` 保活；`host.refcount` 归零原子判定（S4 补：非 INODE 宿主拒绝 0→1 `get`） | 宿主 `run_inode_private_link_host` |
| S3a 只读借用罩 | 整页有效（`page_off+4096<=file_bytes` 且不越源 i_size）且源 RESIDENT order=0 时建 `BORROWED` alias（`borrow_count++`、PTE 强制 RO）；partial/BSS/ELF 尾页回退私有复制；源 truncate/punch/release 经 `filtered unmap(BORROWED)` 撤借用并保留 owned（D4） | 宿主 `run_s3a_borrow_host`；TCG `vfs_mmap_borrow_smoke` |
| S3b 写时 CoW | `chunk_cow_break`（锁外分配/复制、源临时 pin、`i_lock > source.host.lock > private.host.lock` 提交替换、竞争复用/回滚）；present 写 fault 放行 + `user_mem write_span` for_write 分派；旧 alias PTE disable→invalidate→enable 与 map_count 对称 | 宿主 `run_s3b_cow_host`；TCG `vfs_mmap_cow_smoke` |
| S4 mprotect/失效/并发/边界收口 | `do_mprotect` 私有转可写：vm 锁内 snapshot private bindings → 放锁后 `filtered unmap(BORROWED)` 清借用 PTE（保留 owned）→ 再 `protect_low_half_range`；filtered 失败段跳过 protect（不原地改 RW）。延迟退休：pinned BORROWED alias 摘除后保留 `borrow_count` 至末 pin 归零回调退休；release 遇 pinned orphan `release_pending` 延迟 finalize。`i_borrow_hold` 借闸串行 punch/truncate/release 与 alias 建立；punch 整段零化（pin 守卫暂留页也清零）可重试释放。owned RO→RW present 写 fault 补 TLB 失效且 map_count 不双计；多 PTE alias 删除前清干净；partial/ELF/100B 尾零与无泄漏全矩阵 | 宿主 `run_s4_closeout_host pass=485` + 既有 7 组；TCG `vfs_mmap_s4_smoke` + 既有 mmap/premap/borrow/cow smoke 全 `status=OK failed=0`（KVM 复验 s4 通过） |

**MP-01..MP-13 映射（draft §8.2）**：

- MP-01/02/03/04/05/06/07/08：分别由 `vfs_mmap_premap_smoke`、`vfs_mmap_smoke`、`vfs_mmap_borrow_smoke`、`vfs_mmap_cow_smoke`（含 `ummap_cow_trunc_kill` 的 `fault vec=14(PF) status=142`）覆盖；
- MP-09/MP-10/MP-11/MP-12 + partial 100B：由 `vfs_mmap_s4_smoke`（`ummap_s4_smoke` + `ummap_s4_exit`）覆盖；MP-12 同时在宿主/用户态 statfs 与 uexec reaped `fpa_pages` 观测；
- MP-13 多线程同借用页：宿主 `run_s4_closeout_host` 以 4 线程竞争 `chunk_cow_break` 验单 owned/单私有帧/borrow 对称；跨核 SMP 文件映射由既有 `mmap_mt_smoke` 覆盖（未在本跳重跑）。

**边界与未做**：`msync` / swap / evict 状态机仍属后续（S5/0.2.3）；`BORROWED` 延迟退休与 0.2.2 的 pin/borrow 口径已收口但未冷却升 spec；多绑定热路径极端交错未做长时 soak。

---

## 6. 建议推进顺序（先过规划，再谈实现）

1. 以本文件（D1–D8 + R-01..R-10）作为 0.2.2 规划基线；设计方审核通过后再进入实现。
2. 先落宿主契约与失效顺序（不接 syscall）：
   `range_page_ok` + inode host 边界；`tmpfs_truncate` / `punch_hole` 的
   “先 `i_size` → 反查 binding 清 PTE → 失效 TLB → 最后 release”；
   `chunk.map_count` 对称记账；宿主测试锁定顺序/边界/无泄漏。
3. 接 `MAP_PRIVATE` file-backed（D4 第一刀）：mmap_check/install 支持 fd+offset，
   绑 `private_file_t`；`munmap` 通用清 PTE + 部分 unmap/sweep；`mprotect` 按 R-08；
   用户态测试分组 A + C。
4. 接 `MAP_SHARED` file-backed（D4 第二刀）：绑 `inode_t` + `range_page_ok`；
   与 read/write/pread/pwrite 一致性；truncate/punch 覆盖共享映射；
   用户态测试分组 B + C（多映射 LF-03）。
5. 全量回归、SPDB `.tmt`、FPU 检查、文档判绿记录；冷却后再按 HISTORIAN 谈 spec。

---

## 7. 一句话总结

> 0.2.2 = **tmpfs file-backed mmap（先 private→`private_file_t`，后 shared→`Inode`）+
> 基于当前内核事实的映射反查/PTE 失效/TLB 失效/map_count 记账 + 文件背衬 `mprotect`**；
> **允许 mmap 超过文件最后页，访问越 EOF 页按既有 #PF kill 路径「抓住就杀头」（SIGBUS 下位替代）**；
> **msync 不在 0.2.2、swap 只在 0.2.3、彻底放弃“对象页模型”提法**；
> 设计方已回答 D1–D8，剩余工程性未定义点按 §5.2 默认方案自行收口，不阻塞规划评审。
