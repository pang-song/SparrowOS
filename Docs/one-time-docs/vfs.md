# VFS 模块架构卫生整改规划（第一批，KURD 退役 / unifont 落地后复扫版）

> 日期：2026-12-19（按当前 HEAD 源码与 `var/architecture_hygiene_batch1.md` 复扫结果更新）  
> 范围：`src/vfs/**`、`src/include/vfs/**`  
> 性质：**只读规划**；未修改任何 `src/` 源码、未提交 git commit。落地时必须按“初筛核对 → 纯移动 → 行为等价重构 → 参数收敛”分阶段拆 commit。

---

## 0. 当前基线与本模块命中总览

当前 HEAD 已包含全仓错误语言迁移：成熟接口统一返回 `int` 负 errno（`<cerrno>` 标准 `E*`；既有 UABI `E*_V` 仅兼容保留），`int64_t` 接口返回字节数或负 errno；非成熟内部接口可用 `SRC_LOC()`/`loc_code_t`；禁止自造错误码。VFS 当前源码内**已无 `KURD_t` / `OS_*` / `os_error_definitions.h` / `vfsmodule_err_definitions.h`**；`src/include/vfs/` 下无 `vfsmodule_err_definitions.h`，旧 `vfs_cmd_fail`、KURD reason 映射均已删除。

按最新 `/tmp/opencode/functions2.json` 与 `batch1` 清单（文件 617、函数 4729）：

| 维度 | 本模块命中 |
|---|---|
| 文件 >1000 行 | **1**：`src/vfs/private_file.cpp`（1323 行） |
| 函数 >200 行 | **1**：`private_file.cpp:693 private_file_cow_break_impl`（300 行 / 分支 74 / 嵌套 5 / 参数 3） |
| 函数分支 >40 | **3**：`private_file_cow_break_impl`(74)、`namei.cpp:167 walk_impl`(55)、`kshell_fs_commands.cpp:335 cmd_ls`(45) |
| 函数嵌套 >4 层 | **4**：`private_file_cow_break_impl`(5)、`private_file_release`(5)、`vfs_private_premap_resident`(5)、`cmd_ls`(6) |
| 函数参数 >4（硬性整改） | **28**（原 29 项中的 `fs_cmd_err` 已随负 errno 迁移降为 4 参数合规，见 §0.1） |
| 头文件 >1000 行 | 无（`src/include/vfs/*.h` 最大 185 行） |
| 头文件中声明的 >4 参数接口 | 6 个头文件：`cwd.h` / `namei.h` / `namespace.h` / `open.h` / `private_file.h` / `inode.h`，随对应实现同 commit 改签名并补齐/更新错误契约注释 |

补充观察：
- `src/vfs/open.cpp` 当前 **995 行**，紧贴 1000 行阈值；本轮不拆文件，后续新增逻辑前应评估按“open 语义 / 数据面 / stat/ioctl”纯移动拆分。
- `src/vfs/kshell_fs_commands.cpp` 当前 **730 行**（迁移前 811 行），拆函数后仍 <1000，不拆文件。
- 宿主测试按具体 VFS `.o` 链接（`tests/host/Makefile`）；`private_file.cpp` 拆分时必须同步更新 `src/vfs/CMakeLists.txt` 与 Makefile 中全部 `private_file.o` 引用。

### 0.1 迁移后已消除 / 已落地 / 形态变化（逐项更新）

| 原规划项 | 当前状态 |
|---|---|
| 全模块 `KURD_t` / `OS_*` 返回与 `vfsmodule_err_definitions.h` reason 映射 | **已落地退役**：VFS 错误语言统一为负 errno；`kshell_fs_commands.cpp` 去掉 KURD reason 映射与 `vfs_cmd_fail`，handler 返回 `int` 负 errno；`private_file`/`inode_host`/`writeback` 回调改为 `int rc + out` 形态。报告不再把旧错误码结构当作整改对象 |
| `kshell_fs_commands.cpp` `fs_cmd_err`（原 5 参数） | **已消除**：现行签名 `int fs_cmd_err(exec_log_slice&, const char* cmd, const char* path, int64_t rc_neg)`（4 参数合规，打印 `<cmd>: <path>: <errno_name>` 并返回负 errno，非负输入兜底 `-EIO`）。本报告不再将其列为硬性整改项；不为凑结构体强行改签名 |
| `private_file_chunk_cow_break`（原 304 行 / 75 分支） | **形态变化**：负 errno 迁移后拆成内部实现 `private_file_cow_break_impl(h, off, int* out_rc)`（300 行 / 74 分支 / 嵌套 5 / 3 参数）+ 公共 ops 包装 `private_file_chunk_cow_break(h, off, chunk** out)`（均在 `private_file.cpp`）。前者仍是本模块唯一超 200 行/超分支/超嵌套函数，整改对象改名 |
| `private_file` 生命周期/加载/CoW 错误返回 | **形态变化**：`private_file_load_impl`、`private_file_cow_break_impl` 用 `int* out_rc` 负 errno 输出；`private_file_chunk_load_or_found` / `_ro` / `lookup_resident` / `chunk_cow_break` 为 `int(h, off, chunk** out)`；`vfs_private_file_create` 为 `int(..., content_host_t** out)`；`vfs_private_invalidate_borrowed_range` / `vfs_private_premap_resident` 返回 `int` 负 errno。拆分与重构必须保留各分支的精确 errno 与 `*out=nullptr`/回滚副作用 |
| `inode_host.cpp vfs_inode_premap_resident` 嵌套 | **已收敛为 3 层**（分支 38，124 行），不再命中嵌套 >4；仍命中参数 7。无需再做“降嵌套”专项，只做参数收敛，若后续增长跨阈值再考虑提取 helper |
| `src/include/16x32AsciiCharacterBitmapSet.h` | 不属 VFS 范围；已按设计方拍板通过 unifont blob + 复用打印层删除，本报告不再列出 |
| `vfs_private_premap_resident` 错误契约注释 | **待对齐**：现行头文件注释称“其它负 errno 不向外提升”，但实现中 `ummu_host_scan_resident` 失败路径 `if (n < 0) return n;` 会透传扫描错误。属既有契约注释与实现不一致；参数收敛 commit 只能按真实行为补准确契约注释，若需改变行为须另开独立 commit（与纯重构分离） |
| `vfs_inode_premap_resident` 错误契约注释 | 当前 `inode.h` 只描述语义，未列完整负 errno 集合；参数收敛 commit 按宪法 §3.2 补充“成功 0 / `-EINVAL` 参数或 binding 不匹配 / `ummu_host_scan_resident` 负 errno 透传 / 失败时已映射部分保持 best-effort 副作用” |

---

## 1. `src/vfs/private_file.cpp`（1323 行，唯一超长文件）

### 1.1 现有架构与语义聚类（按当前源码）

文件实际包含 5 组职责，靠 `private_file_t` + `host->ops` 表 + 少量内部 helper 相连：

| 聚类 | 当前函数（现行签名要点） | 共同说明 |
|---|---|---|
| A. 生命周期 / 工厂 / ops 表 | `host_as_private_file`、`free_frame`、`private_file_unlink_source_chain`、`private_file_finalize`、`private_file_release`、`vfs_private_file_create`、`g_private_file_host_ops`、`vfs_private_file_host_ops` | 创建私有宿主、登记源反指链、release 收尾、发布 ops 表；`create` 返回 `int` 负 errno + `content_host_t** out` |
| B. BORROWED 借用与失效 | `classify_pf_hit`、`private_file_borrow_alias`、`private_file_drop_borrowed_range`、`private_file_borrow_map_commit`、`private_file_retire_borrowed`、`vfs_private_invalidate_borrowed_range`、`private_file_release`（内含 borrowed 延迟退休分支） | 借用协议 `i_lock(source) > source.host.lock > private.host.lock`、S4 延迟退休、源失效遍历 |
| C. 懒播种读路径 | `private_file_load_impl`、`private_file_chunk_load_or_found`、`private_file_chunk_load_or_found_ro`、`private_file_lookup_resident_impl`、`private_file_chunk_lookup_resident`、`private_file_range_ok` | RESIDENT 快路径、EOF 判定、借用回退、FPA 分配 + 源 `read_kernel` 播种、二次插树；对外 `int` 包装 + `chunk** out` |
| D. MAP_PRIVATE CoW | `private_file_cow_break_impl`（300 行，line 693）+ `private_file_chunk_cow_break`（int 包装） | 快路径、源 pin 保活、分配/拷贝、三锁提交、失败回收 |
| E. 提前映射 | `vfs_private_premap_resident`（line 1215） | 扫描源 inode 现成 RESIDENT 页并建 BORROWED alias + RO PTE；`int` 返回，单页失败 best-effort |

> `private_file.cpp` 内还保留 `private_file_release`（94 行 / 分支 21 / 嵌套 5 / 1 参数）和 `vfs_private_premap_resident`（109 行 / 分支 39 / 嵌套 5 / 6 参数）。CoW/提前映射内部注释仍有旧 `PAGE_NOT_BACKED` 词汇（历史注释名）；迁移后的真实返回为 `-EFAULT`（非驻留/坏 alias）、`-EINVAL`（参数/偏移/EOF 拒绝）、`-ENOMEM`（FPA/记录/插树失败）、`-EIO`（源 `read_kernel` 失败）。拆分与重构时保留这些精确 errno，不新增自造码。

### 1.2 目标文件 / 职责边界 / 依赖方向

在 `src/vfs/` 内按语义拆成 5 个 TU + 1 个模块内部头，**不改变外部可见符号与公共头**（`src/include/vfs/private_file.h` 仍是唯一公共入口）：

| 目标文件 | 职责边界 | 依赖方向 |
|---|---|---|
| `src/vfs/private_file.cpp` | 生命周期核心：`vfs_private_file_create`、`private_file_release`、`private_file_unlink_source_chain`、`private_file_finalize`、最终 ops 表与 `vfs_private_file_host_ops()` | 仅依赖 `private_file_internal.h` + 公共头 + UMMU/FPA/lock |
| `src/vfs/private_file_borrow.cpp` | `classify_pf_hit`、`private_file_borrow_alias`、`private_file_drop_borrowed_range`、`private_file_borrow_map_commit`、`private_file_retire_borrowed`、`vfs_private_invalidate_borrowed_range` | 依赖 `private_file_internal.h`；不反向依赖 CoW/load |
| `src/vfs/private_file_load.cpp` | `private_file_load_impl`、`private_file_chunk_load_or_found` / `_ro`、`private_file_lookup_resident_impl` / `private_file_chunk_lookup_resident`、`private_file_range_ok` | 依赖内部头 + `vfs_inode_read_kernel`；借用入口用内部头声明的 `private_file_borrow_alias` |
| `src/vfs/private_file_cow.cpp` | `private_file_cow_break_impl` + `private_file_chunk_cow_break` + CoW 阶段 helper | 依赖内部头；复用 `classify_pf_hit` / `private_file_borrow*` / `chunk_*` 内部访问 |
| `src/vfs/private_file_premap.cpp` | `vfs_private_premap_resident` 及单页扫描/映射 helper | 依赖内部头 + `ummu_host_scan_resident` / `ummu_chunk_map` / `private_file_borrow_alias` |
| `src/vfs/private_file_internal.h` | 模块内部跨 TU 声明（不对外、不放进 `src/include`，仿 `src/fs/bdev/bdev_internal.h`）：`host_as_private_file`、`free_frame`、`align_down/up_page`、`classify_pf_hit`、ops 回调与内部 helper 声明、CoW/提前映射内部小结构 | 包含 `vfs/private_file.h` / `vfs/inode.h` / `ummu/*` |

依赖方向保持单向：`private_file_internal.h` → 各 `private_file_*.cpp` → 公共头；禁止 VFS → tmpfs 反向依赖。ops 表仍在生命周期文件统一聚合，跨 TU 回调由内部头声明；注意 `private_file_chunk_*`、`private_file_borrow_map_commit`、`private_file_retire_borrowed` 等需被 `g_private_file_host_ops` 引用，声明要随 ops 签名保持 `int`/`bool`/`void` 新错误语言口径。

> 纯移动阶段按原函数原样搬迁，不要顺手合并 `private_file_drop_borrowed_range` 与 `private_file_release` 的延迟退休逻辑；`private_file_chunk_cow_break` 的 int 包装与 `_impl` 一并搬到 `private_file_cow.cpp`。

### 1.3 函数级整改策略

#### (1) `private_file_cow_break_impl`（300 行 / 分支 74 / 嵌套 5 / 参数 3，line 693）

**策略：行为等价重构，分阶段提取 + 匿名 lambda 转正 + 降嵌套，最终归入 `private_file_cow.cpp`；保留 `int* out_rc` 负 errno 语义。**

按现行源码阶段与提取建议：

1. **校验 + 阶段 0 快路径（line 693–735）** → 校验保留在主入口；快路径提取为
   `pf_cow_fast_hit(content_host_t* h, private_file_t* pf, uint64_t off, pf_cow_result* out)`（或返回小结构体 `{chunk* c; int rc; pf_cow_step_t step;}`，≤4 参数）。现有两处 `-EFAULT`（坏 borrowed / 非 resident）、`-EINVAL`（参数）与成功 pin 返回值必须逐分支保持。
2. **阶段 1 源 EOF 快照（line 736–748）** → `pf_cow_seed_bytes(inode_t* src, private_file_t* pf)`（2 参数；`i_lock` 短快照与 `USER_MAP` 裁剪不变）。
3. **阶段 2 alias/源临时 pin 获取（line 749–789）** → `pf_cow_acquire_alias(inode_t* src, private_file_t* pf, uint64_t off, pf_cow_alias* out)`，`struct pf_cow_alias { chunk* alias; chunk* sc_pinned; int rc; pf_cow_step_t step; }`。注意现有“快路径双检 + 源 pin + 错误 reason”顺序；EOF 校验（line 783–788）单独 `pf_cow_check_eof_alias` 或并入 helper，保持 `-EINVAL`。
4. **阶段 3 分配/复制（line 790–867）**：
   - 把 `release_sc` lambda **匿名函数转正**为 `pf_cow_release_sc(inode_t* src, chunk** sc_pinned)`（2 参数，要求调用方不在锁内调用；内部 `src->host.lock` 归还 pin）；
   - 拆 `pf_cow_alloc_page()` 返回 `{phyaddr_t pa; void* kva;}`（失败由调用方写 `-ENOMEM`）；
   - 拆 `pf_cow_copy_alias(void* kva, private_file_t* pf, uint64_t off, chunk* sc_pinned)` 与 `pf_cow_copy_source(void* kva, inode_t* src, private_file_t* pf, uint64_t off)`；后者内部再拆 `pf_copy_resident_chunk` / `pf_read_kernel_seed`，把 `while (got < n)` 与字段错误回收压平。源 `read_kernel` 失败原写 `-EIO` 并 `free_frame(pa) + release_sc()`，必须保留。
5. **阶段 4 构造记录 + 提交（line 868–967）** → 拆 `pf_cow_new_owned_chunk(phyaddr_t pa)`（失败 `-ENOMEM`）；提交用语义结构
   `struct pf_cow_commit { chunk* nc; chunk* alias; chunk* winner; chunk* retired_alias; bool committed; int err; }`，helper `pf_cow_commit_locked(inode_t* src, private_file_t* pf, uint64_t off, pf_cow_commit* io)`（4 参数）。锁序严格保持 `src->i_lock > src->host.lock > pf->host.lock`。
   - **匿名 lambda `retire_detached_alias_locked`（line 892）转正**为 `pf_cow_retire_detached_locked(private_file_t* pf, chunk* c, chunk** retired_alias)`（3 参数），保持 `kDetached`、`pin_count==0` 归还源 `borrow_count` / 否则 `orphan_borrowed++`。
   - commit 的 4 个分支（同 alias 替换 / 无 alias 插入并复核 EOF / 竞争 owned / 竞争 borrowed）可拆为独立小函数，分别返回 `{bool committed; bool winner; int err;}` 小结果结构；`-ENOMEM` / `-EINVAL` / `-EFAULT` 与原位置一一对应（注意当前两处 else 分支 `commit_err = -ENOMEM`，EOF 失败 `-EINVAL`，坏 borrowed `-EFAULT`）。
6. **最终回收（line 968–992）** → `pf_cow_finish(pf_cow_commit& io, phyaddr_t pa, int* out_rc)`（3 参数）：锁外 `delete retired_alias`、`pf_cow_release_sc`；committed→成功返回 winner；竞争 winner→回收 `nc`/`free_frame` 返回 0 + winner；否则回收并写 `io.err < 0 ? io.err : -ENOMEM`。保持当前错误优先级。

目标：`private_file_cow_break_impl` 本体缩为约 40–60 行的阶段串联；各 helper ≤4 参数、≤200 行、≤40 分支、嵌套 ≤4。**不要改变任何 errno 或 pin/borrow 计数**。

**验证**：`s3b_cow_host_test` + `s3a_borrow_host_test` + `s4_closeout_host_test` + `inode_private_link_host_test`；重点看 borrow 计数/延迟退休、pin 对称、失败回滚、并发提交、源读失败 `-EIO` 路径。风险：锁序与回滚顺序最易改坏；建议将阶段 0–4 提取拆成 2–3 个小 commit（每跳可编译），不要一次大搬。

#### (2) `private_file_release`（94 行 / 分支 21 / 嵌套 5 / 参数 1，line 528）

**策略：行为等价重构（早返回 + 提取批量摘除/回收 helper）**：
- 新增本文件内 `struct pf_release_batch { chunk* chunks[kReleaseBatch]; uint64_t keys[kReleaseBatch]; chunk* borrow_now[kReleaseBatch]; chunk* free_now[kReleaseBatch]; chunk* plain_now[kReleaseBatch]; unsigned n, bn, fn, pn; };`（或分两个结构，避免“大而全”过度；至少把数组组+计数内聚，不跨模块传播）。
- 提取 `pf_release_detach_batch_locked(private_file_t* pf, inode_t* src, pf_release_batch* b)`（锁内收集 + erase + 分类，保持 `for_each` 期间不 erase）与 `pf_release_dispose_batch(private_file_t* pf, inode_t* src, pf_release_batch* b)`（锁外归还 borrow、FPA free + delete、plain delete）。
- 主函数保留：refcount/rmap 契约防御（不 delete 违约对象）、`release_active` 置位、分批循环、pages.clear、`private_file_unlink_source_chain`、`release_pending` / `finalize` 判定；不反向重入 `host.lock`，不在 `source.host.lock` 内 delete。
- 目标嵌套 ≤3（原 5）。

#### (3) `vfs_private_premap_resident`（109 行 / 分支 39 / 嵌套 5 / 参数 6，line 1215）

**策略：行为等价重构 + 参数收敛**：
- 提取 `pf_premap_eligible(const chunk* sc, uint64_t c_off, const pf_premap_range& rg)`（3 参数；`pf_premap_range { uint64_t scan_lo; uint64_t scan_hi; uint64_t source_off; uint64_t eff_bytes; uint64_t full_file; }` 仅内部派生上界，避免 >4 参数）判断 resident/real_address/order/边界/`pf_off <= …`；
- 提取 `pf_premap_map_one(private_file_t* pf, AddressSpace* as, chunk* alias, const pf_premap_slot& slot, pgaccess prot)`：负责 phys 校验、`ro.is_writeable=0`、`ummu_chunk_map_req` 填充与 `ummu_chunk_map`（保持单页失败 best-effort 跳过、pin 恰好消费一次）；
- 主循环保留：参数校验 → `eff_bytes/full_file/src_avail` 裁剪 → `ummu_host_scan_resident` 分批 → 每项 eligibility/borrow → 归还扫描 pin → map one。注意扫描错误当前直接 `return n`（负 errno），与头文件“其它负 errno 不向外提升”注释不一致，**重构不改行为**，在 C3 提交时把契约注释改为真实行为（或另开行为变更 commit）。
- 参数收敛见 §1.4。

#### (4) 其余 BORROWED / 加载函数

`private_file_borrow_alias`(3)、`private_file_borrow_map_commit`(3)、`private_file_invalidate_borrowed_range`(3)、`private_file_retire_borrowed`(2)、`private_file_load_impl`(4：`h, off, int* out_rc, bool allow_borrow` 等) 当前参数合规、长度/分支/嵌套未超；拆文件只做搬运与内部头声明，不重构逻辑。`private_file_load_impl` 的“快路径 / EOF / 借用 / 分配 / `read_kernel` 播种 / 插树”若后续增长，可另开行为等价 helper 提取，本轮不强求。

### 1.4 参数收敛（public）

- `vfs_private_file_create` 当前 6 参数：
  `int vfs_private_file_create(inode_t* src, uint64_t source_off, uint64_t file_bytes, uint64_t window_bytes, private_file_mode_t mode, content_host_t** out)`
  → 4 参数：
  ```cpp
  struct private_file_window {
      uint64_t source_off;    // 源 inode 内起始字节偏移（4K 对齐）
      uint64_t file_bytes;    // 窗口开头来自源 inode 的字节数
      uint64_t window_bytes;  // 窗口总字节数（>0 且 4K 对齐）
  };
  int vfs_private_file_create(inode_t* src, const private_file_window& win,
                              private_file_mode_t mode, content_host_t** out);
  ```
  `mode` 单独保留（两种语义模式），`out` 保留为出参；`src + window` 不合并，避免把源与几何揉进大结构。契约注释（`private_file.h`）：成功 0 且 `*out=&pf->host`（refcount=1、零 chunk/frame、不读源内容）；失败 `-EINVAL`（src 空/模式非法/对齐/越界/i_size 校验失败）或 `-ENOMEM`（对象分配/发布/反指链失败），失败时 `*out=nullptr` 且源 inode 引用/对象成对回滚；不可重试需调用方修正入参或内存压力，副作用无残留。
- `vfs_private_premap_resident` 当前 6 参数：
  `int vfs_private_premap_resident(private_file_t* pf, AddressSpace* as, uint64_t vbase, uint64_t bytes, uint64_t vend, pgaccess prot)`
  → 3 参数：
  ```cpp
  struct vfs_premap_window {
      AddressSpace* as;      // 目标地址空间
      uint64_t      vbase;   // 映射起始 VA（4K 对齐）
      uint64_t      bytes;   // 映射字节数（4K 对齐）
      uint64_t      vend;    // 区间上界（不含，4K 对齐）
  };
  int vfs_private_premap_resident(private_file_t* pf,
                                  const vfs_premap_window& win, pgaccess prot);
  ```
  契约注释：成功 0（含无映射页/单页 best-effort 跳过；可能已有部分映射为副作用）；`-EINVAL` 参数非法；`ummu_host_scan_resident` 的负 errno 当前会透传（见 §0.1）；调用方不得持 `vm.lock`/`host.lock`。
- 调用点影响面：
  - `vfs_private_file_create` 引用约 **18 处 / 10 文件**：`src/user/process_map.cpp`(2 调用)、`src/user/syscall.cpp`(1)、`tests/host/{inode_private_link_host_test,s3a_borrow_host_test,s3b_cow_host_test,s4_closeout_host_test,tmpfs_host_test}.cpp`（均改 `{so, fb, wb}` 聚合初始化 + `out`；注意 `int rc` 已存在，无需再改错误判断形态）；
  - `vfs_private_premap_resident` 约 **10 处引用 / 6 文件**：`src/user/process_map.cpp`(1)、`src/user/syscall.cpp`(1)、`tests/host/{s3a_borrow_host_test,s4_closeout_host_test}.cpp`（改 `{as, vbase, bytes, vend}`）；
  - 同步 `src/include/vfs/private_file.h` 声明/注释（包含 §1.4 契约说明）。

### 1.5 `private_file` 相关 commit 划分

1. **C1（纯移动）** `vfs/private_file: 按生命周期/借用/加载/CoW/提前映射拆分源文件`
   - 新增 `src/vfs/private_file_internal.h` 与 `_borrow.cpp` / `_load.cpp` / `_cow.cpp` / `_premap.cpp`；`private_file.cpp` 留生命周期核心与 ops 表；函数体逐字搬迁，不改逻辑/签名/errno；
   - 更新 `src/vfs/CMakeLists.txt` 的 `Vfs_source` 与 `tests/host/Makefile` 所有涉及 `private_file.o` 的链接列表（建议抽 `VFS_PRIV_OBJS` 变量）；确保内部头 include 相对路径在宿主与内核构建均可用；
   - 验证：`scripts/build_image.sh` + 全量 VFS/private/bdev 宿主测试。
2. **C2（行为等价重构）** `vfs/private_file: 拆解 cow_break 阶段 helper 并收敛 release/premap 嵌套`
   - 仅 `private_file_cow.cpp` / `private_file.cpp` / `private_file_premap.cpp` 内部重构；匿名 lambda 转正；不改公共签名、不改 errno、不改锁序；
   - 可拆为 C2a（cow 快路径+源快照+alias 获取）/ C2b（复制+提交+回收）/ C2c（release/premap 降嵌套）；
   - 验证：7 个 VFS/private host 测试 + TCG。
3. **C3（参数收敛 + 契约注释）** `vfs/private_file: 收敛 create/premap 参数为窗口结构体`
   - 按 §1.4 改 `private_file.h` / `private_file.cpp` / `private_file_premap.cpp`、`process_map.cpp`、`syscall.cpp` 与宿主测试；同步补正 premap 错误契约注释；
   - 验证：全相关宿主测试 + TCG。

---

## 2. `src/vfs/namei.cpp`（420 行：`walk_impl` 分支 55 / 参数 6；`follow_symlink` 参数 6；公共入口参数 5/6）

### 2.1 架构与拆分策略

`namei.cpp` 职责清晰（路径段解析 + 符号链接递归 + 终局判定），不拆文件，只拆函数。当前所有出口已是 `-errno`，无自造错误码；保持 `cur` 的 `path_get`/`path_put` 引用纪律与错误优先级。建议引入**内部** `struct walk_state`（放 `namei.cpp` 匿名 namespace 或按 VFS 内部头惯例放 `src/vfs/namei_internal.h`，如需要跨 TU 再提升；目前仅单 TU 用匿名 namespace 即可，避免新增头）：

```cpp
struct walk_state {
    vfs_view_t* view;
    const path_t* base;
    const char* path;
    uint32_t flags;
    uint32_t hops;
};
```

- `walk_impl(walk_state& st, path_t* out)`：6 → 2 参数。
- `follow_symlink(walk_state& st, path_t& cur, const char* rest, path_t* out)`：6 → 4 参数（保留 `rest`，不反查剩余段）。
- 递归点构造 `walk_state next{st.view, have_base ? &rbase : nullptr, joined, st.flags, st.hops + 1}`；`cur` 由 `follow_symlink` 消费，`have_base` 在递归前后配对 put。

### 2.2 `walk_impl` 行为等价重构（目标 ≤200 行、分支 <40、嵌套 ≤4）

按状态机阶段提取（所有新 helper ≤4 参数）：

| 提取 helper | 职责 | 备注 |
|---|---|---|
| `walk_select_start(vfs_view_t* view, const path_t* base, path_t* out)` | 绝对/无 base 取 root，相对取 base 并校验非空 | 只设初值，不取引用；保持 `-ENOENT`/`-EINVAL` |
| `walk_next_segment(const char*& p, const char*& seg, uint32_t& seg_len, bool& is_last)` | 折叠连续 `/`、切分当前段、预看 `is_last` | 压平 [197–207] 嵌套 |
| `walk_apply_dotdot(walk_state& st, path_t& cur)` | `..` 同挂载/跨挂载处理 | 2 参数；引用先取后放不变 |
| `walk_lookup_child(vfs_view_t* view, path_t& cur, const char* seg, uint16_t nlen, path_t* out)` | `din` 非空/目录校验 + 名字长度 + dcache 命中/候选 lookup/d_add + 跨挂载切换 | 内部再拆 `walk_dcache_lookup` 与 `walk_cross_mount`，错误码透传与原顺序一致 |
| `walk_follow_if_link(walk_state& st, path_t& cur, const char* rest, bool is_last, bool trailing_slash, path_t* out, bool* followed)` | 判定中间/最终 LNK 展开并转调 `follow_symlink` | 避免递归调用散落主循环；若嫌参数 >4，把 `is_last/trailing_slash` 收进 `walk_step` 小结构或拆成 `walk_is_link_keep_final` 判定 helper |
| `walk_check_intermediate_dir(const path_t& cur, bool is_last)` | 非最后段必须目录/非负项 | 3 参数 |
| `walk_finalize(walk_state& st, path_t& cur, bool trailing_slash, path_t* out)` | 终局尾斜杠/ALLOW_NEGATIVE/DIRECTORY 判定与成功转交 | 原 [326–349]；保持 `-EISDIR/-ENOTDIR/-ENOENT` 优先级 |

主流程只留循环骨架 + 失败统一 `path_put(cur)` 出口；注意 helper 自身参数 ≤4，不要为拆分制造新的 >4 接口。提取后 `walk_impl` 约 50–70 行、分支 <40、嵌套 ≤4。

### 2.3 公共接口参数收敛（引入 `vfs_path_at_t`）

在 `src/include/vfs/path.h` 新增公共小结构（已含 `<cerrno>`；`path_t` 已定义）：

```cpp
struct vfs_path_at_t {
    const path_t* base;   // nullptr = view 根
    const char*   path;   // 非空路径串；语义同各 API 原 path 参数
};
```

- `int vfs_path_walk(vfs_view_t* view, const vfs_path_at_t& at, uint32_t flags, path_t* out)`：5 → 4；保持成功 `*out` 带 mnt+dentry 各 1 引用、失败 `*out` 清空（函数入口清零，与现行为一致）。
- `vfs_path_parent` 输出结果结构：
  ```cpp
  struct vfs_parent_result {
      path_t      parent;    // 成功带引用
      const char* name;      // 指向 at.path 内部，不拷贝
      uint16_t    name_len;
  };
  int vfs_path_parent(vfs_view_t* view, const vfs_path_at_t& at,
                      vfs_parent_result* out);
  ```
  6 → 3；契约注释写明：成功 0（`parent` 带引用、`name/name_len` 指入 `at.path`）；失败 `-EINVAL/-ENOENT/-ENOTDIR/-ENAMETOOLONG`（本函数自身 `-EINVAL` 尾斜杠/空路径），失败时 `out` 清零且不持引用。
- 同步更新 `src/include/vfs/namei.h` 声明与契约注释；`vfs_path_walk` 调用点约 **67 处 / 14 文件**（`open.cpp`、`namespace.cpp`、`mount.cpp`、`cwd.cpp`、`kshell_fs_commands.cpp`、`kshell_v2_screen.cpp`、`kshell_proc_commands.cpp` 与宿主测试），`vfs_path_parent` 约 **24 处**（`open.cpp`、`namespace.cpp`、`tmpfs_host_test.cpp`）；全文机械替换 `{base, path}` 与 `&parent_out`。不强制把当前 ≤4 参数的 `vfs_mkdir`/`vfs_unlink` 等改成新结构，控制爆炸半径。

**Commit**：
- C4（行为等价重构）`vfs/namei: 提取 walk 状态机阶段 helper 并转正 walk_state`（不改公共签名）；
- C5（参数收敛）`vfs/namei: 公共路径接口参数收敛为 vfs_path_at_t/结果结构`（同时定义 `vfs_path_at_t`，供后续 open/namespace 使用；更新所有 callers/tests 与契约注释）。

**验证**：`make -C tests/host run_vfs_host run_tmpfs_host`（`tmpfs_host_test` 覆盖 walk/parent/symlink 大量边界），加 build + TCG。风险：引用计数/跨挂载/符号链接递归最易错，必须保持 helper 调用与 `path_put` 成对；重构 commit 不要同时动 errno 映射或错误优先级。

---

## 3. `src/vfs/kshell_fs_commands.cpp`（730 行：`cmd_ls` 190 行 / 分支 45 / 嵌套 6；2 个 helper 参数 6）

当前文件错误语言已迁移为负 errno：handler 返回 `int`（0 成功 / `<0` 失败，标准 `-EINVAL/-ENOENT/-ENAMETOOLONG/-ENOMEM/-EBUSY/-EIO` 或 VFS 层透传），失败打印 `cmd: ...: <errno_name>`；不再有 KURD event/reason 拓扑、`vfs_cmd_fail` 或 `vfsmodule_err_definitions.h`。`fs_cmd_err` 已因迁移降至 4 参数合规（`int fs_cmd_err(exec_log_slice&, const char* cmd, const char* path, int64_t rc_neg)`，打印并返回负 errno，非负输入兜底 `-EIO`），**不再列为整改项**，也建议保持原样避免无谓 churn。

### 3.1 `cmd_ls` 行为等价重构（不拆文件）

提取 4 个同 TU helper，目标 `cmd_ls` 本体 ≤80 行、分支 <40、嵌套 ≤4：

1. **参数解析**：新增 `struct ls_request { ls_options_t opt; char path[VFS_PATH_MAX]; };`；`bool ls_parse_request(const line_t* line, ls_request* req, exec_log_slice& out, int* err_out)`（4 参数）——把选项合并/`--`/非法选项/路径 token 拷贝/usage 错误从 [346–440] 搬入，保持所有输出文案与返回负 errno（`-EINVAL` / `-ENAMETOOLONG`）。
2. **目录项缓冲遍历**：`int ls_scan_buffer(ls_print_ctx& ctx, const char* dbuf, int n, char* name_buf)`（4 参数）——搬出 [441–520] 的 `while (off + hdr <= n)` 与 `reclen` 防御/名字拷贝/条目过滤循环；返回 `0` 或首个负 errno；主函数只负责 `vfs_getdents` 循环、`fail_ret`/`failed` 首错记录与统一清理。
3. **输出上下文**：新增 `struct ls_print_ctx { vfs_view_t* view; const path_t* dirpath; exec_log_slice* out; ls_options_t opt; char link_target[512]; };`（仅本 TU 内聚，非公共结构）。拆 `ls_emit_entry(ls_print_ctx& ctx, const char* name, const sparrow_stat* st, uint32_t fallback_mode)`（4 参数）与 `ls_emit_long(ls_print_ctx& ctx, const char* name, const sparrow_stat& st)`（3 参数）；`vfs_readlink` 现返回 `int`（成功字节数 / 负 errno），保持 `tl >= 0` 判定与 SGR/长格式输出逐字一致；把嵌套从 6 压到 ≤3。
4. **主流程**：解析请求 → `require_view_and_base` → `vfs_open` → `vfs_path_walk` → 堆 scratch → `vfs_getdents` 循环 `ls_scan_buffer` → 统一 `delete[] scratch` / `path_put(dirpath)` / `vfs_file_put(f)`；`fs_cmd_err` 打印与返回负 errno 的语义不变。

### 3.2 命令层 helper 参数收敛（仅剩 2 项硬性超限）

引入 per-command 小上下文（仅本 TU 匿名 namespace，不扩散公共头）：

```cpp
struct fs_cmd_ctx {
    const char* name;      // "ls" / "mkdir" ...
    exec_log_slice& out;
    vfs_view_t* view;      // 由 require_view_and_base 填
    const path_t* base;    // 由 require_view_and_base 填
};
struct fs_path_arg { char path[VFS_PATH_MAX]; };
```

> context 只放命令标识与会话状态（name/out/view/base），不把已退役的错误树字段带回；当前错误出口只有 `int` 负 errno。

- `require_view_and_base(const char* cmd, const char* path, exec_log_slice& out, vfs_view_t*& view, const path_t*& base, int& err_out)` 6 参数
  → `bool require_view_and_base(fs_cmd_ctx& ctx, const char* path, int* err_out)`（3 参数；填 `ctx.view/ctx.base`；失败打印并写负 errno：无 view/无会话 cwd 均 `-ENOENT`，语义与现实现一致）；
- `parse_required_path(const line_t* line, const char* cmd, exec_log_slice& out, char* path, size_t cap, int& err_out)` 6 参数
  → `bool parse_required_path(const line_t* line, const fs_cmd_ctx& ctx, fs_path_arg* out_path, int* err_out)`（4 参数；`cap` 固定 `sizeof(out_path->path)`；保持 usage/empty `-EINVAL`、超长/拷贝失败 `-ENAMETOOLONG`）；
- `fs_cmd_err` 保持当前 4 参数签名，或仅在需要统一风格时再评估（不属于本批硬性项）；8 个 `cmd_*` 入口签名保持 `int(const line_t*, exec_log_slice&)`（2 参数，kshell 命令表约束），内部构造 `fs_cmd_ctx` 并统一调用 helper。`cmd_pwd`/`cmd_cd` 内部已是负 errno 分支（含 `kshell_cwd::get` 负 errno），逐字保留。

**Commit**：
- C8（行为等价重构）`vfs/kshell_fs_commands: 拆解 cmd_ls 选项解析/目录项遍历/长格式输出`；
- C9（参数收敛）`vfs/kshell_fs_commands: 命令 helper 收敛为 fs_cmd_ctx/fs_path_arg`（仅改 2 个 >4 helper 的调用点与声明，不改 `fs_cmd_err` 行为）。

**验证**：该 TU 编入 `kernel.elf`，依靠 build + TCG kshell 冒烟：`scripts/run/run-ci.sh --accel tcg --cmd 'pwd' --cmd 'cd /' --cmd 'ls' --cmd 'ls -l /' --cmd 'ls -alh /' --cmd 'mkdir /tmp' --cmd 'rmdir /tmp' --cmd 'touch /x' --cmd 'rm /x' --cmd 'cat /stdin.txt'`，对照串口输出文本与失败命令的 `errno_name`。风险：输出文本/SGR/长格式列宽与负 errno 值必须逐字保持，不改错误优先级。

---

## 4. `src/vfs/open.cpp`（995 行；7 个接口参数 >4）

> 文件行数未超 1000，不拆文件；但紧贴阈值，后续新增代码前应评估纯移动拆分。本批只做参数收敛，行为不变；`open_locked`（line 115，112 行 / 分支 30 / 嵌套 2）未超函数阈值，仅随签名调整。`open.cpp` 与 `namespace.cpp` 的 `name_is_dot_or_dotdot`、`open_target_sb`/`ns_target_sb` 重复属代码复用候选，**不在本批顺手重构**（避免与参数收敛混 commit）。

在 `src/include/vfs/path.h` 已有 `vfs_path_at_t`（见 §2.3）基础上，新增（放 `src/include/vfs/open.h`，字段均对应原参数，不放无关状态）：

```cpp
struct vfs_open_opts {
    uint32_t flags;   // O_* 白名单位
    uint32_t mode;    // 仅 O_CREAT 使用，其余忽略
};
struct vfs_falloc_spec {
    uint32_t mode;    // FALLOC_FL_* 白名单
    uint64_t off;     // 起始偏移
    uint64_t len;     // 长度（>0，off+len 无溢出）
};
struct vfs_ioctl_buf {
    void*     kbuf;    // 内核 staging 缓冲
    uint32_t  len;     // kbuf 可用字节数
    uint32_t* out_len; // 输出字节数，可 nullptr
};
```

| 现接口（参数数 / 当前行号） | 收敛后签名（参数数） | 结构/语义 | 错误契约与调用点影响面 |
|---|---|---|---|
| `vfs_open(view, base, path, flags, mode, out)` (6, line 324) | `int vfs_open(vfs_view_t* view, const vfs_path_at_t& at, const vfs_open_opts& opts, file_t** out)` (4) | `at.base/at.path`；`opts.flags/mode`（`mode` 仍仅 O_CREAT 用） | 成功 0 且 `*out` 带 1 引用；失败负 errno（`-EINVAL/-EOPNOTSUPP/-ENOENT/-EISDIR/-ENOTDIR/-EEXIST/-ELOOP/-ENODEV/-ENOMEM` 及后端透传），`*out=nullptr`、无 dentry 残留变化；**调用面最大**：约 161 引用 / 23 文件（`src/user/*`、`src/kshell_v2/*`、`src/vfs/*`、`src/fs/bdev/*`、`src/net/*`、`src/arch/...` 固件读、`tests/host/*`），全部机械改 `{base, path}` 与 `{flags, mode}` |
| `open_locked(view, base, path, flags, mode, out)` (6, line 115，内部) | `int open_locked(vfs_view_t* view, const vfs_path_at_t& at, const vfs_open_opts& opts, file_t** out)` (4) | 同上 | 仅 `open.cpp` 内 3 处引用；保持调用时已持 `s_vfs_lock` 的前置契约 |
| `vfs_mknod(view, base, path, mode, rdev)` (5, line 405) | `int vfs_mknod(vfs_view_t* view, const vfs_path_at_t& at, uint32_t mode, uint32_t rdev)` (4) | 只合并 base/path | 成功 0；失败负 errno（类型白名单 `-EOPNOTSUPP`、名字/存在性/后端透传）；`src/user/syscall.cpp`(1)、`src/fs/bdev/bdev_devnodes.cpp`(1)、`tests/host/{tmpfs_host_test,bdev_vfs_host_test}.cpp` |
| `vfs_stat(view, base, path, flags, out)` (5, line 655) | `int vfs_stat(vfs_view_t* view, const vfs_path_at_t& at, uint32_t flags, sparrow_stat* out)` (4) | 只合并 base/path；`at.path` 可为 `nullptr`/`""`（AT_EMPTY_PATH 语义） | 成功 0 且填 `*out`；失败负 errno（`-EINVAL/-ENOENT/-ENOTDIR/-ENAMETOOLONG/-ELOOP` 等）；`src/user/syscall.cpp`(2)、`src/vfs/kshell_fs_commands.cpp`(2)、`src/kshell_v2/kshell_v2_screen.cpp`(4)、`tests/host/tmpfs_host_test.cpp` |
| `vfs_set_owner(view, base, path, uid, gid)` (5, line 692) | `int vfs_set_owner(vfs_view_t* view, const vfs_path_at_t& at, uint32_t uid, uint32_t gid)` (4) | 只合并 base/path | 成功 0；失败负 errno（`-EINVAL/-ENOENT` 及 walk 透传）；`src/vfs/initramfs_dissolve.cpp`(5) |
| `vfs_fallocate(view, base, path, mode, off, len)` (6, line 813) | `int vfs_fallocate(vfs_view_t* view, const vfs_path_at_t& at, const vfs_falloc_spec& spec)` (3) | `spec` 对应已有 `fallocate_args_check(mode,off,len)` 参数组 | 成功 0；失败参数 `-EOPNOTSUPP/-EINVAL/-EFBIG`、类型/后端 `-EISDIR/-ENODEV/-EOPNOTSUPP` 及 walk 透传；`tests/host/{tmpfs_host_test,s3a_borrow_host_test,s4_closeout_host_test}.cpp` 约 32 引用；src 当前无直接调用（syscall 走 `vfs_fallocate_at`，fd 版 4 参数合规不改） |
| `vfs_ioctl_kbuf(f, cmd, kbuf, len, out_len)` (5, line 966) | `int vfs_ioctl_kbuf(file_t* f, uint32_t cmd, const vfs_ioctl_buf& buf)` (3)（或 `vfs_ioctl_buf*`） | `buf.kbuf/len/out_len`；`out_len` 可空 | 成功由后端返回 0（或后端约定非负）/失败负 errno；参数 `-EINVAL`、无回调 `-ENOTTY`；`src/user/syscall.cpp`(1)、`tests/host/bdev_vfs_host_test.cpp`(6) |

- 契约注释：各头文件声明处补充/更新成功值、负 errno 集合、失败副作用（`vfs_open` `*out=nullptr`；`vfs_stat/set_owner` 失败不写 out / 不改 owner；不新增可重试承诺，仅写现有语义）；不改任何 errno 取值或优先级。
- `vfs_ioctl_kbuf` 用 `vfs_ioctl_buf*` 更自然（原实现判断 `out_len != nullptr`）；传指针时 `out_len` 仍可为空，语义不变；若用 const 值传，`void* kbuf` 仍可变但 `out_len` 指针可变，C++ 下值传递也可编译，推荐指针版本与可变出参风格一致。

**Commit**：
- C7（参数收敛）`vfs/open: 收敛 open/mknod/stat/set_owner/fallocate/ioctl 参数`（可拆 C7a `open` + C7b 其余小接口；都依赖 `vfs_path_at_t`，推荐同主题或两小 commit，不混重构）。
- 如后续 `open.cpp` 超过 1000 行，另开纯移动 commit 拆文件，**不在本批预做**。

**验证**：`run_vfs_host`、`run_tmpfs_host`、`run_bdev_host`、`run_bdev_vfs_host`、`run_bdev_nvme_fixture_host`、`run_inode_private_link_host`、`run_s3a_borrow_host`、`run_s4_closeout_host`；build + TCG。风险：`vfs_open` 调用面广，必须统一 codemod 后逐文件编译检查参数顺序；`vfs_stat` 的 `AT_EMPTY_PATH` 分支与 `vfs_fallocate` 的参数错误优先级不得改动。

---

## 5. `src/vfs/namespace.cpp`（500 行：6 个函数参数 >4）

语义集中（rename/link/symlink/readlink 事务），不拆文件；错误语言已是负 errno。配合 `vfs_path_at_t`：

- 内部输出结构：`struct ns_parent_ref { vfs_parent_result parent; superblock_t* sb; };`
- `resolve_parent_sb(vfs_view_t* view, const path_t* base, const char* path, path_t* out_parent, const char** out_name, uint16_t* out_len, superblock_t** out_sb)`（line 67，7）
  → `int resolve_parent_sb(vfs_view_t* view, const vfs_path_at_t& at, ns_parent_ref* out)`（3）；内部仍调 `vfs_path_parent(view, at, &out->parent)`，"."/".." → `-EINVAL` 并 `path_put`，与 `out->sb = out->parent.parent.mnt->mnt_sb` 顺序不变。
- `rename_locked`（line 83，6）→ `int rename_locked(vfs_view_t* view, const vfs_path_at_t& old_at, const vfs_path_at_t& new_at, uint32_t flags)`（4）；成功 0 或负 errno（`-EINVAL/-ENOENT/-EEXIST/-EXDEV/-EBUSY/-ENOTDIR/-EISDIR/-EOPNOTSUPP/-ENOMEM` 等），失败不改 dentry；`d_move` 名字副本所有权转移语义不变。
- `link_locked`（line 214，5）→ `int link_locked(vfs_view_t* view, const vfs_path_at_t& old_at, const vfs_path_at_t& new_at)`（3）；错误集 `-ENOENT/-EEXIST/-EPERM/-EMLINK/-EXDEV/-EINVAL/-ENOMEM/-EOPNOTSUPP` 等。
- 公共 `vfs_rename`（line 308，6）→ `int vfs_rename(vfs_view_t* view, const vfs_path_at_t& old_at, const vfs_path_at_t& new_at, uint32_t flags)`（4）；
- 公共 `vfs_link`（line 348，5）→ `int vfs_link(vfs_view_t* view, const vfs_path_at_t& old_at, const vfs_path_at_t& new_at)`（3）；
- 公共 `vfs_readlink`（line 469，5）→ `int vfs_readlink(vfs_view_t* view, const vfs_path_at_t& at, char* buf, uint32_t bufsiz)`（4）；成功返回拷贝字节数（≥0，不追加 NUL），失败负 errno（`-EINVAL/-ENOENT/-ELOOP/-EOPNOTSUPP` 等）。
- 保持：rename 两侧父目录预检/复检、挂载点保护、`d_drop` + `d_move` 所有权转移；`link_locked` 的 `vfs_inode_get` + `d_instantiate/d_add` 顺序；`vfs_symlink` 当前 4 参数合规，本批不改签名（记录为后续统一候选项）。

**Commit**：C6（参数收敛）`vfs/namespace: rename/link/readlink 及内部事务参数收敛为 vfs_path_at_t`。同步 `src/include/vfs/namespace.h`、`src/user/syscall.cpp`（rename/link/readlink 各 1~3 处）、`tests/host/tmpfs_host_test.cpp` 约 24+12+7 引用。

**验证**：`run_tmpfs_host`（命名空间语义覆盖最全）+ `run_vfs_host` + build + TCG。风险：`resolve_parent_sb` 结构初始化顺序需保持“失败时 parent 清空、name/name_len 清零”；rename/link 失败路径不能漏 `path_put`。

---

## 6. `src/vfs/cwd.cpp`（160 行：2 个公共接口参数 5）

`vfs_path_to_string`（line 91）与 `vfs_getcwd`（line 156）共享 `(buf, size, out_len)` 参数组，用输出缓冲描述结构收敛：

```cpp
struct vfs_path_buf {
    char*    data;  // 调用方缓冲
    uint64_t size;  // 输入：容量（字节，含 NUL）
    uint64_t len;   // 输出：成功=写入字节数（含 NUL）；-ERANGE=所需字节数
};
```

- `int vfs_path_to_string(const vfs_view_t* view, const path_t& p, vfs_path_buf* out)`：5 → 3；
- `int vfs_getcwd(const vfs_view_t* view, const path_t& cwd, vfs_path_buf* out)`：5 → 3（薄转发不变）。
- 语义/契约：成功 0，`out->len`=写入字节数（含 NUL）；失败负 errno：`-EINVAL`（view/buf/out 空或内部不变量破裂）、`-ENOENT`（路径空或不属于 view）、`-ELOOP`（父链异常）、`-ERANGE`（`data` 容量不足，`out->len` 写所需字节数含 NUL）；失败副作用仅 `out->len`（成功前初值 0，量长后 ERANGE 写所需值），不修改 `data` 超过容量。原 `out_len` 可 nullptr，改结构后 `out` 必填指针（调用方均传真实缓冲），实现需保留 `out->data` 空值 `-EINVAL`。
- 调用点影响：`src/include/vfs/cwd.h`、`src/vfs/cwd.cpp`、`src/vfs/kshell_cwd.cpp`（`get()` 内部打包并把结果 `out.len` 回写 `*out_len`，保持 `kshell_cwd::get(char*, uint64_t, uint64_t*)` 上层签名不变）、`src/user/syscall.cpp`（`do_getcwd` 1 处）、`src/user/kshell_proc_commands.cpp`（1 处）、`tests/host/tmpfs_host_test.cpp`（wrapper 2 处）。`vfs_chdir` 4 参数合规，不改。

**Commit**：C12（参数收敛）`vfs/cwd: 路径拼串接口收敛为 vfs_path_buf`。  
**验证**：`run_tmpfs_host` + `run_bdev_vfs_host` + build + TCG；重点 getcwd 跨子挂载、`-ERANGE` 所需长度、根路径 `/` 分支。

---

## 7. `src/vfs/inode_host.cpp`（461 行：2 个接口参数 5/7；分支均 38 未超 40、嵌套均 3 未超 4）

- `vfs_inode_host_page_load_or_found(h, ino, off, int* out_rc, bool* out_hit)`（line 92，5 参数；169 行 / 分支 38 / 嵌套 3）
  → 输出聚合：
  ```cpp
  struct vfs_page_load_result {
      int  rc;   // 0 成功；失败为负 errno（-EINVAL/-EFAULT/-ENOMEM/-EOPNOTSUPP/-EIO）
      bool hit;  // 快路径/竞争胜者命中
  };
  chunk* vfs_inode_host_page_load_or_found(content_host_t* h, inode_t* ino,
                                            uint64_t off, vfs_page_load_result* out);
  ```
  5 → 4。放 `src/include/vfs/inode.h`（紧邻声明）；契约注释更新为现行负 errno 集合（`-EINVAL` 参数/对齐/越 i_size、`-EFAULT` 非驻留、`-ENOMEM` 分配/构建/插入失败、`-EOPNOTSUPP` 后端无 readpage 能力、`-EIO` readpage 失败；成功返回已 pin 的 RESIDENT chunk；失败不产生 pin；`page_miss_alloc` 的 `-ENOSPC/-ENOMEM` 归并 `-ENOMEM`、`-ERANGE/-EINVAL` 归并 `-EINVAL`、其余归并 `-EFAULT`）。调用点仅 `src/vfs/inode_host.cpp`（`inode_host_chunk_load_or_found` 1 处）与 `src/fs/bdev/bdev_host.cpp`（line 128，1 处）；`out` 可要求非空或保留 nullptr 防御（建议 `out==nullptr` 返回 `nullptr` 且不写；调用方传栈上结果）。
- `vfs_inode_premap_resident(as, iv, host, host_off, bytes, vend, prot)`（line 314，7 参数；124 行 / 分支 38 / 嵌套 3）
  → 请求结构：
  ```cpp
  struct vfs_inode_premap_req {
      AddressSpace*    as;        // 目标地址空间
      ummu_interval_t* iv;        // 本次 bind 的 interval（按 host/host_off/bytes 匹配 binding）
      content_host_t*  host;      // CONTENT_INODE 或 CONTENT_BLOCK 宿主
      uint64_t         host_off;  // binding 起始 host 偏移（4K 对齐）
      uint64_t         bytes;     // binding 字节数（4K 对齐）
      uint64_t         vend;      // 区间上界（4K 对齐）
  };
  int vfs_inode_premap_resident(const vfs_inode_premap_req& req, pgaccess prot);
  ```
  7 → 2；契约注释补充：成功 0（best-effort，单块映射失败跳过）、`-EINVAL` 参数非法/klass 不匹配/binding 未找到、`ummu_host_scan_resident` 失败时返回其负 errno（当前实现 `if (n < 0) return n;`）；调用方不得持 `vm.lock`/`host.lock`；已映射块为副作用，不回滚。
- 由于嵌套/分支已低于阈值，本轮无额外重构项；`page_load` 分支 38 离 40 仅 2 点，若后续任何修改使其超线，再单开行为等价 commit 提取 `inode_page_alloc_fill` / `inode_page_insert_locked`，不混进签名 commit。
- 调用点影响：`src/include/vfs/inode.h`、`src/vfs/inode_host.cpp`、`src/fs/bdev/bdev_host.cpp`、`src/user/syscall.cpp`(2)、`tests/host/premap_resident_host_test.cpp`(4)、`tests/host/s3a_borrow_host_test.cpp`(3)、`tests/host/s4_closeout_host_test.cpp`(1)。`premap_resident_host_test.cpp` 改 `vfs_inode_premap_resident({as, iv, &ino.host, 0, N*kPage, iv->vend}, prot)` 风格聚合。

**Commit**：C10（参数收敛）`vfs/inode_host: 页加载输出与提前映射参数结构体化`（推荐拆 C10a page_load、C10b premap 两小 commit 便于 bisect；均不含行为改动，只补契约注释）。  
**验证**：`run_premap_resident_host`、`run_s3a_borrow_host`、`run_s4_closeout_host`、`run_bdev_host`、`run_bdev_vfs_host`、`run_s1_host_state` + build + TCG。风险：`out_hit`/`rc` 语义与 `i_lock > host.lock` 锁序不可改；`bdev_host.cpp` 对 `hit` 计数与 `c == nullptr` 返回 `rc` 的配对。

---

## 8. `src/vfs/initramfs_dissolve.cpp`（591 行：`build_child_path` 5 参数）

`build_child_path(char* path, uint32_t parent_len, const char* name, uint32_t name_len, uint32_t* out_len)`（line 107）为文件内匿名 namespace helper，仅 `scan_tree` / `create_tree` 两处调用；错误均由调用点映射为负 errno（`-ENAMETOOLONG/-EOVERFLOW/-ENOSPC/-EINVAL/-ENOMEM/-EIO`）。

- 引入同文件内小结构 `struct dissolve_name { const char* ptr; uint32_t len; };`（`name_len_checked` 可保持产出 `uint32_t` 再构造，或顺手改为产出 `dissolve_name`，若改动 `name_len_checked` 签名注意仍 ≤4 参数）；
- 签名改 `bool build_child_path(char* path, uint32_t parent_len, dissolve_name name, uint32_t* out_len)`（4 参数）。保留 `path` 堆缓冲、`parent_len`（调用方回溯写 `path[parent_len]='\0'`）与 `out_len`（child_len），语义不混；
- 同步 `scan_tree` / `create_tree` 调用点；根路径 "/" 特判、`VFS_PATH_MAX` 溢出守卫、NUL 写入顺序与失败返回 `false` 不变；
- `initramfs_dissolve` / `initramfs_release` 参数均 1 合规，不拆文件；当前均返回标准负 errno，不改错误分支。

**Commit**：C13（参数收敛）`vfs/initramfs_dissolve: build_child_path 收敛名字结构`。  
**验证**：build + TCG 启动（串口 `[vfs] initramfs dissolved: ...` 与 `[vfs] initramfs released: ...` 锚点）；`initramfs_parser_test` 若只测解析器则说明行为未触达构建路径，重点看 TCG 启动 fail-closed 与日志。

---

## 9. `src/vfs/kshell_view.cpp`（261 行：`read_knob` 5 参数）

`read_knob(const char* key, uint64_t def, int lo, int hi, bool* used_knob = nullptr)`（line 71）仅本文件 2 处调用；`vfs_kshell_view_root_init` / `_stdio_init` / `_init` 已返回负 errno（`-ENOMEM/-EINVAL` 等）。

- 引入 `struct knob_bounds { int lo; int hi; };`（语义：boot.cfg 旋钮合法范围）；
- 签名 `uint64_t read_knob(const char* key, uint64_t def, knob_bounds bounds, bool* used_knob = nullptr)`（4 参数）；
- 调用点：`vfs.kshell.max_pages` 传 `{1, KNOB_HI}` + `&acclaim_from_knob`；`max_inodes` 传 `{1, KNOB_HI}`；非法值 WARNING 与缺省回退逐字不变；
- 其余函数参数/长度合规，不拆文件。

**Commit**：C14（参数收敛）`vfs/kshell_view: read_knob 范围参数结构体化`。  
**验证**：build + TCG 启动日志（`[vfs] kshell_view root ready ...` 与 `stdio ready`）；确认 limits/溶解预算读值一致。

---

## 10. `src/vfs/writeback.cpp`（357 行：`wb_collect_locked` 5 参数）

`wb_collect_locked(content_host_t* host, uint64_t t_hi, uint64_t* cursor, wb_snap* out, uint32_t cap)`（line 49）是匿名 namespace 内部 helper，仅 `vfs_host_writeback_range` 1 处调用；`vfs_host_*` 接口已返回负 errno（`-EINVAL/-EIO/-EFAULT/-EOPNOTSUPP` 等）且有契约注释。

- 定义本文件内批量快照结构：
  ```cpp
  struct wb_batch {
      wb_snap  items[kWritebackBatch];
      uint32_t count;
  };
  ```
- 签名改 `uint32_t wb_collect_locked(content_host_t* host, uint64_t t_hi, uint64_t* cursor, wb_batch* batch)`（4 参数；`cap` 唯一实参就是 `kWritebackBatch`，由结构容量固定）。
- 调用点改栈上 `wb_batch batch{};` → `uint32_t n = wb_collect_locked(host, t_hi, &cursor, &batch);`；`c.order()>18`、`real_address==0`、dirty/writeback 过滤、pin++、cursor 前进与早停语义逐字不变；
- 其余 `vfs_host_evict_chunk` / `vfs_host_writeback_range` / `msync` / `note_writable` 参数 ≤4 且无长度/嵌套违规，不重构。

**Commit**：C11（参数收敛）`vfs/writeback: wb_collect_locked 收敛批量快照结构`。  
**验证**：`run_s1_host_state`（回写/驱逐状态机主测）+ `run_bdev_vfs_host` + build + TCG。

---

## 11. 头文件、错误契约与构建系统同步清单

1. **公共头（同一 commit 与实现一起改）**：
   - `src/include/vfs/path.h`：新增 `vfs_path_at_t { const path_t* base; const char* path; }`；说明只用于本轮收敛接口，不迫使既合规接口改签名。
   - `src/include/vfs/namei.h`：`vfs_path_walk` / `vfs_path_parent` 新签名 + `vfs_parent_result` 定义；更新契约注释（成功 out 引用归属、失败 errno 集合、`out` 清零/无副作用）。
   - `src/include/vfs/open.h`：`vfs_open`/`vfs_mknod`/`vfs_stat`/`vfs_set_owner`/`vfs_fallocate`/`vfs_ioctl_kbuf` 新签名 + `vfs_open_opts`/`vfs_falloc_spec`/`vfs_ioctl_buf`；补充每个接口成功值、负 errno 集合、失败副作用（`*out=nullptr`、不改状态）；`vfs_ioctl` 旧 3 参数兼容接口不改。
   - `src/include/vfs/namespace.h`：`vfs_rename`/`vfs_link`/`vfs_readlink` 新签名与契约注释；`vfs_symlink` 保持 4 参数不动。
   - `src/include/vfs/private_file.h`：`private_file_window { source_off, file_bytes, window_bytes }` + `int vfs_private_file_create(inode_t*, const private_file_window&, private_file_mode_t, content_host_t**)`；`vfs_premap_window { as, vbase, bytes, vend }` + `int vfs_private_premap_resident(private_file_t*, const vfs_premap_window&, pgaccess)`；保留/补全「成功返回值、负 errno 集合（含现有扫描错误透传）、可重试/不可重试与失败副作用」注释；不引入任何 KURD 符号。
   - `src/include/vfs/cwd.h`：`vfs_path_buf { data, size, len }` + `vfs_path_to_string`/`vfs_getcwd` 新签名与错误/副作用契约；`vfs_chdir` 不变。
   - `src/include/vfs/inode.h`：`vfs_page_load_result { int rc; bool hit; }` + `vfs_inode_host_page_load_or_found(..., vfs_page_load_result*)`；`vfs_inode_premap_req { as, iv, host, host_off, bytes, vend }` + `vfs_inode_premap_resident(const vfs_inode_premap_req&, pgaccess)`；契约注释列出现行负 errno 集合与 best-effort 副作用；`vfs_private_invalidate_borrowed_range` 3 参数不变（可补负 errno 契约）。
   - 所有新结构只含原参数对应的字段，不在结构里塞控制流/隐藏状态；不新增自造错误码/旧返回类型。
2. **构建与测试链接**：
   - `src/vfs/CMakeLists.txt`：C1 把新增 `private_file_borrow.cpp` / `private_file_load.cpp` / `private_file_cow.cpp` / `private_file_premap.cpp` 加入 `Vfs_SOURCE`（保持 `OBJECT` 库与 `-mgeneral-regs-only` 等选项不变）。
   - `tests/host/Makefile`：所有 `../../src/vfs/private_file.o` 列表（`VFS_OBJS`、`TMPFS_OBJS`、`PREMARK_OBJS`、S1/S3A/S3B/S4/INODE_PRIV/BDEV_* 等）补齐私有子对象；建议定义 `VFS_PRIV_OBJS = private_file.o private_file_borrow.o private_file_load.o private_file_cow.o private_file_premap.o` 并在各测试变量中引用，避免下次拆分漏列；该 Makefile 头依赖 wildcard `src/include/vfs/*.h` 会自动覆盖公共头改动。
   - `src/vfs/private_file_internal.h` 仅 `src/vfs/` 内部相对 include（`#include "private_file_internal.h"`），不加入 `src/include/` 公共头。
3. **调用点机械替换**：各参数收敛 commit 用脚本批量构造 `{base, path}` / `{flags, mode}` 等聚合后**逐 TU 编译**，commit message 记录影响文件/调用点；禁止把功能改动混入。

---

## 12. 参数 >4 全量 28 接口对照总表（逐项确认无遗漏）

| # | 文件 / 位置 | 函数 | 原参数 | 目标 | 结构体 / 策略 | 错误契约要点（现行 → 收敛后注释保持） |
|---:|---|---|---:|---:|---|---|
| 1 | `cwd.cpp:91` | `vfs_path_to_string` | 5 | 3 | `vfs_path_buf{data,size,len}` | 0 成功；`-EINVAL/-ENOENT/-ELOOP/-ERANGE`；ERANGE 写所需长度 |
| 2 | `cwd.cpp:156` | `vfs_getcwd` | 5 | 3 | 同上薄转发 | 同 path_to_string |
| 3 | `initramfs_dissolve.cpp:107` | `build_child_path` | 5 | 4 | 内部 `dissolve_name{ptr,len}` | 内部 helper：true 成功 / false 超 `VFS_PATH_MAX` |
| 4 | `inode_host.cpp:92` | `vfs_inode_host_page_load_or_found` | 5 | 4 | `vfs_page_load_result{int rc; bool hit;}` | 返回 chunk*；`rc=0` 或 `-EINVAL/-EFAULT/-ENOMEM/-EOPNOTSUPP/-EIO`；失败不 pin、不插树 |
| 5 | `inode_host.cpp:314` | `vfs_inode_premap_resident` | 7 | 2 | `vfs_inode_premap_req{as,iv,host,host_off,bytes,vend}` + `prot` | 0 best-effort；`-EINVAL`；scan 负 errno 透传；已映射块不回滚 |
| 6 | `kshell_fs_commands.cpp:81` | `require_view_and_base` | 6 | 3 | `fs_cmd_ctx{name,out,view,base}` + `path,int* err` | 成功 true；失败已打印并写负 errno（无 view / 无会话 cwd → `-ENOENT`），不修改全局 |
| 7 | `kshell_fs_commands.cpp:103` | `parse_required_path` | 6 | 4 | `line + fs_cmd_ctx& + fs_path_arg* + int* err` | usage/empty `-EINVAL`，超长/拷贝失败 `-ENAMETOOLONG`；失败路径缓冲不可用，仅打印写 err |
| 8 | `kshell_view.cpp:71` | `read_knob` | 5 | 4 | 内部 `knob_bounds{lo,hi}` | 返回旋钮值或默认 `def`；非法打印 WARNING 并回退；`used_knob` 可空 |
| 9 | `namei.cpp:87` | `follow_symlink` | 6 | 4 | 内部 `walk_state& + cur + rest + out` | 成功 0 写 out；失败 `-ENOENT/-ENOTDIR/-ENAMETOOLONG/-ELOOP/-ENOMEM/-EINVAL/-EOPNOTSUPP`；消费 cur 并配对 put |
| 10 | `namei.cpp:167` | `walk_impl` | 6 | 2 | 内部 `walk_state& + out` | 同 walk 错误集；失败 `*out` 不变/已清，引用成对放 |
| 11 | `namei.cpp:356` | `vfs_path_walk` | 5 | 4 | `view + vfs_path_at_t{base,path} + flags + out` | 0 且 *out 带引用；`-EINVAL/-ENOENT/-ENOTDIR/-ENAMETOOLONG/-ELOOP/-ENOMEM/-EOPNOTSUPP`；失败不持引用 |
| 12 | `namei.cpp:369` | `vfs_path_parent` | 6 | 3 | `view + vfs_path_at_t + vfs_parent_result*{parent,name,name_len}` | 0 且 parent 带引用/name 指入 at.path；`-EINVAL/-ENOENT/-ENOTDIR/-ENAMETOOLONG` 等；失败 out 清零 |
| 13 | `namespace.cpp:67` | `resolve_parent_sb` | 7 | 3 | `view + at + ns_parent_ref{parent,sb}`（内部） | 透传 parent errno；"."/".." → `-EINVAL` 并 put；失败不写 sb |
| 14 | `namespace.cpp:83` | `rename_locked` | 6 | 4 | `view + old_at + new_at + flags` | 0 / `-EINVAL/-ENOENT/-EEXIST/-EXDEV/-EBUSY/-ENOTDIR/-EISDIR/-EOPNOTSUPP/-ENOMEM` 等；失败不改 dentry |
| 15 | `namespace.cpp:214` | `link_locked` | 5 | 3 | `view + old_at + new_at` | 0 / `-EINVAL/-ENOENT/-EEXIST/-EPERM/-EMLINK/-EXDEV/-ENOMEM/-EOPNOTSUPP` 等；失败负项原样 |
| 16 | `namespace.cpp:308` | `vfs_rename` | 6 | 4 | `view + old_at + new_at + flags` | 同 rename_locked；flags 白名单外 `-EOPNOTSUPP`；跨 sb `-EXDEV` |
| 17 | `namespace.cpp:348` | `vfs_link` | 5 | 3 | `view + old_at + new_at` | 同 link_locked |
| 18 | `namespace.cpp:469` | `vfs_readlink` | 5 | 4 | `view + at + buf + bufsiz` | 成功 ≥0 字节数（不追加 NUL）；`-EINVAL/-ENOENT/-EOPNOTSUPP` 等；不跟随最终 LNK |
| 19 | `open.cpp:115` | `open_locked` | 6 | 4 | `view + at + vfs_open_opts{flags,mode} + out`（内部） | 已持 `s_vfs_lock` 前置；同 vfs_open 错误集；失败 `*out=nullptr` |
| 20 | `open.cpp:324` | `vfs_open` | 6 | 4 | 同上 | 0 且 *out 带 1 引用；`-EINVAL/-EOPNOTSUPP/-ENOENT/-EISDIR/-ENOTDIR/-EEXIST/-ELOOP/-ENODEV/-ENOMEM` 等；失败 `*out=nullptr` |
| 21 | `open.cpp:405` | `vfs_mknod` | 5 | 4 | `view + at + mode + rdev` | 0；`-EINVAL/-EOPNOTSUPP/-EEXIST/-ENOENT` 等；失败不建节点 |
| 22 | `open.cpp:655` | `vfs_stat` | 5 | 4 | `view + at + flags + out` | 0 并填 out；`-EINVAL/-ENOENT/-ENOTDIR/-ENAMETOOLONG/-ELOOP` 等；AT_EMPTY_PATH 语义不变 |
| 23 | `open.cpp:692` | `vfs_set_owner` | 5 | 4 | `view + at + uid + gid` | 0；`-EINVAL/-ENOENT` 及 walk 透传；失败不改 owner |
| 24 | `open.cpp:813` | `vfs_fallocate` | 6 | 3 | `view + at + vfs_falloc_spec{mode,off,len}` | 0；`-EOPNOTSUPP/-EINVAL/-EFBIG/-EISDIR/-ENODEV` 等；参数错误优先于 walk |
| 25 | `open.cpp:966` | `vfs_ioctl_kbuf` | 5 | 3 | `f + cmd + vfs_ioctl_buf{kbuf,len,out_len}` | 0/非负按后端；`-EINVAL`（f 空/kbuf 空/len 0）、`-ENOTTY`（无回调） |
| 26 | `private_file.cpp:1026` | `vfs_private_file_create` | 6 | 4 | `src + private_file_window{source_off,file_bytes,window_bytes} + mode + out` | 0 且 *out 带 refcount=1；`-EINVAL` 校验失败、`-ENOMEM` 分配/发布失败；失败 *out=null 且引用/对象全回滚 |
| 27 | `private_file.cpp:1215` | `vfs_private_premap_resident` | 6 | 3 | `pf + vfs_premap_window{as,vbase,bytes,vend} + prot` | 0 best-effort（可能部分映射）；`-EINVAL`；scan 负 errno 当前透传；不持 vm/host lock |
| 28 | `writeback.cpp:49` | `wb_collect_locked` | 5 | 4 | 内部 `wb_batch{items,count}` | 内部 helper；返回本批数量并推进 cursor；不直接对外错误返回 |

> 说明：原表第 6 项 `fs_cmd_err` 已降为 4 参数合规，从 29 项核减为 28 项；上表每项收敛后均须在公共头/匿名 namespace 注释中写明成功值、负 errno 集合、失败副作用与可重试性（仅描述既有语义，不引入新错误码）。所有新提取 helper 也须参数 ≤4，若需 >4 输入则拆成“请求小结构 + 输出小结构”，禁止大而全上下文。

---

## 13. 推荐 commit 序列（每跳可编译 + 验证）

> 总原则：纯移动不改逻辑；行为等价重构不改公共签名；参数收敛不混功能/重构。C5 定义的 `vfs_path_at_t` 是 C6/C7 的前置；当前 HEAD 的负 errno 迁移已落地，本序列不再包含 KURD 迁移步骤。

| 序 | 类型 | 目标 commit（主题） | 主要文件 | 验证 |
|---:|---|---|---|---|
| C0 | 初筛核对（无 commit） | 复核最新指标/调用点清单、基线宿主测试与 build | 只读 | `make -C tests/host run_vfs_host` 等；`scripts/build_image.sh` |
| C1 | 纯移动 | `vfs/private_file: 按语义拆分源文件` | `private_file.cpp` → `_borrow/_load/_cow/_premap.cpp` + `private_file_internal.h`、CMake、tests Makefile | build + `run_vfs_host run_tmpfs_host run_premap_resident_host run_inode_private_link_host run_s3a_borrow_host run_s3b_cow_host run_s4_closeout_host run_s1_host_state run_bdev_*` |
| C2 | 行为等价重构 | `vfs/private_file: 拆解 cow_break 阶段并收敛 release/premap 嵌套` | `private_file_cow.cpp` / `private_file.cpp` / `private_file_premap.cpp` | 同上宿主测试 + TCG（VFS 冒烟）；可拆 C2a/C2b/C2c |
| C3 | 参数收敛 | `vfs/private_file: 创建/提前映射收敛窗口结构体` | `private_file.h`、`private_file.cpp`、`private_file_premap.cpp`、`process_map/syscall`、tests | 同上 + TCG；核对契约注释与新 `-EINVAL/-ENOMEM` 行为 |
| C4 | 行为等价重构 | `vfs/namei: 提取 walk 阶段 helper 与内部 walk_state` | `namei.cpp` | `run_vfs_host run_tmpfs_host` + TCG |
| C5 | 参数收敛 | `vfs/namei: 路径接口收敛 vfs_path_at_t/结果结构` | `path.h`、`namei.h`、`namei.cpp`、全部 callers/tests | `run_vfs_host run_tmpfs_host run_bdev_* run_s3a/s3b/s4` + TCG |
| C6 | 参数收敛 | `vfs/namespace: 事务接口收敛 vfs_path_at_t` | `namespace.h`、`namespace.cpp`、`syscall.cpp`、tmpfs tests | `run_vfs_host run_tmpfs_host` + TCG |
| C7 | 参数收敛 | `vfs/open: open/mknod/stat/set_owner/fallocate/ioctl 参数收敛` | `open.h`、`open.cpp`、全仓 callers、tests | 全部 VFS/bdev/tmpfs host 目标 + build + TCG |
| C8 | 行为等价重构 | `vfs/kshell_fs_commands: 拆解 cmd_ls` | `kshell_fs_commands.cpp` | build + TCG kshell 冒烟（`ls -l`/`ls -alh` 等） |
| C9 | 参数收敛 | `vfs/kshell_fs_commands: 2 个 helper 收敛 fs_cmd_ctx/fs_path_arg` | `kshell_fs_commands.cpp` | build + TCG kshell 冒烟（8 条命令含失败路径 errno/输出对照） |
| C10 | 参数收敛 | `vfs/inode_host: page_load/premap 参数结构体化` | `inode.h`、`inode_host.cpp`、`bdev_host.cpp`、syscall/tests | `run_premap_resident_host run_s3a/s4 run_bdev_host run_bdev_vfs_host run_s1_host_state` + TCG；可拆 C10a/C10b |
| C11 | 参数收敛 | `vfs/writeback: wb_collect_locked 批量结构` | `writeback.cpp` | `run_s1_host_state run_bdev_vfs_host` + TCG |
| C12 | 参数收敛 | `vfs/cwd: 拼串接口收敛 vfs_path_buf` | `cwd.h`、`cwd.cpp`、`kshell_cwd.cpp`、syscall/kshell_proc/tests | `run_tmpfs_host run_bdev_vfs_host` + TCG（pwd/cd/run） |
| C13 | 参数收敛 | `vfs/initramfs_dissolve: build_child_path 名字结构` | `initramfs_dissolve.cpp` | build + TCG 启动日志（dissolved/released） |
| C14 | 参数收敛 | `vfs/kshell_view: read_knob 范围结构` | `kshell_view.cpp` | build + TCG 启动日志（root/stdio ready） |

**每个 commit 的统一验证门槛**：
1. 产物：`scripts/build_image.sh` 成功（固定 `build/kernel/` + Ninja，g++）；按宪法 §1.2 做 `.ltext` 预检（`nm -n build/kernel/kernel.elf | grep -E 'wrmsr_func|_kernel_Init'`、`readelf -SW build/kernel/kernel.elf | grep -E '\.text|\.ltext'` 不应出现 `.ltext`）。
2. 宿主：受影响 `tests/host/Makefile` 目标全部通过（至少覆盖 `run_vfs_host`、`run_tmpfs_host`、`run_premap_resident_host`、`run_inode_private_link_host`、`run_s3a_borrow_host`、`run_s3b_cow_host`、`run_s4_closeout_host`、`run_s1_host_state`、`run_bdev_host`、`run_bdev_vfs_host`、`run_bdev_nvme_fixture_host` 中受影响项）；改 `Makefile` 对象列表的 commit 需跑全 VFS 相关宿主目标而非单个。
3. 运行期：VFS/kshell 相关改动跑 `scripts/run/run-ci.sh --accel tcg --cmd '...'`（覆盖 pwd/cd/ls/mkdir/rmdir/touch/rm/cat 与 `run` 的 cwd 规范路径；失败命令核对 `errno_name` 与标准负 errno 分支）；用户态 mmap 路径（private_file / borrow / CoW）按已有 VFS mmap 冒烟流程/实机仓约定脚本复核；必要跳加 `scripts/run/tcg-trace.sh` 抓启动异常。
4. 错误语言门禁：每跳确保无 KURD/`OS_*` 旧符号回潮（`dev_tools/hygiene-check` 已有防回潮门禁），不改动任何接口的负 errno 语义；新增/修改公共头必须包含成功值/负 errno 集合/失败副作用注释。
5. Commit message：按宪法 §七写 what/why、关联批次项与设计方反馈；纯移动 commit 只写“原样搬迁 + 构建列表更新，无行为变化”。

---

## 14. 风险、暂缓/豁免候选

### 14.1 风险清单

| 风险 | 位置 | 缓解 |
|---|---|---|
| 拆分 `private_file.cpp` 漏改某宿主测试链接列表 → 未定义符号或旧 `.o` 错布局 | `tests/host/Makefile` 多组目标、CMake | 抽 `VFS_PRIV_OBJS` 变量；全量跑 VFS 宿主目标；现有 `.o` 规则依赖 wildcard `$(VFS_HDRS)` 已覆盖公共头 |
| CoW 提交锁序 / 延迟退休 / errno 分支改坏 | `private_file_cow_break_impl`、`private_file_release`、`private_file_premap_resident` | C2 仅提取 + 早返回 + lambda 转正，严格保持 `i_lock > source.host.lock > private.host.lock` 与现有 `-EINVAL/-EFAULT/-ENOMEM/-EIO` 落点；s3a/s3b/s4 测试逐跳跑；必要时按阶段拆 C2a–C2c |
| 引用计数泄露（`path_get/put`、`dput`、`vfs_file_put`） | `namei.cpp`、`namespace.cpp`、`kshell_fs_commands.cpp` | helper 原样搬运每个出口 put；重跑 tmpfs host 的 walk/rename/link/symlink 边界用例；禁止调整错误优先级 |
| `vfs_open` 调用面 161 处机械替换出错 | 全仓 callers | codemod 后逐文件 compile；先做 `open` 单独 commit 或拆小批次；保留 `vfs_ioctl` 旧兼容接口不动 |
| 负 errno 契约/输出副作用被重构悄悄改变（如 ERANGE 写 len、stat 写 out、premap 部分映射） | `cwd.cpp`、`open.cpp`、`private_file.cpp`、`inode_host.cpp` | 以当前实现为准补契约注释，不改变错误码与副作用；TCG/宿主用例逐项比对；不新增自造错误码、不引入 `SRC_LOC()` 到成熟 VFS 对外接口 |
| `vfs_private_premap_resident` 头注释与实现不一致（scan 错误透传） | `private_file.h` / `private_file.cpp` | 纯重构阶段不改行为；C3 把注释改为真实行为，如设计方要改变传播语义则另开独立行为 commit 并补测试 |
| 公共头加 `vfs_path_at_t` 引发头依赖/循环 | `path.h` 只依赖 mount | 不在 `path.h` include 上层；结构只含前向指针类型（`path_t*`/`char*`），无新依赖 |
| 拆分后内部头 include 路径在宿主 Makefile 下找不到 | `private_file_internal.h` | 按 `bdev_internal.h` 同目录相对 include 惯例（`#include "private_file_internal.h"`），宿主与内核源同目录编译均可用 |
| `open.cpp` 995 行临近阈值 | `open.cpp` | 本轮不加文件拆分；下一轮新增逻辑前先开纯移动评估 |

### 14.2 暂缓 / 豁免候选

- **本轮无建议豁免项**：VFS 的 1 个超长文件、3 个分支超限函数、4 个嵌套超限函数、28 个参数超限接口均为真实控制/接口问题，不属“纯数据表/大而清晰可保留”特例；`private_file_cow_break_impl` 分支多但非表驱动，不能豁免。
- **已自动消除（无需规划动作）**：`fs_cmd_err` 原 5 参数已因负 errno 迁移变为 4 参数（保持现状）；`vfs_inode_premap_resident` 嵌套已降至 3（仅保留参数 7 的收敛项）；全模块 KURD/OS_* 旧错误树已移除。
- **可暂缓的增强项（非本轮违规）**：
  1. `open.cpp` 目前 995 行未超限，文件拆分暂缓到后续“接近阈值/需新增接口”时再开纯移动 commit；
  2. `open.cpp` 与 `namespace.cpp` 重复的 `name_is_dot_or_dotdot`、`open_target_sb`/`ns_target_sb` 提取合并，留到公共路径 helper 专项；
  3. `vfs_mkdir`/`vfs_unlink`/`vfs_rmdir`/`vfs_truncate`/`vfs_statfs`/`vfs_symlink` 等当前 ≤4 参数路径接口是否统一迁移 `vfs_path_at_t`，留待后续统一，避免本轮爆炸半径过大；
  4. `vfs_inode_host_page_load_or_found` 分支 38、`vfs_private_premap_resident` 分支 39 未超 40，可观察；若后续跨线再提取 helper；
  5. `vfs_private_premap_resident` 扫描错误透传语义是否变更，待设计方拍板，单开行为 commit，不与本批重构混；
  6. `vfs_symlink` 4 参数合规，本轮不改签名。
- **执行优先级建议**：先 C1–C3（唯一超长文件 + 最复杂函数）→ C4–C7（namei/namespace/open 公共接口收敛，影响面最大但机械）→ C10（inode_host）→ C8/C9（kshell 命令层）→ C11–C14（小接口）。涉及 `tests/host/Makefile` 与全仓调用点的 commit 放在宿主/CI 可完整跑的时段，不跨不可编译中间态。
