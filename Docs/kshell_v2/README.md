# kshell_v2 —— 内核 Shell（重构版）

> 状态：2026-09-19 落地（骨架 + 命令适配 + CI 前端 + 选择/降级接线），5 个 commit（`aaa5e61`…`e79c8ca`）。
> 老 `kshell`（`src/utils/kshell.cpp`）降格为 PoC 原型，逐步被架空。

**前端规格**：`MAGIC_BP_FRONTEND.md`（魔法断点 CI）、`SCREEN_FRONTEND_SPEC.md`（键鼠+屏幕）、
`SCRIPT_FRONTEND_DRAFT.md`（initramfs 顺序脚本；草案，非契约）。

## 1. 是什么

内核态交互式 Shell 的重构版：**核心逻辑与「输入/输出手法」彻底解耦**，让同一套核心能被
键盘+屏幕 / 以太网 / **魔法断点+gdb（CI）** 等多种前端复用。只复用老版的数据结构
（`line_t`/`token_t`/`RBTree`），逻辑全部重挂。

## 2. 形态：纯静态类

`src/include/util/kshell_v2.h` / `src/kshell_v2/kshell_v2.cpp`。无实例。

对外接口：
```cpp
static void* main_loop(void* arg);                                  // 会话主循环（ymir 派生）
static kshell_v2_stats stats();                                     // 只读计数器
static KURD_t command_register_table(const kshell_v2_cmd_t*, size_t); // 表批量注册
static KURD_t command_register(const kshell_v2_cmd_t*);             // 动态增（模块时代）
static KURD_t command_unregister(const char* name);                 // 动态删
```

其余一切（命令红黑树 / 会话持久环 / 切片 / 解析缓冲…）全 private。

## 3. 三步走死循环

```
输入 read_line()  →  执行 execute()  →  输出 commit_and_emit()
```

- **输入**：经前端 `get_line(in_ctx, buf, cap)` 取一行（行编辑/历史/补全归前端；核心不碰键盘）。
- **执行**：`parse_line`（原地分词，bin/hex/dec 识别）→ 查红黑树 → 风控 →（危险命令经前端确认）→
  `handler(line, exec_log_slice& out)`。**命令只往切片 `print` 业务日志，不碰任何 I/O。**
- **输出**：① `commit_slice_to_ring()` 把切片灌进**会话持久环**；② `emit_slice_to_front()`
  把**整片切片**交给前端（`emit_one_run(out_ctx, const exec_log_slice*)`）。

> **命令审计条目（2026-11-30）**：核心在 `s_slice->reset()` 之后、`execute()` 之前，
> 把本轮【实际执行的完整命令原文】作为一条 `NOTICE` 记录写进切片：
> body = `[cmd] <原文>`。`position` 只回答"死在哪一行"，命令正文必须和它的输出
> 同属一条 run，才能随 `commit → 原始环 → 落盘回写` 一起留下来，否则日志卷里只有
> 输出、没有"这条输出是谁产生的"。原文在 `read_line()` 里、`parse_line` 就地分词
> **之前**拷出（`g_cmd_text`），所以参数与空白都是用户/脚本写的那一版。
> `run_line()`（`log flush` / `reset` 等收尾命令）走同一个 `log_command()`，
> 收尾命令同样可审计。所有前端（SCRIPT / CI / SCREEN / SpDB）自动获得该条目。

终止：内建 `exit` 或前端 `get_line` 返回 <0。

## 4. 双层日志

| 层 | 类型 | 回绕 | 用途 |
|----|------|------|------|
| 会话持久层 | `DmesgRingBuffer_v2`（kshell 专用，64 KiB `.bss`） | **允许** | 跨命令的会话日志（归档） |
| 命令输出 | `exec_log_slice` | **不允许**（信息完整优先） | 一次命令运行的完整输出 |

每条命令运行前：`s_slice.reset(s_ring->get_soul()->accumulate_record_count)` —— 切片 seq 继承
会话环条目计数，两层的记录共享同一套单调序号。

## 5. exec_log_slice（`src/include/util/exec_log_slice.h`）

- **链表**（非定容环）：每记录一次 `operator new`，节点用**变长尾(FAM)**（`sizeof(node)=24B`）。
- **无锁**：单线程 by construction（禁跨线程 / IRQ 触碰）。
- 公开：`print(level, fmt, ...)`（写）、`record_count()` + `for_each(cb, ud)`（只读遍历）。
  private：ctor/dtor/reset/head（friend `kshell_v2`）。
- 单条超 `LOG_LINE_MAX`(1024) → 行尾补 `...[truncated]`。
- 遍历产出 `exec_log_record{seq, ts_us, len, level, body}`（`body` 仅遍历期有效）。

## 6. 前端 ABI（`kshell_v2_frontend`）

```cpp
struct kshell_v2_frontend {
    void* in_ctx;
    int  (*get_line)(void* in_ctx, char* buf, size_t cap);   // >0 行长 / 0 空行 / <0 终止
    bool (*confirm)(void* in_ctx, const char* cmd_name);     // 危险命令 yes/no（核心已 emit 提问）
    void* out_ctx;
    void (*emit_one_run)(void* out_ctx, const exec_log_slice* run);  // 整片输出
    const char* name;
};
```
**输入/输出各自独立 ctx**（分离式可退化为共用式，反之不成立）。`confirm` 为 nullptr → 一律拒绝。

## 7. 命令注册：运行时红黑树为唯一事实（两条腿）

- ① 表批量：模块自带 `static const kshell_v2_cmd_t ...[]` + 在 `register_builtin_commands()`
  里 `command_register_table(...)`。
- ② 动态：模块时代 `command_register`/`command_unregister`。
- 已重挂：mem（14）/ interrupt（2）/ x86（14）/ i8042（5）/ vfb（1）+ 内建 `help`。
  **未重挂**：pcie / nvme / firmware。

## 7.1 help 命令与中文帮助文本（2026-09-24）

- `help`（无参）：列出所有已注册命令（按 name 字典序，每行 `名称 / 风险 /
  需二次确认 / 简述`；风险列 = `SAFE`/`WARNING`/`DANGEROUS`，确认列 = `yes`/`no`）。
- `help <命令名>`：arg0 标记目标命令，**在命令红黑树里查到该节点**后，打印它的
  简述/风险级/用法/详细说明。未注册 → 警告 + `R_NOT_FOUND`。
- 帮助文本与注册解耦：集中放在 `utils/kshell_v2_help_texts.cpp`（`kshell_v2_help_t[]`，
  name → `usage`/`detail`，全中文，多行用 `\n`）；契约头 `include/shell/kshell_v2_help.h`。
  注册时 `command_register()` 按 name 回填进 `kshell_v2_cmd_t.usage/detail` 指针
  → 信息随节点入红黑树（表里没有则保持 nullptr）。
- 打印侧：`cmd_help` 按 `\n` 逐行拆成独立 record（防单条超 `LOG_LINE_MAX` 截断）；
  \% 不需要转义（一律走 `%s` 参数位）。

## 8. 已落地文件

- 头：`util/kshell_v2.h`、`util/exec_log_slice.h`、`util/kshell_v2_ci.h`、`util/kshell_v2_frontends.h`、
  `arch/x86_64/abi/debug_cap.h`
- 源：`utils/kshell_v2.cpp`、`utils/exec_log_slice.cpp`、`utils/kshell_v2_ci.cpp`、
  `utils/kshell_v2_frontends.cpp`、`utils/debug_cap.cpp`
- 测试：`tests/exec_log_slice_test.cpp`（发烟）、`tests/kshell_v2_framework_test.cpp`（框架集成，37 ok）
- 启动选择：`kthread_ymir.cpp` 按 `boot_cfg.kshell.frontend` ⊕ 能力门选前端

## 9. 待办

- 旧 kshell 完全退场；i8042/pcie/nvme/firmware 重挂；SCREEN / SPDB_NET 前端。
- `kshell_v2::stats()` 曾缺定义（已补：`src/kshell_v2/kshell_v2.cpp`）。

相关：魔法断点 CI 前端见 `MAGIC_BP_FRONTEND.md`；**SCREEN 前端（执行层）**见 `SHELLSCREEN.md`（draft，含已决策/待决策）；CI 工具链与用法见 `../CICD/kshell_magic_port.md`。
