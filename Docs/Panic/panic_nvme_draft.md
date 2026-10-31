# panic.elf 的 NVMe（平台接入）设计草案

> 状态：draft — 2026-11-01 落地；TCG + KVM（panic.mvp=1）均已把盘起来。
> 尚未过冷却，不升 spec。
> 代码：`src/panic/panic_nvme.cpp` / `src/include/panic/panic_nvme.h`；
> 共用件：`src/init/core_hardwares/nvme_controller.cpp`（驱动本体）、
> `nvme_pci_scan.cpp`（ACPI/PCIe 找盘）、`src/include/abi/panic_v2.h`（bbs v8）。

---

## 1. 目标与边界

panic.elf 需要一条**落盘**信道（全量 DRAM dump）。这次只做"把盘拿起来"：

- ✅ 平台面：`nvme::platform` + `nvme::scan_platform` 的 panic 实现
- ✅ 找盘：DMAR 关闭 → MCFG → ECAM → class=01/08 → BAR0（与 init 同一份）
- ✅ 一台控制器 bring-up（READY + ≥1 namespace）
- ❌ 还没做：选哪台盘/哪个 namespace、dump 落点、写路径

边界原则沿用时间源那条：**能复用的一律复用，能降级的绝不 halt**。

---

## 2. 复用矩阵（一行代码都不抄第二份）

| 层 | 文件 | init | panic |
|---|---|---|---|
| NVMe 寄存器/命令/状态 | `NVMe/base.h`、`Identify_structues.h` | ✅ | ✅ |
| 同步驱动（无中断/无锁/2 条目队列） | `nvme_controller.cpp` / `nvme_io.cpp` / `nvme_prp.cpp` | ✅ | ✅ |
| ACPI/PCIe 找盘 + BAR0 探测 + DMAR 关闭 | `nvme_pci_scan.cpp` | ✅ | ✅ |
| CMOS 只读 | `utils/cmos_rtc.cpp` | ✅ | ✅ |
| 页表/分区 | `init/kernel_mmu.cpp` | ✅ | ✅ |

各自只绑平台：

| 平台回调 | init.elf | panic.elf |
|---|---|---|
| `dma_alloc` | `page_allocator_v2::free_ram_explore` + `PHYACC_VA` | `panic_pmem_alloc` + bbs 物理访问窗 |
| `dma_free` | `pages_set(free)` | **空**（终态，只打日志不回收） |
| `map_mmio` / `map_region` | P1 分区 `vbase_alloc_map`（UC） | `panic_mmu_map_mmio`（运行期分区 UC） |
| `now_us` / `delay_us` | HPET `now_ts_us`（假时钟兜底） | `panic_time_now_us` / `panic_time_spin_us` |
| `ram_va`（ACPI 表） | `PHYACC_VA` | `vbase + pa`，先用纯物理视图验段 |
| `log` | `init_printk` | `panic_log::printk`（vprintkv2） |

`ram_va` 的那道校验值得单独记：ACPI 表是 RAM，落在 `[0, dram_top)` 里，
但 `dram_top` 以下有大量 MMIO 空洞（ECAM/APIC/FB），物理窗并**不**覆盖它们。
拿一个空洞里的 PA 去解引用 = panic-in-panic。所以 panic 侧先用 bbs 页尾的
纯物理视图（全部 RAM 段）判定"这个 PA 真的是 RAM"，不满足就当"表不存在"降级。

---

## 3. bbs v8：只加一个字段 `xsdt_pa`

```c
phyaddr_t xsdt_pa;   // init Phase 1a 的 g_init_xsdt_pbase；0 = 没有 ACPI 2.0
```

为什么交"表根"而不是交"解出来的设备"（两条路的取舍）：

| 方案 | 内容 | 代价 | 判断 |
|---|---|---|---|
| **A（采用）** | 交 `xsdt_pa`，panic 自己走 MCFG/DMAR | panic 侧多一份 ACPI 走表代码（已平台中立，与 init 共用） | ✅ |
| B | init 在 Phase 4 枚举 PCIe，交 `{ecam_pa,bus/dev/fn,bar0_pa,bytes}` | Phase 4 每次 boot 都要扫总线 + 做破坏性 BAR 探测（临时写全 1），panic 交接路径变重 | ❌ |

选 A 的理由：
1. init 现在**只有** `leave_with_log` 才扫 PCIe；Phase 4 扫总线属于"为了交接
   而在热路径上多干一份脏活"，失败面反而更大；
2. 走表代码已经是共用 TU（§2），交接表根不会产生"两边解出来的盘不一样"；
3. 字段只有一个 8 字节，既有偏移一个没动；`PANIC_BBS_VERSION` 7 → 8。

若将来设计方改主意走 B：panic 侧只需把 `probe()` 里的
`dmar_disable + scan_pcie_nvme` 换成"读 bbs 里的设备表"，平台层不用动。

---

## 4. 时序（main.cpp）

```
panic_idt → bbs 自指 → 串口/后端 → panic_pmem → panic_heap
        → panic_mmu_rebuild（P4 + 运行期分区）
        → panic_time_init（RTC/TSC/HPET，只读）
        → ★ panic_nvme::probe（DMAR → 找盘 → 一台控制器）
        → 屏幕后端 → 遗言 → halt
```

前置条件两条，缺一不可：

- **运行期分区可用**：BAR0/ECAM/DMAR 寄存器全是 MMIO，物理窗只铺 RAM，
  必须经 `panic_mmu_map_mmio`（UC）。
- **微秒时基可用**：控制器复位/CSTS 轮询/命令超时全靠 `now_us`；时间源
  全挂时 `now_us` 退化成"每次 +1000"的假时钟，只保证超时能触发。

---

## 5. 控制器对象与内存

- `nvme::controller` 用 `new` 从 **16 MiB panic 堆**取（不能放栈：panic 栈
  只有 16 KiB；也不能放全局：全局 C++ 构造在本项目是禁止项）。
- 平台对象（`panic_platform`）放静态存储 + placement new：它有两个 vptr
  （`nvme::platform` / `nvme::scan_platform`），同样不能静态构造。
- DMA（SQ/CQ、Identify scratch、PRP list 页）全部走 `panic_pmem_alloc`，
  mark = `panic_property`，CPU 侧经物理窗清零后交给驱动。
- **不回收页**：`dma_free` 只打一行 debug。panic 是终态，回收只会多一处
  可能翻车的地方（改 mem_map）而没有下一个使用者。

---

## 6. 验收

### 6.1 TCG（panic.mvp=1，`/tmp/opencode/tcg/pnvme_mvp1.serial`）

```
panic_time: clock=hpet anchor_ns=1793458194000000000 ...
nvme: DMAR unit 0: regs=0xfed90000 size=0x1000 TE/IRE/QIE cleared
nvme: NVMe 0:2.0: id=1b36:0010 cmd=0x0007 BAR0 pa=0xc00000c000 bytes=0x4000 ...
nvme: NVMe 0:5.0: ... BAR0 pa=0xc000008000 ...
nvme: NVMe 0:6.0: ... BAR0 pa=0xc000004000 ...
nvme: nvme0 ready — model='QEMU NVMe Ctrl' fw='11.1.2' sn='beefdead'
nvme: nvme0n1: ns=1 bs=512 blocks=2097152 bytes=1073741824 mps=4096 max_io=524288
panic_nvme: ready bar0=0xc00000c000 devices=3 dmar_off=1
```

### 6.2 KVM（panic.mvp=1，`/tmp/opencode/tcg/kvm_pnvme_mvp1.serial`）

同上，唯一差别是 BAR0 落在高窗口：`pa=0x38000000c000`（> 4 GiB，验证了
64-bit BAR 合成与"低 dword 为 0 不算未分配"的判据）。

### 6.3 回归

- TCG 普通启动（panic.mvp=0）2/2 `RESULT=KSHELL`；
- KVM 普通启动 1/1 到达 `##KSH_READY##`；
- 两轮 panic.mvp=1 全篇无 `PANIC-IN-PANIC` / `#PF` / `#GP`。

---

## 7. 与 init.elf 找盘的差异（有意为之）

| 项 | init.elf | panic.elf |
|---|---|---|
| 盘数 | 全部初始化（找任何一颗带 RavenFS 的盘） | 第一台 READY 且 ≥1 namespace 就停手（dump 只要一个） |
| namespace | 逐台读首块，按 volume UUID 匹配 RavenFS | 取该控制器第一个 namespace（选盘策略待拍板，见 §8） |
| 控制器对象 | `new`（P1 堆/分配器） | `new`（16 MiB panic 堆） |
| 失败 | 找盘失败即返错，由 leave_with_log 决定降级 | 只打日志返回 false，遗言/屏幕照旧 |

---

## 8. 待拍板 / 待做

| 项 | 现状 | 说明 |
|---|---|---|
| **选哪台盘 / 哪个 namespace** | 取第一台盘的首个 namespace（TCG 下是 `nvme0n1`，bs=512，**不是** RavenFS 盘） | dump 应落到 RavenFS 盘（`nvme2n1`，bs=4096，uuid 命中）还是"任意可用盘尾部"？决定后可能改为"按 UUID 匹配 / 按块大小 / 按 bbs 交接的 volume uuid" |
| **dump 落点** | 未定义 | 命名空间尾部固定预留 vs RavenFS 占位文件 truncate + extent 表交接（见 `ravenfs/spdb_roadmap.md`） |
| **DMAR 策略** | panic 自己关（与 init `leave_with_log` 同一份实现） | 若设计方要求"init 早期无条件关 + bbs 交接 `dmar_disabled`"，改 `probe()` 一行 |
| 控制器被重置的副作用 | panic 会 `CC.EN=0→1` 重置控制器 | kernel 正在使用该盘时，重置是不可逆的；panic 是终态，暂按可接受处理。若将来有"panic 后恢复执行"的需求，得改成"不清队列的接管式"路径 |
| 写路径 | 未做 | `blk::device::write` 已可用（同一份驱动），dump 用即可；PRP staging 用 `dma_alloc` 现取 |
| 32-bit / 多队列机型 | 未验 | 驱动只用 qid=1 一对队列，Admin 队列 2 条目，理论上兼容 |
