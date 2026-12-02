# SPDB_NET 前端设计草案（kshell over Ethernet / SpDB）

> 状态：**draft**（设计方拍板前随时可改，不承诺与代码一致）
> 建立：2026-12-02；重构：2026-12-02（改为面向 `net::device` 纯虚接口书写）
> 关联：
> - 设备契约 `src/include/net/net_device.h`（`net::device` / `rx_frame_view_t` /
>   `rx_sink_ops` / `frame_descriptor_t`）——**本草案唯一依赖的驱动面**
> - 帧头契约 `src/include/net/spdb/spdb_frame_common.h`
> - SpDB 槽环 `src/include/net/spdb/spdb_rx.h`（设备无关，只吃 `net::device*`）
> - 前端接口 `src/include/shell/kshell_v2.h`（`kshell_v2_frontend`）
> - 选择链 `src/utils/kshell_v2_frontends.cpp`
> - sink 化与落地记录 `Docs/r8169/rx_sink_draft.md`
> - RX 实验判据 `Docs/r8169/rx_d2_draft.md`

---

## 0. 一句话

把 kshell_v2 的输入/输出端口接到以太网：tester 发**命令帧**，SUT 执行后按
`exec_log_slice` 逐条发**日志帧**，最后补一条 **run_end**；前端就是
`kshell_v2_frontend` 的三个回调 + 一个收摊钩子。

**v1 的硬边界**：单 tester ↔ 单 SUT、单播发现、无 session、无加密、
无 tester→SUT 存活判定。这些是同一条链路上的同一组让步，缺一个都成立不了。

**本草案的第二条硬边界**：前端只认识 `net::device`，不认识 `r8169_device_v1_t`
或 `e1000e_device_v1_t`。谁把哪个实例交给前端，是装配层的事（§3.1）。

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
9. **驱动面只走 `net::device`**（2026-12-02 追加）：e1000e / r8169 的综合纯虚类
   已落地（`f06882e` / `9e78a56`），本前端及 `spdb_rx` 不得再 include 任何
   具体驱动头，不得 `dynamic_cast`，不得靠驱动私有方法搭便车。

---

## 1. 分层与职责

```
┌────────────────────────────────────────────────────────────────┐
│ L3  kshell 前端（本草案）                                        │
│   get_line ← cmd 帧    emit_one_run → log 帧 / run_end           │
│   confirm ← confirm_rsp    on_end → bye                          │
├────────────────────────────────────────────────────────────────┤
│ L2  SpDB 槽环（src/net/spdb/spdb_rx）                            │
│   net::device* + sink 注册 → 判满/拷贝/唤醒；单消费者 take/wait   │
├────────────────────────────────────────────────────────────────┤
│ L1  net::device（纯虚接口，src/include/net/net_device.h）         │
│   RX：rx_start/stop、rx_sink_register、deliver(view)（ISR）       │
│   TX：send_frame_async(desc[]) + tx_wait_on(token)               │
│   实现：e1000e_device_v1_t / r8169_device_v1_t                   │
├────────────────────────────────────────────────────────────────┤
│ L0  驱动私有：probe / online(fw) / PHY / 固件 / 寄存器诊断        │
│   **不进 net::device，也不进本前端**                              │
└────────────────────────────────────────────────────────────────┘
```

三条分界，逐条对应一个「谁不许知道什么」：

- **驱动不许认识 SpDB**：只按 EtherType `0x88B5` 分类，投 `rx_frame_view_t`
  （`data` 从 14 B 以太头起、不含 FCS）；magic / subtype 一律不看。
- **SpDB 槽环不许认识驱动**：`spdb_rx_start(net::device*, depth, stride)`，
  内部只调 `rx_sink_register/unregister`；槽环自己分配、自己释放。
- **前端不许认识驱动、也不许直接用 sink 接口**：前端只调
  `spdb_rx_start/take/wait/stop` 与 `net::device` 的 TX 三条。

**前置已就绪（S0，`f06882e` / `9e78a56`）**：`net::device` 纯虚接口落地；
两驱动实现它并收编 RX 生命周期（`online()` 末尾 `rx_start()`、
`offline()` 开头 `rx_stop()`）；sink 支持 RX 运行期注册/注销；
`spdb_rx` 不再 include 设备头。实机三窗回归（S0-c3）待跑，见 §11。

---

## 2. 依赖面：前端从 `net::device` 拿什么

这张表是前端与驱动之间的**全部**契约；这张表以外的一切都是驱动私有。

| 方法 | 谁调 | 上下文 | 语义 / 失败 |
|---|---|---|---|
| `name()` | 工厂 | 线程 | 只进日志（`spdb: dev=r8169`）；不参与判据 |
| `ready()` | 工厂 / get_line 前 | 线程 | `false` = TX+RX 未全开；前端立即收摊，不去猜为什么 |
| `station_mac(out[6])` | 工厂（**一次**） | 线程 | TX 帧源 MAC；返回 false = 缓存无效 → 工厂失败 |
| `link_up()` / `link_speed_mbps()` / `link_full_duplex()` | 工厂 | 线程 | v1 **只记日志**；不据此拒发（链路抖动不归协议层管） |
| `rx_start()` | 工厂（幂等） | 线程，可睡 | `online()` 已开时返回 0；失败 → 工厂失败 |
| `rx_stop()` | **前端不调** | — | RX 生命周期归 `online/offline`；前端只 `spdb_rx_stop()` 注销 sink |
| `rx_sink_register/unregister` | **只由 `spdb_rx` 调** | 线程 | 注销返回后无在飞 `deliver` 拿着该 ctx（锁内串行） |
| `send_frame_async(desc[], n, &tok)` | 前端 TX | 线程 | 失败返回 `SRC_LOC()`，环与 `*tok` 不变；成功后才可 `tx_wait_on` |
| `tx_wait_on(tok)` | 前端 TX | 线程 | 真阻塞、无超时出口；`SRC_LOC()` = 参数非法或 phase 已离开 ready |
| `tx_free_slots()` | 前端 TX（批量时） | 线程 | 已扣留空那一格；只用于限流，不保证提交仍成功 |

接口的几条硬性质（照 `net_device.h` 文件头，前端必须遵守）：

1. **无虚析构**：设备实例都是静态存储、永不 `delete`；前端**不拥有**设备，
   只借一个指针。设备必须活得比前端久（v1 两者都是静态对象，天然成立）。
2. **`deliver` 在 ISR（IF=0）**：前端不直接实现 `deliver`，由 `spdb_rx`
   实现；但前端释放槽环必须在 `spdb_rx_stop()`（= `rx_sink_unregister`）
   返回之后，因为注销是「没有在飞 deliver」的分界。
3. **`f->data` 只在回调内有效**：`spdb_rx` 在回调里整帧拷进自己的槽环，
   所以消费者拿到的永远是私有副本，不存在「驱动把 DMA 缓冲收走后
   前端还在读」的窗口。
4. **`frame_descriptor_t::frame_base` 是物理地址**：TX 缓冲由前端自己用
   `FreePagesAllocator` 分配、`PHYACC_VA` 取 VA；驱动不复制、不分配、
   不回收帧内存，批次完成前这段内存不得复用（§4.3）。

**刻意不用的接口**：`probe()` / `online(fw)` / `offline()` / 寄存器 / PHY /
tally —— 它们要么在纯虚接口之外，要么属于命令面诊断。前端需要网卡
「已经上线」，这件事由装配层保证（§3.1），不由协议层代劳。

---

## 3. 启动与降级

### 3.1 工厂自举（鸡生蛋）

`kshell.frontend=2` 只是“想要 SPDB_NET”，但 shell 没起来就敲不了
`r8169 online`。所以前端工厂必须自己拿到一台**已 ready** 的设备：

```
kshell_v2_spdb_frontend():
  ① 读 boot_cfg：spdb.nic.bdf / spdb.tester.mac（缺失或非法 → nullptr）
  ② dev = 装配层按 BDF 上电并返回 net::device*     // 见下
  ③ dev->ready() == false → nullptr
  ④ dev->rx_start()                                // 幂等
  ⑤ spdb_rx_start(dev, depth, stride)              // 注册 spdb sink
  ⑥ dev->station_mac(src) + 读 link_* 记一行日志
  ⑦ 发 hello（dst=spdb.tester.mac），等 hello_ack（有界重试）
  ⑧ 填充静态 frontend（in_ctx == out_ctx == &g_ctx）
  任一步失败 → 回滚（spdb_rx_stop → 不碰设备 RX）→ 返回 nullptr
```

**为什么 ② 必须是装配层**：`net::device` 故意不含上电（`net_device.h`
「分工」段）：e1000e 是 `probe()`、r8169 是 `online(fw)`，固件字节来自
initramfs、BDF 来自 boot_cfg —— 全是装配决策，不属于协议前端。
v1 约定装配层提供唯一入口（形状待拍板，草案 §12.1），前端只认返回值：

```
net::device* netdev_bring_up(const pcie_cfg::bdf_t& bdf);  // 候选签名
```

- 返回 nullptr 表示「这个 BDF 上没有能上线的、实现了 `net::device` 的网卡」；
- 成功返回时 `ready() == true`（TX+RX 全开），前端不再调 `online`；
- 实例由装配层持有（静态），前端只借指针。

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
- 握手期间 `spdb_rx` 已在收帧：ack 之外的帧**丢弃并计数**，
  不缓存到命令循环（避免把「上线前的脏帧」当命令执行）。

---

## 4. 命令 → 执行 → 输出

### 4.1 收：`spdb_rx` → `get_line`

```
tester                    SUT
  │  cmd(text)             │
  ├───────────────────────>│  ISR: rx_scan → deliver(view) → 槽环
  │                        │  get_line: spdb_rx_wait → spdb_rx_take
  │                        │  kshell 核心 parse/execute
  │  log × N               │  emit_one_run（逐条记录一帧）
  │<───────────────────────┤
  │  run_end(records,N)    │
  │<───────────────────────┤
  │                        │  回到 get_line
```

- `get_line`：`spdb_rx_wait()` 阻塞到「槽环非空或 quiesce」，再
  `spdb_rx_take(buf, cap, &len)` 取一帧（`cap` 至少要 1514）。
  取到后校验 `spdb_head_valid()` + `subtype == cmd`；
  非 `cmd` 帧丢弃并计数；`text_len == 0` → 返回 0（空行合法）。
- 设备 `ready()` 在每次 `get_line` 前检查：`false` 说明被 `offline`
  或有别的东西拆了数据面，前端收摊（发不出 `bye` 也要退出）。
- `spdb_rx_wait()` 被 `quiesce` 唤醒时槽环仍可能为空 —— `take` 返回
  `false` 就是「该收拾了」，不是协议错误。

### 4.2 `cmd` 帧的边界

- `text_len > 4095` → 不执行，回 `run_end(status=too_long)`。
- 正文不要求 NUL；前端拷进自己的行缓冲并补 0。
- 一帧只能带一条命令；不做帧内多命令拼接。

### 4.3 发：`net::device` TX 三条

**SUT 发出的所有 SpDB 帧（hello / log / run_end / confirm_req / bye）
都走同一条发送路径**：

```
frontend 自己的 TX 页（FreePagesAllocator + PHYACC_VA，静态保留）
  └─ 组装完整 L2 帧：14 B 以太头 + 8 B 公共头 + subhead + 载荷
       以太头：dst = spdb.tester.mac，src = station_mac()，type = 0x88B5
       len 含 14 B 头、不含 FCS；< 60 补 0（以太最小帧 64 含 FCS）
  └─ frame_descriptor_t d{ .frame_base = phyaddr_t(pa + off), .len = len }
  └─ rc = dev->send_frame_async(&d, 1, &token)      // 失败即放弃本帧
  └─ rc = dev->tx_wait_on(token)                    // 真阻塞，保证顺序
```

- **为什么每帧 `tx_wait_on`**：tester 端按「log × N → run_end」的顺序判
  一轮结束；如果不等待，后一帧可能先上线。v1 命令频率是人手打字级别，
  一次等待的代价远小于乱序带来的判据复杂度。批量策略见 §12.3。
- **缓冲归属**：驱动不复制帧内存。一帧提交后到 `tx_wait_on` 返回之前，
  这块内存不得重写 —— 单缓冲 + 逐帧等待天然满足；将来批量化必须按
  「批内每帧一块」或「覆盖前先等对应 batch」来管。
- **物理连续**：`frame_descriptor_t` 只给基址 + 长度，每帧自身必须物理
  连续。用 `FreePagesAllocator` 分配的页天然连续；跨页拼接不允许。
- **环满**：`send_frame_async` 直接返回 `SRC_LOC()`（不排队、不重试）。
  前端把它记成 `tx_rejected`，本帧丢弃并继续；v1 不做背压。
  `tx_free_slots()` 只在批量化时用于限流。
- `tx_wait_on` 返回 `SRC_LOC()` 意味着 phase 已离开 ready（被 offline
  放弃），不是「发成功」：前端按断链处理，`on_end` 不再装帧发送。

### 4.4 `confirm`

- 发 `confirm_req`（§2.4）→ `spdb_rx_wait/take` 等 `confirm_rsp`；
  期间收到的非 `confirm_rsp` 帧丢弃并计数。
- v1 没有 tester→SUT 心跳：tester 已死时 kshell 线程会永久阻塞在
  `spdb_rx_wait()`。这是 §0.1 明确接受的边界（外部复位是唯一出口）。

---

## 5. 收摊与断线

| 事件 | SUT 行为 | tester 行为 |
|---|---|---|
| `exit` / 脚本 EOF | `on_end`：发 `bye` + 一次 `tx_wait_on`（该原语无超时；phase 离开 ready 时立即返回失败），再走 `finish` | 收 `bye` → 打印原因、flush、退出 0 |
| `script.finish=RESET` | 同上（bye 在 reset 之前） | 同上，然后回到“等 hello” |
| panic | 无 `bye`（v1） | 超时，报“无 bye”并保留日志 |
| 掉电 / 硬复位 | 无 `bye` | 超时，报“无 bye” |
| 脚本先执行 `r8169 offline` | `ready()` 变 false；TX 拒绝、`rx_stop` 的 quiesce 叫醒等待者 | 断链超时 |

- `bye` 是体验优化，不是正确性保证；tester 必须有超时兜底。
- 前端收摊顺序固定：`spdb_rx_stop()`（注销，之后才可释放槽环）
  → 释放自己的 TX 页。**不调 `dev->rx_stop()`**：RX 归 `online/offline`。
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
  kernel 仓只定义 schema 与默认值（宪法 §7.8 仓库分工）。
- 所有值缺失/非法时**不能猜**，直接让工厂失败并降级。
- 前端**不读** `r8169` / `e1000e` 专属键：哪个驱动、要不要固件，由装配层
  在 ② 内部决定。

---

## 7. 前端契约映射

| `kshell_v2_frontend` 字段 | SPDB 实现 |
|---|---|
| `in_ctx` / `out_ctx` | 同一个静态 ctx（单连接，天然共用；内含 `net::device*`） |
| `get_line` | `spdb_rx_wait` → `spdb_rx_take` → `spdb_head_valid` / `subtype` 校验 → 拷 `text` |
| `confirm` | 发 `confirm_req`，阻塞等 `confirm_rsp`；无响应按拒绝 |
| `emit_one_run` | `record_count/for_each` → 每条一个 `log` 帧（逐帧 `tx_wait_on`）→ 再发 `run_end` |
| `position` | nullptr（无“脚本行号”概念） |
| `on_end` | 发 `bye` + 一次有界 `tx_wait_on`，然后 `spdb_rx_stop` |
| `name` | `"spdb_net"` |

---

## 8. 失败形态清单（全部落在 `net::device` 的可见面上）

| 现象 | 可能原因 | 观测点 |
|---|---|---|
| 工厂返回 nullptr | boot_cfg 缺键 / 装配层无此 BDF / `ready()==false` / 握手超时 | 启动日志一条 `spdb: ...` |
| 收不到 cmd | tester MAC 配错 / 目的 MAC 不是本机 / sink 没注册 / RX 没开 | `dev->rx_ready()`；`spdb_rx_stats().enqueued`；驱动 `unhandled[spdb]` |
| 收到帧但丢弃 | magic/version 不符 / `subhead_off` 越界 / 非 cmd subtype | 前端 `bad_frame`、`wrong_subtype` 计数 |
| cmd 执行了但 tester 收不到输出 | TX 环满 / 未 `tx_wait_on` / 缓冲被提前复用 | `send_frame_async` 返回值、`tx_free_slots()`、前端 `tx_rejected` |
| 发送中途放弃 | `tx_wait_on` 返回 `SRC_LOC()`（phase 离开 ready） | `dev->ready()`、前端断链计数 |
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
- 不让驱动认识 SpDB 子协议；不让前端认识具体驱动。
- 不做多网卡 / 设备热插拔；`net::device` 多实例留给将来（届时装配层改
  签名，协议层不动）。

---

## 11. 落地拆分（每跳可编译）

| 跳 | 内容 | 自证 |
|---|---|---|
| **S0** | ✅ 已落地（`f06882e` / `9e78a56` / `0778f5e`）：`net::device` 纯虚接口；`spdb_rx` 设备无关；r8169 RX 收口成 sink、`online` 内常开；sink 运行期热插拔；`rx_d1/rx_d2` 改走 `spdb_rx` | 编译 + TCG 通过；**实机三窗回归（S0-c3）待跑** |
| **S1** | `spdb.*` boot_cfg 键 + 装配层 `netdev_bring_up(bdf)` + `kshell_v2_spdb_frontend()` 骨架（恒返 nullptr）+ 选择链降级到 SCREEN | TCG 启动不 panic；`kshell.frontend=2` 时落回 SCREEN；`spdb status`-类日志能看到 BDF 解析结果 |
| **S2** | hello/hello_ack + 宿主工具 `Tools/spdb-kshell`（只做握手） | 实机：SUT 打 `hello`，工具回 `hello_ack`，SUT 进命令循环 |
| **S3** | cmd/log/run_end 最小闭环（含 TX 页分配与逐帧 `tx_wait_on`） | 网线发 `meminfo`，拿回完整日志 + `run_end` |
| **S4** | confirm + bye + 降级/超时 | 危险命令走确认；`exit` 后 tester 收到 `bye` |
| **S5** | 拆脚手架：删 `rx_d1/rx_d2/rx_slot`、`spdb-tester` 测试流；memdump 协议作废清单 | 命令面只剩生产接口 |

S0 已把「持续 RX」这件事交给驱动：前端只需要注册 sink，不需要自己开环。

---

## 12. 待拍板 / 未验证

1. **装配层入口的形状**：`net::device* netdev_bring_up(const bdf&)` 由谁实现？
   - 候选 a：放在 `src/net/` 的设备装配模块，内部 `#include` 两个驱动头，
     逐个试（先 r8169 再 e1000e）；
   - 候选 b：各驱动各出一个 `xxx_try_online(bdf)`，装配层只做顺序调用；
   - 候选 c：boot 阶段更早就把网卡拉起来，前端只取指针（`netdev_find(bdf)`）。
   我倾向 a：前端与 `src/net/spdb/` 都不 include 驱动头，唯一知道驱动的地方
   集中在一处。
2. **S0-c3 实机回归**：`rx_d1/rx_d2` 三窗是否与 RX3 完全一致（判据不变），
   以及 `rx_ok ≈ sink_delivered + Σunhandled + 帧级丢弃` 恒等式是否成立。
3. **TX 输出策略**：每条日志 `tx_wait_on`（简单、保证顺序）还是整片批量
   提交后一次等待（快、要管环满与缓冲复用）？v1 建议逐帧等待，S3 先用
   最简单的形状。
4. **`Tools/spdb-kshell` 的形态**：C++（复用 `spdb_frame_common.h`）还是 Python
   （快，但要复制常量）？建议 C++，与 `spdb-tester` 同目录风格。
5. **memdump 作废的实际动作**：删除 `src/include/abi/spdb_memdump.h` 与
   宿主 server，还是只标记 deprecated？删除范围需要单独确认。
6. **前端错误可见性**：SPDB_NET 生效时按 §9 不落 kout。工厂失败/握手失败
   这一条「为什么落回 SCREEN」要不要破例打一行到 kout（GOP/串口）？
   不打则现场无痕，打则违反「不落 kout」的口径 —— 需要一个明确取舍。
