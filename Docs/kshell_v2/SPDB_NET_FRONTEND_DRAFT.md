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
11. **日志打包**（2026-12-02 追加）：一个 log 帧装「尽可能多的完整记录」，
   绝不跨帧切记录；帧级引入 `frame_seq`（本轮内从 1 起），只用于缺口统计与
   和落盘日志对表。新旧格式对比与装帧规则见 §2.2。
12. **v1 不做日志重传**（2026-12-02 追加）：实际业务里除了线上实时日志，
   还有一份落盘日志，两份可以交叉校验；为丢包引入留存环 + NACK + 旁路环
   不值得。`log_nack(12)` 只占号不启用，SUT 不消费；理由与替代校验见 §5.9。

---

## 1. 分层与职责

```
┌────────────────────────────────────────────────────────────────┐
│ L3  kshell 前端（本草案）                                        │
│   get_line ← cmd 帧 → run_begin                                  │
│   emit_one_run → log 帧 × N（打包）→ run_end（本轮最后一帧）       │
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
| 2 | log | SUT→tester | 12 + 记录条目流 |
| 3 | run_end | SUT→tester | 40 |
| 4 | confirm_req | SUT→tester | 8 + 命令名 |
| 5 | confirm_rsp | tester→SUT | 8 |
| 6 | heartbeat | tester→SUT | **v1 不实现**（占号） |
| 7 | bye | SUT→tester | 8 |
| 8 | hello | 双向（SUT 发起，tester 应答） | 8 |
| 9 | — | **已释放** | — |
| 10 | busy | SUT→tester | 8 |
| 11 | run_begin | SUT→tester | 28 + 命令正文 |
| 12 | log_nack | tester→SUT | **预留（v1 不启用）** |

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

### 2.2 log（2）—— 多条记录打包

```
+0  u16 version=1
+2  u16 bytes=12
+4  u32 frame_seq      // 本轮内从 1 起；缺口统计 / 与落盘日志对表
+8  u16 record_count
+10 u16 pad
+12 record[record_count]   // 条目流，见下
```

每条 record 条目（紧密相邻，不做对齐）：

```
+0  u32 seq        // exec_log_record.seq（会话全局单调）
+4  u64 ts_us      // exec_log_record.ts_us
+12 u16 body_len   // ≤ 1024（LOG_LINE_MAX）
+14 u8  level      // klog::level_t
+15 u8  flags      // 0
+16 char body[body_len]
```

- **一个条目 = 一条完整记录，绝不跨帧切记录**。装帧规则：只要
  `帧长 + 16 + body_len ≤ 9014` 就继续塞；塞不下就把整条留到下一帧。
  单条记录最大 1024 B，所以一帧最多装约 560 条空记录 / 8 条满行。
- 解析：从 `subhead + bytes` 起逐条读 `record_count` 条，任意一次越界即
  整帧判坏（`bad_frame`）。帧里不带「总长」字段，长度由外层 L2 长度给。
- 收益（不含 FCS）：旧格式一条记录 = 14 + 20 + body；新格式 = 14 + 12
  帧头 + n×(16 + body)。短行（~60 B）线上开销从 ~57% 降到 ~27%，
  满行（1024 B）从 ~3.3% 降到 ~2%；同时 TX 完成次数、tester 侧收包
  次数都按 `record_count` 摊薄。
- 文本渲染（颜色、缩写、时间格式）全归 tester；SUT 只送二进制。

### 2.3 run_end（3）

```
+0  u16 version=1
+2  u16 bytes=40
+4  u32 seq          // 与本轮 run_begin 同一个序号（run_seq）
+8  u64 mono_us      // 结束时刻：ktime::get_microsecond_stamp()
+16 u64 epoch_ms     // 结束时刻：RTC 锚定墙钟（ms 粒度）
+24 u32 records      // 本轮日志记录总条数（Σ record_count）
+28 u32 frames       // 本轮 log 帧总数 = 最高 frame_seq
+32 u32 elapsed_ms   // = (结束 mono_us − run_begin mono_us) / 1000
+36 u32 status       // 0=ok 1=unknown_cmd 2=parse_error 3=too_long 4=internal
```

- **run_end 是本轮最后一帧 TX**：所有 `log` 帧都 `tx_wait_on` 完成之后
  才发它。`frames` 告诉 tester 本轮应有的 `frame_seq` 范围，配合 `records`
  算「线上收到了多少、少了多少」，与落盘日志对表用（§5.9）。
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

### 2.9 log_nack（12）—— 预留，v1 不启用

帧格式先占号留档，**SUT 不消费、tester 不发**：

```
+0  u16 version=1
+2  u16 bytes=12
+4  u32 run_seq
+8  u16 range_count
+10 u16 pad
+12 range[range_count] // { u32 first_frame; u16 count }
```

- 放弃理由：实际业务同时有线上日志与落盘日志，两份可交叉校验；为偶发
  丢包维护留存环 + NACK + 旁路环的复杂度不划算（设计方 2026-12-02）。
- 号保留但**不得改作他用**：将来若出现「落盘日志不可用、只能靠线上」
  的部署，再按原设计启用，帧格式与 `frame_seq` 都已经预留好。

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

开启 SPDB_NET 必须三键同时成立，缺一即工厂失败：

| 键 | 值 |
|---|---|
| `kshell.frontend` | `2`（SPDB_NET） |
| `spdb.nic.driver` | `e1000e` 或 `r8169` |
| `spdb.tester.mac` | tester 的 6 字节单播 MAC |

```
kshell_v2_spdb_frontend():
  ① 校验三键（缺失/非法/未知驱动名 → nullptr）
  ② dev = netdev_bring_up(spdb.nic.driver)   // 扫 PCIe → 构造 → online
  ③ dev->ready() == false → nullptr
  ④ dev->rx_start()                          // 幂等
  ⑤ spdb_rx_slot_start(dev)                  // 注册 spdb sink（单槽）
  ⑥ dev->station_mac(src) + 读 link_* 记一行日志
  ⑦ spdb_rx_slot_expect(hello)；发 hello（dst=spdb.tester.mac，
     nonce=N），等 tester 回来的 hello(nonce=N)（有界重试）
  ⑧ 填充静态 frontend（in_ctx == out_ctx == &g_ctx）
  任一步失败 → 回滚（spdb_rx_slot_stop → 不碰设备 RX）→ 返回 nullptr
```

**② 装配层做什么**：按驱动名扫 PCIe、构造静态实例、上电。

```
net::device* netdev_bring_up(const char* driver);   // 候选签名
```

- `"r8169"`：扫 `10ec:8168`（XID 白名单在 `online` 内部）；从 initramfs
  取 `/firmware/rtl8168h-2.fw`（资产表 → `initramfs_lookup`），
  再 `online(&blob)`。
- `"e1000e"`：扫它支持的 device id，构造 `e1000e_device_v1_t` 后 `probe()`。
- 同型号多张卡：v1 取**第一张**并记日志（不做 BDF 选择器，真需要再加）。
- 返回 nullptr = 没扫到 / 构造失败 / 上电失败；每一步失败都要能说清是哪步
  （前端只看到 nullptr，原因落 kout/日志后端）。

**为什么是驱动名而不是 BDF**：BDF 随机器与插槽变，驱动型号稳定；扫描本来
就要按厂商/设备号匹配，BDF 只是结果，不该让用户先算出来。**为什么 `net::device`
不含 online**：`net_device.h` 的「分工」段说得很清楚——e1000e 是 `probe()`、
r8169 是 `online(fw)`，固件字节来自 initramfs，这些是装配决策，不是协议契约。

**上下文与幂等**：

- 工厂在 `kthread_ymir` 的 `spawn_kshell_frontend()` 里同步执行，是线程上下文，
  允许睡眠 / 等链路；**不能**推迟到 `get_line` 再上电，否则选择链无法在
  失败时降级。
- `kshell_v2_frontend_for()` 在选择链里可能被调用多次，工厂必须用静态状态
  做一次性构造：**首次失败缓存 nullptr，首次成功缓存指针**，后续直接返回，
  绝不重复 online。

### 4.2 选择链降级（按环境分叉）

SPDB 工厂失败（缺键 / 扫不到卡 / online 失败 / 握手超时 / 版本不一致）
时按运行环境降级，**不走 `CI_MAGICBP`**：

```
SPDB_NET 失败 ─┬─ ENV_BARE_METAL        → SCREEN（i8042 + GOP）
               └─ ENV_KVM / ENV_TCG     → SCRIPT（initramfs 顺序脚本）
                                          └ 脚本不可用 → SCREEN → 最后 NONE
```

- 真机上 `CI_MAGICBP` 能力门（补丁 QEMU）必然不满足，老逻辑会一路退到
  NONE，把机器变成“无声砖头”。实体机要的是能敲键盘，所以落 SCREEN。
- KVM/TCG 是自动化环境，落 SCRIPT 才能继续跑 CI；脚本路径缺失时沿用现有
  行为再退 SCREEN。
- `g_env`（`exec_env_detect.h`）在选择链里现读，不需要额外的 boot_cfg 键。
- 只有 `kshell.frontend == 2` 才尝试 SPDB；其它取值的行为完全不变。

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
| 12 | log_nack | tester→SUT | ❌ 预留不启用 | — | 永远丢 |
| 0/2/3/4/7/10/11 | SUT→tester | ❌ 方向相反 | — | 永远丢（回环 / 串味） |
| 9 | （已释放） | — | ❌ | 永远丢 |

结论三条：

1. **三个前瞻消费者时间上互斥**：握手 → 命令循环，`confirm` 是执行期间的
   子阶段。同一时刻只有一个「我在等什么」。
2. **这三者不能是队列**。深度 > 1 的缓冲会把「忙时发来的 cmd」推迟到下一次
   执行 —— 而 v1 的协议要求**丢弃并告知 tester**（§5.2）。深度 = 1 + 显式
   忙碌门，才是这个协议的语义。
3. **没有旁路**：v1 不做日志重传（§5.9），RX 侧只有这一扇期待门。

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
执行结束 → 发 log 帧（打包 + 双缓冲）→ 发 run_end（3：同一 seq + t1）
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
  RAM 拷贝」，槽本身不需要物理地址；一块 9014 B 静态数组足够。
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
  │  log × N（打包）        │  emit_one_run（多记录/帧，双缓冲流水）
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
- `slot_wait()` 被 quiesce 叫醒且无帧 → 按收摊处理，不是协议错误。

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

- **非日志帧逐帧等**：`hello` / `run_begin` / `run_end` / `confirm_req` /
  `bye` / `busy` 一帧一个 token，提交后立刻 `tx_wait_on`。它们数量少、
  要求严格顺序，不值得为它们引入流水。
- **日志帧双缓冲**：`log` 不逐帧等。发送器只管两个 9014 B 帧槽 A/B：
  - 填 A → `send_frame_async(&dA, 1, &tokA)`；
  - 填 B → `send_frame_async(&dB, 1, &tokB)`（此时 A 还在飞）；
  - 回填 A 之前 `tx_wait_on(tokA)`，然后提交下一帧 → 交替推进；
  - 顺序仍由 TX 描述符环保证（先提交的先上线），不需要逐帧等待；
  - 本轮最后一帧提交完 → **等齐两个 token** → 再发 `run_end`。
  - 只有两个槽：不做留存环、不保留历史帧（v1 不重传，§5.9）。
- **一轮的帧序固定**：`run_begin` → `log`（打包流水）→ `run_end`。
  `run_end` 之后只允许 `busy`（不属于任何一轮）；不允许插进下一轮的
  `run_begin`。
- **缓冲归属**：驱动不复制帧内存。A/B 两块各自只在自己的 token 完成前
  持有；回填前必须 `tx_wait_on` 旧 token，保证设备不再读这块内存。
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

### 5.9 日志完整性：不做重传，靠两份日志交叉校验

**决定（设计方 2026-12-02）**：v1 不实现日志重传。实际业务里除了线上实时
日志，还有一份落盘日志，两份可以交叉校验；为偶发丢包维护留存环 + NACK +
旁路环不值得。`log_nack(12)` 占号但禁用（§2.9）。

线上侧仍然保留三个可观测量的理由：

| 字段 | 用途 |
|---|---|
| `log.frame_seq` | 本轮内帧序连续；tester 统计缺口位置（不是重传句柄） |
| `run_end.frames` | 本轮应有多少帧 → 少了几帧一眼可见 |
| `run_end.records` | 本轮记录总条数 → 与 `Σ record_count` 对账 |

**交叉校验怎么做**

```
线上：tester 收到的记录（按 seq）      ┐
                                       ├─ 按记录 seq 对齐、比正文
落盘：SUT 日志卷里的同一轮记录（按 seq）┘
```

- 记录头里的 `seq` 是**会话全局单调**的（与持久层同口径），两份日志天然
  可对齐；线上缺的记录会表现为 seq 空洞，直接去落盘那份补齐/核对。
- 因此「线上丢一帧」不再影响结论正确性，只影响实时观感。
- 前提：`rfs-kernel` 日志卷可挂载。若本次启动没有可用日志卷（落盘镜像
  缺失 / 挂载失败），这条兜底不存在 —— 属于已知部署约束，不是协议缺陷；
  tester 侧应在会话报告里注明「无落盘对表」。

**不做的东西（明确）**

- 不做 ACK / 滑动窗口 / 留存环 / 重传请求；SUT 发完即忘。
- 不因丢帧重发或重跑命令；tester 只标记缺口。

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
| `spdb.nic.driver` | text | 空 | `e1000e` / `r8169`；空或未知 → 工厂失败 |
| `spdb.tester.mac` | text | 空 | `xx:xx:xx:xx:xx:xx`（单播）；空/非法 → 工厂失败 |
| `spdb.handshake_retries` | u64 | 5 | hello 重试次数 |
| `spdb.handshake_timeout_ms` | u64 | 1000 | 每次等待 ack 的上限 |
| `spdb.rx_depth` | u64 | 1024 | **仅 D1/D2 测量环**（临时，S5 删除）；生产单槽不需要 |
| `spdb.rx_stride` | u64 | 16384 | 同上 |

- **三键互锁**：`kshell.frontend=2` + 合法 `spdb.nic.driver` +
  合法 `spdb.tester.mac`，缺任何一个都不开启 SPDB，按 §4.2 降级。
- **MAC 校验**：能解析成 6 字节、是单播（首字节 bit0=0）、非全零、非广播，
  且不等于本机 `station_mac`；任一条不满足 = 非法。
- **机器相关的值（驱动型号 / MAC）只写在
  `real_mechain_test/machines/<m>/machine.json`**，kernel 仓只定义 schema
  与默认值（宪法 §7.8 仓库分工）。
- `BOOT_CFG_VAL_TEXT` 的上限是 36 字符，驱动名（≤6）与 MAC（17）都放得下，
  不需要改 schema 的文本宽度。
- 前端**不读** `r8169` / `e1000e` 专属键：要不要固件、扫哪个 device id，
  由装配层在 ② 内部按驱动名决定。

---

## 8. 前端契约映射

| `kshell_v2_frontend` 字段 | SPDB 实现 |
|---|---|
| `in_ctx` / `out_ctx` | 同一个静态 ctx（单连接，天然共用；内含 `net::device*`） |
| `get_line` | `expect(cmd)` → `slot_wait` → `slot_take(view)` → 拷子头 `text`；执行完 `finish_cmd` |
| `confirm` | 发 `confirm_req`，阻塞等 `confirm_rsp`；无响应按拒绝 |
| `emit_one_run` | `record_count/for_each` → 按 9014 B 打包成 `log` 帧（多记录/帧）→ 双缓冲流水提交 → 等齐后发 `run_end` |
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
| tester 报日志缺帧 | 链路偶发丢包 | 线上 `frame_seq` 缺口 vs 落盘日志（§5.9）；不重传 |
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
| **S1** | `spdb.*` boot_cfg 键 + 装配层 `netdev_bring_up(driver)` + `kshell_v2_spdb_frontend()` 骨架（恒返 nullptr）+ 选择链按环境降级（bare→SCREEN / KVM·TCG→SCRIPT） | TCG 启动不 panic；`kshell.frontend=2` 且缺键时落 SCRIPT；真机同条件落 SCREEN |
| **S2** | 单槽接收（`spdb_rx_slot`，含 `spdb_parse`）+ hello 双向协商（SUT 发起、tester 回同型帧）+ 宿主工具 `Tools/spdb-kshell`（只做握手） | 实机：SUT 打 `hello`，工具校验版本后回 `hello`，SUT 进命令循环；版本不一致时 tester 报错、SUT 落回 SCREEN |
| **S3** | cmd → run_begin → log*（打包 + 双缓冲）→ run_end 最小闭环；busy 补发 | 网线发 `meminfo`，拿回完整日志 + `run_end`；忙时第二条 cmd 被丢并回 busy |
| **S4** | confirm + bye + 降级/超时 | 危险命令走确认；`exit` 后 tester 收到 `bye` |
| **S5** | 拆脚手架：删 `rx_d1/rx_d2/rx_slot`、`spdb-tester` 测试流；删 `spdb_rx` 深槽环（生产只剩单槽）；memdump 协议作废清单 | 命令面只剩生产接口 |

S0 已把「持续 RX」这件事交给驱动：前端只需要注册 sink，不需要自己开环。
生产接收走单槽（§5），D1/D2 的深槽环只活在 S5 之前。

---

## 13. 待拍板 / 未验证

1. **装配层放哪**：`netdev_bring_up(driver)` 由 `src/net/` 的设备装配模块
   实现（内部 `#include` 两个驱动头，前端与 `src/net/spdb/` 不 include 驱动）。
   更细的取舍：r8169 的固件查找（资产表 + initramfs）放在装配层还是让
   `r8169_device_v1_t` 自己拿？驱动契约是「只收已定位的 blob」，所以只能
   在装配层做。附带问题：装配层要不要把 `online` 的耗时/失败原因也落一份
   可读日志（前端只看到 nullptr）。
2. **S0-c3 实机回归**：`rx_d1/rx_d2` 三窗是否与 RX3 完全一致（判据不变），
   以及 `rx_ok ≈ sink_delivered + Σunhandled + 帧级丢弃` 恒等式是否成立。
3. **`Tools/spdb-kshell` 的形态**：C++（复用 `spdb_frame_common.h`）还是 Python
   （快，但要复制常量）？建议 C++，与 `spdb-tester` 同目录风格。
4. **memdump 作废的实际动作**：删除 `src/include/abi/spdb_memdump.h` 与
   宿主 server，还是只标记 deprecated？删除范围需要单独确认。
5. **前端错误可见性**：SPDB_NET 生效时按 §10 不落 kout。工厂失败/握手失败
   这一条「为什么落回 SCREEN」要不要破例打一行到 kout（GOP/串口）？
   不打则现场无痕，打则违反「不落 kout」的口径 —— 需要一个明确取舍。
6. **单槽模块的落点**：新建 `spdb_rx_slot.{h,cpp}`（推荐，D1/D2 槽环原样
   保留到 S5），还是把 `spdb_rx` 改造成「单槽生产路径 + 深环测量路径」两种
   模式？前者改动面小、删除干净；后者少一个文件但两种语义挤在一起。
7. **busy 帧是否足够**：`dropped` + `last_status` 两字段够不够 tester 把
   「忙时被丢的那条」和「刚完成的 run」分开？还是要在 tester 侧约定
   「收到 busy 一律重发、不推进命令流」就够了（v1 建议后者，字段只做诊断）？
8. **序号复位与溢出**：握手成功后 `seq` 从 1 起；u32 回绕（>40 亿轮）
   v1 认为到不了，不特判。若将来要长期挂机，再决定是否按 64 位或按
   握手重置——不改帧宽度的做法是「tester 只要求严格递增，不要求连续」。
9. **`expect` 是否允许中途换类型**：`confirm` 在执行中把 expect 从 `{}`
   改成 `{confirm_rsp}`。这条路径要不要限制成「只有 cmd_in_flight 时才允许
   设置」？不加限制的话，任何线程都能改期待，属于误用面；加限制则
   hello（握手期没有 cmd_in_flight）需要另一个入口。
