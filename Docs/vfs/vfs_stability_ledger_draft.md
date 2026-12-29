# VFS 稳定性台账 — 字段 / 算法 / 结构寿命的预言（设计方判断，draft）

> 草案 — 2026-12-13 初稿。
> **这是 draft，不是契约。** 它记录的是**会过期的判断**，不是事实；设计方一句话即可覆盖。
> 主文档：`Docs/vfs/vfs_0_2_draft.md`（切片 / 契约矩阵 / 验收口径以主文档为准）。
> 决策上下文进 git log；本文件只回答一个问题：**哪些东西稳、哪些东西短命、到期了谁来复核。**

---

## 0. 为什么单独成册

0.2 世代必然有些东西不变、有些会升级甚至推倒重来。把"哪些字段短命、哪些算法稳"只放在
设计方脑子里，有三个后果：

1. 下轮交互就丢了（AI 无跨会话记忆，仓库文本是唯一持久通道）；
2. 设计方本人也会忘——短命判断通常带**触发条件**（"等多进程来了再看""等 xattr 落地这个位要拆"），
   触发条件恰恰最先静默过期；
3. 影响过决策的判断不落文本，违反 `CONSTITUTION.md` §6.2（思维可见性）与史官纪律。

但也**不把它硬化成契约**：短命判断写成契约，就会把"合理演进"判成"违约"。
所以本文件是 **draft-only 台账**——显性化，但不硬化。

**总判定规则**：凡是**影响过决策**的判断，至少留一行台账或一条 commit；
从未影响决策的纯直觉，可以留在脑子里，不必记。

---

## 1. 三档定义

| 档 | 含义 | 改动纪律 |
|---|---|---|
| **冻** | 契约级不变量，改它 = 破坏身份/语义 | 不走本文件，走主文档 + UABI 纪律 |
| **软** | 可改，但改前要做决策并记录理由 | 改时更新本行 + commit 写明取舍 |
| **实验** | 预期被重写；只为当前切片凑数 | 验收时必须"转正 / 删除"二选一，不许静默留存 |

每条必须有 **复核触发**。没有触发条件的"冻"是隐藏的教条，没有触发条件的"实验"是垃圾场。

---

## 2. 台账

> 关联回归项指向主文档 §16 附录 A 的两层（机制不变量 / 政策取舍）。
> 标「永不复核」= 真契约，只有设计方明确修宪才动。

| 条目 | 档 | 判断依据 | 复核触发 | 关联回归项 |
|---|---|---|---|---|
| 对象图 `superblock → inode → dentry / file` | 冻 | 对象模型地基，改它等于重写 VFS | 永不复核 | 全部 |
| inode 身份键 `(sb, i_ino)` | 冻 | 唯一性 / 缓存 / 回写正确性 | 永不复核 | 身份唯一性 |
| dentry 身份键 `(parent inode, name)` | 冻 | 同上 | 永不复核 | 身份唯一性 |
| 同一键 → 同一活对象（全系统唯一） | 冻 | 两个同键对象 = 双重真相 | 永不复核 | 身份唯一性 |
| dcache 语义：**缓存非真相** / 负项 / 失效规则 | 冻 | 后端（如 RavenFS B+ 树）才是真相 | 永不复核 | dcache 语义 |
| 路径解析 VFS route walk（逐段 `lookup`） | 冻 | 单一代码路径 | 永不复核 | 路径解析 |
| `fd → file_t*`（每表项 1 个 `f_count`；**D13 确认无 handle 层**） | 冻 | Linux 式引用计数；`dup` 只需多一个表项共享同一 `file_t` | 多进程 `SCM_RIGHTS`/需要全局不可复用号时再评估 handle 层 | fd 生命周期 |
| VFS inode **不字节拷贝**后端 packed inode（container 模式） | 冻 | 防止磁盘格式冻结 VFS 结构体布局 | 永不复核 | 结构纪律 |
| `content_tree` = 页元数据唯一真值；`page_frame_state_mgr` 只做物理账本 | 冻 | 见 `content_tree_draft.md` | 永不复核 | 页元数据 |
| 机制不变量：回收零分配 / 不持页锁跨 I/O / `pin_count>0` 不可回收 | 冻 | 回收正确性（主文档 §5.5） | 永不复核 | 机制测试 |
| 特殊设备 = inode + fops，不做 `if (path)` 分支 | 冻 | 主文档 R7 | 永不复核 | /dev 语义 |
| `st_ino = idx+1`（RavenFS） | 冻 | 外部 ABI（D-10） | 永不复核 | RavenFS 契约 |
| `file_t.f_inode` 永远非空（0/1/2 也是普通 `file_t`：`/stdin.txt`、`/stdout.txt`、`/stderr.txt`，D-3） | 冻 | 禁止空 inode / 环特例；`file_ops` 永远有真实 inode | 永不复核 | /dev 语义 / fd 0/1/2 |
| mount 必须显式传 `max_pages/max_inodes`，不设隐式默认 | 软（**0.2.0 已验：data.tmt**） | statfs/ENOSPC 可复现 | mount options 变更时 | 契约矩阵 mount 行 |
| 目录 `i_size = 条目数` | 软（**0.2.0 已验：namespace/getdents**） | 与 RavenFS 对齐 | 新后端 / stat 语义争议 | 契约矩阵 stat 行 |
| `tmpfs_test` 持久上下文 + `file_t*[256]` 测试 fd 表 | 软（**2026-12-14 转正：0.2.0 全矩阵证人**） | 测试夹具，非契约；已证明可驱动全部错误面 | 接口大改 / 退役决定 | 0.2.0 tmpfs 回归 |
| uid/gid 在 0.2.0 只存不验 | 实验 | 0.2.0 无凭据 | 0.2.0.x 权限补课 | D-17 |
| 分桶 hash 数组的物理形态（桶数 / 冲突链；**全局单表已定**） | 软 | 纯索引实现，不承载语义；2026-12-13 拍板全局单表 | 换索引结构 / 多核分片时 | 身份唯一性（只测语义，不测形态） |
| VFS dcache hash 算法 | 软 | 纯内存索引；**勿与 RavenFS 盘上 XXH64 绑定** | 换索引结构时 | dcache 语义 |
| 全局单表 vs per-sb 分表 | 软（**2026-12-13 拍板：全局单表，键含 sb**） | dcache 是全局缓存；umount 用 `s_dentries`/`s_inodes` 拥有链清理 | 多核分片 / 大 sb 数量 / 锁竞争数据 | 同上 |
| `iops / fops` 成员集合与签名 | **实验（重灾区）** | 能力面随后端长；靠能力位 + 小 vtable 追加 | **每加一个后端（bdev / RavenFS 加入时复核）** | 契约矩阵全行 |
| `inode / dentry / superblock` 结构体字段 | 软 | 由后端能力驱动（主文档 §4 规则 4）；0.2.0 仅 tmpfs 单后端定型 | bdev / RavenFS 加入时复核 | 契约矩阵 |
| 页索引结构（RB → XArray 之类） | 实验 | 纯性能替换 | live 率 / 性能指标出来 | content_tree §3.1 |
| 32K 聚合 / 4K 叶子粒度 | 实验 | 双桶收益未证 | live 率指标落地 | 主文档 §5.4 |
| swap 政策（丢弃 / 换出 / 写回的取舍） | 软 | 同一对象页状态机上的政策，不是并列功能 | 每次 swap 加刀 | 政策取舍 |
| swap 槽粒度 4K / 32K | 软（**0.2.3 已验：固定 4K 逻辑槽；32K 聚合留后续优化**） | 见主文档 §10.2 / swap_design §14；阶段8 碎片化夹具全程按 4K 槽验 | 换槽粒度 / 聚合策略变更时 | 主文档 §10.9 |
| audit 探针运行时形态（std 裁剪 vs `audit-rt`） | 软 | 验证载荷，非 VFS 契约 | 0.2.2.5 实施时 | 主文档 R17 |

---

## 3. 复核流程

1. **每个切片开始时**扫一遍本表「复核触发」列，命中的行在当跳决策；
2. 命中的行必须二选一：**改档 / 写下"不变的理由"**——不许沉默跳过；
3. 「实验」档在对应切片验收时强制转正或删除，不许留成永久半成品；
4. 本文件的改动随所属代码/文档同 commit，message 记判断变化的原因；
5. 本文件与主文档冲突时，**主文档的切片/验收口径优先**；本文件只做"这条能撑多久"的仲裁参考。

---

## 4. 边界

- 不重复主文档的切片、契约矩阵、验收判据；
- 不重复 UABI 的版本纪律（`uabi_versioning_draft.md` §9）与硬契约；
- 机制不变量的真值在主文档 §5.5 / §10.4 / §12，本文件只引用不重定义；
- 一句话可覆盖：本文件任何一行都不构成"必须保留"的理由。


---

## 5. 0.2.3（内存压力与回收）验收状态 — 阶段 8（2026-12-22）

> 代码/测试 commit：`49bf0125`（kswapd 收缩游标修复 + phase7 回归）、`3715b3c4`
> （宿主 phase8 stress + 运行期 `swapstress` + kswapdtest 修正 + 脚本/help）。
> 验收结论：**阶段 8 判绿，`vfs_0_2_draft` §10.9 与 `swap_design_draft` §13 的
> 0.2.3 范围验收项全部通过**；`swapoff`/TRIM 按规划边界延后（不在本刀），
> fire-and-forget shootdown 破坏性反证明确延后（理由见 §5.5）。

### 5.1 `vfs_0_2_draft.md` §10.9 逐项

| # | 验收项 | 状态 | 证据（宿主 / 运行期） |
|---|--------|------|------------------------|
| 1 | anon（tmpfs + pure_mem）换出→换入校验和一致；槽编码/位图一致；槽归还 | ✅ | `phase5_mem_wiring_host` / `phase8_stress_host`（FPA 帧成对归还、槽位图/计数对账一致）；`swaptest`（ram 碎片化 + active p3 两轮）；`swapstress` mixed/borrow/slot（校验和全一致、teardown/换入归还槽、空 storage swapoff 对账）。非空 `swapoff` 按范围边界不在本刀 |
| 2 | bdev 干净页丢弃→再 fault 从 kblk 重读一致 | ✅ | `phase5_mem_wiring_host`、`phase8_stress_host` 混合 3 轮（clean 0 槽）、`swaptest` bdev clean/dirty drop、`swapstress` mixed（bdev clean/dirty 背衬重读一致） |
| 3 | bdev 脏页 sync 写回→drop→重读；Dirty/Writeback 回落 | ✅ | 同上；`swapstress` mixed 断言 `Dirty` 回落/`Writeback=0`；TCG/KVM 末次 `meminfo` 均 `Dirty_pages=0 Writeback_pages=0` |
| 4 | 混合压力（anon+tmpfs+bdev-dirty 同存，各走 policy，无递归，回收零分配） | ✅ | `phase8_stress_host` 3 轮混合 + `operator new` 计数（回收/换入/kswapd 周期 0 分配）；`swapstress` mixed 3 轮（TCG×2/KVM×3 全过）；真实 kswapd 线程由 `kswapdtest` 覆盖 |
| 5 | 无递归/无死锁；SMP 并发换出竞态不丢写/校验和一致/无 UAF/PANIC；fire-and-forget 反证 | ✅（反证延后） | `phase6_concurrency_host`（确定性 teardown/借用/共享单 latch）；`swapstress` shared_teardown 3 轮 + concurrent_race 48 轮（TCG swaps=61/51，KVM swaps=52/53/55，全 0 错误）；TCG/KVM 全程 PANIC=0；fire-and-forget 破坏性反证见 §5.5 延后 |
| 6 | 计数器口径（SwapTotal/Free/Cached、Cached/Dirty/Writeback、pswpin/pswpout）与 vmstat/meminfo 同源 | ✅ | `phase7_vmstat_host`（50 checks）、`phase8_stress_host` 每轮 `swap_global_reconcile`；TCG `swapcheck ok=1 bcb_valid=1 slots_ok=1 counters_ok=1`（pswpin=pswpout=314、steal=366、swapped_chunks=0）；KVM 同（445/445、steal=521、swapped_chunks=0）；`meminfo` VM 段同源 |
| 7 | 边界：止于 swap 容量内不触发 OOM；槽不足保持 RESIDENT、不杀进程、无半换出 | ✅ | `phase8_stress_host` 49 槽耗尽（49 SWAPPED / 7 RESIDENT、无 latch/pin、计数零漂移、还 3 槽后恢复 3 页）；`swapstress` slot_exhaustion（同边界，TCG/KVM 通过）；`swapoff` 不在本刀 |
| 8 | 回归：前序切片全绿；TCG `##KSH_READY##` 无 PANIC | ✅ | 宿主 34 个 `run_*` 全 rc=0（phase7 pass=1435、phase8 pass=248）；`build_image.sh` rc=0 无 `.ltext`；`fpu-vector-check` 0 命中；`hygiene-check` PASS；`tcg-trace.sh` `RESULT=BOOT_OK REASON=MATCH`；TCG/KVM `run-ci.sh` RESULT=PASS、`##KSH_READY##`、PANIC=0 |

### 5.2 `swap_design_draft.md` §13 逐项

| # | 验收项 | 状态 | 说明 |
|---|--------|------|------|
| 1 | anon 换出/换入、槽归还、teardown、空 storage swapoff 对账 | ✅ | 同 §5.1 #1；`swapstress` 每轮 reconcile + 最终 swapoff |
| 2 | bdev 干净页丢弃重读 | ✅ | 同 §5.1 #2 |
| 3 | bdev 脏页写回 drop、Dirty/Writeback 回落 | ✅ | 同 §5.1 #3 |
| 4 | 混合压力三类页各走 policy、无换入递归、零分配 | ✅ | 同 §5.1 #4；宿主 operator new 计数覆盖 reclaim/swapin/kswapd |
| 5 | SMP 换出竞态、写访问阻塞换入、连续多轮无 UAF/PANIC、shootdown 反证 | ✅（反证延后） | `phase6` + `phase8` host + `swapstress` concurrent_race 48 轮/轮次（TCG/KVM 多轮）；反证延后见 §5.5 |
| 6 | 计数器与 meminfo/vmstat 同源 | ✅ | 同 §5.1 #6 |
| 7 | 边界止于 swap 容量；本阶段不支持 swapoff | ✅ | 槽耗尽保持 RESIDENT；`swapoff` 运行期入口与 TRIM 明确不在本刀 |
| 8 | 回归/TCG `##KSH_READY##`/无 PANIC/前序切片 | ✅ | 同 §5.1 #8 |
| 9 | 策略隔离与借用保护（BORROWED 跳过、源页最后、unmap-first/无悬空 PTE） | ✅ | `phase5`/`phase6`/`phase8` host；`swapstress` borrowed_source_last_reclaim（真实 tmpfs+private+AS/PTE：alias 撤除、PTE 不在、private fallback 与源数据一致） |
| 10 | 不过度换出/不先 OOSwap；预算不超；空转树跳过 | ✅ | `phase7_pressure`/`phase7_kswapd`（预算/轮转/空转/停 high）；`kswapdtest` 无压力窗口不回收、真实低压力只回收到 high；本轮修复中止游标漏扫（`49bf0125`） |
| 11 | 引擎两阶段/回滚、池耗尽区分、跨段 `bio_count>1`、swapoff 回滚 | ✅ | `swap_engine_host`(346)/`phase4_release`(64)/`phase5`(214)/`phase6`(154)/`phase8`(248) 全绿；碎片化多 interval 默认夹具贯穿；运行期非空 swapoff 不在本刀 |
| 12 | 入口与窗口（VFS swapon/防呆/gendisk claim/槽 0 头） | ✅ | `phase4_swapon_host`(66)；TCG/KVM `swapon /dev/nvme0n1p3: enabled` + `swapstat` active=1 total_slots=2097152；非空 swapoff 不在本刀 |

### 5.3 阶段 8 运行期验收证据（本机 2026-12-22）

- **宿主**：34 个 `make -C tests/host run_*` 全 rc=0；`run_phase7_kswapd_host`
  `pass=1435 fail=0`；`run_phase8_stress_host` `pass=248 fail=0`。
- **构建/门禁**：`scripts/build_image.sh` rc=0，`readelf -SW kernel.elf` 只有 `.text`
  （无 `.ltext`）；`dev_tools/fpu-vector-check/check.sh` 命中 0；
  `dev_tools/hygiene-check/check.py` `HYGIENE PASS`；无残留 QEMU。
- **TCG trace**：`scripts/run/tcg-trace.sh --outdir /tmp/opencode/tcg-trace-p8-final --timeout 90`
  → `TAG=trace RESULT=BOOT_OK REASON=MATCH ELAPSED=5s`。
- **TCG 压力回归**（`--accel tcg --timeout 90 --keep`）：
  `scripts/run/run-ci.sh --accel tcg --timeout 90 --keep --outdir /tmp/opencode/run-ci-p8-tcg-final --cmd swapstress --cmd swapstress --cmd swaptest --cmd kswapdtest --cmd 'swapon /dev/nvme0n1p3' --cmd swaptest --cmd kswapdtest --cmd 'kswapd stat' --cmd vmstat --cmd swapstat --cmd swapcheck --cmd meminfo`
  → `RESULT=PASS ACCEL=tcg`（12 条命令全 PASS，无 ERROR/PANIC，`##KSH_READY##`）。
  实测：`swapstress`×2 `all ok`（mixed 3 轮/slot 49 槽/borrow/shared teardown 3 轮/
  concurrent_race 48 轮 swaps=61、51 且 in==out）；`swaptest` 碎片化 ram/active 两轮全过；
  `kswapdtest`×2 `reclaimed=4 steal=4 pswpout_delta=4`；`kswapd stat running=1 wakeups=2
  rounds=2 reclaimed_pages=8`；`vmstat pswpin=314 pswpout=314 kswapd_steal=366`；
  `swapstat area_id=0 active=1 total_slots=2097152 free_slots=2097151 swapped_chunks=0
  swap_in_pages=18 swap_out_pages=18`；`swapcheck ok=1 ... bcb_valid=1 slots_ok=1
  counters_ok=1`；`meminfo Dirty_pages=0 Writeback_pages=0 SwapCached_pages=0`。
- **KVM 压力回归**（`/dev/kvm` 可用，`--accel kvm --timeout 90 --keep`）：
  `scripts/run/run-ci.sh --accel kvm --timeout 90 --keep --outdir /tmp/opencode/run-ci-p8-kvm-final --cmd swapstress --cmd swapstress --cmd swapstress --cmd swaptest --cmd kswapdtest --cmd 'swapon /dev/nvme0n1p3' --cmd swaptest --cmd kswapdtest --cmd 'kswapd stat' --cmd vmstat --cmd swapstat --cmd swapcheck --cmd meminfo`
  → `RESULT=PASS ACCEL=kvm`（13 条命令全 PASS，无 ERROR/PANIC，`##KSH_READY##`）。
  实测：`swapstress`×3 全 `all ok`（concurrent_race swaps=52、53、55 且 in==out）；
  `kswapdtest`×2 `reclaimed=4 steal=4 pswpout_delta=4`；`kswapd stat wakeups=2 rounds=2
  reclaimed_pages=8`；`vmstat pswpin=445 pswpout=445 kswapd_steal=521`；
  `swapstat active=1 free_slots=2097151 swapped_chunks=0 swap_in_pages=18
  swap_out_pages=18`；`swapcheck ok=1 ... counters_ok=1`；`meminfo Dirty_pages=0
  Writeback_pages=0`。

### 5.4 阶段 8 发现并修复的问题

1. **kswapd 收缩周期漏扫新发布宿主**（`49bf0125`，生产 bug）：上一周期中途停 high
   留下 mid-bucket `after` 游标，下一周期只续扫剩余桶；新宿主落入已扫描桶时本轮
   零回收并回等待，导致低水位持续却不唤醒（TCG `kswapdtest` `ETIMEDOUT`）。
   修复：每周期从当前桶头开始完整一轮（保留 bucket 起点轮转）；宿主回归
   `test_new_host_not_missed_after_aborted_rotation` 无修复 25/48 轮漏扫、修复后 0。
2. **kswapdtest 两处测试自身问题**（随 `3715b3c4`）：
   - 校验阶段换入帧分配在临时水位仍生效时把 free 压回 low，触发 kswapd 二次
     换出/换入抖动；改为统计采样后先恢复原水位再校验/换入；
   - kswapd 未选中本宿主时的显式 swapout 回退把 `mem_wiring` 误包在 `h->lock`
     内（自锁）；锁作用域收敛到 `for_each` 清访问位。

### 5.5 明确延后项（不阻塞本刀验收）

- **fire-and-forget shootdown 破坏性反证**（§10.9 #5 / §13 #5）：需在真实多核
  TLB 竞态下临时把 `invalidate` 降级为 fire-and-forget 以复现 UAF/panic；做成
  默认/常驻测试构建会污染默认 boot/CI，本轮不加测试分支。已保留正向证据：
  宿主假 AS disable/invalidate 顺序钩子（期间 chunk 保持 RESIDENT、全部 ACK 后
  才翻 SWAPPED）+ TCG/KVM 真页表多 AS unmap-first/重 fault 轮次（`swaptest`/
  `swapstress`）并经 `tcg-trace` 默认 boot 不变验证；该破坏性反证留作专项隔离
  实验项（如后续用独立 build flag/一次性测试盘专门执行）。
- **`swapoff` 运行期入口 / TRIM**：按阶段 8 执行规划边界当时不在 0.2.3 本刀验收
  （契约保留，空 storage swapoff 与引擎回滚测试已过）。**2026-12-29 更新**：`swapoff`
  切片已另行实现，其验收与结果占位见 §5.6；TRIM/discard 仍明确延后、不在本切片。
- OOM-killer（0.4）、多 kswapd / 多 area 优先级、32K 槽聚合、swapfile over
  RavenFS（0.2.6）、阶段 9 LpVice 实机压测（已升格为独立阶段，进行中；见
  `Docs/vfs/vfs_0.2.3_phase9_lpvice_draft.md`，未验收）。

---

## 5.6 0.2.3 swapoff 切片验收状态（2026-12-29，已验收 PASS）

> 依据：`/tmp/opencode/swapoff-FROZEN.md`（含 §3.5 LpVice 最终验收硬要求）、
> `Docs/MemoryManagement/swap_engine.md` §6/§7、`swap_design_draft.md` §10.2、
> `Docs/LockDiscipline.md` UMMU 0.2.3 swapoff 行。宿主/TCG/KVM 与 LpVice 三轮
> 均已完成并 PASS；机器事实、原始日志、vmcore、报告只落 `real_mechain_test`，
> 本文件只留机制口径与通用证据指针。

### 5.6.1 范围与明确不做

- 已实现范围：引擎 `swap_storage_t::swapoff()` Phase 0–6 全量排干（冻结/排干在途、
  存活树 latch 扫描、一次性 plan/held_hosts/私有 batch bio 分配、FPA exact 全量
  预分配失败整体回滚、私有小批 bio submit/wait 不占 `io_pool`、全部成功 deferred
  commit、槽/计数对账后摘 `global_swap_storages`、等 `lookup_refs_` 归零、注销
  gendisk window、释放存储）；VFS `vfs_swapoff` + `inode_ops::swapoff`、bdev
  `bdev_swap_swapoff`/`swapoff_busy`/`bdev_unregister` busy、kshell `swapoff <path>`
  （成功 `swapoff: <path>: disabled`）；配套并发修补（`ummu_host_wait_page_ready`
  冻结查询/`-EBUSY` 重查、tmpfs truncate/punch busy 锁外等待重试、sweep 延迟退休）。
- 明确不做（非验收项）：**TRIM/discard**、不清零 Linux swap 头/槽 0 8B 引擎头
  （保留 `mkswap` 内容）、OOM-killer、UABI/syscall（不新增 `SPARROW_NR_*`）、多 area
  策略、swapfile over RavenFS、多 kswapd、`/proc`。

### 5.6.2 验收项与结果（2026-12-29 已回填）

| # | 验收项 | 状态 | 证据（宿主/TCG/KVM/LpVice） |
|---|--------|------|-----------------------------|
| 1 | 引擎 Phase 0–6 全量排干成功路径：FPA exact 预分配、私有小批 bio、deferred commit、槽/计数对账后仅剩槽 0 头、`in_storage_chunks_==0`、无在途、lookup_refs 归零后摘表/注销窗口；swapoff 后访问数据校验和一致 | ✅ PASS | 宿主 `run_swapoff_host` pass=1643 fail=0（含 order0/1/3、碎片化 12 interval、多 host、双 area、数据校验/对账）；TCG 14/14、KVM 16/16 运行期 `swapofftest`/`swapofftest <path>` 数据校验通过 |
| 2 | 失败注入（FPA `-ENOMEM`/`-EBUSY`、I/O 失败、Phase6 对账失败）全量回滚：chunk 仍 SWAPPED/槽/real_address/vm_stat 零变化，先清 latch 再解冻再锁外 wake，可重试 | ✅ PASS | `run_swapoff_host` 覆盖 early reject、FPA 首/中/末失败、`-EBUSY` 重试耗尽、分批 I/O wait/submit 失败、Phase1 元数据分配失败，均做四段断言（错误/零变化/零泄漏/重试成功）；发现并修复排序方向与元数据非 panic 分配两处问题后全绿 |
| 3 | 入口/生命周期：`inode_ops::swapoff` 追加兼容；`vfs_swapoff` 与 `vfs_swapon` 同锁口径；bdev 重复/并发 swapoff `-EINVAL`/`-EBUSY`、失败保留可重试、成功锁外 delete；`bdev_unregister` 遇 swap_storage/swapoff_busy 拒 `-EBUSY`；kshell `swapoff` 成功/失败/用法输出 | ✅ PASS | 宿主 `run_phase4_swapon_host` pass=143 fail=0（含 OFF-E 入口/生命周期/并发/busy/unregister）；TCG/KVM `swapoff /dev/nvme0n1p3: disabled` 与负向命令内部断言通过 |
| 4 | 并发修补：swapoff 冻结期间新 swapout/swapin 返回 `-EBUSY`；`ummu_host_wait_page_ready` 冻结等待重查不丢唤醒不睡眠 IF=0；tmpfs truncate/punch 非 RESIDENT busy 等落地重试；sweep busy 延迟退休不丢槽/帧 | ✅ PASS | `run_swapoff_host` 20 轮并发 swapoff/fault/truncate/deferred commit/lookup hammer 无 flaky；`run_tmpfs_host`/`run_phase6_concurrency_host`/`run_phase8_stress_host` 全绿；TCG/KVM 与 LpVice 并发 teardown/kill/borrow 轮次无丢唤醒/无 panic |
| 5 | 运行期对账（TCG/KVM）：swapon→换出（anon/tmpfs shared/private CoW）→`swapoff`→访问校验一致；`swapstat active=0`、`swapcheck ok=1 active_storages=0` 全零、`SwapTotal/SwapFree=0`、`pswpin` 增量符合；cleanup 无残留；再 swapon→换出→swapoff 复用；无 PANIC/看门狗超时 | ✅ PASS | TCG 14/14 `RESULT=PASS ACCEL=tcg`；KVM 16/16 `RESULT=PASS ACCEL=kvm`（含 `swapofftest`×2、`swapstress`、p3 `swapon/swaptest/swapofftest/swapoff` 复用与观测零值）；`tcg-trace.sh` `RESULT=BOOT_OK REASON=MATCH`；证据 `/tmp/opencode/swapoff-{tcg-final,kvm-final,trace-final}` |
| 6 | **LpVice 实体机最终验收（硬要求）**：宿主/TCG/KVM 全绿 + PM 最终构建；profile 管线 `build_sparrow_image.sh lpvice` → `deploy_sparrow_esp.sh lpvice --apply`；驱动 `scripts/lpvice_swapoff_accept.py`（配置 `machines/lpvice/swapoff_accept.json`，脱机自测 14/14）逐轮人类监制放行；覆盖 swapon→换出（anon/tmpfs/private+borrow/churn/exit/kill）→`swapoff <path>`→数据校验→全零/pswpin 对账→cleanup 归属归零→reuse 再 swapon→换出→swapoff；不做 TRIM/mkswap；回 Linux 后头页只读校验一致 | ✅ PASS | LpVice 三轮均 PASS（无 PANIC/vmcore/看门狗超时，回 Linux 后 swap 头页 sha256 前后一致）：mixed `swapped_chunks=2427 pswpin_delta=3043 swapoff 0.09s`，证据 `real_mechain_test/logs/raw/20261229-200936_lpvice_phase9_swap`；kill_teardown `swapped_chunks=5514 pswpin_delta=7867 swapoff 0.54s`，证据 `.../20261229-201211_lpvice_phase9_swap`；reuse 两 cycle（c1 `swapped_chunks=4871 pswpin_delta=6531 swapoff 0.26s`，c2 `434/434 swapoff 0.01s`），证据 `.../20261229-201735_lpvice_phase9_swap`。reuse 首次因驱动只起 2 岛未越过水位而未触发换出，已修正驱动为 4 岛（与 mixed 同压力量级）并重跑 PASS；非产品缺陷 |
| 7 | 锁与门禁：锁改动同 commit 同步 `Docs/LockDiscipline.md`；构建/宿主测试/`fpu-vector-check`/`hygiene-check` 通过 | ✅ PASS | `scripts/build_image.sh --out-dir /tmp/opencode/swapoff-build` rc=0（g++/Ninja，无 `.ltext`）；宿主 39/39 `run_*` 全绿（依序执行，含 `run_swapoff_host` 1643/0）；`fpu-vector-check` 0 命中；`elf-preflight` OK；`hygiene-check` HYGIENE PASS；`Docs/LockDiscipline.md` 已同步 UMMU 0.2.3 swapoff 行及 bdev/global/storage/window/s_vfs 锁条目 |
| 8 | 明确不做项未被引入：无 TRIM/discard、无 Linux/8B 头清零、无新增 UABI/syscall | ✅ PASS | 宿主/运行期断言 swapoff 期间 `discard/write_zeroes/write` 计数为 0、头保留；LpVice 回 Linux 后头页 sha256 前后一致；未改 `usercall_abi.h`/`syscall.cpp`；`uapi`/UABI 无新增 |

### 5.6.3 失败分类、证据与状态

- 退出码约定（real 仓驱动）：0 PASS；2 FAIL_ASSERT/FAIL_RESIDUAL；3
  WATCHDOG_TIMEOUT/SPDB_LOST；4 ENV_FAIL；42 PANIC_DETECTED（先归档 vmcore/日志再
  打捞分析修复回归）。
- 证据路径（原始日志/转储/机器事实仅落 real 仓，不入 kernel 仓）：
  `real_mechain_test/logs/raw/20261229-200936_lpvice_phase9_swap`（mixed）、
  `real_mechain_test/logs/raw/20261229-201211_lpvice_phase9_swap`（kill_teardown）、
  `real_mechain_test/logs/raw/20261229-201735_lpvice_phase9_swap`（reuse）；驱动/配置/
  自测为 `scripts/lpvice_swapoff_accept.py`、`machines/lpvice/swapoff_accept.json`、
  `scripts/test_lpvice_swapoff_selftest.py`（脱机 `SELFTEST tests=14 failed=0`，
  既有 phase9 自测 15/15 不回归）。
- 状态：**PASS（2026-12-29）**。宿主 39/39、TCG 14/14、KVM 16/16、tcg-trace、
  LpVice mixed/kill_teardown/reuse 三轮全部通过且人类监制逐轮放行；无未闭环失败。
  阶段 9 的既有历史验收记录保持不变。
