# kshell VFS 命令与会话 cwd 落地规划书（draft）

> 草案 — 2026-12-18。**这是 draft，不是契约；覆盖式更新，决策上下文在 git log。**
> 未过编译 / 未过测试 / 未冷却；设计方一句话即可覆盖。
>
> 实施状态（2026-12-18）：**跳 A / 跳 B 代码已落地**（会话 cwd + `pwd/cd` + `run`
> 路径归一化/cwd 继承；`ls/mkdir/rmdir/touch/rm/cat` + 帮助）。K6 KURD 拓扑已由
> 独立会话编排落地（`src/include/vfs/vfsmodule_err_definitions.h`，
> `Docs/ModuleErrorTree.md` VFS 章节）。尚未进入 `_spec.md` 冻结流程。
>
> 2026-12-18 追加（设计方需求，覆盖原「不做 `ls` 选项矩阵」口径）：`ls` 支持短选项
> `-a`（含隐藏项/`.`/`..`）、`-l`（权限/uid/gid/大小/mtime/软链接目标）、`-h`
> （与 `-l` 合用的 K/M/G/T/P/E 可读大小），并按条目类型以 SGR 着色（SCREEN 解释、
> 0xE9 镜像保留原始序列）。同轮追加：SCREEN 前端非首词 Tab 按会话 cwd/路径前缀
> 补全 dentry，唯一候选首次 Tab 补全，多候选第二次 Tab 列候选并按类型着色。
>
> 关联：
> - `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`（§5 末尾已登记「群岛完成后再做 VFS 经典命令」；本稿是那一跳的细化）
> - `Docs/vfs/vfs_0.2.0.1_vfs_usercall.md` / `Docs/vfs/vfs_0.2.0.2_usercall_draft.md`（D-1 cwd、open/namei 契约）
> - `src/include/vfs/cwd.h`、`src/include/vfs/open.h`、`src/include/vfs/namespace.h`、`src/include/vfs/readdir.h`
> - `src/include/shell/kshell_env.h`（会话环境表的先例）、`src/user/kshell_proc_commands.cpp`（run/wait/procs/logs）
> - `src/include/user/process_create.h`（`user_process_creating_package`）
> - `Docs/ModuleErrorTree.md`（KURD 拓扑由设计方编排）

---

## 0. 一句话

给 kshell 补上**会话级 cwd 可见/可改状态**，让 `run` 能吃相对路径并把当前 cwd 快照继承给子进程；在此之上加一组**薄封装 VFS 语义层的日常命令**（`pwd/cd/ls/mkdir/rmdir/touch/rm/cat`）。

本轮**明确不做**：`sed`、`rm -r`、glob、管道、重定向、命令引号/转义、`ls -l` 等选项矩阵、`touch` 的 mtime 更新、任何 UABI 调用号/版本号变更。

---

## 1. 背景与现状锚点

| 事实 | 代码位置 |
|---|---|
| 用户进程 PCB 已有真实 cwd（`path_t` + `cwd_lock`）与 `chdir/getcwd` 用户调用 | `src/include/Scheduler/process.h:138`、`src/vfs/cwd.cpp` |
| 但新进程创建时 cwd 硬编码为 view 根 `/` | `src/user/process_create.cpp:182` |
| kshell 已有会话级隐藏状态先例：会话环境表（单线程无锁、静态表、spawn 快照） | `src/include/shell/kshell_env.h` |
| 所有岛共享同一个 kshell `view`/tmpfs 命名空间 | `kshell_archipelago_multiproc_draft.md` §0 |
| `run` 目前只接受 `/...` 绝对路径，且 ≤255 字节（受初始栈单串 ≤256 B 含 NUL 约束） | `src/user/kshell_proc_commands.cpp:169` |
| VFS 语义层已有全部所需接口（open/mkdir/rmdir/unlink/getdents/stat/readlink/chdir） | `src/include/vfs/open.h`、`cwd.h`、`readdir.h`、`namespace.h` |
| kshell tokenizer 只按空格/Tab 切分，**无引号/转义** | `src/kshell_v2/kshell_v2.cpp:461` |
| 现有 VFS kshell 入口只有测试夹具 `tmpfs_test`，不是日常用户命令 | `src/vfs/test/tmpfs_test.cpp:1608` |

结论：缺的不是 VFS 能力，而是 **kshell 会话的 cwd 状态** 与一层**命令封装 + 路径归一化**。

---

## 2. 目标、非目标与已确认边界

### 2.1 本轮目标

1. kshell 会话持有一个真实 `path_t` cwd（初值 view 根 `/`），支持 `pwd` / `cd`。
2. `run` 接受绝对/相对路径；相对路径按会话 cwd 解析；创建子进程时把会话 cwd **快照**为子进程初始 cwd。
3. 新增 `ls / mkdir / rmdir / touch / rm / cat` 命令，全部经 VFS 语义层，不绕过锁、不另写路径解析器。
4. 所有命令沿用 `exec_log_slice` 输出与 kshell 命令表/帮助/风险分级；可被 `.tmt`/串口锚点验证。

### 2.2 本轮明确不做（设计方已拍板）

| 不做项 | 理由 |
|---|---|
| `sed` 及任何通用文本编辑命令 | 内核零标准库无正则引擎，自研 BRE/ERE 范围失控；tokenizer 无引号，含空格表达式无法表达；无重定向/管道/文件改写语义容易四不像。**另立项**：要么先加 tokenizer quoting + 一个窄的非正则编辑命令（整文件替换/追加），要么等用户态工具链 |
| `rm -r` | 共享 view 误删风险；`rm` 只删文件、`rmdir` 只删空目录 |
| glob / 管道 / 重定向 / 命令替换 | kshell 无对应语法设施，不借本轮扩张 |
| 引号 / 转义 / 路径含空格或 Tab | tokenizer 当前不支持；本轮所有命令的路径 token 不得含空格/Tab（写进帮助） |
| `touch` 更新已存在文件 mtime | 现有 VFS 无按路径设置时间戳接口；本轮只保证「存在」，不为一命令扩 VFS 面 |
| `ls` 选项矩阵（`-l/-a/-R`）、`mkdir -p`、`rm -f` | 只做最小无选项形态，避免解析/语义膨胀 |
| UABI / 版本号 / 用户调用变化 | 纯 kshell 与内部创建接口调整，属内部里程碑（宪法 §9） |

---

## 3. 设计决策（2026-12-18 设计方已拍板）

> 拍板结果：K1–K5、K7 全部采纳本稿选择；K6 不在本稿编排，由**独立会话**编排 KURD 拓扑。

| # | 决策 | 本稿选择（已拍板） | 备选与理由 |
|---|---|---|---|
| K1 ✅ | 会话 cwd 的存储形态 | **`path_t` + `path_get/path_put`**，与 `process::cwd` 同构 | 字符串更简单但 rename 后失效、语义与用户态不一致；`path_t` 像 Linux 一样钉住对象 |
| K2 ✅ | 会话 cwd 的并发保护 | **不加锁**（单 kshell 会话线程 by construction，同 `kshell_env` 口径） | 若未来多会话线程再谈锁；本轮无新锁、不改锁序，无需改 `LockDiscipline.md` |
| K3 ✅ | 子进程继承 cwd 的接口 | `user_process_creating_package` 追加 `const path_t* cwd = nullptr`（借用；`nullptr` = view 根，保持旧行为） | 接口签名变更经设计方准予：加这个字段 |
| K4 ✅ | `run` 的路径归一化 | kshell 先把输入路径（相对 cwd）经 VFS walk 解析，再用 `vfs_path_to_string` 得**规范化绝对路径**；`pkg.path`、`argv[0]`、`AT_EXECFN`、PCB `p->path`、`procs` 展示统一用该绝对路径 | 设计方确认：可读性极为重要，采取绝对路径方案（否决原样传相对串） |
| K5 ✅ | `touch` 语义 | `open(O_WRONLY|O_CREAT, 0644)` + close；**不改已有文件 mtime**，帮助文本写明 | 备选：新增 `vfs_utimens`；本轮不扩 VFS；同意 |
| K6 ✅ | 命令 KURD 出口 | 参数/用法错误与运行期失败均打印 `cmd: ...`，返回失败 `KURD_t`；独立会话已编排 VFS 命令层拓扑（`vfsmodule_err_definitions.h`：location=`LOCATION_CODE_KSHELL_VFS_CMD`，event=8 命令，公共参数/errno 映射原因 + cd/rmdir 事件私有原因），详见 `Docs/ModuleErrorTree.md` VFS 章节 | 成功返回 `KURD_t{}`（同 `tmpfs_test` 惯例，不计入失败）；失败编码用 VFS module / FILE_SYSTEM 域 |
| K7 ✅ | 删除/改名类命令的风险等级 | `mkdir/touch/rm/rmdir` = `WARNING`；`pwd/cd/ls/cat` = `SAFE`；均 `need_confirm=false` | 写性命令 WARN、只读命令 SAFE；**不做 `rm -rf` 式通配/递归**，不弹确认（否决 `DANGEROUS + confirm`） |

---

## 4. 会话 cwd 规格

### 4.1 新模块与头文件

新增 `src/include/shell/kshell_cwd.h`（纯声明）与 `src/vfs/kshell_cwd.cpp`（实现）。

```cpp
#pragma once
#include <stdint.h>
#include "vfs/path.h"

namespace kshell_cwd {

/* 缓冲区口径：VFS_PATH_MAX(4096) + 结尾 NUL = 4097。 */
inline constexpr uint64_t BUF_MAX = 4096 + 1;

/* 会话初始化：在 vfs_kshell_view_init() 成功之后调用一次；
 * 初始 cwd = view 根 `/`（path_get 持引用）。view 根不可用时保持 invalid，
 * 所有依赖 cwd 的命令返回明确错误，不 panic。幂等（重复调用先 path_put 旧值）。 */
void session_init();

/* 借用当前 cwd 指针（单会话线程；下次 cd/初始化前有效）。
 * 未初始化返回 nullptr。不调用 path_get。 */
const path_t* borrow();

/* 等价 chdir：base = 当前 cwd；path 可为相对/绝对；必须是目录；
 * 成功替换 g_cwd（旧引用 path_put）；失败保持旧 cwd 不变。返回 0 / -errno。 */
int chdir(const char* path);

/* 等价 getcwd：把当前 cwd 写成 NUL 结尾绝对路径。返回 0 / -errno。 */
int get(char* buf, uint64_t size, uint64_t* out_len);

/* 会话收尾/测试复位用（正常 kshell 永不销毁）；幂等。 */
void reset();

}  // namespace kshell_cwd
```

### 4.2 生命周期与初始化位置

- 在 `kshell_v2::register_builtin_commands()` 里 `vfs_kshell_view_init()` 之后、环境表加载附近调用 `kshell_cwd::session_init()`。
- `session_init()` 取 `vfs_kshell_view_borrow()`（或 `acquire` 后立即 `put`）的 `view->root` 与 `view->root->mnt_root`，`path_get` 存为会话 cwd。
- 失败（`view==nullptr` 或 `view->root==nullptr`）：cwd 保持 `{nullptr,nullptr}`；各命令打印 `pwd: no session cwd (kshell view not ready)\n` 并失败。

### 4.3 并发与锁

- kshell 引擎单线程执行命令，`g_cwd` 只在该线程读写；**不加新锁**。
- `path_get/path_put` 内部走既有的 mount/dcache 锁，不引入嵌套新锁序。
- 不在锁内做路径解析；`chdir` 顺序固定为：`vfs_chdir(view, &g_cwd, path, &newcwd)`（全在锁外）→ 成功后 `old = g_cwd; g_cwd = newcwd; path_put(old);`。

### 4.4 `cd` 命令规格

```
cd [path]
```

- token 数：1 或 2；>2 → `cd: usage: cd [path]`。
- 0 参数（仅 `cd`）：取会话环境表 `HOME` 的值作为 path（`kshell_env::find_entry(..., "HOME", 4)` 的 `=` 后部分）；无 HOME 或值为空 → 报错不改 cwd。
- 1 参数：原样交给 `kshell_cwd::chdir`。
- 路径 token 长度：≤ `VFS_PATH_MAX - 1`（4095）；超长报 `cd: path too long`。
- 成功：**无输出**（对齐 Linux shell 习惯，便于脚本）；失败保留旧 cwd，打印 `cd: <path>: <errno_name>`（`errno_name` 复用 `user/uproc.h`）。
- 支持相对、绝对、`.`、`..`、符号链接（由 VFS walk 处理）；`cd -` 不做。

### 4.5 `pwd` 命令规格

```
pwd
```

- token 数必须 == 1；否则 usage 报错。
- 调 `kshell_cwd::get(buf, BUF_MAX)`；成功打印 `<cwd>\n`（`INFO`）。
- 失败（无 cwd 等）：打印 `pwd: <errno_name>` 并返回失败。
- 只读、`SAFE`。

---

## 5. VFS 小助手：`path_t` → 绝对路径串

现状 `vfs_getcwd`（`src/vfs/cwd.cpp`）的实现本身对**任意 `path_t`** 成立（沿 `d_parent`/挂载点回溯），只是命名与注释绑定「目录 cwd」。为避免在 kshell 里重写路径拼接：

- 在 `src/include/vfs/cwd.h` 增加通用入口：

```cpp
/* 把任意 path_t（目录或文件，正项）拼成 view 内规范绝对路径（含结尾 NUL）。
 * 语义/错误码同 vfs_getcwd：0 / -ENOENT / -ERANGE / -ELOOP / -EINVAL；
 * size 不足时 *out_len 写所需字节数（含 NUL）。调用方保证 path 有引用。 */
int vfs_path_to_string(const vfs_view_t* view, const path_t& p,
                       char* buf, uint64_t size, uint64_t* out_len);
```

- `src/vfs/cwd.cpp` 把现有 `vfs_getcwd` 主体搬进 `vfs_path_to_string`，`vfs_getcwd` 改为薄转发（行为不变，既有测试零变化）。
- 不新增锁、不改锁序。

---

## 6. `run` 改造规格

### 6.1 创建接口（K3）

`src/include/user/process_create.h` 的 `user_process_creating_package` 追加：

```cpp
/* [launch] 子进程初始 cwd（借用；调用期间有效）。nullptr = 进程 view 根 `/`。
 * 非空时必须属于 pkg->view；否则创建失败（-ENOENT 语义，零残留）。
 * 成功时创建路径对该 path 取引用拷入 p->cwd；调用方保留自己的引用。 */
const path_t* cwd = nullptr;
```

`src/user/process_create.cpp`：

- `create_process_objects` 增加 cwd 参数或在创建期读取 `pkg->cwd`；
- 若 `pkg->cwd != nullptr`：校验 `mnt && dentry && mnt->mnt_view == view`，`p->cwd = *pkg->cwd; path_get(p->cwd);`；
- 否则保持现状（`p->cwd = view 根`）。
- `pkg->path` 的不变量保持**必须是 view 内绝对路径**（由 kshell 归一化后传入）；`elf_image_load` 与栈构造不需要感知相对路径。
- 失败回滚沿用 `process_release_resources`：`p->cwd` 已由 `path_put` 释放（现状 `process_teardown.cpp:210`），无需新路径。

### 6.2 kshell `run` 的路径解析流程

1. 解析命令行：`run <path> [args...] [--mt_cpu_mask 0x<hex>]` 语法与现有规则不变（选项前后均可、只能一次、严格 0x 前缀）。
2. `path` token：允许不以 `/` 开头；长度 ≤ `VFS_PATH_MAX - 1`（4095）。空串/超长报错。
3. 取当前 view（`vfs_kshell_view_acquire`，失败报错归引用）与会话 cwd 指针。
4. 归一化：
   - 调 `vfs_path_walk(view, base, path, 0 /*跟随最终符号链接*/, &resolved)`；
   - 失败按 `errno_name` 打印 `run: resolve <path> failed: <errno>`（如 ENOENT/ENOTDIR/EACCES 无/ELOOP）并返回失败；
   - 调 `vfs_path_to_string(view, resolved, canon, sizeof(canon), &len)`；`path_put(resolved)`；
   - 若 `strlen(canon) > 255`：报 `run: resolved path too long (max 255 bytes for argv[0])`，失败（原因：初始栈单串 ≤256 B 含 NUL）；
   - `resolved` 非普通文件/ELF 的校验仍交给后续 `elf_image_load`，本步只保证路径存在且归一化。
5. 会话 cwd 快照：`const path_t* spawn_cwd = kshell_cwd::borrow();` 传入 `pkg.cwd = spawn_cwd`（创建路径会 `path_get` 拷贝；单线程下期间不会被 `cd` 修改）。
6. `argv[0] = canon`（若用户显式传 args 从 argv[1] 开始，同现状）；`pkg.path = canon`；`AT_EXECFN` 由 `pkg.path` 派生，自然为 canon；PCB `p->path`、`procs` 展示、任务名默认前缀均用 canon。
7. 输出 marker 保持兼容：`RUN tid=<tid> path=<canon>` 与 `[run] launched ...` 字段与顺序不变（`verify_bdev_audit.py` 等工具继续可解析）；`<canon>` 位置现为规范化绝对路径。

### 6.3 相对路径 / 绝对路径语义

- 绝对路径：从 view 根解析（不受会话 cwd 影响）。
- 相对路径：从会话 cwd 解析，支持 `.`、`..`、中间符号链接（VFS walk 自带 `VFS_MAXSYMLINKS`）。
- 子进程运行期有自己的 cwd 副本（`p->cwd`）；kshell 之后 `cd` 不影响已启动进程（快照隔离，同 env 口径）。

---

## 7. 命令集落地规格（跳 B）

新增 `src/vfs/kshell_fs_commands.cpp`，导出 `register_fs_kshell_v2_commands()`（内部表 `g_fs_v2_command_table[]`），在 `kshell_v2.cpp::register_builtin_commands()` 注册。`cd/pwd` 也在此文件实现（调 `shell/kshell_cwd.h`），不拆成两个命令模块。

### 7.1 通用约定（所有命令）

- 路径参数：1 个 token，NUL 拷贝进局部 `char path[VFS_PATH_MAX]`（4096）；长度 0 或 ≥4096 → 报 `path too long/empty`。**不得含空格/Tab**（tokenizer 已切分；帮助注明本轮不支持含空格路径）。
- 相对路径 base 一律传 `kshell_cwd::borrow()`；为 `nullptr` 时传 `nullptr`（view 根行为）或按命令要求拒绝——本稿规定：需解析相对路径的命令在无会话 cwd 时直接报错（避免无意回退到 `/`）。
- 打开文件后**每个出口**都必须 `vfs_file_put`；路径解析结果 `path_t` 必须 `path_put`。
- 错误输出统一形如 `<cmd>: <path>: <errno_name>`（无路径参数的用 `<cmd>: <errno_name>` 或 usage），走 `klog::level::ERROR`；成功输出走 `INFO`。
- 用法错误打印 `usage: ...` 并返回失败 KURD（K6）。
- 所有命令均不解析选项（除 `run` 已有 `--mt_cpu_mask`）；任何以 `-` 开头的多余 token 当普通路径/参数，按语法错误或路径不存在处理。
- 所有命令在 kshell 会话线程执行，可直接调用 VFS 语义层（该层内部取 `s_vfs_lock`/`i_rwsem` 等既有锁）；命令层不新增长持有锁，不睡眠在自旋锁内。

### 7.2 命令总表

| 命令 | 语法 | 风险 | 语义 / 实现要点 | 成功输出 |
|---|---|---|---|---|
| `pwd` | `pwd` | SAFE | §4.5 | `<cwd>\n` |
| `cd` | `cd [path]` | SAFE | §4.4 | 无 |
| `ls` | `ls [-a] [-l] [-h] [path]` | SAFE | 0 参 = 会话 cwd；1 参 = 解析路径；`vfs_open(view, base, p, O_RDONLY|O_DIRECTORY, 0, &f)`；循环 `vfs_getdents(f, buf, 4096)`，按 `d_reclen` 拆条目；无 `-a` 跳过 `.` 开头条目，`-a` 全显；逐项 `vfs_stat(AT_SYMLINK_NOFOLLOW)` 判类型上色，`-l` 打印权限/nlink/uid/gid/大小/mtime/名字（软链接附 `->` 目标），`-h` 换算可读单位；直到返回 0；任何出口 `vfs_file_put`。**只接受目录**（文件 → ENOTDIR）。不排序（保持后端顺序）。缓冲区 4 KiB 堆分配/命令，退出释放 | 每项一行 |
| `mkdir` | `mkdir <path>` | WARNING | token_count==2；`vfs_mkdir(view, base, p, 0755)`；不自动建父目录（父缺 → ENOENT）；不 `-p` | 无 |
| `rmdir` | `rmdir <path>` | WARNING | token_count==2；先解析目标并做**会话 cwd 守卫**：解析结果（`VFS_WALK_DIRECTORY` 或 `NOFOLLOW` 后比较 `mnt/dentry`）等于当前会话 cwd → 报 `rmdir: <path>: EBUSY` 拒绝（避免删掉会话 cwd）；否则 `vfs_rmdir(view, base, p)`；非空 → ENOTEMPTY；对文件 → ENOTDIR；解析用 `path_put` 收尾 | 无 |
| `touch` | `touch <path>` | WARNING | token_count==2；`vfs_open(view, base, p, O_WRONLY|O_CREAT, 0644, &f)` 成功即 `vfs_file_put(f)`；**已有文件不改 mtime/内容**（帮助明确） | 无 |
| `rm` | `rm <path>` | WARNING | token_count==2；`vfs_unlink(view, base, p)`；目录 → EISDIR；只删名字（符号链接删链接本身，由 VFS 语义保证）；无 `-r`/`-f`/glob | 无 |
| `cat` | `cat <path>` | SAFE | token_count==2；`vfs_open(view, base, p, O_RDONLY, 0, &f)`；4 KiB 堆缓冲循环 `vfs_read`；按 `\n` 切行逐行输出（文本向；二进制/转义不保证，帮助注明）；读错误打印并退出；`vfs_file_put` 每出口 | 文件文本内容 |

### 7.3 路径类命令的解析细节

- 除 `ls`（需要打开目录 fd）外，其余命令直接调用对应 `vfs_*` 语义接口，base 传 `const path_t* base = kshell_cwd::borrow()`；它们内部各自完成 walk，不重复解析。
- `ls` 使用 `vfs_open(..., O_DIRECTORY)` 失败即按 `-errno` 报错；目录条目 `d_name` 不保证 NUL 结尾，必须按 `d_reclen`/`offsetof(d_name)` 截出名字长度后再打印（`%.*s`），不得当 C 串。
- 语义边界全部交给 VFS，不在命令层重写：尾斜杠、`.`/`..`、符号链接、`/` 根、多级父目录、错误码都由 `vfs_*` 权威决定。
- 对会话 cwd 自身/祖先的删除：
  - `rmdir <cwd>`：显式拒绝（见上表）；
  - `rmdir <cwd 祖先>`：因目录含子项由 VFS 返回 ENOTEMPTY，自然安全；
  - `rm` 只能删非目录，不会撞 cwd。
- 共享 view 提醒（帮助文本必须写）：**所有岛与 kshell 共享同一个 view；`mkdir/rmdir/touch/rm` 会影响运行中的用户进程可见的文件系统**。

### 7.4 帮助文本

在 `src/kshell_v2/kshell_v2_help_texts.cpp` 补齐 8 条命令的中文帮助，每条至少包含：

1. 语法与「不支持选项」；
2. 路径相对会话 cwd 解析，`pwd`/`cd` 用法；
3. 共享 view 提示（写入类命令）；
4. `touch` 的 mtime 限制、`cat` 仅文本、路径不能含空格/Tab；
5. `rm` 只删文件、`rmdir` 只删空目录（无 `-r`）。

Tab 补全与命令树由 `command_register_table` 自动覆盖，无需改补全逻辑。

---

## 8. 文件改动清单

| 文件 | 改动 | 跳 |
|---|---|---|
| `src/include/vfs/cwd.h` / `src/vfs/cwd.cpp` | 新增 `vfs_path_to_string`（`vfs_getcwd` 转调，行为不变） | A |
| `src/include/shell/kshell_cwd.h` / `src/vfs/kshell_cwd.cpp` | 新增会话 cwd 模块 | A |
| `src/utils/CMakeLists.txt` | 加入 `kshell_cwd.cpp` | A |
| `src/include/user/process_create.h` | `user_process_creating_package` 追加 `const path_t* cwd = nullptr` | A |
| `src/user/process_create.cpp` | 校验并使用 `pkg->cwd` 作为初始 cwd；保留 nullptr → view 根 | A |
| `src/user/kshell_proc_commands.cpp` | `run` 路径相对/绝对归一化、canon 校验 ≤255、cwd 快照传入 pkg、marker 使用 canon | A |
| `src/kshell_v2/kshell_v2.cpp` | 初始化 `kshell_cwd::session_init()`；注册 `register_fs_kshell_v2_commands()` | A/B |
| `src/vfs/kshell_fs_commands.cpp` | 新增 8 个命令实现 + 注册入口 | B |
| `src/kshell_v2/kshell_v2_help_texts.cpp` | 8 条帮助文本 | B |
| `Docs/LockDiscipline.md` | **无需改动**（无新锁、无锁序变化；会话 cwd 单线程 + 既有 `path_get/put`） | — |
| 文档 | 本 draft；群岛 draft §5 可补一句指向本稿 | — |

---

## 9. 分跳实施计划（bisect-safe）

### 跳 A：会话 cwd + `vfs_path_to_string` + `run` 相对路径/cwd 继承

1. VFS：`vfs_path_to_string` 抽取，`vfs_getcwd` 转发；跑既有 `tmpfs_test cwd.tmt` 回归。
2. `kshell_cwd` 模块 + 初始化；实现 `pwd`/`cd`（命令可先只注册这两个）。
3. `pkg.cwd` 接口 + `create_process_objects` 初始 cwd 逻辑。
4. `run` 归一化 + cwd 快照 + canon 输出。
5. 验证：编译零错误、FPU 扫描 0 命中、`tcg-trace.sh` BOOT_OK、`scripts/kshell/tmpfs/0.2.0/{basic,cwd,path,namespace}.tmt` 全 PASS；TCG 手工冒烟（见 §10）。

### 跳 B：日常 VFS 命令 + 帮助

1. `kshell_fs_commands.cpp` 实现 `ls/mkdir/rmdir/touch/rm/cat` 与注册。
2. 帮助文本补齐；`cd/pwd` 帮助归入同一批或跳 A 末补。
3. 验证：同跳 A 全量回归 + TCG 冒烟覆盖每条命令的正/负向、共享 view 下与运行中进程可见性、无泄漏/无 PANIC。

每跳独立 commit；commit message 记录设计方拍板要点（尤其 K3/K4/K5 与「不做 sed/rm -r/glob」的否决理由）。不涉及 UABI，无版本号变更。

---

## 10. 验收与测试规格

### 10.1 构建/常规回归（每跳必跑）

- `scripts/build_image.sh` 零错误零新告警；
- `dev_tools/fpu-vector-check/check.sh build/kernel/kernel.elf` 0 命中；
- `scripts/run/tcg-trace.sh --timeout 120` → `RESULT=BOOT_OK REASON=MATCH`；
- `scripts/run/run-ci.sh --accel tcg scripts/kshell/tmpfs/0.2.0/basic.tmt` 等既有 VFS .tmt 全 PASS；
- `tests/host` 若改动触及纯逻辑（本稿预计无新增宿主单测；若抽出路径边界辅助纯逻辑则补宿主用例）。

### 10.2 TCG 手工/脚本冒烟用例（跳 A）

1. `pwd` 初始输出 `/`。
2. `mkdir /work`；`cd /work`；`pwd` → `/work`。
3. `cd ..`；`pwd` → `/`；`cd work`；`pwd` → `/work`。
4. `cd /no/such` → 错误且 `pwd` 仍 `/work`。
5. 在 `/work` 下执行 `run stack_probe`（无前导 `/`，先把 `/tests/stack_probe` 复制/软链或直接在 `/tests` 测）：`RUN tid=.. path=/tests/stack_probe`，`procs` 显示绝对路径；`stack_probe` 输出 `argv[0]` 为绝对路径。
6. 子进程继承 cwd：启动一个读 `getcwd` 的验证程序（或临时用现有用户程序验证相对 open），父 kshell 之后 `cd /` 不影响已运行子进程。
7. 绝对路径 `run /tests/uhello` 行为与改造前一致。
8. 相对路径含 `..`/`.`、指向 ELF 的符号链接可启动；归一化后路径正确；超 255 字节路径被拒绝且不创建进程。
9. `run` 失败（不存在/非 ELF）零残留：`procs` 无残留条目、参考内存计数无泄漏。

### 10.3 TCG 冒烟用例（跳 B）

1. `mkdir /a`；`ls /` 含 `a` 一行；`ls`（无参）在 `cd /a` 后显示空；`ls /tests` 列文件。
2. 负向：`ls /no` ENOENT；`ls /tests/uhello` ENOTDIR；`mkdir /a` EEXIST；`mkdir /no/x` ENOENT；`rmdir /no` ENOENT；`rmdir /tests` ENOTEMPTY；`rm /tests` EISDIR；`rmdir /a` 当 `pwd=/a` 被 EBUSY 拒绝。
3. `touch /a/empty` 后 `ls /a` 见 `empty`、`cat /a/empty` 无输出；`touch` 已有非空文件后内容仍在（不截断；mtime 不改，帮助声称一致）。
4. `cat /tests/stack_probe` 为二进制：不崩溃、不 PANIC（输出可能不可读，帮助已声明仅文本）；`cat /no` ENOENT。
5. 写入类命令与用户进程共享 view：运行一个能读文件的用户程序，kshell 先 `touch /a/f` 或删除后再启动/运行中观察目录项变化（至少验证 VFS 同一 inode/命名空间，不出现缓存不一致）。
6. `cd` 后所有相对路径命令（`ls/mkdir/rm/touch/cat/run`）均按会话 cwd 工作。
7. 帮助：`help pwd/cd/ls/mkdir/rmdir/touch/rm/cat` 输出包含共享 view/touch 限制/无选项说明；Tab 补全能出现新命令。
8. 全程无 PANIC；`tmpfs_test leakcheck`（如可从 kshell 调）或 `mem` 观察无异常增长；命令反复执行无 fd/dentry 泄漏（多次 `ls /tests`、`cat`、失败路径后 `tmpfs_test fds/leakcheck` 可选辅助）。

---

## 11. 风险与遗留

| 风险/遗留 | 处理 |
|---|---|
| `run` 归一化先 walk 后 `elf_image_load` 再次 open 存在 TOCTOU（并发 rename 时可能换文件/失败） | 单用户调试场景可接受；失败按创建错误返回、零残留。若将来需要严格语义，可让 `elf_image_load` 接受已解析 dentry/path |
| 规范化路径作为 `argv[0]/AT_EXECFN` 与 Linux「原样传参」不完全一致 | K4 已显式决定；帮助/文档说明；若设计方改选原样语义，只改 kshell 传参不改 PCB |
| 路径含空格/引号不可达 | tokenizer 无 quoting，本轮明确限制；将来单独给 tokenizer 加 quoting 时再统一放开 |
| `touch` 不更新 mtime | K5 已定；需要时另立项补 `vfs_utimens`（涉及 VFS 接口与 ABI 考量） |
| 共享 view 误删影响运行中进程 | 帮助醒目提示；无 `rm -r`/glob；`rmdir` 拒绝会话 cwd；必要时后续给 `rm/rmdir` 升 `DANGEROUS + confirm` |
| KURD 拓扑细分已落地 | K6 已由独立会话编排（`vfs/vfsmodule_err_definitions.h` + `Docs/ModuleErrorTree.md` VFS 章节）；失败输出文本不变 |

---

*本文件为 draft：K1–K5、K7 已由设计方拍板（2026-12-18）；K6 KURD 拓扑由独立会话编排并已落档（见 `Docs/ModuleErrorTree.md` VFS 章节）。跳 A/B 代码已落地；如设计方后续调整某项，理由写入对应 commit message。*
