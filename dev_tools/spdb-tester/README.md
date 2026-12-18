# spdb-tester — SpDB 数据链路 tester / SUT

单线程、AF_PACKET 链路层原始 socket 的 D1/D2 数据链路激励与自测工具。

> **本工具是首选实现**（设计方 2026-12-02 决定）。
> `real_mechain_test/tools/` 下的 Python + C 组合（`d1_stress.py` /
> `d1_stress_tx.c` / `d1_link.py`）**共存保留、不再演进**，仅作备查 ——
> 实机实验请用本工具。

---

## 为什么重写

旧实现是两个进程：Python 监听 `rx_req`、再 `subprocess` 起 C 发送器回灌。
收与发分在两处、中间靠命令行传参，时序不可控，也说不清「实验的边界在哪」。

本工具用**一个线程、一个 socket、一个事件循环**重写：

```
recv ──→ 只认 rx_req（实验开始帧）──→ sendmmsg 批量回灌 seq=0..limit-1
  ↑                                                       │
  └───────────────── 灌完，回到 recv ─────────────────────┘
```

- `recv` 只认实验开始帧；背景流量、自己发的帧、别的协议一律计数丢弃（`ignored`）。
- 认出 `rx_req` 才是「一个窗口」的开始与结束 —— 没有锁、没有线程间交接、
  没有丢唤醒的可能。
- 发帧用 `sendmmsg` 批量提交：64 B 线速 1.42 Mpps，每帧一次系统调用会被
  syscall 开销卡在几十万 pps。

## 分层

设计方口径：**「可以用稍微包装一点的层」** —— 包系统调用，不包协议。

| 文件 | 职责 | 不做什么 |
|---|---|---|
| `packet_socket.hpp` | `socket`/`bind`/`ioctl`/`poll`/`recv`/`sendmmsg` 的薄封装，含资源生命周期与错误传递 | 不认识 SpDB、不知道 `rx_req` |
| `spdb_frame.hpp` | SpDB 帧的构造与解析（纯函数 + 常量） | 不碰任何系统调用 |
| `spdb_tester.cpp` | 参数、状态机、两个角色 | —— |

「薄」的界定：libc 的 `socket`/`bind`/`sendmmsg` 本身就是系统调用的 1:1
包装，再往下 `syscall()` 裸调只会多抄一遍出错处理。真正要手写的是
**参数的语义**（`sockaddr_ll` 怎么填、为什么要 promisc、为什么
`ignore_outgoing`），这些全在注释里。

## 机器事实不进代码

`--iface` **必填、无默认值**；本机 MAC 与 MTU 运行时 `ioctl` 读。
仓库里不出现任何具体网卡名或 MAC。

唯一的地址常量 `02:00:00:00:00:01` 是 **D1 协议指定的测试目的地址**，
不是任何一台机器的真值 —— kernel 侧 `rx_req` 固定发往它，tester 必须开
promisc 才收得到（真实网卡的 MAC 过滤在硬件里）。

## 构建

```sh
cmake -S dev_tools/spdb-tester -B build-spdb-tester
cmake --build build-spdb-tester          # 产物 build-spdb-tester/spdb-tester
```

独立 CMake 工程（同 `dev_tools/postmortem`）：根工程是 freestanding 内核构建
（`-nostdlib` / 禁 libc），本工具相反，两套编译选项不能共处一个 target 树。

运行需要 `CAP_NET_RAW`：

```sh
sudo build-spdb-tester/spdb-tester --iface <if>
# 或能力面更小的一次性授权（比 setuid root 好）：
sudo setcap cap_net_raw,cap_net_admin+ep build-spdb-tester/spdb-tester
```

## 自测（不需要 root）

```sh
dev_tools/spdb-tester/selftest.sh                  # 1514×1000 + 9014×500 + 60×2000
dev_tools/spdb-tester/selftest.sh --linger --len 1514 --limit 500
```

`unshare -rn` 新建 user+net namespace，里面自带 `CAP_NET_ADMIN` /
`CAP_NET_RAW`，够建 veth、开 AF_PACKET —— **不需要 sudo**。改完代码的第一道
闸门，跑绿了再上实机。

拓扑：`spdb-sut` ←→ `spdb-tester` 一对 veth（MTU 10000），sut 发 `rx_req`
并按 seq 置位图对账，tester 等 `rx_req` 后回灌。判据 `[spdb] sut: PASS`，
末行 `RESULT=PASS|FAIL`。

**注意 veth 自测覆盖不到的一点**：veth 不做 MAC 过滤，所以「不开 promisc
就收不到 `rx_req`」这条只在真实网卡上成立。veth 绿了不等于实机 promisc 生效。

## 实机用法

### tester（PSLaptop 侧，需要 sudo）

```sh
# D1：不加 linger（D1 有断联判据与 deadline）
sudo build-spdb-tester/spdb-tester --iface <tester_iface> --timeout 0

# D2：必须 --linger（D2 消费者无超时出口，停手会让作业永久 pending）
sudo build-spdb-tester/spdb-tester --iface <tester_iface> --timeout 0 \
     --window-timeout 15 --linger
```

`--timeout 0` = 常驻直到 Ctrl-C；tester 要**先起**，SUT 的 `rx_req` 随时会到。

### sut（仅自测）

```sh
build-spdb-tester/spdb-tester --role sut --iface <if> --len 1514 --limit 1000
```

## 输出格式

**每行实验输出带墙钟时间戳**（`[epoch.mmm]`），用 `CLOCK_REALTIME` 取：

```
[1796200536.442] [spdb] tester: iface=... mac=... mtu=9000 ...
[1796200536.743] [spdb] rx_req #1: guest=... len=1514 limit=1000 session=0x...
[1796200536.745] [spdb] window 1: SENT=1000 UNIQUE=1000 LINGER=0 ELAPSED_MS=1 ...
```

为什么每行都要打：SUT 侧 kshell 行首 `[ts]` 是内核单调微秒（起点本次开机），
本程序这边是 Linux `CLOCK_MONOTONIC` —— **两个钟不同源、不可比**，于是
「tester 何时启动 / `rx_req` 何时到达」无法与 SUT 的窗口对表。第 3 轮就是
因此没看出 tester 晚起，把 1514 窗的 0/1000 误读成复现。

用墙钟而非 MONOTONIC：跨机对表必须与另一台机器的墙钟同量纲 —— SUT 的
`date` 命令给的 `epoch=` 正是 POSIX 秒。整数部分直接做差，小数部分区分
同秒内的先后。

对表方法（SUT 侧每轮 `rx_d1` 前都打了 `date`）：

```
SUT:    date: epoch=1796200536 utc=... mono_us=1368532
        [11187773] rx_d1: start ...          ← 行首 ts 是 mono_us 同源
        ↓
SUT 该行的墙钟 ≈ 1796200536 - (1368532 - 11187773)/1e6
tester: [1796200536.743] rx_req #1: ...       ← 直接就是墙钟
        ↓
两者相减 = rx_req 从发出到被收到的时延；再与 tester 的
[1796200536.442] tester: iface=... 比 → tester 是否晚起一眼可见。
```

`usage()` 与参数报错不带时间戳：那些发生在实验开始之前，没有时序可对。

窗口完成行的字段：

| 字段 | 含义 |
|---|---|
| `SENT` | 实际发出的总帧数（含 linger） |
| `UNIQUE` | 不同 seq 数（应等于 `rx_req` 的 limit） |
| `LINGER` | linger 阶段发的重复 seq 帧数 |
| `ELAPSED_MS` / `PPS` | 本窗口耗时与帧率 |
| `STOP` | `count`（发满）/ `window-timeout` / `linger-timeout` / `signal` |

## 退出码

| 码 | 含义 |
|---|---|
| 0 | 正常（sut 角色还要求判定 PASS） |
| 1 | 运行中出错（poll/recv/sendmmsg 失败，或 sut 判 FAIL） |
| 2 | 参数错误 / 打开 socket 失败 |

## 与旧工具的关系

| | 本工具 | `real_mechain_test/tools/` |
|---|---|---|
| 语言 | C++23，单线程 | Python 监听 + C 发送器两进程 |
| 收发时序 | 同一循环，边界清晰 | subprocess 传参，时序靠运气 |
| 自测 | `selftest.sh`（免 root） | `scripts/d1_veth_selftest.sh` |
| 状态 | **首选，继续演进** | 共存保留，不再演进 |

帧格式与两侧实现逐字节一致（`spdb_frame.hpp` 头注列了全部偏移）。改格式
必须三处同步：kernel 的 `build_rx_req()` / `rx_d1_body()` 的 `hdr_ok`、
本工具、以及备查的旧工具。
