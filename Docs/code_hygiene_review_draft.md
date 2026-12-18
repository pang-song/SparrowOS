# 代码卫生审查草案（src / userland / dev_tools）

> draft — 2026-12-18
> 性质：预抽样 + 三域差异化审查/整改标准草案，未经设计方拍板，不构成契约。
> 本文只提出判据与整改口径；实际抽样发现均来自本地工作树只读检查，未改动任何源码。

---

## 0.1 已拍板决定（2026-12-19，已落地）

| # | 问题 | 决定 | 落地 commit |
|---|---|---|---|
| 1 | `src/init/rowhammer/` 去留 | 直接删除（机器绑定一次性代码，需要时从 git 恢复） | `45243247` |
| 2 | `src/vfs/test/tmpfs_test.cpp` | 直接删除（kshell 已大量依赖 VFS，不再保留 `tmpfs_test` 命令） | `fb36cd37` |
| 3 | `praser` 拼写 | 跨域统一改成 `parser`（kernel / userland / host_tools / tests + 当前文档） | `98d5202d` |
| 4 | `userland` 0.0 世代 | 全部删除，默认 `SPARROW_USERLAND_GENS=0.1`；相关 configs / 0.0 验收脚本同步清理 | `1430f0cc` |

> 连带遗留（待后续阶段处理）：`tmpfs_test` 命令删除后，`scripts/kshell/tmpfs/0.2.0/*.tmt`、
> `scripts/kshell/tmpfs_smoke.txt` 与 `dev_tools/kshell-ci/tmpfs_test_spdb.py` 仍以该命令为接口，
> 需要决定「迁移到 kshell 日常 VFS 命令」或「按历史夹具退役」。

---

## 0.2 已拍板决定（2026-12-19 第二波，已落地）

| # | 问题 | 决定 | 落地 |
|---|---|---|---|
| 1 | `userland/0.1/apps/audit/deps/` 盘面契约头 | 点数太少，**接受副本并登记核对记录** | `5ba8416b`：README 登记权威源（`../ravenfs` commit `54af79c`）、三份 SHA-256、核对日期与同步责任；核对结果均与源逐字节一致 |
| 2 | 五项低引用 `dev_tools` | `net-mtu` / `dram-probe` / `incidence` / `pt-capability` / `mmio-asm-assert` **全部删除** | `e2d5fbeb`：删除目录并清理内核头注释中对 `dram-probe` 的路径引用 |
| 3 | 卫生检查落常驻脚本 | **落成常驻脚本**：`dev_tools/hygiene-check/check.py`（+ `selftest.py`、README、`dev_tools/README.md` 索引），并挂在 `run-ci.sh` 构建前 preflight | 本波 commit |
| 4 | `tmpfs_test` 删除后的 `.tmt` / `tmpfs_test_spdb.py` | **待设计方再定**（见 §6） | 未动 |

> 为让卫生 gate 当前为绿，同波先完成了草案 Phase 1 的若干 P0：
> 清理 `src/` 源码树内 27 个 `CMakeFiles/` 与 Makefile/`.o` 残渣（不入 git，仅工作树清理）；
> 删除根级重复 `check_point.inc` / `checkpoint.inc`（`46f34611`，TCG `BOOT_OK`）；
> userland 0.1 产物移出源码树到 `build/userland-0.1/`（`707bdeeb`）；
> 带 shebang 的 8 个 Python 脚本统一可执行位（`21d3d9be`）。

---

## 0. 目的与边界

对三个代码富集地做**卫生审查**：不讨论功能对错、不做架构重设计，只回答三个问题：

1. 哪些东西**不该留/不该落在这里**（污染、残渣、越界资产）；
2. 哪些东西**表面一致、实际会漂移**（副本、重复、默认值/文档不一致）；
3. 哪些东西**长期会腐烂**（无自测、无索引、依赖个人路径、弃而不断）。

「卫生」不是「整洁强迫症」：每个判据都必须能回答**不修的后果是什么**。
三域的运行环境、错误代价、演进口径不同，因此**不采用同一套标准**（见 §2）。

本轮为**预抽样**：每个域取少量代表性样本，验证判据可落地；全量扫描与整改在标准确认后分批进行。

---

## 1. 预抽样记录（证据）

### 1.0 盘点基线

| 目录 | git 跟踪文件 | 目录/工具数 | 备注 |
|---|---:|---:|---|
| `src/` | 689 | 29 个 `CMakeLists.txt` | 头文件 315（`src/include/`）+ 5 个 `.inc` |
| `userland/` | 131 | 0.0 世代 17 apps、0.1 世代 49 app 目录 | 独立 CMake 工程，按世代分目录 |
| `dev_tools/` | 80 | 14 个工具目录 | 每个工具均有 `README.md`，无顶层索引 |

### 1.1 `src/` 抽样发现

| # | 发现 | 证据 | 影响 | 建议级别 |
|---|---|---|---|---|
| S1 | **源码树内残留 in-source 构建垃圾** | `src/**/CMakeFiles/` 共 27 个目录，约 26 MB；另有 380 个被忽略的 `Makefile` / `cmake_install.cmake` / `*.o` / `.o.d`（如 `src/user/CMakeFiles/User_module.dir/syscall.cpp.o`、`src/boot_cfg_praser/text_cfg.o`） | 违反宪法 §1.7「禁止在源码树内落 CMake/Makefile 中间产物」；新人在源码树里 grep/统计会被噪声污染；误以为构建目录仍是 in-source | P0 |
| S2 | **同名 `.inc` 双份且字节相同** | `src/check_point.inc` 与 `src/arch/x86_64/boot/check_point.inc` md5 相同（`3178e2d5…`）；`src/checkpoint.inc` 与 `boot/checkpoint.inc` 相同（`92903e9f…`）。两处不同 asm 分别 `%include` 不同副本（`boot/kernel_entry.asm` → 根副本；`boot/ap_init_pemode_exceptions.asm` → boot 副本） | 典型漂移炸弹：改一份不改另一份，启动期/BSP-AP 汇编宏不一致且难察觉 | P0 |
| S3 | **历史遗留/实验残渣混在源码树** — rowhammer 部分**已删除**（`45243247`）；`FreePagesAllocator_BCB.cpp.with_cache` 仍在 | `src/memory/FreePagesAllocator_BCB.cpp.with_cache`（12 KB，5 月产物，未被任何构建引用）；`src/init/rowhammer/` 已按 §0.1 决定移除 | 未引用文件让「源码树 = 构建输入」的假设失效 | P1（只剩 `.with_cache`） |
| S4 | **文档散落在源码树** | `src/init/basic_allocator_readme.md`、`src/init/core_hardwares/init_gop_readme.md`、`src/init/util/textConsole_readme.md`；另有 `src/ap_init_longmode_exceptions.txt` | 违反宪法 §2.1「文档只放 `Docs/`」；检索文档时容易漏掉源码里的三份 | P1 |
| S5 | **测试夹具放置与测试分层不一致** — **已删除**（`fb36cd37`） | `src/vfs/test/tmpfs_test.cpp` 及其 kshell 注册已移除；`src/tests/` 仍只有 `kthreads/key_board_listen.cpp` | 原放置与 §2.5 分层不一致，已按设计方决定直接删除而非迁移 | 已解决 |
| S6 | **已知欠债与 TODO 集中点** | `#include <efi.h>` 共 5 处，其中非 init 世界有 `boot/kinit.cpp`、`core_hardwares/x86_arch/PortDriver.cpp`；`TODO/FIXME/HACK` 30 处，主体是 `fs/tmpfs/pages.cpp` 的 `TODO H-6`（swap-in 未实现） | 欠债本身允许存在，但必须**冻结边界**、不扩散，并让 TODO 可追踪 | 检查项（不自动改） |
| S7 | **同名头文件候选** | 同名头文件如 `base.h` ×3（`abi/`、`PCIe/`、`NVMe/`）、`printk.h` ×2（`log/`、`init/util/`）、`panic_v2.h` ×2（`abi/`、`boot/`）；共 12 组同名 basename | 抽样未判定是否语义重复（可能是分层 shim），仅登记为**待核**，不作为立即整改项 | P2 / 观察 |
| S8 | **命名拼写欠债面较大** — **已跨域统一改名**（`98d5202d`） | `src/boot_cfg_parser/`、`boot_blob_parser.{hpp,cpp}`、`json_parsers.h`、`parsed.h` 等；`praser`/`prase` 族在代码中已归零（历史 `*_draft.md` 旧路径不回改） | 已按设计方决定做一次性跨域改名 | 已解决 |

### 1.2 `userland/` 抽样发现

| # | 发现 | 证据 | 影响 | 建议级别 |
|---|---|---|---|---|
| U1 | **0.1 构建产物落回源码树** | `userland/0.1/CMakeLists.txt` 设 `UL_OUT_DIR = ${CMAKE_CURRENT_SOURCE_DIR}/build`；工作树已有 `userland/0.1/build/`（2.7 MB）和 `userland/0.0/build/`（244 KB），被各自 `.gitignore` 忽略；但 `build.sh` 又用 `-B build/userland-0.1` | 违反宪法 §1.7「编译中间树统一 `build/`」；`build.sh` 的构建目录与产物目录分离，清理时两边各留一半 | P0 |
| U2 | **世代定位与默认值互相矛盾** — **已解决**（`1430f0cc`）：0.0 全删，默认 `0.1` | `SPARROW_USERLAND_GENS` 默认已改为 `0.1`；`userland/README.md` 与 `scripts/build_image.sh` 同步；0.0 目录与配置项删除 | 口径统一为唯一活跃世代 0.1 | 已解决 |
| U3 | **两代 `build.sh` 近乎复制** — 随 0.0 删除自然消解 | `userland/0.0/` 已删除，只剩 `userland/0.1/build.sh` | 不再存在双份脚本 | 已解决 |
| U4 | **kernel 头文件副本无同步机制** | `userland/0.1/apps/audit/deps/{disk_struct_v2.0.h,magics.h,ravenfs/rc.hpp}` 为盘面契约头副本；其中 `disk_struct_v2.0.h`、`magics.h` 在 `src/` 下**找不到同名源文件**（源头可能已改名/迁移）；CMake 注释称来源 `../ravenfs/include` | 副本已可能落后于实际盘面契约；「复制」被注释承认但无同步校验，长期必然漂移 | P1 |
| U5 | **构建入口声明形态不统一** | 0.1 的 app 同时存在 `ul01_app(...)`（43 处）、`ul01_app_avx512(...)`、手写 `add_executable`（如 `mmap_mt`、`mmap_cow_mt`、`audit` 一大段） | 新 app 容易漏加 POST_BUILD ELF 检查或漏公共 flags；审查时无法用单一入口确认「目录内 app 是否都被构建」 | P1 |
| U6 | **测试/演示/压测 app 分类只靠命名直觉** | 49 个 app 中目录名含 `selftest|smoke|stress|check` 的 15 个；其余混用 `u4_*`、`ummap_*`、`ubdev_*`、`ufpu_*`、`uvfs_*` 等前缀 | 验收清单、镜像裁剪、失败归因都没有稳定的分类轴；命名规范需要一版 | P2 |
| U7 | **README 结构说明停在 0.0** — **已刷新**（`1430f0cc`） | `userland/README.md` 目录树改写为 0.1，默认 GENS 表同步，注明 0.0 已删除 | 新人入口文档与现状一致 | 已解决 |
| U8 | **`boot_blob_praser` 双份副本** | `src/boot_cfg_praser/boot_blob_praser.cpp` + `src/include/boot_blob_praser.hpp` 与 `userland/0.1/runtime/boot_blob_praser.cpp` 并存（CMake 注释明确说「复用 0.1 自有副本」） | 与 U4 同类的「已知副本」；若为 freestanding 跨域隔离有意为之，应登记出处/同步责任，否则视作漂移点 | P2 / 口径待确认 |

### 1.3 `dev_tools/` 抽样发现

| # | 发现 | 证据 | 影响 | 建议级别 |
|---|---|---|---|---|
| D1 | **自测覆盖严重两极** | 14 个工具里只有 4 个有 selftest（`logtext`、`postmortem`、`spdb`、`spdb-tester`）；`kshell-ci`（4 个 py，其中 `tmpfs_test_spdb.py` 557 行，被 `scripts/run/run-ci.sh` 直接依赖）、`tcg-trace`（7 个 py，被 `tcg-trace.sh` 依赖）、`incidence`、`mmio-asm-assert`、`fpu-vector-check`、`wraith`、`vmcore-inspect`、`pt-capability`、`dram-probe`、`net-mtu` 均无 | 高频入口 `kshell-ci` / `tcg-trace` 一旦脚本自身回归，表现会是「CI 误判/抓不到锚点」，而不是工具报错；卫生审查应把「工具自身可验证」列为标准 | P1（按引用热度排序补） |
| D2 | **个人/机器路径作为默认值** | `dev_tools/incidence/reclass.py` 默认 `SPARROW_DEBUG_STORE=/mnt/huge_data/sparrowos_debug`（无显式报错）；`dev_tools/logtext/logtext.py` 注释示例 `/mnt/huge_data/init_log_…`；另有 `/tmp/dram-probe-orig`、`/tmp/opencode/logtext_selftest` 等固定路径 | 宪法 §7.8：机器事实不进 kernel 仓；默认值指向某台机器的目录，换机即静默走空或误读 | P1 |
| D3 | **可执行位与 shebang 不一致** | 8 个带 `#!/usr/bin/env python3` 的文件权限为 `100644`（`tcg-trace/qmp-dump-vmcore.py`、`qmp-status.py`、`qmp-wait-stop.py`、`ring-dump.py`、`trace-sym.py`、`vmcore-mkcore.py`、`kshell-ci/tmpfs_test_spdb.py`、`logtext/selftest.py`） | 直接 `./script.py` 失败、依赖调用方猜 `python3 script.py`；同目录内约定不一致 | P2 |
| D4 | **QMP socket 样板在 5 个脚本里各写一遍** | `tcg-trace/qmp-dump-vmcore.py`、`qmp-screendump.py`、`qmp-status.py`、`qmp-wait-stop.py` 各自实现 `AF_UNIX` 读写/`cmd()`；`kshell-ci/kshell_ci_driver.py` 又有自己的 QMP 逻辑 | 协议细节（分帧、超时、错误码）修正要改 5 处，行为不一致时难排查 | P2 |
| D5 | **外部运行依赖未登记/未预检** | `kshell_ci_driver.py`、`wraith-stackcheck.py` 顶部 `import gdb`；其余脚本仅 stdlib | 运行环境缺 gdb 时直接 traceback，而非 README 里明示的前置条件；工具「能不能跑」缺少机器可判描述 | P1 |
| D6 | **无顶层索引与生命周期标记** | `dev_tools/` 没有根 README；14 个工具无统一「状态（在用/低频/退役）/入口/依赖/自测/负责场景」表。引用热度差极大：`kshell-ci` 60 处、`tcg-trace` 58 处，`net-mtu` 仅 1 处、`incidence`/`mmio-asm-assert`/`pt-capability` 各 3 处 | 不知道哪些是主干工具、哪些是历史探针，卫生整改排序无依据，也不敢删 | P1 |
| D7 | **仓内注释引用已退役脚本** | `scripts/kshell/vfs_mmap_smoke.txt` 引 `dev_tools/kshell-ci/run-script.sh`；`scripts/kshell/mmap_mt_smoke.txt` 引 `dev_tools/kshell-ci/run-mmap-mt.sh`，两个脚本在工作树已不存在 | 文档/脚本自引用腐烂，按注释操作直接失败（跨 `scripts/` 边界的同类卫生问题） | P1 |

---

## 2. 三域差异化框架（为什么不能一把尺）

| 维度 | `src/`（内核主体） | `userland/`（用户态世代与测试 app） | `dev_tools/`（开发/验收/取证工具） |
|---|---|---|---|
| 错误代价 | 运行时 panic / 静默数据损坏 / 启动失败 | ABI 判据错、测试结论失真、镜像多带垃圾 | 人机工具误判 CI/抓错日志；不直接影响被发布镜像 |
| 核心红线 | 构建树纯净、单一定义源、契约边界（KURD/锁/FPU 纪律）、欠债不扩散 | 世代边界清晰、共享头单一来源或显式同步、产物可复现、命名可归类 | 入口可发现、自身可自测、可复现（无个人机器默认）、依赖与状态清楚 |
| 「可接受」的东西 | 允许功能 TODO（带编号/文档）、允许冻结的历史拼写，但必须显式 | 允许测试性 `kill/stress` app、允许显式拷贝的跨域副本（须登记） | 允许一次性探针（但要有状态标签/退役说明），允许脚本语言混用 |
| 整改节奏 | 机械清理可立即做；触及编译链接/契约的要单独设计 | 先纯构建路径与文档一致，再收口 app 声明与副本 | 先安全/可复现（路径、权限、索引），再补自测与抽公共库 |
| 门禁形态 | 仓库级硬门禁（构建/TCG + 源码树无产物扫描） | `build.sh` 干净构建 + `check_elf.sh` 已自带；补 in-source 产物检查 | 各工具 selftest + 静态检查（py_compile、shebang/权限、路径规则） |

**一句话口径：**
`src` 审「**纯净与契约**」，`userland` 审「**世代与来源**」，`dev_tools` 审「**可复现与可自证**」。

---

## 3. 分域审查标准（可判定 checklist）

> 每条给「判据」与「抽样方式」，便于后续全量扫描与 Gate 化。等级：P0 红线/立即，P1 本轮整改，P2 观察/排期。

### 3.1 `src/` 审查标准（S-A ~ S-E）

**S-A 构建卫生（P0）**
- S-A1 源码树内不存在任何被 `.gitignore` 命中的 CMake/Makefile 中间产物（`CMakeFiles/`、`Makefile`、`cmake_install.cmake`、`*.o`、`*.o.d`）。
  - 判据：`git status --ignored --short src | grep '^!!'` 仅允许预登记白名单（当前应为空）。
- S-A2 唯一构建入口 `scripts/build_image.sh` 能在**干净工作树**下完成，产物只落 `build/`、`out/`。
- S-A3 禁止在仓库根/源码树出现 `.with_cache`、`.bak*`、`.swp` 等临时件。

**S-B 单一来源（P0/P1）**
- S-B1 同一内容不得有第二份副本（如双份 `.inc`）；若因汇编搜索路径必须存在，应改为单一位置 + 显式 `%include` 路径，或由构建期生成而不是手抄两份。
- S-B2 `src/include/` 下的同名头文件需能说明各自命名空间/用途；无法说明的登记为合并候选（不强制本轮改）。
- S-B3 已知跨域副本（boot cfg praser）在代码注释或 `Docs/` 登记「源头 + 同步责任」。

**S-C 源码树纯净（P1）**
- S-C1 工程文档（`*.md` / 说明性 `*.txt`）不进 `src/`，统一 `Docs/`（引用路径更新）。
- S-C2 未被任何 `CMakeLists.txt` 引用的源/配置/资源文件一律清零，或在旁边写明保留理由与回收日期。
- S-C3 实验性代码默认不进产品构建；一次性机器绑定代码直接删除（需要时靠 git 恢复），长期实验须有独立开关或移出 `src/`。

**S-D 测试与分层（P1）**
- S-D1 进 `kernel.elf` 的内核态测试按宪法 §2.5 归 `src/tests/`，模块自带单测夹具若确需随模块构建，须在测试清单/文档登记例外。
- S-D2 `src/` 下不得出现依赖宿主环境的测试脚本/数据采样集。

**S-E 欠债边界（检查项，不自动改）**
- S-E1 `efi.h` 依赖：只减不增；新增文件出现即拒。
- S-E2 TODO/FIXME：允许存在，但必须带可追踪编号（如 `TODO(H-6)`）或说明；新增裸 TODO 审查时打回。
- S-E3 命名拼写债务（`praser`）：已按决定跨域统一为 `parser`（`98d5202d`）；后续同类拼写发现即一次跨域改名，不再冻结。

### 3.2 `userland/` 审查标准（U-A ~ U-E）

**U-A 构建可复现（P0）**
- U-A1 所有编译/链接中间产物只落 `build/`（建议 `build/userland-<gen>/`）；源码树 `userland/<gen>/` 内不得出现 `build/` 产物目录。
- U-A2 `userland/<gen>/build.sh` 配置目录与产物目录一致；`build_image.sh` 与独立 `build.sh` 走同一 CMake 工程、同一代选择参数。
- U-A3 每个 app target 必须经过严格 ELF ABI 检查（`userland/tools/check_elf.sh` POST_BUILD 或等价统一封装）。
- U-A4 干净树从零构建成功；`SPARROW_USERLAND_GENS` 默认值与 README/各代注释三者一致。

**U-B 世代定位（P0/P1）**
- U-B1 每个世代目录头部注释说明「定位 / 是否仍构建 / 与上一代的语义分野」；文档不再把已抛弃世代写成当前默认。
- U-B2 若 0.0 已完全抛弃，从默认 `GENS` 移除或明确标为「仅兼容保留」；若保留，README 必须与实际默认一致。
- U-B3 两代薄脚本（`build.sh`）优先收口为一个参数化入口；若暂不收口，须注明复制纪律（两者只允许差异在 gen 名/默认目录）。

**U-C 单一来源与同步（P1）**
- U-C1 `userland/0.1/include` 与 kernel `src/include` 共享 UABI 常量时，**直接引用 kernel 头**优先；确需副本的（freestanding 隔离）登记来源路径、用途、同步责任。
- U-C2 `apps/audit/deps/` 这类盘面契约副本：要么改为指向 kernel 实际源（或由构建拷贝），要么在 README/CMake 写明「来源 + 最近核对 commit/日期」，并加一个内容一致性检查（能直接 diff 的进 CI，不能直接 diff 的留核对记录）。
- U-C3 同义头文件（`boot_blob_praser.hpp` / `user_runtime.h` 等跨代同名）在注释中说明差异，禁止默认「拷一份改改」。

**U-D 命名与分类（P2）**
- U-D1 app 目录名必须能看出类别：`u<feature>_selftest`（自检）、`..._smoke`（冒烟）、`..._stress`（压测）、`..._kill`（异常/终止用例）、其余为功能演示；新 app 按此命名。
- U-D2 app 的构建声明统一走 `ul01_app` 系列函数；确需特殊 flags/多源文件时，用带参数版本或在同一函数表内声明，不散落裸 `add_executable`（已存在的分批收口）。
- U-D3 README 中的目录树覆盖所有活跃世代与 `runtime/include/apps` 的实际布局。

**U-E 文档一致性（P1）**
- U-E1 `userland/README.md` 的参数表（默认 GENS、默认优化档、构建目录）必须与 `CMakeLists.txt` 实际值一致。
- U-E2 已删/已停用的 app 或构建脚本不得留在文档示例里（当前 README 需刷新）。

### 3.3 `dev_tools/` 审查标准（D-A ~ D-E）

**D-A 入口与可发现性（P1）**
- D-A1 每个工具目录有 `README.md`，内容至少含：用途、调用方式、依赖（含 `gdb` 等非 stdlib）、产物/输出位置、自测方式、状态。
- D-A2 顶层新增 `dev_tools/README.md` 索引：工具名 / 一句话用途 / 入口 / 依赖 / 自测 / 引用热度或生命周期状态。
- D-A3 README 与脚本不得引用不存在的旧脚本路径（如已退役的 `kshell-ci/run-script.sh`、`run-mmap-mt.sh`）。

**D-B 工具自测（P1，按引用热度排优先级）**
- D-B1 每个非一次性工具提供自测入口（`selftest.sh`/`selftest.py` 或 `--selftest`），至少覆盖纯逻辑/协议解析/参数解析；强依赖 QEMU/gdb/真机的步骤可标为集成项，不要求宿主机必跑。
- D-B2 优先补齐被 `scripts/` 直接调用的工具：`kshell-ci`（`run-ci.sh` 依赖）、`tcg-trace`（`tcg-trace.sh` 依赖）；其后 `wraith`、`mmio-asm-assert`、`fpu-vector-check`、`incidence`。
- D-B3 一次性探针（极低引用）可豁免自测，但必须在 README/索引标状态（如 `实验/低频`），退役时删除或迁移出仓。

**D-C 可复现与安全（P1）**
- D-C1 禁止把某台机器的路径写死成默认值；外部资源路径用 `环境变量 > 命令行参数 > 明确报错` 三级，不得静默指向 `/mnt/huge_data/...`。
- D-C2 临时目录使用可配置变量或 `mktemp`；测试脚本不得依赖全局固定 `/tmp/<name>`（除已约定项目目录 `/tmp/opencode` 且可覆盖）。
- D-C3 non-stdlib 依赖（`gdb` 模块等）在 README 声明，并在脚本入口做存在性检查或明确报错；
- D-C4 禁止在工具中内嵌机器隐私数据（MAC/IP/序列号）作为判据；仅允许协议示例默认值且必须可在命令行覆盖（如 emu 默认 MAC）。

**D-D 代码形态（P2）**
- D-D1 有 shebang 的 Python 脚本统一 `100755`；库/被 import 的模块无 shebang 或无执行位，二者语义分明。
- D-D2 Python 只依赖 stdlib（除声明过的 `gdb` 等宿主模块）；新依赖须在 README 写明并说明为何不用 stdlib。
- D-D3 重复的 QMP socket / 帧解析样板收敛到共享模块（如 `tcg-trace` 内公共 helper 或 `dev_tools/common`），至少新脚本不得再复制一份。
- D-D4 构建型工具（带 `CMakeLists.txt`）的构建产物只落 `build/<tool>/`，不在工具目录落中间件。

**D-E 生命周期（P1/P2）**
- D-E1 每个工具标明状态：`主干`（被 scripts/CI 调用）、`专项`（按需）、`探针/低频`、`退役候选`。
- D-E2 引用热度与状态在索引中可见；`net-mtu`、`dram-probe` 等低引用工具由设计方决定保留/归档，不自行删除。

---

## 4. 分级与整改标准

### 4.1 问题分级与处置

| 级别 | 定义 | 处置 | 验收 |
|---|---|---|---|
| **P0 红线** | 直接违反宪法（构建树落源码树、双份同源定义、默认值与文档互相打脸） | 本轮立即整改；整改前不开展其它重构；纯机械清理可单 commit 直接做 | Gate 命令（§4.4）零命中 + 构建/TCG 通过 |
| **P1 契约/结构** | 会持续产生漂移或误判（副本无同步、工具无自测/路径写死/索引缺失、文档过期） | 排期成批整改；每批一个逻辑变更；跨越设计选择的先出草案拍板 | 对应域检查项清零或备案 |
| **P2 观察** | 命名/风格/复用优化，或需要较大迁移 | 登记在案，随下一次相关重构顺带处理，不单独开大刀 | 清单里勾销或转 P1 |

### 4.2 分域整改规则（做法与禁止项）

**`src/` 整改规则**
1. **清理 in-source 构建垃圾**：只删 `.gitignore` 覆盖的 `src/**/CMakeFiles/`、`Makefile`、`cmake_install.cmake`、`*.o`、`*.o.d` 及确认无引用的 `.with_cache`。**禁止** `git clean -fdx src` 这类会误伤未跟踪源码/user 工作的动作；先 `git status --ignored --short src` 人工核对清单再删。
2. **`.inc` 去重**：保留 `boot/` 下单一权威副本（修改 `kernel_entry.asm` 的 include 路径），删除根级两份副本。改完必须重编译并跑一次基础 TCG（汇编宏是启动路径）。
3. **文档迁移**：`src/**/*_readme.md` 移到 `Docs/` 对应模块子目录，源码注释/引用路径同步更新。
4. **已拍板项**：`rowhammer` 与 `src/vfs/test/tmpfs_test.cpp` 已删除、`praser` 已统一改名（见 §0.1），不再待拍板。
5. **欠债冻结**：不新增 `<efi.h>`；新 TODO 必须带编号/说明；不顺手重命名以保持 diff 干净。

**`userland/` 整改规则**
1. **产物出树**：`UL_OUT_DIR` 改为 `${SPARROW_REPO_ROOT}/build/userland-<gen>`（或与 `build.sh` 的 `BUILD_DIR` 统一），删除源码树 `userland/<gen>/build/`；同时移除/校正各代 `.gitignore` 里的 `build/` 依赖。
2. **默认值已拍板**：0.0 全删后 `SPARROW_USERLAND_GENS` 默认 = `0.1`；后续改动仍只改一处（CMake 默认值），README 与脚本跟随对齐。
3. **脚本收口**：`build.sh` 若合并，保留 `userland/<gen>/build.sh` 作为薄包装（调用公共脚本传 gen）以免破坏既有文档路径；这是「去重」，不是「改行为」，单独 commit。
4. **副本登记**：`apps/audit/deps/` 先做一次与 kernel 源头的 diff 核对并写进 README（来源、日期、是否完全一致）；若不一致先记录差异，不在卫生 commit 里改盘面 ABI。`boot_blob_praser` 副本同样登记。
5. **app 声明收口**：优先把 `audit` 等裸 `add_executable` 收进统一函数（保证 ELF 检查/公共 flags 一致），但**一次一个/一类一个 commit**，不与 U-A 构建路径整改混在一起。
6. **禁项**：不把 kernel 的 `-mcmodel=large`/`-mgeneral-regs-only` 混入 userland 公共 flags；不顺手删 0.0 目录除非设计方明确拍板退役。

**`dev_tools/` 整改规则**
1. **先建索引再整改**：先加 `dev_tools/README.md` 总表（现状如实登记，不美化），后续自测/退役决策有落点。
2. **路径去个人化**：把 `/mnt/huge_data/...` 类默认值改为必需环境变量或参数，缺失时打印明确用法并退出非零；README 同步。临时目录改 `mktemp`/可覆盖变量。
3. **权限统一**：只对独立可执行脚本 `chmod +x`；被 import 的 helper（若拆公共模块）不加 shebang/执行位。属纯文件模式改动，单独 commit。
4. **补自测**：先给 `kshell-ci`、`tcg-trace` 补最小自测（纯逻辑：解析/参数/错误路径/QMP 帧解析，可用假 socket/固定输入），不要求起 QEMU；其后再覆盖其余工具。selftest 自身不得依赖真机/网络。
5. **抽公共 QMP helper**：仅在已有自测保护下做，先把 4 个 qmp 脚本行为冻结（自测/样例），再抽模块替换；不与补索引混 commit。
6. **清死引用**：修 `scripts/kshell/*.txt` 里指向已退役 dev_tools 脚本的注释（跨目录但同属卫生，单独 commit，注明不涉及功能脚本）。
7. **禁项**：不自作主张删除低引用工具；不把工具源码搬进 `src/`/`host_tools/`（职责边界见宪法 §1.7）；不顺手把一次性探针改成常驻构建目标。

### 4.3 整改 commit 拆分原则

- 一个 commit 只做一类卫生动作（例：「src: 删除 in-source CMake 残渣」不要连带 `.inc` 去重）。
- 纯文件删除/权限/路径默认值/文档对齐可各自独立成 commit；涉及启动汇编（S2）或构建路径（U-A1）的必须单独验证并写测试说明。
- 每跳保持可编译；跑不了 TCG 的纯工具/文档改动在 message 写明「未跑 TCG + 原因」。

### 4.4 各域 Gate / 验收命令（建议）

**`src/`：**
```sh
# 1) 源码树无被忽略构建残渣（应无输出）
git status --ignored --short src | grep '^!!' | grep -vE '白名单（当前为空）'
# 2) 干净树构建
scripts/build_image.sh
# 3) 基础运行时验收
scripts/run/run-ci.sh --accel tcg scripts/kshell/tmpfs/0.2.0/basic.tmt   # 末行 RESULT=PASS
# 4) 双份 .inc 清零
find src -name 'check_point.inc' -o -name 'checkpoint.inc' | wc -l     # 期望 2（都在 boot/）
```

**`userland/`：**
```sh
# 1) 源码树内无 build 产物目录（应无输出）
find userland -mindepth 2 -maxdepth 2 -type d -name build
# 2) 独立构建脚本干净构建到 build/
userland/0.1/build.sh
# 3) 默认值与文档一致性人工核对（CMake GENS 默认 == README 表）
# 4) 每个产物 ELF 自检已由 POST_BUILD 保证；抽查：
userland/tools/check_elf.sh build/userland-0.1/....elf
```

**`dev_tools/`：**
```sh
# 1) Python 语法门禁（不落 __pycache__）
PYTHONDONTWRITEBYTECODE=1 python3 -m py_compile $(git ls-files 'dev_tools/**/*.py')
# 2) shebang/权限一致性（无输出 = 通过）
for f in $(git ls-files dev_tools | grep '\.py$'); do
  head -1 "$f" | grep -q '^#!' && [ "$(git ls-files -s "$f" | cut -c1-6)" != 100755 ] && echo "$f"
done
# 3) 无机器路径硬默认（人工核对命中）
grep -rnE '/mnt/huge_data|/home/' dev_tools --include='*.py' --include='*.sh' --include='*.cpp' --include='*.hpp'
# 4) 每个工具有 README，已声明 selftest 的能独立通过
ls dev_tools/*/README.md | wc -l   # 期望 14
# 5) 仓内不再引用不存在的 dev_tools 脚本
```

> 说明：上述检查后续宜沉淀成 `dev_tools/` 外的轻量卫生脚本（如 `scripts/` 或 `tests/host/`），但**建门禁本身是单独提案**，本草案不先落地脚本。

---

## 5. 建议执行顺序（待批准后）

1. **Phase 0 — 拍板（见 §6）**：第 1~4 项已拍板并落地（§0.1），剩余 3 项待定。
2. **Phase 1 — P0 机械清理**（每项独立 commit）：
   - S1 清理 `src/` in-source 构建残渣与 `.with_cache`；S2 `.inc` 去重；
   - U1 userland 产物出树（0.1 仍落 `<gen>/build/`）；U2/U-E1 已随 0.0 删除对齐；
   - S4 源码树 `*_readme.md` 迁 `Docs/`（可并入同域后续 commit，但独立主题）；
   - 处理 `tmpfs_test` 删除后的旧 `.tmt` / `tmpfs_smoke.txt` / `tmpfs_test_spdb.py` 去留（迁移或退役）。
3. **Phase 2 — P1 结构整改**：
   - `dev_tools/` 先索引（D6）→ 路径默认值（D2/D5）→ 权限（D3）→ 高频工具最小自测（D1/D-B2）→ 死引用清理（D7）；
   - `userland/` `build.sh` 收口（U3）、app 声明收口（U5）、副本登记与核对（U4/U8）；
   - `src/` 测试位置/实验代码归属按拍板结果处理（S3/S5），`src/` 新欠债门禁（S-E）。
4. **Phase 3 — P2 观察与长期门禁**：同名头文件合并评估、QMP 公共模块抽取、低引用工具退役评估；把 §4.4 检查固化进 CI 或 `scripts/`。

---

## 6. 需设计方拍板的开放问题

前述 1~4 与第二波 1~3 均已拍板落地（见 §0.1 / §0.2）。当前只剩：

1. `tmpfs_test` 命令删除后遗留的 `scripts/kshell/tmpfs/0.2.0/*.tmt`、`scripts/kshell/tmpfs_smoke.txt`、`dev_tools/kshell-ci/tmpfs_test_spdb.py`，以及基于 `tmpfs_test` marker 协议的 `scripts/run/run-ci.sh` 主体流程：
   - 选项 A（迁移）：把 kshell 日常 VFS 命令或新测试程序做成 `.tmt` 可驱动的断言面，重写这套测试驱动（属于功能开发）；
   - 选项 B（退役）：`tmpfs_test` 相关 `.tmt` / `tmpfs_smoke.txt` / `tmpfs_test_spdb.py` 整体删除，`run-ci.sh` 改为驱动现有 SCRIPT 冒烟脚本或由设计方给出新的默认 CI 入口（属于卫生清理，但会改变默认 CI 形态）。

## 7. 附：本次预抽样口径（可复现）

- 抽样阶段只读检查，未修改工作树（`__pycache__` 临时产生并已清除）；2026-12-19 按 §0.1 已落地 4 项决定。
- 抽样命令类别：`git ls-files` / `git status --ignored` 清点；`diff`/`md5sum` 判同源副本；`grep` 判 TODO/efi/路径/shebang/引用；脚本统计 CMake app 声明与 `apps/` 目录对应；`du` 统计 in-source 残渣体积。
- 以上「发现」中，S6/S7/S8、U6/U8、D4/D6 的部分条目属于**抽样提示级**，全量阶段逐条复核后才进整改清单。
