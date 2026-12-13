# 0.2.0.1 — VFS 用户态接线（最小 syscall 面）草案

> 草案 — 2026-12-13。**给设计方审核用，不是契约。**
> 上游：`uabi_versioning_draft.md` §5.2、`vfs_0_2_draft.md` §7、
> `vfs_0_2_0_tmpfs_struct_draft.md` §3.5/§5.2/§10-Q16、
> `vfs_0_2_0_wbs_draft.md` §1/§2。
>
> 本文只回答一件事：**0.2.0.1 用最小的机制让 ring-3 程序真正摸到 VFS**。
> 它不完成 0.2.1 的「initramfs 溶解成根」，也不立 kshell 级 view。

---

## 0. 设计方决议（原话，2026-12-13）

> 决议里面已经提到了0.2.0.1要接线用户态最简单的几个，但是0.2.0世代不消费
> initramfs.img，不搞kshell级别的view,并且由于tmpfs_test的view隔离制度，我
> 认为应该在0.2.0.1搞一个应急措施:0.2.0.x世代的uexec运行的用户态程序都复制
> tmpfs_test的view,并且0.2.0.世代就要对fd表正规化，暂时每个process里面一个
> struct{file_t*,fd}红黑树，故意采用file指针为节点成员就是为了可以共享实际
> file_t，0/1/2的三个特殊文件暂时不考虑纳入这个树，还是继续消费环。但是必须
> 要有kshell命令mount 在先uexec才能open/close/read/write/lseek

拆成可执行条款：

| # | 决议 | 落地 |
|---|---|---|
| D9 | 0.2.0.x **不溶解 initramfs.img**；用户程序仍由现有 initramfs 私有查表加载（`creat_user_process` 不变） | 不碰 `src/init/`、不改根挂载 |
| D10 | **不立 kshell 级 view**；用户进程的 namespace 来源是 `tmpfs_test` 的私有 view | 新增 0.2.0.x 应急桥 `vfs_tmpfs_test_view_acquire()` |
| D11 | fd 表正规化：每个 `process` 一棵 `{fd, file_t*}` 红黑树；节点存 `file_t*`（不是内嵌 `file_t`），**同一 `file_t` 可被多个表项共享**（refcount 各自 +1） | `process::fds` + `fd_lock`；本版**不建 handle 表**，`file_t::f_handle` 恒 0 |
| D12 | fd 0/1/2 暂不纳入红黑树，继续沿用 `process::out[2]` 环 | `do_write` 的 fd 1/2 分支保留；fd≥3 才查树 |

**前置（D10 的推论）**：kshell 上必须先执行
`tmpfs_test mount / <max_pages> <max_inodes>`（即本文所说的“kshell 命令 mount”），
再 `uexec ...`；否则用户进程拿不到 view，open 类调用返回 `-ENOENT`。

---

## 1. 「复制 view」的口径 = `vfs_view_get` 共享，不是深拷贝

设计方原话是“复制 tmpfs_test 的 view”。本草案把它落成**引用共享**，理由：

1. `mount` 对象属于**恰好一个** view（`mnt_view`），深拷贝挂载表需要 bind mount
   语义（Linux `MS_BIND`），0.2.0 没有，也不该为应急措施引入。
2. 共享 view 恰好满足需求：用户程序与 `tmpfs_test` 看到同一个 `/`、同一批
   文件；用户进程写下的 `/u.txt`，`tmpfs_test fstat/readhex` 能直接读回，
   这就是端到端验收的核心证据。
3. 生命周期可控：`process->view` 持一个引用；`uexec` 同步跑完并收尸，
   进程退出时 `vfs_view_put`，view 回到 `tmpfs_test` 手里。

若设计方要的是“独立挂载表但共享底层文件”，那属于 0.2.1 之后的 bind mount，
本版明确不做。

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
- **fd 0/1/2**：不在树里；1/2 仍走 `process::out[]` 环。`read(0)` / `close(1)` /
  `close(2)` 本版返回 `-EBADF`（没有 stdin，标准输出也不允许关闭）。
- **没有 handle 层**：0.2.0.1 的 `file_t::f_handle` 恒 0；`fd → file_t*` 直接
  映射。handle 表（全局不可复用号）推迟到真正需要跨进程/`SCM_RIGHTS`/`dup`
  的切片，WBS 里注明欠账。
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
kshell: tmpfs_test mount / 1024 256        // 建私有 view + 根挂载
kshell: uexec /tests/uvfs 200000
  → uexec: vfs_tmpfs_test_view_acquire()   // view->refcount++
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
- `tmpfs_test reset` 在用户进程还活着时执行：view refcount > 1，
  `vfs_view_put` 不会 delete（`mounts` 此时已卸空），view 对象留下等进程退出；
  这是应急口径的已知毛边，正常用法（uexec 同步、返回后再 reset）不会碰到。

---

## 5. 验收

**负向**

1. 未 `tmpfs_test mount` 就 `uexec /tests/uvfs` → `uexec` 明确失败，串口有
   `no view; run tmpfs_test mount / first`（或等价 marker）；不许 panic。
2. 用户程序 `openat("/nope", O_RDONLY)` → `-ENOENT`，程序按错误码退出。

**正向（核心证据）**

```
tmpfs_test mount / 1024 256
uexec /tests/uvfs 200000          # 程序建 /u.txt → 写 hello → 读回 → fstat → close
tmpfs_test open /u.txt 0          # 同一个 view，能看见用户程序建的文件
tmpfs_test readhex <fd> 5         # DATA 68656c6c6f
tmpfs_test close <fd>
tmpfs_test reset
```

判据：`UVFS_OK` 出现在串口；`TMPFS_TEST_DATA 68656c6c6f`；
`TMPFS_TEST_LEAK` 在 reset 后全 0。

**回归**：`uhello` / `uwrite` / `uwrite_seq` 逐字节行为不变；`run_vfs_host` /
`run_tmpfs_host` 全绿；TCG `RESULT=KSHELL` + `REASON=MATCH`。

---

## 6. 明确不做（防范围溢出）

- initramfs 溶解、`kshell_view`、全局默认根（0.2.1）；
- handle 表 / `dup` / `dup2` / `fcntl` / `O_CLOEXEC` / `/proc/self/fd`；
- 相对路径与 `chdir/getcwd`（0.2.0.1 只收绝对路径；`process->cwd` 仍不存在）；
- `mkdir/rmdir/unlink/rename/...` 的 syscall 面（等 M4/M5 的内核语义稳定后
  再按同一套接线方式追加）；
- file-backed `mmap`、`O_TMPFILE`、`O_DIRECT`（既有拍板不变）。
