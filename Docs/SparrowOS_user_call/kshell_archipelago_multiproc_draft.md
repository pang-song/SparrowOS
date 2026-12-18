# kshell 群岛式多进程（进程容器命令）设计草案

> 最新版 — 2026-12-18（**draft，非契约**；覆盖式更新，决策上下文在 git log）
>
> 关联：
> - `Docs/SparrowOS_user_call/user_process_exit_reap_draft.md`（收尸职责：v0.0.0 收尸者 = kshell）
> - `Docs/SparrowOS_user_call/uabi_versioning_draft.md` §4.3（初始栈形状冻结，待拍板项）
> - `Docs/SparrowOS_user_call/initial_stack_auxv_study_draft.md`（Linux auxv 全表与栈布局研究）
> - `Docs/SparrowOS_user_call/futex_0_1_draft.md`（FUTEX_SHARED 将来项）
> - `Docs/SparrowOS_user_call/user_elf_abi_v0.0.0_draft.md`（入口状态：当前不压 argc/argv）
> - `src/include/user/process_create.h`（creat_user_process → 由 creat_user_process_exec 替代：创建不等待不回收）
> - `src/user/uexec.cpp`（被本方案拆分退役的旧后端）

---

## 0. 术语：群岛式，不是孤岛式（2026-12-18 设计方纠正）

原措辞「孤岛式多进程」**不成立**，两条事实把它推翻：

1. **所有进程共享同一个 kshell view**：进程创建时从 `vfs_kshell_view_acquire()`
   取引用，拿到的是同一个 view、同一个 tmpfs 根——同一命名空间，不是各霸一岛。
2. **tmpfs 支持 file-backed `mmap(MAP_SHARED)`**（0.2.2 已落地）：两个进程映射
   同一个文件 = 落在同一批物理页上，`write(fd)` 与映射写互相可见——**跨进程共享
   内存今天就通**。

### 群岛式多进程的定义

| 要素 | 含义 |
|---|---|
| **岛** | 每个进程一座岛：独立 AddressSpace、独立 PCB；**没有 fork/clone/execve**（0.4 才有），自己造不出新岛 |
| **门生** | 进程间**平级**：全部是 kshell 的「天子门生」，无父子 / 上下级关系；kshell 是唯一的创建者与收尸者（`user_process_exit_reap_draft` §6），不存在进程间 reparent / wait4 |
| **海** | 岛间连通层 = 共享 view / tmpfs / 物理内存：共享内存桥**已通**（MAP_SHARED） |
| **桥** | 跨岛 futex 同步**未通**：futex 键 = `(AddressSpace*, uaddr)`（`futex.cpp:6`），两座岛同 VA 不同键，`futex_wake` 唤不到对岛；`FUTEX_SHARED`（键换「物理页 + 页内偏移」）是 `futex_0_1_draft.md` 登记的将来项。**本轮不把跨进程 futex 当可用依赖。** |

### kshell 的角色

kshell = 群岛的管理者：唯一有权「造岛」（`run`）与「收岛」（`wait`）的一方。
进程自己没有任何创建 / 收尸能力——这不是限制，是 0.2 的既有现实（UABI 里没有
这些调用），本方案只是把 kshell 侧的管理面从「一次一岛、全程陪跑」升级为
「多岛并发、按需收岛」。

---

## 1. 定位与边界

- **kshell 管理面 + 内核内部底座**：新增 kshell 进程管理命令集替换 `uexec`；
  内核侧新增 PCB 进程登记树（侵入式红黑树）、`proc_flags`（天子门生标记）与
  面向用户进程的 kill 请求路径——均属内核内部机制。
- **不动 UABI 调用号 / class / errno**；不占版本号（宪法 §9：内部里程碑不动版本号）。
- **与 0.4 的关系**：0.4 的 `clone/execve/wait4/pipe2` 是**进程间**的关系原语
  （父子、管道、跨进程收尸）；本方案是 **kshell 对进程**的管理者原语。两者不同层，
  互不阻塞，0.4 落地后 `wait4` 与 kshell `wait` 并存（收尸函数同一套
  `release_user_process`）。

---

## 2. 拍板决定（2026-12-18，D1–D4 初始四项 + D5/D6 追加两项）

| # | 决定 | 内容 |
|---|---|---|
| D1 | **stdio 每进程独立文件** | 输出文件从全局 `/stdout.txt` 改为 per-tag 文件；`user_process_creating_package` 加 stdio tag 字段（接口签名已拍板）。否决项：每进程独立 view 根（命名空间隔离，改动大）、暂不隔离单进程串行（多进程名存实亡） |
| D2 | **落地 Linux 初始栈契约（args + envp + auxv）** | `run <path> <args...>` 的 args 与 **kshell 提供的环境变量**一起压栈，并按 Linux x86_64 初始栈契约落齐 `argc/argv/envp/auxv`（auxv 不再只有 `AT_NULL`）。用新的 `creat_user_process_exec` **完全替代** `creat_user_process`（§6.4）。环境变量来自 initramfs 打包的初始文件 + kshell 可读写环境表（§6.3）。否决项：v1 不收 args、args 走临时文件旁路、auxv 只留 `AT_NULL`、保留旧 `creat_user_process` wrapper |
| D3 | **wait = 观察 + 收尸 + dump 一体** | wait4 式闭环：等到死 → 打证据 → dump stdio → release。否决项：观察与收尸分离（另加 reap/logs 两条命令） |
| D4 | **uexec 直接删，同批改工具文档** | 一个系列内删命令 + 改 `verify_bdev_audit.py` + 删失效的 `uexec_assert.py` + 更新引用。否决项：保留为 run+wait 的同步包装过渡 |
| D5 | **不搞 kshell 容器表，改用进程登记树** | kshell 侧不维护静态 slot 表；`process` 内嵌 `Ktemplats::RBIntrusiveNode`，全局登记树按**主线程 tid**（`process::pid`）排序。kshell 的 `procs`/`wait`/`logs`/`kill` 通过这棵树找 PCB；无槽位上限、无槽位复用、无 kshell 侧状态镜像（§4）。 |
| D6 | **kshell 天子门生 flags + kill 权威** | `process::proc_flags` 标记 `PROC_FLAG_KSH_SPAWNED`；只有 kshell 创生且带此 flag 的岛允许 kshell `kill`。kshell 有权强制停止、回收其资源；但 kill 只发「停止请求」，victim 在安全点自裁，资源仍须经正常离核握手 + 引用计数释放（§7.1），**禁止**强行拆掉仍持有共享资源/自旋锁的任务。 |

---

## 3. 命令集

| 命令 | 风险 | 语义 |
|---|---|---|
| `run <path> [args...] [--mt_cpu_mask 0x<hex>]` | WARNING | 异步造岛：装载 + 入队，**立即返回** `RUN tid=.. path=..`；不等待、不收尸。路径为 view 内绝对路径（`/...`，≤255）；创建期给进程打 `PROC_FLAG_KSH_SPAWNED`；`--mt_cpu_mask` 从 uexec 原样继承（前后位置都接受、只能出现一次、hex 必须 0x 前缀、0 = 不限制） |
| `wait <tid> <max_us>` | SAFE | 收岛：等 tid 死亡，**max_us 必填、无默认值、必须忠实填写**；`0` = nop（不睡，只查一次状态）。死了 → 证据打印 + dump stdio + 收尸（D3）；超时 → `WAIT timeout tid=.. after_us=..` 返回失败，**可反复 wait**。tid 可以是用户进程 leader、用户线程、内核线程（`zombie_observe` 三者通吃） |
| `procs` | SAFE | 天子门生视角：按主线程 tid 中序遍历进程登记树，只列带 `PROC_FLAG_KSH_SPAWNED` 的岛——`tid / path / state / exit / elapsed`。区别于 `ps`（全 task_pool 快照，含内核线程与他人任务） |
| `logs <tid>` | SAFE | 按需 dump 该岛的 stdout/stderr；**运行中也能读**（D1 文件独立后才安全）；tag 由 tid 决定，见 §5 |
| `kill <tid>` | WARNING | kshell 的强制停止权（**异步只发请求**，不自带 max_us/收尸）：要求登记树中存在且带 `PROC_FLAG_KSH_SPAWNED`；置 kill pending → 唤醒阻塞者 + 定向 resched IPI → 由 victim 在安全点走组终止自裁。**不直接拆 PCB/资源**，实际回收仍由 `wait` 的离核握手 + `release_user_process` 完成（§7.1） |
| `env` / `env <KEY>` | SAFE | 读出当前会话环境表：`env` 列全部 `KEY=VALUE`，`env <KEY>` 读单条（§6.3） |
| `setenv <KEY=VALUE>` | SAFE | 环境表 CRUD：不存在则新增、已存在则更新；超 32 条 / 单条 >256 B 拒绝 |
| `unsetenv <KEY>` | SAFE | 环境表 CRUD：按精确 key 删除；不存在报错 |
| ~~`uexec`~~ | — | 退役（D4） |

**明确不做（本轮）**：

- `kill` 任意内核线程 / 非天子门生进程——权限只覆盖带 `PROC_FLAG_KSH_SPAWNED` 的用户进程；
- 在 victim 仍占据 CPU / 仍持有共享锁时强行释放其资源（见 §7.1）；
- 进程间父子 / reparent / wait4——0.4；
- 跨进程 futex（FUTEX_SHARED）——futex 将来项；
- 每进程独立 view 根（命名空间隔离）——D1 已否决；
- 容器持久化 / 落盘。

---

## 4. 进程登记树（替代容器表，D5）

kshell 不再维护静态 slot 表；**所有用户进程登记在一棵全局侵入式红黑树**里，
键 = `process::pid`（= leader / 主线程 tid；tid 单调分配不复用）。

### 4.1 PCB 新增字段

```cpp
struct process {
    // ...
    Ktemplats::RBIntrusiveNode reg_node{};  // 登记树钩子（零分配，内嵌 PCB）
    uint32_t proc_flags = 0;                // bit0 = PROC_FLAG_KSH_SPAWNED
    char*    path = nullptr;                // 深拷贝的 view 内绝对路径（procs 展示）
    uint64_t launch_us = 0;                 // 创建时刻（procs elapsed）
};
```

- 钩子/比较器按 `Ktemplats::RBTreeIntrusive<process, proc_reg_hooks, proc_reg_cmp>`
  实现（先例：`ktime` 的 `timer_node`、`tmpfs_dirent_t` 目录树）；`owner()`
  用 `offsetof(process, reg_node)`，比较只读 `pid`。
- `path` / `proc_flags` / `pid` 一旦插入登记树即只读；`state` / `exit` 仍从
  PCB 权威字段读取（`zombie` / `exit_status` / `termination`），kshell 不留镜像。
- 创建：进程对象构造完成、`p->pid` 已分配后（`task::basic_constructor` 之后）
  插入登记树，**先于 `launch_process`**；插入失败/launch 失败由
  `process_release_resources` 回滚（`erase_node` 幂等）。
- 收尸：`process_release_resources` 在释放 PCB 之前从登记树摘除；此后该 tid
  不再可查（`wait` 重查按 `TID_NOT_FOUND`，不再保留 REAPED 历史）。
- 锁：新增全局 `process_registry_lock`（短临界区保护树本身；查找只在该锁内
  完成或用快照拷贝字段，禁止锁外长期持 `process*`）；锁序/登记表在落地 commit
  内同步 `Docs/LockDiscipline.md`（宪法 §3.3）。kshell 管理命令本身仍然串行。
- **无槽位上限**：`CONTAINER_FULL` / 槽位复用 / `O_TRUNC` 上一任输出等概念
  一并删除；自然上限就是内存/tmpfs/PCB。没人 wait 的僵尸仍在登记树中由
  `procs` 显形。

---

## 5. D1：stdio 每进程独立文件（随 D5 去掉 slot）

- **文件名**：`/stdout.<tid>.txt`、`/stderr.<tid>.txt`（view 根下），tag 改为
  **主线程 tid**。`/stdin.txt` **全部共享**且暂时是**空文件空桩**：只读、每次
  open 得到独立 `file_t`（独立 `f_pos`），多进程读同一 inode 无冲突；本轮不接
  真实输入源。
- **接口调整（D5 的直接后果）**：不再由 kshell 预分配 `stdio_slot`；
  `user_process_creating_package` 不引入 kshell 槽位，改带 `proc_flags`
  （kshell 置 `PROC_FLAG_KSH_SPAWNED`）。`tid` 天然唯一且单调，无槽位复用、
  无 `CONTAINER_FULL`。
- **构造顺序**：把 `task::basic_constructor` 提前到 `install_stdio_fds` 之前
  （或拆出「先建 leader 拿 tid → 装 fd → 其他对象」），使 stdio 路径能带 tid。
  失败回滚仍归 `process_release_resources`：leader 已在 `p->threads` 链上，
  会随统一 teardown 摘除/释放；原先「构建期 task 瞬时可见」的已知债不变。
- **创建方式**：per-tid 文件不存在 → `install_stdio_fds` 带 `O_CREAT|O_TRUNC`
  打开（tmpfs `open` 支持，见 `tmpfs_test` 用例 `0x242`）；view init 期建的
  全局模板文件语义相应收缩（施工时定：保留 `/stdin.txt` 初始化即可）。
- **历史与清理**：tid 不复用，因此 `/stdout.<tid>.txt` 不会被下一任进程覆盖；
  reaped 后 `logs <tid>` 可直接按 tid 拼路径读取历史。**`wait` / `kill` 默认不
  unlink VFS inode**（保留日志）；将来需要删除输出日志时另加参数控制。群岛完成后
  再在 kshell 上做 VFS 经典命令（mkdir/rmdir/touch/rm/cat/grep/sed 等），本轮不做。
- **输出通道不变**：dump 仍走 `dump_std_file`（行缓冲按记录切分的既有纪律），
  只是路径带 tid。

---

## 6. D2：Linux 初始栈契约（argc/argv + envp + auxv）

> **2026-12-18 设计方扩围**：D2 不再只铺 argv / `AT_NULL`，而是细化到 Linux x86_64
> 初始栈契约：栈上同时铺 args 与环境变量，auxv 落齐 Linux 词表（覆盖
> `uabi_versioning_draft` §4.3 的「本轮词表只有 AT_NULL」暂定口径）。环境变量数据源
> 由 kshell 提供；现有 `creat_user_process` 不能胜任，需新增进程主线程创建接口（§6.4）。

### 6.1 栈形状（Linux x86_64 ABI，完整研究见 `initial_stack_auxv_study_draft.md`）

```
高地址（栈 VMA 顶端）
  字符串区：argv[0..] / envp[0..] / AT_EXECFN / AT_PLATFORM 指向的 NUL 结尾串
  AT_RANDOM 16 字节副本（16 字节对齐）
  auxv[]：{u64 a_type, u64 a_val} ... {AT_NULL, 0}
  envp[envc] + NULL(8B)
  argv[argc] + NULL(8B)
  低地址：[rsp] = argc(8B)            ← rsp 16 字节对齐
```

三条不变量：字符串在指针块上方；`argc` 是最低的那个字（`rsp` 指向它）；
`auxv` 在 `envp` 的 NULL 之后，以 `{AT_NULL, 0}` 结尾。指针均为用户栈绝对地址。

### 6.2 auxv 词表（按 Linux 契约落齐）

| type | 值 / 来源 |
|---|---|
| `AT_PHDR` (3) | 程序头表运行时地址：按 Linux 公式由 `e_phoff` 与覆盖它的 `PT_LOAD` 换算；无覆盖段为 0 |
| `AT_PHENT` (4) | `sizeof(Elf64_Phdr)` = 56 |
| `AT_PHNUM` (5) | `e_phnum` |
| `AT_PAGESZ` (6) | 4096 |
| `AT_ENTRY` (9) | `e_entry` |
| `AT_UID/EUID/GID/EGID` (11–14) | 0（当前无 creds；将来接 creds 再取真实值） |
| `AT_SECURE` (23) | 0 |
| `AT_RANDOM` (25) | 栈上 16 字节随机副本的地址（熵源：RDRAND/TSC 混合，同 `initial_stack_auxv_study_draft` §13-2 方案） |
| `AT_EXECFN` (31) | 栈上 path 串副本的地址（可复用 `argv[0]` 若同串） |
| `AT_BASE` (7) | 0（静态 ET_EXEC 无解释器） |
| `AT_FLAGS` (8) | 0 |
| `AT_HWCAP` (16) / `AT_HWCAP2` (26) | 0（先给基线，避免与 boot 探测不一致） |
| `AT_CLKTCK` (17) | 100 |
| `AT_PLATFORM` (15) | 栈上 `"x86_64"` 串的地址 |
| `AT_NULL` (0) | `{0, 0}` 结束项 |

明确省略：`AT_EXECFD`、`AT_NOTELF`、`AT_SYSINFO_EHDR`（无 vDSO）、`AT_MINSIGSTKSZ`
（无信号投递）。`AT_PHDR` 依赖 ELF 装载元数据：`elf_image` 必须额外保留
`e_phoff / e_phentsize / e_phnum`（当前只存 `entry/segs/nload`）。

### 6.3 环境变量：initramfs 种子 + kshell 可读写会话环境表

**数据流**：`initramfs.img` 打包初始环境文件 → kshell 启动时经 VFS 读入并建
**会话环境表**（可读写）→ `env`/`setenv`/`unsetenv` CRUD 只改这张表 → 每次
`run` **现场烹饪**：把当下表快照成 `envp/envc` 传给创建接口 → 内核复制到子进程
用户栈（快照隔离：之后改环境不影响已启动进程）。

- **初始种子**：`initramfs.img` 中打包一份纯文本环境文件（建议路径
  `/etc/environment`，每行 `KEY=VALUE`，空行/`#` 注释忽略；路径与默认内容施工前
  确认）。kshell 会话初始化阶段在 initramfs 溶解、kshell_view 根可用之后，经
  VFS 读该文件逐行解析；缺失/解析失败按空环境启动并打 WARNING，不阻塞 kshell。
- **数据结构**：kshell 会话内固定容量表（建议 32 条，与 envp 上限一致；每条
  `KEY=VALUE` ≤ 256 B，NUL 结尾，保留插入顺序）。无动态持久化、不回写
  initramfs（只作开机种子，重启恢复默认）。
- **CRUD 命令**（kshell，全部同步、单会话线程无锁）：
  - 读：`env` 列全部；`env <KEY>` 取单条；
  - 增/改：`setenv <KEY=VALUE>`（key 非空、不含 `=`；已存在则替换）；
  - 删：`unsetenv <KEY>`。
  - 超容量 / 单条超长 / 格式非法拒绝；`run` 时若表超过 envp 上限也拒绝。
- **现场烹饪（spawn 时快照）**：`run` 从当前表生成连续 `envp` 指针数组（借用，
  仅在该次创建调用期间有效）；内核创建接口在 launch 前把全部字符串拷进用户栈。
  进程运行期不再读 kshell 表，也不共享该表内存。`envp` 为空仍写 8 B NULL。
- **内核边界**：内核只把 envp 当不透明字符串数组：不解析 `KEY=VALUE`、不读
  kshell 全局；不依赖 kshell。
- **argv 语义（Linux 惯例）**：`run <path> <args...>` 时 kshell 组装的 argv 为
  `argv[0] = path`，后续依次为 `<args...>`；无显式 args 时 `argc = 1,
  argv[0] = path`。`path` 同时作为 `AT_EXECFN` 串来源。
- **上限（已拍板）**：argv ≤ 16 条、envp ≤ 32 条、单串 ≤ 256 B（含 NUL），
  argv 与 envp 共享总字节预算 ≤ 16 KiB（栈顶预置 ≤ 4–5 页）；超限在分配/写入
  用户栈页前拒绝（`ENOMEM`/`EINVAL`），不得写穿 8 MiB 栈 VMA。

### 6.4 新函数：带初始栈的进程主线程创建接口

现有 `creat_user_process` 不够胜任的原因：

1. `user_process_creating_package` 没有 `argv/envp`（也没有 D5/D6 的
   `proc_flags`、登记树插入）；
2. `process_map_stack` 只建 8 MiB 栈 VMA + 懒分配宿主，不往栈上写任何字节，
   `stack_top` 只是 `vma_top - 16`；
3. `elf_image` 丢了程序头表元数据，算不出 `AT_PHDR`；
4. 初始栈内容必须在 **launch 之前**写入目标进程 AS（创建线程不在目标 CR3，
   需走 anon proxy fetch_page + `PHYACC_VA` 按页预置栈顶页，再挂 PTE），这一步
   嵌在 `creat_user_process` 内部，不能由 kshell 在外层补。

设计（`creat_user_process_exec`，替代 `creat_user_process`）：

```
[新] creat_user_process_exec(pkg_exec, kurd)
       ├─ 校验 + elf_image_load（含新增 phdr 元数据）
       ├─ create_process_objects（含 D1 tid stdio、D6 proc_flags、登记树插入）
       ├─ process_map_segments
       ├─ process_map_stack（只建 VMA/宿主，返回 vma_top）
       ├─ process_build_initial_stack(p, img, argv/envp/spec, &rsp)   ← 新阶段
       │     · 纯算术算布局 + 对齐 → 只预置栈顶 N 页 → 写入字符串/auxv/指针块
       │     · 自检 rsp%16、argc、argv/envp NULL、AT_NULL、指针均在栈内
       └─ launch_process(p, entry, rsp, ...)   ← rsp 指向 argc，而非旧 stack_top
```

- **分工**：底层阶段（`create_process_objects` / `process_map_*` / `launch_process`）
  原样复用；新函数是「进程主线程创建」的特有接口，只负责把初始栈契约接进这条链。
- **`creat_user_process` 由 `creat_user_process_exec` 完全替代并删除**（已核实
  `do_thread_spawn` 不调用 `creat_user_process`，全仓唯一调用点是 `uexec.cpp`；
  `uexec` 退役后没有保留 wrapper 的理由）。
- **原子性不变**：成功返回 tid；失败 `INVALID_TID` 且零残留——预置的栈顶页随
  anon proxy refcount 归零由 `process_release_resources` 统一回滚，绝不进入任何
  ready_queue。
- **与懒分配共存**：只预置 `[rsp, vma_top)` 覆盖的栈顶页，其余 8 MiB 保持懒分配；
  `stack_vbase/stack_pages` 语义不变。`process_build_initial_stack` 放在
  `user/process_map.cpp` 或新 `user/process_stack.cpp`（施工时定，不新开顶层目录）。
- **兼容与消费方**：手写 `_start` 不读栈的旧程序不受影响；用户态解析由验收件 /
  userland 轮子自行实现。

---

## 7. D3：`wait <tid> <max_us>` 实现口径

- **参数**：`token_count == 3` 严格校验；`max_us` 缺失 → usage + fail（「必须忠实
  填写」）；`0` = nop 不睡；上限 **10 min**（与 `sleep` 的 60 s 不对齐，长程序可
  一次等到底），超上限**拒绝而非钳位**。
- **等待方式**：**轮询**——`zombie_observe` + `kthread_sleep_hres(min(1ms, remaining))`，
  与 uexec / kill_test 同法，零新原语。提前死 → 下一个轮询点（≤1 ms）提前返回，
  `after_us` 忠实反映。
  - 不用 `kill_waiter`：它是单等待者、task 级、无超时，还要为 shell 面板新造
    「等待 + 超时」组合原语，不值。事件化唤醒留作将来优化，测量不够再做。
- **收尸分派**（拿到 `ZOMBIE_DEAD` 后）：
  - **用户进程**（`t->uctx->proc != nullptr`）：按 leader tid 从进程登记树取 PCB →
    打印证据（termination / time_bank / obs，复用 uexec 的打印 helper）→
    `release_user_process`（内部离核握手 + 拆资源 + 从登记树摘除）→ dump
    `/stdout.<tid>.txt` / `/stderr.<tid>.txt`；
  - **内核线程 / 用户线程无 PCB 路径**：`zombie_observe` 返回 `priv_ctx.rdi`；
    内核线程走 `release_kthread`（带 `TASK_STILL_ON_CPU` 有界重试，同 kill_test 口径）；
  - **已收尸 / 未知 tid**：登记树与 task_pool 都查不到 → `TID_NOT_FOUND` 报错
    （不再像容器表那样保留 REAPED 历史记录；`logs <tid>` 仍可按 tid 拼路径读
    残留的 stdio 文件）。
- **超时**：`WAIT timeout tid=.. after_us=..` + KURD fail；任务原样保留，可再 wait。
- **没人 wait 的僵尸**：不自动收（D3），登记树里仍可查，`procs` 显形。

### 7.1 `kill` 语义与安全边界（D6）

- **权限判据**：`kill <tid>` 先在进程登记树按主线程 tid 查 `process*`；不存在或
  `(proc_flags & PROC_FLAG_KSH_SPAWNED) == 0` → 拒绝（`EPERM` / `TID_NOT_FOUND`）。
  非天子门生（内核线程、未来别的创建者）一律不受 kshell 斩杀。
- **只发请求，不远程行刑**：
  1. kshell 侧把进程级 kill pending 置位（PCB 上的原子/锁保护标志，不另造表）；
  2. 遍历 `p->threads` 调既有组终止广播原语 `send_pending(..., kind=killed)`：
     置 `SIGNAL_TERMINATE` + 唤醒高精度睡眠 / `futex_wake_killed`；对 running
     线程另发定向 resched IPI（同 `request_kill` 口径）；
  3. **绝不**在别的核上直接 `set_zombie`、拆 AS/VM、释放栈或 `delete process*`。
     victim 在安全点（调度选主 / syscall 返回 / 中断返回用户 / 阻塞唤醒）
     看到 pending → 走现有 `do_group_terminate` / `user_deliver_pending` 路径
     让全组线程离核变 zombie。
- **共享数据/锁纠缠的安全边界**：岛间可共享 tmpfs 文件、`MAP_SHARED` 物理页、
  futex 等——kshell 有权停掉岛，但**不能替它释放它仍持有的内核锁**：
  - 内核自旋锁/`kmutex`/`i_rwsem` 只在 syscall/内核路径内持有，用户态不可能
    持锁；kill pending **只在安全点**生效，持有中的锁必须由原路径正常释放，
    所以不会出现「锁被强行带走、别的岛永久自旋」；
  - 共享文件 / 映射的清点靠现有引用计数（`file_t`/`inode_t`/binding 引用）：
    victim fd 关闭、VMA teardown、view put 只扣自己的引用；别的岛仍持引用时
    对象继续存活；
  - 阻塞在可打断等待（nanosleep / futex）的线程由广播唤醒后离队；对尚不能
    取消的阻塞（如等待中的 `kmutex`/IO）**不强行拆栈**——kill 等它自然醒来/
    返回，`wait` 超时如实报告 `WAIT timeout`，绝不 UAF（后续给等待队列补
    kill 中断点，作为 VFS 阻塞面的前置工作）。
- **回收仍归 wait**：`kill` 异步只发请求，成功只打印 `KILL tid=.. pending` 并
  返回（不自带 max_us、不收尸、不 unlink stdio 文件）；随后 `wait <tid> <max_us>`
  等到 zombie 后按 §7 收尸 + dump stdio + 从登记树摘除。
- **flags 存放**：`proc_flags` 放 `process.h` 的 `process` PCB，常量
  `PROC_FLAG_KSH_SPAWNED = 1u << 0` 同处定义；不另开 `process_flags.h`。

---

## 8. D4：uexec 退役

- **拆分**（不丢代码）：`user_uexec_run` 的启动段 → `run` 后端；观察 / 收尸 /
  dump 段 → `wait` 后端；公共 helper（`dump_std_file`、`print_termination`、
  `print_obs`、`print_task_time_bank`、`print_threads`）保留复用。
- **同批**：
  - 删 `cmd_uexec` 注册 + help 条目（`sched_kshell_commands.cpp`、
    `kshell_v2_help_texts.cpp` 补 run/wait/procs/logs 条目）；
  - `dev_tools/kshell-ci/verify_bdev_audit.py` 改解析新 marker（`[run]` / `[wait]` /
    `WAIT` 行）；
  - 删 `dev_tools/kshell-ci/uexec_assert.py`——它解析的 `emit_desc/seq=` 格式在
    源码中**已不存在**，是死工具；
  - 全仓 grep `uexec`：`uelf_three_host_lazy_load_draft.md` 等含「uelf」的文档
    是**装载模型**名，不是本命令，**不误伤**；真正引用 `uexec 命令` 的条目逐条改。
- **既有依赖面已核实**：全仓 `.tmt` / `dev_tools/kshell-ci/cases/*.cmds` **零处用
  uexec**，退役不破 CI 用例。

---

## 9. 提交序列（bisect-safe，每跳可编译 + 过 TCG）

| 跳 | 内容 | 说明 |
|---|---|---|
| 1 | 进程登记树（`process` 内嵌 `RBIntrusiveNode` + `proc_flags`/`path`/`launch_us`）+ tid stdio 文件（task 构造提到 stdio 前） | 先落 D5/D6 底座；uexec 暂留，行为等价（同步 dump 顺序不变），只换文件名 `/stdout.<tid>.txt`；同步 `Docs/LockDiscipline.md`（进程登记树锁） |
| 2 | Linux 初始栈契约（argv + envp + auxv，argv[0]=path）+ `elf_image` phdr 元数据 + `process_build_initial_stack` + `creat_user_process_exec`（含 `pkg.argv/envp/proc_flags`） | uexec 改走新接口（不传 args/env → argc=1 argv[0]=path/envc=0），auxv 按新契约补齐；程序不读栈，行为等价 |
| 2.5 | initramfs 环境种子文件 + kshell 会话环境表 + `env`/`setenv`/`unsetenv` | 环境 CRUD 独立逻辑；`run` 尚未切换时仅命令面自测 |
| 3 | `run` / `wait` / `procs` / `logs` 新命令 + help 文本（run 接入环境表现场烹饪） | 新旧并存一个 commit 窗口 |
| 3.5 | `kill <tid>` 异步请求 + 组终止广播补强（running IPI / 等待唤醒；只对 `PROC_FLAG_KSH_SPAWNED`） | 独立逻辑变更，不混进命令替换收口 |
| 4 | 删 `uexec` + 删 `creat_user_process` + 工具同批（verify_bdev_audit / 删 uexec_assert / 文档） | 命令面替换收口 |

> 拆分依据（宪法 §7.1/§.2）：重构（1、2）与功能（3）不混；删旧（4）不掺新。
> 若施工中 3+4 自然合一（同一逻辑变更「命令面替换」），允许合并，message 写清。

---

## 10. 已拍板（第二轮，2026-12-18）

1. **`/stdin.txt`**：全部共享，且暂时统一为空文件空桩。
2. **`wait` max_us 上限**：10 min，超上限拒绝不钳位；不与 `sleep` 60 s 对齐。
3. **args / envp 上限**：argv ≤ 16 条、envp ≤ 32 条、单串 ≤ 256 B，共享总字节
   预算 ≤ 16 KiB；写栈前拒绝。
4. **`logs` / stdio 文件保留**：`wait` / `kill` 默认不 unlink VFS inode；将来
   需要删除输出日志时另加参数控制。VFS 经典命令（mkdir/rmdir/touch/rm/cat/
   grep/sed 等）群岛完成后另起。
5. **验收件**：#1 本轮必做「读初始栈打印 argc/argv/envp/auxv」用户态程序；
   #2 之后做 RavenFS/audit 参数行为复刻验收。
6. **环境变量来源与模型**：initramfs.img 打包初始环境文件作种子；kshell 消化
   为**可读写会话环境表**，配 `env` / `setenv` / `unsetenv` CRUD 命令；每次
   `run` 从当前表快照现场生成 envp，内核复制到子进程栈（§6.3）。
7. **argv[0] 语义**：遵循 Linux 惯例，`argv[0] = path`，后面才是用户参数；
   无显式 args 时 `argc=1`。
8. **auxv 取值**：`AT_RANDOM` 按 RDRAND/TSC 混合方案；`AT_HWCAP/2` 先给 0。
9. **新接口**：`creat_user_process_exec` 完全替代并删除 `creat_user_process`
   （`do_thread_spawn` 无调用；唯一调用点 `uexec.cpp` 随 D4 退役）。
10. **`kill` 形态**：异步只发请求（不带 max_us、不收尸、不删日志）；flags 放
    `process.h` 的 PCB，`PROC_FLAG_KSH_SPAWNED = 1u << 0`。

initramfs 种子文件的具体路径/默认行：/etc/environment，kshell 环境表，256条每条256B上限的静态数组，但是数组必须key的字典序升序

---

## 11. 验收（不通过就停）

1. **单岛闭环**：`run /tests/x` → `procs` 见 running → `wait <tid> 5000000` →
   退出码 + stdout dump + 登记树摘除（`procs` 不再显示），`after_us` < 5 s
   （提前结束提前返回）。
2. **并发群岛**：连 `run` 两个程序 → 两者同时在跑（`ps` 可见两个 u_ctx）→
   各自 stdout 互不污染（D1 核心判据）→ 分别 `wait` 各收各的。
3. **窗口期自由**：`run` 长跑程序后，kshell 仍可敲 `ps` / `procs` / `logs` /
   再 `run`——uexec 时代做不到的交错。
4. **argv + envp + auxv（验收件一号）**：`run /tests/stack_probe a b c`（kshell
   环境含 `K=V`）→ 程序读栈打印 `argc=4 argv=[/tests/stack_probe a b c]
   envp=[K=V]`，`rsp%16==0`，auxv 扫到 `AT_NULL` 且
   `AT_PHDR/AT_PHENT/AT_PHNUM/AT_PAGESZ=4096/AT_ENTRY/AT_RANDOM/AT_EXECFN/AT_PLATFORM`
   齐全；`run /tests/stack_probe` 无显式 args 时 `argc=1 argv[0]=path`。
   环境表 CRUD：`setenv K=V` → `env` 可见 → 新 `run` 的 envp 含 `K=V` → 已启动
   进程不受后续 `unsetenv K` 影响；`initramfs` 种子在冷启动后可见。
5. **验收件二号（后续项）**：RavenFS/audit 的参数行为复刻（argv/envp/auxv 行为
   与 audit 脚本期望一致）。
6. **wait 边界**：缺 max_us → usage；超过 10 min → 拒绝；`wait <tid> 0` 不睡
   立即回状态；超时返回 `WAIT timeout` 后可再次 `wait` 成功。
7. **登记树与无槽位上限**：连跑 >16 个不 wait → `procs` 全部可见（按 tid 有序），
   不再报 `CONTAINER_FULL`；`wait` 收掉一个后登记树中消失（`wait` 重查
   `TID_NOT_FOUND`），其余仍在。
8. **kill 天子门生**：`run` 一个死循环 / 长睡程序 → `procs` 见 running →
   `kill <tid>` 立即返回（异步请求）→ `wait <tid> 5000000` 收到
   `terminated(killed)` + 资源回收（FPA 页数回落，无 PANIC）；对内核线程或不带
   `PROC_FLAG_KSH_SPAWNED` 的 tid `kill` 被拒。共享文件场景：两岛同时映射同一
   tmpfs 文件，kill 其中一岛后另一岛仍可读写该文件，无死锁；wait/kill 后
   `/stdout.<tid>.txt` 仍在（默认不 unlink）。
9. **退役干净**：grep 无 `uexec` 命令残留（uelf 装载模型文档除外）；
   `verify_bdev_audit.py` 新解析过。
10. **回归**：既有 `.tmt` `RESULT=OK`；TCG `##KSH_READY##`；无 PANIC。
