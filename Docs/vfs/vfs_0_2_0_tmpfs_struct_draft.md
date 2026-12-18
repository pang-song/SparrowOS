# 0.2.0 完全体 tmpfs — 数据结构与功能矩阵设计草案

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 草案 — 2026-12-13 初稿；2026-12-14 0.2.0 全矩阵判绿（draft 仍非契约）。
> **这是 draft，不是契约。** 编译/测试已过，冷却未满，设计方一句话即可覆盖。
> 主文档：`Docs/vfs/vfs_0_2_draft.md`（切片 / 契约矩阵 / 验收口径以主文档为准）。
> 稳定性台账：`Docs/vfs/vfs_stability_ledger_draft.md`。
> 测试命令（独立成册）：`Docs/vfs/tmpfs_test_cmd_draft.md`
> （`tmpfs_test` 私有 view、SPDB 逐条驱动、持久上下文、预分配 `file_t*[256]`
> 测试 fd 表、命令格式）。
> 本文只回答两个问题：**0.2.0 的 tmpfs 完全体长什么形状；由这个形状反推出要交付哪些动作。**
> 方法刻意反过来：**先射箭（结构），再画靶（功能矩阵）**；审核时用两张反向表互证，
> 而不是先列一堆 syscall 再给每个 syscall 补字段。

---

## 0. 怎么审这份稿（给设计方的阅读顺序）

本文不是「实现计划」，是「形状提案」。审核时只看三张互相咬合的表：

| 表 | 位置 | 回答的问题 |
|---|---|---|
| 字段 → 消费者 | §4.1 | 每个字段在 0.2.0 有没有真实主人？有没有为「以后可能用」预留的死字段？ |
| 操作 → 结构读写 | §4.2 | 每个动作需要哪些字段/链/锁？有没有动作找不到承载结构？ |
| RavenFS 形状 → VFS 字段 | §4.3 | 这个形状是不是只对 tmpfs 成立？RavenFS 的 256B packed inode / 552B 名字 / `st_ino=idx+1` 能不能塞进来？ |

三个判据：

1. **字段无主 → 降级或删除**。0.2.0 不消费的字段，标 `[实验]`，验收时转正或删除；
   不为「以后可能」留字段（台账纪律）。
2. **功能无承载 → 形状缺**。任何一个 syscall 语义找不到字段/链/锁，说明结构设计漏了，
   先补结构再谈实现。
3. **只有 tmpfs 能实现 → 可能是后端绑架**。每行都要能指向 RavenFS 的对应形状；
   指不出的，回主文档 §4 标「待观察」。

文中标记沿用台账三档：`[冻]` 契约级不变量 / `[软]` 可改但需决策 / `[实验]` 预期重写。

---

## 1. 0.2.0「完全体」的判据

### 1.1 完全体不是「能 read/write 文件」

0.2.0 的 tmpfs 要作为 RavenFS 完全体的**同能力对照组**先落地。判据是：

1. **命名空间全语义**：`create / mkdir / rmdir / unlink / rename / link / symlink / readlink`，
   包括跨目录 rename、目标替换、目录空检查、硬链接计数、挂载点保护；
2. **dcache 全语义**：正项 / 负项 / 引用计数 / 父链 / 失效 / 回收；缓存命中与未命中
   **对外不可观测**；
3. **路径全语义**：绝对 / 相对、`.` / `..`、符号链接（绝对/相对/环检测）、
   `MAXSYMLINKS`、cwd / `getcwd`；
4. **文件对象全语义**：fd → handle → object、`f_pos`、`O_APPEND`、`O_TRUNC`、
   短读写、`EFAULT`；
5. **数据面全语义**：稀疏读零、`truncate`、`fallocate`（预留 / 打洞）、`stat` / `statfs` /
   `getdents64`、`ENOSPC` 边界；
6. **同一张契约矩阵的「tmpfs 列」全绿**（主文档 §4），且每一行都能被 RavenFS 反证。

### 1.2 0.2.0 明确不做（与主文档一致）

- file-backed `mmap` / `msync`（0.2.2）；
- 页回收 / swap / kswapd（0.2.3）；
- bdev address_space / audit 探针（0.2.2.5）；
- RavenFS 挂载（0.2.4/0.2.5）；
- `/dev`、`/proc`（0.2.7）；但 **fd 1/2 的 console 必须在这一跳泛化进 fd 表**（见 §3.6）；
- xattr 整族、`O_TMPFILE`、`O_DIRECT`（一律显式错误，不预留字段）；
- 权限检查 / 多用户凭据（0.2.0 不做；**0.2.0.x 超小版本补课**，前提是凭据来源就绪；
  0.2.0 只存与透传，见 §10-Q7）；
- `pread/pwrite`、`ftruncate`、`newfstatat`、`dup/dup2`、`statx`、`readdir`（非
  `getdents64`）——**0.2.0 不补，0.2.0.x 超小版本再补课**（§10-Q5）。

### 1.3 「零载荷」的准确含义

0.2.0 的 tmpfs **不承载 initramfs 内容**；initramfs 溶解是 0.2.1。
但 0.2.0 必须已经有一个**可显式挂载的私有 view**，否则路径解析、`.`/`..`、`getcwd`、
dcache 失效都没有真实根可测。

> **切片决策（设计方 2026-12-13 拍板）**：
> **0.2.0 不建全局 VFS 根**。kshell 命令 `tmpfs_test` 自己持有私有
> `vfs_view_t`（= 一个 mount 表 + 一个根挂载）；**第一条命令必须显式**
> `mount / <max_pages> <max_inodes>`，把新 tmpfs 挂成自己的 `/`，`/` 不会自动挂好。
> 测试完 `umount` 并销毁 view；它看不见、也不影响系统/其他命令的根。
> 0.2.1 溶解 initramfs 后，kshell 整体持有一个 `kshell_view`，`uexec` 把
> **调用者/ kshell 的 view 引用**传给新进程；`tmpfs_test` 仍然可以另开私有 view
> 做隔离回归。这样 0.2.0 不需要「空 `/` 与 initramfs 并存」，也不会把测试挂载
> 泄漏到后续切片。
>
> 这不是 `clone`/`unshare` 的完整 mount namespace：0.2 不做 unshare、不做
> mount propagation、不做用户可创建的 ns；只先把「mount 表归属谁」抽成
> `vfs_view_t`，为 0.4 的 per-process mount ns 留一个真实对象。
> 主文档 `vfs_0_2_draft.md` §1.2 / §3.1 的「全局单挂载表」措辞已按此同步为
> 「每个 view 一张挂载表」；§11 的 0.2.0/0.2.1 判绿也补了 view 隔离。
> **`tmpfs_test` 的命令格式、持久上下文、预分配 `file_t*[256]` 测试 fd 表等细节
> 独立成册：`Docs/vfs/tmpfs_test_cmd_draft.md`。**

---

## 2. 全局对象图与「三份真相」边界

```
                    ┌──────────────────────────────┐
                    │ vfs_view_t                   │
                    │  root ──────┐                │
                    │  mounts ────┼──► vfsmount_t  │
                    └─────────────┼───────┬────────┘
                                  │       │ mnt_sb
                                  ▼       ▼
                              dentry_t   superblock_t
                                  │       │ s_fs_info
                                  │       ▼
                                  │   tmpfs_sb_info_t
                                  │       │
                                  │       ├── inode_t（身份 + 元数据）
                                  │       │     ├── content_host_t / content_tree（页真相）
                                  │       │     └── tmpfs_inode_t（目录真相等）
                                  │       │
                                  └──────►│ dentry 只是缓存，指向 inode
                                          │
   fd（per-process）→ handle（全局不可复用）→ file_t ──► inode_t
```

三份真相必须分清（主文档 §2 的落地版）：

| 层 | 真相 | 0.2.0 的载体 | 不是什么 |
|---|---|---|---|
| VFS 对象身份 | `(sb, i_ino)` 唯一 inode；`(sb, parent i_ino, name)` 唯一 dentry | `inode_t` / `dentry_t` + 两张哈希表 | 不是页缓存，不是后端目录树 |
| tmpfs 后端真相 | 目录条目、文件页 | `tmpfs_dir_t` / `content_tree` | **不是 dcache** |
| 物理页账本 | 4K 帧归属 | `page_frame_state_mgr` | 不负责任何「这页属于哪个文件」 |

**view 是挂载表的归属单位**：dcache 是**全局缓存**（不随 view 复制；键含 sb），
但「哪个 dentry 是挂载点、`..` 跨到哪个父挂载、绝对路径从哪个根开始」由
`vfs_view_t` 决定。同一个 sb 可以出现在多个 view 里（0.4 bind mount 的雏形），
dentry 缓存共享，mount 关系各自独立。

**关键结论（本文最重要的一个判断）**：

> **tmpfs 的目录真相必须独立于 dcache。**
> 不能因为「tmpfs 是内存 fs」就把 dentry 直接当目录真相；否则 `dcache 是缓存，不是真相`
> 这条冻结合同只对 RavenFS 成立，tmpfs 变成第二个语义。0.2.0 要验证的恰恰是
> 「最便宜的后端 + 最难的命名空间操作」下，缓存与真相如何同步。
> 代价是名字存两份（后端 `tmpfs_dirent` 与缓存 `dentry`），这是有意为之；
> 被否决的替代方案见 §4.4。

#### 为什么「纯内存 fs」也要有 dcache 之外的目录真相

判据不是「数据在不在盘上」，而是：**这个结构能不能被丢掉而不改变用户可见事实？**

- 能丢 → 它是缓存；不能丢 → 它是真相。
- tmpfs 的目录条目属于文件系统内容；dentry 属于路径解析缓存。两者都在 RAM，
  但**失效规则不同**：目录条目只在 unlink/rmdir 时消失；dentry 应该能在内存压力下
  被回收（0.2.3 的 shrinker 正要这么干）。
- 如果 dentry 就是目录真相，那么「回收 dentry」= 「删除用户文件」；dcache 的
  shrinker 只能永远不碰正项，dcache 就不再是缓存，0.2.3 的「缓存可回收」也失去
  测试对象。**这是最硬的一条理由。**
- 负项同理：负项是「本轮已知不存在」的缓存，不是持久墓碑。若 dentry 是真相，
  负项就变成权威记录，`创建时必须清负项` 这条失效纪律退化成「改自己」，
  无法证明 cache/truth 同步。
- rename/unlink 的难点不是「移动一个名字」，而是**两套结构同事务**：后端先改、
  缓存再失效/迁移，中间不能有可观测窗口。合一之后这个边界消失，0.2.0 就无法
  用 tmpfs 给 RavenFS 的 B+ 树 + dcache 组合做「第二证人」。
- 多 view 共享同一 sb 时，真相属于 sb，dentry 缓存也属于 sb；view 只隔离挂载关系。
  真相和缓存的生命周期本来就不同：sb 活多久，目录条目活多久；dentry 随时可回收。

一个思想实验：在任意时刻执行 `dcache_prune_all()`（丢掉所有未引用的 dentry），
用户可见的目录内容必须完全不变。dentry-as-truth 在这里会失败；独立真相会通过。
这条应该成为 0.2.0 的机制测试之一。

这个选择确实多花一份名字、每目录多一棵 `tmpfs_dir`。但它换来的是：tmpfs 和
RavenFS 走**同一条 VFS 路径**（miss → 后端 lookup → 回填、rename/unlink → 后端
改 + 缓存失效），不需要为「内存 fs 特例」在 VFS 里长分支。对当前以「可理解、
可维护、可回归」优先的施工节奏，这比省一份内存更重要；等真有内存数据证明它
是瓶颈，再谈优化。

换句话说：**这里的「真相」不是「重启后还在」，而是「dcache 可以随时被丢掉而
不丢用户数据」。** 对内存 fs 同样成立。

---

## 3. 数据结构

### 3.1 总览

| 结构 | 归属 | 生命周期 | 0.2.0 角色 |
|---|---|---|---|
| `superblock_t` | 全局 / 每个 fs 实例 | mount → umount | 文件系统实例，持有 ops / 根 / 计数 |
| `vfs_view_t` | 全局 view 表 / 持有者 | 创建 → refcount 0 | **一张 mount 表 + 一个根**；kshell / 测试 / 进程各持 |
| `vfsmount_t` | view | mount → umount | 挂载点 → sb 的桥；归属于某个 view |
| `inode_t` | sb | 引用 + nlink 驱动 | 身份 + 元数据 + 页宿主 |
| `tmpfs_inode_t` | tmpfs 后端 | 随 inode | 容器：inode + 目录真相 |
| `tmpfs_dir_t` / `tmpfs_dirent_t` | tmpfs 后端 | 目录 inode 生命周期 | **名字真相**，与 dcache 分离 |
| `dentry_t` | 全局 dcache | 引用 + LRU 回收 | 路径缓存，正项/负项 |
| `dcache_t` | 全局单例 | 随系统 | 全局哈希桶 + LRU + 计数 |
| `inode_hash_t` | 全局单例 | 随系统 | 全局 inode 身份表；键含 sb |
| `file_t` | 全局 handle 表 | fd 引用 + 临时引用 | 一次 open：offset/flags/fops |
| `handle_table_t` | 全局 | 随系统 | handle → file；handle 永不复用 |
| `fd_table_t` | process | 随 process | fd → handle（不存裸指针） |
| `path_t` / `nameidata_t` | 栈上临时 | 一次解析 | (mount, dentry) + 解析状态 |
| `inode_ops` / `file_ops` / `super_ops` | 静态 const |  eternity | 后端能力表（函数指针，非虚函数） |

### 3.2 superblock 与 mount

#### `superblock_t`

```cpp
struct superblock_t {
    uint64_t              s_dev;          // [冻] stat.st_dev；每个 sb 唯一
    uint64_t              s_magic;        // [软] 文件系统类型 magic（调试/statfs.f_type）
    uint32_t              s_flags;        // [软] SB_RDONLY 等；0.2.0 恒 0
    uint32_t              s_max_name_len; // [冻] 后端最大名字字节数；tmpfs=255, RavenFS=552
    uint32_t              s_mount_count;  // [软] 有多少个 vfsmount 引用本 sb；归零才销毁
    uint32_t              _pad;
    const super_ops*      s_op;           // [实验] alloc_inode/destroy_inode/statfs
    struct dentry_t*      s_root;         // [冻] 根 dentry，mount 期间恒钉住
    struct tmpfs_sb_info* s_fs_info;      // [软] 后端私有；VFS 不解释
    // 全局 dcache / inode_hash 不挂在 sb 上；这两个链只是**本 sb 的拥有链**，
    // 供 umount 时把该 sb 的 dentry/inode 从全局表里摘干净。
    Ktemplats::ListIntrusive<dentry_t, dentry_sb_hooks> s_dentries; // [软]
    Ktemplats::ListIntrusive<inode_t, inode_sb_hooks>   s_inodes;   // [软]
    krwlock               s_vfs_lock;     // [实验] 命名空间串行化，见 §6.2
    spinlock_cpp_t        s_lock;         // [软] 保护计数/标志
};
```

- `s_root` 由 mount 持有引用，永不进入 LRU；`umount` 时才释放。
- **哈希表全局**：`dcache_t` / `inode_hash_t` 是全局单例，键包含 `d_sb`/`i_sb`；
  sb 只持 `s_dentries`/`s_inodes` 两条拥有链，umount 时沿链清条目，
  不维护 per-sb 哈希桶。见 §3.5 / §4.4。
- `s_max_name_len` 放在 sb 而不是 VFS 常量：**tmpfs 255 / RavenFS 552 是后端能力**，
  不是 VFS 契约；`dentry` 的 `name_len` 用 `uint16_t` 承载。
- `s_dev` 由 VFS 在 mount 时分配（全局单调），不写死；`stat.st_dev` 直接透传。
- `s_op->alloc_inode` / `destroy_inode` 让后端决定 inode 的真实分配尺寸
  （`tmpfs_inode_t` 内嵌 `inode_t`），VFS 不 `new inode_t`。

#### `tmpfs_sb_info_t`

```cpp
struct tmpfs_sb_info_t {
    uint64_t ino_next;       // [软] 下一个 inode 号；root=1，首次分配=2，不回卷
    uint64_t nr_inodes;      // [软] 当前 inode 数
    uint64_t max_inodes;     // [冻] mount 参数；不传 → -EINVAL
    uint64_t nr_pages;       // [软] 当前计费页数（4K）
    uint64_t max_pages;      // [冻] mount 参数；不传 → -EINVAL
    uint64_t mount_time_s;   // [实验] 时间戳，当前只用于 statfs/调试
};

// mount 时显式传入；没有隐式默认（2026-12-13 拍板）
struct tmpfs_mount_opts_t {
    uint64_t max_pages;
    uint64_t max_inodes;
};
```

- **inode 号**：root 固定 `1`，其余从 `2` 单调递增，**挂载期内不复用**。
  复用会让旧 dcache 键与新 inode 撞身份；内存 fs 重挂载即新 sb，不需要复用。
- **计费口径**：一页 = 一个 4K 帧；`nr_pages` 只统计 tmpfs 文件页，不含 inode 对象
  自身（后者算内核堆）。`max_pages` 是 ENOSPC 的唯一判据；`max_inodes` 同理。
- **挂载参数必须显式**：`max_pages` / `max_inodes` 由 mount 参数传入，不设隐式默认
  （2026-12-13 拍板）。`tmpfs_test` 的第一件事就是 `mount / <max_pages> <max_inodes>`；
  `/` 不会自动挂好，没挂根之前其他命令返回「no-root」错误。

#### `vfs_view_t` / `vfsmount_t` / `path_t`

```cpp
// 一张挂载表 + 一个根。kshell / 测试命令 / 用户进程各持引用。
struct vfs_view_t {
    struct vfsmount_t*  root;        // [冻] 绝对路径的起点；mount 时设置
    Ktemplats::ListIntrusive<vfsmount_t, mount_view_hooks> mounts; // [软] 本视图全部挂载
    uint32_t            refcount;    // [软] 原子；谁持有 view
    uint32_t            flags;       // [软] 0.2.0 恒 0（留给 private/shared 标记）
    uint32_t            view_id;     // [实验] 调试/日志
    spinlock_cpp_t      lock;        // [软] 保护 mounts / root
};

struct vfsmount_t {
    struct dentry_t*    mnt_root;       // [冻] 本挂载的根（sb->s_root 或子挂载根）
    struct superblock_t* mnt_sb;        // [冻]
    struct vfs_view_t*  mnt_view;       // [冻] 所属 view；`..` 到根时用
    struct vfsmount_t*  mnt_parent;     // [软] 同一 view 内的父挂载；根挂载为 null
    struct dentry_t*    mnt_mountpoint; // [软] 父挂载里的挂载点 dentry；根挂载为 null
    uint32_t            mnt_count;      // [软] 引用计数
    uint32_t            mnt_flags;      // [软] 0.2.0 恒 0
    Ktemplats::ListIntrusiveNode mnt_view_node; // [软] view->mounts 链节点
};

struct path_t {
    struct vfsmount_t* mnt;   // [冻]
    struct dentry_t*   dentry;// [冻]
};
```

语义：

- **view 是 mount 表的归属单位**。`vfs_path_walk(view, base, ...)` 的绝对路径从
  `view->root` 开始；相对路径从 `base` 开始。`path_t` 不额外存 view：`mnt->mnt_view`
  就是它所属的 view。
- `mnt_parent` / `mnt_mountpoint` 只在**同一个 view 内**有意义；`..` 到某个 mount 的
  `mnt_root` 时，若 `mnt_parent != null` 就跨到 `mnt_mountpoint`，否则停在
  `view->root`。
- **view 拥有 mount**：`vfs_view_put` 归零前必须 `mounts` 为空；`umount` 把 mount 从
  view 链摘下、释放根 dentry/sb 引用，再销毁 mount。禁止「view 已销毁、mount 还在」。
- **dcache 不随 view 复制**：dcache 是全局缓存（键含 sb），多个 view 共享同一 sb 时
  共享 dentry；mount 关系（谁是挂载点）按 view 查 `mounts`，不靠全局 dentry 标志。
- **0.2.0 的 view 数量**：
  - `default_view`：VFS 初始化时创建，0.2.0 可以是空根（没有 mount），给「没有 view
    的调用」一个明确的错误出口；
  - `tmpfs_test` 每次测试会话创建**私有 view**；但 `/` **不会自动挂载**，第一条命令
    必须显式 `mount / <max_pages> <max_inodes>`；跑完 umount 全部 mount、
    `vfs_view_put` 归零；
  - 0.2.1 创建 `kshell_view`（initramfs 溶解后的根），`uexec` 把调用者的 view
    引用传给新进程；`tmpfs_test` 仍可另开私有 view 做隔离回归。
- **不是完整 mount namespace**：0.2 不做 `unshare`、不做 propagation、不暴露用户
  可创建的 ns；`vfs_view_t` 只是把「mount 表归属谁」先抽出来，0.4 再补 clone/unshare。
  0.2.0 把「mount 表」和「根」绑在一个 view 里；将来若 `chroot` 需要独立于
  mount namespace，再拆成 `mnt_namespace` + `fs_struct`（root/cwd），不提前拆。
- **0.4 的真实需求（Q17）**：0.2.0 只做「持有/传递 view 引用」，不做 view 共享/复制/
  切换；但真实客户需要**从内存根（initramfs tmpfs）切换到 fs 根（RavenFS）**，
  0.4 必须提供 pivot/switch root 能力（不是 0.2 的活）。
- **内部 API（0.2.0 无 mount/umount syscall）**：
  `vfs_view_create/get/put`、`vfs_mount_tmpfs(view, parent_path, mountpoint, opts)`、
  `vfs_umount(view, mount)`。`tmpfs_test` 只调这些内部入口。
- `path_t` 只作为栈上临时值；持有时必须对 `mnt` 和 `dentry` 各持引用。
  `path_t` **不额外持 view 引用**：`mnt->mnt_view` 是裸指针，调用者（process/kshell/
  `tmpfs_test`）必须保证 view 在自己的生命周期内不被销毁。

### 3.3 `inode_t`：身份、元数据、页宿主

```cpp
struct dentry_t;   // 3.5；inode 的别名链头需要它
struct superblock_t;

struct inode_t {
    // ⚠️ 偏移 0：宿主纪律（ummu/host.h）。所有「页背衬宿主」必须把
    // content_host_t 放在首成员，ops 回调才能回投到具体类型。
    content_host_t        host;        // [冻] klass = INODE；偏移 0
    content_tree          tree;        // [冻] 文件页真相；**内联**（宿主自己持有，
                                       //       见 ummu/content_tree.h 所有权注释）；
                                       //       目录型以及特殊设备文件 inode 恒空

    uint64_t              i_ino;       // [冻] 与 sb 组成身份键
    superblock_t*         i_sb;        // [冻]
    const inode_ops*      i_op;        // [实验] 后端能力表
    const file_ops*       i_fop;       // [实验] 默认打开文件的操作表

    uint32_t              i_mode;      // [冻] S_IFMT | 权限位（Linux 编码）
    uint32_t              i_uid;       // [软] 0.2.0 恒 0（无凭据）
    uint32_t              i_gid;       // [软] 0.2.0 恒 0
    uint32_t              i_nlink;     // [冻] REG/LNK=名字数；DIR=2+直属子目录数
    uint32_t              i_flags;     // [软] I_NEW / I_ORPHAN / I_FREEING
    uint32_t              i_rdev;      // [软] CHR/BLK 设备号；其余 0
    uint32_t              _pad;

    uint64_t              i_size;      // [冻] 字节数；目录=条目数（后端定义，见下）
    int64_t               i_atime_s;   // [软]
    uint32_t              i_atime_ns;  // [软]
    int64_t               i_mtime_s;   // [软]
    uint32_t              i_mtime_ns;  // [软]
    int64_t               i_ctime_s;   // [软]
    uint32_t              i_ctime_ns;  // [软]

    uint32_t              i_count;     // [冻] 活动引用（原子）；dentry/file/path
    spinlock_cpp_t        i_lock;      // [软] 保护 i_size/i_nlink/i_flags/时间
    krwlock               i_rwsem;     // [软] 读共享/写独占；串行 read/write/truncate

    Ktemplats::ListIntrusiveNode i_hash;   // [软] 全局 inode 身份表桶链
    Ktemplats::ListIntrusiveNode i_sb_node; // [软] sb->s_inodes 拥有链
    // 本 inode 的所有 dentry 别名（弱链；dentry 才持引用）。
    // 注意：inode 这一侧是**链头**，节点在 dentry 的 d_alias_node 上。
    Ktemplats::ListIntrusive<dentry_t, dentry_alias_hooks> i_dentry_aliases;
};
```

关键语义：

1. **inode 是页宿主**：`content_host_t` 在偏移 0，`tree` 紧随其后。0.2.0 的文件、
   symlink 页都存进 `tree.pages`；目录 inode 不分配页，树为空。
2. **`host.refcount` 与 `i_count` 不是同一个计数**：
   - `host.refcount` 只表示「有多少映射/绑定引用这个宿主」（0.2.2 才有）；
   - `i_count` 表示「有多少 VFS 对象引用这个 inode」；
   - **0.2.0 禁止对 inode 宿主调用 `ummu_host_put`**；inode 的销毁由
     `i_nlink == 0 && i_count == 0` 驱动，由 tmpfs 后端 `destroy_inode` 完成。
     这条是 H1 宿主语义的边界，必须写进实现前的检查单（见 §9-R3）。
3. **目录 `i_size` = 条目数**：不是字节数。RavenFS 的目录 `size` 也是条目数
   （`disk_layout_v2.0.md`），两者对齐；VFS 只透传，不把「目录 size 是字节」当契约。
4. **`i_nlink` 按 POSIX**：
   - REG/LNK：指向本 inode 的 dentry 数；
   - DIR：`2 + 直属 DIR 子 inode 数`（D-12，空目录=2）；
   - 目录硬链接禁止；`i_nlink` 变化必须与后端目录变更同事务。
5. **`i_rwsem` 的用途**：`read` 取共享，`write/truncate/fallocate` 取独占；
   O_APPEND 的「读 size + 写」在同一独占区完成；防止 truncate 与 write 交错。
   这是 0.2.0 唯一新增的可睡眠 inode 锁，锁序见 §6.2。
6. **i_ino 与 st_ino**：VFS 透传 `i_ino`。tmpfs 自己编号；RavenFS 的
   `st_ino = idx+1` 由后端在填 inode 时算好，VFS 不动（D-10）。

#### `tmpfs_inode_t`（容器模式）

```cpp
struct tmpfs_inode_t {
    inode_t ino;              // ⚠️ 偏移 0；inode → tmpfs_inode 只做 reinterpret
    union {
        struct { tmpfs_dir_t dir; } dir;
        struct { }                  file;
        struct { }                  symlink;  // 目标字节存在 ino.tree
        struct { }                  device;
    } u;
};
```

- 不在 `inode_t` 里塞 `void* i_private`：后端在 `alloc_inode` 里分配更大的
  `tmpfs_inode_t`，VFS 拿到首成员地址即可；这符合「VFS 不字节拷贝后端 packed inode」
  的容器纪律。
- 后端私有结构用 union 而不是「全量字段并存」；只有目录需要 `tmpfs_dir_t`。
- 非平凡成员（`krwlock`、`spinlock`、树）必须真构造；原始内存清零只能用
  `__builtin_memset`，不得用 `ksetmem_8` 擦类型（宪法 §3.4.1）。

#### `inode_hash_t`（身份表，全局单例）

```cpp
struct inode_hash_t {
    Ktemplats::ListIntrusive<inode_t, inode_hash_hooks>* buckets; // [软] 全局桶数组
    uint32_t bucket_count;   // [软] 建议 64/256
    uint32_t nr_inodes;      // [软] 泄漏测试用
    spinlock_cpp_t lock;     // [软] 保护全局桶链
};
// 全局实例：extern inode_hash_t g_inode_hash;
```

- 键 = `(i_sb, i_ino)`；查找时先比 `i_sb` 指针，再比 `i_ino`。
- 0.2.0 的 tmpfs 不按号加载 inode（inode 只在内存里创建），这张表主要用于
  **身份唯一性断言**与泄漏统计；RavenFS 0.2.4 起用于「按 `st_ino` 找已缓存 inode」。
- **全局单表**（2026-12-13 拍板）：一个 inode 身份空间跨 sb，靠 `i_sb` 区分；
  sb 的 `s_inodes` 链只负责 umount 时把本 sb 的条目从全局表摘掉。
- 0.2.0 单核先用一把全局自旋锁；分桶/分片留到多核压力出现再拆。

### 3.4 tmpfs 目录真相：`tmpfs_dir_t` / `tmpfs_dirent_t`

这是本文相对主文档新增的**最重要结构**。主文档只写了「dcache 不是真相」，
但没有说 tmpfs 的真相长什么样；没有它，tmpfs 只能把 dentry 当目录树，
dcache 失效测试就失去意义。

```cpp
struct tmpfs_dirent_t {
    uint64_t  d_off;        // [软] 本条目在目录内的稳定 cookie（getdents 用）
    inode_t*  target;       // [冻] 指向目标 inode；目录条目持有目标 inode 的引用
    uint16_t  name_len;     // [冻] 字节数（不含 NUL）；0 非法
    char*     name;         // [冻] 后端拥有的名字副本（NUL 结尾，便于调试）
    Ktemplats::RBIntrusiveNode by_name; // [软] 名字树节点
    Ktemplats::ListIntrusiveNode by_off; // [软] 创建序链节点（getdents 顺序）
};

struct tmpfs_dir_t {
    Ktemplats::RBTreeIntrusive<tmpfs_dirent_t, tmpfs_dirent_name_hooks,
                               tmpfs_dirent_name_cmp> by_name; // 名字真相
    Ktemplats::ListIntrusive<tmpfs_dirent_t, tmpfs_dirent_off_hooks> by_off; // 创建序
    uint64_t  next_off;     // [软] 下一个 d_off；从 3 起（1/2 留给 . 和 ..）
    uint32_t  nr_entries;   // [软] 当前条目数（= inode.i_size）
    uint64_t  parent_ino;   // [软] `..` 的 d_ino（M5-2）；根目录 = 自己
};
```

为什么是「树 + 链」两条索引：

| 需求 | 用的索引 | 理由 |
|---|---|---|
| `lookup(name)` | 名字 RBTree（按键唯一） | O(log n)；第一版直接 `memcmp`，不缓存哈希 |
| 创建/删除/改名 | 名字 RBTree | 插入/删除/就地改名（`key_fits_in_place`） |
| `getdents64` 续读 | 创建序链 + `d_off` | 按 id 递增遍历，删除/插入不会让旧 cookie 指向别条目 |
| `rename` 同目录改名 | 名字树就地改键 | 用 `RBTreeIntrusive::key_fits_in_place` 判据，失败才 erase+insert |
| `rmdir` 空检查 | `nr_entries == 0` | 只认真相，不数 dentry（负项不算条目） |

- **名字上限**：由 `sb->s_max_name_len` 决定；tmpfs 255，RavenFS 552。`tmpfs_dirent_t`
  的 `name_len` 用 `uint16_t`，不假设 255。
- **`d_off` 语义**：目录内单调、不复用；`.` 固定 1、`..` 固定 2，真实条目从 3 起。
  `getdents64` 从「第一个 `d_off > file->f_pos` 的真实条目」开始；`.`/`..` 按 1/2
  合成。cookie 对用户是 opaque；不承诺与 Linux 的「下一项偏移」完全同构（见 §7.4）。
- **`parent_ino`（M5-2 追加，后端私有）**：`..` 的 `d_ino` 来源。根目录初始化成
  自己；`mkdir` 置父 `i_ino`；目录跨父 `rename` 置新父 `i_ino`。不进 VFS 结构、
  不改 `inode_ops.getdents` 签名。
- **名字哈希**：dcache 桶选择用 VFS 自己的 FNV-1a 或等价算法；tmpfs 目录树第一版
  直接按 `memcmp` 比较、不缓存哈希（有性能数据再加）。**不得**复用 RavenFS 的 XXH64
  作为 dcache/目录树身份（台账明确「勿与 RavenFS 盘上 XXH64 绑定」）。哈希只用于
  加速，正确性靠 `memcmp`。
- **名字内存**：`tmpfs_dirent_t` 自己持有 `name`（`kalloc`），删除时释放；
  `dentry_t` 也持有自己的名字副本（缓存层不借用后端内存）。两份名字是有意冗余，
  见 §4.4 的取舍。

### 3.5 `dentry_t` 与 dcache

```cpp
struct dentry_t {
    uint64_t  d_hash;        // [软] VFS 名字哈希（FNV-1a，不是 RavenFS XXH64）
    uint16_t  d_name_len;    // [冻]
    uint16_t  d_flags;       // [软] DCACHE_NEW / DCACHE_NEGATIVE；是否入哈希看 d_hash_node 链，不另设标志
    char*     d_name;        // [冻] 缓存自己的名字副本（NUL 结尾）
    struct dentry_t* d_parent;   // [冻] 强引用：子持有父，保证路径可回溯
    struct inode_t*  d_inode;    // [冻] 正项非空；负项为 null
    struct superblock_t* d_sb;   // [冻] 所属 sb（哈希表/回收用）

    uint32_t  d_count;       // [冻] 活动引用（path/cwd/mount）；dcache 本身不计
    uint32_t  d_mount_count; // [软] 跨所有 view，以本 dentry 为挂载点的 mount 数
    spinlock_cpp_t d_lock;   // [软] 保护 d_count/d_mount_count/d_flags/d_inode

    Ktemplats::ListIntrusiveNode d_hash_node;   // [软] 全局哈希桶链
    Ktemplats::ListIntrusiveNode d_lru_node;    // [软] 全局未使用 LRU
    Ktemplats::ListIntrusiveNode d_sb_node;     // [软] sb->s_dentries 拥有链
    Ktemplats::ListIntrusiveNode d_child_node;  // [软] 父的 d_subdirs
    Ktemplats::ListIntrusiveNode d_alias_node;  // [软] inode 的别名链
    Ktemplats::ListIntrusive<dentry_t, dentry_child_hooks> d_subdirs; // [软] 子链
};
```

```cpp
struct dcache_t {
    Ktemplats::ListIntrusive<dentry_t, dentry_hash_hooks>* buckets; // [软] 全局桶数组
    uint32_t bucket_count;      // [软] 建议 256/512，纯索引形态，可换
    uint32_t nr_entries;        // [软] 当前缓存 dentry 数（泄漏测试用）
    Ktemplats::ListIntrusive<dentry_t, dentry_lru_hooks> lru; // [软] 全局未使用链
    spinlock_cpp_t lock;        // [软] 保护桶 + LRU + 计数
};
// 全局实例：extern dcache_t g_dcache;
```

语义与纪律：

1. **身份键**：`(d_sb, d_parent->d_inode->i_ino, d_name)`。键的冻结版本是
   `(parent inode, name)`（台账），这里补上 `sb` 是因为同一 parent inode 号在不同 sb
   下不保证唯一；0.2.0 的 `tmpfs_test` 可挂子 tmpfs（多 sb），键含 sb 是必要的。
   **根 dentry（`sb->s_root` / `mnt_root`）没有父键，不进入 dcache 哈希**，由
   sb/mount 直接钉住；路径解析只在根下查子项。
2. **比较**：先比 `d_parent->d_inode->i_ino`，再比名字长度与 `memcmp`；哈希只选桶。
3. **负项**：`d_inode == nullptr` + `DCACHE_NEGATIVE`。负项**不是「不存在」的证明**，
   只是「在本轮失效纪律下可以省一次后端 lookup」；任何创建/删除/改名必须在
   同一事务里清掉相关负项（§7.3）。
4. **引用计数**：`d_count` 只计活动引用（path 临时、cwd、mount；open 不持，见 §3.6）。
   dcache 自身不持引用；`d_count == 0` 且父链允许时进 LRU，可被回收。
5. **父链**：子 dentry 对 `d_parent` 持强引用；父的 `d_subdirs` 是弱链（条目被回收时
   自己摘链）。因此父在仍有子缓存时不会被单独释放；回收顺序必须「先子后父」或
   「父有子则跳过」。
6. **mountpoint 按 view 解析**：`d_mount_count` 只用于「这个 dentry 在某个 view 里是
   挂载点，所以 rmdir/rename 要 EBUSY」；路径解析跨挂载必须查 `view->mounts` 里
   `mnt_mountpoint == current` 的 mount，**不能用 dentry 全局标志直接跨**。
   同一个 dentry 可以在 view A 是挂载点、在 view B 不是；`d_mount_count` 是全局
   安全计数，不是解析依据。
7. **回收**：`dcache_prune_unused(nr)` 从 LRU 摘 `d_count==0` 且 `d_subdirs` 为空、
   `d_mount_count==0` 的 dentry；摘链、释放名字、丢 inode 引用、丢父引用，全部在
   `dcache->lock` 外释放内存（先摘链，后 free）。
8. **全局一张表**：路径解析查全局 dcache，键含 `d_sb`；`d_sb_node` 只是让
   umount 能沿 `sb->s_dentries` 把本 sb 的条目从全局表摘干净。
   这样不会出现「同一个 dentry 在两张表里」或「跨 sb 查不到」的双重身份。

### 3.6 `file_t`、handle 与 fd 表

```cpp
struct file_t {
    uint64_t  f_handle;    // [冻] 全局唯一、永不复用；由 fd→handle 契约来
    uint32_t  f_count;     // [冻] 活动 fd 引用 + 临时引用（原子）
    uint32_t  f_flags;     // [软] O_* 子集；O_APPEND/O_NONBLOCK 等
    uint64_t  f_pos;       // [冻] 文件偏移；f_lock 保护
    inode_t*  f_inode;     // [冻] 强引用；**禁止 null**（Q3）；0.2.0 不持 dentry
    const file_ops* f_op;  // [实验]
    void*     f_private;   // [软] 后端/console 私有；0.2.0 仅 console 用
    spinlock_cpp_t f_lock; // [软] 保护 f_pos
    Ktemplats::ListIntrusiveNode f_hash_node; // [软] handle 表桶链
};

struct handle_table_t {
    Ktemplats::ListIntrusive<file_t, file_hash_hooks>* buckets; // [软] 桶数组
    uint32_t bucket_count;   // [软] 建议 128/256
    uint32_t nr_files;       // [软] 泄漏测试用
    spinlock_cpp_t lock;     // [软] 桶链
};

struct fd_table_t {
    uint64_t*      slots;    // [软] 每槽一个 handle；0 = 空
    uint32_t       max_fds;  // [软] 0.2.0 建议 64/256，固定不扩容
    uint32_t       nr_open;  // [软] 已占用槽数
    spinlock_cpp_t lock;     // [软] 槽位分配/释放
};
```

- **file 不持 dentry（0.2.0 决策）**：`open` 解析出 dentry 后只取 inode 引用，
  释放 dentry 的临时引用。这样 `rename/unlink` 不需要改任何打开文件；
  `fstat` 只依赖 inode。等 `/proc/self/fd`、`fchdir`、`linkat(AT_EMPTY_PATH)`
  出现时再引入 `f_path`（台账软项，复核触发明确）。
- **handle 生成**：全局单调 `next_cookie++`，经 `splitmix64` 双射置换得到 64 位
  handle。单调保证不重复，置换让 fd 序号不可猜、天然分片；**不查重**。
  `0` 保留为空 fd 槽哨兵；若某次输出恰为 0，跳过该 cookie 再取下一个
  （splitmix64 是双射，只有一个输入映射到 0，不会破坏唯一性）。
- **handle 表**：固定桶 hash（`handle & mask`）挂 `file_t` 链；`handle → file*`。
  fd 表只存 handle，不存裸指针，避免 `close` 后 use-after-free 的 ABA。
- **fd 表**：每进程定长数组（建议 64 或 256），元素为 `uint64_t handle`；
  `0` = 空。`open` 返回最小可用 fd；超过 `max_fds` → `-EMFILE`。
  0.2.0 不做动态扩容。
- **测试夹具例外**：`tmpfs_test` 命令不走这套 handle 表，而是在命令上下文里持一个
  预分配的 `file_t*[256]`（下标即 fd）。它只用于 0.2.0 的隔离回归，不是生产
  fd 契约；细节见 `tmpfs_test_cmd_draft.md`。

#### process 侧新增字段

```cpp
struct process {
    // ...既有字段...
    struct vfs_view_t* view;       // [软] 根视图；uexec 传入/继承；进程持引用
    struct fd_table_t* fds;        // [软] 打开文件表；reap 时逐个 close
    struct path_t      cwd;        // [软] 当前工作目录（mnt+dentry 引用；属于 view）
    spinlock_cpp_t     cwd_lock;   // [软] 保护 cwd（线程组共享）
};
```

- 进程创建时若有 `vfs_view_t*`：`process->view` 持一个引用，`cwd = {view->root,
  view->root->mnt_root}`（根目录）；进程 reap 时 `path_put(cwd)` + `vfs_view_put(view)`。
- `process::out[2]` 保留，但不再是 `write` 的分支判据：fd 1/2 在进程创建时被装成
  **console file**（`file_ops->write` 写 `out[0]/out[1]` 环，`f_private` 指向对应环）。
  这样 `write` 只看 fd → handle → file → fops，不再 `if (fd==1||fd==2)`。
- 0.2.7 的 `/dev/console` inode 复用同一个 `file_ops`；0.2.0 的 fd 1/2 **必须是
  标准 `file_t` + 内置 `S_IFCHR` inode**（rdev 5:1）；**禁止 `f_inode == nullptr`**
  （2026-12-13 拍板）。这样 `file_ops` 永远有真实 inode，0.2.7 直接复用。
- 进程退出顺序：先关闭 fd 表（丢 file/inode 引用），再释放 out 环；否则 console
  file 的 `f_private` 会指向已释放环。

### 3.7 路径解析状态

```cpp
struct nameidata_t {
    path_t    base;        // [软] 起点（root 或 cwd）
    path_t    current;     // [软] 当前解析到的目录/最终对象
    uint32_t  flags;       // [软] LOOKUP_DIRECTORY / LOOKUP_NOFOLLOW / LOOKUP_CREATE
    uint32_t  symlink_hops; // [软] 已展开的符号链接数；超过 MAXSYMLINKS → ELOOP
    const char* name;      // [软] 指向内核路径副本的当前段
};
```

- 路径字符串在进入解析前**先从用户态拷进内核缓冲**（上限 `VFS_PATH_MAX=4096`），
  再拿 `s_vfs_lock`；绝不在持锁时直接读用户指针（可能缺页/睡眠）。
- `nameidata_t` 只在栈上；持有的 `path_t` 必须在退出时逐个 `path_put`。

### 3.8 后端能力表（非虚函数）

> 参数约定：`dir` 一律是**父目录 inode**，不是 dentry；`candidate/new_dentry`
> 是本次解析/创建的**名字载体**，由 VFS 分配并持有，后端只读其 `d_name`。
> 后端不拥有、不链接、不释放 dentry。

```cpp
struct super_ops {
    inode_t* (*alloc_inode)(superblock_t* sb);   // 后端决定真实尺寸
    void     (*destroy_inode)(inode_t* ino);     // 先析构，再释放存储
    int      (*statfs)(superblock_t* sb, struct sparrow_statfs* out); // 只读汇总
    void     (*put_super)(superblock_t* sb);     // 释放后端 s_fs_info；VFS 在
                                                 // vfs_sb_free 里、delete sb 之前调用（可空）
};

// put_super 是内部 vtable 的必备补口（2026-12-13 设计方确认，Q18）：
// s_fs_info 由后端在 mount 时分配，VFS 只保存指针、不解释其内容，因此释放也归
// 后端（vfs_sb_free 在 delete sb 之前调用；成员为空 = 后端没有私有状态）。
// 少了它，每次 mount/umount 会漏一个后端私有信息块。

struct inode_ops {
    // ── lookup ──
    // dir:       父目录 inode
    // candidate: VFS 私有候选 dentry；已填 parent/name/sb，d_inode=null，
    //            未入哈希、未入父链、未入 LRU。后端**只读 name**，不改其状态。
    // out_inode: 命中 → 目标 inode（带一个引用，所有权转交 VFS）；
    //            未命中 → nullptr（负项）。
    // 返回 0 / -errno。VFS 根据 out_inode 决定 instantiate（正项）还是
    // add_negative（负项），并负责插入哈希/父链/别名链。
    int (*lookup)(inode_t* dir, dentry_t* candidate, inode_t** out_inode);

    // ── 创建族 ──
    // new_dentry: VFS 已分配并填好 parent/name 的名字载体，d_inode=null；
    //             可能已入哈希（前一次 lookup 留下的 NEGATIVE），也可能未入哈希
    //             （NEW）。后端**只读 name**，不改其状态；返回新 inode 后由 VFS
    //             原地 instantiate。
    // out_inode:  新 inode（带一个引用，所有权转交 VFS）。
    int (*create)(inode_t* dir, dentry_t* new_dentry, uint32_t mode,
                  inode_t** out_inode);
    int (*mkdir)(inode_t* dir, dentry_t* new_dentry, uint32_t mode,
                 inode_t** out_inode);
    int (*mknod)(inode_t* dir, dentry_t* new_dentry, uint32_t mode,
                 uint32_t rdev, inode_t** out_inode);
    int (*symlink)(inode_t* dir, dentry_t* new_dentry, const char* target,
                   inode_t** out_inode);

    // ── 删除 / 改名 ──
    // 传入的都是已解析的正项 dentry；后端只改目录真相，不改 dentry；
    // 成功后 VFS 自己 d_drop / d_move。
    int (*unlink)(inode_t* dir, dentry_t* dentry);
    int (*rmdir)(inode_t* dir, dentry_t* dentry);
    int (*rename)(inode_t* old_dir, dentry_t* old_dentry,
                  inode_t* new_dir, dentry_t* new_dentry, uint32_t flags);

    // ── 硬链接 ──
    // old_dentry 正项；new_dentry 负项。后端插入目录条目 + nlink++；
    // 由 VFS 用 old_dentry->d_inode 实例化 new_dentry（不返回新 inode）。
    int (*link)(dentry_t* old_dentry, inode_t* new_dir, dentry_t* new_dentry);

    // ── 其余 ──
    int (*readlink)(dentry_t* dentry, char* buf, uint32_t bufsiz);
    int (*truncate)(inode_t* ino, uint64_t new_size);
    int (*fallocate)(inode_t* ino, uint32_t mode, uint64_t off, uint64_t len);
    int (*getdents)(inode_t* dir, file_t* file, void* kbuf, uint32_t cap);
    int (*stat)(inode_t* ino, struct kstat* out);
};

struct file_ops {
    // kbuf 是内核 staging 块；fops 不碰用户指针，不推进 f_pos。
    int64_t (*read)(file_t* file, void* kbuf, uint64_t len);
    int64_t (*write)(file_t* file, const void* kbuf, uint64_t len);
    int64_t (*lseek)(file_t* file, int64_t off, int whence);
    int     (*fsync)(file_t* file);
};
```

#### dentry 的所有权与状态机（这份 vtable 的配套契约）

**所有权：**

| 东西 | 谁分配/填充 | 谁绝不能碰 |
|---|---|---|
| `d_parent` / `d_name` / `d_sb` | VFS `d_alloc` | 后端 |
| `d_count` / `d_lock` | VFS | 后端 |
| `d_hash_node` / `d_lru_node` / `d_sb_node` / `d_child_node` / `d_alias_node` | VFS | 后端 |
| `d_subdirs` / dcache 桶 | VFS | 后端 |
| `d_inode` / `d_flags` 状态位 | VFS 的 `d_instantiate` / `d_add_negative` / `d_drop` | 后端 |
| 目标 inode 的分配/初始化 | 后端（`create/mkdir/mknod/symlink`） | VFS |
| 目录条目 `tmpfs_dirent` | 后端 | VFS |

> **硬规则：后端不把 dentry 插进哈希桶，也不改父链/别名链/LRU。**
> 后端只返回 `inode_t*`（或 nullptr）；`d_instantiate` / `d_add_negative` 是 VFS 的
> 唯一入口。这样「dentry 状态」只有一处代码会改，施工队不需要同时理解两套链表。

`d_instantiate` / `d_add_negative` 只做侵入链（哈希桶、父 `d_subdirs`、inode 别名链）
操作，**不分配内存、不可失败**；因此后端成功返回后，VFS 不会出现「实例化失败、
还要回滚后端」的第三态。需要分配的东西（dentry 对象、名字）在调用后端之前就已备好。

**为什么用 `inode_t** out_inode`，而不是让后端直接写 `dentry->d_inode`：**
如果后端自己改 dentry，它就必须知道「什么时候入哈希、什么时候入父链、什么时候
加别名、d_count 怎么算」——每个后端（tmpfs / RavenFS / dev / proc）都会各写一遍，
且很容易和 dcache 的不变量打架。把 dentry 状态收归 VFS，后端只回答「目录里有没有
这个 inode / 我新建了哪个 inode」，接口更窄，也更容易在宿主单测里伪造后端。

**dentry 的四个状态：**

| 状态 | `d_flags` | `d_inode` | 在哈希桶？ | 在父链？ | 在 LRU？ | 典型来源 |
|---|---|---|---|---|---|---|
| NEW | `DCACHE_NEW` | null | 否 | 否 | 否 | `d_alloc` 刚分配 |
| NEGATIVE | `DCACHE_NEGATIVE` | null | 是 | 是 | d_count==0 时 | lookup 未命中 |
| POSITIVE | 0 | 非空 | 是 | 是 | d_count==0 时 | lookup 命中 / create 成功 |
| UNHASHED | `DCACHE_NEGATIVE` 或保留正项 | 可空/非空 | 否 | 是 | 否 | unlink/rmdir/rename 目标 |

状态转移只由 VFS 做：

```
d_alloc → NEW
NEW --lookup 命中/未命中--> POSITIVE / NEGATIVE（入哈希 + 父链）
NEW --create 成功-------> POSITIVE（入哈希 + 父链 + 别名链）
NEGATIVE --create 成功--> POSITIVE（原地；清 NEGATIVE；入别名链）
POSITIVE --unlink/rmdir--> UNHASHED --d_count==0--> 释放
POSITIVE --rename 目标--> UNHASHED --d_count==0--> 释放
POSITIVE --rename 源----> 改 parent/name，重插哈希（仍是 POSITIVE）
```

`NEW` 的 `d_count` 初始为 1（调用者持有）；`d_instantiate` / `d_add_negative`
不改变它。调用者 `dput` 后若归零，才进 LRU（负项/正项都一样）。

**各操作的约定：**

> 两条最常见的来源，先记住这个就不会混：
>
> ```
> 普通 open/stat：
>   dcache miss → VFS d_alloc(NEW) → i_op->lookup(..., &inode)
>               → VFS d_instantiate(正项) / d_add_negative(负项)
>
> open(O_CREAT) 新建：
>   路径解析先得到 NEGATIVE（或 VFS 直接 d_alloc NEW）
>               → i_op->create(..., &new_inode)
>               → VFS d_instantiate(同一个 dentry，原地变正项)
> ```
>
> 后端在这两条链里都**只读 name、只写 `*out_inode`**；dentry 的入哈希/父链/
> 别名链全部由 VFS 在两个箭头之后完成。

1. `lookup(dir, candidate, out_inode)`
   - `candidate` 是 **NEW** 状态，VFS 已填好 parent/name/sb，`d_inode=null`。
   - 后端在 `tmpfs_dir.by_name` 里查名字：
     - 命中：`inode_get(target)`（给 dentry 的**额外**引用；目录条目自己的引用不变），
       `*out_inode = target`，返回 0；
     - 未命中：`*out_inode = nullptr`，返回 0；
     - 出错：返回 `-errno`，**不写 `*out_inode`**（VFS 会忽略）。
   - 返回后 VFS：
     - `*out_inode != nullptr` → `d_instantiate(candidate, *out_inode)`；
     - `nullptr` → `d_add_negative(candidate)`；
     - `ret < 0` → `d_free(candidate)`。
   - **后端不决定正/负，也不入哈希**；它只回答「这个目录里有没有这个 inode」。
2. `create/mkdir/mknod/symlink(dir, new_dentry, ..., out_inode)`
   - `new_dentry` 通常是前一次 lookup 留下的 NEGATIVE；也可能是 VFS 新分配的
     NEW（例如 `O_CREAT` 直接解析到不存在的名字）。两种状态都合法。
   - 后端：分配 inode、初始化、把 `tmpfs_dirent` 插入父目录真相；成功后
     `*out_inode = inode_get(new_inode)`（给 dentry 的**额外**引用；目录条目自己的
     引用仍由 `tmpfs_dirent` 持有），返回 0。
   - 返回后 VFS 调 `d_instantiate(new_dentry, *out_inode)`：
     - 若 dentry 已哈希（NEGATIVE）→ 原地变 POSITIVE，清 `DCACHE_NEGATIVE`，
       加入 inode 别名链；
     - 若 dentry 未哈希（NEW）→ 入哈希 + 父链 + 别名链。
   - 后端失败：必须回滚自己已做的目录/inode 变更；VFS 不动 dentry（负项保留）。
3. `link(old_dentry, new_dir, new_dentry)`
   - 后端插入目录条目 + `i_nlink++`；VFS 拿 `old_dentry->d_inode` 的一个引用，
     对 `new_dentry` 做 `d_instantiate`。
4. `unlink/rmdir(dir, dentry)`
   - `dentry` 是 POSITIVE；后端只删 `tmpfs_dirent`、改 nlink；VFS 成功后
     `d_drop(dentry)`。后端不改 `d_inode`/`d_flags`。
5. `rename(old_dir, old_dentry, new_dir, new_dentry, flags)`
   - 两个 dentry 都是已解析的；后端只迁移目录条目/改 nlink；VFS 成功后做
     `d_move(old_dentry, ...)` / `d_drop(new_dentry)`。
6. **错误路径**：任何后端操作失败，dentry 状态一律不变；VFS 不替后端猜
   「半成功」。后端要么完整改完目录真相，要么回滚干净。

- **可空 = 不支持**：VFS 统一把空成员翻译成 `-EOPNOTSUPP`；0.2.0 不额外加
  capability bits。台账里「iops/fops 成员集合」是实验重灾区，第一步先控制成员数，
  等出现「同一操作两种语义」再加能力位（例如 RavenFS 的 `O_DIRECT`）。
- `getdents` 放在 `inode_ops`（跟主文档 §3.2 的表一致），参数带 `file*` 拿 cookie。
- `file_ops` 的 `read/write` 接收**内核缓冲**；用户缓冲的拷贝/校验在 syscall 层
  用 `user_mem` 做，避免后端自己处理用户指针。

### 3.9 页背衬：inode 即 host

```cpp
// 只画关系，不重复 content_tree 定义
inode_t
 ├── content_host_t host   // offset 0
 │    ├── window_size     // 当前最高已访问窗口；按需扩展
 │    ├── rmap            // 0.2.0 空；0.2.2 才用
 │    ├── refcount        // 映射/绑定计数；**不是 i_count**
 │    └── lock            // 保护 tree.pages + rmap + window_size
 └── content_tree tree    // page_index_t = XArray<chunk*>
      └── chunk { in_window_off, real_address=paddr, order=0, state=RESIDENT,
                  map_count, pin_count }
```

读写路径（0.2.0，无 mmap）：

```
read(file, kbuf, len):
  i_rwsem.read_lock
  loop per 4K page:
    host.lock → 查 tree.pages.find(off)
      命中：chunk->pin_count++，记录 paddr
      未命中：视为洞，产出零页（read 不分配）
    host.lock 放
    从 PHYACC_VA(paddr) 拷到 kbuf（或直接填零）
    host.lock → pin_count--
  i_rwsem.read_unlock

write(file, kbuf, len):
  i_rwsem.write_lock
  loop per 4K page:
    host.lock → 查/分配 chunk（分配 4K 帧、清零、insert、pin）
    host.lock 放
    从 kbuf 拷到 PHYACC_VA(paddr)
    host.lock → pin_count--
  i_size 扩展（i_lock）
  i_rwsem.write_unlock
```

硬约束：

1. **单一数据面**：tmpfs 文件页只存在 `inode.tree`；禁止另开 `XArray<page>` 或
   「小文件 inline 数组」第二套。0.2.2 的 mmap 直接复用同一棵树，不搬家。
2. **洞 = 无 chunk**：读缺失 chunk 返回零，不分配；写缺失 chunk 才分配零页。
3. **截断零化**：`truncate` 缩短到页内时，必须把 `[new_size, page_end)` 清零；
   否则之后 `truncate` 增长会暴露旧数据。这是安全不变量（§6.1 I9）。
4. **pin 的使用**：读/写拷贝用户/物理页期间释放 `host.lock`，靠 `pin_count`
   阻止并发 truncate/回收释放该 chunk；拷贝完再 `put`。0.2.0 单核也要有，
   因为 shadow 路径可被抢占。
5. **0.2.0 不 `host_publish`**：`content_tree` 的全局存活链是给 0.2.3 kswapd 用的；
   0.2.0 不把 inode 树挂进全局链，避免 `host_as_pure_mem` 的既有调用点把 inode
   当 `pure_mem_t`。0.2.2 加 `klass` 分派 + 发布，同一跳补所有 cast 点（§9-R3）。
6. **帧分配失败**：`FreePagesAllocator` 失败或超 `max_pages` → `-ENOSPC`；
   内核对象分配失败（dentry/inode/file）→ `-ENOMEM`。两者不混。

#### 读写分层与锁持有

为了避免「后端直接摸用户指针」「持页锁跨缺页」两个坑，读写分三层：

```
syscall 层        fd→file、校验、用户缓冲分块、f_pos 推进
  ↓
vfs_file 层       REG：取 i_rwsem（read 共享 / write 独占）跨整次调用；
                  调 fops 的 read/write；短读写按块累计
  ↓
fops（tmpfs）     只接收内核 staging 块；做页查找/分配/pin/拷页；
                  不碰用户指针，不推进 f_pos（f_pos 由 syscall 层推进）
```

- **i_rwsem 持整次逻辑调用**，因此允许在它内部做用户缺页/睡眠；这是 `krwlock`
  可睡眠的原因。O_APPEND 的「读 size + 写」也在同一独占区内完成。
- **f_pos 只在一个地方推进**（syscall 层），避免 fops 与 syscall 双重推进导致
  偏移错乱；fops 若需要偏移，从 `file->f_pos` 只读取快照。
- **f_lock 不与 host.lock 嵌套**：syscall 层先取 `f_lock` 快照/更新 `f_pos`，
  放锁后再调 fops；fops 内部只用 `i_lock`/`host.lock`。
- 非 REG（console 等）跳过 `i_rwsem`；由具体 fops 自己保证串行（console 有 out_ring
  自带的锁）。

### 3.10 计数器与限额

| 计数器 | 位置 | 谁写 | 谁读 |
|---|---|---|---|
| `nr_inodes` | `tmpfs_sb_info` | inode 分配/销毁 | `statfs`、泄漏测试 |
| `nr_pages` | `tmpfs_sb_info` | chunk 分配/释放 | `statfs`、ENOSPC |
| `dcache->nr_entries` | `dcache_t` | dentry 插入/回收 | 泄漏测试、`/proc` 后续 |
| `handle_table->nr_files` | `handle_table_t` | file 创建/销毁 | 泄漏测试 |
| `process->fds` 占用数 | `fd_table_t` | open/close | `EMFILE`、测试 |

---

## 4. 形状与功能的互相拟合

### 4.1 字段 → 消费者（每个字段必须有主）

| 字段 | 0.2.0 消费者 | 判断 |
|---|---|---|
| `superblock_t.s_dev` | `fstat.st_dev`、`statfs.f_fsid` | 有主 |
| `s_magic` | `statfs.f_type`、调试 | 有主 |
| `s_flags` | 0.2.0 恒 0；`statfs.f_flags` | 弱主；标 `[实验]`，若 statfs 不需要可删 |
| `s_max_name_len` | `ENAMETOOLONG`、`statfs.f_namelen`、dentry 分配 | 有主 |
| `s_mount_count` | sb 生命周期；多 view 共享同一 sb | 有主 |
| `s_root` | sb 的根 inode/dentry；mount 时作为 `vfsmount.mnt_root` 来源 | 有主 |
| `s_fs_info` | tmpfs 计数器/限额 | 有主 |
| `s_dentries` / `s_inodes` | sb 拥有链；umount 时从全局 dcache/inode_hash 摘条目 | 有主 |
| 全局 `g_dcache` / `g_inode_hash` | 身份唯一、回收（键含 sb） | 有主 |
| `s_vfs_lock` | 命名空间串行化、dcache 与后端同事务 | 有主 |
| `vfs_view.root` | 绝对路径起点；`..` 到根的边界 | 有主 |
| `vfs_view.mounts` | 本 view 的挂载表；跨挂载解析 | 有主 |
| `vfs_view.refcount` | kshell/测试/进程持有；销毁门闩 | 有主 |
| `vfsmount.mnt_parent/mnt_mountpoint` | `..` 跨挂载、getcwd 拼路径 | 有主 |
| `vfsmount.mnt_view` | path → view；mount/umount 归属 | 有主 |
| `inode.i_ino` | 身份键、`st_ino` | 有主 |
| `i_mode` | `st_mode`、d_type、类型分派 | 有主 |
| `i_uid/i_gid` | `st_uid/gid`、D-17 存储 | 有主（仅透传） |
| `i_nlink` | `st_nlink`、unlink/rmdir/rename/link | 有主 |
| `i_flags` | `I_ORPHAN` 延迟回收、`I_NEW` 防可见 | 有主 |
| `i_rdev` | `st_rdev`、mknod | 有主 |
| `i_size` | `st_size`、read EOF、truncate、getdents | 有主 |
| 时间三元组 | `st_atime/mtime/ctime` | 有主（**每次 read 更新 atime**，§10-Q8） |
| `i_count` | 生命周期 | 有主 |
| `i_lock` / `i_rwsem` | 并发正确性 | 有主 |
| `i_hash` / `i_sb_node` / `i_dentry_aliases` | 身份表、sb 拥有链、回收/调试 | 有主 |
| `host` / `tree` | 文件页 | 有主 |
| `dentry.d_parent` | `..`、`getcwd`、回收 | 有主 |
| `d_inode` | 正/负项、命中 | 有主 |
| `d_count` | 生命周期、LRU | 有主 |
| `d_flags` | 负项等缓存状态 | 有主 |
| `d_mount_count` | rmdir/rename 的 EBUSY；回收保护 | 有主 |
| `d_subdirs` / `d_sb_node` | 回收顺序、umount 时从全局表摘除、调试 | 有主 |
| `tmpfs_dirent.d_off` | getdents cookie | 有主 |
| `tmpfs_dir.by_off` | getdents 稳定顺序 | 有主 |
| `tmpfs_dir.parent_ino` | `..` 的 d_ino（M5-2） | 有主（mkdir / 跨父 rename） |
| `file.f_pos` | read/write/lseek | 有主 |
| `file.f_flags` | O_APPEND/O_TRUNC 等 | 有主 |
| `file.f_private` | console 环 | 有主（仅 console） |
| `path_t` | 解析、cwd | 有主 |

### 4.2 操作 → 结构读写（每个动作必须有承载）

| 操作 | 读 | 写 | 关键锁 |
|---|---|---|---|
| `lookup` | dcache 桶、`d_parent`、`tmpfs_dir.by_name` | 后端只写 `*out_inode`；VFS 插入/实例化 dentry | `s_vfs_lock(read)` → `dcache.lock` |
| `create/mkdir/mknod` | 父 `tmpfs_dir`、dcache 负项 | 后端：`tmpfs_dir` 插入 + inode 分配；VFS：`d_instantiate` | `s_vfs_lock(write)` → `i_lock` |
| `unlink` | 父目录条目、目标 inode | 后端：删 `tmpfs_dirent`、`i_nlink--`；VFS：`d_drop` | `s_vfs_lock(write)` → `i_lock` |
| `rmdir` | 目标 `nr_entries`、`d_mount_count` | 后端：删条目、`i_nlink=0`、父 `i_nlink--`；VFS：`d_drop` | 同上 |
| `rename` | 两个父目录、源/目标 dentry、目标条目 | 后端：`tmpfs_dirent` 迁移 + `i_nlink`；VFS：`d_move`/`d_drop` | `s_vfs_lock(write)` → `i_lock` |
| `link` | 目标 inode、新父目录 | 后端：`tmpfs_dirent` 插入 + `i_nlink++`；VFS：`d_instantiate` | 同上 |
| `symlink` | 父目录、目标字符串 | 后端：LNK inode + 写目标 + 插入条目；VFS：`d_instantiate` | 同上 |
| `readlink` | `inode.i_size`、`tree` | 无（atime 可选） | `i_rwsem(read)` |
| `read` | `f_pos`、`i_size`、`tree` | `f_pos`、atime、`pin_count` | `i_rwsem(read)` → `i_lock` / `host.lock`（`f_lock` 只做快照） |
| `write` | `f_pos/f_flags`、`i_size`、`tree` | 分配/写 chunk、`i_size`、`f_pos`、mtime/ctime | `i_rwsem(write)` → `i_lock` / `host.lock` |
| `truncate` | `i_size`、`tree` | 释放/零化 chunk、`i_size`、mtime/ctime | `i_rwsem(write)` → `i_lock` → `host.lock` |
| `fallocate` | `i_size`、`tree` | 预分配/清零/打洞、可能 `i_size` | 同上 |
| `getdents` | `tmpfs_dir.by_off`、`parent_ino`、`f_pos` | `f_pos`（VFS 层推进到最后一个 `d_off`） | `s_vfs_lock(read)` → `f_lock`（缓冲后拷用户） |
| `chdir` | 路径解析 | `process.cwd` | `s_vfs_lock(read)` → `cwd_lock` |
| `getcwd` | `d_parent` 链 | 内核缓冲 | `s_vfs_lock(read)` |
| `fstat` | `inode` 元数据 | 无 | `i_lock` |
| `statfs` | `tmpfs_sb_info` | 无 | `s_lock` |
| `mount/umount`（内部） | `view->mounts/root`、`mnt_mountpoint`、`d_mount_count` | 插入/摘除 mount 链、引用计数 | `s_vfs_lock(write)` → `view->lock` |
| `close` | fd 表、handle 表 | 摘 fd、`f_count--`、可能销毁 file | `fd_lock` / handle 桶锁 |

### 4.3 RavenFS 形状输入对照（咬合检查）

| RavenFS 形状（真值） | VFS 承载 | tmpfs 对应 | 结论 |
|---|---|---|---|
| 256B packed inode（REG/LNK/CHR/BLK/FIFO/SOCK） | `inode_t` 不字节拷贝；字段逐项映射 | `tmpfs_inode_t` 容器 | 通过：VFS 字段是中立超集，不是 packed 布局 |
| `type:6` 值 = `S_IFMT >> 12` | `i_mode` 高 4 位 | 同编码 | 通过：VFS 用 Linux `S_IFMT` 编码，后端直接拼 |
| `st_ino = idx + 1`，根 idx=0 | `i_ino` 透传 | tmpfs 自己编号（root=1） | 通过：VFS 不重编号 |
| 目录 `link_count = 2 + 直属子目录数`（D-12） | `i_nlink` | 同规则 | **必须一致**，作为契约测试 |
| 目录 `size = 条目数` | `i_size` | 同规则 | 通过；VFS 不当字节 |
| 名字 ≤ 552B（40B 内联 + 外置） | `dentry`/`tmpfs_dirent` 的 `name_len` 为 `uint16_t`，上限由 `s_max_name_len` 给 | tmpfs 255 | 通过：VFS 不写死 255 |
| dentry B+ 树 `(hash, name)` | `tmpfs_dir.by_name` 只按名字；dcache 自己的哈希 | tmpfs 用名字树 | 通过：VFS 不借用 RavenFS 的 XXH64 |
| 文件四形态 inline/direct/extent（D-5） | `i_size` + 后端 `data_root` 语义 | tmpfs 只有「页 / 洞」 | 通过：VFS 只认「offset → 页」，形态归后端 |
| 文件 `size <= 160` 为 inline | 不映射到 VFS 字段 | tmpfs 无 inline | 通过：这是后端私有判定 |
| 设备 `rdev` 在 `inline_data[0:4]` | `i_rdev` | `i_rdev` | 通过：VFS 给中立设备号 |
| mount options 读写同构（D-9） | `vfsmount.mnt_flags` + `s_fs_info` | 0.2.0 无 options | 0.2.0 不验；结构留位 |
| owner 按创建者（D-17） | `i_uid/i_gid` | 0.2.0 全 0 | 字段在；权限检查 0.2.0.x 补课 |

> **M0-4 复核补注（2026-12-13，待设计方确认）**
>
> 逐行对照 `../ravenfs/include/disk_struct_v2.0.h` 后，矩阵**没有「只有 tmpfs 能实现」的格子**，
> 但要写死三条约束，否则「直接拼」在扩展时会静默出错：
>
> 1. **type 位宽不对称**：RavenFS `type` 是 6 bit，VFS `i_mode` 的 `S_IFMT` 是 4 bit。
>    当前枚举最大 12（`INODE_TYPE_SOCK`），装得下；但 6-bit 域允许 ≥16 的值。
>    约束：后端填 `i_mode` 前断言 `type <= 15`；将来真出现 ≥16 的类型，走显式映射表，
>    不许直接左移——那是 ABI 级变更，要动 `i_mode` 契约。
> 2. **inline/direct/xattr 归后端**：`data_root`、`direct` 位、`inline_data[160]`、
>    `mode_xattr` 都是后端形态；VFS core（path/open/stat）**禁止读 `inode.tree` 判形态**，
>    只能经 `i_fop`/`i_op`。tmpfs 自己的 fops 当然可以碰自己的树。
> 3. **`i_flags` 不混用**：VFS 的 `i_flags` 只放 `I_NEW/I_ORPHAN/I_FREEING`；
>    RavenFS 的 `i_flags:57` 留在后端容器里，禁止借 VFS 字段透传。
>
> 其余行（256B packed inode、`st_ino=idx+1`、D-12 nlink、目录 size=条目数、552B 名字、
> rdev 位置、mount options 同构）确认通过，无字段缺口。

### 4.4 被否决的替代形状（写下来防止绕回）

| 替代方案 | 为什么否决 |
|---|---|
| **dentry 直接当 tmpfs 目录真相** | 会让 `dcache 是缓存` 只对 RavenFS 成立；rename/unlink 的失效测试变成「自己改自己」，无法证伪 R19。 |
| **tmpfs 文件页用独立 `XArray<page>`，0.2.2 再迁 content_tree** | 两套数据面，0.2.2 必须搬家并处理并发；违反「唯一抓页路径」R1。 |
| **`inode_t` 里放 `void* i_private` 指后端** | 多一个可失效指针，违背「容器模式」；用首成员容器 + `alloc_inode` 尺寸即可。 |
| **dcache/inode_hash 每个 sb 一张表** | 全局缓存应当只有一个身份空间；per-sb 表会让同一 `(sb,i_ino)` 在跨表查找时出现“查哪张”的分支。选全局单表（键含 sb），umount 用 `s_dentries`/`s_inodes` 拥有链清理。台账软项按此更新。 |
| **mount 表全局单表，不引入 view** | 0.2.0 的 `tmpfs_test` 挂载会污染系统根；mountpoint 也无法按 view 区分。view 是「隔离 + 可销毁 + uexec 传递」的最小载体。 |
| **每个 kshell 命令都新建 view** | 命令之间的挂载/文件互不可见，违背 kshell 作为「一个会话」的语义；只有 `tmpfs_test` 这种显式隔离测试才新建 view。 |
| **file 持 dentry** | rename/unlink 要改所有打开文件；0.2.0 没有 `/proc/self/fd` 需求，先不背。 |
| **dentry 名字借用 `tmpfs_dirent.name`** | dentry 可能在后端条目删除后仍被 path 临时持有；借用会悬空。两份名字是有意冗余。 |
| **目录 `getdents` 用「排序下标」当 cookie** | 插入/删除会让旧 cookie 指错条目；用单调 `d_off` + 创建序链。 |
| **`s_vfs_lock` 换成 per-dentry `d_seq` 重验证** | 0.2.0 单核、tmpfs 无 I/O，粗粒度读写锁最便宜且能直接证明 R19；per-dentry 版本等 RavenFS/性能数据。 |

---

## 5. 0.2.0 功能矩阵（完整体交付清单）

### 5.1 syscall 矩阵

图例：✅ 本轮做；❌ 本轮不做（显式错误，或标 0.2.0.x 后补）。

| 调用（Linux nr） | 本轮 | VFS 核心动作 | tmpfs 后端动作 | 主要结构 | 主要错误 |
|---|---|---|---|---|---|
| `openat` 257 | ✅ | 路径解析、权限位/flag 校验、fd 分配 | `lookup` / `create` | dentry、inode、file、fd | ENOENT/ENOTDIR/EISDIR/EEXIST/ELOOP/EMFILE/ENOSPC/EFAULT |
| `read` 0 | ✅ | fd→file→fops、用户缓冲 | 页/洞读取 | file、inode.tree、chunk | EBADF/EISDIR/EFAULT/EINVAL |
| `write` 1 | ✅ | 同上；fd 1/2 走 console fops | 页分配/写、扩 size | file、inode.tree、chunk | EBADF/EISDIR/ENOSPC/EFBIG/EFAULT |
| `close` 3 | ✅ | 摘 fd、丢 file 引用 | 无 | fd 表、handle 表、file | EBADF |
| `lseek` 8 | ✅ | 改 `f_pos` | 无 | file | EBADF/EINVAL |
| `fstat` 5 | ✅ | 组 `struct stat` | 读 inode 元数据 | inode | EBADF |
| `newfstatat` 262 | ❌ 0.2.0.x | 路径 stat、`AT_SYMLINK_NOFOLLOW` | 读 inode | dentry/inode | ENOENT/EFAULT |
| `getdents64` 217 | ✅ | 用户缓冲校验、分块 | 遍历 `by_off` + `.`/`..` | tmpfs_dir、file | EBADF/ENOTDIR/EINVAL/EFAULT |
| `mkdir` 83 | ✅ | 路径解析、父目录校验 | 分配 DIR inode + 条目 | tmpfs_dir、inode | EEXIST/ENOTDIR/ENOSPC/ENAMETOOLONG |
| `rmdir` 84 | ✅ | 空目录/挂载点检查 | 删条目、nlink 调整 | tmpfs_dir、inode、dentry | ENOTEMPTY/EBUSY/ENOENT |
| `unlink` 87 | ✅ | 非目录检查 | 删条目、nlink--、orphan | tmpfs_dir、inode、dentry | EISDIR/ENOENT |
| `rename` 82 | ✅ | 跨目录/替换/后代检查、dcache 迁移 | 条目迁移、nlink 调整 | 两个 tmpfs_dir、dentry | ENOENT/ENOTDIR/EISDIR/ENOTEMPTY/EINVAL/EXDEV |
| `link` 86 | ✅ | 非目录检查 | 新条目、nlink++ | tmpfs_dir、inode | EPERM/EEXIST/EMLINK |
| `symlink` 88 | ✅ | 目标长度/父目录 | 分配 LNK inode、写目标 | inode.tree、tmpfs_dir | EEXIST/ENAMETOOLONG/ENOSPC |
| `readlink` 89 | ✅ | 缓冲校验 | 读目标字节 | inode.tree、i_size | EINVAL/ENOENT/EFAULT |
| `chdir` 80 | ✅ | 路径解析、目录检查 | 无 | process.cwd、dentry | ENOENT/ENOTDIR/EFAULT |
| `getcwd` 79 | ✅ | 父链回溯、缓冲 | 无 | dentry、vfsmount | ERANGE/EFAULT/ENOENT |
| `truncate` 76 | ✅ | 路径解析、可写检查 | 释放/零化页 | inode | EISDIR/ENOSPC/EFBIG/EFAULT |
| `ftruncate` 77 | ❌ 0.2.0.x | fd→file→inode | 同上 | file、inode | EBADF/EISDIR/EFBIG |
| `fallocate` 285 | ✅ | mode/offset/len 校验 | 预分配/打洞/零化 | inode.tree | EOPNOTSUPP/EISDIR/ENOSPC/EFBIG |
| `statfs` 137 | ✅ | 路径解析、结构组装 | 计数器 | tmpfs_sb_info | ENOENT/EFAULT |
| `mknod` 133 | ✅ 空桩 | 类型校验 | 创建 CHR/BLK/REG inode；打开 `-ENODEV` | inode、tmpfs_dir | EEXIST/EPERM/EOPNOTSUPP |
| `fsync` 74 | ✅ | fops 直通 | 无操作返回 0 | file | EBADF |
| `mmap` 9（file-backed） | ❌ 0.2.2 | — | — | — | — |
| `msync` 26 | ❌ 0.2.2 | — | — | — | — |
| `ioctl` | ❌ | — | — | — | ENOTTY（占位） |
| `xattr` 整族 | ❌ | — | — | — | ENOSYS（不占编号） |
| `O_TMPFILE` | ❌ | `openat` 检测标志 | — | — | EOPNOTSUPP |
| `O_DIRECT` | ❌ | `openat` 检测标志 | — | — | EOPNOTSUPP（D-4） |

> **mknod 的归属（2026-12-13 拍板）**：0.2.0 纳入，但只是空桩（创建 inode +
> 类型/rdev/stat；打开 `-ENODEV`）。**0.2.2.5 必须接线实现**：底座已有 NVMe 驱动，
> bdev 页缓存/audit 需要真实设备 inode，不能把空桩拖到 0.2.7。

### 5.2 语义细则（会被测试逐条打）

#### openat

- `AT_FDCWD` + 绝对/相对路径；不支持 `dirfd` 为真实目录 fd（0.2.0 只 `AT_FDCWD`）。
- flags 白名单：`O_RDONLY/O_WRONLY/O_RDWR/O_CREAT/O_EXCL/O_TRUNC/O_APPEND/
  O_DIRECTORY/O_NOFOLLOW/O_CLOEXEC`；其余（含 `O_TMPFILE/O_DIRECT/O_PATH`）→
  `-EOPNOTSUPP` 或 `-EINVAL`，在 UABI 头里写死。
- `O_CREAT` 且不存在：在父目录 `tmpfs_dir` 插入条目 + 初始化 inode，**同事务**
  实例化 dcache 负项；`O_EXCL` 已存在 → `-EEXIST`。
- `O_TRUNC` 且可写：打开后 `truncate(0)`；`O_RDONLY|O_TRUNC` 建议 `-EINVAL`。
- `O_DIRECTORY` 非目录 → `-ENOTDIR`；目录以 `O_WRONLY/O_RDWR` 打开 → `-EISDIR`。
- 尾斜杠：路径以 `/` 结尾时要求最终对象是目录，否则 `-ENOTDIR`；`O_CREAT`
  带尾斜杠 → `-EISDIR`。
- 打开符号链接：默认跟随；`O_NOFOLLOW` 命中最终符号链接 → `-ELOOP`。
- 成功返回 fd；`file->f_pos = 0`（`O_APPEND` 在写时取 `i_size`，不预置）。

#### read / write

- `read` 到 `i_size` 为止；洞返回零；`i_size` 外返回 0（EOF）。
- `write` 超过 `VFS_MAX_FILE_SIZE` 或 `off+len` 溢出 → `-EFBIG`。
- `O_APPEND`：在 `i_rwsem(write)` 内取 `i_size` 作为本次写起点；`f_pos` 更新到写后位置。
- 短读写：用户缓冲在跨页边界缺页时，已完成的字节数返回；一个字节都没做 → `-EFAULT`。
  这条与 `user_mem::read_span/write_span` 的既有语义对齐。
- 目录 `read/write` → `-EISDIR`；设备节点在 0.2.0 打开即 `-ENODEV`。
- `write` 更新 `mtime/ctime`；`read` **每次更新 `atime`**（§10-Q8）。

#### lseek

- `SEEK_SET/CUR/END`；结果 `< 0` → `-EINVAL`；允许越过 EOF；`f_pos` 用 `uint64_t`，
  但 `lseek` 的负偏移检查在转换前做。

#### fstat / stat 字段

- `st_dev = sb->s_dev`；`st_ino = i_ino`；`st_mode = i_mode`；`st_nlink = i_nlink`；
  `st_uid/gid = i_uid/i_gid`；`st_rdev = i_rdev`（仅设备）；
  `st_size = i_size`；`st_blksize = 4096`；`st_blocks = 页数 * 8`；
  `st_atime/mtime/ctime` 秒 + 纳秒。
- **布局在 `abi/usercall_abi.h` 冻结**（`struct stat` 按 Linux x86_64 字节布局）；
  本文不复制字段偏移，实现前先补 ABI 头（§8 第 0 步）。
- 目录 `st_size = 条目数`（后端定义）；测试不得假设它是字节数。
- `st_nlink` 目录按 D-12；REG/LNK 按名字数。

#### mkdir / rmdir

- `mkdir`：父必须是目录；名字不能为空、`"."`、`".."`、含 `/`；超
  `s_max_name_len` → `-ENAMETOOLONG`；已存在 → `-EEXIST`。
- 新目录 `i_nlink = 2`；父 `i_nlink++`；`i_size = 0`。
- `rmdir`：目标必须目录；`nr_entries != 0` → `-ENOTEMPTY`；`d_mount_count > 0`
  （在任一 view 里是挂载点）→ `-EBUSY`；根 → `-EBUSY`；成功后目标 `i_nlink = 0`，
  父 `i_nlink--`。
- 删除目录时，目录下缓存的负 dentry 全部失效/回收；正项不可能存在（空目录）。

#### unlink

- 目标是目录 → `-EISDIR`；`i_nlink--`；若变 0：
  - 无打开 file → 立即释放页和 inode；
  - 有打开 file → `I_ORPHAN`，等最后一个 file 引用释放（POSIX 语义）。
- 删除名字后，dcache 中对应正项 `d_drop`（变负项或直接摘除），不得留下指向
  已删 inode 的幽灵路径。

#### rename

- 支持 flags：`0` 与 `RENAME_NOREPLACE`；`RENAME_EXCHANGE`/`RENAME_WHITEOUT` →
  `-EOPNOTSUPP`（0.2.0 暂不支持 EXCHANGE，§10-Q6）。
- 源/目标同一 dentry（同父同名）→ 0，无副作用。
- 目标存在：
  - 文件覆盖文件：允许；目标 inode `i_nlink--`，可能 orphan；
  - 目录覆盖空目录：允许；目标目录 `i_nlink=0`，双方父 `i_nlink` 调整；
  - 目录覆盖非空目录 → `-ENOTEMPTY`；
  - 文件覆盖目录 / 目录覆盖文件 → `-EISDIR` / `-ENOTDIR`；
  - 目标是挂载点（`d_mount_count > 0`）→ `-EBUSY`。
- 源是目录且目标是自己的后代 → `-EINVAL`（沿 `d_parent` 链检查，也在后端
  条目链检查，防止 dcache miss 时漏判）。
- 跨 sb → `-EXDEV`（0.2.0 的 `tmpfs_test` 可挂子 tmpfs 造跨 sb 用例；结构保留）。
- 开放文件：file 不持 dentry，rename 不影响已打开 file；`fstat` 仍看旧 inode。
- dcache：源 dentry 若存在，迁移 `d_parent/d_name` 并重插哈希；目标 dentry（若存在）
  摘链、丢 inode 引用；目标负项必须清掉。后端条目先改，dcache 迁移在同一把
  `s_vfs_lock(write)` 内完成，保证 `lookup` 看不到中间态。

#### link

- 目标必须是 REG/LNK（非目录）；`i_nlink == UINT32_MAX` → `-EMLINK`；
  新名字已存在 → `-EEXIST`；跨 sb → `-EXDEV`。
- `i_nlink++`，目录条目指向同一 inode；dcache 实例化新 dentry（别名链）。

#### symlink / readlink

- 目标长度：`0` → `-ENOENT`（Linux 行为）；`> VFS_PATH_MAX-1` → `-ENAMETOOLONG`；
  不做目标可达性校验（悬空符号链接合法）。
- 目标字节存在 `inode.tree`（与普通文件同一页真相），`i_size = 目标长度`；
  不做 inline fast path（§10-Q9）。
- 解析：相对目标以「符号链接所在目录」为基准；绝对目标从当前 `vfs_view` 的根
  （`view->root`，不是全局根）重启；`symlink_hops > MAXSYMLINKS(40)` → `-ELOOP`。
- `readlink`：不跟随最终符号链接；`bufsiz == 0` → `-EINVAL`；拷贝
  `min(i_size, bufsiz)` 字节，不加 NUL。

#### getdents64

- 只允许目录 fd；缓冲不足一个条目 → `-EINVAL`；已写部分条目后不足 → 返回已写字节。
- 合成 `.`（d_off=1）与 `..`（d_off=2），`d_ino` 分别为本目录/父目录的 `i_ino`；
  真实条目按 `by_off` 从 `f_pos` 之后开始。
- `d_type = i_mode >> 12`（Linux 值），未知类型用 `DT_UNKNOWN`。
- **不在持 `s_vfs_lock` 时拷贝用户缓冲**：先在内核 staging（kalloc 的固定块，
  不占大栈）拼好，放锁后再 `copy_to_user`；拷贝成功才推进 `f_pos`。
- cookie 语义：`d_off` 是本条目的稳定 id；下一次调用从 `> f_pos` 开始。
  用户把它当 opaque；不承诺 Linux 的「下一项偏移」内部约定。

#### chdir / getcwd

- `chdir`：路径解析后必须是目录；把 `process.cwd` 换成新 path（旧 path put）。
- `getcwd`：从 `cwd.dentry` 沿 `d_parent` 上溯到 `view->root`，逐段前插；
  跨挂载时经过 `mnt_mountpoint` 拼出挂载点路径；结果以 `/` 开头；
  `size == 0` → `-EINVAL`；放不下 → `-ERANGE`。
- cwd 被删除：rmdir 允许删除一个仍是 cwd 的空目录（cwd 只是引用，不阻止删除）；
  cwd 的 dentry 被摘哈希但对象仍在（`d_count>0`），父链仍可回溯，`getcwd` 仍能拼出
  **旧路径**；但该路径已不可达。建议返回 `-ENOENT`（Linux 的 "(unreachable)" 是
  libc 行为，不是 syscall 返回值）。
- `getcwd` 重建路径时持 `s_vfs_lock(read)`，防止 rename 改父链导致混合路径；
  用户拷贝在放锁后进行。

#### truncate / fallocate

- `truncate`：路径解析**跟随最终符号链接**（Linux 行为）；`new_size > VFS_MAX_FILE_SIZE`
  → `-EFBIG`；缩小释放整页、零化尾页；扩大只改 `i_size`（稀疏洞，读为零）。
- `fallocate`：
  - `mode == 0`：预分配并清零 `[off, off+len)`，必要时扩展 `i_size`；
  - `FALLOC_FL_KEEP_SIZE`：同上但不改 `i_size`；
  - `FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE`：释放范围内整页、零化边缘，
    `i_size` 不变；
  - 其他 mode（`ZERO_RANGE`/`COLLAPSE_RANGE`/`INSERT_RANGE`）→ `-EOPNOTSUPP`；
  - `len == 0` → `-EINVAL`；目录 → `-EISDIR`；设备 → `-ENODEV`。
- 所有分配失败 → `-ENOSPC`（不是 `-ENOMEM`）。

#### statfs

- `f_type = s_magic`；`f_bsize = f_frsize = 4096`；`f_blocks = max_pages`；
  `f_bfree = f_bavail = max_pages - nr_pages`；
  `f_files = max_inodes`；`f_ffree = max_inodes - nr_inodes`；
  `f_namelen = s_max_name_len`；`f_flags = s_flags`；`f_fsid = s_dev`。
- 若 `max_*` 为 0（不设限），`statfs` 报「当前值」并置 `f_bfree = 0` 之类的
  哨兵会产生歧义；因此 mount 时必须显式给 `max_pages/max_inodes`（§10-Q2）。

#### mknod（0.2.0 进，空桩）

- 0.2.0 **纳入**，但只是空桩：支持 `S_IFREG` / `S_IFCHR` / `S_IFBLK` 的 inode 创建 +
  `stat`/`rdev` 可见；`S_IFIFO` / `S_IFSOCK` → `-EOPNOTSUPP`（没有 pipe/socket 子系统）。
- `rdev` 用 Linux `new_encode_dev` 编码，存 `i_rdev`。
- 打开设备节点在 0.2.0 → `-ENODEV`。
- **0.2.2.5 必须接线实现**：底座已有 NVMe 驱动，bdev 页缓存/audit 需要真实设备 inode；
  0.2.0 的空桩不能拖到 0.2.7。

#### fsync

- tmpfs 无写回；`fsync(fd)` 返回 0；目录 fd 也返回 0；坏 fd → `-EBADF`。
- 不把 `fsync` 做成 `-EINVAL`：契约矩阵要求「无操作返回 0」。

#### view 与 mount/umount（内核内部，0.2.0 无 syscall）

- `vfs_view_create()`：空 view（`root=null`，`mounts` 空），refcount=1。
- `vfs_mount_tmpfs(view, parent_path, name, opts)`：
  - `opts` 必须包含 `max_pages` / `max_inodes`（以及后续 mount options）；不传/缺省
    → `-EINVAL`，不做隐式默认；
  - `parent_path == nullptr`：挂成 view 的**根挂载**（`view->root`）；0.2.0 的
    `tmpfs_test` 第一件事就是显式 `mount / <max_pages> <max_inodes>`，view 已有
    root → `-EBUSY`；
  - 否则在已有挂载内的目录上挂子挂载：`d_mount_count++`，插入 `view->mounts`；
  - 成功时 `sb->s_mount_count++`；返回 `vfsmount_t*` 或 `-errno`。
- `vfs_umount(view, mount)`：
  - 根挂载只有在它是 view 的最后一个挂载时才允许卸；否则 `-EBUSY`；
  - 子挂载若其下还有打开文件/路径引用 → 现在不做 busy 扫描，`tmpfs_test` 负责
    先关闭所有 fd/path；0.4 再做完整 busy 检查；
  - 摘链、`d_mount_count--`、`sb->s_mount_count--`、释放根 dentry/sb 引用；
    `vfsmount` 引用归零后销毁；`s_mount_count==0` 时沿 `s_dentries`/`s_inodes`
    把本 sb 的条目从**全局** dcache/inode_hash 摘干净（正常应为空），再销毁 sb。
- `vfs_view_put(view)`：refcount--；归零时断言 `mounts` 为空，销毁 view。
- **`tmpfs_test` 的私有 view**：命令每次测试会话创建一个私有 view；但 `/` **不会
  自动挂载**，第一条命令必须显式 `mount / <max_pages> <max_inodes>`。具体命令格式、
  SPDB 逐条驱动（`open` 的 fd 传给下一条命令）、持久上下文、预分配 `file_t*[256]`
  测试 fd 表、`mount/reset` 流程**独立成册**：
  `Docs/vfs/tmpfs_test_cmd_draft.md`。
  本文只保留「它用私有 view + 内部 mount API」这一层关系，不重复命令细节。
- **view 隔离回归（建议专项）**：同一 sb 同时挂进 view A、view B；在 A 里把子 tmpfs
  挂到 `/mnt`，B 里 `/mnt` 还是普通目录；A 的 `..`/`getcwd` 跨挂载，B 不跨。
  这条直接验证「mountpoint 按 view 解析」而不是全局 dentry 标志。
- **uexec 传递 view（0.2.1 起）**：新进程持 `vfs_view_t*` 引用；`openat/read/...`
  的路径解析使用 `process->view`。没有 view 的进程调用 VFS → `-ENOENT`（或
  `-ENOSYS`，见 §10-Q16），而不是偷偷落到 default view。
- **view 不是权限边界**：0.2.0 无凭据；view 只隔离挂载关系，不隔离 uid/gid。

### 5.3 明确不做的功能（防范围溢出）

- `mmap/mprotect/msync` 对文件的扩展（0.2.2）；
- 任何页回收/swap 行为（0.2.3）；
- `O_TMPFILE`、匿名未链接 inode、`linkat(AT_EMPTY_PATH)`；
- xattr / ACL / SELinux / 文件加密；
- `chmod/chown/utimensat`（字段存在，但本轮无 syscall）；
- `dup/dup2/fcntl`（fd 表结构支持，但调用不实现）；
- `readdir` 旧接口、`getdents`（非 64）；
- `pread/pwrite`（audit 用 `lseek+read` 垫；见 §10-Q5）；
- `statx`；`name_to_handle_at` / `open_by_handle_at`；
- mount/umount syscall（0.2.0 只有内核内部挂载）；
- 完整 mount namespace（`clone/unshare`、mount propagation）、bind mount、overlay；
  0.2.0 只有「每个 view 一张 mount 表」这一层隔离，不暴露用户创建 ns 的接口；
- 文件锁、inotify/fanotify、dnotify；
- 目录硬链接、`RENAME_EXCHANGE`（0.2.0 暂不支持，§10-Q6）。

---

## 6. 不变量、锁序与生命周期

### 6.1 不变量（机制层，违反即停）

| # | 不变量 | 判据 |
|---|---|---|
| I1 | 同一 `(sb, i_ino)` 全系统只有一个活 inode | inode 哈希插入/查找一致 |
| I2 | 同一 `(sb, parent i_ino, name)` 全系统只有一个活 dentry | dcache 哈希插入/查找一致 |
| I3 | dcache 命中/未命中对外不可观测 | 同一操作在冷/热缓存下结果相同 |
| I4 | tmpfs 目录真相与 dcache 同事务 | create/unlink/rename 后查不到陈旧正项/负项 |
| I5 | `i_nlink` 规则（REG/LNK 名字数；DIR 2+子目录数） | fstat 专项 |
| I6 | 自旋锁内不分配、不睡眠、不拷用户 | 代码审查 + 断言 |
| I7 | `d_parent` 链无环；rename 目录不得进入自己后代 | 后代检查 |
| I8 | 每个 fd 只对应一个 file；handle 不复用 | close/open 压力 |
| I9 | truncate 尾部零化；洞读为零，不泄露旧数据 | 写入-截断-增长-读回 |
| I10 | 文件页只有 `inode.tree` 一份真相 | 全仓 grep 第二套页数组 |
| I11 | 根 dentry / 挂载点 dentry 不被回收 | 回收测试中 root/mount 恒在 |
| I12 | 负项不是「不存在」的证明；所有创建路径必须清负项 | 负项失效测试 |
| I13 | rename 对 lookup 原子：看不到半迁移状态 | `s_vfs_lock(write)` + 并发测试 |
| I14 | 计数器与真相一致（inode/page/dentry/file） | churn 后统计为 0 |
| I15 | inode 宿主不得走 `ummu_host_put` | 代码审查 + 0.2.2 前的 cast 审计 |
| I16 | view 隔离：一个 view 的 mount/umount 不得改变另一个 view 的解析结果 | `tmpfs_test` 私有 view 与 kshell view 并行测试 |
| I17 | mountpoint 按 view 解析；`d_mount_count` 只用于 EBUSY/回收，不作为跨挂载依据 | 同一 dentry 在 A view 是挂载点、B view 不是的测试 |

### 6.2 锁清单与锁序

| 锁 | 类型 | 保护对象 | 允许睡眠？ |
|---|---|---|---|
| `sb->s_vfs_lock` | `krwlock` | 命名空间：路径解析 vs 创建/删除/改名 | ✅（sleep） |
| `vfs_view->lock` | `spinlock` | 本 view 的 `mounts/root`；跨挂载查找 | ❌ |
| `inode->i_rwsem` | `krwlock` | 文件数据：read vs write/truncate/fallocate | ✅ |
| `process->cwd_lock` | `spinlock` | `process.cwd` 替换 | ❌ |
| `fd_table->lock` | `spinlock` | fd 槽位分配/释放 | ❌ |
| `handle_table->bucket_lock` | `spinlock` | handle → file 桶链 | ❌ |
| `dcache->lock` | `spinlock` | 全局桶链 + LRU + 计数 | ❌ |
| `inode_hash->lock` | `spinlock` | 全局 inode 身份桶链 | ❌ |
| `dentry->d_lock` | `spinlock` | `d_count/d_mount_count/d_flags/d_inode` | ❌ |
| `inode->i_lock` | `spinlock` | `i_size/i_nlink/i_flags/时间` | ❌ |
| `inode->host.lock` | `spinlock` | `tree.pages/rmap/window_size` | ❌ |
| `file->f_lock` | `spinlock` | `f_pos` | ❌ |
| `tmpfs_sb_info` 计数 | 原子或 `s_lock` | `nr_inodes/nr_pages` | ❌ |

**总序（外 → 内，睡眠锁在前）：**

```
sb->s_vfs_lock
  > inode->i_rwsem
    > process->cwd_lock / fd_table->lock / handle_table->bucket_lock
      > dcache->lock / inode_hash->lock
        > dentry->d_lock
          > inode->i_lock
            > inode->host.lock
```

（`vfs_view->lock` 是**短持有**自旋锁，只在 `s_vfs_lock` 之下查/改 `mounts`，
不与 `i_rwsem` 或更内层锁嵌套；mount/umount 的顺序是
`s_vfs_lock(write) → view->lock`，拿完 view 锁只做链操作，不睡眠。）

（`dcache->lock` / `inode_hash->lock` 是**全局**锁（Q11 全局单表），不随 sb；
`s_vfs_lock` 仍是 per-sb，因为命名空间变更只影响当前 sb 的目录真相。）

（`file->f_lock` 不参与嵌套：只做 `f_pos` 快照/更新，取完即放，再进页操作。）

纪律：

1. **睡眠锁内不拿自旋锁后睡眠**；拿到自旋锁后立刻完成、放锁，再做可能睡眠的事。
2. **不持 `dcache->lock` 分配内存**：miss 路径先放锁分配候选 dentry，再回锁
   double-check；失败释放候选。
3. **不持 `i_lock`/`host.lock` 拷用户**：用 chunk pin + 放锁拷贝。
4. **`s_vfs_lock` 不跨用户拷贝**：路径先拷进内核；getdents 先 staging。
5. **`dput` 不反向嵌套**：`d_count` 变更只持 `d_lock`；归零后先放 `d_lock`，
   再拿 `dcache->lock` 入 LRU/摘链。禁止 `d_lock → dcache->lock`。
6. **锁序变更必须同步 `Docs/LockDiscipline.md`**（宪法 §3.3）；本文只是提案，
   落代码前先写档案。

### 6.3 生命周期

| 对象 | 创建 | 销毁 | 关键点 |
|---|---|---|---|
| sb | mount | umount（内部 API；0.2.0 无 syscall） | 根 dentry 引用、dcache/inode 表随 sb |
| vfs_view | `vfs_view_create` | refcount 0 且 mounts 空 | kshell/测试/进程各持；销毁前必须卸干净 |
| vfsmount | `vfs_mount_tmpfs` | `vfs_umount` | 摘 view 链、放 `mnt_root`/`mnt_sb`；`mnt_mountpoint` 的 `d_mount_count--` |
| inode | `alloc_inode` + 初始化 | `i_nlink==0 && i_count==0` | `I_ORPHAN` 延迟；先析构 tree/后端，再释放内存 |
| tmpfs_dirent | create/link | unlink/rmdir/rename 替换 | 持目标 inode 引用；删除时释放 |
| dentry | lookup 填充/创建 | LRU 回收 / umount | 负项可回收；根/挂载点/cwd 不可 |
| file | open | 最后一个 fd 关闭 | handle 从表中摘除；console 的 `f_private` 归 process |
| fd 槽 | open | close | 只释放槽；handle 永不复用 |
| path | 解析临时 | `path_put` | 每个出口都要 put |
| cwd | chdir / 进程创建 | 进程退出 / chdir 替换 | 持 dentry/mnt 引用 |

---

## 7. 关键算法

### 7.1 路径解析（`vfs_path_walk`）

```
输入：vfs_view_t* view、起点 path（view->root 或 cwd）、内核路径串、flags
输出：path 或 -errno

1. 若路径以 '/' 开头：base = view->root；否则 base = cwd（必须在同一 view）
2. 循环取下一个组件 name：
   a. ""（连续 '/'）→ 跳过
   b. "." → 不改变 current
   c. ".." → 若 current.dentry != current.mnt->mnt_root：current.dentry = d_parent
             否则若 current.mnt->mnt_parent != null：
                 current.mnt = mnt_parent；current.dentry = mnt_mountpoint
             否则（view 根）：保持不动
   d. 普通名：
      - 若 current 不是目录 → -ENOTDIR
      - dcache lookup(current, name)：
          命中正项 → 取 inode 引用
          命中负项 → -ENOENT（除非 flags 含 CREATE，交由 create 重建）
          未命中 → 分配 NEW 候选 dentry，调 current->i_op->lookup(current, candidate, &out)
                   → 返回 0 且 out != nullptr：VFS d_instantiate 成 POSITIVE，取 inode
                   → 返回 0 且 out == nullptr：VFS d_add_negative 成 NEGATIVE，-ENOENT
                   → 返回负 errno：d_free 候选，原样返回
      - 若最终组件且 flags 含 NOFOLLOW 且 inode 是 LNK → -ELOOP
      - 若 inode 是 LNK 且允许跟随：
            target = readlink(inode)
            hops++；> MAXSYMLINKS → -ELOOP
            以「符号链接所在目录」为 base 重新解析 target
            （绝对目标重置到 view->root，不是全局 root）
      - 若组件不是最终项且 inode 不是 DIR → -ENOTDIR
   e. 跨挂载：在 view->mounts 里找 `mnt_mountpoint == current.dentry` 的子挂载；
      找到 → current.mnt = child, current.dentry = child->mnt_root
      （**不是**看 dentry 的全局 MOUNTED 标志；同一 dentry 可能只在别的 view 是挂载点）
3. 尾斜杠：若原路径以 '/' 结尾且最终不是目录 → -ENOTDIR
4. 返回 path（持 mnt+dentry 引用）
```

- 解析全程在 `s_vfs_lock(read)` 内；只有 `O_CREAT`/`mkdir`/`unlink`/`rename`/
  `link`/`symlink`/`rmdir` 走 `write`。跨挂载查 `view->mounts` 时短暂拿
  `view->lock`，不跨 dentry/后端操作持有。
- 每步的正/负项插入都在 `dcache->lock` 内完成；候选分配在锁外。
- 负项命中且 `LOOKUP_CREATE`：不直接返回 ENOENT，而是进入创建事务，创建成功后
  `d_instantiate` 同一个 dentry（避免负项与后端真相分叉）。

### 7.2 lookup 未命中时的 double-check

```
1. dcache.lock：查桶；命中 → 返回；未命中 → 放锁
2. d_alloc：分配候选 dentry（NEW）+ name（可能 sleep）
3. 调后端 lookup(dir, candidate, &out_inode)
   - ret < 0        → d_free(candidate)；返回错误
   - out_inode != 0 → 候选变 POSITIVE（VFS d_instantiate；inode 引用转交）
   - out_inode == 0 → 候选变 NEGATIVE（VFS d_add_negative）
4. dcache.lock：
   - 再查一次桶（别的线程可能已插入）
     - 已有 → 用已有项；放弃候选（out_inode 引用放掉，d_free 候选）
     - 没有 → 插入候选（正/负）；正项加入 inode 别名链
5. 放锁；返回
```

- 后端 **只返回 `out_inode`**，不决定正/负，也不入哈希；`d_instantiate` /
  `d_add_negative` 是 VFS 的唯一状态转移入口。
- 0.2.0 虽单核，但 shadow 路径可被抢占/多线程，double-check 仍必要。
- 候选释放必须在锁外（释放名字/对象可能分配器操作）。

### 7.3 create / unlink / rename 的事务边界

**创建（create/mkdir/mknod/symlink）**

```
s_vfs_lock.write_lock
  1. 解析父目录（必须已存在；父必须 DIR）
  2. 目标名 dcache 查负项/正项：
       正项已存在 → EEXIST
  3. 后端 create/mkdir/mknod/symlink：
       分配 inode + 初始化 + 插入 tmpfs_dir → *out_inode
     失败 → 回滚（无 dcache 改动；负项保留）
  4. VFS d_instantiate(new_dentry, *out_inode)：
       已哈希负项 → 原地变正项；未哈希 NEW → 入哈希 + 父链 + 别名链
  5. 父目录 i_nlink/i_size 更新；目标 i_nlink 初始化
s_vfs_lock.write_unlock
```

- **顺序是后端先、dcache 后**：任何 lookup 看到新 dentry 时，后端条目已经存在，
  不会出现「缓存有、真相无」。
- **后端不碰 dentry 状态**：它只返回 `*out_inode`；`d_instantiate` 由 VFS 调用，
  这样哈希桶/父链/别名链只有一处写者。
- 后端插入失败时 dcache 未动，负项保留；inode 若已分配要释放。

**删除（unlink/rmdir）**

```
s_vfs_lock.write_lock
  1. 解析父目录 + 目标 dentry（miss 则先 lookup 填充）
  2. 类型/空目录/挂载点检查
  3. 后端删除 tmpfs_dirent；i_nlink--；rmdir 还要父 i_nlink--
  4. dcache：目标 dentry d_drop（变负项或摘除）；目标负项清掉
  5. 若 i_nlink==0 且 i_count==0 → 释放 inode（页/名字）；否则 I_ORPHAN
s_vfs_lock.write_unlock
```

- dcache 在第 4 步失效；在第 3 步之后、第 4 步之前，`s_vfs_lock` 写锁挡住所有
  lookup，所以不存在可观测的陈旧窗口。
- **`d_drop` 的准确语义**：从哈希桶摘除（不再能被 lookup 命中），并清 `DCACHE`
  正项标记；若 `d_count == 0`，同时丢 inode 引用、清 `d_inode`；若 `d_count > 0`
  （cwd、挂载点、临时 path 仍持有），保留对象和 `d_inode`，等最后一个引用
  `dput` 时再丢 inode 引用。否则 rmdir 一个仍是 cwd 的目录会把 cwd 的 inode
  悬空。

**改名（rename）**

```
s_vfs_lock.write_lock
  1. 解析两个父目录 + 源/目标 dentry
  2. 检查：同 sb、源非 root、源非挂载点、目标非挂载点、
           源是目录且目标在源后代 → EINVAL
  3. 目标存在时按类型检查替换规则；目录目标必须空
  4. 后端：从 old_dir.by_name 摘源条目
     - 同目录改名：只改名字（就地 `key_fits_in_place`，失败才摘/插），**保留 d_off**
     - 跨目录改名：插入 new_dir.by_name + new_dir.by_off，分配新 d_off
     目标存在：删除目标条目并 i_nlink--
  5. dcache：
       - 源 dentry 若存在：从旧父/桶摘链 → 改 d_parent/d_name → 插入新桶
       - 目标 dentry 若存在：摘链、丢 inode 引用
       - 目标负项：清掉
  6. i_nlink 调整（目录跨父时 old_parent-- / new_parent++）
s_vfs_lock.write_unlock
```

- 源 dentry 不存在时，后端条目已迁移，dcache 无需搬；但目标负项必须清。
- 目标替换时，目标 inode 的 `i_nlink--` 可能触发 orphan；打开文件仍可继续。
  目标 dentry 若仍有 `d_count>0`（cwd/临时 path），按 §7.3 的 `d_drop` 语义
  仅摘哈希、保留对象与 inode，等最后引用释放；不得直接清 `d_inode`。
- 同目录改名可走 `key_fits_in_place` 优化；不满足才 erase+insert。

### 7.4 getdents 遍历

```
1. 校验 fd 是目录、用户缓冲可写
2. s_vfs_lock.read_lock
3. 若 f_pos < 1 → 放 "."（d_off=1, d_ino=dir->i_ino）
   若 f_pos < 2 → 放 ".."（d_off=2, d_ino=parent->i_ino）
4. 从 by_off 找第一个 d_off > f_pos 的条目，逐个填入 staging：
     d_ino = target->i_ino
     d_off = dirent->d_off
     d_type = target->i_mode >> 12
     name = dirent->name
   直到 staging 满或链尾
5. 放锁
6. copy_to_user(staging)；成功才把 f_pos 更新为最后一条 d_off
7. 返回拷贝字节数；若一条都放不下 → -EINVAL
```

- 不在锁内拷贝用户；staging 用内核堆固定块（用后释放），不占大内核栈。
- 删除条目后，旧 cookie 仍安全：从「第一个 id > cookie」继续，不会指错。
- 新条目 id 更大，可能在续读中出现；POSIX 允许。

### 7.5 truncate / fallocate 的页操作

```
truncate(ino, new_size):
  i_rwsem.write_lock
  if new_size < i_size:
     host.lock：从 tree 摘出 [ceil(new_size/4K), old_pages) 的 chunk
     host.lock 放
     逐个 free 帧（不在锁内）
     若 new_size 非页对齐：读出尾页、清零 [new_size%4K, 4K)、写回
  i_lock：i_size = new_size；mtime/ctime
  i_rwsem.write_unlock

fallocate(mode, off, len):
  i_rwsem.write_lock
  if PUNCH_HOLE:
     同 truncate 的摘页逻辑，但范围是 [off, off+len)；零化边缘；i_size 不变
  else:
     对范围内每个缺失页：分配零页 + insert + pin
     若 mode 不含 KEEP_SIZE：i_size = max(i_size, off+len)
  i_rwsem.write_unlock
```

- 释放帧在 `host.lock` 外；`pin_count>0` 的 chunk 跳过或等待（0.2.0 若同 inode
  有并发读，`i_rwsem(write)` 已排除；跨 inode 不共享页）。
- 零化边缘必须在 `i_rwsem(write)` 内完成，防止并发读看到旧数据。

### 7.6 dcache 回收

```
dcache_prune_unused(nr):
  loop up to nr:
    dcache.lock
      取 LRU 头 d
      若 d_count != 0 或 d_subdirs 非空 或 d_mount_count != 0
         移到 LRU 尾 / 跳过
      否则：从桶、父 d_subdirs、inode 别名链、LRU 摘除
    dcache.lock 放
    释放 d->d_name（堆）
    if d->d_inode: inode_put(d->d_inode)
    dentry_put_parent(d->d_parent)
    free(d)
```

- 0.2.0 可在 `dcache->nr_entries` 超过上限时同步调用；不接 kswapd。
- 根 / 挂载点 / cwd 因 `d_count>0` 或 `d_mount_count>0` 自然跳过。
- 父有子缓存时跳过父；子先被回收后，父下一轮可回收。

---

## 8. 0.2.0 内部施工顺序（不是切片表，是单切片内的可编译跳）

> 主文档 §11 把 0.2.0 作为一个切片；这里只把它拆成「每跳可编译、可测」的顺序。
> 每跳都要过 g++ 构建；不跑 TCG 的跳在 commit 里写明原因（宪法 §7.4）。

| 步 | 内容 | 判据 |
|---|---|---|
| 0 | 在 `abi/usercall_abi.h` 冻结 `struct stat` / `statfs` / `linux_dirent64` / flags / errno 常量 | 两端可编译；布局 static_assert |
| 1 | VFS 对象骨架：`vfs_view_t`/`vfsmount_t`/`superblock_t`/`inode_t`/`dentry_t` + 哈希表 + 空 ops + view/mount 内部 API | 内核内部创建/查找/销毁单测；私有 view 挂/卸空 tmpfs |
| 2 | tmpfs 后端：sb/inode/tmpfs_dir + `lookup` + `create` + 页树；`tmpfs_test` 私有 view + 显式 `mount / <max_pages> <max_inodes>` 驱动 | 私有 view 内建文件/读回；umount 后计数归零 |
| 3 | fd/handle/file + process fd 表 + `process->view` + console 泛化 + `read/write/lseek/fstat`；`tmpfs_test` 的预分配测试 fd 表（见独立文档） | 用户态读写 RAM 文件；fd1/2 旧测试仍绿；`tmpfs_test open/read/write/close` 通；uexec 传 view（可选） |
| 4 | 命名空间 syscall：`mkdir/rmdir/unlink/rename/link` + dcache 失效 | 跨目录 rename、负项失效、硬链接计数 |
| 5 | `symlink/readlink/getdents64/chdir/getcwd` | 符号链接环、目录遍历、cwd 重命名 |
| 6 | `truncate/fallocate/statfs/mknod(可选)/fsync` + 限额/ENOSPC | 稀疏/打洞/ENOSPC/statfs 对账 |
| 7 | 回收与泄漏：`dcache_prune_unused`、`dcache_prune_all`（全部未引用 dentry 丢掉后目录内容不变）、churn 测试、计数器归零 | 反复创建/删除/rename 后无泄漏；prune 前后 getdents/stat 结果一致 |

每步的风险止损：

- 步 1 若发现 `inode_t` 的宿主布局与 `host_as_pure_mem` 冲突 → 停，先做 §9-R3 的
  cast 审计，不把冲突带进步 2。
- 步 3 若 fd1/2 泛化导致 0.1 console 回归 → 停，回退到「fd1/2 例外」并记录否决理由。
- 步 4 若 rename 需要 per-dentry 锁才能正确 → 停，先写锁序再继续，不用「先跑起来」换。

---

## 9. 风险与止损

| # | 风险 | 止损 |
|---|---|---|
| R1 | tmpfs 目录真相与 dcache 双份名字出现分叉 | 所有命名空间变更只走 §7.3 事务；出现第二条改名/删除路径即停 |
| R2 | `s_vfs_lock` 在 RavenFS 上跨块 I/O 持有，阻塞路径解析 | 0.2.0 可用；0.2.4 前必须复核（台账新增一行），必要时拆 per-dentry + 重验证 |
| R3 | inode 作为 host 后，既有 `host_as_pure_mem` 调用点把 inode 当 `pure_mem_t` | 0.2.0 不 publish inode 树；0.2.2 前审计 `syscall.cpp` / `process_teardown.cpp` / `ummu.cpp` 全部 cast 点，按 `klass` 分派 |
| R4 | dcache 无界增长 | `dcache->nr_entries` 上限 + `dcache_prune_unused`；0.2.3 接 shrinker |
| R5 | 用户指针在锁内缺页/睡眠 | 路径/缓冲先拷内核；getdents staging；read/write 用 chunk pin 放锁拷贝 |
| R6 | rename 替换打开文件/目录导致 nlink/orphan 错 | 专项测试：打开-rename-覆盖-unlink-close；目录空检查 |
| R7 | getdents cookie 在并发变更下错位 | 单调 `d_off` + 创建序链；测试「读一半删/建再续读」 |
| R8 | 0.2.0 无凭据，D-17 权限矩阵无法完整验收 | 字段存 uid/gid，权限检查显式标注「0.2.0.x 补课前不验」；不假装通过 |
| R9 | `file` 不持 dentry，未来 `/proc/self/fd` 需要路径 | 台账软项；引入时改 file 字段并补 rename 测试，不现在预留 |
| R10 | 计数器与真相不一致（statfs 虚报） | 所有分配/释放走统一账本；churn 后 `nr_* == 0` |
| R11 | 把「目录 size」当字节数写进测试 | 明确后端定义；测试只断言条目数语义 |
| R12 | `O_TRUNC|O_RDONLY`、尾斜杠、`O_NOFOLLOW` 等边缘语义漂移 | 在 §5.2 写死，测试逐条覆盖；以 Linux 行为为锚 |
| R13 | view 隔离把「挂载点」误做成全局 dentry 标志，导致 A view 的挂载影响 B view | mountpoint 只在 `view->mounts` 里解析；`d_mount_count` 只做 EBUSY/回收；专项测试同一 dentry 两 view 不同挂载 |
| R14 | `tmpfs_test` 私有 view 卸载不干净，泄漏 sb/dentry/inode | 测试末尾强制 `umount` 全部 mount + `vfs_view_put`；断言 inode/page/dentry/file 计数归零 |
| R15 | `uexec` 传 view 后，进程退出/线程共享导致 view 提前释放 | process 持 view 引用；reap 时 `vfs_view_put`；线程组共享，只有最后一个线程退出才放 |

---

## 10. 已拍板（2026-12-13）

| # | 问题 | 决定 | 落地影响 |
|---|---|---|---|
| Q1 | 0.2.0 的 tmpfs 挂在哪里？ | **view 隔离**：0.2.0 无全局根；`tmpfs_test` 私有 view 挂新 tmpfs 作 `/`；0.2.1 `kshell_view` 挂 initramfs 根，`uexec` 传 view | 解决「空根 vs initramfs」并存；测试互不污染；为 0.4 mount ns 留真实对象 |
| Q2 | `max_pages` / `max_inodes` 默认值 | **必须由 mount 参数显式传入**，不设隐式默认；`tmpfs_test` 的第一件事就是显式 `mount / <max_pages> <max_inodes>`，`/` 不会自动挂好 | statfs/ENOSPC 可复现；没挂根之前其他命令返回「no-root」错误 |
| Q3 | fd1/2 console 用内置 inode 还是允许 `f_inode==nullptr` | **必须用标准 `file_t` + 内置 `S_IFCHR` inode**（rdev 5:1）；**禁止 `f_inode==nullptr`** | 避免 file 空 inode 的长期特例；0.2.7 `/dev/console` 直接复用 |
| Q4 | `mknod` 是否进 0.2.0 | **进**；0.2.0 暂时是空桩（创建 inode + `stat`/`rdev` 可见，打开 `-ENODEV`）；**0.2.2.5 必须接线实现** | 底座已有 NVMe 驱动；0.2.2.5 的 bdev 页缓存/audit 需要真实设备 inode |
| Q5 | `ftruncate` / `newfstatat` / `pread/pwrite` 是否本轮补 | **0.2.0 不补**；放到 **0.2.0.x 超小版本**补课 | 先冻结 0.2.0 的主体，不把边缘 syscall 拖进主切片 |
| Q6 | `rename` 是否支持 `RENAME_EXCHANGE` / `RENAME_NOREPLACE` | 支持 `0` + `NOREPLACE`；**暂不支持 `RENAME_EXCHANGE`** | EXCHANGE 需要双 inode 原子交换，测试成本高；tmpfs 可后补 |
| Q7 | 0.2.0 是否做权限检查 | 0.2.0 不做；**0.2.0.x 超小版本补课**（前提：先有凭据来源） | 先把 VFS/命名空间跑通；D-17 完整矩阵随补课验收 |
| Q8 | atime 更新策略 | **每次 read 更新** | 内存 fs 成本可接受；先跑通，relatime 以后再说 |
| Q9 | symlink 目标是否做 inline fast path | **不做**；目标统一存页树 | 单一真相；短目标浪费一页可接受 |
| Q10 | `s_vfs_lock` 粗粒度是否接受 | **接受**；0.2.4 前复核 | 最便宜地证明 R19；RavenFS 跨 I/O 时再拆 |
| Q11 | dcache/inode 哈希表全局还是 per-sb | **全局单表**（键含 sb；hash 桶全局） | dcache 是全局缓存；umount 用 per-sb 拥有链清理，不靠“每个 sb 一张表” |
| Q12 | `file` 是否持 dentry | **不持** | rename/unlink 不碰打开文件；未来 `/proc/self/fd` 需要时再补 |
| Q13 | 目录 `i_size` = 条目数是否接受 | **接受 `i_size = 条目数`** | 与 RavenFS 对齐，避免目录 stat 语义分叉 |
| Q14 | `RENAME_NOREPLACE` 以外的 rename flags 错误码 | **`-EOPNOTSUPP`** | 与 `O_DIRECT`/xattr 的显式拒绝口径一致 |
| Q16 | 没有 `view` 的进程调 VFS 返回什么？ | **`-ENOENT`**；不偷偷落 default view | 避免 0.2.0 早期进程误用未挂载的全局根 |
| Q17 | 0.2.0 的 view 共享策略 | 0.2.0 **只做「持有/传递引用」**，不做 `unshare`/复制；**view 共享/切换放 0.4** | 真实客户需要从内存根（initramfs tmpfs）切换到 fs 根（RavenFS）；0.4 必须有 pivot/switch root 能力 |
| Q18 | `super_ops` 是否加 `put_super` 释放 `s_fs_info` | **加**；VFS 在 `vfs_sb_free` 里、`delete sb` 前调用（成员可空） | 原 vtable 没有释放后端私有信息的钩子，mount/umount 会漏 `tmpfs_sb_info`；内部 vtable，不是 UABI |

> `tmpfs_test` 的命令格式、持久上下文、预分配 `file_t*[256]` 测试 fd 表、
> SPDB 逐条驱动等细节**不在本文**，见
> `Docs/vfs/tmpfs_test_cmd_draft.md`。本文只裁决「它用私有 view」。

---

## 11. 对稳定性台账的增补建议（待审核后同步）

以下行建议加入 `vfs_stability_ledger_draft.md`；本文不直接改台账，避免同一交互
混两个逻辑变更：

| 条目 | 档 | 判断依据 | 复核触发 |
|---|---|---|---|
| tmpfs 目录真相独立于 dcache（`tmpfs_dir_t`） | 冻 | 「dcache 是缓存」对 tmpfs 同样成立 | 永不复核 |
| 全局 dcache/inode_hash + per-sb 拥有链 | 软 | 2026-12-13 拍板全局单表；umount 靠 `s_dentries`/`s_inodes` 清理 | 多核分片 / 大 sb 数量 / 锁竞争数据 |
| `s_vfs_lock` 粗粒度命名空间读写锁 | 实验 | 0.2.0 单核/tmpfs 内存，最便宜证明 R19 | RavenFS 0.2.4 挂载前 / 路径解析出现长阻塞 |
| `s_max_name_len` 放 sb | 软 | tmpfs 255 vs RavenFS 552 | 新增后端时 |
| 目录 `i_size` = 条目数 | 软 | 与 RavenFS 对齐 | 新后端 / stat 语义争议 |
| `tmpfs_dirent.d_off` cookie | 软 | getdents 续读稳定 | getdents 语义变更 / 并发测试 |
| inode 内嵌 `content_host_t` + `content_tree` | 软 | 唯一页真相；宿主纪律 | 0.2.2 mmap / 内存开销数据 |
| `file` 不持 dentry | 软 | 0.2.0 无路径需求 | `/proc/self/fd`、fchdir、linkat 落地 |
| `i_rwsem` per-inode | 软 | 串行 read/write/truncate | 性能数据 / 多核 |
| `vfs_view_t` 作为 mount 表归属单位 | 软 | 0.2.0 只做隔离/传递，不做 unshare/传播 | 0.4 mount ns / bind mount / **内存根 → fs 根切换** |
| `d_mount_count` 作为跨 view 的挂载点计数 | 软 | 只做 EBUSY/回收；解析仍查 view->mounts | 同一 dentry 多 view 挂载测试 |
| `process->view` 由 uexec 传递 | 软 | 0.2.1 起用户进程根视图 | fork/clone / mount ns 落地 |
| uid/gid 只存不验 | 实验 | 0.2.0 无凭据 | 0.2.0.x 权限补课前 |

---

## 12. 参考

- 主文档：`Docs/vfs/vfs_0_2_draft.md`
- 测试命令：`Docs/vfs/tmpfs_test_cmd_draft.md`
  （`tmpfs_test` 私有 view / 持久上下文 / 预分配 `file_t*[256]` 测试 fd 表）
- 台账：`Docs/vfs/vfs_stability_ledger_draft.md`
- UABI：`Docs/SparrowOS_user_call/uabi_versioning_draft.md`
- 页元数据：`Docs/MemoryManagement/content_tree_draft.md`
- 对象化回收：`Docs/MemoryManagement/2026-12-04_对象化页面回收_draft.md`
- RavenFS 真值：`../ravenfs/Docs/disk_layout_v2.0.md`、`../ravenfs/include/disk_struct_v2.0.h`
- 裁剪驱动形状：`src/include/init/trimmed_ravenfs_driver.hpp`
- 宿主接口：`src/include/ummu/host.h`、`src/include/ummu/content_tree.h`、
  `src/include/ummu/chunk.h`
- 容器：`src/include/lib/Ktemplats.h`、`src/include/lib/xarray.h`
- 锁：`src/include/util/lock.h`、`src/include/Scheduler/sleep_sync.h`、
  `Docs/LockDiscipline.md`
- 进程 / syscall：`src/include/Scheduler/process.h`、`src/user/syscall.cpp`、
  `src/include/abi/usercall_abi.h`
