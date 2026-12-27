# 虚拟机资源规范（vm_resources_req）

> 状态：**draft** —— 设计方 2026-12-18 提出资源统一需求；未经全链路脚本迁移 +
> 编译 + 测试 + 冷却前不升 spec。随时可被设计方覆盖。
> 适用对象：`kernel/vm_resources/`（本地目录，gitignored）、
> `scripts/mk_vm_resources.sh`、`scripts/vm_stage_disk.sh`、`scripts/vm_qemu_args.py`。

---

## 1. 一句话

**虚拟磁盘统一收口到 `<kernel 仓库>/vm_resources/`，所有启动脚本共用同一套
文本文档描述的机器参数与最多 A/B 两个虚拟盘（外加至多一块 C 盘 vfio 透传实体
NVMe）；`vm_resources/` 不进 git，每个克隆按本文档现场生成自己的资源。**

---

## 2. 目录与 git 纪律

| 路径 | 是否入 git | 说明 |
|---|---|---|
| `kernel/vm_resources/` | ❌ 整体 ignore（`/.gitignore` 的 `/vm_resources/`） | 本机生成物：固件、qcow2、机器描述文本 |
| `kernel/scripts/mk_vm_resources.sh` | ✅ | 现场建资源（OVMF / A.qcow2 / machine.cfg） |
| `kernel/scripts/vm_stage_disk.sh` | ✅ | 从 A.qcow2 母版生成工作盘并写 ESP |
| `kernel/scripts/vm_qemu_args.py` | ✅ | 解析 `machine.cfg`，统一产出 QEMU 机器参数 |
| `kernel/configs/vm_machine.cfg.default` | ✅ | `machine.cfg` 默认模板 |
| `kernel/scripts/run/{run-ci.sh,tcg-trace.sh,human_launch.sh}` | ✅ | 仅有的 3 个 QEMU 启动脚本 |
| `kernel/configs/{run-ci,tcg-trace,human_launch}.{boot.cfg,initramfs.json}` | ✅ | 各脚本硬编码配置 |
| `kernel/Docs/CICD/vm_resources_req.md` | ✅ | 本文档（资源契约/描述） |

新克隆按以下顺序即可得到可用的本机虚拟机资源：

```sh
cd kernel
scripts/mk_vm_resources.sh
# 产出 vm_resources/{OVMF.fd, machine.cfg, A.qcow2, A.layout.txt}
```

**禁止**把任何 `vm_resources/` 下的文件提交进仓库；也禁止把某台机器的
OVMF 路径、vfio PCI 地址、盘镜像内容写成仓库硬编码事实。

---

## 3. 虚拟盘命名与风格约束（A / B / C）

| 盘 | 角色 | 形态约束 | 当前 VM 部署 |
|---|---|---|---|
| **A 盘** | 主盘 / 启动盘 | **必须 GPT**；必有 EFI 分区（1GiB）；必有 RavenFS 2.0 日志卷（≥1GiB）；必有 swap 分区（≥4GiB）；其余分区自由安排给实验 FS 驱动 | ✅ `A.qcow2` 32GiB |
| **B 盘** | init/panic 日志或 panic 转储盘 | 可 GPT 可整盘；**也必须是 qcow2** | ❌ 默认不建。VM 上 panic 走宿主**外部转储**，不在 guest 内做系统内转储 |
| **C 盘** | 直通物理 NVMe | 至多一块，`vfio-pci` 直通；不占虚拟盘配额 | ❌ 默认关闭；需要时在 `machine.cfg` 填本机 PCI 地址 |

约束要点：

- 虚拟盘数量最多 2 块（A/B），且**只能 qcow2，禁止以 raw img 作为长期/挂载磁盘**。
- 生成流程内部可以短暂使用稀疏 raw 临时件做 GPT/mkfs/mtools 装配，
  但最终交付和 QEMU 启动参数只认 qcow2（临时 raw 结束即删）。
- A 盘是只读母版：任何测试/调试脚本都要 `vm_stage_disk.sh` 或 overlay/copy 派生
  工作盘，不得原地写 `A.qcow2`。

---

## 4. 当前 A.qcow2 布局（32 GiB，qemu qcow2，4Kn NVMe）

A 盘作为单个 NVMe namespace 挂载，**逻辑/物理块大小 = 4096**（RavenFS 分区要求
4Kn；同时 OVMF 已验证可直接从该 4Kn GPT 的 EFI 分区引导）。

| # | GPT 名称 | 类型 GUID | 起点（4Kn sector） | 大小 | 文件系统 / 内容 | 卷标 / UUID |
|---|---|---|---|---|---|---|
| p1 | `sparrow_efi` | EFI System `C12A7328-F81F-11D2-BA4B-00A0C93EC93B` | 256（1 MiB） | 1 GiB | FAT32，`/EFI/BOOT/BOOTX64.efi`、`/initramfs.img`、`/init.elf` | 卷标 `SPARROW_EFI` |
| p2 | `kernel_log` | Linux fs `0FC63DAF-8483-4772-8E79-3D69D8477DE4` | 262400 | 1 GiB | RavenFS v2.0 日志卷（kernel 日志） | label `kernel_log`，UUID `6637aec6-992f-435a-8180-71ad72da4b9e` |
| p3 | `sparrow_swap` | Linux swap `0657FD6D-A4AB-43C4-84E5-0933C84B4F4F` | 524544 | 8 GiB | swap（mkswap） | label `sparrow_swap` |
| p4 | `rfs_full` | Linux fs `0FC63DAF-8483-4772-8E79-3D69D8477DE4` | 2621696 | 5766656 sectors（≈22 GiB，占满余量） | RavenFS v2.0 完全体数据卷，供 SparrowOS 真实接线 VFS 的 ravenfs 完整驱动使用；**区别于 init/panic 的 rfs-trimmed** | label `rfs_full`，UUID `c10b1f52-4eed-4b1f-a92b-defcb84941f6` |

说明：

- p2（`kernel_log`）与 p4（`rfs_full`）是两个独立的 RavenFS v2.0 卷，都在 A 盘
  GPT 内；不再需要旧的整盘 `rfs-kernel.img` / `ravenfs-data.img`。
- p4 的 RavenFS UUID 与旧 `configs/boot.cfg.default` 里 init/panic 目标卷 UUID
  （`5c9c74b8-…` 等 trimmed 卷）**不同**，避免完全体与 rfs-trimmed 混用。
- 生成后同目录会落一份人读清单 `A.layout.txt`（含上述数值与 UUID）。
- GPT 分区唯一 GUID / disk GUID 每次重建随机；卷 UUID 固定，跨克隆可复现。

---

## 5. 机器描述：`vm_resources/machine.cfg`

### 5.1 为什么是文本文件

启动 QEMU 的脚本有 bash、python 多套（人类调试/ci/trace/vfio/e2e），
过去每套脚本复制粘贴一份 `-machine/-device/nvme/drive`，已经出现参数漂移。
因此把**机器描述**收口为 `vm_resources/machine.cfg` 一份纯文本，
由唯一解析入口 `scripts/vm_qemu_args.py` 展开为 QEMU argv；脚本只追加
各自的传输/前端差异（`-serial`、`-display`、`-s -S`、`-netdev socket` 等）。

### 5.2 语法

直接复用仓库已有纯文本键值语法（见 `Docs/text_config_syntax_draft.md`）：

```ini
# 注释
key = value
```

- 一行一条；`#` 起注释；`=` 两侧空白剥离；重复/缺 `=` 报错。
- 路径类键（`firmware`、`disk.a.file`、`disk.b.file`）相对 `machine.cfg`
  所在目录解析，也可写绝对路径。

### 5.3 键表（默认模板见 `configs/vm_machine.cfg.default`）

| 键 | 说明 |
|---|---|
| `firmware` | 固件文件名，默认 `OVMF.fd` |
| `machine` | `-machine` 值，默认 `q35,kernel-irqchip=split` |
| `iommu` | `-device` 值；空 = 不挂 IOMMU |
| `cpu.tcg` / `cpu.kvm` | 两档 `-cpu` |
| `smp` / `memory_mb` | `-smp` / `-m` |
| `nic.device` / `nic.bus` / `nic.netdev` | 网卡设备与 `-netdev` 参数；`nic.device` 为空 = 不挂网卡 |
| `audio` | `-device <audio>,bus=pcie.0`；空 = 不要 |
| `disk.a.file` / `.serial` / `.lbs` / `.pbs` | A 盘（必有，qcow2，默认 4Kn） |
| `disk.b.enabled` / `.file` / `.serial` / `.lbs` / `.pbs` | B 盘（默认关闭） |
| `disk.c.enabled` / `.device` / `.host` | C 盘 vfio 直通（默认关闭，现场填 PCI） |

### 5.4 唯一消费入口

```sh
# 生成一档机器参数（每行一个 argv；--nul 可给 mapfile -d ''）
mapfile -t QARGS < <(scripts/vm_qemu_args.py \
    --cfg vm_resources/machine.cfg --accel tcg \
    --a-file "$WORK/A.work.qcow2" --set smp=4 --set memory_mb=4096)

# 查询单个键（路径类返回绝对路径）
scripts/vm_qemu_args.py --cfg vm_resources/machine.cfg --get firmware

# 脚本级差异用 --set / --a-file / --b-file / --no-nic / --no-audio 等覆盖

# 可选：接 isa-debugcon（0xE9 字节流）。不给 = 不挂该设备 = outb(0xE9) 静默丢弃
mapfile -t QARGS < <(scripts/vm_qemu_args.py --cfg vm_resources/machine.cfg \
    --accel tcg --a-file "$WORK/A.work.qcow2" --debugcon "file:$WORK/dbgcon.pipe")
```

输出顺序固定：平台 → CPU/内存 → 外设 → A → B → C → debugcon（给了才有）。
参数里包含 `-no-reboot`、`-bios`、`-smp`、`-machine`、`-device iommu`、
`-cpu`、`-enable-kvm`、`-m`、网卡/音频、A/B/C 盘。

`--debugcon DEV` 是 opt-in 的：qemu 侧 `-debugcon <chardev>` 挂 `isa-debugcon`
（`iobase` 默认 0xE9）。kshell 的 SCREEN 前端把三个回调字符流镜像到该口
（`Docs/kshell_v2/SCREEN_FRONTEND_SPEC.md` §2.2）；`human_launch.sh` 用 FIFO 把它
实时接到脚本 stdout（stdout 之后重定向到哪里由设计方另行决定）。不接该口时
guest 的 `outb(0xE9)` 被硬件静默丢弃，行为同真机。

**纪律：新增启动脚本不得再手写 `-machine`、`-device nvme`、`-drive ... A/B` 参数。**
需要机器级差异就改 `machine.cfg` 键或通过 `--set` 覆盖。

---

## 6. 生成与使用流程

### 6.1 生成资源

```sh
scripts/mk_vm_resources.sh              # 幂等：已有文件保留，缺什么建什么
scripts/mk_vm_resources.sh --force      # 重建 A.qcow2（丢弃 A 盘本地旧数据）
scripts/mk_vm_resources.sh --info       # 只看现状与布局清单
```

- OVMF 来源顺序：`OVMF_SRC=` → 已有 `vm_resources/OVMF.fd` →
  `<base>/VMresources/OVMF.fd` → `/usr/share/edk2*/x64/OVMF.fd`。
- EFI payload 默认自动探测 `out/human/{initramfs.img,init.elf}` 与
  `../edk2/.../PlayOSLoaderPkg.efi`，存在就写入 A 盘 p1；`--no-efi-payload`
  只格式化空 EFI，`--bootloader/--initramfs/--init` 可显式指定。
- 全程无 sudo、无 loop、无 guestfish；依赖 `sfdisk / mkfs.vfat / mkswap /
  mcopy / mmd / qemu-img / mkfs.ravenfs / sbinfo`。

### 6.2 一次启动/测试（建议姿势）

```sh
WORK="${TMPDIR:-/tmp}/sparrow-vm-$$"
mkdir -p "$WORK"
cp --reflink=auto out/human/initramfs.img "$WORK/initramfs.img"   # CI 可先后补 boot.cfg

scripts/vm_stage_disk.sh --out "$WORK/A.work.qcow2" \
    --initramfs "$WORK/initramfs.img" \
    --init-elf out/human/init.elf \
    --bootloader "$BASE/edk2/.../PlayOSLoaderPkg.efi"

mapfile -t QARGS < <(scripts/vm_qemu_args.py --cfg vm_resources/machine.cfg \
    --accel tcg --a-file "$WORK/A.work.qcow2")
qemu-system-x86_64 "${QARGS[@]}" -serial "file:$WORK/serial.log" \
    -display none -monitor none
```

### 6.3 统一启动脚本（`kernel/scripts/run/`）

启动脚本收口为 **3 个、全部入 git、都在固定顺序里先 `build_image` 再装进
A 盘工作副本再启动 QEMU**；每个脚本的 boot.cfg / initramfs json 硬编码在
`kernel/configs/`（不再读 `var/boot.cfg`）：

| 脚本 | 用途 | 配置（入库） | 输出目录 |
|---|---|---|---|
| `scripts/run/run-ci.sh` | 默认 CI：SPDB_NET + e1000e 命令面冒烟（`--cmd`，默认 `meminfo`；与实体机同源），`--accel tcg\|kvm` 自由切换 | `configs/run-ci.boot.cfg`<br>`configs/run-ci.initramfs.json` | `out/run-ci/` |
| `scripts/run/tcg-trace.sh` | TCG 时序取证：默认 `kshell.frontend=0`（不起 kshell），正常完成锚点 `##KSH_ABSENT##` | `configs/tcg-trace.boot.cfg`<br>`configs/tcg-trace.initramfs.json` | `out/tcg-trace/` |
| `scripts/run/human_launch.sh` | 人类测试路径（原 `../VMtest.sh`）：`Debug` = TCG + gdb 桩，`Release` = KVM/TCG 回退 | `configs/human_launch.boot.cfg`<br>`configs/human_launch.initramfs.json` | `out/human_launch/` |

旧的 `dev_tools/kshell-ci/{run-ci.sh,run-script.sh,tmpfs_test_e2e.sh,
run-mmap-mt.sh}`、`dev_tools/tcg-trace/tcg-trace.sh`、`dev_tools/kvm-run/kvm-run.sh`、
`dev_tools/e1000e-d1/run-d1-qemu.sh`、`dev_tools/spdb/e2e/run-qemu-e2e.sh`、
`VMtest.sh`、`../VMtest.sh` 已删除（helper python / SpDB 工具保留在 `dev_tools/`）。
`run-script.sh` 的 SCRIPT 前端路径退役；补丁 QEMU 的 magic-bp 旧入口不再作为
启动脚本保留。

2026-12-19 起 `tmpfs_test` 命令与 `.tmt` 驱动/夹具整体退役，`run-ci.sh` 不再接受
`.tmt` 位置参数，改为 SPDB_NET 命令面冒烟：

- 入口：`scripts/run/run-ci.sh [--accel tcg|kvm] [--cmd '<kshell command>']...`
  （`--cmd` 可重复，默认 `meminfo`）；
- 断言：串口出现 `##KSH_READY##` → `spdb-run --strict` 探通 `help` 且输出非空 →
  逐条 `--cmd` 退出码为 0 → 全程串口无 `PANIC`；末行
  `RESULT=PASS|FAIL ACCEL=... CMDS=... OUTDIR=...`，退出码 0/1/2；
- 适用边界：默认冒烟证明启动、SPDB 会话与给定命令面可用，不替代具体功能场景；
  功能回归用重复 `--cmd` 组织命令序列（`scripts/kshell/*.txt` 为 SCRIPT/人工脚本
  留档，不由 `run-ci.sh` 自动喂入），宿主回归仍走 `tests/host/`。

三个脚本都默认从 `vm_resources/A.qcow2` 经 `vm_stage_disk.sh` 派生工作副本，
并在装盘后通过 `vm_qemu_args.py` 生成机器参数；不原地写母版，也不各自手写
QEMU 设备参数。

### 6.4 启动脚本结果行契约（离线解析）

`run-ci.sh` 与 `tcg-trace.sh` 的职责不同，禁止用同一条规则套两者：`run-ci.sh`
没有 `--stop-on` 匹配阶段，成功行不写 `REASON`；`tcg-trace.sh` 的 `REASON` 是停止
判据，只有 `MATCH` 且实际命中预期锚点、无故障/超时才算通过。

| 入口 | 行/退出码 | 必填字段与解析条件 |
|---|---|---|
| `run-ci.sh` | 成功：退出 `0` + `^RESULT=PASS ACCEL=(tcg\|kvm) CMDS=.+ OUTDIR=.+$` | `ACCEL`、非空 `CMDS`、非空 `OUTDIR`；无 `REASON` 字段，不得要求 `REASON=MATCH` |
| `run-ci.sh` | 失败：退出 `1` + `^RESULT=FAIL ACCEL=(tcg\|kvm) REASON=.+ CMDS=.+ OUTDIR=.+$` | `REASON` 为非空说明（可含空格）；退出码与 `RESULT` 不符即拒绝 |
| `run-ci.sh` | 环境/构建/用法问题 `2`，或用法错误 | 可能没有 `RESULT=` 行；不得把缺行当成功 |
| `tcg-trace.sh` | 每个完成样本一条 `^TAG=` 行，字段顺序固定：`TAG= RESULT= REASON= ELAPSED= TRACE= LINES= SERIAL= VMCORE= CORE=` | 取 `grep '^TAG='`（失败时后面还有 `>>> 抓到样本:`，别用 `tail -1`）；缺字段拒绝 |
| `tcg-trace.sh` | 成功：退出 `0` 且全部 `TAG=` 行 `RESULT=BOOT_OK` 或 `KSHELL` 且 `REASON=MATCH` | `KSHELL` 仅在显式 `--stop-on` 命中 `##KSH_READY##` 时成立；仅 `RESULT` 匹配但 `REASON=TIMEOUT` 等一律拒绝 |
| `tcg-trace.sh` | 失败：退出 `10`（或取证跳过 `11`；环境/读取 `2`）且 `RESULT` 为 `PANIC/FAULT/HANG/SIZECAP/EARLY_EXIT/NOISE/CONFLICT/SYNC_PASS/SYNC_FAIL/NO_ANCHOR/WRONG_STOP/READ_ERROR` | 退出码与 `RESULT` 必须同向；`RESULT=BOOT_OK/KSHELL` 但退出非 `0` 拒绝 |
| `tcg-trace.sh` | `--selfcheck` 单独运行 | 只输出 `SELFCHECK=PASS/FAIL`（退出 `0/1`），不是启动验收结论 |

离线回归（合成标记/结果行，不启动 QEMU/SpDB）：
`bash dev_tools/tcg-trace/test-results.sh`（停止判定/退出码）与
`bash dev_tools/tcg-trace/test-output-contract.sh`（两种入口的结果行解析）。
`tcg-trace.sh` 的判定优先级与取证模式见 `Docs/Debug/TCG_TRACE_ARSENAL.md` §3.1。
