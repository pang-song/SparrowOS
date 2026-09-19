# kshell-ci — kshell_v2「魔法断点 + gdb」CI 宿主侧

✅ **已端到端验证**（2026-09-19，patched QEMU + 重编内核）：12 次 STOP / 11 轮输出，只读命令全通。
配对 guest 侧 `src/include/util/kshell_v2_ci.h`；**完整用法见 `Docs/CICD/kshell_magic_port.md`**。

## 原理

- guest 侧每次取输入/确认前写 `outb(0xDB, 0x80)`；**打过补丁的 QEMU** 据此
  `vm_stop(RUN_STATE_DEBUG)` 暂停整机（补丁见 `Tools/tcg-trace/patches/`）。
- host 侧 gdb **监听 STOP 事件**（不在符号下断点），每次停就：
  1. 读走上一轮输出（`out_ready` + `out_area`）；
  2. 按 `req_kind` 回写：`INPUT` → 下一条命令；`CONFIRM` → `yes`/`no`；队列空 → `in_abort`；
  3. 自动继续。

## 危险命令（DANGEROUS + need_confirm）

guest 核心先 emit 一条"确认提问"记录（入档），再调 **`front->confirm`**（**非** `get_line`）；
前端置 `req_kind=CONFIRM` 后触发断点；host 读 `req_kind==CONFIRM` → **只回 `yes`/`no`**
（`KSHELL_CI_CONFIRM` 决定，缺省 `no`）——**绝不把下一条命令当回答**。

## 用法（最短路径；路径一律相对仓库根 `~/PS_git/OS_pj_uefi/`）

```sh
cd ~/PS_git/OS_pj_uefi
printf 'help\ncpuinfo\ncpuid 1\nrdtsc\nhpet\napic\ncr 0\nvminfo\nphymem\ns_int_spec\nout_int_spec\n' > /tmp/cmds.txt

# 1) 起 CI VM（复制 ESP + 后补 initramfs 副本 + patched QEMU + gdb 桩 -s -S）
QEMU_BIN=~/PS_git/qemu/build/qemu-system-x86_64 kernel/Tools/kshell-ci/run-ci.sh Debug &

# 2) gdb 接管（基址 = KImgvbase = 0xFFFF800000000000）
#    ⚠️ set confirm off 必须：否则 add-symbol-file 会弹 "(y or n)" 卡死非交互脚本。
KSHELL_CI_CMDS=/tmp/cmds.txt KSHELL_CI_CONFIRM=no gdb -q \
  -ex "set confirm off" \
  -ex "target remote :1234" \
  -ex "add-symbol-file kernel/kernel.elf 0xFFFF800000000000" \
  -ex "source kernel/Tools/kshell-ci/kshell_ci_driver.py"
```

- 正常 STOP 特征：`Thread N received signal SIGTRAP`（`N` = 跑前端的 vCPU 线程，不一定是 1）。
- 每轮打 `----- kshell run output (N recs) -----` + `[LEVEL] body`；注入/回答打 `>>> ...`。
- **收尾**：清单末尾 `exit`；之后不再有 STOP，gdb 挂在 `continue` → Ctrl-C 结束。

## CI 路径 vs 人类路径（不互相污染）

- 人类：`kernel/initramfs.img`（`VMtest.sh` / `installandtestonthismechain.sh` 吃它）。
- CI：`initramfs_patch_bootcfg.py` 把它的**副本**后补 `kshell.frontend=3`，只喂 CI 启动脚本。
  即便配错方向也不挂死（guest `debug_cap` 能力门：人类 img→frontend=0 零变化；CI img+stock QEMU→降级）。

## 其它文件

- `initramfs_patch_bootcfg.py` —— 后补 `/boot.cfg`（只改副本；`--dump` 可核对）。
- `run-ci.sh` —— CI 启动脚本（复制 ESP + 后补副本 + patched QEMU + gdb 桩）。

## 坑

- `add-symbol-file` 会弹 `(y or n)` → 必须 `-ex "set confirm off"`。
- 路径相对**仓库根** `~/PS_git/OS_pj_uefi/`（不是相对 `kernel/`）。
- STOP 检测走 gdb `events.stop`；若某 accel 下收不到 `vm_stop`，备选 QMP STOP。
- `CONFIRM`（危险命令）分支：代码路径与文档一致，但**本轮只测了只读命令、未实测**。
