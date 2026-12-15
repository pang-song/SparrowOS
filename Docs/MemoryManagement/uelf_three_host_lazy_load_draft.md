# uelf 三宿主装载模型与统一 #PF 懒加载（draft）

> 草案 — 2026-12-15
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，设计方一句话即可覆盖。
>
> **后续校准（2026-12-15，mmap 预映射/CoW 合入后）**：设计方拍板 ELF 装载
> 所有 PT_LOAD 的**文件部分**统一走 `private_file_t`（PRIVATE），不再只读整页
> 直绑 `Inode` host；并在装载期对源 inode 现成 RESIDENT 的整页文件页做预先
> 保护性映射（只读 BORROWED alias，可写段写时 CoW；partial/非驻留页留给
> #PF）。原文 §0/D2/§4.2 的旧三窗口口径以 commit 与 `process_map.cpp` 为准。
> 决策上下文进 git log；本文件只写「uelf 的三个 host 窗口、各自
> `chunk_load_or_found`、uexec 只建 UMMU、以及后续 tmpfs 稀疏/换页的空白怎么填」。
>
> 关联：
> - `Docs/MemoryManagement/content_tree_draft.md` §3 / §7.2 / §8（三宿主目标态与
>   uelf 装载表：`Inode` / `private_file_t` / `pure_mem_t`）
> - `Docs/MemoryManagement/h1_de_proxy_draft.md` §4（H1 过渡态：2 段
>   `PM_IMAGE` + `PM_SEED/PM_ZERO`，本文件落地后退役）
> - `Docs/MemoryManagement/swap_design_draft.md`（chunk 状态机、SWAPPED 编码、
>   `page_wait`、kswapd 换出 / #PF 被动换入）
> - `Docs/SparrowOS_user_call/vfs_0_2_0_tmpfs_struct_draft.md`（tmpfs inode 即宿主、
>   `tree.pages` 单真值、max_pages / max_inodes）
> - `Docs/SparrowOS_user_call/linux_static_exec_load_study_draft.md` §4.13–4.15
>   （file 页 / 边界页 / bss 页三页模型）
> - 代码现状：`src/include/ummu/host.h`、`src/include/ummu/content_tree.h`、
>   `src/include/ummu/ensure.h`、`src/ummu/ummu.cpp`、`src/user/process_map.cpp`、
>   `src/user/elf_image.cpp`、`src/user/uexec.cpp`、`src/include/vfs/inode.h`、
>   `src/include/vfs/vfs_types.h`、`src/fs/tmpfs/pages.cpp`

---

## 0. 一句话

> **uelf 装载只建 `ummu_interval_t` + binding：只读整页绑 `Inode` host、文件尾
> 碎屑/可写文件段绑 `private_file_t` host、纯匿名绑 `pure_mem_t` host；装载期不建
> 任何 PTE、不建任何 chunk、不拷贝任何段内容。首次访问一律由 `#PF →
> ummu_faultin_page → host->ops->chunk_load_or_found` 各自按宿主类型懒加载。**
>
> `tmpfs` 的页也归 `Inode` host 的 `chunk_load_or_found` 管：稀疏/大文件缺页时
> 懒分配零页；已换出的 chunk（`SWAPPED`）由同一个入口被动换入。

---

## 1. 设计方已拍板（2026-12-15）

| # | 决策 |
|---|---|
| D1 | 新增独立设计文档（本文件），不再把 uelf 三宿主规则只埋在 `content_tree_draft.md` 一行表里。 |
| D2 | **uelf 装载阶段统一只设置 UMMU**（interval + binding + host 引用），随后**完全依靠 #PF** 通过 `ummu_faultin_page` 加载内容或建立页。装载期不建 PTE、不建 chunk、不预先拷贝段内容。 |
| D3 | `Inode` / `private_file_t` / `pure_mem_t` **各自实现自己的 `chunk_load_or_found`**；UMMU 核心不按 host 类型分支。 |
| D4 | `Inode`（文件页缓存宿主）除了通用查树/状态机，还必须有一个**后端页填充回调**（`inode_ops` 新增）负责「miss 时这页内容从哪来」（tmpfs 是稀疏洞零页；RavenFS 后续是块 I/O）。 |
| D5 | `tmpfs` 后续要纳入同一模型：大/稀疏文件被撑大后，mmap/#PF 触达的页按需懒分配；已换出 chunk 的换回走同一 `chunk_load_or_found` 入口（被动换入）。 |
| D6 | `inode_ops::readpage` 的精确签名/命名与配套读接口 **由 AI 设计**（设计方审查/学习）；本文 §5.4 / §5.6 给出最终方案，不再留为空项。 |
| D7 | `private_file_t` 的声明放 **VFS 侧头文件**（`src/include/vfs/private_file.h`），实现放 VFS 侧 TU；`ummu/host.h` 不再承载具体私有宿主类型定义。 |
| D8 | inode host 与 VFS `i_count` 的双引用协调采用 **`content_host_ops.release` 回调触发销毁检查**（binding 不额外持有 `vfs_inode_get` 引用）。 |
| D9 | 只读段文件尾碎屑页归 **`private_file_t`**；`pure_mem_t` 的 H1 image/seed/blob/copy 过渡代码与字段**要淘汰**，不复活 copy 前缀。 |
| D10 | **inode host 不维护、不读取 `host.window_size`**；inode 宿主的窗口唯一权威是 `inode.i_size`。各宿主在自己的 `content_host_ops` 里解释范围：inode 的 ops 直接忽略 `window_size`，按 `i_size` 校验；`pure_mem_t` / `private_file_t` 仍用固定 `window_size`。`find_binding` / `ummu_bind` 不得再泛化地依赖 `host->window_size`。 |
| D11 | tmpfs `max_pages` 计数口径改为：**该 tmpfs sb 下所有普通文件 content_tree 的逻辑页容量上限 = 驻留内存页 + 已换出页的总和**。新增 chunk（write / fallocate / #PF 稀疏分配）时检查并 +1；truncate / punch / 删除 chunk 时 -1；**swap-out 不减、swap-in 不加**（换出页仍占逻辑容量）。物理帧/swap 槽由 FPA 与 swap 分配器分别统计。 |
| D12 | **raw #PF 上下文绝对禁止睡眠/块 I/O**；允许睡眠的取页/块 I/O/换入只能在 `ummu_fault_default` 经 priv shadow 正路执行（`exceptions_handler.cpp` 已实现该正路，详见 §6）。 |
| D13 | `private_file_t` 播种源读的 C9 = **两个都是**：既不因读洞在源 inode 分配新页，也不向源 inode 回写/回填数据。 |
| D14 | `readpage` / `read_kernel` 的负 errno 失败先用**专用测试期通用错误**（复用现有 UMMU `FETCH_PAGE` 类 KURD 的通用失败 reason，并保留原始 errno 进日志）；**0.2 收尾阶段统一编排清算 KURD**，AI 不自造新模块/事件拓扑。 |
| D15 | 遗留争议项 `release` 回调锁序 / `private_file_t` 字段命名 / i_size 与在途 #PF 收敛细节，等实现到对应切片时再定。 |

> 以下 §2 之后是施工蓝图；标「**建议**」的是本文给出的方案，标「**待拍板**」的
> 需要设计方逐项确认的空白。D6 的 `readpage` 设计由 AI 负责，仍欢迎设计方审核。

---

## 2. 现状与空白（开工前核对）

### 2.1 已落地但仍是 H1 过渡态

- `content_host_ops` 目前只有 `chunk_load_or_found`（`src/include/ummu/host.h`）。
- 唯一宿主实现是 `pure_mem_t`，唯一 ops 实现是 `pure_mem_fault`（`src/ummu/ummu.cpp`），
  它内部用 `UMMU_PROXY_ANON` / `UMMU_PROXY_FILE` 分 anon 与 blob 两支。
- `pure_mem_t` 仍带 `blob_pbase` / `copy_pbase` / `copy_bytes` 过渡字段。
- `ummu_host_put()` 直接 `host_as_pure_mem(host)` 后 `delete`，**只适用于 pure_mem_t**。
- `ummu_host_{image,seed,zero}_create` 仍是 H1 两段装载入口。
- `src/user/process_map.cpp` 仍按 H1 两段构造：front `PM_IMAGE` + back
  `PM_SEED`/`PM_ZERO`，并且 `uexec` / `elf_image.cpp` 仍从
  `asset_names::initramfs` + `initramfs_lookup` 读整份 ELF 到 `PCB.image_pbase`。
- `src/include/ummu/host.h` 只有 `pure_mem_t`；`Inode_t` 只是前向声明占位；
  `private_file_t` 尚未存在。

### 2.2 VFS / tmpfs 现状

- `inode_t` 已经把 `content_host_t host` 放偏移 0、`content_tree tree` 紧随内联
  （`src/include/vfs/inode.h`），但：
  - `host.klass` / `host.ops` / `tree.klass` / `tree.host` 尚未初始化；
  - inode 树没有 publish 到全局存活链（`vfs_types.h` 明确 0.2.0 不 publish，
    避免旧 `host_as_pure_mem` 把 inode 当 pure_mem_t）；
  - `VFS_HOST_KLASS_INODE = 1` 与 `content_tree_draft` 的
    `CONTENT_PRIVATE_FILE = 1` 数值冲突，需要统一 canonical enum。
- `src/fs/tmpfs/pages.cpp` 直接操作 `ino->tree.pages`（自带 `pin_page` /
  `unpin_page` / `alloc_zero_page`），**没有走 `host.ops->chunk_load_or_found`**；
  read/write/fallocate 假定命中 chunk 必为 `RESIDENT`，尚未处理 `SWAPPED` /
  `FAULTING` / 等待队列。
- tmpfs `read()` 对洞填零不分配（保留契约）；`write()` 洞才分配；`truncate()` 扩大只改
  `i_size`，不预分配；`fallocate(0)` 预分配清零页。**mmap/#PF 触达稀疏区时尚未有
  统一的「懒分配零页」入口**。

### 2.3 空白清单（本文要补的）

1. 三个 host 的**精确窗口切分**（RO / RW 文件段、文件尾碎屑、BSS）与 binding 布局；
2. 每个 host 的 `chunk_load_or_found` 语义、锁、pin、失败 KURD；
3. `Inode` 后端页填充回调的签名与 tmpfs / RavenFS 分工；
4. `private_file_t` 的字段、源 inode 生命周期、懒播种（fault 时读源）与零填充；
5. 统一 klass 枚举、host 通用生命周期（`ummu_host_put` 不再假设 pure_mem_t）、
   inode host 与 VFS `i_count` 的双引用协调；
6. tmpfs 页路径（read/write/truncate/fallocate/#PF）如何统一收敛到 inode host；
7. tmpfs 稀疏大文件 #PF 懒分配 + max_pages 预算 + 失败语义；
8. tmpfs 换出 chunk 的换回（SWAPPED / SWAP_IN / page_wait）如何挂进
   `chunk_load_or_found`，以及 `evict` 的归属（后续 swap 切片）。

---

## 3. 规范概念：host / klass / ops

### 3.1 canonical klass（建议：统一到 `ummu/host.h`）

与 `content_tree_draft.md` §3 / §8 对齐，数值固定：

```cpp
enum content_class_t : uint8_t {
    CONTENT_ANON         = 0,  // pure_mem_t：无文件背衬纯匿名
    CONTENT_PRIVATE_FILE = 1,  // private_file_t：有 inode 背衬的私有写段/私有尾页
    CONTENT_INODE        = 2,  // inode_t：文件页缓存（tmpfs / RavenFS）
    CONTENT_BLOCK        = 3,  // 块设备窗口（后续）
};
```

- **删除** `vfs_types.h` 的 `VFS_HOST_KLASS_INODE = 1`，改为引用 canonical enum；
  否则 `klass==1` 会把 private_file/write 段误认成 inode。
- `klass` 与 `ops` 必须在宿主创建路径**同一处**一起设定（C10）。

### 3.2 `content_host_ops` 形态

0.2.1.0 必填只有 `chunk_load_or_found`；`evict/sync/truncate` 不能放空桩（沿用现有
「删掉未实现空桩」口径），到 swap / 页回收切片再用**有真实实现**的成员补上。
建议最终形状：

```cpp
struct content_host_ops {
    /* 必填：get-or-fill + pin。契约同 host.h 现有注释：
     * 成功返回已 pin 的 chunk（*out_kurd = success）；
     * 失败返回 nullptr 并写错误 KURD，不产生 pin；
     * off 必须 4K 对齐且落在该宿主自己的窗口内
     * （pure/private 看 window_size；inode 看 i_size，忽略 window_size）。
     * 允许在用户进程上下文睡眠（后续块 I/O / 换入），但不得持 host.lock 睡眠。 */
    chunk* (*chunk_load_or_found)(content_host_t* h, uint64_t off,
                                  KURD_t* out_kurd);

    /* 以下为后续切片（有真实实现才填，不填空桩）：
     *   KURD_t (*evict)(content_host_t* h, chunk* c);    // anon→swap; file→丢弃/回写
     *   KURD_t (*sync)(content_host_t* h, chunk* c);     // 文件脏页回写
     *   KURD_t (*truncate)(content_host_t* h, ...);      // inode host 专用
     */

    /* host.refcount 归零时的释放钩子（已拍板，D8）：
     *   · pure_mem_t / private_file_t：清树、摘存活链、释放物理帧/swap 槽、
     *     释放宿主对象（private_file_t 还要 vfs_inode_put 源 inode）；
     *   · inode_t：不能 delete inode（VFS 持有 i_count）；只清映射引用，
     *     通知 VFS「宿主引用已归零，可结合 i_count/nlink 决定是否销毁」。 */
    void (*release)(content_host_t* h);

    /* 本宿主的窗口范围校验（D10，可选；nullptr = 按 host.window_size）：
     *   · pure_mem_t / private_file_t：off + len <= host->window_size；
     *   · inode_t：忽略 host->window_size，按 inode->i_size 快照校验；
     * ummu_bind 与 find_binding 不直接读 host->window_size，而是经此处
     * （或由 host 的 chunk_load_or_found 在缺页时复核）判定越界。 */
    bool (*range_ok)(content_host_t* h, uint64_t off, uint64_t len);

    /* 0.2.2 追加（D1/R-01，可选，结构体末尾）：页粒度窗口校验，只由
     * inode_t 提供——仅查 off 4K 对齐与 off+len 无溢出，**不按 i_size 截断**
     * （允许映射最后部分页/超过文件最后页；越 EOF 页由缺页拒绝）。ummu_bind
     * 在 range_ok 失败后回退到本回调；private_file_t 不提供。 */
    bool (*range_page_ok)(content_host_t* h, uint64_t off, uint64_t len);
};
```

- `release == nullptr` 属违约（`ummu_host_put` 归零时必须能释放）；三种宿主各自提供。
- **UMMU 核心不再调用 `host_as_pure_mem()`**；只在 `pure_mem_t` 自己的回调里回投。
  `host_as_pure_mem()` 保留但仅供 `pure_mem_fault` / `pure_mem` 创建/销毁路径使用。

### 3.3 布局纪律

`content_host_t` 必须位于具体宿主偏移 0；树由宿主内联（`pure_mem_t::tree` /
`private_file_t::tree` / `inode_t::tree`）。新增静态断言：

```cpp
static_assert(offsetof(private_file_t, host) == 0, ...);
static_assert(offsetof(inode_t, host) == 0, ...);   // 已有
```

### 3.4 存活链 publish

- `pure_mem_t` / `private_file_t`：创建时字段填完最后一跳 `host_publish()`（沿用现逻辑）。
- `inode_t`：非目录、非特殊设备 inode（REG / LNK，确有页缓存）在 inode 初始化完成后
  publish `ino->tree`；目录与 CHR/BLK 等无页树 inode 不 publish。
  tree 的 `klass = CONTENT_INODE`、`host = &ino->host`；`host.klass = CONTENT_INODE`。
  （目录/设备 inode 的 `host.ops` 可置 nullptr，因其不参与 binding。）

---

## 4. uelf 三窗口映射模型

### 4.1 映射数学（沿用现有 `process_map.cpp`，不变）

```
delta      = p_vaddr & 0xFFF
map_start  = p_vaddr - delta                  // interval / binding 基址（页对齐）
map_off    = p_offset - delta                 // 该页在文件里的偏移（页对齐，congruence）
span_file  = (filesz == 0) ? 0 : delta + filesz
full_file  = span_file & ~0xFFF                // 整页文件部分（字节）
partial    = span_file - full_file             // 文件尾不足一页（0..4095）
pages      = (delta + memsz + 0xFFF) >> 12
seg_bytes  = pages * 4K
```

- 一个 PT_LOAD 仍然**只有一个 `ummu_interval_t`**（`[map_start, map_start+seg_bytes)`，
  权限 `prot` 来自 ELF flags，W+X 允许的口径沿用现有实现）。
- 一个 interval 内按窗口挂 1–3 个 binding，按 vbase 升序；`binding.host_off` 把
  虚拟窗口映到 host 窗口。
- 装载期：**不写 PTE、不建 chunk、不读段数据**；只构造 host（或取 inode host 引用）
  并 `ummu_bind`；全部绑好后设 `iv->fault = ummu_fault_default`。
- 装载期创建 host 的创建引用在 bind 成功后立即 `ummu_host_put`（binding 持绑定引用）；
  绑定失败按现有回滚/统一 teardown 语义。

### 4.2 三宿主 × 段类型（按 `PF_W` 分类，不按 `PF_X`）

| PT_LOAD 情形 | 窗口拆法 | host | 窗口内语义 |
|---|---|---|---|
| **纯 BSS**（`p_filesz == 0`） | 单窗口 `[map_start, +seg_bytes)` | `pure_mem_t`（klass=ANON，ZERO） | 懒零页（order 3→0 自适应） |
| **只读文件段**（`!PF_W`，`span_file > 0`） | ① 文件部分 `[map_start, +used)`（`used = full_file + (partial?4K:0)`）<br>② 纯 BSS 尾巴 `[..+used, +seg_bytes)`（若还有剩余） | ① `private_file_t`（klass=PRIVATE_FILE，`source_off=map_off`，`file_bytes=span_file`，`window_bytes=used`）<br>② `pure_mem_t`（ANON ZERO） | ① 装载期对源 inode 现成 RESIDENT 的整页文件部分建立只读 BORROWED alias 预映射（partial 页跳过）；其余缺页懒播种/回退私有复制，页尾零填充<br>② 懒零页 |
| **可写文件段**（`PF_W`，`span_file > 0`） | 整段一个窗口 `[map_start, +seg_bytes)` | `private_file_t`（klass=PRIVATE_FILE） | 装载期对整页文件部分做只读 BORROWED alias 预映射（写触发 CoW，只进私有 chunk）；源 inode 不因私有写修改；`[span_file, seg_bytes)` 为零页 |

说明：

1. **可写文件段**整段给一个 `private_file_t`，与 `content_tree_draft.md` §7.2 表
   「RW 文件背衬（p_filesz>0）→ private_file_t」一致；不需要再拆 middle/back
   （`private_file_t` 内部按 `file_bytes` 判断页内是否零填充）。
2. **只读段**（校准后）：文件部分整段一个 `private_file_t`，含 partial 尾页；
   整页文件部分在装载期借源 inode resident 页只读罩（多个进程/映射仍共享源
   chunk paddr，但不直接绑 inode host）；**文件尾碎屑页必须私有拷贝并零填充**
   （该页同时含文件尾之后不属于本段的数据，不能直接映射 inode 原页）；
   BSS 尾巴仍归 `pure_mem_t`。
3. 若将来默认构建保证 `p_filesz` 页对齐（P2 默认链接脚本已页对齐），`partial==0`，
   只读段退化为 2 窗口（private_file + zero tail 若有）；但宽松 congruence 样本
   （`ucompat` / `ucongruent`）仍会走到 partial，不能删。
4. **H1 过渡态退役**：本模型落地后删除 `ummu_host_image_create` /
   `ummu_host_seed_create`（及 `pure_mem_t` 的 `blob_pbase` / `copy_*` 字段）；
   `pure_mem_t` 收敛为纯匿名宿主。

### 4.3 装载期步骤（uexec / elf_image 改造）

1. `uexec` 已经通过 `vfs_kshell_view_acquire()` 拿到 `vfs_view_t*`；用它打开
   `/tests/*` 等路径，拿到 `inode_t*`（保持引用到进程 teardown/映射结束）。
2. `elf_image` 改为「**元数据读取器**」：
   - 通过 VFS 内核读 helper 读取 ELF header + program header 表到内核栈/小缓冲；
   - 做现有 ELF 校验（magic/class/machine/PT_LOAD 字段/ congruence / 总大小上限等）；
   - 输出 `load_seg[]` + `entry` + `phdr` 元数据 + **inode 引用**（不再输出
     `image_pbase` / 整份拷贝）。
   - 禁止再访问 `asset_names::initramfs` / `initramfs_lookup` / `image_pbase`。
3. `process_map_segments()` 按 §4.2 建 interval + bindings（全部懒），随后建用户栈
   （`pure_mem_t` zero 8 MiB 窗口，不变）。
4. `PCB.image_pbase` 与 `elf_image_load` 的整文件 FPA 拷贝退场；`process_release_resources`
   释放 inode 引用（`vfs_inode_put`），不再释放 image 物理块。这样 **B4 释放原始
   initramfs 内存** 才有正确性前提（uexec 已完全不依赖原镜像）。

> **已定（D6）**：不复用 `file_ops`，也不伪造临时 `file_t`。新增
> `vfs_inode_read_kernel(ino, off, kbuf, len)`（包 `inode_ops::read_kernel`，
> 见 §5.6），供 loader 读 ELF header/phdr 与 `private_file_t` 播种共用；明确满足
> C9（不分配源页、不回填源缓存、无文件锁/位置副作用）。

---

## 5. 三个 host 的 `chunk_load_or_found` 实现

### 5.1 共同入口协议（沿用 `ummu/ensure.h` / `host.h`）

- 输入 `off` 为 host 窗口内 4K 对齐偏移；返回已 `pin_count+1` 的 `chunk*`。
- 调用方（`ummu_faultin_page`）负责几何裁剪与 `ummu_chunk_map`（写 PTE + map_count +
  解 pin）；host 不碰 PTE / rmap / TLB（C11）。
- **命中驻留**：锁内查 `tree.pages.find(off)`，`state == RESIDENT` 且
  `real_address != 0` → `pin_count++` 返回。
- **命中非驻留**（`SWAPPED` / `FAULTING` / `SWAP_IN` / 带 `SWAPOUT` flag）：
  见 §7 状态机；不得在持 `host.lock` 时等待/睡眠。
- **未命中**：锁外分配物理页 + 填充，锁内二次检查后插入 chunk；若竞争输掉，
  归还本地帧/记录、返回胜者（已 pin）。
- **失败**：返回 nullptr + 错误 KURD；`out_kurd` 必须写（成功也写 success）。
- **锁**：只持 `host.lock` 做树/状态/计数；分配、拷贝、块 I/O、换入/换出均在锁外。
  `host.lock` 内不得调用其它 host 的 ops（见 §5.2 源 inode 读取）。

### 5.2 `pure_mem_t`（现状 + 收敛）

- 仅剩 `ANON` 行为：`pure_mem_fault` 改名 `pure_mem_chunk_load_or_found`；
  删除 `UMMU_PROXY_FILE` / blob 分支与 `blob_pbase` / `copy_pbase` / `copy_bytes`。
- 未命中按 order 3→0 试探分配连续帧、清零、建 chunk（沿用现状）。
- swap 切片后：`SWAPPED` → 换入；`FAULTING`/`SWAP_IN` → 等 `page_wait` 醒来重查；
  `evict` 走 swap-out（`swap_design_draft.md` §6/§7）。
- 栈 / brk / mmap anon / 纯 BSS 全部走它。

### 5.3 `private_file_t`（新类型，有 inode 背衬的私有窗口）

**归属（D7）**：类型声明与 `private_file_t` 的创建/释放/ops 全部放 VFS 侧：
- 头文件：`src/include/vfs/private_file.h`
- 实现：`src/vfs/private_file.cpp`
- `ummu/host.h` 只保留通用的 `content_host_t` / `content_host_ops` 与
  `ummu_host_*` 通用引用计入口；`private_file.h` 自己声明工厂
  `ummu_host_private_file_create(...)` / `private_file_host_ops()`（或归入
  `vfs_private_file_*` 命名族，施工时以团队命名一致为准），不反向污染 UMMU 核心。

**建议布局（放 `vfs/private_file.h`）**：

```cpp
struct private_file_t {
    content_host_t host;          // 偏移 0；klass = CONTENT_PRIVATE_FILE
    content_tree   tree;          // 私有页真相；publish 到存活链
    inode_t*       source_inode;  // 持有 VFS 引用（vfs_inode_get），release 时 put
    uint64_t       source_off;    // 源 inode 内起始字节偏移（页对齐）
    uint64_t       file_bytes;    // 窗口开头多少字节来自源 inode（span_file / partial）
    // host.window_size = 窗口总字节数（seg_bytes 或 4K）
    // ops = &g_private_file_ops
};
```

- 创建：`ummu_host_private_file_create(inode_t* src, uint64_t source_off,
  uint64_t file_bytes, uint64_t window_bytes, KURD_t&)`：
  - 校验 `source_off + file_bytes <= src->i_size`（按 i_lock 读快照）与
    `file_bytes <= window_bytes`；
  - `vfs_inode_get(src)`；分配并真构造 `private_file_t`（`new private_file_t{}`）；
  - 填 fields + klass + ops + publish。**不分配任何 chunk / frame，不读文件内容。**
- `chunk_load_or_found(off)`：
  1. `off` 对齐且在窗口内（`off < window_size`）。
  2. 锁内查树：RESIDENT → pin 返回；SWAPPED → §7 换入；FAULTING/SWAP_IN → 等待；
     未命中 → 走下面。
  3. 未命中：分配 1 页（order=0，user_anonymous），清零整页；
     - 若 `off < file_bytes`：读 `n = min(4096, file_bytes - off)` 字节从源 inode
       的 `source_off + off` 到本页（**不修改/不回填源 inode 页缓存**，见下）；
     - `[n, 4096)` 保持零（文件尾碎屑、BSS 尾部、页内 padding 全零）。
  4. 锁内二次检查插入 chunk（`state=RESIDENT`, `real_address=pa`, `order=0`），
     `pin_count=1` 返回；竞争输了就释放本地帧/记录，返回胜者（已 pin）。
- **源 inode 读取方式（C9 = 两个都是，D13；读接口见 §5.6）**：
  - 用 `inode_ops::read_kernel(ino, off, kbuf, len)`（由 `vfs_inode_read_kernel`
    包装，见 §5.6）逐页把源字节读入本页；语义硬约束：
    - **不分配源页**：tmpfs 读洞直接得 0，绝不因此创建/插入源 inode 的 chunk；
    - **不回填源缓存**：读取只把数据拷给调用方缓冲，不把私有页内容写回/插入源
      inode 页树（RavenFS 后续后端直读设备或只读路径，不污染源 inode 页缓存）；
    - tmpfs 源页若已 `SWAPPED`，`read_kernel` 只允许「换入已有页」来读出既有数据
      （这不属于「为洞分配新页」）；若不能阻塞则返回错误由上层决定；
    - RavenFS 后续：extent → 块 I/O 直接读入 `kbuf`，不建源页缓存记录。
  - **禁止**持有 `private_file_t.host.lock` 去调源 inode 的 helper / ops；
    源读取在锁外完成，再回本 host 锁插入。
- `private_file_t` 内容不写回源 inode（`sync` 无需实现；写段私有）。
- **0.2.2 EOF 模式收口（R-02）**：`private_file_t` 带显式 `private_file_mode_t`
  `{ PRIVATE_FILE_ELF_TAIL = 0, PRIVATE_FILE_USER_MAP = 1 }`。ELF loader 既有
  调用点传 `ELF_TAIL`：`file_bytes` 之外整页仍按 BSS/尾零零页返回；用户文件
  `MAP_PRIVATE` 传 `USER_MAP`：最后部分页 `[file_bytes, align_up(file_bytes))`
  零填充合法，整页落在 `page_off >= align_up(file_bytes)`（含空文件）时
  `chunk_load_or_found` 返回错误 → 走 #PF kill 口径，不得静默给零页。窗口
  边界仍由 `range_ok(window_size)` 校验。
- swap 切片后，`private_file_t` 的 chunk 是 RAM 背衬私有页：`evict` → 换出到 swap；
  换入走同一 `chunk_load_or_found`。`file_bytes` 之外的零页同样可按 anon 换出。

### 5.4 `inode_t` 作为 host（文件页缓存）

**host 字段初始化（VFS 对象层职责）**：

- inode 分配/初始化完成后（REG/LNK）：
  - `ino->host.klass = CONTENT_INODE`；
  - `ino->host.ops = &g_inode_host_ops`；
  - `ino->host.window_size` **忽略/不使用**（D10：inode host 的唯一范围权威是
    `ino->i_size`；不要维护 mirror，也不要在 inode 路径读它）；
  - `ino->tree.klass = CONTENT_INODE; ino->tree.host = &ino->host;`
  - publish 到全局存活链（目录/设备不 publish）。
- inode host 的范围规则（**已拍板 D10，取代之前的 window_size 同步方案**）：
  - inode 的 `content_host_ops.range_ok(h, off, len)` 内读 `ino->i_size` 快照
    （`i_lock`），忽略 `host.window_size`；`ummu_bind` 的 I3 校验走它；
  - `inode_host_chunk_load_or_found` 在每次查/建 chunk 时按当前 `i_size` 复核
    `off < i_size`；
  - `truncate` / `write` 只维护 `i_size`（不改 `host.window_size`）：
    - 扩 `i_size` 后，新映射/binding 与后续 #PF 自然按新 `i_size` 生效；
    - 缩 `i_size` 时释放 `>= align_up(new_size)` 的 chunk、页内尾零化；
    - 仍存活的旧 binding 访问到 `>= i_size` 的页：`chunk_load_or_found` 返回
      错误 KURD，#PF 杀当前进程（等价 SIGBUS，0.2.x 无信号投递）；
  - `find_binding` 只校验 binding 自身的 `[vbase, vbase+bytes)` 与 interval 范围，
    **不再读 `host->window_size`**（见 §3.2 `range_ok` 说明）；越界由 host 的
    `range_ok` / `chunk_load_or_found` 按自己权威口径拒绝。
  - **0.2.2 用户文件映射扩展**：用户 `mmap` 文件 `MAP_SHARED` 直接绑 inode host
    （`host_off=mmap offset`）；`range_ok` 的严格 `off+len <= i_size` 仍用于 ELF/其他
    绑定，越 EOF 的文件 mmap 经 `range_page_ok` 回退放行（仅页对齐/无溢出）；
    `chunk_load_or_found` 仍对 `off >= i_size` 拒绝 → 用户越 EOF/空文件/`offset>=i_size`
    访问走 #PF kill；最后部分页 `[i_size, align_up(i_size))` 尾零合法，shared 写只写
    页缓存不扩展 `i_size`。binding 只增 `host.refcount`（不额外 `vfs_inode_get`），
    close/unlink 后映射存活依赖该引用，unmap/teardown 归零后经
    `inode_host_release → try_destroy` 销毁；`truncate`/`punch_hole` 经
    `ummu_host_unmap_range` 反查全部 shared binding，先撤 PTE/TLB 后释放帧。
    `CONTENT_INODE` sweep 直接返回（共享页缓存保留）。

**`inode_ops` 新增两个回调（D6，AI 设计；完整契约见 §5.6）**：

```cpp
struct inode_ops {
    ...（既有 lookup/create/.../truncate/fallocate/stat）
    /* 页缓存 miss 填充（Inode host 专用）：把 page_off 这一页的内容填进
     * 已分配、已清零的 4K 页 kva（kernel 直映射 VA）。
     *   - 返回 0：页就绪（稀疏洞可原样留零）；
     *   - 返回负 errno：失败。
     * 调用方未持 host.lock；允许睡眠（块 I/O）；不得自己插入 tree.pages。 */
    int (*readpage)(inode_t* ino, uint64_t page_off, void* kva);

    /* 非页缓存副作用的内核区间读（loader / private_file 播种源读用）：
     *   - 从 off 起最多读 len 字节到 kbuf，返回实际读到的字节数（0..len），
     *     失败返回负 errno；到 EOF 可短读；
     *   - 不分配源 inode 页树、不回填/修改源页缓存（C9 两个都是，D13）；
     *   - 允许睡眠（RavenFS 块 I/O）；调用方不持 host.lock。 */
    int64_t (*read_kernel)(inode_t* ino, uint64_t off, void* kbuf, uint64_t len);
};
```

- `tmpfs_inode_ops`：
  - `readpage = tmpfs_readpage`：恒返回 0（kva 已清零；tmpfs 内容都在树里，
    miss 只可能是稀疏洞/truncate 后空洞，页内容即零）；
  - `read_kernel = tmpfs_read_kernel`：逐页查源 `tree.pages`，命中 RESIDENT 拷出、
    命中 SWAPPED 只做既有页换入、未命中（洞）填 0；**绝不建新页/插入源树/回写源页**。
- RavenFS 后续：`readpage` 按 extent 读设备填 `kva`（页缓存页）；`read_kernel`
  直读 extent 到 `kbuf`，不安装源页缓存记录。
- `inode_host_chunk_load_or_found(h, off, out_kurd)`：
  1. 校验 `off` 对齐、`h->klass==CONTENT_INODE`、`off < i_size` 快照（忽略
     `host.window_size`）。
  2. 锁内查 `tree.pages.find(off)`：
     - RESIDENT 且 paddr!=0 → `pin_count++` 返回；
     - SWAPPED / SWAP_IN / SWAPOUT / FAULTING → §7 状态机；
     - 未命中 → 锁外路径。
  3. 未命中（懒分配）：
     - 从 `host.lock` 外分配 1 页（order=0，`user_anonymous`，清零）；
     - 调 `ino->i_op->readpage(ino, off, PHYACC_VA(pa))`；失败则释放帧、写错误 KURD、
       返回 nullptr；
     - 锁内二次检查：若已有 RESIDENT chunk → 用胜者（pin++），释放本地帧；
       若仍无 → `new chunk{}` 填 `in_window_off=off, real_address=pa, order=0,
       state=RESIDENT`，插入树并 `pin_count=1`；插入失败清理；
     - 成功返回已 pin chunk。
  4. **预算**：对 tmpfs，只有「新建 chunk」（逻辑页从无到有）才需要检查/占用
     `max_pages` 容量（D11：驻留 + 已换出总和；`sb->s_lock` 下
     `nr_pages < max_pages`，缺口只补 1 页所以判断 1 页即可）。不足返回
     `-ENOSPC` 类 KURD（包装为 UMMU KURD）；**不**先插入再回滚。
     命中已有 `SWAPPED` chunk 走换入分支时**不占新容量、不检查 max_pages**；
     换入只申请物理帧（物理帧不足是另一类失败）。
- **inode host 的 chunk 权限/写脏**：
  - 文件页通过 mmap 映射时，写 fault 由 PTE 权限/RW 控制；写回的 `DIRTY` 标记与
    `ops->sync` 属后续页缓存/回收切片（tmpfs 无需写回；RavenFS 需要）。
- **inode host 与 tmpfs 页路径的统一（关键空白）**：
  - `tmpfs` 现有 `pin_page` / `alloc_zero_page` / `tmpfs_pages_read/write/truncate/
    fallocate` 都直接摸 `tree.pages`；建议抽出内部公共函数（例如
    `tmpfs_chunk_find_or_create(ino, page_off, create, &chunk, &kurd)`）：
    - `create=false`（`read()` 路径）：查树；命中 RESIDENT pin 返回；命中 SWAPPED
      调换入 helper；未命中返回 nullptr（read 按洞填零，不分配，保持现有契约）；
    - `create=true`（`write()` / `fallocate()` / `#PF` 的 `readpage`-miss 路径）：
      未命中则分配清零页、插入 chunk、计费；命中 SWAPPED 先换入；返回 pin；
    - `inode_host_chunk_load_or_found` 与 `tmpfs` write/fallocate 共用 create=true
      的分配/插入/计费逻辑，避免两份树操作；
    - `truncate` / `punch_hole` 释放 chunk 时按 `state` 分支：RESIDENT 还帧；
      SWAPPED/SWAP_IN 还 swap 槽（SWAP_IN 在途需先等落地，见 swap 草案）；
      `truncate` 缩小先卸 PTE（由 VFS 层持有锁/后续 rmap 流程负责）并清 chunk。
  - 这样 #PF 路径与 syscall read/write 路径共享同一状态机，不会出现
    「syscall 把 SWAPPED 当 RESIDENT map 到 paddr=slot 编码」的 bug。

### 5.5 host 生命周期与 inode 双引用（已拍板 D8）

- `ummu_bind` 对 host `refcount++`；`ummu_unbind` `refcount--`；归零调用
  `host.ops->release(host)`。
- `pure_mem_t` / `private_file_t`：`release` 清 `tree.pages`（按 state 归还帧/槽）、
  摘全局存活链、释放宿主（private_file_t 再 `vfs_inode_put(source_inode)`）。
- `inode_t` 是**双引用**对象，采用 **release 回调触发销毁检查**：
  - VFS `i_count`（dentry/file/path 引用）与 `host.refcount`（UMMU binding 引用）
    共存；**binding 不额外调用 `vfs_inode_get`**；
  - `inode` 销毁条件：`i_count == 0 && i_nlink == 0 && host.refcount == 0`；
  - `inode_host_ops.release(h)` 在 `host.refcount` 归零时被 `ummu` 调用：
    它只做「通知 VFS 做销毁检查」——调 `vfs_inode_try_destroy(ino)`（VFS 内部
    在 `i_lock`/`s_vfs_lock` 约定下重查 `i_count`、`i_nlink`、`host.refcount`，
    全零才走 `s_op->destroy_inode`；否则留 `I_ORPHAN` 等 `vfs_inode_put` 再来）；
  - `inode_host_ops.release` **不能**直接 `delete ino`；实际销毁仍走
    `vfs_inode_put` / `inode_host_release` 汇合的 `vfs_inode_try_destroy` 唯一出口；
  - 锁序：release 回调发生在 host.lock 释放之后（`ummu_host_put` 归零时先放锁
    再调 release），`vfs_inode_try_destroy` 不得反向再取 `host` 相关的
    `vm.lock`；具体取锁顺序需同步 `Docs/LockDiscipline.md`（本跳必须检查）。
  - 这部分涉及 VFS 生命周期与锁序，必须单独小跳并同步锁档案。

---

## 5.6 `inode_ops::readpage` / `read_kernel` 完整设计（D6，AI 设计稿）

设计目标：把「页缓存的页从哪来」与「不触碰页缓存的区间读」彻底分开，避免把
快路径（#PF 页缓存填充）与源读（loader / private_file 播种）搅成同一个回调。

### 5.6.1 `readpage`：页缓存 miss 填充（Inode host 专用）

```cpp
int (*readpage)(inode_t* ino, uint64_t page_off, void* kva);
```

- **调用者**：`inode_host_chunk_load_or_found` 未命中路径；`ino` 是 `host` 所属
  inode；`page_off` 4K 对齐且在 `i_size` 窗口内；`kva` = `PHYACC_VA(pa)`，指向
  调用者刚分配的 **已清零 4K 页**（`obj->host.lock` 未持有）。
- **契约**：
  1. 返回 `0` = 页已填好（`kva` 可保持全零）；返回负 `errno` = 失败（如 `-EIO`）。
  2. 回调只填 `[0, min(4096, i_size - page_off))`；超出当前 `i_size` 的页尾必须保持 0
     （调用者原本已清零，回调不得写脏页尾）。
  3. 稀疏洞：直接返回 0（例如 tmpfs）；不得为洞分配额外内存/页缓存记录。
  4. **不得**插入/修改 `ino->tree.pages`、不得改 `i_size`/时间；chunk 记录由
     `inode_host_chunk_load_or_found` 在回调成功后插入（`host.lock` 内二次检查）。
  5. 允许睡眠（后续块 I/O），但不得持任何自旋锁/关中断；不得取 `s_vfs_lock` /
     `i_rwsem`（避免与 #PF priv 路径形成新锁序）；只用后端自有 I/O 锁（按
     `Docs/LockDiscipline.md` 登记）。
  6. 幂等：两个并发 #PF 对同一页可能都调用 `readpage`；回调不得依赖 chunk 已存在，
     重复执行安全（失败一个丢弃自己的帧即可）。
- **错误映射（D14）**：host 把负 errno 包成一个**专用测试期通用错误**——复用
  现有 UMMU `FETCH_PAGE` 类 KURD 的通用失败 reason（如
  `UMMU_ERR::REASONS::PAGE_NOT_BACKED`），同时在日志里保留原始负 errno 以便定位；
  代码注释标 `TODO(0.2 收尾: KURD 统一编排清算)`。**不自行发明新 module/event/
  reason 拓扑**；0.2 收尾阶段再由设计方统一编排清算 KURD 枚举与映射。
  `#PF` 路径收到错误 KURD 走 `ummu_fault_kill_current`；`user_mem` copy 路径按
  现有口径返回 `-EFAULT`/错误。
- **i_size 并发**：调用前在 `i_lock` 读 `i_size` 快照并确认 `page_off < i_size`；
  回调完成回锁插入前重查 `i_size`——若期间被 truncate 缩到 `page_off` 之外，
  释放本地帧、返回失败（不留下越过 `i_size` 的 chunk）。

### 5.6.2 `read_kernel`：无副作用的内核区间读（loader / 播种源读）

```cpp
int64_t (*read_kernel)(inode_t* ino, uint64_t off, void* kbuf, uint64_t len);
```

- **调用者**：`vfs_inode_read_kernel()` 包装（见下）；用于：
  - `elf_image` 读 ELF header / program header 表（loader 元数据）；
  - `private_file_t::chunk_load_or_found` 懒播种读源文件区间；
  - 未来其它需要「不出现在源页缓存」的内核读。
- **契约**：
  1. 从 `off` 起最多读 `len` 字节到 `kbuf`，返回实际读到的字节数（`0..len`），
     到 EOF 可短读；失败返回负 errno。
  2. **C9 两个都是（D13）**：
     - **不分配源页**：遇到洞（无 chunk）读 0，绝不创建/插入源 inode 的 chunk；
     - **不回填源缓存**：不修改源 inode 页树、不写回/污染源页缓存内容；
       对 RavenFS 后续直接读 extent/块 I/O 到 `kbuf`，不安装源页缓存记录。
  3. 源页已经 `SWAPPED`（数据确实存在，只是不在 RAM）时允许按 swap 协议换入
     已存在的页来读出内容；这不算「为洞分配新页」。若 swap 不可用/失败返回错误。
  4. 允许睡眠（RavenFS 块 I/O / 源页换入）；调用方不持任何 `host.lock` / 自旋锁。
  5. 不推进 `f_pos`、不取 `s_vfs_lock`/`i_rwsem`、不更新 atime（纯数据读 helper；
     VFS 语义层如需时间戳另行处理）。
  6. `off + len` 溢出 → `-EINVAL`/`-EFBIG`（由包装层拦一次，回调也防御）。
- **包装层**（建议头文件 `src/include/vfs/inode_read.h`，实现在 VFS 侧）：

```cpp
/* 校验 ino/i_op/read_kernel 非空；参数/溢出检查；直通 i_op->read_kernel。
 * 失败返回负 errno；成功返回读到的字节数（可能短读）。 */
int64_t vfs_inode_read_kernel(inode_t* ino, uint64_t off,
                              void* kbuf, uint64_t len);
```

  包装层不循环补读（长读由调用方按短读循环），保持与 `file_ops.read` 类似但
  **不依赖 file_t/f_pos** 的简洁语义。

### 5.6.3 tmpfs 的两个实现（本期落地）

- `tmpfs_readpage(ino, page_off, kva)`：
  - tmpfs 的所有内容都在 `ino->tree.pages`；能走到 miss 说明是稀疏洞或 truncate
    后的空洞，`kva` 已清零，**直接返回 0**（不碰树、不分配）。
- `tmpfs_read_kernel(ino, off, kbuf, len)`：
  - 逐页处理 `[off, min(off+len, i_size))`：
    - 锁内查 `tree.pages`：RESIDENT `pin_page` → 锁外 `tmpfs_frame_map` + memcpy →
      锁内 `unpin_page`；
    - 命中 SWAPPED：调用 swap 换入 helper（只换入已有页），再按 RESIDENT 拷贝；
    - 未命中（洞）：目标区域填 0（`__builtin_memset`），**不分配页、不插入 chunk**；
  - 不修改任何源页内容/状态（换入只改状态与帧，不改数据语义），返回实际字节数；
  - 所有锁内操作只持 `host.lock`，memcpy/换入在锁外，遵守 §5.4 锁纪律。

### 5.6.4 RavenFS（后续）

- `readpage`：`page_off` → extent → 块设备读入 `kva`（不足页尾保持 0）；失败返回
  `-EIO` 等；
- `read_kernel`：`off/len` → 按 extent 直接块 I/O 到 `kbuf`（可跨页/跨 extent），
  不安装源页缓存记录、不回填；是 `private_file_t` 播种与 loader 的正式路径。

---

## 6. 统一路径：#PF / user_mem / ummu_faultin_page（D12 正路）

### 6.1 raw #PF 与 priv shadow 的分界（已落地，`exceptions_handler.cpp`）

```
ring3 #PF
  └─ page_fault_handler (raw #PF / 中断上下文)
       · 只做：excstats 记账 → GS 槽取 task/process/vm 自证 → save_user_frame_to_uctx
         → vm 读锁内 find_vaddr / find_binding 快照 → classify_ring3_pf / retry tick
       · 填 t->pf_ctx（vaddr/errcode/t/p/vm/as/interval）
       · 填 t->priv_ctx：rdi=&pf_ctx，rsi=iv->fault（ummu_fault_default）
          iret: rip=ummu_fault_entry_stub, rsp=priv_stack_top-64,
          cs/ss=内核段, rflags=INIT_DEFAULT_RFLAGS(0x202, IF=1)
       · choose=priv; atomic_load() 离开 raw 中断现场
       ✗ 禁止：任何 chunk_load_or_found / ummu_faultin_page / 分配 / 锁等待 /
         块 I/O / swap-in / 睡眠
  └─ priv shadow（task 私有栈，IF=1，正常可调度内核上下文）
       └─ ummu_fault_entry_stub（asm：cld → 栈对齐 → call handler）
            └─ ummu_fault_default (noreturn)
                 └─ ummu_faultin_page(req)   ← user_mem::ensure_page 复用同一核心
                      ├─ req.host->ops->chunk_load_or_found(host, off, &kurd)
                      │    （允许睡眠：块 I/O / swap-in / FAULTING 等待）
                      ├─ 几何裁剪（binding/vend/chunk order）
                      └─ ummu_chunk_map(as, host, chunk, ...) // 写 PTE + map_count + unpin
                 └─ ummu_fault_resume_user() / ummu_fault_kill_current()
```

- **D12 硬约束**：raw #PF 上下文（`page_fault_handler` 内）绝对禁止睡眠/块 I/O/等待；
  所有可阻塞的取页工作必须在 `ummu_fault_default` 的 priv shadow 正路里执行。
  `exceptions_handler.cpp` 当前已经按这个正路实现（保存现场 → 切 `priv_stack` →
  `iret` 到 `ummu_fault_entry_stub`，`IF=1`）；施工时不得把 host 取页逻辑前移到
  raw #PF body，也不得在 `page_fault_handler` 里直接调用 `ummu_faultin_page`。
- priv shadow 中：
  - `chunk_load_or_found` 可以阻塞做 `readpage`（块 I/O）、`SWAP_IN` 换入或
    `FAULTING` 等待；等待必须用**可睡眠等待**（`content_tree.page_wait`），
    **不得持 `host.lock` / `vm.lock` / `AddressSpace::lock` 或任何 IF=0 自旋锁睡眠**；
  - 成功 → `ummu_fault_resume_user` 回用户态重试；失败 → `ummu_fault_kill_current`
    按 KURD 收割当前进程（0.2.x 无信号投递）；不得 panic。
- `user_mem::ensure_page` 走同一 `ummu_faultin_page` 核心；调用它之前必须保证当前
  是在**可睡眠的内核上下文**（syscall shadow / priv shadow，IF=1，不持自旋锁）。
  任何 raw IRQ / #PF 中断体 / IF=0 临界区都不得调用 `ummu_faultin_page` 或
  `chunk_load_or_found`。
- `ummu_fault_default` 不再需要认识具体宿主；`find_binding` 仍按 binding 窗口
  命中，`host_off` 由 binding 给出。
- `ummu_faultin_page` 其它契约：
  - 一个 chunk 覆盖 `2^order` 页时按 binding/vend 裁剪；Inode/private_file 首版
    `order=0`，pure_mem anon 默认 order 3→0；
  - `chunk_load_or_found` 失败 KURD 原样透传；#PF 侧按现有
    `ummu_fault_kill_current` 收割，user_mem copy 路径按现有口径返回 EFAULT/错误。

---

## 7. tmpfs 换出 chunk 换回 & 稀疏大文件 #PF 懒分配

### 7.1 chunk 状态机（引用 `swap_design_draft.md`，不重复定义）

本切片依赖该草案已定的字段/状态：

- `chunk.state`：`RESIDENT` / `SWAPPED` / `FAULTING` / `SWAP_IN`；
- `chunk.flags`：`DIRTY` / `WRITEBACK` / `SWAPOUT` / `REFERENCED` / `UPTODATE`
  （字段扩展按 swap 草案 §4.1 落地前需设计方确认）；
- `chunk.real_address`：`RESIDENT/SWAPOUT` = paddr；`SWAPPED/SWAP_IN` = 槽编码
  `bits[63:56] area_id | bits[55:0] base_slot`；
- `content_tree.page_wait` 等待队列（swap 草案 §4.2）；
- 状态转换与 swap-out/in 步骤完全按 `swap_design_draft.md` §5–§7。

### 7.2 三种 RAM 背衬宿主共用「换入」分支

`pure_mem_t` / `private_file_t` / `tmpfs inode_t` 的 `chunk_load_or_found` 在
查树命中但 `state != RESIDENT` 时走同构逻辑（建议抽成 ummu 内部 helper）：

```
find(off):
  RESIDENT 且无 SWAPOUT flag → pin++ 返回（快路径）
  SWAPOUT flag               → 等换出落地（page_wait）→ 醒来重查
  SWAPPED                    → 换入：
       锁 host: state=SWAP_IN；解出 base_slot；放锁
       分配 2^order 连续帧（失败：回退 state=SWAPPED、写 OOM KURD、返回 nullptr）
       提交 swap 读 I/O（槽 → 帧）
       完成后锁 host: real_address=帧 paddr; state=RESIDENT; 还 swap 槽；放锁
       wake_all(page_wait)
       pin++ 返回
  SWAP_IN / FAULTING         → 睡 page_wait；醒来重查（循环）
  未命中                      → 各宿主自己的首次填充路径（§5）
```

- `ummu_chunk_map` 消费 pin 后照常装 PTE；换入成功后 PTE 重装由 #PF 重试完成。
- `private_file_t` 与 `pure_mem_t` 的页是 RAM 私有页 → `evict` 换出；
  `Inode`：
  - tmpfs inode 页是 RAM 背衬 → `evict` 换出（走此处）；
  - RavenFS 块背衬页 → 干净丢弃 / 脏页 `sync` 写回（不占 swap 槽，`evict` 实现
    在页缓存切片补，不能与 tmpfs 混淆）。

### 7.3 tmpfs 稀疏/大文件 #PF 懒分配

- `truncate` 扩大只改 `i_size`（现状），不建 chunk；`fallocate(0)` 仍按其语义
  预分配清零页（现状）。
- mmap 映射 tmpfs 文件时：
  - binding 覆盖被映射窗口（按 `i_size` 校验），装载期不建页；
  - 首次 `#PF` 命中稀疏洞 → `inode_host_chunk_load_or_found` 未命中分支：
    `tmpfs_readpage` 返回 0（页保持零）→ 插入 RESIDENT 零页 chunk → `max_pages`
    计费 +1；
  - 后续访问命中该 chunk 快路径，不再分配；
  - `max_pages` 不足：`chunk_load_or_found` 返回 `-ENOSPC` KURD，#PF 杀当前进程
    （0.2.x 无 SIGBUS；日志记明），**不**分配半页、**不** panic；
  - `read()` 路径对洞仍填零不分配（保持现有契约）；对已 SWAPPED 页必须换入后读。
- 计费口径（**已拍板 D11：sb 下所有普通文件 content_tree 逻辑页总量 = 驻留 + 已换出**）：
  - `tmpfs_sb_info.nr_pages` = 本 sb 下所有普通文件 inode 的 `content_tree` 中
    chunk 占用的逻辑 4K 页总数（含 `RESIDENT` 与 `SWAPPED`/`SWAP_IN`）；
  - 逻辑页**从无到有**（`write` 洞分配、`fallocate` 预分配、#PF 稀疏懒分配新建
    chunk）时检查上限并 `+1`；逻辑页**从有到无**（truncate / punch_hole 摘除
    chunk、inode 销毁）时 `-1`；
  - **swap-out 不减 `nr_pages`**（chunk 仍在树、数据换到 swap 后端，仍占容量）；
    **swap-in 不加 `nr_pages`**（逻辑页早已计入）；物理帧占用另由 FPA / swap
    分配器统计；
  - `write` / `fallocate` 预算预扫只数「逻辑页缺失」（`find(po)==nullptr`）；
    命中 `SWAPPED` 的页已有逻辑容量，不需要新容量（换入只申请物理帧）；
  - `max_pages` 是**该 tmpfs sb 的文件容量上限**（内存 + 换出总和），与物理内存
    是否够用是两件事：容量够但物理帧不足时，swap-out 腾帧或返回物理分配失败；
    容量满则新增逻辑页直接 `-ENOSPC`。
- 换出/换入测试门槛（后续 swap 切片）：
  - 大稀疏 tmpfs 文件 mmap 后只 touch 少量页 → `nr_pages` 只增 touch 页数；
  - 写满 max_pages 边界 → 下一缺页失败不污染树；
  - 换出后访问 → 被动换入、数据一致、槽归还、`nr_pages` 不变（逻辑容量仍占）；
  - 换出并 truncate 删除页 → 逻辑容量释放，`nr_pages` 回落；
  - 同 sb 多个普通文件共享同一个 `nr_pages` 上限。

---

## 8. 实施切片（每跳可编译 + TCG 绿）

> 与 `vfs_0.2.1_dissolve_prepare.md` 的 B4/B5 关系：本文件落地 uexec 改造后才可
> 安全执行 B4（释放原 initramfs 页）。建议顺序：

| 跳 | 内容 | 说明 |
|---|---|---|
| **H-1** | host 契约收敛：canonical `content_class_t`、`content_host_ops.release`、按 klass 的宿主通用释放、删除 `VFS_HOST_KLASS_INODE` 冲突常量 | 不改行为；补静态断言/审计所有 `host_as_pure_mem` 调用点 |
| **H-2** | `inode_t` host 接线：初始化 host/tree/klass/ops、publish（REG/LNK）、`inode_ops::readpage` + `read_kernel`、`vfs/inode_read.h` 包装、tmpfs 两回调；`range_ok` 按 `i_size`、忽略 `window_size`；`find_binding` 去掉 `host->window_size` 泛化检查 | tmpfs 暂不切页路径；先保证 inode host 可用；D10/D6 |
| **H-3** | tmpfs 页路径收敛到公共 chunk helper：`chunk_load_or_found`、read/write/truncate/punch/fallocate 共用；稀疏大文件 mmap #PF 懒分配 + `max_pages` sb 逻辑页容量计费（驻留+已换出） | 新增 tmpfs 页测试（宿主/kshell）；不改 uexec；D11 |
| **H-4** | `vfs/private_file.h/.cpp`：`private_file_t` + ops（fault 时经 `read_kernel` 懒播种、零填充、不写回、不分配源页）；创建/释放/源 inode 引用；release 回调 | 不改 uexec；D7/D9/D13；可先用 kshell/宿主探针 |
| **H-5** | uexec/elf_image VFS 改造（`vfs_inode_read_kernel` 读元数据）+ `process_map` 三窗口（Inode / private_file_t / pure_mem_t）；删除 H1 image/seed host、blob/copy 字段与 `image_pbase` 路径 | 回归全量 0.0/0.1 测试；之后可做 B4 释放原镜像 |
| **H-6** | swap 切片：chunk 状态/flag/page_wait、tmpfs inode `evict` 换出 + 换入、private/pure 共用换入 helper、swap-in 睡眠上下文 | 依赖 swap_design_draft；D12 正路；同步锁档案 |

每跳遵守：一次逻辑变更一个 commit、不混重构与功能、构建只走
`scripts/build_image.sh`、TCG 判据 `RESULT=KSHELL` + `REASON=MATCH`。

---

## 9. 不变量与验收

### 9.1 结构不变量

1. **装载零页表零页记录**：uelf 装载完成后，interval/binding 已建，PTE 全空，
   三宿主各自 `tree.pages` 为空（除已有共享 inode 缓存页），无 chunk 由装载创建。
2. **host 偏移 0 / 一树一宿主 / klass 与 ops 自洽**；UMMU 核心不出现
   `host_as_pure_mem`（仅 pure_mem 自身使用）。
3. **fault 只产 chunk**：三个 `chunk_load_or_found` 均不写 PTE、不碰 AddressSpace；
   PTE/map_count/TLB 只在 `ummu_chunk_map`/`AddressSpace`。
4. **单宿主互斥 C1**：文件页缓存属于 Inode 树；私有副本属于 private_file_t 树；
   两者物理页不得混指。
5. **只读段共享**（校准后）：同一文件被多个只读映射/多次 uexec 时，文件整页
   由各 `private_file_t` 的 BORROWED alias 借用同一个源 Inode chunk（同一 paddr），
   不因映射次数复制私有帧；写时 CoW 后才分离。
6. **私有段绝不回写源 inode**：private_file_t 的写只改私有 chunk；源 inode 内容不变。
7. **文件尾零填充**：任何 `[filesz, page_end)` 字节（RO 碎屑页、RW 文件尾、BSS）
   读到的必须是 0，不能泄漏文件后续字节。
8. **源 inode 生命周期**：private_file_t 持 `vfs_inode_get`；binding 持 host 引用；
   inode 销毁条件 `i_count==0 && i_nlink==0 && host.refcount==0`。
9. **锁纪律**：`host.lock` 只做树/状态/计数；不在锁内分配、拷贝、I/O、等待、
   调其它 host ops；新增锁/顺序同步 `Docs/LockDiscipline.md`。
10. **tmpfs 洞读不分配**；mmap #PF 命中的稀疏页懒分配且计入 max_pages（该
    sb 下所有普通文件逻辑页总量 = 驻留 + 已换出的容量口径）；预算不足直接失败，
    不半分配。
11. **raw #PF 零睡眠**：`page_fault_handler` 只快照并切 priv shadow；任何
    `chunk_load_or_found` / `ummu_faultin_page` / 块 I/O / swap-in / 睡眠只在
    `ummu_fault_default`（priv shadow，IF=1）或其它可睡眠内核上下文发生。
12. **C9 两个都是**：loader / private_file 播种的 `read_kernel` 既不分配源页，
    也不回填/修改源页缓存。
13. **inode host 只看 `i_size`，忽略 `host.window_size`**：`find_binding` 不读
    `host->window_size`；binding/绑定校验走 host 自己的 `range_ok`；缩小
    `i_size` 后旧 binding 越界访问必须失败，不得读到陈旧页。

### 9.2 验收场景（H-5 收口时至少覆盖）

- 0.0/0.1 全部用户态回归（除既有 AVX-512 例外）与 SCRIPT 回归全绿；
- 同一只读 ELF 段被两个进程/两次映射读取：共享 inode 页缓存（paddr 相同）；
- RW 段写后源文件/VFS inode 内容不变（私有副本）；退出后私有页归还；
- 非页对齐 `ucompat` / `ucongruent`：文件尾碎屑页每字节符合预期，页尾零填充；
- 大稀疏 tmpfs 文件 (`truncate` 撑大) mmap 只 touch 几页：`nr_pages` 只增 touch 页数，
  不 OOM、不预铺全文件；
- 同 sb 多文件共享 max_pages 逻辑容量；换出页仍占容量；truncate 后才释放容量；
- max_pages 边界：下一缺页失败（进程 killed/EFAULT），无泄漏/无半写；
- B4 释放原始 initramfs 页后，uexec 读 `/tests/*` 仍正常（证明已脱离 initramfs asset）。

### 9.3 swap 切片验收（H-6）

- tmpfs 大文件页换出后访问 → 被动换入，数据逐字节一致，槽归还；
- `private_file_t` / `pure_mem_t` anon 页换出/换入同套验证；
- FAULTING/SWAP_IN 并发等待不丢唤醒、不持锁睡眠；失败回滚状态正确。

---

## 10. 已拍板后的遗留细节（非阻塞）

> 原 8 项及后续追问均已拍板并写回 §1 / §5 / §6 / §7（D6–D15）。以下是施工时
> 按切片再定的实现细节，不再阻塞本模型：

1. **KURD**（D14）：`readpage` / `read_kernel` 负 errno 先用**测试期通用错误**
   （复用现有 `FETCH_PAGE` / `PAGE_NOT_BACKED` 类通用失败 KURD，日志保留原始
   errno，代码标 `TODO(0.2 收尾: KURD 统一编排清算)`）；0.2 收尾阶段统一编排
   清算，不提前造枚举拓扑。
2. **`private_file_t` 字段命名**（D15）：类型归属 VFS 侧已定；具体字段名
   （`source_inode` / `source_off` / `file_bytes` 等）在 H-4 实现时再微调。
3. **i_size 与在途 #PF 的竞争**（D10/D15）：inode 宿主唯一大小权威是 `i_size`，
   `window_size` 完全忽略；收敛细节（truncate 更新 `i_size` + 回收 chunk 与同页
   在途 `readpage` 的锁序）在 H-2/H-3 实现时按 `Docs/LockDiscipline.md` 定稿，
   并登记 `i_lock` / `host.lock` / `i_rwsem` 次序。
4. **`release` 回调锁序**（D15）：H-1 落地时再在 `Docs/LockDiscipline.md` 明确
   「host 锁已放 → release → i_lock」并审计 `ummu_host_put` 归零路径。
5. **RavenFS `readpage` / `read_kernel` 的 I/O 切片**：签名/契约已定，实现随
   RavenFS 页缓存切片落地；块 I/O 睡眠只在 priv shadow 正路执行（D12）。

---

## 11. 参考

- `Docs/MemoryManagement/content_tree_draft.md`（§3 宿主类型、§7.2 三宿主装载表、§8 class）
- `Docs/MemoryManagement/h1_de_proxy_draft.md`（H1 两段过渡模型，本文落地后退役）
- `Docs/MemoryManagement/swap_design_draft.md`（状态机/换入换出/等待队列）
- `Docs/MemoryManagement/2026-12-04_对象化页面回收_draft.md`
- `Docs/SparrowOS_user_call/vfs_0_2_0_tmpfs_struct_draft.md`（inode 宿主/页树契约）
- `Docs/SparrowOS_user_call/vfs_0.2.1_dissolve_prepare.md`（B3/B4/B5 顺序与冻结边界）
- `Docs/SparrowOS_user_call/linux_static_exec_load_study_draft.md`（三页模型）
- 代码：`src/include/ummu/{host.h,content_tree.h,chunk.h,ensure.h,ummu.h}`、
  `src/ummu/ummu.cpp`、`src/user/{process_map.cpp,elf_image.cpp,uexec.cpp,ummu_fault_default.cpp}`、
  `src/include/vfs/{inode.h,vfs_types.h}`（新增 `vfs/private_file.h`、
  `vfs/inode_read.h`）、`src/include/fs/tmpfs/tmpfs_inode.h`、`src/fs/tmpfs/pages.cpp`
  - 正路上下文：`src/arch/x86_64/Interrupts/exceptions_handler.cpp`
    （`page_fault_handler` → `priv_ctx` → `ummu_fault_entry.asm` →
    `ummu_fault_default`）
