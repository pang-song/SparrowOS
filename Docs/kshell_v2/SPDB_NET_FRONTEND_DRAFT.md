# SPDB_NET 前端设计草案（kshell over Ethernet / SpDB）

> 状态：**draft**（设计方拍板前随时可改，不承诺与代码一致）
> 建立：2026-12-02；重构：2026-12-02（改为面向 `net::device` 纯虚接口书写）
> 关联：
> - 设备契约 `src/include/net/net_device.h`（`net::device` / `rx_frame_view_t` /
>   `rx_sink_ops` / `frame_descriptor_t`）——**本草案唯一依赖的驱动面**
> - 帧头契约 `src/include/net/spdb/spdb_frame_common.h`
> - SpDB 接收：生产单槽 `spdb_rx_slot`（§5，待落地）；D1/D2 深槽环
>   `src/include/net/spdb/spdb_rx.h`（临时，S5 删除）
> - 前端接口 `src/include/shell/kshell_v2.h`（`kshell_v2_frontend`）
> - 选择链 `src/utils/kshell_v2_frontends.cpp`
> - sink 化与落地记录 `Docs/r8169/rx_sink_draft.md`
> - RX 实验判据 `Docs/r8169/rx_d2_draft.md`

---

## 0. 一句话

把 kshell_v2 的输入/输出端口接到以太网：tester 发**命令帧**，SUT 先回一条
**run_begin**（已接受、带序号与 SUT 时间），执行后按 `exec_log_slice` 逐条发
**日志帧**，最后以 **run_end** 收尾；前端就是 `kshell_v2_frontend` 的三个
回调 + 一个收摊钩子。

**v1 的硬边界**：单 tester ↔ 单 SUT、单播发现、无 session、无加密、
无 tester→SUT 存活判定。这些是同一条链路上的同一组让步，缺一个都成立不了。

**本草案的第二条硬边界**：前端只认识 `net::device`，不认识 `r8169_device_v1_t`
或 `e1000e_device_v1_t`。谁把哪个实例交给前端，是装配层的事（§4.1）。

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
8. **占号**：7=`bye`、8=`hello`（双向，SUT 发起）、9=**已释放**、
   10=`busy`、11=`run_begin`。9 号不复用（避免与旧 `hello_ack` 撞语义）。
9. **驱动面只走 `net::device`**（2026-12-02 追加）：e1000e / r8169 的综合纯虚类
   已落地（`f06882e` / `9e78a56`），本前端及 `spdb_rx` 不得再 include 任何
   具体驱动头，不得 `dynamic_cast`，不得靠驱动私有方法搭便车。
10. **一轮三段**（2026-12-02 追加）：`run_begin(11)` → `log(2) × N` → `run_end(3)`。
   run_begin 与 run_end 都带同一个 `seq` 和 SUT 的宏观/微观时间；run_end 是
   本轮**最后一帧 TX**。序号由 SUT 生成（不是 tester→SUT 的会话号），
   只用于自描述与漏轮检测；匹配请求仍靠 run_begin 回显的命令正文。

---

## 1. 分层与职责

```
┌────────────────────────────────────────────────────────────────┐
│ L3  kshell 前端（本草案）                                        │
│   get_line ← cmd 帧 → run_begin                                  │
│   emit_one_run → log 帧 × N → run_end（本轮最后一帧）             │
│   confirm ← confirm_rsp    on_end → bye                          │
├────────────────────────────────────────────────────────────────┤
│ L2  SpDB 接收（src/net/spdb/）                                    │
│   生产：单槽期待门 spdb_rx_slot（校验 → expect → 拷贝 → 唤醒）    │
│   测量：D1/D2 槽环 spdb_rx（临时脚手架，S5 删除）                 │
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
- **SpDB 接收层不许认识驱动**：槽环与单槽都只吃 `net::device*`，
  内部只调 `rx_sink_register/unregister`；接收缓冲归 SpDB 自己。
- **前端不许认识驱动、也不许直接用 sink 接口**：前端只调
  `spdb_rx_start/take/wait/stop` 与 `net::device` 的 TX 三条。

**前置已就绪（S0，`f06882e` / `9e78a56`）**：`net::device` 纯虚接口落地；
两驱动实现它并收编 RX 生命周期（`online()` 末尾 `rx_start()`、
`offline()` 开头 `rx_stop()`）；sink 支持 RX 运行期注册/注销；
`spdb_rx` 不再 include 设备头。实机三窗回归（S0-c3）待跑，见 §12。

---

## 2. 帧类型与子头

公共头 8 B（偏移相对以太头起点 14）：

```
+0  u16 magic   = 0x5053 ('S','P')
+2  u16 version = 1
+4  u16 subhead_off  (≥ 8)
+6  u16 subtype
```

| subtype | 名称 | 方向 | 子头长度（`bytes`，含 4 B 子头公共段） |
|---|---|---|---|
| 0 | heartbeat | SUT→tester | 4（无载荷） |
| 1 | cmd | tester→SUT | 8 |
| 2 | log | SUT→tester | 20 |
| 3 | run_end | SUT→tester | 36 |
| 4 | confirm_req | SUT→tester | 8 + 命令名 |
| 5 | confirm_rsp | tester→SUT | 8 |
| 6 | heartbeat | tester→SUT | **v1 不实现**（占号） |
| 7 | bye | SUT→tester | 8 |
| 8 | hello | 双向（SUT 发起，tester 应答） | 8 |
| 9 | — | **已释放** | — |
| 10 | busy | SUT→tester | 8 |
| 11 | run_begin | SUT→tester | 28 + 命令正文 |

### 2.0 帧尺寸

- **L2 上限硬编码 9014 B**（含 14 B 以太头、不含 FCS），与两驱动的
  `default_max_frame_bytes`（`default_mtu_bytes=9000 + 14`）一致。
  **不协商**，hello 里也不带 `max_l2` 字段。
- 下限 60 B（以太最小帧 64 含 FCS）；不足补 0，接收端按公共头/子头的
  长度字段截取，忽略帧尾填充。
- RX 单槽、TX 页、tester 缓冲统一按 9014 开，不再出现 1514/1478
  这类只适配标准 MTU 的常量。

### 2.1 cmd（1）

```
+0  u16 version=1
+2  u16 bytes=8
+4  u16 text_len        // 命令正文字节数；≤ 4095（kshell LINE_MAX−1）
+6  u16 pad=0
+8  char text[text_len] // 不要求 NUL；帧尾补 0 不算正文
```

- `text_len` 超出载荷（`subhead.bytes + text_len > 帧长`）→ 丢帧并计
  `bad_frame`；能走到执行层但正文超行缓冲（`LINE_MAX`）→
  `run_end(status=too_long)`，不执行。
- 空行（`text_len=0`）合法，`get_line` 返回 0（不发 run_begin / run_end）。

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
+2  u16 bytes=36
+4  u32 seq          // 与 run_begin 同一个序号
+8  u64 mono_us      // 结束时刻：ktime::get_microsecond_stamp()
+16 u64 epoch_ms     // 结束时刻：RTC 锚定墙钟（ms 粒度）
+24 u32 records      // 本次运行的日志帧数
+28 u32 elapsed_ms   // = (结束 mono_us − run_begin mono_us) / 1000
+32 u32 status       // 0=ok 1=unknown_cmd 2=parse_error 3=too_long 4=internal
```

- **run_end 是本轮最后一帧 TX**：所有 `log` 帧都 `tx_wait_on` 完成之后才发它。
  tester 收到它才宣告本轮结束、可以发下一条命令。
- **零条日志也必须有一条 run_end**：空输出命令靠它收尾。
- `status != 0` 时日志帧仍照发（错误信息本身是日志）。
- `seq` 用来验「begin/end 成对」；`elapsed_ms` 是冗余但好用的派生值，
  tester 也可以直接用两个 `mono_us` 相减。
- 时间口径：`mono_us` 是内核单调时钟（HPET/TSC），只能算差值；
  `epoch_ms` 是 RTC 锚点 + 外推的墙钟，用于跨机对表（CMOS 存 UTC 的前提
  见 `date` 帮助文案）。**不假装墙钟有 µs 精度**。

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

### 2.6 hello（8）—— 双向协商，SUT 发起

```
{common head}
+0  u16 version=1
+2  u16 bytes=8
+4  u32 nonce
```

- **只由 SUT 发起**：SUT → `hello(nonce=N)`，**单播**到 `spdb.tester.mac`；
  tester 校验后回一条**同 subtype** 的 `hello(nonce=N)`（nonce 原样回显）。
  没有独立的 `hello_ack`；方向 + nonce 回显足以区分请求与应答。
- **版本对齐只看公共头**：两边都读 `spdb_frame_common_head_t.version`。
  - tester 收到 version 与自己不一致 → **直接报错**（不猜、不降级解析），
    本机不进会话；
  - SUT 收到 version 不一致 → 握手失败 → 工厂返回 nullptr（落 SCREEN）。
  - hello 子头自己的 `version` 是子协议版本，不参与协商（当前恒 1）。
- **不协商 L2 尺寸**：9014 已写死（§2.0），所以子头里没有 `max_l2`。
- `nonce` 由 SUT 生成（TSC 低 32 位即可，不要求密码学随机）；SUT 只认
  nonce 与自己这一轮相同的应答。
- tester 在会话中又收到 hello = SUT 复位/重来：重置自己的轮次状态，
  重新应答，不当成旧会话。

### 2.7 busy（10）

```
+0 u16 version=1
+2 u16 bytes=8
+4 u16 dropped      // 本次因忙丢弃的 cmd 数（≥1）
+6 u16 last_status  // 最近一次 run_end.status，便于 tester 关联现场
```

- **触发**：`cmd_in_flight=1`（含 confirm 等待期间）时收到 cmd →
  不执行、不排队，计入 `busy_cmd`。
- **发送时机**：只能在该命令的 `run_end` **之后**由 kshell 线程补发
  （ISR 发不了帧），发完再 `finish_cmd()` 重新期待 cmd。这样「补发窗口」
  内到达的命令仍然被丢弃，不会出现「已经宣布忙、却又执行了一条」。
- **归属**：`busy` 指「最近一批被丢弃的 cmd」，与紧邻的 `run_end` 无关；
  它**不属于任何一轮**，只是本轮收尾后的独立通知。tester 收到 busy 后应
  重发，不要把本轮结果记成 busy。
- `dropped` 只是诊断/重试提示，v1 不按它做窗口或流控。

### 2.8 run_begin（11）

```
+0  u16 version=1
+2  u16 bytes=28
+4  u32 seq          // SUT 侧单调命令序号，握手后从 1 起
+8  u64 mono_us      // 接受时刻：ktime::get_microsecond_stamp()
+16 u64 epoch_ms     // 接受时刻：RTC 锚定墙钟（ms 粒度）
+24 u16 text_len
+26 u16 pad
+28 char text[text_len]   // 回显命令正文（不要求 NUL）
```

- **语义 = 接受契约**：`slot_take` 之后、parse/execute 之前发。
  - 发出去了 → 这条命令一定会走到 run_end（哪怕 `status=unknown_cmd`）。
  - 发不出去（`send_frame_async` / `tx_wait_on` 返回 `SRC_LOC()`）→
    **不执行、不发 run_end**，计 `begin_tx_fail`，等 tester 超时重发。
    绝不能「发不出去还执行」，否则重发会导致重复执行。
- **回显正文**是 tester 唯一可靠的「请求 ↔ 本轮」匹配手段（v1 没有
  会话号）；`seq` 只解决「轮与轮之间」的配对与漏轮检测。
- **tester 侧收 t0**：可用来自测「发送 → SUT 接受」的延迟、给长命令设
  执行超时；`epoch_ms` 让 tester 把自己的墙钟与 SUT 对到 ms 级。
- 空行（`text_len=0`）不执行、不 emit → **也不发 run_begin**（与 run_end
  现状一致）。
- 正文长度受 kshell 行缓冲约束（≤ 4095）；L2 上限 9014 足够装下
  整条命令 + run_begin 的 28 B 子头。

---

## 3. 依赖面：前端从 `net::device` 拿什么

这张表是前端与驱动之间的**全部**契约；这张表以外的一切都是驱动私有。

| 方法 | 谁调 | 上下文 | 语义 / 失败 |
|---|---|---|---|
| `name()` | 工厂 | 线程 | 只进日志（`spdb: dev=r8169`）；不参与判据 |
| `ready()` | 工厂 / get_line 前 | 线程 | `false` = TX+RX 未全开；前端立即收摊，不去猜为什么 |
| `station_mac(out[6])` | 工厂（**一次**） | 线程 | TX 帧源 MAC；返回 false = 缓存无效 → 工厂失败 |
| `link_up()` / `link_speed_mbps()` / `link_full_duplex()` | 工厂 | 线程 | v1 **只记日志**；不据此拒发（链路抖动不归协议层管） |
| `rx_start()` | 工厂（幂等） | 线程，可睡 | `online()` 已开时返回 0；失败 → 工厂失败 |
| `rx_stop()` | **前端不调** | — | RX 生命周期归 `online/offline`；前端只 `spdb_rx_slot_stop()` 注销 sink |
| `rx_sink_register/unregister` | **只由 SpDB 接收层调** | 线程 | 注销返回后无在飞 `deliver` 拿着该 ctx（锁内串行） |
| `send_frame_async(desc[], n, &tok)` | 前端 TX | 线程 | 失败返回 `SRC_LOC()`，环与 `*tok` 不变；成功后才可 `tx_wait_on` |
| `tx_wait_on(tok)` | 前端 TX | 线程 | 真阻塞、无超时出口；`SRC_LOC()` = 参数非法或 phase 已离开 ready |
| `tx_free_slots()` | 前端 TX（批量时） | 线程 | 已扣留空那一格；只用于限流，不保证提交仍成功 |

接口的几条硬性质（照 `net_device.h` 文件头，前端必须遵守）：

1. **无虚析构**：设备实例都是静态存储、永不 `delete`；前端**不拥有**设备，
   只借一个指针。设备必须活得比前端久（v1 两者都是静态对象，天然成立）。
2. **`deliver` 在 ISR（IF=0）**：前端不直接实现 `deliver`，由 SpDB 接收层
   实现；前端释放接收缓冲必须在 `spdb_rx_slot_stop()`
   （= `rx_sink_unregister`）返回之后，因为注销是「没有在飞 deliver」的分界。
3. **`f->data` 只在回调内有效**：接收层在回调里整帧拷进自己的槽，
   所以消费者拿到的永远是私有副本，不存在「驱动把 DMA 缓冲收走后
   前端还在读」的窗口。
4. **`frame_descriptor_t::frame_base` 是物理地址**：TX 缓冲由前端自己用
   `FreePagesAllocator` 分配、`PHYACC_VA` 取 VA；驱动不复制、不分配、
   不回收帧内存，批次完成前这段内存不得复用（§5.7）。

**刻意不用的接口**：`probe()` / `online(fw)` / `offline()` / 寄存器 / PHY /
tally —— 它们要么在纯虚接口之外，要么属于命令面诊断。前端需要网卡
「已经上线」，这件事由装配层保证（§4.1），不由协议层代劳。

---

## 4. 启动与降级

### 4.1 工厂自举（鸡生蛋）

`kshell.frontend=2` 只是“想要 SPDB_NET”，但 shell 没起来就敲不了
`r8169 online`。所以前端工厂必须自己拿到一台**已 ready** 的设备：

```
kshell_v2_spdb_frontend():
  ① 读 boot_cfg：spdb.nic.bdf / spdb.tester.mac（缺失或非法 → nullptr）
  ② dev = 装配层按 BDF 上电并返回 net::device*     // 见下
  ③ dev->ready() == false → nullptr
  ④ dev->rx_start()                                // 幂等
  ⑤ spdb_rx_slot_start(dev)                        // 注册 spdb sink（单槽）
  ⑥ dev->station_mac(src) + 读 link_* 记一行日志
  ⑦ spdb_rx_slot_expect(hello)；发 hello（dst=spdb.tester.mac，
     nonce=N），等 tester 回来的 hello(nonce=N)（有界重试）
  ⑧ 填充静态 frontend（in_ctx == out_ctx == &g_ctx）
  任一步失败 → 回滚（spdb_rx_slot_stop → 不碰设备 RX）→ 返回 nullptr
```

**为什么 ② 必须是装配层**：`net::device` 故意不含上电（`net_device.h`
「分工」段）：e1000e 是 `probe()`、r8169 是 `online(fw)`，固件字节来自
initramfs、BDF 来自 boot_cfg —— 全是装配决策，不属于协议前端。
v1 约定装配层提供唯一入口（形状待拍板，草案 §13.1），前端只认返回值：

```
net::device* netdev_bring_up(const pcie_cfg::bdf_t& bdf);  // 候选签名
```

- 返回 nullptr 表示「这个 BDF 上没有能上线的、实现了 `net::device` 的网卡」；
- 成功返回时 `ready() == true`（TX+RX 全开），前端不再调 `online`；
- 实例由装配层持有（静态），前端只借指针。

### 4.2 选择链降级

`kshell_v2_frontend_select()` 现在对“未落地前端”是 `CI_MAGICBP → NONE`。
SPDB 需要和 SCRIPT 一样**降级到 SCREEN**：

```
SPDB_NET 工厂返回 nullptr → 尝试 SCREEN → 仍为 nullptr 才 NONE
```

理由：真机上 `CI_MAGICBP` 能力门必然不满足，直接落 NONE 等于把机器变成
“无声砖头”；SCREEN 至少还能敲键盘。

### 4.3 握手

```
hello(v=1, nonce=N) ──单播──> tester
                     <─hello(v=1, nonce=N)─   // 同 subtype，回显 nonce
```

- **SUT 永远是发起方**；tester 不主动发 hello。
- tester 先对 `version`：不等就报错；相等才回 hello。
- 重试 `spdb.handshake_retries` 次 × `spdb.handshake_timeout_ms`；
  全部失败（含版本不一致）→ 工厂返回 nullptr（触发 §4.2 降级）。
- 收到 nonce 匹配的应答后进入命令循环。
- **只握手一次**，不是持续心跳（subtype 6 推迟）。
- 握手期间接收层只期待 `hello`：其它帧**丢弃并计数**，
  不缓存到命令循环（避免把「上线前的脏帧」当命令执行）。

---

## 5. SUT 侧接收模型：单槽「期待门」，不是队列

### 5.1 盘点：SUT 的 RX 只消费三帧

| subtype | 名称 | 方向 | SUT 消费？ | 消费者 | 期待窗口 |
|---|---|---|---|---|---|
| 1 | cmd | tester→SUT | ✅ | kshell `get_line` | 空闲、等命令 |
| 5 | confirm_rsp | tester→SUT | ✅ | kshell `confirm` | 一次确认内 |
| 8 | hello（应答） | tester→SUT | ✅ | 前端工厂 | 启动握手 |
| 6 | heartbeat | tester→SUT | ❌ v1 未实现 | — | 永远丢 |
| 0/2/3/4/7/10/11 | SUT→tester | ❌ 方向相反 | — | 永远丢（回环 / 串味） |
| 9 | （已释放） | — | ❌ | 永远丢 |

结论两条：

1. **只有三个消费者，且时间上互斥**：握手 → 命令循环，`confirm` 是执行期间
   的一个子阶段。同一时刻只有一个「我在等什么」。
2. **这里不能是队列**。深度 > 1 的缓冲会把「忙时发来的 cmd」推迟到下一次
   执行 —— 而 v1 的协议要求**丢弃并告知 tester**（§5.2）。深度 = 1 + 显式
   忙碌门，才是这个协议的语义。

### 5.2 状态机：谁在期待什么

```
工厂握手        expect = {hello}
   │ tester 的 hello（nonce 回显）到达 → take → 进入命令循环
   ▼
空闲            expect = {cmd}                 ← finish_cmd() 之后
   │ cmd 到达 → take（expect 清空、cmd_in_flight=1）
   │ → 发 run_begin（subtype 11：seq + t0 + 回显正文）
   ▼
执行中          expect = {}                     ← 任何 cmd 到达 → busy_cmd++
   │ 需要确认
   ▼
确认中          expect = {confirm_rsp}          ← cmd 仍计 busy
   │ confirm_rsp 到达 → take（expect 清空）→ 回到执行中
   ▼
执行结束 → 发 log 帧 → 发 run_end（subtype 3：同一 seq + t1）
        → 若 busy_cmd > 0：补发一条 busy（subtype 10，带计数）
        → finish_cmd()：cmd_in_flight=0，expect={cmd}
```

四条硬规则：

1. **`take` 之后期待清空**：消费者拿到帧的那一刻起，直到 `finish_cmd()`，
   `expect` 一直是「不收」——任何帧都不进槽，这不是「暂时不取」，
   而是「明确不收」。
2. **run_begin 是接受契约**：`take` 之后立刻发；发不出去就**不执行**，
   直接 `finish_cmd()` 等 tester 重发。绝不能「发不出去还执行」。
3. **busy 只在 run_end 之后补发**：`send_frame_async` / `tx_wait_on` 是线程
   上下文阻塞接口，ISR 发不了帧；执行期间也没有第二个线程能替 kshell 发。
   v1 接受这个延迟（tester 本来就阻塞在 run_end 上）。
4. **busy 的归属**：它永远指「最近一次因忙被丢弃的 cmd」，与刚发的 run_end
   无关。tester 必须把它记在「重传槽」上，不能当成本轮结果。

### 5.3 单槽结构与接口

```cpp
// 候选落点：src/net/spdb/spdb_rx_slot.h（静态存储，不分配、不映射 DMA）
struct spdb_rx_slot_stats_t {
    uint64_t stored;         // 进槽
    uint64_t taken;          // 被消费者取走
    uint64_t bad_frame;      // spdb_parse 失败（魔数/版本/子头越界）
    uint64_t wrong_subtype;  // 不在期待里（方向反了 / 未实现 / 未期待）
    uint64_t busy_cmd;       // 忙时丢弃的 cmd（汇总进 busy 帧）
    uint64_t duplicate;      // 期待的帧重复到达（非 cmd）
};

loc_code_t spdb_rx_slot_start(net::device* dev);   // 注册 spdb sink
loc_code_t spdb_rx_slot_stop();                    // 注销 + 清槽
bool       spdb_rx_slot_ready();

void spdb_rx_slot_expect(uint16_t subtype);        // 设置唯一期待的类型
bool spdb_rx_slot_wait();                          // 阻塞到「有帧」或 quiesce
bool spdb_rx_slot_take(spdb_frame_view_t* out);    // 有帧即取；expect 清空
uint32_t spdb_rx_slot_take_busy();                 // 读走并清零 busy 计数
void spdb_rx_slot_finish_cmd();                    // 重新期待 cmd
spdb_rx_slot_stats_t spdb_rx_slot_stats();
```

槽本体（模块内静态）：

```cpp
struct spdb_rx_slot_t {
    uint8_t  frame[9014];        // kSpdbMaxL2；驱动已去 FCS
    uint16_t len;
    uint16_t expect;             // 0xFFFF = 不收
    bool     filled;
    bool     cmd_in_flight;
    task*    consumer;
    uint64_t /* stored/taken/bad/... 见上 */;
    spinlock_cpp_t lock;
};
```

- **不再用 `FreePagesAllocator` + `PHYACC`**：RX 是「驱动 DMA → sink 回调 →
  RAM 拷贝」，槽本身不需要物理地址；2 KiB 静态数组足够。
- ISR 侧投递顺序（sink 回调内）：

```
spdb_parse(frame, len) 失败      → bad_frame++
subtype == cmd && cmd_in_flight  → busy_cmd++
expect != subtype                → wrong_subtype++
filled                           → cmd ? busy_cmd++ : duplicate++
否则                              → 拷贝、filled=1、取走 consumer
```

- 唤醒纪律照旧：锁内只取 `task*`，出锁后 `bq_flush_pending`。

### 5.4 一级校验 / 二级分派

- **一级**（`spdb_parse`，`spdb_frame_common.h`）：magic + version +
  `subhead_off` 边界 + 子头 `{version, bytes}` 边界，一次算好
  `common / subhead / payload / payload_len`。对不上就丢，不猜。
- **二级**：`subtype` 与 `expect` 比一次。v1 **不做函数注册表**：只有一个
  消费者在等，注册表只会把「谁在等」这件事从一把锁拆成一张表，没有收益。
  将来要加 tester→SUT 心跳（subtype 6）时，再把它升级成
  `{subtype → handler}` 的表，帧格式不用动。

### 5.5 收：`get_line` 的完整动作

```
tester                    SUT
  │  cmd(text)             │
  ├───────────────────────>│  ISR: rx_scan → sink → spdb_parse → 判 expect → 单槽
  │                        │  get_line: slot_wait → slot_take
  │  run_begin(seq,t0,    │<─ run_begin（接受契约：发不出去就不执行）
  │            text)       │
  │                        │  kshell 核心 parse/execute
  │  log × N               │  emit_one_run（逐条记录一帧，逐帧等 TX 完成）
  │<───────────────────────┤
  │  run_end(seq,records)  │  run_end 是本轮最后一帧
  │<───────────────────────┤
  │                        │  busy? → busy 帧 → finish_cmd
```

- `get_line`：先 `spdb_rx_slot_expect(cmd)`，`slot_wait()` 阻塞到有帧或被
  quiesce，再 `slot_take(&v)`（`expect` 自动清空）。
- 拿到非空命令后**先发 run_begin**（§2.8），`seq` 自增、记 t0；
  发送失败 → 丢命令、不发 run_end、`finish_cmd()` 等重发。
- `payload_len == 0` → 空行，返回 0；`text_len` 从 cmd 子头读，超出载荷
  即按坏帧丢弃。
- 设备 `ready()` 在每次 `get_line` 前检查：`false` 说明被 `offline`
  或有别的东西拆了数据面，前端收摊（发不出 `bye` 也要退出）。
- `slot_wait()` 被 quiesce 叫醒且无帧 → `take` 返回 `false`，按收摊处理，
  不是协议错误。

### 5.6 `cmd` 帧的边界

- 正文超 `LINE_MAX` → 不执行，回 `run_end(status=too_long)`；
  `text_len` 与帧长不符是坏帧，在接收层就丢了。
- 正文不要求 NUL；前端拷进自己的行缓冲并补 0。
- 一帧只能带一条命令；不做帧内多命令拼接。

### 5.7 发：`net::device` TX 三条

**SUT 发出的所有 SpDB 帧（hello / run_begin / log / run_end /
confirm_req / bye / busy）都走同一条发送路径**：

```
frontend 自己的 TX 页（FreePagesAllocator + PHYACC_VA，静态保留，按 9014 B 开）
  └─ 组装完整 L2 帧：14 B 以太头 + 8 B 公共头 + subhead + 载荷（≤ 9014）
       以太头：dst = spdb.tester.mac，src = station_mac()，type = 0x88B5
       len 含 14 B 头、不含 FCS；< 60 补 0（以太最小帧 64 含 FCS）
  └─ frame_descriptor_t d{ .frame_base = phyaddr_t(pa + off), .len = len }
  └─ rc = dev->send_frame_async(&d, 1, &token)      // 失败即放弃本帧
  └─ rc = dev->tx_wait_on(token)                    // 真阻塞，保证顺序
```

- **为什么每帧 `tx_wait_on`**：tester 端按「run_begin → log × N → run_end」
  的顺序判一轮；等待是顺序的唯一保证。v1 命令频率是人手打字级别，
  一次等待的代价远小于乱序带来的判据复杂度。批量策略见 §13.3。
- **一轮的帧序固定**：`run_begin` → `log`（逐条）→ `run_end`。
  `run_end` 之后到 `finish_cmd()` 之间只允许出现 `busy`（不属于任何一轮），
  不允许插进下一轮的 `run_begin`。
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

### 5.8 `confirm`

- 执行期间 `finish_cmd()` 还没到（`cmd_in_flight=1`），此时：
  `spdb_rx_slot_expect(confirm_rsp)` → 发 `confirm_req`（§2.4）→
  `slot_wait/take`。`take` 后 expect 清空：一次命令只认一次确认。
- 确认期间到达的 `cmd` 仍按 busy 丢弃（`cmd_in_flight` 优先于 expect）。
- v1 没有 tester→SUT 心跳：tester 已死时 kshell 线程会永久阻塞在
  `slot_wait()`。这是 §0.1 明确接受的边界（外部复位是唯一出口）。

---

## 6. 收摊与断线

| 事件 | SUT 行为 | tester 行为 |
|---|---|---|
| `exit` / 脚本 EOF | `on_end`：发 `bye` + 一次 `tx_wait_on`（该原语无超时；phase 离开 ready 时立即返回失败），再走 `finish` | 收 `bye` → 打印原因、flush、退出 0 |
| `script.finish=RESET` | 同上（bye 在 reset 之前） | 同上，然后回到“等 hello” |
| panic | 无 `bye`（v1） | 超时，报“无 bye”并保留日志 |
| 掉电 / 硬复位 | 无 `bye` | 超时，报“无 bye” |
| 脚本先执行 `r8169 offline` | `ready()` 变 false；TX 拒绝、`rx_stop` 的 quiesce 叫醒等待者 | 断链超时 |

- `bye` 是体验优化，不是正确性保证；tester 必须有超时兜底。
- 前端收摊顺序固定：`spdb_rx_slot_stop()`（注销；之后槽才可清空）
  → 释放自己的 TX 页。**不调 `dev->rx_stop()`**：RX 归 `online/offline`。
- tester 主循环：`等 hello → 服务一轮 → bye 或断链 → 等 hello`，
  这样 SUT 复位后不会被当成旧会话。

---

## 7. boot_cfg 键

| 键 | 类型 | 默认 | 说明 |
|---|---|---|---|
| `kshell.frontend` | u64 | 4 | 2 = SPDB_NET |
| `spdb.nic.bdf` | text | 空 | 如 `03:00.0`；为空 → 工厂失败 |
| `spdb.tester.mac` | text | 空 | 如 `xx:xx:xx:xx:xx:xx`；为空 → 工厂失败 |
| `spdb.handshake_retries` | u64 | 5 | hello 重试次数 |
| `spdb.handshake_timeout_ms` | u64 | 1000 | 每次等待 ack 的上限 |
| `spdb.rx_depth` | u64 | 1024 | **仅 D1/D2 测量环**（临时，S5 删除）；生产单槽不需要 |
| `spdb.rx_stride` | u64 | 16384 | 同上 |

- **机器相关的值（BDF / MAC）只写在 `real_mechain_test/machines/<m>/machine.json`**，
  kernel 仓只定义 schema 与默认值（宪法 §7.8 仓库分工）。
- 所有值缺失/非法时**不能猜**，直接让工厂失败并降级。
- 前端**不读** `r8169` / `e1000e` 专属键：哪个驱动、要不要固件，由装配层
  在 ② 内部决定。

---

## 8. 前端契约映射

| `kshell_v2_frontend` 字段 | SPDB 实现 |
|---|---|
| `in_ctx` / `out_ctx` | 同一个静态 ctx（单连接，天然共用；内含 `net::device*`） |
| `get_line` | `expect(cmd)` → `slot_wait` → `slot_take(view)` → 拷子头 `text`；执行完 `finish_cmd` |
| `confirm` | 发 `confirm_req`，阻塞等 `confirm_rsp`；无响应按拒绝 |
| `emit_one_run` | `record_count/for_each` → 每条一个 `log` 帧（逐帧 `tx_wait_on`）→ 最后发 `run_end`（本轮最后一帧） |
| `position` | nullptr（无“脚本行号”概念） |
| `on_end` | 发 `bye` + 一次 `tx_wait_on`，然后 `spdb_rx_slot_stop` |
| `name` | `"spdb_net"` |

---

## 9. 失败形态清单（全部落在 `net::device` 的可见面上）

| 现象 | 可能原因 | 观测点 |
|---|---|---|
| 工厂返回 nullptr | boot_cfg 缺键 / 装配层无此 BDF / `ready()==false` / 握手超时 / 版本不一致 | 启动日志一条 `spdb: ...` |
| tester 侧握手报错 | 公共头 `version` 与 tester 不一致 | tester stderr；SUT 侧等不到应答 → 落回 SCREEN |
| 收不到 cmd | tester MAC 配错 / 目的 MAC 不是本机 / sink 没注册 / RX 没开 | `dev->rx_ready()`；`spdb_rx_slot_stats().stored`；驱动 `unhandled[spdb]` |
| 收到帧但丢弃 | `spdb_parse` 失败 / 不在期待里的 subtype | 单槽 `bad_frame`、`wrong_subtype` |
| 命令被丢但 tester 没收到 busy | 只发得出 run_end 之后的补发；执行期间无处可发 | 单槽 `busy_cmd`；tester 侧超时 |
| cmd 执行了但 tester 收不到输出 | TX 环满 / 未 `tx_wait_on` / 缓冲被提前复用 | `send_frame_async` 返回值、`tx_free_slots()`、前端 `tx_rejected` |
| 发送中途放弃 | `tx_wait_on` 返回 `SRC_LOC()`（phase 离开 ready） | `dev->ready()`、前端断链计数 |
| 收到 run_begin 但迟迟没有 run_end | 命令还在跑 / SUT 死在执行中 | tester 用 run_begin 的 t0 + 自己的超时判；日志帧照常打印 |
| run_begin 与 run_end 的 seq 不配对 | 前端序号没在 take 后自增 | 前端 `seq_mismatch` 计数；属实现错误 |
| tester 先收到 run_end 后收到 log | 未按顺序 wait | 实现错误，不是协议错误 |

---

## 10. 与其它前端的关系

- 与 SCRIPT / SCREEN / CI **互斥**：同一时刻只有一个 `kshell_v2_frontend`。
- SPDB_NET 生效时**不落 kout 日志**（与 SCREEN 同口径）；日志走 `log` 帧。
- CI 的魔法断点不受影响（不同前端）。

---

## 11. 非目标（v1）

- 不做加密 / 认证（可信链路假设）。
- 不做多 tester / 多会话。
- 不做 tester→SUT 心跳与断线检测。
- 不做分片（单条日志 < 1500）。
- 不做广播发现 / MAC 学习。
- 不让驱动认识 SpDB 子协议；不让前端认识具体驱动。
- 不做多网卡 / 设备热插拔；`net::device` 多实例留给将来（届时装配层改
  签名，协议层不动）。

---

## 12. 落地拆分（每跳可编译）

| 跳 | 内容 | 自证 |
|---|---|---|
| **S0** | ✅ 已落地（`f06882e` / `9e78a56` / `0778f5e`）：`net::device` 纯虚接口；`spdb_rx` 设备无关；r8169 RX 收口成 sink、`online` 内常开；sink 运行期热插拔；`rx_d1/rx_d2` 改走 `spdb_rx` | 编译 + TCG 通过；**实机三窗回归（S0-c3）待跑** |
| **S1** | `spdb.*` boot_cfg 键 + 装配层 `netdev_bring_up(bdf)` + `kshell_v2_spdb_frontend()` 骨架（恒返 nullptr）+ 选择链降级到 SCREEN | TCG 启动不 panic；`kshell.frontend=2` 时落回 SCREEN；`spdb status`-类日志能看到 BDF 解析结果 |
| **S2** | 单槽接收（`spdb_rx_slot`，含 `spdb_parse`）+ hello 双向协商（SUT 发起、tester 回同型帧）+ 宿主工具 `Tools/spdb-kshell`（只做握手） | 实机：SUT 打 `hello`，工具校验版本后回 `hello`，SUT 进命令循环；版本不一致时 tester 报错、SUT 落回 SCREEN |
| **S3** | cmd → run_begin → log* → run_end 最小闭环（含 TX 页分配与逐帧 `tx_wait_on`）+ busy 补发 | 网线发 `meminfo`，拿回完整日志 + `run_end`；忙时第二条 cmd 被丢并回 busy |
| **S4** | confirm + bye + 降级/超时 | 危险命令走确认；`exit` 后 tester 收到 `bye` |
| **S5** | 拆脚手架：删 `rx_d1/rx_d2/rx_slot`、`spdb-tester` 测试流；删 `spdb_rx` 深槽环（生产只剩单槽）；memdump 协议作废清单 | 命令面只剩生产接口 |

S0 已把「持续 RX」这件事交给驱动：前端只需要注册 sink，不需要自己开环。
生产接收走单槽（§5），D1/D2 的深槽环只活在 S5 之前。

---

## 13. 待拍板 / 未验证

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
6. **前端错误可见性**：SPDB_NET 生效时按 §10 不落 kout。工厂失败/握手失败
   这一条「为什么落回 SCREEN」要不要破例打一行到 kout（GOP/串口）？
   不打则现场无痕，打则违反「不落 kout」的口径 —— 需要一个明确取舍。
7. **单槽模块的落点**：新建 `spdb_rx_slot.{h,cpp}`（推荐，D1/D2 槽环原样
   保留到 S5），还是把 `spdb_rx` 改造成「单槽生产路径 + 深环测量路径」两种
   模式？前者改动面小、删除干净；后者少一个文件但两种语义挤在一起。
8. **busy 帧是否足够**：`dropped` + `last_status` 两字段够不够 tester 把
   「忙时被丢的那条」和「刚完成的 run」分开？还是要在 tester 侧约定
   「收到 busy 一律重发、不推进命令流」就够了（v1 建议后者，字段只做诊断）？
9. **序号复位与溢出**：握手成功后 `seq` 从 1 起；u32 回绕（>40 亿轮）
   v1 认为到不了，不特判。若将来要长期挂机，再决定是否按 64 位或按
   握手重置——不改帧宽度的做法是「tester 只要求严格递增，不要求连续」。
10. **`expect` 是否允许中途换类型**：`confirm` 在执行中把 expect 从 `{}`
   改成 `{confirm_rsp}`。这条路径要不要限制成「只有 cmd_in_flight 时才允许
   设置」？不加限制的话，任何线程都能改期待，属于误用面；加限制则
   hello（握手期没有 cmd_in_flight）需要另一个入口。
