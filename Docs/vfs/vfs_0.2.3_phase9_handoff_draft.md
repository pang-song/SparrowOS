# VFS 0.2.3 阶段 9 工作交接文档（草案）

> 草案 — 2026-12-22。**这是给下一位 PM 的交接文档，不是契约；新会话无记忆时以本文 +
> 下列索引文档/代码为入口继续阶段 9。**
> 原则：阶段 9 是独立阶段（PM 指挥 + 人类监制；编码/测试/复核分属不同 subagent 会话），
> 机器事实/原始日志/转储只落 `real_mechain_test`（宪法 §7.8），kernel 仓只留机制、文档与
> 索引。**在下列未完成项闭环前，阶段 9 不得判 pass-after。**

---

## 0. 当前基线（交接时点）

### kernel 仓（`/home/PS/PS_git/OS_pj_uefi/kernel`，master）

`HEAD = c570c21c`（9B-2 修复），最近关键提交（由新到旧）：

| commit | 内容 |
|---|---|
| `c570c21c` | **9B-2 修复**：`do_munmap`/`brk_shrink` 长清扫移出 `vm->lock` IF=0；`ummu_proxy_sweep_holes` O(N)；`returnable_ipi_send` 槽原子读/清槽 CAS；保留诊断观测 |
| `cf5eef53` | 阶段 9 实机第一路三项非 panic 异常独立文档 `vfs_0.2.3_phase9_anomalies_draft.md` |
| `3fe4b098` | 9B-O 可观测性：`termination_record_t` 增 `kill_tag/kill_why`；`wait` fault 行追加 `tag=... why=...` |
| `0a58f933` | **9C 根治**：inode 销毁公共不变量落地、`content_host_t::refcount` 指针统一计数、`vfs_inode_try_get`、SWAPPED fail-closed、tmpfs destroy 收口、`ummu stat/inode`、未锁 walker 补 `s_vfs_lock` |
| `490520b5` | 特殊提交：`vfs_types.h` 声明 inode 销毁公共不变量 |
| `72abc173` | 阶段 9 升格为独立阶段（PM 指挥/人类监制）文档 |
| `a16d22d9` / `0b1dafc5` / `97f38dcb` / `b5322728` / `d3daf375` | 阶段 9 早期：swap_islands 程序、argc/argv、水位配置、页表页延后释放、kswapd 二次机会 |

工作区：除 `outsbmodules/gnu-efi` 子模块 dirty（既有，不提交）外应为干净；顶层
`ksym_producer`/`host_tools` 二进制/`spdbd_recover.pid` 等低营养残留已由 PM 清理。

### real_mechain_test 仓（`/home/PS/PS_git/OS_pj_uefi/real_mechain_test`）

- 阶段 9 自有已提交：`a3fc011`（`scripts/lpvice_phase9_swap.py` 驱动加固、
  `scripts/test_lpvice_phase9_swap_selftest.py` 9/9、`machines/lpvice/phase9_swap.json`）。
- **大量既有用户未提交/未跟踪文件**：不得回退/删除/提交；只操作阶段 9 自有文件。
- 阶段 9 原始日志/转储/机器事实按设计方口径**不入 git、仅留存磁盘路径**；阶段 9
  markdown 验收报告尚未编写；原始证据目录（未提交）：
  - `logs/raw/20261222-103944_lpvice_phase9_swap/`（首次实机第 1 轮）
  - `logs/raw/20261222_prev_panic_5H9_postmortem/`（Panic_5H9 证据/骨架）
  - `logs/raw/20261222-212427_wp9b2_lpvice_head/`、
    `logs/raw/20261222-212632_wp9b2_lpvice_head2/`（实机第一路非 panic 异常）
  - `logs/raw/20261222-214208_wp9b2_lpvice_order0_hp250_r1/`（order0 panic 证据）
- 大转储（保留外部路径，不入 git）：`Panic_5H9…`、`Panic_P22K1R6VJ66CJ89R2QG0…`
  位于 `/mnt/huge_data/...`（sha256 见对应阶段报告/证据目录）；PT 环在 vmcore 内。
- LpVice 已恢复 Linux 健康（无残留 BootNext/swap 正常）；具体机器事实/日志只在 real 仓。

---

## 1. 阶段 9 已完成事项（新 PM 先读这一节建立全局）

### 1.1 阶段 9 升格与角色纪律

- 见 `Docs/vfs/vfs_0.2.3_phase9_lpvice_draft.md`：人类监制最终拍板/逐轮放行；PM 拆包、
  派单、复核、统一 commit、汇报；编码/测试/复核必须是不同 subagent 会话；子代理不
  git add/commit；实机操作只由测试组会话执行；每轮结束向人类监制汇报等待放行。
- 阶段 9 原机制口径/判据见 `Docs/vfs/vfs_0.2.3_execution_plan_draft.md` 阶段 9。

### 1.2 9C：inode 销毁公共不变量与生命周期根治（已提交 `490520b5`/`0a58f933`）

- 不变量声明：`src/include/vfs/vfs_types.h`（gate 后不可复活/新增 pin/borrow；
  private_file 计入 `i_count`；destroy 前 `tree.pages` 收口为空；违反带诊断 panic）。
- 统一计数：`content_host_t::refcount` 改 `uint64_t*`；INODE/BLOCK 指向 `inode_t::i_count`
  （uint64_t），`pure_mem_t`/`private_file_t` 指向自身 `own_refcount`；最后归零者唯一
  触发销毁；`vfs_inode_try_get` 防 `I_FREEING` 复活；`inode_hash_find` 改 try_get；
  `vfs_inode_get` 遇 I_FREEING panic。
- fail-closed：`ummu_chunk_release` SWAPPED 还槽失败返回负 errno 保留记录（移除
  `released_slot_unreturned`）；`tmpfs_pages_release_all` 返回 int/remaining，
  `tmpfs_destroy_inode` 校验不变量并 `panic_v2`；各调用方不吞失败。
- 诊断：只读 kshell `ummu stat` / `ummu inode [ino]`（`src/memory/mem_kshell_commands.cpp`）。
- 未锁 walker：`vfs_stat/truncate/fallocate/statfs/swapon/readlink/chdir` 及 kshell walk
  补 `s_vfs_lock(shared)`；`ummu_bind` 先 `host_ref` 后 `range_ok`；`private_file_release`
  失败 fail-fast。
- 锁纪律：`Docs/LockDiscipline.md` 已同步 `g_bdev_table_lock > i_lock`、
  `inode_hash::lock > i_lock`、`i_lock > host.lock` gate、统一计数等。
- 回归：`tests/host/inode_lifecycle_host_test.cpp` 71/71，全宿主测试绿。

### 1.3 9D：实机驱动/看门狗加固（real 仓 `a3fc011`）

- `scripts/lpvice_phase9_swap.py`：清理判定改「本轮自建对象增量/归属归零」+ 有界
  settle；失败分类（`FAIL_ASSERT/FAIL_RESIDUAL/WATCHDOG_TIMEOUT/SPDB_LOST/PANIC_DETECTED/
  ENV_FAIL`）；`rounds` 状态机化保存部分结果；异常有界 reset 回 Linux/拉日志；
  `SPDB_IFACE` 配置化；清理名单对齐；selftest 9/9。
- **归属解析对齐（已修）**：驱动 `parse_ummu_ownership` 现解析真实 `ummu inode`
  明细的 `nlink/swapped`，按 ino 去重，`unlinked_inodes>0` 即 FAIL_RESIDUAL；
  selftest 15/15（real 仓本地改动，PM 统一收口提交）。

### 1.4 9B-O：故障可观测性（已提交 `3fe4b098`）

- `termination_record_t` 增 `kill_tag`（静态字面量指针）+ `kill_why`（负 errno/分类码）
  + `reserved2`（sizeof=40）；`user_fault_kill`/`from_uctx`/`ummu_fault_kill_current`
  记录；`proc_report_termination` fault 行尾追加 `tag=%s why=%d(%s)`；`[USER-FAULT]`
  行尾追加 tag/why；新增 `termination_report_host_test` 5/5。
- 已验证：`u4_fault`→`UD-user why=0`；`u4_pfault`→`PF-user why=-14(EFAULT)`。

### 1.5 9B-2：`utlb_invalidate: deadline exceeded` 根因、修复与 A/B（已提交 `c570c21c`）

- **根因（KVM 11 次 4 panic + LpVice order0 首轮 panic 交叉验证）**：
  `usys_mm.cpp` 的 `do_munmap`/`brk_shrink` 在 `vm->lock` 写锁（IF=0 irq-save）内调用
  `ummu_interval_teardown_sweep → ummu_proxy_sweep_holes`；order0 90MiB≈23040 chunk 的
  `O(N²)/kBatch=32` 清扫 >500ms，期间同核 IF=0 无法递送 `IPI_RETURNABLE`，sender
  反复 BUSY/超时直到 `tlb_invalidate_execute` deadline（500ms+nproc×1ms）panic。
- **修复**：`do_munmap`/`brk_shrink` 锁内只 `erase_interval`，锁外做 teardown_sweep
  （临时 host 引用保活）；`ummu_proxy_sweep_holes` 改单调 cursor O(N) + rmap 覆盖合并；
  `returnable_ipi_send` 用 `cmpxchg16b` 原子读 128-bit 槽/超时重检/清槽 CAS 重试
  （修潜在撕裂读/槽残留 bug）；保留 `AddresSpace.cpp` 诊断观测与 panic `will` 字段。
- **KVM A/B（order0，4×90MB swap_islands，各 9 轮，同一 boot cfg）**：
  - A（`3fe4b098`+order0）：7/9 PASS，**2/9 `utlb_invalidate: deadline exceeded` panic**
    （pending=0x4/0x10）；
  - B（`c570c21c`+order0）：**9/9 PASS，0 panic**，无 ISLAND_FAIL/anon/cow/shared
    mismatch，swapcheck 全 ok=1；未见回归。
  - 注意：B 无 panic，因此诊断 `cX:at=...` 输出路径未在 A/B 中实际触发（代码已编译/
    打包）；A/B 仅 KVM，未重跑 LpVice。
- LpVice 第二路 order0 曾抓到同一 panic vmcore（`Panic_P22K1R6VJ66CJ89R2QG0`，sha256
  见 real 仓证据；postmortem stage0/2 ok、PT 环已使能但全解缺 libipt），修复后**尚未**
  在 LpVice 重跑验证。

---

## 2. 剩余待完成项（按优先级）

> 新 PM 接手后先与人类监制确认优先级与放行；以下项全部闭环前阶段 9 不判 pass-after。

### P0-1：9B-1 运行期静默数据损坏（**2026-12-24 已定位并修复，KVM + LpVice 均已验证**）

> 进展：E4 抓到正常 xctl 即存在真实 MMIO doorbell 回退 + 整环 `CQE_DUP`；E5 将
> `sq_dorbell_write` 移入 `sq_lock` 后 xctl 两计数归零、order3 8/8 PASS（基线首轮
> 即 4 岛 PARK）。根因/证据链见 `vfs_0.2.3_phase9_9b1_evidence_chain_draft.md`
> §4.5–§4.6 与 `vfs_0.2.3_phase9_9b1_diagnosis_draft.md` §4.6–§4.7。
> 后续 orphan inode 根因已闭环（E6，§7.6）：task name 缓冲 UAF（`RBTree::insert`
> 按值拷贝，commit `a31efe4b`）、private_file borrowed alias 延迟退休泄漏（commit
> `03e31968`）、dcache 同键唯一化/摘链加固（commit `30b71793`）。修复组合 KVM
> 30/30 完整轮次、LpVice 4/4 轮通过（证据索引见 §9）。
> 遗留：PRP list 形状缺陷/CQE 代次校验/slot owner 加固另立 WP；KVM 基线偶发 wait
> hang 另立诊断 WP。

- 现象：
  - KVM 当前 HEAD（`3fe4b098` 及之前）`swap_islands` order3 生产形态 5 轮中 2 轮失败：
    `anon_mismatch`（r1 岛2 page253/岛3 page809）、`cow_mismatch`（r4 岛3 page119 读 0），
    均为用户校验失败 `exit_group(7)`，不是 fault，故 9B-O 的 `tag/why` 不触发；
  - LpVice 第一路（当前 HEAD `3fe4b098`，order3）也出现 `shared_mismatch`（两轮）；
  - 宿主确定性单线程 order3 换出/换入逐页测试全过（`phase5_mem_wiring_host` 214、
    `swap_engine_host` 346）→ 缺陷在运行期多岛并发/fault/swapin/kswapd/teardown/TLB
    交互侧，不是单 chunk 存储读写。
- 证据：`/tmp/opencode/wp9c3-islands-kvm-order3-r{1..5}/`、
  `/tmp/opencode/wp9c3-evidence/islands-order3-r*.log`（`/tmp` 可能被清理，必要时先归档）；
  LpVice 证据见 §0 real 仓 raw 目录。
- 下一步建议：先做隔离诊断（只跑 verify 岛 vs 加 exit/borrow；开关 kswapd；在
  swapout/swapin/COW/munmap 关键点加轻量事件序列；或复核组只读分析多岛并发路径）；
  注意 9B-2 修复后是否仍复现（先用当前 `c570c21c` 重跑 KVM order3 5+ 轮确认基线）。

### P0-2：LpVice 第一路三项非 panic 异常（独立文档 `cf5eef53`，未定位）

详见 `Docs/vfs/vfs_0.2.3_phase9_anomalies_draft.md`：
1. `shared_mismatch`（共享 tmpfs 校验失败，exit=7）；
2. `swapstat`/`swapcheck` 计数不一致（`8616/2088297` vs `8620/2088272`，且 `swapcheck ok=1`）；
3. `wait` 160s 超时 + SUT 失联需人工复位（无 panic/vmcore，kshell 日志 0 字节）。
- 证据：`real_mechain_test/logs/raw/20261222-212427_wp9b2_lpvice_head/`、
  `logs/raw/20261222-212632_wp9b2_lpvice_head2/`。
- 下一步：9B-2 修复后 LpVice 重跑观察是否变化；`shared_mismatch` 与 P0-1 合并分析；
  计数不一致先确认观测竞态 vs 真实账目；`wait` 卡死若仍复现另立诊断 WP（看门狗/`SUT_STATE`）。

### P0-3：9B-2 修复后的实机验证（尚未做）

- KVM A/B 已通过（0/9 panic），但 LpVice 尚未用 `c570c21c` 重跑；需按阶段 9 实机流程
  做**有界定向验证**（可先 order0 临时镜像或当前 HEAD 高压力）：确认 `utlb_invalidate`
  panic 不再出现，记录换出/换入/kswapd/swapcheck；若仍复现立即保留 vmcore/日志。
- 实机操作需人类监制放行/可人工复位；驱动用 `scripts/lpvice_phase9_swap.py`（已提交
  `a3fc011`），原始产物只留路径不入 git。
- 诊断设施保留：`AddresSpace.cpp` 的 `cX:at=...` panic `will` 字段与
  `returnable_ipi_send` 诊断计数；若 B 再 panic 可据此看 BUSY/超时分布。

### P0-4：阶段 9 实机验收（9E）——**2026-12-24 实机 4/4 轮 PASS，待人类监制最终签字**

- 判据（执行规划阶段 9）：LpVice 连续 ≥3 轮（含混合压力 + 并发 teardown/kill）全完成；
  最终轮无 PANIC/`panic.reset`、看门狗无挂断超时；`meminfo/vmstat/swapstat/swapcheck`
  对账一致、数据校验和一致、无泄漏/UAF/死锁/丢唤醒；panic 均经 postmortem 打捞分析
  修复回归；报告与原始日志归档 `real_mechain_test`；`swapoff`/TRIM 仍不在本刀。
- 实机结果：主树 `30b71793` 镜像在 LpVice 连续 4 轮（mixed/borrow/exit + kill/teardown）
  全部 PASS；每轮 cleanup 后 `unlinked_inodes=0/owned_residual=0/inflight=0/io_pool=0`，
  `swapcheck ok=1`，数据校验一致，无 PANIC/看门狗超时/PF/orphan（证据索引见 §9）。
- 驱动 `parse_ummu_ownership` 已按真实 `ummu inode nlink/swapped` 明细收紧解析
  （real 仓 `scripts/lpvice_phase9_swap.py` 及自测，未提交前由 PM 收口）；验收口径为
  「本轮自建对象增量/归属归零」而非全局 `swapped_chunks==0`。
- 每轮人类监制放行；失败/panic 先保留证据再修；不得伪造结果。
- 收尾：real 仓阶段 9 报告/证据索引待归档；kernel 侧执行计划/稳定性台账待更新结果指针。

### P1：PT 全解 / libipt（可选但已归档证据）

- `dev_tools/postmortem/pm-pt.cpp` 包级 PT 解码依赖 Intel libipt（`pt_pkt_*`）；
  `dev_tools/postmortem/CMakeLists.txt` 找不到 `LIBIPT_ROOT` 时不构建 `pm-pt`，
  stage4 如实写 unavailable。libipt 不在 pacman/AUR，需本机源码构建后用
  `-DLIBIPT_ROOT=<libipt 构建目录>` 配置；路径不进仓库（宪法 §7.8）。
- 已保留的 PT 原始环在 LpVice order0 panic 的 vmcore 内（`/mnt/huge_data/...` 路径见
  real 仓报告）；若需要指令级 trace 再补构建 libipt 解码；不是当前根因结论瓶颈。

### P1：文档/证据收尾

- `real_mechain_test` 阶段 9 markdown 报告尚未编写：需包含时间线、各轮结果、panic
  事件/根因/修复、异常三项、证据路径索引（原始日志/转储不入 git 但留路径/sha256）、
  未决项；由测试组整理、PM 复核提交。
- kernel 侧：`vfs_0.2.3_execution_plan_draft.md` 阶段 9 状态、
  `vfs_stability_ledger_draft.md` §5、`vfs_0.2.3_gap_survey_draft.md`（如相关）在最终
  验收后更新为结果指针（不含机器事实）；`vfs_0.2.3_phase9_lpvice_draft.md` 可同步
  9C/9B-2 状态。
- 原始产物按设计方口径**不入 git**；只提交脚本/配置/报告索引等自有文件；清理运行
  副产物（`__pycache__` 等）。

---

## 3. 新 PM 快速起手指引

### 3.1 必读文档索引（按顺序）

1. `Docs/CONSTITUTION.md`（纪律红线/§3.3 锁/§7.4 bisect/§7.8 仓库分工/§八 入口）
2. 本文
3. `Docs/vfs/vfs_0.2.3_phase9_lpvice_draft.md`（角色/9A–9F/门禁）
4. `Docs/vfs/vfs_0.2.3_execution_plan_draft.md` 阶段 9（原判据/边界）
5. `Docs/vfs/vfs_0.2.3_phase9_anomalies_draft.md`（实机第一路三项异常）
6. `Docs/vfs/vfs_0.2.3_research_draft.md`、`Docs/vfs/vfs_0.2.3_gap_survey_draft.md`
7. `Docs/MemoryManagement/{swap_design_draft.md,swap_engine.md,content_tree_draft.md,swap_engine_test_draft.md}`
8. `Docs/LockDiscipline.md`（锁序/登记）
9. `Docs/vfs/vfs_0_2_0_wbs_draft.md` §4（子代理指挥协议）、
   `Docs/vfs/vfs_stability_ledger_draft.md` §5
10. `Docs/ravenfs/kshell_rfs_trimmed_execution_plan.md` §0（PM/编码/测试/复核隔离范式）

### 3.2 关键代码索引

- inode 不变量/生命周期：`src/include/vfs/vfs_types.h`、`src/include/vfs/inode.h`、
  `src/vfs/object.cpp`、`src/vfs/inode_hash.cpp`、`src/vfs/inode_host.cpp`、
  `src/vfs/private_file*.cpp`、`src/vfs/writeback.cpp`
- 未锁 walker 补锁：`src/vfs/open.cpp`、`src/vfs/namespace.cpp`、`src/vfs/cwd.cpp`、
  `src/user/kshell_proc_commands.cpp`、`src/vfs/kshell_fs_commands.cpp`、
  `src/kshell_v2/kshell_v2_screen.cpp`
- UMMU/swap/清扫：`src/ummu/ummu.cpp`、`src/ummu/chunk_release.cpp`、
  `src/ummu/kswapd.cpp`、`src/ummu/swap.cpp`、`src/include/ummu/{host.h,ummu.h,chunk.h,swap.hpp}`
- tmpfs 销毁收口：`src/fs/tmpfs/{pages.cpp,inode.cpp}`、`src/include/fs/tmpfs/tmpfs_pages.h`
- 9B-2：`src/user/usys_mm.cpp`（`do_munmap`/`brk_shrink`）、
  `src/arch/x86_64/Interrupts/x86_ipi_send.cpp`、
  `src/memory/arch/x86_64/AddresSpace.cpp`、
  `src/memory/arch/x86_64/AddresSpace_lowhalf.cpp`
- 9B-O 可观测性：`src/include/Scheduler/process.h`、
  `src/arch/x86_64/Interrupts/user_fault.cpp`、
  `src/arch/x86_64/Interrupts/ummu_fault_terminal.cpp`、`src/user/proc_report.cpp`、
  `src/user/group_terminate.cpp`
- kshell 诊断：`src/memory/mem_kshell_commands.cpp`（`ummu stat/inode`）、
  `src/kshell_v2/kshell_v2_help_texts.cpp`
- 压测程序/驱动：`userland/0.1/apps/swap_islands/main.cpp`、
  `real_mechain_test/scripts/lpvice_phase9_swap.py`（+ `test_lpvice_phase9_swap_selftest.py`）、
  `real_mechain_test/machines/lpvice/phase9_swap.json`

### 3.3 验证入口（按需，先读对应脚本/文档）

- 构建：`scripts/build_image.sh --out-dir /tmp/opencode/...`（唯一合法入口；g++/Ninja）
- 宿主测试：`make -C tests/host run_<name>`（关键：`run_vfs_host`、`run_tmpfs_host`、
  `run_inode_lifecycle_host`、`run_termination_report_host`、`run_phase4_release_host`、
  `run_phase5_mem_wiring_host`、`run_phase6_concurrency_host`、`run_phase7_kswapd_host`、
  `run_phase8_stress_host`、`run_ipi_send_host`、`run_swap_engine_host` 等）；
  跑完清理 `src/**/*.o` 再 `dev_tools/hygiene-check/check.py`。
- TCG 冒烟：`scripts/run/tcg-trace.sh --outdir ... --timeout 90` → `RESULT=BOOT_OK REASON=MATCH`
- TCG/KVM 压力：`scripts/run/run-ci.sh --accel tcg|kvm --timeout 180 --keep --outdir ... --cmd swapstress --cmd swaptest --cmd kswapdtest ...`
- KVM order0 A/B 配方（测试组用，临时 worktree，不改主树）：
  - 建 worktree 基于目标 commit，仅改 `src/ummu/ummu.cpp` 的 `g_anon_max_order = 0`；
  - boot cfg 需 `kshell.frontend=2`、`spdb.nic.driver=e1000e`（QEMU driver）、
    `spdb.tester.mac=52:54:00:00:00:02`、`vfs.kshell.max_pages=65536`、
    `vm.watermark.low_pct=95/high_pct=96`、`panic.dump=0/finish=HALT`（或按驱动需求）；
  - 用 `/tmp/opencode/wp9c3-drive_islands_stats.py` 或等价 KVM 驱动跑 `swap_islands` 4×90MB；
  - 每轮确认 `probe help ok`、有 `ISLAND_*` 输出/换出；命中 panic 保存 serial/驱动日志。
- LpVice 实机（需人类监制放行/可人工复位）：机器 profile 管线
  `real_mechain_test/scripts/build_sparrow_image.sh lpvice` →
  `deploy_sparrow_esp.sh lpvice --apply`；驱动 `scripts/lpvice_phase9_swap.py`；
  `panic.dump=1`、`panic.finish=RESET`；原始日志/转储不入 git 仅留路径。
- 门禁：`dev_tools/fpu-vector-check/check.sh`、`dev_tools/hygiene-check/check.py`；
  commit 粒度/消息按宪法 §7.1–§7.4（what/why/ref + 设计方反馈原文）。

### 3.4 建议的下一批 WP（直接可派）

1. **复核组（只读）9B-1 诊断**：分析 KVM order3 `anon/cow/shared mismatch` 与 LpVice
   `shared_mismatch`；先确认当前 HEAD `c570c21c` 重跑 order3 是否仍复现；给最小实验/
   修复方向。
2. **测试组 9B-1 隔离实验**：当前 HEAD KVM order3 5+ 轮；必要时只 verify 岛/关 kswapd/
   加事件序列；与 9B-2 修复后对照；保存日志路径。
3. **测试组 9B-2 实机验证**（人类放行后）：LpVice 当前 HEAD 有界定向验证 utlb panic
   消失；若仍复现保留 vmcore/日志。
4. **测试组/编码组 9E 前准备**：对齐 `ummu stat` 归属输出与驱动 `parse_ummu_ownership`；
   补阶段 9 报告索引；准备 9E 连续轮验收脚本/看门狗。
5. **验收后**：更新 execution_plan/stability_ledger/gap_survey；提交报告索引；宣布
   阶段 9 通过或如实记录未完成原因。

---

## 4. 风险与陷阱（踩过的坑）

- **不要重复 A/B 构建错误**：KVM order0 镜像必须带正确 `--boot-cfg`（缺 SPDB 前端会
  每轮 4min `probe_help` 超时白跑）；先 1 轮确认 `probe help ok` 再批量。
- **`/tmp/opencode` 证据是临时的**：关键日志/结论及时写进 real 仓报告/索引或保留路径；
  不要只留在 `/tmp`。
- **LpVice 实机复位可能失败**：看门狗/驱动 reset 失败时需人类监制人工复位；每轮有界、
  SPDB 失联立即停；不要留下机器状态不明。
- **real 仓大量既有用户未提交文件**：不得回退/删除/提交；只 add 阶段 9 自有脚本/报告。
- **原始日志/转储/机器事实不入 git**（设计方口径）；kernel 仓不得写 MAC/IP/序列号/分区
  等机器数据；跨仓引用用路径 + commit 短哈希。
- **PT 全解依赖 libipt**：`pm-pt.cpp` 用 `pt_pkt_*`；需外部构建 libipt 并设
  `LIBIPT_ROOT`，路径不进仓库；否则 stage4 只能 unavailable。
- **`ummu stat` 输出与驱动 parser 尚未对齐**：9E 前必须处理，否则归属判定回退增量，
  可能被 root tmpfs 合法换出干扰。
- **9B-2 诊断设施是长期可观测性**（设计方要求保留）：不要删除 `AddresSpace.cpp` 的
  `will` 诊断字段与 `returnable_ipi_send` 计数；若精简需人类监制批准。
- **阶段 9 未验收前不要写“通过”**：必须如实记录失败/未完成原因；最终验收需人类监制
  签字/放行。
- **顶层卫生**：不提交 `outsbmodules/gnu-efi` dirty、源码内构建产物；宿主测试产物清理。

---

## 5. 交接时仍待人类监制/新 PM 确认的点

1. 9B-1 诊断/修复路线（先复现还是直接复核代码）与优先级。
2. 9B-2 修复后 LpVice 实机验证是否立即开（需人工复位兜底）。
3. PT/libipt 是否本轮补构建解码，或仅归档原始环。
4. 阶段 9 最终验收前是否允许先用当前 `c570c21c` 重跑 LpVice order0/生产形态做回归观察。
5. 文档/台账收尾范围与最终验收报告格式（real 仓报告由测试组整理、PM 提交）。

---

## 6. 关键证据/文档路径速查

- kernel 文档：`Docs/vfs/vfs_0.2.3_phase9_lpvice_draft.md`、
  `Docs/vfs/vfs_0.2.3_phase9_anomalies_draft.md`、
  `Docs/vfs/vfs_0.2.3_execution_plan_draft.md`、
  `Docs/vfs/vfs_0.2.3_research_draft.md`、`Docs/vfs/vfs_stability_ledger_draft.md`、
  `Docs/LockDiscipline.md`
- kernel 提交：`c570c21c`（9B-2）、`cf5eef53`（anomalies doc）、`3fe4b098`（9B-O）、
  `0a58f933`（9C）、`490520b5`（invariant）、`72abc173`（升格）
- real 仓：`scripts/lpvice_phase9_swap.py`、`scripts/test_lpvice_phase9_swap_selftest.py`、
  `machines/lpvice/phase9_swap.json`（commit `a3fc011`）；证据 raw 目录见 §0；
  `/mnt/huge_data/` 下 vmcore/postmortem 路径见对应报告/证据目录
- 临时 KVM 证据（`/tmp/opencode`，可能被清理）：`wp9c3-*`、`wp9b2ab-*`、`wp9b2b-*`、
  `wp9c3-evidence/`
