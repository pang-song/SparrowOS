# VFS 0.2.3 阶段 9：9B-1 运行期静默数据损坏诊断档案（草案）

> 草案 — 2026-12-23（2026-12-24 追加 E4/E5 与根因修复状态）。**这是 draft，不是契约；
> KVM A/B 已定位根因并落地最小修复，实机尚待重跑验证。**
> 对象：阶段 9 P0-1 / 9B-1（order3 多 AS 并发 swap 下静默数据损坏）。
> 本文只记录通用机制、实验设计、判据与证据索引；机器事实、原始日志、转储只存
> `real_mechain_test`（宪法 §7.8），本文不写 MAC/IP/序列号/分区等机器数据。
> 独立成档原因：9B-1 已超出单次 WP 范围，涉及 E1/E2-A/E2-B/E2-C/E2-A2 等多轮诊断，
> 需要独立跟踪；9B-2（`utlb_invalidate` deadline）、9C（inode 销毁不变量）、9D（驱动
> 看门狗）仍以各自文档/提交为准，不与本文混写。

---

## 0. 一句话现状

> **2026-12-24 更新（E4/E5）**：根因已在 KVM 上通过单变量 A/B 确认——NVMe
> `try_cmd_submit` 在 `sq_lock` 外写 doorbell，同 SQ 并发提交导致真实 MMIO tail 回退，
> 控制器重放陈旧 SQ/产生重复 CQE，旧 READ/WRITE DMA 与提前完成命中已复用/释放的帧、
> PRP list 页与 swap 槽。最小修复（doorbell 移入 `sq_lock`）后：xctl `CQE_DUP 192→0`、
> `DOORBELL_REWIND_REAL 9→0`；order3 生产配方 **8/8 PASS**（修复前首轮即 4 岛 PARK）。
> E4 帧 owner 表全 0，已降级 UMMU swap 帧双分配子假设；PRP list/PTE/slot owner 仍是
> 未覆盖的下游加固面（PRP list alloc 整块 vs 逐 4K free 形状缺陷另立）。LpVice 实机
> 尚未用修复镜像重跑（P0-2/P0-3 待监制放行）。详见证据链 §4.5–§4.6。

---

## 1. 基线与约束

- kernel 主树基线：`HEAD = 4c066612`（相对 `c570c21c` 仅文档变更，代码等价 9B-2 修复后）。
- 诊断代码只在临时 worktree（`/tmp/opencode/wp9b1-*`，不入 git、不得合入主树）：
  - E1：`/tmp/opencode/wp9b1-e1-diag`（Build ID `70cc65af...`）
  - E2-A：`/tmp/opencode/wp9b1-e2a-diag`（Build ID `06a93164...`，`.bss` 16 MiB）
- 角色纪律沿用 `Docs/vfs/vfs_0.2.3_phase9_lpvice_draft.md`：PM 指挥、编码/测试/复核
  分离会话、子代理不 git commit、实机只由测试组且需人类监制逐轮放行。
- 上一轮失败教训见 `Docs/vfs/vfs_0.2.3_phase9_9b1_investigation_lessons_draft.md`：
  基线钉死、观测不变优先、阳性对照、证据归档、禁止用 ring-only printk/空串口反证。
- 证据目录（`real_mechain_test/logs/raw/`，untracked，不入 git）：
  - 基线复测：`20261223-193902_wp9b1_kvm_baseline_head/`
  - E1 现场：`20261223-201332_wp9b1_kvm_e1_diag/`
  - E2-A 现场：`20261223-213436_wp9b1_kvm_e2a_diag/`
  - 更早探查：`20261222_wp9b1_kvm_*`、`20261223_wp9b1_kvm_*`（见 lessons §4）

---

## 2. 现象与已知事实（截至 E2-A）

### 2.1 复现基线（KVM order3 生产形态）
- 配方：4×90MB anon、shared 3×2048、cow 256、threads 4、hold 25s、modes
  verify/exit/verify/borrow、seed=778、order3 默认、KVM、每轮全新 QEMU+spdbd。
- 当前 HEAD 基线 6 轮：1 PASS / 5 FAIL，0 kernel panic；失败形态含
  `shared_mismatch`、损坏标签 mismatch、`checksum_changed`、无 panic 挂起、用户态 PF。
- 宿主单线程/单岛/`--no-swapon` 全过；多 AS 并发才高概率触发。

### 2.2 E1 只读现场取证（已完成）
- 能力：`swap_islands` 失败打印 `ISLAND_PARK` 后全局冻结所有 worker 并 park 不退出；
  只读 `ummu peek <tid> <va> [word]` 遍历目标 AS 四级页表，输出 PTE/位/PFN/PA、
  物理帧 8 words/指定 word/整页 FNV、UMMU chunk/slot 元数据；物理读取做窗口+RAM 段校验。
- 结果（5 轮 2 PASS/3 FAIL，7 个唯一失败事件）：
  - ① PTE 指向错误 PFN/非本 chunk：0；
  - ② PTE 匹配、chunk resident，但物理帧内容错误：5（r1 anon order3 1 例；r5 共享
    tmpfs order0 4 岛同页 4 例）；
  - ③候选（walk+帧内容/FNV 全符期望，但 PARK got 不符）：2（r2 两岛，got=page-8）；
  - ④ poison/UAF：0；漂移/清理失败/HANG/PANIC：0。
- 精确指纹（复核组独立复算）：
  - r1：帧 = `page949[word0..247] + page941[word248..511]`（page-8 同偏移后缀），
    页内部分覆盖/撕裂；
  - r5：整页 FNV 精确等于另一共享文件 `tag0xa0/page25` 的 pattern；
  - r2：PARK got=page-8，但 peek 时 PTE/chunk/帧整页 FNV 全等于期望 → stale TLB 或
    读时在飞 DMA 完成候选。

### 2.3 E2-A 阶段指纹记录（已完成，但诊断本身有缺陷）
- 能力：`swap.cpp` 在 OUT_PRE/OUT_POST/IN_PRE/IN_POST 记录每页整页 FNV + 2×2KiB
  子块 FNV + word0、段 LBA/paddr/bytes、chunk 状态；NVMe 提交/完成记录 qid/slot/
  LBA/PRP1/PRP2/PRP List 前 8 项/status/detail；按 `(area, base_slot)` 保留表关联
  四阶段与 NVMe 绑定摘要；只读 `ummu xlog <tid> <va> [max]` / `xlog pa` / `xlog self`。
- 对照：`xlog self ok=1`；`--no-swapon` 无 swap 记录；正常 `swapon` 对照四阶段指纹
  与 `pat_word` 复算一致，`nvme_bind` LBA/PRP 与段 PA 对拍一致。
- 失败轮 8 轮：3 PASS / 5 FAIL（与 E1 量级一致）；r1/r7 无 PARK 用户态 PF；
  r2/r6 完整 PARK；r8 业务失败后 `ummu xlog` 期间 kernel `#DF`。
- 关键现场：
  - **r6**：目标 key `phase_mask=0xc partial_origin=1`，OUT_PRE/OUT_POST 因
    `evicted_before_in` 缺失；`IN_POST` 整个 order3 chunk 为
    `[page152, page145..151]`（offset0 正确，offset1..7 全部等于前一个 chunk 同偏移页）；
    `IN_PRE` 为无关旧内容；in `nvme_bind` 的 LBA/PRP/status/seq 与目标帧完全自洽。
  - **r2**：目标帧整页精确等于另一岛 `tag0x40/page153` pattern；目标 key 未保留
    （`key_victim_evictions=4741`）。
- 诊断缺陷（复核组定位）：
  1. **`ummu xlog` 内核栈溢出导致 r8 `#DF`**：`kshell_engine` 私有栈 16 KiB；
     `cmd_ummu` 帧约 6.7 KiB + `cmd_ummu_xlog` 帧约 5.5 KiB + `out.print`/堆增长
     深调用链逼近/超过栈上限；fault RIP 在 `BCB_fnd_V5::idx_of` 序言写栈帧处，
     `cr2` 位于动态栈区 guard page 附近，远在 BSS 之外。**不是 9B-1 内存破坏证据**；
     当前 E2-A 镜像必须停用 xlog，不得上实机。
  2. **key/bind 保留表容量/碰撞不足**：16-way×512 set 在约 6352 key 时已因集合碰撞
     淘汰（xctl 177 次），order3 场景累计 ~1.3 万 key 放大到 4741–4900；key 换入后
     不回收。导致 r6 OUT 阶段丢失、r2 目标 key 缺失。
  3. 驱动检测到串口 PANIC 后未立即停手，继续等待/清理导致外层超时。

### 2.4 E3 只读现场取证（已完成，容量缺陷待 E4 修）
- 能力：E2-A2 基础上加 active 对称清除/16384 槽、`sq_lock` 内 `SUBMIT_PRE` 实际 SQ 8 qword
  + PRP list 前 8 项/16 qword FNV、`SUBMIT_POST/COMPLETE` 复读比较 `SQ_CHANGED/PL_CHANGED/
  PRE_MISMATCH/PT_MISMATCH`、唯一 `e3_token` 绑定与持久 `e3_summary`（24576×400B）、
  PRP list 页 alloc/free 生命周期 owner 表、doorbell 原子 CAS 记录（advisory）。
- 对照/压力自检全过（xctl 28 条门禁；20 次 xlog/peek/stat 无 #DF/超时）；但 abort1/2
  暴露 `trace ring 8192` 与 `e3_summary 24576` 在正常 30s 轮被覆盖，需 E4 持久 per-bind 证据。
- order3 r1（无 panic，id3 borrow page73 PARK）：
  - OUT_PRE/OUT_POST 8 页全部期望 `tag0x43 pages72..79`；
  - IN_PRE 为旧 order0 keys 帧内容；**IN_POST page0 正确、page1..7 精确等于另一岛
    `tag0x41 pages89..95`**（另一 order3 chunk offset1..7）；peek 与 IN_POST 一致；
  - 盘槽 qcow2 8×4K 字节**全部正确等于目标期望**（与 E2-A2 r1 零页形态相反）；
  - 双向 bind LBA/PRP/status 自洽；E3 summary out/in `phase_mask=0x7`、
    `sq_hash_pre==post==cmp`、`list_fnv_pre==post==cmp`、flags 无变更异常、owner/list
    生命周期计数全 0；active 门禁全 0；
  - `e3_evt` 因 trace ring 覆盖缺失（`evidence_insufficient=1`）；`conflicts=18` 均为
    旧 order0 历史帧复用 advisory；`doorbell_rewind=84/skip=158` advisory；停批。
- 结论：E3 r1 现象层强证据指向**帧区间重叠/双重归属**；机制未定（FPA/BCB 双分配、
  chunk 提前释放/双 free 后重分配、或另一命令 PRP 目标重叠）。

---

## 3. 候选根因排序（截至 E5，2026-12-24）

> **已定位根因（KVM A/B）**：NVMe `try_cmd_submit` 锁外写 doorbell → 同 SQ 真实 MMIO
> tail 回退 → 控制器重放陈旧 SQ/重复 CQE → 旧 DMA/提前完成污染复用帧、PRP list 页、
> swap 槽。修复后 xctl 断言归零、order3 8/8 PASS。E4 帧 owner 表全 0，UMMU 帧双分配/
> 提前 free 降级为未证实；PRP list/PTE/slot owner 与 CQE 代次校验列为后续加固。

| 排名 | 候选 | 证据 | 状态 |
|---|---|---|---|
| 1 | **NVMe doorbell 锁外写 → tail 回退 → stale SQ/CQE 重放** | E4：正常 xctl `CQE_DUP=192`（3×64）、真实 `tsc_post<tsc_pre` 回退；r1 448/21；E5 修复后 xctl 归零、order3 8/8 PASS | **根因已确认（KVM）；待实机重跑** |
| 1b | E4 未覆盖的 PRP list/PTE/slot 复用/形状缺陷 | shared 帧残留 PRP list 页样式、盘槽被另一写覆盖；PRP alloc buddy vs 逐 4K free 形状不一致（list_pages>1 真实缺陷） | 下游放大面；后续独立加固 |
| 2 | Branch B：UMMU swap 帧 FPA 双分配/提前 free | E4 帧 owner 表全 0、owner 历史合法；但旧 CQE 提前完成可致帧被释放后复用 | 子假设降级；保留 E2-B/E4b 观察 |
| 3 | Branch A：swapout 写槽/PRP list 部分写 | E2-A2 r1 盘槽 page0 正确/page1..7 全零 | 独立保留，后续专项验证（E3/E4 不属此形态） |
| 4 | stale TLB / 用户态误用 | 正常对照/`--no-swapon`/单岛全过；物理帧内容错 | 局部候选/基本排除 |

旧表（按历史保留）：


| 排名 | 候选 | 证据 | 状态 |
|---|---|---|---|
| 1 | **swap slot / chunk 帧内容错位或陈旧**（slot 写入/复用/部分覆盖、slot-LBA/页映射、chunk 帧复用/别名） | r6 整 chunk `[152,145..151]` 结构化错位且 IN NVMe LBA/PRP 自洽；r2 跨岛整页 pattern；E1 r5 整页跨文件 pattern；E1 r1 页内 page-8 后缀混合 | 现象层强，机制未定 |
| 2 | 帧/槽生命周期竞态（UAF/提前释放/并发写同一帧或 slot） | E1 r1 页内混合；r6 IN_PRE 为无关旧内容；r2 帧来自其他岛 | 未证 |
| 3 | stale TLB / DMA 完成时序 | E1 r2（walk/帧正确但 PARK got=page-8） | 降为局部候选；不能解释物理帧已错 |
| 4 | swapin PRP/LBA 参数错误 | r6 in bind LBA/PRP/status 自洽 | 需 OUT bind 完整后排除 |
| 5 | 用户态 `swap_islands` 误用 | 正常对照/单岛/`--no-swapon` 全过；期望可独立复算 | 基本排除 |

---

## 4. 实验矩阵

### 4.1 E1（已完成）：只读失败现场取证
- 目的：区分 PTE 错/帧内容错/TLB 残留/UAF。
- 结论：5/7 事件为物理帧内容错误；2 例③候选；0 PTE 错/0 poison。

### 4.2 E2-A（已完成，诊断需修）：swap/NVMe 阶段指纹
- 目的：定位错误首次出现在 swapout 前/out DMA 期间/槽或盘/swapin DMA/swapin 后覆盖。
- 结论：r6 `IN_POST` 已错且结构化；但 key 淘汰导致 OUT 缺失、xlog 栈溢出导致 r8 #DF；
  需 E2-A2 修复后重跑。

### 4.3 E2-A2（下一轮，待放行/进行）：修复后的保留 + 内容来源对拍
- 前置修复：
  1. **xlog 栈安全**：拆分 `cmd_ummu` 大局部数组（stat/inode 独立函数），把
     `cmd_ummu_xlog` 大数组/`swap_key_entry_t` 移出栈（静态 scratch 或分块），
     全路径栈峰值留 ≥6–8 KiB 余量；高内存压力下重复 xlog 自检不再 #DF。
  2. **key/bind 保留**：活跃/未完成 key（无 IN_POST 的 OUT、in-flight IN）不得淘汰；
     完成 key 按 LRU 回收；去 16-way×512 集合碰撞（开放寻址/全局记录池 + 索引）；
     bind 随 key 回收并保证 out/in 双向保留；门禁要求目标 key 四阶段/双向 bind 完整，
     `key_victim_evictions` 目标 0（或至少活跃 key 0 淘汰）。
  3. **只读冲突检查**：检测同一时刻不同 key 的 LBA 区间重叠、PA/chunk 帧页重叠，
     输出 `lba_conflict/pa_conflict` 及双方 key idx/gen/lba/paddr/gseq；xlog 候选按
     目标 `frame_pa` 精确筛选（chunk 范围仅扩查）。
  4. 测试驱动检测 PANIC 立即保存并停手，不再继续等待/清理。
- 实验：KVM order3 配方 4–8 轮，目标 ≥2 个完整 PARK 现场（四阶段+双向 bind）；
  先 `xlog self`/阴性/`--no-swapon`/正常 `swapon` 对照（含高压力重复 xlog 自检）。
- 判定矩阵：
  - `OUT_PRE != expected` → swapout 前源帧/早期帧复用；
  - `OUT_PRE == expected && OUT_POST != expected` → swapout 期间源帧被改写/释放/并发写；
  - `OUT_PRE == OUT_POST == expected && IN_POST != expected` 且 out/in LBA/PRP 同、
    status=0 → 目标 slot 写后/读前被覆盖或读回不一致；结合 LBA 冲突查相邻 slot；
  - out/in LBA 或 PRP/seg 不一致、或与其他 key LBA/PA 重叠 → slot/LBA 分配或映射错误；
  - 四阶段全 expected 而 peek/IN_POST 后期错 → swapin 后帧覆盖/UAF/映射问题；
  - `IN_POST == IN_PRE`/混合页 → DMA 完成顺序/PRP/部分写。
- 阳性/阴性对照：`xlog self`、阴性参数、`--no-swapon`、正常 `swapon` 四阶段/PRP 对拍、
  重复 xlog 不 #DF、`meminfo` 记录 BSS 影响。
- 停止条件：PANIC/HANG、连续 2 轮 xlog 超时/cleanup 失败、正常对照 update_fail 非 0、
  目标 key 仍 `EVIDENCE_LOST`、BSS/meminfo 异常。

### 4.4 E2-B（待 E2-A2 后按需）：PARK 即时重读 + 定向单 VA `invlpg`
- 目的：仅针对“四阶段/peek 均正确但 PARK got 旧值”的③候选，区分 stale TLB vs
  读时在飞 DMA/完成竞争。
- 设计（隔离诊断镜像，仅失败后操作，正常路径零改动）：
  - `swap_islands` PARK 后立即对同一 `va+word*8` 连续重读 3 次并打印 `ISLAND_REREAD`；
    park 循环中若值变 want 打印 `ISLAND_REREAD_OK`。
  - 新增手动只读/定向命令 `ummu flushva <tid> <va>`：仅测试在 PARK 后显式调用，
    对单 VA 执行 `AddressSpace::invalidate_low_half_range(va>>12, 1)`，不改 PTE/帧。
- 阳性对照：正常轮对 live tid 已知 VA 执行 flushva，确认返回 0、`tlbstat` 计数增加、
  页内容/PASS/swap 统计不受影响。
- 判据：reread 保持 got → flushva 后变 want ⇒ stale TLB；reread 已变 want 或 peek
  帧正确而 PARK got 旧 ⇒ 读时在飞 DMA/完成竞争；flush 后仍 got ⇒ 非 TLB 新根因。
- 状态：**未执行**；不先于 E2-A2（物理帧已错时 flush 不能修正内容）。

### 4.5 E2-C（待 E2-A2 后按需）：4K 帧 owner / 共享 order0 追踪
- 目的：解释 r5 型共享 tmpfs order0 整页变成另一共享文件页的机制。
- 设计（仅诊断树）：
  - 补齐 4K exact FPA owner 记录/检查（上一轮 fpck 只覆盖 order3 32K exact）；
    记录 order0 inode chunk 生命周期（alloc/swapout/in/release）到静态环；
  - `swap_islands` `ISLAND_ALLOC_DONE` 追加 `shared_base`/`borrow_base`；
  - 只读 kshell 查询某物理帧最近 owner/alloc/free 历史，并对失败页及来源页
    （如另一共享文件同页号页）执行 `ummu peek` 比较 PTE PFN/chunk real_address。
- 判据：来源页与失败页同帧且 chunk 不同 → 帧双重映射/双分配；来源页另有正确帧且
  owner 历史显示帧未重写转给失败页 → 帧复用/未写；owner 正常但 IN_POST 内容为来源页
  → 槽/LBA/PRP 读错或 DMA 错位；帧释放后仍被 PTE 映射/swapin 使用 → UAF/提前释放。
- 状态：**未执行**；可与 E2-A2 同轮观察，但需单独诊断改动与复核。

### 4.6 E4（**已于 2026-12-24 执行**；保留原设计供追踪）：帧/chunk 生命周期 owner 追踪 + 持久 E3 证据
- 首要目标：回答目标帧区间是否同时被目标 chunk 与另一 chunk（疑似岛1 pages88..95）
  分配/持有。
- 诊断改动（仅诊断树）：
  1. 在 swapin alloc / swapout free / 失败回滚 free / resident free / SWAPPED 归槽等点
     记录帧 alloc/free owner 事件；静态活跃帧区间表检测 `FRAME_DBL_ALLOC/FRAME_BAD_FREE/
     FRAME_DBL_FREE`，保留历史 ring 按 PA 查询；不改分配顺序，簿记用原子表/极短叶锁。
  2. 持久 per-bind E3 证据（PRE/POST/COMPLETE SQ hash/flags/PRE SQ raw、PRP list 前8项/
     FNV、owner seq/free、token），不依赖 8192 trace ring / 24576 direct-map summary
     存活到 PARK；修 xctl abort1/2 容量覆盖。
  3. Doorbell 异常独立环：保存所有 flags!=0 事件及前后正常值（qid/value/prev/cap/cpu/
     gseq/tsc/flags），并与 `sq_lock` 内 tail 序列关联，区分真实乱序 vs 记录器顺序。
  4. key/chunk 历史环（slot 复用不覆盖旧代 out_pa/in_pa/phase），xlog 输出全部 matched
     keys（避免 shown=4 漏岛1 key）；conflict 用真 live owner 过滤。
- 运行：E4-0 自检/xctl 正常对照（门禁全 0、帧 owner 异常 0、证据不丢）；E4-1 同 order3
  配方 1 轮验证，未复现 2–4 轮；失败即保存全部 PARK/peek/xlog/owner/槽位/qcow2 并停批。
- 判据：
  - `FRAME_DBL_ALLOC`/`FRAME_BAD_FREE/DOUBLE_FREE` 涉及目标帧/岛1 chunk → 直接定位帧
    生命周期/分配器根因；
  - alloc/free 正常但目标帧仍混页 → 查 in-flight swapin/out PRP 目标物理范围重叠；
  - owner 与 PRP 均无重叠 → 回 NVMe/设备/QEMU/doorbell 假设，设计单变量 A/B（需批准）。
- Branch A 独立保留：后续用盘槽回读/PRP list pre-post 持久记录专项验证写槽侧。
- E2-B 仅在“四阶段/帧正确而 PARK 读旧值”型样本出现时启用；E2-C 已并入 E4 主线。
- LpVice 继续暂缓。

### 4.7 E5（已完成 KVM A/B，2026-12-24）：doorbell 移入 sq_lock 单变量修复
- 唯一业务改动：`try_cmd_submit` 把 `sq_dorbell_write` 移入 `sq_lock`（不新增锁、不改
  锁序）；干净生产 patch `worktrees/out/wp9b1-fix1-clean.patch`，主树已落地。
- KVM A/B（诊断叠加 fix1）：xctl `CQE_DUP 192→0`/`DOORBELL_REWIND_REAL 9→0`，其余
  assert/帧 owner 全 0；order3 生产配方 8/8 PASS（基线首轮即 4 岛 PARK）。
- 结果：9B-1 根因在 KVM 证据链闭合；E4 原始证据与 fix1 runs 归档路径见证据链 §9。
- 后续（非本轮）：LpVice 实机重跑 P0-2/P0-3 确认同源异常消失；PRP list 分配/释放形状
  对齐、CQE 代次校验、slot owner 长期探针/加固另立 WP。

---

## 5. 证据索引（仅路径，不入 git）

- 基线复测：`real_mechain_test/logs/raw/20261223-193902_wp9b1_kvm_baseline_head/`
- E1：`real_mechain_test/logs/raw/20261223-201332_wp9b1_kvm_e1_diag/`
- E2-A：`real_mechain_test/logs/raw/20261223-213436_wp9b1_kvm_e2a_diag/`
- E2-A2：`real_mechain_test/logs/raw/20261223-224857_wp9b1_kvm_e2a2_diag/`
  （`artifacts/A.work.qcow2` 为 r1 盘槽证据）
- E3：`real_mechain_test/logs/raw/20261224-001001_wp9b1_kvm_e3_diag/`
  （`artifacts/r1/{A.work.qcow2,slot_lba0x80ab0_8x4k.bin,slot_extract.txt}`）
- 诊断 worktree 持久路径：`/home/PS/PS_git/OS_pj_uefi/worktrees/`；
  构建输出/diff/log：`/home/PS/PS_git/OS_pj_uefi/worktrees/out/`
- 上一轮失败探查：`real_mechain_test/logs/raw/20261222_wp9b1_kvm_*`、
  `20261223_wp9b1_kvm_*`（见 lessons §4）
- 诊断 worktree（临时，重启可能丢）：`/tmp/opencode/wp9b1-e1-diag`、
  `/tmp/opencode/wp9b1-e2a-diag`；诊断 diff 已复制进对应证据目录。
- 相关文档：`vfs_0.2.3_phase9_handoff_draft.md`、
  `vfs_0.2.3_phase9_9b1_investigation_lessons_draft.md`、
  `vfs_0.2.3_phase9_anomalies_draft.md`、`vfs_0.2.3_phase9_lpvice_draft.md`。

---

## 6. LpVice 实机口径

- 当前**继续暂缓**：E2-A 诊断镜像存在可触发 kernel #DF 的 xlog 栈溢出，且 key 保留
  不足导致失败现场证据丢失；实机可观测性更低、复位风险高。
- 未来若上实机，需人类监制另行放行并满足：KVM 上 xlog 栈修复与保留表验证通过；
  目标 key 四阶段/双向 bind 完整；明确诊断 BSS 与实机内存余量、启动 `meminfo` 对照；
  人类现场守候、串口/崩溃取证通路可用、停止条件与恢复方案明确；诊断镜像不得合入
  生产；任何 panic/异常立即停手人工恢复。
