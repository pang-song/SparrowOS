/* ════════════════════════════════════════════════════════════════════════
 * scheduler/process_teardown.cpp — 用户进程资源拆除（单一实现）
 *
 * 拆分来源：release_user_process 与 process_create 的 rollback 合并。
 * 锁序：process_vm_table.lock > pure_mem_t.lock。
 *       撤 PTE 只操作页表（无 AS 级锁），不引入 vm.lock → proxy.lock 的逆序。
 * ════════════════════════════════════════════════════════════════════════ */

#include "Scheduler/process_teardown.h"

#include "Scheduler/task.h"
#include "Scheduler/task_pool.h"
#include "Scheduler/process.h"
#include "Scheduler/out_ring.h"
#include "Scheduler/scheduler_types.h"
#include "Scheduler/fpu_switch.h"   // WP2：退出前回收每任务 xstate 区

#include "ummu/ummu.h"

#include "memory/AddresSpace.h"
#include "memory/FreePagesAllocator.h"
#include "memory/all_pages_arr.h"

#include "log/printk.h"

#include "vfs/fd_table.h"   /* M3-1：收尸时排空 process::fds */
#include "vfs/view.h"       /* 0.2.0.1：收尸时归还 process::view 的引用 */

namespace {

constexpr uint64_t PAGE_SIZE_4K = 0x1000ull;

namespace fr = Scheduler::KTHREADS_EVENTS::release_user_process_results::FAIL_REASONS;

/* 记录首个失败（后续失败只打印，不覆盖首个原因）。 */
void note(process_release_report* rep, uint16_t reason, uint64_t inner_raw)
{
    if (rep == nullptr || rep->failed) return;
    rep->failed = true;
    rep->reason = reason;
    rep->inner_raw = inner_raw;
}

/* 撤掉一段 interval 对应的所有已驻留页的 PTE。
 *
 * 页的物理记录在 proxy.tree.pages（page_index_t 适配层，H1.5-c1 存 chunk*）里：
 *   · anon proxy：chunk.real_address 是匿名块基址（order>0 时覆盖 2^order 页）；
 *   · blob proxy：chunk.real_address 指向 PCB.image_pbase 的镜像页（fault 时建的 record-only chunk）。
 * 本函数只**只读**遍历（chunk& 由 page_index 交出，不 delete、不改树）。
 * 两者都必须先撤 PTE 才能释放背衬/页表；blob 背衬本身归 PCB，destroy 不碰。
 *
 * 返回首个失败 KURD；成功返回的 KURD error_kurd()==false。 */
KURD_t unmap_interval_pages(AddressSpace* as, ummu_interval_t* iv)
{
    KURD_t first_fail{};
    bool failed = false;
    if (as == nullptr) return first_fail;

    for (auto it = iv->bindings.begin(); it != iv->bindings.end(); ++it) {
        binding_t* node = &*it;
        content_host_t* h = node->host;
        if (h == nullptr) continue;

        /* chunk 迭代期间不改树，持 host.lock 只为读取稳定的页记录。
         * disable 只写 PTE + 归还空页表页，不分配、不睡眠，满足 IF=0 纪律。 */
        spinlock_interrupt_about_guard g(h->lock);
        /* v0 唯一具体宿主是 pure_mem_t：树由宿主内联，base 不存 tree 指针。 */
        host_as_pure_mem(h)->tree.pages.for_each([&](const chunk& c) {
            if (c.state != UMMU_CHUNK_RESIDENT || c.real_address == 0) return true;

            /* binding 是 proxy 的子窗口 [host_off, host_off+bytes)；
             * chunk 覆盖 [off, off + 2^order 页)。按**页粒度**求交
             * （binding.bytes 可能是页内尾巴），物理侧从 real_address 同偏移起算。 */
            const uint64_t cbytes = 4096ull << c.order;
            const uint64_t b_hi   = (node->host_off + node->bytes + 0xFFFull) & ~0xFFFull;
            uint64_t lo = (c.in_window_off > node->host_off)
                              ? c.in_window_off : node->host_off;
            uint64_t hi = (c.in_window_off + cbytes) < b_hi
                              ? (c.in_window_off + cbytes) : b_hi;
            if (hi <= lo) return true;

            uint64_t ppn    = (c.real_address + (lo - c.in_window_off)) >> 12;
            uint64_t npages = (hi - lo) >> 12;
            vaddr_t  vlo    = static_cast<vaddr_t>(
                node->vbase + (lo - node->host_off));
            /* 按 PD 边界分段清（pte_4kb 单次最多 512 项、不得跨 2 MiB PD）。 */
            while (npages > 0) {
                uint64_t seg = npages;
                const uint64_t pd_left = 512 - ((vlo >> 12) & 511);
                if (seg > pd_left) seg = pd_left;

                vm_interval di{};
                di.vpn    = vlo >> 12;
                di.ppn    = ppn;
                di.npages = seg;
                di.access = iv->prot;

                KURD_t dk = as->disable_low_half_vm_interval(di);
                if (error_kurd(dk) && !failed) {
                    first_fail = dk;
                    failed = true;
                }
                vlo   += seg << 12;
                ppn   += seg;
                npages -= seg;
            }
            return true;
        });
    }
    return first_fail;
}

/* 释放单个线程的 TCB（uctx / xstate 区 / 内核栈 / 池节点）。
 *
 * 调用方必须已确认该 task 已离核（见 user_process.cpp 的收尸握手）；
 * 这里只做物理归还，不再判状态——列表里残留的 zombie/dead 都允许。
 * 返回后 t 指针失效（task_pool::release 触发 ~task 释放 name）。 */
void release_thread_tcb(task* t, process_release_report* report)
{
    if (t == nullptr) return;
    const uint64_t tid = t->get_tid();
    if (t->uctx != nullptr) {
        /* 先回收每任务 xstate 区（清零 + 回 slab），再拆 uctx：
         * 区指针存在 uctx 里，delete 之后再也拿不到。 */
        fpu::free_task_area(t);
        delete t->uctx;
        t->uctx = nullptr;
    }

    /* 归还内核栈（调用方必须已确认任务离核；仍占栈 = UAF）。 */
    if (t->priv_stack_base != 0) {
        KURD_t vk = __wrapped_pgs_vfree(reinterpret_cast<void*>(t->priv_stack_base),
                                        t->priv_stack_pages);
        if (error_kurd(vk)) {
            note(report, fr::VFREE_STACK_FAIL, kurd_get_raw(vk));
            pr_warn("[reap] priv_stack base=0x%llx pages=%u: vfree failed raw=0x%llx\n",
                    static_cast<unsigned long long>(t->priv_stack_base),
                    static_cast<unsigned>(t->priv_stack_pages),
                    static_cast<unsigned long long>(kurd_get_raw(vk)));
        } else {
            t->priv_stack_base = 0;
            t->priv_stack_pages = 0;
        }
    }

    /* 从任务池摘除（触发 ~task 释放 name；此后不得再碰 t）。 */
    KURD_t rk = task_pool::release(tid);
    if (error_kurd(rk)) {
        note(report, fr::RELEASE_TASK_FAIL, kurd_get_raw(rk));
        pr_warn("[reap] task_pool::release failed raw=0x%llx\n",
                static_cast<unsigned long long>(kurd_get_raw(rk)));
    }
}

}  // namespace

void process_release_resources(process* p, process_release_report* report)
{
    if (p == nullptr) return;

    /* ── 1) 逐段拆 VMA：pop（持表写锁）→ 锁外撤 PTE → teardown ── */
    if (p->vm != nullptr) {
        for (;;) {
            ummu_interval_t* iv = nullptr;
            {
                spinrwlock_interrupt_about_write_guard g(p->vm->lock);
                iv = p->vm->pop_first_interval();
            }
            if (iv == nullptr) break;

            KURD_t dk = unmap_interval_pages(p->as, iv);
            if (error_kurd(dk)) {
                note(report, fr::DISABLE_PTE_FAIL, kurd_get_raw(dk));
                pr_warn("[reap] interval vbase=0x%llx: disable PTE failed raw=0x%llx\n",
                        static_cast<unsigned long long>(iv->vbase),
                        static_cast<unsigned long long>(kurd_get_raw(dk)));
            }

            /* teardown：unbind → destroy proxies（anon 页 exact free）→ destroy interval。
             * 失败也继续下一段：reap 必须尽量把能还的页还掉。 */
            KURD_t tk{};
            (void)ummu_interval_teardown(iv, tk);
            if (error_kurd(tk)) {
                note(report, fr::INTERVAL_TEARDOWN_FAIL, kurd_get_raw(tk));
                pr_warn("[reap] interval vbase=0x%llx: teardown failed raw=0x%llx\n",
                        static_cast<unsigned long long>(iv->vbase),
                        static_cast<unsigned long long>(kurd_get_raw(tk)));
            }
        }
    }

    /* ── 2) 线程 AS 引用结清 + 销毁 AS（PTE 页已由 disable 归还）──
     * 正常退出路径：每个线程 do_thread_exit 已 put_ref，refcount 应为 0。
     * 失败回滚路径：任务从未 exit，仍持着自己的引用——这里为「仍持有」的
     * 线程补一次 put_ref。之后 refcount 必须归零，才允许析构 AS。 */
    if (p->as != nullptr) {
        for (task* t = p->threads; t != nullptr; t = t->next_thread) {
            if (t->uctx != nullptr && t->uctx->as == p->as && t->uctx->as_ref_held) {
                t->uctx->as_ref_held = false;
                p->as->put_ref();
            }
        }
        const uint32_t rc = p->as->ref_count();
        if (rc != 0) {
            /* 走到这里说明有线程既没退出、也没在链上：AS 仍可能被别的核使用，
             * 但调用方已保证离核；记失败但不泄漏（强制销毁会 UAF，仍选择销毁
             * 只会把「不可能状态」变成崩溃；这里保持可诊断并继续）。 */
            note(report, fr::AS_REFCOUNT_NOT_ZERO, rc);
            pr_err("[reap] AddressSpace refcount=%u != 0 at teardown\n",
                   static_cast<unsigned>(rc));
        }
        delete p->as;
        p->as = nullptr;
    }

    /* ── 3) 释放 VMA 表本体（interval 已全部弹出）── */
    if (p->vm != nullptr) {
        delete p->vm;
        p->vm = nullptr;
    }

    /* ── 4) 归还解包镜像（FPA exact，必须与分配时的 exact 配对）── */
    if (p->image_pbase != 0) {
        KURD_t ik = FreePagesAllocator::free(p->image_pbase,
                                             p->image_pages * PAGE_SIZE_4K,
                                             /*exact=*/true);
        if (error_kurd(ik)) {
            note(report, fr::FREE_IMAGE_FAIL, kurd_get_raw(ik));
            pr_warn("[reap] image pbase=0x%llx pages=%llu: free failed raw=0x%llx\n",
                    static_cast<unsigned long long>(p->image_pbase),
                    static_cast<unsigned long long>(p->image_pages),
                    static_cast<unsigned long long>(kurd_get_raw(ik)));
        } else {
            p->image_pbase = 0;
        }
    }

    /* ── 5) 线程 TCB：遍历 process->threads（含 leader），逐个归还 ──
     * 调用方已保证全部线程离核；退出线程不自行释放 TCB（它跑在自己的内核栈上），
     * 统一由这里收尸。 */
    {
        task* t = p->threads;
        if (t == nullptr) t = p->leader;   // 防御：链表未建立（早期失败回滚）
        while (t != nullptr) {
            task* next = t->next_thread;
            release_thread_tcb(t, report);
            t = next;
        }
        p->threads = nullptr;
        p->leader  = nullptr;
        p->thread_count = 0;
    }

    /* ── 6) 用户输出环（uexec 已 drain 完；与失败回滚同一条路径）── */
    out_ring_destroy_all(p);

    /* ── 6.5) fd 表：排空 process::fds，放掉每个表项的 file 引用 ──
     * 必须在 out_ring 之后、delete p 之前：close_all 内部要拿 p->fd_lock
     * 并从树里摘节点（RBTree 无析构函数，残留节点会泄漏）。
     * 失败回滚路径同样走这里，天然覆盖「进程创建到一半」的 fd 表。 */
    (void)vfs_fd_close_all(p);

    /* ── 6.55) cwd 路径引用：与 view 同序（先放路径引用、再放 view 引用）。
     * cwd 的 mnt 引用归 view->lock，dentry 引用走 dput；都在锁外。 */
    path_put(p->cwd);

    /* ── 6.6) namespace 引用：先关 fd（放 inode 引用），再放 view
     * （view 的 mount 还托着 sb）。顺序不能反。失败回滚路径同样走这里，
     * 天然覆盖「进程创建到一半」。 */
    if (p->view != nullptr) {
        vfs_view_put(p->view);
        p->view = nullptr;
    }

    /* ── 7) PCB 最后释放（所有指向它的资源已归还）── */
    delete p;
}
