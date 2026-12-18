# tmpfs_test 命令设计草案 — 0.2.0 隔离测试夹具

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 草案 — 2026-12-13 初稿。
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，设计方一句话即可覆盖。
> 主文档：`Docs/vfs/vfs_0_2_draft.md`（切片 / 验收口径以主文档为准）。
> 形状文档：`Docs/vfs/vfs_0_2_0_tmpfs_struct_draft.md`
> （`vfs_view_t` / `file_t` / `inode_ops` / `dentry` 状态机以该文件为准）。
> 本文只写 **0.2.0 的 kshell 测试命令 `tmpfs_test`**：
> 私有命名空间、持久命令上下文、预分配测试 fd 表、命令格式与子命令矩阵。
> 它不是 VFS 契约，不是用户 ABI，是**测试夹具**；可以随 0.2.x 演进甚至退役。

---

## 0. 一句话

**`tmpfs_test` 是 kshell 里的一个隔离测试夹具：它自己持有一个私有 `vfs_view_t`，
在私有 view 里把新 tmpfs 挂成自己的 `/`，并用一个预分配的 `file_t*[256]` 数组当
测试 fd 表（下标即 fd），逐条执行 `open/close/read/write/...`，不碰 kshell 的
根视图，也不依赖进程 fd 表。**

测试驱动用 **SpDB**：`spdb-run` 一次发一条 `tmpfs_test ...`，host 侧 runner 解析
上一条返回的 `fd`，替换进下一条命令。命令之间有数据依赖，不能只靠 SCRIPT 前端
的顺序脚本。

> 关键：`tmpfs_test` 的 fd 是**测试上下文里的数组下标**，它在整个 boot 内、
> 跨多次 `spdb-run` 调用保持有效；host 侧 runner 负责把 `open` 的输出抓到变量里，
> 再拼进下一条命令。

---

## 1. 为什么独立成册

### 1.1 它和 0.2.0 强相关，但不是 VFS 形状的一部分

0.2.0 必须尽早有 `file_t`，因为 `file_ops` 的签名是：

```cpp
int64_t (*read)(file_t* file, void* kbuf, uint64_t len);
int64_t (*write)(file_t* file, const void* kbuf, uint64_t len);
```

没有 `file_t`，`file_ops` 无法定契约；而 `open/read/write/close` 又是 0.2.0
功能矩阵的第一行。因此 `file_t` 必须在 0.2.0 就落地。

但「怎么用 `file_t` 做测试」不是 VFS 形状问题：

- 生产路径是 `process → fd_table → handle → file`；
- 测试夹具可以更直接：`tmpfs_test` 自己持一个 `file_t*[256]`，**下标就是 fd**，
  不经过 handle 表、不依赖 process 生命周期；
- 这是**实验性特批**，不是生产 fd 契约，也不是用户可见 ABI。

把它独立成册，是为了让 `vfs_0_2_0_tmpfs_struct_draft.md` 只保留 VFS 形状，
不把「测试命令怎么切参数、怎么打印、fd 数组多大」混进结构契约。

### 1.2 它和独立命名空间强相关

`tmpfs_test` 的隔离性来自 `vfs_view_t`（见形状文档 §3.2）：

- 每次初始化创建一个**私有 view**；
- 在私有 view 里挂一个全新 tmpfs 作为 `/`；
- 所有相对路径以该 view 的 `cwd` 为基准，绝对路径以该 view 的 `root` 为基准；
- `reset` 关闭所有测试 fd、卸载所有 mount、销毁 view；
- 不触碰 `kshell_view`（0.2.1 才有）和系统默认 view。

所以它既验证 VFS 语义，又验证「view 隔离」本身。

### 1.3 它不是生产 fd 表的替代品

本文的测试 fd 表**故意**不经过 handle 表，因此它不能证明：

- `fd → handle → file` 的不可复用/防 ABA；
- 进程 fork/exit/reap 时的 fd 继承与关闭；
- `dup/dup2`、`O_CLOEXEC`、`/proc/self/fd`；
- 用户指针 `EFAULT`、短读写、syscall class 的可睡眠语义。

这些仍由生产 fd 表和用户态测试覆盖（§9）。`tmpfs_test` 只负责：
**VFS + file_ops + tmpfs 后端 + private view 的机制正确性。**

---

## 2. 边界与明确不做

### 2.1 做

- 私有 `vfs_view_t` + 私有 tmpfs 根；
- 预分配 `file_t*[256]` 测试 fd 表（下标 = fd）；
- `tmpfs_test <command> <args...>` 子命令；
- **SpDB 逐条驱动**：host runner 抓 `open` 返回的 fd，替换进后续命令；
- `open/close/read/write/lseek/fstat/fsync`；
- `mkdir/rmdir/unlink/rename/link/symlink/readlink`；
- `getdents64/chdir/getcwd`；
- `truncate/fallocate/statfs`；
- `mknod`（0.2.0 空桩；打开 `-ENODEV`）；
- 可选的子挂载 `mount/umount`，用于测试 view 内 mount 表；
- `mount/reset/status/fds/help` 管理命令；`/` 必须显式 mount，不自动挂载。

### 2.2 不做

- 不是 syscall；不暴露给用户程序；
- 不是权限边界（0.2.0 无凭据）；
- 不做 `mmap/msync`（0.2.2）；
- 不做 swap/回收压力（0.2.3）；
- 不做 RavenFS 挂载（0.2.4/0.2.5）；
- 不做 `/dev`、`/proc`；
- 不做 `dup/dup2/fcntl`；
- 不做 `pread/pwrite`（除非 0.2.0 一并补）；
- 不做 `O_TMPFILE`、xattr、`O_DIRECT`；
- 不做动态 fd 扩容；上限固定 256；
- 不做跨 reboot 持久化；上下文只在本次 boot 内存在。

---

## 3. 私有命名空间

### 3.1 显式挂载根 `/`（不自动挂载）

```
tmpfs_test mount / <max_pages> <max_inodes>
  → 若 ctx.view == nullptr：vfs_view_create()      // 空 view，root=null
  → vfs_mount_tmpfs(view, nullptr, opts{max_pages, max_inodes})
  → ctx.root_mnt = 新 mount
  → ctx.cwd = { view->root, view->root->mnt_root }
  → initialized = true
```

- **第一条命令必须是 `mount /`**；`/` 不会自动挂好。`max_pages` / `max_inodes`
  必须由参数显式传入，mount 不设隐式默认（§10-Q2）；缺参 → `TMPFS_TEST_HARNESS_ERR bad-args`。
- 如果根已挂载，再 `mount /` → `-EBUSY`。
- 其他子命令在根未挂载时返回 `TMPFS_TEST_HARNESS_ERR no-root`；
  **不自动挂载**。`reset/status/fds/help/leakcheck` 不要求根。
- 新 tmpfs 的计数器（inode/page/dentry/file）在 `reset` 后必须归零；
  这是隔离回归的硬判据。

### 3.2 路径基准

- 绝对路径 `/a/b` → 从 `ctx.view->root` 开始解析；
- 相对路径 `a/b` → 从 `ctx.cwd` 开始解析；
- `chdir` 只改 `ctx.cwd`，不改 view 的 root；
- `getcwd` 从 `ctx.cwd` 沿 `d_parent` 回溯到 `view->root`，跨子挂载时经过
  `mnt_mountpoint` 拼接；
- 路径字符串由 kshell 参数直接给出，是**内核字符串**，不经过 `copy_from_user`。

### 3.3 与 kshell_view 的关系

| view | 何时存在 | 谁持有 | `tmpfs_test` 是否碰它 |
|---|---|---|---|
| 系统 default view | VFS 初始化 | 内核 | 否 |
| `kshell_view` | 0.2.1 溶解 initramfs 后 | kshell | 否 |
| `tmpfs_test` 私有 view | `tmpfs_test mount / ...` | 命令上下文 | **只碰这一个** |

- `tmpfs_test reset` 只销毁自己的 view；不影响 kshell_view。
- 0.2.1 之后，kshell 的普通命令走 `kshell_view`；`tmpfs_test` 仍可另开私有 view
  做隔离回归。两者并行存在。

---

## 4. 命令上下文与测试 fd 表

### 4.1 上下文结构

```cpp
inline constexpr uint32_t TMPFS_TEST_MAX_FDS = 256;

struct tmpfs_test_ctx {
    vfs_view_t*  view;          // 私有 view；null = 未初始化
    vfsmount_t*  root_mnt;      // 私有 view 的根挂载
    path_t       cwd;           // 命令自己的 cwd；mount / 时设为根
    file_t*      files[TMPFS_TEST_MAX_FDS]; // 下标 = fd；null = 空槽
    uint32_t     nr_open;       // 已占用槽数
    bool         initialized;   // 根是否已显式 mount
    uint64_t     cmd_seq;       // 调试：命令序号
};
```

- **持久上下文**：一个 `static tmpfs_test_ctx g_tmpfs_test_ctx{};`，POD、零初始化，
  不用 C++ 全局构造函数（宪法 §3.4）。kshell 串行执行命令，上下文跨多次
  `tmpfs_test ...` 调用保留，所以可以先 `open` 再在下一条命令 `read/close`。
  **它与私有 view 同生共死**：`mount /` 建 view，`reset` 连 view 带 256 个句柄一起清；
  所有命令共用同一张 `files[256]` 表（Q2）。
- 若将来 kshell 支持并发命令：要么给上下文加锁，要么按会话拆多个上下文；
  0.2.0 先假设串行。
- `files` 是 **`file_t*` 指针数组**，不是 `file_t[256]` 对象数组：
  `file_t` 由 VFS 的 open 路径分配/返回，测试表只持有引用；`close` 释放引用。
  这样不用给 256 个 `file_t` 做 placement new，也不会把「对象构造」和
  「fd 槽分配」混在一起。
- 如果设计方坚持字面 `file_t[256]`，需要 VFS 提供「在调用方提供的 file_t 上
  open」的接口；本文建议先不做（§11-Q3）。

#### 为什么「槽里有 file_t」还不够，必须让上下文持久

`file_t` 是**打开文件对象**，它知道自己的 `f_handle`、`f_pos`、`f_inode`，但它
**不知道自己的 fd**。fd 是**测试 fd 表 `files[]` 的下标**，由 `open` 分配给槽位：

```
files[3] = file_t*   // fd=3 → 这个打开文件
```

如果每次 `tmpfs_test ...` 都新建一个 `ctx`：

```
tmpfs_test open ...   // 本次 ctx.files[3] = file*
返回                   // ctx 是栈上/临时对象，files[] 没了
tmpfs_test read 3     // 新 ctx.files[3] == nullptr → -EBADF
```

`file_t` 对象本身即使没被释放，也无法回答「fd 3 是哪个文件」——因为 fd 不在
`file_t` 里，而在那张**必须跨命令存活**的数组里。反过来，如果每次命令结束就把
`file_t` 关掉，下一条更没有东西可读。

所以持久的是**整张测试 fd 表 + view + cwd**，不是单个 `file_t`：

| 对象 | 角色 | 知道 fd 吗 | 生命周期 |
|---|---|---|---|
| `file_t` | 一次 open 的对象（offset/flags/inode/fops） | 不知道；只有 `f_handle` | 由引用计数；槽位持一个引用 |
| `files[256]` | 测试 fd 表；下标 = fd | **是** | 必须跨 `spdb-run` 调用 |
| `tmpfs_test_ctx` | view + root + cwd + files[] + nr_open | 是（通过 files[]） | 整个 boot，`reset` 才清 |

这也是为什么 Q2 问的不是「file_t 要不要留」，而是「**表**要不要留」：表留，
槽位里的 `file_t*` 才有意义；表不留，`file_t*` 只是泄漏或提前关闭的孤儿。

### 4.2 fd 语义（测试专用）

- **fd = 数组下标**，范围 `0..255`；`files[fd] != nullptr` 表示打开。
- `open` 扫描 `0..255` 找**最小空槽**，把 `vfs_open()` 返回的 `file_t*` 放进去；
  返回该下标。没有空槽 → `-EMFILE`。
- `close(fd)`：`0 <= fd < 256` 且槽非空 → `file_put(file)`，槽置 null，
  `nr_open--`；越界/空槽 → `-EBADF`。
- `reset`：对所有非空槽 `file_put`，清空数组，`nr_open=0`。
- 测试 fd 表**没有 0/1/2 的特殊含义**：stdout/stderr 不在这里；命令输出直接走
  kshell 打印，不经过 fd 1。
- `file_t` 自己的 `f_handle` 仍由 VFS 生成，但测试表**不用它**做索引；
  这是「测试夹具绕过 handle 表」的实验特批。
- `nr_open` 与 `files[]` 必须一致；`reset` 后必须为 0（泄漏测试）。
- **需要的内部入口**：`vfs_open_file(view, base, path, flags, mode, file_t** out)`——
  只做路径解析 + 创建 `file_t`，**不分配 fd**；`base=nullptr` 表示绝对路径从
  `view->root` 起，非空则用该 `path_t`（`tmpfs_test` 传 `ctx.cwd`）。
  `file_put(file)` 释放引用。生产 `openat` = `vfs_open_file` + `fd → handle` 分配；
  `tmpfs_test` 直接在 `file_t*[256]` 里放结果。这样测试夹具不需要伪造进程 fd 表。

### 4.3 为什么 256

- 0.2.0 的功能测试最多同时开几十个文件；256 足够覆盖 `EMFILE` 边界；
- 固定数组让 `fd = index` 简单、可审计、无扩容；
- 256 × 8B = 2 KiB，对上下文无压力；
- 这是**实验值**，不是生产 fd 上限；不够用就改静态宏
  `TMPFS_TEST_MAX_FDS` 重新编译，不做动态扩容（Q4）。

---

## 5. 命令格式

### 5.1 语法

```
tmpfs_test <command> [args...]
```

- 命令与参数按空白切分；沿用 kshell 现有的参数切分器（不新造引号语法）。
- 需要带空格的文本：用 `writehex <fd> <hex>`，或让 kshell 参数切分器支持引号
  （若已有）。本文不假设引号。
- 路径是内核字符串，相对 `ctx.cwd` 或绝对 `/`；不做用户指针校验。
- 数字参数：十进制；`0x` 前缀按十六进制；mode 可用八进制 `0755`。
- 输出统一走 kshell 打印；测试命令不 panic，失败返回错误码。

### 5.2 管理命令

| 命令 | 参数 | 作用 |
|---|---|---|
| `mount` | `<path> <max_pages> <max_inodes>` | 挂新 tmpfs；根 `/` 创建 view + 根挂载；子路径挂子挂载；`/` 不自动挂 |
| `reset` | — | 关所有 fd、卸所有 mount、销毁 view、清空上下文 |
| `status` | — | 打印 initialized / view_id / nr_open / cwd |
| `fds` | — | 列出非空 fd 槽（fd、f_handle、f_pos、flags、inode） |
| `help` | — | 打印子命令表 |

### 5.3 文件与目录命令

| 命令 | 参数 | 对应 VFS 动作 | 备注 |
|---|---|---|---|
| `open` | `<path> <flags> [mode]` | `vfs_open_file` | flags 用数值（见 §5.5）；返回 fd |
| `close` | `<fd>` | `file_put` | 返回 0 |
| `read` | `<fd> <len>` | `file_ops->read` | 打印可读文本（不可打印转义） |
| `readhex` | `<fd> <len>` | `file_ops->read` | 打印十六进制 |
| `write` | `<fd> <text>` | `file_ops->write` | 写入字面文本；不含空格 |
| `writehex` | `<fd> <hex>` | `file_ops->write` | 写入任意字节 |
| `lseek` | `<fd> <off> <whence>` | `file_ops->lseek` | whence: 0/1/2 |
| `fstat` | `<fd>` | `vfs_fstat` | 打印 st_* 字段 |
| `fsync` | `<fd>` | `file_ops->fsync` | tmpfs 返回 0 |
| `ftruncate` | `<fd> <size>` | `vfs_ftruncate` | **0.2.0.x 再补**；0.2.0 用 `truncate` |
| `mkdir` | `<path> <mode>` | `i_op->mkdir` | mode 八进制 |
| `rmdir` | `<path>` | `i_op->rmdir` | 空目录/挂载点检查 |
| `unlink` | `<path>` | `i_op->unlink` | |
| `rename` | `<old> <new> [flags]` | `i_op->rename` | flags 默认 0 |
| `link` | `<old> <new>` | `i_op->link` | |
| `symlink` | `<target> <linkpath>` | `i_op->symlink` | target 是字面字符串 |
| `readlink` | `<path>` | `i_op->readlink` | `TMPFS_TEST_DATA <hex>` |
| `getdents` | `<fd> [count]` | `i_op->getdents` | `TMPFS_TEST_DIRENT ...` |
| `chdir` | `<path>` | `vfs_chdir` | 改 `ctx.cwd` |
| `getcwd` | `[size]` | `vfs_getcwd` | `TMPFS_TEST_DATA <hex>`（去结尾 NUL）+ `_VAL <含 NUL 长度>` |
| `stat` | `<path>` | `vfs_stat` | **0.2.0.x 再补**（newfstatat）；0.2.0 用 `fstat` |
| `truncate` | `<path> <size>` | `i_op->truncate` | 跟随最终符号链接 |
| `fallocate` | `<path> <mode> <off> <len>` | `i_op->fallocate` | mode 数值 |
| `statfs` | `[path]` | `super_ops->statfs` | 默认 `/` |
| `mknod` | `<path> <mode> <rdev>` | `i_op->mknod` | 0.2.0 空桩；打开设备 `-ENODEV` |
| `ioctl` | `<fd>` | `vfs_ioctl` | 0.2.0 恒 `-ENOTTY` |
| `mount` | `<path> <max_pages> <max_inodes>` | `vfs_mount_tmpfs` | 根 `/` 或子挂载；参数必传 |
| `umount` | `<path>` | `vfs_umount` | 子挂载 |

### 5.4 辅助命令（不做大而全 selftest）

| 命令 | 作用 |
|---|---|
| `prune` | 调 `dcache_prune_all()`，用于验证「丢掉未引用 dentry 后目录内容不变」 |
| `leakcheck` | 打印**相对最近一次根 `mount` 之前基线**的 dcache/inode 增量 + `nr_open`；`reset` 后增量应为 0（全局原值另打 `TMPFS_TEST_GLOBAL`） |

- **不做 `selftest` 大序列**：kshell 有单次输入/输出上限，把整张矩阵塞进一条命令
  既容易撞上限，也难定位失败。完整矩阵由 SPDB 逐条驱动（§6）。
- 需要「一条命令冒烟」时，只做极小的 `smoke`（mount / + 一个 open/write/read/close），
  不把它当 0.2.0 验收主路径。
- `prune` 需要已挂根；`leakcheck` 不要求已挂根（没有基线时退回全局计数）。
  **0.2.0.1 起**：`kshell_view` 的根 inode/dentry 常驻全局表，因此泄漏判据必须
  用「相对基线增量」，不能用全局绝对值；基线在每次根 `mount` 之前取快照，
  `reset` 不洗掉它（post-reset leakcheck 要靠它判一进一出是否回基线）。

### 5.5 flags / mode 约定（测试专用）

- flags 直接使用 `abi/usercall_abi.h` 的 `O_*` 数值：
  - `O_RDONLY=0`、`O_WRONLY=1`、`O_RDWR=2`、`O_CREAT=0x40`、`O_EXCL=0x80`、
    `O_TRUNC=0x200`、`O_APPEND=0x400`、`O_DIRECTORY=0x10000`、
    `O_NOFOLLOW=0x20000`、`O_CLOEXEC=0x80000`。
  - 若本轮数值未冻结，以 `usercall_abi.h` 最终值为准，本文不复制第二份。
- mode：八进制（如 `0755`）；`mknod` 的 `rdev` 用 `new_encode_dev` 数值。
- whence：`0=SEEK_SET`、`1=SEEK_CUR`、`2=SEEK_END`。
- fallocate mode：`0`、`1=KEEP_SIZE`、`3=PUNCH_HOLE|KEEP_SIZE`（PUNCH 必须带 KEEP_SIZE）。

### 5.6 输出约定（SPDB 机器可解析）

`tmpfs_test` 的输出是 **SPDB runner 的接口**，不能靠「人眼看着像成功」。约定：

| 场景 | 输出行（BODY 内） | 退出码 |
|---|---|---|
| 操作成功、无返回值 | `TMPFS_TEST_OK` | 0 |
| `open` 成功 | `TMPFS_TEST_FD <n>` | 0 |
| `write` 成功 | `TMPFS_TEST_VAL <bytes>` | 0 |
| `lseek/read` 返回数值 | `TMPFS_TEST_VAL <n>` | 0 |
| 读到的字节（机器用） | `TMPFS_TEST_DATA <hex>` | 0 |
| `readlink/getcwd` 的字符串 | `TMPFS_TEST_DATA <hex>` | 0 |
| 目录项 | `TMPFS_TEST_DIRENT <hexname> <ino> <off> <type>` | 0 |
| `fstat/statfs` | `TMPFS_TEST_STAT <key=value ...>` | 0 |
| 泄漏判据（增量） | `TMPFS_TEST_LEAK dcache=<n> inodes=<n> nr_open=<n>` | 0 |
| 全局计数（参考，不断言） | `TMPFS_TEST_GLOBAL dcache=<n> inodes=<n> base_dcache=<n> base_inodes=<n>` | 0 |
| 预期内的 syscall 错误 | `TMPFS_TEST_ERR <errno>` | 0 |
| 命令本身参数错误 / 内部错误 | `TMPFS_TEST_HARNESS_ERR <code> <msg>` | 非 0 |

纪律：

1. **操作成功/失败由 marker 表达，不用退出码区分**：`TMPFS_TEST_ERR 2` 仍是
   退出码 0，这样负向测试（ENOENT/EISDIR/ENOTEMPTY）也能用 SPDB 正常发下一条。
   只有「命令没跑起来 / 参数写错 / 内部异常」才 `TMPFS_TEST_HARNESS_ERR` + 非 0。
   `errno` 用**正数 Linux 编号**（2=ENOENT、21=EISDIR），不是 `-errno`。
2. marker 必须是**单行纯 ASCII**；前面可以有 `#` 注释行，runner 只抓 marker。
3. `read`/`readhex` 用 `TMPFS_TEST_DATA <hex>`，避免 SPDB 对正文的 `\n`/`\t` 转义
   干扰解析；人看的文本可另打一行 `# text=...`，runner 忽略。
4. `getdents` 每条目录项一行 `TMPFS_TEST_DIRENT <hexname> <ino> <off> <type>`，
   名称用 hex（不含 NUL），避免空格/不可打印字符；整轮结束打
   `TMPFS_TEST_VAL <bytes>`。SPDB runner 按出现顺序拼成
   `namehex:ino:off:type;...` 存进 `dirent` 变量，`-> var` 主值优先级为
   `dirent > data > fd > val`。
5. `fstat/statfs` 用 `key=value` 单行，键固定（`ino`/`mode`/`nlink`/`size`/
   `blocks`/`bfree`/...），方便 runner 断言。
6. 输出总量控制在几 KiB；大文件读用短读 + 多次 `TMPFS_TEST_DATA`，每条 ≤ 1 KiB。
7. 不允许 panic；预期错误一律 `TMPFS_TEST_ERR`，让 SPDB 会话继续。

---

## 6. SPDB 测试驱动（命令间数据依赖）

### 6.1 为什么必须用 SPDB

`tmpfs_test` 的 fd 是**命令上下文里的状态**：`open` 返回 fd，下一条 `read/write/close`
必须用同一个 fd。这不是「一串互不相关的命令」，而是有数据依赖的序列。

- kshell 的 **SCRIPT 前端**是顺序脚本，不能把上一条命令的输出替换进下一条参数；
  它只适合极小 `smoke`，不适合逐个 `open → write → read → close`。
- **SPDB** 的 `spdb-run` 一次发一条 kshell 命令，严格串行，SUT 会话在两次
  `spdb-run` 之间保持；host 侧 runner 可以解析上一条的 `TMPFS_TEST_FD <n>`，
  把 `<n>` 拼进下一条命令。

所以 0.2.0 的 `tmpfs_test` 交互测试以 **SPDB 为主驱动**；SCRIPT 只保留
「mount / + 一个 open/write/read/close」这种极小 `smoke`，不跑完整矩阵。

### 6.2 会话模型

```
spdbd（链路守护） ↔ SUT kshell ↔ tmpfs_test 持久上下文

spdb-run --strict "tmpfs_test mount / 1024 256"
  → TMPFS_TEST_OK
spdb-run --strict "tmpfs_test open /a/f 0x241 0644"
  → TMPFS_TEST_FD 3
spdb-run --strict "tmpfs_test writehex 3 68656c6c6f"
  → TMPFS_TEST_VAL 5
spdb-run --strict "tmpfs_test lseek 3 0 0"
  → TMPFS_TEST_VAL 0
spdb-run --strict "tmpfs_test readhex 3 5"
  → TMPFS_TEST_DATA 68656c6c6f
spdb-run --strict "tmpfs_test close 3"
  → TMPFS_TEST_OK
```

- `spdb-run` stdout 是四列 Tab：`LEVEL SEQ WALL BODY`；runner 只解析 `BODY`。
- `spdb-run` 退出码 0 = kshell 命令执行完成；`tmpfs_test` 的**预期 syscall 错误**
  仍是 `TMPFS_TEST_ERR <errno>` + 退出码 0（见 §5.6），这样负向测试也能继续。
- `spdb-run` 退出码 6（缺口/截断）、7（SUT 复位）、3（链路/daemon）等 = 测试中止，
  runner 必须报错，不能当成 `TMPFS_TEST_ERR`。
- 推荐参数：`--strict`（缺口/截断直接失败）；需要取证时加 `--save FILE`。
- `spdb-tail` 只读旁路观察，不参与执行/confirm；CI 可另起一个 tail 落日志。

链路前置（详见 `dev_tools/spdb/README.md`）：

- QEMU `-netdev socket`：不需要 root，CI 首选；
- 真网卡 / tap：`spdbd` 需要 `CAP_NET_RAW`（tap 还需 `CAP_NET_ADMIN`）；
- 实机 tester 网卡 MTU ≥ 9000，否则大 log 帧会被丢；
- 多实例用 `SPDB_SOCKET` 区分 socket。

### 6.3 Host 侧 runner

建议单独一个 CI 编排脚本（不是 SPDB 协议本体）：

```
dev_tools/kshell-ci/tmpfs_test_spdb.py     # 建议落点；也可放 dev_tools/spdb/
  - 读取 .tmt 测试脚本
  - 逐行执行：变量替换 → spdb-run --strict "tmpfs_test ..."
  - 解析 TMPFS_TEST_* marker
  - 断言 / 失败即停 / 最后 best-effort reset
```

> 落点按 Q10：`dev_tools/kshell-ci/tmpfs_test_spdb.py`；本文只定接口，不规定必须在 SPDB 目录里。

runner 的职责：

1. 维护变量：`$fd` / `$fd1` / `$data` / `$val`；由 `-> name` 捕获 marker 结果；
2. 每行只发**一条** `tmpfs_test ...` 命令，不把多步合并进一次 `spdb-run`；
3. 解析 stdout 的 `BODY` 列，只认 `TMPFS_TEST_*` marker；
4. 遇到 `TMPFS_TEST_HARNESS_ERR`、`spdb-run` 非 0、或断言失败 → 打印命令、
   stdout、stderr、退出码，立即停；
5. 测试文件结束/失败时 best-effort 发 `tmpfs_test reset`；
6. 不在 host 侧解析「人看的文本」；marker 是唯一接口。

### 6.4 测试脚本（`.tmt`）格式

建议一个极小的行式 DSL，每行一条命令，`#` 注释：

```
# basic.tmt — 0.2.0 tmpfs 基本读写
reset
mount / 1024 256
mkdir /a 0755
open /a/f 0x241 0644 -> fd
writehex $fd 68656c6c6f
lseek $fd 0 0 -> pos
readhex $fd 5 -> data
expect data == 68656c6c6f
close $fd

# 负向：不存在的路径
expect_err 2 open /nope 0
# 目录不能 unlink
expect_err 21 unlink /a

# 改名 + 硬链接 + 符号链接
rename /a/f /a/g
link /a/g /a/h
symlink /a/g /a/l
readlink /a/l -> target
expect target == hex:2f612f67
open /a 0x10000 0 -> dfd
getdents $dfd 4096
close $dfd
reset
leakcheck
```

- `-> name`：把本行 marker 的值存入变量；`open` 存 fd，`lseek/read` 存数值/hex。
- `expect name == <value>`：断言变量；`hex:` 前缀表示十六进制字节串。
- `expect_err <errno>`：**作用于下一行命令**，要求它输出 `TMPFS_TEST_ERR <errno>`。
- `expect_ok`：作用于下一行，要求 `TMPFS_TEST_OK`。
- 以 `expect_*` 开头的行是 **runner 指令**，不发给 SUT；其余行才变成
  `spdb-run "tmpfs_test ..."`。
- 路径不能含空格；数据用 hex；kshell 不做引号/转义（见 `dev_tools/spdb/README.md` §5）。
- 每行一条 `spdb-run`；不允许 `&&`、管道、shell 展开；变量只由 runner 替换。

### 6.5 最小 shell 示例（不写 runner 也能手测）

```sh
set -e

spdb-run --strict "tmpfs_test mount / 1024 256"

out=$(spdb-run --strict "tmpfs_test open /a/f 0x241 0644")
fd=$(printf '%s\n' "$out" \
     | awk -F'\t' '$4 ~ /^TMPFS_TEST_FD / {print $4}' \
     | awk '{print $2}')
test -n "$fd"

spdb-run --strict "tmpfs_test writehex $fd 68656c6c6f"
spdb-run --strict "tmpfs_test lseek $fd 0 0"
spdb-run --strict "tmpfs_test readhex $fd 5"
spdb-run --strict "tmpfs_test close $fd"
spdb-run --strict "tmpfs_test reset"
```

- `awk -F'\t'` 是因为 `spdb-run` 输出严格四列 Tab。
- `set -e` 能抓 `spdb-run` 的链路/复位/缺口退出码；但**预期 syscall 错误**
  不会让 `spdb-run` 非 0，必须由 runner 看 `TMPFS_TEST_ERR`。
- 这个示例只适合两三条命令的手测；正式测试用 §6.4 的 runner。

### 6.6 失败、复位与清理

| 事件 | 表现 | runner 动作 |
|---|---|---|
| 预期 syscall 错误 | `TMPFS_TEST_ERR <errno>`，`spdb-run` 退出 0 | 按 `expect_err` 判定；不中断 |
| 命令参数/内部错误 | `TMPFS_TEST_HARNESS_ERR`，`spdb-run` 非 0 | 立即失败；打印现场 |
| 链路缺口/截断 | `spdb-run` 退出 6 | 立即失败；不能把缺失当成功 |
| SUT 复位/重启 | `spdb-run` 退出 7 | 立即失败；下一轮重新 `mount / ...` |
| daemon 不可用 | `spdb-run` 退出 3 | 立即失败；检查 `spdbd`/`SPDB_SOCKET` |
| 测试脚本结束 | — | 发 `tmpfs_test reset`；再 `leakcheck` 断言全 0 |

- 每个 `.tmt` 文件建议以 `reset` 开头、`reset` + `leakcheck` 结尾；
  `reset` 幂等，未初始化时也成功。
- 失败时不要强行 `reset` 两次；best-effort 一次即可，避免掩盖现场。
- `leakcheck` 在 `reset` 后看**相对基线增量**，应为 0；全局原值见
  `TMPFS_TEST_GLOBAL`（含 `kshell_view` 常驻根，不为 0 是正常的）。

### 6.7 为什么不用「一个大 `tmpfs_test script`」代替 SPDB

- 把整段序列塞进一次 `spdb-run` 会让失败定位退化成「这一大坨失败了」，
  SPDB 的逐条可观测性被浪费；
- host 侧变量依赖正是 SPDB 要解决的事：`open` 的 fd 必须进入下一条命令；
- **不做 `selftest` 大序列**：kshell 有单次输入/输出上限，塞进去既容易撞上限，
  也难定位失败；`prune`/`leakcheck` 作为独立小命令由 runner 调用。
- 如果将来确实需要单次批量（性能/减少往返），再加 `tmpfs_test script <file>`
  作为优化，但 marker 协议与逐条模式保持一致，不另造一套。

### 6.8 CI 形态

- `tmpfs_test` 的数据依赖测试走 **SPDB**；SCRIPT 前端不承担变量替换。
- 主文档 §8 的「CI 默认 SCRIPT」不变：那是通用回归的默认；本测试是**显式例外**，
  因为它需要 `open` 输出 → 下一条输入的交互。
- CI 建议：

```
spdbd --link qemu:127.0.0.1:12345 ... &
SPDB_SOCKET=... tmpfs_test_spdb.py scripts/kshell/tmpfs/0.2.0/basic.tmt
SPDB_SOCKET=... tmpfs_test_spdb.py scripts/kshell/tmpfs/0.2.0/rename.tmt
...
```

- 判据：runner 退出 0；所有 `expect_*` 通过；`leakcheck` 全 0；
  `spdb-run` 无 6/7；`spdb-tail` 旁路日志无 PANIC。
- 真机/VM 差异只在 `spdbd --link`，runner 与 `.tmt` 不变（三端同源）。

---

## 7. 生命周期与清理

```
首次使用（必须显式）
  → tmpfs_test mount / <max_pages> <max_inodes>
  → 若 ctx.view == nullptr: vfs_view_create
  → vfs_mount_tmpfs(view, nullptr, opts{max_pages, max_inodes})
  → cwd = root
  → initialized = true

命令执行
  → 在 ctx 上操作；fd 表持久
  → 失败不销毁 ctx；用 reset 兜底

reset
  → 遍历 files[0..255]：非空 → file_put
  → path_put(cwd)                     // 先放 cwd：它持 mnt_count，否则根 mount 卸不掉
  → 卸载 view 内所有 mount（先子后根）
  → vfs_view_put(view)
  → 清零 ctx
```

纪律：

1. `reset` 必须幂等；未初始化时调用也返回 OK。
2. `reset` 后 `nr_open == 0`，所有 `files[] == nullptr`，`view == nullptr`。
3. `reset` 顺序：先关 fd（丢 file/inode 引用）→ 放 cwd 的 path 引用 →
   卸 mount（先子后根）→ `vfs_view_put`。**cwd 必须在 umount 之前放**：
   `path_t` 持 `mnt_count`，而 `vfs_umount` 要求 `mnt_count == 1`。
4. 若 `umount` 失败，打印错误并保留 ctx；不强行释放，避免 double free。
5. 命令上下文是 POD，不能用带构造函数的全局对象；所有初始化/清理显式做。
6. `tmpfs_test` 不持有 `kshell_view` 的引用，也不修改它。

---

## 8. 它与生产 fd/handle 表的关系

| 维度 | `tmpfs_test` 测试 fd 表 | 生产 fd 表 |
|---|---|---|
| 索引 | 数组下标 0..255 | 进程 fd（小整数） |
| 到 file | 直接 `file_t*` | `fd → handle → file` |
| 生命周期 | 命令上下文 | 进程 / 线程组 |
| 上限 | 256（实验） | 64/256（待定） |
| handle | `file_t` 内部有，但测试表不用 | 必须经过 handle 表 |
| EFAULT | 不测（内核缓冲） | 用户缓冲，需测 |
| 继承/dup | 不测 | 后续补 |

结论：

- `tmpfs_test` 是**测试夹具**，不替代生产 fd 表；
- 它证明 `file_ops`、`inode_ops`、`dcache`、`tmpfs` 后端的机制；
- 生产 fd→handle 的 ABA/复用/进程退出，另用用户态测试与 0.4 多进程切片覆盖；
- 0.2.0 必须同时有 `file_t`（本命令用）和 `process->fds`（生产路径用），
  但两者不是同一个测试目标。

---

## 9. 与用户态测试的分工

`tmpfs_test` 跑在 kshell（内核上下文），因此：

- 它可以直接调用 VFS 内部 API，不需要 syscall 入口；
- 它用的是内核字符串/内核缓冲，测不到 `copy_from_user`、`EFAULT`、短读写；
- 它不经过 syscall class，测不到 SHADOW/BLOCK 的调度语义；
- 它不经过进程 fd 表，测不到 `fd→handle` 与进程退出。

因此建议：

1. **内核层**：SPDB 逐条跑的 `.tmt` 覆盖 VFS + tmpfs + dcache + view 隔离；
2. **用户层**（Q7）：**0.2.1 之后**再做 `vfstest` 用户程序，走真正的
   `openat/read/write/close/...`，覆盖 fd 表、`EFAULT`、短读写、class；
3. 两层都过，才把 0.2.0 的「syscall 面」判绿。

0.2.0 只做内核层；契约矩阵中 `EFAULT`/短读写/fd 复用的行必须显式标
「0.2.1 后用户态测试验证」，不能假绿。

---

## 10. 验收与回归

### 10.1 单命令验收

- `tmpfs_test mount / 1024 256` → `status` 显示 root mounted；
- `mkdir /a 0755` → `open /a/f 0x241 0644` 返回 `TMPFS_TEST_FD <n>`；
- `write <fd> 68656c6c6f` → `lseek <fd> 0 0` → `readhex <fd> 5` 输出
  `TMPFS_TEST_DATA 68656c6c6f`；
- `close <fd>` → `fds` 不再列出；
- `rename/link/symlink/readlink/getdents` 各一条；
- `truncate` / `fallocate` 后读回校验；
- `statfs` 计数与后端一致；
- `reset` 后 `fds` 为空、`status` 显示未初始化、`leakcheck` 全 0。

### 10.2 隔离验收

- `tmpfs_test` 私有 view 内建的文件，在 kshell_view（0.2.1）不可见；
- `tmpfs_test reset` 不影响 kshell_view 的根；
- 同一进程/命令重复 `mount /` / `reset` 无泄漏；反复 `mount /` 已挂根应 `-EBUSY`；
- `tmpfs_test` 内 `mount <path> ...` 子 tmpfs 后，`umount` 前后目录内容按预期变化；
- `dcache_prune_all()` 后 `getdents/stat/open` 结果不变（证明 dcache 是缓存）。

### 10.3 CI 形态

- **数据依赖测试（主路径）**：用 SPDB runner 逐条跑 `.tmt`（见 §6）；
  `open` 的 fd 由 host 解析后传给下一条 `write/read/close`。
- **无依赖冒烟**：kshell SCRIPT 只跑最小 `smoke`（不跑 `selftest` 大序列）：
  ```
  tmpfs_test mount / 1024 256
  tmpfs_test mkdir /a 0755
  tmpfs_test open /a/f 0x241 0644
  tmpfs_test reset
  tmpfs_test leakcheck
  ```
  判据：命令不返回 `TMPFS_TEST_HARNESS_ERR`；`reset` 后 `leakcheck` 全 0。
- 两者不互斥：SPDB 负责完整矩阵与负向测试；SCRIPT 只保证「基本链路能跑」。
- SPDB 侧判据：runner 退出 0、所有 `expect_*` 通过、`leakcheck` 全 0、
  `spdb-run` 无 6/7、旁路日志无 PANIC。
- 与 `dev_tools/kshell-ci/run-script.sh` 的 `##SCRIPT_DONE##` 对接的只是
  「最小 smoke」这一层；完整矩阵以 SPDB runner 为准。

---

## 11. 已拍板（2026-12-13）

| # | 问题 | 决定 | 落地影响 |
|---|---|---|---|
| Q1 | 命令名 `tmpfs_test` 还是 `tpmfs_test`？ | **`tmpfs_test`** | 仓库统一 `tpmfs=tmpfs`，但标准拼写是 tmpfs |
| Q2 | 测试 fd 表（`files[256]`）与 view/cwd 是否跨 `spdb-run` 持久？ | **持久**；与私有 view **同生共死**；所有命令共用这 256 个句柄 | `file_t` 不知道自己的 fd；fd 是数组下标，表不留则下一条 `read 3` 找不到 file |
| Q3 | `file_t*[256]` 还是 `file_t[256]` 对象数组？ | **指针数组** | VFS open 返回 `file_t*`；对象数组需要 open-into 接口与 placement new |
| Q4 | 上限 256 是否固定？ | **固定 256**，实验应急；不够用静态宏扩容，不做动态 fd 表 | 测试命令不追求生产级弹性 |
| Q5 | 文本/二进制参数语法 | **`write` 字面文本 + `writehex`** | 不依赖引号 parser；二进制可测 |
| Q6 | 是否做 `selftest` 批处理？ | **不做大而全 `selftest`**；kshell 有单次输入/输出上限 | 完整矩阵由 SPDB 逐条跑；最多保留极小 `smoke` |
| Q7 | 是否顺带 `uexec` 用户测试？ | **0.2.1 之后再做** | 0.2.0 先冻结内核层；`EFAULT`/短读写/fd→handle 后补 |
| Q8 | 是否允许 `mount/umount` 子命令？ | **必须做**；私有 view 的 `/` **必须显式 mount**，不自动挂载 | 根挂载要传 `max_pages/max_inodes`；`..`/getcwd 跨挂载可测 |
| Q9 | 输出是否要机器可解析？ | **统一 `TMPFS_TEST_*` marker** + 预期错误退出 0 | SPDB runner 解析；负向测试可继续 |
| Q10 | host runner 落点 | **`dev_tools/kshell-ci/tmpfs_test_spdb.py`**（CI 编排），不放进 SPDB 协议本体 | SPDB 是传输/会话；测试编排属于 kshell-ci |
| Q11 | `.tmt` DSL 是否独立 | **独立但极简**，不做通用 DSL | 避免把测试 DSL 做成第二套契约；够表达 `$fd`/`expect` 即可 |

---

## 12. 对稳定性台账的增补建议（待审核后同步）

以下行建议加入 `vfs_stability_ledger_draft.md`；本文不直接改台账：

| 条目 | 档 | 判断依据 | 复核触发 |
|---|---|---|---|
| `tmpfs_test` 持久 POD 上下文 | 实验 | 测试夹具，非契约 | 0.2.0 验收后决定是否保留 |
| `file_t*[256]` 测试 fd 表（下标即 fd） | 实验 | 绕过 handle 表，只测 VFS/file_ops | 生产 fd→handle 测试落地时 |
| `writehex/readhex` 参数语法 | 实验 | 测试便利，非 ABI | 有更好参数 parser 时 |
| `TMPFS_TEST_*` marker 协议 | 实验 | 测试夹具与 SPDB runner 的接口，非 VFS 契约 | runner 稳定 / 0.2.1 |
| `.tmt` 行式 DSL + host runner | 实验 | 命令间 fd 依赖的最小编排 | 通用 kshell 测试框架出现时 |

---

## 13. 参考

- `Docs/vfs/vfs_0_2_draft.md`（0.2 切片 / 契约矩阵 / 验收）
- `Docs/vfs/vfs_0_2_0_tmpfs_struct_draft.md`
  （`vfs_view_t` / `file_t` / `inode_ops` / dentry 状态机）
- `Docs/vfs/vfs_stability_ledger_draft.md`
- `Docs/kshell_v2/SCRIPT_FRONTEND_DRAFT.md`（kshell 脚本/CI 形态）
- `Docs/kshell_v2/SPDB_TESTER_TOOLSET_DRAFT.md`（SpDB tester 侧工具集设计）
- `dev_tools/spdb/README.md`（`spdbd` / `spdb-run` / `spdb-tail` 用法、退出码、TSV 输出）
- `dev_tools/kshell-ci/run-script.sh`（最小 smoke 入口；完整矩阵走 SPDB）
- `src/include/Scheduler/process.h`（生产 fd 表落点）
- `src/include/abi/usercall_abi.h`（`O_*` / errno 常量）
