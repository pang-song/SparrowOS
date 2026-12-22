# VFS 0.2.3 阶段 9 实机第一路异常记录（草案）

> 草案 — 2026-12-22。**这是 draft，不是契约；未定位根因，独立于 9B-2（`utlb_invalidate`
> deadline）修复，下次再处理。**
> 来源：阶段 9 LpVice 实体机第一路（当前 HEAD `3fe4b098`，order3 生产形态
> `swap_islands` 高压力）。原始日志/机器事实只存 `real_mechain_test`，本文只记录
> 通用机制与证据索引，不写机器专属数据（宪法 §7.8）。

---

## 0. 定位

阶段 9 实机第一路（未改 `g_anon_max_order` 的生产形态）**0 次 panic / 0 个新 vmcore**，
但暴露以下 3 个非 panic 异常。它们与 9B-2 的 `utlb_invalidate: deadline exceeded`
（IF=0 长清扫阻塞 TLB shootdown IPI，另案修复）分开跟踪；在定位/修复前，阶段 9
仍不得判 pass-after。

证据目录（仅 `real_mechain_test`，未入 git）：
- `logs/raw/20261222-212427_wp9b2_lpvice_head/`（第一路 Run A）
- `logs/raw/20261222-212632_wp9b2_lpvice_head2/`（第一路 Run B）
- 镜像/驱动工作目录：`work/wp9b2-lpvice-head-20261222-212427/`、
  `work/wp9b2-lpvice-head2-20261222-212632/`

---

## 1. `shared_mismatch`（共享 tmpfs 数据校验失败）

- 现象：`swap_islands` verify 岛在共享 tmpfs 文件校验阶段 `ISLAND_FAIL shared_mismatch`
  （Run A 轮1 pages 1545/1248/681；Run B 轮1 page=1231），进程以 exit=7 结束；
  非 fault、无 panic、无 vmcore。
- 已有真实换出（Run B 轮1 `swap_out_pages≈24497`）。
- 待查方向：共享 tmpfs 多岛并发换入/换出、`MAP_SHARED` binding/rmap、unmap-first 与
  页表/帧复用、swapin 数据一致性；与 KVM order3 静默 `anon_mismatch`/`cow_mismatch`
  是否同源（9B-1 运行期静默数据损坏）需合并分析。
- 状态：**未定位**。

## 2. `swapstat` / `swapcheck` 计数不一致

- 现象：Run B 轮2 cleanup 阶段同一轮出现：
  - `swapstat swapped_chunks=8616 free_slots=2088297`
  - `swapcheck swapped_chunks=8620 free_slots_sum=2088272`（且 `swapcheck ok=1`）
- 待查方向：两个命令读取快照之间是否存在并发变化（kswapd/换入换出/清理未 settle），
  或 `swapstat`/`swapcheck` 统计口径/锁内快照不一致；需确认是观测竞态还是实际账目偏差。
- 状态：**未定位**；与 9C 驱动增量/归属验收口径及 `ummu stat` 诊断对齐有关。

## 3. `wait` 超时 + SUT 失联（需人工复位，无 panic/vmcore）

- 现象：Run B 轮3：island 0/1 已通过，`wait` 对 island 2 在 160s 超时（`spdb-run rc=4`），
  随后 kill/reset 被 SUT busy/丢弃，机器失去 SSH/ARP 响应；无 panic、无新 vmcore；
  kshell 日志 0 字节（未正常 flush）；最终 `SUT_STATE=UNKNOWN`，由人类监制人工复位。
- 待查方向：是否与 9B-2 的 IF=0 长清扫/TLB shootdown 阻塞同源（本轮 order3 chunk 数
  较少但并发 teardown/kill 下仍可能触发较长 IF=0 窗口），或独立死锁/丢唤醒/调度卡死；
  需结合后续修复与更细可观测性判断。
- 状态：**未定位**。

---

## 4. 下一步（下次处理）

1. 与 9B-1（运行期静默数据损坏）合并排查 `shared_mismatch`/`anon_mismatch`/
   `cow_mismatch`；先确认 9B-2 修复后是否仍复现。
2. 对 `swapstat`/`swapcheck` 不一致补同一时刻快照/只读诊断（`ummu stat` 归属/计数），
   区分观测竞态与真实槽账目。
3. `wait` 卡死：在 9B-2 修复后重跑观察是否消失；若仍复现，另立卡死/丢唤醒诊断 WP
   （看门狗已能保留 `SUT_STATE`/证据路径，需进一步抓 SUT 侧状态）。
4. 三项修复/确认前，阶段 9 验收保持「未通过」。
