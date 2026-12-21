# swap 引擎测试矩阵与并发测试设计草案

> 草案 — 2026-12-21。**这是 draft，不是契约；未过测试 / 未冷却，设计方一句话即可覆盖。**
>
> 定位：为 `Docs/MemoryManagement/swap_engine.md` 与 `src/include/ummu/swap.hpp` 定义可落地的
> 测试分层、宿主夹具、用例矩阵与并发测试方法。本文只谈“怎么证明它对”，不重新定义 swap
> 状态机/槽编码/`swapoff` 流程。
>
> 现状前提（0.2.3 阶段 3/4 更新）：`swap.cpp`、`swap_internal.h` 与 gendisk 区间登记树
> 已落地并通过 L0/L1 宿主测试（`swap_core_host_test` / `swap_engine_host_test`）；
> 阶段 4 落地统一状态释放分派（`chunk_release.cpp`）与对应宿主测试
> `phase4_release_host_test`（SWAPPED 还槽、in-flight defer/wait、BORROWED 归还、sweep）；
> swapon 入口/防呆/窗口 claim 由 `phase4_swapon_host_test` 覆盖（VFS `vfs_swapon` →
> bdev inode 回调 → Linux swap 头校验 → `swap_storage_t::swapon`；拒绝 RavenFS/
> ext/ntfs/btrfs；重叠/重复回滚；`bdev_unregister` claim busy），TCG 冒烟走
> `scripts/run/run-ci.sh --cmd 'swapon /dev/nvme0n1p3' --cmd 'swapstat' --cmd
> 'swapon /dev/nvme0n1p2'`；
> tmpfs `h3F/h3G` 补 SWAPPED 有效槽编码与忙页延迟断言。`content_tree.page_wait`/
> `reclaim_policy`/`mem_wiring`、PTE A/D 收割 helper 已落骨架（阶段 2/5 续）；
> `swapoff` 目前只落空 storage 注销路径（非空/in-flight 返回 `-EBUSY`），对应 OFF
> 全量换入用例延后。

---

## 1. 为什么 swap 引擎难测

swap_engine 不是纯函数模块，它横向咬合了内核里最难在宿主复现的几层：

| 咬合点 | 耦合内容 | 宿主测试难点 | 处理原则 |
|---|---|---|---|
| `chunk.h` | `raw_meta`/flags/`kOnDma`/`dma_gen`/`pin_count` 内联状态机 | 基本无难点（纯头文件） | L0 直接测，覆盖所有非法组合 |
| `content_tree` / `content_host_t` / `host.lock` | chunk 树、树注册表、`page_wait`、host ops 回调 | `ummu.cpp` 可宿主编译（已有 S1/premap 先例），但调度器等待队列不可直接链接 | 树/锁/树注册表用真实 `ummu.cpp`；`page_wait` 在宿主用同签名探针，真实睡眠唤醒放 L2 |
| `FreePagesAllocator` | 全局 BCB 数组、启动期初始化、exact 分配、锁竞争 | 宿主不能跑完整 FPA 初始化 | 宿主用可控失败注入的 FPA 替身；真实 `BCB_fnd_V5` 用于槽分配器纯逻辑测试；FPA 真实碎片/并发留 L2 |
| `kblk::bio` / `block_device` / `gendisk` | 一次性 bio、submit/wait 可阻塞、分片 | 已有 `tests/host/kblk_fake_disk.h` 假盘，但当前 fake 非线程安全、无可阻塞 gate | 复用真实 `kblk_*.cpp` + 增强宿主假盘（gate/延迟/错误注入） |
| `BCB_fnd_V5` | 槽位图/一致性护栏 | 可宿主编译，已有 `BCB_16g_stress` 先例 | L0 用真实 BCB 单元测 wrapper 护栏 |
| `global_swap_storages` / `swap_storage_t::lock` / `io_pool` | 全局表、锁序、对象池、构造/析构 | 可直接宿主链接真实 `swap.cpp`（需替身 FPA） | L1 测生命周期/回滚/并发；测试结束必须清理全局 |
| PTE A/D / TLB shootdown / `AddressSpace` | 真实页表、`scan_clear_pte`、shootdown、rmap | 宿主只能假 AS 验证“编排顺序”，不能验证真实硬件行为 | L1 用假 AS 验证调用顺序/TLB 失效边界；真实叶子 PTE 与 shootdown 放 L2 |
| kswapd / kthread / 调度器等待 | 线程上下文、水位、可睡眠等待、唤醒不丢失 | 宿主无法复现真实调度/中断上下文 | 宿主用 pthread + 可控 gate 模拟竞态；真实 wait/唤醒/水位放 L2 |

**核心原则**：不在生产代码里塞“测试专用后门”；靠**链接期替身**（fake FPA、fake gendisk、
最小 host fixture、非阻塞 wake 探针）把内核重依赖挡在边界外。并发测试用**确定性门闩**
（gate/barrier）而不是 `sleep()` 赌时序。

---

## 2. 测试分层

遵循宪法 §2.5 测试分层：持久测试只留有长期契约价值的；一次性参考模型/随机 fuzz 可现场
生成、测完即弃，不把大量桩留在仓库。

| 层 | 载体/目标名（建议） | 真实链接源 | 替身/桩 | 覆盖内容 | 持久化 |
|---|---|---|---|---|---|
| **L0 纯逻辑** | `tests/host/swap_core_host_test`（建议新增） | `chunk.h`、`swap.hpp` 编解码、`BCB_fnd_V5.cpp`、区间登记树实现、`swap_alloc_engine` 纯逻辑（拆成可单测 helper） | 仅必要时极薄桩 | flags/编码/interval 映射/header/区间树/槽分配 wrapper | 持久（契约回归） |
| **L1 引擎宿主** | `tests/host/swap_engine_host_test`（建议新增） | `swap.cpp` + `ummu.cpp` + `BCB_fnd_V5.cpp` + `src/block/kblk_*.cpp` + `src/utils/lock.cpp` +（需要时 `writeback.cpp`） | `swap_host_stubs.cpp`：可控 FPA 替身 + 假 AS + 最小 `content_host_t/tree` fixture + page_wait 探针；增强 `kblk_fake_disk`（或派生 gated fake） | swapon/swapoff/swapout/swapin/池、错误回滚、零堆分配、pthread 并发矩阵 | 持久（长期契约） |
| **L2 运行时** | `scripts/kshell/*.cmd`/kshell 脚本 + 内核测试 kthread | 完整 `kernel.elf`（真实 FPA/页表/IRQ/调度器/kswapd/mem_wiring） | 真实磁盘工作副本；必要时可控测试块设备/注入开关 | 真实 `page_wait` 睡眠唤醒、PTE A/D 收割+TLB、fault/teardown、水位/kswapd、swapoff 并发压力、路径入口 | 持久（运行期脚本；脚本放 `scripts/kshell/`） |
| **临时探索** | `/tmp/opencode/` 现场测试 | 参考模型/随机生成器 | 临时 | 对槽分配/回滚做 property fuzz、算法对拍 | 不常驻仓库；若发现真缺陷，提炼成 L0/L1 用例再入库 |

> 运行入口：
> - L0/L1：`make -C tests/host <target>`，产物在 `tests/host/`；
> - L2：`scripts/run/run-ci.sh --accel tcg|kvm --cmd '<kshell命令>'`，压力/长测用 KVM，机制
>   smoke 用 TCG；脚本统一落 `scripts/kshell/`。

---

## 3. 宿主夹具设计（L0/L1 公共）

### 3.1 可控 FPA 替身（`swap_host_stubs.cpp`）

现有 `tests/host/host_inode_stubs.cpp` 的 `FreePagesAllocator::alloc/free` 是 malloc 背衬、
无失败注入，不足以测 swapoff 回滚。建议新增/扩展一个仅链接进 swap 测试的替身，提供：

| 能力 | 用途 |
|---|---|
| 固定“物理区”或直接 malloc 背衬；`PHYACC_VA(pa) == pa`（`main_window_vbase=0`） | 宿主能直接读写帧内容，校验换入/换出数据一致性 |
| 记录每次 `alloc(size, params, page_state)`：调用序号、size、order、page_state、结果 | 校验按 order 降序分配、exact 配对、`page_state` 正确 |
| 失败脚本：第 N 次 alloc 返回 `-ENOMEM` / `-EBUSY`；只让某个 order 失败 | 模拟预检通过后真实失败、碎片失败、锁竞争重试耗尽、swapoff 回滚 |
| `free(base,size,exact)` 追踪 outstanding 表：double free / 错配尺寸/exact 不匹配报错 | 验证回滚精确释放、无泄漏、无重复 free |
| `get_free_bytes()` 可配置低值 | 验证 early reject 分支（同时保证它只作为启发式，不替代失败回滚） |
| 调用计数/分配日志可重置 | 测试隔离；并发测试中加锁计数（宿主替身自身要线程安全） |

> 不把 `FreePagesAllocator` 的真实内部实现拉进 L1；真实 buddy 碎片/多 BCB 锁竞争由 FPA 自身
> 测试和 L2 运行期覆盖。L0 的 `swap_alloc_engine` 用**真实** `BCB_fnd_V5` 保证包装层与底座
> 语义咬合。

### 3.2 增强假块设备（swap fake disk）

复用 `tests/host/kblk_fake_disk.h` 的内存背衬、`fails[]`、`full_on`、`reject_on`、`holds` 思想；
但并发/门控测试需要：

- **线程安全**：内部 `std::mutex`/`std::condition_variable`（或测试级 gate），记录
  `submit`/`wait` 事件；
- **可控在途 gate**：`try_reap`/`wait_one` 在 `gate_closed` 时阻塞/返回仍在飞，测试线程在
  `swap*_async` 返回后检查 `chunk`/槽/池状态，再 `release_gate()` 让完成；确保
  “`async` 返回但 `wait` 前”这一窗口可重复检查；
- **按请求/LBA/次序注入结果**：成功、`io_error`、`rejected`、`full` 背压、只在第 N 片失败、
  多段中某段失败（用 `kblk::bio` 的 submit/wait 真实块层源）；
- **背衬写入/读取记录**：记录每次 LBA/字节范围与 payload 摘要，用于校验多页 chunk 的 LBA
  换算、跨 interval 拆分、失败不提交时盘内容半写但 chunk 状态未被污染；
- **零分配观测辅助**：测试只观察 `kblk::bio` 是否发生分片/堆分配；若 chunk 超过
  `limits.max_hw_bytes` 必须由 swap 拆成多个 bio，而不是让 kblk 在提交路径分配 piece 数组。

当前 `kblk_fake_disk.h` 是单线程静态脚本，不要直接把它改成通用重型框架；可在测试 TU 内
派生/新增 `gated_fake_gendisk`，原 fake 保持给既有测试用。

### 3.3 最小 content host / tree fixture

`ummu.cpp` 的树语义可以用真实源，宿主只需构造最小宿主对象（完全仿 s1 测试的
`make_ops_with` 方式）：

```cpp
struct host_fixture_t {
    content_host_t host;   // 必须偏移 0
    content_tree   tree;   // 必须紧跟 host（content_host_tree(h) 的契约）
    // 可选：背景数据...
};
static_assert(offsetof(host_fixture_t, host) == 0);
static_assert(offsetof(host_fixture_t, tree) == sizeof(content_host_t));
```

- `ops` 三必填回调：`chunk_load_or_found` / `release` / `range_ok`，测试可另存版本记录调用；
- chunk 由测试显式插入 `tree.pages`，初始状态手工设为 `RESIDENT`/`SWAPPED`，`real_address`
  用 `swap_encode_slot` 或 FPA 替身返回的帧基址；不通过真实 fault 路径构造，避免把测试
  写成 VFS 集成；
- 每个用例尾声清理：释放树内 chunk/帧/槽、`ummu_content_tree_unpublish(&fx.tree)`（若
  swapoff 遍历依赖注册表）、销毁 fixture；
- 宿主必须调用 `ummu_tree_registry_init(64)`（幂等）并保证所有发布树在用例后摘除，避免
  swapoff 扫到上一用例的残留；
- 生命周期测试的 `release` 回调只做记录/标记，不在宿主编译出复杂 VFS 析构。

### 3.4 `page_wait` / 唤醒探针

真实 `task_wait_queue` 依赖调度器 task 结构，L1 不链接调度器。建议只在 `content_tree` 侧
定一个小的 wait 接口（如 `page_wait_queue` 的 `wake_all` 非内联/可替换实现），测试期用
宿主替身记录：

- 唤醒被调用次数/唤醒时 `chunk.state` 已是目标态或已清 latch；
- 失败回滚路径也必须唤醒等待者（防止只成功才 wake 的漏洞）；
- 实际“睡下去 + 被唤醒 + 重查谓词”的路径在 L2 用 kthread/多进程测试，不在 L1 假装覆盖。

### 3.5 全局状态隔离

`global_swap_storages[]`、`ummu_tree_registry`、FPA 替身计数、fake disk 脚本都是进程级
全局。每个 L0/L1 用例必须：

1. reset FPA 替身/假盘/全局表（测试专用 `reset_swap_test_env()`）；
2. 析构最后一个 storage 后断言 `global_swap_storages` 全空、无未归还帧/槽/池槽；
3. 测试之间不共享静态 chunk/host 对象；多线程用例结束后 join 全部线程再做全局清理。

---

## 4. 测试矩阵

### 4.1 L0：纯逻辑与槽分配器（单线程、确定性）

| ID | 对象 | 场景 | 关键断言 |
|---|---|---|---|
| CH-01 | `chunk.h` | `raw_meta` 位域 order/state/flags/保留位；`sizeof(chunk)==32` | 写保留位不破坏；state/flags 互不污染；静态断言常量正确 |
| CH-02 | `chunk.h` | `chunk_dma_begin/end` 所有非法组合 | 非预期 state 拒；`kOnDma` 独占；第二 begin 拒；空指针/0 gen 拒；错 gen end 拒不清位；重复 end 拒；`pin_count` 成对；`gen` 递增/回绕跳 0；`faulting` 判 busy |
| EN-01 | `swap.hpp` 编码 | area 0..63 × base_slot 边界/回绕 | 编解码往返；区域位与槽位互不越界；非法 area 由上层校验 |
| IV-01 | interval 映射 | 单/多 interval、LBS 512/1024/2048/4096、非 4K 对齐拒绝、区间重叠/越界/溢出 | 排序后 `logical_page_base` 累加；`resolve_interval(slot)` 得 `(blk,lba)`；多页 `2^order` 跨 interval 时拆段数与偏移正确；非法参数返回负 errno |
| HD-01 | slot 0 header | `usable_lo=1` 的位图/BCB 初始化、`free_slots=pages_count-1` | 槽 0 永不被分配；头写入/校验失败回滚；对账时槽 0 保留不记泄漏；`pages_count=1` 无边角越界 |
| TR-01 | gendisk 区间登记树 | 空树、不相交插入、首/尾/中间相邻、部分重叠、完全包含、重复插入、删除后再插入、多 interval 原子注册 | 交集拒；合并策略结果树规范；任一失败不留下部分节点；边界 `[a,b)` 精确（端点相接不算重叠/可合并） |
| AL-01 | `swap_alloc_engine` + 真实 `BCB_fnd_V5` | `pages_count` 非 2^幂（model order 尾部 occupied）、多阶 alloc/free、混合顺序、槽 0 保留 | 返回槽号在 `[1,pages_count)`；对齐/阶正确；无重叠；四道护栏：错阶、错对齐、越界、重复释放/释放保留区均拒绝且位图不变；free_count 与位图一致 |
| AL-02 | `swap_alloc_engine` 对照模型 | 小 `pages_count`（如 8/9/16/33）穷举 alloc/free 序列（可现场生成测完即弃） | 与参考位图模型逐操作对拍；不变量：可用槽集合、最高可分配阶一致 |

### 4.2 L1：引擎单操作与生命周期（假盘/FPA 替身）

#### 4.2.1 `swapon` / 全局登记

| ID | 场景 | 关键断言 |
|---|---|---|
| SWP-01 | 单个/多个 interval 正常 `swapon`（含指定 `bio_pool_size`） | 排序+映射正确；8B header 写入/读回；area_id 分配；`global_swap_storages[area]` 发布；二维元数据/Pool/bitmap 初始化；`free_slots=pages_count-1` |
| SWP-02 | 非法参数：空链表、空 blk、未绑定、pages=0、LBS 非整除、越界、区间内部重叠、与窗口登记树交集、`bio_pool_size=0` | 返回约定负 errno（`-EINVAL`/`-EBUSY`/`-EEXIST`）；无全局表项、无资源泄漏、原登记不变 |
| SWP-03 | 逐阶段注入失败：元数据/bitmap/BCB fold/IO pool/area_id 用尽/header 写失败/窗口登记失败 | 每个失败点完整回滚（已分配项、位图、池、header 需按协议恢复或无需恢复）；无半初始化对象可被查表 |
| SWP-04 | 64 area 用尽、swapoff 后复用 area_id、同窗口重复 swapon | 用尽返回 `-EEXIST`；回收后可用；重复窗口被树/表拒绝 |

#### 4.2.2 `swapout_*`

| ID | 场景 | 关键断言 |
|---|---|---|
| SO-01 | 单页成功；用 gate 卡在 async 后 wait 前 | async 后：`chunk.state` 仍 RESIDENT、`kOnDma` 置位、pin++、`real_address` 仍 paddr、槽已占、未提交 `in_storage_chunks`；wait 后：SWAPPED、`real_address`=槽编码、`on_dma` 清、pin 归还、原帧 exact free 一次、盘上内容与源一致、统计+1 |
| SO-02 | 多页 chunk（order>0）与跨 interval | `bio_count`/每段 LBA/长度正确；数据落盘位置正确；槽占 `2^order` 连续槽；释放原帧按原 `2^order` |
| SO-03 | async 前置拒绝：非 RESIDENT、faulting/on_dma busy、BORROWED、pin_count!=0、borrow_count!=0、map_count!=0、order 不符、pool 耗尽、槽 ENOMEM | 返回 `-EBUSY`/`-EINVAL`/`-ENOMEM`；chunk/槽/帧/池零变化；无 submit |
| SO-04 | async 中 submit 失败（rejected/full 耗尽/piece 失败/部分已投） | 已提交 bio 全部等待落地；释放预留槽；`chunk_dma_end` 清 latch/pin；chunk 仍 RESIDENT、原帧未释放；bio/pool 归还；可重试成功 |
| SO-05 | wait 中 I/O 失败（首/中/末段、多页） | 保持 RESIDENT/原 paddr；清 on_dma/pin；归还槽；不释放原帧；唤醒等待者；返回 `-EIO`；再次 wait 同一请求返回 `-EINVAL` |
| SO-06 | wait 完成/错误后复用 `swap_bio` 与 pool 槽 | 析构/构造次数配对；无残留 pool bitmap 占用；可发起下一次 swapout/swapin |

#### 4.2.3 `swapin_*`

| ID | 场景 | 关键断言 |
|---|---|---|
| SI-01 | 单页/多页成功；gate 卡在 async 后 wait 前 | async 后：仍 SWAPPED、槽仍占、`on_dma` 置、目标帧已分配（FPA 日志 page_state/order 正确）、`real_address` 未变；wait 后：RESIDENT、`real_address`=帧基址、槽归还、on_dma 清、唤醒探针被调、数据与盘上一致 |
| SI-02 | 非法输入：非 SWAPPED、area 不匹配/坏槽编码、order 不符、BUSY(on_dma/faulting)、池耗尽 | 返回约定错误；不泄漏帧/槽/latch/pool；不执行 I/O |
| SI-03 | 目标帧分配失败（`-ENOMEM`/`-EBUSY`）、submit 部分失败 | 清 latch/pin；不提交；已分配帧释放；槽保留；chunk 仍 SWAPPED 且槽编码不变；返回错误；可重试 |
| SI-04 | wait I/O 失败（首/中/末段） | 释放已分配帧；槽保留；chunk 仍 SWAPPED；on_dma 清、pin 还给等待者；唤醒；返回 `-EIO`；重试成功 |
| SI-05 | 槽归还后数据作废语义 | swapin 完成后槽位在分配器可重用；再次 swapout 必须拿新槽（旧槽可被其他 chunk 占用而不会串数据） |

#### 4.2.4 `swapoff`

| ID | 场景 | 关键断言 |
|---|---|---|
| OFF-01 | 空 storage（无 SWAPPED chunk）成功 | 头槽保留不泄漏；`free_slots` 与分配器一致；注销全局表、释放 bitmap/intervals/pool；无 in-flight |
| OFF-02 | 多棵树（含共享/多岛模拟）、多 order、多 interval 的混合 chunk 全量排干 | `in_storage_chunks_` 快照上界校验；plan 数量=实际 SWAPPED 数；所有 chunk 变 RESIDENT 且 paddr 正确、数据校验通过；所有用户槽归还；统计/唤醒探针；最后一步才摘表 |
| OFF-03 | 预检 `get_free_bytes()` 低 → early reject | 返回 `-ENOMEM`；零 I/O、零 FPA alloc；所有 chunk 仍 SWAPPED；latch 未留 |
| OFF-04 | FPA 逐项 exact 分配失败：第 1/中/最后一项，分别注入 `-ENOMEM`/`-EBUSY` | 失败项之后不再继续；已分配帧逆序全部 free（替身校验 exact 配对）；元数据释放；latch 清；所有 chunk 仍 SWAPPED/槽位不变；返回错误；重试成功 |
| OFF-05 | order 降序分配检查 | FPA 替身日志中分配顺序按 order 降序（同 order 可任意）；不出现先小后大导致本可成功却碎片失败（至少验证策略调用顺序） |
| OFF-06 | 分批 I/O 失败：`io_pool` 小容量分多批，fail 在第 1/中/最后一批；以及某批 submit 失败 | 已提交 bio 全部排干；全部预分配帧丢弃；全部 latch 清除；不提交任何 chunk（零 partial commit）；不归还槽；元数据释放；返回 `-EIO`；重试成功 |
| OFF-07 | 扫描期间已有 on_dma 在途 / 并发 fault 已把某 chunk 变 RESIDENT / 并发 teardown 删掉某 chunk | 冻结排干不会覆盖在途；快照计数只减不增；实际数 > 快照报 `-EBUSY/-EIO` 并回滚；实际少则正常跳过 |
| OFF-08 | 并发 `swapoff` 两次 / swapoff 中再 swapin/swapout | 第二次拒（`-EBUSY`/`-EINVAL`）无重复释放；被拒方不产生 I/O/帧/槽泄漏；完成后原 area 可重新 swapon |
| OFF-09 | 成功后生命周期 | storage 析构后无 owner 悬空；全局表项已摘；无未归还 FPA/池/bitmap；重复 swapoff 返回 `-EINVAL` |

#### 4.2.5 `io_pool` / 零分配

| ID | 场景 | 关键断言 |
|---|---|---|
| POOL-01 | `bio_pool_size` 默认值/自定义值/0 拒绝；连续空槽分配与归还 | `bio_ptrs_pool[i]` 预渲染正确；`bio->bios` 指向连续切片；容量不足或无连续段返回 `-EBUSY`/`-ENOMEM`；归还后可复用；无 bitmap 越界 |
| POOL-02 | 并发请求争抢小池（如容量 1/2） | 获槽者正常完成；失败者干净拒；完成后新请求可获槽；无同一槽双重归属 |
| POOL-03 | `kblk::bio` 构造/析构计数与分片 | 每次 async 占用槽 placement new 次数==wait/回滚显式析构次数；每个 bio 数据量 ≤ `max_hw_bytes`（不发生 kblk 内部 piece 堆分配）；失败回滚不 repeatedly 构/析 |
| ZA-01 | 零堆分配窗口 | 在 `swapin_async/wait`、`swapout_async/wait`、`swapoff` Phase 1 之后到结束（或按分段计数）之间统计全局 `operator new` 次数为 0（swapoff 允许的那一次 plan 预分配除外）；不触发 kemalloc/FPA 额外分配（除约定的帧/slot） |

### 4.3 L2：运行时（kernel.elf）

| ID | 场景 | 关键断言 |
|---|---|---|
| RT-01 | VFS 入口：`swapon/swapoff` path（`inode_ops` 回调）或 kshell 等价入口；window 对 bdev/RavenFS 不重叠 | 正确分区可启用；交集/非法拒绝且不破坏已启用 area；`meminfo`/观测能看到 SwapTotal/Free/Cached 口径（若已接 G10） |
| RT-02 | 真实内存压力下匿名/私有页换出→访问被动换入 | 数据校验和一致；`SWAPPED` 记录留在树；fault 等待 `page_wait`、无丢唤醒；映射先撤 PTE/TLB shootdown 后换出（FIFO 反证测试） |
| RT-03 | PTE A/D 双位 CLOCK：读访问置 A、写置 D；回收前扫 PTE 收割 A/D；清位+TLB 失效；写回后二次收割 D | 只读访问不误丢脏数据；只读映射后写导致的 D 假阴性能被第二次收割抓回；干净页 drop、脏页 swapout 决策符合 `reclaim_policy`；pinned/mapped/borrowed 不换出 |
| RT-04 | `swapoff` 与多进程/共享 tmpfs/MS_INVALIDATE/teardown/truncate 并发 + 内存压力 | 所有换入 chunk 内容正确；无 PANIC/死锁/永久等待；结束后槽/位图/帧/计数器对账；`swapoff` 期间被阻塞的 fault 在成功后被唤醒重查成功 |
| RT-05 | 多次 swapon/swapoff 循环、跨多 area（若支持） | area_id/全局表不泄漏；header 与 bitmap 复用正确；`meminfo` 统计回归 |
| RT-06 | 真实设备错误路径（若驱动/测试设备提供注入能力） | I/O 错误时 chunk 保持可重试状态；无泄漏；否则此项仅由 L1 假盘覆盖并在测试记录中注明 |
| RT-07 | 长稳/压力（KVM） | 压力止于 swap 容量内不触发 OOM（0.3 OOM 未落地）；无 `#PF` 异常链、无 WARN/PANIC、无泄露趋势 |

---

## 5. 并发测试设计（重点）

### 5.1 原则

1. **确定性优先**：用 fake disk 的 gate（阻塞在完成前）、pthread `std::barrier`/latch、以及
   可观测的 `chunk`/storage 状态来构造交错；禁止用 `usleep()` 赌谁先跑。
2. **每个竞态至少两种交错**：A 先到达 vs B 先到达；用 barrier 释放顺序或循环多次；
   如果只能测一种，就必须用锁内结构/状态断言补足。
3. **观察点必须无锁检查安全**：测试线程读 `chunk`/`storage` 字段时要拿真实 `host.lock`/
   `storage.lock`（宿主上 `spinlock_cpp_t` 可用），或通过只读诊断接口；不要为了测试暴露
   生产无锁 getter 破坏锁纪律。
4. **有界等待**：测试中任何等待（join/gate/条件变量）都加测试超时（例如 5s）并在失败时
   dump 状态；不要依赖无限挂起。
5. **失败后清理**：任何断言失败也保证释放 gate/join 线程，避免测试卡死掩盖首错。

### 5.2 竞态矩阵

| ID | 竞态双方 | 控制方式（宿主可复现） | 期望不变量 |
|---|---|---|---|
| C-01 | 两个 `swapin_async` 同 chunk | 两线程 barrier 同时调；fake disk gate 卡住获准者 | 恰好一个成功置 `kOnDma`；另一个 `-EBUSY`；无重复帧；wait 后槽归还/状态一致 |
| C-02 | `swapin_async` vs `swapout_async` 同 chunk | gate 卡住起跑去者；对方必须被 latch 拒 | 不会双向同时 I/O；latch/pin/gen 成对；失败/成功终态合法 |
| C-03 | `swapout_async` 在途 vs `swapoff` 开始 | gate 卡住 swapout；启动 swapoff | swapoff 先排干在途（成功则计入 plan，失败则回滚后再扫）；绝不与 swapout 重复提交槽/帧 |
| C-04 | 两个 `swapoff` 同 storage | barrier 同时调 | 一成功一拒（或一先完后第二返 `-EINVAL`）；槽/帧/元数据只释放一次；全局表安全 |
| C-05 | `swapin` 失败/CI vs swapoff 失败 | gate 释放失败结果后立刻启动 swapoff 重试 | 失败路径已清 latch/pin、保留 SWAPPED/槽；swapoff 能正常扫描到并最终成功 |
| C-06 | `swapoff` 锁存某 chunk 后，fault/swapin_async 请求它 | gate/barrier 让 swapin 在 latch 后进入 | swapin 返回 `-EBUSY`（或走 page_wait 等待）；无第二帧/第二 latch；swapoff 失败后重试成功 |
| C-07 | 同一 `swap_bio` 重复 wait 并发 / 完成后复用 | 先正常 wait，再两个线程出其不意同时 wait | 仅第一个成功（`-EINVAL` 拒绝后到）；pool 槽只归还一次；不会 double free |
| C-08 | 多个请求争抢小 `io_pool` | 容量设为 1/2，多线程同时 async + gate 释放 | 获槽数与池容量一致；无槽重叠；归还后复用正确；无死锁 |
| C-09 | 多线程 `swapout/in` 不同 chunk 并发 | random 序列 + fake 随机延迟/失败 | 最终槽分配器/free_slots/in_storage_chunks 与模型一致；每个 chunk 状态自洽 |
| C-10 | 并发 `swapon`/`swapoff` 同一窗口或同 gendisk 相邻窗口 | 多线程注册/注销区间树 | 交集被拒且原子回退；树节点不丢；成功后同名/同窗口可重登记 |
| C-11 | 全局表 lookup vs `swapoff` 摘表 | 一线程反复解码 area→storage，另一线程 swapoff | lookup 要么返回有效存储并保活到使用完，要么 `-EINVAL/-ENODEV`；无 UAF；storage 析构仅在无在途后 |
| C-12 | `swapoff` 扫描 vs 并发 teardown/truncate 删 tree/chunk | 宿主 fixture 另一线程按锁规则 remove/unpublish | 不发生 hover；被删 chunk 要么在 plan 前消失（跳过），要么被 latch 阻止删除/延迟；不产生孤儿槽 |

### 5.3 压力/随机（L1）

- **模型化随机测试**：维护一个小型参考模型（chunk 状态、已占槽集合、已分配帧集合、
  `in_storage_chunks`），随机执行 `swapout_async→wait`、`swapin_async→wait`、`swapoff`、
  teardown 删除 chunk、fake disk 失败/FPA 失败；每次操作后检查模型不变量（§5.4）。
- **可复现**：固定 seed 打印日志；失败用例记录 seed+操作序列；不要引入 flaky 时间依赖。
- **线程数/时长**：L1 快速版本每轮 2–8 线程 × 数百操作（亚秒级）；长随机 fuzz 可放
  `/tmp/opencode` 现场跑，若发现缺陷提炼成确定性 L1 用例入库。
- **sanitizer（可选）**：宿主用 `-fsanitize=address,undefined` 或 `-fsanitize=thread`
  额外跑一遍；不作为每跳缺省门禁（真实锁/全局状态可能产生噪声），但由开发者在并发改动后
  手动跑并记录。`-Werror=class-memaccess` 仍在默认 flags 中。

### 5.4 终态/不变量 oracle（每个用例/每轮后断言）

1. **chunk 状态一致**：`RESIDENT` ⇒ `real_address` 是有效物理帧基址（FPA 替身 outstanding
   中有且大小正确）；`SWAPPED` ⇒ `real_address` 解码的 `(area, base_slot)` 在对应 storage
   的分配器中占用且长度 `2^order` 正确；`BORROWED` 不参与 swap；`faulting` 不退化。
2. **DMA latch 一致**：`kOnDma` 置位 iff 有在途请求持 gen/pin；`dma_gen` 单调非 0；
   失败/中断路径最终清 latch 并归还 pin；无“有 on_dma 但没人会 wait”的孤儿。
3. **分配器账**：对每个 storage，`free_slots_ + Σ 已换出 2^order == pages_count_ - 1`
   （1 为 slot 0 头）；bitmap/free_count 与槽集合一致；无重叠 slot 归属两个 chunk。
4. **FPA 账**：outstanding 帧集合大小 == Σ 各 resident chunk（+ test fixture 已知基线）；
   无 double free；所有 exact 释放配对数正确。
5. **池账**：所有请求结束后 `io_pool` 活动槽数为 0；其 `bio_pool`/`bio_ptrs_pool`/
   `slot_bitmap` 一致；构造/析构计数相等。
6. **全局表**：active storage 的 `area_id` 唯一；注销后入口不存在；无在途 `owner` 指向
   已析构 storage。
7. **统计/唤醒**：计数器更新在提交/回滚的确定位置；失败路径不误增成功计数；唤醒探针
   在每次状态变化（成功或回滚）后按契约被调用。

---

## 6. 实施顺序建议

1. **先落 L0**（不依赖 `swap.cpp` 全部完成）：chunk 协议、slot 编码、interval/header、
   gendisk 区间树、`swap_alloc_engine` 包装 + 真实 `BCB_fnd_V5`；每项随实现一起入库。
2. **落 `swap.cpp` 骨架后立刻做 L1 单线程**：swapon/swapout/swapin/swapoff 成功与失败注入、
   pool、零分配；用 gate 验证 async/wait 两阶段字段窗口。先不让并发测试阻塞功能合入，但
   latch/gen/pin 和回滚断言必须先绿。
3. **补齐依赖接口后再上 L1 并发矩阵**：`content_tree.page_wait` 探针/接口、树注册表遍历
   API、稳定锁序；C-01..C-12 按风险优先（C-01/02/03/04/06/07 先做）。
4. **最后上 L2**：真实内核的 PTE A/D/TLB、调度器等待、kswapd/mem_wiring、`swapoff` 压力；
   TCG 做基础机制/回归，KVM 做压力与错误注入（若驱动支持）。
5. **测试资产收敛**：L0/L1 只保留长期契约测试；宿主编译产物放 `tests/host/` 并在 make
   clean 清理，不生成 `src/**/*.o`（否则 hygiene fail）；临时 fuzz/模型不长期入库
   （宪法 §2.5）。

---

## 7. 尚未具备的测试前置（实现时同步补）

| 前置 | 影响的用例 | 说明 |
|---|---|---|
| `swap.cpp` 实现 + `swap_host_stubs.cpp`（FPA 注入替身） | 全部 L1 | 先用最小失败注入，后按需增加 arena 模型；不要用生产测试宏污染 |
| `content_tree.page_wait` 接口 + 宿主 wake 探针 | SI-01/OFF-02/失败唤醒、L1 并发 | 真实 `task_wait_queue` 语义由 L2 覆盖；L1 只测调用时序/次数 |
| 树注册表遍历 API（`ummu.cpp`） | OFF-02..08、C-12 | 当前只有分桶内部结构；新增只读遍历/快照 API 后 L1 用真实源发布树 |
| gendisk 区间登记树 + `inode_ops` swapon/swapoff 回调 | TR-01、SWP-02、RT-01 | 先落树（L0 可测），入口回调随 VFS/bdev 接线落 L2 |
| PTE A/D 收割 helper + TLB 失效零分配路径 | RT-02/03、假 AS 的 L1 编排 | 宿主用类似 `host_inode_stubs.cpp` 的 fake AS 记录 PTE 清位/失效页数；真实页表在 L2 |
| `content_tree.reclaim_policy` / `mem_wiring` / kswapd | RT-02..05、L2 水位压力 | L1 不模拟 kswapd 调度；只测 swap 引擎 API |
| 假盘线程安全 gate + 持久化脚本入口 | L1 并发、L2 | 当前 `kblk_fake_disk.h` 仅单线程脚本；测试侧派生/扩展，不动旧行为 |

---

## 8. 判绿口径

- **L0**：目标二进制全 PASS，包含失败注入/边界/保留位/护栏断言；无构建警告（至少
  `-Werror=class-memaccess` 通过）。
- **L1**：所有用例 PASS；每个失败用例都有“错误返回 + 状态零变化 + 资源零泄漏 + 可重试成功”
  三段断言；零分配窗口计数为 0；并发用例固定 seed 重复跑 N 次不 flaky；测试结束全局表/
  FPA/池/树全清。
- **L2**：TCG 机制 smoke 输出 `RESULT=PASS` 且 `REASON=MATCH`（非超时）；KVM 压力脚本
  校验和一致、无 PANIC/死锁/丢唤醒、`meminfo`（或 swap 观测命令）槽/帧/计数对账一致；
  失败日志保留 seed/命令/盘映像可复现。
- **每跳合入**：至少 L0 对应的新契约测试通过；涉及 `swap.cpp` 的提交至少通过 L1 冒烟+
  单操作失败注入；L2 按 `scripts/run/run-ci.sh` 回归节奏跑，不要求每次纯头文件/doc 改动都
  跑完整压力。

---

## 阶段 5 测试落地（2026-12-22）

- 宿主 `tests/host/phase5_mem_wiring_host_test.cpp`（`run_phase5_mem_wiring_host`）：
  - 各宿主 `mem_wiring` 槽与 policy 定值（pure/private/tmpfs=swapout，
    bdev/合成 RavenFS INODE=writeback_drop；同 CONTENT_INODE class 策略隔离）；
  - 碎片化多 interval swap 夹具 `tests/host/swap_fragmented_fixture.h`（12 个乱序
    大小不一区间、总 50 槽；同时用于 `run_swap_engine_host` 新增用例）：
    逻辑槽→盘页映射、order3 跨 interval + max_hw 4 段拆 bio 换出/换入、槽归还；
  - pure_mem 未映射 1 页与映射页（fake AS/rmap binding）unmap-first：
    CLOCK A 收割二次机会、disable + TLB invalidate 同步、map_count 归零、PTE
    清除、重 fault 换入数据一致、回收路径零堆分配；
  - tmpfs / private owned swapout→swapin 数据一致、槽/帧对账；
  - bdev clean drop（含映射页 unmap-first）、dirty sync+drop、sync 失败保留
    kDirty/帧、重试成功、背衬重读一致；
  - R2 等待/唤醒：FAULTING、RESIDENT+kOnDma、SWAPPED+kOnDma（等待后重查真换入）；
    swapin I/O 失败返回 -EIO、保持 SWAPPED/槽/帧、失败也唤醒 page_wait、重试成功；
  - BORROWED alias 跳过 + 被借用源页最后尝试（普通页先进 budget）+
    `reclaim_unborrow` 撤 alias PTE/TLB/删记录/borrow_count 归零后换出；
    private 读源 SWAPPED 回退私有播种（R2.5）数据一致。
- 运行期 `src/tests/swap_runtime_test.cpp` 注册 kshell `swaptest`：
  - 无 active storage 时用 RAM gendisk 上故意切碎打乱的 8 个 interval 自建
    碎片化 storage；有 swapon active storage 则复用；
  - pure_mem 3 页未映射 + 2 页真实 AddressSpace/PTE/rmap/TLB 映射页
    swapout→swapin 校验和一致；映射页换出后 `vaddr_to_paddr` 不再命中，重 fault
    重装并换入；TLB 同步失效走真实 v4 shootdown 路径；
  - RAM gendisk bdev 窗口 clean drop / dirty sync+drop，重读背衬一致；
  - 成功打印 `SWAP_RUNTIME_ALL_OK`（串口 `SWAPTEST_*` 标记）。
  - TCG 验收：`scripts/run/run-ci.sh --accel tcg --cmd swaptest --cmd 'swapon /dev/nvme0n1p3' --cmd swapstat --cmd swaptest`。
- 既有断言更新：`tmpfs_host_test` h3E/h4E2 标签/注释改为「无 storage 被动换入
  -EIO / 阶段4统一分派」保留防御断言；`swap_meta_host_test` load helper 清
  `kAccessed` 避免阶段5访问置位基线噪声。

## 阶段 6 测试落地（2026-12-22）

- 宿主 `tests/host/phase6_concurrency_host_test.cpp`（`run_phase6_concurrency_host`）：
  - R1 rmap 快照：双假 AS 的 bind_id 升序/保活引用计数（as_reclaim_refs 1→0）、cap=1
    游标分批、零堆分配、AS dying 跳过、`ummu_binding_resize` 后版本重采、缩短几何后
    越界页不再命中；
  - 多 AS unmap-first：碎片化多 interval swap 夹具 + 两个假 AS 同页映射；钩子验证
    disable/invalidate 期间 chunk 仍 RESIDENT、两 AS 均同步失效、版本变化触发重采、
    最终 SWAPPED/map_count0/PTE0/refs0、回收零堆分配；
  - 确定性屏障（mutex/cv，无 sleep）并发 teardown/munmap：回收线程持 AS 引用暂停在
    disable 钩子 → 置 dying 拒绝新引用/新快照跳过 → 并发 unbind 删 rmap → drain 线程
    阻塞到引用释放 → 放行后安全清 PTE、只扣仍 live 同一 chunk map_count、drain 收敛；
  - 借用 alias retire vs 源页换出：alias 被额外 pin 时源 `mem_wiring` 换出延迟、PTE
    撤除/alias detach/orphan 保留 borrow_count、无残留 latch；pin 归零 retire 归还
    borrow_count 后源页成功换出；private 读回退 read_kernel 换入源页数据一致；
  - 共享 tmpfs 多 AS 并发换入：真实阻塞版 `block_if_equal`（cv，bq_pop_all 唤醒）+
    磁盘门闩卡住赢家 I/O：赢家仅 1 次换入帧分配、其余 N-1 线程睡 page_wait，开闸后
    全部成功且 swap_in_pages 只 +1；注入 I/O 失败同样验证等待者先睡、失败清 latch +
    wake_all 唤醒全部、帧/槽零泄漏、重试成功；
  - 运行期 `swaptest` 增两阶段：多 AS 同宿主 3 轮 swapout（PTE 全清）→逐 AS 重 fault
    换入校验和（swap_in 增量为页数）；共享 tmpfs 页两 AS + 双 kthread island 3 轮并发
    换入（swap_in 每轮只 +1、数据校验和一致、每轮换出前两 AS PTE 被 unmap-first 清掉）。
  - TCG 验收命令同阶段5（`swaptest` → `swapstat` → `swapon` → `swaptest` → `swapstat`）
    在碎片化夹具与 active p3 storage 两轮均 PASS；`tcg-trace.sh` BOOT_OK/MATCH。
- 反证测试边界：shootdown fire-and-forget 正反证只在真实多核 TLB 竞态下可复现，
  需临时关闭同步 ACK 等待并故意触发 UAF/panic，易污染默认启动/CI；本阶段未加入
  默认或测试构建分支（保留为后续专门破坏性实验项），改为用宿主假 AS 的 disable/
  invalidate 顺序钩子与 TCG 真页表/多 AS 轮次验证同步路径。



## 阶段 7 测试落地（2026-12-22）

- 宿主 `tests/host/phase7_pressure_host_test.cpp`（`run_phase7_pressure_host`）：
  `vm_watermark_compute`（10/20、小容量保底、非法 pct/low>=high 拒绝）；
  `vm_pressure_init` 从 FPA total 计算；notify 仅在 free<=low bump/pop；真实阻塞版
  `block_if_equal`（cv）验证等待者睡下被 alloc 通知唤醒且无超时；先 notify 后 wait
  不丢唤醒。
- 宿主 `tests/host/phase7_vmstat_host_test.cpp`（`run_phase7_vmstat_host`）：
  chunk_dma_begin/end Writeback（RESIDENT 计、SWAPPED 换入不计）；chunk_account
  的 Cached/Dirty/swapout/swapin/删除回扣（INODE/BLOCK Cached、ANON 不计 Cached
  仍计 Dirty）；vm_stat 页/字节换算与 SwapCached=0；碎片化多 interval swap fixture
  的 swapon SwapTotal/Free、mem_wiring swapout（pswpout/kswapd_steal/SwapFree）、
  被动换入（pswpin/SwapFree）与 `swap_global_reconcile`（BCB 位图/free_slots/
  inflight/io_pool/vm_stat 对账）。
- 宿主 `tests/host/phase7_kswapd_host_test.cpp`（`run_phase7_kswapd_host`）：
  无压力零 `mem_wiring` 调用；预算全局缺口上限（high-free=50 → 32 再 18 页，
  精确停 high 不超收）；双树轮转都获预算；空转树（scanned>=8 & reclaimed=0）
  本轮跳过不忙等；`ummu_tree_registry_scan` cap=1 轮转/引用保活/dying 与 ANON
  refcount0 拒绝。
- 运行期 `src/tests/swap_runtime_test.cpp` 新增 kshell `kswapdtest`：
  惰性 `kswapd_start`（无 active storage 时用 RAM 碎片化多 interval fixture），
  保存水位后把 low/high 收到当前 free 附近；无压力窗口确认 reclaimed 不变；两次
  真实 FPA alloc 触发低水位 → 有界等待 free>=high，断言 wakeups/rounds/reclaimed/
  kswapd_steal/pswpout 增量；校验 8 页数据（被 kswapd 换出的页触发真实被动换入并
  验 pswpin，未选中本树时显式做一次 swapout/swapin 覆盖 pswpin）；清理时把临时
  storage 所有 SWAPPED chunk 换回后 swapoff；成功打印 `KSWAPD_LOW_PRESSURE_OK` 与
  `SWAPTEST_KSWAPD_OK`。TCG 验收命令：
  `scripts/run/run-ci.sh --accel tcg --cmd kswapdtest --cmd swaptest --cmd vmstat --cmd swapcheck --cmd meminfo`
  （及 `tcg-trace.sh --timeout 90` 验证无 swap 默认 boot 不变）。
- 观测：`meminfo` 追加 `=== VM ===` 段（原三段兼容）；`vmstat` 输出 pswpin/
  pswpout/kswapd_steal；`swapcheck` 只读对账失败返回 -EIO。


## 阶段 8 硬化测试落地（2026-12-22）

- 宿主 `tests/host/phase8_stress_host_test.cpp`（`run_phase8_stress_host`，248 checks）：
  - 混合压力 3 轮：默认碎片化多 interval swap 夹具，anon（pure_mem）+ tmpfs +
    bdev（4 clean + 4 dirty）同存；三类按 policy 回收（swapout / writeback_drop）、
    盘背衬校验、换入/重读校验和一致、Dirty/Writeback 回落、每轮
    `swap_global_reconcile`；回收与被动换入窗口 `operator new` 计数 0 分配；
  - swap 槽耗尽边界（49 可用槽 / 56 页）：耗尽返回 `-ENOMEM`、49 SWAPPED + 7
    RESIDENT、无残留 latch/pin、pswpout/steal == 49、SwapFree 归零、reconcile ok；
    重试 0 回收零漂移；换入 3 页还槽后恢复恰好 3 页；全量校验和一致；
  - 借用源页最后回收：普通页先换出，被借用源页在普通页清空后才撤 alias
    PTE/TLB、归还 borrow_count 并换出；alias 记录移除、无悬空 PTE、private
    fallback 与源 4 页数据一致；回收窗口零分配；
  - 共享 tmpfs 多 AS + teardown 确定性屏障 2 轮：回收持 AS 回收引用暂停在
    disable 钩子 → 另一岛置 dying/解绑/destroy → drain 阻塞到引用释放 → 放行后
    安全清双岛 PTE 并换出，稳定岛重 fault 换入校验和一致；
  - kswapd 收缩周期接真实宿主 mem_wiring/swapin：零堆分配、reclaimed/pswpout/
    steal/pswpout 对账。
- 宿主 `phase7_kswapd_host_test` 新增 aborted-rotation 回归（48 轮：24 空树 +
  1 可回收树停在中途后发布新宿主，下一周期必须命中；无修复 25/48 漏扫）。
- 运行期 `src/tests/swap_runtime_test.cpp` 新增 kshell `swapstress`（RAM gendisk
  碎片化多 interval 夹具，49 可用槽，独占首 active area）：
  - mixed 3 轮（anon 4 + tmpfs 4 + bdev 8 clean/dirty）：校验和/背衬/计数器/
    reconcile；
  - slot_exhaustion：49 槽用尽 7 页保持 RESIDENT、无半换出、计数零漂移，
    换入 3 页后恢复 3 页，全 56 页校验和一致；
  - borrowed_source_last_reclaim：真实 tmpfs+private_file+AddressSpace/PTE，
    普通页 3 页先走、被借用源页最后；alias PTE 清除、记录移除、fallback 播种
    与源换入校验和一致；
  - shared_tmpfs_teardown 3 轮：2 稳定岛 + 1 teardown 岛 3 个 kthread 并发
    fault 同一 SWAPPED 页（单 swapin），teardown 岛置 dying/撤 PTE/teardown/
    drain/purge/delete AS，稳定岛 PTE 重装、校验和一致；
  - concurrent_race 48 轮：2 写读 kthread + 1 持续换出 kthread（同 mem_wiring
    路径）多核并发，不丢写、校验和一致、swap 计数/槽归还/reconcile 一致。
- `kswapdtest` 修正：统计采样后先恢复原水位再换入校验（避免临时水位被校验阶段
  分配触发二次换出）；回退路径锁作用域只包 `for_each` 清访问位（避免在
  `h->lock` 内调 `mem_wiring` 自锁）。
- 运行期脚本留档：`scripts/kshell/swap_stress_0_2_3.txt`（`.tmt` 已退役）。
- 验收命令与结果：
  - TCG：`scripts/run/run-ci.sh --accel tcg --timeout 90 --keep --outdir
    /tmp/opencode/run-ci-p8-tcg-final --cmd swapstress --cmd swapstress --cmd
    swaptest --cmd kswapdtest --cmd 'swapon /dev/nvme0n1p3' --cmd swaptest --cmd
    kswapdtest --cmd 'kswapd stat' --cmd vmstat --cmd swapstat --cmd swapcheck
    --cmd meminfo` → `RESULT=PASS ACCEL=tcg`；PANIC=0；swapstress×2 all ok；
    pswpin=pswpout=314、kswapd_steal=366；swapcheck ok=1 swapped_chunks=0；
  - KVM 同序列 swapstress×3 → `RESULT=PASS ACCEL=kvm`；PANIC=0；swaps=52/53/55；
    pswpin=pswpout=445、kswapd_steal=521；swapcheck ok=1 swapped_chunks=0；
  - `tcg-trace.sh --outdir /tmp/opencode/tcg-trace-p8-final --timeout 90` →
    `RESULT=BOOT_OK REASON=MATCH`；34 个宿主 `run_*` 全 rc=0；`hygiene-check`
    PASS；`fpu-vector-check` 0 命中。
- 延后项：fire-and-forget shootdown 破坏性反证（独立隔离实验，不污染默认
  boot/CI；正向顺序钩子 + TCG/KVM 多 AS 轮次已验）；`swapoff`/TRIM 不在本刀。
