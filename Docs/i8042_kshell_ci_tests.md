# i8042 驱动测试（kshell / 魔法断点 CI）

> 状态：2026-09-19 首轮实测。测试手段**只经 kshell**，宿主用 `Tools/kshell-ci/`（见 `CICD/kshell_magic_port.md`）。
> 前置：i8042 命令已**重挂 kshell_v2**（`i8042_kshell_v2.cpp`）——CI 魔法端口驱动的是 kshell_v2，
> 旧 i8042 命令在 old kshell 上、够不着。

## 0. 被测对象 / 约束

- 改进后的 i8042 控制器初始化（P1–P5：端口原语/命令引擎/自检/CTR/XLATE/LED）。
- **唯一硬约束**：初始化后主机侧吐出的仍是**现行 Set1 扫描码**（控制器 `XLATE=1`）。
- P6（typematic/id）不做。

## 1. 命令（kshell_v2，`i8042_kshell_v2.cpp`）

| 命令 | 作用 |
|------|------|
| `i8042regs` | 读 STATUS(0x64) + CTR(命令 0x20)，打印位域（XLATE/KBIE/KBDDIS…）+ present |
| `kbdstatus` | present / 事件环计数 / 字符环计数 / LED ok-fail 计数 |
| `kbdmon [n]` | 最近 n 条按键事件（key/action/flags/mod） |
| `kbdchars [n]` | 最近 n 条字符事件 |
| `kbdled …` | 请求并**同步直下发** LED（caps/num/scroll on\|off\|toggle \| <0..7>） |

> `kbdled` 走同步 `i8042_set_leds`（确定性）；异步 LED worker 服务真机锁键，CI 里拿不到调度窗口，不在此测。

## 2. 测试用例与结果

运行方式（宿主）：
```sh
cd ~/PS_git/OS_pj_uefi
QEMU_BIN=~/PS_git/qemu/build/qemu-system-x86_64 kernel/Tools/kshell-ci/run-ci.sh Debug &   # 起 guest
# 等 :1234 → gdb 驱动（命令清单见下）
( sleep 200 ) | KSHELL_CI_CMDS=/tmp/cmds.txt KSHELL_CI_CONFIRM=no \
  gdb -q -ex "set confirm off" -ex "target remote :1234" \
      -ex "add-symbol-file kernel/kernel.elf 0xFFFF800000000000" \
      -ex "source kernel/Tools/kshell-ci/kshell_ci_driver.py"
```

| # | 命令 | 期望 | 实测 | 结论 |
|---|------|------|------|------|
| **T1** 初始化成功 + Set1 | `i8042regs` | `present=1`；CTR: **XLATE=1 / KBIE=1 / KBDDIS=0** | CTR=0x67 → XLATE=1 KBIE=1 KBDDIS=0；present=1 | ✅ PASS |
| **T2** 扫描码 Set1 兼容 | 注入按键 → `kbdmon`/`kbdchars` | 出现 0x1E(a)… / E0 扩展键 | **CI 注入未落地**（见 §4） | ⚠️ BLOCKED |
| **T3** 管线健康 | `kbdstatus` | overflow=0 / parser_err=0 | 0 / 0 | ✅ PASS |
| **T4** LED 硬件通路 | `kbdled caps/num/scroll on` | `set_leds -> OK`，计数增长 | 4/4 全 OK，ok=4 fail=0，current mask 跟随 | ✅ PASS |
| **T5** 降级路径 | `require.i8042` 缺硬件 | boot fatal | 未测（需无键盘环境，见 §5） | ⏳ TODO |

T4 输出示例：
```
[INFO] set_leds(0x04) -> OK ; ok=2 fail=0 current=0x04
[INFO] set_leds(0x02) -> OK ; ok=3 fail=0 current=0x02
[INFO] set_leds(0x01) -> OK ; ok=4 fail=0 current=0x01
```

## 3. 次要观察

1. **运行期读 CTR 偶发失败**（同一命令两次运行，一次 0x67、一次 FAILED）：`i8042regs` 的命令读与
   中断入口都在抢 `0x60`——ISR 无条件 `inb(0x60)`，会把控制器的命令应答当扫描码吞掉。
   初始化期读 CTR 无此问题（IRQ 未注册）。→ 若要稳健的运行期 CTR 读，需 ACK 抑制/关键盘中断。
2. **偶发 stray 事件**（key=0x67，仅部分运行出现）：疑为 PS/2 键盘 BAT/控制器杂散字节被 parser 归并。
   阈值内、无危害，待观察。
3. CI `run-ci.sh` 原来缺 `-display none`，headless 起不来——**已加**。

## 4. T2 阻塞：QEMU `sendkey` 未落地

- 加了宿主侧注入通道（`kshell_ci_driver.py`：命令清单里 `@sendkey a` 这类 `@` 开头的行走
  QEMU monitor，不进 guest）。
- monitor 本身正常（`info version` → QEMU 11.0.2）；`sendkey` 命令也发得出去。
- 但 guest 侧 `evt published` 始终不增——**按键没进 i8042**。且 STOP 期 VM 停着、BQL 忙，
  注入时机与命令抢跑。
- 现状：**Set1 兼容性由结构保证**——控制器 `XLATE=1`（T1 已证）+ 事件 parser 未改动 ⇒ 主机侧看到的
  就是 Set1。真机（有物理键盘）可直接用 `kbdmon` 验证 0x1E/0x4B 等。

## 5. 后续

1. T2：换注入通道（QMP `input-send-event`，或带显示后端跑，或 kernel 内合成自测字节流）。
2. T5：构造缺 i8042 的场景（QEMU `-nodefaults` 去 PS/2），配 `require.i8042=1`，验证 boot fatal。
3. 修 §3.1 的运行期 CTR 读竞态。
4. 真机 T2/T4 复测。
