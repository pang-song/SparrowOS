/* ════════════════════════════════════════════════════════════════════════
 * scheduler/process_teardown.cpp — 用户进程资源拆除（单一实现）
 *
 * 拆分来源：release_user_process 与 process_create 的 rollback 合并。
 * 锁序：process_vm_table.lock > content_host_t.lock。
 *       撤 PTE 走 ummu_interval_unmap_range：host.lock 只做快照，放锁后
 *       调 AddressSpace 叶锁清 PTE/TLB，再回 host.lock 扣 map_count。
 * H-5：step 4 归还装载文件 inode 的 VFS 引用（必须在 interval teardown
 *       之后、view put 之前）；不再释放 FPA 镜像物理块。
 * ════════════════════════════════════════════════════════════════════════ */

#include "Scheduler/process_teardown.h"

#include "Scheduler/task.h"
#include "Scheduler/task_pool.h"
#include "Scheduler/process.h"
#include "Scheduler/process_registry.h"  // D5：释放 PCB 前从登记树摘除
#include "Scheduler/scheduler_types.h"
#include "Scheduler/fpu_switch.h"   // WP2：退出前回收每任务 xstate 区

#include "ummu/ummu.h"

#include "memory/AddresSpace.h"
#include "memory/all_pages_arr.h"

#include "log/printk.h"

#include "vfs/fd_table.h"   /* M3-1：收尸时排空 process::fds */
#include "vfs/inode.h"      /* H-5：归还装载文件 inode 引用 */
#include "vfs/view.h"       /* 0.2.0.1：收尸时归还 process::view 的引用 */

namespace {

namespace fr = Scheduler::KTHREADS_EVENTS::release_user_process_results::FAIL_REASONS;

/* 记录首个失败（后续失败只打印，不覆盖首个原因）。 */
void note(process_release_report* rep, uint16_t reason, uint64_t inner_raw)
{
    if (rep == nullptr || rep->failed) return;
    rep->failed = true;
    rep->reason = reason;
    rep->inner_raw = inner_raw;
}

/* 撤掉一段 interval 对应的所有已驻留页的 PTE（teardown 收尸路径）。
 *
 * 统一走 ummu_interval_unmap_range：按宿主内联树 chunk 几何对 binding 子
 * 窗口求交，所有 klass 通用；内部遵循「host.lock 内只拷快照 → 放锁调 AS
 * 清 PTE/TLB → 回 host.lock 扣 map_count」，不再持 host.lock 跨 AS 锁。
 * 返回首个失败 KURD；成功返回的 KURD error_kurd()==false。 */
KURD_t unmap_interval_pages(AddressSpace* as, ummu_interval_t* iv)
{
    if (as == nullptr || iv == nullptr) return KURD_t{};
    ummu_unmap_result res{};
    return ummu_interval_unmap_range(as, iv, iv->vbase, iv->vend, &res);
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

    /* ── 0) 进程登记树摘除（D5）：先于一切资源拆除与 PCB 释放，使该 tid
     * 立刻不可查（kshell 重查按 TID_NOT_FOUND）。erase_node 幂等：创建早期
     * 失败尚未插入时返回 false，不 panic。 */
    (void)process_registry_erase(p);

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
        /* 销毁前置（2026-12-15）：所有线程已离核，但其他 CPU 的
         * pcid_complex.entries[1..5] 仍可能缓存着本 AS 指针与 TLB。
         * 必须先定向清理并清空槽指针，否则 delete 后残留指针悬空，
         * 后续 LRU 逐出/切回会踩已释放对象（多轮 run/wait 放大）。 */
        p->as->purge_pcid_caches_before_destroy();
        delete p->as;
        p->as = nullptr;
    }

    /* ── 3) 释放 VMA 表本体（interval 已全部弹出）── */
    if (p->vm != nullptr) {
        delete p->vm;
        p->vm = nullptr;
    }

    /* ── 4) 归还装载文件 inode 引用（H-5）──
     * 必须在 step 1 interval teardown 之后：解绑 inode host / private_file_t
     * 时其源 inode 引用仍在（private_file_t 自己持的引用在 release put；
     * 进程 image_inode 这 1 个引用保活区间直到解绑完成）。也在 view put 之前。 */
    if (p->image_inode != nullptr) {
        vfs_inode_put(p->image_inode);
        p->image_inode = nullptr;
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

    /* ── 6) fd 表：排空 process::fds，放掉每个表项的 file 引用 ──
     * 必须在 delete p 之前：close_all 内部要拿 p->fd_lock 并从树里摘节点
     * （RBTree 无析构函数，残留节点会泄漏）。
     * 失败回滚路径同样走这里，天然覆盖「进程创建到一半」的 fd 表。 */
    (void)vfs_fd_close_all(p);

    /* ── 6.5) cwd 路径引用：与 view 同序（先放路径引用、再放 view 引用）。
     * cwd 的 mnt 引用归 view->lock，dentry 引用走 dput；都在锁外。 */
    path_put(p->cwd);

    /* ── 6.6) namespace 引用：先关 fd（放 inode 引用），再放 view
     * （view 的 mount 还托着 sb）。顺序不能反。失败回滚路径同样走这里，
     * 天然覆盖「进程创建到一半」。 */
    if (p->view != nullptr) {
        vfs_view_put(p->view);
        p->view = nullptr;
    }

    /* ── 7) PCB 最后释放（所有指向它的资源已归还）──
     * path 是 PCB 自己 new[] 的深拷贝（D5），与 PCB 同处释放。 */
    if (p->path != nullptr) {
        delete[] p->path;
        p->path = nullptr;
    }
    delete p;
}
