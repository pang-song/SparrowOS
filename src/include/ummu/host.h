#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * ummu/host.h — content_host 契约、纯匿名宿主（pure_mem_t）与绑定节点（binding_t）
 *
 * content_host_t 是背衬宿主（pure_mem_t / private_file_t / Inode …）的公共
 * 头子对象，是「共享与记账的单位」；具体宿主把 content_host_t 放在偏移 0，
 * 并通过 content_host_ops 提供各自的页填充/释放/范围校验。
 * binding_t 是「虚拟子窗 → host」的一次绑定，双归属：
 *   · interval 的有序链 by_vma  （前向：vaddr → 绑定，按 vbase 升序）
 *   · host 的反查链 by_proxy    （反向：host → 所有绑定，无序）
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include <stddef.h>

#include <lib/Ktemplats.h>
#include <util/lock.h>

#include <cerrno>                   /* 标准负 errno 回调契约 */
#include "memory/memory_base.h"    /* phyaddr_t */
#include "ummu/chunk.h"
#include "ummu/content_tree.h"

struct ummu_interval_t;     /* interval.h */
class process_vm_table;     /* process_vm_table.h */
struct pure_mem_t;

/* ── 绑定节点 ──
 * 必须逐个分配（kpoolmemmgr），**绝不能放进可扩容数组**——扩容搬移会让两条
 * 侵入链的指针全部悬空。
 *
 * 0.2.3 阶段6 R1 保活/版本协议字段：
 *   · owner_vm：创建时从 interval->owner_slot 复制，之后不变（split 搬移
 *     节点不改）；host.lock 内读 owner_vm->address_space，不依赖会被 split
 *     改写的 owner_interval；
 *   · bind_id：全局单调 64 位身份/版本键（vm.lock 内分配，不复用 0）；
 *     新建节点取新 id；几何首次变更（brk 扩 binding / split 左侧缩短）或
 *     跨切点新建右节点也取新 id；快照用 bind_id 游标分批并在 TLB ACK 后
 *     复核该 id/几何仍存在。
 *   · prot：绑定时的权限模板快照（快照输出可零锁读取）。
 * 几何字段（vbase/bytes/host_off/prot/bind_id）的变更发生在持 vm.lock 写
 * 且短取 host.lock 的临界区内，供 host.lock 内的 rmap 快照原子观测。 */
struct binding_t {
    uint64_t vbase = 0;                 /* 该 proxy 窗口在 interval 里的落点 */
    uint64_t bytes = 0;                 /* 本次绑定覆盖的虚拟字节数：窗口 = [vbase, vbase+bytes) */
    uint64_t host_off = 0;             /* 从 host 窗口哪个偏移起映射（子窗口绑定；I3） */
    uint64_t bind_id = 0;              /* 全局单调身份/版本键（0=未初始化，不复用） */
    content_host_t* host = nullptr;     /* H1-c：绑定指向背衬层，不再直指 proxy */
    process_vm_table* owner_vm = nullptr; /* 不可变回指：提供 AddressSpace* 与回收保活 */
    ummu_interval_t* owner_interval = nullptr;    /* 回指 → process_vm_table → AddressSpace */
    pgaccess prot{};                    /* 创建时的权限模板 */
    Ktemplats::ListIntrusiveNode by_vma{};        /* 值初始化：linked=false */
    Ktemplats::ListIntrusiveNode by_proxy{};
};

struct binding_vma_hooks {
    static Ktemplats::ListIntrusiveNode& node(binding_t& n) { return n.by_vma; }
    static binding_t& owner(Ktemplats::ListIntrusiveNode& x) {
        return *reinterpret_cast<binding_t*>(
            reinterpret_cast<char*>(&x) - offsetof(binding_t, by_vma));
    }
};
struct binding_rmap_hooks {
    static Ktemplats::ListIntrusiveNode& node(binding_t& n) { return n.by_proxy; }
    static binding_t& owner(Ktemplats::ListIntrusiveNode& x) {
        return *reinterpret_cast<binding_t*>(
            reinterpret_cast<char*>(&x) - offsetof(binding_t, by_proxy));
    }
};

inline int binding_vbase_cmp(const binding_t& a, const binding_t& b)
{
    if (a.vbase < b.vbase) return -1;
    if (a.vbase > b.vbase) return 1;
    return 0;
}

using ummu_binding_list_t = Ktemplats::ListIntrusive<binding_t, binding_vma_hooks>;
using ummu_rmap_list_t    = Ktemplats::ListIntrusive<binding_t, binding_rmap_hooks>;

/* ── canonical host 种类（与 content_tree_draft.md §3/§8 对齐）──
 * 数值固定、不得重排；VFS 等其它层直接引用这里，不再自造 klass 常量。 */
enum content_class_t : uint8_t {
    CONTENT_ANON         = 0,  // pure_mem_t：无文件背衬纯匿名
    CONTENT_PRIVATE_FILE = 1,  // private_file_t：有 inode 背衬的私有写段/私有尾页
    CONTENT_INODE        = 2,  // inode_t：文件页缓存（tmpfs / RavenFS）
    CONTENT_BLOCK        = 3,  // 块设备窗口（后续）
};

/* ── 树级回收结果（mem_wiring 出参；content_tree_draft §3/§9）──
 * reclaimed_pages 按 4K 页折算（含 2^order 多页 chunk），严格 <= budget_pages；
 * scanned_chunks 为本轮检查过的 chunk 数（大而 reclaimed_pages==0 = 空转树，
 * 外部据此跳过并推进 per-tree CLOCK 游标，见 content_tree::clock_cursor_off）。 */
struct content_mem_wiring_result {
    uint32_t reclaimed_pages = 0;
    uint32_t scanned_chunks  = 0;
};

/* ── content host（H1-b：从 proxy 里抽出的背衬/共享/反查层）──
 *
 * ops 是函数指针表（非虚函数，禁 RTTI）。必填 chunk_load_or_found /
 * release / range_ok 三个成员；末尾按需追加可选能力（range_page_ok /
 * sync / evict / mem_wiring 等），旧初始化兼容。
 *
 * chunk_load_or_found 语义（2026-12-13 起）：**get-or-fill + pin**。
 *   · 返回 0：成功，*out 填页索引里的 chunk 记录，并已对 chunk->pin_count +1。
 *   · 返回负 errno：失败，*out 置 nullptr；**不产生 pin**，调用方无需消费。
 *     -EINVAL      h/out 空、off 未 4K 对齐或越界/参数非法
 *     -EFAULT      页未 backing（非驻留/不可映射）
 *     -ENOMEM      页/记录分配失败
 *     -EOPNOTSUPP  宿主不支持该操作
 *     -EIO         底层读页失败
 *   · out 不得为 nullptr；off 必须 4K 对齐；成功时不存在 *out 为空。
 *   · 成功返回的 pin 必须由调用方在 PTE 写好之后经 ummu_chunk_map /
 *     ummu_chunk_put 消费一次（同时补 map_count），失败路径同样要消费。
 *   · pin 的目标是「映射窗口内不许换出/回收」，所以调用方可以**不持
 *     host.lock** 去写页表（避免 host.lock → AddressSpace::lock 的新锁序）。
 *   · 装 PTE / map_count 记账仍归 UMMU / #PF（content_tree_draft.md C11）。
 */
struct content_host_ops {
    int (*chunk_load_or_found)(content_host_t* h, uint64_t off, chunk** out);

    /* host.refcount 归零时的释放钩子，必须由具体宿主提供（违约则归零
     * 时无法回收）。调用发生在 host.lock 释放之后（锁外），回调不得反向
     * 重入 host.lock。语义：
     *   · pure_mem_t / private_file_t：清树、摘存活链、释放物理帧/swap 槽、
     *     释放宿主对象（各自 refcount 指向自身 own_refcount）；
     *   · inode_t / bdev inode：不能 delete inode（i_count 是 VFS/UMMU 共用
     *     计数，host.refcount 指向 &ino->i_count），只通知 VFS 做销毁检查
     *     （vfs_inode_try_destroy；见 uelf_three_host_lazy_load_draft.md §5.5 /
     *     D8 与 vfs_types.h「inode 销毁公共不变量」）。 */
    void (*release)(content_host_t* h);

    /* 宿主自己的窗口范围校验：off + len 是否落在本宿主的有效窗口内。
     * nullptr 表示按 host.window_size 校验。pure_mem_t / private_file_t
     * 使用固定 window_size；inode_t 忽略 window_size 按 i_size 快照校验
     * （H-2 实现）。ummu_bind 的 I3 优先走本回调。 */
    bool (*range_ok)(content_host_t* h, uint64_t off, uint64_t len);

    /* 可选页粒度窗口校验（D1 / R-01，放在结构体末尾保持旧初始化兼容）：
     * ummu_bind 先走 range_ok，失败后再尝试本回调（存在时）。
     * 仅 inode host 提供：只校验 off 页对齐与 off+len 无溢出，**不按 i_size
     * 截断窗口**（D7：允许映射最后部分页/超过文件最后页；越 EOF 页由
     * chunk_load_or_found 在缺页时拒绝）。private_file_t 不提供（仍走自身
     * window_size 的 range_ok）。 */
    bool (*range_page_ok)(content_host_t* h, uint64_t off, uint64_t len);

    /* 可选：只查现成 RESIDENT chunk 并 pin（放在结构体末尾保持旧初始化兼容）。
     * 语义（S1 MAP_SHARED 提前映射）：
     *   · 只接受 `state() == ummu::chunk_state::resident && real_address != 0`；
     *     洞 / 非驻留 / BORROWED 返回 -EFAULT（*out=nullptr）；
     *   · -EINVAL：h/out 空、off 未对齐/越界；
     *   · 绝不分配新页、不读盘、不触发 page_miss_alloc / readpage_paddr / swap-in；
     *   · 成功（0）返回已 pin 的 chunk，调用方必须消费一次（ummu_chunk_map 或
     *     ummu_chunk_put(..., 0)）；失败不产生 pin；
     *   · 调用方不得持 host.lock；实现内部只做短锁查找/pin；
     *   · 槽为 nullptr = 宿主不支持该可选能力（调用方按 miss/不支持降级）。 */
    int (*chunk_lookup_resident)(content_host_t* h, uint64_t off, chunk** out);

    /* 可选：只读私有文件借用加载（S3a，放在末尾保持旧初始化兼容）。
     * 仅当 VMA/请求为只读时由 ummu_faultin_page 优先调用；槽为空回退到
     * chunk_load_or_found。语义同 chunk_load_or_found（get-or-fill + pin，
     * 返回 0 / 负 errno 且错误集合同该槽），但满足「整页 file_bytes 且源
     * inode RESIDENT order=0」时可创建 BORROWED alias（不分配私有帧）。
     * 可写 VMA 不调用本槽。 */
    int (*chunk_load_or_found_ro)(content_host_t* h, uint64_t off, chunk** out);

    /* 可选：退休一个已从宿主树摘下的 BORROWED alias 记录（S3a）。
     * 实现负责按协议归还源 chunk borrow_count 并 delete c，绝不 FPA free
     * 源物理帧；锁外调用（调用方已释放 host.lock）。旧 host 为 nullptr 时
     * 通用路径只 delete 记录（同样不 free）。 */
    void (*retire_borrowed)(content_host_t* h, chunk* c);

    /* 可选：私有页写时 CoW（S3b，放在末尾保持旧初始化兼容）。
     * 仅 CONTENT_PRIVATE_FILE 需要：把 off 处的借用页/未建页变成私有自有页。
     *   · 命中 owned RESIDENT：pin++ 返回现有 chunk（不分配/不复制）；
     *   · 命中 BORROWED alias：锁外分配私有帧、从源 resident paddr（或
     *     vfs_inode_read_kernel 兜底）复制内容，锁序
     *     i_lock(source) > source.host.lock > private.host.lock 提交替换
     *     alias → owned RESIDENT，源 borrow_count--；
     *   · 未命中（P=0,W=1 直写）：直接从源 resident paddr / read_kernel 播种
     *     私有帧并插入 owned RESIDENT；不强制先建 alias。
     * 返回 0 时 *out 为已 pin（pin_count>=1）的新/现有 owned chunk，由调用方
     * 映射并消费一次 pin；返回负 errno（-EINVAL 参数非法 / -EFAULT 未 backing /
     * -ENOMEM 分配失败 / -EIO 读源失败 / -EOPNOTSUPP 不支持）时 *out=nullptr，
     * 不产生 pin、不泄漏帧。
     * 调用方不得持 host.lock；内部可分配/复制/读源（不得持任何 host.lock）。 */
    int (*chunk_cow_break)(content_host_t* h, uint64_t off, chunk** out);

    /* 可选：BORROWED alias 的 PTE 映射提交门（S4 源失效竞态修复，放在末尾
     * 保持旧初始化兼容）。ummu_faultin_page 对 BORROWED chunk 走两段式：
     *   enable_low_half_vm_interval 写 PTE → 调本回调提交 map_count/pin。
     * 实现需在 host.lock 内原子复核：
     *   · alias 仍在宿主树（find(off) == c）且 state==BORROWED/源仍有效；
     *   · 源失效借闸（如 private_file 的 source_inode->i_borrow_hold）未关。
     * 成立：map_count += pte_new、pin_count--，返回 true（消费 pin）；
     * 不成立：不改 map_count/pin，返回 false；调用方必须撤销刚写的 PTE
     * （disable + TLB 失效）并自行 ummu_chunk_put(h, c, 0)，然后重试补页。
     * 这样 punch/truncate 的 filtered unmap 之后不会再落下新的 BORROWED PTE，
     * 也不会在 alias 已被源失效摘除/归还 borrow 后继续映射旧源帧。 */
    bool (*borrow_map_commit)(content_host_t* h, chunk* c, uint64_t pte_new);

    /* 可选：chunk 刚以可写 PTE 映射进某 AddressSpace 时通知宿主（0.2.2.5
     * D0-1「首次 writable 映射/写」路径；放在末尾保持旧初始化兼容）。
     *   · off   —— 本次映射起始页在宿主窗口内的字节偏移（4K 对齐；chunk 已
     *               去自描述化，不能从 chunk 反推偏移，必须由调用方显式传）；
     *   · c     —— 刚映射的 chunk 真身；调用时调用方仍持有该 chunk 的 pin，
     *               回调期间对象不会消失；
     *   · pages —— 本次以可写 PTE 建立/刷新的 4K 页数。
     * 调用上下文：ummu_chunk_map 在 AddressSpace 写锁释放之后、ummu_chunk_put
     * 解除 pin 之前调用；调用方不持 host.lock/i_lock/vm.lock/AS 锁，线程态
     * 可睡眠上下文（#PF priv shadow / SHADOW syscall）。回调实现只允许短取
     * host.lock 置状态位（如 kDirty），不得反向调 AddressSpace / 发 IPI /
     * 睡眠 / 持有 host.lock 跨调用；不得释放 chunk 或物理帧。
     * 未提供（nullptr）= 零行为变化，既有 tmpfs/private CoW 不受影响。 */
    void (*note_writable_map)(content_host_t* h, uint64_t off, chunk* c,
                              uint64_t pages);

    /* 可选：回写/回收钩子（0.2.2.5 §3.2，放在末尾保持旧初始化兼容）。
     *
     * sync(h, off, c) —— 把 off 处这一块 chunk（off 为 page_index key / chunk
     * 基址）写回背衬。调用上下文契约：
     *   · 调用方**不持 host.lock / i_lock / vm.lock / AddressSpace::lock**，
     *     处于可睡眠上下文（SHADOW syscall / 线程态 IF=1）；
     *   · 调用方已按回写协议清 kDirty、经 chunk_dma_begin 置 kOnDma(+dma_gen)
     *     并 pin_count++，c 在回调期间不会被释放/换出；
     *   · 回调只做块 I/O 与页内容写出，不得释放 chunk/物理帧、不得反向重入
     *     调用方的批次驱动；可从回调内短取 host.lock 做状态查询，但不得持锁
     *     跨 I/O；
     *   · 返回 0 成功；返回负 errno（-EINVAL 参数非法 / -EFAULT 未 backing /
     *     -ENOMEM 分配失败 / -EIO 写回失败）时由调用方在回锁后经
     *     chunk_dma_end 清 kOnDma、恢复 kDirty 并还 pin；成功则只清
     *     kOnDma/pin_count（不动 I/O 期间新置的 kDirty）。
     *   · nullptr = 宿主无回写能力（旧 ops 零行为变化）。
     */
    int (*sync)(content_host_t* h, uint64_t off, chunk* c);

    /* 可选：回收 off 处这一块 chunk（0.2.2.5 只提供实现与宿主测试，不启动
     * 后台驱逐循环）。
     * TODO(0.2.3 阶段 5 收口)：旧单 chunk evict 槽与树级 mem_wiring / 文件页
     * drop 语义重叠，不再作为 kswapd 的树级分派入口；停留在阶段 5 迁移
     * bdev/VFS 调用者后再删除或降为 mem_wiring 内部 helper。现阶段保留，
     * 既有 bdev/宿主测试仍调用它。
     *   · 调用方不持 host.lock，可睡眠；kOnDma / pin_count!=0 / BORROWED
     *     等不可回收情形应拒绝且不得改变树/帧；
     *   · 干净页：锁内从 page_index 摘除，锁外释放帧（FPA exact）并 delete；
     *   · 脏页：先按 sync 协议回写，成功后再丢弃；写回失败不得先丢帧/破坏
     *     数据（R-09 顺序）；
     *   · 返回 0 成功（含不存在/已丢弃等幂等空操作）；负 errno 拒绝：
     *     -EINVAL 参数非法 / -EFAULT 未 backing 或不可回收（BORROWED/非驻留等）
     *     / -EOPNOTSUPP 无回写能力 / -EIO 回写失败；失败必须保持树/帧不变。
     *   · 释放帧沿用 FreePagesAllocator::free(pa, bytes, exact=true)；锁内
     *     禁止调用 FPA / 分配 / AddressSpace / 睡眠。
     *   · nullptr = 宿主不支持驱逐。 */
    int (*evict)(content_host_t* h, uint64_t off, chunk* c);

    /* 可选（0.2.3 阶段 2 接口骨架；阶段 5 各宿主按 policy 实现）：
     * 树级回收唯一外部驱动入口（content_tree_draft §9 / swap_design §9）。
     * 调用方（kswapd / 压力驱动）只安排压力/预算/生命周期与外围锁/读写
     * 信号量；回调内部用公共 CLOCK helper 按 tree.reclaim_policy + 本宿主
     * eligibility 选 victim，单页动作走 sync+drop 或 swap-out。
     *
     * 契约：
     *   · 调用方**不持 host.lock / i_lock / vm.lock / AddressSpace::lock**，
     *     线程态 IF=1、可睡眠；回调内不得持 host.lock 跨 I/O/睡眠/分配，
     *     也不得发 IPI/等待 shootdown（TLB 失效由外部线程态/公共 helper 走
     *     既有两段式）。host/out 空返回 -EINVAL，且不修改 *out；out 可为
     *     非空但 budget_pages==0 的幂等空操作（返回 0，out 清零）。
     *   · eligibility：跳过 state==BORROWED 的别名记录本身；任何宿主都跳过
     *     pin_count>0、在途 kOnDma、FAULTING；不按 map_count 跳过（映射页
     *     走 unmap-first + 同步 shootdown）。源页 borrow_count>0 在 swapout
     *     候选中最后尝试。swapout 无槽页保持 RESIDENT、不产生半换出。
     *   · 预算：一次调用最多回收 budget_pages 个 4K 页（多页 chunk 按
     *     2^order 折算；整块回收须 <= 剩余预算，否则跳过/留到下一批）。
     *   · 返回 0 成功（含部分回收；实际量写 out->reclaimed_pages，且
     *     0 <= out->reclaimed_pages <= budget_pages）；out 总是被写入
     *     （含空转/跳过/部分失败时的已回收量）。
     *   · 失败返回负标准 errno（不回滚已成功回收页，可在 out 中读到部分量）：
     *       -EINVAL    h/out 空或 policy/参数非法
     *       -ENOMEM    swap 槽/帧等真实不足（相关页保持 RESIDENT，可重试）
     *       -EBUSY     瞬时资源/池占用或锁竞争（外部可排空/重试）
     *       -EIO       写回/读盘/I/O 或 TLB 失效失败（已回写/回收部分保留）
     *       -EOPNOTSUPP policy/宿主能力不支持（如 policy=writeback_drop 但
     *                  sync 缺失；不得默默当 swapout 或丢弃脏数据）
     *     失败副作用：绝不得破坏 chunk 状态不变量或泄漏槽/帧；per-single-page
     *     失败（无槽/写回失败）优先保留原状态并记入部分结果，只有整树级/
     *     基础设施错误才返回上述负 errno。
     *   · nullptr = 宿主尚未提供树级回收入口（阶段 2 既有宿主仍 nullptr；
     *     阶段 5 按 reclaim_policy 补齐）。 */
    int (*mem_wiring)(content_host_t* h, uint32_t budget_pages,
                      content_mem_wiring_result* out);

    /* 可选：`swapout` 树回收源页前解除只读借用 alias（0.2.3 阶段 5/6）。
     * 仅被 private_file_t BORROWED alias 引用的源 host（inode_t：tmpfs /
     * RavenFS）需要实现：
     *   · 覆盖 [off_lo, off_hi) 的源 inode 页，先关借闸（阻止新 alias 建立），
     *     调现有 `vfs_private_invalidate_borrowed_range` 撤 alias 映射/归还
     *     borrow_count；**闸门保持到源 chunk 的 kOnDma latch 建立之后**才释放
     *     （阶段6：避免「借闸释放 → 换出 latch 建立」窗口里新建 alias 指向
     *     即将换出的源帧）；新 alias 建立路径同时复核源 chunk !kOnDma；
     *   · 成功返回 0 且 *out_dma_gen != 0：宿主已在源 host.lock 内复核 chunk
     *     仍 RESIDENT/pin==0/borrow_count==0 并完成 chunk_dma_begin（kOnDma +
     *     pin++），调用方必须沿用该 latch 完成 unmap-first 与 latched swapout；
     *     latch 失败/仍有 orphan pin 时返回负 errno（不遗留 latch）；
     *   · 调用方不持 host.lock，线程态 IF=1，可睡眠/做页表 tlb shootdown；
     *   · nullptr = 宿主不支持解除借用（若发现源页 borrow_count>0，回收路径
     *     保守跳过该页，不换出）。 */
    int (*reclaim_unborrow)(content_host_t* h, uint64_t off_lo, uint64_t off_hi,
                            uint32_t* out_dma_gen);

    /* 可选 S4：detached BORROWED alias 挂起表查询/认领（仅 private_file_t
     * 提供；调用方必须已持 host->lock）。参数 c 只作指针值身份，不解引用
     * （可能来自并发退休后的 stale 快照）。
     *   · borrowed_pending_find_locked：返回挂起表中与 c 同一指针的存活
     *     chunk*；不在表中返回 nullptr。
     *   · borrowed_pending_claim_locked：命中挂起表且 pin_count==0 &&
     *     map_count==0 时，一次性摘表并清 kDetached，返回 c 所有权（调用方
     *     锁外 retire/delete）；否则 nullptr。 */
    chunk* (*borrowed_pending_find_locked)(content_host_t* h, const chunk* c);
    chunk* (*borrowed_pending_claim_locked)(content_host_t* h, const chunk* c);
};

struct content_host_t {
    /* 不持有 content_tree 指针：树由**具体宿主自己内联**并由宿主自己管理
     * 生命周期（pure_mem_t::tree / private_file_t::tree / inode_t::tree）。
     * base 只保留所有宿主共用的映射 / 引用计数面；非页背衬 host 没有树
     * （BAR/GOP 之类，§5 C8）。
     *
     * 所有页背衬宿主都遵守同一布局约定（各自头文件 static_assert 兜底）：
     * `content_tree tree` 紧跟 `content_host_t host` 内联（偏移
     * sizeof(content_host_t)）。消费侧需要只读遍历「任意宿主」的 resident
     * chunk（teardown / syscall）时，一律经下面的 content_host_tree() 取树，
     * 不得回投成 pure_mem_t。 */
    uint64_t               window_size = 0;
    ummu_rmap_list_t      rmap;
    /* 权威引用计数**指针**（2026-12-22 9C-IV 根治法）：不再内嵌独立计数器，
     * 而是指向具体宿主的真实计数器，使 UMMU 引用与宿主自身引用共用同一个
     * 生命周期计数：
     *   · INODE/BLOCK（inode_t）→ `&ino->i_count`（VFS/UMMU 唯一计数）；
     *   · pure_mem_t / private_file_t → 各自结构体内的 `own_refcount`。
     * 必须在宿主 publish / 对外可见之前绑定非空；访问一律经 host_refcount_load
     * 或原子操作，禁止绕过指针写本字段。 */
    uint64_t*              refcount = nullptr;
    content_class_t        klass = CONTENT_ANON;
    /* swapin/帧分配口径（2026-12-21 设计方定，swap_design §14）：
     * swapin_async 按此字段填页状态，不从 class 猜；pure_mem/private 默认
     * user_anonymous，文件/inode 宿主（tmpfs/RavenFS/bdev inode）在创建时
     * 置 user_file。当前阶段只落字段与默认值，尚未接 swap 引擎。 */
    page_state_t           page_state = page_state_t::user_anonymous;
    /* 销毁闸门（保护：host.lock）：vfs_inode_try_destroy 置 I_FREEING 的同一
     * host.lock 临界区内置 1；此后 host_ref/kswapd 树快照的 0→1 回升全部拒绝，
     * 封死 INODE/BLOCK 在 unpublish 之前的 refcount 0→1 UAF 窗口。 */
    uint8_t                dying = 0;
    const content_host_ops* ops = nullptr;
    spinlock_cpp_t         lock;             /* H1 单锁：保护宿主内联树的 pages + rmap + window_size */
};

/* 读取宿主权威计数（refcount 指针绑定后）；未绑定/空宿主返回 0。
 * 供诊断、unbind 存活判定与防御性检查使用；增减必须走 host_ref/host_unref
 * 或 VFS 侧原子操作（针对 INODE/BLOCK 同一计数）。 */
inline uint64_t host_refcount_load(const content_host_t* h) noexcept
{
    if (h == nullptr || h->refcount == nullptr) return 0;
    return __atomic_load_n(h->refcount, __ATOMIC_ACQUIRE);
}

/* 通用宿主页树访问（H-5）：按「host 偏移 0、tree 紧跟其后」的布局约定取树。
 * 只依赖 content_host_t 的尺寸；pure_mem_t / private_file_t / inode_t 各自用
 * static_assert(offsetof(T, tree) == sizeof(content_host_t)) 兜底。调用方持有
 * host->lock 时只读遍历 pages（for_each），不分配、不睡眠。 */
inline content_tree* content_host_tree(content_host_t* h) noexcept
{
    return reinterpret_cast<content_tree*>(
        reinterpret_cast<char*>(h) + sizeof(content_host_t));
}
inline const content_tree* content_host_tree(const content_host_t* h) noexcept
{
    return reinterpret_cast<const content_tree*>(
        reinterpret_cast<const char*>(h) + sizeof(content_host_t));
}

/* ════════════════════════════════════════════════════════════════════════
 * 宿主类型纪律（2026-12-12 设计方整改）
 *
 * content_host_t 是**宿主对象的基类**（头子对象），不是宿主持有的字段：
 * 具体宿主（pure_mem_t / private_file_t / Inode …）必须把 content_host_t
 * 放在**偏移 0**，因此 ops 回调拿到 content_host_t* 后可以第一步就
 * reinterpret_cast 回具体类型，不需要再存一个 `pure_mem_t* proxy` 反指。
 *
 * 反例（已删除）：content_host_t 里放 `pure_mem_t* proxy`——宿主是谁由字段
 * 冗余记录，多一份可失效的指针，且 Inode 之类别的宿主也得往同一字段塞自己
 * 的类型，类型语义被压成一个指针。
 *
 * 同理（2026-12-13 设计方拍板）：content_host_t **不存 `content_tree*`**。
 * 树是宿主自己的成员（v0：pure_mem_t::tree），由宿主决定分配/内联时机与
 * 挂摘分桶链表的时序；base 只保留所有宿主共用的映射/引用计数面。
 * ════════════════════════════════════════════════════════════════════════ */

/* ── 映射对象 ──
 * H-5 起 pure_mem_t 收敛为纯匿名宿主；H1 image/seed/blob/copy 过渡字段与
 * UMMU_PROXY_FILE 已删除（文件背衬归 Inode / private_file_t 宿主）。 */
enum ummu_proxy_flag_t : uint64_t {
    UMMU_PROXY_ANON   = 1ull << 0,   /* 匿名内存（无 inode） */
    UMMU_PROXY_SHARED = 1ull << 2,   /* MAP_SHARED：多绑定共享同一 paddr */
};

struct pure_mem_t {
    /* ⚠️ 必须是首成员（偏移 0）：ops 回调通过 host_as_pure_mem() 从
     * content_host_t* reinterpret_cast 回本类型。改布局会静默读错字段。 */
    content_host_t host;

    /* 宿主自己拥有的页元数据树（基类不再存 tree 指针）。
     * 它随 pure_mem_t 一起构造 / 析构；挂入全局分桶存活链的时机由
     * ummu_host_zero_create 在字段全部填好之后显式 publish（见 ummu.cpp
     * host_publish），不是一分配就可见。 */
    content_tree tree;

    uint64_t flags = 0;            /* ummu_proxy_flag_t（仅匿名） */
    /* pure_mem_t 自己的真实生命周期计数器；host.refcount 指向本字段
     * （构造/创建路径绑定，见 ummu.cpp host_alloc_raw）。 */
    uint64_t own_refcount = 0;

    pure_mem_t() = default;
    pure_mem_t(const pure_mem_t&) = delete;
    pure_mem_t& operator=(const pure_mem_t&) = delete;
};

/* 宿主基类 → pure_mem_t 的唯一合法回投。仅限 pure_mem_t 自身回调与
 * 创建/销毁路径使用；UMMU 核心通用路径与消费侧不得回投具体宿主。 */
static_assert(offsetof(pure_mem_t, host) == 0,
              "content_host_t 必须是宿主的首成员（偏移 0）");
static_assert(offsetof(pure_mem_t, tree) == sizeof(content_host_t),
              "content_tree 必须紧跟 content_host_t 内联（content_host_tree 约定）");

inline pure_mem_t* host_as_pure_mem(content_host_t* h) noexcept
{
    return reinterpret_cast<pure_mem_t*>(h);
}
inline const pure_mem_t* host_as_pure_mem(const content_host_t* h) noexcept
{
    return reinterpret_cast<const pure_mem_t*>(h);
}
