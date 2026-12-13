# 0.2.0.1 — VFS 用户态接线（最小 syscall 面）草案

> 草案 — 2026-12-13；**2026-12-14 已判绿**（证据见 `vfs_0_2_0_wbs_draft.md` §12）。**给设计方审核用，不是契约。**
> 上游：`uabi_versioning_draft.md` §5.2、`vfs_0_2_draft.md` §7、
> `vfs_0_2_0_tmpfs_struct_draft.md` §3.5/§5.2/§10-Q16、
> `vfs_0_2_0_wbs_draft.md` §1/§2。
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
| D12 | fd 0/1/2 暂不纳入红黑树，继续沿用 `process::out[2]` 环 | `do_write` 的 fd 1/2 分支保留；fd≥3 才查树 |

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
- 启动时自动 `vfs_mount_tmpfs(view, "/", opts)`；`opts` 用固定默认值
  （本草案建议 `max_pages = 4096`（16 MiB）、`max_inodes = 512`，可在
  `kshell_view.h` 里改成 boot.cfg 项，但 0.2.0.1 先写死）。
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
    rb_map<uint32_t, file_t*> fds;  // fd(>=3) → file_t*；节点 = kv_entry{key=fd, value=file_t*}
    kmutex                    fd_lock; // 保护 fds；允许锁内分配 rb 节点
};
```

- **键**：fd，整型；**值**：`file_t*`。红黑树节点里存的是**指针**，
  因此两个表项可以指向同一个 `file_t`（每个表项各持 1 个 `f_count`）。
  0.2.0.1 还没有 `dup`，但结构从一开始就允许共享，避免“表项内嵌 file_t”
  以后改不动。
- **fd 分配**：从 3 起找最小空位；`>= SPARROW_FD_MAX (256)` → `-EMFILE`。
- **fd 0/1/2**：0.2.0.1 时不在树里；**0.2.0.x D-3 已废止该特例**——0/1/2 是普通
  表项，装 `/stdin.txt`（空、只读）、`/stdout.txt`、`/stderr.txt`；`read(0)` 读到
  EOF，`close(1)` 合法，用户输出由 `uexec` 收尸后 dump。
- **没有 handle 层（D13 确认）**：`fd → file_t*` 直接映射，采用 Linux 式引用计数；
  `file_t` 已去掉 `f_handle` 字段。`dup` 将来只需多一个表项共享同一 `file_t`，
  不需要全局不可复用号。
- **锁**：`fd_lock` 用 `kmutex`（可睡眠）。原因：`rb_map::insert` 内部 `new`
  节点，不能放在 IF=0 的自旋锁里；fd 表只在进程上下文（syscall / 收尸）
  操作，睡眠合法。锁序是叶锁——**持 `fd_lock` 时只做树操作 + `vfs_file_get`，
  不做 I/O、不 `vfs_file_put`**（put 可能触达 inode 锁）。

---

## 3. syscall 面（0.2.0.1 只做六个）

编号沿用 Linux x86_64，class 建议来自 `uabi_versioning_draft.md` §5.2。
**首次版本归属由设计方拍板**；本表是草案。

| 调用 | nr | class | 0.2.0.1 语义 |
|---|---|---|---|
| `openat` | 257 | SHADOW | `dirfd` 只认 `AT_FDCWD`；`path` **只认绝对路径**（相对路径 `-EINVAL`）；`vfs_open(view, nullptr, path, ...)` → `fd_alloc` |
| `read` | 0 | SHADOW | `fd>=3` → `vfs_read`；`fd 0/1/2` → `-EBADF`；用户缓冲经 `user_mem` 分块搬运 |
| `write` | 1 | SHADOW | `fd 1/2` → **原环路径不变**；`fd>=3` → `vfs_write` |
| `close` | 3 | SHADOW | `fd>=3` → 摘表项 + `vfs_file_put`；`0/1/2` → `-EBADF` |
| `lseek` | 8 | SHADOW | `fd>=3` → `vfs_lseek`（`SEEK_SET/CUR/END`） |
| `fstat` | 5 | SHADOW | `fd>=3` → `vfs_fstat` + 拷出 `struct stat`（144 B 已冻结） |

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
  → 失败：kshell_view = nullptr + 一行 ERROR，不阻止 kshell 启动

kshell: uexec /tests/uvfs 200000
  → uexec: vfs_kshell_view_acquire()       // view->refcount++
  → creat_user_process(pkg.view = view)    // 进程再 get 一次，持自己的引用
  → uexec 放掉自己的引用                    // 只剩 process 的引用
  → 用户程序 openat/read/write/...          // 路径从 process->view->root 起
  → 进程 zombie → release_user_process
  → process_release_resources: vfs_view_put(p->view)
```

- `creat_user_process` 的 `pkg.view` 是**借入**（caller 仍拥有自己的引用）；
  创建失败不消费它，成功时进程 `vfs_view_get`。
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

**回归**：`uhello` / `uwrite` / `uwrite_seq` 逐字节行为不变；`tmpfs_test` 的
`basic.tmt`（SPDB）仍然全绿（证明私有 view 隔离没被 `kshell_view` 破坏）；
`run_vfs_host` / `run_tmpfs_host` 全绿；TCG `RESULT=KSHELL` + `REASON=MATCH`。

---

## 6. 明确不做（防范围溢出）

- initramfs 溶解（0.2.1：把 `kshell_view` 的根从空 tmpfs 换成 initramfs 内容）；
- handle 表 / `dup` / `dup2` / `fcntl` / `O_CLOEXEC` / `/proc/self/fd`；
- 相对路径与 `chdir/getcwd`（0.2.0.1 只收绝对路径；`process->cwd` 仍不存在）；
- `mkdir/rmdir/unlink/rename/...` 的 syscall 面（等 M4/M5 的内核语义稳定后
  再按同一套接线方式追加）；
- file-backed `mmap`、`O_TMPFILE`、`O_DIRECT`（既有拍板不变）。
