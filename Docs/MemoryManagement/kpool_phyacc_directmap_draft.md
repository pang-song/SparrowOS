# kpoolmemmgr 直映射化（去 MMU 依赖）设计草案

> 最终版 — 2026-12-11
> 状态：**设计方已拍板**（见 §9），仍属 **draft**：代码落地前不承诺编译/测试/长期稳定；
> 落地后按 `HISTORIAN.md` 走「编译 + 测试 + 冷却」才升 `_spec.md`。
> 关联：`HCB_v2.1_欠账账本_draft.md`（D9 / D13 将被本条销账）、
> `Docs/LockDiscipline.md`（锁序变更）、`Docs/CONSTITUTION.md` §3.3 / §3.4。

---

## 0. 一句话

把 `HCB_v2` 的 data / bitmap 两段从「预留内核 VA + 按堆 `enable_VMentry` 映射」
改成「FPA 分配物理块 + `PHYACC_VA(pbase)` 直接当基址」，删除 `heap_area` /
`heap_area_bitmaps` 两段 VA 占位，让 `kpool` 不再依赖 `kspace_vm_table` /
`KspacePageTable`。

**代价：放弃越界 #PF 绊线，堆越界的污染面从「堆池内」扩大到「任意物理页」。**
该取舍已由设计方接受（§9-1），软件侧补防见 §4.4。

---

## 1. 现状（代码事实，2026-12-11）

`HCB_v2` 同时持有两套基址（`src/include/memory/kpoolmemmgr.h:192-199`）：

| 字段 | 语义 | 谁在用 |
|---|---|---|
| `vbase_` / `bitmap_va_` | 堆数据 / 位图的虚拟基址 | 全部对象访问 |
| `data_pbase` / `bitmap_pbase` | 对应物理基址 | `offline()` 归还 FPA |

物理块本身**已经是真实分配**的：`online()` 用 FPA 分 2MB 对齐 data + bitmap 页
（`kpoolmemmgr_HCBv2.cpp:342,367`）。多出来的只有「VA 装饰层」：

```
multi_heap_enable()          预留两段 VA（heap_area / heap_area_bitmaps），只登记不铺页
                             kpoolmemmgr.cpp:140-171
alloc_heap(idx)              data_va   = heap_area.vbase() + 2MB*idx
                             bitmap_va = heap_area_bitmaps.vbase() + 32KB*idx
                             kpoolmemmgr.cpp:196-198
online()                     enable_VMentry(data) + enable_VMentry(bitmap)
                             kpoolmemmgr_HCBv2.cpp:346-395
offline()                    disable_VMentry + broadcast_invalidate_tlb + 归还 FPA
                             kpoolmemmgr_HCBv2.cpp:421-453
find_hcb_by_address()        用 heap_area 的 VA 连续性算线性下标
                             kpoolmemmgr.cpp:43-47
```

同一文件里 `HCB_ARRAY` 本身**已经**是 `PHYACC_VA(hcb_pbase)`
（`kpoolmemmgr.cpp:132`，纯 RAM 内核生命周期对象走主窗口直映射的先例）。
本方案就是把这条已有手法推广到 data / bitmap。

---

## 2. 目标 / 非目标

### 目标

1. 删除 `heap_area` / `heap_area_bitmaps` 两段 VA 占位及其 `kernel_vm_desc` 全局。
2. `kpool` 的 `online()` / `offline()` 不再调用任何 `KspacePageTable` /
   `kspace_vm_table` 接口；`kpool` 对 MMU 零依赖。
3. 删除锁序边 `hcb_lock → GMlock`（`LockDiscipline.md:247,271`）。
4. `vminfo` 不再出现 `kheap_area` / `kheap_bitmaps`；销 `D13`（静态 256MB/4MB 划分债务）。
5. data / bitmap 基址改由 `PHYACC_VA(pbase)` 直接得出，`vbase_` / `bitmap_va_`
   退化为「缓存值」，物理基址成为唯一真相。

### 非目标

- 不改变 1 bit = 8 B 的位图语义、`data_meta` 布局、next-fit 策略。
- 不改变 `kalloc/kfree` 对外语义与现有负 errno 契约。
- 不引入按需映射（主窗口在 boot 期一次性建好，恒映射）。

---

## 3. 方案

### 3.1 基址来源

```
online(size):
    data_pbase   = FPA.alloc(2MB, align=21)        // 不变
    bitmap_pbase = FPA.alloc(bm_size)              // 不变
    vbase_       = PHYACC_VA(data_pbase)           // 新增：唯一真相
    bitmap_va_   = PHYACC_VA(bitmap_pbase)
    // 不再 enable_VMentry
```

- ~~`first_linekd_heap` 留在 BSS（`vbase_ = first_heap`，不在窗口内），继续走
  `find_hcb_by_address()` 的首个分支，行为不变。~~
  **2026-12-11 后续**：链接堆整体删除，所有堆都由 FPA + `PHYACC_VA` 支撑。
- `offline()` 只 `FPA.free(data_pbase, total_size_)` + `FPA.free(bitmap_pbase, bm_size)`，
  不再 `disable_VMentry` / `broadcast_invalidate_tlb`。

### 3.2 对齐自证（不是假设）

`PHYACC_VA(pbase)` 要满足现有 `online()` 的 2MB 对齐断言，依赖两条不变量：

1. `main_window_vbase` 是 1GB 对齐 —— 由 phase_3b `kpart_map` 选 VA 时保证
   （`src/init/phase_3b.cpp:281-299`，`pbase=0`，sz 与 VA 均 1GB 同余）；
2. `data_pbase` 2MB 对齐 —— 由 `online()` 的 `align_log2=21` 保证。

`online()` 里把「`PHYACC_VA(data_pbase) & (2MB-1) == 0`」写成显式断言，
不靠「反正 pbase 对齐」的口头约定。另断言 `pbase + size <= dram_top`
（FPA 只发 DRAM，但窗口语义要求 addr < dram_top）。

**前置依赖闸门**：`multi_heap_enable` / `online` 开头断言 `main_window_vbase != 0`
且 `Kspace_phyaddr_access_window.byte_cnt() != 0`。`PHYACC_VA` 是纯加法宏，
窗口未就绪时 `main_window_vbase=0` 会把物理地址当 VA 用、直到访问才 #GP——
这里必须在入口 fail-fast，而不是等第一次 kalloc。当前调用序
（`exec_env_prepare` → `basic_init` → `multi_heap_enable`）满足，但闸门要显式写。

### 3.3 反查 HCB（`find_hcb_by_address`）

VA 直映射后物理块不再按 `idx` 连续，原「线性下标」失效。块一定 2MB 对齐且恰好
2MB，故：

```
candidate = (uptr - main_window_vbase) & ~(2MB-1)   // 候选物理块基址
idx       = pbase_to_idx(candidate)                 // 需要一张 pbase→idx 表
```

**实现（已拍板：A 平索引表）**

- 一次性从 FPA 分表，`pbase>>21` 直接下标，值为 `idx+1`（0=空）。
  查找 O(1)、零分配、无锁读。插入/删除随 `alloc_heap`/`free_heap` 进行。
- **容量上界来源**：`Kspace_phyaddr_access_window.byte_cnt() >> 21`
  （窗口 = `align_up(dram_top, 1GB)`，就是 `PHYACC_VA` 的合法域；按它开表
  比 `dram_top>>21` 多出至多 512 项，可接受且免维护 `dram_top`）。直接下标，
  不做 `next_pow2` 掩码（键本身就是紧凑索引，取整只会多占内存）。
- **取值宽度**：`uint16_t`（`idx+1`，0=空），§9 已拍板。上限 65534 个堆 ⇒
  `logical_processor_count × 16 < 65535`；在 `multi_heap_enable` 里写成显式闸门，
  超限 fail-closed（不留「悄悄截断」）。
- **表自身的内存**：FPA `kernel_pinned` 分配、经 `PHYACC_VA` 访问，大小
  64GB ≈ 64KB / 1TB ≈ 1MB；失败则 `multi_heap_enable` 失败并回滚。
- **容量与堆尺寸强耦合**：表键是 `pbase>>21`，隐含「每个堆恰好 2MB 且 2MB 对齐」。
  把 `HCB_DEFAULT_SIZE == 2MB` 与 `align_log2 == 21` 写成 `static_assert` /
  断言；将来若改堆尺寸，必须同时换索引方案（如两段 2MB/1GB 表），不能只改常量。

**硬约束**：反查表不得是任何会 `kalloc` 的结构（链表 / `rb_map`）。
`kfree → find_hcb_by_address` 在堆路径上，若反查表自己分配就会递归死锁。

**并发**：`find_hcb_by_address` 在取 `hcb_lock` **之前**调用；插入发生在
`alloc_heap`（此时已持有目标 idx 的 `hcb_lock`，但不同 idx 可并发插入）。
方案 A 的插入是「写一个**不同下标**槽」——天然无冲突，用 release 存储；
查找侧用 acquire 读（x86 TSO 下普通 load 已满足，但代码里写成原子语义以固化
契约）。删除只在 `free_heap`（当前仅设计草案调用）发生，写 0 + release；
查找侧读到 0 即视为「非本堆」，不存在 ABA（槽键同一物理块只会属于同一堆）。
**锁序见 §5。**

### 3.4 所有权标志

`first_linekd_heap` 不持有物理页（2026-12-11 后续已整体删除）。动态堆靠
`owns_phys` 显式标注所有权，不再让 `data_pbase == 0` 兼任「无主」与「合法基址」。

### 3.5 TEST_MODE

宿主单测没有真 FPA / 主窗口：

- `PHYACC_VA` 在 TEST_MODE 下退化为恒等（`main_window_vbase = 0` 即可）；
- 删除 `heap_area` / `heap_area_bitmaps` 两个 `kernel_vm_desc` 全局后，
  `tests/host/test_kpoolmemmgr/test_main.cpp:504-505` 对 `heap_area.start` 的引用要改；
- `kpool_bitmap_test.cpp` 走 `test_init(data_va, bitmap_va, size)`，不受影响；
- `test_init` 保持「外部给 VA」语义，作为纯算法单测入口不变。

---

## 4. 关于「TLB 红利」与「#PF 绊线」的正确口径

### 4.1 1GB 巨页红利被高估

现有 `heap_area` 的 `alloc_available_space(256MB, 0)` 会走 2MB 同余分支把 base
对齐到 2MB，`online()` 映射的又是 2MB 对齐、2MB 长度区间，`enable_VMentry` 命中
`congruence_level_2mb`，用**一条 2MB PDE** 铺（`KspacMapMgr.cpp:308-387`）。

即：**今天每个堆在 TLB 里已是 1 个 2MB 条目，且不占 PT 页**。换 1GB 窗口能省的
只是「同 1GB 内 16 个堆各占一条 → 合到该 GB 的一条」。量级有限。

本方案的正当理由应写成：**去 MMU 依赖 / 去两次建表 / 去 offline 的 TLB shootdown /
去 `hcb_lock → GMlock` 锁序边 / 销 D13**，不是 TLB。

### 4.2 #PF 绊线的真实边界（现状）

| 越界方向 | 现状是否 #PF |
|---|---|
| 同堆内，写出 chunk 的 8B 取整尾部、撞下一 chunk | ❌ 同一映射 |
| 越出堆尾，进**已在线**的相邻 2MB 槽 | ❌ 相邻槽已映射 |
| 越出堆尾，进**未在线**的相邻槽 | ✅ |
| 越出整个 `heap_area` | ✅ |
| `free()` 之后的悬空指针 | ❌ 块仍在 2MB 映射内 |

「百分百 #PF」不成立。真正的第一道防线是 `is_addr_belong` + 8B 对齐 +
`data_size==0` + `0xFF` canary；而 `check_canary()` 现在是空实现——不符只 `break`，
不报错（`kpoolmemmgr_HCBv2.cpp:99-114`，即 D9）。

### 4.3 本方案失去的 / 新增的

| 项 | 现状 | 直映射后 |
|---|---|---|
| 堆尾越界进邻居堆尾（已在线） | 无 #PF，污染堆池内物理页 | 无 #PF，污染**任意**物理页（下一个 FPA 分配物） |
| 越界进未在线邻居槽 | #PF | 无 #PF（窗口恒映射） |
| `offline()` 后再使用 | #PF（已反映射，现仅 `free_heap` 调用） | 无 #PF（悬空指针照样命中物理页） |
| 建表 / 反映射 / TLB shootdown | 有 | 无 |
| kpool→MMU 依赖 | 有 | 无 |

**结论**：污染面变大是本方案唯一实质性退化。若「硬件绊线」是硬需求，正确做法
不是保留现方案（它没有真绊线），而是「每堆 2MB 大页映射 + 槽距 4MB 留 guard 空洞」，
但那仍依赖 MMU，与目标相反。二者不可兼得，需设计方拍板。

> **本条已拍板**：接受放弃越界 #PF、污染面扩大到任意物理页，换取简化（2026-12-11）。
> 因此 §4.2 / §4.3 只作为口径记录，不再作为反对理由。

### 4.4 失去 #PF 后，软件侧补到什么程度

1. **`check_canary` 真检查（D9）随本批落地**：只覆盖「chunk 尾部 8B 取整余量」的
   越界，抓不到「越进下一 chunk」。**失败策略已拍板：`panic_v2`**（与
   `kfree` 处理 `METADATA_DESTROYED` 同口径，`kpoolmemmgr.cpp:435-440`）。
2. **堆尾哨兵页：不做**（2026-12-11 拍板）。理由：堆指针是程序自己算出来的，
   飘到哪里不可预判，`2MB` 末尾哨兵只兜一种方向、性价比低；它不是栈那种
   「溢出必然落在相邻页」的确定性形状。
3. **跨 chunk 越界目前两套方案都抓不到**（现状也一样），不要在本次承诺解决。

### 4.5 访问属性没有变化

主窗口是 `KSPACE_RW_ACCESS`（可读写、`is_executable=0`、`is_global=1`、WB，
`memory_base.h:157`）；现有堆映射用的 `PG_RW` 同样是 `is_executable=0` + WB
（`AddresSpace.h:404`）。所以**不引入「堆变可执行 / cache 属性变化」的问题**，
只是页大小从 2MB PDE 变成落在 1GB 窗口内。别名也不增加：物理块仍只有一份内核
映射（窗口），与现在一份 `heap_area` 映射等价。

---

## 5. 锁序变更（须同 commit 同步 `LockDiscipline.md`）

1. **删除** `hcb_lock → GMlock` 边（`HCB_v2::online → enable_VMentry` 不复存在）。
   同步 `LockDiscipline.md:247`、`:271`、`:369` 的相关描述。
2. **保留** `hcb_lock → bcb.lock`（`online → FPA.alloc`）。
3. **新增** 反查表（§3.3，A 平索引表）的锁语义：
   - 查找：零锁、acquire 读；位于 `hcb_lock` 之前，不进入 `hcb_lock` 临界区。
   - 插入：`alloc_heap` 内、持目标 `hcb_lock` 时写入**不同下标**槽（release store）。
   - 删除：`free_heap` 内写 0（release）；无 ABA。
   - 反查表**不得**持有高于 `hcb_lock` 的锁，也不得内部分配。
4. 更新 `LockDiscipline.md:132` 的条件 3：「kpool 的 data / bitmap 段必须在 online
   时整段映射好」→「主窗口 boot 期恒映射，热路径只碰已映射页」。

---

## 6. 代码改动清单

| 文件 | 改动 |
|---|---|
| `src/include/memory/kpoolmemmgr.h` | 删 `heap_area` / `heap_area_bitmaps`；`online()` 签名去 `data_va/bitmap_va`；新增 `owns_phys`；反查表句柄 |
| `src/memory/kpoolmemmgr.cpp` | `multi_heap_enable` 删两段 VA 预留 + `insert`；`alloc_heap` 不再算 VA；`find_hcb_by_address` 改 pbase 反查；反查表建/拆 |
| `src/memory/kpoolmemmgr_HCBv2.cpp` | `online` 用 `PHYACC_VA`、去 `enable_VMentry`；`offline` 去反映射/TLB；对齐与窗口上界断言 |
| `tests/host/test_kpoolmemmgr/test_main.cpp` | 去 `heap_area.start` 引用；`PHYACC_VA` 恒等桩 |
| `Docs/LockDiscipline.md` | §5 所列 |
| `Docs/MemoryManagement/HCB_v2.1_欠账账本_draft.md` | D13 销账；D9（canary 真检查）升级为随本条一起还 |
| `Docs/MemoryManagement/HCB_v4.md` | §kfree 反查描述 |
| `Docs/MemoryManagement/HCB空闲回收线程设计草案.txt` | 「预留虚拟地址空间」措辞改为「FPA 物理块」 |
| `Docs/MemoryManagement/MMU压测落地设计.md:189` | 宿主单测不再覆盖 kpool 的 VM_DESC 记账（本条已无 VA 记账） |
| 全仓审计 | 若有代码对 `kalloc` 返回值手工算 PA（`ptr - main_window_vbase` 或反向 `PHYACC_VA`），逐点确认；窗口内指针走 `kernel_va_to_phys_contiguous` 快路径 |

---

## 7. 建议的落地粒度（每跳可编译、可跑 TCG）

1. **纯重构，行为不变**
   - `find_hcb_by_address` 先上 pbase 反查表；
   - `online/offline/alloc_heap` 改用 `PHYACC_VA`，删 VA 预留；
   - 反查表用推荐的平索引表（A）。
   - 判据：`kernel.elf` + `init.elf` 编过；`dev_tools/tcg-trace` 到 `##KSH_READY##`；
     `dev_tools/kshell-ci/run-script.sh` 无 PANIC。
2. **补防 + 销账**
   - `check_canary` 真检查，失败 `panic_v2`（与 `METADATA_DESTROYED` 同口径）；
   - 文档销 D9 / D13，锁序表更新；
   - 加「pbase→idx 索引正确性」的宿主单测（插入 / 删除 / 查找 / 空槽 / 跨 CPU 并发）。

---

## 8. 验收判据

- [ ] `scripts/build_image.sh` 零错误；
- [ ] `dev_tools/tcg-trace/tcg-trace.sh` → `RESULT=KSHELL` 且 `REASON=MATCH`；
- [ ] `dev_tools/kshell-ci/run-script.sh` → `##SCRIPT_DONE##`、`failed=0`；
- [ ] `meminfo -v` 仍能列出各在线堆，`vminfo` 不再有 `kheap_area` / `kheap_bitmaps`；
- [ ] `run_kpool_suite` / `run_kpool_bitmap` 通过；
- [ ] `kpool selfcheck`（若已实现）长时间压测返回 0；
- [ ] 反查表单测覆盖：空槽、重复插入、offline 后查找失败、跨 CPU 并发插入/查找。

---

## 9. 设计方拍板记录（2026-12-11）

| # | 议题 | 拍板 | 落点 |
|---|---|---|---|
| 1 | 放弃越界 #PF 绊线、污染面扩大到任意物理页，换取简化 | **接受** | §4.3 定稿；§4.4 软件补防 |
| 2 | 反查表 A 平索引表 / B 开放寻址哈希 | **选 A** | §3.3 定稿，容量取窗口字节数 >>21 |
| 3 | `check_canary` 真检查（D9）是否同批 | **同批做，失败 `panic_v2`** | §4.4-1；R1 已定 |
| 4 | `online()` 去掉 `data_va/bitmap_va` 形参 | **必然去除** | §3.1 定稿 |

原始问答（设计方原文，保留追溯）：

> 1. 接受放弃越界#PF绊线，污染面扩大到任意物理页面换取简化
> 2. 选A
> 3. 同批做了
> 4. 必然要去除

### 由拍板展开的硬性必须项

- 接口：`HCB_v2::online(uint32_t size)`，不再接收 VA 形参；`alloc_heap(idx)`
  只把 `idx` 传给反查表插入，不再算 `data_va` / `bitmap_va`。
- `multi_heap_enable()` 中反查表**先建**、`HCB_ARRAY` 后建；任一步失败按逆序
  回滚已分的 FPA 页（含 `HCB_ARRAY` 页；现状 `multi_heap_enable` 无回滚，顺手补）。
- 反查表初值必须全 0：FPA 返回的是全零页，但仍显式 `__builtin_memset` 一遍，
  不依赖「FPA 给零页」这条隐含契约。
- `online()` 失败清理简化：删掉 `disable_VMentry`，只回滚 `FPA.free(data/bitmap)`。
- 表容量闸门：`logical_processor_count × 16 < 65535`，否则 `multi_heap_enable`
  fail-closed。
- canary 覆盖面对齐：`free()` 必查；`realloc` 的同尺寸/收缩路径重填前也查，
  避免「越界写被下一次 realloc 静默覆盖」。

### 残余待定 → 已收敛（2026-12-11 补充拍板）

- **R1 · canary 失败策略 → `panic_v2`**。与 `kfree` 处理 `METADATA_DESTROYED`
  同口径；不选「返回错误继续释放」。
- **R2 · 堆尾哨兵页 → 不做**。理由：堆指针由程序计算，飘向不可预判；`2MB` 末尾
  哨兵只兜一个方向，不是栈那种确定性相邻页形状，性价比不足。本批只做 canary 真检查。
- **R3 · 表项宽度 → `uint16_t`**（连同核数上限闸门）。

> 至此 §9 无未决项。下一步按 §7 第 1 跳动手。

---

## 10. 关键代码位置索引

```
src/include/memory/kpoolmemmgr.h:192-199      vbase_/data_pbase/bitmap_va_/bitmap_pbase
src/memory/kpoolmemmgr.cpp:34-35              heap_area / heap_area_bitmaps 全局
src/memory/kpoolmemmgr.cpp:43-47              find_hcb_by_address（VA 线性下标）
src/memory/kpoolmemmgr.cpp:132                HCB_ARRAY 已走 PHYACC_VA（先例）
src/memory/kpoolmemmgr.cpp:140-171            multi_heap_enable 两段 VA 预留
src/memory/kpoolmemmgr.cpp:196-198            alloc_heap 推 data_va/bitmap_va
src/memory/kpoolmemmgr_HCBv2.cpp:99-114       check_canary（当前空实现）
src/memory/kpoolmemmgr_HCBv2.cpp:315-406      online（FPA + enable_VMentry）
src/memory/kpoolmemmgr_HCBv2.cpp:410-459      offline（反映射 + TLB shootdown）
src/include/memory/main_phyaddr_access_window.h:19-24   main_window_vbase / PHYACC_VA
src/memory/PhyAddrAccessor.cpp:15-28          main_window_vbase 归一化
src/init/phase_3b.cpp:281-299                 1GB 对齐主窗口建立
src/arch/x86_64/boot/exec_env_prepare.cpp:144-156   Kspace_phyaddr_access_window 落账 + PhyAddrAccessor::Init
tests/host/test_kpoolmemmgr/test_main.cpp:504-505    heap_area.start 引用（TEST_MODE）
Docs/LockDiscipline.md:120-156, 247, 271      条件 3、hcb_lock→GMlock 边
```
