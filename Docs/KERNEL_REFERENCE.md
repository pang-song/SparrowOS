# KERNEL_REFERENCE.md — SparrowOS 代码考古参考

> 定位：`Docs/CONSTITUTION.md` 的配套参考。**不注入 system prompt**，需要时按节查阅。
> 分工：CONSTITUTION 写「必须怎么做」，本文写「现在长什么样」。
> 来源：CMakeLists.txt / cmake 模块 / linker scripts / include 树 / 代码样本 / git log
> 快照：2026-12-27（核对基准：`bug-deal` @ `051f3df9` 的受跟踪树；只列当前存在的目录/文件）。代码演进后本文可能滞后——与代码冲突时以代码为准，并回报更新本文。

---

## 一、源码树快照

```
kernel/
├── CMakeLists.txt              根 CMake：项目配置 + 模块分发 + kernel.elf + host_tools 子目录
├── cmake/                      编译选项 / 链接选项 / 工具链 / interface flags
├── configs/                    入库默认配置（boot.cfg / initramfs json / 机器模板）
├── scripts/                    仓库编排（build_image.sh / vm_* / run/ 三脚本 / kshell/ 脚本）
├── host_tools/                 构建链必需宿主工具（受根 CMake 管辖）
├── dev_tools/                  开发 / 验证 / 取证工具（不参与内核构建）
├── tests/host/                 宿主单测（Makefile；宿主编译，见 §五）
├── userland/                   用户态源码（当前 `0.1/` 与 `tools/`）
├── Docs/                       工程文档中心
├── outsbmodules/               外部源码：当前仅 `gnu-efi`（git submodule）
└── src/
    ├── kld.ld                  kernel.elf 链接脚本（活跃）
    ├── KImage_Introspection.cpp
    ├── arch/x86_64/
    │   ├── boot/               启动入口（kinit、kernel_entry.asm、mem_init、panic_v2/trampoline）
    │   ├── core_hardwares/     硬件驱动（NVMe、PCIe、i8042、e1000e、r8169、serial、x86_arch、HPET/DMAR/tsc/rtc/lapic/ioapic）
    │   ├── Interrupts/         中断子系统
    │   ├── Processor/          处理器管理
    │   ├── time.cpp / exec_env_detect.cpp / panic_processor_resources_shift.asm
    ├── block/                  块层 gendisk / kblk（含窗口登记）
    ├── boot_cfg_parser/        boot.cfg 共享解析核心
    ├── console/                文本控制台 / 屏幕渲染 / 字体嵌入（assets/）
    ├── debug/                  符号表 / fullmemdump / debug_cap
    ├── firmware/               ACPI、UEFI RT 服务
    ├── fs/                     磁盘侧文件系统/后端：`bdev/`、`tmpfs/`、`rfs_kshell/`
    ├── include/                全局头文件根（详见 §二）
    ├── init/                   init.elf 源码（`init_v4.ld`、phase_3a/3b、init_heap_v3、core_hardwares/、Interrupts/、ravenfs/、util/）
    ├── kmods/                  内核模块框架
    ├── kshell_v2/              shell 核心 / 前端 / help / 会话环境
    ├── log/                    日志 / formatter / 环形缓冲 / debug_tmp_ring_buff
    ├── memory/                 内存管理实现（含 `arch/x86_64/`、`kemalloc/`）
    ├── net/                    net_device 装配（`netdev_bringup.cpp`）与 `spdb/` 前端
    ├── panic/                  panic.elf 源码（entry.asm / main / panic_printk / panic_heap / panic.ld 等）
    ├── scheduler/              调度器 / kthread / 同步原语（sleep_sync）
    ├── tests/                  内核态测试（`swap_runtime_test.cpp`，随 kernel.elf）
    ├── ummu/                   UMMU / chunk / content_tree / host / swap / kswapd
    ├── user/                   用户态 syscall 分发与进程/线程
    ├── utils/                  纯叶子通用工具（无跨子系统扇出：lock/bitmap/crc32/uuid/…）
    ├── vfs/                    VFS core / inode / dentry / dcache / fd / private_file
    └── virtualzition_about/    虚拟化相关
```

> 注（2026-12-27 核对当前受跟踪树）：`src/fs/` 是**现役目录**（`bdev/`、`tmpfs/`、`rfs_kshell/`，
> 由根 CMake `add_subdirectory` 编入 kernel.elf，见 README §2.4 与本文 §七）；
> 早期文档提到的第二套 init 头 `src/include/arch/x86_64/init/` 与 `outsbmodules/tinySTL/`
> 在当前树中不存在（`outsbmodules/` 只有 `gnu-efi`）。新增顶层目录需设计方确认。

### 构建布局（2026-11-03 按世界拆分）

根 CMakeLists.txt 只留：项目级配置、gnu-efi / EDK2 bootloader、宿主工具
（`ksym_producer` / `ksym_inspect` / `src_loc_dumper` / `initramfs-builder`）、`kernel.elf` 目标，
以及 `add_subdirectory()` 分发。两个非 kernel 镜像各自落档：

| CMakeLists | 目标 | 内容 |
|---|---|---|
| `src/init/CMakeLists.txt` | `boot_mm_module`(OBJECT)、`init.elf` | init 私有 TU + 平台钩子 `rfs_platform_init.cpp` / `nvme_init_env.cpp` |
| `src/panic/CMakeLists.txt` | `panic.elf` | panic 私有 TU + 平台钩子 `rfs_platform_panic.cpp` |
| `src/init/core_hardwares/CMakeLists.txt` | `nvme_boot_module`、`block_module`（平台中立）；`e1000e_module`、`init_gop_module`（仅 init） | 轮询 NVMe 驱动本体 / GPT+分区视图 |
| `src/init/ravenfs/CMakeLists.txt` | `ravenfs_module`（平台中立） | 只认 `rfs_platform.h` 的四个钩子 |
| `src/utils/CMakeLists.txt` | `boot_util_module`（平台中立） | 三世界共用叶子集合：`x86_arch/cmos_rtc` / `utils/{uuid,crc32}` / `debug/fullmemdump` / `memory/vm_interval_pages` / `log/vprintkv2` |
| `src/boot_cfg_parser/CMakeLists.txt` | `boot_cfg_view_module`（三端同源） | `boot_blob_parser` / `boot_cfg_view` |

「平台中立」＝ init.elf 与 panic.elf 注入同一批 `.o`，差异只在各自世界的平台实现
（`rfs_platform_*.cpp`、`nvme_init_env.cpp`、`panic_nvme.cpp`）。这些模块的编译选项
统一来自 `freestanding_module_flags`（`cmake/interface-flags.cmake` §6），模块档里只留
源文件清单 + 一行 `target_link_libraries`。

产物落点：`init.elf` / `panic.elf` 的 `RUNTIME_OUTPUT_DIRECTORY` 钉在
`${CMAKE_BINARY_DIR}` —— 固定构建目录下即 `build/kernel/` 根；
`initramfs` 配置与 `build_image.sh` 只认那里，发布时再拷到 `out/human/`。

---

## 二、头文件目录索引

### `include/abi/` — ABI 稳定接口

| 文件 | 内容 |
|------|------|
| `boot.h` | init.elf → kernel.elf 信息传递结构 |
| `arch_code.h` | 架构代码标识符 |
| `bootinfo_abi.h` | boot info ABI（v4 引入） |
| `src_loc.h` | 源码位置编码（非成熟内部接口 / panic 的 `SRC_LOC()` / `loc_code_t` 来源） |
| `asset_names.h` / `asset_route.h` | 资产名字表 / 路由（BCB/FPA 资产寻址） |
| `bcb_handoff.h` | BCB 交接结构 |
| `kring_soul.h` | kring（日志环）跨世界契约 |

### `include/arch/x86_64/` — 架构相关

| 文件/目录 | 内容 |
|------|------|
| `abi/base.h` | 基础类型定义 |
| `abi/GS_complex.h` | GS 段复合结构体 |
| `abi/GS_Slots_index_definitions.h` | GS 槽位索引 |
| `abi/msr_offsets_definitions.h` | MSR 偏移定义（`namespace msr`） |
| `abi/pgtable45.h` | 4/5 级页表（`namespace PML4E`, `PDPTE` 等） |
| `abi/pt_regs.h` | 处理器上下文/寄存器帧 |
| `boot.h` | 架构引导信息 |
| `mem_init.h` | 内存初始化接口 |
| `intel_processor_trace.h` | Intel PT 调试 |
| `exec_env_detect.h` | KVM/TCG 环境检测 |
| `cpuid_intel.h` | CPUID/MSR 原语 + 处理器 ID 查询（原 `util/arch/x86-64/`） |
| `core_hardwares/` | NVMe、PCIe、i8042、lapic/ioapic、HPET、DMAR、tsc/rtc、PortDriver（serial 三端共用轮询串口） |
| `Interrupt_system/` | 中断系统头文件 |
| `port_io.h` / `msr_report.h` | 端口 I/O / MSR 报告辅助 |
| `PCIe/` | PCIe 需在架构层共享的头文件 |

> `src/include/arch/x86_64/init/` 在当前树不存在；init 专用架构头统一在 `src/include/init/`（见下方“其它目录”）。

### `include/arch/x86_64/core_hardwares/` — 核心硬件

| 文件 | 内容 |
|------|------|
| `NVMe/base.h` 及相关 | NVMe 驱动 |
| `PCIe/base.h` + `parsed.h` | PCIe 枚举与解析 |
| `i8042.h` | 键盘控制器 |
| `serial_port.h` | **三端共用**轮询串口（16550）：`g_uart_base_port` / `serial_set_base_port` / `serial_port_init` / `polling_putc` / `polling_puts`；实现见 `src/arch/x86_64/core_hardwares/serial/serial_port.cpp`（CMake `serial_module`，同时注入 kernel.elf / init.elf / panic.elf） |
| `PortDriver.h` | kernel.elf 独有：串口发送环 + 服务线程（`serial_init_stage1/2`）；串口本体已并入 `serial_port.h`。发送环不再常驻 BSS，`serial_init_stage2()` 真正拉起服务线程时才 FPA 分配（2026-12-09） |
| `lapic.h`, `ioapic.h` | APIC |
| `HPET.h` | 高精度定时器 |
| `DMAR.h` | DMA 重映射 |
| `tsc.h`, `rtc.h` | 时间管理 |

### `include/memory/` — 内存管理

| 文件 | 内容 |
|------|------|
| `kpoolmemmgr.h` | 内核池分配器 |
| `AddresSpace.h` | 地址空间 |
| `FreePagesAllocator.h` | 空闲页分配器 |
| `phyaddr_accessor.h` | 物理地址访问 |
| `BuddyControlBlock_foundation.h` | 伙伴系统底座（基类，`ORDER_COUNT` / 节点状态机） |
| `BCB_fnd_DeepFirst.h` / `BCB_fnd_ShallowFirst.h` | 伙伴系统派生策略（深/浅优先） |

### `include/Scheduler/` — 调度器

| 文件 | 内容 |
|------|------|
| `task.h` | 任务结构体、状态机 |
| `task_pool.h` | 任务池（RBTree） |
| `per_processor_scheduler.h` | 每 CPU 调度器 |
| `bq_system.h` | 阻塞唤醒两段式原语（`bq_pop_all` / `bq_flush_pending`） |
| `kthread_abi.h` | 内核线程 ABI |
| `sched_handoff.h` / `scheduler_types.h` | 调度交接结构 / 公共类型 |

### `include/lib/` — 容器/数据结构库

| 文件 | 内容 |
|------|------|
| `Ktemplats.h` | 模板容器：`kernel_bitmap`、`sparse_table_2level`、`list_doubly`、`RBTree` |
| `bitmap.h` | 位图（字节内不反转）；`bitmap_base` 为内存/功能解耦的位图视图（`operator[]` + `bit_proxy`） |
| `rb_map.h` | 基于红黑树的有序 K/V 映射 |
| `RB_btree.h` | v1 红黑树（遗留，仅自用；后续以 `Ktemplats::RBTree` 取代） |

### `include/log/` — 日志/输出栈

| 文件 | 内容 |
|------|------|
| `kout.h` | `kio::kout` 分派器 + `tmp_buff` 暂存（旧输出面） |
| `vprintkv2.h` | 无状态纯内存格式化核心（kernel / init / panic / 宿主共用） |
| `printk.h` | 唯一内核日志面层（formatter + log_sink） |
| `init_printk.h` | 启动期日志面层（认领 init 转生环） |
| `debug_tmp_ring_buff.h` | 调试/断点用的裸文本暂存环（长青件） |
| `exec_log_slice.h` | kshell_v2 命令执行期业务日志切片承载器 |

### `include/shell/` — 交互 Shell 栈

| 文件 | 内容 |
|------|------|
| `kshell.h` | v1 内核 Shell（原型，逐步被 v2 架空） |
| `kshell_commands.h` | 命令/行/词法数据结构 |
| `kshell_v2.h` | v2 内核 Shell（纯静态类，回调式） |
| `kshell_v2_ci.h` / `kshell_v2_frontends.h` | CI 魔法断点前端 / 前端选择与降级 |
| `kshell_v2_help.h` | 帮助系统 |
| `kshell_v2_screen.h` / `shell_screen.h` | SCREEN 前端、屏幕管理器 |
| `textConsole.h`（`include/console/`） | GOP 文本控制台 |

### 其它目录

| 目录 | 内容 |
|------|------|
| `include/debug/` | `kptrace.h`（内核符号表：地址→符号二分；RBP 栈回溯已于 2026-12-06 拆除，现场取证走 `dev_tools/postmortem`）、`wraith_probe.h`（首次爆机取证探针） |
| `include/util/` | `OS_utils.h`（内存/原子/对齐/格式化原语）、`lock.h`（自旋锁与中断 guard，锁纪律见 `Docs/LockDiscipline.md`）——叶子（无跨模块依赖）；等待队列（侵入式 `task_wait_queue`）已上移到 `Scheduler/wait_queue.h`，util 不再依赖 task |
| `include/fs/` | `tmpfs/`（tmpfs.h / tmpfs_pages.h / tmpfs_inode.h / tmpfs_dir.h）、`bdev/`（bdev.h / bdev_nodes.h / swap_header.h） |
| `include/net/` | `net_device.h`、`netdev_bringup.h`、`spdb/`（`spdb_frontend.h` / `spdb_rx.h` / `spdb_rx_slot.h` / `spdb_frame_common.h`） |
| `include/ummu/` | `ummu.h`、`host.h`、`content_tree.h`、`chunk.h`、`process_vm_table.h`、`swap.hpp`、`kswapd.h`、`chunk_account.h`、`interval.h`、`fault.h` 等 |
| `include/user/` | syscall 分发/校验/进程创建/线程终止/用户内存与观测头（`syscall.h`、`uproc.h`、`process_create.h`、`user_mem.h`、`group_terminate.h` 等） |
| `include/vfs/` | VFS 接口头（`vfs.h`、`superblock.h`、`inode.h`、`dentry.h`、`dcache.h`、`file.h`、`fd_table.h`、`private_file.h`、`namespace.h`、`inode_hash.h` 等） |
| `include/console/` | `textConsole.h` GOP 文本控制台 |
| `include/firmware/` | ACPI 表解析（APIC/MCFG/XSDT）、`gSTResloveAPIs.h`、UEFI RT 服务 |
| `include/boot/` | 启动期资产表、boot 配置、执行环境准备、shutdown |
| `include/init/` | init.elf 专用：heap v3、phase ctx、asset registry、kernel_mmu、page_allocator_v2、occupied_property_table、`core_hardwares/`、`Interrupt_system/`、`util/`、`ravenfs/`（`rfs_*` 头）等 |
| `include/initramfs/` | `fs_format_v2.h` initramfs v2 格式（`header.version == 1`；旧 `fs_format.h` 已随 B6 退役） |
| `include/panic/` | panic.elf 专用：`panic_printk.h`（vprintkv2 驱动的变参数面 + 后端 sink 分发）、`panic_backends.h`（内置后端声明：串口 + GOP 屏幕）、`panic_stack.h` / `panic_pmem.h` / `panic_mmu.h` / `panic_dump.h` 等 |
| `include/input/` | `keyboard.h` 输入抽象 |
| `include/kmods/` | 模块元数据、导出符号管理 |
| `include/uutils/` | `json_parsers.h` 等宿主/工具侧解析器 |

> 源目录 `src/utils/` 只保留纯叶子通用工具（`util` / `lock` / `bitmap` / `crc32` / `uuid` / `int128_div` / `kintrin` / 宿主测试 shim）；kshell、日志、控制台、调试、boot.cfg、RTC/CPUID、内存底座等非叶子实现已迁入各自语义帐篷（2026-12-18 设计方拍板）。

---

## 三、linker 布局

### kernel.elf（`kld.ld`）

```
ENTRY(_kernel_Init)
KImgvbase = PAGE_LEVEL_4 (= 0xFFFF800000000000)
KImgphybase = 0x2000000
Koffset = KImgvbase - KImgphybase       // 虚拟-物理偏移
__KImgSize = 128M

内存区域：
  VRAM (rwx): origin = KImgvbase, length = 128M
  init  (rx): origin = 0x4000, length = 1M (AP bootstrap)

段（实测 `readelf -SW`，2026-11-09）：
  .ap_bootstrap_text/.rodata/.data/.stack → init 区域（AP 启动，PA 低地址）
  .panic_trampoline  → tramp 区域（VA == PA == 0x80000，E4/E5 切 CR3 的落点）
  .text              → VRAM  (RX，起始 2M 对齐)
  .data              → VRAM  (RW)
  .rodata            → VRAM  (R，首尾 2M 对齐)
  .bss               → VRAM  (RW，NOBITS，2M 对齐)
  .note              → PT_NOTE（`.note.gnu.build-id`；`*(.note.*)` 抓不到
                       `.note.gnu.property`，ld 自行合并后丢弃，属已知现象）
  .debug_info/.debug_abbrev/.debug_line/.debug_str/.debug_aranges/
  .debug_ranges/.debug_frame/.debug_loc/.debug_addr
                     → 非装载（sh_addr=0，不进任何 PT_LOAD，不占 DRAM）
  .symtab/.strtab/.comment → 非装载
```

CFI 走 `.debug_frame`（`-fno-asynchronous-unwind-tables`），不走 `.eh_frame`：
后者带 SHF_ALLOC，必须挂进 PT_LOAD 才有合法地址，而 init 只搬四个命名段。
kld.ld 的 `/DISCARD/` 显式拒绝 `.init_array`/`.tdata`/`.gcc_except_table` 等
宪法 §3.4 禁止清单对应的段；`.ltext` 故意**不**在 DISCARD 里（clang orphan
陷阱必须暴露，见 §1.2 事故复盘）。

### init.elf（`init_v4.ld`）

```
ENTRY(_init_entry)
INIT_BASE       = 0x200000000000   /* 32 TiB */
INIT_IMAGE_SIZE = 16M
INIT_STACK_SIZE = 512K
INIT_GUARD_SIZE = 4K
INIT_HEAP_SIZE  = 2M
INIT_RING_SIZE  = 2M
INIT_ALIGN      = 4K
```

段布局（低 → 高，5 个独立 PT_LOAD；guard 是地址空洞、不属任何段）：
`.text (r-x) → [4K guard] → .stack (rw-, NOLOAD, 512K) → [4K guard] → .rodata (r--) → .data (rw-) → .bss (rw-, NOLOAD；尾部依次为 .heap 2M + .ringlog 2M)`。
链接期 ASSERT 校验 `INIT_BASE`/4K 对齐/guard 洞精确 4K；`__init_image_size = __init_ringlog_end - ORIGIN(INIT_RAM)`。

> `init.elf` 只认 `init_v4.ld`；旧 `init.ld` / `linker_for_kernel.ld` / `pid_module.ld` 已删除。

### panic.elf（`panic.ld`）

```
ENTRY(_panic_entry)
PANIC_BASE       = 0x400000000000  /* 64 TiB */
PANIC_IMAGE_MAX  = 16M
PANIC_STACK_SIZE = 16K             /* 起始小栈（stage1 环境准备） */
PANIC_GUARD_SIZE = 4K
PANIC_ALIGN      = 4K
```

5 个独立 PT_LOAD：`.text (r-x) → [4K guard] → .stack (rw-, NOLOAD, 16K) → [4K guard] → .rodata (r--) → .data (rw-) → .bss (rw-, NOLOAD)`。
入口 `_panic_entry` 在 `src/panic/entry.asm`：`cld` 起步 → `lgdt`/远跳换 CS → `call panic_stage1`（起始小栈做 IDT/GDT/串口/页框账本/堆/MMU 重建）→ 返回非零则切到 `panic_stack.cpp` 的**运行期大业务栈**（先要 512 KiB，阶梯回退 256/128/64K，上下各 4K not-present 洞）→ `call panic_stage2`（`[[noreturn]]`）。链接选项由 `src/panic/CMakeLists.txt` + `cmake/link-options.cmake` 的 `PANIC_LINK_OPTS` 指向本脚本。

> 三份实际链接脚本索引：`kernel.elf`=`src/kld.ld`、`init.elf`=`src/init/init_v4.ld`、`panic.elf`=`src/panic/panic.ld`。
> 宪法 §1.2 的固定 g++/构建产物纪律只约束 `kernel.elf` / `init.elf`；`panic.elf` 的入口/段布局以 `panic.ld` + `panic/entry.asm` 为准。

---

## 四、外部依赖

| 依赖 | 来源 | 管理方式 |
|------|------|----------|
| gnu-efi | `outsbmodules/gnu-efi` git submodule | ExternalProject 在 `build/kernel/gnu-efi/` 调用上游 make；`init.elf` 经 `gnu_efi_iface` 依赖 `libefi.a`、`libgnuefi.a`，仅用头文件的目标不依赖静态库 |
| ~~tinySTL~~ | `outsbmodules/` | **2026-12-27 核对：当前受跟踪树不存在该目录**（`outsbmodules/` 仅 `gnu-efi`），不再列为依赖/清理项 |
| EDK2（PlayOS bootloader） | `../edk2/PlayOSLoaderPkg` | `build_image.sh` 持共享锁单独请求 `playos_loader`；每次经 `scripts/build_bootloader.sh` 让 EDK2 判断增量 |

已知外部引用（从 CMakeLists.txt 可见）：

- `/usr/include/efi/` —— 某些模块私有头文件路径（遗留，待清理）
- `-lgcc` —— 链接 libgcc

---

## 五、测试约定

测试树分工：宿主单测在 `tests/host/`（`Makefile` 编译，链接**宿主编译器**，不受
内核工具链与 §1.2 的 g++ 约束）；内核态测试在 `src/tests/`（随 kernel.elf 编译）；
运行期脚本统一在 `scripts/kshell/`（顺序 kshell 命令脚本；旧 `.tmt` 驱动已退役）。

```
tests/host/
├── Makefile                      宿主单测构建入口
├── kemalloc/                     kemalloc 用户态单测 / M1 集成测试
├── *.cpp / *.h / *.asm           宿主单测与桩：BCB 压测、init_mem_pipeline、
│                                  printk/ring、vprintkv2、exec_log_slice、
│                                  kshell_v2_framework、kspace_vm_table、abi_layout、
│                                  vfs/tmpfs/bdev/inode、swap phase4–8、kemalloc 等
src/tests/
└── swap_runtime_test.cpp         内核态测试（随 kernel.elf；kshell swaptest/kswapdtest/swapstress）
scripts/kshell/
└── *.txt                         打包进 initramfs 的顺序 kshell 脚本
src/console/assets/               font_packer.py 与 unifont_{plane0,width}.bin（构建资产）
```

构建产物（`build*/` 下）常见：`BCB_test`、`bcb_replay`、`trace_bcb`、`printk_ring_test`、
`ring_bind_test`、`exec_log_slice_test`、`init_printk_test`、`shell_screen_host_test`、
`kspace_vm_table_test`、`test_mem`、`test_set_dump`。

**VFS/tmpfs/mmap（0.2.x）验收入口**：宿主 `make -C tests/host run_abi_layout run_vfs_host
run_tmpfs_host`（`vfs_host_test.cpp` / `tmpfs_host_test.cpp`，含 0.2.2 022 phase1–3
失效顺序/map_count/shared 多 binding）；运行期顺序脚本在 `scripts/kshell/*.txt`
（`vfs_mmap_smoke.txt` / `vfs_smoke.txt` / `vfs_ns_smoke.txt` / `ufaultin.txt` 等，
配 `scripts/run/run-ci.sh` 使用）；旧 `.tmt` 驱动与 `tmpfs_test` 已于 2026-12-19 退役
（见 `scripts/run/run-ci.sh` 头注），不再列 `scripts/kshell/tmpfs/0.2.0/`。
契约/收口与判绿记录见 `Docs/vfs/vfs_0.2.2_tmpfs_mmap.md` §5.4–§5.7。

**0.2.3 内存压力/回收（阶段 8）验收入口**：宿主 `make -C tests/host
run_swap_meta_host run_swap_core_host run_swap_engine_host run_phase4_release_host
run_phase4_swapon_host run_phase5_mem_wiring_host run_phase6_concurrency_host
run_phase7_pressure_host run_phase7_vmstat_host run_phase7_kswapd_host
run_phase8_stress_host`（共 34 个 `run_*` 全绿）；运行期 kshell `swaptest` /
`kswapdtest` / `swapstress` + `swapon /dev/nvme0n1p3` + `kswapd stat` / `vmstat` /
`swapstat` / `swapcheck` / `meminfo` 由 `scripts/run/run-ci.sh --accel tcg|kvm --cmd ...`
驱动（脚本留档 `scripts/kshell/swap_stress_0_2_3.txt`）；碎片化多 interval RAM
gendisk 夹具为默认。逐项验收证据/偏差与延后项见
`Docs/vfs/vfs_stability_ledger_draft.md` §5、`Docs/vfs/vfs_0.2.3_execution_plan_draft.md`
阶段 8 状态、`Docs/MemoryManagement/swap_engine_test_draft.md` 阶段 8 节。

### TCG 拓扑回归（2026-11-04，AP 引导 CR0 事故后新增）

AP 引导段曾用 `CPUID.0B.01.EAX` 直接写 CR0（`kernel_entry.asm` 的 `.ap_start_pe`），
而该值的 **bit0 就是 PE**：偶数 ⇒ AP 写完 CR0 就掉回实模式。QEMU 按 `-smp` 现算这条
位宽量（实测 `cpus=2→1, 4→2, 6→3, 8→3`），所以拓扑决定生死：

| 拓扑 | `0B.01 EAX` | 该 bug 下能否暴露 |
|---|---|---|
| `SMP=4` | 2（偶） | **确定性失败** ⇒ 回归入口 |
| `SMP=6`（默认） | 3（奇） | 被掩盖（PE 侥幸保住） |

真机同理且数值不同（Tiger Lake 4C8T → 4；Meteor Lake 16C/22T → 7），因此
**「在另一台机器上跑通过」不能作为 AP 引导正常的证据**。见
`real_mechain_test/logs/2026-11-04_vmcore_analysis.md` §9.1 的实测表。

---

## 六、clang++ `.ltext` 三重故障完整复盘（2026-10-26，TCG）

**现象**：clang++ 构建的 `kernel.elf` 在 `init_jump_to_kernel` 之后立即 triple fault。

```
clang++ -mcmodel=large
  → 函数被拆进 .ltext（例：wrmsr_func @ 0xffff800000250470）
  → kld.ld 只收 .text / .text.*，.ltext 成 orphan
  → init Phase 3a 的 k_sec_targets 只匹配 ".text"
  → 只映射了 .text section 的 0x200000 字节
  → 0x250470 落在未映射区；跳转后第一次取指 #PF
  → 异常链 0x8 → 0xd → Triple fault
     RIP=CR2=0xffff800000250470, CR3=0x300000
```

**g++ 对照**：`wrmsr_func @ 0xffff800000059fac`，落在 `.text` 区间
（`0xffff800000000000 + 0x200000`）内；同一套 TCG 能进 kernel（`BSP online`），不再 triple fault。

**结论**：问题不在编译器本身，而在「链接脚本把 `.ltext` 当 orphan + init 只按 `.text`
建立映射」这一对假设。恢复 clang++ 必须同时修这两处（见 CONSTITUTION §1.2 第 4 条）。

---

## 七、技术债务明细

> 核对基准：2026-12-27 / `bug-deal` @ `051f3df9` 受跟踪清单；旧项保留编号并在原处标注当前状态。

1. **`-fno-use-cxa-atexit`** — 禁用全局析构，内核不优雅退出，只有 panic。
2. **`PRINT_OUT` 宏** — 控制 kout 输出的条件编译开关，某些模块有、某些模块没有，未统一。
3. **`#include <efi.h>`** — 某些内核模块直接引用 EFI 头，耦合了 init 世界的 ABI。
5. **（2026-12-27 核对）init 头位置** — `src/include/init/` 是 init.elf 唯一头目录（含 `core_hardwares/`、`Interrupt_system/`、`util/`、`ravenfs/`）；`src/include/arch/x86_64/init/` 在当前受跟踪树不存在，旧“两套 init 头”说法作废。
6. **（2026-12-27 核对）`outsbmodules/tinySTL`** — 当前 `outsbmodules/` 仅含 `gnu-efi` submodule，没有 tinySTL 目录，不再列为待移除项。
7. **（2026-12-27 更正）`src/fs/` 现役** — `src/fs/bdev/`、`src/fs/tmpfs/`、`src/fs/rfs_kshell/` 均受跟踪并编入 kernel.elf（见根 `CMakeLists.txt` 的 `src/fs/*` 子目录）；initramfs 格式/查找代码在 `src/include/initramfs/` 与 `src/init/initramfs_lookup.cpp`。旧“`src/fs/` 已消失”说法作废。

---

## 八、错误语言现状（2026-12-19 旧错误体系退役后）

- 旧五层错误树、`src/include/abi/os_error_definitions.h` / `src/os_error_definitions.cpp`
  与 `Docs/ModuleErrorTree.md` 已退役删除；`src/` 不允许再回潮旧错误体系关键字
  （防回潮门禁 `dev_tools/hygiene-check`）。
- 成熟 / 跨模块 / UABI 接口统一返回 `int`（`0` 成功 / 负标准 errno，`<cerrno>` 的
  `E*`）；接口声明处写契约注释（成功值、errno 集合、重试性、失败副作用）。
- 数据/指针接口用 `int rc + 出参`，不用 error pointer。
- 非成熟 bring-up / 内部接口保留 `SRC_LOC()`/`loc_code_t`（`0` 成功、非 `0`
  位置码，调用方只判 `!= 0`），定型后升级为负 errno。
- 统一蓝本与迁移执行记录见 `Docs/error_handling_errno_refactor_draft.md`。
