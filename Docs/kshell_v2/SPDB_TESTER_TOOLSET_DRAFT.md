# SpDB tester 侧用户态工具集设计草案

> 状态：**draft**（设计方拍板前随时可改，不承诺与代码一致）
> 建立：2026-12-02
> 关联：
> - SUT 侧协议 / 前端草案 `Docs/kshell_v2/SPDB_NET_FRONTEND_DRAFT.md`（帧表、单槽接收、boot_cfg）
> - 帧头契约 `src/include/net/spdb/spdb_frame_common.h`（**本工具集直接 include**）
> - 日志记录字段 `src/include/log/exec_log_slice.h`（`seq / ts_us / level / body`）
> - 日志级别 `src/include/log/printk.h`（`INVALID=0 < INFO=1 < NOTICE=2 < WARNING=3 < ERROR=4 < FATAL=5`）
> - 链路层原语先例 `dev_tools/spdb-tester/`（`packet_socket.hpp` / 单线程事件循环）
> - 现有 D1/D2 工具 `dev_tools/spdb-tester/spdb_tester.cpp`（S5 删除测试流，原语保留）

---

## 0. 一句话

tester 侧 = **一个常驻链路守护进程 `spdbd`** + **一个函数式 IPC 命令行 `spdb-run`**：

```
spdb-run meminfo            # 一条命令，stdout 是纯文本日志（级别/序号/时间戳），退出码即结果
spdb-run meminfo | awk -F'\t' '$1=="ERROR"'
```

`spdbd` 独占网卡（或 QEMU 的 L2 后端）、维护 SUT 会话、随时听 `hello`；
`spdb-run` 只是 IPC 客户端，进程退出不影响会话——上一条命令结束、下一条命令
可以直接发，不需要重新握手。

---

## 0.1 边界（v1）

| 做 | 不做 |
|---|---|
| 单 daemon ↔ 单 SUT | 多 tester / 多 SUT |
| 一条链路、严格串行执行 | 命令并发 / 流水线 |
| 被动等 `hello`（SUT 发起） | daemon 主动探测 / ARP / 广播发现 |
| 实时日志流式输出 | 日志重传（SUT 侧已定不做，这里也不造） |
| IPC 只走 JSON Lines（命令 + 日志） | 大块数据 / 文件传输（未来的 FTP 之类绝不走本通道） |
| QEMU 的 e1000e（tap / socket 两种接法） | 用户态 slirp（`-netdev user`，不传 L2） |
| 单播 + 以太类型过滤 | 加密 / 认证 |

**与 SUT 侧同一条硬边界**：tester 不做协议扩展。帧格式以
`spdb_frame_common.h` 为唯一真值，tester 侧不"猜字段"、不降级解析。

---

## 1. 进程与分层

### 1.1 三个进程角色

```
┌──────────────┐   JSON Lines / unix stream    ┌──────────────┐
│  spdb-run    │◀─────────────────────────────▶│              │
│  spdb-tail   │        (IPC, 本地)            │    spdbd     │
│  spdb-status │                               │  (常驻)      │
└──────────────┘                               └──────┬───────┘
                                                      │ L2 帧
                                        ┌─────────────┴─────────────┐
                                        ▼                           ▼
                                  AF_PACKET                    QEMU socket
                              (真网卡 / tap)               (4 B 大端长度前缀)
                                        │                           │
                                        ▼                           ▼
                                     LpVice 网卡              QEMU e1000e
                                    (SUT, 实机)              (SUT, VM)
```

- **`spdbd`**：唯一碰链路、唯一持会话状态的进程。常驻，随开机/CI 起，Ctrl-C 收摊。
- **`spdb-run` / `spdb-tail` / `spdb-status`**：短命客户端，通过本地 unix socket
  与 daemon 说话。它们**不碰网卡**，不需要 root/CAP_NET_RAW。
- **`spdb-emu`**（可选，自测用）：扮演 SUT 侧的脚本化对端，经 socketpair / veth
  和 `spdbd` 对接，用来在无 SUT 的情况下验证 daemon 状态机。

### 1.2 为什么 `spdbd` 是单线程事件循环

**结论：v1 单线程 `poll()` 循环，一个链路 fd + N 个客户端 fd。**

理由逐条：

1. **协议本身严格串行**：SUT 一次只跑一条命令，`cmd → run_begin → log* → run_end`
   是一条线；并行只会把「谁在等什么」拆成需要锁的状态。
2. **没有阻塞点需要线程去救**：daemon 不与 SUT 做同步 RPC（`confirm` 也是
   事件驱动：收到 `confirm_req` 问客户端，客户端回一条 IPC 消息）。唯一可能
   阻塞的是「客户端 stdout 慢」，那是**客户端**的事，daemon 侧用非阻塞 socket
   + 有界出队缓冲处理（§4.4），不引入线程。
3. **与已验证的先例同构**：`dev_tools/spdb-tester` 就是「一个线程、一个 socket、
   一个事件循环」；它的时序问题最少，D1/D2 的踩坑都在这套模型下收敛。
4. **hello 应答延迟天然满足**：`hello` 到达 → 同一轮 poll 内回帧，不需要任何
   跨线程唤醒。

**代价与接受**：单线程里 daemon 自己不能做重活（例如把每帧同步 `fsync` 到磁盘）。
所以：

- **daemon 不做任何日志落盘**（设计方 2026-12-02：这不是 spdbd 的职责，不设
  `--spool`）；要留档用客户端的 `--save`；
- 需要「收完再批量处理」的重活，交给客户端；
- 如果将来真出现第二个必须并行的角色（例如同时在同一条链路做 pcap 取证），
  **只加一个只读的旁路线程**，会话状态机仍然单线程——这条限制写死，免得后人
  把 FSM 拆散。

### 1.3 目录与产物

```
dev_tools/spdb/
├── CMakeLists.txt              # 独立工程（宿主 libc / C++23），同 dev_tools/postmortem
├── link/
│   ├── link.hpp                # 抽象：open / poll_fd / recv / send / mtu / mac / carrier
│   ├── af_packet.hpp           # 从 dev_tools/spdb-tester/packet_socket.hpp 迁移演进
│   └── qemu_socket.hpp         # QEMU -netdev socket 的 4 B 大端长度前缀封装
├── wire/
│   ├── spdb_wire.hpp           # include 内核 spdb_frame_common.h + 宿主侧构造/解析辅助
│   └── render.hpp              # 记录 → 文本（级别名 / 墙钟 / 转义）
├── ipc/
│   └── jsonl.hpp               # 极简 JSON Lines 编解码（无第三方依赖）
├── daemon/
│   └── spdbd.cpp               # poll 循环 + 会话 FSM + confirm 仲裁
├── cli/
│   ├── spdb_run.cpp            # 函数式：一命令一次调用
│   ├── spdb_tail.cpp           # 只读跟随
│   └── spdb_status.cpp         # 一次性查询
├── emu/
│   └── spdb_emu.cpp            # SUT 侧脚本化模拟器（自测）
└── selftest/
    └── run.sh                  # socketpair 自测：握手 + 一轮 + 缺口注入
```

产物名：`spdbd`、`spdb-run`、`spdb-tail`、`spdb-status`、`spdb-emu`。

> `dev_tools/spdb-tester/` 在 S5 按 SUT 草案删除测试流；`packet_socket.hpp` 是**原语**，
> 迁进 `dev_tools/spdb/link/` 后原目录可整体删除，不保留两份。

---

## 2. 链路层抽象（link）

### 2.1 三种部署形态

| 场景 | SUT 侧 | tester 侧 `spdbd` 参数 | root | 备注 |
|---|---|---|---|---|
| 实机 | LpVice 真网卡 `enp3s0` | `--link iface:enp0s31f6` | 需要 `CAP_NET_RAW` | 独占网卡；同链路另有 SSH 时用 BPF 过滤 |
| VM + tap（最保真） | QEMU `-device e1000e` | `--link iface:spdbtap0` | 建 tap 要 root；daemon 可 setcap | tap 两端 MTU 都要 ≥ 9000 |
| VM + socket（免 root） | QEMU `-device e1000e` | `--link qemu:127.0.0.1:12345` | **不需要** | 点对点，无 MAC 过滤；CI 首选 |

`spdbd` **不提供 `--link auto`**：监听对象必须显式。一台机器可以同时起
多个实例（实机一张卡 + QEMU 一个端口），各自 `--sock`，互不冲突（§4.1）。

三种形态在 daemon 里是**同一个 `link` 接口**，FSM 与协议层零差别：

```cpp
struct link {
    virtual int  fd() const = 0;
    virtual bool open(std::string* err) = 0;
    virtual int  recv(uint8_t* buf, size_t cap) = 0;      // >0 字节数，0 = 无帧
    virtual int  send(const uint8_t* buf, size_t len) = 0;
    virtual bool local_mac(uint8_t out[6]) = 0;           // 不可知 → false
    virtual int  mtu() const = 0;                         // 0 = 未知
    virtual bool carrier() const = 0;                     // 本机侧物理链路（可选）
};
```

### 2.2 `packet` 后端（真网卡 / tap）

沿用 `dev_tools/spdb-tester/packet_socket.hpp` 的做法，只补三处：

1. **默认不开 promisc**。SpDB 的 `hello` 是**单播到 tester MAC**，正常 MAC 过滤
   就能收到；D1/D2 时代的目标地址是协议常量假 MAC，才必须 promisc。
   调试/对端配错时给 `--promisc` 开关，默认关。
2. **默认挂经典 BPF 过滤器 `ether proto 0x88b5`**（`SO_ATTACH_FILTER`）。
   实机上这条网卡同时跑 SSH/其它流量，不过滤会让用户态白读所有包，
   也让 `poll` 抖动。过滤在**内核**做，不影响协议。
3. **保留 `PACKET_IGNORE_OUTGOING`**，避免把自己的 TX 再收上来；老内核不支持时
   由协议层按方向丢弃并计数（与旧工具同口径）。

`local_mac()`：`ioctl(SIOCGIFHWADDR)`；`mtu()`：`ioctl(SIOCGIFMTU)`；
`carrier()`：`ioctl(SIOCGIFFLAGS)` 的 `IFF_RUNNING`（仅诊断）。

### 2.3 `qemu` 后端（`-netdev socket`）

QEMU 的 `socket` netdev 是**裸 L2 流**，每帧前缀 **4 字节大端长度**：

```
+0 u32 be  payload_len
+4 u8[len] 完整以太帧（含 14 B 头，不含 FCS）
```

启动方式：

```sh
# QEMU 当 TCP server，daemon 连进来
qemu-system-x86_64 ... \
  -netdev socket,id=n0,listen=127.0.0.1:12345 \
  -device e1000e,netdev=n0,mac=52:54:00:12:34:56

spdbd --link qemu:127.0.0.1:12345 --src-mac 52:54:00:00:00:02
```

- **为什么不用 `-netdev user`**：slirp 在 L3 终结，客人的自定义 EtherType
  出不来，SpDB 根本不通。写进文档，避免后人踩。
- `e1000e` 模型 QEMU 2.5+ 自带；guest 侧就是 `spdb.nic.driver=e1000e`。
- **点对点、无 MAC 过滤**：tester 的 `--src-mac` 与 SUT 的
  `spdb.tester.mac` 只是让帧头合法，网关不会拦。两端给同一对合成值即可
  （例如 tester `52:54:00:00:00:02`、SUT 由 `-device ...,mac=` 指定）。
- daemon 仍然按真实语义填 `dst = SUT MAC`（从 `hello.src` 学，§2.4），
  不因为"反正没人过滤"就乱填——实机与 VM 的行为必须一致，否则 VM 绿的
  用例上真机就分叉。

### 2.4 MAC 从 `hello` 学，boot.cfg 只配 tester 侧

SUT 的 `hello` 是单播到 `spdb.tester.mac`，帧头 `src` 就是 SUT 自己的 MAC。
所以 daemon 不需要 `--sut-mac`：

```
收到 hello → 记 sut_mac = eth.src，session_epoch++，后续所有 TX 的 dst = sut_mac
```

- `--peer-mac` 只作为**调试覆盖**（例如在 hello 之前要发诊断帧），正常不用。
- 这与 SUT 草案 §4.1 的三键互锁正好互补：SUT 只需知道 tester MAC，
  tester 只需知道自己的 MAC（`ioctl` 读或 `--src-mac` 给），SUT MAC 自动学。

### 2.5 MTU / promisc / 过滤 三条落地检查

daemon 启动时做一次 `--check`：

```
[spdbd] link=iface:enp0s31f6 mac=<real-mac> mtu=9000 carrier=up
[spdbd] warn: mtu 1500 < 9000，>1514 B 的 log 帧会在本机被丢
```

- **MTU 必须 ≥ 9000**（`kSpdbMaxL2 = 9014` 含 14 B 头）。实机直连也要交换机
  支持；`ip link set dev <if> mtu 9000` 是 tester 侧必做项，写进 README。
- MTU 不够时**不阻止启动**（小命令仍能跑），但每轮启动横幅打警告，
  并且日志帧超 MTU 时驱动会丢——daemon 只会看到 `run_end.frames` 缺口，
  不会误判成协议错误。这条写进 §6.3 的缺口解释。
- promisc 默认关；BPF 默认开。

---

## 3. 常驻 daemon `spdbd`

### 3.1 职责清单

| 职责 | 说明 |
|---|---|
| 独占链路 | 一个进程持有网卡/socket；同一时刻只允许一个 daemon 绑一条链路 |
| 会话管理 | 等 `hello` → 校验版本 → 回 `hello(nonce)` → `READY`；`bye`/重启回 `LISTEN` |
| 命令执行 | 串行：一次一条 `cmd`，等 `run_begin` 接受，收 `log*`，等 `run_end` |
| 确认仲裁 | `confirm_req` → 问**发起该轮的客户端** → 回 `confirm_rsp` |
| 日志分发 | 把记录流式转成 IPC 消息；统计 `frame_seq` / `records` 缺口 |
| 存活监听 | 随时接受 `hello`（SUT 重启信号）；`bye` 是正常收摊 |
| 诊断 | `spdb-status` 查询计数器；不写内核日志、不碰 SUT 内部状态 |

### 3.2 会话状态机

```
            ┌──────────────────────────────────────────────┐
            │                 LISTEN                        │
            │  链路已开，等 hello；可接受客户端 run 请求     │
            └───────┬──────────────────────────────▲────────┘
       hello(valid) │                              │ bye / link down
                    ▼                              │
            ┌────────────────┐                    │
            │  HANDSHAKE     │  version 不等 → 报错，断开链路（不猜）
            │ 回 hello(nonce)│
            └───────┬────────┘
                    │ 回帧成功
                    ▼
            ┌──────────────────────────────────────────────┐
            │                 READY                         │
            │  会话建立；等 run 请求；任何时刻再来 hello     │
            │  = SUT 重启 → 丢弃当前轮，回到 HANDSHAKE      │
            └───────┬──────────────────────────────▲────────┘
       run 请求      │                              │ run_end / 错误
                    ▼                              │
            ┌────────────────┐                    │
            │ RUN_SUBMIT     │  cmd 已发，等 run_begin（超时重发）
            └───────┬────────┘                    │
                    │ run_begin(seq, t0, 回显)     │
                    ▼                              │
            ┌──────────────────────────────────────────────┐
            │                 RUN_ACTIVE                    │
            │  log* 流式转发；confirm_req → 问客户端        │
            │  run_end → 结算；gap 统计 → 回 READY          │
            └──────────────────────────────────────────────┘
```

- **`READY` 收到 `hello`** = SUT 复位：当前轮（如果有）以
  `error= sut_reboot` 结束，客户端拿到明确错误，不会把旧轮日志记成新轮。
- **`LISTEN` 收到 `cmd` 之外的东西**：一律计数丢弃（SUT 没握手就发帧属于
  异常，不缓存）。
- **`RUN_SUBMIT` 重发**：`run_begin` 是 SUT 的「接受契约」——没收到它，
  说明命令没被执行（SUT 草案 §2.8），重发安全。收到 `run_begin` 之后再
  超时，**绝不重发**（会重复执行），只报 `run_started_no_end`。

### 3.3 「心跳监听」到底监听什么

v1 **没有** SUT→tester 心跳（subtype 6 是 tester→SUT，且未实现），
所以 daemon 不能声称"能判断 SUT 活着"。它监听的是这几种**事件**：

| 信号 | 方向 | 判读 | daemon 动作 |
|---|---|---|---|
| `hello` | SUT→tester | SUT 启动 / 复位 | `session_epoch++`，`READY`；中断当前轮 |
| `bye` | SUT→tester | SUT 正常收摊（exit/reset/shutdown/offline） | 结束会话，回 `LISTEN` |
| `confirm_req` | SUT→tester | 会话在执行命令且需要人 | 转发给所属客户端 |
| `run_begin/log/run_end` | SUT→tester | 会话在执行 | 正常消费 |
| **长时间无帧** | — | **不能判死**：空闲等命令本来就不发帧 | 仅 `spdb-status` 报 `idle_for_ms`，不自动断链 |
| NIC `IFF_RUNNING=0` | 本机内核 | 本机侧网线/对端物理断开 | 报 `link_down`，断开客户端轮；不伪造 SUT 状态 |

**这一条必须写死**：把「空闲」误判成「SUT 死了」会诱导实现出
「tester 重连/重发」的伪机制，而 v1 双方都没有能力处理它。
若要真正的存活判定，得先加协议帧（subtype 6 或等价物），那是另一笔。

### 3.4 日志接收与缺口统计

每收到一个 `log` 帧：

1. 校验 `frame_seq`：期望 `last_frame_seq + 1`；跳号 → 记缺口区间（不补、不重传）。
2. 逐条解析记录条目（`record_count` 条，任一条越界 → 整帧 `bad_frame`）。
3. 每条记录立即转 IPC `record` 消息给所属客户端（流式，不攒到 `run_end`）。
4. 累计 `records_got += record_count`。

`run_end` 到达时对账：

```
frames_expected = run_end.frames
frames_got      = 已收到的不同 frame_seq 数
records_expected= run_end.records
records_got     = 累计条数
```

- 三个数不一致 → 发 `gap` 消息（§4.2），并在客户端 stderr 打一行摘要；
- **不重传、不重跑**（SUT 草案 §5.9）。缺口是观测结果，不是错误恢复点。
- `run_end.status != 0` 时日志仍照常转发（错误信息本身是日志）。

### 3.5 `confirm` 仲裁（daemon 只收集，不裁决）

设计方 2026-12-02：**daemon 层只负责把 `confirm_req` 转给发起该轮的执行者，
不自作主张批准危险命令；超时按失败处理（参照 sudo 的超时失败）。**
「批准」这个动作永远发生在 `spdb-run` 那一端的人手里。

```
confirm_req(name) 到达
  └─ 找该轮的 owner client（执行者）
       ├─ 执行者带 --confirm=yes（IPC run 消息 confirm=yes）→ 立即回 yes=1
       └─ 执行者默认 ask：
            ├─ 是 tty → 发 IPC {"t":"confirm"}；
            │            CLI 要求用户**重新敲一遍命令名**（sudo 式），
            │            一致才回 yes=1，否则 yes=0
            └─ 非 tty → CLI 回 yes=0，并在 stderr 说明需要 --confirm=yes
```

- 等待上限 `--confirm-timeout-ms`（默认 60 s）；超时 daemon 回 `yes=0`，
  SUT 侧按拒绝执行。**daemon 没有 `--confirm=no` 这类默认裁决开关**——
  它只负责转发与计时。
- `--confirm=yes` 是**明确的人工预先授权**（等价 `sudo -n` 已授权场景），
  只对执行者有效；观察者无权答复，daemon 不接受非 owner 的 `confirm_reply`。
- 客户端中途断开：本轮后续 `confirm_req` 一律回 `yes=0`，run 继续读到
  `run_end`（SUT 侧没有取消帧），然后回 `READY`。
- SUT 在等 `confirm_rsp` 期间是阻塞的（SUT 草案 §5.8），所以 daemon 必须
  及时回；确认请求不进入命令队列。

### 3.6 多客户端：执行者唯一，观察者随意

- daemon 允许**多个 IPC 连接**；**同一时刻只有一个执行者（executor）**，
  观察者数量不限（设计方 2026-12-02）。
- 执行请求串行：其它 `run` 请求进入 FIFO（`--queue`，默认 8，满则
  `error=queue_full`），保证 `spdb-run a; spdb-run b` 这种脚本顺序不互相踩。
  排队中的请求在轮到自己之前不占链路、不预发 `cmd`。
- 观察者（`spdb-tail` / `spdb-run --follow`）收到**所有轮次的全部输出**
  （设计方 2026-12-02：默认呈现全部），`--run-seq` / `--min-level` 只是可选过滤；
  不占执行位、不参与 `confirm`。
- 每个客户端一条独立出队缓冲（§4.4），观察者慢了不拖累执行者。
- `spdb-status` 可随时插入，只读。

### 3.7 超时表

| 阶段 | 参数 | 默认 | 超时动作 |
|---|---|---|---|
| 等客户端连上 | — | — | 不超时（daemon 就是常驻） |
| 等 `hello` | — | — | 不超时（SUT 可能还没开机）；`spdb-run` 侧有 `--connect-timeout` |
| 等 `run_begin` | `--accept-timeout-ms` | 2000 | 重发 `cmd`，最多 `--accept-retries`（默认 3）；仍无 → `error=no_accept` |
| 等 `run_end` | `--run-timeout-ms` | 0（关） | 0 = 只要还在收帧就等；非 0 超时 → `error=run_timeout`，**不重发** |
| 等执行者答复 `confirm` | `--confirm-timeout-ms` | 60000 | 超时按拒绝（`yes=0`）回；daemon 不自行批准 |
| 链路静默告警 | `--idle-warn-ms` | 300000 | 只在 `spdb-status` 报，不断链 |

### 3.8 收摊

- `SIGINT/SIGTERM`：停止接受新 `run`，等在跑的那一轮自然结束（或
  `--kill-after-ms` 强退，强退**不发**任何帧给 SUT）。
- 关闭顺序：客户端 socket → 链路 fd → 释放缓冲。
- **daemon 永远不发 `bye` 给 SUT**：`bye` 是 SUT 的收摊宣告（SUT 草案 §2.5），
  tester 没有「让 SUT 关机」的帧。要 SUT 停，发 `exit` / `shutdown` 命令。

---

## 4. IPC 协议（JSON Lines over unix stream）

### 4.1 socket 与握手

- 路径：`--sock` > `$SPDB_SOCKET` > `$XDG_RUNTIME_DIR/spdbd.sock` >
  `/run/spdbd.sock`。
- **多实例**（设计方 2026-12-02）：`spdbd` 必须被**显式**指定监听对象
  （`--link iface:...` / `--link qemu:...`），**不做 `auto`**——隐式回退会在
  实机上误连到 tap。同一台机器可以同时起多个实例（例如一个占 `00:1f.6`
  的 I219 做 LpVice 的 tester，另一个连 QEMU 的 socket 端口），资源不冲突，
  条件只是**每个实例 `--sock` 不同**：

  ```sh
  spdbd --link iface:enp0s31f6        --sock /run/spdbd-lpvice.sock
  spdbd --link qemu:127.0.0.1:12345   --sock /run/spdbd-qemu.sock
  ```

  单次性的 `spdb-run` / `spdb-tail` / `spdb-status` 通过**注入环境变量**
  选择实例（`--sock` 优先级更高）：

  ```sh
  SPDB_SOCKET=/run/spdbd-qemu.sock spdb-run meminfo
  ```
- 权限：`0600`，owner = 启动 daemon 的用户（用 `setcap` 跑 daemon，见 §8）。
- 传输：**UTF-8 JSON，一行一个对象，`\n` 分隔**。为什么不用二进制：
  一条记录 ≤ 1 KB，IPC 量是 KB/s 级；JSON 行可以直接用 `socat - UNIX-CONNECT:...`
  调试、可以在日志里肉眼读，收益远大于几个字节的开销。
- 客户端连上后第一条必须是：
  ```json
  {"t":"hello","proto":1}
  ```
  daemon 回：
  ```json
  {"t":"hello_ok","proto":1,"daemon":"0.1.0","pid":1234}
  ```
  `proto` 不等 → daemon 回 `{"t":"error","code":"ipc_version"}` 并关闭。

### 4.2 消息表

客户端 → daemon：

| `t` | 字段 | 说明 |
|---|---|---|
| `run` | `id`, `argv`（已拼好的整行）, `confirm`(`ask/yes`), `timeout_ms`, `follow` | 提交一条 kshell 命令 |
| `confirm_reply` | `id`, `yes` | 回答 `confirm` 请求 |
| `cancel` | `id` | 尽力而为；SUT 无取消帧，只是本地放弃并继续读到 `run_end` |
| `subscribe` | `filter`（`min_level`, `run_seq`） | 观察者模式 |
| `status` | — | 查询 |

daemon → 客户端：

| `t` | 字段 | 说明 |
|---|---|---|
| `hello_ok` | `proto`, `daemon`, `pid` | IPC 握手 |
| `session` | `state`(`listen/ready`), `sut_mac`, `session_epoch`, `link` | 会话变化时推 |
| `run_accepted` | `id`, `run_seq` | 已把 `cmd` 发上线 |
| `run_begin` | `id`, `run_seq`, `sut_mono_us`, `sut_epoch_ms`, `cmd_echo` | 转述 SUT 的接受契约 |
| `record` | `id`, `run_seq`, `seq`, `level`, `ts_us`, `wall_us`, `frame_seq`, `body` | 一条日志 |
| `confirm` | `id`, `name` | SUT 要确认 |
| `gap` | `id`, `run_seq`, `missing_frames`, `frames_expect/got`, `records_expect/got` | 缺口 |
| `run_end` | `id`, `run_seq`, `status`, `records`, `frames`, `elapsed_ms`, `mono_us`, `epoch_ms` | 本轮结束 |
| `bye` | `reason`, `last_status` | SUT 收摊 |
| `truncated` | `id`, `dropped_bytes` | 客户端太慢，出队缓冲溢出（§4.4） |
| `error` | `id`(可空), `code`, `msg` | 见 §4.3 |

约定：

- `id` 由客户端生成，**每连接内单调**；daemon 在所有 run 相关消息里原样带回。
- `run_seq` 是 SUT 生成的（SUT 草案 §2.8），用于跨客户端对表；`id` 是 IPC 层的。
- `record.body` 是原始字节转成 JSON 字符串：控制字符按 JSON 转义
  （`\n`、`\t`、`\u00XX`），保证一条记录一行、不破坏行协议。

### 4.3 错误码

| `code` | 场景 | 客户端退出码 |
|---|---|---|
| `usage` | 参数错误 | 2 |
| `ipc_version` | IPC 协议版本不匹配 | 2 |
| `no_daemon` | socket 连不上 | 3 |
| `link_down` | 链路打不开 / 物理断了 | 3 |
| `mtu_small` | MTU < 9000（仅警告，不致命） | — |
| `bad_hello` | 公共头版本不一致 / 魔数错 | 3 |
| `no_accept` | 重发 `cmd` 后仍无 `run_begin` | 4 |
| `run_timeout` | 有 `run_begin` 但超时没 `run_end` | 4 |
| `sut_reboot` | 轮次中收到新的 `hello` | 7 |
| `sut_bye` | 轮次中收到 `bye` | 7 |
| `busy` | SUT 回 `busy(10)`（理论不该发生，daemon 已串行）；**daemon 不自动重发，原样转给 `spdb-run` 定夺** | 5 |
| `confirm_denied` | 危险命令没被批准（用户拒绝 / 非 tty 且无 `--confirm=yes` / 超时） | 1 |
| `queue_full` | 执行队列满 | 5 |
| `slow_consumer` | 客户端出队缓冲溢出 | 6 |

### 4.4 背压与截断

- 每个客户端一条**有界出队缓冲**（默认 4 MiB）。写 socket 用非阻塞；
  缓冲满时**不阻塞链路**：
  - 该客户端被标 `truncated`，停止给它发 `record`，直到本轮 `run_end`；
  - 本轮结束后发 `{"t":"truncated","id":..,"dropped_bytes":N}`，客户端以 6 退出；
  - 观察者被截断不影响执行者。
- **为什么不是「暂停读链路」**：暂停读只会让内核 socket 缓冲溢出，帧被丢，
  结果是**悄悄丢日志**——比明确截断更糟。
- 真要保证不丢：`spdb-run --save FILE`（客户端边收边落盘）。daemon 不落盘
  （§9）。kshell 是人类速度，这条主要是 `dmesg` 这类大输出时的保险。

---

## 5. CLI

### 5.1 `spdb-run` —— 函数式入口

```
spdb-run [options] -- <kshell_cmd> [args...]
spdb-run [options] "<kshell_cmd> [args...]"
spdb-run [options] --raw <kshell_cmd> <kshell_args...> EOL [options]
```

语义：**一次调用 = 一条命令 = 一轮**，CLI 自身不持有任何会话状态（会话在
`spdbd` 里）。stdout 只有日志记录，stderr 只有 daemon/客户端自己的诊断
（§6.3）。退出码见 §6.4。

> 命令名可安装一个 `spdb-sh` 软链作为别名，语义与 `spdb-run` 完全相同
> （设计方原话里的「函数式 bash_script」就是它）。

行为：

```
连 daemon（--connect-timeout，默认 30s，等 hello/ready）
   → 提交 run
   → 流式打印 record
   → 收到 run_end → 打印摘要到 stderr → 退出
```

选项：

| 选项 | 默认 | 说明 |
|---|---|---|
| `--sock PATH` | 见 §4.1 | IPC 路径 |
| `--connect-timeout MS` | 30000 | 等 daemon 就绪（含等 SUT 的 hello）；0 = 一直等 |
| `--timeout MS` | 0 | 本轮 `run_end` 超时；0 = 关 |
| `--confirm ask\|yes` | `ask` | `ask` = 像 sudo 一样要求用户重打命令名；`yes` = 人工预先授权；非 tty + `ask` 视为拒绝 |
| `--format plain\|json` | `plain` | §6.1 |
| `--tz local\|utc` | `local` | 墙钟显示时区（默认本地） |
| `--color auto\|always\|never` | `auto` | 只在 tty 上色；**默认输出无颜色** |
| `--save FILE` | — | 把 IPC 原始 JSON 行追加到文件（不依赖 stdout 消费者速度） |
| `--strict` | off | 出现缺口 / 截断也以非 0 退出 |
| `--quiet` | off | 不打印 stderr 摘要 |
| `--raw` | off | 从下一个参数起原样收集，直到字面量 `EOL` |
| `--eol TOKEN` | `EOL` | `--raw` 的终止符 |
| `--retry-busy N` | 0 | 收到 `busy` 后由 **CLI** 重发 N 次（daemon 不重发） |

**argv 拼接规则**：默认把 `--` 之后的参数用**单个空格**连接
（`spdb-run meminfo` → 发送 `meminfo`）。kshell 的分词只认**空格和 Tab**
（`src/kshell_v2/kshell_v2.cpp`），**没有引号/转义**，所以参数里不能含空格。
需要含空格的内容只能由命令自己定义编码方式——这条写进 `--help`，
不要假装支持 shell 引号。

**`--raw ... EOL`**（设计方 2026-12-02 的点子）：`--raw` 之后到**独立的
字面量 `EOL`** 之前的参数原样收集、空格连接后发送；`EOL` 之后继续按
`spdb-run` 的选项解析。这样命令参数和客户端选项可以共存：

```sh
spdb-run --raw dmesg tail 50 EOL --format json --save /tmp/r.jsonl
```

- 终止符默认 `EOL`，用 `--eol TOKEN` 换成别的（命令本身要发一个字面量
  `EOL` 时的解法）。
- `EOL` 必须是独立参数（前后有空格），不能是某个参数的后缀。
- 不带 `--raw` 时不需要 `EOL`；两种形式二选一，混用按用法错误处理。

空命令（`spdb-run ""`）不提交，直接退出 2。

### 5.2 `spdb-tail` —— 只读跟随

```
spdb-tail [--sock PATH] [--run-seq N] [--min-level WARNING] [--format plain|json]
```

- 默认**呈现全部输出**（设计方 2026-12-02）：所有轮次、所有级别；
  `--run-seq` / `--min-level` 是可选过滤，不是默认行为。
- 不占执行位、不参与 `confirm`（观察者无权批准；`confirm` 只发给执行者）。
- 用途：多终端排障、CI 旁路取证、人工盯 SUT 是否复位（`session` 消息）。
- Ctrl-C 退出不影响 daemon，也不影响正在跑的轮次。

### 5.3 `spdb-status` —— 一次性查询

```
spdb-status [--sock PATH] [--json]
```

输出（人类可读，一行一项）：

```
link      iface:enp0s31f6 mac=<real-mac> mtu=9000 carrier=up
session   ready epoch=3 sut=<peer-mac> idle_for_ms=4123
counters  rx=812 tx=97 bad=0 wrong=0 busy=0 gaps=0 truncated=0
queue     depth=0 running=-
```

`--json` 输出同内容的单个 JSON 对象，方便 CI 断言。

### 5.4 `spdb-emu` —— 自测用 SUT 模拟器

```
spdb-emu --link qemu:... 或 --pair-with <spdbd 的 socketpair 端>
         --script "hello,begin,logs=5,end" 
```

- 仅用于 `selftest/run.sh`：在**没有真 SUT** 的情况下验证 daemon 的
  `hello → run → log → run_end`、`confirm`、缺口注入（故意少发一帧）。
- 与内核 SUT 共用同一份 `spdb_wire.hpp` 编解码，保证字节级一致。
- 不是产品路径，不进 CI 的"验收"判据；只做 daemon 单元验收。

---

## 6. 输出规格（给 grep / awk / regex 用）

### 6.1 行格式

默认 `--format plain`：**每行一条记录，4 列，Tab 分隔**。

```
<LEVEL>\t<SEQ>\t<WALL>\t<BODY>
```

| 列 | 内容 | 例 |
|---|---|---|
| 1 `LEVEL` | `INFO` / `NOTICE` / `WARNING` / `ERROR` / `FATAL`（`0` → `INVALID`） | `ERROR` |
| 2 `SEQ` | `exec_log_record.seq`，十进制 | `57` |
| 3 `WALL` | 墙钟，`YYYY-MM-DDTHH:MM:SS.ffffff`（**本地时区默认**，`--tz utc` 切换）；无时基 → `-` | `2026-12-02T19:03:21.123456` |
| 4 `BODY` | 原正文；正文内部 `\n` `\t` `\0` 分别转义成 `\n` `\t` `\0`。**记录结尾的一个换行序列（`\n` / `\r\n`）先剥掉**（记录本身就是一行，行终止由 CLI 提供） | `meminfo: free=...` |

设计取舍：

- **为什么 Tab 而不是对齐空格**：`awk -F'\t'` / `cut -f` 是核心用途；
  对齐全靠 `column -t` 这类下游工具，不在上游做。
- **为什么级别在第一列**：`grep '^ERROR'` / `awk -F'\t' '$1=="ERROR"'` 都顺；
  按序号或时间过滤走第 2/3 列。
- **为什么正文在第 4 列且转义换行**：一条记录必须一行，否则下游行过滤失效。
  想要原始多行，用 `--format json` 或 `--save`。
  注意结尾换行不算「正文内部换行」：SUT 每条 body 自带结尾 `\n`，
  不剥掉它终端每行尾巴都会多一个字面量 `\n`（2026-12-03 实机反馈）。
- `--color` 默认 `never`（管道场景必须无 ANSI）；`auto` 只在 `isatty(1)` 上色，
  颜色加在级别列的前后，**不改列内容**。

`--format json`：一行一个 JSON 对象，等同 IPC `record` 消息（多 `frame_seq`），
给需要 `jq` 或保留原始字节的场合。

### 6.2 墙钟怎么来的（不是瞎猜）

SUT 的记录只带**单调时钟** `ts_us`（本次开机起点）。`run_begin` / `run_end`
同时带 `mono_us` 与 `epoch_ms`，所以：

```
wall_us(record) = run_begin.epoch_ms * 1000
                + (record.ts_us - run_begin.mono_us)
```

- 这是**一轮内的相对锚定**，精度到 µs 是插值，不是"墙钟有 µs 精度"——
  与 SUT 草案 §2.3 的口径一致。
- `record.ts_us == 0`（无时基）→ `WALL` 打 `-`，不要用 0 冒充 1970 年。
- 跨轮比较墙钟会有 ms 级漂移（每轮重新锚定 RTC）；跨机核对以
  `run_begin.epoch_ms` 为准。
- `--tz` 只影响显示（默认 local），`wall_us` 始终是 UTC 微秒。

### 6.3 缺口与摘要（stderr，不污染 stdout）

一轮结束时 stderr 打一行（`--quiet` 可关）：

```
spdb-run: run_seq=7 status=ok records=120/120 frames=5/5 elapsed=12ms
```

有缺口时先打缺口行：

```
spdb-run: gap: run_seq=7 missing_frames=3-4 frames=4/5 records=118/120
```

- 缺口**不重传**（SUT 草案 §5.9）；这里只报告。
- 常见原因写进文档：链路偶发丢包、MTU 不够导致大帧被丢、SUT 侧 TX 环满。
- `--strict` 下缺口/截断 → 退出码 6。

### 6.4 退出码

| 码 | 含义 |
|---|---|
| 0 | 本轮完成且 `run_end.status == 0` |
| 1 | `run_end.status != 0`（`unknown_cmd` / `parse_error` / `too_long` / `internal`） |
| 2 | 参数 / IPC 协议错误 |
| 3 | 链路 / 握手错误（daemon 或链路不可用、版本不一致） |
| 4 | 超时（等不到 `run_begin` 或 `run_end`） |
| 5 | 忙 / 队列满 |
| 6 | 日志缺口 / 截断（仅 `--strict`） |
| 7 | 轮次中 SUT 复位或 `bye` |

### 6.5 用法示例

```sh
# 一条命令，拿纯文本
spdb-run meminfo

# 只看错误，且按序号排序
spdb-run meminfo | awk -F'\t' '$1=="ERROR" {print $2, $4}' | sort -n

# 统计各级别条数
spdb-run dmesg | cut -f1 | sort | uniq -c

# 取时间戳 + 正文
spdb-run "rfs_trimmed info" | cut -f3,4

# 危险命令：非交互脚本必须显式 --confirm=yes
spdb-run --confirm=yes "rfs_trimmed mount /dev/nvme0n1p1"

# CI 里判断命令是否成功（只看退出码）
if spdb-run --quiet "meminfo" >/dev/null 2>&1; then echo ok; fi

# 大输出：落盘 + 事后分析（不依赖管道速度）
spdb-run --save /tmp/run7.jsonl "dmesg" > /tmp/run7.log

# 旁路盯 SUT 是否复位
spdb-tail --min-level WARNING
```

---

## 7. 与 kernel 侧的一致性

### 7.1 直接 include 内核头，杜绝"抄常量"

`src/include/net/spdb/spdb_frame_common.h` 只依赖 `<stddef.h>` / `<stdint.h>`，
宿主 C++ 可以直接包含。因此：

```cmake
target_include_directories(spdb_wire PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src/include)
```

`wire/spdb_wire.hpp` 只做两件事：

1. `#include "net/spdb/spdb_frame_common.h"` —— 结构体、常量、`spdb_parse` 唯一真值；
2. 加宿主侧构造/解析的小函数（`build_hello` / `build_cmd` / `build_confirm_rsp` /
   遍历 `log` 条目）。

**禁止**在 tester 侧复制一份偏移表或常量；发现需要新常量时改内核头
（尾部追加 + bump version 的纪律同样适用）。

### 7.2 版本与字数校验

- 收到任何帧先 `spdb_parse`；`version` 不等立即报 `bad_hello`/`bad_frame`，
  不降级解析（与 SUT 草案 §4.3 同口径）。
- `log` 条目流按 `bytes` 起点 + `record_count` 逐条走，越界即整帧坏。
- 静态断言：`sizeof(spdb_frame_common_head_t) == 8`、`kSpdbMaxL2 == 9014`
  在宿主侧同样生效（包含头即检查）。

### 7.3 帧方向表（tester 视角）

| subtype | tester 发？ | tester 收？ | 备注 |
|---|---|---|---|
| 1 cmd | ✅ | — | 一轮一条 |
| 2 log | — | ✅ | 多记录/帧 |
| 3 run_end | — | ✅ | 本轮最后一条 |
| 4 confirm_req | — | ✅ | 转发给客户端 |
| 5 confirm_rsp | ✅ | — | 只能回一次/命令 |
| 7 bye | — | ✅ | 回 `LISTEN` |
| 8 hello | ✅（仅应答） | ✅（SUT 发起） | 版本不一致即报错 |
| 10 busy | — | ✅ | 记 `busy`，重发该命令 |
| 11 run_begin | — | ✅ | 接受契约 |

tester **绝不主动发** `hello`；也**不发** `heartbeat`（subtype 6，v1 未实现）。

---

## 8. 构建 / 权限 / 部署

### 8.1 构建

```sh
cmake -S dev_tools/spdb -B build-spdb
cmake --build build-spdb -j
```

独立 CMake 工程（理由同 `dev_tools/spdb-tester`：根工程是 freestanding，
本工具走宿主 libc/AF_PACKET，两套编译选项不能同树）。

依赖：C++23、libc、Linux headers。**无第三方库**（JSON 是手写最小实现）。

### 8.2 权限

| 部署 | 做法 |
|---|---|
| 实机 / tap（要 `CAP_NET_RAW`） | `sudo setcap cap_net_raw,cap_net_admin+ep build-spdb/spdbd`，然后以普通用户运行 daemon；比 setuid root 权限面小 |
| systemd（推荐） | `AmbientCapabilities=CAP_NET_RAW CAP_NET_ADMIN`，`User=<你>` |
| QEMU socket 后端 | **完全不需要特权** |

示例 systemd user unit：

```ini
[Unit]
Description=SpDB link daemon
After=network.target

[Service]
ExecStart=%h/bin/spdbd --link iface:enp0s31f6
AmbientCapabilities=CAP_NET_RAW CAP_NET_ADMIN
Restart=on-failure
RestartSec=1

[Install]
WantedBy=default.target
```

多实例时用模板 unit（`spdbd@.service`），把 `--link` / `--sock` 作为实例参数，
每个实例一个 socket 文件。

### 8.3 实机前置

```sh
# 1) tester 网卡 MTU 抬到 9000（否则 >1514 B 的日志帧被丢）
sudo ip link set dev enp0s31f6 mtu 9000

# 2) 确认没有 IP 冲突 / 该网卡不跑别的服务（或依赖 BPF 过滤）
ip -br addr show enp0s31f6

# 3) 确认链路对端 link up
ip -br link show enp0s31f6

# 4) 启动 daemon
sudo -E spdbd --link iface:enp0s31f6 --verbose
```

SUT 侧 `boot.cfg`：`kshell.frontend=2` / `spdb.nic.driver=r8169`（或 e1000e）/
`spdb.tester.mac=<tester NIC MAC>`；这些属于机器 profile，落在
`real_mechain_test/machines/<m>/machine.json`，不进 kernel 仓（宪法 §7.8）。

### 8.4 QEMU 前置

```sh
# 免 root 路径
qemu-system-x86_64 ... \
  -netdev socket,id=n0,listen=127.0.0.1:12345 \
  -device e1000e,netdev=n0,mac=52:54:00:12:34:56

spdbd --link qemu:127.0.0.1:12345 --src-mac 52:54:00:00:00:02
```

SUT 侧 `spdb.tester.mac=52:54:00:00:00:02`、`spdb.nic.driver=e1000e`。
注意 QEMU 的 guest MAC（`mac=`）就是 SUT MAC，daemon 从 `hello.src` 自动学。

---

## 9. 非目标（v1）

- 不做日志重传 / ACK / 滑动窗口（SUT 侧已定，tester 侧不另造）。
- 不做 SUT 存活判定 / 心跳帧（subtype 6 未实现）；空闲不是死亡。
- 一个 `spdbd` 只对**一个 SUT、一条链路**；多个 daemon 可以共存在同一台
  机器上（不同网卡 / 不同 QEMU 端口，各自 `--sock`），但**不允许两个 daemon
  抢同一张网卡**。
- 不做命令并发；队列只保证顺序，不保证吞吐。
- 不做协议加密 / 认证。
- 不做 pcap 落盘（可组合 `tcpdump`，但不是本工具职责）。
- **daemon 不做日志落盘**（不设 `--spool`）；留档归客户端 `--save`。
- **不做 `--link auto`**：监听对象必须显式给，避免实机上误连 tap。
- 不做插件化链路后端（v1 只有 `iface:` 与 `qemu:` 两种）。

---

## 10. 落地拆分（与 SUT 侧 S1–S5 对齐）

| 跳 | 内容 | 自证 |
|---|---|---|
| **T1** | `dev_tools/spdb/link/`（从 `spdb-tester` 迁 `af_packet` + 新增 `qemu_socket`）+ `wire/`（include 内核头）+ `spdbd` 骨架（只开链路、打印 MAC/MTU、`--check`） | 实机 `spdbd --check` 打出正确 MAC/MTU；QEMU socket 能收到 `hello` |
| **T2** | daemon 会话 FSM（`LISTEN/HANDSHAKE/READY`）+ IPC（`hello/status/session`）+ `spdb-status`；`spdb-emu` 自测握手 | socketpair 自测：握手 → `READY`；版本不一致时两边都报错 |
| **T3** | `run` 流程：`cmd → run_begin → log* → run_end`、缺口统计、`spdb-run` 流式输出 + 退出码 | 自测一轮 5 条日志；实机 `spdb-run meminfo` 拿到完整日志与 `run_end` |
| **T4** | `confirm` 仲裁 + `bye` + `spdb-tail` + 超时/断链降级 | 危险命令走确认；`exit` 后收到 `bye`；SUT 复位时 `sut_reboot` |
| **T5** | 收尾：删 `dev_tools/spdb-tester` 测试流、`selftest/run.sh` 固化、README、CI 接线 | CI 无真 SUT 也能跑 `selftest`；实机/QEMU 两条路径同一套命令 |

T1 不依赖 SUT 侧 S1/S2 完成——daemon 可以先对 `spdb-emu` 自测；S2 完成后
再接真 SUT 的 `hello`。

---

## 11. 已拍板（设计方 2026-12-02）

| # | 议题 | 决定 |
|---|---|---|
| 1 | IPC 编码 | **只用 JSON Lines**；命令与日志走这条通道。未来可能的 FTP 之类大块传输**绝不走本通道**，另开 |
| 2 | 多客户端 | **执行者唯一，观察者随意，多客户端**；执行请求串行，观察者默认看全部输出 |
| 3 | `confirm` | **daemon 只收集执行者的答复，不自作主张**；超时按失败（sudo 式）。`spdb-run` 不带 `--confirm=yes` 时要求用户**重打一遍危险命令名** |
| 4 | 命令参数终止 | `--raw <kshell_cmd> <kshell_args...> **EOL**`，用独立字面量 `EOL` 标定命令结束；`EOL` 之后继续解析客户端选项（`--eol` 可改终止符） |
| 5 | `--spool` | **不搞**。日志落盘不是 spdbd 的职责，只有客户端 `--save` |
| 6 | 观察者权限 | 默认**呈现全部输出**，不需要 `--allow-tail` 之类的开关 |
| 7 | `spdb-emu` | **留在 `dev_tools/spdb/`**，长期测试会一直用 |
| 8 | 链路选择 | **必须显式给监听对象，不做 `--link auto`**；同一机器可起多个 `spdbd`（不同网卡 / 不同 QEMU 端口），各自 `--sock`；`spdb-run` 等用 `SPDB_SOCKET` 选实例 |
| 9 | `WALL` 时区 | **默认本地时区**；`--tz utc` 可切 |
| 10 | `busy` | **原样转发给 `spdb-run` 定夺**，daemon 不自动重发；CLI 提供 `--retry-busy N`（默认 0） |

### 11.1 仍待确认（小事）

1. **队列默认深度**：`--queue 8` 是否合适？队列满时回 `queue_full` 还是让
   新请求一直等（我倾向前者，失败快、不制造假排队）。
2. **`confirm` 超时默认值**：60 s 够不够（sudo 默认 15 min 是交互体验，不是
   安全边界；这里 SUT 是阻塞的，早失败更好）。
3. **`--retry-busy` 的退避**：固定间隔还是指数退避？建议固定 200 ms，简单可预期。
4. **`spdb-tail` 的启动点**：默认从「当前轮之后」开始，还是回放最近一轮的
   已收记录？我倾向只从连上之后开始，不回放（daemon 不存历史，符合「不落盘」）。
5. **`spdb-status --json` 的字段名**：是否要与 `session`/`counters` 的 IPC
   消息完全同名？我倾向同构，减少两套解析。
