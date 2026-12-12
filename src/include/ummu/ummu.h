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
 *          └ proxy_node_t  绑定：虚拟子窗 → mem_access_proxy_t
 *   mem_access_proxy_t  映射对象（≈ vm_object / address_space）
 *     ├ pages           窗口内页记录（chunk，按 in_window_off）
 *     └ rmap            反查：谁绑定了我（proxy_node_t 反向链）
 *
 * 文件划分（按语义）：
 *   chunk.h              chunk / ummu_chunk_state_t
 *   fault.h              #PF upcall 契约（ummu_fault_ctx_t / noreturn handler）
 *   proxy.h              proxy_node_t（绑定）+ mem_access_proxy_t（映射对象）
 *   proxy_pool.h         proxy 全局固定槽池
 *   interval.h           ummu_interval_t（VMA）
 *   process_vm_table.h   每进程 VMA 表 + vaddr 查找
 *   ummu.h（本文件）      伞头 + 架构/纪律说明
 *
 * 【不变量】(proxy 中心模型的根)
 *   稳定时刻，一张物理页只被一个 chunk 拥有；
 *   共享 = 多个 proxy_node_t 绑定同一个 proxy，而不是多个 chunk 指向同一 paddr。
 *   依附结论：rmap 的虚拟侧 = 遍历 proxy.rmap；无需全局 mem_map。
 *
 * 【容器选择】
 *   · pages  —— 拥有式 RBTree<chunk>：节点由树在 proxy.lock 临界区内
 *                new/delete，chunk 是**堆对象**（不是嵌在别处的 POD）。
 *                依据 Docs/LockDiscipline.md §3.4.1「受控例外」：红黑树 insert
 *                的旋转与节点分配必须原子，允许在**已关中断**的自旋锁临界区内
 *                operator new / kalloc，但取锁必须用 irq-save guard（先关中断
 *                再上锁），否则 __wrapped_heap_alloc 的 interrupt_guard 会把中断
 *                开回来、表锁还握着。
 *   · intervals —— 拥有式 RBTree<ummu_interval_t*>：树逐次分配节点（逐节点
 *                分配）；树只存 interval 指针，interval 对象本身堆分配
 *                （kpoolmemmgr）。所以 ummu_interval_t 不内嵌树节点，也不要求
 *                可拷贝（其 bindings 是不可拷贝的侵入链表）。
 *   · bindings / rmap —— 侵入式 ListIntrusive：proxy_node_t 在锁外分配好后，
 *                锁内只做 link/unlink。
 *   · proxy —— 全局**固定槽池**（proxy_pool_t：位图 + 空闲链 + generation +
 *                used-list）。共享性高、kswapd 需要全局遍历，所以不做逐个 new，
 *                也不在运行时 realloc 搬移。容量先固定上限
 *                （UMMU_PROXY_POOL_CAPACITY），FPA exact 一次性分配。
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
 *   process_vm_table.lock  >  mem_access_proxy_t.lock
 *   取 proxy.lock 必须用 spinlock_interrupt_about_guard（先关中断再上锁）——
 *   pages.insert 会在临界区内 new，必须满足 §3.4.1 条件 1「入口 IF 已为 0」。
 *   反查必须两段式：
 *     持 proxy.lock 收集 (AddressSpace*, vaddr) → 放锁 → 逐 AS 持锁刷 TLB。
 *   禁止在持 proxy.lock 时去拿 AS.lock（逆序死锁）。
 *
 * 【构造纪律】宪法 §3.4：mem_access_proxy_t / process_vm_table / ummu_interval_t
 *   都含非平凡成员（RBTreeIntrusive / ListIntrusive）。落在 FPA 页、BSS、原始内存
 *   上时必须 placement new（`new (p) T()`），禁止 ksetmem/memset 清零。
 * ════════════════════════════════════════════════════════════════════════ */

#include "ummu/chunk.h"
#include "ummu/fault.h"
#include "ummu/proxy.h"
#include "ummu/proxy_pool.h"
#include "ummu/interval.h"
#include "ummu/process_vm_table.h"

#include <abi/os_error_definitions.h>   // KURD_t

/* ════════════════════════════════════════════════════════════════════════
 * ummu.cpp 可链接实体接口（v0.0.0）
 *
 * 页表 PTE 仍由 AddressSpace 写；本层只做 interval / proxy / binding 元数据。
 * 所有 `KURD_t&` 输出参数在失败时返回 error_kurd()==true 的 KURD。
 * ════════════════════════════════════════════════════════════════════════ */
KURD_t ummu_init(KURD_t& kurd);
proxy_pool_t* ummu_pool();

/* H1-b：全局 content_tree 存活链注册表的 live 计数（自检 / 将来 kswapd 遍历入口）。 */
uint32_t ummu_tree_registry_count();

ummu_interval_t* ummu_interval_create(uint64_t vbase, uint64_t npages,
                                      pgaccess prot, KURD_t& kurd);
KURD_t ummu_interval_destroy(ummu_interval_t* iv, KURD_t& kurd);

mem_access_proxy_t* ummu_proxy_blob_create(phyaddr_t blob_pbase, uint64_t bytes,
                                           KURD_t& kurd);
mem_access_proxy_t* ummu_proxy_anon_create(uint64_t npages, KURD_t& kurd);

/* 懒分配版 anon proxy：只占窗口（window_size = npages<<12），**不**分配物理页、
 * 不插 chunk；pages 保持空，物理页由 ummu_proxy_fetch_page 在缺页路径按需补。 */
mem_access_proxy_t* ummu_proxy_anon_create_lazy(uint64_t npages, KURD_t& kurd);

/* 放弃一个「非绑定」引用（创建引用 / 快照引用）。refcount 归零时按 §10 顺序
 * 释放：anon 物理页逐页 exact free → pages.clear() → 池槽归还。
 * 这是公开的唯一释放入口；ummu_proxy_destroy 退化为它的别名（旧调用点语义
 * 仍是「放弃一个创建引用」，不是「强制销毁」）。 */
KURD_t ummu_proxy_put(mem_access_proxy_t* proxy, KURD_t& kurd);
KURD_t ummu_proxy_destroy(mem_access_proxy_t* proxy, KURD_t& kurd);

/* ── H1-c：content_host 版创建 / 释放（装载模型用）──
 *
 * 每个 PT_LOAD 最多构造两个 host：
 *   · image：整页文件部分，窗口 [0, bytes)，PA = raw_pbase + off，不建 chunk；
 *   · seed ：文件后剩余部分，窗口 [0, bytes)，开头 seed_bytes 从 seed_pbase 拷来
 *            （只在 off==0 拷），其余为零页（anon 懒分配）；
 *   · zero ：纯零页（BSS / 栈），anon 懒分配。
 * 三者都经固定槽池取槽（H1-c 保持池存储；改 kemalloc 属 H1-d）。
 * 返回的是 proxy 内嵌的 host；放弃创建引用用 ummu_host_put。 */
content_host_t* ummu_host_image_create(phyaddr_t raw_pbase, uint64_t bytes,
                                       KURD_t& kurd);
content_host_t* ummu_host_seed_create(uint64_t bytes, phyaddr_t seed_pbase,
                                      uint64_t seed_bytes, KURD_t& kurd);
content_host_t* ummu_host_zero_create(uint64_t bytes, KURD_t& kurd);
KURD_t ummu_host_put(content_host_t* host, KURD_t& kurd);

/* ── 取页帮助函数（普通函数，不是回调）──
 *
 * 语义：给出 proxy 窗口内 in_window_off 这一 4K 页的物理地址与默认 cache 策略。
 *   · anon：命中 pages 直接返回；未命中则 FPA 单页 exact 分配 + 清零 + 插 chunk。
 *     真正的「挂 PTE」仍由调用方（#PF handler）经 AddressSpace 完成。
 *   · blob（FILE 且 blob_pbase != 0）：paddr = blob_pbase + in_window_off，不分配。
 *   · 其余（source_inode 非空或无背衬）：返回 NOT_SUPPORT 类 KURD（VFS 未落地）。
 *
 * 锁纪律：FPA 分配 / 清零 / inode I/O 一律不在 proxy->host.lock 内；只有 pages 树的
 *         find / insert 在 spinlock_interrupt_about_guard 临界区里。
 *
 * out_cache 只是「默认提示」（当前恒 WB），最终 PTE 的 cache 属性由
 * interval->prot 决定。
 *
 * write 目前对 anon 不参与逻辑（v0 无 COW / 无文件回写），保留给后续语义。 */
KURD_t ummu_proxy_fetch_page(mem_access_proxy_t* proxy, uint64_t in_window_off,
                             bool write, uint64_t* out_paddr,
                             cache_strategy_t* out_cache);

/* bind 支持子窗口：binding 覆盖 [vbase, vbase+bytes) ⊂ interval，
 * 对应 host 窗口 [host_off, host_off+bytes) ⊆ [0, host->window_size)。
 * 调用方持 process_vm_table 写锁。成功时对 host->proxy 增一个「绑定引用」（池锁）。 */
KURD_t ummu_bind(ummu_interval_t* iv, content_host_t* host,
                 uint64_t vbase, uint64_t bytes, uint64_t host_off,
                 KURD_t& kurd);

/* 摘除单个 binding：interval 链 → proxy rmap → delete node → ref--；
 * ref 归零则释放 proxy。调用方持 process_vm_table 写锁。 */
KURD_t ummu_unbind_node(proxy_node_t* node, KURD_t& kurd);

/* 摘除 interval 的全部 binding（逐个走 ummu_unbind_node），不再在 interval 内
 * 收集 proxy 去 destroy——释放只由 refcount 归零触发。 */
KURD_t ummu_unbind_all(ummu_interval_t* iv, KURD_t& kurd);

/* interval 切分：在页对齐的 X（iv->vbase < X < iv->vend）处一分为二。
 * 右半继承 prot / fault / owner_slot 并插入 owner_slot；vbase >= X 的 binding
 * 移到右半，跨 X 的 binding 切成两个节点（共享 proxy，绑定引用各 +1）。
 * 返回右半指针；失败返回 nullptr 并保持原状。调用方持 vm 写锁。 */
ummu_interval_t* ummu_interval_split(ummu_interval_t* iv, uint64_t X,
                                     KURD_t& kurd);

/* 空洞清扫：按 host.rmap 的窗口并集求 [0, window_size) 的补集，
 * 把落在补集里（孤儿）的 chunk 从 pages 擦除并释放 anon 物理页。
 * 文件 chunk 只丢记录、不释放背衬。 */
void ummu_proxy_sweep_holes(content_host_t* host);

/* 拆一段 interval：ummu_unbind_all（各绑定 ref--，归零者释放）+ destroy interval。
 * 调用方必须先撤掉该 interval 的 PTE；本函数不碰页表。 */
KURD_t ummu_interval_teardown(ummu_interval_t* iv, KURD_t& kurd);

/* 拆一段 interval，并对「因仍被别的 interval 绑定而存活」的共享 proxy 立刻
 * 做空洞清扫（ummu_proxy_sweep_holes），把本次 unbind 产生的孤儿页释放。
 *
 * 为什么需要单独一个入口：ummu_interval_teardown 是进程收尸用的整体销毁，
 * 共享 proxy 的孤儿页由最后持有者的 teardown 顺带处理；而部分 munmap / brk
 * 收缩删掉的只是 proxy 的一个子窗口，proxy 本身还活着，必须在解绑后立即
 * sweep（草案 §6 / §7.5），否则孤儿页要等到进程退出才回收。
 *
 * 存活判定在 unbind 之前做快照：统计本 interval 内每个 proxy 的绑定节点数，
 * 若 proxy->refcount > 该数，则解绑后它仍有外部引用、不会在 unbind 内被释放，
 * 可安全 sweep。调用方必须先撤掉该 interval 的 PTE，并持 vm 写锁。 */
KURD_t ummu_interval_teardown_sweep(ummu_interval_t* iv, KURD_t& kurd);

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
