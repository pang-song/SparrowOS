# Tools/spdb — SpDB tester 侧工具集

> 协议真值：`src/include/net/spdb/spdb_frame_common.h`（本工程**直接 include**，不复制偏移）
> 设计正本：`Docs/kshell_v2/SPDB_TESTER_TOOLSET_DRAFT.md`
> 冻结接口 / E2E 计划：`Docs/kshell_v2/SPDB_E2E_QEMU_DRAFT.md`

一个常驻链路守护进程 `spdbd` + 短命 IPC 客户端。`spdbd` 独占网卡（或 QEMU 的
L2 socket），维护与 SUT 的会话；`spdb-run` 一次调用执行一条 kshell 命令，退出码
即结果；`spdb-status` 查询计数器；`spdb-emu` 是没有内核时用的脚本化 SUT 对端。

```
spdb-run ─┐
spdb-status┼─ JSON Lines / unix socket ─ spdbd ─ L2 ─ SpDB SUT
spdb-emu ─┘
```

## 1. 构建

独立 CMake 工程（宿主 libc / C++23；根工程是 freestanding，不能同树）：

```sh
cmake -S Tools/spdb -B /tmp/build-spdb
cmake --build /tmp/build-spdb -j
```

产物：`spdbd`、`spdb-run`、`spdb-status`、`spdb-emu`。

依赖：C++23、libc、Linux headers。**无第三方库**（JSON Lines 是手写最小实现）。

## 2. 权限

| 部署 | 要求 |
|---|---|
| `iface:`（真网卡 / tap） | `CAP_NET_RAW`（+ `CAP_NET_ADMIN` 用于 promisc） |
| `qemu:` / `qemu-listen:`（QEMU socket） | **完全不需要特权** |
| `spdb-run` / `spdb-status` / `spdb-emu` | 永远不需要特权（不碰网卡） |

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

实机前置：tester 网卡 MTU ≥ 9000（`sudo ip link set dev <if> mtu 9000`），
否则 >1514 B 的 log 帧会被驱动丢掉，daemon 只会看到 `run_end` 的帧/记录缺口。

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

## 4. 多实例与 `SPDB_SOCKET`

同一台机器可以起多个 `spdbd`（不同网卡 / 不同 QEMU 端口），条件是 `--sock` 不同：

```sh
spdbd --link iface:enp0s31f6       --sock /run/user/$UID/spdbd-lpvice.sock
spdbd --link qemu:127.0.0.1:12345  --sock /run/user/$UID/spdbd-qemu.sock --src-mac ...

SPDB_SOCKET=/run/user/$UID/spdbd-qemu.sock spdb-run meminfo
```

socket 路径优先级：`--sock` > `$SPDB_SOCKET` > `$XDG_RUNTIME_DIR/spdbd.sock`
> `/run/spdbd.sock`。daemon 侧 socket 权限 `0600`。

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
- kshell **只按空格 / Tab 分词，没有引号 / 转义**（`src/utils/kshell_v2.cpp`）。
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

## 6. `spdb-status`

```sh
spdb-status
# link      qemu-listen:127.0.0.1:34567 mac=52:54:00:00:00:02 mtu=9014 carrier=up
# session   ready epoch=1 sut=52:54:00:12:34:56 idle_for_ms=6
# counters  rx=4 tx=2 bad=0 wrong=0 busy=0 gaps=0 truncated=0
# queue     depth=0 running=-
# sock      /tmp/spdb-e2e/spdbd.sock

spdb-status --json | jq .state
```

## 7. `spdb-emu`（无内核自测）

```sh
spdb-emu --link qemu:127.0.0.1:12345 --peer-mac 52:54:00:00:00:02 \
         --mac 52:54:00:12:34:56 --logs 5 --records-per-frame 2
```

先发 `hello`，等 daemon 回同 nonce 的 `hello`，然后对每条 `cmd` 回
`run_begin → log×N → run_end`。`--drop-frame N` 故意不发第 N 个 log 帧（注入
缺口），`--busy-once` 第一次收 `cmd` 回 `busy`，`--run-status N` 改 `run_end.status`。
`--bye-on-cmd` 模拟 `exit` 内建（收 cmd 后直接 bye，无 run_begin/run_end）；
`--bye-after-end` 正常一轮后再 bye；`--confirm NAME` 发 `confirm_req` 并等回答。

## 8. 自测（不需要内核 / root）

```sh
BIN_DIR=/tmp/build-spdb Tools/spdb/selftest.sh
```

覆盖六个阶段，末行 `RESULT=PASS|FAIL`：

1. 握手 + 一轮 5 条日志（3 帧）+ 同一会话第二轮（不重新握手）；
2. `--drop-frame 2` 缺口注入：非 strict 退出 0、stderr 有 gap；`--strict` 退出 6；
3. `--busy-once`：CLI 退出 5，busy 之后仍能继续执行；
4. `run_end.status=1`：CLI 退出 1，摘要 `status=unknown_cmd`；
5. `--confirm NAME`：`--confirm=yes` 自动批准；非 tty 的 ask 回 no 并退出 1；
6. bye 语义：`--bye-on-cmd`（模拟 `exit` 内建）退出 0、stderr 有 bye reason、
   daemon 回 `listen`；`--bye-after-end` 不影响上一轮结果。

手工调试 IPC 也可以直接用 socat（daemon 会在对端 EOF 前把回包发完）：

```sh
printf '{"t":"hello","proto":1}\n{"t":"status"}\n' | socat - UNIX-CONNECT:/run/user/$UID/spdbd.sock
```

## 9. QEMU e1000e 端到端

```sh
# 不构建内核：要求 build-gcc/kernel.elf、out/human/init.elf、
# build-gcc/build_utils/.../{initramfs-builder,boot_cfg_blob_builder} 已存在
Tools/spdb/e2e/run-qemu-e2e.sh --accel tcg --timeout 180 --port 34567 --keep
Tools/spdb/e2e/run-qemu-e2e.sh --accel kvm ...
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

## 10. IPC（JSON Lines）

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
| D→C | `status` | 见 §6（`t=status` 的单对象） |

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

## 11. 与草案的差异（实现取舍）

1. `run_accepted` 不带 `run_seq`：发出 `cmd` 时 SUT 还没回 `run_begin`，序号尚不
   存在。CLI 从 `run_begin` 取 `run_seq`。
2. `status` 消息用**扁平字段**（`rx/tx/bad/...`）而不是嵌套 `counters` 对象，
   与 `spdb-status --json` 同构（草案 §11.1.5 的取向）。
3. 出队缓冲溢出后，daemon 丢弃**该客户端本轮剩余 record**，本轮结束发
   `truncated`；`--strict` 之外 CLI 遇到截断也退出 6（草案表格口径）。
4. `spdb-tail` 未实现（M1 不需要；观察者能力由“所有客户端默认收全部 record”
   保留，未来可直接加）。
5. `--confirm=yes` 时 daemon 直接回 `confirm_rsp`，不再向 CLI 发 `confirm`。
