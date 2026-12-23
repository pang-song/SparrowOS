# VFS 0.2.3 阶段 9：9B-1 探查失败教训（草案）

> 草案 — 2026-12-23。**复盘记录，不是契约、不是 9B-1 根因结论。**
> 对象：2026-12-22/23 一轮 KVM 上针对 9B-1（order3 多 AS 静默数据损坏）的探查。
> 结论：**本轮未定位根因**；已停手，供下一轮独立 subagent 接手时避坑。

---

## 0. 一句话教训

> 探针没有先证明“只观测不改行为”，基线没有先钉死，实验一个接一个造镜像却没有
> 先做阳性对照与反证设计——结果烧掉大量时间和额度，只得到一堆**相互污染的证据**。

---

## 1. 本轮实际做了哪些实验、确认了哪些事实

全部实验构建于 **HEAD `2ec0615a`（代码等价 `c570c21c`，即 9B-2 修复后）**；
**没有**系统重跑原 9B-1 观测点 `3fe4b098`。原始证据目录（不入 git、仅磁盘路径）
在 `real_mechain_test/logs/raw/2026122{2,3}_wp9b1_*`。

### 1.1 可保留的事实（仍需独立复核）

1. **当前 HEAD 仍复现 9B-1**：双岛纯 anon（2×200MiB，无 cow/无大共享/无 exit）
   并发 swap 仍出现 `anon_mismatch` / 字符串或栈被破坏 / `#GP` / 挂起。
   单岛 400MiB 多次 PASS；多 AS 并发才高概率触发。
2. **fill 阶段结束时数据正确**：在 worker `fill_pages` 后、barrier/hold 前立即
   word0 预校验，4 轮全过；失配只在 hold 后 verify 出现（`ISLAND_VERIFY_START` 之后）。
3. **典型失配形态**：失败 32KiB chunk 的 offset0 正确，offset1..7 精确等于
   前一个 chunk 同偏移页 `pat(p-8)`（或全 0）；偶发跨岛 pattern、poison、
   字符串/栈被代码或 marker 覆盖。
4. **`ummu_chunk_map` 写完 PTE 后立即逐页 walk**：4/4 轮无 mismatch → 映射建立
   当时 PTE 物理地址正确。**不代表读取时刻 PTE/TLB 仍正确。**
5. **FPA order3 exact owner 检查**：5 轮无 `FRAME_ALIGN / DBLALLOC / BADFREE`
   → 未观察到 order3 帧双分配/错对齐/错释放。
6. **`fpck` 出现过 2/4 次 `WP9B1_SWAP_CK_BAD`**：swapout 前旧帧校验和 ≠
   swapin 后新帧校验和 → 该链路确实发生了数据变化。但 `fpck2`（加 swapout
   后旧帧复核 + slot 影子表）5 轮**未命中任何断言**，只出现失配/挂起 →
   仍不能区分旧帧被并发改写、槽被覆盖、读回不一致或采样未撞上。

### 1.2 被排除或被削弱的假说（注意保留置信度）

- **NVMe PRP list 页复用**：把 `max_hw_bytes` 钳到 4096/8192 仍失败；
  但未用阳性对照证明块层确实拆成 4K/8K 单页 I/O，结论只能算“疑似排除”。
- **TLB 补刷/整核 all-flush**：`diag-flush` 仍 1/4 失配，`diag-inv` 引入 3/4 挂起；
  但 all-flush 只覆盖 `utlb_apply_local` 命中 AS 槽的路径，未排除“槽/位图不一致
  导致脱靶假 ACK”的可能。
- **C1/C2 归属断言**（private_file 慢路径/COW 漏 `kOnDma`、swapout 提交不复核
  `pin/map_count`、`chunk_release` 释放不变量）：diag-c1c2 串口无命中，后续
  `printk` 为 ring-only、kglog 只做 strings 未正式解析，**不能当作完全排除**。
- **premature-free stale mapping**：quarantine 构建多数仍显示 `pat(p-8)` 而非
  poison，但 `diag-inq-r1` 出现过一次 `got=0xdeadbeefcafebabe`（id1 page=4472
  offset0）→ 存在至少一例旧帧被引用/引用被毒化帧的证据，不能整体排除。

### 1.3 未闭环的信息缺口（下一轮必须先补）

1. `3fe4b098` 与 `c570c21c` 的 order3 失败率/形态/在途状态 A/B 未做。
2. `SWAP_CK_BAD` 的 `ck_out`/`ck_in` 不一致来源未定：
   - 旧帧在 checksum 后、DMA 读前/中被写（哪个 CPU/哪条路径写）；
   - 还是 swap 槽内容在写后被覆盖/槽重叠（fpck2 未命中但样本小）；
   - 还是 NVMe/块层读回不一致。
3. 失败页在**读取时刻**的 PTE 原始值/TLB 状态未直接采样；
   ptecheck 只查了 map 时刻，不能排除后续 PTE 覆盖或 TLB 残留。
4. `diag-inq` 的 `0xdeadbeef...` 命中路径未追：哪个释放点毒化后仍被映射/读到。
5. 无 panic 挂起（多次出现）未抓内核现场：无 NMI/全 CPU 栈/锁状态，
   无法区分死锁、水位正反馈、OOM 或 `swapout_wait !committed` latch 泄漏。

---

## 2. 探针/实验自身的问题（最该记住）

### 2.1 引入观测者效应（无法从结果反推原行为）

- **quarantine 泄漏**：故意不归还 FPA → 水位/kswapd 行为改变，出现大量挂起/
  失联，后续“失败形态变化”可能是胶水探针导致，不是原 bug。
- **marker 写旧帧/新帧页 1..7**：会进入磁盘槽，或破坏用户栈/代码内容；
  `iomark-out` 4/4 在 `ret` 处 GP 属于 marker 进入栈页的合理结果，
  **不能直接当作 stale mapping 证据**（除非同时 quarantine + 证明不经槽）。
- **`printk` 实为 ring-only**：最初在 serial 搜 `WP9B1_*` 全部 0 命中，
  差点被解读为“未触发”；必须读 `kglog` 或直接 `panic_v2` 走串口。
- **诊断 panic/latch 影响后续**：`diag-inv` 新增 `invalidate_low_half_range`
  调用上下文在锁/IF 上不安全 → 3/4 全局挂起，实验直接不可用。

### 2.2 缺少阳性对照与“探针有效性证明”

- 钳 `max_hw_bytes` 后没有验证驱动看起来的 I/O 分片数/页数/PRP 形态；
- 串口无日志没有先确认 `printk` 输出通道；
- 诊断代码是否被编译进镜像、Build ID 是否有绑定，前几轮靠口头/事后核对；
- 每次只改一个变量，但**常同时更换镜像 + 谜底 + 探针**，失败无法归因。

### 2.3 基线与环境管理

- 原 9B-1 证据来自 `3fe4b098`，本轮全在 `c570c21c` 后；没先说明“9B-2 改了
  什么、哪些路径不受影响”，导致结论难以跨 commit 迁移。
- `/tmp/opencode` 重启后清空，临时树/驱动/镜像丢失又重复构建；应把只读驱动
  与最小配方从证据目录恢复，或放持久位置。
- 每轮约 27–128s，挂起轮更久；没有时间盒，没有每 2–3 个实验向监制 checkpoint。

### 2.4 证据归档

- 原始日志留了路径，但部分轮次没及时把关键产物（kglog、qemu monitor、
  内核 panic 原文）完整落盘；`/tmp` 清理风险高。
- 部分结论在对话里，未沉淀成可复核的摘要表；文档应在每轮结束立刻写。

---

## 3. 给下一轮 9B-1 独立探查 subagent 的硬约束建议

1. **先钉基线**：明确 `3fe4b098` / `c570c21c` / 当前 HEAD 各自的最小复现配方；
   每条结论标 `commit + diff + kernel Build ID`，未核对不进结论。
2. **先做观测不变的探针**：任何写帧/改调度/故意泄漏的探针必须同时有对照组和
   资源/水位/挂起统计；禁止把 quarantine/marker 当作可长期跑的常态。
3. **每个实验写四行**：假设 / 预期观测（含反证） / 阳性对照 / 样本量与判据。
   没有阳性对照的“未触发”只能写“未观测到”，不能写“排除”。
4. **串口/日志通道先验**：必然走串口的 `panic_v2` 或 `kglog.bin` 完整读回解析；
   禁止用 `strings` 或空串口反证“未命中”。
5. **根因判据**：必须同时拿到失败 VA 读取时刻的 PTE/PFN/TLB 证据、帧/槽数据来源、
   触发交错与对应代码路径；最小修复在 A/B 上 ≥N 轮通过。缺一项不得称根因清楚。
6. **时间盒与停止条件**：连续 2 个诊断实验未缩小范围，立即停手复盘/向监制
   汇报重新定方向；每次只造一个带明确判据的镜像，不堆并行 subagent。
7. **失败形态单独归类**：`anon_mismatch pat(p-8)`、poison、字符串/栈损坏、
   用户态 #GP/#UD、无 panic 挂起先分别计数，不混在一起当同一现象。

---

## 4. 本轮证据索引（仅路径，不入 git）

- 顺序产物：`real_mechain_test/logs/raw/20261222_wp9b1_kvm_order3_head/`
- 隔离矩阵：`.../20261222_wp9b1_kvm_isolation/`
- PRP 隔离：`.../20261222_wp9b1_kvm_prp_isolation/`
- TLB 隔离：`.../20261222_wp9b1_kvm_tlb_isolation/`
- 最小触发：`.../20261222_wp9b1_kvm_min_trigger{,2,3}/`
- C1/C2 诊断：`.../20261222_wp9b1_kvm_c1c2_diag/`
- quarantine 毒化：`.../20261223_wp9b1_kvm_quar_diag/`
- userdump：`.../20261223_wp9b1_kvm_userdump/`
- iomark：`.../20261223_wp9b1_kvm_iomark/`
- ptecheck：`.../20261223_wp9b1_kvm_ptecheck/`
- marker+quarantine：`.../20261223_wp9b1_kvm_mq/`
- fill 预校验：`.../20261223_wp9b1_kvm_fillcheck/`
- fpck / fpck2：`.../20261223_wp9b1_kvm_fpck/`、`.../20261223_wp9b1_kvm_fpck2/`

> kernel 主树未做任何代码修改，临时诊断树只在 `/tmp/opencode/wp9b1-diag-*`（重启后可能已丢）；
> 本文件仅提交复盘，不提交任何机器数据/原始日志。
