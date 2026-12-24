# VFS 0.2.3 阶段 9：9B-1 证据链推导过程（草案 / 学习复核材料）

> 草案 — 2026-12-23（2026-12-24 追加 E4/E5：根因收敛到 NVMe doorbell 锁外写，已做
> KVM 单变量 A/B）。**不是契约；本文是截至 E5 的证据链推导记录，供人类监制逐条复核。**
> 原始日志、转储、qcow2、机器事实只存 `real_mechain_test`（宪法 §7.8）；本文只写
> 通用机制、观测摘要与推导逻辑，证据索引见 §9。
> 配套总览文档：`vfs_0.2.3_phase9_9b1_diagnosis_draft.md`（实验矩阵与状态）；
> 失败教训：`vfs_0.2.3_phase9_9b1_investigation_lessons_draft.md`。

---

## 0. 怎么读本文

9B-1 的阴间之处在于：**同一个"数据校验失败"现象，可能来自多个层次**
（用户态程序、页表/TLB、帧复用/UAF、swap 槽内容、NVMe 命令/PRP、QEMU 设备模型）。
每次实验只能切掉一层；本文按时间顺序写清：

1. 每一步**观测到了什么**（事实）；
2. 从事实**能推出什么、不能推出什么**（推理与排除）；
3. 当时**还缺什么证据**，因此下一步设计了什么实验；
4. 目前**主假设与未排除的替代假设**，以及如何反证。

重点不是记住结论"swapout 只写了 page0"，而是理解：为什么到 E2-A2 r1 才能说
"swapout 的 8 页写只有 page0 落盘"，以及这个结论**还没有**确定到 PRP 表、FPA 复用
还是设备/QEMU 层，下一步怎么切。

---

## 1. 初始现象与基线（为什么不能靠猜）

### 1.1 现象
`swap_islands`（order3 生产形态：4×90MB anon + shared 3×2048 + cow 256 + threads 4 +
hold 25s，verify/exit/verify/borrow 四岛）在多岛并发 swap 时偶发：

- `ISLAND_FAIL ..._mismatch`（anon/cow/shared 都有），用户态 `exit_group(7)`；
- 偶发用户态 PF、无 panic 挂起、`checksum_changed`；
- 单岛/宿主确定性单线程逐页换出换入全过；`--no-swapon` 全过；
- 失配形态高度结构化：offset0 常正确，offset1..7 常等于**前一个 8 页 chunk 同偏移页**
  `pat(page-8)`；偶发整页/跨文件 pattern、全 0、混合页。

### 1.2 基线复测（当前 HEAD `4c066612`，KVM order3）
- 6 轮：1 PASS / 5 FAIL，0 kernel panic；确认缺陷在当前代码稳定复现。
- 每轮 `probe help ok`、真实换出/换入（`pswapout/pswpin`、`swapcheck ok=1`）已确认，
  不是"没跑起来"的假失败。
- 此时只能确定：**多 AS 并发 swap/fault/kswapd/teardown 交互侧**有问题；不能区分
  是 TLB、swap 槽、帧复用、NVMe 还是用户态。

### 1.3 设计原则（上一轮失败教训）
- 先钉死 commit + 镜像指纹（Build ID / sha256）+ boot cfg + 正/阴性对照；
- 探针必须**观测不变**优先；要改行为/泄漏/毒化的诊断必须配对照并限时；
- 不能用"串口没打印"反证未触发（运行时 `printk` 是 ring-only，串口只有 `panic_v2`）；
- 失败现场要保留活 AS，不能在失败瞬间 `exit_group` 把现场销毁。

---

## 2. E1：第一次把"物理帧内容本身错了"与"TLB 旧值"分开

### 2.1 E1 做了什么
- 诊断 worktree 改 `swap_islands`：失败时不退出，打印 `ISLAND_PARK`（含 id/what/page/
  word/got/want/va）后全局置 park 标志，所有 worker 尽快停手并 park，保留进程/AS/页表。
- 新增只读 kshell `ummu peek <tid> <va> [word]`：
  - 遍历目标 AS 四级页表，打印 PML4E/PDPTE/PDE/PTE 原始值、present/user/rw/nx 等；
  - 读取当前 PTE 指向的物理帧：前 8 个 u64、指定 word、整页 FNV；
  - 读取该 VA 对应 chunk 元数据（order/state/flags/map_count/pin/borrow/real_address/
    swap_area/swap_slot）；
  - 页表项与物理帧读取前做窗口 + RAM 段校验，坏项 fail-safe 不解引用；
  - 严格只读：不改 PTE/TLB、不 flush、不分配、不改变水位。

### 2.2 E1 观测（5 轮 2 PASS / 3 FAIL，7 个失败事件）
| 事件 | 关键观测 | 能推出什么 |
|---|---|---|
| r1 island1 anon order3 page=949 word=248 | `ummu peek` 读到物理帧 **word0..247 = page949，word248..511 = page941(page-8)**；整页 FNV 唯一匹配该切分 | **物理帧内容本身已错**（不是用户 TLB 旧值）；且是页内部分覆盖/撕裂，不是整页替换 |
| r5 四岛 shared tmpfs order0 tag=0xa1 page=1120 | 失败帧整页 FNV 精确等于另一共享文件 tag=0xa0/page25 的 pattern；四岛共享同一物理帧，观测一致 | 错误发生在**共享物理帧内容层**，不是单个 AS 的 TLB；且 order0 4K 帧也中招 |
| r2 两岛（page=25/page=897 word=0） | PARK got 恰为 `pat(page-8)`；但 `ummu peek` 显示 PTE→正确 chunk、帧 8 words + word0 + 整页 FNV 全等于期望 | **③候选**：可能是 stale TLB，也可能是读时在飞 DMA/帧随后被修正；不能只凭此定性 |
| 其余 | ① PTE 指向错误 PFN/非本 chunk：0；④ poison/UAF：0；漂移/清理失败/HANG/PANIC：0 | 失败现场稳定、park 机制有效 |

### 2.3 从 E1 到下一步的推理
- **排除"只是 stale TLB"作为全部根因**：r1/r5 的 `ummu peek` 直接读物理帧也错，
  TLB 残留无法让物理内存内容改变。
- **排除"用户态程序自己算错/写错"（基本）**：期望 pattern 可独立复算；同一镜像在
  `--no-swapon`、单岛 400MB、多轮 PASS 均正确；且 r5 四岛共享同一物理帧看到同一错内容。
- **仍不能定位阶段**：只知道"读取失败时刻帧内容错误"，不知道错误是在 fill 后、swapout
  写槽前/中、槽内容、swapin DMA、还是 swapin 后被覆盖。③候选也待解释。
- 因此设计 E2-A：在 swap 四阶段和 NVMe 提交/完成记录指纹与命令字段，把"哪一阶段
  首次偏离期望"钉出来。

---

## 3. E2-A：四阶段指纹，第一次看到"结构化错位"

### 3.1 E2-A 做了什么
- 在 `swap.cpp` 的 OUT_PRE（提交 DMA 前）、OUT_POST（wait 返回后）、IN_PRE（分配目标帧
  后、提交前）、IN_POST（wait 返回后、提交前）记录：
  - `area_id/base_slot/order/chunk_pa/状态`、段 `lba/paddr/bytes`；
  - 每页：整页 FNV + 2×2KiB 子块 FNV + word0（单遍读，FNV 与 `ummu peek` 一致）。
- 在 NVMe 提交/完成路径记录 `qid/slot/cid/lba/blocks/PRP1/PRP2/PRP list 前 8 项/status`。
- 按 `(area, base_slot)` 关联四阶段与 out/in 双向 NVMe 绑定摘要。
- 只读 kshell `ummu xlog <tid> <va> [max]` / `xlog pa` / `xlog self` 查询。
- 对照：`xlog self ok=1`；`--no-swapon` 无 swap 记录；正常 `swapon` 对照四阶段 FNV/PRP
  与期望一致。

### 3.2 E2-A 观测（8 轮 3 PASS / 5 FAIL）
- **r6（关键）**：目标 key `phase_mask=0xc partial_origin=1`，OUT_PRE/OUT_POST 因
  `evicted_before_in` 缺失；`IN_PRE` 为无关旧内容；`IN_POST` **整个 order3 chunk** 为
  `[page152, page145..151]`（offset0=本 chunk page152，正确；offset1..7=前一个 chunk
  同偏移页 page145..151）；in `nvme_bind` LBA/PRP/status/seq 与目标帧自洽。
- **r2**：目标帧整页精确等于另一岛 `tag0x40/page153` pattern；目标 key 缺失。
- **r8**：业务上先出现 `checksum_changed` + `borrow_mismatch`；随后 `ummu xlog` 期间
  kernel `#DF`（RIP 落在 `BCB_fnd_V5::idx_of` 序言写栈帧，cr2 在动态栈 guard 附近）。

### 3.3 从 E2-A 得到的推理
- **r6 说明错误在 IN_POST 之前已经存在**：IN_POST 是 swapin DMA 完成、提交前读目标帧，
  已经是 `[152,145..151]`；IN_PRE 不同说明目标帧此前不是这个内容（不是目标帧本来
  就带旧内容没被写）。
- **r6 的形态与"slot 复用 + 只覆盖 page0"高度吻合**：如果旧 slot 里是前一个 chunk 的
  8 页数据（`[144..151]`），而本次 swapout 只把 page0 写成新的 `page152`，slot 就变成
  `[152,145..151]`；swapin 忠实读回即可。反之若 swapout 写对了 8 页而 swapin 只读
  回 1 页，需要另解释。
- **但这一轮不能下结论**，因为：
  1. OUT 阶段被保留表淘汰（`key_victim_evictions` 大量非 0，根因是 16-way×512 set
     集合碰撞 + 容量不足 + 完成 key 不回收），看不到 OUT_PRE/OUT_POST 是否已经对；
  2. `ummu xlog` 在 16 KiB kshell 栈上栈溢出导致 r8 #DF，是**诊断命令 bug**，不是
     9B-1 数据破坏证据；但它说明"观察者效应"能制造 panic，必须先修；
  3. key 表丢失目标 key 时无法区分"swapout 前已错 / out DMA 期间错 / swapin 错"。
- E2-A 的"诊断自身账目"也必须单独审计：
  - 保留表淘汰 → 证据丢失（假 XLOG_MISS/PARTIAL 风险）；
  - 并发的 key_index 开放寻址若无 CAS → 丢索引；
  - bind submit/complete 并发若无 busy 重试 → 同 key 写两条半边记录；
  - active 影子表 PRE/POST 不对称/并发 → `active_evictions/active_update_fail`。
  这些都属于**诊断代码正确性问题**，与 9B-1 数据路径根因要分开记录，不能混为一谈。

---

## 4. E2-A2：修好诊断后第一次拿到完整四阶段 + 盘槽实证

### 4.1 E2-A2 修正（都是诊断层，未改 swap/NVMe 业务顺序）
- 栈修复：`cmd_ummu` 改 32B dispatcher，stat/inode 与 xlog 大 scratch 移静态 BSS；
  `cmd_ummu_xlog` 896B、`peek` 640B，最坏调用链约 4.0–4.5KiB / 16KiB 栈；压力自检
  20 次 xlog/peek/stat 全部成功（44–67ms），#DF 未再复现。
- 保留表：16384 完整 key 池 + 开放寻址索引（CAS `0/2→3 writing` claim、写完 release
  发布 state=1）、49152 bind 槽；活跃/未完成 key（无 IN_POST）永不淘汰，完成 key 全局
  LRU；新增 `key_index_write_fail/evidence_risk/bind_retry/bind_split`；key_index 并发
  CAS 与 bind busy 重试/复核防止分裂。
- 冲突检查：明确降级为 `advisory=1`（无 release 生命周期 hook，历史复用可能误报），
  不作为硬门禁。
- 正常对照（xctl）：28 条门禁全过，四阶段/双向 bind/LBA/PRP/status 全部对拍一致；
  `active_evictions=0/active_update_fail=0`、`key_victim_evictions=0`、`bind_evictions=0`。

### 4.2 E2-A2 r1 观测（order3，3 岛同时 PARK，因 active 门禁停批）
目标 key：`idx=13014 gen=13055 area=0 slot=0x5048 order=3 pages=8`，
`phase_mask=0xf partial_origin=0 out_of_order=0 in_retry=0`，`match=frame_pa`；
`out_pa=0x8600000`，`in_pa=0x52b8000`，段 `lba=0x85148 blocks=8 bytes=32768`。

四阶段：

| 阶段 | 结果 |
|---|---|
| OUT_PRE (gseq 58517) | 8 页全部匹配期望（page0..7 `page_fnv/s0/s1/word0` 全对） |
| OUT_POST (gseq 58520) | 8 页全部匹配期望（与 OUT_PRE 相同） |
| IN_PRE (gseq 74950) | 8 页均不匹配期望；page1 指纹等于旧 key idx5610 的 OUT 值（说明是复用帧旧内容） |
| IN_POST (gseq 74977) | **page0 匹配期望**；**page1..7 全部全零 pattern**（`fnv=0x218035740d3f1b83`, `word0=0`） |

- 当前 `ummu peek`：PTE→`frame_pa=0x52b9000`，present、chunk order3 resident；帧
  `w0..w7=0`，`word0=0`，fnv=全零页 pattern；与 IN_POST 一致。
- 双向 `nvme_bind`：
  - out：qid/slot/lba=`0x85148`/blocks=8/pages=8/list_pages=1，`prp1=0x8600000(=out_pa)`，
    `prp2` 非 0，`pl0..pl6=0x8601000..0x8607000`（顺序 7 个 list 项），`pl7=0`，
    sub_seq/cmp_seq 均非 0，sub_status=cmp_status=0；
  - in：同 LBA/blocks/pages，`prp1=0x52b8000(=in_pa)`，`prp2` 非 0，`pl0..pl6=
    0x52b9000..0x52bf000`，sub/cmp status=0；
  - 都 `retained=1`，无半边缺失/`BIND_SPLIT`。
- 其他门禁：`used=13108`、`key_victim_evictions=0`、`evidence_risk=0`、
  `key_update_fail=0`、`key_index_write_fail=0`、`bind_update_fail=0`、`bind_split=0`；
  `active_evictions=1`、`active_update_fail=1`（诊断影子表异常，见 §5）。

### 4.3 独立盘槽核对（复核组只读检查 r1 派生盘 qcow2）
- 镜像逻辑块大小 4096B；swap 分区起点 LBA `0x80100`；目标 slot `0x5048` 对应
  `LBA 0x80100 + 0x5048 = 0x85148`，与日志 bind lba 一致。
- 读取该 LBA 起 8×4KiB：
  - **page0**：首 qword 精确等于 r1 OUT_PRE/OUT_POST page0 的 `word0`，非零字节 4078；
  - **page1..page7**：全零（非零字节均为 0）。
- 与 IN_POST/peek 完全一致：**盘上该槽本身就是 page0 正确、page1..7 全零**。

---

## 4.4 E3：盘槽 8 页全对，但目标帧混入另一岛 chunk（分支 B）

### 4.4.1 E3 做了什么
- 在 E2-A2 基础上增强诊断：
  - active 影子表 16384 槽/128 探针/8 轮、PRE/POST 对称清除与按段 mask、`submit_all_` 早退修 `bio_count`；
  - NVMe **doorbell 前**（`sq_lock` 内）`SUBMIT_PRE` 实际 SQ 8 qword 快照 + PRP list 前 8 项/16 qword FNV；`SUBMIT_POST`/`COMPLETE` 复读比较 `SQ_CHANGED/PL_CHANGED/PRE_MISMATCH/PT_MISMATCH`；
  - 每次提交唯一 `e3_token` 存 bind，持久 `e3_summary` 表（24576×400B）保存 PRE/POST/COMPLETE hash/flags/owner；
  - PRP list 页 FPA `alloc/free` 生命周期 owner 表（`list_dbl_alloc/list_bad_free/list_free_before_complete/...`）；
  - doorbell 记录器原子 CAS，`dup/rewind/skip/cas_fail` 仅 advisory；
  - `ummu xlog` 输出 `active/e3_nvme/e3_summary/e3_evt/e3_pl/e3_sq/e3_list_owner/e3_doorbell`。

### 4.4.2 对照与压力自检
- `xlog self`/阴性/`--no-swapon` 正常；xctl clean 28 条门禁全过（四阶段/双向 bind/E3 summary 对拍一致，list/active 全 0）。
- 20 次 xlog/peek/stat 压力自检无 #DF/超时（xlog 57–60ms/out_bytes ~10.5KB，行最大 650B<1024）。
- 但两个 xctl 尝试因诊断容量中止（**诊断缺陷，不是数据失败**）：
  - abort1：trace ring 8192 被覆盖 → 正常对照 `E3_EVIDENCE_INSUFFICIENT`；
  - abort2：旧 key `out token=1352` 的 `e3_summary` 被 token 覆盖（24576 直接映射）→ `summary_found=0`。
  - 说明：trace/summary 容量在 30s 正常轮就处于边缘，E4 必须持久化 per-bind 证据。

### 4.4.3 E3 order3 r1 观测（无 panic，1 个 PARK：id3 borrow page73）
- 目标 key：`idx=1934 gen=1935 slot=0x9b0 order=3 pages=8`，`out_pa=0x15878000`，`in_pa=0x4d8000`，`lba=0x80ab0 blocks=8`；`phase_mask=0xf`。
- 四阶段：
  - OUT_PRE/OUT_POST：8 页全部匹配期望 `tag0x43 pages72..79`；
  - IN_PRE：8 页均旧帧内容（精确等于旧 order0 keys `3382..3389` 的 OUT 指纹，属正常帧复用历史）；
  - **IN_POST：page0 = 期望 page72（正确）；page1..7 逐页精确等于另一岛（id1, `tag0x41`）连续 7 页 `page89..95`**——即岛1 order3 chunk `pages88..95` 的 offset1..7。
  - `peek` 帧（目标 page73）与 IN_POST page1 完全一致（`w0=got`，FNV 同）。
- 盘槽（qcow2 只读提取，8×4K）：**8 页全部精确等于目标 `tag0x43 pages72..79`**（page73 w0=want，各页 FNV/字节全对）。已存档 `artifacts/r1/A.work.qcow2` 与槽位 bin sha256。
- 双向 bind：retained=1 无半边缺失；out/in LBA 均 `0x80ab0`，PRP1/PRP list 指向对应 `out_pa`/`in_pa` 8 页，status/detail=0。
- E3 summary：out/in 均 `summary_found=1 phase_mask=0x7`，`sq_hash_pre==post==cmp`、`list_fnv_pre==post==cmp`；flags 仅含 VALID/OWNER 位，无 `SQ_CHANGED/PL_CHANGED/PRE_MISMATCH/PT_MISMATCH/SQ_ZERO/...`；owner 生命周期正常（`list_dbl_alloc/list_bad_free/list_free_before_complete/list_mark_fail/...=0`）。
- 完整性计数：active 全 0（used 1→0）、key/bind update fail/victim/evictions/split=0、`evidence_risk=0`；`conflicts=18` 全部是旧 order0 帧历史复用 `pa_overlap` advisory，非 live owner 直接证据。
- **E3 证据不足**：trace ring 被 order3 流量覆盖 → 目标 `e3_evt_summary target_events_found=0, ring_overwritten=1, evidence_insufficient=1`，无逐事件 PRE/POST/COMPLETE SQ/PRP 行（但 summary hash/flags 可用）。
- doorbell：`doorbell_rewind=84, skip=158, dup=0, cas_fail=0`（advisory）；异常原始事件未被留存（xlog 只显示最新正常序列），无法定位 qid/时序。
- 停止条件触发（证据不足 + advisory 非 0），未跑 r2+；清理成功。

### 4.4.4 E3 r1 的推理（与 E2-A2 r1 分叉）
1. **不是盘槽问题**：槽 8 页全对，排除“写盘只写 page0”这一分支在本例成立。
2. **不是目标 SQ/PRP 配置问题**：目标 out/in summary 的 SQ 8 qword 解码正确（WRITE/READ、LBA、NLB=7、PRP1/PRP2/list 均正确），三阶段 hash 不变、status=0；单条 READ 只能把目标槽的连续 8 页（`tag0x43 pages72..79`）写入目标帧，不可能产生“page0 目标 + page1..7 岛1 pages89..95”的混合。
3. **不是 IN_PRE 旧内容残留**：IN_PRE 内容与 IN_POST 不同（旧内容=旧 order0 keys 指纹），说明帧在 swapin 前后被真实写入。
4. **必然有第二个写者/归属**：page1..7 是岛1 同 offset 对齐的 7 页 pattern，只能是岛1 chunk `[88..95]` 的 swapin/内存写入也落到了同一物理帧区间 `0x4d8000..0x4dff000`，按页竞争后留下混合页。
5. 机制候选（未定）：FPA/BCB 把已属于目标的 8 页帧再次分配给岛1 chunk；或目标/岛1 chunk 提前释放/双 free 后重分配（UAF）；或岛1 PRP 目标被污染指向重叠区间。需 E4 帧/chunk owner 生命周期追踪区分。

**根因分支**：
- **Branch B（第一优先，E3 r1 强化）**：帧区间重叠/双重归属/提前释放 → 两个 chunk 共用同一物理帧，按页混合。E2-A r6 `[page152, page145..151]` 形态与 E3 r1 一致，应优先归入 Branch B；E1 r5/r2 跨岛/跨文件形态也可由帧双重归属解释待核实。
- **Branch A（独立保留，E2-A2 r1）**：盘槽 `page0=正确、page1..7=全零`、盘槽实证；仍需独立查 NVMe 写/PRP list/槽写侧机制。E3 不能关闭 Branch A。
- 两者是否共享更底层 allocator/free-list 竞态由 E4 验证，但现象层已分立，不应再混为单一假设。

---

## 4.5 E4：帧 owner 生命周期 + 持久证据 + 真实门铃/CQE 断言（2026-12-24）

### 4.5.1 E4 诊断新增
- 帧/chunk owner 生命周期：静态活跃帧区间表 + seqlock 历史环，覆盖 swapin alloc、
  swapout free、回滚 free、resident/SWAPPED 归槽、anon/inode/CoW/tmpfs chunk alloc；
  断言 `FRAME_DBL_ALLOC/FRAME_BAD_FREE/FRAME_DBL_FREE/OWNER_MISMATCH/SIZE_MISMATCH`；
  key 历史环保留 `gen_reset/victim` 旧代 `area/slot/out_pa/in_pa/phase`。
- 持久 per-bind E3 证据随 `swap_nvme_bind_t` 保留（SQ/PRP 三阶段 hash、flags、PRE SQ/PRP
  快照、owner/list 生命周期），不再依赖全局 trace ring / direct-map summary 存活；
  `evidence_insufficient` 以持久 `phase_mask==0x7` 为主。
- 真实门铃序列：`sq_dorbell_write` MMIO 前后记录 `real_seq/prev_written_tail/tsc_pre/post`，
  断言 `DOORBELL_REWIND_REAL`；doorbell 异常事件独立环。
- CQ/PRP 断言：`CQE_DUP/CQE_UNEXPECTED_CID/PRP_FREE_BEFORE_COMPLETE/PRP_REUSE_OVERLAP/
  PRP_FREE_SHAPE_MISMATCH/PRP_OWNER_MISMATCH`；`SWAPOUT_EARLY_FREE/CHUNK_RELEASE_GUARD_FAIL`。
- 只读 `ummu xlog` 扩展：`frame_evt/frame_live/e4_frame_ring/e4_assert/e4_assert_summary/
  key_hist/e3_doorbell_abn/conflict live_only` 等；栈安全静态 scratch。
- 诊断树仅在 worktree（不入主树）；BSS 84 MiB（相较 E3 44 MiB 增约 40 MiB，运行记录
  `meminfo` 对照）。

### 4.5.2 E4-0 正常对照（xctl）与 E4-1 r1 观测
- `xctl` 正常轮：持久证据/新字段/压力自检/swapcheck 全过、`frame owner` 全 0；
  但 `CQE_DUP=192`（恰好 `3×64` 整环扫掠）、`DOORBELL_REWIND_REAL=9`。
  - 逐事件 `tsc_pre/tsc_post` 显示至少 3 次**真实 MMIO tail 回退**
    （如尾写 `tsc_post(22) < tsc_pre(21)` 的 18→17）；每次紧邻一次 64-slot
    `CQE_DUP` 扫掠。`CQE_DUP` 事件中既有 `fly=0,tok=0`（已释放槽收到陈旧 completion），
    也有 `fly=1,tok=0`（同槽释放前收到第二次 completion）→ 非探针假阳性。
- `E4-1 r1`（order3 生产配方，首轮即复现、4 岛 PARK、无 PANIC）：
  - `FRAME_DBL_ALLOC=FRAME_BAD_FREE=FRAME_DBL_FREE=0`，`e4_assert_summary` 除
    `CQE_DUP=448→576`、`DOORBELL_REWIND_REAL=21→24` 外全 0；`SWAPOUT_EARLY_FREE/
    CHUNK_RELEASE_GUARD_FAIL/PIN_AFTER_LATCH` 未命中。
  - shared 失败帧：owner 历史 `tmpfs_chunk_alloc→swapout_free→swapin_alloc` 连续合法；
    IN_POST/peek 帧内容为 `0x17020000, 0x17021000..0x17027000, 0`，即
    `build_PRP_root` 的 PRP list 页样式（不是页表项）；盘槽终态却是同共享文件另一页
    pattern；期望 OUT 源帧内容正确、IN bind LBA/PRP/status/hash 自洽。
  - id3 失败帧：owner 为 `key7895 gen7916 slot0x2c30 order3`；失败帧首部为期望
    `page897` 的前一 chunk 同位页 `page889`（page-8）；按当前 owner LBA 提取的盘槽终态
    为另一岛 anon chunk（非 id3 期望、也非帧内容）；旧自动匹配选中的 key14816 只是历史
    OUT-only 槽，保留对照。

### 4.5.3 E4 推理
- E4 frame owner 表全 0 + owner 历史合法，**降级“UMMU swap 帧被 FPA 双分配/提前 free”**
  这一 Branch B 子假设；但该表**不覆盖 PRP list 页、PTE 页、swap slot、未走簿记的 FPA
  分配**，`FRAME_DBL_ALLOC=0` 不能为 Branch B 整体排除。
- 盘槽被另一写法覆盖 + 帧出现 PRP list 残留/旧 chunk 页，与“陈旧 SQ 描述符被重放、
  旧 CQE 提前完成”高度一致：目标命令自身 SQ/PRP hash 稳定只能排除自身配置错误，
  不能排除同一 SQ 上旧命令被控制器重放或旧 completion 落到复用槽/帧/PRP 页。
- **直接代码缺陷（审计+实测）**：`try_cmd_submit` 在 `sq_lock` 内更新 `tail_idx`，但
  `sq_dorbell_write(qid,new_tail)` 在**锁外**执行；同 SQ 并发提交者可把较小 tail 晚写
  到 doorbell，真实 MMIO 顺序回退。xctl 的 `tsc` 顺序与 `3×64` CQE_DUP 构成直接因果链。

---

## 4.6 E5：doorbell 锁内发布单变量修复与 KVM A/B（2026-12-24）

### 4.6.1 修复（唯一业务改动）
- `try_cmd_submit`：把 `sq_dorbell_write(qid, new_tail)` 移入 `sq_lock` 临界区，紧随
  SQ/谓词/`tail_idx` 更新之后、guard 析构之前；`sq_dorbell_write` 内编译屏障 →
  doorbell store → `mfence` 不变；不新增锁、不改 `cq_lock > sq_lock` 锁序。
  `Docs/LockDiscipline.md` 与 `completion_word_draft.md` 同步说明。
- A/B 用诊断 worktree 叠加同一修复（保留 E4 断言可比），另导出干净生产 patch
  （仅业务 1 处改动、无诊断），主树按干净 patch 落地。

### 4.6.2 KVM A/B 结果（同生产 order3 配方，4×90MB、seed778、hold25s、watermark 95/96）
- `fix1-xctl` 正常对照：`CQE_DUP 192→0`、`DOORBELL_REWIND_REAL 9→0`，其余断言/帧 owner
  全 0；`swapcheck ok=1`、持久证据/hash 自洽。
- `fix1-order3`：**8/8 轮 PASS**（4 岛全 `ISLAND_ALL_OK`，无 PARK/PANIC/超时，
  swapcheck 全 ok）；r7/r8 采到 post-pass xlog，`CQE_DUP=0`、`DOORBELL_REWIND_REAL=0`、
  `FRAME_DBL_ALLOC/BAD_FREE/DBL_FREE=0`、live conflict=0。
- 对照 E4 基线（同一配方首轮即 4 岛 PARK + CQE_DUP 448/门铃回退 21）：满足单变量 A/B
  根因判据。生产干净修复在主树构建 + 相关宿主测试/FPU/hygiene/TCG `BOOT_OK` 通过。

### 4.6.3 9B-1 根因结论与未闭环项
- **根因（KVM A/B 确认）**：NVMe `try_cmd_submit` 锁外 doorbell → 同 SQ tail 回退 →
  控制器重放陈旧 SQ 条目/产生旧 CID 重复 completion → 旧 READ/WRITE DMA 与提前完成
  命中已复用/释放的帧、PRP list 页、swap 槽 → 多岛并发 swap 下静默数据损坏/错页。
- **E4 frame owner 表未覆盖的下游放大面**：PRP list 页（且 alloc 整块 vs 逐 4K free
  形状不一致，`list_pages>1` 时真实缺陷）、PTE 页、swap slot owner；本轮未改这些业务
  路径，作为后续加固项（不得与 doorbell 修复混为一谈）。
- **未闭环**：LpVice 实机尚未用修复后镜像重跑验证（P0-2/P0-3 仍待监制放行）；
  实机 `shared_mismatch`、swapstat/swapcheck 计数差、wait 超时需重跑观察是否同源消失；
  `evidence_risk` 已按容量预警处理（非证据丢失）；修复前 E4 诊断镜像/原始日志归档见 §9。

---

## 5. 证据链逐步推导（r1 现场）

### 5.1 逐步排除
1. **源帧 fill/用户态写错？**
   - OUT_PRE 与 OUT_POST 8 页均精确期望，且 fill 后/无 swap 对照正常 → 源帧正确。
2. **swapout 期间源帧被并发改写？**
   - OUT_PRE == OUT_POST == 期望，8 页无变化 → 源帧在提交前后未被改。
3. **swapin 读错槽 / TLB 旧值 / 读时在飞 DMA？**
   - 盘上目标槽 LBA 本身就是 page0 正确、page1..7 全零；IN_POST 与盘上一致；
     in bind 的 LBA/PRP/status 自洽 → swapin 读到的是盘上真实内容，不是读错/旧 TLB。
4. **目标帧被清零/覆盖（swapin 后）？**
   - 盘上槽 page1..7 已为零，page0 仍正确；不是"目标帧被外部清零"能解释（否则盘上
     仍应正确）。
5. **swapout 多页写只落盘 page0？**
   - 8 页 I/O = `PRP1`（page0）+ `PRP2` 指向 PRP List，list 0..6 指向 page1..7；
     观测正好是"page0 正确、page1..7 全零"，与 PRP 列表 7 项失效/未见/被清零的结构
     一一对应。
   - out bind 中 `pl0..6` 在**提交返回后/完成时**读取是正确的，说明"完成时 list 页
     内容正确"；但**不能证明设备取命令/取 list 时刻内容正确**（见 §6）。
6. **slot 被另一写命令覆盖 page1..7？**
   - 目前未见 LBA 重叠/同槽并发写证据（advisory conflicts=0，且无其他写记录指向该
     slot 的 page1..7）；不能完全排除，需要下一轮 slot 所有权/写命令记录核对。

### 5.2 与历史案例的统一（谨慎）
- E2-A r6 `[page152, page145..151]`：若 slot 是复用旧 slot（前一任内容为 page144..151）
  且本次 swapout 只覆盖 page0=page152 → 正好得到 r6 形态；与 r1"新/零 slot 只覆盖
  page0 得 page0 正确 + page1..7 零"是同一机制的两种 slot 旧内容形态。
- E1 r5 整页变成另一共享文件 pattern / E2-A r2 跨岛 page153：也可由 slot 复用后只覆盖
  page0 或部分页、其余保留前一任内容解释；但"整页另一 pattern"也可能对应其他路径，
  需 slot/LBA 记录佐证。
- **E1 r1 页内 word248 分裂**（page949 前 248 字 + page941 后 264 字）**不能**由
  "只写 page0"解释；它是页内 1984B 切分，仍应保留为独立子观察（可能是 DMA 部分写/
  并发帧覆盖/UAF 等），不要强行并入主根因后关闭。

### 5.3 当前主假设与强度
**主假设（强证据，机制未定）**：swapout 的 8 页 NVMe 写命令在设备执行时只实际写入了
PRP1 指向的 page0，PRP2 列表对应的 page1..7 未被有效写入（写零或未落盘）。

**未区分的子机制**（按下一步如何反证排列）：
1. **PRP List 页在设备取列表时刻内容不可见/为 0 或被改写**：列表页来自 FPA；虽然代码
   顺序是 `build_PRP_root` 清零+填项 → `try_cmd_submit` 写 SQ → `sq_dorbell_write`
   （有编译屏障 + doorbell 后 mfence），但当前记录点在提交返回后，无法证明设备看到
   列表的瞬间内容；可能是 store 可见性/缓存/编译-QEMU 交互，或列表页被其他路径清零/
   提前释放复用（UAF/双分配）。需门铃前快照 + 完成前复读 + FPA owner 记录。
2. **命令提交并发/门铃顺序**：`try_cmd_submit` 在锁内写 SQ 与 tail，**锁外**写
   doorbell；两个并发提交者可能把较小 tail 后写到 doorbell（tail 回退）或命令/列表
   生命周期交错。需记录每次 doorbell 值/先后/同 SQ 并发与 SQ entry 前后快照。
3. **PRP 根表/完成回收竞态**：`try_queue_one` 在 `try_cmd_submit` 返回后才写
   `prp_table[slot]`；注释假设同一 bio 泵循环只在本线程 reap，但需核实在高并发/中断
   路径下是否有别的上下文可能更早 reap 并 `destroy_PRP_root` 释放列表页（列表页被
   清零/复用）。需记录列表页 alloc/free/owner 时间序。
4. **slot/LBA 分配重叠或后台覆盖**：另一命令/写零覆盖同一 slot 的 page1..7；当前
   advisory 冲突为 0 无直接证据，但缺生命周期严格过滤；需 slot 所有权/写命令全量核对。
5. **设备/QEMU 模型 PRP2/多页写处理**：需阳性对照（直接构造 8 页写/读回校验）验证
   基础命令路径；若门铃前 SQ/PRP 快照与完成前一致而盘仍只写 page0，则指向设备模型
   或更早的命令字段构造。

### 5.4 active 影子表异常（不是数据根因，但必须分清）
- `active_pins=5043` 是 key 粒度（无 IN_POST 的活跃/未完成 key 数），不是
  `g_active_seg[4096]` 的占用量，不能直接和 4096 对账。
- `active_evictions=1` 表示某次 PRE 插入在 64 探测窗内找不到空/匹配槽，强制覆盖；
  `active_update_fail=1` 表示某次插入/清除 BUSY/claim 失败或清除未命中。
- 该影子表只服务 `ummu xlog` 绑定 NVMe 摘要，不参与 swap/NVMe/PTE 数据路径，因此不是
  盘上数据损坏根因；但它触发派单硬门禁导致 r1 停批，下一轮前需修对称清除（PRE/POST
  所有失败/回滚路径都清）并输出占用/clear_miss/busy/claim_fail 计数。
- 本次 r1 因门禁停批，id1/id2 未做独立 peek/xlog，只能作为 id0 现场证据使用。

---

## 6. 相关代码路径（供复核时对照）

> 行号会随提交漂移，以下以函数/文件为准。

- `src/arch/x86_64/core_hardwares/NVMe/PRPs.cpp`
  - `prp_list_page_zero`：分配 PRP list 页后整页清零；
  - `prp_list_write_entry`：写 list 项（volatile 直写）；
  - `build_PRP_root`：≥3 页时分配 list 页、清零、填 page1..N；
  - `destroy_PRP_root`：完成回收时释放 list 页。
- `src/arch/x86_64/core_hardwares/NVMe/nvme_gendisk_queue.cpp`
  - `try_queue_one`：选择 qid、`build_PRP_root`、构造读/写命令（`NLB = count-1`,
    `PRP1/PRP2`）、调用 `try_cmd_submit`；**提交成功返回后**才把 `prp` 写入
    `ctrl_->prp_table[...]`。
- `src/arch/x86_64/core_hardwares/NVMe/NVMe_interrupts.cpp`
  - `try_cmd_submit`：`sq_lock` 内检查 state/flying、写 `sq_ring[cid]=cmd` + cid、
    推进 `tail_idx`；**出锁后**调用 `sq_dorbell_write(qid, new_tail)`。
- `src/arch/x86_64/core_hardwares/NVMe/NVMe_utils.cpp`
  - `sq_dorbell_write`：编译屏障 → 写 doorbell → `mfence`（注意 mfence 在 doorbell
    写之后；文档注释写的是"队列写 → 编译屏障 → doorbell → mfence"）。
- `src/arch/x86_64/core_hardwares/NVMe/nvme_gendisk_reap.cpp`
  - `try_reap`：检查 block token（完成谓词）、读 CQE/status、取 `prp_table[slot]`、
    `destroy_PRP_root` 释放列表页、`release_cmd` 清槽。
- `src/ummu/swap.cpp`（诊断 worktree `wp9b1-e2a2-diag` 中）
  - `swapout_launch_`/`swapin_launch_` → `submit_all_` → 记录 OUT_PRE/IN_PRE → 提交；
  - `swapout_wait`/`swapin_wait` → `wait_all_` 后记录 OUT_POST/IN_POST；
  - `swap_diag_capture_internal`：记录阶段指纹/更新保留表/active 页索引；
  - key 池/LRU/索引 CAS/bind 并发控制、active 影子表（仅诊断）。
- 关键代码事实与待证：
  1. PRP list 写先于 `try_cmd_submit`/doorbell（代码顺序看似正确），但**设备实际
     看到 list 的时刻**未被记录；
  2. `mfence` 位于 doorbell 写之后；x86 TSO 通常保证 store-store 序，但 MMIO/UC 与
     并发门铃/内存可见性是否在 KVM 下存在问题需以门铃前快照实测；
  3. `prp_table` 在提交返回后写；回收依赖"只有提交线程 reap"，需验证并发/完成时序；
  4. `try_cmd_submit` doorbell 在 `sq_lock` 外，多个提交者同 SQ 时门铃写顺序理论上
     可能乱序（tail 回退/交错），是独立的提交层候选。

---

## 7. 目前能写/不能写进结论的内容

### 7.1 已证
- 失败页在读取时刻的**物理帧内容**可以确实错误（E1 r1/r5 peek 直接读物理帧；E2-A2 r1
  盘槽与 peek/IN_POST 一致）。
- E2-A2 r1 目标 chunk：源帧在 swapout 前/提交后均正确；目标 LBA 盘上内容 page0 正确、
  page1..7 全零；swapin 后目标帧与盘上一致。
- `ummu xlog` 栈溢出（E2-A r8 #DF）是诊断 bug，不是 9B-1 数据损坏证据；E2-A2 修复后
  压力自检不再复现。
- active 影子表异常是诊断表自身事件，非数据路径根因；`active_pins` 与 4096 表无对账关系。
- 诊断保留表/索引/bind/冲突检查有各自并发/语义坑，必须与数据根因分开记录。

### 7.2 强指向但未最终证明
- 主假设：swapout 的 8 页 NVMe 写只落盘 page0，PRP2 list 对应 page1..7 未生效/被清零/
  未写。
- 尚不能区分：PRP list 可见性/时序、PRP list 页 FPA 生命周期/UAF、SQ 命令/门铃并发、
  slot/LBA 覆盖、QEMU/设备模型 PRP2 行为。

### 7.3 仍未纳入主链的独立观察
- E1 r1 页内 word248 分裂（部分写或并发帧覆盖/UAF）。
- E1 r2 / E2-A 某些“walk+帧正确但 PARK 旧值”的使用态现象（stale TLB vs 延迟完成，候选）。
- E2-A r2 跨岛 page153 整页（可由 slot 复用+只写 page0 解释，但缺 LBA/slot 记录直接对拍）。

---

### 7.4 E3 之后的更新（2026-12-24 凌晨）
- **E3 r1 已证实 Branch B 现象**：盘槽 8 页全对、target SQ/PRP 三阶段 hash 不变/owner 正常，但目标帧 IN_POST 为 `[目标 page72, 岛1 tag0x41 pages89..95]` 的 offset 对齐混合页；`peek` 与 IN_POST 一致。
- 因此第一根因候选更新为 **帧区间重叠/双重归属/提前释放（Branch B）**；E2-A2 r1 的 **Branch A（写槽/PRP list 只落 page0）** 独立保留。
- E3 诊断容量缺陷实证：trace ring 8192 在 order3 / 正常 xctl 30s 下会覆盖目标事件；summary 24576 在 abort2 被 token 覆盖导致 `summary_found=0`；conflicts 18 全是 historical order0 帧复用 advisory；doorbell 84/158 缺少异常原始序列。E4 必须先持久化 per-bind E3 证据并扩大/修正查询。

### 7.5 E4/E5 之后的更新（2026-12-24 中午）
- E4 帧 owner 表全 0 且 owner 历史合法 → UMMU swap 帧 FPA 双分配/提前 free 降级；未覆盖的 PRP list/PTE/slot 与 stale SQE/CQE 为重。
- E4 直接抓到 `doorbell_rewind_real`（真实 `tsc_pre/post` MMIO 回退）+ `cqe_dup` 整 64-slot 扫掠（正常 xctl 亦 3×64）。
- E5（doorbell 移入 `sq_lock`）单变量 A/B：xctl 两计数归零；order3 8/8 PASS（基线首轮即失败）。**9B-1 根因按 NVMe doorbell 锁外写收口（KVM 证据）**；实机重跑与下游加固项见 §4.6.3。

### 7.6 E6 之后的更新（2026-12-24 夜间）：orphan inode 根因闭环与 LpVice 验收
- LpVice 修复镜像首次实机跑（r1–r3 PASS）在 r4 cleanup 暴露 `nlink=0` orphan
  inode（4K sync 文件）；收紧驱动解析 `nlink==0` 后按 `FAIL_RESIDUAL` 停批。KVM
  r3sync 复现脚本随后多次命中同形态，并出现 cow 1MiB 与 shared 8MiB 形态。
- 诊断推进（仅诊断 worktree，不入主树）：inodediag（`i_count_eff/rmap/dentry_aliases`）
  → alias 身份/file_refs → 无锁 pf pending 字段 → `vfs_dentry_free` 陷阱与 alias
  指针归属字段。命中现场显示 live dentry 的 `d_name` 缓冲内容被其他堆字符串覆盖
  （`user_priv`/`uthread:*`/`stderr.*.tx` 等），`alias_bucket_matches=0`，而 dentry
  结构体/链仍存活 → dcache key 失配，unlink 新建另一 dentry 摘条目，旧 dentry 继续
  以正项 alias 持 inode 引用。
- **根因一（orphan + alias 名称损坏）**：`Ktemplats::RBTree::insert(const T value)`
  按值传参；`task_pool::commit(src)` 插入 `task` 时浅拷贝 `char* name`，insert 返回时
  临时副本 `~task()` 释放刚分配的名字缓冲；收尸 `task_pool::release()` 节点析构再次
  `delete[]`，把已复用的 dentry `d_name` 缓冲二次释放。修：`insert(const T&)` +
  回归测试（commit `a31efe4b`）。
- **根因二（shared 8MiB `borrow=90/other_refs=1`）**：`private_file_release()` 对
  `map_count>0` 的 detached BORROWED alias 延迟退休，而撤 PTE 扣 `map_count` 路径不
  触发 `retire_borrowed`；invalidate 未核实 PTE 是否实际清掉即摘树制造孤儿，源 inode
  引用与源 `borrow_count` 永久滞留。修：pending_borrowed 挂起表 + 撤 PTE 唤醒退休 +
  invalidate 时序/CoW 条件/finalize 断言（commit `03e31968`）。
- **dcache 加固**：同键唯一化（`d_add` 返回 canonical）、`d_instantiate/d_move`
  fail-safe、`dput` 归零复核、alias 摘链一致性与 unlink 兜底去重（commit `30b71793`）。
- 验证：三修复组合诊断镜像 KVM `r3sync` 累计 **30/30 完整轮次**通过（`nlink=0` 0、
  PF 0、rm ENOENT 0、alias 名称异常 0、panic 0；仅 1 次既有基线 wait hang，记录后换
  part 完成）。LpVice 实机按收紧驱动连续 **4/4 轮 PASS**：每轮 cleanup 后
  `unlinked_inodes=0/Owned_residual=0/inflight=0/io_pool=0`，无 PANIC/看门狗超时/PF/
  orphan；证据归档 `real_mechain_test/logs/raw/20261224-195933_lpvice_phase9_fix_all/`。
- 遗留独立观察：KVM 干净基线亦偶发 wait 60s hang（无 panic，岛/mode 不固定），与本次
  修复无关，另立 WP 抓全 CPU/任务栈；PRP list 形状/CQE 代次/slot owner 加固另立 WP。

## 8. 下一轮如何反证/收敛（E4 草案，已于 2026-12-24 执行；保留历史设计）

E3 已证明目标帧被岛1同 offset chunk 混页；E4 的首要目标是回答：
**帧区间 `0x4d8000..0x4dff000` 是否同时被目标 chunk 与另一 chunk（疑似岛1 pages88..95）
分配/释放/持有**。

前置/诊断修复（仅诊断 worktree，不得改业务行为）：
1. **帧/chunk 生命周期 owner 追踪（E2-C 升级为 E4 主线）**：
   - 在 `swapin_launch_` 帧 alloc、`swapout_wait` 提交后 free、launch/wait 失败回滚 free、
     `ummu_chunk_release.cpp` resident free / SWAPPED 归槽等点记录
     `ALLOC/FREE/ROLLBACK_FREE`（gseq/tsc/cpu/pa/size/order/caller/area/slot/key/phase/rc）；
   - 静态活跃帧区间表：alloc 检查是否与现有 active chunk 区间重叠 → `FRAME_DBL_ALLOC`；
     free 检查 owner 匹配/重复 free → `FRAME_BAD_FREE/FRAME_DBL_FREE`；保留历史 ring 供按
     PA 查询 alloc/free 序列；
   - 不改变分配顺序；若加簿记用纯原子表/极短叶锁并遵循 LockDiscipline，不污染业务锁序。
2. **持久 per-bind E3 证据**：
   - 把目标 bind 的 PRE/POST/COMPLETE SQ hash/flags/PRE SQ raw、PRP list 前 8项/FNV、
     owner token/seq/free、list_pa/list_pages/free_seq 持久随 bind 保留（不靠全局 trace
     8192 或直接映射 summary 24576 存活到 PARK）；或有效扩大并 pin 目标命令事件；
   - 修复 xctl abort1/abort2 的容量覆盖（正常 30s 轮不可丢目标/旧 key 摘要）。
3. **Doorbell 异常环**：保存所有 `flags!=0` 的 doorbell 事件及前后正常值到独立 ring
   （qid/value/prev/cap/cpu/gseq/tsc/flags），并与 `sq_lock` 内新 tail 序列关联，区分
   “解锁到 MMIO 前被抢占（真实乱序）”与“MMIO 后记录前被抢占（记录器顺序）”。
4. **key/chunk 历史与冲突修正**：
   - 保留 `area/slot/gen` 历史（slot 复用不覆盖旧代关键 out_pa/in_pa/phase），xlog 查目标
     帧范围历史匹配；默认输出所有 matched keys（或 `all` 模式），避免 `shown=4` 漏岛1 key；
   - conflict 用真 live owner/chunk 生命周期过滤，不再把旧 OUT-only 历史帧当活跃；明确
     advisory 与硬证据的区分。
5. **NVMe 诊断保留**：SQ/PRP pre/post/complete hash/flags 仍保留；Branch A 的写槽清单化
   仍需后续独立验证（盘槽回读、PRP list 可见性/生命周期）；E4 观测不得改门铃/提交顺序。

E4 运行矩阵：
- E4-0：`xlog self`/阴性/`--no-swapon`/压力自检 + xctl 正常 36s 轮；确认持久证据不丢、
  `FRAME_DBL_ALLOC/FRAME_BAD_FREE/FRAME_DBL_FREE=0`、原门禁全 0、无 PANIC/超时。
- E4-1：同 order3 配方 1 轮验证诊断输出，未复现则跑到 2–4 轮（基线复现率高）；失败后
  立即保留全部 PARK/peek/xlog/owner 历史/目标槽盘字节 qcow2 并停批。
- 判定：
  - 出现 `FRAME_DBL_ALLOC`/`FRAME_BAD_FREE/DOUBLE_FREE` 且涉及目标帧/岛1 chunk →
    直接证明帧生命周期/分配器根因；
  - alloc/free 历史正常但目标帧仍混页 → 查所有 in-flight swapin/out 的 PRP 目标物理
    范围是否与目标帧重叠（另一命令 DMA 目标重叠）；
  - owner 与 PRP 均无重叠 → 回 NVMe/设备/QEMU/doorbell 假设，设计单变量 A/B（先取证
    后改行为，需人类监制批准）。
- 每轮记录判定；失败即停，不写 tmpfs；LpVice 继续暂缓；E2-B 仅在“四阶段/帧正确而
  PARK 读旧值”型样本出现时启用。

---

## 9. 证据索引（仅路径，不入 git）

- 基线复测：`real_mechain_test/logs/raw/20261223-193902_wp9b1_kvm_baseline_head/`
- E1：`real_mechain_test/logs/raw/20261223-201332_wp9b1_kvm_e1_diag/`
- E2-A：`real_mechain_test/logs/raw/20261223-213436_wp9b1_kvm_e2a_diag/`
- E2-A2：`real_mechain_test/logs/raw/20261223-224857_wp9b1_kvm_e2a2_diag/`
  - r1 现场：`round_r1/`（PARK 原文、peek、`180_scene_id0_xlog_tid_*.out`、
    `xlog_gates.log`、driver/serial）；控制：`round_xctl/`、`round_smoke/`
  - r1 派生盘：`artifacts/A.work.qcow2`（持久归档，sha256 见测试证据）
- E3：`real_mechain_test/logs/raw/20261224-001001_wp9b1_kvm_e3_diag/`
  - r1 现场：`round_r1/`；控制：`round_xctl/`、`round_xctl_abort1/`、`round_xctl_abort2/`、`round_smoke/`
  - r1 盘槽/镜像：`artifacts/r1/{A.work.qcow2,slot_lba0x80ab0_8x4k.bin,slot_extract.txt}`
  - 持久运行 outdir：`/home/PS/PS_git/OS_pj_uefi/worktrees/out/wp9b1-e3-runs/`
- E4（帧 owner/持久 bind/真实门铃+CQE 断言）：
  `real_mechain_test/logs/raw/20261224-120410_wp9b1_kvm_e4_diag/`
  - xctl `CQE_DUP=192/DOORBELL_REWIND_REAL=9`、r1 4 岛 PARK、artifacts/r1 槽（含正确
    key7895 LBA0x82d30 槽与 shared 槽对照）、harness/fields 副本。
- E5 fix1 A/B（doorbell 移入 sq_lock + E4 诊断）：
  `real_mechain_test/logs/raw/20261224-122317_wp9b1_kvm_fix1_ab/`
  - xctl 断言归零、order3 r1..r8 全 PASS；摘要 `fix1_summary.txt`。
- 主树干净修复 patch：`worktrees/out/wp9b1-fix1-clean.patch`；诊断 diff/构建日志：
  `worktrees/out/wp9b1-{e4-diag,fix1-diag}-*`（临时，非契约）。
- E6 orphan/alias 诊断与验证（2026-12-24 夜）：
  - KVM r3sync 命中/诊断证据（raw，untracked）：
    `real_mechain_test/logs/raw/20261224_wp9b1_run3_inodediag_15/`、
    `20261224_wp9b1_run4_dcachefix_30/`、`20261224_wp9b1_run5_dcachefix_diag/`；
    worktrees 阶段证据：`worktrees/out/wp9b1-r3sync-kvm/run8_aliasdiag2/`、
    `run18_combodiag_part2/`、`run22_combodiag3_summary/`（combodiag3 30/30）。
  - 修复 clean patch：`worktrees/out/wp9b1-{taskfix,pffix3,dcachefix}-clean.patch`；
    诊断组合 diff：`worktrees/out/wp9b1-combodiag3-diff.txt`（临时，非契约）。
  - LpVice 实机 4/4 验收证据（raw，untracked）：
    `real_mechain_test/logs/raw/20261224-195933_lpvice_phase9_fix_all/`
    （`summary.json`/`verdict.txt` 等；机器事实只留该仓）。
- 诊断 worktree 持久路径（不再是 /tmp）：
  `/home/PS/PS_git/OS_pj_uefi/worktrees/wp9b1-e3-diag` 等；diff/log 在
  `/home/PS/PS_git/OS_pj_uefi/worktrees/out/`。
- 上一轮失败教训：`real_mechain_test/logs/raw/20261222_wp9b1_kvm_*`、
  `20261223_wp9b1_kvm_*`（见 lessons §4）
- 诊断 worktree（临时，不入 git，重启可能丢）：
  `/tmp/opencode/wp9b1-e1-diag`、`/tmp/opencode/wp9b1-e2a-diag`、
  `/tmp/opencode/wp9b1-e2a2-diag`；对应 diff 已复制进各自证据目录。
- kernel 文档：`vfs_0.2.3_phase9_9b1_diagnosis_draft.md`（总览/实验矩阵）、
  `vfs_0.2.3_phase9_9b1_investigation_lessons_draft.md`（失败教训）、
  `vfs_0.2.3_phase9_anomalies_draft.md`（实机第一路异常）、
  `vfs_0.2.3_phase9_lpvice_draft.md`（角色/流程）。

---

## 10. 复核清单（给人类监制逐条挑刺用）

1. E1 是否真的排除了"只是 TLB"？r1/r5 的 `peek` 读取路径有没有可能本身读错物理帧？
   （窗口/RAM 校验、PTE walk 与用户读地址是否同一 AS/tid；E1 报告有链式核对。）
2. E2-A2 r1 的盘槽读取是否可能读到被 QEMU 缓存/未 flush 的中间态？qcow2 读取时点、
   文件时间戳、与 QEMU 退出关系是否需要更严格确认？
3. "page0 正确、page1..7 全零"与 PRP1+PRP2 list 的结构对应是强线索还是巧合？有没有
   其他机制（slot 被另一命令写零、slot 释放清零、QEMU 异步 flush 顺序）能造出同样形态？
4. `sq_dorbell_write` 的 mfence 在 doorbell 后是否足够？x86 TSO 下是否仍可能让设备
   早于 PRP list 看到 doorbell（MMIO/UC、QEMU/KVM 内存模型）？门铃前快照能否证明。
5. `prp_table` 在提交返回后写是否真安全？是否可能被其余上下文提前 `try_reap`？
6. `try_cmd_submit` 锁外 doorbell 的并发乱序是否可能导致命令重复/错位？与 r1 形态是否
   吻合（还是另一个独立 bug）？
7. active 影子表异常是否可能反向影响业务（本设计声称仅诊断只读影子表，需确认没有写
   任何业务结构/锁/共享缓存行假共享导致时序扰动）。
8. 诊断观测本身（FNV 读取 4 次整帧、1–32MiB BSS、每阶段 FNV 循环）是否改变失败率/
   时序？对照数据（xctl/E1/E2-A/E2-A2 失败率 ~60%）是否足够说明未显著改变？
