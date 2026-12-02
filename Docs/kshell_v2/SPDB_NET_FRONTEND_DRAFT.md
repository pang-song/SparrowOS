# SPDB_NET 前端设计草案（kshell over Ethernet / SpDB）

> 状态：**draft**（设计方拍板前随时可改，不承诺与代码一致）
> 建立：2026-12-02
> 关联：
> - 帧头契约 `src/include/net/spdb/spdb_frame_common.h`
> - 前端接口 `src/include/shell/kshell_v2.h`（`kshell_v2_frontend`）
> - 选择链 `src/utils/kshell_v2_frontends.cpp`
> - SpDB 槽环 `src/include/net/spdb/spdb_rx.h`（当前仍绑 e1000e）
> - 同构先例 `Docs/NIC_I219/e1000e_rx_formal_draft.md`（驱动 sink 收口）
> - RX 侧实验记录 `Docs/r8169/rx_d2_draft.md`

---

## 0. 一句话

把 kshell_v2 的输入/输出端口接到以太网：tester 发**命令帧**，SUT 执行后按
`exec_log_slice` 逐条发**日志帧**，最后补一条 **run_end**；前端就是
`kshell_v2_frontend` 的三个回调 + 一个收摊钩子。

**v1 的硬边界**：单 tester ↔ 单 SUT、单播发现、无 session、无加密、
无 tester→SUT 存活判定。这些是同一条链路上的同一组让步，缺一个都成立不了。

---

## 0.1 设计方裁定（2026-12-02）

1. **公共帧头 8 B**：`magic / version / subhead_off / subtype`，只许尾部追加
   + bump version，不重排。
2. **子协议自描述**：每个 subhead 以 `{u16 version; u16 bytes;}` 开头，
   载荷起点 = `frame + 14 + subhead_off + bytes`。
3. **subtype = 帧类型，不是行为**；不引入 op。行为写在各子协议里。
4. **不做 session / run id**：一个 tester、一条未完成命令，严格串行。
   （加密会把它带回来，所以加密是 v2+ 的事。）
5. **`spdb_memdump.h`（stream 4）与 `spdb-tester` 时代的帧协议作废**：
   前者是地基没打牢就冲高的产物，后者是测试脚手架。
6. **v1 发现只做单播**：tester MAC 提前配在 `boot.cfg`。
7. **v1 不做加密**：可信链路假设（直连 / 物理隔离）。
8. **占号**：7=`bye`、8=`hello`、9=`hello_ack`。

---

## 1. 分层与职责

```
┌────────────────────────────────────────────────────────────┐
│ L3  kshell 前端（本草案）                                    │
│   get_line ← 命令帧    emit_one_run → 日志帧/run_end         │
│   confirm  ← confirm_rsp    on_end → bye                    │
├────────────────────────────────────────────────────────────┤
│ L2  SpDB 槽环（src/net/spdb/）                               │
│   驱动 sink 投递 0x88B5 → 判满/拷贝/唤醒；单消费者 take/wait │
├────────────────────────────────────────────────────────────┤
│ L1  驱动（r8169 / e1000e）                                    │
│   帧级校验 + 以太头分类 + sink 分发；不认识 SpDB 载荷         │
└────────────────────────────────────────────────────────────┘
```

- 驱动**不解析** magic/subtype；只按 EtherType `0x88B5` 分类投递。
- SpDB 槽环**不解析**子协议；只负责帧的搬运与唤醒。
- 前端是唯一认识 `spdb_frame_common.h` 的层。

**前置缺口（必须先补）**：r8169 目前没有 e1000e 那种 sink 模型，
`online` 也不会把 RX 常开；`spdb_rx` 仍硬绑 e1000e 类型。见 §11 的 S0。

---

## 2. 帧类型与子头

公共头 8 B（偏移相对以太头起点 14）：

```
+0  u16 magic   = 0x5053 ('S','P')
+2  u16 version = 1
+4  u16 subhead_off  (≥ 8)
+6  u16 subtype
```

| subtype | 名称 | 方向 | 子头（`bytes` 含公共 4 B） |
|---|---|---|---|
| 0 | heartbeat | SUT→tester | 4（无载荷） |
| 1 | cmd | tester→SUT | 8 |
| 2 | log | SUT→tester | 20 |
| 3 | run_end | SUT→tester | 16 |
| 4 | confirm_req | SUT→tester | 8 + 命令名 |
| 5 | confirm_rsp | tester→SUT | 8 |
| 6 | heartbeat | tester→SUT | **v1 不实现**（占号） |
| 7 | bye | SUT→tester | 8 |
| 8 | hello | SUT→tester | 12 |
| 9 | hello_ack | tester→SUT | 12 |

### 2.1 cmd（1）

```
+0  u16 version=1
+2  u16 bytes=8
+4  u16 text_len        // 命令正文字节数，≤ 4095
+6  u16 pad=0
+8  char text[text_len] // 不要求 NUL；帧尾补 0 不算正文
```

- `text_len > 4095` → SUT 回 `run_end(status=too_long)`，不执行。
- 空行（`text_len=0`）合法，`get_line` 返回 0。

### 2.2 log（2）

```
+0  u16 version=1
+2  u16 bytes=20
+4  u32 seq        // exec_log_record.seq
+8  u64 ts_us      // exec_log_record.ts_us
+16 u16 body_len
+18 u8  level      // klog::level_t
+19 u8  flags      // 0
+20 char body[body_len]
```

- **一条 `exec_log_record` 一帧**，`body_len ≤ 1024`（`LOG_LINE_MAX`），
  加头后仍 < 1500，所以 v1 不需要分片。
- 文本渲染（颜色、缩写、时间格式）全归 tester；SUT 只送二进制。

### 2.3 run_end（3）

```
+0  u16 version=1
+2  u16 bytes=16
+4  u32 records      // 本次运行的日志帧数
+8  u32 elapsed_ms
+12 u32 status       // 0=ok 1=unknown_cmd 2=parse_error 3=too_long 4=internal
```

- **零条日志也必须有一条 run_end**：tester 靠它判定“可以发下一条”。
- `status != 0` 时日志帧仍照发（错误信息本身是日志）。

### 2.4 confirm_req / confirm_rsp（4/5）

```
confirm_req:  +0 u16 version  +2 u16 bytes=8  +4 u16 name_len  +6 u16 pad
              +8 char name[name_len]
confirm_rsp:  +0 u16 version  +2 u16 bytes=8  +4 u8 yes  +5 u8 pad  +6 u16 pad
```

- 只在 `DANGEROUS` 命令上使用；策略归前端，**协议里不放口令**。
- v1 没有 tester→SUT 心跳：`confirm` 等 `confirm_rsp` 时若 tester 已死，
  kshell 线程会永久阻塞。按 §0.1 的边界接受。

### 2.5 bye（7）

```
+0 u16 version=1
+2 u16 bytes=8
+4 u16 reason       // 0=exit 1=reset 2=shutdown 3=offline 4=panic(预留)
+6 u16 last_status  // 最后一条命令的 run_end.status
```

### 2.6 hello / hello_ack（8/9）

```
hello:      +0 u16 version  +2 u16 bytes=12  +4 u32 nonce  +8 u16 max_l2  +10 u16 pad
hello_ack:  +0 u16 version  +2 u16 bytes=12  +4 u32 nonce  +8 u16 max_l2  +10 u16 pad
```

- v1 `hello` 是**单播**，目的 MAC = `spdb.tester.mac`。
- `nonce` 由 SUT 生成（TSC 低 32 位即可，不要求密码学随机）；
  `hello_ack` 原样回显。
- `max_l2` 只做记录，v1 不据此改帧长（1500 足够）。

---

## 3. 启动与降级

### 3.1 工厂自举（鸡生蛋）

`kshell.frontend=2` 只是“想要 SPDB_NET”，但 shell 没起来就敲不了
`r8169 online`。所以**前端工厂必须自己把网卡拉起来**：

```
kshell_v2_spdb_frontend():
  ① 读 boot_cfg：spdb.nic.bdf / spdb.tester.mac（缺失或非法 → nullptr）
  ② 设备 online（内部 API，不经命令）+ 等链路稳定
  ③ spdb_rx_start(depth, stride)   // 注册 sink
  ④ 发 hello，等 hello_ack（有界重试）
  ⑤ 填充静态 frontend（in_ctx == out_ctx）
  任一步失败 → nullptr
```

### 3.2 选择链降级

`kshell_v2_frontend_select()` 现在对“未落地前端”是 `CI_MAGICBP → NONE`。
SPDB 需要和 SCRIPT 一样**降级到 SCREEN**：

```
SPDB_NET 工厂返回 nullptr → 尝试 SCREEN → 仍为 nullptr 才 NONE
```

理由：真机上 `CI_MAGICBP` 能力门必然不满足，直接落 NONE 等于把机器变成
“无声砖头”；SCREEN 至少还能敲键盘。

### 3.3 握手

```
hello ──(单播, nonce=N)──> tester
     <─(hello_ack, nonce=N)─
```

- 重试 `spdb.handshake_retries` 次 × `spdb.handshake_timeout_ms`；
  全部失败 → 工厂返回 nullptr（触发 §3.2 降级）。
- 收到 ack 后进入命令循环。
- **只握手一次**，不是持续心跳（subtype 6 推迟）。

---

## 4. 命令 → 执行 → 输出

```
tester                    SUT
  │  cmd(text)             │
  ├───────────────────────>│  get_line → 返回该行
  │                        │  kshell 核心 parse/execute
  │  log × N               │  emit_one_run（逐条记录一帧）
  │<───────────────────────┤
  │  run_end(records,N)    │
  │<───────────────────────┤
  │                        │  回到 get_line
```

- `get_line`：阻塞在 `spdb_rx_wait()`，取一帧；非 `cmd` 帧丢弃并计数；
  `text_len=0` → 返回 0。
- `emit_one_run`：`for_each` 逐条发 `log`，发完补 `run_end`。
  每条日志是否 `tx_wait_on` 完成，取决于 §11 S3 的批量策略。
- `confirm`：发 `confirm_req` → 等 `confirm_rsp`；超时按拒绝处理
  （v1 无心跳，只能靠 tx 完成或外部复位）。

---

## 5. 收摊与断线

| 事件 | SUT 行为 | tester 行为 |
|---|---|---|
| `exit` / 脚本 EOF | `on_end` 发 `bye`，等 TX 完成，再走 `finish` | 收 `bye` → 打印原因、flush、退出 0 |
| `script.finish=RESET` | 同上（bye 在 reset 之前） | 同上，然后回到“等 hello” |
| panic | 无 `bye`（v1） | 超时，报“无 bye”并保留日志 |
| 掉电 / 硬复位 | 无 `bye` | 超时，报“无 bye” |
| 脚本先执行 `r8169 offline` | TX 已拆，`bye` 发不出 | 断链超时 |

- `bye` 是体验优化，不是正确性保证；tester 必须有超时兜底。
- tester 主循环：`等 hello → 服务一轮 → bye 或断链 → 等 hello`，
  这样 SUT 复位后不会被当成旧会话。

---

## 6. boot_cfg 键

| 键 | 类型 | 默认 | 说明 |
|---|---|---|---|
| `kshell.frontend` | u64 | 4 | 2 = SPDB_NET |
| `spdb.nic.bdf` | text | 空 | 如 `03:00.0`；为空 → 工厂失败 |
| `spdb.tester.mac` | text | 空 | 如 `xx:xx:xx:xx:xx:xx`；为空 → 工厂失败 |
| `spdb.handshake_retries` | u64 | 5 | hello 重试次数 |
| `spdb.handshake_timeout_ms` | u64 | 1000 | 每次等待 ack 的上限 |
| `spdb.rx_depth` | u64 | 1024 | 槽环深度（上限 1 Mi） |
| `spdb.rx_stride` | u64 | 16384 | 槽环步长（上限 16 Ki） |

- **机器相关的值（BDF / MAC）只写在 `real_mechain_test/machines/<m>/machine.json`**，
  kernel 仓只定义 schema 与默认值（§7.8 仓库分工）。
- 所有值缺失/非法时**不能猜**，直接让工厂失败并降级。

---

## 7. 前端契约映射

| `kshell_v2_frontend` 字段 | SPDB 实现 |
|---|---|
| `in_ctx` / `out_ctx` | 同一个静态 ctx（单连接，天然共用） |
| `get_line` | 等 `spdb_rx_wait` → 取帧 → 校验 magic/version/subtype → 拷 `text` |
| `confirm` | 发 `confirm_req`，阻塞等 `confirm_rsp`；无响应按拒绝 |
| `emit_one_run` | `record_count/for_each` → 每条一个 `log` 帧 → 再发 `run_end` |
| `position` | nullptr（无“脚本行号”概念） |
| `on_end` | 发 `bye` + 有界等 TX 完成 |
| `name` | `"spdb_net"` |

---

## 8. 失败形态清单

| 现象 | 可能原因 | 观测点 |
|---|---|---|
| 工厂返回 nullptr | boot_cfg 缺键 / online 失败 / 握手超时 | 启动日志一条 `spdb: ...` |
| 收不到 cmd | 目的 MAC 不对 / 槽环没接 sink / RX 没常开 | 驱动 `unhandled[spdb]`、槽环 `enqueued` |
| 收到帧但丢弃 | magic/version 不符 / `subhead_off` 越界 | 前端 `bad_frame` 计数 |
| cmd 执行了但 tester 收不到输出 | TX 环满 / 未 wait | 驱动 TX 计数、前端 `tx_timeout` |
| tester 先收到 run_end 后收到 log | 未按顺序 wait | 实现错误，不是协议错误 |

---

## 9. 与其它前端的关系

- 与 SCRIPT / SCREEN / CI **互斥**：同一时刻只有一个 `kshell_v2_frontend`。
- SPDB_NET 生效时**不落 kout 日志**（与 SCREEN 同口径）；日志走 `log` 帧。
- CI 的魔法断点不受影响（不同前端）。

---

## 10. 非目标（v1）

- 不做加密 / 认证（可信链路假设）。
- 不做多 tester / 多会话。
- 不做 tester→SUT 心跳与断线检测。
- 不做分片（单条日志 < 1500）。
- 不做广播发现 / MAC 学习。
- 不让驱动认识 SpDB 子协议。

---

## 11. 落地拆分（每跳可编译）

| 跳 | 内容 | 自证 |
|---|---|---|
| **S0** | ✅ 已落地（`f06882e` / `9e78a56`）：`net::device` 纯虚接口；`spdb_rx` 设备无关；r8169 RX 收口成 sink 模型、`online` 内常开；`rx_d1/rx_d2` 改走 spdb_rx | 编译 + TCG 通过；实机三窗回归待跑（S0-c3） |
| **S1** | `spdb.*` boot_cfg 键 + `kshell_v2_spdb_frontend()` 骨架（恒返 nullptr）+ 选择链降级到 SCREEN | TCG 启动不 panic；`kshell.frontend=2` 时落回 SCREEN |
| **S2** | hello/hello_ack + 宿主工具 `Tools/spdb-kshell`（只做握手） | 实机：SUT 打 `hello`，工具回 `hello_ack`，SUT 进命令循环 |
| **S3** | cmd/log/run_end 最小闭环 | 网线发 `meminfo`，拿回完整日志 + `run_end` |
| **S4** | confirm + bye + 降级/超时 | 危险命令走确认；`exit` 后 tester 收到 `bye` |
| **S5** | 拆脚手架：删 `rx_d1/rx_d2/rx_slot`、`spdb-tester` 测试流；memdump 协议作废清单 | 命令面只剩生产接口 |

S0 是前置：没有 sink 就没有持续 RX，前端无从取帧。

---

## 12. 待拍板 / 未验证

1. **S0 的 sink 化范围**：是照 e1000e 全量收口（`online` 常开 RX、删 arm/disarm），
   还是先只加 sink 注册、保留现有槽环给 `rx_d1/d2`？（影响 S0 工作量）
2. **`spdb_rx` 的设备无关方式**：共享 `rx_frame_view_t` 头 + 每驱动注册表，
   还是给 `spdb_rx` 一个 `bind(ops, ctx)` 的小 vtable？
3. **TX 输出策略**：每条日志 `tx_wait_on`（简单、慢）还是整片批量提交后
   一次等待（快、要处理环满）？
4. **`Tools/spdb-kshell` 的形态**：C++（复用 `spdb_frame_common.h`）还是 Python
   （快，但要复制常量）？建议 C++，与 `spdb-tester` 同目录风格。
5. **memdump 作废的实际动作**：删除 `src/include/abi/spdb_memdump.h` 与
   宿主 server，还是只标记 deprecated？删除范围需要单独确认。
