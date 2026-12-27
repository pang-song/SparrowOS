# SparrowOS — UEFI x86_64 内核与用户态实验平台

SparrowOS 是一个面向 UEFI x86_64 的 freestanding 操作系统内核工程：从 UEFI 固件握手开始，
自行接管内存、页表、中断、调度、块设备、网络、VFS 与用户态 UABI。
工程按「三个 ELF 世界 + 可复现的 TCG/KVM 虚拟机资源」组织，所有设计纪律与权威契约收录在
[`Docs/CONSTITUTION.md`](Docs/CONSTITUTION.md)，代码考古事实见
[`Docs/KERNEL_REFERENCE.md`](Docs/KERNEL_REFERENCE.md)。

> 本文是项目门面/入口地图；规则以 `Docs/CONSTITUTION.md` 为准，
> 具体实现以源码为准。多数 `*_draft.md` 是草案，不是已冻结契约。

---

## 1. 三个 ELF 世界

| 镜像 | 入口 | 链接脚本 | 职责 |
|---|---|---|---|
| `PlayOSloader.efi` + `init.elf` | `_init_entry` | `src/init/init_v4.ld` | UEFI 世界：探硬件、建页表、解析 GPT/NVMe、加载 initramfs 与内核，交棒 kernel.elf |
| `kernel.elf` | `_kernel_Init` | `src/kld.ld` | 运行时内核：调度器、内存管理、UMMU、VFS、驱动、网络、kshell_v2 |
| `panic.elf` | `_panic_entry` | `src/panic/panic.ld` | 故障收尸/取证世界：串口与卷上 dump、崩溃现场冻结（入口见 `src/panic/entry.asm`） |

启动材料由 `scripts/build_image.sh` 统一装配成三大件：

```
out/human/
├── PlayOSloader.efi
├── initramfs.img          # initramfs v2（kernel.elf / panic.elf / boot.cfg.blob / 测试程序…）
└── init.elf
```

另外在 `build/kernel/` 产出 `kernel.elf`、`panic.elf`、`ksym_kernel.ksym`（kernel 符号表 v2）。

---

## 2. 当前架构版图

### 2.1 启动、内存与硬件底座

- **boot / arch**：`src/arch/x86_64/boot/`
  - `_kernel_Init`、AP 引导、页表切换、GS 每核状态、panic 跳板、`kthread_ymir`
  - 早期 init 侧：`src/init/`（Phase 1b 内存收养、Phase 3a 映射、Phase 4 交接、
    initramfs v2 溶解、boot.cfg 解包、init 日志落盘）
- **内存管理**：`src/memory/`
  - FreePagesAllocator / Buddy BCB、kpool、kemalloc（含 event-driven sweeper）
  - init 侧 page allocator v2、occupied property table、MMU 临时页表/tmp-table
- **核心硬件**：`src/arch/x86_64/core_hardwares/`
  - NVMe（admin/IO 队列、namespace、生命周期）、GPT 只读解析与分区视图
  - PCIe 枚举、LAPIC/IOAPIC、HPET、DMAR/IOMMU、TSC/RTC、i8042、串口
  - e1000e 与 r8169 网卡驱动、块层 `src/block/`
- **虚拟化/固件**：`src/firmware/`（ACPI、UEFI Runtime Services）

### 2.2 调度器、并发与错误模型

- 每处理器调度器：`src/scheduler/` + `src/include/Scheduler/`
  - 内核线程（`creat_kthread` / `kthread_sleep_hres`）、任务池、等待队列
  - 调度交接、定时器事件队列、TLB shootdown、futex 等待队列、sleep 同步原语自测
  - 锁纪律：先关中断再上锁，只用 RAII guard；锁分法/锁序见 `Docs/LockDiscipline.md`
- **错误语言（负 errno 范式）**：成熟/跨模块/UABI 接口返回 `int`
  （`0` 成功 / 负标准 errno，锚定 `<cerrno>` 的 `E*`，接口头注释声明 errno 契约：
  成功值、可能返回集合、重试性、失败副作用）；数据/指针接口用 `int rc + 出参`，
  不用 error pointer；完全不自造错误码
- **非成熟内部接口**：bring-up / 语义未定型的接口可返回 `SRC_LOC()`/`loc_code_t`
  （`0` 成功、非 `0` 位置码，调用方只判 `!= 0`），定型后升级为负 errno；
  纪律见 `Docs/CONSTITUTION.md` §3.2，重构蓝本与执行记录见
  `Docs/error_handling_errno_refactor_draft.md`

### 2.3 内存管理单元（UMMU）与页缓存

- `src/ummu/`：用户态地址空间、chunk/content_tree/host 页缓存、rmap、proxy/binding、
  lazy fault、PTE dirty 扫描、写回/驱逐钩子
- 配套设计/台账见 `Docs/MemoryManagement/` 与 `Docs/vfs/vfs_0.2.2.5_bdev_inode_draft.md`

### 2.4 VFS / 文件系统 / 块设备

- `src/vfs/`：inode/dentry/file/mount/view、路径解析、fd 表、系统调用接线
- `src/fs/`
  - `tmpfs/`：RAM-backed 文件系统（含 file-backed mmap、限额与泄漏检查夹具）
  - `bdev/`：块设备 inode + address_space（读/写/mmap/msync/fsync）
  - `rfs_kshell/`：RavenFS 2.0 的库中测试/日志后端（trimmed 路径，供 init/panic/kernel 日志卷）
- `ravenfs/` 相关真值文档在 `Docs/ravenfs/`；RavenFS 2.0 完全体驱动经 VFS 接线是 0.2 主线
- `src/include/initramfs/`：initramfs v2 格式

### 2.5 用户态与 UABI

- `userland/0.1/`：运行能力代（FPU/xstate、TLS FS/GS、`write` 输出环、`exit_group`、
  1:N 线程、futex、CPU 掩码）
- 用户态 ABI 版本纪律与世代规划：`Docs/SparrowOS_user_call/uabi_versioning_draft.md`
- VFS 0.2 世代的当前进度与切片：`Docs/vfs/vfs_0_2_draft.md`
- 用户程序配置/启动 blob：`configs/audit.cfg`、`configs/mmap_mt.cfg`、`configs/mmap_cow_mt.cfg`

### 2.6 交互 Shell、网络与 CI 控制面

- `kshell_v2`（`src/kshell_v2/`）：核心与会话前端解耦
  - **SCREEN**：GOP 屏幕 + 键盘（人类交互）
  - **SPDB_NET**：以太网 kshell 流（e1000e/r8169，真机与 QEMU 同源）
  - **SCRIPT**：initramfs 顺序脚本前端
  - **CI_MAGICBP**：魔法断点 + gdb 调试前端（保留能力门）
- 日志卷：RavenFS 2.0 trimmed 日志后端，按 `/boot.cfg` 的 UUID 选卷并落盘
- SpDB 宿主工具集：`dev_tools/spdb/`（`spdbd` / `spdb-run` / `spdb-tail` / `spdb-status` / `spdb-emu`）

### 2.7 配置与文本键值

- 启动配置源：`configs/boot.cfg.default`（入库默认）+ `var/boot.cfg`（本机覆盖，gitignored）
- 语法：`key = value`（`Docs/text_config_syntax_draft.md`）
- 构建期由 `boot_cfg_blob_builder` 打包成 `/boot.cfg.blob` 进 initramfs；
  `initramfs_config.json` 描述镜像文件清单，由 `host_tools/initramfs_builder` 打包

---

## 3. 构建

### 3.1 工具链与硬约束

- **唯一构建入口**：`scripts/build_image.sh`
- 编译器：**GCC g++ 强制**（`build/kernel/` + Ninja）；`build/` 为统一编译中间树根（各子工程独立）
- 标准：C23 / C++23；汇编：NASM `-f elf64`
- **零标准库**：禁 libc / libc++ / STL；`memcpy/memmove/memset/memcmp` 由
  `src/arch/x86_64/wheels.asm` 提供
- 禁 RTTI、C++ 异常、全局 C++ 构造函数、TLS（内核侧）、PIC、红区、栈保护
- kernel.elf 与内核 OBJECT 库强制 `-mgeneral-regs-only`；FPU 状态仅用户任务持有
- `-Werror=class-memaccess` 强制；结构体清零用 `__builtin_memset(&obj, 0, sizeof obj)`，
  禁止「清零代替构造」
- 同树并发锁：`.build.lock`（fail-fast）；EDK2 loader 共享锁：`../edk2/.sparrow-loader.lock`

### 3.2 构建命令

```bash
# 默认 human 构建（输出到 out/human/）
scripts/build_image.sh

# 显式指定配置与输出（CI / 实验 / 实机 profile 用）
scripts/build_image.sh \
  --boot-cfg         "$PWD/configs/boot.cfg.default" \
  --initramfs-config "$PWD/configs/initramfs_config.json" \
  --out-dir          "$PWD/out/my_variant"

# 常用可选参数：--mmap-mt-cfg / --mmap-cow-mt-cfg / --audit-cfg / --no-build
```

依赖：g++、cmake ≥ 3.15、ninja、nasm、make；`outsbmodules/gnu-efi` submodule；
同级目录 `../edk2/PlayOSLoaderPkg`（loader 源码）。

---

## 4. 虚拟机资源与启动脚本

虚拟机资源统一在 **`kernel/vm_resources/`**（gitignored；每个克隆现场生成），
规范见 [`Docs/CICD/vm_resources_req.md`](Docs/CICD/vm_resources_req.md)。

### 4.1 资源

```bash
scripts/mk_vm_resources.sh     # 生成 vm_resources/{OVMF.fd,machine.cfg,A.qcow2,A.layout.txt}
```

- **A 盘**：`A.qcow2`，32 GiB qcow2 / GPT / 4Kn NVMe
  - p1 `sparrow_efi`：1 GiB FAT32 EFI
  - p2 `kernel_log`：1 GiB RavenFS v2.0 日志卷
  - p3 `sparrow_swap`：8 GiB swap
  - p4 `rfs_full`：剩余 ~22 GiB RavenFS v2.0 完全体数据卷（VFS/RavenFS 主战场）
- **B 盘**：可选 init/panic 卷；VM 上默认不建（panic 走宿主外部转储）
- **C 盘**：可选至多一块 `vfio-pci` 直通实体 NVMe
- **机器描述**：`vm_resources/machine.cfg`（纯文本 `key = value`），
  由 `scripts/vm_qemu_args.py` 统一展开成 QEMU 参数；模板在
  `configs/vm_machine.cfg.default`
- A 盘始终作为**只读母版**；`scripts/vm_stage_disk.sh` 每次派生工作副本并写入 ESP

### 4.2 仅有的 3 个启动脚本：`scripts/run/`

三个脚本都固定走 **build_image → 装进 A 盘工作副本 → 起 QEMU**，
各自配置硬编码在 `configs/`：

```bash
# 默认 CI：SPDB_NET + e1000e 命令面冒烟（与实体机同源），可切 tcg/kvm
# 启动后 `help` 探通，再逐条执行 --cmd（默认 meminfo）；任一条失败或 PANIC 判 FAIL
scripts/run/run-ci.sh --accel tcg
scripts/run/run-ci.sh --accel kvm --cmd 'meminfo' --cmd 'ls /'

# TCG 时序取证：默认 kshell.frontend=0（不起 kshell），正常锚点 ##KSH_ABSENT##
scripts/run/tcg-trace.sh --tag hunt --timeout 90 --dump-vmcore

# 人类测试界面：Debug = TCG + gdb 桩，Release = KVM（无则退回 TCG）
scripts/run/human_launch.sh Debug
scripts/run/human_launch.sh Release
```

对应配置：

| 脚本 | boot.cfg | initramfs config | 构建输出 |
|---|---|---|---|
| `run-ci.sh` | `configs/run-ci.boot.cfg` | `configs/run-ci.initramfs.json` | `out/run-ci/` |
| `tcg-trace.sh` | `configs/tcg-trace.boot.cfg` | `configs/tcg-trace.initramfs.json` | `out/tcg-trace/` |
| `human_launch.sh` | `configs/human_launch.boot.cfg` | `configs/human_launch.initramfs.json` | `out/human_launch/` |

调试取证工具（QMP dump、vmcore→core、trace 符号化、postmortem）在
`dev_tools/tcg-trace/`、`dev_tools/postmortem/`、`dev_tools/vmcore-inspect/`；
权威文档：`Docs/Debug/TCG_TRACE_ARSENAL.md`。

---

## 5. 测试与验证入口

```bash
# 宿主单测（宿主编译器；对象/依赖/可执行文件在 build/hosttests/，不受内核工具链约束）
make -C tests/host run_abi_layout run_vfs_host run_tmpfs_host

# TCG/KVM CI（SPDB_NET 命令面冒烟；先跑卫生检查 preflight）
scripts/run/run-ci.sh --accel tcg
scripts/run/run-ci.sh --accel kvm --cmd 'meminfo'

# TCG 冒烟/取证（默认无 kshell；正常 RESULT=BOOT_OK REASON=MATCH）
scripts/run/tcg-trace.sh --timeout 60

# 离线判定/结果行解析回归（合成标记，不启动 QEMU/SpDB）
bash dev_tools/tcg-trace/test-results.sh
bash dev_tools/tcg-trace/test-output-contract.sh

# FPU/向量指令静态检查
dev_tools/fpu-vector-check/check.sh
```

判据纪律：串口锚点才有权威性——`run-ci.sh` 必须通过 `##KSH_READY##`、SpDB
`help` 探通和全部 `--cmd` 且无 `PANIC`，退出 0 时为 `RESULT=PASS`（无 `REASON`
字段，不虚构匹配阶段）；`tcg-trace.sh` 自动验收必须退出 0、`RESULT=BOOT_OK|KSHELL`
且 `REASON=MATCH`（默认锚点 `##KSH_ABSENT##`）。两者字段与退出码契约分别见
`Docs/CICD/vm_resources_req.md` §6.4 与 `Docs/Debug/TCG_TRACE_ARSENAL.md` §3.1。

---

## 6. 目录速查

```
kernel/
├── README.md                      本文件（入口地图）
├── CMakeLists.txt                 根构建：模块分发 + kernel.elf / 宿主工具
├── src/kld.ld / src/init/init_v4.ld / src/panic/panic.ld  三份权威链接脚本（kernel.elf / init.elf / panic.elf）
├── scripts/
│   ├── build_image.sh             唯一构建入口
│   ├── mk_vm_resources.sh         现场生成 vm_resources
│   ├── vm_stage_disk.sh           A 盘工作副本 + ESP 装载
│   ├── vm_qemu_args.py            machine.cfg → QEMU argv
│   ├── kshell/                    顺序 kshell 脚本（SCRIPT/SPDB 冒烟与专项测试）
│   └── run/                       仅 3 个运行阶段启动脚本
│       ├── run-ci.sh              默认 CI（e1000e + SPDB_NET 命令面冒烟，tcg/kvm）
│       ├── tcg-trace.sh           TCG 时序取证（默认无 kshell）
│       └── human_launch.sh        人类测试（Debug/Release）
├── configs/                       入库默认配置（boot.cfg / json / 机器模板）
├── cmake/                         toolchain / compile / link / interface flags
├── src/
│   ├── arch/x86_64/               boot / 核心硬件 / 中断 / 处理器 / panic
│   ├── init/                      init.elf 世界（含 initramfs / ravenfs- trimmed）
│   ├── panic/                     panic.elf 世界
│   ├── memory/                    FPA / kpool / kemalloc / 页表
│   ├── ummu/                      UMMU、chunk/content_tree、页缓存
│   ├── scheduler/                 调度器、kthread、同步原语
│   ├── block/                     块层
│   ├── fs/                        tmpfs / bdev / rfs_kshell
│   ├── vfs/                       VFS core / 路径 / fd / dcache
│   ├── user/                      用户态 syscall 分发与进程/线程
│   ├── net/                       e1000e/r8169 接线、SpDB 前端
│   ├── firmware/                  ACPI / UEFI RT
│   ├── kshell_v2/                 shell 核心 / 前端 / help / 会话环境
│   ├── log/                       printk / formatter / 环形日志缓冲
│   ├── console/                   textConsole / shell_screen / 字体（assets 含 unifont blob）
│   ├── debug/                     kptrace / fullmemdump / debug_cap
│   ├── boot_cfg_parser/           boot.cfg 共享解析核心
│   ├── utils/                     纯叶子通用工具（lock/bitmap/crc32/uuid/…）
│   ├── include/                   全局头文件根
│   ├── kmods/                     模块框架
│   ├── tests/                     内核态测试（swap_runtime_test.cpp，随 kernel.elf 编译）
├── tests/host/                    宿主单测（宿主编译，不受内核工具链约束）
├── userland/{0.0,0.1}/            freestanding 用户程序与运行时
├── host_tools/                   构建链必需宿主工具：boot_cfg_blob_builder / initramfs_builder / ksym / src_loc / json_parser
├── dev_tools/                    开发/验证/取证工具（不参与构建）：spdb / postmortem / tcg-trace helper / …
├── Docs/                          架构、纪律、草案、考古与取证文档
├── vm_resources/                  [gitignored] OVMF / A.qcow2 / machine.cfg
├── build/                         [gitignored] 统一编译中间树：kernel/ userland/ spdb/ …
└── out/                           [gitignored] 发布产物与运行工作目录（human/ run-ci/ tcg-trace/ …）
```

---

## 7. 文档导航

| 文档 | 用途 |
|---|---|
| [`Docs/CONSTITUTION.md`](Docs/CONSTITUTION.md) | 工程宪法：构建/编码/锁/Git/CI/UABI 硬约束（AI 协作必须遵守） |
| [`Docs/KERNEL_REFERENCE.md`](Docs/KERNEL_REFERENCE.md) | 代码考古参考：源码树、头文件索引、链接布局、事故复盘 |
| [`Docs/LockDiscipline.md`](Docs/LockDiscipline.md) | 锁分法、锁序总表、锁登记表（锁改动同步） |
| [`Docs/error_handling_errno_refactor_draft.md`](Docs/error_handling_errno_refactor_draft.md) | 错误处理范式重构蓝本：成熟期负 errno、两档语言与迁移执行记录 |
| [`Docs/CICD/vm_resources_req.md`](Docs/CICD/vm_resources_req.md) | 虚拟机资源 / 机器描述 / 3 个启动脚本规范 |
| [`Docs/SparrowOS_user_call/uabi_versioning_draft.md`](Docs/SparrowOS_user_call/uabi_versioning_draft.md) | 用户态 UABI 版本规划与世代表 |
| [`Docs/vfs/vfs_0_2_draft.md`](Docs/vfs/vfs_0_2_draft.md) | 0.2 VFS / RavenFS 2.0 路线图 |
| [`Docs/Debug/TCG_TRACE_ARSENAL.md`](Docs/Debug/TCG_TRACE_ARSENAL.md) | TCG+trace 取证武器库 |
| [`dev_tools/spdb/README.md`](dev_tools/spdb/README.md) | SpDB tester 工具集与 QEMU/真机链路 |
| `../real_mechain_test/` | 实机实验报告、机器 profile、原始采样（机器事实不进本仓） |

---

## 8. 历史备注

早期 README 描述的 `src/kinit.cpp`、`src/fs/init_fs.cpp`、`src/drivers/VideoDriver.cpp`、
`src/kshell.cpp` 等布局已经被三世界初始化、UMMU/content_tree、VFS/tmpfs/bdev、
kshell_v2 与统一虚拟化资源体系取代；历史演进以 git commit message 与 `Docs/` 下
各草案为准。**以本 README + `Docs/CONSTITUTION.md` + `Docs/KERNEL_REFERENCE.md` 为当前入口。**
