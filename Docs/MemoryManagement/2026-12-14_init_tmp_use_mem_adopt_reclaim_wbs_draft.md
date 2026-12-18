# init_tmp_use_mem 统一回收 — 设计规划、WBS 与里程碑

> 草案（draft，非契约） — 2026-12-14
> 关联：
> - `src/include/memory/memory_base.h`（`page_state_t::init_tmp_use_mem = 8`，设计方已加入）
> - `src/init/page_allocator_v2.cpp`（init 侧 `pages_arr` 记账）
> - `src/memory/page_frame_state_mgr.cpp`（kernel 侧 `adopt`）
> - `src/arch/x86_64/boot/exec_env_prepare.cpp`（启动时序）
> - `src/panic/panic_pmem.cpp`（panic 对 `pages_arr` 的复用顺序）
> - `Docs/init_init/init_v4_init_tmp_table.md`、`Docs/MemoryManagement/FPAPollutionModel.md`
>
> 本文是 WBS / 里程碑规划，不代表已落地；编译 + 测试 + 冷却前保持 draft。

---

## 0. 一句话

**init.elf 不再做页级归还：把自己的映像、loader 包、loaded files、临时借用缓冲、
DMA/FS 临时页等统一记为 `init_tmp_use_mem`，由 kernel 侧
`page_frame_state_mgr::adopt` 在 `FreePagesAllocator::Init` 之前一次性扫描翻回 `free`，
并打一行统一回收日志。**

---

## 1. 设计方决策（已拍板）

1. **采纳统一回收模型**：`init_tmp_use_mem` 表示“init.elf 临时占用、kernel 启动后不再
   引用、由 `page_frame_state_mgr::adopt` 统一扫描回收”的物理页。
2. **`init_tmp_use_mem` 上位顶替 `init_tmp_property`，并把后者彻底删除**：
   现 `init_tmp_property` 的全部性质都是“init 临时财产、不穿越、应回收”，
   与 `init_tmp_use_mem` 重合，因此直接删除枚举与所有引用（含 panic 表、
   注释、历史文档口径、宿主测试）。loader 给 init.elf 传递的 bootinfo 信息包
   也统一用 `init_tmp_use_mem` 标记。
3. **回收落点固定在 `page_frame_state_mgr::adopt`**：
   - 在 `adopt` 的既有一切校验通过之后、提交账本指针之前/同时扫描；
   - 只把 `state == init_tmp_use_mem` 的条目改为 `free`，其它状态一个都不动；
   - 必须在 `FreePagesAllocator::Init` 之前完成（FPA 的 BCB 构造会按 `pages_arr`
     当前状态建立 order-0 叶子位图并向上折叠）；
   - 由 `adopt` 打印统一回收日志。
4. **例外：`init_v4_adopt.cpp` 的 DFS 回收保持不变。**
   - Phase 1b 的 `init_tmptable_walk_check_and_dfs`（旧根页表页登记为 `kernel_pgtable`）
     不改；
   - E2 换表后的 `init_tmptable_release` / `dfs_release_table`（DFS 旧根并
     `pages_set(free)`）原样保留，不迁移到 `init_tmp_use_mem`，不删除。
   - 本文 WBS 不包含该文件。
5. 其它调研结论全部采纳（见 §3 调用点清单）。

---

## 2. 目标与非目标

### 2.1 目标

- init.elf 删除绝大部分**页级**归还代码：映像自裁、借用缓冲归还、临时 DMA/FS 堆归还、
  unmap 页表页归还等。
- 所有可安全回收的 init 时代页统一以 `init_tmp_use_mem` 记账，在 kernel `adopt`
  一次性回收并输出总量日志。
- 保持 `pages_arr` 作为 init / kernel / panic 三家共同物理账本的单真源，不引入第二套
  记账结构。
- 更新 panic 的回收顺序与文档注释，使新状态在三端语义闭环。

### 2.2 非目标 / 明确不做

- **不改 `src/init/init_v4_adopt.cpp` 的 DFS 回收**（设计方明确保留原样）。
- 不删除 `page_allocator_v2::pages_set` 的 `free` 语义实现（通用写状态接口保留；
  只是 init 侧不再把页级归还当职责）。
- 不动 init 的 `g_init_heap`（`init_heap_v3`）内部 alloc/free 算法：那是 init 内部
  堆复用，不是物理页跨世界归还；整块堆所在映像页由 adopt 统一回收。
- 不动 kernel 的 `transfer_package` / `kernel_file_property` / `kernel_persisit` /
  `kernel_pgtable` / `panic_property` / `panic_bbs` 资产语义。
- 不做 `page_allocator_v2::init` 分配器重构；`scan_base` 单调 first-fit 维持现状。
- 实机实验报告不进本仓；本仓只放设计、代码、统一验证入口结论。

---

## 3. 调用点调研结论（迁移清单）

以下行号为 2026-12-14 工作树现状，实施时以实际代码为准。

### 3.1 需要迁移为 `init_tmp_use_mem` 并删除显式归还的

| ID | 位置 | 现状 | 目标动作 |
|---|---|---|---|
| S1 | `src/init/init_init.cpp:182-189` 映像 5 段（text/stack/rodata/data/bss） | 原 `init_tmp_property`（已删除）；phase 4.5 `erase_pa_range` 逐页翻 `free` | 登记改 `init_tmp_use_mem`；删除 4.5-0 映像自裁循环。`ring_log` 缓冲段与对象页在 `phase_3b::build_ring_log` 已覆写 `kernel_persisit`，无需 4.5 圈页保活 |
| S2 | `src/init/init_init.cpp:191-204` loader bootinfo 包本体 | 原 `init_tmp_property`（已删除）；4.5 `erase_pa_range` 归还 | 改 `init_tmp_use_mem`；删 4.5-0 包体归还循环。kernel 使用的是 Phase 4 新分配的 8 页 `pkt`（`transfer_package`），不是本包 |
| S3 | `src/init/init_init.cpp:205-229` loaded files（跳过 `ELF_REAL_LOAD`） | 原 `init_tmp_property`（已删除），但 4.5 并未回收，当前实际漏账 | 改 `init_tmp_use_mem`；`initramfs.img` 会在 Phase 2.5 被 `initramfs_mark_used` 升格 `kernel_file_property`，其余由 adopt 回收 |
| S4 | `src/init/phase_3a.cpp:211-225, 674-683` 借用 `/kernel.elf` 缓冲 | 标 `kernel_file_property`；Phase 3a 结束前 `pages_set(free)` | 分配标 `init_tmp_use_mem`；删除归还代码块与对应日志 |
| S5 | `src/init/rowhammer/rowhammer_attack.cpp:2546, 2634` 行锤工作集 | 原 `init_tmp_property`（已删除）；结束 `pages_set(free)` | 标 `init_tmp_use_mem`；删除显式归还及日志（scan_base 单调，init 不会复用） |
| S6 | `src/init/core_hardwares/nvme_init_env.cpp:62-87` NVMe DMA 分配/释放 | 分配标 `dma`；`dma_free` 翻 `free` | 分配标 `init_tmp_use_mem`；`dma_free` 保留签名、改为 no-op |
| S7 | `src/init/ravenfs/rfs_platform_init.cpp:45-85` `platform_dma_alloc/free` | 分配标 `dma`；free 翻 `free` | 分配标 `init_tmp_use_mem`；free no-op |
| S8 | `src/init/ravenfs/rfs_platform_init.cpp:154-237` `explore_pages` / `env_page_free` | 分配标 `dma`；free 翻 `free` | 分配标 `init_tmp_use_mem`；free no-op |
| S9 | `src/init/ravenfs/rfs_platform_init.cpp:270-330` FS 专用 32 MiB 堆 | `fs_heap_bringup` 标 `dma`；`fs_heap_teardown_impl` 检查 used==0 后翻 `free`，否则保留 `dma` 漏账 | `fs_heap_bringup` 标 `init_tmp_use_mem`；teardown 删除翻 `free` 逻辑（可保留状态清理/日志），不再存在“used!=0 漏 32 MiB”路径 |
| S10 | `src/init/kernel_mmu_platform_init.cpp:40-43` `init_mmu_free_page` | unmap 回收空页表页时 `pages_set(free)` | 改为 `pages_set(init_tmp_use_mem)`；这些页已从页表树摘除，kernel 最终页表不引用 |

### 3.2 保持原状态、绝不改成 `init_tmp_use_mem` 的

| 位置 | 状态 | 原因 |
|---|---|---|
| `src/init/init_init.cpp:270-304` `initramfs_mark_used` | `kernel_file_property` | `initramfs movable` 资产交 kernel VFS |
| `src/init/init_init.cpp:748-766` Phase 4 `pkt` 8 页 | `transfer_package` | kernel `phymem_segments` / `free_segs` 指针指向包页，终身有效 |
| `src/init/phase_3a.cpp:345-348` kernel 四段 | `kernel_persisit` | kernel 映像本体 |
| `src/init/phase_3a.cpp:640-649` kernel identity 页 | `kernel_persisit` | 身份资产载体 |
| `src/init/phase_3b.cpp:70-78` pages_arr 缓冲 | `kernel_persisit` | 账本自身 |
| `src/init/phase_3b.cpp:88-117` ring_log 缓冲 + 对象页 | `kernel_persisit` | kernel 转生复用；对象页位于 init 映像内，靠该覆写保活 |
| `src/init/phase_3b.cpp:207-254` GS complexes / hdstack | `kernel_persisit` | kernel 架构状态与 BSP 栈 |
| `src/init/util/init_boot_cfg.cpp:70-80` `/boot.cfg.blob` 解包区 | `panic_property` | `bbs->boot_cfg_pa` 需供 kernel/panic 使用 |
| `src/init/phase_4_panic_prepare.cpp:119-124` `/panic.elf` 装载页 | `panic_property` | panic 世界映像 |
| `src/init/phase_4_panic_prepare.cpp:954-960` bbs 页 | `panic_bbs` | panic 交接页 |
| `src/init/kernel_mmu_platform_init.cpp:26-34` 新建页表页 | `kernel_pgtable` | 仍需由 kernel 页表树接管/识别的页 |

### 3.3 明确保留原样的例外

| 位置 | 现状 | 决策 |
|---|---|---|
| `src/init/init_v4_adopt.cpp` Phase 1b DFS | 旧根页表页登记 `kernel_pgtable` | **不变** |
| `src/init/init_v4_adopt.cpp` `init_tmptable_release` / `dfs_release_table` | E2 后 DFS 旧根、`pages_set(free)` | **不变** |

### 3.4 initramfs 文件复制边界

当前 init 从 initramfs 复制出来的文件只有三处：
- `/kernel.elf` 借用缓冲 → 临时解析用途 → `init_tmp_use_mem`（S4）
- `/boot.cfg.blob` 解包区 → 交 kernel/panic → `panic_property`（保持）
- `/panic.elf` 装载页 → 交 panic → `panic_property`（保持）

后续若新增文件抽取：**只用于 init 内解析的副本用 `init_tmp_use_mem`；凡要穿过
handoff 被 kernel/panic 引用的，必须在交接前升格为 `kernel_file_property` /
`kernel_persisit` / `panic_property`。**

---

## 4. 方案细节

### 4.1 kernel 侧 `adopt` 回收

文件：`src/memory/page_frame_state_mgr.cpp` / `src/include/memory/page_frame_state_mgr.h`

落点：`page_frame_state_mgr::adopt(...)`，当前 `exec_env_prepare.cpp:121` 调用，
位于 `init_output_subsystem()`（其中完成 `init_printk_bringup()`）之后、
`FreePagesAllocator::Init(...)`（`exec_env_prepare.cpp:137`）之前。

顺序要求：
1. 现有 `adopt` 校验全部通过（`pages_arr_file` / `free_segs` 升序 / `baseidx_in_memmap`
   单调且不越界 / 防御性校验）。
2. 扫描 `new_pages_arr[0 .. new_entry_count)`：
   - `state == page_state_t::init_tmp_use_mem` → 写 `page_state_t::free`；
   - 统计 `reclaimed_pages`（字节数 = `reclaimed_pages << 12`）；
   - 其余状态保持原样。
3. 提交 `pages_arr` / `pages_arr_entry_count` / `free_segs` / `intervals_count` /
   `early_alloc_closed=false`。
4. 打统一日志（`init_printk`）：
   ```
   [page_frame_state_mgr] adopt: reclaimed init_tmp_use_mem: N pages (X KiB)
   ```
   正常启动 N > 0；若 N == 0 仍打印一行，便于识别回退（所有页都被升格成持久状态
   或迁移未生效）。

注意：
- 失败路径不得先改页面状态，保证 `adopt` 的原子提交语义。
- `page_frame_state_mgr.h/.cpp` 中“收养即冻结——不覆写 init 已写好的每页状态”的注释
  必须同步改为“除 `init_tmp_use_mem` 一次性回收外不覆写”。
- `adopt` 是 kernel 侧代码；引入 `log/init_printk.h` 需确认 KERNEL_MODE/USER_MODE 宿主
  测试构建不破（当前 `FreePagesAllocator.cpp` 已有同类引用可参照）。

### 4.2 panic 侧同步

文件：`src/panic/panic_pmem.cpp` / `src/include/panic/panic_pmem.h` / `src/panic/main.cpp`

- `kOrder[]` 用 `page_state_t::init_tmp_use_mem` 替换原 `init_tmp_property` 位置
  （作为可回收状态；正常 adopt 后该状态页数应为 0，仅作 adopt 前或降级路径的兜底）。
- `state_is_forbidden()` **不**包含 `init_tmp_use_mem`（它本来就是可回收临时页）。
- `panic_pmem.h` 回收顺序注释同步；`by_state[16]` 已覆盖索引 8，无需扩容。
- `panic/main.cpp` 的 `mem: ledger on ...` 日志可选增加 `init_tmp_use_mem` 计数，
  方便 panic 时交叉核对 adopt 是否跑过。
- 枚举删除 `init_tmp_property=6`（保留数值空洞不复用），同步 panic 表/日志/
  宿主测试与历史文档口径。

### 4.3 init 侧记账迁移与回收代码删除

按 §3.1 的 S1–S10 执行：

- **S1/S2/S3**：`occupied_property_table` 全部登记为 `init_tmp_use_mem`；
  `phase_45_finalize` 中 4.5-0 的整个 `erase_pa_range` + 映像/包体遍历删除。
  保留 `ring_log` 对象页保活语义：确认 `phase_3b::build_ring_log` 在 4.5 之前把
  `.ringlog` 缓冲段与 `ring_log` 对象所在页置 `kernel_persisit`；删除 4.5 的
  `keep_lo/keep_hi` 圈页逻辑后，这仍是唯一保活来源。
- **S4**：`phase_3a` 借用缓冲分配改 `init_tmp_use_mem`，删除末尾归还块；确认此刻
  四段加载、低半/蹦床落位、字库元数据、kernel identity 均已消费完借用内容。
- **S5**：rowhammer 工作集改 `init_tmp_use_mem`，删除归还调用；返回值不再依赖
  `pages_set(free)` 的 `rel` 字段。
- **S6–S9**：init 世界 DMA/FS 临时页统一 `init_tmp_use_mem`；free/teardown 变为
  no-op 或仅清理模块内状态，不再翻物理页。需逐调用点确认没有“free 后立即拿同地址
  重新当新分配”的协议（`page_allocator_v2::scan_base` 单调，本来就不会复用被释放页）。
- **S10**：`init_mmu_free_page` 改标 `init_tmp_use_mem`。

保留的 `pages_set(free)` 调用点验收预期：
- `src/init/init_v4_adopt.cpp` 的 DFS 释放（例外保留）；
- 此外 init 侧不再有业务页级归还调用点。
- `page_allocator_v2::pages_set` 设置什么状态都是自由的，可用于返还（`free` 分支
  实现保留）；但不推荐对**必然会被 kernel.elf adopt 回收**的 `init_tmp_use_mem`
  页再在 init 侧显式归还，那是浪费心智且容易制造两套口径。

---

## 5. 日志与可观测性口径

1. kernel `adopt` 统一回收日志（必须）：
   `[page_frame_state_mgr] adopt: reclaimed init_tmp_use_mem: N pages (X KiB)`
2. init 侧删除的归还日志（如 phase_3a `borrowed kernel.elf released`、rowhammer
   `ws released`、FS heap `归还 N 页到 page_allocator_v2`）可删除或改为说明性日志，
   避免与 adopt 统一日志重复计数。
3. 验收时以 kernel 启动日志里的回收行 + 后续 `FPA::Init` 正常构造为判据；
   可选在 `mem_kshell_commands` / kshell 查询账本状态分布交叉核对。
4. 若后续写实机实验报告/采样，按宪法 §7.8 放 `real_mechain_test`，本仓只留机制结论。

---

## 6. WBS（工作分解）

### WP0 — 设计冻结与基线

| 编号 | 任务 | 产出 / 验收 | 依赖 |
|---|---|---|---|
| W0.1 | 冻结本规划文档（draft）与决策口径 | 本文；§1 四项决策 + §3.3 例外范围明确 | — |
| W0.2 | 记录工作树基线 | `git status` 确认仅 `memory_base.h` 新增 `init_tmp_use_mem=8`；确定提交拆分顺序 | — |
| W0.3 | 静态盘点脚本/命令基线 | grep 出当前全部 `init_tmp_use_mem`、`pages_set(...free)`、`page_state_t::dma` 调用点，作为迁移前后对照 | — |

### WP1 — kernel 侧统一回收（对应 commit 1）

| 编号 | 任务 | 产出 / 验收 | 依赖 |
|---|---|---|---|
| W1.1 | `page_frame_state_mgr::adopt` 增加 `init_tmp_use_mem → free` 扫描与计数 | 校验全部通过后执行；失败路径不改状态；返回值语义不变 | W0 |
| W1.2 | 在 `adopt` 内打统一回收日志 | 输出 N pages / KiB；N==0 也输出 | W1.1 |
| W1.3 | 更新 `page_frame_state_mgr.h/.cpp` 不变量注释 | “收养不覆写”改为“除临时页回收外不覆写” | W1.1 |
| W1.4 | `panic_pmem` 同步 | `kOrder[]` 加 `init_tmp_use_mem`；`panic_pmem.h` 注释；`main.cpp` 日志可选 | W0 |
| W1.5 | kernel 侧构建与冒烟 | `scripts/build_image.sh` 零错误；`dev_tools/tcg-trace/tcg-trace.sh --stop-on '##KSH_READY##'` 得 `RESULT=KSHELL` + `REASON=MATCH`；此时 init 尚未迁移，回收日志允许 N=0 | W1.1–W1.4 |

### WP2 — init 临时缓冲迁移（对应 commit 2，可按子系统拆多跳）

| 编号 | 任务 | 产出 / 验收 | 依赖 |
|---|---|---|---|
| W2.1 | S4：`phase_3a` 借用 `/kernel.elf` 缓冲改 `init_tmp_use_mem`，删归还 | 无 `pages_set(free)`；借用内容消费顺序不变 | WP1 |
| W2.2 | S5：rowhammer 工作集改 `init_tmp_use_mem`，删归还 | 返回值/日志适配 | WP1 |
| W2.3 | S6：NVMe DMA 分配改 `init_tmp_use_mem`，`dma_free` no-op | 驱动失败回滚路径仍可调用 free | WP1 |
| W2.4 | S7/S8/S9：RavenFS platform DMA / env page / FS 堆改 `init_tmp_use_mem`，去 free/teardown 翻页 | FS 挂载/落盘/卸载流程逻辑不变；teardown 不再有 used!=0 漏账 | WP1 |
| W2.5 | S10：`init_mmu_free_page` 改 `init_tmp_use_mem` | unmap 回收页表页仍从页表树摘除，只改账本状态 | WP1 |
| W2.6 | init 临时缓冲迁移构建 + TCG + 可选 `leave_with_log` 路径检查 | 构建零错误；TCG `RESULT=KSHELL`；adopt 回收日志 N>0 且与 S4/S5/S6–S10 预期量级一致 | W2.1–W2.5 |

### WP3 — init 映像 / 包 / loaded files 迁移与自裁删除（对应 commit 3）

| 编号 | 任务 | 产出 / 验收 | 依赖 |
|---|---|---|---|
| W3.1 | S1/S2/S3：`init_init.cpp` occ 登记改 `init_tmp_use_mem` | 映像 5 段、loader 包、非 REAL_LOAD loaded files 全部改状态 | WP1 |
| W3.2 | 删除 `phase_45_finalize` 4.5-0 自裁归还循环（含 `erase_pa_range`） | 代码删除且无遗留未使用变量；注释改写为“自裁归还已统一交 kernel adopt” | W3.1 |
| W3.3 | 审计 `kernel_persisit` 覆写链 | `build_ring_log` 仍把 ringlog 缓冲段 + 对象页置 `kernel_persisit`；`phase_3a` kernel 段/identity 保持 `kernel_persisit`；无其它持久资产落在映像里 | W3.2 |
| W3.4 | 审计 initramfs / transfer package 边界 | `initramfs` 仍 `kernel_file_property`；`pkt` 仍 `transfer_package`；boot.cfg / panic 页仍 `panic_property` / `panic_bbs` | W3.1 |
| W3.5 | 构建 + TCG 冒烟 | 构建零错误；TCG `RESULT=KSHELL`、`REASON=MATCH`；reclaim 日志 N 明显增大且覆盖 §3.1 全部站点 | W3.1–W3.4 |

### WP4 — 清理、文档同步与验收（对应 commit 4 或并入各 commit）

| 编号 | 任务 | 产出 / 验收 | 依赖 |
|---|---|---|---|
| W4.1 | 全仓引用审计 | 全仓（源码/注释/文档/宿主测试）不再出现已删除的旧状态名；`pages_set(..., free)` 仅剩 `init_v4_adopt.cpp` 例外及通用接口实现；无新增 `-Wno-*` 绕过 | WP2+WP3 |
| W4.2 | 注释/文档同步 | `memory_base.h` 枚举注释；`occupied_property_table.h`；`panic_pmem.h`；`page_allocator_v2.h` 生命周期段；`init_init.cpp` / `phase_3a.cpp` / `phase_4...` 相关注释；`FPAPollutionModel.md` 若仍描述旧模型则加注或同步 | WP3 |
| W4.3 | 回归矩阵 | 默认 TCG SCRIPT 冒烟；`kshell-ci`（环境允许时）；至少一次带 `leave_with_log` 含 RavenFS/NVMe 的路径（若 TCG/真机条件不具备，在 commit message 注明未跑原因） | WP3 |
| W4.4 | 冷却与 spec 评估 | 稳定通过后按 HISTORIAN 流程评估是否由 draft 升 spec；未达冷却条件维持 draft | ALL |

---

## 7. 建议提交拆分（bisect-safe）

每一跳都必须可编译；目标每跳过 TCG 摸到 `RESULT=KSHELL`（`REASON=MATCH`）。

| Commit | 主题 | 内容 | 预期回收日志 |
|---|---|---|---|
| C1 | `memory/page_frame_state_mgr: adopt 回收 init_tmp_use_mem` | W1.1–W1.4；panic 同步；注释 | N=0（尚无 init 页标新状态） |
| C2 | `init: 临时缓冲统一记 init_tmp_use_mem 并删除页级归还` | WP2（S4–S10）；可再按 phase_3a/rowhammer、nvme、ravenfs、mmu 拆小跳 | N>0（缓冲部分） |
| C3 | `init: 映像/包/loaded files 改 init_tmp_use_mem，删除 4.5 自裁归还` | WP3（S1–S3）；删除 phase 4.5 归还循环；确保 ring_log 等覆写链不变 | N 进一步增大（映像+包+loaded files） |
| C4 | `docs: 同步 init_tmp_use_mem 统一回收语义与注释` | WP4.2 余留文档（若未随 C1–C3 一并提交） | 无行为变化 |

commit message 按宪法 §7：写 what/why，引用本文与设计方决策；不写 how。

---

## 8. 里程碑

| 里程碑 | 定义 | 通过判据 | 状态 |
|---|---|---|---|
| **M0 设计冻结** | 本文定稿为 draft，决策与例外范围明确 | 设计方确认 §1 / §3.3（`init_v4_adopt.cpp` DFS 不变） | 待确认 |
| **M1 kernel 回收能力就绪** | C1 落地，`adopt` 可识别并回收新状态并打日志 | 构建零错误；TCG 达 `RESULT=KSHELL` 且 `REASON=MATCH`；panic 编译通过；日志出现回收行（N=0 亦可）；FPA::Init 无异常 | 未开始 |
| **M2 init 临时缓冲迁移完成** | C2 落地，借用缓冲/DMA/FS/rowhammer/临时页表页全部改状态 | 构建零错误；TCG 达运行时；adopt 日志 N>0；S4–S10 全部标 `init_tmp_use_mem`；RavenFS/NVMe 回归路径无破坏（或注明未跑原因） | 未开始 |
| **M3 init 自裁归还退场** | C3 落地，映像/loader 包/loaded files 统一回收，4.5 自裁归还删除 | 构建零错误；TCG 达运行时；adopt 日志覆盖全部 §3.1 站点；ring_log/initramfs/pkt/boot_cfg/panic 资产行为不变 | 未开始 |
| **M4 清理与验收完成** | W4 完成，准备进入冷却/评估 spec | 全仓引用审计通过；回归矩阵通过；文档同步完成；draft 状态按 HISTORIAN 记录 | 未开始 |

---

## 9. 验证与测试矩阵

| 层级 | 项目 | 判据 |
|---|---|---|
| 编译 | `scripts/build_image.sh`（g++，`build/kernel/`） | 零错误；不新增 `init_tmp_use_mem` 相关告警 |
| TCG 冒烟 | `dev_tools/tcg-trace/tcg-trace.sh --stop-on '##KSH_READY##'` | 末行 `RESULT=KSHELL` 且 `REASON=MATCH`（不能只看 `RESULT`） |
| kshell CI | `dev_tools/kshell-ci/run-script.sh`（环境允许） | 无 PANIC、`##SCRIPT_DONE##`、`status=OK failed=0 unknown=0 parse_err=0` |
| 日志核对 | kernel 启动日志 | 出现 `[page_frame_state_mgr] adopt: reclaimed init_tmp_use_mem: N pages ...`；M1 允许 0，M2/M3 应增长 |
| 账本一致性 | FPA::Init / kshell 查询（若可用） | FPA BCB 构造按含回收后的 `pages_arr` 生成，未出现已回收页被当作非 free 或活页被当成 free |
| 持久资产核对 | 启动后 ring_log 有 init 日志、initramfs 资产可读、pkt 指针有效、boot_cfg 正常 | M3 后 4.5 删归还不出回归 |
| 主机单测 | `tests/host/` 现有构建 | 不破坏；`page_frame_state_mgr` 相关 stub / FPA stress 用例通过 |
| 实机/复杂路径 | `leave_with_log`（NVMe + RavenFS + 可选 rowhammer/fullmemdump） | 仅在有条件时跑；结果/机器数据按 §7.8 放 `real_mechain_test` |

---

## 10. 风险与对策

| ID | 风险 | 影响 | 对策 / 验收点 |
|---|---|---|---|
| R1 | `ring_log` 对象页在 init 映像内，若覆写链丢失会被 adopt 回收 | kernel 读日志踩已回收页 | 确认 `phase_3b::build_ring_log` 在任何回收之前把对象页/缓冲段置 `kernel_persisit`；W3.3 审计 + ring_log 启动输出检查 |
| R2 | 把 Phase 4 的 `pkt`（`transfer_package`）误改 `init_tmp_use_mem` | kernel 释放后仍读 `free_segs`/`phymem_segments` → 灾难 | §3.2 清单；只改 S1–S10，`pkt` 登记行不动 |
| R3 | 把 `/boot.cfg.blob` 解包区或 `/panic.elf` 页误当临时缓冲 | panic/kernel 配置悬垂 | 保持 `panic_property`；W3.4 审计 |
| R4 | `adopt` 在失败路径先改了页面状态 | 半提交账本 | 扫描放在全部校验通过之后，W1.1 实现约束 |
| R5 | 回收时机晚于 `FPA::Init` 或重复回收 | BCB 位图与账本分叉 | 回收固定在 `adopt` 内且 `exec_env_prepare` 顺序已在 FPA 之前；W1.5 验证 FPA 初始化 |
| R6 | 删除 init 侧 free 后，某个调用点实际依赖“释放后复用同地址” | 分配失败/行为变化 | 已确认 `page_allocator_v2::scan_base` 单调不复用；WP2 逐站点检查 |
| R7 | `init_mmu_free_page` 改为 `init_tmp_use_mem` 后，某页仍被最终页表引用 | kernel 运行中页表页被回收后复用 | 只改“已从页表树摘除”的 free 路径；最终 `kernel_tmp_table`/P3 页仍 `kernel_pgtable`；W2.5 + TCG |
| R8 | panic 在 adopt 前触发，`panic_pmem` 把 `init_tmp_use_mem` 当可回收页 | 若仍有 init 侧引用则踩页 | init 完成跳转后其临时资产已无引用；kOrder 中加入 `init_tmp_use_mem`；W1.4 |
| R9 | `init_tmptable_release` 被顺手改动 | 违反设计方例外决策 | 明确列入非目标；W4.1 审计确认该文件未动 |
| R10 | 文档/注释残留已删除的旧状态名 | 后续维护误用旧状态 | W4.1/W4.2 grep 审计与注释同步 |
| R11 | `adopt` 引入 `init_printk` 影响宿主单测编译 | 构建破 | 参照 `FreePagesAllocator.cpp` 的 include/条件编译方式；W1.5 双端构建 |

---

## 11. 设计方补充拍板（2026-12-14，已关闭开放问题）

1. **彻底删除 `init_tmp_property` 枚举与全部引用**：由 `init_tmp_use_mem` 上位顶替；
   loader 给 init.elf 传递的信息包也用 `init_tmp_use_mem` 标记。panic 表/日志、
   宿主测试与历史文档口径同步更新；数值 6 留空不复用。
2. **`adopt` 回收日志采用本文建议格式**：
   `[page_frame_state_mgr] adopt: reclaimed init_tmp_use_mem: N pages (X KiB)`；
   不额外拆分跨区间明细。
3. **保留 `page_allocator_v2::pages_set` 设置任意状态的自由**（可用于返还），
   但明确不推荐对必然会被 kernel.elf adopt 回收的 `init_tmp_use_mem` 页再在
   init 侧浪费心智做显式归还；本规划按“init 不显式归还”执行。
