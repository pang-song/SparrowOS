# offline 观测命令（lspci / nvme / meminfo）设计草案

> **状态**：草案 / 三条观测命令已落地并通过独立复验；`nvme online/offline/shutdown`
> 入口见同批 `ctrl_lifecycle_draft.md`（观测面先行，生命周期命令后落）
> **日期**：2026-11-07
> **动机**：`ctrl_lifecycle_draft.md` 的 offline/shutdown 需要一个“offline 前后可对照”的观测面。

---

## 0. 三条命令各看什么

| 命令 | 观测对象 | 答案 |
|---|---|---|
| `lspci` | ECAM 配置空间 | 设备还在不在、Command.MEM/BM 是否仍开着、BAR 基址/能力（MSI-X、AER）是否变化 |
| `nvme list` / `nvme regs` | 控制器软件状态 + BAR0 头寄存器 | `cc.EN` / `csts.RDY` / `csts.SHST` / `nssd` 与 `ctrl_state_t` 是否一致 |
| `meminfo` | FPA / heap / MMU 三本账 | offline 释放的页、堆内存、页表页是否真的回落 |

不做的：BAR 里设备私有寄存器、MSI-X table 内容（那属于 BAR MMIO，不属于 ECAM；
`lspci` 只给 table BIR/offset，不 deref）。

---

## 1. `lspci` —— ECAM 只读诊断

### 1.1 语法

```text
lspci [-n] [-s <BDF>] [-f raw|parse|both[:<len>]] [-v|-vv|-vvv] [-B]
```

| 参数 | 语义 |
|---|---|
| `-n` | 只打数字 ID（不做 class/vendor 名称映射） |
| `-s` | 过滤：`[seg:]bus:dev.func` / `[seg:]bus:dev` / `[seg:]bus:`；至少一个冒号 |
| `-f raw[:len]` | 原始派：ECAM 十六进制；`len` **十进制**（可写 `0x..`），4..4096、4 对齐、默认 256；`len` 只对 raw/both 生效 |
| `-f parse` | 解析派：256B 快照 → `PCIe/base.h` 结构体逐字段解码 |
| `-f both[:len]` | 先解析、后原始 |
| `-v` | 解析深度 = 头字段（endpoint / bridge 全字段 + Command/Status + BAR） |
| `-vv` | + 标准能力链（PM / MSI / MSI-X / PCIe，全部用 `base.h` 结构） |
| `-vvv` | + PCIe 扩展能力（0x100+）：AER / DSN / ACS / SR-IOV |
| `-B` | BAR 大小探测（**破坏性**，需二次确认） |

约束：

- `-f raw|both`、`-B` 都要求 `-s` 精确到 `bus:dev.func`，并且匹配结果恰好 1 个；
- `-v` 不要求唯一，按过滤结果逐台解析（与 Linux `lspci -v` 一致）；
- 未知参数 / 非法长度 → 打印 usage 并返回，不做任何 ECAM 读。

### 1.2 两条“派”的实现差异

- **raw**：不建缓冲，按 dword 流式读 + 流式打印，4096B 也不占栈；
- **parse**：`pcie_cfg::snapshot()` 用 **32 位 MMIO** 读满 256B 到栈缓冲，
  再对缓冲做结构体 cast。这样同时满足两个约束：
  1. ECAM 实现只保证 32 位访问（`e1000e_controller.cpp` 已有踩坑注释）；
  2. 解析派可以复用 `base.h` 的位域语义，而不是在命令里重新手写位偏移。

### 1.3 `base.h` 布局审计（本批前置修正）

| 结构体 | 修正 |
|---|---|
| `pci_header_pci_bridge_t` | `uint32_t revision_id:8` → `uint8_t revision_id`，不再依赖 packed 压位域 |
| `pci_pm_cap_t` | PMCSR 位域原为 24 位（溢出成 4B）→ 重排为 16 位；补 `pmcsr_bse/data`，`sizeof==8` |
| `pci_express_cap_t` | `dev_cap` 位域基类型 `uint16_t` → `uint32_t`（32 位寄存器），补偏移断言 |
| `pci_msi_32/64_cap_t` | `data_up16` → `reserved_pad` / `address_low/high` 明确语义；补 mask/pending 偏移断言 |

所有结构体补 `sizeof` / `offsetof` 静态断言。这是纯重构：`PCIe.cpp` 现有打印行为
不变，只是“读取偏移”从此受编译期保护。

### 1.4 `-B` 的边界

- 先读 Command(0x04)，清 `MemorySpace/IoSpace` 解码；
- 对每个 BAR 写全 1 → 读掩码 → **立即**写回原值；64 位 BAR 连高 dword 一起探测；
- 探测结束恢复 Command；
- 输出标注“masks, not mappings”；
- 只在 `confirm_subcommand("lspci -B")` 通过后执行；命令本身仍注册为 SAFE。

---

## 2. `nvme` —— 控制器状态与 BAR0 头寄存器

```text
nvme list
nvme regs [idx]
nvme regs [idx] raw <off_dword> <count>
```

- `list`：BDF、`ctrl_state_t`、`sq/cq` 数、`ns` 数、BAR0 pa/va、Identify 的
  vid:did/cntlid/model/serial、每个 gendisk 的名字与容量；
- `regs`：解码 CAP / VS / INTMS / INTMC / CC / CSTS / AQA / ASQ / ACQ /
  CMBLOC / CMBSZ / NSSD / CRTO，并打印软件侧队列计数与 shutdown 预算；
- `regs raw`：`off_dword < 1024`、`count <= 256` 的原始 dword 扫描。

护栏：

- `head_regs == nullptr` 或 `bar_intervals[0].vpn == 0` → 拒绝读，不踩已解除映射的 VA
  （为草案 §8 第 9 项“offline 释放 BAR 映射”预留）；
- `OFFLINING / SHUTTING_DOWN` 允许读，但先打印软件状态并提示瞬态；
- 只读，无任何写寄存器入口。

需要的 accessor（2026-11-07 设计方批准）：`get_identity / get_head_regs /
get_bar_interval / get_sq_count / get_cq_count`。

---

## 3. `meminfo` —— FPA / heap / MMU

```text
meminfo [-v]
```

| 段 | 内容 |
|---|---|
| FPA | `get_total_budget_bytes()`、`get_free_bytes()`、used 与占比、`get_fpa_stats_all()` |
| HEAP | `kpoolmemmgr_t::get_usage()`：在线堆数/容量、used/total、alloc/free/fail/oom |
| MMU | `gKernelSpace->get_occupyied_size()`、VM 区间数/跨度/物理映射字节、`pgtable_page_live_count()` |
| `-v` | 逐 BCB `free_bytes()`、逐堆明细 |

统计口径（输出之外的约定）：

1. **先采样、后打印**。`exec_log_slice::print` 每条一次 `operator new`，边打边采
   等于把观测工具自身噪音算进结果；
2. FPA `free` 是无锁扫描，多核运行中只作趋势参考（输出带 `~`）；
3. 堆 `used` 是无锁快照（`hcb_lock` 不参与），同理；
4. 页表页计数只覆盖 kernel.elf 侧 `pgtable_page_alloc` 之后，init.elf 建的早期页表
   不在内，输出注明 `since kernel.elf`。

新增接口（设计方批准）：`kpoolmemmgr_t::get_usage / get_usage_detail`、
`pgtable_page_live_count()`。

---

## 4. 文件索引

| 层 | 文件 |
|---|---|
| ECAM 访问器 | `src/include/arch/x86_64/PCIe/pcie_config.h`、`.../PCIe/pcie_config.cpp` |
| `lspci` | `src/arch/x86_64/core_hardwares/PCIe/pcie_kshell_commands.cpp` |
| `nvme` | `src/arch/x86_64/core_hardwares/NVMe/nvme_kshell_commands.cpp` |
| accessors | `src/include/arch/x86_64/core_hardwares/NVMe/NVMe_surface.h` |
| `meminfo` | `src/memory/mem_kshell_commands.cpp` |
| 堆快照 | `src/include/memory/kpoolmemmgr.h`、`src/memory/kpoolmemmgr.cpp` |
| 页表页计数 | `src/include/memory/pgtable_page.h`、`src/memory/out_surfaces.cpp` |
| 注册/帮助 | `src/kshell_v2/kshell_v2.cpp`、`src/kshell_v2/kshell_v2_help_texts.cpp` |

---

## 5. 验证清单

1. `make kernel_resources` 零错误（g++，产物落源码根）；
2. TCG 冒烟：`##KSH_READY##` / `kshell>` 出现，无 PANIC；
3. CI 魔法断点命令清单：

   ```text
   help
   lspci
   lspci -s 00:06.0 -f parse -vv
   lspci -s 00:06.0 -f both:4096
   lspci -s 00:06.0 -f raw:64
   lspci -s 99:99.9                 # 应无匹配、不崩
   lspci -s 00:06.0 -vvv            # 应出现 AER / DSN 等扩展能力（若设备提供）
   nvme list
   nvme regs 0
   nvme regs 0 raw 0 8
   nvme regs 99                     # 应报越界
   meminfo
   meminfo -v
   ```

4. QEMU 期望：4 块 NVMe 可见；`nvme regs 0` 的 `CC.EN=1 / CSTS.RDY=1 / CAP.MQES>0`；
   `meminfo` 三项数字自洽、ratio 在 0..100%。

---

## 6. 未决项

- `lspci -t` 拓扑树：未实现；
- MSI-X table / PBA 内容：故意不 deref BAR；
- PCIe 扩展能力只解码 AER/DSN/ACS/SR-IOV，其余打头 + `raw[+4]`；
- `meminfo` 不做“前后 diff”，对照由人/CI 逐行比对；
- offline 真正 unmap BAR 后，`nvme regs` 会按 `bar_intervals[0].vpn==0` 拒绝读，
  届时若要观测关机后的硬件状态，应改用 `lspci -f parse`（ECAM 不依赖 BAR 映射）。
