# kshell-ci — kshell_v2 宿主侧 helper（旧 magic-bp / SCRIPT 启动已退役）

> **2026-12-18 大精简**：本目录的 QEMU 启动脚本（`run-ci.sh` / `run-script.sh` /
> `tmpfs_test_e2e.sh` / `run-mmap-mt.sh`）均已删除。现在所有 VM 启动统一走
> `kernel/vm_launch_scripts/{run-ci.sh,tcg-trace.sh,human_launch.sh}`，
> 资源与配置规范见 `Docs/CICD/vm_resources_req.md`。
> 本目录只保留宿主 helper：`initramfs_patch_bootcfg.py`、`tmpfs_test_spdb.py`
> （被 `vm_launch_scripts/run-ci.sh` 调用）、`kshell_ci_driver.py` 等。

✅ **已端到端验证**（2026-09-19，patched QEMU + 重编内核）：12 次 STOP / 11 轮输出，只读命令全通。
✅ **内存命令表全量实测**（2026-09-19 晚，51 命令 / 62 STOP，干净退出）：14 条命令全通（含写回读校验）；
   **DANGEROUS + confirm 分支（yes / no 两路）已实测通过**。详见 `Docs/CICD/kshell_magic_port.md` 与当日记忆。
配对 guest 侧 `src/include/util/kshell_v2_ci.h`；**完整用法见 `Docs/CICD/kshell_magic_port.md`**。

## 原理

- guest 侧每次取输入/确认前写 `outb(0xDB, 0x80)`；**打过补丁的 QEMU** 据此
  `vm_stop(RUN_STATE_DEBUG)` 暂停整机（补丁见 `Tools/tcg-trace/patches/`）。
- host 侧 gdb **监听 STOP 事件**（不在符号下断点），每次停就：
  0. 先读 `g_kshell_v2_ci_mailbox` **指针值**（信箱懒分配；符号是指针不是对象，
     为 0 = 未分配 → 驱动明确报错并保持停机，绝不按偏移读 0 地址）；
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
printf 'help\ncpuinfo\ncpuid 1\nrdtsc\nhpet\napic\ncr 0\nvminfo\nphymem\ns_int_spec\nout_int_count\nx2apic_map\n' > /tmp/cmds.txt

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

- 人类：`kernel/out/human/initramfs.img`（`VMtest.sh` / `installandtestonthismechain.sh` 吃它）。
- CI：`initramfs_patch_bootcfg.py` 把它的**副本**后补 `kshell.frontend=3`（直接改副本里的 `/boot.cfg.blob`），只喂 CI 启动脚本。
  即便配错方向也不挂死（guest `debug_cap` 能力门：人类 img→frontend=0 零变化；CI img+stock QEMU→降级）。

## NVMe 设备表（TCG 与 CI 同款 5 块）

| serial | 镜像 | 说明 |
|---|---|---|
| `beefdead` | `efi_partion.img`（CI 用副本 `efi_ci.img`） | ESP |
| `deadbeef` | `arch-root.qcow2` | Linux root（只读复用） |
| `cafed00d` | `ravenfs-data.img`（CI 用 `ravenfs.ci.qcow2` overlay） | RavenFS 32GiB 4Kn 整盘 NS（init/panic 卷） |
| `0xdead0004` | `blktest.img`（CI 用 `blktest.ci.qcow2` overlay） | **第 4 块（新增）**：4GiB GPT 测试盘 |
| `0xdead0005` | `rfs-kernel.img`（CI 用 `rfs-kernel.ci.qcow2` overlay） | **第 5 块（新增）**：8GiB RavenFS **v2.0** 整盘 NS（4Kn），kernel.elf 专用日志卷 |

`blktest.img` 布局（2048 扇区起对齐，三个 1GiB 分区）：**p1 = mkswap 分区**（块设备读写
验收的主目标）、**p2 = Linux fs 类型、前 16MiB 预填 `0x5A`**（给「写入内容 ≠ 原始内容」
提供非零原始值）、p3 = 备用不格式化。挂载不带 `logical_block_size` → QEMU 默认 512
（同时覆盖 512e 路径）。

镜像由仓库外的 `~/PS_git/OS_pj_uefi/mk-blktest-ns.sh` 生成（幂等，`--force` 重建，
`--info` 查看）；`BLKTEST_NS` 环境变量可覆盖路径。CI 侧照 ravenfs 模式建 qcow2
overlay，**raw 模板永不被 guest 直写**——所以本盘是唯一允许 guest 写的沙盒，
现有三块盘的参数与 serial 不受影响。

## SCRIPT 前端回归（stock QEMU，默认 CI 路径）

- `run-script.sh` —— 复制 ESP + 后补 initramfs 副本 + stock QEMU（KVM 固定
  `-cpu host,+invtsc`；TCG `-cpu max`）+ 串口 `##SCRIPT_DONE##` 判据。
  默认只跑 `/scripts/smoke.txt`；其它脚本显式传 `--script /scripts/xxx.txt`，
  不污染 human 镜像/ESP。
- `run-mmap-mt.sh` —— **显式验收 wrapper，不纳入默认回归**（过贵）：
  `mmap_mt_smp_tlb_shootdown_test_draft` 的 8 核 KVM 多次独立 boot 驱动。
  每次调 `run-script.sh --mode kvm --smp 8 --script /scripts/mmap_mt_smoke.txt
  --echo UART --review NONE --finish NONE`，归档 `bootN.serial/.qemu.log/.run-script.log`
  到 `--work`（默认 `out/mmap-mt/run-<时间戳>`），断言：
  主程序 `MMAP_MT_ALL_OK` / `kind=exited status=0` / `reaped exit=0`；
  三个 kill（trunc/mprotect/munmap）ARMED + `kind=fault vec=14(PF) ... status=142`
  + `reaped exit=142`；无 PANIC / `MMAP_MT_FAIL` / `UMMAP_MT_FAIL`；
  `tlbstat` delta：`shootdown_total>0`、`last_target_mask & ~0x3f == 0`、
  核 6/7 `handled/miss` 严格 0。
  用法：`Tools/kshell-ci/run-mmap-mt.sh [--boots N] [--fast] [--timeout SEC]
  [--work DIR] [--expect-rounds N]`；默认 5 boot，`--fast` 单 boot。
  配置切档：改 `configs/mmap_mt.cfg`（bring-up `rounds=8`；验收 `rounds=200`）
  后重跑 `scripts/build_image.sh`（或 `--mmap-mt-cfg <绝对路径>`），
  产物经 boot_cfg_blob_builder → `var/mmap_mt.cfg.blob` → `/tests/mmap_mt.cfg.blob`。

## 其它文件

- `initramfs_patch_bootcfg.py` —— 后补 `/boot.cfg.blob`（解析/重打包都校验 FNV-1a 64；只改副本；`--dump` 可核对）。
- `run-ci.sh` —— CI 启动脚本（复制 ESP + 后补副本 + patched QEMU + gdb 桩）。

## 坑

- `add-symbol-file` 会弹 `(y or n)` → 必须 `-ex "set confirm off"`。
- 路径相对**仓库根** `~/PS_git/OS_pj_uefi/`（不是相对 `kernel/`）。
- STOP 检测走 gdb `events.stop`；若某 accel 下收不到 `vm_stop`，备选 QMP STOP。
- `CONFIRM`（危险命令）分支：**已实测**（2026-09-19，yes/no 两路）。注意：**被拒的危险命令会产生「空 run」（out_bytes=0）**，
  而 guest `emit_one_run` 对空 run 也置 `out_ready=1` → 宿主必须先判 `out_bytes>0` 再 `read_memory`，
  否则 `gdb` 抛 `ValueError: Argument 'count' should be greater than zero` 直接掀翻驱动（`rd_bytes` 已兜底）。
- 本驱动为 **交互式 gdb 事件循环**（`events.stop` + `post_event(continue)`）设计：`gdb -batch` 下只会跑完第一条命令即 detach；
  脚本化请用「保持 stdin 打开」的方式或改用同步循环驱动。
