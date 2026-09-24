# kshell_v2 —— 内核 Shell（重构版）

> 状态：2026-09-19 落地（骨架 + 命令适配 + CI 前端 + 选择/降级接线），5 个 commit（`aaa5e61`…`e79c8ca`）。
> 老 `kshell`（`src/utils/kshell.cpp`）降格为 PoC 原型，逐步被架空。

## 1. 是什么

内核态交互式 Shell 的重构版：**核心逻辑与「输入/输出手法」彻底解耦**，让同一套核心能被
键盘+屏幕 / 以太网 / **魔法断点+gdb（CI）** 等多种前端复用。只复用老版的数据结构
（`line_t`/`token_t`/`RBTree`），逻辑全部重挂。

## 2. 形态：纯静态类

`src/include/util/kshell_v2.h` / `src/utils/kshell_v2.cpp`。无实例。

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
- 已重挂：mem（14）/ interrupt（2）/ x86（14）。**未重挂**：i8042 / pcie / nvme / firmware。

## 8. 已落地文件

- 头：`util/kshell_v2.h`、`util/exec_log_slice.h`、`util/kshell_v2_ci.h`、`util/kshell_v2_frontends.h`、
  `arch/x86_64/abi/debug_cap.h`
- 源：`utils/kshell_v2.cpp`、`utils/exec_log_slice.cpp`、`utils/kshell_v2_ci.cpp`、
  `utils/kshell_v2_frontends.cpp`、`utils/debug_cap.cpp`
- 测试：`tests/exec_log_slice_test.cpp`（发烟）、`tests/kshell_v2_framework_test.cpp`（框架集成，37 ok）
- 启动选择：`kthread_ymir.cpp` 按 `boot_cfg.kshell.frontend` ⊕ 能力门选前端

## 9. 待办

- 旧 kshell 完全退场；i8042/pcie/nvme/firmware 重挂；SCREEN / SPDB_NET 前端。
- `kshell_v2::stats()` 曾缺定义（已补：`src/utils/kshell_v2.cpp`）。

相关：魔法断点 CI 前端见 `MAGIC_BP_FRONTEND.md`；**SCREEN 前端（执行层）**见 `SHELLSCREEN.md`（draft，含已决策/待决策）；CI 工具链与用法见 `../CICD/kshell_magic_port.md`。
