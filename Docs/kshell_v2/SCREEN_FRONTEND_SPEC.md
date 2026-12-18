# SCREEN_FRONTEND_SPEC —— kshell_v2 的 SCREEN（键鼠+屏幕）前端规格

> 本文件是**规格锚点**，不是设计文档：只记"已拍板的决定"和"未决的口子"，
> 实现细节见 `kernel/src/include/shell/shell_screen.h`（行 3.0–3.6 契约）与
> `kshell_v2.h`（前端接口）。规格以本文为准；实现与本文不符时，**先改本文再改代码**。
>
> 2026-09-24 定稿。
> 2026-12-18 增补 §2.2（0xE9 镜像通道），并同步 §0 / §6.1 / §7 / §8 的镜像细则。

---

## 0. 定位与接口

SCREEN 前端 = `kshell_v2_frontend` 的三个回调 + 一份 io_ctx：

| 端口 | 回调 | 归属 |
|---|---|---|
| 输入 | `get_line(in_ctx, buf, cap)` | 行编辑器（含光标闪烁、历史） |
| 输入 | `confirm(in_ctx, cmd_name)` | 危险命令校验（策略完全归前端） |
| 输出 | `emit_one_run(out_ctx, run)` | 日志整片倾倒到 ShellScreen |

- **三个回调同时是 0xE9 的镜像点（2026-12-18 拍板，见 §2.2）**：
  上屏的同一串字符再逐字节 `outb(ch, 0xE9)` 发一份，供 human 巡检脚本实时抓取。
- **单 `io_ctx`**：`in_ctx == out_ctx` 指向同一个 `kshell_v2_screen_ctx`。
  理由：`confirm` **只收 `in_ctx`**（无 out_ctx），而 SCREEN 的 confirm 要"边读键边画挑战"
  → 必须能从 in_ctx 摸到屏幕；单 ctx 同时顺带共享 `read_seq`（订阅游标），
  **避免 get_line / confirm 各持一份 static 互相抢事件**（老 `kshell.cpp` 就是这个坑）。
- 生命周期：静态/全局对象，活得比 kshell 线程久。

### 1. 分层

四层不变（`shell_screen.h`）：`RawFB_t` → `vFB` → **`ShellScreen`** → `textConsole`。
本前端站在 **ShellScreen 之上**，不越层直接碰 RawFB。

### 2. 接线（按"不过度设计"处理，待落地）

- 前端工厂：`kshell_v2_screen_frontend()`（对齐 `kshell_v2_ci_frontend()`），
  填 `kshell_v2_frontends.cpp` 里目前返回 nullptr 的 `SCREEN=1` 分支。
  **组装自包含（2026-09-24 拍板）**：工厂一次性完成 ShellScreen 构造（主 FB）→
  head=5 → **整屏清零（`clear_screen(BG)`）** → `read_seq` 对齐 publish → 静态前端填充；
  幂等、失败返 nullptr（选择链自动降级）；ymir 只管 spawn（不为 SCREEN 加专属分支）。
  **清零纪律（2026-09-24 拍板）**：进会话（打印 kshell）之前必须先把整块 `front_end`
  全幅清零——不信任任何残留（固件文本 / 上游 kout / 热重启没清的 VRAM）；清零是
  会话语义的**显式契约**（`clear_screen`），不靠构造副作用“顺便”完成。
- 启动：`kshell.frontend=SCREEN`（boot.cfg 键）→ `creat_kthread(main_loop, &frontend)`。
  ⚠ SCREEN 生效时**不落 kout 日志**（见 2.1：kout 绕过去；textConsole 尚未架空前会碎屏）。
- 字体 blob（unifont plane0.bin 2MiB）、RawFB 选哪块（主屏 / vFB）、
  —— **落点选择，不开规格讨论**（用户裁定：不过度设计）。

### 2.1 与 textConsole 的关系（2026-09-24 拍板：互斥，非落点）

**不存在"textConsole 是否并行输出"这个选项**——两者对同一块 RawFB **互斥**：

- `textConsole` 只在 **early 时刻短暂**占领主 FB（`UEFI_inherited_gop_fb`）：
  boot 期文本输出，使命结束即退场。
- `shell_screen_t` **初始化时即私定** `cfg.front_end`（私有绑定、终身不换）
  → 初始化 = 对该 RawFB 的**长期接管**。
- 同一块 RawFB 不允许两个画者共存：**SCREEN 前端起，textConsole 让位**，
  不再向该 FB 输出。
- **kout 特意绕过去（2026-09-24 拍板）**——它是等着被架空的东西；
  **前端打印只上 ShellScreen，完全不经 kout**。不为 kout 设计输出通道，
  也不存在 mask/unregister 的让位编排（那是架空 kout 时的另一个故事）。
- *未决见 §10.4*：接管之后 panic 是否允许 textConsole 反抢覆盖。

> ⚠ 上面"只上 ShellScreen"说的是**画面**：0xE9 是字节级旁路（§2.2），既不经 kout，
> 也不是第二个画者，不参与本节的 RawFB 互斥。

### 2.2 0xE9 镜像通道（2026-12-18 拍板：硬编码，不开旋钮）

**动机**：human 巡检脚本要**实时**看到 kshell 日志。屏幕是 GOP 画面，宿主脚本读不到；
QEMU/KVM 的 `isa-debugcon`（`iobase` 默认 233 = `0xE9`）是**纯输出字节流**，
宿主侧用 `-debugcon file:` 接得住，且**真机上 0xE9 是保留 I/O 口，写了无副作用**。

**决定**：

- **三个回调各自把字符流逐字节 `outb(ch, 0xE9)` 发一份**，与上屏内容**同源**：
  上屏打什么，0xE9 就发什么（细则见下表）。
- **硬编码**：不加 boot.cfg 旋钮、不复用 SCRIPT 前端的 `kshell_script_sink_t` 枚举。
  要关就改代码——省一个旋钮比省一次改代码更值（用户裁定）。
- **换行统一 `\n` → `\r\n`**，与 `kshell_v2_script.cpp::sink_newline()` 的 DBGCON
  分支一致：巡检脚本按行读、裸终端 `cat` 都不叠行。已经是 `\r\n` 的不重复插 `\r`。
- **不回显逐键**：`get_line` 只在**提交时**写一行；插入 / 退格 / 历史翻阅的中间态
  不进 0xE9（纯噪声，巡检只关心"敲了什么、打出了什么"）。
- **是旁路，不是第二个输出后端**：不经 `kout`、不经 ShellScreen、不参与 §2.1 互斥；
  只是在上屏的同一处顺手 `outb`，因此**不改变任何屏幕行为**。

| 回调 | 0xE9 上写什么 |
|---|---|
| `get_line` | **仅返回 `>0` 时**：`kshell> ` + 整行 + `\r\n`；空行(`0`) / 终止(`<0`) **不写** |
| `confirm` | 挑战行 `retype '<name>' to confirm: `（**不带换行**，与屏幕同文）→ 每次 Enter 后 `<应答串>\r\n` → 不匹配且还有重试：`mismatch (n/3)\r\n` + 重画挑战 → 终局拒绝时补 `confirm failed: 3 mismatches, denied\r\n`（与 `head_error` 同文）；输入过长补 `confirm input too long\r\n` |
| `emit_one_run` | 每条记录 `<seq> <ts_us> <LVL> ` + body；记录不以 `\n` 结尾时补一个换行（与屏幕一致，保证 0xE9 上一条记录独占一行） |

**宿主侧接线**（不在本前端职责内，登记在此以便考古）：
`vm_launch_scripts/human_launch.sh` 先 `mkfifo` + 后台 `cat` 开读端，再把
`-debugcon file:<fifo>` 交给 `scripts/vm_qemu_args.py` —— 0xE9 字节流因此直通脚本
stdout；**stdout 之后再重定向到哪里，由设计方另行决定**。

---

## 3. 输入层

### 3.1 输入源（已拍板）

**直取 `ps_2_keyboard_event` 原始缓冲区**（i8042 事件环）：

- 环：一页 256 条 × 16B，只读别名 `i8042_event_ring_readonly_view`；
  **没有 batch 读**，用 `i8042_read_event_by_seq(seq)` 单条推进（`read_seq` 存 ctx）。
- `kbd_char_event` / `text_input_event` **不用** —— 老 kshell 的老臣，等着被淘汰。
- 代价（接受）：**翻译表由前端自己造**（原 `i8042_text_input_subscriber` 的活）：
  字母表 / 非字母符号表 / 小键盘表 / 控制键表 / 双类型键。

### 3.2 事件处理

| 字段 | 处理 |
|---|---|
| `action == make` | 一次按键 |
| `action == repeat` | **长按重复 → 当普通按键**（驱动已标 `key_down_state`，白送） |
| `action == break_` | **忽略**（松键不产生行为） |
| `modifiers` | SHIFT/CAPS/NUM 每事件自带，前端**不维护状态**；CTRL/ALT 无用（见 3.4） |
| `flags & extended_e0` | 扩展键（方向/Home/End/Del/Ins/PgUp/PgDn/小键盘回车） |
| `flags & overflow_drop` | **见 3.5** |

### 3.3 小键盘（A-2，已拍板）

- **Num-on → 数字**（`0-9` `.` `+` `-` `*` `/`）。
- **Num-off → 方向键 / Home / End**（E0 扩展语义）。
- **两种都要**；整块右侧小键盘必须可用。

### 3.4 字符集

- **只接受 ASCII（1 字节）**；**不搞中文全角输入**。
- 无 **Ctrl 中断键**（Ctrl+C/Ctrl+D 全不做）——kshell_v2 走主线程直接执行，
  且内核线程尚无信号系统。

### 3.5 环溢出（A-1，已拍板）

`overflow_drop`（兼容位，生产者 2026-09-24 起不再置位）或 `read_seq` 与 publish 断层时：

1. **丢弃**（不回放陈旧事件）；
2. **报错渲染在头部**（`head_line_idx` 区，见 §5）；
3. **跳到 publish 继续跑** —— 前端不死、不阻塞。

---

## 4. 定时：光标 1s 闪烁

**方案 (a)（已拍板）**：轮询——`kthread_sleep(小步长)` + `i8042_read_event_by_seq`；
到点翻转光标状态。**不为闪现去升级"带 timeout 的 block"**，不引入新调度 API。

---

## 5. 屏幕布局

- **`head_line_idx = 5`**（5 行头部固定区 = HUD）——行分配（2026-09-24 16:52 拍板，替代原「只放错误」）：

| 行 | 内容 | 色 | 刷新时机 |
|---|---|---|---|
| 0 | 错误行：环溢出 / 行超宽 / confirm 拒绝 | 红 | 进会话整屏清零后即为空；出错即画（覆盖式） |
| 1 | greeting（中文/全角渲染自检文案） | 白 | 工厂 init 一次（静态） |
| 2 | kshell_v2 计数快照 `ln/cmd/fail/unk/parse/deny/runs/rec`（`kshell_v2::stats()`） | 浅灰 | get_line / confirm / emit 入口 |
| 3 | 前端状态 `[state BOOT/INPUT/CONFIRM/LOG]` + kbd 环观测 `pub/ovf/perr` | 青 | 同上（状态切换点） |
| 4 | 分隔线 + 构建戳（`__DATE__ __TIME__`，多轮迭代辨镜像） | 暗灰 | 工厂 init 一次（静态） |

  - 状态刷新落点 = main_loop 串行三步的回调入口本身（get_line/confirm/emit）——
    **无并发、无额外定时器**（提示：head 不参与滚动，body 冲不掉它）。
  - head 仍**不放会话滚动正文**（body 专有）；greeting 只用 BMP 中文（4 字节 emoji 不支持）。
  - 行 2/3 刷新一律 `scroll=false` 定点 + `clear_to_eol`，不碰行 0（错误保留到下次覆盖）。
- **body（滚动区）= 会话逐字稿**：提示符行 + 命令输出，随 emit 上滚。
- **提示符行 = 普通体段行**（**不是**独立 footer 第三区）：
  每次 `get_line` 打印提示符前缀，**之后的行编辑就地进行**（`scroll=false` 定点重绘）。
  ShellScreen 层的内部状态机自行维护当前编辑行。
- 布局上**不担心"输出冲掉输入行"** —— `main_loop` 串行（get_line → execute → emit），
  **无并发**，不过度设计。

### 提示符

- 字符串：**`"kshell> "`**（**硬编码**在前端）。
- 颜色：**黑底白字**。
- 每次 `get_line` 打印一次；不计入光标列。

---

## 6. `get_line` 行编辑器

### 6.1 接口语义

- `buf`（`kshell_v2_cfg::LINE_MAX = 4096`）**由核心给**，编辑器直接往里写；
  编辑态（`len` / `cursor` / `history` / `read_seq`）放 `io_ctx`。
- 返回：`>0` 行长 / `0` 空行（核心 `n==0 → continue`）/ `<0` 请求终止会话。
  **空回车 → 返回 0**（= 空行语义）。
- 提交时把编辑行写进 `buf`；历史条目同时入库。
- **0xE9 镜像（§2.2）**：仅在返回 `>0` 时写 `kshell> ` + 整行 + `\r\n`；
  空行（返回 0）与终止（返回 `<0`）不写。**逐键回显不镜像**。

### 6.2 键位表（已拍板，写死）

| 键 | 行为 |
|---|---|
| 可打印 ASCII | 插入到光标处（**只有 insert 模式，无 overwrite**） |
| Backspace | 删光标前一格 |
| Delete | 删光标处一格 |
| ← / → | 光标左 / 右 |
| Home / End | 行首 / 行尾 |
| ↑ / ↓ | 历史条目上 / 下 |
| **Enter** | 提交（写 `buf` + 入历史 + 返回长度） |
| **Tab** | **首词命令名补全 / 非首词路径参数补全**：0 个匹配保持不动；1 个匹配首次 Tab 即补全（命令名补空格；目录路径补 `/`、普通文件补空格）；多个匹配先补到最长公共前缀，同一前缀**再按一次 Tab** 在下一行打印全部匹配并重画提示符行。路径参数按会话 cwd / 前缀目录 `vfs_getdents` 枚举 dentry，默认隐藏 `.` 开头项（输入前缀以 `.` 开头时显示）；候选列表按类型着色（目录亮蓝、软链接亮青、可执行亮绿等） |
| **Ins** | **no-op**（不做 overwrite，就忽略） |
| **Esc** | **丢弃整行、清行、不计入历史** |
| Ctrl+C / Ctrl+D | **不存在**（见 §3.4） |
| 长按 repeat | 按普通键处理 |

### 6.2.1 Tab 候选列表（2026-12-18 增补）

- 多个候选时第一次 Tab 只补到最长公共前缀（若无法延长则保持不动），并处于
  “待列候选”状态；同一编辑位置再按一次 Tab 打印全部匹配命令/路径候选。
- 路径参数补全支持相对 cwd 名字与带目录前缀的路径（如 `ls /tests/`、`cd a/b`）；
  目录候选唯一补全追加 `/` 且不入空格，软链接指向目录同样按目录处理。
- 打印位置在编辑行下一行（体段滚屏语义），空两个格分隔；原编辑行保留为普通行
  （去掉光标反色块），候选行后重画 `kshell> ` 提示符并在新行继续编辑原 buffer。
  路径候选按条目类型着色（与 `ls` 同一套类型色：目录/软链接/可执行/FIFO/socket/设备）。
- 候选列表属于逐键编辑中间态，不进 0xE9 镜像（与 §2.2 逐键不回显口径一致）。

### 6.2.2 未知命令反馈（2026-12-18 增补）

- `get_line` 提交非空行时，取首词检查是否为已注册命令（`exit` 视作已知）；
  未知命令记入 `io_ctx`，等本轮 `emit_one_run` 倾倒完切片后补打红色反馈。
- 反馈正文（`ERR_FG` 红字，进 body 会话逐字稿并同步 0xE9 镜像）：
  `未知命令: <name> —— 该命令不存在（输入 help 查看全部命令）`；
  有相似命令时追加一行 `猜你想打: <a> / <b> / <c>`（最多 3 个，按 Levenshtein
  编辑距离排序，阈值随词长放宽）。
- 仅 SCREEN 前端行为；核心 `execute()` 与统计计数不变。

### 6.3 超宽拒绝（已拍板）

输入长度达到 `cell_width`（一行放不下）时：**拒绝继续输入**，
**不折行、不横滚**；**错误信息渲染在头部 5 行区**。
（配套：`LINE_MAX=4096` 只是核心上界，实际有效输入宽度受 `cell_width` 约束。）

### 6.4 光标

- 形态：**反色块**（fg/bg 交换）盖住待插入位置的字符。
- 闪烁：**on/off 各 500ms**（周期 1s）。
- 行尾无字符时：闪**空格块**（背景块闪烁）。

### 6.5 历史记录条目（已拍板）

- **叫"历史记录条目"**；**动态分配数组**（不硬编 bss 白占内存，且不需要时可不构造）。
- **上限 128 条**。
- **连续重复去重**（与最近一条相同则不入库）。
- **任意编辑即退出浏览态**，并把浏览出的条目**升格为正式 buffer**（可改、可再入库）。
- 作用域：本次会话内跨 `get_line` 持久；重启即清。
- *未决*：↑ 到最早 / ↓ 到最新再按时，**循环还是夹紧**（默认倾向：夹紧）。

---

## 7. `confirm`（SCREEN 前端策略）

核心 `execute()` 已把提示**中立化**（`kshell_v2.cpp`）：

```cpp
"[kshell_v2] DANGEROUS: %s — awaiting confirmation"
```

**校验策略完全归前端**，核心只拿 bool。SCREEN 的策略（已拍板）：

- **要求用户再打一遍命令名**（不是 yes/no）。
- 匹配：**最简、大小写精确、不接受前后空格**。
- **重试 3 次**（第 3 次仍错 → 拒绝）。
- **支持 Backspace**（打错了能改）。
- 输入形态：**光标只在尾巴**，**无闪烁**（与 get_line 自然相似，但刻意省去闪烁）；
  **必回显**；**Enter = 一次校验结束的标志**，校验缓冲区拿去做精确匹配。
- 不刻意复用 get_line 编辑器（无光标移动、无历史）。
- 挑战文案（如 `retype '<name>' to confirm:`）**由本前端自己画**（核心只发中立提示）。
- **0xE9 镜像（§2.2）**：挑战行（不带换行）→ 每次 Enter 后 `<应答串>\r\n` →
  不匹配且还有重试时 `mismatch (n/3)\r\n` → 终局拒绝补 `confirm failed: 3 mismatches, denied\r\n`；
  输入过长补 `confirm input too long\r\n`。**逐键回显不镜像**。

---

## 8. `emit_one_run`（日志倾倒）

- **直接打印整片切片**（`record_count()` / `for_each()` 只读遍历）。
- **前缀**：`<seq> <ts_us> <LVL> ` + body —— 要打 **seq / ts_us / level**，
  因为那是**实时执行时刻的时序**。
- `body` 可含 `\n`（多行记录）→ 走 `print(..., scroll=true)`。
- **大 run：直接滚**，挤掉之前的，**没有任何迟疑** —— 有 kshell 日志环兜底。
- **翻页（PGUP/PGDN 接持久环）：本版不做。**
- **0xE9 镜像（§2.2）**：每条记录的 `<seq> <ts_us> <LVL> ` 前缀 + body 逐字节再发一份，
  记录不以 `\n` 结尾时补换行——与屏幕**同序同文**，`\n` 统一转 `\r\n`。
- **body 内 SGR（2026-12-18 增补）**：body 可携带最小 ANSI SGR 前景色序列
  （`ESC [ ... m`，支持 0/1/22/30-37/39/90-97）；SCREEN 渲染时解释为每段前景色，
  ESC 序列本身不上屏。`0` 复位回该记录级别色；未知/非法序列忽略、不画 ESC。
  **0xE9 镜像保留原始字节**（不剥离 SGR），宿主日志终端据此复现颜色。
- 级别 → 颜色映射（色值 `0xAARRGGBB`，与 `RawFB_t` BGRA8888 对齐；**可调整**）：

| level | 颜色 | 色值 |
|---|---|---|
| FATAL | 亮红 | `0xFFFF4040` |
| ERROR | 红 | `0xFFFF7070` |
| WARNING | 黄 | `0xFFFFD040` |
| NOTICE | 青 | `0xFF60D0D0` |
| INFO | 浅灰 | `0xFFD0D0D0` |
| 未知 | 白 | `0xFFFFFFFF` |

---

## 9. 依赖的 ShellScreen 新原语（已实现）

`shell_screen.h/.cpp` 新增：

```cpp
void fill_cells(Vec2i from, int cols, uint32_t cp, uint32_t fg, uint32_t bg);
void clear_to_eol(Vec2i from, uint32_t bg);   // = fill_cells(from, cell_width-from.x, ' ', bg, bg)
```

- **碾过哨兵**（含全角右槽 `~0`）；两端切断的全角配对由私有 `break_wide_pair()`
  自动解开（与 `print` **共用一份逻辑**）——全角打印必须碾过去。
- **清空格契约：`fg == bg`**；复位码点**内部硬编码空格 `U+0020`**
  （`clear_to_eol` 外部不传 cp；要填别的字用 `fill_cells` 传 cp）。
- 行编辑器重绘路径：`scroll=false` 定点打印 + `clear_to_eol` 擦尾巴。
- *未决*：`shell_screen_t(cfg, fg, bg)` 与 `head_line_idx_update(new_idx, fg, bg)` 的
  **`fg` 入参已成死参**（空格不显字形），是否删签名待定。

---

## 10. 未决清单（待拍板）

1. 历史 ↑↓ 到边界：**循环 vs 夹紧**（默认倾向：夹紧）。
2. ShellScreen ctor / `head_line_idx_update` 的 **`fg` 死参删不删**。
3. *（承接 SHELLSCREEN.md）*：`plane_choose` 语义（预留恒 0 vs 真解 4 字节）。
4. ShellScreen 接管主 FB 之后，**panic 是否允许 textConsole 反抢**
   （`panic_write` 仍指 textConsole，panic 时覆盖 ShellScreen 画面：
   算应急违约还是允许的终局覆盖）。

---

## 11. 与既有文档的关系

- **`SHELLSCREEN.md`**：ShellScreen 层（渲染/字体/网格）的文档；
  允许暂时**撕裂不同步**（2026-09-24 裁定"文档撕裂是必须被允许的状态"），
  用户态测试跑通后再回写同步。本文不替代它。
- **`kshell_v2.h`**：接口权威。本文只补"SCREEN 这一家前端"的策略与布局。
- **核心危险提示文案已中立化**（`kshell_v2.cpp`），老 `kshell.cpp`（v1）与
  `kshell_v2_ci.h` 的 yes 语义**不在此改动范围**。
