# i8042 驱动测试（kshell / 魔法断点 CI）

> 状态：2026-09-19 首轮实测。测试手段**只经 kshell**，宿主用 `dev_tools/kshell-ci/`（见 `CICD/kshell_magic_port.md`）。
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
QEMU_BIN=~/PS_git/qemu/build/qemu-system-x86_64 kernel/dev_tools/kshell-ci/run-ci.sh Debug &   # 起 guest
# 等 :1234 → gdb 驱动（命令清单见下）
( sleep 200 ) | KSHELL_CI_CMDS=/tmp/cmds.txt KSHELL_CI_CONFIRM=no \
  gdb -q -ex "set confirm off" -ex "target remote :1234" \
      -ex "add-symbol-file kernel/kernel.elf 0xFFFF800000000000" \
      -ex "source kernel/dev_tools/kshell-ci/kshell_ci_driver.py"
```

| # | 命令 | 期望 | 实测 | 结论 |
|---|------|------|------|------|
| **T1** 初始化成功 + Set1 | `i8042regs` | `present=1`；CTR: **XLATE=1 / KBIE=1 / KBDDIS=0** | CTR=0x67 → XLATE=1 KBIE=1 KBDDIS=0；present=1 | ✅ PASS |
| **T2** 扫描码 Set1 兼容 | `kbdinject 0x1e` → `kbdmon`/`kbdchars` | 出现 0x1E(a)… / E0 扩展键 | 2026-11-06：`kbdinject 0x1e` → `key=0x1e MAKE` / `ch='a' src=0x1e` | ✅ PASS |
| **T3** 管线健康 | `kbdstatus` | overflow=0 / parser_err=0 | 0 / 0 | ✅ PASS |
| **T4** LED 硬件通路 | `kbdled caps/num/scroll on` | `set_leds -> OK`，计数增长 | 4/4 全 OK，ok=4 fail=0，current mask 跟随 | ✅ PASS |
| **T6** IRQ1 轮转落点 | `kbdstatus`（`-smp 2+`） | `irq target cpu=1..n-1`（非 BSP） | 2026-12-11：`-smp 4` → `cpu=1 apicid=1 vec=33`；`kbdinject` 事件正常 | ✅ PASS |
| **T7** 实体机缺 i8042 霸屏 | 无 i8042 + GOP + 本应落 SCREEN | 中英双语提示，停 AP + BSP hlt | 现有实机（LpVice / PSLaptop）键盘焊死 i8042，无法构造 | ⏳ 待可用机器 |
| **T5** 降级路径 | 缺 i8042 | 降级启动、无 PANIC | 2026-12-11：bring-up 后移为 kthread；失败仅 `[i8042] bringup failed; degraded`，继续 spawn shell（实体机另有霸屏路径，见 post_sched_bringup 草案 §6.4） | 待无键盘环境实测 |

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

## 4. T2：注入通道已解（2026-11-06）—— guest 内 `WRITE_OBUF`

九月结论是「宿主 `sendkey` 进不了 guest」。现已确认不必走宿主注入：**guest 自己两条端口写
就能造出真 IRQ1**，并落成 kshell 命令 `kbdinject <scancode>`：

```
outb 0xD2 -> 0x64    # QEMU pckbd.c: KBD_CCMD_WRITE_OBUF（挂起 write_cmd）
outb <byte> -> 0x60  # 该分支 kbd_queue -> ps2_queue -> ps2_raise_irq -> 真 IRQ1
                     # write_cmd 用后自动清零，不污染驱动自己的 0x60 写
```

- **两写必须在同一条 guest 命令内**。拆成两条 kshell 命令会跨 magic-port STOP 窗口，
  实测偶发挂起被抹掉（`evt published` 恒 0）——这是第 2 跳首轮的失败根因。
- 实测：`kbdinject 0x1e` → `kbdmon` 见 `key=0x1e MAKE`，`kbdstatus` 的 `evt published` 增长；
  配 `kbdcons`（char 队列测试消费者）可一路看到 `ch='a' src=0x1e`。
- 旧路保留：宿主 `@sendkey` 通道仍在驱动脚本里，但不再作为 T2 的验证手段。

## 5. 后续

1. T2（已解）：见 §4；真机仍建议用 `kbdmon` 复核物理键盘的 0x1E/0x4B。
2. T5：构造缺 i8042 的场景（QEMU `-nodefaults` 去 PS/2），验证**降级启动、无 PANIC**（`require.i8042` 已于 2026-12-11 退役，不再 boot fatal）。实体机缺 i8042 且本应落 SCREEN 时走霸屏提示，见 `Docs/i8042_post_sched_bringup_draft.md` §6.4。
3. 修 §3.1 的运行期 CTR 读竞态。
4. 真机 T2/T4 复测。
5. T6：IRQ1 轮转落点已由 `kbdstatus` 的 `irq target` 行暴露；`-smp 1` 落 BSP，`-smp 2+` 落非 BSP（首轮 cpu=1）。
6. T7：实体机缺 i8042 的霸屏路径是硬件边界。QEMU `-machine q35,i8042=off` 在改动前的基线也停在 kernel 启动阶段（非本改动引入），不能作为该路径的有效模拟；需一台无 i8042 的机器验证。
