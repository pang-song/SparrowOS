# VFS 0.2.1 Phase A 执行复盘：计划偏离 / 技术债 / 风险点（draft，待独立审核）

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 日期：2026-12-14
> 范围：`Docs/vfs/vfs_0.2.1_dissolve_prepare.md` §4 阶段 A（A0–A4）
> 基准：`4690d11e` → `37bdac2d`
> 性质：PM 对 Phase A 工作记录与代码的独立复盘，不是契约；由设计方独立审核后决定哪些项回流计划/代码。

---

## 0. 结论摘要

阶段 A（A1/A2/A3）已按三笔提交落地，A4 构建 / TCG / SCRIPT 验证通过，主体目标达成：

- `kimg movable`、`ksymbols movable` 生产引用已清零；`/kernel.elf` 借用页已归还，`p_paddr` 回写已删除；
- 低半段/蹦床/字库元数据改走正式 `kernel_low_segments` / `kernel_font_meta` 资产；
- `/ksym_kernel.ksym` 由 kernel `mem_init()` 后复制到 `kernel_persisit` 私有区间，`x86_vecs_deliver_mgr` 的 `name_at` 校验保留；
- 镜像仍是旧 v0 builder 产出，符合阶段 A 边界。

需要设计方审核时重点关注的两件事：

1. **阶段 B 顺序风险（高）**：计划文档把 B4“释放原始 initramfs”排在 B5“运行期消费者迁 VFS”之前；A2 后运行期仍有 4 处消费者读原始镜像。实际施工必须把 B5 迁移放到 B4 释放之前，否则释放即悬垂。
2. **panic MVP 未实跑（中）**：本次验收只通过日志/映射校验间接确认 trampoline 与字体元数据，未在 `panic.mvp=1` 下真正跳入 `panic.elf`；A1 重排了 trampoline 落位与字体提取路径，建议阶段 B 前或 B 收口时补一次实跑冒烟。

另：原 `tests/host/init_asset_registry_test.cpp` 未入库的问题已由设计方裁决——该类“厕纸型”宿主测试删除即可，不入库、不再要求维护；已删除文件与 `tests/host/Makefile` 中的目标，并在施工指导中移除相关条目。

---

## 1. 阶段 A 执行记录（事实）

| 项 | 提交 | 内容 |
|---|---|---|
| A1 | `0b945855` | `/kernel.elf` 借用化、`kimg` 退场、低半段/字体元数据正式资产、`mem_init` 只读描述映射 |
| A2 | `7ea3fa22` | `/ksym_kernel.ksym` 私有区间化、`ksymbols` 退场、`basic_init` 后立即初始化、name_at 校验保留 |
| A3 | `37bdac2d` | `/panic.elf`、`rh_config` 借用语义注释；Phase 4 `boot_cfg` 单一权威自检 |

A4 总验收（PM 独立复跑）：

- `scripts/build_image.sh`：通过。
- `dev_tools/tcg-trace/tcg-trace.sh --stop-on '##KSH_READY##'`：`RESULT=KSHELL`、`REASON=MATCH`、串口无 PANIC。
- `dev_tools/kshell-ci/run-script.sh`（默认 smoke）：`##SCRIPT_DONE##`，`status=OK`、`failed=0`、`unknown=0`、`parse_err=0`。
- grep：`src/` 无 `asset_names::kimg` / `asset_names::ksymbols` / `"kimg movable"` / `"ksymbols movable"` 生产引用。
- `x86_vecs_deliver_mgr.cpp:280,419` 仍有两处 `ksymmanager::name_at`。
- `scripts/build_image.sh:189` 仍调用旧 `host_tools/initramfs_builder/initramfs-builder`（v0）。
- 子代理附加验证：缺 `/ksym_kernel.ksym` 的临时镜像立即 `INIT FATAL`（`kptrace.cpp` 缺文件分支），未延迟挂死；`ksym_probe` 脚本的 `s_int_spec` / `out_int_spec` 输出真实符号名。

---

## 2. 计划偏离处

### 2.1 宿主测试改了但未进提交（A1/A2）——已裁决删除

- 现象：`tests/host/init_asset_registry_test.cpp` 在基线即处于工作区但未被 git 跟踪；`.gitignore:123` 的 `tests/` 规则把它忽略了。A1/A2 对其更新了 corpus/冲突表（本地 `PASS=43 FAIL=0`），但没有 force-add，因此提交历史里没有这个文件。
- 设计方裁决（2026-12-14）：此类“厕纸型”测试删除即可——每个 AI 可独立按原算法重写，真要入库需要维护大量宿主桩，成本不值。已删除 `tests/host/init_asset_registry_test.cpp`（含其构建产物）、`tests/host/Makefile` 对应目标与 clean 条目，并同步移除施工指导中的相关条目；A1/A2 历史 commit message 不回改。

### 2.2 A1 新增资产的布局与校验强度超出文档建议的最低要求

- 新增两个固定 blob 资产：
  - `kernel_low_segments blob 0x108`：`count` + `segs[8]`，每项 32B（`vaddr/paddr/npages/flags/reserved`）；flags 数值对齐 ELF `PF_X/PF_W/PF_R`。
  - `kernel_font_meta blob 0x28`：`plane_pa/plane_bytes/width_pa/width_bytes/valid/reason`，`reason` 为新增枚举。
- Phase 3a 对低半段执行了比旧 `mem_init` 更严格的 fail-closed 校验：页对齐、`p_vaddr == p_paddr`、`p_filesz <= p_memsz`、固定物理范围 `<1MiB`、低半段互不重叠、数量上限 8、`.panic_trampoline` section 必须在且 `sh_addr == PANIC_TRAMPOLINE_PA`、可执行、`0 < size <= 0x1000`、并被某个可执行低半 PT_LOAD 覆盖。
- 影响：当前 `kld.ld` 全部满足；将来若增加低半段（>8 个、超过 1MiB、非恒等）会在 init 早停，这是设计意图但会成为链接脚本演进的硬约束。

### 2.3 A1 字库失败诊断信息被拆分/缩减

- 旧 `handover_font()` 能在 Phase 4 直接打印 `plane va=... width va=...` 越界信息；新实现在 Phase 3a 算 PA 时打印详细错误，资产只带 `reason` 不保存原始 VA/VAs。Phase 4 对 `OUTSIDE_SEGMENTS` 只打印“see Phase 3a font log”。
- 属于可诊断性上的轻微退化，不影响逻辑判定（仍做 `window_covers` 与 bbs 填充）。

### 2.4 A2 接口收敛与分配参数选择

- `ksymmanager::Init(vm_interval*, ...)` / `relocate(...)` 已无调用者，被删除并替换为 `init_private(pbase, vbase, exact_bytes, mapped_bytes)`；查询接口保持不变。文档提到“按私有区间语义收敛”，未强制保留旧入口；此为实现选择。
- 使用 `BUDDY_ALLOC_EXACT`（精确页分配），与 `align_bytes` 的页数严格匹配，而不是默认整块分配；后续若释放（当前不会）必须用 `free(..., true)` 配对。
- 分配成功后若 `init_private` 校验失败，页不归还直接 `init_fatal::halt()`；因整机立即停机，不构成运行期泄漏，但属于 fatal 路径上的资源未回收。

### 2.5 A3 的 `boot_cfg` 自检不是纯“日志/断言”

- 文档 §4 A3 写“可在 Phase 4 加一行日志/断言确认两者相等”；实现选择为：发现 `bbs` 与 `g_init_boot_cfg_pa/size` 分叉时打印 WARN 并**清空 bbs 交接字段**（不 halt，boot_cfg 为可选项）。当前赋值路径直接来自同一来源，检查拓扑上恒真，属于防御性代码。

### 2.6 注释同步范围与一处失同步

- A1 为同步历史注释改了 14 个文件（含 `kld.ld`、`kernel_entry.asm`、`kinit.cpp`、`KImage_Introspection.cpp` 等），主题上都与 kimg/借用语义相关，但使单个提交跨度偏大（+529/-324）。
- A1 把 `src/include/boot/asset_view.h` 中 `asset_names::all[]` 条数注释改为 44；A2 删除 `ksymbols` 后实际为 **43**，注释现在已过期（`asset_view.h:35`）。
- `vfs_0_2_draft.md` 只按 A2 要求加了“待阶段 B 更新”标记，未整段重写，符合计划边界。

---

## 3. 技术债

1. **被忽略的宿主测试源文件（已裁决删除）**：`tests/host/init_asset_registry_test.cpp` 已按设计方意见删除——算法是核心，测试可由每个 AI 独立重写，不为入库维护大量宿主桩（见 2.1）。
2. **资产名写死尺寸的维护成本**：`kernel_low_segments blob 0x108`、`kernel_font_meta blob 0x28` 的名字尺寸、`abi/boot.h` 的 `static_assert`、`asset_names::all[]` 注释三处需手动一致；后续改结构容易漏改（按设计方裁决，不为该资产表维护入库宿主单测）。
3. **`kimg_4_sges` 历史命名（已处理）**：按审核意见已改名为 `kernel_4_sges`，并清理 `phase_4_panic_prepare.cpp` / `panic_dump.cpp` / `abi/panic_v2.h` / 相关文档与 postmortem selftest 注释中的旧名；`kernel_log.txt` 为历史日志不改。
4. **低半段 trampoline 契约存在“section 校验”和“PT_LOAD 拷贝”两条描述（已处理）**：Phase 3a 现已记录 `.panic_trampoline` section 的 addr/offset/size，并在低半 PT_LOAD 装载时强校验：覆盖段必须可执行、把 `[sh_addr, sh_addr+sh_size)` 纳入 `p_filesz` 范围，且 `p_offset + (sh_addr - p_vaddr) == sh_offset`；不满足即 fail-closed。section 校验与真正写入 0x80000 的字节自此同一口径。
5. **字库元数据诊断信息损失**：`kernel_font_meta` 只存 `reason`，越界原 VA 只留在 Phase 3a 日志中（见 2.3）。
6. **A2 仍依赖 v0 查找与页对齐假设**：`ksym_private_init()` 在阶段 A 调用旧 `initramfs_lookup`；`ramfs_va = base_ppn << 12` 依赖 `initramfs movable` 资产的 4K 对齐基址约定（与旧消费者相同，不是新引入，但阶段 B 切 v2/真实 file_size 时必须复核）。`ramfs.size` 当前是页对齐大小（Phase 2.5 `align_up`），B1 要改为真实 `file_size`，`ksym_private_init` 的边界校验需按新语义复核。
7. **A3 `boot_cfg` 自检无测试覆盖**：拓扑恒真的防御代码，但若未来有人改坏 phase 2.5/4 字段，目前只能靠串口 WARN 发现。
8. **panic 侧取证链路的实跑证据不足**：A1 改了 trampoline 落位点与字体元数据传递，但本次所有验收均在 `panic.mvp=0` 下完成；`panic.elf` 自身装载逻辑未改，风险主要在交接数据。
9. **`vfs_0.2.1_dissolve_prepare.md` §10 检查表未勾选**：A1–A4 实际完成，但计划文档里的 checkbox 仍是 `[ ]`，易造成后续交接误判完成度（是否允许 AI 改 plan 文档由设计方定）。
10. **UART 日志开关口径**：`configs/boot.cfg.default` 默认已开 `log.uart = 1`（kernel）与 `init.uart = 1`（init），默认配置下低半段/字体/借用归还日志会进串口；本次验证期间本机未跟踪的 `var/boot.cfg` 覆盖为 0，才临时切换配置复跑。默认配置本身无问题，仅记录“本机覆盖会导致默认串口看不到启动日志”。
---

## 4. 风险点（含对阶段 B 的直接提示）

1. **【高】B4 释放与 B5 迁移的顺序冲突（计划文档自身）**
   - 计划 §5 把 B4“释放原始 initramfs 内存”排在 B5“运行期消费者迁 VFS”之前；
   - 当前 HEAD 仍有 4 处运行期消费者直接持有 `asset_names::initramfs` + `initramfs_lookup`：
     - `src/user/elf_image.cpp:211,228`
     - `src/kshell_v2/kshell_v2_script.cpp:758,772`
     - `src/net/netdev_bringup.cpp:123,140`
     - `src/arch/x86_64/core_hardwares/r8169/r8169_kshell_commands.cpp:201,225`
   - 若按文档顺序先释放，这些路径在 kshell/uexec/网卡固件访问时将成为悬垂读。**必须在释放前完成 B5 迁移或显式将释放闸门延后到 B5 之后**，并在 B4 验收里加“运行期 grep + 实跑脚本/测试/固件命令”证据。
2. **【高】VFS 溶解容量上限**：`vfs.kshell.max_pages` 默认 4096（16MiB）小于当前 initramfs 约 25MiB；B2/B3 前必须扩容并在溶解前预算比对，否则必然 ENOSPC。该风险已在计划文档 B2.4 标注，阶段 A 未触碰，提醒施工时不得遗漏。
3. **【中】`ksym_private_init` 初始化时点变化**：旧实现在 `exec_env_prepare` 极早期就绪；现移到了 `basic_init` 的 `mem_init()` 之后。D6 要求满足任何 `alloc_vec` 之前（当前成立，`x86_vecs_deliver_mgr` 两处 name_at 在 TCG 中已验证），但 `exec_env_prepare` 到 `basic_init` 之间的早期故障将暂时没有符号表可查。若早期 panic 取证仍依赖符号名，需设计方确认可接受。
4. **【中】`ksym_private_init` 的分配失败面**：`mem_init()` 后立刻向 FPA 申请 `kernel_persisit` 精确页，失败即 `init_fatal::halt`。在内存碎片化/极小内存机器上属于新 fail-closed 点；建议阶段 B/实机验收时留意是否出现启动期 fatal。
5. **【中】VFS 溶解期间 `initramfs movable` 资产成为悬垂描述**：B4 释放后 asset view 静态条目仍存在（指向已归还页）。除上述 4 个消费者外，`ksym_private_init`（boot 早段已消费完）、init 侧 raw 消费者（boot 已结束）必须确保不会再被调用；建议 B4 同时在文档/代码注释中标明 boot-only 并做运行期可达性检查。
6. **【中】panic MVP 实跑缺口**：trampoline 与字体改用新交接后，尚未在 `panic.mvp=1` 现场验证跳转、GOP 字体绘制与窗口访问；建议作为阶段 B 前门禁或独立验收项补跑，避免把风险带入溶解后的复杂环境。
7. **【已解决】低半段 trampoline 校验/拷贝一致性**：已按审核意见在 Phase 3a 增加 section 与覆盖 PT_LOAD 的文件偏移/范围一致性显式检查（见技术债 4）；后续链接布局调整仍应回归该路径，但“校验口径与拷贝口径分叉”已由代码拦死。
8. **【低】资产计数注释漂移**：`asset_view.h` 的 `all[]` 计数注释 44→43 过期；后续资产增删时容易漏改。
9. **【低】阶段 A 仍保留 v0 路径**：`initramfs_lookup` 仍被 boot/init 与上述运行期消费者使用；B1/B6 切换 v2、退役 v0 时需同时处理兼容分支与旧 builder 目标，避免 v0 头/布局残留引用。

---

## 5. 待设计方拍板项

- [x] `tests/host/init_asset_registry_test.cpp`：已按设计方裁决删除，不入库、不再维护。
- [x] `kimg_4_sges` 命名债与 trampoline section/PT_LOAD 一致性校验：已按审核意见处理。
- [ ] 阶段 B 执行顺序是否调整为 **B2 → B3 → B5 迁移 → 确认无消费者 → B4 释放**（或保留文档顺序但在 B4 增加硬门禁）。
- [ ] 是否在进入阶段 B 前补一次 `panic.mvp=1` 实跑冒烟验收。
- [ ] 是否同意 `kernel_low_segments` / `kernel_font_meta` 的 blob 布局与 `0x108/0x28` 尺寸命名、以及低半段严格校验作为契约冻结。
- [ ] 是否修正 `asset_view.h` 的 all[] 计数注释与计划 §10 检查表勾选（可在阶段 B 文档清理 commit 一并处理）。
