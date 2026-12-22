# VFS 0.2.3 阶段 9（LpVice 实机 swap 压测）— 独立阶段执行草案

> 草案 — 2026-12-22。**这是 draft，不是契约；未过编译 / 未过测试 / 未冷却。**
> 升格依据：2026-12-22 设计方决定——阶段 9 不再由单个会话“一把梭哈”做完，
> 而是**独立成一个阶段**，采用 **PM 指挥 + 人类监制**，编码 / 测试 / 复核分属不同
> subagent 会话。原阶段 9 的机制口径、判据与仓库分工仍以
> `vfs_0.2.3_execution_plan_draft.md` 阶段 9 为准，本文只规定**怎么推进、谁来做、
> 怎么判、何时必须停下来给人类监制看**。
>
> 基线：kernel `HEAD = a16d22d9`；real_mechain_test `HEAD = b091366`（阶段 9 驱动/
> 证据尚未提交，见 §4）。本文所有机器事实只引用 `real_mechain_test` 路径，不把
> MAC / 序列号 / 分区号 / IP 等写入 kernel 仓（宪法 §7.8）。

---

## 0. 一句话

**阶段 9 升格为独立阶段：PM 拆包派单、人类监制放行；编码组、测试组、复核组必须是
不同 subagent 会话；每轮结束先向人类监制汇报，未放行不得自动进入下一轮。**

---

## 1. 角色与团队隔离（硬纪律）

沿用 `Docs/ravenfs/kshell_rfs_trimmed_execution_plan.md` §0 与
`Docs/vfs/vfs_0_2_0_wbs_draft.md` §4 的协议，并补充阶段 9 实机场景：

| 角色 | 职责 | 禁止 |
|---|---|---|
| **人类监制（设计方）** | 最终决策、验收签字、接受/返工/缩小范围、范围与接口变更；审阅每轮 PM 简报后放行下一轮 | 不在未看到原始证据前被口头“应该过了”说服 |
| **PM（主会话）** | 拆工作包、写 WP brief、冻结 allowlist/接口、调度 subagent、复核证据、统一 commit、向人类监制汇报 | 不自己一把梭哈写全部代码；不自己既编码又判绿；不在人类监制放行前宣布阶段 9 通过 |
| **编码组（独立 subagent 会话）** | 只改 allowlist 内的生产代码 + 必要注释/回归测试源码 | 不改测试判定脚本；不判 PASS；不 git add/commit；不碰实机 |
| **测试组（独立 subagent 会话）** | 只写/跑宿主与运行期测试、实机驱动/看门狗、记录原始输出、判 PASS/FAIL；维护 `real_mechain_test` 阶段 9 脚本/报告/日志 | **不改生产代码**；发现 bug 只出报告；不自行提交 |
| **复核组（独立 subagent 会话）** | 只读代码/文档/证据，按契约与判据挑问题（尤其 panic 根因、槽占用、竞态、锁序） | 不边审边改；不替编码组给修复方案细节以外的结论 |

补充硬约束：

1. **编码组与测试组必须是不同的 subagent 会话**；测试组拿到 merge 前的树 +
   已构建产物。测试失败由测试组交「用例编号 + 期望 + 实际 + 原始日志片段」，
   编码组修，测试组复跑。
2. **任何 panic 根因结论必须经复核组/人类监制确认**，不能由编码组自述“已修复”
   直接关单。
3. **实机操作（SSH / 部署 / BootNext / reboot / reset）只允许测试组会话执行**；
   编码组只做代码与宿主/TCG/KVM 验证，不碰 LpVice。
4. **提交权在 PM**：子代理不 git add/commit；PM 复核 diff 与证据后统一提交。
   panic 修复与最终验收结论的提交前，PM 必须先向人类监制汇报并获确认。
5. **每轮 PM 汇报格式**（人类监制据此放行）：
   - 本轮 WP / 会话 ID / 交付文件；
   - 实际运行的命令 + 关键输出尾部（未跑就写未跑）；
   - 新发现/根因/风险/未决问题；
   - 下一轮建议与需要人类监制拍板的点；
   - 明确写「等待人类监制放行」——**不得自动连续跑下一轮**。

---

## 2. 阶段拆分（工作包 / 会话粒度）

> 每个工作包 = 一次独立 subagent 会话；PM 写 brief，交付按
> `vfs_0_2_0_wbs_draft.md` §4.3 格式。编码与测试分开。

### 9A 现状复核与证据归档（当前已完成复核；归档未完成）

- 内容：复核阶段 9 已发生的事件、kernel 已提交改动、`real_mechain_test` 未提交
  驱动/配置/原始日志/panic postmortem；确认 LpVice 与 PSLaptop 当前状态。
- 当前状态（2026-12-22）：
  - 复核已完成（结论见 §4）；kernel 侧 5 个阶段 9 commit 已提交。
  - `real_mechain_test` 侧 `scripts/lpvice_phase9_swap.py`、
    `machines/lpvice/phase9_swap.json`、`logs/raw/20261222-103944_lpvice_phase9_swap/`、
    `logs/raw/20261222_prev_panic_5H9_postmortem/` **均未提交**；阶段 9 markdown
    报告未生成。
  - LpVice 在 10:40 失败后未执行 reset，当前停留在 SparrowOS 还是已回 Linux
    **待测试组确认**（需人工/测试组按机器流程恢复并记录）。
- 完成判据：证据清单与路径由 PM 归档到 `real_mechain_test`（测试组负责文件，
  PM 复核提交）；两机状态有明确记录。

### 9B `Panic_5H9` 根因闭环（阻塞验收）

- 事实（来自 `real_mechain_test/logs/raw/20261222_prev_panic_5H9_postmortem/`）：
  2026-12-22 07:58:47–07:59:43 CST 的 vmcore；`#PF` 于 `ksetmem_64`
  （`wheels.asm` `rep stos`），`cr2` 为 GOP framebuffer 基址
  （`0xffff800040000000`）；`report.md` §6 结论为空，**根因未书面定论**；
  对应 panic 镜像早于 `b5322728`（不含 `release_deferred_pt_pages`）。
- 任务：
  1. 复核组：基于现有 stage/facts + `b5322728`/`d3daf375` diff + 相关代码走查，
     判断 `Panic_5H9` 是否被 `b5322728`（页表页释放/父项清理/TLB 顺序）覆盖；
     若证据不足，给出需要的补充证据/复现实验（例如 PT decode 工具链、专项
     TCG/KVM 压测），不靠猜测结案。
  2. 编码组：仅按复核组/PM 冻结的修复点改代码；补可长期防退化的回归测试。
  3. 测试组：独立复跑构建/宿主/TCG/KVM 回归；若需要实机复现，按 §3 门禁执行。
- 完成判据：根因书面结论 + 对应修复/回归证据 + 人类监制确认；若结论是“现有
  修复已覆盖但机理待证”，必须明确标注证据强度与残余风险。

### 9C 清理后 5180 槽占用调查与修复（阻塞验收）

- 事实：10:39–10:40 实机第 1 轮数据校验与换出/换入全部通过，但 cleanup 后
  `swapped_chunks=5180`、`free_slots_sum=2091971`（`usable=2097151`），
  `swapcheck` 位图/计数自洽，`rm` 前后数值不变；驱动 `cleanup_prefix` 无
  settle 窗口直接断言非零并抛异常。
- 任务：
  1. 复核组/测试组先做**只读诊断**：定位 5180 个占槽属于哪类宿主/inode/chunk
     （tmpfs shared/cow、private、anon 等），区分：
     - 内核真缺陷（`tmpfs_unlink` → `vfs_inode_try_destroy` 被引用/`private_files`/
       `host.refcount`/kswapd 快照挡住；`tmpfs_pages_release_all` 跳过
       `borrow_count/pin/kOnDma/faulting` 或 `-EAGAIN` 返回留下 chunk）；
     - 驱动无等待窗口/时序（异步销毁或快照引用延迟释放）。
  2. 测试组：在 TCG/KVM 补「含 SWAPPED 页的 tmpfs 文件直接 unlink 后
     `swapped_chunks==0`」回归用例（现有 `swapstress` 清理多为 truncate 后 unlink，
     缺这条覆盖），并先验证该用例在基线是否复现。
  3. 编码组：按确认的根因修复（如属内核缺陷）；保持锁序与 `LockDiscipline.md`
     同步（若涉及锁）。
  4. 测试组：独立复跑回归并给出 PASS/FAIL 与原始输出。
- 完成判据：只读诊断给出归属结论；修复 + 回归测试经测试组独立判绿；或证明
  5180 属驱动断言问题并修正驱动后重跑一致。

#### 9C-不变量：inode 销毁公共不变量（2026-12-22 人类监制拍板）

> 设计方口径：inode unlink/destroy 必须具备原子性与互斥性，销毁 gate 通过后
> 外部 content_tree 访问不能再把 `pin_count` 翻上去；`private_file_t` 计入
> inode 级引用计数；unlink 后引用归零进入 destroy 时若 `borrow_count` 不全为 0，
> 应视为不变量破坏并 assert/panic。契约文本已写入
> `src/include/vfs/vfs_types.h`（inode 销毁公共不变量）。

**不变量（进入 `destroy_inode` 前必须满足）：**

1. 引用归零且不可复活：`i_count == 0`、`i_nlink == 0`、`i_flags & I_FREEING`、
   `i_private_files.empty()`、`host.refcount == 0`、`host.dying == 1`；gate 后
   inode_hash/dentry/file/private_file/kswapd/writeback 等外部入口均不得再取得
   inode/host 引用或新增 `pin_count/borrow_count`。
2. `private_file` 计入 inode 级引用：`private_file_t` 创建时 `vfs_inode_get(source)`、
   finalize 时 `vfs_inode_put(source)`（现状已如此）；`borrow_count > 0` ⇒
   `i_count > 0`，故 destroy 时全部 chunk `borrow_count == 0`。
3. content_tree 收口：destroy 结束时 `tree.pages` 为空——RESIDENT 帧归还 FPA、
   SWAPPED 槽归还 storage、BORROWED alias 已退休；无 `pin_count/borrow_count/busy`
   残留，无 `released_slot_unreturned` 静默丢槽。
4. 违反 1–3 = 内核不变量破坏：带诊断 fail-fast（assert/panic），禁止静默
   delete inode 或丢弃槽位。

**已发现的当前代码缺口（9C 复核，待修）：**

- **引用获取 vs 销毁竞态**：`vfs_inode_try_destroy()` 在 `i_lock` 内检查
  `i_count==0` 并置 `I_FREEING`，释放 `i_lock` 后才 `inode_hash_remove()`；
  窗口内 `inode_hash_find()` 可在 `g_inode_hash.lock` 内 `vfs_inode_get(hit)`，
  而 `vfs_inode_get()` 不检查 `I_FREEING` → `i_count` 0→1 复活，随后 inode
  被 delete（UAF）。需审计所有 inode/dentry/host 指针获取入口并统一协议
  （含锁序与 `LockDiscipline.md` 同步）。
- **SWAPPED 归还失败仍删记录**：`ummu_chunk_release()` 在
  `swap_engine_release_slot_for_area()` 失败时仍 `delete c` 并返回 0，只标
  `released_slot_unreturned`；`release_chunk()` 不检查该状态 → 槽静默丢失。
  需改为 fail-closed（返回负 errno、保留记录，禁止“记录删了槽没还”）。
- **销毁收口无强制校验**：`tmpfs_pages_release_all()` 返回 void，
  `release_all_ge()` 不返回剩余数；`-EAGAIN`/残留 pin/borrow/busy 时仍可能
  继续 `delete inode`。需统一收口接口（如返回 int/remaining），在 destroy
  前校验 `tree.pages` 为空并按不变量 assert/panic。
- 9C 复核中“正常路径 pin/borrow 残留导致 5180 泄漏”的判断已按上述不变量
  纠正：正常不变量下 pin/borrow 必为 0；该检查降级为不变量断言，5180 更
  支持 root tmpfs 既有页被合法换出 + 驱动全局断言口径错误。

**工作包拆分：**

- **9C-I 复核组**：审计所有 inode/dentry/host 指针获取与引用增加入口
  （`inode_hash_find`、dcache lookup、file/private_file/kswapd/writeback 等），
  确认/收窄“引用获取 vs 销毁”竞态范围，给出锁序建议。
- **9C-II 编码组**：按拍板实现「引用获取与销毁互斥 + 销毁不变量断言/panic +
  SWAPPED 归还失败 fail-closed + 统一收口接口」；涉及锁序同步
  `Docs/LockDiscipline.md`；补宿主回归。
- **9C-III 测试组**：独立补 TCG/KVM 回归（含 SWAPPED 页 tmpfs 文件直接 unlink、
  并发 lookup/unlink、槽归还失败注入），并复核驱动增量断言口径。

### 9D 驱动 / 看门狗 / 证据链加固（测试组）

- 内容（全部在 `real_mechain_test`）：
  - `cleanup_prefix` 增加有界 settle/重试与明确的失败分类（真泄漏 vs 未结算），
    不把“暂未释放”与“永久占用”混为一谈；
  - 清理名单与实际文件命名对齐（cow 已自 unlink、churn 未跑时的 ENOENT 噪声）；
  - 异常路径必须：保存已完成轮次的数据/校验/计数到 summary、保存失败阶段与
    最后心跳/命令、有界清理残留进程/连接、**按机器流程 reset 回 Linux 并拉取
    远端日志/vmcore**（不再留下 SUT 状态不明）；
  - 看门狗超时/挂断与普通断言失败分开分类；超时证据（stage、最后心跳、未完成
    命令、spdb-status、daemon 尾日志）落盘；
  - 驱动脚本自身在 TCG/KVM 或干跑模式下验证（不依赖实机才能测逻辑）。
- 完成判据：复核组走查脚本逻辑无缺口；异常路径在受控条件下演练过（或给出可验证
  的最小演练证据）；PM 复核后提交到 `real_mechain_test`。

### 9E 实机重跑与验收（测试组执行；人类监制逐轮放行）

- 前提：9B、9C、9D 闭环并经人类监制确认；kernel 构建/宿主/TCG/KVM 全绿；
  镜像经机器 profile 管线构建部署；LpVice 状态已确认健康。
- 执行：
  - 预检（含 `swapstress` 碎片化多 interval 夹具）→ `swapon` 既有 Linux swap
    分区 → ≥3 连续轮（混合压力 + 并发 teardown/kill + borrow + churn 等，覆盖
    执行规划阶段 9 的压测形态）；
  - 每轮结束由测试组交原始输出与判定，PM 汇总向人类监制汇报；**人类监制放行
    后才跑下一轮**；
  - 出现 PANIC/`panic.reset`：按执行规划是**可挽回事件**——保存现场证据、
    拉 vmcore、`dev_tools/postmortem` 打捞、复核组/编码组定位修复、测试组回归，
    再重新部署重跑；回到 9B/9C 循环，不因一次 panic 宣布阶段 9 失败；
  - 仅 SPDB 链路崩坏等不可挽回情形允许停下，必须如实记录。
- 判据：沿用执行规划阶段 9 判据（连续 ≥3 轮全完成；最终轮无 PANIC/`panic.reset`、
  看门狗无挂断超时；计数器与 swap 存储对账一致、数据校验和一致；panic 均经
  postmortem 打捞分析并修复回归；报告与原始日志归档 `real_mechain_test`；
  `swapoff`/TRIM 仍不在本刀）。

### 9F 文档归档与收尾（PM）

- `real_mechain_test`：阶段 9 报告 + 原始日志/转储路径/校验和（测试组整理，
  PM 复核提交）；只提交阶段 9 自有文件，不碰用户既有未提交项。
- kernel 仓：`vfs_0.2.3_execution_plan_draft.md` 阶段 9 状态、
  `vfs_stability_ledger_draft.md` §5、`vfs_0.2.3_gap_survey_draft.md`（如相关）
  更新为结果指针，**不写机器事实**；PM 提交前经人类监制确认。
- 完成判据：两仓本地 commit 干净（仅本阶段自有文件）；人类监制签字验收或明确
  记录「阶段 9 未完成」的真实原因。

---

## 3. 每轮门禁（Definition of Done）

任何编码组/测试组交付进入下一跳前，PM 必须逐项复核：

- [ ] 改动是否只在 allowlist 内（越界即返工）
- [ ] 是否偷偷新增字段/错误码/ABI/锁；锁改动是否同 commit 同步
      `Docs/LockDiscipline.md`（宪法 §3.3）
- [ ] 清零≠构造、FPU 纪律、零标准库、负 errno 契约（宪法 §三）
- [ ] 编码组与测试组是否为不同会话；测试组是否真的独立复跑并贴原始输出
- [ ] 构建（`scripts/build_image.sh`）、宿主单测、TCG/KVM 门禁是否实跑
- [ ] `real_mechain_test` 证据是否落盘且路径可追溯；kernel 仓无机器事实泄漏
- [ ] commit 粒度：一个逻辑变更；message 写 what/why/ref + 设计方反馈原文
- [ ] 是否已向人类监制汇报并获放行

**实机轮次额外门禁**：每轮必须有人类监制放行记录；失败/panic 证据先归档再修，
禁止“先改代码再补证据”；禁止未确认根因就宣布修复。

---

## 4. 当前状态快照（2026-12-22 复核结论）

### 4.1 已完成

- kernel 仓 `HEAD = a16d22d9`，阶段 9 相关已提交 commit：
  - `d3daf375` kswapd CLOCK 二次机会轮次继续旋转（+ 宿主回归）
  - `b5322728` 空页表页延至 TLB ACK 后归还、先清父项再释放
  - `97f38dcb` `configs/boot.cfg.default` 显式登记 `vm.watermark` 默认值
  - `0b1dafc5` userland runtime 暴露 `user_argc/user_argv`
  - `a16d22d9` 新增 `userland/0.1/apps/swap_islands` 群岛压力程序
- 10:39–10:40 实机第 1 轮已真实触发换出/换入：`pswpout=26189`、`pswpin=19909`、
  `kswapd reclaimed_pages=26057`、`swapcheck ok=1`；4 个岛 anon/cow/shared/borrow
  与共享校验和全部通过；本轮无 PANIC/新 vmcore。
- `Panic_5H9` 的 vmcore 已拉取到 `/mnt/huge_data/phase9_prev_20261222/`，
  postmortem 骨架与 kernel ELF 已归档到
  `real_mechain_test/logs/raw/20261222_prev_panic_5H9_postmortem/`。

### 4.2 未完成 / 阻塞

1. **`Panic_5H9` 根因未书面定论**（见 9B）：`report.md` §6 空白；`b5322728` 是否
   覆盖该 #PF 未证实。
2. **清理后 5180 槽占用未定论**（见 9C）：swap 引擎位图/计数自洽地认为仍占用，
   `rm` 后不变；尚无逐 inode/chunk 归属证据。
3. **驱动异常路径缺口**（见 9D）：`rounds=[]` 丢轮次记录；失败后未 reset/拉取
   远端日志，LpVice 当前状态未知；`cleanup_prefix` 无 settle。
4. **证据未入库**：`real_mechain_test` 阶段 9 脚本/配置/日志/postmortem 未提交；
   无阶段 9 报告；kernel 规划/台账尚未更新阶段 9 状态。
5. **kernel 仓顶层残留**（非源码改动）：`spdbd_recover.pid`（stale）、
   `ksym_producer`、`host_tools/...` 未跟踪二进制、`outsbmodules/gnu-efi` dirty；
   不属阶段 9 源码，但需 PM 注意构建 manifest 的 dirty 计数。

### 4.3 验收判据对照（截至复核时）

| 判据 | 状态 |
|---|---|
| 连续 ≥3 轮（含混合压力 + 并发 teardown）全完成 | ❌ 第 1 轮在 cleanup 断言失败 |
| 最终轮无 PANIC/`panic.reset`、看门狗无挂断超时 | ❌/部分：本轮无 PANIC，但以驱动异常结束；此前有 `Panic_5H9` |
| 真实换出/换入（计数非零、SwapFree 变化） | ✅ 本轮观测到 |
| 数据校验和一致 | ✅ 本轮 4 岛 + 共享 + borrow 均过（但未写入 summary） |
| 计数器与存储只读对账一致 | ✅ 账目自身一致 |
| 全程无泄漏（槽归零） | ❌ 清理后仍占 5180 槽 |
| 并发 teardown/kill/槽耗尽/碎片化覆盖 | 🟡 预检 `swapstress all ok`；实机轮次未跑到 |
| panic 经 postmortem 打捞分析并修复回归 | 🟡 vmcore/骨架已归档，根因未定论 |
| 报告与原始日志归档 `real_mechain_test` | 🟡 原始日志已落盘但未提交；报告未生成 |
| 更新规划/台账 | ❌ 待 9F |
| `swapoff`/TRIM 不做 | ✅ 符合边界 |

---

## 5. 风险与止损

| 风险 | 止损 |
|---|---|
| 单会话一把梭哈导致 panic 根因未查清就继续堆改动 | 本升格文档强制 9B/9C 先闭环；编码组/测试组/复核组会话隔离；人类监制逐轮放行 |
| 编码组自判 PASS 或测试组改生产代码 | PM 复核会话归属与 diff；违反即返工 |
| 未确认根因就宣布修复/验收通过 | 根因结论必须经复核组与人类监制确认；证据路径必须可追溯 |
| 实机失败后 SUT 状态不明/残留进程 | 9D 要求异常路径 reset 回 Linux、拉取远端日志、有界清理 |
| 阶段 9 无限拉长 | 人类监制可按轮次决定接受/返工/缩小范围/暂停；每次汇报必须列出阻塞项 |
| 机器事实泄入 kernel 仓 | 遵守宪法 §7.8：kernel 只留机制/入口/指针，证据与机器数据只在 `real_mechain_test` |
| 顶层卫生与构建 dirty 计数混淆 | PM 在最终归档前清理/登记非阶段 9 残留；不把无关未跟踪项提交 |

---

## 6. 参考

- `Docs/vfs/vfs_0.2.3_execution_plan_draft.md`（阶段 9 原口径与判据）
- `Docs/vfs/vfs_stability_ledger_draft.md` §5
- `Docs/ravenfs/kshell_rfs_trimmed_execution_plan.md` §0（PM/编码/测试/复核隔离范式）
- `Docs/vfs/vfs_0_2_0_wbs_draft.md` §4（子代理指挥协议）
- `Docs/vfs/vfs_0.2.1_phaseA_review_draft.md`（PM 独立复盘范式）
- `Docs/CONSTITUTION.md` §3.3 / §7.4 / §7.8 / §八
- `real_mechain_test`：`scripts/lpvice_phase9_swap.py`、`machines/lpvice/phase9_swap.json`、
  `logs/raw/20261222-103944_lpvice_phase9_swap/`、
  `logs/raw/20261222_prev_panic_5H9_postmortem/`
