# VFS 0.2.3（内存压力与回收）— R1–R7 前置研究记录（草案）

> **草案 — 2026-12-21。这是 draft，不是契约；未过代码实现 / 测试 / 冷却。**
> 依据：`Docs/vfs/vfs_0.2.3_execution_plan_draft.md` §2.1；设计真值
> `swap_design_draft.md` / `swap_engine.md` / `swap_engine_test_draft.md` /
> `content_tree_draft.md` 与 `src/include/ummu/{swap.hpp,chunk.h,host.h,content_tree.h}`。
> 本文只把「跨模块接口 / 锁序 / 布局」前置结论钉住，不改战略口径、不改代码。
>
> **基线（阶段 1）复核事实（2026-12-21，HEAD `3dff63ba`，含阶段 1 `605c414a`）：**
> - `scripts/build_image.sh` → rc=0；`build/kernel/CMakeCache.txt` 为 `/usr/bin/g++` + Ninja；
>   `readelf -SW` 在 `kernel.elf` / `init.elf` 均无 `.ltext`。输出仅有既存的
>   `var/boot.cfg 与 configs/boot.cfg.default 不一致` 警告，无编译 warning/error。
> - `tests/host/Makefile` **没有**汇总 `all`/`test` 目标；逐个执行全部 23 个
>   `run_*` 目标（含 `run_text_cfg_asan`）均 rc=0、fail=0。
> - `scripts/run/tcg-trace.sh --outdir /tmp/opencode/tcg-trace-out --timeout 90` →
>   `TAG=trace RESULT=BOOT_OK REASON=MATCH ELAPSED=5s`；无残留 QEMU 进程。

---

## 0. 代码现状与文档冲突摘要（先看这里）

| 事实 | 当前代码 | 与设计文档/执行计划的张力 |
|---|---|---|
| rmap 失效 | `ummu_host_unmap_range_filtered`（`ummu.cpp:1139`）在 `host.lock` 内只拷贝 `AddressSpace*/vpn/ppn/npages`，**锁外 `new host_unmap_task[need]`**（`:1194`）；不保活 AS/interval/binding；注释明确「0.2.2 单用户线程模型不处理并发 munmap」 | 执行计划 §2.1 R1 要求跨多 AS/多岛、并发 munmap/truncate/punch/msync/teardown、零分配批次；当前实现不满足 |
| PTE 脏位收割 | `ummu_mark_dirty_from_ptes`（`:821`）同样 `new dirty_binding_snap[need]`（`:847`）；`AddressSpace::scan_clear_pte_dirty`（`AddresSpace_lowhalf.cpp:1005`）只扫 D、直接 `PHYACC_WRITEU64` 回写、大页返回 `-EOPNOTSUPP` | 执行计划 R3 要求零分配 + A/D 合并；`swap_design_draft.md` §8.3 写「大页沿用 `-EIO`」与实现 `-EOPNOTSUPP` 不一致；直接写回与设计「AS 写锁内 cmpxchg 清位」不一致 |
| `content_tree` | 只有 `nr_chunks/klass/host/reg_next/reg_bucket/pages`；`nr_chunks` 注释「H1-a 暂不维护」；无 `reclaim_policy`、无 `page_wait`、无 CLOCK 游标 | 执行计划阶段 2 要补；XArray 已有 `nr_entries()`（`page_index_t::nr_entries()`），重复维护 `nr_chunks` 无必要 |
| `kAccessed` | 全仓只有 `bdev_host.cpp`（`note_writable_map`、`bdev_read`、`bdev_write`）写；anon/tmpfs/private 无写者；无 CLOCK 清位点 | `content_tree_draft.md` §9 已标为前置项；执行计划 R3 要列全 |
| FPA | `get_free_bytes()` 是无锁扫各 BCB `free_count`；无原子 `free_pages`、无水位配置/唤醒；`FreePagesAllocator::alloc/free` 不触发回收 | 执行计划 R4 要原子口径 + 低水位唤醒；`meminfo` 用近似值 `~=` |
| kblk `bio` | 单片内联（`block_device.hpp:261`），`gendisk::split`（`kblk_gendisk_split.cpp:66`）在 `n>1` 时 `new piece[n]` | 4K 在 NVMe 典型限制下通常单片，但 **order=3（32K）在 MDTS=1/MPSMIN=4K 时 `max_hw_bytes` 可低至 8K → 4 片 → 堆分配**；`kblk::limits` 契约本身不保证 4K 一定单片 |
| `/dev` 节点与窗口 | `bdev_create_dev_nodes()`（`bdev_devnodes.cpp`）对每个 NS 注册整盘 `/dev/nvmexny`，并对每个 GPT 分区注册 `/dev/nvmexnypz`；两者窗口天然重叠；`bdev_register_window` 只查同窗口重复（`-EEXIST`） | 执行计划 R7 要求 gendisk 区间树查重不合并；若把 `/dev` 所有登记都当占用，整盘与分区会自相冲突，必须明确「claim 窗口」而非「节点登记」 |
| 头格式 | `block_kshell_commands.cpp:42-48` 已按 Linux swap 头校验：`version` @0x400=1024、`last_page` @0x404、`uuid` @0x40C、magic `"SWAPSPACE2"` @0xFF6=4086；`blk swap` 只读、`blk wt` 写数据时保护首 4096B | 设计写「引擎逻辑槽 0 保留 8B 固定头，swapon 写入/校验」；Linux 第 0 页前 1024B 是 bootbits，前 8B 可控，但「写入还是只校验」文档有歧义（见 §R7 / Open items） |
| 锁/生命周期 | `process_release_resources`（`process_teardown.cpp:109`）先在 `vm.lock` 内 pop interval，再锁外 unmap/teardown；`ummu_unbind_all` 从 `rmap` 摘除在 `host.lock` 内，delete 在锁外；`AddressSpace` 只有线程引用计数，无回收保活引用 | 回收跨 AS 保活/teardown 竞态未闭合（R1） |
| boot.cfg | 已去中心化：`boot_cfg_view()` + `knob_bool/int/token/text`（`src/include/boot/boot_cfg_view.h`），默认值就地；启动横幅/注释仍出现旧 `BOOT_CFG_SCHEMA` 字样，实际集中式 schema 已拆 | R4 新旋钮按去中心化模式落，不新建集中表 |

---

## R1 — rmap / unmap-first 保活协议

### R1.1 现状约束（代码真值）

- `binding_t`（`src/include/ummu/host.h:31`）同时挂在 `interval->bindings`（按 `vbase` 升序）与 `host->rmap`（反向链）。`rmap` 节点保护于 `content_host_t::lock`（`host.lock`）。
- `ummu_bind` / `ummu_interval_split` 在调用方持 `process_vm_table::lock`（写）下修改 `iv->bindings` 与 `binding->owner_interval/vbase/bytes/host_off`；随后独立取 `host.lock` 推/r 摘 `rmap`（`ummu.cpp:1691-1755` / `1809-1921`）。
- `ummu_unbind_node`（`:1757`）：先 `iv->bindings.erase`（**不取 host.lock**），再 `host.lock` 内 `h->rmap.erase`，最后 `delete node`；`ummu_interval_unmap_range`（`:1058`）直接遍历 `iv->bindings`，**不持 vm.lock**；`do_munmap` 在放掉 vm 写锁后调用它（`src/user/usys_mm.cpp:762`）；`process_release_resources` 从表里 pop 后也在 vm 锁外做 `ummu_interval_unmap_range` + `ummu_interval_teardown`（`process_teardown.cpp:108-133`）。
- 旧 `ummu_host_unmap_range_filtered` 在 `host.lock` 下把 `binding × chunk` 几何拷进堆数组，锁外逐项 `disable_low_half_vm_interval` + `invalidate_low_half_range`，再回 `host.lock` 扣 `chunk.map_count`；**没有保留 AS/interval/binding 的生命周期，也没有版本复核**。
- `AddressSpace` 只有线程引用（`add_ref/put_ref/ref_count`，`AddresSpace.h:208-212`），`process_release_resources` 确认线程引用为 0 后 `purge_pcid_caches_before_destroy()` → `delete p->as`（`process_teardown.cpp:136-163`），随后 `delete p->vm`。**无 kswapd 可持有的回收引用**。
- TLB 失效约束（`TLB-shootdown-v4-IPI-RPC规范.md` §2 / `AddresSpace.cpp`）：
  `invalidate_low_half_range` 用两阶段 `AddressSpace::lock`（叶锁）→ `tlb_invalidate_prepare` → 出锁 `tlb_invalidate_execute`；等待段要求线程态 **IF=1**、**不持任何 IF=0 自旋锁**；`returnable_ipi_send`/`fly_ipi_send` 禁止在中断/#PF/panic 调用；大范围 >4096 页退化为整 PCID 失效；handler 叶子无锁、无分配、不等待。

### R1.2 选定的保活/版本协议

**总原则：不把 `binding_t*` / `ummu_interval_t*` 带出锁；快照值由 `vm.lock(read) + host.lock` 保护；对 AddressSpace / process_vm_table 加回收引用；对 chunk 先置 `kOnDma` latch；unmap 后要求 `map_count` 收敛到 0 且所有 TLB ACK 完成，才允许 swapout/drop 提交。**

#### (a) 引用对象与生命周期（零锁原子，新增字段）

1. **`AddressSpace` 增加回收引用**（与线程 `refcount` 分开，避免把 kswapd 计入线程数）：
   - `uint32_t reclaim_refs`（atomic）+ `bool reclaim_dying`（atomic，或单 bit 与 refs 打包）。
   - `bool as_try_get_reclaim(AddressSpace* as)`：CAS 检查 `!dying` 后 `reclaim_refs++`；`void as_put_reclaim(AddressSpace* as)`：原子 `--`。
   - `as_begin_destroy(AddressSpace* as)`：置 `dying=true`，此后新回收引用失败。
   - `process_release_resources` 在 step 0（摘登记树之后）置 `dying`；在 step 1 逐 interval 拆除之后、step 2 `purge/delete AS` 之前，线程态等待 `reclaim_refs == 0`（`kthread_yield()` 有界让出，不持任何锁）。因为现有顺序是先删 AS 再删 vm，**把 vm 的 delete 留到 AS 的 drain 之后且仍在 AS 引用存在期间不销毁 vm**，回收引用同时锚住 AS 与 vm。
2. **`process_vm_table` 与 `binding_t` 不可变回指**：
   - `binding_t` 增加 `process_vm_table* owner_vm`（在 bind/split 创建节点时填，之后不变；split 右节点继承同一个 `owner_slot`）与 `uint64_t bind_id`（全局单调 64 位，`vm.lock` 内分配，不复用；split 新建右节点取新 id、整体搬移节点保留/更新几何时递增一个版本也可）。
   - 这样 `host.lock` 内读 `binding.owner_vm` 不依赖 `owner_interval`（split 会改 `owner_interval`，不能在只持 host.lock 时读）。`owner_vm->address_space` 在进程创建后不再变。
   - 采集时在 `host.lock` 内观察到 `binding` 仍在 `rmap`，即可安全读取 `owner_vm` 并原子 `as_try_get_reclaim(vm->address_space)`：因为 teardown 只有在 `ummu_unbind_all` 从 `rmap` 摘掉该节点之后才会走到 AS/vm 销毁；若已置 `dying` 则 `as_try_get_reclaim` 直接失败并跳过。
3. **宿主/页保活**：
   - 回收路径先 `ummu_host_get(host)`（遵守 ANON/PRIVATE `refcount==0` 拒绝回升、INODE/BLOCK 0 为活态的口径）；结束 `ummu_host_put`。
   - 对目标 chunk 在 `host.lock` 内用 `chunk_dma_begin(c, resident, &gen)` 置 `kOnDma` + `pin_count++`（swapout 写方向）；latch 同时阻止 fault 重新装 PTE（fault 看到 busy 睡 `page_wait`，见 R2）并阻止 `release_chunk` 删除；`pure_mem/private/bdev` 的释放受宿主引用挡住，tmpfs 的 `erase_chunks_ge` 已有 `pin_count==0 && borrow_count==0` 守卫。**所有删除路径必须把 busy（`kOnDma`/`FAULTING`）视为不可删/延迟退休**（阶段 4 统一 `retire_chunk` 分派同步补）。
4. **chunk 身份复核**：unmap 前后都用 `page_index.find(chunk_off) == c` 复核；释放/截断路径若已摘走则放弃并回滚 latch。

#### (b) 零分配快照批次 API 草图

不新增堆容器；调用方提供固定栈数组，游标用单调 `bind_id`（不用裸指针，避免失效后比较/解引用）：

```cpp
// ummu/ummu.h（草图；错误统一负 errno，0 成功/返回条数）
struct ummu_rmap_snap {
    AddressSpace*    as        = nullptr;
    process_vm_table* vm       = nullptr;  // 已持有 AS 回收引用
    uint64_t         bind_id   = 0;        // 版本/身份复核键
    uint64_t         vbase     = 0;
    uint64_t         host_off  = 0;
    uint64_t         bytes     = 0;
    uint64_t         vpn       = 0;        // 与目标 chunk 子区间交集后的首 vpn
    uint64_t         ppn       = 0;        // RESIDENT real_address / BORROWED chunk_phys_base
    uint64_t         npages    = 0;        // 4K 页数
    pgaccess         prot{};               // interval 权限模板
    uint8_t          is_borrowed = 0;      // UMMU_UNMAP_BORROWED/OWNED/ALL 分类来源
};
// 返回 >=0 条数；*cursor 输入/输出为“上一批最后 bind_id”（首批传 0）；
// cap==0 或 host/out 空 -EINVAL；不分配任何堆内存。
int ummu_host_rmap_snapshot(content_host_t* host,
                            uint64_t chunk_off, uint64_t chunk_bytes,
                            ummu_unmap_chunk_filter_t filter,
                            uint64_t* cursor,
                            ummu_rmap_snap* out, uint32_t cap);
```

实现语义：
- 在 `host.lock` 内扫 `host->rmap`：只取 `bind_id > *cursor` 且 `binding->host == host` 的节点，按 `host_off` 与 `[chunk_off, chunk_off+chunk_bytes)` 求交；对每个交集页面用 `chunk_phys_base`/`real_address` 填 `ppn`（BORROWED 解源；源非 RESIDENT 返回 0 则跳过该项，绝不把源 `chunk*` 当 paddr）；同时读不可变 `owner_vm` 并 `as_try_get_reclaim`，成功才输出，失败则跳过；推进 `*cursor = binding->bind_id`。
- 为拿到稳定几何，实际快照在 **`vm->lock` 读锁 + `host->lock`** 下重做（锁序 `vm.lock > host.lock`）：先按 `(as, vm)` 批次取引用（host.lock 内，仅原子加），放 host 锁后对每个 distinct `vm` 取读锁、再取 host 锁采集属于该 vm 的项，放锁；或调用方传入已持 vm 读锁的路径。**禁止 `host.lock → vm.lock` 反向**。
- 调用方对每个 snap 项 `disable_low_half_vm_interval`（ppn 精确匹配保护：`disable` 在清 PTE 前逐页校验 `(pte_phyaddr == expected)`，不匹配返回 `-EIO` 且未清；`AddresSpace_lowhalf.cpp` 的 `pte_4kb` 循环先全量校验再清零）→ 释放 AS/vm 引用前按实际 `pte_cleared` 扣 `chunk.map_count`。
- **收敛循环（unmap-first 核心）**：
  1. `host.lock` 内确认资格并 `chunk_dma_begin(c, resident, &gen)`（若 chunk 已 `SWAPPED` 不走 swapout）。
  2. 反复调用 `ummu_host_rmap_snapshot` 批次 + 清 PTE（每个批次都持 AS/vm 回收引用；每页清后由 `invalidate_low_half_range` 本地刷新 + 定向 shootdown 等 ACK）直至快照返回 0。
  3. 回 `host.lock` 复核 `c` 仍在树且 `c->map_count == 0`；若 `>0` 继续 2（最多有限轮，超轮视为 busy 回滚）；然后才进入 `swapout_async/wait`（或 `writeback_drop` 的 sync/drop）。
  4. 每个 snap 处理结束 `as_put_reclaim`；AS/vm 引用在进入可睡眠 I/O 前释放，不跨块 I/O。
- 注意：重复遍历的零分配换用 `bind_id` 游标；若某 binding 在快照中被 split/重绑，旧 id 项失效；新节点 id 更大，下一轮自然捕到；`map_count==0` 复核兜底，不允许「有映射但换出」。

#### (c) 并发对象协议清单

| 并发操作 | 它持有的锁/生命周期 | 回收侧对策 |
|---|---|---|
| `munmap` / `mprotect` / `brk` split | `vm.lock(write)` 改表/链；`ummu_interval_unmap_range` 锁外清 PTE | 快照读锁与写锁互斥；释放后 split 只改变 binding 划分不创建新 PTE；chunk latch 阻止 fault 新建 PTE；`map_count==0` 复核 |
| `truncate` / `punch`（tmpfs） | `i_rwsem(write)` 由 VFS 调用方持；`i_size` 更新后 `ummu_host_unmap_range` 清 PTE/扣账，再 `erase/release` | 已 latch 的 chunk 被 `erase_chunks_ge` 跳过（`pin_count>0`）；truncate 与回收清同一 PTE 时按实际 `pte_cleared` 各自只扣一次；`zero_range`/读写遇 `kOnDma` 必须走 R2 等待，不能直接写帧；`swapout_wait` 复核 `find(chunk_off)==c` |
| `msync(MS_INVALIDATE)` | `do_msync` 只短持 `vm.lock(read)` 快照，随后取 bdev inode `i_rwsem(write)`，`vfs_host_msync_range` unmap → evict | 回收靠 chunk latch/pin 竞争：evict 见 `kOnDma`/pin 拒绝，回收侧也以 latch 为唯一入口；不持两把高锁；`disable` ppn 校验保证不误清新映射 |
| `private_file` 借用建立/失效 | `i_lock(source) > source.host.lock > private.host.lock`；`i_borrow_hold` 闸门 | 回收源页前持 `inode_borrow_gate`（只原子增 i_borrow_hold，不跨长锁），用 `vfs_private_invalidate_borrowed_range` 撤 alias；见 (d) |
| 进程 teardown / kill | `process_release_resources` 线程态；先摘登记树，pop interval，锁外 unmap/teardown，再删 AS/vm | 新 `reclaim_dying` + `reclaim_refs` drain；回收持有 host ref 使 host release 延后；teardown 摘 `rmap` 后回收不再拿到新快照；在飞快照仍握 AS 引用可安全调用 `disable`（幂等，已被 teardown 清的页 `pte_cleared=0`） |
| `route AS 释放` | `purge_pcid_caches_before_destroy` 在 refs==0 后执行 | drain 必须在 purge/delete 前；`as_try_get_reclaim` 在 dying 后失败；不存在向已释放 AS 发 IPI |

#### (d) BORROWED alias 在源页换出前的解除

- 当前代码已有的源失效路径：`inode_borrow_gate` 递增 `i_borrow_hold`（`tmpfs/pages.cpp:286`），`private_file_borrow_alias` 在 `i_lock` 内复核 `i_borrow_hold==0` 才建 alias（`private_file_borrow.cpp:57-65`）；`vfs_private_invalidate_borrowed_range` 对每个 private_file 调 `ummu_host_unmap_range_filtered(BORROWED)` 并 `private_file_drop_borrowed_range`（借 PTE 清完才 `borrow_count--` / `kDetached` 延迟退休）。
- 规定的源页 swapout 协议（`tmpfs`/任何被借用源 inode 的 `mem_wiring`）：
  1. 候选排序把 `c->borrow_count > 0` 的源页排最后（普通页/文件页优先），仍在 CLOCK 游标中可被扫描，但本轮先尝试其他页。
  2. 选中后：`inode_borrow_gate gate(src_ino)` 覆盖「撤 borrow → 源页 unmap-first → swapout commit」整窗（闸门只持短的 `i_lock` 增减 `i_borrow_hold`，不跨 I/O），阻止新 alias。
  3. 调 `vfs_private_invalidate_borrowed_range(src_ino, chunk_off, chunk_off+chunk_bytes)`：内部对每个 pf 的 `ummu_host_unmap_range_filtered(BORROWED)` 必须升级为 R1 的零分配快照保活路径（同 `ummu_host_rmap_snapshot` + 收敛循环），等全部 alias PTE/TLB ACK 后才删 alias；若因 `orphan_borrowed` 仍有 pin，`borrow_count` 暂未归零 → 本轮放弃/回滚，不进入源 swapout。
  4. 复核 `c->borrow_count == 0` 且源页自身 `map_count` 经 R1 unmap-first 归零（源 inode 的 tmpfs `MAP_SHARED` 等直接绑定也走源 host rmap 清掉），再置 latch/`swapout_async/wait`。
  5. 失败回滚：保持 RESIDENT；borrow 闸门释放后 alias 可重新建立（已丢 alias 的 private_file 下次读会重新 fallback/借用）。禁止仅换出仍被 alias 映射的源帧；BORROWED 别名记录本身永不出现在源树、自身永不 `kOnDma`。
- 注意：`ummu_host_unmap_range_filtered(BORROWED)` 的源 host 几何来自 private host 的 alias 记录，`chunk_phys_base` 解源 paddr；源页 `map_count` 不继承 alias PTE（alias 记自己 map_count），所以源页回收对 alias 走「撤 alias」而非源 host rmap 扣员。

### R1.4 阶段 6 落地回填（2026-12-22）

- `binding_t` 已落 `bind_id`（全局单调 64-bit，split 跨切点左半/新右节点/brk resize 递增）、
  不可变 `owner_vm`、`prot` 模板；`ummu_binding_resize` 为 brk 几何变更入口。
- 与 R1.2 草图差异：几何/bind_id 修改统一在 `vm.lock(write)` 下同时短持 `host.lock(irq-save)`
  原子更新，因此 rmap 快照/复核实际只需 `host.lock`（不再逐 vm 取 read 锁），与
  `LockDiscipline.md` 阶段6 行一致；AS 回收引用仍在 `host.lock` 内原子取得。
- `AddressSpace` 已落无锁原子 `reclaim_state`（bit63 dying + refs）与
  `as_try_get_reclaim/as_put_reclaim/as_begin_destroy/as_reclaim_refs/as_reclaim_dying`；
  `process_release_resources` 在第 0 步后置 dying，拆完 interval 后在 AS purge/delete 与
  vm delete 前无锁 drain refs==0。
- 零分配 `ummu_host_rmap_snapshot` 已落（`host.lock` 内 bind_id 升序 + AS 回收引用；
  dying 跳过；`BORROWED` 经 `chunk_phys_base` 解 ppn）；filtered/interval unmap、dirty/ad
  收割已切到 bind_id 游标 + AS 保活 + ACK 后版本复核。
- R1(d) 借用协议已落为「`i_borrow_hold` 闸门覆盖撤 alias 到拿源 `kOnDma` latch」：
  `reclaim_unborrow` 增 `out_dma_gen`，成功时源 chunk 已 latch；新 alias 路径复核源
  `!kOnDma`；orphan pin 未清时源页延迟不换出。
- R2 等待契约已补单 latch：`ummu_host_wait_page_ready` 在 `host.lock` 内单赢家取得
  SWAPPED latch，其余睡 `page_wait`（序数法谓词+入队同临界区）；失败/成功均 wake_all；
  latched 引擎入口不重复 begin。

### R1.3 建议新增/修订的锁序（详见文末汇总）

- 保持：`process_vm_table::lock > content_host_t::lock`、`i_rwsem > i_lock > source.host.lock > private.host.lock`、`AddressSpace::lock` 叶锁。
- 新增边/规则：
  - `process_vm_table::lock(read) > host.lock(irq-save)`（快照采集）；**禁止** `host.lock → process_vm_table::lock`。
  - `host.lock` 内只允许原子 `as_try_get_reclaim` / `host_ref`；不得在 `host.lock` 内拿 AS 锁、发 IPI、调 `vm.lock` 或睡眠。
  - AS 回收引用是原子计数不是锁；`process_release_resources` 先 `dying` 再 drain，drain 期间不持任何锁；`As.lock` 永远只由线程态在释放 host/vm 锁后获取。
  - 回收路径顺序固定：`host.lock（资格+latch+snapshot 取引用）→ 放 host → 逐 vm.lock(read) + host.lock 快照 → 放两锁 → 逐 AS.lock（清 PTE 发布）→ 出 AS 锁 → 本地/远端 shootdown 等 ACK → 回 host.lock 扣 map_count/复核 map_count==0 → 放锁 → swap/kblk I/O`。
  - `ummu_interval_unmap_range` / `ummu_interval_teardown` 在 teardown 线程锁外调用时，若要与回收并发，调用方必须先满足 R1 同样的 AS/vm 引用协议或保证无并发回收；阶段 6 统一走新入口。

---

## R2 — `page_wait` / `FAULTING` / `on_dma` 等待与状态分派

### R2.1 字段与锁名

`content_tree` 新增（publish 前初始化，生命周期随内联 tree）：

```cpp
struct content_tree {
    // ... 既有字段 ...
    uint8_t      reclaim_policy = 0;   // 0=未定；publish 前定值，之后只读
    uint64_t     page_seq = 0;         // 等待谓词代次；由 page_wait.lock 保护
    task_wait_queue page_wait;         // 每树一把等待队列；锁实体名 = page_wait.lock
    uint64_t     clock_cursor_off = 0; // R3：4K 对齐 host 偏移
};
```

- **锁名**：`content_tree::page_wait.lock` 就是 `task_wait_queue::lock` 的实体（`Scheduler/wait_queue.h`），沿用 `task_wait_queue::lock > task_lock > sched_lock`，**不进入 `host.lock` 的嵌套**（既不 `host.lock → page_wait.lock`，也不 `page_wait.lock → host.lock`）。
- **等待集合粒度**：per-`content_tree` 粗粒度（设计已定）；所有等待者共享 `page_seq` predicate；完成方 `wake_all`（`bq_pop_all` 锁内弹栈上 clamp ≤64，循环直到队列空；每批弹出后出锁 `bq_flush_pending`），不用 `wake_one`（不同 offset 的等待者不能只醒一个；单槽点唤醒留给别的原语）。
- **零分配**：`task_wait_queue` 节点内嵌在 `task::wait_node`；`blocked_tasks_clamps_t` 栈上；无 `new/delete`。

### R2.2 谓词 + 入队同一临界区（序数法）

不把 `host.lock` 与 `page_wait.lock` 嵌套；用 tree 级 `page_seq`（受 `page_wait.lock` 保护）把「状态变更」与「队列唤醒」原子化：

```cpp
// 等待者（线程态，可睡眠；调用方不得持 host.lock / 任何 IF=0 锁）
for (;;) {
    uint64_t snap;
    {
        spinlock_interrupt_about_guard g(tree->page_wait.lock);
        snap = tree->page_seq;
    }
    bool need_wait = false;
    {
        spinlock_interrupt_about_guard g(host->lock);
        // 查 off：RESIDENT 且 !kOnDma 且非 FAULTING -> pin++ 返回
        // SWAPPED 且 !kOnDma -> 可发起 swap-in（释放 host.lock 后）
        // 其余 busy/FAULTING/SWAPPED+on_dma -> need_wait = true
    }
    if (!need_wait) break/return;
    // block_if_equal 在 q->lock 内比较 page_seq == snap：
    //   != 则 return 0（没睡，循环重查）；== 则入队阻塞，wake 后 return 1（循环重查）
    if (block_if_equal(&tree->page_wait, &tree->page_seq, snap,
                       task::event_type_t::wait_other) == 0)
        continue;
}
```

- `block_if_equal` 的「读谓词 + 入队」在 `q->lock` 同一临界区（`kthread_core.cpp:92`），无超时兜底，正确性依赖所有**改变 chunk ready/busy 状态**的路径在 `page_wait.lock` 内 `++page_seq` 并 pop wake。
- 完成侧 helper（`ummu.cpp` / swap 引擎共用，**每次状态变更只 bump 一次 `page_seq`**，多批只为清空 >64 等待者）：
  ```cpp
  void content_page_wake_all(content_tree* t) {
      blocked_tasks_clamps_t batch;
      bool bumped = false;
      for (;;) {
          bool more;
          {
              spinlock_interrupt_about_guard g(t->page_wait.lock);
              if (!bumped) { ++t->page_seq; bumped = true; }
              bq_pop_all(&t->page_wait, &batch); // 每批最多 64；bq_pop_all 入口复位 batch_count
              more = !t->page_wait.inner.empty();
          }
          bq_flush_pending(&batch); // 锁外：task_lock > sched_lock，可 IRQ 调用
          if (!more) break;
      }
  }
  ```
- 失败路径也必须调用 `content_page_wake_all`：`swapin_async`/`swapout_async` 失败排干回滚后、`swapin_wait`/`swapout_wait` 失败、首次抓取失败移除 `FAULTING`、`release/teardown` 把 chunk 置 `kDetached`/移除前（等待者醒来会重新 `find(off)` 并走 miss/错误路径）。失败后 chunk 状态保持契约规定（SWAPPED 失败保持 SWAPPED；swapout 失败保持 RESIDENT；首抓失败无 chunk）。

### R2.3 首次抓取与 `FAULTING`

- **现状**：`pure_mem_chunk_load_or_found`（`ummu.cpp:359`）慢路径直接 FPA 分配/清零后 `new chunk{}` 插入，**不置 FAULTING**；`tmpfs_chunk_get`（`pages.cpp:154`）与 `vfs_inode_host_page_load_or_found`（`inode_host.cpp:92`）同样靠一次 host.lock 内插入竞争，非驻留直接 `-EFAULT/-EIO`。
- **目标协议**（所有会创建新页的宿主统一）：
  1. `host.lock`：`find(off)`。命中按状态分派（R2.4）；未命中则成为 fetcher：插入一个 `state=FAULTING` 的占位 `chunk`（`real_address=0`，`pin_count=1` 归 fetcher，`order` 按宿主：tmpfs/private/inode/bdev 恒 0；pure_mem 按 (2) 处理），并写 `page_seq` 后放锁。
  2. 锁外做慢路径（FPA exact 分配 / 清零 / `readpage_paddr` / `vfs_inode_read_kernel`），可睡眠、可失败。**纯匿名多页 chunk 的 order 处理**：先在 host.lock 内选择 `o = max_order..0` 中窗口内且 `pages.has_conflict(base, o)==false` 的最高档，把占位 chunk 以该 `base/order` 插入 `FAULTING`；FPA 失败回滚时在锁内摘掉占位、bump/wake 后降一档重试（或返回 `-ENOMEM` 给 fetcher，等待者自行重试接手）。成功则占位覆盖范围即最终块。
  3. 成功：`host.lock` 内复核占位仍是最初那个 `chunk*`（未被 release/punch 摘走；若有，先回滚帧并重新走分派）；填 `real_address`、state=`RESIDENT`、`kUptodate`（文件页）、`kAccessed=1`（首次访问已算访问）、保留 `pin_count=1` 交调用方；放锁后 `content_page_wake_all(tree)`。
  4. 失败：`host.lock` 内把占位从树中摘除/标记并 `delete`（不持有其它宿主锁）；放锁后 `content_page_wake_all`，返回负 errno（等待者醒来重新走 miss→可再次成为 fetcher 或得到错误）。
- `chunk_dma_begin/end` 用于 swap I/O 和文件回写/首抓读的 DMA 在途；**`FAULTING` 与 `kOnDma` 是两个正交 busy 表达**：`chunk_is_busy` 已定义为 `has_flag(kOnDma) || state()==faulting`（`chunk.h:172`）。`FAULTING` 占位自身可额外带 `kOnDma`（例如首抓是 kblk DMA 读），等待语义一致。
- 任何释放/截断/punch/teardown 遇 `FAULTING` 或 `kOnDma`：不得删除/释放帧；应等待（线程态可睡 `page_wait` 后再查）或跳过延迟到下一轮；`chunk_dma_end`/状态提交必须先完成。

### R2.4 各宿主访问路径状态分派表

图例：`R`=RESIDENT；`R+O`=RESIDENT 且 `kOnDma`；`S`=SWAPPED；`S+O`=SWAPPED 且 `kOnDma`；`F`=FAULTING；`B`=BORROWED；`M`=树中无记录（miss）；`W`=睡 `page_wait` 后重查；`SWIN`=经该宿主 page_state 调 `swapin_async/wait`；`SWOUT`=换出引擎；`DROP`=文件页丢弃/回写。

| 宿主 / 路径 | R | R+O | S | S+O | F | B | M |
|---|---|---|---|---|---|---|---|
| `pure_mem` `chunk_load_or_found`（`ummu.cpp:359`，order 3→0） | pin++ 返回 | `W`（换出/写回落地后重查） | `SWIN`（`user_anonymous`） | `W` | `W` | 不可出现（-EFAULT） | 占位 F→分配清零→R |
| tmpfs inode host `chunk_load_or_found` / `vfs_inode_host_page_load_or_found`（`inode_host.cpp:92`） | pin++ 返回 | `W` | `SWIN`（`user_file`） | `W` | `W` | 不可出现 | 优先 `page_miss_alloc`（tmpfs helper）；否则 F→分配+`readpage_paddr` |
| tmpfs `read` / `read_kernel` / `write` / `fallocate`（`pages.cpp:516/614/673/831`） | pin 后读/写，置 `kAccessed`（写另置 `kDirty` 按 policy 需要） | `W` 或通过 `chunk_load_or_found` 重查 | 读/写/预分配/零化前 `SWIN`（只换入已有逻辑页，不占新逻辑容量；洞仍不分配） | `W` | `W` | 不可出现 | read 洞填 0；write/fallocate F→分配清零；`zero_range` 遇 F/O 等待后再零化（不得直接写帧） |
| tmpfs truncate/punch/release（`pages.cpp:750/486/899`） | 释放帧/计费；`borrow_count>0||pin>0` 跳过 | 跳过/等待后再删 | `SWAPPED` → 还槽（R4/释放分派），不 free paddr；`pin>0` 先跳过 | `W`（线程态等落地或延迟退休） | 等待/跳过，不删 | `BORROWED` 走私有协议（不是源树） | 无 |
| `private_file` `load`/`load_ro`/`cow_break`（`private_file_load.cpp:15` / `private_file_cow.cpp:345`） | 命中/复制/CoW 正常；置 `kAccessed`（写 owned 置 `kDirty` if needed） | `W`（owned/alias busy） | 私有 owned 可 `SWIN`（`user_anonymous`）；alias 不存在（源问题见 §R2.5） | `W` | `W` | 解 `chunk_borrow_source`：源须 RESIDENT order0；写 fault 走 `chunk_cow_break` 复制/替换 alias；读故障按 R1 冲突重试 | 占位 F→私有帧分配/源播种→R |
| `inode_host`（`CONTENT_INODE` RavenFS / `CONTENT_BLOCK` bdev）（`inode_host.cpp:261` / `bdev_host.cpp:115`） | pin++ 返回；bdev `read/write` 置 `kDirty/kAccessed` | `W`（文件回写落地后重查；或不与回收并发时等） | 不应出现（`writeback_drop` 不换出；防御 `-EFAULT`） | `W` 后重查 | `W` | 不应出现 | 占位 F→`page_miss_alloc`/`readpage_paddr`→R |
| bdev `sync` / `evict` / `mem_wiring`（`writeback.cpp` `bdev_host.cpp:180/218`） | clean drop / dirty sync 后 drop；先 R1 unmap-first | 跳过（busy） | 不适用 | 不适用 | 跳过/等 | 跳过（`evict` 拒 -EFAULT） | 幂等 |
| `release`（`pure_mem_release` / `private_file_release` / `inode_host_release`） | 释放帧 + delete（锁外）；`map_count` 应为 0（R1） | 等 `kOnDma` 结束/延迟 | 还槽 + delete（阶段 4 统一分派） | 等落地/延迟 | 等/延迟 | `retire_borrowed`/orphan 既有协议 | 无 |

**TODO(H-6) 替换清单（按现有源码位置）**：
- `src/ummu/ummu.cpp::pure_mem_chunk_load_or_found`：替换 `saw_nonresident` → `-EFAULT` 分支为 SWAPPED→SWIN、busy→page_wait W；慢路径置 FAULTING/占位与唤醒；成功后置 `kAccessed`。
- `src/vfs/inode_host.cpp::vfs_inode_host_page_load_or_found` 与 `inode_host_chunk_load_or_found`：替换 `TODO(H-6)`；对 `CONTENT_INODE`+`swapout` 支持 SWIN/W；`CONTENT_BLOCK`/`writeback_drop` 只 wait on busy/FAULTING；`inode_host_chunk_lookup_resident` 保持只接受 RESIDENT 且非 busy（可加 busy 拒绝）。
- `src/fs/tmpfs/pages.cpp`：`find_pin_locked` / `tmpfs_chunk_get` / `zero_range` / `release_chunk` / `tmpfs_pages_read` / `tmpfs_read_kernel` / `tmpfs_pages_write` / `tmpfs_truncate` / `tmpfs_fallocate` / `punch_hole` 全部按表补 SWIN/W/状态释放；`page_miss_alloc` 走 FAULTING 占位。
- `src/vfs/private_file_load.cpp`、`private_file_cow.cpp`、`private_file_borrow.cpp`、`private_file.cpp`：`classify_pf_hit`/`pf_cow_fast_hit`/`pf_cow_acquire_alias`/`pf_cow_pin_source` 对 R+O/F/S 分支改等待/换入；`private_file_release` 的 `plain_now` 补 SWAPPED 还槽与 busy 等待；`borrow_map_commit` 与 `kOnDma` 不变量保持。
- `src/vfs/writeback.cpp::vfs_host_writeback_range`/`vfs_host_evict_chunk`/`vfs_host_msync_range`：`sync`/`W` 与 `page_wait` 协作；`kOnDma` 已迁移；evict 遇 busy 不删。
- `src/fs/bdev/bdev_host.cpp`：read/write 经 `chunk_load_or_found` 已能等待/FAULTING；`bdev_host_sync` 保持 sync 协议；`bdev_inode_free_pages` 对 busy chunk 需延迟（阶段 4 统一释放分派）。
- `src/ummu/ummu.cpp::ummu_faultin_page`：写 fault 清理旧 alias 后按 R2 等待重查；`private_write && !had_old_alias` 的 TLB 失效保持。
- `src/ummu/ummu.cpp::ummu_proxy_sweep_holes` / `retire_chunk`：按 state 统一分派（busy 等/跳过，SWAPPED 还槽），不得把槽编码当 paddr。

### R2.5 `private_file` 源页 SWAPPED 时的只读借用策略

- 现状：`private_file_load_impl`（`private_file_load.cpp:80-95`）仅在 `allow_borrow` 且整页落在 `file_bytes` 时调 `private_file_borrow_alias`；该函数（`private_file_borrow.cpp:40-109`）只在 `i_lock(source)` 内查源 `RESIDENT && real_address != 0 && order==0` 才 `borrow_count++` 建 alias；否则返回 `nullptr`，加载路径回退到锁外 FPA 分配私有页 + `vfs_inode_read_kernel(source_inode, ...)` 播种（`:97-129`）。代码注释明确「绝不为了借用分配/回填源 inode 页」（`:82`）。
- **结论（0.2.3 口径）**：**源页为 SWAPPED / SWAPPED+on_dma / FAULTING 时不建立/不促进 `BORROWED` alias，直接回退私有播种 `vfs_inode_read_kernel`**；`read_kernel` 的新契约（`vfs_types.h:112-121` 已有「已 SWAPPED 只换入已有页」）负责在源 inode 层对已换出的**已有逻辑页**做被动 `SWIN`（不占新逻辑容量、洞仍读 0、不分配新源页），再拷贝到私有帧。理由：
  1. 保持 S3a「只读借用只借现成 resident 源页」的既有不变量与 `i_borrow_hold` 闸门语义；
  2. 避免源 inode 换入与 private_file 借用之间新增跨宿主递归/等待链（借用路径已在 fault 上下文中，再触发源 SWIN 会把源宿主 `page_wait`/swap I/O 嵌入借用提交路径）；
  3. `read_kernel` 本身已被设计为可睡眠的通用源读入口（`inode_ops::read_kernel`），换入既有源页是它的职责；源页换入后成为 resident，后续读可正常走借用（若满足整页条件）。
- 若设计方更希望「先促源换入再借用」：应作为独立策略在 `private_file_borrow_alias` 外先调用源 host 的 `chunk_load_or_found`（不持锁）并释放 pin 后重试借用；不得在 `i_lock(source)`/`host.lock` 内做换入。当前推荐先按回退播种口径实现（测试 L1 覆盖：源 SWAPPED → 私有页建立且不出现 BORROWED，源 `read_kernel` 收到 SWIN 调用）。

---

## R3 — CLOCK 游标与 A/D 收割 API

### R3.1 游标字段与 XArray 语义

- `page_index_t` 后端是 `Ktemplats::XArray<chunk>`，键 = 页号（`off>>12`），多页 entry 覆盖 `[key, key+2^order)`，`for_each_range(start, len)` 交出 entry 起始字节偏移（`page_index.h:91-101`）。XArray 遍历期间**不得 insert/erase**（`xarray.h` 头注），所有树操作由 `host.lock` 串行。
- 建议 `content_tree` 新增 **`uint64_t clock_cursor_off`（4K 对齐 host 字节偏移，0 表示从头）**；在 `host.lock` 内由公共 CLOCK helper 读写，不另设锁（`host.lock` 已保护）。可选保留 `uint32_t clock_round`/`bool` 用于空转判定，但不是必须：每轮扫描返回 `scanned_chunks/reclaimed_pages` 给外部决定跳树。
- **前进语义**（并发 erase/insert 下）：
  - helper 从 `tree->clock_cursor_off` 开始调用 `pages.for_each_range(cursor, UINT64_MAX - cursor)`（XArray 用饱和 end；实际范围亦可截到宿主窗口/最大页号）。
  - 对每个访问到的 chunk：先检查 `c_hi = c_lo + (4096<<order) <= cursor` 的旧覆盖项直接跳过；一轮处理至多 `batch_chunks` 个；无论跳过/选中/跳过 busy，游标都推进到 `max(cursor, c_hi)`（**绝不停在同一 entry 造成死循环**）；若本批在游标后无更多 entry，置 `clock_cursor_off = 0` 回到头（下一轮）。
  - **并发 erase**：回调外不存 `chunk*`/节点指针（批量内只在 `host.lock` 临界区取判定/复制必要字段或做 latch；latch 必须在锁内完成）；已被 erase 的 key 自然不再出现，游标处出现洞时 `for_each_range` 从下一 entry 开始不阻塞。
  - **并发 insert**：新 entry 若插在 `cursor` 之后本轮会看到；若插在 `cursor` 之前则等下一次 wrap 才见（可接受的 CLOCK 近似；新 fault/换入页本身置 `kAccessed=1` 取得一次二次机会，不需要立即被扫描）。
  - **多页 chunk 对齐**：游标推进按 `2^order*4096`；若起始 cursor 落在多页 chunk 内部，回调命中该 entry 一次后推进到其末尾，下一批不会再命中。
  - 游标只在 `mem_wiring`/CLOCK helper 内修改；teardown/release 不改；树 publish 前初始化为 0。

### R3.2 `kAccessed` 写者与清位点（现状 + 目标）

现状（全仓 grep 确认）：
- 写者仅 `src/fs/bdev/bdev_host.cpp`：
  - `bdev_host_note_writable_map`（`:175`）
  - `bdev_read`（`:344`）
  - `bdev_write`（`:389`）
- 清位点：当前**没有**（CLOCK 尚未实现）；`chunk.h` 只有 helper `add_flag/clear_flag/set_flag`。

目标清单：
- **写者**（统一用短 `host.lock` 内置位；不得在锁外改 `raw_meta`）：
  1. 所有 `chunk_load_or_found` 命中 RESIDENT 且 `!kOnDma` 的返回路径（pure/tmpfs/inode/private/bdev）置 `kAccessed`；
  2. `ummu_faultin_page` 成功映射/`ummu_chunk_map` 成功映射新 PTE 的 chunk（或由 `note_writable_map` 与映射提交统一置位）；BORROWED alias 记 alias 自身或按其源 chunk 语义由 R3.3 处理；
  3. tmpfs 读写/read_kernel、private CoW/load、bdev 读写（已有）等实际访问帧的路径；
  4. swapin 成功提交（`swapin_wait`）置 `kAccessed=1`（刚换入算近期访问）；
  5. `ummu_harvest_pte_ad` 收割到 PTE.A=1 时置 `kAccessed=1`（合并硬件权威）。
- **清位点**（唯一）：公共 CLOCK helper 扫描到某 chunk 且 `kAccessed==1` 时，在 `host.lock` 内清 `kAccessed` 并跳过本轮回收（二次机会）；`kAccessed==0` 的候选才进入资格过滤/unmap-first/回收。未映射页只有软件位（fault/读写置位）；映射页先 R3.3 收割 PTE.A 再判 `kAccessed`。
- 注意：`kAccessed` 不自动清在释放/换出；换出后重建 RESIDENT 时由 swapin 置位；`chunk` 删除不涉及计数（R5 只统计 Cached/Dirty/Writeback）。

### R3.3 `scan_clear_pte_ad` / `ummu_harvest_pte_ad` 签名与语义

#### AddressSpace 层（`AddresSpace.h` 新增；复用 `scan_clear_pte_dirty` 的边界/两阶段框架）

```cpp
// 每页 A/D 结果位，out_bits[i]:
inline constexpr uint8_t PTE_AD_ACCESSED = 1u << 0;
inline constexpr uint8_t PTE_AD_DIRTY    = 1u << 1;

// 扫描 [vpn, vpn+npages) 中 present 4K leaf PTE，清除 A 和/或 D 位，
// 记录被清位的 vpn 与位掩码。cap 满停在“下一条有 A 或 D 的 PTE”之前
// （不清它，cursor 指向它），保证下一批不漏。范围/错误口径同
// scan_clear_pte_dirty：只接受 4 级页表、低半用户区；未映射跳过；
// 命中 1G/2M 大页返回 -EOPNOTSUPP（不静默拆，已清部分仍记录/失效）；
// 清位用原子 CAS/lock cmpxchg 循环，遇硬件同时置位则合并进结果不丢；
// 出 AS 写锁后对已清位的连续 vpn 区间调用 invalidate_low_half_range
// （本地刷新 + 定向 shootdown 等全部 ACK）；调用方线程态 IF=1、不得持
// 任何 IF=0 自旋锁（含 host.lock）。
int AddressSpace::scan_clear_pte_ad(uint64_t vpn, uint64_t npages,
                                    uint64_t* out_vpns, uint8_t* out_bits,
                                    uint32_t cap, uint64_t* cursor,
                                    uint32_t* out_count);
```

语义要点：
- **范围**：vpn/npages 为 4K 页号/页数；`*cursor` 输入起始 vpn（clamp 到 `[vpn, vpn+npages]`），输出下一次起点；`out_count` 实际记录条数；`out_vpns` 升序。
- **大页失败**：沿用 `scan_clear_pte_dirty` 的 `-EOPNOTSUPP`；已清部分仍写 `out_vpns/out_bits` 并做 TLB 失效。注意设计 `swap_design_draft.md` §8.3 写「沿用 `-EIO`」与现有 AS 契约冲突——建议 AS 层保持 `-EOPNOTSUPP`，UMMU 层按「首错归并」策略返回 `-EIO`（见下）。
- **TLB**：清 A/D 后不失效 TLB 会让缓存的 A/D 位继续被硬件使用（A 清不掉、D 不再上报），因此每个已清位的连续 vpn 段都要 `invalidate_low_half_range` 并等 ACK；失败保留已清位视为部分生效并返回首错。
- **原子性**：当前 `scan_clear_pte_dirty` 是 `PHYACC_READU64` + 直接 `PHYACC_WRITEU64`；硬件 CPU 可在写回前并发置 A/D，存在丢位窗口。新 `scan_clear_pte_ad` 必须在 AS 写锁内用 `__atomic_compare_exchange_n`/`lock cmpxchg` 对 raw 字做循环：清除目标位时若发现 raw 变了（硬件置了新位），重读并合并，最终写出 `raw & ~clear_mask`，确保不吞掉并发新置位（`out_bits` 合并）。
- 现有 `scan_clear_pte_dirty` 保留，可由 `scan_clear_pte_ad` 内部带 mask 复用实现（或改造为 wrapper，行为/签名不变）。

#### UMMU 层（`ummu/ummu.h` 新增；零分配）

```cpp
struct ummu_pte_ad_stat {
    uint64_t scanned_pages = 0;   // 扫过的 present 4K PTE 页数
    uint64_t accessed_pages = 0;  // 收割到 A=1 的页数（含已合并但重复置位）
    uint64_t dirty_pages = 0;     // 收割到 D=1 的页数
    uint64_t updated_chunks = 0;  // 回写 kAccessed/kDirty 的 chunk 次数
};

// 对 host 偏移区间 [off_lo, off_hi)：
//  1) 零分配快照 host.rmap 中与区间相交的 binding（固定栈 batch + bind_id 游标，
//     取代 ummu_mark_dirty_from_ptes 的 new[]；不持 host.lock 调 AS）；
//  2) 释放 host.lock 后逐 binding 调 AddressSpace::scan_clear_pte_ad
//     （固定栈 vpn/bits batch=32；cursor 续扫；单 binding 大页/TLB 错误记录首错并停止该 binding）；
//  3) 对每个被清位的 vpn 换算 host 偏移 = binding.host_off + ((vpn<<12)-binding.vbase)，
//     回 host.lock 找覆盖该页的 chunk（RESIDENT 置 kAccessed/kDirty；BORROWED 按源 chunk
//     协议处理，见下）；
//  4) 返回 0 或首错：-EINVAL 参数；大页/AS 错误归并 -EIO（已收割位保留，部分完成）；
//     -EIO TLB 失效失败。不分配任何堆内存（无 -ENOMEM 路径）。
// 调用方：线程态 IF=1，不持 host.lock/i_lock/vm.lock/AS 锁；可在 kswapd/mem_wiring 调。
int ummu_harvest_pte_ad(content_host_t* host, uint64_t off_lo, uint64_t off_hi,
                        ummu_pte_ad_stat* stat = nullptr);

// 兼容路径：现有 ummu_mark_dirty_from_ptes 可保留签名，内部复用
// ummu_harvest_pte_ad 的 D-only 模式（或调用新 helper 时忽略 A）以同时消掉其堆分配；
// 调用方/契约不变（-EIO 部分完成）。
```

零分配实现约束：
- `ummu_harvest_pte_ad` 内**不得**出现 `new[]`/`operator new`/容器分配；使用固定栈数组（如 `binding_snap snaps[16]`、`uint64_t vpns[32]`、`uint8_t bits[32]`）与 `bind_id` 游标分批；rmap 变化（munmap/split）由 `vm.lock`/`host.lock` 快照与 R1 引用协议保护，不能保留 `binding_t*` 出锁。
- `BORROWED` 别名映射的 A/D 属于**源 chunk**：收割到 alias PTE 时不能只改 alias 自己；需解析 `chunk_borrow_source`，在符合既有锁序 `source.host.lock > private.host.lock` 下复核 alias 仍在树且指向同一源 chunk，再置源 chunk 的 `kAccessed/kDirty`（源 `borrow_count>0` 保活源记录；若 alias 已被并发摘除则忽略该事件）。若实现复杂，0.2.3 可在 alias 上同步保留摘要并由源回收前强制收割 alias rmap；但建议按上述源回写，避免 CLOCK 只看源树漏掉只读别名的访问。
- 测试点（L1 假 AS）：fake AddressSpace 记录 vpn/bits/TLB 失效范围与顺序；零分配可统计 `operator new`（宿主测试桩）；大页返回 `-EOPNOTSUPP`/包装 `-EIO` 且已清位保留；cap 边界不重复不漏；并发 insert/erase 游标不回头；harvest 后 `kAccessed/kDirty` 合并与 CLOCK 清位闭环。

### R3.4 使用时机（与设计一致）

1. CLOCK 选 victim 前对树区间/候选 chunk 收割 A（可同时收 D，`swapout` 不用 D 但无害；`writeback_drop` 判 clean 前必须 D）：清 PTE.A+D 并 TLB 失效，合并摘要；然后 CLOCK 消费 `kAccessed`。
2. `writeback_drop` drop 判定前收割 D；`sync` 成功后再次收割 D 才允许 drop（期间新写只落 PTE.D 的假阴性必须抓回），失败保留 `kDirty` 不丢帧。
3. `swapout` 仅需 unmap-first 保证写盘一致；D 不决定是否换出；A 供 CLOCK。
4. 未映射页（无 PTE）没有硬件 A/D，靠软件 `kAccessed`（访问路径置位）与 `kDirty`（写路径置位）。

---

## R4 — 水位 / FPA 压力闭环

### R4.1 现状与缺口

- `FreePagesAllocator::alloc/free/free_range`（`FreePagesAllocator.cpp:360/572/659`）已完成物理分配/归还与 `page_frame_state_mgr` 账本同步；`get_free_bytes()`（`:830`）是**无锁**遍历所有 BCB `free_bytes()`（`FreePagesAllocator_BCB.cpp:508` 由 `free_count[order]` 求和），头注明言「只在静默时有意义，多核瞬时值无意义」。无原子 `free_pages`、无水位、无唤醒。
- `get_total_budget_bytes()`（`Init` 累计 `g_all_avaliable_mem_accumulate`）可用作总预算；`statistics_arr` 是每 CPU alloc/free/fail 统计，不是水位真值。
- `kemalloc::sweeper` 的 `event_t`/`notify_pressure`（`src/memory/kemalloc/sweeper.cpp`）是内核堆（slab/extent）的，**不是** FPA 物理页水位，不复用。
- `boot.cfg` 去中心化：消费点调用 `boot_cfg_view()` + `knob_int(cfg, key, lo, hi, &v)`，缺失/非法返回 false，默认就地保留（参考 `kshell_view.cpp:71-93::read_knob` 的「出现但非法时打 WARNING」）；无集中 schema 需要改。

### R4.2 `free_pages` 原子口径（4K 页）

建议在 `FreePagesAllocator` 新增：

```cpp
// 当前空闲物理页数（4K 页；原子，供水位与 meminfo 同源）
static uint64_t get_free_pages();
static uint64_t get_total_pages(); // = get_total_budget_bytes() >> 12
```

- 内部 `uint64_t g_free_pages`（`__atomic_load/add/sub`，单位 4K 页）。
- **初始化**：`Init()` 完成 BCB 构造、`early_alloc_close()` 后，令 `g_free_pages = get_free_bytes() >> 12`（此时 boot 单线程、与 BCB 叶子位图/账本一致）。`g_total_pages = g_all_avaliable_mem_accumulate >> 12`。
- **更新点（必须与 BCB 实际占用/归还页数一致，而不是仅请求 size）**：
  - `alloc` 成功（`attempt_one_bcb` 返回 0 处）：`exact_alloc` 占 `(size+4095)>>12` 页；非 exact（buddy）按 `1ull << need_order` 页占整块（`size_to_order` 向上取整到 2 的幂）；成功后 `__atomic_sub_fetch` 相应页数。
  - `free` 成功（`free_exact_pages` 或 `free_buddy_way` 返回 0 后）：对应 +`exact ? (size+4095)>>12 : (1ull<<size_to_order(size))` 页；失败不修改计数。
  - `free_range` 成功：+`size>>12`（任意对齐区间，boot 期单线程）。
  - 失败/回滚不修改；`Init` 之前不要调用 `get_free_pages`（返回 0 或按契约启动未就绪）。
- 对账测试：宿主/内核测试跑混合 exact/buddy alloc/free 后断言 `get_free_pages()*4096 == get_free_bytes()`（近似值在静默时精确一致）；`meminfo` 的 free/used 与水位使用同一 `g_free_pages`（`get_free_bytes()` 可改成返回 `g_free_pages << 12`，`meminfo -v` 的逐 BCB `free_bytes()` 仅作诊断）。

### R4.3 水位配置表（去中心化 `knob_*`）

在 kswapd 初始化（boot 一次，线程/调度器就绪后、FPA `Init` 之后）读取；**不写机器事实**，机器 profile 可覆盖：

| 键 | 类型/范围 | 缺省（编译期消费点） | 非法/缺失回退 |
|---|---|---|---|
| `vm.watermark.low_pct` | int，1..99，占总可用物理页 `get_total_pages()` 的百分比 | 10（建议值；设计文档未给数字，见 Open items） | `knob_int` false → 用默认；若键存在但非法，按 `read_knob` 模式可打 WARNING（只一次，boot 期） |
| `vm.watermark.high_pct` | int，1..99 | 20（建议值） | 同上 |
| （约束） | 必须 `low_pct < high_pct`；若配置违反则两者都回退默认（避免 low≥high 造成抖动/不唤醒） | — | — |

- 配置消费点本地计算：`low_pages = max(1, total_pages * low_pct / 100)`, `high_pages = max(low_pages+1, total_pages * high_pct / 100)`，存全局 `vm_watermark`（`uint64_t low_pages/high_pages`，只读）。若设计方要求固定页数或不同百分比，仅改两个键语义与公式，机制不变；键名/默认值列入 Open items 请设计方确认。

### R4.4 FPA 低水位唤醒协议（不在 ISR 睡眠、不持 BCB 锁）

- 全局压力等待点：

```cpp
struct vm_pressure_wait {
    task_wait_queue q;          // 锁实体 q.lock = task_wait_queue::lock
    uint64_t        seq = 0;    // protected by q.lock；谓词代次
    uint64_t        low_pages, high_pages;
};
```

- `fpa_pressure_notify_if_low()`：
  - 在 `alloc` 成功更新 `g_free_pages` **之后**、且已离开 `bcb.lock` 临界区调用（禁止 `bcb.lock → q.lock/task_lock` 嵌套；也禁止持有 `host.lock` 调 FPA alloc，这是既有锁纪律）。
  - 语法上不睡眠、不分配、不 `enable_interrupt_guard`：`spinlock_interrupt_about_guard g(q.lock)`（先关中断）内读 `__atomic_load_n(&g_free_pages)`；若 `free <= low_pages`：`++seq; bq_pop_all(&q,&clamp)`（最多 64）；出锁 `bq_flush_pending(&clamp)`（其内部 `task_lock` 用 irq-save guard，现有 IRQ 唤醒路径已验证可调用；只做指针搬运、可发送 resched IPI，**不睡眠**）；若队列 >64 循环弹出/flush，但只在首次 bump `seq`。若 `bq_flush_pending` 需要多批，全部在 `q.lock` 外。
  - 即使在本核 IRQ/IF=0 上下文调用（若有 alloc 调用点落在 IF=0），上述路径全用 irq-save 自旋锁、无睡眠、无等待，安全；**但 FPA alloc 本身应只在允许的线程/fault 上下文调用**，不在 raw fault body（宪法 §3.4.1 条件 5）。
  - 唤醒合并/防丢：`notify` 每次 alloc 后若 `free<=low` 都 bump `seq`（可加 atomic `wake_coalesce` 优化但不改变语义）；kswapd 的等待检查在 `q.lock` 内读 `seq` 与 `free_pages`（见状态机），因此不存在「检查完 free>low → notify 先于入队执行 → 睡死」窗口：notify 若看到 `free<=low` 会在 q.lock 内 `++seq`，kswapd 的 `block_if_equal` 看到 `seq != snap` 返回 0 重查；若 kswapd 已入队则被 pop 唤醒。
- `g_free_pages` 是**唯一的 free 水位真值**；`meminfo`/未来 `/proc/meminfo` 与 kswapd 同源。`high` 停止由 kswapd 循环读取同一 `g_free_pages` 判断，不需要 free 增大的唤醒（free 增加只可能更快达到 high）。

### R4.5 `alloc` 失败策略与不递归/不在 IF=0 睡

- **0.2.3 明确：`FreePagesAllocator::alloc` 不做同步回收、不睡眠等待 kswapd、不内部重试简并**。原因：
  1. `alloc` 可在 `#PF priv shadow`（IF=1 可睡眠但回收需要 TLB shootdown/kblk 阻塞，不应嵌在单页 #PF 内做整树回收）、syscall/内核上下文、以及可能持短锁的调用点（例如内存元数据/堆分配）；若在 IF=0 自旋锁内同步等待会违反锁纪律/死锁；
  2. 回收路径自身可能触发 FPA free（释放帧）但不触发 alloc；若 `alloc` 失败再递归调用回收、回收里又 alloc 会自噬；设计硬约束「回收路径禁止堆分配」和「不在 IF=0 睡着」；
  3. 低水位由 `g_free_pages` 越过 `low` 的异步 kswapd 事件处理；`alloc` 失败返回标准负 errno（`-ENOMEM` 真不足、`-EBUSY` BCB 锁竞争可重试、`-ERANGE/-EINVAL` 参数），由上层按各自契约处理：`#PF priv shadow` 将 `-ENOMEM` 正常上报后果由 fault 路径决定（0.2.3 保持现有 kill/错误路径，不新增 OOM-killer）；SHADOW syscall 返回 `-ENOMEM`；`-EBUSY` 调用方可有限重试。
  4. 唯一「分配驱动的压力」副作用 = `alloc` 成功后 `fpa_pressure_notify_if_low()`（无锁内睡眠/分配）。不在 `free` 通知（free 增加不会触发低水位；`kswapd` 自己在每批后重采 `g_free_pages` 判 high 停止）。不在 `#PF` 里调 `invalidate_low_half_range`/shootdown（TLB v4 R1 禁止）。
- `#PF`/SHADOW 边界：`#PF` raw body 只做现场保存/切 priv shadow，禁止分配/回收；priv shadow 与 SHADOW syscall 是线程态 IF=1，可做被动的 `chunk_load_or_found`/swap-in（引擎 `swap*_async/wait` 允许阻塞），但不主动发起回收扫树。

### R4.6 kswapd 等待状态机（单线程，零分配，不递归）

- **创建**：`kthread_ymir` NORMAL 路径，FPA Init/调度器就绪后（可在 `bdev_create_dev_nodes` 之后、`spawn_kshell_frontend` 前，或紧随油工）以 `creat_kthread` 创建 `name="kswapd"`, `affinity=0`, `launch_pid=0`；不新增 kthread ABI 调用号，等待用现有 `task_wait_queue`/`block_if_equal`（`kthread_core.cpp` 调用号 7）。不阻塞 boot。
- **状态机**（线程态 IF=1；所有共享只读 `low/high`；`g_free_pages` 原子）：

```text
WAIT_LOW:
  loop:
    { q.lock: snap = pressure.seq; free = atomic_load(g_free_pages);
      if (free <= low_pages) break; }
    block_if_equal(&pressure.q, &pressure.seq, snap, wait_other)
    // 返回 0 = seq 变了但未睡（重查）；1 = 被唤醒（重查）
  -> SHRINK
SHRINK:
  remaining target loop:
    free = atomic_load(g_free_pages)
    if (free >= high_pages) -> WAIT_LOW
    target = high_pages - free
    // 一次收缩轮：按优先级轮转树：writeback_drop clean -> writeback_drop dirty -> swapout；
    // 每树 budget = min(remaining, kBatchPages)（KISS 名额，见下），不持 host.lock 跨 mem_wiring。
    // 每轮回采 g_free_pages；empty-progress 树按 scanned/reclaimed 跳树并推进游标；
    // 每处理一棵/一批、或 need_resched 时 kthread_yield()（不让出太久，也不睡眠兜底）。
    if (本轮回转且无任何树可回收/全部空转) :
         // 无产出：若 free <= low 仍成立，进入 SHRINK_WAIT 用同一 q.seq 等下一次压力事件；
         // 不忙等、不 timeout 轮询。下一次 alloc 使 free 更低/==low 会 bump seq 唤醒。
         -> WAIT_LOW（若 seq 自进入后变过，则 block_if_equal 会立即返回/重查）
```

- 简化稳定实现：`SHRINK` 每轮重采 `g_free_pages`；`target = high - free` 按 4K 页；`budget_pages = min(target_remaining, batch_pages)`（batch 常量如 32/64 页，属实现层可调，见执行计划 §2.2）；轮转树使用全局存活链分桶快照（逐桶持 `g_tree_registry[b].lock` 取 `content_tree*` 快照，放桶锁后再取 host 引用/调 `mem_wiring`；`g_tree_registry[b].lock` 为叶锁，不持全部桶、不持桶锁调宿主/睡眠；ANON/PRIVATE host refcount 0 拒绝回升需按 `ummu_host_get` 规则跳过，INODE/BLOCK 0 为活态可 `ummu_host_get` 保活）。每轮结束若 `scanned_chunks` 大而 `reclaimed_pages==0` 跳过该树并推进游标（R3）；`target<=0` 立即停。
- **零分配/不递归**：
  - kswapd 自身不调用 `operator new`/`new[]`/`kmalloc`；宿主遍历用固定栈 batch（如 16/32 项），CLOCK/AD 收割用 R3 固定栈 batch，swap 用 `swap_io_pool` 预分配槽；`swap_bio` 由上层固定/栈持有（实现时注意 `swap_bio` 本体不进池，kswapd 在栈上小批或静态数组，尺寸有界）。
  - 不调用 FPA `alloc`（只通过回收释放帧）；`mem_wiring` 内 `FPA::free` 不再触发低水位 notify（free 不唤醒），因此不会形成 kswapd→free→wake→递归。
  - `mem_wiring` 内不持 `host.lock` 睡眠/做 I/O；swapout 的 `kblk::bio` 在 R6 预分段后单片内联零分配；`mem_wiring` 失败/无槽返回部分结果不 panic。

---

### R4.7 阶段 7 落地回填（2026-12-22）

- 已落 `FreePagesAllocator::get_free_pages()/get_total_pages()/get_free_bytes()`
  （4K 页原子计数，alloc/free/free_range 成功路径维护；Init 末尾以 BCB 实测基线），
  水位/压力等待模块 `src/memory/vm_pressure.*`（boot.cfg 键 `vm.watermark.low_pct`
  / `high_pct`，缺省 10/20，约束 low<high 否则回退）。
- 唤醒：FPA alloc 成功释放 `bcb.lock` 后调 `vm_pressure_notify_if_low()`，仅
  free<=low 在 `vm_pressure_state::q.lock`（= task_wait_queue::lock）内 bump seq +
  pop_all、出锁 `bq_flush_pending`（IF=0/IRQ 安全）；kswapd 在 `q.lock` 内读
  free+seq 后 `block_if_equal`，无丢唤醒。free 不通知；high 由 kswapd 每批重采。
- kswapd `src/ummu/kswapd.cpp` + 树快照 `ummu_tree_registry_scan`：逐桶持锁 +
  桶锁内仅 `host_ref` 短取引用（`g_tree_registry[b].lock > host.lock` 唯一短嵌套
  边，已登记 LockDiscipline）；`host.dying` 在 `vfs_inode_try_destroy` 的
  `i_lock > host.lock` 内置位，拒绝 0→1 回升。预算 `target=max(0,high-free)`、
  `budget=min(target,32)` 全局缺口上限、每宿主重采、空转树（scanned>=8 &
  reclaimed==0）本轮跳过、到 high 停、每宿主 `kthread_yield`、无产出等 seq 变化。
- 偏差/选型：kswapd 惰性启动（kshell `swapon` 成功或 `kswapd start`），默认无
  swap boot 不建线程；增加 `vm_pressure_test_set_watermarks` 作为运行期阶段 7
  低压力测试的水位覆盖钩子（不写 boot.cfg）。

## R5 — 统一计数器口径

### R5.1 单一真相模块

建议新增 `src/include/memory/vm_stat.h` + `src/memory/vm_stat.cpp`（归 `memory_module`），只做**全局事件计数与只读快照**；不自己扫树、不造第二套页表账本。对外：

```cpp
struct vm_stat_snapshot {
    uint64_t mem_total_bytes, mem_free_bytes, mem_available_bytes; // available 暂同 free（无 reclaimable 估算）
    uint64_t swap_total_bytes, swap_free_bytes, swap_cached_bytes;
    uint64_t cached_bytes, dirty_bytes, writeback_bytes;
    uint64_t pswpin_pages, pswpout_pages, kswapd_steal_pages; // 4K 页累计
};
void vm_stat_snapshot_read(vm_stat_snapshot* out);
```

- 计数内部用 `uint64_t` 原子（`__atomic_fetch_add/sub`），写入点在持有相应子系统锁（`host.lock` / `swap_storage_t::lock` / `g_swap_table_lock`）的同一临界区完成；**同一字段只有一个写入口 helper**，消费侧只读快照。
- `mem_free_bytes` / `mem_total_bytes` 直接取 R4 的 `FreePagesAllocator::get_free_pages()*4096` / `get_total_budget_bytes()`（水位与 meminfo 同源，不在 vm_stat 另存一份 free）。
- `SwapTotal/SwapFree` 可维护在 vm_stat 原子并在 storage 构造/分配/归还/销毁点同步更新（并用宿主测试与 storage 字段对账）；或查询时在 `global_swap_storages_lock` 下快照 active storage 的 `pages_count_/free_slots_`（`storage->lock` 不嵌套 global？两者皆 leaf，规则要求不嵌套；可用全局原子，避免嵌套）。建议**全局原子 + 每 storage 字段双向对账**：`SwapTotal`/`SwapFree` 的更新点在 storage 的生命周期/槽分配/归还 commit 处，测试断言等于各 storage 字段之和。

### R5.2 精确定义表与更新点

> 单位：所有页计数按 **4K 页**折算（多页 chunk 计 `1<<order` 页）；字节对外 = 页数 × 4096。swap 页不进页缓存（Cached 不含 SWAPPED chunk）。

| 计数器 | 精确口径 | 更新点（事件） |
|---|---|---|
| `SwapTotal` | 所有 active `swap_storage_t` 的**可分配槽**总容量：`Σ (pages_count_ - 1) * 4096`（不含逻辑槽 0 保留头；与 `free_slots_` 初始值同口径） | `swapon` 成功登记后 `+= (pages_count_-1)` 页；`swapoff` Phase6 摘 `global_swap_storages[area]` 时 `-=` 同值（仅身份匹配时；失败/回滚不变）；`swapon` 失败无变化 |
| `SwapFree` | 所有 active storage 当前未分配（`free_slots_`）的 4K 槽数 ×4096 | 与 `free_slots_` 同点更新（唯一口径：storage 字段）：`alloc_slot` 成功预留槽后 `-=` 页数（若实现把 `free_slots_` 更新延后到 `swapout_wait` 提交，则此处同步延后，二选一以 `free_slots_` 为准）；`swapout_async` 失败回滚/`swapout_wait` 失败还槽 `+=`；`swapin_wait` 成功还槽 `+=`；SWAPPED chunk teardown/release 还槽 `+=`；`swapoff` Phase5 每个成功提交项 `free_slot` 时 `+= 2^order`（与 `free_slots_` 同 `storage.lock` 临界区），Phase6 摘表时 `-= free_slots_`（此时余值=可分配总槽，净使该 storage 贡献归零）；storage swapon/swaponoff 初始/注销按总量加减。验收断言等于 `Σ free_slots_*4096` |
| `SwapCached` | 同时驻留 RAM 且仍占 swap 槽的页数；本设计「换入即还槽」（`swapin_wait` 成功同刻 `state=RESIDENT` 并 `free_slot`），磁盘副本作废，因此**恒为 0**；保留字段/输出以对齐 Linux `/proc/meminfo` 键，文档注明差异 | 无（保持 0）；若未来改延迟还槽，在「换入完成且槽未还」窗口加减，届时同步改本表 |
| `Cached` | 文件页缓存驻留 4K 页：`CONTENT_INODE`（tmpfs、RavenFS）与 `CONTENT_BLOCK`（bdev）树中 `state==RESIDENT && real_address!=0` 的 chunk 按 `2^order` 页计；不含 `BORROWED` alias、`SWAPPED`、pure_mem/private_file（私有写段不计入 Cached，与 pure anon 分开） | chunk 插入 INODE/BLOCK 树且 RESIDENT → `+= pages`；swapout 提交转 SWAPPED 成功（保留记录但移出内存）→ `-= pages`；swapin 提交转 RESIDENT → `+= pages`；drop/erase/release 删除 RESIDENT chunk → `-= pages`；rename/truncate 逻辑页不变不额外改（以树中状态为准）。所有点在同一 `host.lock` 临界区内更新 |
| `Dirty` | 当前 `RESIDENT` 且带 `kDirty` 摘要标志的 4K 页（跨所有内容树；当前实现只有 bdev 写/可写映射标脏；swapout 页不靠 D 决定换出） | 用统一 helper `vm_stat_note_dirty_change(c, old_dirty, new_dirty)` 在 `host.lock` 内所有 `kDirty` 置/清位点调用：`kDirty 0→1` `+= pages`，`1→0` `-= pages`；chunk 从树摘除/回收且带 `kDirty` 时 `-= pages`；`swapout_wait` 提交 SWAPPED 时若仍 `kDirty` 清位并扣（SWAPPED 无 page cache dirty 意义）；`sync` 清 `kDirty` 扣、I/O 期间新置位加；失败恢复 `kDirty` 加回。禁止直接 `add_flag/clear_flag(kDirty)` 绕过 helper（复用 `chunk.h` 封装或 grep 审计报告） |
| `Writeback` | 当前 `state==RESIDENT && kOnDma` 的出站 DMA 4K 页（文件 `sync` 写回与 `swapout_async` 的 resident 写盘）；`SWAPPED+on_dma` 是换入读、不计入 Writeback（其槽仍占，计在 SwapFree 已扣） | 在 `chunk_dma_begin(c, resident, &gen)` 成功（内部置 `kOnDma` + `pin++`）→ `+= pages`；`chunk_dma_end(c, gen)` 成功且该次是出站（调用方按 begin 时状态/方向传 helper）→ `-= pages`；失败回滚同样在 end/rollback 扣；`chunk_dma_begin(swapped)` 不加；确保 `Writeback` 与 `kOnDma` 的 RESIDENT 集合一致（验收对账） |
| `pswpin` | 累计成功换入的 4K 页数（global；active storage 的 `swap_in_pages_` 之和 <= 全局累计） | `swapin_wait` 全部 bio 成功、提交 chunk 为 RESIDENT 且归还槽时 `+= 1<<order`；失败/回滚/重复 wait 不加；**`swapoff` 批量换入按页累计**：Phase5 全部 I/O 成功后逐项 deferred commit 时 `swap_in_pages_ += 2^order` 且 `vm_stat_pswpin_add(2^order)`（与 `swapin_wait` 同口径；失败/回滚零改动） |
| `pswpout` | 累计成功换出的 4K 页数 | `swapout_wait` 全部 bio 成功、提交 chunk 为 SWAPPED 时 `+= 1<<order`；失败/async 回滚不加；`swapoff` 等不增加 |
| `kswapd_steal` | kswapd/`mem_wiring` 实际从内存回收成功的 4K 页数（含 `writeback_drop` 的 clean/dirty drop 与 `swapout` 成功；不含 munmap/truncate/teardown 普通释放，不含失败/跳过，不含 kswapd 自身元数据） | 公共 `mem_wiring` 单页动作成功后（chunk 成功 drop/erase 或 swapout_wait 成功提交）`+= 1<<order`；外部调用者若未来有 direct reclaim？0.2.3 无 direct reclaim（只有 kswapd），统一从 `mem_wiring` 成功出口计数即可；空转/skip 不加 |

补充：
- `SwapFree` 的「slot 分配扣点」在 `swapout_async` 成功 `alloc_slot` 后即扣（设计 `free_slots_` 在 async 预留中）；失败/回滚 `swapout_async` 排干路径还槽加回；`swapout_wait` 失败还槽加回；`swapin_wait` 成功还槽加回；`release` SWAPPED chunk 还槽加回；`in_storage_chunks_` 不进对外计数器（`swapstat` 可单独显示）。
- `in_storage_chunks_` 与 `swap_in/out_pages_` 留在 `swap_storage_t` 供内部/对账，`vm_stat` 全局累计与 storage 对账（测试断言）。

### R5.3 kshell 输出契约

- **`meminfo` 兼容**：保持现有三段 `=== FPA ===` / `=== HEAP (kpoolmemmgr) ===` / `=== MMU (kernel virtual space) ===` 的顺序、键名/行格式不变（脚本/audit 以既有行解析）；`-v` 明细保留。**追加** `=== VM ===` 段，稳定 `key=value` 行（值均为 4K 页，除 `*_bytes` 若需；建议仅页数避免二义，0.2.7 `/proc` 再换算 kB）：
  ```
  === VM ===
  MemTotal_pages=<n>
  MemFree_pages=<n>          (取自 FPA 原子 free_pages，与水位同源)
  SwapTotal_pages=<n>
  SwapFree_pages=<n>
  SwapCached_pages=0
  Cached_pages=<n>
  Dirty_pages=<n>
  Writeback_pages=<n>
  ```
  `meminfo` 仍 SAFE、不 reset。
- **新增 `vmstat` kshell 命令**（SAFE，只读；可后续加 `reset` 但验收不依赖）：打印全局累计事件，稳定 `key=<4K pages>` 行：
  ```
  pswpin=<n>
  pswpout=<n>
  kswapd_steal=<n>
  ```
  可选附 `pgfault` 等将来扩展，不与验收冲突。0.2.3 必须新增（验收要求「`vmstat` 有 `pswpin/pswpout`」，执行计划 §10.9/§13）。
- **新增 `swapstat` kshell 命令**（SAFE，只读；阶段 4 最小观测）：若 active storage 存在，逐 area 打印：
  `area_id=<n> active=1 total_slots=<n> free_slots=<n> swapped_chunks=<n> swap_in_pages=<n> swap_out_pages=<n>`；无 area 打印 `active=0`。数据直接读 storage 字段（`global_swap_storages_lock` 快照指针后 storage `lock` 读，或 vm_stat/字段对账）；供 swapon/换出测试与 `swapstat` 对账。`bdevstat` 现有键全部保持。
- 唯一数据源：`meminfo` VM 段、`vmstat`、`swapstat`、未来 `/proc/meminfo`/`/proc/vmstat` 全部只读 `vm_stat_snapshot_read` / storage 字段，不允许各命令自己扫树现算不同口径。
- `content_tree.nr_chunks`：**不维护重复计数**。XArray 已有 `impl_.nr_entries_`，`page_index_t::nr_entries()` 暴露 O(1) chunk 条数；需要「chunk 数」统计时用 `tree.pages.nr_entries()`，需要「4K 页数」统计用 `vm_stat` 的 resident/cached 计数或在 chunk 插入/删除点累加 `1<<order`；`content_tree.nr_chunks` 字段建议阶段 2 删除或明确注释废弃，禁止再由各路径手工维护。

---

### R5.4 阶段 7 落地回填（2026-12-22）

- 已落 `src/include/memory/vm_stat.h` + `src/memory/vm_stat.cpp`（`Mem_module`）：
  全局原子计数与 `vm_stat_snapshot_read`；`mem_total/mem_free` 直接取
  `FreePagesAllocator::get_total_pages()/get_free_pages()`（与水位同源）。
- 更新点接线：FPA alloc/free 成功路径（原子 free_pages）；`swap.cpp`
  `swapon/swapoff/alloc_slot/free_slot/swapout_wait/swapin_wait`（SwapTotal/
  SwapFree/pswpin/pswpout，`SwapFree` 与 `free_slots_` 同临界区）；`chunk.h`
  `chunk_dma_begin/end`（RESIDENT 出站 Writeback）；`chunk_account.h` 集中
  `Cached/Dirty`（`note_inserted/note_removed/set_dirty/before_swapout_commit/
  after_swapin_commit`，所有 kDirty 置/清点已切 helper）；`ummu.cpp`
  `mem_wiring` 成功出口（`kswapd_steal`）。
- kshell：`meminfo` 追加 `=== VM ===` 段（原三段顺序/键名不变），新增 `vmstat`
  （pswpin/pswpout/kswapd_steal）与 `swapcheck`（storage BCB 位图/free_slots/
  in_storage_chunks_/inflight/io_pool + vm_stat 对账，失败 `-EIO`）；
  `swapstat` 兼容既有输出。
- 偏差（阶段 7 当时）：`swapoff` 仅允许空 storage；0.2.3 swapoff 切片已扩为全量排干
  （见下方 R7.6 与 `swap_engine.md` §6）：Phase5 逐项提交按页累计 `swap_in_pages_` 与
  `vm_stat.pswpin`（`+= 2^order`，失败回滚零变化），`SwapTotal` 在 Phase6 摘表减、
  `SwapFree` 随 Phase5 `free_slot` 增并在 Phase6 减剩余（净归零）；`swap_storage_t`
  随成功 swapoff 被回调 `delete` 后其对象内累计归零，因此 `swapcheck` 对 pswpin/pswpout
  仍以「全局累计 >= active storage 之和」核对，SwapTotal/SwapFree 精确相等。
  本切片不做 TRIM/discard，保留 Linux swap 头与槽 0 8B 引擎头。测试结果由测试组/PM 回填。

## R6 — kblk 零分配与 bio 分段验证

### R6.1 代码真值

- `kblk::bio`（`src/include/block_device.hpp:216-267`）：只有一个内联 `piece single_`；`pieces_`/`owns_pieces_` 仅在分片时指向 `new piece[n]`；`bio` 不可拷贝、生命周期不复用（`swap_io_pool` 用 placement new）。
- `gendisk::split(bio&)`（`kblk_gendisk_split.cpp:21-82`）：
  - `flush` 恒 1 片（count=0）；`count==0` 0 片；
  - `lbs = limits.logical_block_size`；`max_blocks = max_hw_bytes / lbs`（`max_hw_bytes < lbs` → `unsupported`）；
  - 若 `dma_alignment > lbs`：`align_blocks = dma_alignment / lbs`；`rounded = (max_blocks / align_blocks) * align_blocks`；`rounded > 0` 则 `max_blocks = rounded`（退化配置 `max_hw_bytes < dma_alignment` 取不到整倍放弃取整）；
  - `n64 = ceil(count_ / max_blocks)`；`n==1` 走 `single_` 零分配；`n>1` → `new piece[n]`（`no_resource` 时一片未投）。
- NVMe `max_hw_bytes`（`NVMe_init_and_shutdown.cpp:354-367, 485-497`）：`max_hw = min(max_transfer_bytes, 65536*ss)`；`max_transfer_bytes`：MDTS==0 → 2 MiB；否则 `(1<<mdts) * (1<<(12+mps_min))`（mdts≥32 截 1<<32）。因此 NVMe 非零 MDTS 最小可到 8 KiB（MPSMIN=4K、MDTS=1），MPSMIN=512 时可 1 KiB；`bdev` LBS 白名单 512/1024/2048/4096 且 `4096 % lbs ==0`（`bdev.h:29`）。
- `block_kshell_commands.cpp` / bdev `disk_read_page` 等当前用 `whole.read/write` 同步糖；swap 引擎将用 `swap_io_pool` 内的 `kblk::bio`。

### R6.2 零分配内联前提结论

**结论：`kblk::bio` 未分片内联（零分配）并非对所有 4K/`2^order` 请求无条件成立；不能只凭「4K/32K 页」假设。**

- 单片内联的精确条件：某次 `swap` 段构造的 `kblk::bio` 的 `count` 满足
  `count <= effective_max_blocks = max_blocks_after_alignment_rounding`，等价于该 bio 覆盖字节数 `<= effective_max_hw_bytes = effective_max_blocks * lbs`（且 `max_hw_bytes >= lbs`）。NVMe 典型 MDTS ≥1/MPSMIN=4K 时 `max_hw_bytes >= 8KiB`：
  - **order=0（4K）**：`count=4096/lbs ≤ 8 (lbs=512)`，`effective_max_blocks` 至少 `8K/512=16`（对齐取整后对 4K 对齐仍 ≥8）→ **通常单片**；但 kblk 契约本身允许奇形设备（如 max_hw=2048、lbs=512）或更小 MDTS/MPSMIN → 仍可能分片，不能当通用不变量。
  - **order=3（32K，pure_mem 默认 `g_anon_max_order=3`）**：在 `max_hw_bytes=8K` 的 NVMe 配置下 `count=64 (lbs=512) > max_blocks=16` → `n=4` → `gendisk::split` **调用 `new piece[4]`**，违反「回收路径零分配」。
- 现有 `swap_bio.bio_count` 语义（`swap.hpp:158`）只写「跨 interval 分段时 >1」；若不把硬件分段计入，`*_async` 交给 `kblk` 的某条 bio 仍会触发 `new piece[]`。因此必须二选一：
  1. **推荐**：引擎预分段到硬件上限，`bio_count` 同时计入「interval 边界分段 + 单 interval 内 `max_hw` 分段」；
  2. 或 `swapon` 限制可换出的最大 chunk order（如按各 interval 设备 `effective_max_hw_bytes` 取最小，允许 `order_max = floor_log2(min_max_hw/4096)`），并对超过的 chunk 拒绝换出/保持 RESIDENT——这会让 pure_mem order3 在低 MDTS 盘上不可换出，且失去聚合优势；不推荐作默认，除非设计方明确选择。

### R6.3 `bio_count` / `io_pool` / `max_hw_bytes` 落地规则（推荐方案 1）

1. **swapon 校验/记录设备窗口上限**（与 `gendisk::split` 同公式，不能另写一套）：
   - 每个 interval 的 `blk->disk()->get_limits()`：`lbs != 0`、`lbs` 合法且 `4096 % lbs ==0`、`max_hw_bytes >= lbs`、窗口已绑定且区间在窗口内/LBS 对齐/不越界（同 `swap.hpp` swapon 契约；不满足返回 `-EINVAL`，设备无数据能力可 `-EINVAL`/`-EOPNOTSUPP`，实现时统一契约）。
   - 保存 `max_blocks_eff = split 公式的 max_blocks`（含 dma_alignment 取整）与 `max_bytes_eff = max_blocks_eff*lbs`；`max_blocks_eff` 必须 >0。
2. **`swap*_async` 构造 bio 时拆分**：
   - 逻辑槽域 `[base_slot, base_slot + 2^order)` 先按 `swap_interval_index` 映射拆成 interval 段（每段按 `resolve_interval` 得 `(blk, start_lba, max_lba)`，`pages*4096/lbs` 块数）。
   - 每个 interval 段再按该 interval 的 `max_blocks_eff * lbs` 切成若干硬件段（每段 `count_lbas <= max_blocks_eff`，且首 LBA 与 `max_bytes_eff` 对齐/至少 `dma_alignment` 对齐；`pbuf.pbase = chunk_paddr + 段字节偏移`，偏移是 `max_bytes_eff` 的整数倍，故 DMA 对齐保持；`pbuf.size` 给实际段字节数或整块字节数 ≥ `count*lbs`）。
   - `swap_bio.bio_count` = interval 段数 + 硬件段数的总 `kblk::bio` 数；每个 `bios[i]` 是一条**保证 `count <= max_blocks_eff`** 的 bio，因此 `gendisk::split` 必走 `n==1` 内联 `single_`，**不触发堆分配**。
   - `bio_count` 计算必须无堆分配、固定循环（最多 interval_count × max segments；可给请求设合理上限，超过 `bio_pool_size` 返回 `-ENOMEM`）。
3. **`io_pool` 连续槽 sizing**：
   - 一个在途 `swap_bio` 占用连续 `bio_count` 个 `kblk::bio` 槽；`bio_pool_size` 默认 256（`swap.hpp:210`），池耗尽/无连续段 `-EBUSY`、`bio_count > bio_pool_size` 返回 `-ENOMEM`（既有契约，维持）。
   - `swapon` 必须能估算/校验最坏单请求槽数：最坏跨段数 = `Σ_intervals ceil(interval_pages_for_max_order / pages_per_bio)`（按 `max order` 默认 3，多页 chunk 跨 interval 时可能更多；可保守按每个 interval 独立最坏相加，或限制单个多页 chunk 只能落入一个 interval 的可用布局；推荐按最坏相加校验）。
   - 若 `bio_pool_size < worst_case_bio_count(order_max)`：应增大池或把 `order_max` 限制到可支持范围；不要运行期分配 piece 数组。若默认 256 在 max order 3、4K 页/8K `max_bytes_eff` 下需要 4 槽/请求（仍容纳 64 并发请求）；若多个 interval/更低 MDTS 可能翻倍，`swapon` 在验证时用 `bio_pool_size` 校验，不满足则失败回滚（或调用方传更大 `bio_pool_size`）。
   - `swap_io_pool` 仍只存 `kblk::bio` 原始存储 + `bio_ptrs_pool` + bitmap；`swap_bio` 外部持有；`*_async` fail-fast 不临时分配；`*_wait` 先 wait 再析构归还槽。
4. **不需要 `new piece` 的验证测试**：L1 宿主 fake disk 设 `max_hw_bytes=8KiB`/`dma_alignment=4KiB`，构造 order3 请求，统计 `operator new` 为 0（池/bio 构造期间除外），检查生成 `bio_count` 段数与数据对拍；`kblk` 侧补测试确认单片不留 `pieces_`。若设备 `max_hw_bytes` 极小（<4K）swapon 直接拒绝或需要 4K 页分片由引擎同样处理；明确记录边界。

---

## R7 — `swapon` 入口与窗口最小契约

### R7.1 VFS `inode_ops::swapon` 与 FS 防呆归属

- 在 `struct inode_ops`（`src/include/vfs/vfs_types.h:72`）**末尾追加**（保持既有初始化兼容）：
  ```cpp
  /* 启用该 inode 背衬的 swap 窗口（0.2.3 仅块设备/特殊 inode）。
   * 调用方：VFS 路径解析后，线程态 IF=1，不持任何 VFS/自旋锁（回调可睡眠/做 kblk I/O）；
   * ino 带有效 VFS 引用；返回 0 成功，负 errno（-EINVAL/-ENODEV/-EOPNOTSUPP/-EBUSY/-ENOMEM/-EIO）。
   * nullptr = 该文件系统不支持 swapon（VFS 翻 -EOPNOTSUPP）。 */
  int (*swapon)(inode_t* ino, uint64_t flags);
  /* 0.2.3 swapoff 切片末尾追加（紧接 swapon，保持 designated initializer 兼容）：
   * 停用该 inode 背衬的 swap 窗口（全量排干换入 + 还槽 + 注销 claim）。
   * 线程态 IF=1，不持 VFS/自旋锁；flags 预留必须为 0（否则 -EINVAL）；
   * 成功 0；负 errno：-EINVAL 未启用/参数非法、-ENOMEM 预分配不足无状态改动、
   * -EBUSY 在途/并发/重试耗尽、-EIO I/O 失败已整体回滚；nullptr = 不支持（VFS 翻
   * -EOPNOTSUPP；tmpfs REG 与 swapfile over RavenFS 留 0.2.6）。 */
  int (*swapoff)(inode_t* ino, uint64_t flags);
  ```
  `flags` 预留（0；未定义位 `-EINVAL`）。同步新增 `vfs_swapoff(view, path, flags)`（声明与
  inline 重载在 `open.h`，实现紧邻 `vfs_swapon`）：`s_vfs_lock(shared)` 内 walk + 取
  `i_rdev`/REG inode 引用，锁外对 `S_IFBLK` 经 `bdev_lookup_inode(i_rdev)` 取共享 bdev inode
  调 `i_op->swapoff`，对 `S_IFREG` 直调（tmpfs nullptr → `-EOPNOTSUPP`），其他类型
  `-EOPNOTSUPP`；路径不存在 `-ENOENT`、未登记 rdev `-ENODEV`、flags≠0 `-EINVAL`。
- **路径入口**：新增 VFS 辅助 `vfs_swapon(vfs_view_t* view, const char* path, uint64_t flags)`（以及 `vfs_swapon` 内部用现有 namei/path 解析得到 dentry/inode，持有 inode 引用，不持 `i_rwsem` 调回调）。对解析结果为：
  - `S_IFBLK` 节点（如 `/dev/nvmexnyp3`，tmpfs mknod 节点本身 `i_op` 是 `tmpfs_inode_ops`，**不能直接调节点的 `i_op->swapon`**）：按现有 `open.cpp:189` 同路径，用节点 `i_rdev` → `bdev_lookup_inode(rdev)` 取共享 bdev inode（`bdev_inode_ops()`），再调该 inode 的 `i_op->swapon`；回调通过 `bdev_i(ino)->entry` 拿 `bdev_entry_t`/窗口。若未登记 rdev → `-ENODEV`。
  - `S_IFREG`：直接调该 inode `i_op->swapon`；0.2.3 tmpfs 未实现（nullptr → `-EOPNOTSUPP`；swapfile over RavenFS 留 0.2.6）。
  - 其他类型 → `-EINVAL/-EOPNOTSUPP`。
- **FS 防呆 owner**：**bdev inode 的 `swapon` 回调**（VFS/inode 回调层，不归 `swap_storage_t::swapon` 引擎）：
  1. 取 `bdev_entry_t* e = bdev_i(ino)->entry`；校验 `e->disk != nullptr`、`e->whole.bound()`、`e->lbs` 合法、`e->capacity_bytes` 足够且 `e->capacity_bytes >= 2*4096` 等；
  2. 通过 `e->whole` 读窗口首 **4096 字节**（pbuf 用 FPA 临时一页 `kernel_pinned`，`PHYACC_VA` 访问，读后释放；类似 `block_kshell_commands.cpp:306-381` 的 `blk swap`；注意此临时页分配在 swapon 管理员线程态，非回收路径，失败返回 `-ENOMEM`）；
  3. 校验 Linux swap 头：`buf[4086..4095] == "SWAPSPACE2"` 且 `le32(buf+1024) == 1`（与现有 `blk_swap` 完全同口径；可选 `last_page` 不超过窗口可覆盖页数）；不匹配返回 `-EINVAL` 并打日志。**白名单严格检查**即拒绝 RavenFS v2.0 / ext / ntfs / btrfs / 裸垃圾（现有 `blk swap` 只读校验可复用到公共 helper，避免两份解析漂移）；
  4. 构造 `Ktemplats::list_doubly<swap_interval_t>`（本跳单段即可）：`swap_interval_t{ blk=&e->whole, pages_count = capacity_bytes / 4096（整除/向下取整并校验尾部），in_blk_base_lba = 0（窗口内相对 LBA；e->whole.start_lba() 由 block_device 在 submit 时自动平移） }`；若 `pages_count <= 1` 拒绝（需要至少槽 0 头 + 1 可用槽）。调用 `swap_storage_t::swapon(intervals, bio_pool_size)`（或由回调从 vm 模块取默认/可配置池大小；0.2.3 默认 256）；
  5. 成功返回 0；失败释放链表/临时资源并返回引擎负 errno（`-EINVAL/-ENOMEM/-EEXIST/-EIO`）。引擎不解析 FS，不读分区表/GPT，只消费解析好的 interval。
- 注意：`bdev_entry_t` 现在是 `bdev_registry.cpp` 堆对象，`swap_interval_t.blk` 长期借用 `&e->whole`；`bdev_unregister` 需把「该窗口被 swap claim」加入 busy 判据（见 R7.3 区间登记；0.2.3 swapoff 切片已在 `g_bdev_table_lock` 内检查 `entry->swap_storage != nullptr || swapoff_busy` 并保留 `window_overlaps` 双保险，见 R7.6）；把这一生命周期缺口登记到 Lock/实现约束。

### R7.2 `/dev` 节点如何取得 `kblk::block_device` 窗口

现有链路（代码真值）：
- `bdev_devnodes.cpp::setup_one_disk`：`bdev_register(disk, base_name,...)` 为整盘建 `bdev_entry_t`，`entry->whole` 由 `disk->open_window(e->whole, 0, disk->capacity_lbas(), e->name)` 填充（`bdev_registry.cpp:336`）；随后 `bdev_register_window(disk, span.start_lba, span.nr_lbas, part_name,...)` 为每个 GPT 分区建独立 entry/窗口；两者都 `vfs_mknod(view, "/dev/...", S_IFBLK|0660, rdev)`。
- `/dev` 节点 inode 只存 `i_rdev`；`bdev_open_node` 按 `i_rdev` `bdev_lookup_inode` → 共享 bdev inode（`bdev_inode_t::entry`）。
- 因此 swapon 回调拿窗口的唯一正确方式：`bdev inode -> bdev_i(ino)->entry->whole`（已绑定窗口，含 `start_lba/nr_lbas/name` 稳定存储；`swap_interval_t.blk` 指向它；窗口内 `in_blk_base_lba` 从 0 计）。不直接拿 `gendisk::whole()` 临时值（临时对象生命周期不够），也不从 `/dev` tmpfs 节点裸操作。

### R7.3 gendisk 区间登记树：登记项、时机、锁

- **目的**：同一 `gendisk` 坐标（LBA 单位 = `limits.logical_block_size`）下，禁止 swap 窗口与 bdev 页缓存 / RavenFS 区域/另一 swap 窗口重叠（设计 §11.7；`swap_engine.md` §8.8 方向）。
- **结构**（零分配，侵入红黑树，节点嵌在登记项；只查重叠，**不合并区间**）：
  ```cpp
  enum class gendisk_window_kind : uint8_t { bdev_cache=0, ravenfs=1, swap=2 };
  struct gendisk_window_reg {
      Ktemplats::RBIntrusiveNode node{}; // 标准布局节点；见 RBTreeIntrusive 用法
      uint64_t start_lba = 0;
      uint64_t nr_lbas   = 0;
      gendisk_window_kind kind = gendisk_window_kind::swap;
      void* owner = nullptr;             // bdev_entry_t*/swap_interval_index*/ravenfs mount
  };
  // gendisk 增加：RBTreeIntrusive<gendisk_window_reg,...> windows; spinlock_cpp_t window_lock;
  ```
  - 排序键 `start_lba`（重叠不允许存在，因此键唯一）；重叠查询按前驱/后继（或维护子树 max_end，实现细节）。
  - `insert_exclusive(reg)`：锁内查相交（`[start, start+nr)` 半开区间，LBA 加法溢出拒绝）；有交集返回 `-EBUSY`（若精确同 `(start,nr)` 可按既有 bdev 口径 `-EEXIST`；建议统一：重复窗口 `-EEXIST`，其它重叠 `-EBUSY`）；成功插入返回 0。`remove(reg)` 锁内摘除（幂等/必须已插入）。
  - 节点存放：swap 登记项嵌入 `swap_storage_t` 的 `swap_interval_index`（每 interval 一项，随 swapon 分配的元数据数组存活到 swapoff/析构），或嵌入 storage 自带的固定数组；RavenFS/bdev claim 项嵌各自对象；均不额外堆分配。
- **登记时机**：
  - swap：`swapon` 将每个 interval 换算到 gendisk 坐标 `[blk->start_lba()+in_blk_base_lba, + pages_count*4096/lbs)`；在 `swap_storage_t::swapon` 资源/校验准备完成后、最终激活/登记全局表前，统一对涉及的 disk 查重并插入；若后续任一步失败，摘除已插项并回滚；`swapoff`/失败路径摘除。多 interval/多 gendisk 时按确定性顺序（如按 gendisk 指针/名称排序）加锁，或 0.2.3 限制单 storage 单 gendisk 典型路径避免 ABBA；失败原子回滚到注册前。
  - RavenFS/bdev 缓存：未来挂载/数据面使用时登记；**当前冲突点**：现有 `/dev` 夹具同时注册整盘 bdev 和所有 GPT 分区 bdev（窗口重叠）；若把 `bdev_register*` 本身当占用登记，会在启动时自冲突。结论：**登记树登记的是“数据占用 claim”（挂载/swap/页缓存启用），不是 `/dev` 节点发现条目**；`bdev_entry_t` 的页缓存 claim 应在 bdev inode 首次建立 host/缓存使用（或明确 open/mmap 挂载点）时登记其窗口，整盘节点 claim 与分区 claim 冲突时拒绝后者/前者；若不希望改变当前 `/dev` 夹具，则 0.2.3 至少登记 swap + RavenFS 挂载窗口，bdev cache claim 留钩子并同步测试。此项列入 Open items 请设计方确认登记范围。
- **锁**：`gendisk::window_lock` 为**叶锁**（`spinlock_interrupt_about_guard`），只保护树根/节点/旋转与查重；临界区内不调 kblk、不分配、不睡眠、不取 `swap_storage_t::lock`/`g_bdev_table_lock`/`host.lock`/`i_rwsem`；`insert/remove` 短持有；`swapon` 的 kblk 头校验/读盘在取窗口锁前完成；`window_lock` 不得在 `g_bdev_table_lock` 内取（`bdev_unregister` 查 claim 时先出 `g_bdev_table_lock` 再读窗口树或同锁顺序成文）。
- **bdev unregister busy**：`bdev_unregister` 的 busy 检查应增加「entry 窗口上存在 swap claim（或其它 claim）」→ `-EBUSY`，防止释放 `bdev_entry_t` 后 `swap_interval_t.blk` 悬空；在 `window_lock` 查树（不持 g_bdev_table_lock）。0.2.3 swapoff 切片实现：`g_bdev_table_lock` 内检查 `entry->swap_storage != nullptr || swapoff_busy`（与 `unregistering` 同锁），放表锁后再取 `window_lock` 查 `window_overlaps`（两叶锁不嵌套，见 R7.6）。

### R7.4 头格式最终选择（归属/尺寸/写入）

现状与设计冲突梳理：
- Linux swap 头（分区/窗口首 4096B，`block_kshell_commands.cpp` 已验证）：`version` @offset 1024（=1）、`last_page` @1028、`uuid` @1036..1051、magic `"SWAPSPACE2"` @4086..4095；前 1024B 是 `bootbits`（mkswap 通常清零，前 8B 未定义用途）。
- `swap_engine.md` §2.1 / `swap.hpp:339-342`：逻辑槽 0 保留 8B 固定头（magic/version 等，`usable_lo=1`、`free_slots_=pages_count-1`），`swapon` 写入并校验，不匹配 `-EINVAL`；执行计划 §2.2 把 8B 头字段编码留作实现细节。
- **最终选择**：
  1. **分区/窗口首 4096B 的 Linux swap 头由外部 `mkswap` 生成，内核 swapon 回调只做只读校验（不写 Linux 头、不自动格式化）**；不匹配/非 Linux swap（RavenFS/ext/ntfs/btrfs 等）直接 `-EINVAL`。这满足「只接受 Linux 兼容 swap 分区、显式防呆」。
  2. **引擎逻辑槽 0 的 8B 固定头放在同一页的偏移 0..7（Linux `bootbits` 前 8 字节）**，与 Linux 头字段（1024/4086）不重叠；`swap_storage_t::swapon` 负责校验/写入这 8B（字段编码 magic/version/area_id 等由实现阶段定，仅 4K 逻辑槽 0 保留）。建议规则：若 8B 区域全 0（新 `mkswap` 盘）则**写入**引擎 magic/version；若已非 0 则**校验**匹配，不匹配（别的 magic/旧格式）返回 `-EINVAL` 且不改盘；Linux 头校验在回调层先做，因此 8B 校验失败不会破坏 Linux 头。该页永不分配给 swap 数据（`usable_lo=1`）。若设计方要求「只校验不写入」，则要求磁盘镜像制作流程预写 8B（与现 `mkswap` 流程不一致），故列为 Open item 待确认，但推荐上述兼容写入。
  3. 引擎不依赖 8B 头做 FS 识别（设计明确分区防呆归 inode 回调层）；**0.2.3 swapoff 切片不做 TRIM/discard、不清零 Linux 头或槽 0 的 8B 引擎头**（保留 `mkswap` 头/内容；swapoff 只全量换入、还槽、注销登记；TRIM 留独立 WP）。

### R7.5 0.2.3 入口选择：kshell 还是 `SPARROW_NR_*` syscall

- **结论：0.2.3 用 kshell 命令入口（如 `swapon <path>` + `swapstat`），不新增 `SPARROW_NR_*` syscall。**
  - 理由：0.2.3 验收与运维面在 kshell（`run-ci.sh --cmd`），无用户态 swap 调用需求；避免占用 UABI 调用号、修改 `usercall_abi.h`/`syscall.cpp` 8K 私有 class 表/用户态 shim 与版本纪律面；`vfs_0_2_draft` §10.9 明确第一刀用 kshell 核对，`/proc` 0.2.7 再收口；设计 `swap_engine.md` §7.2 允许 kshell 钩子/内核 API。
  - kshell 命令走 VFS `vfs_swapon`（path 解析 → S_IFBLK 重定向到 bdev inode → `inode_ops::swapon` 回调），保证「入口路径与 VFS/inode 回调一致」，不是 kshell 直接摸 NVMe 队列/裸 LBA。
  - **0.2.3 swapoff 切片入口**：kshell 新增 `swapoff <path>`（WARNING，flags=0；成功输出 `swapoff: <path>: disabled`、失败输出 `errno_name` 并返回负 errno；无参用法错误），经 `vfs_swapoff` 走同一 VFS/inode 回调链；不新增 `SPARROW_NR_*`/不动 `usercall_abi.h`/`syscall.cpp`/UABI 版本号，不停止 kswapd。
  - 若后续用户态要求 syscall：按宪法 §9 新调用号必须 `SPARROW_NR_SWAPON`/`SPARROW_NR_SWAPOFF`（>0x1000，不能放 Linux 兼容区），`usercall_abi.h` + `syscall.cpp` class 表/入口表 + shim 同 commit；两者会睡眠/kblk I/O，入口 wrapper 需在可睡眠 SHADOW/线程态调用（不能走 BLOCK 原子路径）；具体 class/号留待设计方在需要时拍板。

### R7.6 0.2.3 swapoff 切片（入口/对象生命周期/引擎/锁，实现落点）

> draft — 记录 2026-12-29 冻结切片实现落点；测试/验收证据由测试组与 PM 回填，本文不宣称通过。

- **引擎**：`swap_storage_t::swapoff()` 签名不变，实现 `swap_engine.md` §6 Phase 0–6 全量排干
  （冻结/排干在途 → 存活树扫描 `chunk_dma_begin(swapped)` latch → early reject + order 降序 FPA
  exact 全量预分配 → swapoff 私有 batch bio 小批 I/O（不占 `io_pool`）→ 全部成功后 deferred
  commit → 对账后摘表/等 lookup pin 归零/注销 gendisk window/释放资源）；失败整体回滚零状态
  改动；不 `delete this`。新增跨 TU 桥 `swap_engine_area_swapping_off(area_id, out)`（两次叶锁
  不嵌套；`ummu.cpp` weak 声明，未链接 nullptr 视为未冻结）。storage 查找/保活增
  `lookup_refs_`（`global_swap_storages_lock` 内 pin/put，`swap_storage_lookup_access`
  只在该锁内增减；Phase6 摘表后线程态等归零，不持锁睡眠）。
  `pswpin`/`swap_in_pages_` 按 Phase5 成功提交页数 `+= 2^order`；`SwapTotal` Phase6 摘表减、
  `SwapFree` Phase5 `free_slot` 增 + Phase6 摘表减剩余（净归零）；失败零改动。
- **VFS/bdev/kshell**：`inode_ops` 末尾追加 `swapoff`；`vfs_swapoff` 与 `vfs_swapon` 同两段式锁
  （`s_vfs_lock(shared)` 内 walk，回调锁外）；`bdev_entry_t` 增
  `swap_storage_t* swap_storage = nullptr; bool swapoff_busy = false;` 由
  `g_bdev_table_lock` 短保护；`bdev_swap_swapon` 成功后保存指针，`bdev_swap_swapoff` 校验
  gross inode/entry/disk/`whole.bound()`/LBS/capacity/flags==0，表锁内置 `swapoff_busy`
  → 锁外 `stg->swapoff()` → 锁内清标志/成功清指针 → 锁外 `delete stg`（失败保留可重试）；
  `bdev_unregister` busy 检查加 `swap_storage != nullptr || swapoff_busy`（保留既有 window
  claim 检查；表锁内短查 + 放锁后 `window_overlaps`，不嵌套）；kshell `swapoff <path>` 与
  help/命令表接入。
- **并发修补**：`ummu_host_wait_page_ready` 对 `SWAPPED && !kOnDma` 先放 `host.lock` 调
  `swap_engine_area_swapping_off` 查冻结（未冻结再重取 host.lock 复核同一 chunk 并取 latch；
  冻结则按 `page_seq` 序数法睡 `page_wait`）；latched sync 返回 `-EBUSY` 时 `continue` 重查
  （真实 `-EIO/-ENOMEM` 保持上抛；IF=0 返回 `-EAGAIN` 不睡眠）。swapoff latch/成功提交/失败
  回滚后按 host 去重、锁外 `content_page_wake_all`（失败顺序：清 latch → 解冻 → wake）。
  tmpfs `truncate`/`punch_hole` 对非 RESIDENT busy（swapoff latch 的 `SWAPPED+kOnDma` /
  `FAULTING`）在可睡眠线程态锁外 `ummu_chunk_release_wait` 等落地后重试，IF=0 不睡眠；
  RESIDENT+kOnDma、pin/borrow 仍按既有 defer/skip。`ummu_proxy_sweep_holes` 对 busy 接受
  延迟退休（IF=0 不睡眠；`deferred_busy` fail-closed 放回原 key，不丢槽/帧）。
  `ummu_chunk_release` 对 `chunk_is_busy` 返回 `deferred_busy` 不释放；kswapd 遇 swapoff
  冻结导致的引擎 `-EBUSY` 视本轮无回收继续，不产生新 SWAPPED 槽。
- **范围边界**：本切片只做 swapoff 路径；**不做 TRIM/discard、不清零 Linux header/槽 0 8B
  引擎头**；不做 OOM-killer、`SPARROW_NR_*`、多 area 优先级/轮转、swapfile over RavenFS、
  多 kswapd、`/proc`。锁档案同步见 `Docs/LockDiscipline.md` UMMU 0.2.3 swapoff 行与相关锁表。

---

## 附：建议同步 `Docs/LockDiscipline.md` 的条目汇总

> 本节只列「锁改动清单」；真正锁变更的 commit 必须按宪法 §3.3 与 LockDiscipline §六 同步更新正表。

### 1. 新增/明确锁实体（§五）

| 锁实体 | 类型 | 保护对象 | 锁序层 | 说明 |
|---|---|---|---|---|
| `content_tree::page_wait.lock`（= `task_wait_queue::lock` 实体） | `spinlock_cpp_t`（irq-save guard） | `page_wait.inner` 队列 + `content_tree::page_seq`（等待谓词） | 调度链最高：`page_wait.lock > task_lock > sched_lock`；**与任何 `host.lock`/vm.lock/i_lock 不嵌套** | 判谓词用 `page_seq` 序数法；唤醒 `bq_pop_all` 锁内、`bq_flush_pending` 出锁；不在队列锁/`host.lock` 内睡眠/分配/I/O |
| `vm_pressure_wait.lock`（FPA 水位等待队列，`task_wait_queue::lock`） | `spinlock_cpp_t`（irq-save） | `pressure.seq` + 等待链 | 同调度链规则；**不与 `bcb.lock` / `host.lock` / storage lock 嵌套** | 低水位 notify 在释放 BCB 锁后调用；只 bump seq + pop，flush 出锁；不得睡眠/分配 |
| `swap_storage_t::lock` | `spinlock_cpp_t`（irq-save guard） | `intervals`（只读）、`fnd/bitmap`、槽/计数（`free_slots_/in_storage_chunks_/swap_*_pages_`）、`io_pool` 位图/指针、`active/swapoff_in_progress/area_id_` | **叶锁** | 不嵌套 `host.lock`/`global_swap_storages_lock`/`AddressSpace`/FPA/kblk；不跨 submit/wait/睡眠 |
| `global_swap_storages_lock` | `spinlock_cpp_t`（irq-save guard） | `global_swap_storages[64]` 发布/摘除/lookup | **叶锁** | 只做指针操作；不持锁调 storage 方法/IO/FPA；与 `host.lock`/storage lock 不嵌套 |
| `gendisk::window_lock`（建议名） | `spinlock_cpp_t`（irq-save guard） | `gendisk` 区间登记树根/节点/旋转/重叠查重 | **叶锁** | 只短查/插/摘，不调 kblk/分配/睡眠；不与 `g_bdev_table_lock`/`storage.lock`/`host.lock` 嵌套 |
| `vm_stat` 计数器 | 无锁原子（非锁实体） | 全局计数器字段 | — | 写入只在各子系统短临界区内（`host.lock`/`storage.lock`/全局 swap 表锁）或明确单写者；读 `__atomic_load` 快照 |

### 2. 锁序边与禁止项（§三/§七）

- 既有保持：
  - `process_vm_table::lock > content_host_t::lock`（`vm.lock > host.lock`）；
  - VFS：`s_vfs_lock > i_rwsem > ...`；`i_lock > source.host.lock > private.host.lock`；`process_vm_table::lock > i_lock`（range_ok）；
  - `AddressSpace::lock` 叶锁；`i_rwsem > host.lock`，不进 AS；
  - `task_wait_queue::lock > task_lock > sched_lock`；`AddressSpace` 两阶段 shootdown 释放 AS 锁后才 IPI 等 ACK（IF=1、不持 IF=0 锁）。
- 新增 R1：
  - `process_vm_table::lock(read) > host.lock(irq-save)` 采集 rmap 快照；**禁止 `host.lock → process_vm_table::lock`**；
  - `host.lock` 内允许原子回收引用（AS/vm）+ `host_ref`；不得在 `host.lock` 内取 AS/vm 锁、调 FPA/kblk、发 IPI、睡眠；
  - 回收全序：`host.lock(资格+latch+snapshot 引用) → (放) → vm.lock(read) → host.lock(快照) → (放两锁) → AddressSpace::lock(清 PTE) → (放 AS) → shootdown 等 ACK(无锁 IF=1) → host.lock 扣 map_count/复核 → (放) → swap I/O/FPA`；
  - `process_release_resources` 的 `dying`/drain 无锁等待；drain 完成前不得 purge/delete AS 或 delete vm；
  - teardown 拆 interval 若在锁外与回收并发，遵守 AS/vm 回收引用；`rmap` 修改（bind/unbind/split）的 `bind_id`/几何变更需在 `vm.lock` 或已登记保护下完成。
- 新增 R2：
  - `page_wait.lock` 与 `host.lock` **互不嵌套**；等待者先读 `page_seq`（q.lock）→ `host.lock` 判 chunk → `block_if_equal`（q.lock 比较 seq 并入队）；所有状态变化者在 `q.lock` 内递增 `page_seq` + pop，出锁 `bq_flush_pending`；
  - 禁止 `host.lock → page_wait.lock` / `page_wait.lock → host.lock`；禁止在 `host.lock` 睡眠；`bq_flush_pending` 内 `task_lock/sched_lock` 不得在 `host.lock` 内调用；
  - `FAULTING`/`kOnDma` busy 时释放/截断不得删帧；`chunk_dma_begin/end` 必须在 `host.lock` 内。
- 新增 R3：
  - A/D 收割：`host.lock` 快照/回写摘要；AS `scan_clear_pte_ad` 在 AS 写锁内只改 PTE（cmpxchg），出锁后 TLB 失效；调用方线程态 IF=1、不持 host/i_lock/vm/AS 锁；`BORROWED` 源摘要回写须按 `source.host.lock > private.host.lock` 方向或只更新 alias 摘要（不可反向）；
  - 严禁持 `host.lock` 调 AS/发 IPI/睡眠/分配。
- 新增 R4：
  - FPA `bcb.lock` 仍在内存最底层；`alloc/free` 内临界区不嵌套任何调度/等待锁、不睡眠/分配；`fpa_pressure_notify_if_low` 在释放 `bcb.lock` 后调用，只取 `vm_pressure_wait.lock`（irq-save）+ 出锁 `bq_flush_pending`；
  - 禁止 `bcb.lock → task_lock/sched_lock`（尽管 irq-save 可能看似安全，保持层级清晰）；
  - kswapd `mem_wiring` 不得持 `host.lock` 跨回调/I/O；桶锁 `g_tree_registry[b].lock` 为叶锁，逐桶快照不持全部；不得持桶锁调 host/睡眠/分配。
- 新增 R7：
  - `gendisk::window_lock` 叶锁；不得与 `g_bdev_table_lock` 嵌套（若需先 `g_bdev_table_lock` 查 bdev，先放表锁再查窗口树/或用统一顺序并登记）；不持 `window_lock` 做 kblk 头读/swap storage 操作；
  - `swapon` 回调线程态可睡眠，不持 `i_rwsem`/任何自旋锁调 kblk/`swap_storage_t::swapon`/FPA 临时页；`swap_storage_t::swapon` 分配元数据可在无宿主锁上下文做 `new`（管理员低频，非回收路径），但不得持 storage.lock 跨 kblk I/O。
- 新增 R5：`vm_stat` 无锁原子计数；所有 `kDirty`/`kAccessed`/`Cached` 变化必须在对应 `host.lock` 内通过 helper 更新 (R5)，不得锁外改 raw_meta 后再补计数。

---

## 附：待设计方确认的 Open items（仅真正歧义，不阻塞按推荐口径开工）

1. **水位旋钮名/默认值**：设计未给出键名与百分比；本文建议 `vm.watermark.low_pct` / `vm.watermark.high_pct`，默认 10%/20%（占 FPA 可用总页），`low<high` 否则回退默认。请确认键名/默认或改用固定页数键。
2. **8B 引擎头写入语义**：`swap_engine.md` 同时写「swapon 写入并校验 8B 头」与「不匹配返回 -EINVAL」；本文建议 8B 头放 Linux `bootbits` 偏移 0..7、首次全零时写入/非零时校验，Linux 头由外部 `mkswap` 生成、内核只校验不写。若设计方要求纯校验或写别处请拍板。
3. **RavenFS/bdev 窗口 claim 登记范围**：当前 `/dev` 夹具把整盘与全部分区都建 bdev entry（窗口天然重叠）；本文建议区间登记树只登记数据 claim（swap/RavenFS/bdev 页缓存启用），不登记 `/dev` 发现条目，且 `bdev_unregister` 把 swap claim 视为 busy。若要求 bdev_register 即登记占用，需要重新定义整盘/分区的互斥语义。
4. **A/D 大页错误码**：现有 `AddressSpace::scan_clear_pte_dirty` 用 `-EOPNOTSUPP`，`swap_design_draft.md` §8.3 写 `-EIO`；本文建议 AS 原语 `-EOPNOTSUPP`、`ummu_harvest_pte_ad` 归并首错 `-EIO`（已收割位保留）。请确认。
5. **`SwapTotal` 是否计保留头槽**：本文按 `pages_count-1`（与 `free_slots_` 一致，保证 Total=Free+已用）；若 `/proc` 口径要与 Linux 完全对齐需确认。
6. **`Cached/Dirty/Writeback` 归类**：本文定义 `Cached = CONTENT_INODE(RESIDENT) + CONTENT_BLOCK(RESIDENT)`（含 tmpfs，不含 private_file/pure anon）、`Dirty = RESIDENT && kDirty`、`Writeback = RESIDENT && kOnDma`（含 swapout 写）；请确认是否与未来 `/proc/meminfo` 口径一致。
7. **`private_file` 源页 SWAPPED 借用策略**：本文选「不建 alias，回退私有播种 `read_kernel`（由 read_kernel 换入已有源页）」；若设计方要「先促源换入并重试借用」请明确。
8. **`content_tree.nr_chunks`**：建议废弃/删除，chunk 数用 `tree.pages.nr_entries()`（XArray 已有）；若外部观测需要 4K 页总数，用 `vm_stat` 计数而非扫描。
9. **`kswapd_steal` 是否只计 kswapd**：本文按 `mem_wiring` 成功出口计（0.2.3 无 direct reclaim），含 drop 与 swapout；请确认是否拆分 drop/swapout 子计数。

---

## 参考（本文引用的代码/文档）

- 执行计划：`Docs/vfs/vfs_0.2.3_execution_plan_draft.md` §2.1/阶段 2–7
- 设计：`Docs/MemoryManagement/swap_design_draft.md` §4–§12、`swap_engine.md` §2/§3/§7/§8、`content_tree_draft.md` §3/§5/§8/§9、`swap_engine_test_draft.md`
- 锁：`Docs/LockDiscipline.md` §三/§五/§六/§七；`Docs/MemoryManagement/TLB-shootdown-v4-IPI-RPC规范.md` §2
- 代码：`src/include/ummu/{chunk.h,swap.hpp,host.h,content_tree.h,ummu.h,interval.h,process_vm_table.h,page_index.h}`、`src/ummu/ummu.cpp`、`src/memory/arch/x86_64/AddresSpace_lowhalf.cpp`、`src/include/memory/AddresSpace.h`、`src/vfs/{writeback.cpp,inode_host.cpp,private_file*.cpp,inode_read.cpp}`、`src/fs/tmpfs/pages.cpp`、`src/fs/bdev/{bdev_host.cpp,bdev_ops.cpp,bdev_registry.cpp,bdev_devnodes.cpp}`、`src/block/{kblk_gendisk_split.cpp,kblk_bio.cpp,block_kshell_commands.cpp}`、`src/include/block_device.hpp`、`src/include/memory/FreePagesAllocator.h`、`src/memory/FreePagesAllocator.cpp`、`src/scheduler/{kthread_core.cpp,bq_system.cpp,sleep_sync.cpp}`、`src/arch/x86_64/boot/kthread_ymir.cpp`、`src/include/boot/boot_cfg_view.h`
