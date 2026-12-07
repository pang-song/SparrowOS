/* ════════════════════════════════════════════════════════════════════════
 * scheduler/user_process.cpp — 用户进程收尸（WP5）
 *
 * 定位：exit 只做「逻辑终止」（set_zombie + 退出码 + 切走）；本文件是 reap，
 *       由 kshell / 未来的父进程 wait4 在任务【已离核】后调用，物理归还：
 *         VMA(interval/proxy/匿名页) → 页表 AS → 镜像 blob → uctx → 内核栈
 *         → task 节点 → PCB。
 *
 * 纪律（Docs/SparrowOS_user_call/user_process_exit_reap_draft.md）：
 *   · 先认领（zombie → dead，task_lock 下）再释放，防 double-reap；
 *   · 必须等 sched_owner_cpu(t) < 0（有界自旋）：任务仍可能占着内核栈；仍不满足
 *     就返回 TASK_STILL_ON_CPU，本轮不释放；
 *   · 逐段从 process_vm_table 弹出 interval 后【锁外】做 teardown：释放顺序是
 *     先撤 PTE（AddressSpace），再 unbind → 还匿名页 → 销毁 proxy → 销毁 interval；
 *   · 部分失败不静默：记录首个失败原因，继续归还剩余资源，最后返回失败 KURD。
 *
 * 锁序：process_vm_table.lock > mem_access_proxy_t.lock（Docs/LockDiscipline.md）。
 *       撤 PTE 只操作页表（无 AS 级锁），不引入 vm.lock → proxy.lock 的逆序。
 * ════════════════════════════════════════════════════════════════════════ */

#include "Scheduler/kthread_abi.h"
#include "Scheduler/task_pool.h"
#include "Scheduler/process.h"
#include "Scheduler/sched_handoff.h"

#include "ummu/ummu.h"

#include "memory/AddresSpace.h"
#include "memory/FreePagesAllocator.h"
#include "memory/all_pages_arr.h"

#include "abi/os_error_definitions.h"
#include "log/printk.h"

namespace {

/* 撤掉一段 interval 对应的所有已驻留页的 PTE。
 *
 * 页的物理记录在 proxy.pages（RBTree<in_window_chunk>）里：
 *   · anon proxy：chunk.real_address 是匿名物理页；
 *   · blob proxy：chunk.real_address 指向 PCB.image_pbase 的镜像页（由 loader 填）。
 * 两者都必须先撤 PTE 才能释放背衬/页表；blob 背衬本身归 PCB，destroy 不碰。
 *
 * v0.0.0：一个 interval 的 vbase 与绑定 node->vbase 相同、proxy_off == 0，
 * 因此 (iv->vbase >> 12) + off/4K == (node->vbase + proxy_off + chunk_off) >> 12；
 * 这里用后者表达「绑定落点 + 窗口内偏移」，未来多绑定也成立。
 *
 * 返回首个失败 KURD；成功返回的 KURD error_kurd()==false。 */
KURD_t unmap_interval_pages(AddressSpace* as, ummu_interval_t* iv)
{
    KURD_t first_fail{};
    bool failed = false;
    if (as == nullptr) return first_fail;

    for (auto it = iv->bindings.begin(); it != iv->bindings.end(); ++it) {
        proxy_node_t* node = &*it;
        mem_access_proxy_t* px = node->proxy;
        if (px == nullptr) continue;

        /* chunk 迭代期间不改树，持 proxy.lock 只为读取稳定的页记录。
         * disable 只写 PTE + 归还空页表页，不分配、不睡眠，满足 IF=0 纪律。 */
        spinlock_interrupt_about_guard g(px->lock);
        for (auto cit = px->pages.begin(); cit != px->pages.end(); ++cit) {
            const in_window_chunk& c = *cit;
            if (c.state != UMMU_CHUNK_RESIDENT || c.real_address == 0) continue;

            vm_interval di{};
            di.vpn    = (node->vbase + node->proxy_off + c.in_window_off) >> 12;
            di.ppn    = c.real_address >> 12;
            di.npages = 1;
            di.access = iv->prot;

            KURD_t dk = as->disable_low_half_vm_interval(di);
            if (error_kurd(dk)) {
                if (!failed) {
                    first_fail = dk;
                    failed = true;
                }
            }
        }
    }
    return first_fail;
}

}  // namespace

/* ────────────────────────────────────────────────────────────────────────
 * release_user_process — 用户进程收尸
 *
 * 返回：成功 = KTHREADS/EVENT_CODE_RELEASE_USER_PROCESS 的 SUCCESS；
 *       失败 = 同一 event 下 release_user_process_results::FAIL_REASONS 的
 *              KURD，或 task_pool::get_by_tid 的原始失败 KURD。
 * ──────────────────────────────────────────────────────────────────────── */
ckurd release_user_process(uint64_t tid)
{
    namespace ev = Scheduler::KTHREADS_EVENTS;
    namespace fr = ev::release_user_process_results::FAIL_REASONS;

    auto mksuccess = []() -> KURD_t {
        KURD_t k = KURD_t(result_code::SUCCESS, 0, module_code::SCHEDULER,
                          Scheduler::KTHREADS,
                          ev::EVENT_CODE_RELEASE_USER_PROCESS,
                          level_code::INFO, err_domain::CORE_MODULE);
        return k;
    };
    auto mkfail = [](uint16_t reason) -> KURD_t {
        KURD_t k = KURD_t(result_code::FAIL, reason, module_code::SCHEDULER,
                          Scheduler::KTHREADS,
                          ev::EVENT_CODE_RELEASE_USER_PROCESS,
                          level_code::ERROR, err_domain::CORE_MODULE);
        return k;
    };

    KURD_t find_kurd{};
    task* t = task_pool::get_by_tid(tid, find_kurd);
    if (t == nullptr) return kurd_get_raw(find_kurd);

    /* uctx / proc / as / vm 在 launch 之后不可变（只有本函数会拆它们）。
     * 在「认领 dead」之前校验：若这不是用户进程，不能让 task 停在 dead——
     * dead 没有回 zombie 的路径，等于把它永久钉死、也无法交给别的收尸者。 */
    if (t->uctx == nullptr) return kurd_get_raw(mkfail(fr::NULL_UCTX));
    process* p = t->uctx->proc;
    if (p == nullptr) return kurd_get_raw(mkfail(fr::NULL_PROCESS));
    if (p->as == nullptr) return kurd_get_raw(mkfail(fr::NULL_ADDRESS_SPACE));
    if (p->vm == nullptr) return kurd_get_raw(mkfail(fr::NULL_VM_TABLE));

    /* 收尸认领位：zombie → dead，只有第一个收尸者能成功。 */
    {
        spinlock_interrupt_about_guard g(t->task_lock);
        if (t->get_state() != task_state_t::zombie)
            return kurd_get_raw(mkfail(fr::TASK_NOT_ZOMBIE));
        if (!t->set_dead())
            return kurd_get_raw(mkfail(fr::BAD_STATE));
    }

    /* 等离核（同 release_kthread 的有界 pause 自旋）：退出者可能仍在某核
     * g_cpu_running[]/g_cpu_leaving[] 里跑完 sched()；此时释放内核栈 = 栈 UAF。 */
    if (sched_owner_cpu(t) >= 0) {
        for (uint32_t relax = 0; relax < 2000000u; ++relax) {
            if (sched_owner_cpu(t) < 0) break;
            asm volatile("pause" ::: "memory");
        }
    }
    if (sched_owner_cpu(t) >= 0) {
        // 极端情况仍未被交接点换出：本轮不释放，返回可重试。
        return kurd_get_raw(mkfail(fr::TASK_STILL_ON_CPU));
    }

    /* 首个失败原因：部分 teardown 失败时记录并继续归还其余资源。 */
    KURD_t first_fail{};
    bool has_fail = false;
    auto note_fail = [&](uint16_t reason, uint64_t inner_raw = 0) {
        if (!has_fail) {
            first_fail = mkfail(reason);
            /* free_to_use 留作诊断：低位是内层失败 KURD 的 result+reason。 */
            first_fail.free_to_use = static_cast<uint16_t>(inner_raw);
            has_fail = true;
        }
    };

    /* ── 1) 逐段拆 VMA：pop（持表写锁）→ 锁外撤 PTE → teardown ── */
    for (;;) {
        ummu_interval_t* iv = nullptr;
        {
            spinrwlock_interrupt_about_write_guard g(p->vm->lock);
            iv = p->vm->pop_first_interval();
        }
        if (iv == nullptr) break;

        KURD_t dk = unmap_interval_pages(p->as, iv);
        if (error_kurd(dk)) {
            note_fail(fr::DISABLE_PTE_FAIL, kurd_get_raw(dk));
            pr_warn("[reap] tid=%llu interval vbase=0x%llx: disable PTE failed raw=0x%llx\n",
                    (unsigned long long)tid,
                    (unsigned long long)iv->vbase,
                    (unsigned long long)kurd_get_raw(dk));
        }

        /* teardown：unbind → destroy proxies（anon 页 exact free）→ destroy interval。
         * 失败也继续下一段：reap 必须尽量把能还的页还掉。 */
        KURD_t tk{};
        (void)ummu_interval_teardown(iv, tk);
        if (error_kurd(tk)) {
            note_fail(fr::INTERVAL_TEARDOWN_FAIL, kurd_get_raw(tk));
            pr_warn("[reap] tid=%llu interval vbase=0x%llx: teardown failed raw=0x%llx\n",
                    (unsigned long long)tid,
                    (unsigned long long)iv->vbase,
                    (unsigned long long)kurd_get_raw(tk));
        }
    }

    /* ── 2) 销毁 AS（PTE 页已由 disable 归还；~AddressSpace 归还根表）── */
    delete p->as;
    p->as = nullptr;

    /* ── 3) 释放 VMA 表本体（interval 已全部弹出）── */
    delete p->vm;
    p->vm = nullptr;

    /* ── 4) 归还解包镜像（FPA exact，必须与分配时的 exact 配对）── */
    if (p->image_pbase != 0) {
        KURD_t ik = FreePagesAllocator::free(p->image_pbase,
                                             p->image_pages * 4096,
                                             /*exact=*/true);
        if (error_kurd(ik)) {
            note_fail(fr::FREE_IMAGE_FAIL, kurd_get_raw(ik));
            pr_warn("[reap] tid=%llu image pbase=0x%llx pages=%llu: free failed raw=0x%llx\n",
                    (unsigned long long)tid,
                    (unsigned long long)p->image_pbase,
                    (unsigned long long)p->image_pages,
                    (unsigned long long)kurd_get_raw(ik));
        } else {
            p->image_pbase = 0;
        }
    }

    /* ── 5) 释放用户上下文（含未来 xsave_area 的归属位）── */
    delete t->uctx;
    t->uctx = nullptr;

    /* ── 6) 归还内核栈（必须在离核后；上一步已确认 sched_owner_cpu < 0）── */
    if (t->priv_stack_base != 0) {
        KURD_t vk = __wrapped_pgs_vfree((void*)t->priv_stack_base,
                                        t->priv_stack_pages);
        if (error_kurd(vk)) {
            note_fail(fr::VFREE_STACK_FAIL, kurd_get_raw(vk));
            pr_warn("[reap] tid=%llu priv_stack base=0x%llx pages=%u: vfree failed raw=0x%llx\n",
                    (unsigned long long)tid,
                    (unsigned long long)t->priv_stack_base,
                    (unsigned)t->priv_stack_pages,
                    (unsigned long long)kurd_get_raw(vk));
        } else {
            t->priv_stack_base = 0;
            t->priv_stack_pages = 0;
        }
    }

    /* ── 7) 从任务池摘除（触发 ~task 释放 name；此后不得再碰 t）── */
    KURD_t rk = task_pool::release(tid);
    if (error_kurd(rk)) {
        note_fail(fr::RELEASE_TASK_FAIL, kurd_get_raw(rk));
        pr_warn("[reap] tid=%llu task_pool::release failed raw=0x%llx\n",
                (unsigned long long)tid,
                (unsigned long long)kurd_get_raw(rk));
    }

    /* ── 8) PCB 最后释放（所有指向它的资源已归还）── */
    delete p;

    if (has_fail) return kurd_get_raw(first_fail);
    return kurd_get_raw(mksuccess());
}
