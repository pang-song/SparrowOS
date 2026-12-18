# 0.1.0 FPU 解禁 — 路线图（草案）

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 草案 — 2026-12-09。**PM 规划，不是契约。** 未过三关（编译 / 测试 / 冷却）。
> 上位文档：`fpu_xstate_storage_draft.md`（选型与七项拍板）。
> 本文只回答：**0.1.0 怎么拆、谁做、按什么顺序、拿什么判绿。**

---

## 0. 目标与边界

### 0.1.0 三个目标（设计方口径）

| # | 目标 | 判据 |
|---|---|---|
| G1 | **FPU 解禁**：内核按 `fpu_xstate_storage_draft.md` 落地 | `XCR0` 剪枝、模板、懒分配、`XSAVES/XRSTOR`、`#NM`/`#MF` 斩杀、内核无向量指令 |
| G2 | **三组环境验证**：TCG / PSLaptop(KVM, `-cpu host`) / LpVice(裸机 + SPDB) | 每组都跑通「首次 `#NM` 分配」与「FPU 错误斩杀」；启动横幅能看出 `XCR0`/保存方式 |
| G3 | **userland 0.1 世代**：新目录 + 新 flags + FPU 测试程序 | `SPARROW_USERLAND_GENS=0.0;0.1` 可独立构建；0.0 不回归 |

### 明确不做（留给 0.1.1 / 0.2）

- TLS 完整链路（`arch_prctl`、FS/GS 选择子 DPL3、初始栈 auxv）——0.1.0 不碰；
- `write(1)` / `exit_group(231)` / libc syscall 面——0.1.0 只验证 FPU，测试程序仍用 `exit(60)`；
- CET / UINTR / PT / PKRU / MPX / AMX / XFD；
- 多用户线程并发、per-task `XCR0`、S3.5 二次拷贝；
- 实机安装流程改造（沿用 `real_mechain_test` 的机器 profile 管线）。

> 这样切的原因：G1 的内在依赖是「boot 模板 → 每任务存储 → 切换 → 异常」，
> 任何 TLS/libc 改动都会把失败面混进来。0.1.0 只证明 **FPU 这一条纵切面**。

---

## 1. 工作包（WP）与依赖

```
WP1 boot 探测/模板 (G1 地基)
 ├─> WP2 每任务 xstate 存储（slab / 生命周期）
 │    └─> WP3 切换路径（TS / XSAVES / XRSTOR）
 └─> WP4 #NM / #MF 入口与斩杀
WP5 userland 0.1 世代 + 测试程序        （与 WP1-4 并行）
WP6 CI 门禁 + 脚本/initramfs 接线       （WP5 定名后即可并行）
WP7 三组环境验证 + 实机报告             （依赖 WP1-6）
```

| WP | 内容 | 主要文件 | 依赖 | 判绿 |
|---|---|---|---|---|
| **WP1** | `g_fpu` 全局模板、CPUID 探测、`XSETBV`、模板生成、自检横幅、AP 加载与断言、修 `cr4.avx` 误读 | 新 `fpu_xstate.{h,cpp}`；`kinit.cpp`；`APs_bringup.cpp` / `local_processor_manage.cpp`；`bsp_identity.cpp`；x86_arch CMakeLists | — | 编译过；TCG/KVM 起机；横幅与 AP 断言正确 |
| **WP2** | 64 B 对齐 size-class slab（576/832/2432）、懒分配、模板重灌、退出清零回收 | 新 `fpu_area.cpp`（可与 WP1 同文件）；`process_teardown.cpp` | WP1 | 分配/释放计数可观测；退出后无泄漏 |
| **WP3** | `switch_in/out`：`TS` 三态、`XSAVES`（无则 `XSAVEOPT/XSAVE`）、`XRSTOR`；接进调度交接点 | `per_processor_scheduler.cpp`；`kthread_interfaces.cpp`；`yield.asm`（如需） | WP1+WP2 | FPU 程序跨 `nanosleep` 状态不丢 |
| **WP4** | `#NM`(7)/`#MF`(16) IDT 入口；ring3 懒分配+`XRSTOR`+清 `TS`；ring0 panic；`#MF` ring3 斩杀；`excstats` | `Sysdef_exception_entries.asm`；`x86_vecs_deliver_mgr.cpp`；`exceptions_handler.cpp`；`fixed_interrupt_vectors.h` 已有枚举 | WP1（分配接口） | 首次 FPU 指令触发一次 `#NM` 后正常；`#MF` 走 vec16 斩杀 |
| **WP5** | `userland/0.1/`：CMake + flags（去 `-mgeneral-regs-only`，加 `-mavx2`）、测试程序 | `userland/0.1/**` | — | 独立构建；`check_elf.sh` 过；0.0 不受影响 |
| **WP6** | 内核无向量指令门禁；kshell 脚本；initramfs 配置 | `dev_tools/**` 或 `scripts/**`；`scripts/kshell/fpu_0_1_0_*.txt`；`configs/initramfs_config.json` | WP5 定名 | 门禁在本机 `kernel.elf` 上为零命中；脚本可跑 |
| **WP7** | TCG / KVM / LpVice 三组结果归档 | `real_mechain_test/data/`、`docs/` | 全部 | 三组判据见 §4 |

**提交纪律**：WP 之间分笔提交，每笔可编译；WP2+WP3 可以合成一笔（同一主题「切换」），
但 WP1、WP4 必须独立成笔（boot 能力 vs 异常入口，revert 语义不同）。

---

## 2. 关键接口契约（先定，避免并行打架）

### 2.1 全局模板（`src/include/arch/x86_64/core_hardwares/fpu_xstate.h`）

```c
namespace fpu {
enum class save_kind : uint32_t { XSAVE = 0, XSAVEOPT = 1, XSAVES = 2 };

struct global_t {
    uint64_t xcr0;          // 剪枝后的有效位（P2=0x7 / P3=0xE7）
    uint32_t area_size;     // 每任务区容量：XSAVES=cmp_size，否则 std_size
    uint32_t std_size;      // CPUID.0D.0:EBX
    uint32_t cmp_size;      // 按剪枝掩码累加
    uint32_t save_kind;     // enum save_kind
    uint8_t  ready;         // BSP 发布标志（release）
    uint8_t* template_area; // 64 B 对齐，area_size 字节
};

extern global_t g_fpu;                 // kernel .bss，BSP 唯一写者

void boot_probe_bsp();                 // kinit，AP bring-up 之前
void boot_load_ap();                   // AP C 入口：XSETBV + 断言
void area_flush_to_template(void*);    // 重灌（无 FPU 语义，纯 memcpy）
bool area_is_used(const task* t);      // uctx && xsave_area
}
```

- **模板生成必须用与热路径同一族指令**：有 `XSAVES` 用 `XSAVES`，否则用 `XSAVE`
  （`XSAVEOPT` 写模板没有意义，它依赖 modified 状态）。这样模板布局与
  `area_size` 的容量假设一致，不会出现「标准格式 2688 B 写进 2432 B 区」。
- `area_size = (save_kind == XSAVES) ? cmp_size : std_size`。
- 模板生成前 `CR0.TS=0`，生成后立刻 `CR0.TS=1`（boot 单线程）。

### 2.2 每任务区

- `u_ctx_t` 不新增字段（`fs_base/xsave_area/xsave_size` 已就位）。
- 分配只发生在 `#NM`；`xsave_area == nullptr` 是「从未用过」的唯一判据。
- 退出路径在 `process_teardown.cpp` 的 `delete t->uctx` **之前**：
  `__builtin_memset(xsave_area, 0, xsave_size)` → 回 slab → 置空。
- 重灌用 `memcpy(template, area, area_size)`，不用 `__builtin_memset` 代替。

### 2.3 切换（唯一语义）

```
switch_out(t):
    if (t->uctx && t->uctx->xsave_area && CR0.TS == 0) XSAVES(t->uctx->xsave_area)
    CR0.TS = 1

switch_in(t):
    if (t->uctx && t->uctx->xsave_area) { XRSTOR(...); CR0.TS = 0 }
    else CR0.TS = 1
```

- 只在这两个函数里动 `TS`；其他任何地方不得写 `CR0.TS`（boot 模板生成除外）。
- `#NM` ring3 路径：有区 → `XRSTOR`；无区 → 分配 + 模板 `memcpy` → `XRSTOR`；
  `TS=0`；返回后 iret 重试原指令。
- `#NM` ring0 → `panic_v2("kernel_context cause #NM")`。
- `#MF` ring3 → `user_fault_kill("MF-user", 16, ...)`；ring0 → panic。

---

## 3. 测试程序（userland/0.1）

| 程序 | 行为 | 期望 |
|---|---|---|
| `ufpu_nm` | 首次执行 SSE/AVX2（触发 `#NM`）→ 计算 → `nanosleep` 数轮 → 校验 xmm/ymm 累加器；检查初始 `MXCSR=0x1F80`、x87 CW=`0x037F` | `exit(7)`；串口出现**一次**懒分配日志，之后无 `#NM` |
| `ufpu_mf` | 清 x87 CW 的 IM/ZM 后 `1.0 / 0.0` → `#MF` | `kind=fault vec=16(MF)`，进程被杀，无 PANIC |
| `ufpu_xm` | `ldmxcsr` 清 IM/ZM 后 SSE `0/0` → `#XM` | `kind=fault vec=19(XM)`，进程被杀，无 PANIC |

> 屏蔽位已按实测修正：`0.0/0.0` 触发的是 IE（invalid），`1.0/0.0` 触发的是
> ZE（divide-by-zero）；只清一个位不会产生异常。两个程序都先做一次正常 SSE
> 热身，把「懒分配」与「异常斩杀」两个现场分开。

> `ufpu_nm` 的 `nanosleep` 是**故意**的：它是 0.1.0 里唯一能强制任务切出
> （可能换核）的合法路径，用来验证「切出保存、切入恢复、迁移不串味」。
> 多用户线程交错与跨进程隔离不在 0.1.0（无第二个用户任务），在报告里写明。

### flags（`userland/0.1/CMakeLists.txt`）

```
-std=c++23 -ffreestanding -nostdlib -static
-fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit
-fno-stack-protector -fno-PIC
-mavx2 -mno-avx512f          # AVX2 是项目硬地板；AVX-512 不静态编译
-fno-asynchronous-unwind-tables -fno-unwind-tables
-Wall -Wextra
```

- **去掉 `-mgeneral-regs-only`**（这是 0.0 世代禁 FPU 的那一条）。
- 不链 libc；runtime 复用 `userland/0.0/runtime/runtime.cpp` 与头文件（ABI 层共享，
  0.0 代码不改）。若要更干净，等 0.2 再抽 `userland/common/`。

---

## 4. 验证矩阵与判绿锚点

| 组 | 载体 | 实测 `XCR0` | 保存方式 | 判据 |
|---|---|---|---|---|
| T1 | QEMU/TCG `-cpu max` | `0x7`（P2） | `XSAVEOPT`（TCG 无 XSAVES） | `ufpu_nm` exit=7 + `lazy allocs 0→1`；**mf/xm 不判绿**（见下） |
| T2 | PSLaptop KVM `-cpu host` | `0x7`（host 透传的实际值） | `XSAVES`（KVM 报 XSAVES，即使 XCR0 只有 AVX） | nm exit=7；**mf vec16**；**xm vec19** |
| T3 | LpVice 裸机 + SPDB | **`0xE7`（P3）** | **`XSAVES`** | 同 T2；8 核实测一致；数据见 `real_mechain_test/data/fpu_0_1_0_lpvice_20261209.md` |

> **TCG 不投递 x87/SIMD 异常（2026-12-09 实测）**：同一份 `ufpu_mf`/`ufpu_xm`
> 在 TCG 下分别 exit=99/98（异常被忽略），在 KVM 下正确得到 vec16/vec19。
> 所以 TCG 组只判 `#NM` 懒分配与 xstate 保存/恢复；**错误斩杀路径的判绿
> 必须落在 KVM 与裸机上**。这不是内核分支差异，是 TCG 模拟的放水，写进
> `real_mechain_test` 的实测记录。
>
> **KVM 抓到的真实 bug**：`XRSTOR` 自身受 `CR0.TS` 约束。`nm_restore` /
> `switch_in` 原顺序是先 `XRSTOR` 再清 TS，KVM 上首次 FPU 直接 ring0
> `#NM`（RIP 落在 `xrstor`），TCG 不报。已改为先清 TS 再 `XRSTOR`。

**启动横幅（机器可读，`log.uart=1` 时才进串口）**：

```
[fpu] xcr0=0x7 area=832 std=832 cmp=832 save=XSAVEOPT xstate=on
[fpu] ap cpu=1 xcr0 ok
```

> **取证件必须用 kshell `fpu`，不能只靠启动横幅**：`var/boot.cfg` 默认
> `log.uart=0`，TCG 实测串口从 `boot.cfg: unpack` 直接跳到 `##KSH_READY##`，
> 内核启动期 `init_printk` 一行都看不到。`fpu` 命令走 kshell 输出（串口 /
> SPDB 都可见），并带每核 `XGETBV` 快照，是三组环境的统一锚点。

```
[fpu] xcr0=0x7 area=832 std=832 cmp=832 save=XSAVEOPT
[fpu] cpu=0 xgetbv=0x7 ok=1
[fpu] cpu=1 xgetbv=0x7 ok=1
[fpu] ts=0
```

判据里的 `xcr0/area/save` 以这条命令为准；`ts` 在 kshell 上下文应为 1
（内核绊线），用户态运行期间才会是 0。

**必须同时满足**：

1. 横幅的 `xcr0` 与设计档一致，`save=` 与硬件能力一致（TCG 必须是 `XSAVEOPT`）；
2. `ufpu_nm` 首次使用前 TS=1；uexec 前后各跑一次 `fpu`，`lazy allocs`
   必须恰好 `0→1`、`live` 回到 0、`bytes` 等于 `area_size`；
   （异常上下文的 `pr_*` 只进全局环、不进 kshell 的 `exec_log_slice`，
   所以不能靠日志行判绿。）
3. `ufpu_mf` → `vec=16(MF)`；`ufpu_xm` → `vec=19(XM)`；均 `kind=fault`，无 PANIC；
   **TCG 不投递这两类异常，只在 KVM / 裸机判**；
4. `kernel.elf` 反汇编 `xmm/ymm/zmm/k` 命中数 = 0（放行 boot 模板的
   `fninit/ldmxcsr/xsave(s)` 指令本身，它们不带向量寄存器操作数）；
5. 三组都 **无 PANIC**，且 TCG/KVM 的 `run-script.sh` 末行 `RESULT=OK`。

**实机数据归属**：机器事实、原始串口、实测 cycle 全部进 `real_mechain_test`；
kernel 仓只放机制与判据（宪法 §7.8）。

### 4.1 实施状态（2026-12-09）

| 阶段 | commit | 状态 |
|---|---|---|
| WP1 boot 地基 + `fpu` 命令 | `1ec22c3` | ✅ TCG 4 核 `0x7/832/XSAVEOPT/ok=1` |
| WP5 userland 0.1 + 三个程序 | `d6a77d5` | ✅ 独立构建、check_elf 全过 |
| WP2+3+4 分配/切换/#NM/#MF | `386aca5` | ✅ TCG nm；KVM nm/mf/xm |
| ufpu_mf 的 x87 助记符修正 | `d88704c` | ✅ KVM vec16 |
| WP6 门禁/脚本/默认世代 | `fc8b9f9` | ✅ 门禁 0 命中 |
| WP7 三组验证 | 本文 + `e60ec25`（test 仓） | ✅ TCG / KVM / LpVice |

**已跑矩阵**：

| 组 | nm | mf | xm | 0.0 回归 |
|---|---|---|---|---|
| TCG | exit=7，lazy 1 | exit=99（TCG 不投递） | exit=98（TCG 不投递） | smoke OK |
| KVM(host) | exit=7，lazy 1 | vec=16(MF) | vec=19(XM) | umem exit=7；负例 vec14 |
| LpVice | exit=7，lazy 1（2432 B） | **vec=16(MF)** | **vec=19(XM)** | 8 核 `XGETBV=0xE7` |

**附加压力测试**：`userland/0.1/apps/ufpu_stress`（LpVice P3 专用，
BSS 内 256³ fp64、TSC 自校准 10 秒、退出码 = rounds）已落地；它把
20ms 时钟抢占与 XSAVES/XRSTOR 的完整 ZMM 状态串成一条压力链。
Linux 基线 vs SparrowOS 的 rounds/GFLOPS/切换次数对比见 test 仓
`data/fpu_stress_{linux,sparrowos}_lpvice_20261209.md`（机器数据不复制到本仓）。

**测试链路的两个坑（已写进提交信息）**：

1. `build_image.sh` 默认优先 `var/initramfs_config.json`（本机覆盖）。
   CI/验收必须显式传
   `--initramfs-config "$PWD/configs/initramfs_config.json"`，否则新脚本
   和 0.1 程序不进镜像，SCRIPT 前端会停在 `##KSH_READY##` 后等不到脚本。
2. `run-script.sh` 的 `INIT_ELF` 默认取 `out/human/init.elf`；必须同时传
   `INIT_ELF=<out-dir>/init.elf`，否则页表/内核修复不会进被测镜像。

**测试副产品（已修，`ab21acd`）**：连续 `uexec` 任意用户程序时
`fpa_pages` 每轮稳定 -3，`meminfo page-table pages live` 6 轮 +18。
`umem`（0.0、不用 FPU）同样复现 ⇒ 不是 FPU 路径。根因是
`disable_low_half_vm_interval` 按 interval 增量清、不保证级联释放上层
PDPT/PD/PT，而 `~AddressSpace` 只放 PML4。已在析构里补低半 DFS
（高半共享表、1GB/2MB 叶子不碰）。KVM 6× umem + 6× ufpu_nm 验证：
首轮 -640（进程首次资源），之后每轮 delta=0，page-table live 稳定 17。

---

## 5. 风险清单（开工前写死，别边写边发现）

| # | 风险 | 处置 |
|---|---|---|
| R1 | 模板用 `XSAVE` 标准格式写进压缩尺寸区 → 溢出 | §2.1：同族指令生成；`area_size` 按保存方式取 |
| R2 | `XSAVES` 与 `XRSTOR` 混用布局 | SDM Vol 1 §13.4.3：`XRSTOR` 依 `XCOMP_BV[63]` 自动识别压缩格式；实测确认 |
| R3 | 调度交接点重复保存/恢复（publish + 直接落地两条路径） | WP3 只在一个抽象层调用；`sched_commit_publish` 的 `need_publish` 与直接路径都要覆盖，代码里加断言 |
| R4 | `#NM` 处理中再次触发 `#NM`（handler 自己碰 FPU） | handler 全是 GPR 代码；`-mgeneral-regs-only` 兜底 |
| R5 | AP 读到未发布的模板（读到 0） | `release/acquire`；AP 断言 `xcr0 != 0` |
| R6 | 用户态首次 FPU 在 `#NM` 里分配失败 | 返回 `-ENOMEM` 无法从 `#NM` 回；0.1.0 直接 `user_fault_kill` 并在日志记原因 |
| R7 | `run-script.sh` 只传 `INITRAMFS` 用了旧 `init.elf` | 三组都同时传 `INITRAMFS` + `INIT_ELF`（已踩过） |
| R8 | TCG 没有 `XSAVES`，误以为代码路径一样 | 保存方式在 boot 选一次、存标志；横幅强制打印 |
| R9 | KVM `-cpu host` 的 `XCR0` 与 TCG 不同，测试程序假设写死 | 测试程序只假设 AVX2 可用；面积/指令由内核选 |

---

## 6. 提交顺序（bisect-safe）

1. `fpu: boot 探测 + 全局模板 + AP 加载`（WP1）
2. `fpu: 每任务 xstate 懒分配与退出清零`（WP2）
3. `fpu: 切换路径 TS/XSAVES/XRSTOR`（WP3，可与 2 合并）
4. `fpu: #NM/#MF 入口与斩杀`（WP4）
5. `userland: 新增 0.1 世代与 FPU 测试程序`（WP5）
6. `ci: 内核向量指令门禁 + 0.1.0 脚本/initramfs`（WP6）
7. `Docs: 0.1.0 路线图与实测结果`（WP7，文档与数据）

每笔在提交前跑：`cmake --build build/kernel --target kernel.elf` + 对应 TCG 脚本。
不能跑 TCG 的（纯文档）在 message 里写明。

---

## 7. 开放问题（等设计方一句话）

1. PSLaptop 的 KVM 期望档：按 host 实际（`0xE7` 或 `0x7`）记录，还是要求必须开 AVX-512？
   （建议：按实际记录，矩阵要求是「三组都能跑」，不是「三组同档」。）
2. `#NM` 分配失败（R6）在 0.1.0 是斩杀还是 panic？
   （建议：斩杀 + 日志，panic 留给内核自身状态错误。）
3. 0.1 世代的 runtime 共享方式：暂时引用 `userland/0.0/`，还是本轮就抽 `userland/common/`？
   （建议：本轮引用，0.2 再抽，避免把 0.0 的构建也卷进来。）
