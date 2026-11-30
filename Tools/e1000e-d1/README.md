# e1000e D1 QEMU harness

目的：在 QEMU 的 **e1000e（82574L）模型**上跑
`scripts/kshell/e1000e_rx_d1.txt`，让实机**严格复用同一份脚本**。
脚本里没有 QEMU 专属命令；差别只在 tester：

| | QEMU | 实机 |
|---|---|---|
| SUT | QEMU `-device e1000e` | 真实 I219 / 82574 |
| tester | `qemu_tester.py` + `-netdev socket` | AF_PACKET 原始 L2（`real_mechain_test`） |
| 帧格式 | 同一份 D1 12 B 头 + `seq` | 同一份 |

## 组成

- `run-d1-qemu.sh`：生成临时 boot.cfg / initramfs / ESP 副本，先起 tester 监听，
  再起 QEMU；QEMU 用 `-netdev socket,connect=...` 连到 tester。
- `qemu_tester.py`：TCP 监听；QEMU 的 socket netdev 帧格式是
  **4 B 大端长度 + 以太帧**。收到 guest 的 `rx_req` 后按 `seq=0..limit-1`
  背靠背回灌数据帧。
- `scripts/kshell/e1000e_rx_d1.txt`：被测脚本本体（1514 B + 9014 B 两窗）。

## 用法

```sh
scripts/build_image.sh                    # 先构建 kernel.elf / init.elf
Tools/e1000e-d1/run-d1-qemu.sh            # TCG（默认）
Tools/e1000e-d1/run-d1-qemu.sh --accel kvm
```

输出目录会打印在末行 `OUTDIR=`：
`serial.log`（guest 串口）、`tester.log`、`boot.cfg`、`initramfs.img`、`esp.img`。

判绿：末行同时满足

```
RESULT=SCRIPT_DONE ... RECEIVED_EQ>=WINDOWS ... DISCONNECT=0
```

并且 `serial.log` 里每个 `rx_d1: done` 的 `expected == received`、
`rx_d1: stats` 的 `dropped=0`。

## 已验证（2026-11-30）

TCG：

| 窗口 | expected | received | gprc_delta | rdh | 结果 |
|---|---|---|---|---|---|
| 1514 B | 64 | 64 | 64 | 64 | PASS |
| 9014 B | 32 | 32 | 32 | 32 | PASS |

- `irqs` 非 0（1514 窗=2，9014 窗=30），说明 RX 中断真的在走；
- `dropped=0`、`non_eop=0`、`bad_frame=0`；
- 脚本 `##SCRIPT_DONE## ... status=OK ... failed=0`。

KVM：本机 `-cpu host` 下仍在启动期
`[PANIC] TSC registration failed`（`tsc.cpp` 的 KVM pvclock 路径要求
`KVM_FEATURE_CLOCKSOURCE2`，当前宿主 KVM 没给）。这是既有启动问题，
与 D1 无关；QEMU e1000e 的 D1 验证以 TCG 为准。

## 实机复用

实机 tester 只需实现与 `qemu_tester.py` 相同的三件事：

1. 收到 `0x88B5 / stream=5 / op=1` 的 `rx_req`；
2. 解析 `len / id_limit / session`；
3. 背靠背发 `op=2` 数据帧，`seq` 在以太偏移 26..29，目的 = guest MAC，
   源 = 固定 tester MAC `02:00:00:00:00:01`。

不要改脚本里的 MAC / limit / len；改 tester 的物理网口即可。
