# 0.2.0.2 — VFS 用户态调用面补齐（权限不强制批）草案

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 草案 — 2026-12-14。**给设计方审核用，不是契约。**
> **施工完成（J1–J6），判绿记录见 §9；仍为 draft，未过冷却，不升 spec。**
> **规划已冻结，施工按 §7 J1–J6。**（J1 起逐跳落地，判绿记录见 §9。）
> **本文是独立小版本的规划，不进 `vfs_0_2_0_wbs_draft.md` 的旅程**（设计方 2026-12-14 明确：
> WBS 是 0.2.0 的里程碑路线，0.2.0.2 目标清晰、单独成篇；本版本基于最新现实进度起算，
> 不回填 WBS 章节）。
>
> 上游（只引用、不改写）：
> - `vfs_0_2_0_wbs_draft.md`（0.2.0 M0–M7 判绿记录 §18、0.2.0.1 收口 §12、补票 §13/§14）
> - `vfs_0.2.0.1_vfs_usercall.md`（前一版接线契约，本版沿用它的三条共同边界）
> - `uabi_versioning_draft.md` §5.2（调用号 / class 归属建议）、§1（版本纪律）
> - `vfs_0_2_draft.md` §11（0.2 切片表）、§12（ABI 面）
> - `Docs/LockDiscipline.md`（本版**不新增锁**）
>
> 本文只回答一件事：**把 0.2.0 已判绿的内核 API 面，除权限类与 mmap/msync 外，
> 全部接到 ring-3，并且明确写下这一批「不强制权限」的口径与边界。**
>
> **排期（D-i）**：本版在 **0.2.1（溶解 initramfs）之前**。0.2.1 是独立版本，
> 因为内核里其它依赖（`boot.cfg.blob` 旋钮、尤其 `uexec` 自身的文件加载路径大改）
> 尚未就位；0.2.0.2 不依赖它们，先把用户态 syscall 面补齐，0.2.1 重写加载器时
> 不必回头改调用号与接线。

---

## 0. 设计方决议（2026-12-14）

### D-a 「权限不强制」的口径（已拍板）

> 选项原文：**「语义不依赖凭据/权限判定」** —— 接线那些 allow-all 也不改变可验收语义的调用；
> `mknod`（CAP_MKNOD 才是它的意义）与 `chmod/chown/access` 族留给凭据就绪后的权限补课批次。

落进本版的写法（全文生效）：

1. **0.2.0.2 的 16 个调用一律不实现权限检查**：`mode` / `uid` / `gid` 只落字段、
   不参与任何判定；目录写权限、sticky bit、`O_CREAT` 的权限位判定全部不做。
2. **不产生权限契约**：契约矩阵里涉及权限的格子继续标
   「0.2.0.x 权限补课前不验」（`vfs_0_2_draft.md` §11 的口径），本版不填、不假绿。
3. 权限族调用（`chmod`/`chown`/`fchmodat`/`fchownat`/`access`/`faccessat`/`umask`）
   与 `mknod(133)` **不占 0.2.0.2 的任何一跳**。

### D-b 补票四件套一起接（已拍板）

> 选项原文：**「一起接」** —— `ftruncate(77)` / `newfstatat(262)` / `pread(17)` / `pwrite(18)`
> 与本批同属「权限不强制」，一次接完用户态面才完整。

代价已计入 §5：需要补 fd 版 / 路径版 / 偏移版三类内核助手（`vfs_truncate` /
`vfs_fallocate` 目前只有路径版，`vfs_read`/`vfs_write` 会推进 `f_pos`）。

### D-c 不进 WBS（已拍板）

0.2.0.2 不往 `vfs_0_2_0_wbs_draft.md` 加章节、不改 M0–M7 的判绿结论。WBS 的
§1「M4–M7 已判绿」与 §18 记录的是**内核 API 层**；本版补的是**用户 syscall 层**，
两者是不同层的验收，互不覆盖。本版判绿后，收口记录只写在本文 §9。

### D-d class 归属：VFS 系列统一 class 1 SHADOW（已拍板，2026-12-14）

> 设计方原话（要点）：*mkdir/rmdir/unlink/rename/link/symlink/truncate/fallocate*
> 关键是**要看隔壁 `../ravenfs`** —— 这些 dir 型 inode 的操作都需要失效对应的
> dcache 缓存、直接改磁盘；虽然走元数据面，但不排除 IO 会阻塞，所以 **VFS 的系列
> 统一 class 1 型调用**。虽然对纯内存的 tmpfs 这些事实上甚至全部是 class 0 型系统调用，
> **但除非后面优化证明这里是主要性能瓶颈，否则不要加额外的复杂度**。

落进本版的写法：

1. **16 个调用全部 class 1 SHADOW**（`uabi` §5.2 里「元数据类建议 class 2 BLOCK」
   的那几行由 J1 一并修正为 SHADOW，理由记在该行注释里）。
2. **不为 tmpfs 单独开 class 0 直通**：tmpfs 是纯内存、理论上够 FAST 档，
   但同一调用在 RavenFS 上要落盘 —— 为一个后端开第二条 class 路径就是
   「额外的复杂度」。**触发条件写死**：将来有测量数据证明 VFS 接线是主要
   性能瓶颈，再单独开一笔讨论 class 降级；没有数据不议。
3. 与 D17（VFS 调用只走 priv_stack 影子上下文）一致：class 2 BLOCK 分支跑在
   `user_syscall_dispatch`（int 227 的 IF=0 临界区）里，VFS 要拿
   `kmutex`/`krwlock`/`i_rwsem`，IF=0 下睡眠违反锁纪律 §3.3。

### D-e `pread/pwrite` 用临时 file 快照（已定，2026-12-14）

> 设计方原话：**「我选择你推荐的(a)」** —— 即 VFS 层构造临时 `file_t` 快照
> （同 inode / flags / `f_op`，`f_pos = off`，自带 `f_lock`）喂给 fops。

落进本版的写法：

1. **不改 `file_ops`**：四个后端（tmpfs / dev / proc / 未来 RavenFS）零改动，
   契约矩阵不动；`pread/pwrite` 只是 VFS 层多一个取参方式。
2. **真实 `f_pos` 不出现在调用链上**：快照在栈上 `placement new` 构造
   （非平凡类型，禁止清零代替构造，宪法 §3.4.1），用完显式析构；
   它的 `f_lock` 是独立实例，不共享真实 file 的锁。
3. 锁口径与 `vfs_read`/`vfs_write` 相同：REG 取 `i_rwsem`（read 共享 / write 独占），
   非 REG 由 fops 自己串行；`f_pos` 不推进、`O_APPEND` 不参与（另见 D-g）。

### D-j 每进程 fd 数暂定无限（已拍板，2026-12-14）

> 设计方原话：**「`process.h` 里面的 `rb_map<uint32_t, file_t*> fds;` 不需要你的
> 0..255 的限制，这个每个进程的 fd 数目暂定无限」**。

落进本版的写法：

1. `VFS_FD_MAX = 256` 删除，改为 `VFS_FD_LIMIT = 2^31`（**类型边界**，不是配额：
   fd 用 `int` 传递，最大 0x7FFFFFFF）；**不设每进程 fd 上限**。
2. `vfs_fd_alloc` 去掉「环形 0..255 找空位 + 表满 `-EMFILE`」：改为 rb_map 中序
   （键升序）扫一遍取**最小空位**，正常路径只有 rb 节点分配失败 → `-ENOMEM`；
   `-EMFILE` 只剩「编号耗尽 2^31」这一条不可达的理论路径（保留是为了不把
   「无上限」偷换成「无错误码」）。
3. 每进程上限留给 `RLIMIT_NOFILE` / 资源记账世代；在那之前**不加「够用就好」的
   假上限**，也不为此开提示字段（同 D-d：没有测量数据不加复杂度）。
4. **测试口径随之改**：`vfs_host_test` 的「填满 256 → EMFILE」用例作废，改为
   「300 个表项 / 最小空位回填（关 1 与 299 → 再分配得 1、299）/ close_all 排空」。
   `tmpfs_test` 自己的 `file_t*[256]` 夹具槽是**夹具编号**、不是 `process::fds`，
   不受本决定影响（`errors.tmt` §7 的 EMFILE 段因此只验夹具，不验内核 fd 表）。

### D-f `newfstatat` flags 白名单（已定，2026-12-14）

> 设计方追问：*AT_EMPTY_PATH 就算我们现在有 fd 表也无法实现吗？*

**结论：能实现，而且很便宜。** fd 表在 D-3 之后一视同仁（每进程 fd 数暂定无限，D-j），
`AT_EMPTY_PATH` 就是「按 fd 取 `file_t` → `vfs_fstat`」——与既有 `do_fstat`
同一条路径；`AT_FDCWD` 分支复用 cwd 快照 + `fill_stat`。不需要任何新机制。

白名单与语义（Linux 原值）：

| 输入 | 行为 |
|---|---|
| `path` 非空 | 正常路径解析（跟不跟随最终符号链接由 `AT_SYMLINK_NOFOLLOW` 定） |
| `path == ""` 且**未**带 `AT_EMPTY_PATH` | `-ENOENT`（与 Linux 一致） |
| `path == ""` 且带 `AT_EMPTY_PATH`、`dirfd == AT_FDCWD` | stat 当前 cwd（cwd 快照 → `fill_stat`） |
| `path == ""` 且带 `AT_EMPTY_PATH`、`dirfd` 为有效 fd | `vfs_fd_get` → `vfs_fstat`；fd 越界/不存在 → `-EBADF` |
| `AT_NO_AUTOMOUNT` | 接受并忽略（0.2 没有自动挂载，记注释） |
| 其他位（`AT_REMOVEDIR` 等） | `-EINVAL` + 一条 warn |

**唯一的权限性偏差**：Linux 对 `AT_EMPTY_PATH` 要求 `CAP_DAC_READ_SEARCH`。
本版按 D-a **不检查**（allow-all），并把「补权限时在这里加 CAP 检查」记进
权限补课台账；补课只加检查，不改本调用语义。

**明确不做**：`O_PATH` 语义。本版 fd 全部来自正常 `open`，`AT_EMPTY_PATH`
不依赖 `O_PATH`；将来接 `O_PATH` 属 `openat` 的 flags 面，不是本调用的面。

---

### D-g `pwrite` 忽略 `O_APPEND`（已拍板，2026-12-14）

> 设计方原话：**「同意 pread/pwrite 的忽略 O_APPEND，完全基于 offset 写」**。

落进本版的写法：`pwrite` 的写入位置**只由 offset 决定**——不看 `f_pos`、
不看 `i_size`、不看 `f_flags & O_APPEND`；`pwrite` 也不推进 `f_pos`。
`write` 的 append 语义（`O_APPEND` → 从 `i_size` 起写）保持现状不动，
两条写路径各自只有一种位置来源，不存在「同一调用两种 append 解释」。
契约文档与测试各写一条（J5）。

### D-h 单程序覆盖全部 VFS 用户态测试（已拍板，2026-12-14）

> 设计方原话：**「单个程序把 vfs 的全部测试完毕」**。

落进本版的写法：仍然只有**一个**用户程序 `uvfs_ns`，但它的定位从「4 段新调用
验收」升级为**该版本 VFS 用户态面的完整自测**：

- 覆盖 16 个新调用（S1 单路径命名空间 / S2 双路径 / S3 只读与信息 /
  S4 尺寸与偏移）；
- 同时覆盖已接线 8 个调用中与新调用咬合的部分（`openat` 建文件、`read/write`
  回读、`fstat` 对账、`lseek` 与 `pread` 的位置对照、`chdir/getcwd` 与相对路径）；
- 每段独立打 marker（`UVFS_NS_S1..S4` + 段内 `UVFS_NS_FAIL <stage>`），
  失败即 exit(5)，便于串口一眼定位；
- `scripts/kshell/vfs_ns_smoke.txt` 在 J6 跑一次全量；J2–J5 各跳用同一程序
  的同名脚本做增量验收（新增段落即时可见，不另建程序、不改 initramfs 条目结构）。

### D-i 排在 0.2.1 之前（已拍板，2026-12-14）

> 设计方原话（要点）：**「肯定得之前」**；0.2.1 之所以是独立版本，是因为内核里
> 其它依赖还没就位——尤其 `boot.cfg.blob` 的旋钮依赖，**特别是 `uexec` 本身的
> 文件加载路径要大改**，所以 0.2.0.2 在它之前。

落进本版的写法：0.2.0.2 是 0.2.1 的**前置**，不是可交换的两个切片。理由写死如下，
避免以后被当成「顺序偏好」：

1. **`uexec` 文件加载路径大改**：0.2.1 要从 initramfs 查表切到 VFS 根，加载器本身
   是重写；重写前把用户态 syscall 面补齐，加载器重写时不必再回头改调用号/接线。
2. **`boot.cfg.blob` 旋钮依赖**：0.2.1 的根内容与参数来自 blob，blob 的消费面
   仍在内核其它子系统里；这些依赖没就位时先做 0.2.0.2 不阻塞任何人。
3. 结论：**0.2.0.2 判绿 → 才动 0.2.1**；0.2.1 的验收口径不因本版改变。

---

## 1. 起点事实（2026-12-14 的现实，不是推断）

| 事实 | 证据 | 对本版的影响 |
|---|---|---|
| 0.2.0 M0–M7 全部判绿，tmpfs 完全体 + 全局 dcache 落地 | `vfs_0_2_0_wbs_draft.md` §18（10 套 `.tmt` 全绿、leakcheck 全 0） | 内核 API 面**已经存在且已证**，本版只是接线，不写新语义 |
| 0.2.0.1 判绿 + 补票 D-1…D-5 落地 | WBS §12/§14；`out_ring` 已删除 | fd 0/1/2 与其余 fd 一视同仁、cwd 已有、输出走 `/stdout.txt` dump |
| 已接线 8 个 nr：`read(0)/write(1)/close(3)/fstat(5)/lseek(8)/openat(257)/chdir(80)/getcwd(79)` | `src/include/abi/usercall_abi.h:443+` | 全 class 1 SHADOW；`shadow_try` 门 + `shadow_main` 两处 if 链是共享热点 |
| 每进程 fd 数**暂定无限**（D-j，2026-12-14 落地）：`VFS_FD_LIMIT = 2^31` 只是 int 类型边界，`vfs_fd_alloc` 中序扫最小空位、常规路径无 `-EMFILE` | `src/include/vfs/fd_table.h`、`src/vfs/fd_table.cpp`、`tests/host/vfs_host_test.cpp` §15 | 本版的 fd 相关断言不得再写「256 槽」口径 |
| 未接线 16 个（本版目标，见 §3） | `user_syscall_shadow_try` 的门只有 9 个 nr | 每接一批都要同时改门与分派，两处必须同源 |
| 内核 API 现状：`vfs_mkdir/rmdir/unlink/rename/link/symlink/readlink/getdents/truncate/fallocate/statfs/fsync/fstat` 都在 | `src/include/vfs/{open,namespace,readdir}.h` | 其中 4 类需要**新助手**（§5），其余直接包一层 |
| 权限/凭据子系统不存在 | R8（WBS §6）：只存 uid/gid，矩阵标「补课前不验」 | 本版口径必须写死 allow-all（D-a） |
| 隔壁 `../ravenfs` 的 dir 型 inode 操作要失效 dcache + 直接改磁盘（元数据面也走 IO，可阻塞） | `src/include/init/trimmed_ravenfs_driver.hpp` 的落盘序列（位图 → inode 数据面 fr 快照 → SB → `dev->flush()`） | VFS 系列**统一 class 1 SHADOW**，不按后端分 class（D-d） |
| `file_ops` 只有 `read/write/lseek/fsync`，且读写从 `file->f_pos` 取偏移快照 | `src/include/vfs/vfs_types.h:108`、`src/fs/tmpfs/inode.cpp:190` | `pread/pwrite` 要在**不改后端接口**的前提下给显式偏移（§0 D-e：临时 file 快照） |
| SCRIPT / SPDB / 宿主单测三条验收面都在 | WBS §18 判绿表 | 本版沿用同一套门禁 |

**结论**：本版工作量 ≈ 「16 个 `do_*` + 3 类内核助手 + 16 个 shim + 1 个用户测试程序」，
**没有新锁、没有新数据结构、没有新语义**；风险集中在 ABI 追加的正确性与共享热点的回归。

---

## 2. 目标与非目标

**目标（一句话）**：0.2.0 判绿的内核 API，除权限类与 `mmap/msync` 外，
**全部从 ring-3 可达**，且每一批都有用户态运行时证据。

**非目标（明确不做，防范围溢出）**：

| 不做 | 归属 | 理由 |
|---|---|---|
| `mmap`(file-backed) / `msync` | 0.2.2 | 设计方 2026-12-14 明确排除；tmpfs 文件 mmap 本版不碰 |
| `mknod(133)` 接线 | 权限补课批次（0.2.0.x 后段） | 语义核心是 CAP_MKNOD；当前还是空桩，接线只换来 `-ENODEV` |
| `chmod/chown/fchmodat/fchownat/access/faccessat/umask` | 权限补课批次 | 语义就是权限（D-a） |
| 任何权限判定（含 sticky bit、目录写权限） | 权限补课批次 | 同上；本版 allow-all 且不写进契约 |
| `ioctl(16)` 接线 | 0.2.2.5（bdev 起） | tmpfs 侧恒 `-ENOTTY`，接了没有可验证行为 |
| `xattr` 整族 | 不在 0.2（`-ENOSYS`） | `vfs_0_2_draft.md` §13 R23 |
| `O_TMPFILE` | 不做（`-EOPNOTSUPP`） | 同上 R22 |
| `renameat2(316)` / `RENAME_NOREPLACE` 的 syscall 面 | 后续按需 | 内核侧已支持 NOREPLACE，但 `rename(82)` 无 flags 参数；本版不顺手扩 |
| initramfs 溶解、kshell_view 换根 | 0.2.1 | 本版完全不碰根的来源 |

---

## 3. 调用清单（16 个，全部 class 1 SHADOW）

> 调用号一律取 Linux x86_64 原值（只追加、不复用，`uabi` §9 版本纪律）。
> 参数按 SysV 六寄存器 `rdi/rsi/rdx/rcx/r8/r9`；返回 `rax` = 非负 / `-errno`。
> **class 全部 1 SHADOW 已拍板（D-d）**：VFS 系列统一影子上下文，理由见 §0 D-d。

### 3.1 命名空间（单路径）

| nr | 调用 | 参数 | 内核 API | 缺口 |
|---|---|---|---|---|
| 83 | `mkdir(path, mode)` | `rdi=path, rsi=mode` | `vfs_mkdir` ✅ | 无 |
| 84 | `rmdir(path)` | `rdi=path` | `vfs_rmdir` ✅ | 无 |
| 87 | `unlink(path)` | `rdi=path` | `vfs_unlink` ✅ | 无 |

### 3.2 命名空间（双路径）

| nr | 调用 | 参数 | 内核 API | 缺口 |
|---|---|---|---|---|
| 82 | `rename(oldpath, newpath)` | `rdi, rsi` | `vfs_rename` ✅（flags 恒 0） | 双 base 快照 helper |
| 86 | `link(oldpath, newpath)` | `rdi, rsi` | `vfs_link` ✅ | 同上 |
| 88 | `symlink(target, linkpath)` | `rdi=target, rsi=linkpath` | `vfs_symlink` ✅ | 同上（注意两参顺序与 Linux 一致） |
| 89 | `readlink(path, buf, bufsiz)` | `rdi, rsi, rdx` | `vfs_readlink` ✅（不追加 NUL） | 无 |

### 3.3 目录与信息（只读）

| nr | 调用 | 参数 | 内核 API | 缺口 |
|---|---|---|---|---|
| 217 | `getdents64(fd, buf, count)` | `rdi, rsi, rdx` | `vfs_getdents` ✅（返回写入字节数） | 用户缓冲分块 + 部分写口径 |
| 137 | `statfs(path, buf)` | `rdi, rsi` | `vfs_statfs` ✅ | 无 |
| 74 | `fsync(fd)` | `rdi` | `vfs_fsync` ✅（tmpfs 恒 0） | 无 |
| 262 | `newfstatat(dirfd, path, buf, flags)` | `rdi, rsi, rdx, rcx` | ❌ 只有 `vfs_fstat(file)` | **新增 `vfs_stat`（路径版）** |

### 3.4 尺寸与偏移（读写数据面）

| nr | 调用 | 参数 | 内核 API | 缺口 |
|---|---|---|---|---|
| 76 | `truncate(path, len)` | `rdi, rsi` | `vfs_truncate` ✅ | 无 |
| 77 | `ftruncate(fd, len)` | `rdi, rsi` | ❌ 只有路径版 | **新增 `vfs_ftruncate(file_t*, size)`** |
| 285 | `fallocate(fd, mode, off, len)` | `rdi, rsi, rdx, rcx` | ❌ 只有路径版 | **新增 fd 版 `vfs_fallocate_at(file_t*, …)`** |
| 17 | `pread(fd, buf, count, off)` | `rdi, rsi, rdx, rcx` | ❌ `vfs_read` 推 `f_pos` | **新增 `vfs_pread`（不动 `f_pos`）** |
| 18 | `pwrite(fd, buf, count, off)` | `rdi, rsi, rdx, rcx` | ❌ `vfs_write` 推 `f_pos` | **新增 `vfs_pwrite`（不动 `f_pos`）** |

**接完之后的边界**：0.2.0 判绿的 20 个内核 API 里，只剩 `mknod`（空桩 + 权限）与
`ioctl`（`-ENOTTY`）没有 ring-3 入口——这正是本版有意留的两个口子。

---

## 4. ABI 冻结面（J1 要写死的东西）

`src/include/abi/usercall_abi.h` 追加（**只追加，不动既有 8 个 nr 与任何 class**）：

```cpp
/* 0.2.0.2 权限不强制批：16 个 nr，全部 class 1 SHADOW。 */
inline constexpr uint64_t LINUX_NR_PREAD      = 17;
inline constexpr uint64_t LINUX_NR_PWRITE     = 18;
inline constexpr uint64_t LINUX_NR_FSYNC      = 74;
inline constexpr uint64_t LINUX_NR_TRUNCATE   = 76;
inline constexpr uint64_t LINUX_NR_FTRUNCATE  = 77;
inline constexpr uint64_t LINUX_NR_RENAME     = 82;
inline constexpr uint64_t LINUX_NR_MKDIR      = 83;
inline constexpr uint64_t LINUX_NR_RMDIR      = 84;
inline constexpr uint64_t LINUX_NR_LINK       = 86;
inline constexpr uint64_t LINUX_NR_UNLINK     = 87;
inline constexpr uint64_t LINUX_NR_SYMLINK    = 88;
inline constexpr uint64_t LINUX_NR_READLINK   = 89;
inline constexpr uint64_t LINUX_NR_STATFS     = 137;
inline constexpr uint64_t LINUX_NR_GETDENTS64 = 217;
inline constexpr uint64_t LINUX_NR_FALLOCATE  = 285;
inline constexpr uint64_t LINUX_NR_NEWFSTATAT = 262;
```

配套：

- （2026-12-19 更新）`SPARROW_RAX_*` 已整体删除，`rax` 直接传纯 `LINUX_NR_*`，
  调用类型由 `syscall.cpp` 私有 rodata 表绑定（2026-12-20 收口为唯一私有数据结构）；
- `tests/host/abi_layout_test.cpp` 补 16 条纯 nr 常量断言（2026-12-20 起调用类型表为 `syscall.cpp` 私有数据结构，宿主不引用表）；
- `userland/0.0/include/user_runtime.h` 追加 16 个 `UABI_SYS_*` 别名 + 16 个
  `extern "C"` shim 声明；实现落 `userland/0.0/runtime/runtime.cpp`（一律 `syscall6`）。

**ABI 面本版不新增结构体**：`sparrow_stat` / `sparrow_statfs` /
`sparrow_linux_dirent64` 在 0.2.0.0 已冻结（`static_assert` 都在），
本版只是消费它们。`newfstatat` 的 `flags` 白名单见 §0 D-f。

---

## 5. 内核侧缺口（3 类新助手，全部是 VFS 层、不碰 tmpfs）

> 这三个缺口都是「内核 API 已有的语义换一个取参方式」，**不新增后端接口、不新增锁、
> 不动 `file_ops` / `inode_ops` 冻结面**（契约矩阵规则 4：接口由宿主驱动）。

| 新助手 | 语义 | 落点 | 说明 |
|---|---|---|---|
| `int vfs_ftruncate(file_t* f, uint64_t size)` | 把 `vfs_truncate` 的「路径 → inode」换成「file → inode」 | `src/vfs/open.cpp` + `src/include/vfs/open.h` | 复用同一套校验（REG/目录/`i_rwsem`(write)/`i_op->truncate`），路径版与 fd 版**共享同一段校验函数**，避免两处口径分叉 |
| `int vfs_fallocate_at(file_t* f, uint32_t mode, uint64_t off, uint64_t len)` | 同上，`vfs_fallocate` 的 fd 版 | 同上 | mode 白名单（0 / KEEP_SIZE / PUNCH_HOLE\|KEEP_SIZE）同一份 |
| `int vfs_stat(vfs_view_t*, const path_t* base, const char* path, uint32_t flags, sparrow_stat* out)` | 路径 → inode → `sparrow_stat`（`vfs_fstat` 的路径版） | 同上 | `flags` 见 §0 D-f（含 `AT_EMPTY_PATH` 空路径分支）；填充逻辑与 `vfs_fstat` 共享一个 `fill_stat(inode*, sparrow_stat*)` |
| `int64_t vfs_pread(file_t*, void* kbuf, uint64_t len, uint64_t off)` / `vfs_pwrite(...)` | 显式偏移、**不推进 `f_pos`** | 同上 | 实现路径按 §0 D-e：栈上临时 `file_t` 快照喂 fops，`file_ops` 不动 |

**锁**：新助手沿用既有锁序（`s_vfs_lock` → `i_rwsem` → `f_lock` 叶锁），
**不新增任何锁**，`Docs/LockDiscipline.md` 本版只在确有保护对象变化时才动
（预计不动；若动必须同 commit 更新，宪法 §3.3）。

---

## 6. 待拍板（无）

全部决议已收敛到 §0：D-a（权限不强制口径）、D-b（补票四件套）、D-c（不进 WBS）、
D-d（class 统一 SHADOW）、D-e（`pread/pwrite` 临时 file 快照）、D-f（`newfstatat`
flags 含 `AT_EMPTY_PATH`）、D-g（`pwrite` 忽略 `O_APPEND`）、D-h（单程序覆盖全部
VFS 用户态测试）、D-i（排在 0.2.1 之前）、D-j（每进程 fd 数无限）。

**没有剩余待拍板项**；施工中若发现新的口径缺口，按宪法 §7 单开一跳并回写本文 §0，
不在实现里「顺手决定」。

---

## 7. 施工分跳（J1–J6，每跳可编译 + 可摸到运行时）

> 粒度原则（宪法 §7）：一个 J = 一个逻辑变更（「一批调用的接线」）；
> J 内部若含对既有代码的整理，**先 refactor commit、再功能 commit**，不混。

### J1 契约冻结 + ABI 追加（不接线）

- **内容**：本文档冻结；`usercall_abi.h` 16 个 nr（2026-12-19 起不再有 RAX 编码常量，统一纯 nr + 表绑定）；
  `abi_layout_test` 16 条断言；`uabi_versioning_draft.md` §5.2 追加 0.2.0.2 行
  （按 D-d 修正 §5.2 的 class 归属：元数据类由 BLOCK 改 SHADOW，理由写进该行）；`user_runtime.h` 声明。
- **文件范围**：`src/include/abi/usercall_abi.h`、`tests/host/abi_layout_test.cpp`、
  `userland/0.0/include/user_runtime.h`、`Docs/SparrowOS_user_call/uabi_versioning_draft.md`、
  本文档。
- **验收**：`make -C tests/host run_abi_layout`（既有 ABI 宿主单测）全绿；
  `scripts/build_image.sh` EXIT=0；TCG `RESULT=KSHELL` + `REASON=MATCH`。
- **不放行**：`shadow_try` 门与 `shadow_main` 本跳不动 → 这 16 个 nr 此刻仍是 `-ENOSYS`。

### J2 单路径命名空间批：`mkdir(83)` / `rmdir(84)` / `unlink(87)`

- **内容**：
  1. **先一笔 refactor**：把 `do_openat`/`do_chdir` 里重复的「路径拷贝 + 相对路径
     cwd 快照 + view 守卫 + 快照释放」抽成一个内部 helper（如
     `usys_path_base(process*, uint64_t path_uva, char* dst, path_t* snap, const path_t** base)`），
     行为逐字不变 —— 纯搬家，单独 commit；
  2. `do_mkdir` / `do_rmdir` / `do_unlink`（复用 helper）；
  3. `shadow_try` 门放行 3 个 nr；`shadow_main` 分派 3 个 nr；
  4. runtime shim 3 个；建 `uvfs_ns` 程序骨架（**唯一**用户态自测程序，D-h：
     最终覆盖全部 VFS 用户态面）并写 S1 段（mkdir → 相对/绝对路径 rmdir →
     open 创建 → unlink → 负项 open 失败断言）。
- **文件范围**：`src/user/syscall.cpp`、`userland/0.0/runtime/runtime.cpp`、
  `userland/0.0/include/user_runtime.h`、`userland/0.1/apps/uvfs_ns/main.cpp`（新）、
  `userland/0.1/CMakeLists.txt`、`configs/initramfs_config.json`、
  `scripts/kshell/vfs_ns_smoke.txt`（新建；原计划挂在 J6，实际 J2 就需要它做增量验收，
  见 §8 末尾「施工偏差注记」）。
- **验收**：`uvfs_ns` 第 1 段 marker 上串口；`vfs_smoke`（0.2.0.1 回归）+
  `user_0_0_0`（`uhello exit=7`）+ `tmpfs_smoke` 不回归；宿主单测两套全绿；
  构建 + TCG 绿。

### J3 双路径批：`rename(82)` / `link(86)` / `symlink(88)` / `readlink(89)`

- **内容**：双路径 helper（两个路径都要拷、两个 base 都要快照、释放顺序与
  `cwd_lock` 不嵌套 —— 沿用 §7 里 `do_openat` 的「锁内只 `path_get`、锁外 walk」口径）；
  4 个 `do_*`；门与分派 +4；shim 4；`uvfs_ns` 第 2 段（跨目录 rename、
  link 后双路径读回、symlink → readlink 字节一致、`..` 解析）。
- **验收**：第 2 段 marker；`rename.tmt` / `namespace.tmt` / `path.tmt` 三套
  内核侧回归仍全绿（证明接线没改语义）；构建 + TCG 绿。

### J4 只读与信息批：`getdents64(217)` / `statfs(137)` / `newfstatat(262)` / `fsync(74)`

- **内容**：`do_statfs`（`sparrow_statfs` 120 B 一次 `write_span`）、
  `do_newfstatat`（按 §0 D-f：flags 白名单 + `AT_EMPTY_PATH` 的 fd/cwd 两分支 + 新 `vfs_stat`）、`do_fsync`、
  `do_getdents64`（用户缓冲校验 + 分块：一次最多搬 1 KiB，部分写后
  已拷字节照返，`count < sizeof(header)` → `-EINVAL`）；新助手 `vfs_stat`
  与 `fill_stat`（宿主单测补路径版断言）；shim 4；`uvfs_ns` 第 3 段
  （建目录写文件 → `getdents64` 数条目 + cookie 续读 → `statfs` 对账
  `f_files/f_ffree` → `newfstatat` 拿 `st_size` → `fsync` 返回 0）。
- **验收**：第 3 段 marker；`getdents.tmt` / `data.tmt` 回归；宿主单测新增
  `vfs_stat` 断言；构建 + TCG 绿。

### J5 尺寸与偏移批：`truncate(76)` / `ftruncate(77)` / `fallocate(285)` / `pread(17)` / `pwrite(18)`

- **内容**：`vfs_ftruncate` / `vfs_fallocate_at`（与路径版共享校验）、
  `vfs_pread` / `vfs_pwrite`（D-e 的临时 file 快照方案）；5 个 `do_*`
  （`pread/pwrite` 的 offset 参数做 `off < 0 → -EINVAL` 与溢出检查）；
  门与分派 +5；shim 5；`uvfs_ns` 第 4 段（truncate 缩短后读零、
  ftruncate 增长留洞、fallocate 打洞读零、pwrite 不动 `f_pos` 的显式断言、
  pread 在 `lseek` 之外读到同一字节）。
  **D-g 专项用例**：`openat(O_APPEND|O_RDWR)` 后 `pwrite(fd, "X", 1, 0)` ——
  断言字节落在 offset 0、`lseek(fd, 0, SEEK_END)` 结果与写入前一致
  （既没追加、也没改动 `f_pos`）；同文件再用 `write` 走 append，验证两条
  写路径各自的位置来源不串。
- **验收**：第 4 段 marker；`data.tmt` / `errors.tmt` 回归；宿主单测补
  fd 版助手断言；构建 + TCG 绿。

### J6 端到端收口

- **内容**：SCRIPT `scripts/kshell/vfs_ns_smoke.txt`（跑 `uvfs_ns` 全 4 段）；
  全量回归；判绿记录写进本文 §9；`uabi` / `user_runtime.h` 注释与实测对齐。
  按 D-h，`uvfs_ns` 此时是**该版本 VFS 用户态面的完整自测**：16 个新调用 +
  已接线 8 个调用中与新调用咬合的部分（`openat/read/write/fstat/lseek/
  chdir/getcwd`）都在同一个程序里跑，不再另设程序。
- **判绿表（全部实跑才算过）**：

  | 门禁 | 判据 |
  |---|---|
  | `make -C tests/host run_abi_layout` / `run_vfs_host` / `run_tmpfs_host` | 全绿（含 J4/J5 新增断言） |
  | `scripts/build_image.sh` | EXIT=0，零新警告 |
  | `dev_tools/fpu-vector-check/check.sh` | 命中 0 条 |
  | TCG `--stop-on '##KSH_READY##'` | `RESULT=KSHELL` 且 `REASON=MATCH` |
  | SCRIPT `vfs_ns_smoke.txt` | `UVFS_NS_S1..S4` 四段 marker 齐全，`uvfs_ns` exit=0；D-g 的「pwrite 忽略 O_APPEND 且不动 `f_pos`」断言在 S4 内通过 |
  | SCRIPT 回归 | `vfs_smoke` / `tmpfs_smoke` / `user_0_0_0` / `console_ring_0_1` 全 `failed=0` |
  | SPDB `.tmt` 全矩阵（10 套） | 全 `RESULT=PASS failed=0`（内核语义零变化的硬证据） |
  | 权限口径抽查 | 全部 `.tmt` 与本版新增用例中**不出现 `EACCES`（权限拒绝）断言**；`EPERM` 只允许出现在类型语义（如 `link` 目录）上，不许当权限判据用 |

### 施工偏差注记（写进 §7，供 review 对照原计划）

1. **`vfs_ns_smoke.txt` 提前到 J2**：原计划 J6 才建脚本，J2 起每跳都要「同名脚本做增量验收」，
   否则只能靠临时脚本，违反 CI 隔离纪律。脚本内容始终只有一条 `uexec /tests/uvfs_ns`，
   增量体现在程序内部的 `UVFS_NS_S*` 段。
2. **`uvfs_ns` 用 per-app 链接脚本**（`userland/0.1/apps/uvfs_ns/uvfs_ns_relaxed.ld`）：
   S3 落地后 `.text` 顶到第三页，共享 `user_relaxed.ld` 写死的 `.data 0x403180`
   会与 `.text` 的 LMA 重叠。per-app 脚本把 `.data` 放到 `.text` 结束后的下一个整页
   + 同样的 `0x180`，congruence 不变。
   **P2（2026-12-14）已取消该 per-app 脚本**：默认切页对齐 `user_std.ld`，
   `.data` 天然跟随 `.text` 页数（见 §9.6(d)）。
3. **S4 的 `pread` 对照取 offset 1**：D-g 用例把文件写成 `XBY`（`pwrite` 覆盖 offset 0、
   `write` 走 append 落到 offset 2）。`pread(fd, buf, 1, 1)` 读到 `B` 才同时证明
   「偏移生效」与「不是顺手拿到 offset 0 的字节」；再配 `lseek(SEEK_CUR)` 前后不变，
   两条独立证据分别钉住 offset 语义和 `f_pos` 不动。
4. **J6 收口时补了一笔 userland 修复**（`04bec0e1`，独立 commit，不是文档）：
   `vfs_smoke` 的两个 0.2.0.1 程序在 J2–J5 后实际 exit=5。根因是 runtime 变长把
   它们的 `.text` 顶到第二页，路径字面量落在未驻留页，内核 `read_span` 不补页 →
   `openat` 返回 `-EFAULT`（SCRIPT 只看 `failed=0`，所以一直「看着绿」）。
   修法是共享 runtime 对 **cstring 类入参**统一驻地化，并把共享 `user_relaxed.ld`
   的 `.data` 改为动态放置（详见 §9 遗留口径 d/e 的修订）。
5. **`getcwd(79)` 的覆盖不在 `uvfs_ns`**：D-h 原话把 `getcwd` 列进同一程序的咬合面，
   实际 `uvfs_ns` 只用 `chdir`/相对路径，`getcwd` 由 `vfs_smoke` 的 `uvfs`
   （第 7 步）覆盖，`tmpfs_smoke` 不覆盖。本版不为此改程序（`getcwd` 属 0.2.0.1 已判绿面）。

---

## 8. 风险 → 止损

| # | 风险 | 止损 |
|---|---|---|
| R1 | `shadow_try` 门与 `shadow_main` 分派两处 nr 列表漂移（放行了没分派 → 打 `unexpected nr`；分派了没放行 → 落 `-ENOSYS`） | J2 起把 nr 列表收敛成**一处**判定（门与分派共用同一判定函数），refactor 单独一笔；每跳日志里出现 `[usys-shadow] unexpected nr` 即视为本跳未完成 |
| R2 | 双路径 base 快照与 `chdir` 竞争（walk 中途 cwd 归零） | 沿用 `do_openat` 的口径：`cwd_lock` 内只 `path_get`，walk 在锁外，出锁后 `path_put`；两份快照释放顺序固定「先 new 后 old」，`cwd_lock` 内绝不 `path_put` |
| R3 | `pread/pwrite` 误改 `f_pos` 或误触发 O_APPEND | 临时快照方案下真实 `f_pos` 根本不出现在调用链上；测试里写死一条「pwrite 后 `lseek(fd,0,SEEK_CUR)` 不变」（D-g） |
| R4 | `getdents64` 用户缓冲部分写 / 越界 | 分块搬运 + 已拷字节照返；`count` 小于一个头 → `-EINVAL`；坏页 → `-EFAULT`（已拷 >0 时按已拷返回，与 `read` 同口径） |
| R5 | 权限口径被当成契约（后来者以为「已支持权限」） | 本文 D-a 写死 + `usercall_abi.h` 注释里对 16 个 nr 统一标注「0.2.0.2 不做权限检查」；契约矩阵权限行不填 |
| R6 | 范围溢出（顺手接 `mknod`/`ioctl`/权限族/`mmap`） | §2 非目标表是硬边界；出现即视为本版未完成，先回本文重排 |
| R7 | 16 个 nr 一次性接线把 `syscall.cpp` 撑爆、review 不动 | 按 J2–J5 分四批，每批一个可编译跳 + 独立 marker；不攒到最后一起接 |
| R8 | `newfstatat` 的 `flags` 静默吞掉未来语义 | D-f 白名单先冻结，白名单外一律 `-EINVAL` 并打日志，不「尽力而为」 |

---

## 9. 判绿收口记录（J6 后填写）

> 全部为本机 **2026-12-14 实跑**结果（TCG，stock QEMU，脚本前端 `frontend=4`）。
> 未做抽样：门禁逐项跑、SPDB 逐套跑；某套失败就停（本次无此情况）。

### 9.1 门禁表

| # | 门禁 | 判据 | 实测 |
|---|---|---|---|
| 1 | `make -C tests/host run_abi_layout` | 全绿（含 J1 的 16 条编码断言） | `pass=178 fail=0`，`##ABI_LAYOUT_PASS##` |
| 2 | `make -C tests/host run_vfs_host` | 全绿（含 J4 `vfs_stat` / J5 fd 版助手断言） | `pass=301 fail=0`，`##VFS_UNIT_PASS##` |
| 3 | `make -C tests/host run_tmpfs_host` | 全绿 | `pass=2589 fail=0`，`##TMPFS_UNIT_PASS##` |
| 4 | `scripts/build_image.sh` | EXIT=0，零新警告 | `EXIT=0`；唯一 warning 是允许项 `var/boot.cfg 与 configs/boot.cfg.default 不一致（本机覆盖）` |
| 5 | `dev_tools/fpu-vector-check/check.sh` | 命中 0 条 | `命中 0 条`，EXIT=0 |
| 6 | `dev_tools/tcg-trace/tcg-trace.sh --stop-on '##KSH_READY##'` | `RESULT=KSHELL` 且 `REASON=MATCH` | `RESULT=KSHELL REASON=MATCH ELAPSED=5s TRACE=30M` |
| 7 | SCRIPT `vfs_ns_smoke.txt` | 四段 marker + `ALL_OK`，`uexec exit=0`，`status=OK failed=0 unknown=0 parse_err=0`，无 PANIC | `cmds=1 failed=0 unknown=0 parse_err=0`；`S1_BEGIN/S1_OK … S4_BEGIN/S4_OK/ALL_OK` 全齐；`[uexec] reaped tid=10 exit=0`；PANIC=0 |
| 8 | SCRIPT `vfs_smoke` | `failed=0`，且 A/B 两进程真跑完 | `cmds=2 failed=0`；`UVFS_OK` + `UVFS_PERSIST_OK`，两进程均 `exit=0`（见 §7 偏差 4：修复前这里是 exit=5） |
| 9 | SCRIPT `tmpfs_smoke` | `failed=0` | `cmds=13 failed=0 unknown=0 parse_err=0` |
| 10 | SCRIPT `user_0_0_0` | `failed=0` 且 `uhello exit=7` | `cmds=1 failed=0`；`reaped tid=10 exit=7` |
| 11 | SCRIPT `console_ring_0_1` | `failed=0` 且 `uwrite exit=7` | `cmds=1 failed=0`；串口 stdout=`hello` / stderr=`oops`，`reaped tid=10 exit=7` |
| 12 | SPDB `.tmt` 全矩阵（10 套，`--accel tcg`） | 每套 `RESULT=PASS` 且 `failed=0` | 逐套见 9.2，10/10 PASS |
| 13 | 权限口径抽查 | 无 `EACCES`（13）断言；`EPERM`（1）只出现在类型语义 | 见 9.3 |

### 9.2 SPDB 逐套结果（`dev_tools/kshell-ci/tmpfs_test_e2e.sh --accel tcg --tmt …`）

| 套 | 结果 | 套 | 结果 |
|---|---|---|---|
| `basic` | `RESULT=PASS` failed=0 | `prune` | `RESULT=PASS` failed=0 |
| `data` | `RESULT=PASS` failed=0 | `cwd` | `RESULT=PASS` failed=0 |
| `errors` | `RESULT=PASS` failed=0 | `churn` | `RESULT=PASS` failed=0 |
| `getdents` | `RESULT=PASS` failed=0 | `namespace` | `RESULT=PASS` failed=0 |
| `path` | `RESULT=PASS` failed=0 | `rename` | `RESULT=PASS` failed=0 |

> 这 10 套跑的是 `kernel.elf`：J6 的 userland 修复（`04bec0e1`）只动
> `userland/`，`scripts/build_image.sh` 复跑时内核侧 `ninja: no work to do`，
> `kernel.elf` 与矩阵运行时字节一致；`.tmt` 全部走内核命令面，不加载用户程序。

### 9.3 权限口径抽查结论

- 全量 `grep -i 'EACCES\|errno 13' scripts/kshell/tmpfs/0.2.0/*.tmt`：**0 命中**。
- `EPERM`（1）只有一处：`namespace.tmt` 的 `expect_err 1 link /ld /ld2（link 目标为目录）`，
  属于**类型语义**（`vfs_link` 对目录 inode 返回 EPERM），不是权限拒绝，符合 D-a。
- 本版新增用例（`uvfs_ns` S1–S4）全部断言成功/`-ENOENT`/`-EEXIST`/`-ENOTDIR` 一类
  语义错误码，未出现权限类断言。

### 9.4 提交链（J1–J6）

| 跳 | commit | 内容 |
|---|---|---|
| J1 | `b4c1c906` | abi: 0.2.0.2 冻结 16 个 VFS 用户调用（全 SHADOW） |
| J2 | `12f7ba39` | 路径基座 helper 抽出（refactor） |
| J2 | `df1614ee` | shadow 门与分派收敛同源判定（refactor） |
| J2 | `a427e1a1` | 接线 mkdir / rmdir / unlink（S1） |
| J3 | `bece374b` | 接线 rename / link / symlink / readlink（S2） |
| J4 | `fdbfcf78` | 抽出 `fill_stat`（refactor） |
| J4 | `2f9f2bcc` | 接线 getdents64 / statfs / newfstatat / fsync（S3） |
| J5 | `cab3b6c5` | 路径版 truncate/fallocate 抽出 inode 校验（refactor） |
| J5 | `0c1447a9` | 接线 truncate / ftruncate / fallocate / pread / pwrite（S4） |
| J6 | `04bec0e1` | userland 修复：VFS shim 统一驻地化 cstring + 共享链接脚本动态放 `.data`（§7 偏差 4） |
| J6 | 本 commit（文档收口） | Docs: 0.2.0.2 J6 收口（本文 §9 + 注释对齐） |

### 9.5 交付面：16 nr → `do_*` → runtime shim → `uvfs_ns` 覆盖

| nr | 调用 | 内核 `do_*` | runtime shim | `uvfs_ns` 段 |
|---|---|---|---|---|
| 17 | `pread` | `do_pread` | `user_pread` | S4（打洞读零 / D-g offset 1） |
| 18 | `pwrite` | `do_pwrite` | `user_pwrite` | S4（`O_APPEND` 下写 offset 0） |
| 74 | `fsync` | `do_fsync` | `user_fsync` | S3（返回 0） |
| 76 | `truncate` | `do_truncate` | `user_truncate` | S4（缩短后读零） |
| 77 | `ftruncate` | `do_ftruncate` | `user_ftruncate` | S4（增长留洞） |
| 82 | `rename` | `do_rename` | `user_rename` | S2（跨目录） |
| 83 | `mkdir` | `do_mkdir` | `user_mkdir` | S1/S2/S3/S4 |
| 84 | `rmdir` | `do_rmdir` | `user_rmdir` | S1（绝对/相对）+ 各段清理 |
| 86 | `link` | `do_link` | `user_link` | S2（双路径读回） |
| 87 | `unlink` | `do_unlink` | `user_unlink` | S1（负项 `-ENOENT`）+ 各段清理 |
| 88 | `symlink` | `do_symlink` | `user_symlink` | S2（target 字节一致） |
| 89 | `readlink` | `do_readlink` | `user_readlink` | S2（不追加 NUL） |
| 137 | `statfs` | `do_statfs` | `user_statfs` | S3（`f_ffree` 对账） |
| 217 | `getdents64` | `do_getdents64` | `user_getdents64` | S3（64 B 缓冲 cookie 续读） |
| 262 | `newfstatat` | `do_newfstatat` | `user_newfstatat` | S3（`st_size` 对账） |
| 285 | `fallocate` | `do_fallocate` | `user_fallocate` | S4（`PUNCH_HOLE` 读零） |

已接线 8 个的咬合面：`openat`/`read`/`write`/`fstat`/`lseek`/`chdir` 在 `uvfs_ns`
各段反复出现；`getcwd` 由 `vfs_smoke` 的 `uvfs` 第 7 步覆盖（见 §7 偏差 5）。

### 9.6 遗留口径（本版有意留的口子）

a) **权限补课批次**：`chmod` / `chown` / `fchmodat` / `fchownat` / `access` /
   `faccessat` / `umask` 与 `mknod(133)` 不在本版。本版 16 个调用一律 allow-all，
   `mode/uid/gid` 只落字段；契约矩阵的权限行不填（D-a）。补课时只加检查，
   不改这 16 个调用的语义。

b) **`ioctl(16)` 归 0.2.2.5**（bdev 起，tmpfs 侧恒 `-ENOTTY`）；**file-backed
   `mmap` / `msync` 归 0.2.2**。两者都不在本版占跳。

c) **路径上限**：syscall 层用户路径与 symlink target 上限 **1024**
   （`VFS_PATH_MAX=4096` 只在异常/内核内部路径上出现）；`readlink` 对 >1024 的
   内核侧链接返回 `-ENAMETOOLONG` —— 该分支不可达（内核侧链接目标同样受 1024 限制）。
   两处都已记录，不在本版扩。

d) **链接脚本**（2026-12-14 P2 修订）：默认已切 `userland/0.0/link/user_std.ld`
   页对齐布局（两个 PT_LOAD 的 `p_offset` / `p_vaddr` 都 4K 对齐，无 0x180 delta、
   无 prot 让位空档）。`userland/0.0/link/user_relaxed.ld` **只留给** `ucongruent` /
   `ucompat` 两个宽松 ABI 专项样本；`uvfs_ns` 的 per-app 脚本
   `apps/uvfs_ns/uvfs_ns_relaxed.ld` **已删除**，本程序改走默认 std。
   历史脉络：J6 曾把共享 `user_relaxed.ld` 的 `.data` 改成「`.text` 结束后的下一个
   整页 + 0x180」的动态放置，以摆脱「`.text ≤ 2 页`」的隐性地址预算；P2 之后
   该动态规则只服务宽松样本（它们仍可能长大），普通程序不再依赖。
   ABI 契约（congruence / 两 LOAD / 无 PT_INTERP）不变，
   `userland/tools/check_elf.sh` 全过。

e) **用户态缓冲纪律（2026-12-14 修订）**：内核 `read_span` / `write_span` 已在
    PTE 缺失时**同步补页**（复用 #PF 取页核心，见
    `Docs/SparrowOS_user_call/user_mem_faultin_draft.md` P1），交给内核的路径串、
    symlink target 与 read/write/getdents 数据缓冲都**不再需要用户态预先 touch**。
    历史兜底 `uabi_touch_cstr`（§7 偏差 4）与各程序的 `pre_touch` 已删除。
    strict 原语（`read_u64` / `write_u64`）仅用于 futex 读取、`clear_child_tid`
    退出写等不可分配上下文，不暴露给普通 VFS 缓冲。

f) **零锁改动**：本版未新增、未换型、未改保护对象与锁序，`Docs/LockDiscipline.md`
   **未动**。理由：全部复用既有锁序（`s_vfs_lock` → `i_rwsem` → `f_lock` 叶锁），
   `pread/pwrite` 的临时 `file_t` 快照自带独立 `f_lock`，不与真实 file 共享。

---

## 10. 版本号依据

- 按 `uabi_versioning_draft.md` §1 与宪法 §9：**patch = 同代兼容增补**
  （新调用 / 新 flag / 行为补齐），minor = 新能力代。本版只是给**已存在的 0.2.0
  VFS 调用族**追加调用号，不改任何既有调用的语义、class、结构体布局，
  同 major 完全兼容 → **0.2.0.2 是 patch 级**，与 0.2.0.1（追加 6 个调用）同一先例。
- 本版**不占 minor**：没有新调用族、没有新 ABI 面（结构体与常量 0.2.0.0 已冻结）。
- 新调用只追加、编号不复用；若将来废弃，返回 `-ENOSYS`（§9 兼容政策）。

---

## 11. 参考

- `Docs/vfs/vfs_0_2_0_wbs_draft.md`（0.2.0 判绿事实，不改）
- `Docs/vfs/vfs_0.2.0.1_vfs_usercall.md`（前版契约与三条共同边界）
- `Docs/SparrowOS_user_call/uabi_versioning_draft.md` §5.2 / §9
- `Docs/vfs/vfs_0_2_draft.md` §4（契约矩阵）/ §11（切片）/ §12（ABI 面）
- `Docs/LockDiscipline.md`（本版预计零改动）
- `Docs/CONSTITUTION.md` §1.2（构建入口）/ §3.3（锁）/ §7（史官纪律）
- `src/include/abi/usercall_abi.h`、`src/user/syscall.cpp`（接线落点）
- `userland/0.0/runtime/runtime.cpp`、`userland/0.1/apps/uvfs/main.cpp`（shim 与测试程序模板）
