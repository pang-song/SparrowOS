#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * ummu/ummu.h — 用户态 MMU 元数据层（伞头；草案，非契约）
 *
 * 定位：UMMU 只做「元数据层」——VMA / 映射对象 / 页记录。
 *       页表的物理机制（写 PTE、TLB bitmap、shootdown）仍归 AddressSpace，
 *       这里只持有 AddressSpace* ，不重造第二套页表。
 *
 * 三层对象：
 *   process_vm_table    每进程 VMA 表（等价于 mmap_lock 的粒度）
 *     └ ummu_interval_t 一段连续虚拟区间 [vbase, vend)
 *          └ binding_t  绑定：虚拟子窗 → pure_mem_t
 *   pure_mem_t  映射对象（≈ vm_object / address_space）
 *     ├ pages           窗口内页记录（chunk，按 page_index 树键=4K 页号）
 *     └ rmap            反查：谁绑定了我（binding_t 反向链）
 *
 * 文件划分（按语义）：
 *   chunk.h              chunk / ummu::chunk_state / ummu::chunk_flags
 *   fault.h              #PF upcall 契约（ummu_fault_ctx_t / noreturn handler）
 *   proxy.h              binding_t（绑定）+ pure_mem_t（映射对象）
 *   interval.h           ummu_interval_t（VMA）
 *   process_vm_table.h   每进程 VMA 表 + vaddr 查找
 *   ummu.h（本文件）      伞头 + 架构/纪律说明
 *
 * 【不变量】(proxy 中心模型的根)
 *   稳定时刻，一张物理页只被一个 chunk 拥有；
 *   共享 = 多个 binding_t 绑定同一个 proxy，而不是多个 chunk 指向同一 paddr。
 *   依附结论：rmap 的虚拟侧 = 遍历 proxy.rmap；无需全局 mem_map。
 *
 * 【容器选择】
 *   · pages  —— page_index_t 适配层（H1.5-d 后端 XArray 存 chunk*）：
 *                接口只暴露 find/insert/erase/for_each，
 *                host 不摸树节点形状。chunk 独立分配，page_index 只挂指针；
 *                H1.5-c2 起摘下的 chunk 统一经 retire_chunk 回收
 *                （H1.5-d 起 XArray 节点经 retire_node 释放）。
 *                节点由树在 proxy.lock 临界区内 new/delete。
 *                依据 Docs/LockDiscipline.md §3.4.1「受控例外」：容器 insert
 *                的节点分配必须与链接原子，允许在**已关中断**的自旋锁临界区内
 *                operator new / kalloc，但取锁必须用 irq-save guard（先关中断
 *                再上锁），否则 __wrapped_heap_alloc 的 interrupt_guard 会把中断
 *                开回来、表锁还握着。
 *   · intervals —— 拥有式 RBTree<ummu_interval_t*>：树逐次分配节点（逐节点
 *                分配）；树只存 interval 指针，interval 对象本身堆分配
 *                （kpoolmemmgr）。所以 ummu_interval_t 不内嵌树节点，也不要求
 *                可拷贝（其 bindings 是不可拷贝的侵入链表）。
 *   · bindings / rmap —— 侵入式 ListIntrusive：binding_t 在锁外分配好后，
 *                锁内只做 link/unlink。
 *   · proxy —— 堆分配（全局 operator new = kemalloc，`new pure_mem_t{}`）：
 *                创建时构造、refcount 归零即 delete；refcount 增减在 `host.lock`
 *                临界区内完成。容量由通用分配器接管，不再有固定上限 / 池耗尽。
 *   · interval —— 堆分配（kpoolmemmgr）：per-process、无共享、无全局遍历；
 *                插入 process_vm_table 前 placement new，释放前先从 intervals
 *                树摘除并清空 bindings。
 *   · VA 分配 —— process_vm_table::alloc_available_space()：照
 *                kspace_vm_table_t 的空洞扫描（last_alloc_end_ 快路径 →
 *                最高 interval 之后 → 窗口底部重扫）。只返回基址、不插入；
 *                调用方持表写锁并在同一临界区 insert_interval。
 *                窗口常量见 USER_VA_ARENA_BOTTOM / USER_VA_ARENA_TOP。
 *
 *   ⚠️ §3.4.1 条件 5：ISR / NMI / **fault 处理体**内一律禁止分配。所以 pages
 *   的 insert 若落在 #PF 处理体内，与条件 5 冲突；这要求缺页路径把「建 chunk +
 *   挂树」挪到可分配上下文（或先标记 FAULTING、由线程补建），不要在原始 #PF
 *   栈上直接 new。
 *
 * 【锁序】（宪法 §3.3 + LockDiscipline §3.4.1；落地时同步 Docs/LockDiscipline.md）
 *   process_vm_table.lock  >  pure_mem_t.lock
 *   取 proxy.lock 必须用 spinlock_interrupt_about_guard（先关中断再上锁）——
 *   pages.insert 会在临界区内分配节点，必须满足 §3.4.1 条件 1「入口 IF 已为 0」。
 *   反查必须两段式：
 *     持 proxy.lock 收集 (AddressSpace*, vaddr) → 放锁 → 逐 AS 持锁刷 TLB。
 *   禁止在持 proxy.lock 时去拿 AS.lock（逆序死锁）。
 *
 * 【构造纪律】宪法 §3.4：pure_mem_t / process_vm_table / ummu_interval_t
 *   都含非平凡成员（RBTreeIntrusive / ListIntrusive）。落在 FPA 页、BSS、原始内存
 *   上时必须 placement new（`new (p) T()`），禁止 ksetmem/memset 清零。
 * ════════════════════════════════════════════════════════════════════════ */

#include "ummu/chunk.h"
#include "ummu/fault.h"
#include "ummu/host.h"
#include "ummu/interval.h"
#include "ummu/process_vm_table.h"

/* ════════════════════════════════════════════════════════════════════════
 * ummu.cpp 可链接实体接口（v0.0.0）
 *
 * 页表 PTE 仍由 AddressSpace 写；本层只做 interval / proxy / binding 元数据。
 * 成熟期返回契约统一为 int：0 成功 / 负 errno 失败（带数据接口成功返回非负值）。
 * ════════════════════════════════════════════════════════════════════════ */

/* 幂等初始化 UMMU 元数据层（只置就绪标志，不分配池）。
 * 返回：0 成功（首次或重复调用均成功）。无失败路径、无副作用。 */
int ummu_init();

/* H1-e（2026-12-13）：content_tree 存活链**提前分桶**。
 *
 * 桶数组与每桶锁在 kernel_start 单线程 `new[]` 分配（.bss 只存发布指针 /
 * 分片数 / 掩码 / PRNG 状态）；shards 缺省 64，1..4096，按 2 的幂向上取整。
 * 幂等：已建立时直接成功，不重建、不换桶数。消费方（kernel_start）从
 * boot.cfg `ummu.tree.shards` 取旋钮值并给默认 64。
 * 未调用本函数时，首次宿主创建会按缺省 64 分片补建桶数组（boot 兜底）。
 * 返回：
 *   0        成功（含幂等重复调用）
 *   -ENOMEM  桶数组 new[] 失败；不改已发布状态（可重试）
 * 失败副作用：无。 */
int ummu_tree_registry_init(uint32_t shards);

/* H1-b：全局 content_tree 存活链注册表的 live 计数（自检 / 将来 kswapd 遍历入口）。 */
uint32_t ummu_tree_registry_count();

/* H1-e：当前实际分片数（未初始化时为 0）。用于启动日志 / 自检核对取整结果。 */
uint32_t ummu_tree_registry_shards();

/* H-2：VFS inode host 的树发布/摘除（复用内置 tree_registry_add/remove）。
 * 仅 REG/LNK inode 在初始化完成后 publish；目录/设备不 publish。
 * unpublish 对未发布树安全（注册表找不到即返回）。 */
bool ummu_content_tree_publish(content_tree* t);
void ummu_content_tree_unpublish(content_tree* t);

/* ── 0.2.3 阶段 7：存活链遍历快照（kswapd 专用，零分配）──
 * 逐桶持 g_tree_registry[b].lock 遍历，命中宿主先在桶锁内短取一份引用
 * （host_ref，遵守 ANON/PRIVATE 0→1 拒绝与 dying 闸门；INODE/BLOCK 0 活态），
 * 放桶锁后由调用方处理并逐个 ummu_host_put。不持桶锁调宿主/睡眠/分配。
 * cursor 轮转字段：bucket / after / buckets_left；一次调用最多返回 cap 个
 * 宿主，扫完完整一轮 shards 个桶时 *out_rotation_done=true。 */
struct ummu_tree_cursor {
    uint32_t      bucket = 0;
    uint32_t      buckets_left = 0;
    content_tree* after = nullptr;
};
void ummu_tree_cursor_reset(struct ummu_tree_cursor* cur);
/* 返回：0 成功（out_count 填 0..cap；每个 out_hosts[i] 已持引用）；
 *       -EINVAL 参数非法；零堆分配。 */
int ummu_tree_registry_scan(struct ummu_tree_cursor* cur,
                            content_host_t** out_hosts, uint32_t cap,
                            uint32_t* out_count, bool* out_rotation_done);

/* 取页类错误已归并到标准 errno（UMMU_FETCH_* 事件码删除）：
 *   -EINVAL      参数非法 / off 未对齐或越界
 *   -EFAULT      页未 backing（非驻留 / 洞 / 不可映射 chunk）
 *   -ENOMEM      分配失败
 *   -EOPNOTSUPP  宿主不支持该能力
 *   -EIO         底层读页 / 回写失败
 * 具体语义见各接口与 ummu/host.h 回调契约。 */

/* ── 测试钩子：anon #PF 预取 order 上限 ──
 * 默认 3（32 KiB：一次 #PF 补 8 页）；0 = 退回逐页分配。
 * 仅宿主单测调用（确定性逐页语义），不暴露为 kshell 命令。 */
void    ummu_anon_max_order_set(uint8_t order);
uint8_t ummu_anon_max_order_get();

/* 创建一段 VMA interval（堆分配 + 真构造，不插入 vm 表）。
 * 返回：
 *   0        成功，*out 为新建 interval（owner_slot=nullptr，由插入方回填）
 *   -EINVAL  参数非法：out 空、npages==0/溢出、vbase==0 或 vbase+bytes 回绕
 *   -ENOMEM  分配失败
 * 失败副作用：无（*out 置 nullptr）。 */
int ummu_interval_create(uint64_t vbase, uint64_t npages, pgaccess prot,
                         ummu_interval_t** out);

/* 销毁 interval（要求 bindings 已空，调用方先 ummu_unbind_all）。
 * 返回：
 *   0        成功并释放 iv
 *   -EINVAL  iv 空
 *   -EBUSY   bindings 非空；拒绝销毁且保持原状（不复释放）
 * 失败副作用：无（iv 未被释放）。 */
int ummu_interval_destroy(ummu_interval_t* iv);

/* ── content_host 版创建 / 释放（装载/映射用）──
 *
 * H-5 起 H1 image/seed 过渡入口已淘汰，pure_mem_t 只剩纯匿名宿主：
 *   · zero ：窗口 [0, bytes)，页按 order 3→0 懒分配零页（BSS / 栈 / mmap）。
 * 走 `new pure_mem_t{}`（全局 operator new = kemalloc），返回 host 内嵌指针；
 * 放弃创建引用用 ummu_host_put。文件背衬窗口改用 VFS 的 inode host 或
 * vfs_private_file_create。
 * 返回：
 *   0        成功，*out 为新建宿主（refcount=1 创建引用，惰性不分配页）
 *   -EINVAL  out 空 / bytes==0 / ummu 未初始化
 *   -ENOMEM  分配或存活链发布失败；无残留
 * 失败副作用：无（*out 置 nullptr）。 */
int ummu_host_zero_create(uint64_t bytes, content_host_t** out);

/* 放弃一个宿主引用（创建引用或临时引用）。refcount 归零时在锁外调用
 * ops->release 释放宿主。
 * 返回：
 *   0        成功（引用已递减；归零者已触发 release）
 *   -EINVAL  host 空 / ummu 未初始化 / refcount 下溢 / 归零时缺 release 回调
 * 失败副作用：-EINVAL 下溢/缺回调时不触发 release（不递归释放）；正常路径
 * 归零后 host 指针失效。 */
int ummu_host_put(content_host_t* host);

/* ── H1.5-e：fault 的 pin 配对释放 / 映射提交 ──
 *
 * host.ops->chunk_load_or_found 成功时返回**已 pin** 的 chunk*（page 索引里的
 * 真身，不是值拷贝），调用方必须经下面两个入口之一消费这一次 pin：
 *
 *   · ummu_chunk_map(...)  —— 页表 + 记账 + unpin 一次做完（#PF 主路径用这个）；
 *   · ummu_chunk_put(...)  —— 只记账 + unpin，供映射前置检查失败时归还 pin。
 *
 * ummu_chunk_put 语义：
 *   · map_count += pte_new（pte_new 取 AddressSpace 的「新覆盖 4K 页数」口径）；
 *   · pin_count--（钉住解除，chunk 自此可被未来的换出/回收路径处理）。
 * 必须在 PTE 写入之后调用；失败路径（enable 返回错误）同样要调，因为
 * enable 可能已经写入了部分页表，pte_new 就是那部分实际新增。 */
void ummu_chunk_put(content_host_t* host, chunk* c, uint64_t pte_new);

/* ── 0.2.3 阶段 4：统一按 chunk.state 的释放分派（R2.3 / swap_design §10.1）──
 *
 * 所有 teardown / truncate / punch / release / sweep / evict 删除 chunk 记录
 * 的路径统一走本 helper（调用方先把 chunk 从宿主树里摘除，再在锁外调用；
 * 不得持 host.lock 调用，也不得在持 storage.lock 时调用）。按 state 分派：
 *   · RESIDENT：释放物理帧（ops->free_resident_frame 优先，缺省 FPA exact）；
 *     随后 delete 记录；out->released_pages = 1<<order（供 anon obs 记账）；
 *   · SWAPPED ：经 swap.hpp 的 swap_decode_area/swap_decode_base_slot 解码，
 *     在锁外查 global_swap_storages[area_id] → 取 storage->lock 归还槽并
 *     递减 in_storage_chunks_（由 swap_engine_release_slot_for_area 完成）；
 *     绝不把槽编码当 paddr 交给 FPA；**fail-closed**：还槽失败时返回负
 *     errno（area 非法 -EINVAL / 无 storage 或未链接引擎 -ENODEV / 引擎
 *     归还失败原样上抛），**不 delete 记录、不改 chunk 字段**，调用方必须
 *     把记录保留/放回树中并处理错误，禁止「记录删了槽没还」的静默丢槽；
 *     还槽成功才 delete 记录；released_pages=0；
 *   · kOnDma / FAULTING（chunk_is_busy）：**不删除、不释放帧/槽**，返回
 *     out->status = deferred_busy；调用方跳过/重试，或在线程态 IF=1 先调用
 *     ummu_chunk_release_wait(host, off) 等 page_wait 后再摘除重试；
 *   · BORROWED：只归还借用记账并删除 alias 记录（ops->retire_borrowed 优先，
 *     否则 host->ops->retire_borrowed，再否则仅 delete）；绝不释放源帧/槽。
 *
 * 返回：
 *   0        成功处理（含 deferred_busy，检查 out->status）；RESIDENT/BORROWED
 *            记录已 delete，SWAPPED 槽已归还且记录已 delete；
 *   -EINVAL  c 空、状态非法，或 SWAPPED area_id 越界；记录保留；
 *   -ENODEV  SWAPPED 但无对应 storage（或引擎未链接）；记录保留；
 *   其它负 errno  SWAPPED 还槽失败（引擎返回）；记录保留。
 * 失败（负返回）时记录一律不 delete、字段不改，调用方负责保留/放回宿主树。
 * 构造失败等“从未入树”的记录应直接 delete，不走本 helper。 */
enum class ummu_chunk_release_status : uint8_t {
    released = 0,       /* 记录已删除，帧/槽/借用已按 state 处理 */
    deferred_busy = 1,  /* in-flight kOnDma/FAULTING：记录原样保留，稍后重试 */
    failed = 2,         /* 释放失败（负 errno 同时返回）：记录原样保留 */
};

struct ummu_chunk_release_ops {
    void* ctx = nullptr;
    /* 可选：覆盖 RESIDENT 帧释放（如 tmpfs 自己的帧钩子）；缺省 FPA exact。 */
    void (*free_resident_frame)(void* ctx, chunk* c) = nullptr;
    /* 可选：覆盖 BORROWED 归还借用 + delete（如 private_file 批量上下文）。 */
    void (*retire_borrowed)(void* ctx, chunk* c) = nullptr;
};

struct ummu_chunk_release_info {
    ummu_chunk_release_status status = ummu_chunk_release_status::released;
    uint64_t released_pages = 0;   /* RESIDENT 释放的 4K 页数；其余状态 0 */
};

int ummu_chunk_release(content_host_t* host, chunk* c,
                       const ummu_chunk_release_ops* ops,
                       ummu_chunk_release_info* out);

/* ── 只读诊断：宿主页树 chunk 统计（kshell `ummu stat` 与宿主单测共用）──
 * 调用方必须已持 host->lock；锁内只遍历 tree.pages 汇总计数，不分配、不睡眠、
 * 不取其它锁。tree 经 content_host_tree(host) 取得。 */
struct ummu_chunk_diag {
    uint64_t resident = 0;
    uint64_t swapped = 0;
    uint64_t faulting = 0;
    uint64_t borrowed = 0;
    uint64_t pin_sum = 0;      /* 所有 chunk 的 pin_count 之和 */
    uint64_t borrow_sum = 0;   /* 所有 chunk 的 borrow_count 之和 */
    uint64_t map_sum = 0;      /* 所有 chunk 的 map_count 之和 */
    uint64_t on_dma = 0;       /* kOnDma 置位的 chunk 数 */
    uint64_t busy = 0;         /* chunk_is_busy() 为真的 chunk 数（on_dma/faulting） */
    uint64_t chunks = 0;       /* 条目总数 */
};

inline void ummu_host_chunk_diag_locked(content_host_t* host,
                                        ummu_chunk_diag* out)
{
    if (out == nullptr) return;
    *out = ummu_chunk_diag{};
    if (host == nullptr) return;
    content_tree* tree = content_host_tree(host);
    tree->pages.for_each([&](uint64_t, chunk& c) {
        ++out->chunks;
        switch (c.state()) {
        case ummu::chunk_state::resident: ++out->resident; break;
        case ummu::chunk_state::swapped:  ++out->swapped; break;
        case ummu::chunk_state::faulting: ++out->faulting; break;
        case ummu::chunk_state::borrowed: ++out->borrowed; break;
        default: break;
        }
        out->pin_sum += c.pin_count;
        out->borrow_sum += c.borrow_count;
        out->map_sum += c.map_count;
        if (c.has_flag(ummu::chunk_flags::kOnDma)) ++out->on_dma;
        if (chunk_is_busy(c)) ++out->busy;
        return true;
    });
}

/* 等待 host 树内 off 处的 chunk 退出 busy（kOnDma/FAULTING）：
 *   · 调用方必须线程态 IF=1，且不得持 host.lock / 任何 IF=0 自旋锁；
 *   · 仅当 off 处仍是 busy chunk 时，用 content_tree.page_wait 的序数法
 *     （page_seq 与入队同临界区）阻塞；醒来重查（chunk 已被删除也返回 0）；
 *   · 返回 0：已不 busy 或 chunk 已不在树；-EINVAL host 空；
 *     -EAGAIN：当前 IF=0（不可睡眠）→ 调用方按 defer 处理。 */
int ummu_chunk_release_wait(content_host_t* host, uint64_t off);

/* ── R-05 撤 PTE 记账 / R-06 宿主范围失效（0.2.2 第一阶段）──
 *
 * 所有撤 PTE 出口统一读 AddressSpace 的 vm_unmap_stats_t::pte_cleared
 * （实际清掉的 4K PTE 数），再在 host.lock 下经 chunk_map_count_sub 扣减；
 * 不持 host.lock 调 AddressSpace（锁序见 Docs/LockDiscipline.md）。
 *
 * ummu_interval_unmap_range：按 interval 的 binding 几何 + 宿主树 chunk
 * 几何清 [va_from, va_to) 内所有 klass 的 PTE，扣 map_count 并失效 TLB。
 * 调用方不得持 host.lock / vm.lock；interval 与 binding 在调用期间保持
 * 稳定（munmap 在放掉 vm.lock 后调用 / teardown 已 pop / 宿主单测单线程）。
 *
 * ummu_host_unmap_range：沿 host.rmap 反向收集 binding 快照（host.lock 内
 * 只拷贝几何 / AS 指针 / prot，不调 AS、不分配），释放 host.lock 后按页对齐
 * 求交 host 偏移区间 [host_off_start, host_off_end)（end == UINT64_MAX 表示
 * 无上界），逐 binding/chunk 交集清 PTE + 失效 TLB，再回 host.lock 扣
 * 实际清除页数对应的 chunk.map_count。调用方须持 VFS i_rwsem（truncate /
 * punch 写独占）并保证 host 存活；0.2.2 单用户线程模型下不处理并发 munmap
 * 删除 binding 的极端竞争（快照只复制值，不保留 binding_t*）。清 PTE 后
 * chunk 仍在树中，由调用方在失效成功后决定 release 帧。 */
struct ummu_unmap_result {
    uint64_t pte_cleared = 0;   /* 实际清除的 4K PTE 总数（大页按页折算） */
};

/* 返回：
 *   0        成功（含空区间/无绑定空操作）；res->pte_cleared 写入实际清除数
 *   -EINVAL  参数非法（as/iv 空）
 *   -EIO     至少一次 AddressSpace disable 失败；已处理部分保持生效，
 *            res->pte_cleared 仍报告实际清除数（部分完成，不可重试保证） */
int ummu_interval_unmap_range(AddressSpace* as, ummu_interval_t* iv,
                              uint64_t va_from, uint64_t va_to,
                              ummu_unmap_result* res = nullptr);

/* 同 ummu_host_unmap_range_filtered(ALL)。 */
int ummu_host_unmap_range(content_host_t* host,
                          uint64_t host_off_start,
                          uint64_t host_off_end,
                          ummu_unmap_result* res = nullptr);

/* S3a：按 chunk.state 过滤的宿主范围撤 PTE。
 *   · ALL      = 旧 ummu_host_unmap_range 行为（RESIDENT + BORROWED）；
 *   · BORROWED = 只清私有树里的 BORROWED alias PTE（保留已 CoW owned 页，D4）；
 *   · OWNED    = 只清 RESIDENT 自有页（不含 BORROWED）。
 * 沿用两段式：host.lock 内快照几何 → 锁外清 PTE/TLB → 回 host.lock 按实际
 * pte_cleared 扣 chunk.map_count。BORROWED 的几何用页索引遍历 key /
 * order，物理基址统一经 chunk_phys_base（不把 real_address 当 paddr）。 */
enum ummu_unmap_chunk_filter_t {
    UMMU_UNMAP_ALL      = 0,
    UMMU_UNMAP_BORROWED = 1,
    UMMU_UNMAP_OWNED    = 2,
};

/* 按 chunk.state 过滤撤 host 范围 PTE（0.2.3 R1 升级）。
 * 阶段6：零分配 rmap 快照（ummu_host_rmap_snapshot，bind_id 游标）逐 chunk
 * 收集跨多 AS/多 binding；每个快照项先原子 as_try_get_reclaim 保活 AS，
 * disable PTE + 同步 TLB shootdown 等全部 ACK 后复核绑定版本/扣 map_count，
 * 再 as_put_reclaim；AS dying 的新快照直接跳过（teardown 自己会清）。
 * 返回：
 *   0        成功（含空区间/无任务空操作）；res->pte_cleared 已写入
 *   -EINVAL  host 空或 filter 非法
 *   -EIO     至少一次 AddressSpace disable/invalidate 失败（部分完成，res 仍有效）
 * 失败副作用：-EIO 为部分完成（已清 PTE 不回滚）。零堆分配。 */
int ummu_host_unmap_range_filtered(content_host_t* host,
                                   uint64_t host_off_start,
                                   uint64_t host_off_end,
                                   ummu_unmap_chunk_filter_t filter,
                                   ummu_unmap_result* res = nullptr);

/* ── 0.2.3 阶段6 R1：零分配 rmap 快照（AS/interval/binding 回收保活）──
 * 在 host.lock 内扫描 host->rmap，只处理 bind_id > *cursor 且覆盖目标宿主
 * 区间 [chunk_off, chunk_off+chunk_bytes) 的 binding：
 *   · 目标区间按页对齐；允许是该 chunk 的子区间，内部用 find_with_key 定位
 *     覆盖 chunk；chunk 状态按 filter 过滤（ALL/BORROWED/OWNED）；
 *   · 输出交集页几何（vpn/ppn/npages）与 bind_id/owner_vm/as；成功输出前
 *     原子 as_try_get_reclaim(as)（dying 失败则跳过该 binding，不产引用）；
 *     调用方处理完每项必须对 snap.as 调 as_put_reclaim()；
 *   · 零堆分配、固定批次：每次最多输出 cap 条；不保留 binding/interval 裸
 *     指针出锁（chunk 仅作身份比较用，不 deref）；*cursor 推进到本批已检查
 *     的最后 bind_id；返回 0 表示没有更多匹配项（游标已到尾部）。 */
struct ummu_rmap_snap {
    AddressSpace*    as        = nullptr;  /* 已持回收引用（caller as_put_reclaim） */
    process_vm_table* vm       = nullptr;  /* 不可变 owner_vm */
    uint64_t         bind_id   = 0;        /* 版本/身份复核键 */
    uint64_t         vbase     = 0;        /* binding VA 基址 */
    uint64_t         bytes     = 0;        /* binding 覆盖字节数 */
    uint64_t         host_off  = 0;        /* binding 宿主窗口偏移 */
    uint64_t         chunk_off = 0;        /* 覆盖 chunk 的页索引键（身份用） */
    uint64_t         vpn       = 0;        /* 与目标 chunk 交集后的首 VPN */
    uint64_t         ppn       = 0;        /* 目标交集首 PPN（BORROWED 解源） */
    uint64_t         npages    = 0;        /* 4K 页数 */
    pgaccess         prot{};               /* 绑定权限模板 */
    chunk*           chunk_ptr = nullptr;  /* 仅作身份比较，不得解引用出锁 */
    uint8_t          is_borrowed = 0;      /* 来源 chunk 是否 BORROWED alias */
};

/* 返回 >=0 条数；-EINVAL 参数非法（host/out/cursor 空、cap==0、未对齐/
 * 区间非法）；零堆分配。 */
int ummu_host_rmap_snapshot(content_host_t* host,
                            uint64_t chunk_off, uint64_t chunk_bytes,
                            ummu_unmap_chunk_filter_t filter,
                            uint64_t* cursor,
                            ummu_rmap_snap* out, uint32_t cap);

/* 阶段6：binding 几何变更（brk 扩写等，调用方持 owner_slot vm.lock 写）。
 * 在 host.lock 内更新 bytes 并分配新 bind_id（版本递增），使正在进行的
 * rmap 快照在 ACK 后复核发现版本变化并重新采集。返回 0/-EINVAL。 */
int ummu_binding_resize(binding_t* node, uint64_t new_bytes);

/* S4：mprotect 私有映射转可写前，快照 interval 在 [va_lo, va_hi) 内命中的
 * CONTENT_PRIVATE_FILE binding 对应的 host 偏移子区间。调用方持 vm 锁
 * （读/写均可）且只做短快照；每项成功时以 ummu_host_get 取了 host 临时引用
 * （嵌套 host.lock，锁序 vm.lock > host.lock，不调用 AS），调用方放掉 vm 锁
 * 后逐项调 ummu_host_unmap_range_filtered(BORROWED)，随后必须用
 * ummu_host_put 归还引用。溢出/失败时本函数回滚已取引用并返回负 errno。 */
struct ummu_private_bind_desc {
    content_host_t* host = nullptr;
    uint64_t host_off_lo = 0;
    uint64_t host_off_hi = 0;
};

/* 快照 [va_lo, va_hi) 内命中的 CONTENT_PRIVATE_FILE binding 子区间，成功时
 * 每项已对 host 取临时引用（调用方随后必须 ummu_host_put）。
 * 返回：成功为返回条数（>= 0，含空区间 0）；
 *   -EINVAL  参数非法（iv/out 空、cap==0）或 host 引用获取失败
 *   -ENOSPC  命中条数超过 cap；已取引用全部归还、out 清空
 * 失败副作用：全部回滚，out 项清空，调用方无需 put，无残留引用。 */
int ummu_interval_snapshot_private_bindings(
    ummu_interval_t* iv, uint64_t va_lo, uint64_t va_hi,
    ummu_private_bind_desc* out, uint32_t cap);

/* ── #PF 的主提交入口：把已 pin 的 chunk 映射进 AddressSpace ──
 *
 * 一次调用完成「写页表 → 实际新增页数记账 → 解除 pin」，调用方不再自己拼
 * vm_interval / 累加 stats / 记得 put。参数压成两个结构体指针：
 *
 *   req —— 输入；几何裁剪（binding / VMA / chunk 边界、PD 分段由
 *          AddressSpace 内部处理）仍归调用方，本函数只接收最终窗口。
 *   res —— 输出，可为 nullptr；成败都有效（失败时 pages_new = 已写进页表的
 *          部分页数）。
 *
 * 契约：
 *   · req / req->as / req->host / req->c 非空，npages > 0，vbase 与 phys_base
 *     4K 对齐；参数非法返回错误且**不消费 pin**（调用方仍需自行 put）。
 *   · 进入映射阶段后，**无论成败都恰好消费一次 pin**；调用方之后不得再 put。
 * 返回：
 *   0        成功；res->pages_new 为实际新覆盖页数
 *   -EINVAL  参数非法；**不消费 pin**（调用方仍需自行 put）
 *   -EIO     进入映射阶段后 AddressSpace enable 失败；pin 已消费，res 的
 *            pages_new 仍反映已写入的部分页数（部分完成）
 * 失败副作用：-EINVAL 无；-EIO 可能已写入部分 PTE 并消费 pin。 */
struct ummu_chunk_map_req {
    AddressSpace*   as        = nullptr;
    content_host_t* host      = nullptr;   /* pin 的宿主，用于记账/解锁 */
    chunk*          c         = nullptr;   /* chunk_load_or_found 交出的真身 */
    uint64_t        vbase     = 0;         /* 目标虚拟基址（4K 对齐） */
    uint64_t        phys_base = 0;         /* vbase 对应的物理基址（4K 对齐） */
    uint64_t        npages    = 0;         /* 4K 页数 */
    pgaccess        prot{};                /* 本次映射权限（interval->prot） */
    /* 本次映射起始页在宿主窗口内的字节偏移（4K 对齐）。仅用于
     * content_host_ops::note_writable_map 通知宿主；chunk 去自描述化后不能
     * 从 chunk 反推偏移，调用方必须显式填。 */
    uint64_t        host_off  = 0;
};

struct ummu_chunk_map_result {
    uint64_t pages_new = 0;   /* 实际新覆盖的 4K 页数（值变化口径） */
};

int ummu_chunk_map(const ummu_chunk_map_req* req,
                   ummu_chunk_map_result* res = nullptr);

/* ── S1：批量扫描宿主现成 RESIDENT chunk（MAP_SHARED 提前映射用）──
 *
 * 锁内只做页树快照 + pin，不分配 / 不读盘 / 不调 AddressSpace；调用方在锁外
 * 逐条映射，映射失败/跳过也必须消费 pin（ummu_chunk_map 或 ummu_chunk_put）。
 *
 * 参数：
 *   · off_lo / off_hi：宿主窗口内半开区间（4K 对齐，off_lo <= off_hi）；
 *   · cursor：输入为本次扫描起点（首次传 off_lo），输出为下一批起点；
 *     扫描完时置为 off_hi；
 *   · out/cap：本批最多返回 cap 条；out[i].c 已 pin。
 *
 * 只返回 `RESIDENT && real_address != 0` 的 chunk；BORROWED / SWAPPED /
 * FAULTING 等非 RESIDENT 条目不返回，但推进 cursor。
 * 返回：成功为本次实际返回条数（>= 0，可能 0）；
 *   -EINVAL  参数非法（h/cursor/out 空、cap==0、区间未对齐或 off_lo>off_hi）；
 *            失败时 *cursor 不被修改、不产生 pin。
 * 失败副作用：无。 */
struct ummu_resident_snap {
    uint64_t off = 0;      /* host 窗口偏移（chunk 基址，4K 对齐） */
    uint64_t bytes = 0;    /* chunk 覆盖字节数（2^order * 4K） */
    chunk*   c = nullptr;  /* 已 pin 的 chunk，由调用方消费 */
};

int ummu_host_scan_resident(content_host_t* h,
                            uint64_t off_lo, uint64_t off_hi,
                            uint64_t* cursor,
                            ummu_resident_snap* out, uint32_t cap);

/* ── 0.2.2.5 D0-1 路径 B：PTE dirty bit 扫描补抓宿主页脏 ──
 *
 * 对宿主偏移区间 [off_lo, off_hi)：
 *   1) host.lock 内只快照落在区间内的 bindings（AddressSpace* + vbase /
 *      host_off / 页范围），不调 AS、不分配、不持锁跨调用；
 *   2) 放锁后逐个 binding 调 AddressSpace::scan_clear_pte_dirty（固定小批量
 *      vpn + cursor 续扫，不分配巨型位图；大页错误向上传播并停止该 binding；
 *      未映射页由 scan 跳过）；
 *   3) 对返回的每个脏 vpn 换算 host 偏移
 *      `binding.host_off + ((vpn << 12) - binding.vbase)`，再回 host.lock 用
 *      page_index.find_with_key(off, &found) 找覆盖该页且 RESIDENT/非 BORROWED
 *      的 chunk 置 kDirty（找不到/不覆盖/非 RESIDENT 跳过）。
 *
 * 两段式锁序：禁止持 host.lock 调 AddressSpace / 发 IPI / 睡眠；
 * scan_clear_pte_dirty 要求调用方线程态 IF=1 且不持任何 IF=0 自旋锁。
 * 区间边界按页向下/向上取整；off_lo >= off_hi 为成功空操作。
 * 返回：
 *   0        成功（含 off_lo >= off_hi 或无需处理）
 *   -EINVAL  host 空
 *   -ENOMEM  快照数组分配失败（未标脏任何页）
 *   -EIO     至少一个 binding 的 AddressSpace scan_clear_pte_dirty 失败；
 *            已扫出的脏 vpn 仍已标脏（部分完成）
 * 失败副作用：-EINVAL/-ENOMEM 无；-EIO 为部分完成（不回滚已置脏位）。 */
int ummu_mark_dirty_from_ptes(content_host_t* host,
                              uint64_t off_lo, uint64_t off_hi);

/* ── 0.2.3 R3.3：PTE A/D 收割（零分配固定批次）──
 *
 * 对 host 窗口偏移区间 [off_lo, off_hi)：
 *   1) 固定栈批次快照 host.rmap 中与该区间相交的 binding（不分配堆内存；
 *      候选按页几何换算到 vpn 区间）；
 *   2) 放 host.lock 后逐 binding 调 AddressSpace::scan_clear_pte_ad（固定栈
 *      vpn/bits=32 批 + cursor 续扫；绑定内大页/TLB 错误记首错并停止该绑定）；
 *   3) 对每个被清位的 vpn 换算 host 偏移 = binding.host_off +
 *      ((vpn<<12) - binding.vbase)，回 host.lock 找覆盖该页的活 chunk：
 *      RESIDENT(real_address!=0) 按 A 位置 kAccessed、D 位置 kDirty；
 *      BORROWED alias 当前按「alias 自身摘要保留」回写（源 chunk 回写协议
 *      待阶段 5/6 结合 R1 rmap 保活补齐，TODO）；其它 state 跳过；
 *   4) 调用方线程态 IF=1、不持 host.lock / i_lock / vm.lock / AS 锁；
 *      零堆分配（无 new/delete/容器增长）。
 *
 * 返回：
 *   0        成功（含 off_lo>=off_hi 或无需处理）
 *   -EINVAL  host 空
 *   -EIO     至少一个 binding 的 AS scan_clear_pte_ad 失败（大页
 *            -EOPNOTSUPP 或 TLB -EIO 在 UMMU 层归并首错为 -EIO）；
 *            已收割位仍保留并回写 chunk 摘要（部分完成）
 * 失败副作用：-EINVAL 无；-EIO 为部分完成（不回滚已清 PTE/已置摘要）。
 * stat 可为 nullptr；非空时入口先清零，退出时填累计量（失败也有效）。 */
struct ummu_pte_ad_stat {
    uint64_t scanned_pages = 0;   /* 扫过的 4K 页范围页数（含未映射跳过页） */
    uint64_t accessed_pages = 0;  /* 收割到 PTE.A=1 的页数 */
    uint64_t dirty_pages = 0;     /* 收割到 PTE.D=1 的页数 */
    uint64_t updated_chunks = 0;  /* 回写 kAccessed/kDirty 摘要的页事件数 */
};

int ummu_harvest_pte_ad(content_host_t* host, uint64_t off_lo, uint64_t off_hi,
                        ummu_pte_ad_stat* stat = nullptr);

/* ── 0.2.3 阶段5：公共宿主回收/等待 helper（契约见各实现注释）── */

/* 树级回收公共实现（纯匿名 / tmpfs / private / bdev 的 mem_wiring 回调都
 * 转调本函数；按 tree.reclaim_policy 分派 swapout / writeback_drop）：
 *   · 公共 CLOCK 近似 helper：per-tree clock_cursor_off + kAccessed 二次机会
 *     （选 victim 前对候选 chunk 调 ummu_harvest_pte_ad 收割 PTE A/D）；
 *   · eligibility：跳过 BORROWED 别名 / pin_count>0 / kOnDma / FAULTING；
 *     不按 map_count 跳过——选中后先拿 resident kOnDma latch，再走零分配
 *     多 AS 快照 unmap-first（拆 PTE → invalidate_low_half_range 等全部 ACK
 *     → 复核绑定版本/chunk 身份/map_count==0）后才进入换出/丢弃；
 *   · swapout：borrow_count>0 的源页排最后尝试（先普通页再借源页）；源页在
 *     ops->reclaim_unborrow 的借闸内撤 alias 并直接拿源 latch（out_dma_gen），
 *     复核 borrow_count==0/latch 后走 latched 引擎两阶段 deferred commit；
 *     无槽/失败清 latch 保持 RESIDENT；失败也唤醒 page_wait；
 *   · writeback_drop：clean 在 latch 内摘树 drop；dirty 在 latch 内清 kDirty
 *     → ops->sync → 写回后再收割 PTE D 才 drop，失败恢复 kDirty 不丢帧；
 *     缺 sync 返回 -EOPNOTSUPP；
 *   · 回收路径零堆分配（R1/R3 固定栈批次；swap 引擎零分配）。
 * 返回 0 / 负 errno 契约同 host.h mem_wiring；out 总是被写入（非空时）。 */
int ummu_host_mem_wiring_common(content_host_t* h, uint32_t budget_pages,
                                content_mem_wiring_result* out);

/* 被动换入/等待 helper（R2 page_wait 序数法；host 访问路径统一调用）：
 *   · 线程态 IF=1、不得持 host.lock / 任何 IF=0 自旋锁；
 *   · 循环：快照 page_seq → host.lock 查 off 的 chunk：
 *       RESIDENT && !kOnDma → 置 kAccessed=1，返回 0（caller 重新快路径 pin）；
 *       不存在 / BORROWED → 返回 0（caller 走 miss / 私有别名分支）；
 *       SWAPPED && !kOnDma && policy==swapout → 在 host.lock 内单赢家
 *         chunk_dma_begin(swapped,&gen) 后调 latched 引擎换入；其它等待者
 *         看到 kOnDma 睡 page_wait 醒来重查；失败保持 SWAPPED/槽并唤醒；
 *       SWAPPED 且 policy!=swapout → -EFAULT（防御，文件页不换出）；
 *       FAULTING / kOnDma（含 SWAPPED+kOnDma）→ 阻塞 page_wait 后重查；
 *   · 失败/成功状态变更都在 page_wait.lock 内 bump page_seq 并唤醒；失败也
 *     唤醒（由状态变更方/引擎保证）；无递归换入（helper 只发起本页 swapin，
 *     引擎不做分配以外的事情）；
 *   · IF=0 遇到需要睡眠时返回 -EAGAIN（不睡眠）。
 * 返回：0 可重查/已就绪；负 errno 错误（-EFAULT/-EIO/-ENOMEM/-EBUSY/-EAGAIN）。 */
int ummu_host_wait_page_ready(content_host_t* host, uint64_t off);

/* 零分配 unmap-first 收敛 helper（内部使用）：对 host 偏移区间内目标 chunk
 * 反复 `ummu_host_unmap_range_filtered(..., filter)` 直到无 PTE 可清且
 * map_count 收敛到 0（调用方不持 host.lock；阶段6 用 R1 快照保活跨多 AS，
 * 每次 ACK 后复核绑定版本/ chunk 身份与 map_count；有限轮未收敛返回 -EBUSY）。 */
int ummu_host_unmap_first(content_host_t* host, uint64_t off_lo,
                          uint64_t off_hi, ummu_unmap_chunk_filter_t filter);

/* bind 支持子窗口：binding 覆盖 [vbase, vbase+bytes) ⊂ interval，
 * 对应 host 窗口 [host_off, host_off+bytes) 由 host->ops->range_ok 校验，
 * 失败后再尝试可选的 range_page_ok（D1/R-01：inode host 的页粒度窗口
 * 校验，不按 i_size 截断；缺省回退 host->window_size）。
 * 调用方持 process_vm_table 写锁。先对 host 取一个绑定引用（host_ref），再做
 * range_ok 窗口校验（避免校验后、取引用前宿主被销毁的 UAF 窗口）；任何失败
 * 逆序回滚（unref，归零则锁外 release）。成功时该绑定引用计入宿主权威计数
 * （inode 即统一计数 i_count）。
 * 返回：
 *   0        绑定成功（host 权威计数 +1，节点挂入两条链）
 *   -EINVAL  参数非法/未初始化/vbase 或 host_off 未页对齐/超出 interval 或
 *            host 窗口（含 range_page_ok 拒绝）/vbase 重复/宿主引用获取失败
 *   -ENOMEM  binding 节点分配失败
 * 失败副作用：全部回滚，无残留节点/引用；不修改 interval/host。 */
int ummu_bind(ummu_interval_t* iv, content_host_t* host,
              uint64_t vbase, uint64_t bytes, uint64_t host_off);

/* 摘除单个 binding：interval 链 → proxy rmap → delete node → ref--；
 * ref 归零则释放 proxy。调用方持 process_vm_table 写锁。
 * 返回：
 *   0        成功（节点已摘除并释放）
 *   -EINVAL  node 空 / refcount 下溢 / 归零时缺 release 回调
 * 失败副作用：-EINVAL 下溢/缺回调时节点已摘除并 delete，不再持有引用。 */
int ummu_unbind_node(binding_t* node);

/* 摘除 interval 的全部 binding（逐个走 ummu_unbind_node），不再在 interval 内
 * 收集 proxy 去 destroy——释放只由 refcount 归零触发。
 * 返回：0 成功（bindings 清空）；-EINVAL iv 空或某个 unbind_node 报错
 * （该报错会被回传，剩余绑定可能未继续摘除）。 */
int ummu_unbind_all(ummu_interval_t* iv);

/* interval 切分：在页对齐的 X（iv->vbase < X < iv->vend）处一分为二。
 * 右半继承 prot / fault / owner_slot 并插入 owner_slot；vbase >= X 的 binding
 * 移到右半，跨 X 的 binding 切成两个节点（共享 proxy，绑定引用各 +1）。
 * 返回：
 *   0        成功，*out_right 为右半 interval
 *   -EINVAL  参数非法 / X 非页对齐或不在 (vbase, vend) / owner_slot 插入失败
 *   -ENOMEM  interval 或 binding 分配失败
 * 失败副作用：已做的搬移/切分逆序回滚，interval 树与两条链保持原状；
 * 失败时 *out_right 置 nullptr。调用方持 vm 写锁。 */
int ummu_interval_split(ummu_interval_t* iv, uint64_t X,
                        ummu_interval_t** out_right);

/* 空洞清扫：按 host.rmap 的窗口并集求 [0, window_size) 的补集，把落在
 * 补集里（孤儿）的 chunk 从 pages 擦除并回收：
 *   · CONTENT_ANON：释放匿名物理帧 + delete 记录 + 回扣 anon obs；
 *   · CONTENT_PRIVATE_FILE：释放私有物理帧（仅 RESIDENT）+ delete 记录
 *     （不做 tmpfs 计费、不回扣 anon obs）；
 *   · CONTENT_INODE：共享页缓存，不动任何 chunk（直接返回）。
 * 复杂度：按单调 cursor 单遍扫描 pages，每 chunk 每次 sweep 最多访问一次；
 * 锁内收集/摘链，锁外 ummu_chunk_release，不持 host.lock 调 FPA/AS/睡眠。 */
void ummu_proxy_sweep_holes(content_host_t* host);

/* 拆一段 interval：ummu_unbind_all（各绑定 ref--，归零者释放）+ destroy interval。
 * 调用方必须先撤掉该 interval 的 PTE；本函数不碰页表。
 * 返回：0 成功（iv 已释放）；-EINVAL iv 空 / unbind 出错（iv 可能保留）；
 * -EBUSY destroy 时 bindings 非空（异常路径）。失败副作用：见错误语义。 */
int ummu_interval_teardown(ummu_interval_t* iv);

/* 拆一段 interval，并对「因仍被别的 interval 绑定而存活」的共享 proxy 立刻
 * 做空洞清扫（ummu_proxy_sweep_holes），把本次 unbind 产生的孤儿页释放。
 *
 * 为什么需要单独一个入口：ummu_interval_teardown 是进程收尸用的整体销毁，
 * 共享 proxy 的孤儿页由最后持有者的 teardown 顺带处理；而部分 munmap / brk
 * 收缩删掉的只是 proxy 的一个子窗口，proxy 本身还活着，必须在解绑后立即
 * sweep（草案 §6 / §7.5），否则孤儿页要等到进程退出才回收。
 *
 * 存活判定在 unbind 之前做快照：对本 interval 内每个唯一宿主取临时引用
 * （ummu_host_get，host.lock 内原子原子化防止并发释放 UAF）；unbind 后
 * 若引用计数仍大于该临时引用（还有外部绑定/引用）则 sweep，最后归还临时
 * 引用（归零由 release 在锁外整体回收）。
 * 调用方必须先撤掉该 interval 的 PTE；若 interval 仍挂在 vm 表中，调用
 * 方必须持 vm 写锁调用；若已从 vm 表摘除且无其他路径可再取得它，则可
 * 在释放 vm 写锁后调用（本函数只取 host.lock / ummu_host_* 等叶锁，不取
 * vm 锁，也不得在持 IF=0 自旋锁的长临界区内做大规模清扫）。
 * 返回：0 成功（iv 已释放）；-EINVAL iv 空 / unbind 出错；-EBUSY destroy
 * 时 bindings 非空。失败副作用：同 ummu_interval_teardown（unbind 失败时
 * 不 sweep、不 destroy，调用方保留 iv）。 */
int ummu_interval_teardown_sweep(ummu_interval_t* iv);

/* ════════════════════════════════════════════════════════════════════════
 * 设计约束 / 待拍板（与 git log 同步，不在此复述完整推理）
 *
 * 1. rmap 两段式：proxy.rmap 只解「虚拟侧反查」。刷 TLB 必须
 *      持 proxy.lock 收集 → 放锁 → 逐 AddressSpace 持锁 invalidate，
 *    否则与 process_vm_table.lock 逆序。
 *
 * 2. COW / fork 的共享页（必须为多进程准备好，但操作可推迟到 E2）：
 *    本文件按「一页一 owner」建模。fork 时父子共享同一 proxy（refcount++），
 *    写缺页再决定：
 *      A. 页粒度 clone-proxy：把该页抽成私有 anon proxy，重绑子区间；
 *      B. 薄共享页身份：chunk.real_address 升级为 shared_page_t*（refcount +
 *         chunk 链），按需创建、refcount→0 销毁——它不是全局 mem_map。
 *    二选一未定；选 B 时只改 chunk 的 real_address 形状，proxy.rmap 不变。
 *
 * 3. paddr → owner（按 paddr 反查）**只有两类路径需要**：
 *      · RAS：MCE / hwpoison（事件只给 paddr）；
 *      · DMA / pin / IOMMU / hotplug / compaction（设备或硬件按物理地址发起）。
 *    缺页 / COW / munmap / 对象驱动回收 / swap 都走 vaddr→proxy→chunk 或
 *    chunk→proxy，**不需要** paddr→owner。因此 BAR 仅做寄存器 peek/poke
 *    （无 DMA）时零负担；一旦让设备对用户页 DMA，才引入「只覆盖 pinned 页」
 *    的小索引（chunk.pin_count 即钩子），不要复活全局 mem_map。
 *
 * 4. pin 语义：pin_count > 0 的页不许迁移/回收/换出；fork-COW 遇到可能被
 *    DMA pin 的匿名页必须立即复制（Linux 同款判据：maybe_dma_pinned）。
 * ════════════════════════════════════════════════════════════════════════ */
