# SCRIPT_FRONTEND_DRAFT —— kshell_v2 脚本前端（草案，非契约）

> 状态：**草案（draft）**，随时可覆盖。按工作区 `HISTORIAN.md` 的生命周期，
> 编译 + 测试 + 冷却通过后才改名 `SCRIPT_FRONTEND_SPEC.md`。
> 2026-11-25 初稿；同日落地第 1–4 跳（KVM/TCG 各跑通一轮，见 §10）。
> 已拍板的决定标 ✅，实现提议标 ▲，未落地/待拍板标 ❓。
>
> 代码：`src/include/shell/kshell_v2_script.h` / `src/utils/kshell_v2_script.cpp`；
> 跑测入口 `Tools/kshell-ci/run-script.sh`；示例脚本 `scripts/kshell/smoke.txt`。
>
> 关联：`MAGIC_BP_FRONTEND.md`（交互式 CI）、`SCREEN_FRONTEND_SPEC.md`（键鼠+屏幕）、
> `Docs/kshell_v2/README.md`（框架总述）。
> 代码落点（提议）：`src/include/shell/kshell_v2_script.h` / `src/utils/kshell_v2_script.cpp`。

---

## 0. 定位

**一句话：从 initramfs 里读一份纯顺序脚本，当成"不需要人"的 kshell 前端来跑。**

- 脚本来源：`initramfs.img` 内的文件（构建期打包，只读、可信）。
- 语法：**只支持顺序执行**。不做变量、分支、循环、函数、引号、续行、环境变量展开。
  一行 = 一条 kshell 命令，原样交给核心词法器。
- 输出：**不再丢弃**。每条命令的整片 `exec_log_slice` 追加进前端自持的**内存日志仓**
  （有上限、有淘汰接口），并按旋钮实时镜像到串口 / shell_screen / QEMU 调试口。
- 收尾：EOF 后**总是先 `log flush`**（日志先落盘），默认再走 **`reset`** 的全局复位；
  在 flush 之前可用旋钮打开**审查窗口**（把内存日志仓整体倒出来、等待一段时间再收尾）。
- 危险命令：`confirm` 恒 `true`（脚本是构建产物，属可信输入；且实机布局决定了
  不方便临时敲键盘）。

与 magic-bp 前端的分工：

| 前端 | 适用 |
|---|---|
| `CI_MAGICBP` | 有状态、需要中途看现场、宿主逐条注入/回收（**边缘化后仍是这类场景的工具**） |
| `SCRIPT` | 一次性、可重放、无人值守的回归套件；KVM/TCG 都能直接跑。**目标：成为默认前端**（§8.1） |

---

## 1. 已拍板的需求（原样记录，避免后续跑偏）✅

1. 新增 kshell_v2 前端：输入来自 initramfs 脚本文件，只支持顺序执行。
2. 必须有**脚本程序指针**概念，并在日志里**插桩**（能对上"哪一行跑了什么"）。
3. 默认允许危险命令。
4. 输出**不丢弃**：改成**内存中存储**，并且**保留淘汰（eviction）接口**。
5. 脚本跑完的收尾：**所有终局都显式 `log flush`**；默认再走 `reset` 的全局复位逻辑。
6. **`log flush` 之前**给设计方**知情权**：一个旋钮控制"是否把日志输出到
   前端（可见通道）+ 等待若干时间再收尾"。
7. **中间可见性**也由 boot.cfg 旋钮控制：`emit_one_run` 之后按旋钮决定打印到
   哪个端口（`NONE` / `UART` / `SCREEN` / `DBGCON`），**单选，不做多路转发**。
8. 目标是让 TCG/KVM CI 变简单（不需要 patched QEMU、不需要 gdb 脚本站桩）。
9. **最终默认前端就是 SCRIPT**：KVM/TCG 测试先用上它，随后把 `kshell.frontend`
   的默认值切到 `4`，magic-bp 边缘化（只保留"要看现场/逐条注入"场景）。迁移路线见 §8.1。

---

## 2. 旋钮（boot_cfg）

全部新增键登记进 `src/include/boot/boot_cfg.h` 的 `BOOT_CFG_SCHEMA`，
消费端在 `src/utils/boot_cfg_core.cpp` 的 `apply` 加分支。

| 键 | schema 类型 | 默认 | 含义 |
|---|---|---|---|
| `kshell.frontend` | U64 | 3（现状不变） | 值域扩到 **4 = SCRIPT** |
| `kshell.script.path` | TEXT（≤96） | `/scripts/boot.txt` | initramfs 内路径；**空脚本 = 该前端不可用**（降级 SCREEN），见 §8.1 |
| `kshell.script.echo` | TEXT（端口名） | `NONE` | 中间可见性：每条命令的 run 实时镜像到**一个**端口 |
| `kshell.script.review` | TEXT（端口名） | `NONE` | 收尾审查：EOF 后把整仓日志倒到**一个**端口；`NONE` = 不审查 |
| `kshell.script.review_wait_ms` | U64 | `10000` | 审查倒完之后等待多少毫秒再进入收尾流程 |
| `kshell.script.job_wait_ms` | U64 | `30000` | 每行命令前等待后台作业的上限；超时继续执行，不死等（§2.5） |
| `kshell.script.finish` | TEXT（终局 token） | `RESET` | 终局行为：`NONE`（flush 后退出线程）/ `RESET`（flush 后全局复位，默认） |

⚠ 实现注意：`boot_cfg_core.cpp` 里的 `copy_text()` 会把文本**硬夹到 36 字符**
（为 UUID 服务的）。`kshell.script.path` 必须照 `r8169_phy_firmware` 的先例写
**独立的有界拷贝**（`val_len > BOOT_CFG_PATH_STR_MAX` 判非法，然后逐字节拷），
不要直接套 `copy_text()`。

### 2.1 `echo` / `review`：输出端口 token

**值 = 显式字符串，只选一个端口，不做多路转发。**

| token | 端口 | 实现 |
|---|---|---|
| `NONE` | 不打印 | 只入内存仓 + 落盘，不做任何可见输出 |
| `UART` | 串口 COM1 | `polling_puts()`（与 `##KSH_READY##` 同一条直写路径，不经 kout） |
| `SCREEN` | GOP 主屏 | 复用 `kshell_v2_screen_frontend()` 的 `emit_one_run(out_ctx, run)` |
| `DBGCON` | QEMU 调试口 | `outb(0xE9, ch)`（isa-debugcon；真机上是保留口，写了也无害） |

- 屏幕端口的复用说明：`kshell_v2_screen_frontend()` 是幂等工厂，会自己完成
  ShellScreen 组装 + 清屏。脚本前端只是借用它的 `emit_one_run`，拿到后忽略它的
  `get_line`/`confirm`。若工厂返回 `nullptr`（无 GOP / 无 i8042），屏幕端口**降级为
  不打印**，不视为整体失败。
- `DBGCON` 只在 QEMU/KVM 有意义；真机默认不要开。
- 将来要加端口（例如新的调试通道）就加 token，**不改成位图**。

### 2.2 `finish`：终局行为 token

**`log flush` 是两种终局都执行的公共步骤**（设计方拍板：最核心的就是看到日志）。
`finish` 只决定 flush 之后干什么：

| token | 行为 |
|---|---|
| `NONE` | `log flush` 之后退出 kshell 线程（不释放卷租约，见 §7.4） |
| `RESET` | `log flush` 之后走**全局复位逻辑**：`reset`（drain+commit+释放租约+umount+x86 复位，永不返回） |

- 规范写法大写；大小写不敏感。
- **无效 token → `RESET`**（用户拍板）：`apply` 判非法后保持编译期默认 `RESET` 并计入
  invalid。理由：**只有 `RESET` 会走 fs 卸载，保证日志平稳落地**——日志资产优先于
  "别乱重启"。键缺失与无效 token 的落点一致，都是 `RESET`。
- `NONE` 仍会 flush（日志已提交），但**不释放卷租约**；只用于 CI/调试。
- **真机不允许 `NONE`**：运行时用 `g_env`（`src/include/exec_env_detect.h`）判定，
  `ENV_BARE_METAL` 下把 `NONE` **强制改判为 `RESET`**，并在串口打一行
  `[script] finish=NONE coerced to RESET (bare metal)`。真机上 `finish` 只有
  `RESET` 一种终局；`NONE` 只存在于 KVM / TCG。

### 2.3 解析规则（所有 token 共用）

- 有界比较、**ASCII 大小写不敏感**（`screen` 与 `SCREEN` 等价）；规范写法是大写。
- 字符串→枚举在 `boot_cfg` 消费端完成，`boot_cfg_t` 里存枚举（`uint8_t`），不存文本。
- 未知 token 的落点按 key 分别定义：
  - `echo` / `review` → `NONE`（不打印，绝不强转）；
  - `finish` → `RESET`（只有它保证 fs 卸载 + 日志平稳落地，见 §2.2）。
- `path` 不是枚举，仍按 §2 的注意事项做有界拷贝。

### 2.4 内存仓上限

上限**已拍板暂不做成旋钮**，用编译期常量：

```
kshell_script_log_cfg::MAX_RUNS    = 1024      // 命令运行记录条数上限
kshell_script_log_cfg::MAX_RECORDS = 4096      // 全仓日志记录条数上限
kshell_script_log_cfg::MAX_BYTES   = 256 * 1024 // 全仓正文字节上限
默认淘汰策略 = OLDEST（按 run 为单位整段淘汰）
```

### 2.5 `job_wait_ms`：后台作业的有界等待（H1.5）

命令处理函数**不允许任何无界等待**（`Docs/NIC_I219/e1000e_i219_tx_path_plan_draft.md`
§3 H1.5）：会阻塞的事（PHY 秒级等待、`tx_wait_on` 无超时阻塞）放进模块自己的
kthread，命令只「启动 / 查询 / 放弃」。

- 模块通过 `kshell_v2_job_register({name, pending, result, ud})` 登记一个非阻塞的
  `pending()` 询问函数（上限 4 项、静态数组、重名覆盖）；这是**模块无关**的接口，
  前端不认任何具体设备。
- `script_get_line()` 在**读下一行之前**（含宣告 EOF 前那一次）调用
  `kshell_v2_jobs_wait(job_wait_ms, ...)`：
  1. 没有 pending 作业 → 开销为 0；
  2. 有 pending → 先 `run_line("log flush")`（**唤醒永久丢失时证据也已在盘上**），
     再以 `kthread_sleep(10 ms)` 轮询到完成或超时；
  3. 超时 → 串口 + 持久环各打一行
     `[script] job wait: name=<x> timeout <ms>ms (continue)`，然后继续执行。
     该作业**本轮会话只等一次**（模块启动新作业时用 `kshell_v2_job_reset_wait()`
     清标记，下一行会重新等）。
- 超时**不**改 `commands_failed`：作业的失败由后续只读命令（如 `e1000e status`）
  传播成那条命令的失败，从而落到 `##SCRIPT_DONE## status=FAIL`。
- 等待里的 `log flush` 自己也是一条 run；它入仓时命令原文为空（不冒领上一行）。

---

## 3. 前端 ABI 增量（两个可选回调）

现状 `kshell_v2_frontend` 只有三动作 + 两个 ctx。脚本需求要补两个**可选**回调，
追加在结构体末尾、带默认成员初值，现有 CI / SCREEN 的位置初始化零改动：

```cpp
struct kshell_v2_frontend
{
    // ── 既有 ──
    void* in_ctx;
    int  (*get_line)(void* in_ctx, char* buf, size_t cap);
    bool (*confirm)(void* in_ctx, const char* cmd_name);
    void* out_ctx;
    void (*emit_one_run)(void* out_ctx, const exec_log_slice* run);
    const char* name;

    // ── 新增（可选；nullptr = 该前端不参与）──
    // 插桩：返回"最近一次 get_line 交付的那一行"的位置文本（"<path>:<line>"）。
    // 核心在每条命令重置切片之后、execute() 之前调用一次，并把返回值作为
    // 一条 INFO 记录写进切片（于是它会进环、落盘、进内存仓、被镜像）。
    // 首次 get_line 之前 / 收尾阶段（on_end）返回 nullptr。
    const char* (*position)(void* in_ctx);

    // 会话收尾钩子：主循环的【唯一出口】调用一次（EOF 之后 / exit 命令放行之后）。
    // 脚本前端在这里做 审查窗口 + log flush（+ finish==RESET 时再 reset）。其他前端置 nullptr。
    void (*on_end)(void* in_ctx);
};
```

▲ 命名待定（`position` / `script_pos`、`on_end` / `epilogue`），语义如上。

### 3.1 核心侧三处小改

1. **插桩点**：`kshell_v2::main_loop()` 每轮 `s_slice->reset(...)` 之后、`execute()` 之前：

   ```cpp
   if (s_front->position) {
       const char* pos = s_front->position(s_front->in_ctx);
       if (pos) s_slice->print(klog::level::INFO, "[script] %s\n", pos);
   }
   ```

   放在 `execute()` 外面而不是 handler 前面，是为了让**未知命令 / 解析失败**也能带上
   行号（排障时最需要）。

   ⚠ 已知细节：`execute()` 的危险确认分支和 `confirm_subcommand()` 会中途
   `commit_and_emit()` 再 `reset()` 切片，因此**确认后那一小段切片**里没有行号标记。
   标记已经随第一段提交进环/仓了，可接受；不为此改造确认流程。

   **命令原文（2026-11-30 追加）**：同一个插桩点后、`execute()` 之前，核心还会把
   `[cmd] <本轮完整命令原文>` 作为一条 `NOTICE` 记录写进切片。它与 `position`
   互补：`position` 说明"死在脚本哪一行"，`[cmd]` 说明"这一行实际发了什么"；
   两者同属一条 run，因此都会经 `commit_slice_to_ring()` → 落盘回写进入日志卷。
   原文由核心在 `read_line()` 内、`parse_line` 就地分词之前拷贝，含全部参数。
   这样 AI / 人审计日志卷时不再需要拿脚本文件反推命令，也覆盖了 `run_line()`
   执行的收尾命令（`log flush` / `reset`）。

2. **收尾点**：主循环抽出唯一出口

   ```cpp
   while (true) {
       int n = read_line();
       if (n < 0) break;
       ...
       if (token_is(..., "exit")) { /* 既有租约守卫 */ break; }
       ...
   }
   if (s_front->on_end) s_front->on_end(s_front->in_ctx);   // ← 新增
   return nullptr;
   ```

   这同时修掉一个既有缺口：当前只有 `exit` 命令那条路查日志卷租约，
   前端返回 -1 的路径是裸 `break`。脚本前端用 `on_end` 显式收尾，不走裸 break。

3. **收尾命令执行入口**：`kshell_v2::run_line(const char* text)`（已落地，与 `main_loop`
   同序：`parse → execute → commit_and_emit`，复用 `s_line` / `s_slice`；超长直接失败，
   不截断后执行）。禁止跨线程、禁止在 handler 内部重入。

   ```cpp
   // 在 kshell 线程内执行一条命令文本，走完整 parse → execute → commit → emit。
   // 禁止跨线程；禁止在 handler 内部重入。
   static KURD_t run_line(const char* text);
   ```

   `on_end` 通过它执行公共的 `log flush`；`finish==RESET` 时再执行 `reset`。
   `reset` 的 handler 永不返回，故必须是最后一条。
   `run_line` 会复用 `s_line` / `s_slice`——调用点是主循环出口，无并发占用。

---

## 4. 脚本游标（"程序指针"）

```cpp
struct script_ctx
{
    const char*     path;        // 配置里的路径（静态生命周期）
    const uint8_t*  base;        // initramfs 文件首字节
    const uint8_t*  end;         // base + size（不含）
    const uint8_t*  cur;         // 下一行起点
    uint32_t        line_no;     // 最近一次交付的物理行号（1 起）
    bool            started;     // ##SCRIPT_BEGIN## 是否已打
    bool            eof;         // 游标耗尽
    bool            fatal;       // 不可继续（行长超限等）
    bool            in_epilogue; // on_end 期间为 true（position 返回 nullptr）
    script_log_store store;      // §5
};
```

### 4.1 行读取规则

- 分隔符只认 `\n`；行尾的一个 `\r` 被剥掉（兼容 CRLF）。
- 每个**物理行**都 `++line_no`，包括空行和注释行——行号要对得上人看的文本文件。
- 去掉行首行尾空白后为空 → 返回 `0`（核心视为"暂无输入"，继续下一轮）。
- 行首（可带空白）第一个字符是 `#` → 整行注释，返回 `0`。
  **不做行尾注释**：命令参数里出现 `#` 不应被吞掉。
- 行长 > `LINE_MAX - 1`（4095 字节）→ **立即置 fatal、返回 -1 中止整脚本**。
  理由：静默截断会把 `pwrite` 的地址/长度参数截掉再执行，是会写坏盘的。
- 文件内容**不保证以 NUL 结尾**（initramfs 数据段首尾相接）→ 全程按
  `[cur, end)` 有界读，**禁止 strlen / strchr**。
- 字节语义：不做 UTF-8 校验，非 ASCII 原样交给词法器。

### 4.2 插桩文本

`position()` 返回静态缓冲里的 `"<path>:<line_no>"`（形如 `/scripts/smoke.txt:12`）。
`on_end` 期间以及首次取行之前返回 `nullptr`，避免收尾命令被打上最后一行脚本的标签。

---

## 5. 内存日志仓（script_log_store）

### 5.1 为什么不用现成的两个容器

| 容器 | 不用的原因 |
|---|---|
| `exec_log_slice` | 构造/复位是 private（friend 只有 `kshell_v2`）；且它只服务"当前命令" |
| 会话持久环 `DmesgRingBuffer_v2` | 允许回绕、与其他日志共享 64 KiB，长脚本会丢掉开头；且没有独立淘汰接口 |

### 5.2 选型：不是红黑树，也不是双链表，而是"两个环"

需求画像决定结构：**只在尾部追加、只在头部淘汰、按时间顺序整段遍历**。
这三个动作全是两端操作，红黑树没有任何一项占优。

| 结构 | 追加 | 淘汰最老 | 按 main key 查找 | 额外分配 | 结论 |
|---|---|---|---|---|---|
| 定长环（数组 + head/tail） | O(1) | O(1) | **O(1)**（key 是单调 seq → 下标取模） | 预分配一次 | ✅ 采用 |
| 双链表 | O(1) | O(1) | O(n) | 每节点一次 | 🟡 次选 |
| `Ktemplats::RBTree` | O(log n) | O(log n) | O(log n) | 每节点一次 + 复制 | ❌ 不采用 |

不用 `RBTree` 的**具体**理由（不是"够用就行"的空话）：

1. **时间戳不能当唯一键**。`RBTree::bst_insert()` 在 `Compare(a,b)==0` 时直接
   返回 `nullptr`，`insert` 返 false 且**树一位不动**——两条命令落在同一微秒
   （粗时基 / 同 tick / 无时基回落 0）就会**静默丢一条**。要修就得把键改成
   `(ts_us, run_seq)` 复合，而一旦 seq 进了主键，按时间排序就等于按 seq 排序，
   树只剩"log n 换有序"的净亏损。
2. **`RBTree::size()` 是 O(n) 全树遍历**（`Ktemplats.h` 递归 inorder 计数）。
   淘汰判断每追加一次就 O(n)，必须另养计数器，等于绕开容器自己记账。
3. **`insert(const T value)` 形参按值 + `Node(const T&)` 再拷一次**。若 T 里嵌
   "完全渲染的命令/整段结果"，每次插入至少两次大拷贝，且节点无法用 FAM
   （`Node::data` 是定长 T），最终还是要 `T` 里放指针 → 第二次分配。
4. **节点开销与碎片**：树节点 3 指针 + color；日志是"多条小记录"，逐条建树节点
   纯属把 `exec_log_slice` 的"每记录一次 new"原样搬过来，与本次要解决的问题相反。
5. 淘汰在树上是 `begin()` + `erase`，每删一条 O(log n)；环是推进一个下标。

双链表只作为"环不好实现时的次选"：它同样 O(1) 两端操作，但没有 seq→下标
的 O(1) 随机访问，且每节点一次分配。**本设计不需要链表的中间插入/删除。**

### 5.3 两层布局：SoA（两大坨），不是"一个命令节点挂一串日志"

结论：**命令记录一大坨 + 日志记录一大坨 + 正文字节区一大坨**，三者用单调 seq
对齐。不是"每个命令节点内嵌自己的日志链"。

```
Layer 1  runs[MAX_RUNS]        环形命令记录表（定长头，按 run_seq 取模定位）
Layer 2  offsets[MAX_RECORDS]  记录定位表（record_seq % MAX_RECORDS → 字节区偏移）
         arena[MAX_BYTES]      正文字节环（rec_header + body 顺序紧凑摆放）
```

为什么不用"一个命令节点下面挂日志"：

1. **容器按值持有 T**。`RBTree` / `list_doubly` 的节点都是 `T value`；
   命令节点若内嵌日志就只能放指针，等于"命令一次分配 + 日志一次分配"，
   并没有省掉层级，反而多一次指针追逐。
2. **淘汰整段更快**。淘汰最老命令 = 推进 `run_head` + 把它的记录从 `arena`
   头部整段释放；嵌套链表要逐节点 free。
3. **全局时间序天然成立**。审查/导出要的是"跨命令的时间线"；SoA 的 arena 本身
   就是按时间顺序写的，一次顺序遍历即可。嵌套结构要合并 N 条子链。
4. **两层的上限口径不同**。命令条数（MAX_RUNS）、记录条数（MAX_RECORDS）、
   字节数（MAX_BYTES）分开管；嵌套结构只能一刀切。
5. **未来的变量/分支**仍是单线程解释器顺序执行，命令不会并发交错，
   "一个 run 的记录连续"这个前提成立；即便将来并发，记录里带 `run_seq`
   也能按 run 过滤，代价只是放弃连续段假设。

### 5.4 结构与不变量

```cpp
struct run_header {                 // 48B，定长
    uint64_t ts_us;                 // 数据（开始时间），不是键
    uint64_t arena_pos;             // 本 run 第一条记录的 arena 线性位置（淘汰时用它推进 head）
    uint32_t run_seq;               // 键：会话内单调，slot = run_seq % MAX_RUNS
    uint32_t script_id;             // 工厂分配（同一路径只有一份）
    uint32_t line_no;               // 脚本物理行
    uint32_t rec_first;             // 本 run 第一条记录 seq
    uint32_t rec_count;
    uint32_t rec_dropped;           // 本 run 因单 run 超限被丢的记录数
    uint8_t  status;                // OK / FAIL / UNKNOWN
    uint8_t  risk;
    uint16_t flags;                 // bit0 = truncated_tail；其余保留
};

struct rec_header {                 // 24B，body 紧随其后
    uint64_t ts_us;
    uint32_t seq;                   // = exec_log_record.seq
    uint32_t run_seq;
    uint16_t len;
    uint8_t  level;
    uint8_t  flags;                 // bit0 = 合成的"命令行"记录
};
```

`arena` 的实测形态（2026-11-25 落地时确定）：**线性位置 + 取模**的字节环。
`offsets[]` 存的是**线性位置**（`uint64_t`），不是仓内下标：

- 记录绝不跨环尾：放不下就 `arena_next += MAX_BYTES - (arena_next % MAX_BYTES)`，
  跳到下一圈起点；
- 任一 ≤ `MAX_BYTES` 的活跃窗口内至多出现一次跳圈 ⇒ 浪费上界 ≈ 一条记录；
- 淘汰最老 run 时 `arena_head = 下一个 run 的 arena_pos`，跳圈空洞随之回收。

不变量：

- `run_seq` / `record_seq` 单调递增；`slot = key % 容量`。因为活跃条目 ≤ 容量，
  **取模不会碰撞**，所以按 key 查找是 O(1)，不需要树。
- 一个 run 的记录在 `arena` 里连续（单线程顺序解释器前提，见 §5.3 第 5 条）。
- `offsets[]` 里被淘汰的槽位允许残留旧值；查表只对 `[oldest_seq, newest_seq]` 有效。
- **`rec_count` 到 `MAX_RECORDS` 时 `write_record` 直接拒收**：否则 `offsets[]` 会绕圈
  把旧槽位覆写成指向别人正文。
- 所有访问只在 kshell 会话线程；无锁（与切片同纪律）。

**"完全渲染的命令行"**是 run 的第 0 条记录（`flags.bit0=1`，level=NOTICE）：
前端在 `get_line` 交付该行时把 `(ptr,len)` 记进 ctx，`emit_one_run` 时合成为
第一条记录，再逐条拷贝切片。这样命令文本随 run 一起被淘汰，不占额外结构；
将来变量展开后，把这里换成核心给出的展开文本即可（见 §5.7）。

### 5.5 淘汰与接口（保留淘汰接口，当前策略固定 OLDEST）

**落地形态（2026-11-25）**：仓是 `kshell_v2_script.cpp` 内的实现细节（匿名 namespace），
不对外暴露类型；对外只有 `kshell_v2_script_frontend()`。这样做的理由：仓的生命周期
就是会话本身，唯一消费者是同一 TU 里的前端回调，做成公有类只会多一层 ABI 面。
下面的 `namespace / class` 草图表达的是**能力集合**，不是最终签名。

```cpp
// 实际落地的能力（同一 TU 内）
struct counters_t {             // 字段名即代码里的 log_counters
    uint64_t runs_appended;
    uint64_t records_appended;
    uint64_t runs_evicted;      // 整段淘汰的命令数
    uint64_t records_evicted;
    uint64_t bytes_evicted;
    uint64_t records_dropped;   // 单 run 超限 / 单条超限
};

struct run_desc {               // 前端在 emit 时填
    uint32_t script_id;
    uint32_t line_no;
    const char* cmd;            // 该行原文（ctx.line_buf，emit 期有效）
    uint16_t cmd_len;
    // status：不需要改前端 ABI。execute() 在 commit_and_emit() 之前已经累加
    //   stats().commands_failed / unknown_commands，前端在 emit 时与上一次快照
    //   做差即可判 OK / FAIL / UNKNOWN（解析失败不产生 run，只在 DONE 里计数）。
    uint8_t  status;
    uint8_t  risk;
};

void append_run(store&, const exec_log_slice& run, const run_desc& d);
void for_each_record(const store&, void (*cb)(const rec_view&, void*), void* ud);
```

为什么 `for_each` 用函数指针而不是模板：仓的读侧只有"倒给某个端口"一个消费者，
函数指针避免把 300 KiB 结构体的遍历实现塞进头文件；同时 `exec_log_slice::for_each`
本来就是函数指针签名，两边口径一致。

`evict_policy_t`（`none` / `oldest` / `all`）与 `limits_t` 仍是**设计上的保留接口**：
当前实现固定 `oldest` + 编译期常量上限（§2.4 已拍板不做旋钮）。要放开时在该 TU 内加
一个 `policy` 字段与 `set_limits()`，不影响前端 ABI。

淘汰规则（按顺序判定）：

1. 追加后若 `runs > max_runs` → 淘汰最老 run，直到不超。
2. 若 `records > max_records` 或 `bytes > max_bytes` → 同样**以 run 为单位**淘汰最老，
   直到不超（记录/字节数不会单独淘汰，避免一条命令只剩半截）。
3. 只剩当前 run 仍超 `max_bytes`（单条命令输出比整个仓还大）→ **停止收录该 run 的
   后续记录**，置 `flag.truncated_tail`、累加 `rec_dropped`；保留它的头部（命令行 +
   前若干条），不挤掉更早的 run。这是唯一允许"半截"的场景，且必须显式打标。
4. 单条记录 `len > max_bytes` → 拒收本条并 `++records_dropped`（记录本身上限
   由 `exec_log_slice` 的 `LOG_LINE_MAX` 保证，正常到不了这里）。
5. `policy=none` = 达上限后拒收新 run；`all` = 清空重来。当前固定 `oldest`。

**"淘汰以命令条数为主"的评价**：方向对——审查的消费单位是"命令"，不是"记录"，
按 run 整段淘汰保证任何一条留下的命令都是完整的。但要补两个上限：单条命令的输出
可能比整个仓还大（见规则 3），只有条数上限会让字节数失控。

### 5.6 与持久环的关系

两条腿并行，不是替代：

```
handler → s_slice ──commit_slice_to_ring()──→ 会话环 → rfs_log（落盘，归档）
                  └─emit_one_run()──────────→ script_log_store（内存，供审查）+ 镜像端口
```

- 落盘失败/未就绪不影响内存仓（审查窗口仍然有内容）。
- 内存仓被淘汰的内容，日志卷里可能仍在（如果已落盘）——两者分工明确。

### 5.7 为"变量 / 分支"预留的钩子（现在不实现）

- **键已经是 `run_seq`，不是时间戳**：按 run id 查找 O(1)；按时间范围查只需在
  单调的 `run_seq`/`ts_us` 上二分。分支/变量不会改变这个前提。
- **按脚本位置查**：当前 `MAX_RUNS ≤ 1024`，线性扫一遍足够；真到需要 O(log n) 时，
  给 `run_header` 嵌一个 `Ktemplats::RBIntrusiveNode`，用
  `RBTreeIntrusive` 建 `(script_id, line_no)` 索引——**存储仍归环所有，索引只借链**，
  与 `rfs_alloc` 的 `fr_pos_tree` / `fr_size_tree` 同一套路。现在不建，避免
  "为不存在的消费者付费"。
- **展开后的命令行**：`rec_header.flags.bit0` 的那条记录就是落点；将来解释器把
  `run_desc.cmd` 换成展开后的文本即可，结构不变。
- **执行深度 / 父 run**：预留的 `run_header.flags` 与 `rec_header.flags` 位域足够；
  真要记树形结构时加两个 `uint32_t`（parent_run_seq / depth），环布局不用改。
- **并发执行**（真出现了再说）：放弃"一个 run 的记录连续"假设，审查时按
  `rec_header.run_seq` 过滤聚合；仍然不需要树。

---

## 6. 可见性：中间镜像与收尾审查

### 6.1 `emit_one_run`（中间可见性）

```cpp
static void script_emit(void* out_ctx, const exec_log_slice* run)
{
    store.append_run(*run, g_ctx.last_desc);   // 永远入仓（不丢弃）

    switch (g_ctx.echo) {                  // 只选一个端口
        case script_sink_t::none:   break;
        case script_sink_t::uart:   dump_uart(*run);   break;
        case script_sink_t::screen: screen_emit(g_ctx.screen_front, run); break;
        case script_sink_t::dbgcon: dump_dbgcon(*run); break;
    }
}
```

- 记录格式：`[LEVEL] body`（与 CI 前端一致，便于复用宿主解析）。
- `body` 自带换行的，按行输出；不带换行的记录在端口实现里补一个 `\n`，
  避免串口/调试口粘行。屏幕端口直接复用 `emit_one_run`，由它自己排版。
- 单端口镜像失败（例如屏幕工厂返回 nullptr）只降级为"不打印"，不影响入仓和落盘。

### 6.2 收尾审查（知情权）

仅在 `review != NONE` 时执行，**在收尾的 `log flush` 之前**（因此也在 `reset` 之前）：

```
=== script review: <path> lines=<n> records=<m> bytes=<b> evicted=<e> ===
[INFO] /scripts/smoke.txt:1
[INFO] ...
...
=== review end: reset in <review_wait_ms> ms ===
```

- 审查输出**不重新入仓**、不经过 `echo` 端口（避免二次污染）。
- 屏幕端口走 `kshell_v2_screen_puts(text, len)`（2026-11-25 新增）：SCREEN 前端的
  `emit_one_run` 只吃 `exec_log_slice`（会带 seq/ts/level 前缀），而审查要倒的是仓里
  的平铺记录。该函数只写主游标，不刷新 HUD 计数；屏幕工厂没起来时返回 `false`，
  脚本前端据此把该端口降级为不打印。
- 倒完调用 `kthread_sleep(review_wait_ms * 1000)`（单位 µs；kshell 是普通 kthread，
  可以睡眠）。`review_wait_ms` 消费端夹到合理上限（建议 ≤ 600000 = 10 分钟）。
- **审查不覆盖 flush 结果**（已拍板）：flush 在审查之后执行，flush / umount 的结果
  只看 `reset` 自己打的横幅（`shutdown_x86_banner`）和 echo 端口。
- 审查窗口**没有取消机制**：等待结束就复位。这是"知情"不是"审批"。
  ❓ 是否需要一个"长按某键取消复位"的口子，待定（不建议现在做）。

---

## 7. 会话收尾（关键语义）

### 7.1 时序

```
脚本 EOF（或 fatal 中止）
        │
        ▼
① on_end 进入，position 失效（in_epilogue = true）
        │
        ▼
② 串口打 ##SCRIPT_DONE##（无条件，不受 echo/review 旋钮影响）
        │
        ▼
③ review != NONE ? 倒整仓 → 等待 review_wait_ms : 跳过
        │
        ▼
④ run_line("log flush")        ← 两种终局都执行：日志先提交到盘
        │
        ▼
⑤ finish == RESET ?
        │         │
        │  yes    └─ run_line("reset")   ← 全局复位逻辑（再 drain+commit+释放租约
        │                                   +umount+x86 复位），永不返回
        │
        └─ no → on_end 返回，主循环退出，线程结束（日志已 flush，租约仍被持有）
```

### 7.2 `##SCRIPT_DONE##` 格式（CI 判据锚点）

```
##SCRIPT_BEGIN## path=<path>
##SCRIPT_DONE## path=<path> status=<OK|ABORT> lines=<n> cmds=<ran> failed=<f> unknown=<u> parse_err=<p> out_records=<c> out_bytes=<b> evicted=<e>
```

- 走 `polling_puts`，与 `##KSH_READY##` 同一条串口直写路径，**不受任何旋钮关闭**。
- 计数来源：`kshell_v2::stats()`（`commands_run / commands_failed / unknown_commands /
  parse_errors`）+ 前端自己的 `line_no` 与仓计数器。
- 判绿：`status=OK && failed=0 && unknown=0 && parse_err=0`。
- `##SCRIPT_BEGIN##` 在第一次 `get_line` 时打一次（不在工厂里打，避免"仅做能力探测"
  也留下开始标记）。

### 7.3 为什么默认 `finish = RESET`，以及为什么 flush 是公共步骤

- **设计方拍板：最核心的是看到日志。** 所以 `log flush` 不属于某个终局分支，
  而是收尾的公共步骤——`NONE` 和 `RESET` 都会先执行它，保证日志已提交到盘。
- `log flush` 的语义是 drain + commit + **reopen**，它**不释放卷租约**。
- `reset` 的 handler 内部再做一次 drain + commit + **释放租约 + umount**，然后硬复位
  （`cmd_reset`，`src/fs/rfs_kshell/rfs_log_kshell.cpp`）。它是唯一合法的"带着日志卷
  离开"的出口。所以 `RESET` = flush + 全局复位逻辑。
- flush 与 reset 的终局收尾在功能上**有重叠**（reset 会再收一次尾），保留公共 flush 的
  理由是：① `NONE` 分支也能把日志落盘；② flush 自己产生一条命令日志，能看到
  `ok state=READY handle=... size=...`，可审计。
- `reset` 的收尾状态还会由它自己直接打到串口 + 屏幕（`shutdown_x86_banner`），
  所以即使 `review=NONE`，flush/umount 的结果仍然可见。

**两种写法不能混着指望**：如果脚本末尾自己手写了 `log flush` + `reset`，
`reset` 的 handler 永不返回，EOF 永远到不了，`on_end` 的审查窗口（§6.2）和公共 flush
都**不会执行**。要"知情权 + 公共 flush"就必须让脚本自然结束、由框架代跑收尾。
默认走框架。

### 7.4 `finish = NONE` 只存在于 VM（真机强制 RESET）

日志卷在 `main_loop` 开头的 `rfs_log_boot_probe()` 就会自动挂载并**持有卷租约**。
`finish = NONE` 时：公共 `log flush` 已把日志**提交到盘**，但线程结束后
**租约不会被释放**（flush 只 commit + reopen，不 release）。

- **真机（`ENV_BARE_METAL`）**：不存在 `NONE`——运行时强制改判 `RESET`（§2.2），
  所以"卷被钉住"不会发生在真机上。
- **KVM / TCG**：`NONE` 才合法。宿主在 `##SCRIPT_DONE##` 之后杀虚拟机，卷随
  VM 消失，钉住无影响。

**CI 建议**：`finish=NONE` + 宿主在 `##SCRIPT_DONE##` 停止虚拟机；或 `finish=RESET` +
宿主在 `##SCRIPT_DONE##` 抢在复位前停止（默认 wait 给了缓冲，但别依赖它）。

### 7.5 脚本里写了 `exit`

- 主循环既有逻辑：`exit` 若遇到活租约 → 拒绝并继续循环（提示用 `reset`）。
- 于是脚本会继续读到 EOF，然后 `on_end` 按 `finish` 收尾。
- 若 `finish=NONE` 且租约活着 → 见 §7.4 的钉住问题。
- 不特殊处理脚本里的 `exit`，语义与交互式一致；文档写清"不要用它代替收尾"。

### 7.6 fatal 中止

- 行长超限等不可继续的情况：置 `fatal`，`get_line` 返回 -1，`status=ABORT`。
- **仍然走 review + finish，且照常 RESET**（已拍板）：ABORT 不跳过复位——日志优先，
  先把"发生了什么幺蛾子"留下，再让机器回到可用状态。`status=ABORT` 只影响
  `##SCRIPT_DONE##` 的判据，不改变终局动作。

---

## 8. 工厂、选择与降级

```cpp
const kshell_v2_frontend* kshell_v2_script_frontend(void);
```

工厂步骤：

1. `g_boot_cfg.kshell_script_path` 为空 → 返回 `nullptr`。
2. `g_asset_table->read(asset_names::initramfs)`：
   - 校验 `desc_size == sizeof(movable_file_entry_t)`；
   - **自拷**描述符（`read` 与 `deal` 之间才有效）；**不 deal**（其他消费方还要读）。
3. `PHYACC_VA(file.base_ppn << 12)` → `initramfs_header*` → `initramfs_lookup(hdr, path, &size)`。
4. 查不到 / `size == 0` → 返回 `nullptr`。
4b. **空脚本判定**：文件里没有"有效行"（去掉空白后非空且不以 `#` 开头）→ 打一行
   `[script] empty script <path>; SCRIPT frontend disabled (fallback: screen)` 并返回
   `nullptr`。语义 = "这次启动不跑脚本"，不是"跑一个零命令脚本"（后者在真机会
   EOF→RESET→重启循环）。
5. **懒分配会话 ctx**：以上都通过后，才用 FPA exact（`BUDDY_ALLOC_EXACT`，
   `kernel_pinned`）分配 `sizeof(script_ctx)`（约 340 KiB），`PHYACC_VA` 取 VA、
   整块清零；分配失败 → 返回 `nullptr`（选择链退 `SCREEN`）。未选中 SCRIPT
   前端时不占这块内存。ctx 活到本次 boot 结束（`finish=RESET` 直接复位），不 free。
   填 ctx（base/end/cur）与仓上限；组装前端返回。

**工厂必须幂等**（对齐 `kshell_v2_screen_frontend()`）：成功一次即缓存指针，
`kshell_v2_frontend_select()` 的能力探测与 `spawn_kshell_frontend()` 的再次取用
都返回同一个对象；失败也缓存（脚本不会在运行期凭空出现）。

选择链：`kshell_v2_frontends.cpp`

```cpp
enum class kshell_v2_frontend_id_t : uint8_t {
    NONE = 0, SCREEN = 1, SPDB_NET = 2, CI_MAGICBP = 3,
    SCRIPT = 4,          // 新增
};
```

- `kshell.frontend = 4` 且工厂返回 `nullptr`（空脚本 / 路径空 / 文件不存在 /
  资产缺失）→ **先退 `SCREEN`**（可交互 shell），SCREEN 能力不济再按老链路退
  `CI_MAGICBP`（需补丁 QEMU）→ `NONE`。这样"默认前端 = SCRIPT"在真机上不会
  落到"没有 shell"。
- 同一时刻只有一个前端被 spawn；脚本前端与 SCREEN 不共存。需要屏幕可见性时，
  由脚本前端借用 SCREEN 工厂的 `emit_one_run`（§2.1），不 spawn 第二个会话。

#### 8.1 默认值迁移路线（设计方新指令 2026-11-25）

> 目标：**KVM / TCG 测试先跑通 SCRIPT 前端，然后把默认前端改为 SCRIPT，
> magic-bp 边缘化。** magic-bp 不再是"默认路径"，而是"需要宿主逐条注入时才伸手拿的
> 特殊工具"。

分三步走：

| 步 | 内容 | 默认值 | 判据 |
|---|---|---|---|
| ① 接入 | `SCRIPT` 可选（`kshell.frontend=4`），代码全落地 | 仍 `3` | ✅ 编译通过 + KVM/TCG 手工跑通（`7bb9643` / `b497a9f`） |
| ② 转正 | 默认前端改成 `SCRIPT` + 打包默认脚本 `/scripts/boot.txt`（**空脚本**）+ 空脚本降级到 SCREEN | `4` | ✅ 默认镜像不配任何键：真机/VM 落到 SCREEN，`Tools/kshell-ci/run-script.sh` 仍判绿 |
| ③ 边缘化 | 文档 / CI 入口统一走 SCRIPT；magic-bp 只留在"要看现场"场景 | `4` | `Docs/CICD/kshell_magic_port.md`、`MAGIC_BP_FRONTEND.md` 标注"特殊用途" |

**② 的具体形态（设计方拍板 2026-11-25：按 B 办）**：

- `kshell.script.path` 的编译期默认 = `/scripts/boot.txt`（随镜像打包）；
- 该默认脚本**只有注释、没有任何命令行** → 工厂判"空脚本" → 返回 `nullptr`；
- 空脚本的降级链：**先 SCREEN**（真机 / VM 都能落到可交互 shell），SCREEN 能力
  不济再按老链路 `CI_MAGICBP`（需补丁 QEMU）→ `NONE`；
- 这样"默认前端 = SCRIPT"不会让真机一开机就跑完一空脚本然后 RESET 成重启循环
  —— 空脚本的语义是"这次启动不跑脚本"，而不是"跑一个零命令脚本"。

转正的前提条件（缺一不转）：

1. ②之前 `SCRIPT` 前端已在 KVM 与 TCG 各跑通一轮，`##SCRIPT_DONE##` 判绿；
2. 默认路径不能依赖"没有脚本文件"——即镜像内必须有随镜像打包的默认脚本，
   否则转正后默认镜像会落到"没有 shell"（§8 的降级链）；
3. 转正是**独立 commit**（只改默认值 + 默认脚本 + 文档），不与功能混。

`kshell.frontend` 的编译期默认值在 `src/include/boot/boot_cfg.h`；第二步改它，
并在 commit message 里记"默认前端切换"这一决策上下文。

---

## 9. 构建与 CI

### 9.1 打包

`initramfs_config.json` 的 `files[]` 增加脚本条目（示例，路径待定）：

```json
{
  "dest_path": "/scripts/smoke.txt",
  "src_base": "${PROJECT_ROOT}",
  "src_relative_path": "scripts/kshell/smoke.txt"
}
```

- 脚本是纯测试资产，放 kernel 仓 `scripts/kshell/`（不是机器专属数据，符合 §7.8）。
- 新增/修改脚本**不一定要重建整个 initramfs**：`Tools/kshell-ci/initramfs_patch_bootcfg.py`
  已经能在 initramfs 副本上改 `/boot.cfg.blob` 的键；换脚本仍需要重新打包
  （工具只补 boot.cfg，不换文件）。❓ 通用 repack 工具（换任意文件的字节）仍待定。
- 打包示例：`scripts/kshell/smoke.txt` → `/scripts/smoke.txt`（§9.2 的默认脚本）。
- 跑测入口：`Tools/kshell-ci/run-script.sh --mode tcg|kvm`（stock QEMU，不需要
  patched QEMU / gdb；判据 = 串口 `##SCRIPT_DONE##` + 计数全 0，退出码 0/1/2）。

### 9.2 CI 路径（KVM / TCG 同款）

1. 复制 ESP + initramfs 副本（沿用 `Tools/kshell-ci/run-ci.sh` 的隔离纪律）。
2. 后补副本里的 `/boot.cfg.blob`：
   ```
   kshell.frontend=4
   kshell.script.path=/scripts/smoke.txt
   kshell.script.echo=NONE
   kshell.script.review=NONE
   kshell.script.finish=NONE
   ```
3. 起 **stock QEMU/KVM**（不需要 patched QEMU、不需要 gdb）。
4. 串口等 `##SCRIPT_DONE##`；判 `status/failed/unknown/parse_err`。
5. 需要逐条细节时：停止虚拟机，用宿主工具读 RavenFS 日志卷（现有 CI 镜像的
   `rfs-kernel.img` 路径），或把 `echo` 设成 `UART` 直接看。

收益：比 magic-bp 少一整条宿主交互链；失败模式只有"脚本写错"和"命令失败"，
不会因为宿主没回应 STOP 而挂死。

### 9.3 真机路径（实机 profile）

旋钮写进 `real_mechain_test/machines/<m>/machine.json` 的 boot.cfg 叠加层，
kernel 仓不内嵌任何机器数据（§7.8）。典型配置：

```
kshell.frontend=4
kshell.script.path=/scripts/boot.txt
kshell.script.echo=SCREEN     # 只上屏幕，别刷串口
kshell.script.review=SCREEN   # 复位前把整仓日志铺到屏幕
kshell.script.review_wait_ms=30000
kshell.script.finish=RESET        # 默认值，写出来只是自证
```

---

## 10. 建议的 commit 切分

| # | 内容 | 状态 |
|---|---|---|
| 1 | `boot_cfg`: 新增 5 键 + `kshell.frontend` 值域到 4 | ✅ `13fce24` |
| 2 | `kshell_v2`: ABI 加 `position` / `on_end` + 插桩点 + 唯一出口 + `run_line` | ✅ `60ee61b` |
| 3 | `kshell_v2_script`: 游标 + 行读取 + 内存仓 + 单端口镜像 + 选择链接线 | ✅ `7bb9643`（TCG/KVM 各跑通一轮） |
| 4 | `initramfs_config.json` + `scripts/kshell/smoke.txt` + `Tools/kshell-ci/run-script.sh` | ✅ `b497a9f`（stock QEMU TCG/KVM 皆 OK） |
| 5 | 默认前端切到 `4` + 打包空默认脚本 `/scripts/boot.txt` + 空脚本降级 SCREEN | ✅ `HEAD`（§8.1 第二步；独立 commit） |
| 6 | 文档定稿（本文转 spec）+ CI 入口改走 SCRIPT | ⏳ 编译+测试+冷却后 |

每一跳都必须能过 g++ 编译（§7.4）。第 4 跳的判绿结果见 commit message（两轮都是
`status=OK lines=16 cmds=7 failed=0 unknown=0`）。第 5 跳仍需 KVM/TCG 各再跑一轮
**默认配置**（不后补任何键）后才算转正完成。

---

## 11. 待拍板（❓）

> 已拍板（2026-11-25，移出本节）：`review` **不覆盖** flush 结果；内存仓上限
> **不做成旋钮**；ABORT **照常 RESET**；真机 **不允许 `NONE`**（强制改判 `RESET`）。

> 已落地（2026-11-25）：回调名定为 `position` / `on_end`；收尾入口定为
> `kshell_v2::run_line()`；逐条 `##SCRIPT_FAIL` 标记**不做**（失败信息已由
> 插桩记录 + `##SCRIPT_DONE##` 的计数覆盖，再加一条标记只增加串口噪声）。

1. 是否提供"审查期间按键取消复位"的口子（当前不做）。

> 已拍板（2026-11-25）：§8.1 第二步**按 B 办** —— 默认前端 = SCRIPT，默认脚本
> `/scripts/boot.txt` 只有注释（空脚本），空脚本 → 工厂不可用 → 降级 **SCREEN**。

---

## 12. 已知坑（实现前先读）

- **initramfs 文件没有 NUL 终止**。任何字符串函数都会越界读到下一个文件。全程
  有界游标，长度只认 `initramfs_lookup` 返回的 `size`。
- **资产表指针只在 `read` 与 `deal` 之间有效**。必须自拷 `movable_file_entry_t`；
  且**不要 deal** `initramfs movable`（r8169 固件等消费方也在读）。
- **日志卷在 boot 就挂载并持租约**。KVM/TCG 下 `finish=NONE` 会钉住卷（§7.4）；
  真机由 `g_env == ENV_BARE_METAL` 强制改判 `RESET`，不会出现这个状态。
- **`reset` 会重启机器**。CI 里 `finish=RESET` 会变成重启循环，除非宿主在
  `##SCRIPT_DONE##` 处停止。别把 `##SCRIPT_DONE##` 放在 reset 之后——那时已经打不出来了。
- **`reset` 的 handler 永不返回**，必须是收尾序列的最后一条；`log flush` 在前。
- **`reset` 的自身输出不会落盘**：它先 `shutdown_finalize()` 再返回，而落盘发生在
  命令边界（handler 返回之后）。它的结果靠 `polling_puts` / 屏幕横幅保证可见。
- **`s_line` / `s_slice` 是核心单例**：`run_line` 只能在主循环出口调用，不能在
  handler 内部重入。
- **屏幕工厂会清屏并要求 i8042 存在**（`kshell_v2_screen.cpp` 的能力检查）。
  `echo=SCREEN` 但工厂返回 nullptr 时，该端口静默降级为"不打印"——**不会自动改投串口**，
  这是已知限制，不是 bug。
- **`outb(0xE9, ...)` 只在 QEMU/KVM 的 isa-debugcon 有意义**；真机上写了无害但没输出。
- **token 写错的落点分两类**（`apply` 判非法 → 保持编译期默认并计入 invalid）：
  `echo` / `review` 写错会静默变 `NONE`（没有可见输出）；`finish` 写错会静默变
  `RESET`（机器会复位——这是为了日志资产的刻意选择）。
  boot.cfg 拼错时用串口上的 `##SCRIPT_BEGIN##` / `##SCRIPT_DONE##` 反查；别指望
  "写个近似值也能按你的意思跑"。
- **默认前端就是 SCRIPT**，默认脚本 `/scripts/boot.txt` 是**只有注释的空脚本**：
  → 工厂判不可用 → 选择链落到 SCREEN。要让某次启动真正跑脚本，必须给该文件加
  命令行或在 boot.cfg 里把 `kshell.script.path` 指到别的文件。
  **空脚本 ≠ 零命令脚本**：后者会在真机 EOF→RESET→重启循环。
- **串口标记不受旋钮影响**：`##SCRIPT_BEGIN##` / `##SCRIPT_DONE##` 无条件打，
  否则 CI 又会退化成"靠超时判绿"（宪法 §八）。

---

## 13. 与现有文档的关系

- `MAGIC_BP_FRONTEND.md`：交互式 CI 前端；本文的 `##SCRIPT_DONE##` 与它的
  `req_kind` 协议互不相干，两者可并存于同一镜像（由 boot.cfg 二选一）。
  **默认值迁到 SCRIPT 后（§8.1），它降为"需要宿主逐条注入 / 看现场"的特殊工具**，
  不再承担日常回归；迁移时要在它文档开头补一行定位说明。
- `SCREEN_FRONTEND_SPEC.md`：屏幕端口复用其工厂；脚本前端不改 ShellScreen 的分层。
- `kshell_v2/README.md`：框架总述；本文只增量描述 SCRIPT 前端与两个新 ABI 字段。
- `Docs/CICD/kshell_magic_port.md`：魔法断点 CI 流程；脚本 CI 流程按 §9.2 独立成线，
  并且将是默认 CI 线（不需要 patched QEMU / gdb）。
