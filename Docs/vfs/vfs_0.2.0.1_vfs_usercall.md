# 0.2.0.1 — VFS 用户态接线（最小 syscall 面）草案

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 草案 — 2026-12-13；**2026-12-14 已判绿**（证据见 `vfs_0_2_0_wbs_draft.md` §12）。**给设计方审核用，不是契约。**
> **2026-12-14 维护**：D12（0/1/2 不入树、继续走 `process::out[2]` 环）**已废止**，
> 0.1 的 `out_ring` 环**已整体删除**（D-5）。fd 表从此一视同仁，§0.3/§2/§3/§4 已按现状改写。
> 同批顺手校正三处漂移：① §3/§6 补上 D14 的相对路径与 `chdir/getcwd`（原文还写着
> 「只收绝对路径、`process->cwd` 不存在」）；② §1 的 tmpfs 上限已可由 boot.cfg 配（D16）；
> ③ `Docs/LockDiscipline.md` 删掉 `out_ring::*` 两行、`fd_lock` 保护对象改成 0..255。
> 上游：`uabi_versioning_draft.md` §5.2、`vfs_0_2_draft.md` §7、
> `vfs_0_2_0_tmpfs_struct_draft.md` §3.5/§5.2/§10-Q16、
> `vfs_0_2_0_wbs_draft.md` §1/§2/§5（D15、D-3、D-5）。
>
> 本文只回答一件事：**0.2.0.1 用最小的机制让 ring-3 程序真正摸到 VFS**。
> 它不完成 0.2.1 的「initramfs 溶解成根」；但 **0.2.0.1 就有 kshell 级 view**
> （`kshell_view`），其根在 kshell 启动时自动挂载成一个空 tmpfs。

---

## 0. 设计方决议（2026-12-13）

### 0.1 第一版原话（已修订，保留作历史）

> 决议里面已经提到了0.2.0.1要接线用户态最简单的几个，但是0.2.0世代不消费
> initramfs.img，不搞kshell级别的view,并且由于tmpfs_test的view隔离制度，我
> 认为应该在0.2.0.1搞一个应急措施:0.2.0.x世代的uexec运行的用户态程序都复制
> tmpfs_test的view,并且0.2.0.世代就要对fd表正规化，暂时每个process里面一个
> struct{file_t*,fd}红黑树，故意采用file指针为节点成员就是为了可以共享实际
> file_t，0/1/2的三个特殊文件暂时不考虑纳入这个树，还是继续消费环。但是必须
> 要有kshell命令mount 在先uexec才能open/close/read/write/lseek

### 0.2 修订（设计方 2026-12-13，最终口径）

> 不，我认为还是直接上kshell_view以及自动挂载为好，实际上比复制tmpfs_test的
> view更好，kshell_view的根直接自动挂载。这个必须先改那个文档，然后M3继续，
> 我最终决策还是同意不搞深拷贝。

修订点：**放弃“共享 tmpfs_test view”**，改为 `kshell_view` + **根自动挂载**；
**仍然不做深拷贝**（view 在进程间按引用传递）。原「必须先 mount 再 uexec」
的前置随自动挂载取消；`tmpfs_test` 的私有 view 隔离保持不变，二者互不影响。

拆成可执行条款：

| # | 决议 | 落地 |
|---|---|---|
| D9 | 0.2.0.x **不溶解 initramfs.img**；用户程序仍由现有 initramfs 私有查表加载（`creat_user_process` 的 ELF 来源不变） | 不碰 `src/init/` 的 initramfs 查表 |
| D10 | **立 kshell 级 view**：`kshell_view` 在 kshell 启动时创建，**根自动挂载一个空 tmpfs**；`uexec` 把它的引用传给用户进程 | 新增 `src/vfs/kshell_view.cpp` + `vfs_kshell_view_init/acquire`；kshell init 调用 |
| D11 | fd 表正规化：每个 `process` 一棵 `{fd, file_t*}` 红黑树；节点存 `file_t*`（不是内嵌 `file_t`），**同一 `file_t` 可被多个表项共享**（refcount 各自 +1） | `process::fds` + `fd_lock`；**不建 handle 表**（D13 确认），`file_t` 无 handle 字段 |
| D12 | ~~fd 0/1/2 暂不纳入红黑树，继续沿用 `process::out[2]` 环~~ **已废止（2026-12-14，D-3/D15/D-5）** | 见 §0.3：0/1/2 是普通表项，`out_ring` 已删除 |

### 0.3 2026-12-14 修订（D15 / D-3 / D-5，已落地）

设计方原话（0.1 世代口径，**已被本节取代**）：「0/1/2 的三个特殊文件暂时不考虑纳入
这个树，还是继续消费环」——该特例与 0.1 的输出环一起消失，fd 表**一视同仁**：

| # | 决议 | 落地 |
|---|---|---|
| D15 | **fd 0/1/2 是普通表项**：`kshell_view` 初始化时幂等建三个标准文件（`ensure_std_file`，`O_CREAT` 不带 `O_TRUNC`，已存在不抹内容）：`/stdin.txt`（`O_RDONLY`）、`/stdout.txt`、`/stderr.txt`；每个新进程 `install_stdio_fds` 依次把它们装成 fd 0/1/2（1/2 带 `O_TRUNC`，spawn 前清空上一次输出） | `src/vfs/kshell_view.cpp`、`src/user/process_create.cpp` |
| D-3 | **syscall 面全 fd 走 VFS**：`read/write/close/lseek/fstat` 不再有「fd≥3 才查树」的分支；`read(0)` 读到空文件返回 0（EOF），`close(1)` 合法，越界/不存在的 fd 一律 `-EBADF` | `src/user/syscall.cpp`（`do_read` / `do_write_vfs` / `do_close` …） |
| D-5 | **`out_ring` 整体删除**：`out_ring.h/.cpp`、`process::out[2]`、uexec 的 ring drain/stat 全部移除；用户可见输出只剩 uexec 收尸后 dump `/stdout.txt`、`/stderr.txt` 到 kshell 切片 | 旧 `console_ring_0_1*` 测试退役；`Docs/LockDiscipline.md` 的 `out_ring::lock` / `out_ring::waiters.lock` 两行同批删除，`fd_lock` 保护对象改为 `fd 0..255` |

三条连带的口径变化（原文里已按现状改写，这里集中记一笔）：

- fd 空间从 `[3, 256)` 变成 **`[0, 256)`**，`vfs_fd_alloc` 从 0 起找最小空位；
- `install_stdio_fds` 断言拿到的 fd 恰好是 0/1/2（PCB 刚建、表必空），错位即整体回滚——
  宁可 spawn 失败，也不给进程一个「以为 stdout 是文件、其实是 EBADF」的半吊子起点；
- 三个标准文件缺一个 → `g_stdio_ready = false`，spawn 失败并回滚，但**不阻止 kshell 启动**。

---

## 1. kshell_view：自动挂载的空 tmpfs 根

为什么不是“共享 tmpfs_test 的 view”：

1. `tmpfs_test` 的价值是 **view 隔离回归**（私有挂载表、reset 后计数归零），
   让生产用户进程挂到它的 view 上会把测试夹具和生产路径缠在一起；
2. kshell 本来就该有“自己的 namespace”，0.2.1 把根换成 initramfs 内容时，
   传递机制（`process->view`）不需要重做；
3. 与深拷贝无关：**view 仍然是引用共享**（`vfs_view_get`），挂载表只有一份。

形状：

- `kshell_view` 是 kshell 会话级对象，**内核启动后到关机前一直存活**；
  初始 `refcount = 1`（kshell 自己持有），不随某条命令释放。
- 启动时自动 `vfs_mount_tmpfs(view, "/", opts)`；`opts` 上限：
  - `max_pages = max(ceil(initramfs_asset_bytes / 4096) * 3, acclaim)`，
    acclaim 取 boot.cfg `vfs.kshell.max_pages`（合法范围 `[1, 1<<20]` 页，
    缺失/非法回退 `kshell_view.h` 的 `VFS_KSHELL_ACCLAIM_DEFAULT_PAGES`
    = 64 MiB / 4 KiB = 16384 页）；超出按非法处理；详见 `vfs_0.2.1_dissolve_prepare.md` B2.4。
  - `vfs.kshell.max_inodes` 行为不变：缺失/非法回退
    `VFS_KSHELL_ROOT_MAX_INODES = 512`，合法范围 `[1, 1<<20]`，超出按非法处理。
- 自动挂载失败（OOM / 参数错）→ `kshell_view == nullptr`，kshell 启动打印
  一行 ERROR，但**不阻止 kshell 起来**；此时 `uexec` 拿不到 view，用户程序
  open 类调用返回 `-ENOENT`。
- `tmpfs_test` 继续 `vfs_view_create()` 自建私有 view；它与 `kshell_view`
  共享全局 dcache/inode_hash（键含 sb），但挂载表互不可见。
- **泄漏判据的副作用**：`kshell_view` 的根 inode/dentry 常驻全局表，所以
  `tmpfs_test leakcheck` 从 0.2.0.1 起改用「相对最近一次根 mount 之前基线」
  的增量；全局原值另打 `TMPFS_TEST_GLOBAL`（含常驻根，不为 0 是正常的）。
  `expect_leak_zero` 仍断增量。详见 `tmpfs_test_cmd_draft.md` §5.4/§5.6。

---

## 2. fd 表形状（D11）

```cpp
// src/include/Scheduler/process.h（形状冻结）
struct process {
    ...
    rb_map<uint32_t, file_t*> fds;  // fd(0..255) → file_t*；节点 = kv_entry{key=fd, value=file_t*}
    kmutex                    fd_lock; // 保护 fds；允许锁内分配 rb 节点
};
```

- **键**：fd，整型；**值**：`file_t*`。红黑树节点里存的是**指针**，
  因此两个表项可以指向同一个 `file_t`（每个表项各持 1 个 `f_count`）。
  0.2.0.1 还没有 `dup`，但结构从一开始就允许共享，避免“表项内嵌 file_t”
  以后改不动。
- **fd 分配**：`vfs_fd_alloc` 从 0 起找最小空位（`VFS_FD_FIRST = 0`）；
  `>= VFS_FD_MAX (256)` → `-EMFILE`。表项**接管 file 的 1 个引用**（不额外 get）。
- **fd 0/1/2 与其余 fd 完全同构（0.2.0.x D-3/D15，原 D12 已废止）**：
  树里没有 console 特例，也没有第二条通道。0/1/2 只是进程创建时由
  `install_stdio_fds` 先装上的三个普通表项——`/stdin.txt`（空、只读）、
  `/stdout.txt`、`/stderr.txt`（写 + spawn 前 truncate）。于是：
  `read(0)` 读到空文件返回 0（EOF）、`write(1)` 就是 `vfs_write`、
  `close(1)` 合法、`fstat(1).st_size` 就是当前输出文件里已有的字节数。
  用户可见输出由 `uexec` 收尸后 dump 这两个文件到 kshell 切片。
- **0.1 的 `out_ring` 已不存在（D-5）**：`process::out[2]` 字段、`out_ring.h/.cpp`、
  uexec 的 drain/stat 全部删除；`do_write` 里没有 fd 1/2 分支，所有 fd 走同一条
  `vfs_fd_get → vfs_write` 路径。
- **没有 handle 层（D13 确认）**：`fd → file_t*` 直接映射，采用 Linux 式引用计数；
  `file_t` 已去掉 `f_handle` 字段。`dup` 将来只需多一个表项共享同一 `file_t`，
  不需要全局不可复用号。
- **锁**：`fd_lock` 用 `kmutex`（可睡眠）。原因：`rb_map::insert` 内部 `new`
  节点，不能放在 IF=0 的自旋锁里；fd 表只在进程上下文（syscall / 收尸）操作，
  睡眠合法。锁序是叶锁——**持 `fd_lock` 时只做树操作 + `vfs_file_get`，
  不做 I/O、不 `vfs_file_put`**（put 可能触达 inode 锁）。

---

## 3. syscall 面（0.2.0.1 六个 + 0.2.0.x D14 追加两个）

编号沿用 Linux x86_64，class 建议来自 `uabi_versioning_draft.md` §5.2。
**首次版本归属由设计方拍板**；本表是草案。
前六个是 0.2.0.1 的最小面；`chdir`/`getcwd` 是 0.2.0.x D14（`process::cwd`
落地）后追加的，同一套影子门放行。

| 调用 | nr | class | 0.2.0.1 语义 |
|---|---|---|---|
| `openat` | 257 | SHADOW | `dirfd` 只认 `AT_FDCWD`（其余 `-EINVAL`，真 dirfd 语义未做）；绝对路径直接 walk，**相对路径从 `process->cwd` 解析**（D14，cwd 快照在 `cwd_lock` 内 `path_get`、walk 在锁外）；cwd 为空 → `-ENOENT`；`vfs_open` → `fd_alloc` |
| `read` | 0 | SHADOW | **全 fd 同一条路**：`vfs_fd_get` → `vfs_read` → `write_span` 分块搬运；0/1/2 也不例外（fd 0 读空文件 → 0 = EOF）；fd 越界/不存在 → `-EBADF` |
| `write` | 1 | SHADOW | **全 fd 同一条路**：`vfs_fd_get` → `vfs_write`，没有 console 环分支（D-3）；1/2 就是写 `/stdout.txt`、`/stderr.txt` |
| `close` | 3 | SHADOW | `vfs_fd_close`：摘表项 + `vfs_file_put`；0/1/2 与其余 fd 一视同仁（`close(1)` 合法），不存在 → `-EBADF` |
| `lseek` | 8 | SHADOW | `vfs_fd_get` → `vfs_lseek`（`SEEK_SET/CUR/END`），无 fd 分支 |
| `fstat` | 5 | SHADOW | `vfs_fd_get` → `vfs_fstat` + 拷出 `struct stat`（144 B 已冻结），无 fd 分支 |
| `getcwd` | 79 | SHADOW | `cwd_lock` 内快照 → `vfs_getcwd` 拼路径 → `write_span` 拷出；返回含结尾 NUL 的字节数（Linux 口径）；无 view → `-ENOENT` |
| `chdir` | 80 | SHADOW | walk（相对 base = cwd 快照）且必须是目录；`vfs_chdir` 产出带引用的新 cwd，`cwd_lock` 内只做 `old = cwd; cwd = new;` 换出，出锁 `path_put(旧)` |

公共约定：

- 没有 view 的进程（`process->view == nullptr`）调用 VFS → `-ENOENT`（Q16 口径），
  不偷偷落到 default view。
- 用户指针：`openat` 的路径串、`write` 的数据、`read`/`fstat` 的输出都要
  `copy_from_user` / `copy_to_user`；跨页、非驻留 → `-EFAULT`（不代替用户
  触发缺页，与 `user_mem` 既有边界一致）。
- 长度/偏移用 `uint64` → 负值按 `-EINVAL` 拒绝。
- 失败的 syscall 不改 fd 表、不改 `f_pos`（由 VFS 层保证事务性）。

---

## 4. 进程侧生命周期

```
kshell 启动
  → vfs_kshell_view_init()
      vfs_view_create()                    // refcount = 1（kshell 持有）
      vfs_mount_tmpfs(view, "/", defaults) // 根自动挂载（空 tmpfs）
      ensure_std_file ×3                   // /stdin.txt /stdout.txt /stderr.txt（幂等）
        → 失败：g_stdio_ready = false（spawn 会失败），不阻止 kshell 启动
  → 失败：kshell_view = nullptr + 一行 ERROR，不阻止 kshell 启动

kshell: uexec /tests/uvfs 200000
  → uexec: vfs_kshell_view_acquire()       // view->refcount++
  → creat_user_process(pkg.view = view)    // 进程再 get 一次，持自己的引用
      → install_stdio_fds(p, view)         // D15：依次 alloc fd 0/1/2（只读 stdin、
                                            //      写+truncate 的 stdout/stderr）
                                            //      缺 view/根或任一文件失败 → 整体回滚
      → p->cwd = view->root（D14）          // 持 mnt + dentry 各一个引用；
                                            //   view 无根时 cwd 留空（相对路径 -ENOENT）
  → uexec 放掉自己的引用                    // 只剩 process 的引用
  → 用户程序 openat/read/write/...          // 绝对路径从 view->root 起、相对路径从 cwd 起；
                                            //   fd 0..255 全查同一棵树
  → 进程 zombie → release_user_process
  → process_release_resources:
      vfs_fd_close_all(p)                  // 排空整棵树（含 0/1/2），RBTree 无析构
      vfs_view_put(p->view)
  → uexec 收尸后 dump /stdout.txt、/stderr.txt 到 kshell 切片   // 0.1 的 ring drain 不复存在
```

- `creat_user_process` 的 `pkg.view` 是**借入**（caller 仍拥有自己的引用）；
  创建失败不消费它，成功时进程 `vfs_view_get`。
- **标准文件与 view 同生共死**：`view == nullptr` 或 `view->root == nullptr`
  （自动挂载失败）时跳过 stdio 安装——此时进程本来就没有 VFS，uexec 会先失败；
  装到一半失败则整体回滚，不给「stdout 名义在、实际 EBADF」的进程。
- `release_user_process` 失败路径（`TASK_STILL_ON_CPU` 等）不释放 PCB，
  因此也不 `vfs_view_put`；等下一次收尸成功再放。
- `kshell_view` 的 kshell 引用**永不释放**（内核不退场）；用户进程的引用在
  收尸时归还，refcount 回到 1。
- `tmpfs_test` 的私有 view 与 `kshell_view` 完全独立：`tmpfs_test reset`
  不会碰 `kshell_view`，反之亦然。

---

## 5. 验收

**负向**

1. `kshell_view` 初始化失败时（正常构建不会发生，可用调试开关模拟一次）→
   `uexec` 明确失败、不 panic；用户程序 open 类调用 → `-ENOENT`。
2. 用户程序 `openat("/nope", O_RDONLY)` → `-ENOENT`，程序按错误码退出。

**正向（核心证据：根跨进程存活）**

```
uexec /tests/uvfs 200000          # 程序 A：openat("/u.txt",O_CREAT|O_RDWR) → 写 hello
                                  #         → lseek → read 回 hello → fstat size=5
                                  #         → close → 打印 UVFS_OK
uexec /tests/uvfs_check 200000    # 程序 B：openat("/u.txt",O_RDONLY) → read 5 字节
                                  #         → 打印 UVFS_PERSIST_OK 后 exit 0
```

判据：

- 串口出现 `UVFS_OK` 与 `UVFS_PERSIST_OK`，两次 `uexec` 的 exit 都是 0；
- 程序 B 读到的字节是 `hello`（`UVFS_PERSIST_OK <hex>` 或等价 marker）；
- 没有 `PANIC`。

**正向（fd 一视同仁，D-3/D15 证据）**

- `fstat(0).st_size == 0`（stdin 是空文件），`fstat(1)` 可用、写进去的字节数
  就是 `st_size`；`read(0, buf, n)` 返回 0（EOF），`close(1)` 返回 0；
- marker（如 `UVFS_OK`）经 uexec 收尸后 dump `/stdout.txt` 上串口——**不是**环 drain；
- fd 从 0 起分配：`openat` 在空表上拿到的 fd 就是 3（0/1/2 已被标准文件占住）。

**回归**：`uhello` / `uwrite` / `uwrite_seq` 逐字节行为不变；`tmpfs_test` 的
`basic.tmt`（SPDB）仍然全绿（证明私有 view 隔离没被 `kshell_view` 破坏）；
`run_vfs_host` / `run_tmpfs_host` 全绿；TCG `RESULT=KSHELL` + `REASON=MATCH`。
0.1 的 `console_ring_0_1*` 用例随 D-5 退役，不再作为回归项。

---

## 6. 明确不做（防范围溢出）

- initramfs 溶解（0.2.1：把 `kshell_view` 的根从空 tmpfs 换成 initramfs 内容）；
- handle 表 / `dup` / `dup2` / `fcntl` / `O_CLOEXEC` / `/proc/self/fd`；
- 真 `dirfd` 语义（`openat(dirfd, "rel", ...)` 用目录 fd 做 base）：只认 `AT_FDCWD`；
- `mkdir/rmdir/unlink/rename/...` 的 syscall 面（等 M4/M5 的内核语义稳定后
  再按同一套接线方式追加）；
- file-backed `mmap`、`O_TMPFILE`、`O_DIRECT`（既有拍板不变）。

> **已删除、不要往回加**（不是「不做」，是做完又拆掉的）：fd 0/1/2 的 console 特例
> 与 0.1 的 `out_ring` 输出环——`process::out[2]` 字段、`out_ring.h/.cpp`、
> `do_write` 的 fd 1/2 分支都已不存在，见 §0.3。
