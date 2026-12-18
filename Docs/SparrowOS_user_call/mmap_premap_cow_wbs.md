# mmap 预映射与 MAP_PRIVATE CoW — PM WBS 与里程碑

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> PM 执行计划 — 2026-12-15
> 依据：`Docs/SparrowOS_user_call/mmap_premap_cow_draft.md`（draft，非契约）
> 工作区：`/home/PS/PS_git/OS_pj_uefi/kernel_mmap_cow`（分支 `mmap_cow_research`）
> 纪律：仅本地 commit，禁止 git push；不改主仓 `/home/PS/PS_git/OS_pj_uefi/kernel`。

---

## 0. 总体路线

先 **MAP_SHARED 提前映射（S1）**，验收合入后再进入 **MAP_PRIVATE 借用/CoW（S2 → S3a → S3b → S4）**。
每个切片独立可编译、独立提交，禁止跨切片混 commit。

### 测试门禁（2026-12-15 更新）

- **TCG 已恢复可用**（原占用会话 `ses_d86b825fbffeVeyoXVVQ1STUFV` 已释放）。
- **2026-12-15 起 LpVice 借给 `ses_d86b825fbffeVeyoXVVQ1STUFV` 做实验，本项目后续禁止使用 LpVice**。
- 所有后续切片统一门禁：**TCG / KVM + SCRIPT 前端**，即
  `dev_tools/kshell-ci/run-script.sh --mode tcg --script /scripts/<slice>.txt`（必要时 `--mode kvm`），
  不再执行 real_mechain_test 的实机部署/重启。
- 每个切片必须同时过：
  1. 受影响宿主单测（`make -C tests/host ...`）；
  2. `scripts/build_image.sh` / 实机镜像构建 EXIT=0；
  3. TCG/KVM SCRIPT 脚本：`##SCRIPT_DONE## status=OK failed=0`，`uexec` pass 用例退出 0 / 预期 kill 用例 `vec=14(PF)`、无 PANIC；
  4. 既有 `vfs_mmap_smoke.txt` 回归不退化；
  5. 文档同步（`LockDiscipline.md`、`content_tree_draft.md`、`vfs_0.2.2_tmpfs_mmap.md` 按需）。

---

## 1. 里程碑

| 里程碑 | 对应切片 | 完成判据 |
|---|---|---|
| **M0 规划收口** | S0 | 草案 + 头文件字段已就位；WBS/里程碑落盘；可开工 |
| **M1 MAP_SHARED 提前映射** | S1 | ✅ 已完成：commit `6de61faf`；宿主单测 + TCG SCRIPT（status=OK）+ LpVice SCRIPT（UMMAP_SHARED_PREMAPPED_OK, excstat PF total=3 user=3）通过 |
| **M2 源 inode 反指链** | S2 | ✅ 已完成：commit `f485c432`；新宿主单测 pass=160 + 既有宿主单测 + TCG SCRIPT premap/mmap smoke 均通过 |
| **M3 MAP_PRIVATE 只读借用** | S3a | ✅ 已实现（见本切片 commit）：整页有效且源 resident 的只读 `MAP_PRIVATE` 提前罩/借源页（BORROWED alias）；写 VMA 仍走旧复制路径；release/truncate/punch 不误 free 源帧；宿主单测 `run_s3a_borrow_host` + TCG SCRIPT borrow/premap/mmap smoke 通过 |
| **M4 MAP_PRIVATE 写时 CoW** | S3b | ✅ 已实现（见本切片 commit）：`chunk_cow_break`（借用页/直写页生成 owned、锁序提交、竞争复核/回滚）+ present 写 fault 放行与 `user_mem for_write` 分派 + 旧 alias PTE 替换/TLB/map_count 对称；可写 VMA 读借/提前罩仍 RO PTE、源文件不变、D4 保留；宿主单测 `run_s3b_cow_host` + TCG SCRIPT `vfs_mmap_cow_smoke` 及 borrow/premap/mmap 回归通过；mprotect 可写收口/全矩阵/并发收口留 S4 |
| **M5 收口矩阵** | S4 | ✅ 已实现（见本切片 commit）：`mprotect` 私有转可写先 snapshot→`filtered unmap BORROWED`（保留 owned）→`protect_low_half_range`；punch/truncate/release 借闸 `i_borrow_hold` + 延迟退休/`release_pending` + refcount 0 原子判定；present 写 fault owned RO→RW 补 TLB 失效与 map_count 不双计；partial/ELF 回退收口；宿主单测 `run_s4_closeout_host` pass=485 + 既有 7 组全 PASS；TCG SCRIPT `vfs_mmap_s4_smoke` + 既有 mmap/premap/borrow/cow smoke 全 `status=OK failed=0`（KVM 复验 s4 同绿），build_image EXIT=0；**保持 draft，待冷却后再评估升 spec** |

---

## 2. WBS（工作分解）

### S1 — MAP_SHARED 提前映射（M1）

| WBS | 任务 | 产出 / 文件 | 依赖 |
|---|---|---|---|
| 1.1 | `content_host_ops` 增加可选 `chunk_lookup_resident` | `src/include/ummu/host.h`、`src/vfs/inode_host.cpp`、`src/vfs/private_file.cpp` 占位 | — |
| 1.2 | UMMU 批量 resident 扫描 helper（锁内快照+pin，分批 cursor） | `src/include/ummu/ummu.h`、`src/ummu/ummu.cpp` | 1.1 |
| 1.3 | `vfs_inode_premap_resident` + `mmap_install` shared 分支调用（bind 后、返回前；裁剪 `i_size`/binding；单页失败跳过不误判 mmap；pin 必消费） | `src/vfs/...`、`src/user/syscall.cpp` | 1.2 |
| 1.4 | 宿主单测：lookup 仅 resident、pin 配对、scan cursor/上限；用户态用例 MP-01/02；免分配/免读盘验证 | `tests/host/*`、`userland/0.1/apps/*`、`scripts/kshell/*` | 1.3 |
| 1.5 | 门禁：宿主单测 + worktree 镜像构建 + TCG/KVM SCRIPT（新用例 + `vfs_mmap_smoke.txt`；S1 当时另做过一次 LpVice SCRIPT 复验）；本地 commit | commit + test 记录 | 1.4 |

**不混入**：private_file 借用/CoW、incode 反指链、`BORROWED` 路径行为。

### S2 — inode → private_file_t 反指链（M2）

| WBS | 任务 | 产出 / 文件 | 依赖 |
|---|---|---|---|
| 2.1 | `inode_t` 增加 `i_private_files` 侵入式链表（与 `private_file_t` 的 node/hooks 前向声明解环） | `src/include/vfs/inode.h`、`src/include/vfs/private_file.h` 或独立 fwd 头 | M1 |
| 2.2 | `vfs_private_file_create` 入链、`private_file_release` 幂等摘链、失败回滚、inode 销毁防御检查 | `src/vfs/private_file.cpp`、`src/vfs/inode.cpp` | 2.1 |
| 2.3 | `vfs_private_invalidate_borrowed_range` 骨架（无 BORROWED 时 no-op；快照 `i_lock` + `ummu_host_get` 保活） | `src/vfs/private_file.cpp`、头文件 | 2.2 |
| 2.4 | `Docs/LockDiscipline.md` 登记 `i_lock > source.host.lock > private.host.lock` 及禁止反向取锁；`Docs/MemoryManagement/content_tree_draft.md` 同步 | 文档 | 2.1 |
| 2.5 | 宿主单测：多 private_file 入链/摘链、inode 销毁链空、truncate 无借用 no-op；TCG/KVM SCRIPT 回归；本地 commit | 测试 + commit | 2.4 |

**不混入**：读罩/写 CoW 行为（S3a/S3b）。

### S3a — BORROWED 别名只读借用（M3）

| WBS | 任务 | 产出 / 文件 | 依赖 |
|---|---|---|---|
| 3.1 | BORROWED 全路径审计与适配：`chunk_phys_base` 使用；unmap/interval/filtered/sweep/retire 识别 BORROWED、不 free 源帧；`private_file_release` BORROWED 分支 | `src/ummu/ummu.cpp`、`src/vfs/private_file.cpp`、`src/user/ummu_fault_default.cpp` | M2 |
| 3.2 | `ummu_host_unmap_range_filtered`（ALL/BORROWED/OWNED）+ 兼容包装 | `ummu.h`、`ummu.cpp` | 3.1 |
| 3.3 | 借用 alias 建立/销毁协议：`i_lock > source.host.lock > private.host.lock`；源需 RESIDENT && order==0；整页 `page_off+4K <= file_bytes`；partial/ELF 回退旧复制；竞争复核/回滚 | `src/vfs/private_file.cpp` | 3.2 |
| 3.4 | `private_file_chunk_load_or_found` 读路径：命中 BORROWED 校验源 RESIDENT 并 pin；miss 满足条件时建 alias 映射只读（VMA 可写也先 RO 罩）；`vfs_private_premap_resident` 挂在 `mmap`（仅只读 VMA/或按草案提前罩，写 VMA 的写 fault 留给 S3b） | `private_file.cpp`、`syscall.cpp` | 3.3 |
| 3.5 | 测试：BORROWED alias release/retire 不 free 源帧、borrow_count 对称；源 truncate/punch 经反指链撤 alias；只读内容一致；TCG/KVM SCRIPT；本地 commit | 测试 + commit | 3.4 |

**不混入**：`chunk_cow_break`、present 写 fault 放行、可写 VMA CoW 行为。

### S3b — 写时 CoW（M4）

| WBS | 任务 | 产出 / 文件 | 依赖 |
|---|---|---|---|
| 4.1 | `content_host_ops::chunk_cow_break` + `private_file` 实现：锁外分配/复制（源临时 pin + borrow_count 保护）、`i_lock > source.host.lock > private.host.lock` 提交替换、竞争复核/失败回滚、源 `borrow_count--` | `host.h`、`private_file.cpp`、头文件 | M3 |
| 4.2 | `ummu_faultin_req.write_fault` + `ummu_faultin_page` 统一 `chunk_phys_base`、private write fault 走 `chunk_cow_break`、BORROWED 映射强制 RO | `ensure.h`、`ummu.cpp` | 4.1 |
| 4.3 | present 写 fault 放行：`classify_ring3_pf` 仅对可写 private_file VMA 放行到 handler，验证 BORROWED 后 CoW；其他仍 kill；`user_mem write_span` 复用 `ummu_ensure_page(for_write)` | `src/user/ummu_fault_default.cpp`、`user_mem` 相关 | 4.2 |
| 4.4 | PTE 替换/记账/TLB：disable old alias PTE → invalidate → enable new owned PTE；旧 alias `map_count--`、新 chunk `map_count++`；不丢写、不删旧记录 | `syscall.cpp`/`ummu_fault_default.cpp`/AS 调用点 | 4.2 |
| 4.5 | 测试：MP-03..07/11/13（含写后源不变、宽松保留 CoW、直写未映射、partial/ELF、munmap/release 无泄漏）；宿主单测；TCG/KVM SCRIPT；本地 commit | 测试 + commit | 4.4 |

### S4 — mprotect / 失效收口（M5）

> 状态：✅ 完成（本地提交；验收记录见 M5 行与本文件 §4）。冷却中，draft 不升 spec。

| WBS | 任务 | 产出 / 文件 | 依赖 |
|---|---|---|---|
| 5.1 | `mprotect` 私有改可写：元数据分割后先 `filtered unmap BORROWED`，再对 owned `protect_low_half_range(newprot)`；只读路径保持 | `src/user/syscall.cpp` | M4 |
| 5.2 | 源 `truncate`/`punch_hole`/release 完整接入 `vfs_private_invalidate_borrowed_range` + 释放前 `borrow_count==0 && pin_count==0` 守卫（先摘链/撤 PTE 后 free；失败不先 free） | `src/fs/tmpfs/pages.cpp`、`private_file.cpp` | M4 |
| 5.3 | 边界收口：partial/ELF 尾页回退、竞争/多线程、`user_mem` 写路径、无泄漏/无 PANIC | 代码 + 测试 | 5.2 |
| 5.4 | 全矩阵 MP-01..13 + TCG/KVM SCRIPT + 既有回归；更新 `vfs_0.2.2_tmpfs_mmap.md` / `content_tree_draft.md`；按 HISTORIAN 评估是否升 spec；本地 commit | 文档 + commit | 5.3 |

### S5（可选，后续 0.2.3）

与 swap 状态机联动：evict/swap-out 前调用失效入口、`borrow_count`/`pin_count` 接线；不在本轮范围。

---

## 3. Subagent 指挥规则

1. 每个 subagent 只领一个切片（先 S1；S1 验收后再派 S2；S3a/S3b/S4 依次）。
2. 任务书必须附：草案路径、WBS 切片、禁止事项（不改主仓、不 push、不跨切片、不跑 TCG）、本地提交格式、验收命令。
3. subagent 完成即本地 commit 并汇报：改动文件、宿主单测结果、镜像构建结果、遗留风险；PM 审核后决定是否进入下一跳或返工。
4. 测试由 subagent 完成宿主单测/镜像构建/TCG/KVM SCRIPT，PM 在里程碑收口时独立复验并记录；LpVice 自 2026-12-15 起禁用。
5. 若切片失败/阻塞：subagent 保留现场并汇报证据，PM 缩小范围或修正任务书，不静默跳步。


---

## 4. S4 验收记录（2026-12-15）

- **宿主单测**：`run_vfs_host pass=342`、`run_tmpfs_host pass=3129`、`run_abi_layout pass=191`、`run_premap_resident_host pass=114`、`run_inode_private_link_host pass=160`、`run_s3a_borrow_host pass=223`、`run_s3b_cow_host pass=215`、新增 `run_s4_closeout_host pass=485` 全 `fail=0`。S4 新测覆盖 mprotect 先撤借用保留 owned、延迟退休（含 release pending）、多绑定 multi-PTE CoW、4 线程同借用页竞争、punch 借闸/pinned orphan/源页零化/owned 保留、partial 与 ELF_TAIL 回退、100B 尾零、无泄漏。
- **构建**：`scripts/build_image.sh` EXIT=0（worktree 缺 `libefi.a` 时先在 `outsbmodules/gnu-efi` 子模块 make，构建后清理未跟踪产物）。
- **TCG SCRIPT（stock QEMU TCG，4 SMP）**：
  - `vfs_mmap_s4_smoke.txt`：`status=OK failed=0 cmds=4`；`UMMAP_S4_SMOKE_OK`、`UMMAP_S4_EXIT_ARMED`，uexec 均 `exit=0`，无 PANIC。
  - `vfs_mmap_smoke.txt`：`status=OK failed=0 cmds=6`；`UMMAP_ALL_OK`，5 个 kill 条目均 `termination kind=fault vec=14(PF) status=142` / `reaped exit=142`。
  - `vfs_mmap_premap_smoke.txt` / `vfs_mmap_borrow_smoke.txt`：`status=OK failed=0`；`UMMAP_SHARED_PREMAPPED_OK` / `UMMAP_PRIVATE_BORROW_OK`。
  - `vfs_mmap_cow_smoke.txt`：`status=OK failed=0`；`UMMAP_COW_SMOKE_OK` + `UMMAP_COW_TRUNC_KILL_ARMED`，kill 条目 `fault vec=14(PF) status=142` / `reaped exit=142`。
- **KVM 复验**：`--mode kvm vfs_mmap_s4_smoke.txt` `status=OK failed=0`，`UMMAP_S4_SMOKE_OK` / `UMMAP_S4_EXIT_ARMED`，exit-cleanup `fpa_pages delta=0`。
- **PM 独立复验（2026-12-15）**：`make -C tests/host run_s4_closeout_host` → pass=485 fail=0；`dev_tools/kshell-ci/run-script.sh --mode tcg --script /scripts/vfs_mmap_s4_smoke.txt` → `status=OK lines=20 cmds=4 failed=0`。
- **未做**：S5 swap/evict 状态机；LpVice（本项目禁用）；实机/长时冷却。
- **遗留风险**：多绑定热路径下 alias 并发 remap 与任意直接 `chunk_cow_break` 调用仍属低概率窗口（由延迟退休 + 源 borrow/pin 保护；但未做压力 soak）；swap/reclaim 真正接入前需把 `borrow_count/pin_count` 与 `SWAPPED/WRITE_BACK` 状态机联动评审；`mmap_mt_smoke` 未在本跳重跑（昂贵，非默认回归）。
