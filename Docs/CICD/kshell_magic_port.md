# CICD · kshell 魔法断点工具链（kshell_magic_port）

> 目标：把 kshell_v2 的「魔法断点前端」接进 CI/CD——让**脚本 / 子 agent** 能无人值守地注入命令、
> 收结构化输出、判定结果。**与人类启动路径物理隔离。**

> ⚠ **2026-12-18 起本文的启动脚本入口已整体退役**（`dev_tools/kshell-ci/run-ci.sh`、
> `run-script.sh`、`dev_tools/tcg-trace/tcg-trace.sh` 等已删除）。启动脚本只留
> `kernel/scripts/run/{run-ci.sh,tcg-trace.sh,human_launch.sh}`；默认 CI 走
> `run-ci.sh` 的 SPDB_NET + e1000e 命令面冒烟（`--cmd`），human 走 `human_launch.sh`。
> 本文仅保留 magic-bp 协议/`kshell_ci_driver.py` 与 patched QEMU 的历史说明，
> 需要逐条 gdb 注入时自行按本文手工组装（不再有现成启动脚本）。

## 1. 工具清单（都在 `kernel/dev_tools/kshell-ci/`）

| 工具 | 作用 |
|------|------|
| `initramfs_patch_bootcfg.py` | 后补 initramfs **副本**里的 `/boot.cfg.blob`（如 `--set kshell.frontend=3`）；`--dump` 可核对 |
| `run-ci.sh` | CI 启动脚本：复制 ESP + 塞补丁副本 + 起 patched QEMU（`-s -S`，gdb 桩在 :1234） |
| `kshell_ci_driver.py` | 宿主 gdb 驱动：监听 STOP → 读输出 / 按 `req_kind` 回写命令或 yes/no |
| （QEMU 侧）`dev_tools/tcg-trace/patches/qemu-ioport80-magic-bp.patch` | 给 QEMU 加：`ioport80` 写 `0xDB`→`vm_stop`；只读能力端口 `0x0F8` |

## 2. 端到端用法

### 前置（一次性）
- **重编内核**：`kernel/scripts/build_image.sh` → 产 `out/human/initramfs.img` /
  `out/human/init.elf`（`build/kernel/kernel.elf` 供符号化）。
  （若本次改过 `CMakeLists.txt` 的源列表，务必重编。）
- **重编 patched QEMU**：把上面的补丁打进 `~/PS_git/qemu`，构建出
  `~/PS_git/qemu/build/qemu-system-x86_64`（**CI 必须用这份**）。

### 跑一轮
> 路径一律相对**仓库根** `~/PS_git/OS_pj_uefi/`（`run-ci.sh` 内部也以此为准）。先 `cd` 过去。

```sh
cd ~/PS_git/OS_pj_uefi

# 1) 起 CI VM（复制 ESP + 后补 initramfs 副本 + patched QEMU + gdb 桩）
QEMU_BIN=~/PS_git/qemu/build/qemu-system-x86_64 \
  kernel/dev_tools/kshell-ci/run-ci.sh Debug      # 后台或另开终端

# 2) 写命令清单（每行一条；只跑只读命令最安全）
printf 'help\ncpuinfo\ncpuid 1\nrdtsc\nhpet\napic\ncr 0\nvminfo\nphymem\ns_int_spec\nout_int_count\nx2apic_map\n' > /tmp/cmds.txt

# 3) gdb 接管（基址 = KImgvbase = 0xFFFF800000000000）
#    ⚠️ 必须 set confirm off：否则 add-symbol-file 会弹 "(y or n)" 卡死非交互脚本。
KSHELL_CI_CMDS=/tmp/cmds.txt KSHELL_CI_CONFIRM=no gdb -q \
  -ex "set confirm off" \
  -ex "target remote :1234" \
  -ex "add-symbol-file kernel/kernel.elf 0xFFFF800000000000" \
  -ex "source kernel/dev_tools/kshell-ci/kshell_ci_driver.py"
```

- 正常每次 STOP 的特征：`Thread N received signal SIGTRAP`（`N` 是跑前端的那个 vCPU 线程，不一定 =1）。
- 每轮 gdb stdout 打 `----- kshell run output (N recs) -----` + `[LEVEL] body`；注入/回答打 `>>> ...`。
- **收尾**：命令清单末尾放 `exit`；guest 跳出主循环后**不会再有 STOP**，gdb 会挂在 `continue` → 手动 Ctrl-C 结束。

## 3. 为什么这么设计（与主路径隔离）

- 人类路径 `VMtest.sh`（写 `VMresources/efi_partion.img`）与 `installandtestonthismechain.sh`
  （写真机 `/boot/esp`）吃的是 **`kernel/out/human/initramfs.img` + 那个 ESP**。若 CI 直接改这些**配置文件/工件**，
  会污染人类路径——画面太美不敢看。
- 故 CI 全走**副本 + 专用脚本**：`run-ci.sh` 只 `cp` 人类 ESP 到 `$WORK/efi_ci.img`、只后补
  `$WORK/initramfs.ci.img`，人类工件零字节改动。
- **前端选择键 `kshell.frontend`** 只活在 `var/boot.cfg`（本地覆盖，gitignored；默认值见
  `configs/boot.cfg.default` → 构建期打包成 `/boot.cfg.blob` 进 `initramfs.img`）；CI 只改
  镜像**副本**，不碰 `var/boot.cfg`，也不碰 `initramfs_config.json` 源配置——后补工具直接改
  **构建产物**里的 blob（解析 → 改键 → 重新排序打包 → 校验和自检）。
- **双向自洽（能力门）**：人类 img(frontend=none) 跑 patched QEMU → 零变化；
  CI img(frontend=3) 跑 stock QEMU → `debug_cap` 探测 false → 降级，**绝不挂死**。

## 4. 已知坑

- **必须先重编 patched QEMU**，否则 guest `debug_cap` 探测不到能力 → 直接降级（命令跑不起来但不挂）。
- **每次 STOP 宿主必须回应**（命令/回答/abort）；`KSHELL_CI_CONFIRM` 决定危险命令 yes/no（缺省 no）。
- **空 run 要兜底**：被拒的危险命令 / 未知命令会产出 `out_bytes==0` 的 run，但 guest `emit_one_run` **照样置 `out_ready=1`**。
  宿主必须先判 `out_bytes>0` 再读内存——否则 `gdb` 的 `read_memory(addr,0)` 抛
  `ValueError: Argument 'count' should be greater than zero`，直接把驱动掀翻（`kshell_ci_driver.py::rd_bytes` 已兜底）。
- **STOP 检测**：驱动走 gdb `events.stop`；若某 accel 下 gdb 收不到 `vm_stop`，备选 QMP STOP。
- `add-symbol-file` 的基址必须是 `KImgvbase`（`PAGE_LEVEL_4 = 0xFFFF800000000000`，见 `kld.ld`）。
- 只读性命令优先（`cpuinfo/cpuid/rdtsc/hpet/apic/cr/vminfo/phymem/s_int_spec/out_int_count/x2apic_map`）；
  写类命令（`wrmsr/outb/palloc/pwrite/kvwrite/...`）在 CI 里慎用。

相关：前端原理见 `../kshell_v2/MAGIC_BP_FRONTEND.md`；框架总述见 `../kshell_v2/README.md`。
