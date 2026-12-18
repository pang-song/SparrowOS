# dev_tools/spdb — SpDB tester 侧工具集

> 协议真值：`src/include/net/spdb/spdb_frame_common.h`（本工程**直接 include**，不复制偏移）
> 设计正本：`Docs/kshell_v2/SPDB_TESTER_TOOLSET_DRAFT.md`
> 冻结接口 / E2E 计划：`Docs/kshell_v2/SPDB_E2E_QEMU_DRAFT.md`

一个常驻链路守护进程 `spdbd` + 短命 IPC 客户端。`spdbd` 独占网卡（或 QEMU 的
L2 socket），维护与 SUT 的会话；`spdb-run` 一次调用执行一条 kshell 命令，退出码
即结果；`spdb-tail` 只读跟随全部输出；`spdb-status` 查询计数器；`spdb-emu` 是
没有内核时用的脚本化 SUT 对端。

```
spdb-run ─┐
spdb-tail ─┤
spdb-status┼─ JSON Lines / unix socket ─ spdbd ─ L2 ─ SpDB SUT
spdb-emu ─┘
```

## 1. 构建

独立 CMake 工程（宿主 libc / C++23；根工程是 freestanding，不能同树）：

```sh
cmake -S dev_tools/spdb -B /tmp/build-spdb
cmake --build /tmp/build-spdb -j
```

产物：`spdbd`、`spdb-run`、`spdb-tail`、`spdb-status`、`spdb-emu`。

依赖：C++23、libc、Linux headers。**无第三方库**（JSON Lines 是手写最小实现）。

## 2. 权限

| 部署 | 要求 |
|---|---|
| `iface:`（真网卡 / tap） | `CAP_NET_RAW`（+ `CAP_NET_ADMIN` 用于 promisc） |
| `qemu:` / `qemu-listen:`（QEMU socket） | **完全不需要特权** |
| `spdb-run` / `spdb-tail` / `spdb-status` / `spdb-emu` | 永远不需要特权（不碰网卡） |

推荐 setcap 而不是 setuid root：

```sh
sudo setcap cap_net_raw,cap_net_admin+ep /tmp/build-spdb/spdbd
```

或 systemd：

```ini
[Service]
ExecStart=%h/bin/spdbd --link iface:enp0s31f6
AmbientCapabilities=CAP_NET_RAW CAP_NET_ADMIN
User=%u
```

### 2.1 socket 权限（sudo 启动时必看）

daemon 以 root/sudo 启动时，socket 默认属于 root，普通用户的 `spdb-run` /
`spdb-tail` 会连不上（`EACCES`）。两种解法：

```sh
# (a) sudo 启动 + 把 socket 交给调用者（推荐实机临时测试）
#     注意写法：$SUDO_UID/$SUDO_GID 只在 sudo 子进程的环境里有值，外层 shell
#     直接写会展开成空串；用 $(id -u):$(id -g) 取当前调用者更稳。
sudo spdbd --link iface:enp0s31f6 --sock /run/spdbd.sock \
           --sock-owner "$(id -u):$(id -g)" --sock-mode 0600

# (b) setcap 后以普通用户启动（上面 §2 的做法）
sudo setcap cap_net_raw,cap_net_admin+ep /tmp/build-spdb/spdbd
/tmp/build-spdb/spdbd --link iface:enp0s31f6 --sock /run/spdbd.sock
```

- `--sock-mode MODE`：八进制，默认 `0600`；bind 后 `chmod`。
- `--sock-owner UID[:GID]`：bind 后 `chown`。**失败会报错退出（退出码 3），
  不静默降级**——否则人会以为权限已经交接好了。只收数字 UID/GID（对应
  `$SUDO_UID` / `$SUDO_GID`）。

实机前置：tester 网卡 MTU ≥ 9000（`sudo ip link set dev <if> mtu 9000`），
否则 >1514 B 的 log 帧会被驱动丢掉，daemon 只会看到 `run_end` 的帧/记录缺口。
daemon 启动横幅会打印 MTU，并在 `mtu < 9000` 时警告（不阻止启动）；
`--require-mtu N` 则要求 `mtu >= N`，否则启动失败退出（实机测试用）。

## 3. 三种链路用法

```sh
# (a) 实机 / tap：AF_PACKET；默认不开 promisc，默认挂 ether proto 0x88b5 的 BPF
spdbd --link iface:enp0s31f6
# 需要看非本机 MAC 的帧时才加 --promisc

# (b) QEMU 当 server，daemon 主动连
#     qemu ... -netdev socket,id=n0,listen=127.0.0.1:12345 -device e1000e,netdev=n0,mac=...
spdbd --link qemu:127.0.0.1:12345 --src-mac 52:54:00:00:00:02

# (c) daemon 先监听（E2E 用；先打印 LISTENING 再等 QEMU connect）
spdbd --link qemu-listen:127.0.0.1:12345 --src-mac 52:54:00:00:00:02
```

- **没有 `--link auto`**：监听对象必须显式给，避免实机上误连 tap。
- `--src-mac` 是 qemu 后端必填；iface 后端默认用 `ioctl(SIOCGIFHWADDR)` 读，
  给了 `--src-mac` 才覆盖。
- SUT 的 MAC 由 `hello.src` 自动学，不需要 `--sut-mac`。
- `--check` 只打开链路、打印 `link/mac/mtu/carrier` 后退出（qemu-listen 会先
  打印 `LISTENING`）。

启动横幅（实机第一屏，可直接对着核对）：

```
[spdbd] link=iface:enp0s31f6 mac=<real-mac> mtu=1500 carrier=up
[spdbd] warn: mtu 1500 < 9000，>1514 B 的 log 帧会在本机被丢；sudo ip link set dev <if> mtu 9000
[spdbd] sock=/run/spdbd.sock mode=0600 queue=8
```

- iface 后端默认**不开 promisc**，只挂 `ether proto 0x88b5` 的内核 BPF；
  同一条网卡上跑 SSH 不会收到干扰（也只让用户态不被无关流量唤醒）。
- `--require-mtu N`：MTU 不足或读不到时直接启动失败（退出 3）；不给则只警告。

## 4. 多实例与 `SPDB_SOCKET`

同一台机器可以起多个 `spdbd`（不同网卡 / 不同 QEMU 端口），条件是 `--sock` 不同：

```sh
spdbd --link iface:enp0s31f6       --sock /run/user/$UID/spdbd-lpvice.sock
spdbd --link qemu:127.0.0.1:12345  --sock /run/user/$UID/spdbd-qemu.sock --src-mac ...

SPDB_SOCKET=/run/user/$UID/spdbd-qemu.sock spdb-run meminfo
```

socket 路径优先级：`--sock` > `$SPDB_SOCKET` > `$XDG_RUNTIME_DIR/spdbd.sock`
> `/run/spdbd.sock`。daemon 侧默认 `0600`（`--sock-mode` 可改；sudo 启动时
> 用 `--sock-owner` 交给调用者，见 §2.1）。

## 5. `spdb-run`

```sh
spdb-run meminfo
spdb-run "rfs_trimmed info"          # 单个参数里的空格会原样进命令
spdb-run --raw dmesg tail 50 EOL --format json --save /tmp/r.jsonl
```

stdout 严格四列，Tab 分隔：

```
LEVEL\tSEQ\tWALL\tBODY
INFO    57    2026-12-02T19:03:21.123456    meminfo: free=...
```

- `WALL` 默认**本地时区**，`--tz utc` 切换；由 `run_begin.epoch_ms` 与记录
  `ts_us` 相对锚定，`ts_us == 0` 时打 `-`。
- 正文里的 `\` `\n` `\t` `\r` `\0` 会转义，保证一条记录一行。
- 摘要 / 缺口走 stderr：
  `spdb-run: run_seq=7 status=ok records=120/120 frames=5/5 elapsed=12ms`
- kshell **只按空格 / Tab 分词，没有引号 / 转义**（`src/kshell_v2/kshell_v2.cpp`）。
  参数里不能含空格；需要含空格只能由命令自己定义编码。
- 危险命令：默认 `--confirm=ask`，tty 上要求**重敲命令名**（sudo 式）；
  非 tty 且没有 `--confirm=yes` 时视为拒绝（退出 1）。
- `--save FILE` 追加 IPC 原始 JSON 行；daemon 不落盘。
- `--strict`：缺口 / 截断 → 退出 6。`--retry-busy N`：CLI 自己重发（间隔 200ms）。

退出码：

| 码 | 含义 |
|---|---|
| 0 | `run_end.status == 0` |
| 1 | `run_end.status != 0`（或确认被拒绝） |
| 2 | 参数 / IPC 协议错误 |
| 3 | 链路 / 握手 / daemon 不可用 |
| 4 | 超时（等不到 `run_begin` 或 `run_end`） |
| 5 | busy / 队列满 |
| 6 | 缺口 / 截断（`--strict`；截断始终 6） |
| 7 | 轮次中 SUT **异常复位**（新的 `hello`） |
| 0 | 轮次中 SUT 正常收摊（`bye`，如 `exit` 内建）——打印 reason/last_status，仍退出 0 |

## 6. `spdb-tail`（观察者，只读）

```sh
spdb-tail                                  # 全部轮次、全部级别
spdb-tail --min-level WARNING              # 只看 WARNING 及以上
spdb-tail --run-seq 7 --format json        # 只看第 7 轮，保留原始 IPC 行
spdb-tail > /tmp/session.log 2>/tmp/session.err   # 旁路取证
```

- 默认**呈现全部输出**（所有轮次、所有级别）；`--run-seq N` / `--min-level LEVEL`
  只是可选过滤（`LEVEL` = `INVALID|INFO|NOTICE|WARNING|ERROR|FATAL` 或 `0-5`）。
- **不占执行位、不参与 confirm**：不发 `run`，daemon 只把 `confirm` 发给该轮
  执行者；观察者无权批准，也不会被打扰。
- stdout 与 `spdb-run` **完全同格式**（四列 Tab：`LEVEL SEQ WALL BODY`），
  所以同一套下游 `awk -F'\t'` 对两者都适用。会话 / 轮次 / 缺口摘要走 stderr。
- `Ctrl-C` 退出 0，不影响 daemon，也不影响正在跑的轮次。
- 只从**连上之后**开始看，不回放历史（daemon 不落盘）。

## 7. `spdb-status`

```sh
spdb-status
# link      qemu-listen:127.0.0.1:34567 mac=52:54:00:00:00:02 mtu=9014 carrier=up
# session   ready epoch=1 sut=52:54:00:12:34:56 idle_for_ms=6
# counters  rx=4 tx=2 bad=0 wrong=0 busy=0 gaps=0 truncated=0
# queue     depth=0 running=-
# sock      /tmp/spdb-e2e/spdbd.sock

spdb-status --json | jq .state
```

## 8. `spdb-emu`（无内核自测）

```sh
spdb-emu --link qemu:127.0.0.1:12345 --peer-mac 52:54:00:00:00:02 \
         --mac 52:54:00:12:34:56 --logs 5 --records-per-frame 2
```

先发 `hello`，等 daemon 回同 nonce 的 `hello`，然后对每条 `cmd` 回
`run_begin → log×N → run_end`。`--drop-frame N` 故意不发第 N 个 log 帧（注入
缺口），`--busy-once` 第一次收 `cmd` 回 `busy`，`--run-status N` 改 `run_end.status`。
`--bye-on-cmd` 模拟 `exit` 内建（收 cmd 后直接 bye，无 run_begin/run_end）；
`--bye-after-end` 正常一轮后再 bye；`--confirm NAME` 发 `confirm_req` 并等回答。

## 9. 自测（不需要内核 / root）

```sh
BIN_DIR=/tmp/build-spdb dev_tools/spdb/selftest.sh
```

覆盖七个阶段，末行 `RESULT=PASS|FAIL`：

1. 握手 + 一轮 5 条日志（3 帧）+ 同一会话第二轮（不重新握手）；
2. `--drop-frame 2` 缺口注入：非 strict 退出 0、stderr 有 gap；`--strict` 退出 6；
3. `--busy-once`：CLI 退出 5，busy 之后仍能继续执行；
4. `run_end.status=1`：CLI 退出 1，摘要 `status=unknown_cmd`；
5. `--confirm NAME`：`--confirm=yes` 自动批准；非 tty 的 ask 回 no 并退出 1；
6. bye 语义：`--bye-on-cmd`（模拟 `exit` 内建）退出 0、stderr 有 bye reason、
   daemon 回 `listen`；`--bye-after-end` 不影响上一轮结果；
7. 观察者 `spdb-tail`：两轮 10 条记录全部收到、四列格式、执行者不受干扰；
   `--run-seq` 只放目标轮通过、`--min-level` 过滤低级别；SIGINT 退出 0。

手工调试 IPC 也可以直接用 socat（daemon 会在对端 EOF 前把回包发完）：

```sh
printf '{"t":"hello","proto":1}\n{"t":"status"}\n' | socat - UNIX-CONNECT:/run/user/$UID/spdbd.sock
```

## 10. QEMU e1000e 端到端

```sh
# 不构建内核：要求 build-gcc/kernel.elf、out/human/init.elf、
# build-gcc/host_tools/.../{initramfs-builder,boot_cfg_blob_builder} 已存在
dev_tools/spdb/e2e/run-qemu-e2e.sh --accel tcg --timeout 180 --port 34567 --keep
dev_tools/spdb/e2e/run-qemu-e2e.sh --accel kvm ...
```

流程：生成临时 `boot.cfg`（覆盖 `kshell.frontend=2` / `spdb.*`）→ blob →
initramfs → ESP 副本（**绝不改 `VMresources/efi_partion.img`**）→ 起
`spdbd --link qemu-listen:...` 等 `LISTENING` → 起 QEMU `-netdev socket,connect` →
等串口 `##KSH_READY##` 与 `spdb-status` 的 `state=ready` → `spdb-run date`。

判据（全绿才 PASS）：

- 串口出现 `##KSH_READY##`，无 `PANIC`；
- `spdb-run date` 退出 0；
- stdout ≥ 1 条四列记录，正文含 4 位年份；
- stderr 摘要含 `status=ok`。

末行：`RESULT=PASS|FAIL ACCEL=... RECORDS=... OUTDIR=...`。
失败时保留 OUTDIR（`serial.log` / `spdbd.log` / `spdb-run.err`）供取证。
`--keep` 在成功时也保留目录。

## 11. 实机（LpVice / RTL8168H）

> 本仓只写工具怎么用；机器事实（机型、网卡 MAC、IP、boot.cfg 实测值）归
> `real_mechain_test` 的机器 profile（宪法 §7.8）。下面示例值仅示意。

### 11.1 前置（sudo 由人执行）

```sh
# 1) 给 spdbd 能力（推荐）；或 sudo 启动 + --sock-owner（见 §2.1）
sudo setcap cap_net_raw,cap_net_admin+ep /tmp/build-spdb/spdbd

# 2) tester 网卡 MTU 抬到 9000 —— SSH 会断，建议在 SUT 重启后做
sudo ip link set dev enp0s31f6 mtu 9000

# 3) 核对：iface 存在、carrier up、MAC 等于 SUT boot.cfg 的 spdb.tester.mac
ip -br link show enp0s31f6
cat /sys/class/net/enp0s31f6/address
```

- tester 网卡同时承载 SSH（例如 <tester-ip>）时**不要**开 promisc：
  daemon 默认只挂 `ether proto 0x88b5` 的内核 BPF，SSH 流量不受影响。
- 不要为了 SpDB 去改 SUT/交换机 MTU；改 MTU 是 sudo 步骤，只动 tester 侧。
- SUT 侧 boot.cfg（机器 profile，不进 kernel 仓）：

  ```ini
  kshell.frontend = 2
  spdb.nic.driver = r8169
  spdb.tester.mac = <real-mac>      # 示例：必须等于 tester 网卡 MAC
  spdb.handshake_retries = 5
  spdb.handshake_timeout_ms = 1000
  ```

### 11.2 正确顺序：先起 daemon，再重启 SUT

SUT 的 `hello` 是**开机时**主动发的；daemon 后起会错过这一轮握手。

```sh
# 1) 起 daemon（实机临时测试；也可用 systemd unit，见 §2）
sudo spdbd --link iface:enp0s31f6 --sock /run/spdbd.sock \
           --sock-owner "$(id -u):$(id -g)" --sock-mode 0600 \
           --require-mtu 9000

# 2) 重启 SUT（由 PM 按 real_mechain_test 的 profile 流程做），等它发 hello
#    daemon 会打印 [spdbd] hello nonce=... src=<SUT MAC> epoch=1

# 3) 另开终端（普通用户）确认会话，然后执行命令
spdb-status --sock /run/spdbd.sock
SPDB_SOCKET=/run/spdbd.sock spdb-run --sock /run/spdbd.sock date
```

自动化跑一组只读命令（不部署、不重启 SUT）：

```sh
dev_tools/spdb/e2e/run-real.sh \
    --iface enp0s31f6 \
    --sock /run/spdbd.sock \
    --expect-mac <real-mac> \
    --require-mtu 9000 \
    --ready-timeout 120 \
    --outdir /tmp/spdb-real --keep
```

- 预检：iface 存在 / carrier up / `--expect-mac` 一致 / `--require-mtu` 满足。
- daemon 未在跑时自行启动（`--link iface:$IF --sock $SOCK`，日志进
  `$OUTDIR/spdbd.log`）；**外部已起的 daemon 不会被杀**。
- 缺 `CAP_NET_RAW` 时明确打印 setcap 提示，并以 `RESULT=REAL_FAIL` 退出 1，
  绝不伪造 PASS。
- 依次跑并断言（打印 rc / 记录数 / stderr 摘要）：`date`、`meminfo`、
  `--strict date`、`--confirm=yes "r8169 status"`。
- **不发** `reset` / `shutdown` / `e1000e online` / `r8169 online`（这些会破坏
  SUT 会话或需要人工确认）。
- 末行 `RESULT=REAL_PASS|REAL_FAIL`；失败退出 1 并保留 OUTDIR。

### 11.3 失败恢复

- SUT 裸机降级到 `SCREEN`（`kshell.frontend=2` 失败时，
  `ENV_BARE_METAL → SCREEN`）：接显示器 + 键盘，照常敲 kshell 命令排障。
- 需要 SUT 正常收摊时敲 `exit`：SUT 发 `bye`，`spdb-run` 打印
  `bye reason=exit` 并**退出 0**（正常收摊，不是错误）。
- daemon 侧 Ctrl-C 只停 daemon，不给 SUT 发任何帧；链路重连后等下一轮
  `hello` 即可（v1 没有重传/重连协议）。

### 11.4 测完恢复 SSH

```sh
sudo ip link set dev enp0s31f6 mtu 1500
```

MTU 留在 9000 也能跑，但和交换机/对端不一致时可能出现隐蔽的丢包；测试结束
切回 1500 是默认收尾动作。

## 12. IPC（JSON Lines）

一行一个对象，`\n` 分隔。客户端首条必须 `{"t":"hello","proto":1}`。

| 方向 | `t` | 关键字段 |
|---|---|---|
| C→D | `hello` | `proto` |
| C→D | `run` | `id`, `argv`, `confirm`(`ask`/`yes`), `timeout_ms`, `follow` |
| C→D | `confirm_reply` | `id`, `yes` |
| C→D | `status` | — |
| C→D | `subscribe` / `cancel` | 预留（v1 观察者默认收全部；无取消帧） |
| D→C | `hello_ok` | `proto`, `daemon`, `pid` |
| D→C | `session` | `state`(`listen`/`ready`), `sut_mac`, `session_epoch`, `link` |
| D→C | `run_accepted` | `id`（`run_seq` 要等 `run_begin`，见下） |
| D→C | `run_begin` | `id`, `run_seq`, `sut_mono_us`, `sut_epoch_ms`, `cmd_echo` |
| D→C | `record` | `id`, `run_seq`, `seq`, `level`, `ts_us`, `wall_us`, `frame_seq`, `body` |
| D→C | `confirm` | `id`, `name` |
| D→C | `gap` | `id`, `run_seq`, `missing_frames`, `frames_expect/got`, `records_expect/got` |
| D→C | `busy` | `id`, `dropped`, `last_status` |
| D→C | `run_end` | `id`, `run_seq`, `status`, `records`, `frames`, `elapsed_ms`, `mono_us`, `epoch_ms`, `records_got`, `frames_got` |
| D→C | `bye` | `id`(当前轮 id，空闲时 0), `reason`, `last_status` |
| D→C | `truncated` | `id`, `dropped_bytes` |
| D→C | `error` | `id`, `code`, `msg` |
| D→C | `status` | 见 §7（`t=status` 的单对象） |

daemon 行为要点：

- `run_begin` 之前超时会重发 `cmd`（`--accept-timeout-ms` × `--accept-retries`）；
  **收到 `run_begin` 之后绝不重发**，避免重复执行。
- `busy` 原样转发，daemon 不自动重发。
- `hello` 随时到达 = SUT 复位：当前轮以 `sut_reboot` 结束（异常，CLI 退出 7）。
- `bye` = SUT **正常收摊**（`exit` / reset / shutdown / offline）。`kshell_v2`
  的 `exit` 是主循环内建，`break` 在 `execute` 之前，SUT 不会发 `run_begin`/
  `run_end`；daemon 把当前轮以 `bye`（带该轮 `id`）收尾，**不**发
  `error=sut_bye`，CLI 退出 0（`last_status != 0` 只在 stderr 标注）。
- 缺口只报告、不重传（SUT 草案 §5.9）。
- 每个客户端一条有界出队缓冲（4 MiB），满了明确 `truncated`，不阻塞链路。

## 13. 与草案的差异（实现取舍）

1. `run_accepted` 不带 `run_seq`：发出 `cmd` 时 SUT 还没回 `run_begin`，序号尚不
   存在。CLI 从 `run_begin` 取 `run_seq`。
2. `status` 消息用**扁平字段**（`rx/tx/bad/...`）而不是嵌套 `counters` 对象，
   与 `spdb-status --json` 同构（草案 §11.1.5 的取向）。
3. 出队缓冲溢出后，daemon 丢弃**该客户端本轮剩余 record**，本轮结束发
   `truncated`；`--strict` 之外 CLI 遇到截断也退出 6（草案表格口径）。
4. `spdb-tail` 的过滤在**客户端**做（`--run-seq` / `--min-level`）：daemon
   仍然广播全部 record，客户端连接时才应用过滤条件。这样 daemon 不保存
   「每个观察者订阅了什么」的状态，符合「daemon 不落盘、单线程」的取向。
5. `--confirm=yes` 时 daemon 直接回 `confirm_rsp`，不再向 CLI 发 `confirm`。
6. `spdbd` 新增 `--sock-mode` / `--sock-owner` / `--require-mtu`：socket
   权限交接与 iface MTU 前置是实机必需，草案 §8.2 只给了 setcap/systemd
   方案；sudo 直启场景由 `--sock-owner` 补齐。
