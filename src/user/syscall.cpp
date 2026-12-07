/* ════════════════════════════════════════════════════════════════════════
 * user/syscall.cpp — v0.0.0 直接系统调用 dispatcher + mmap / munmap / exit
 *
 * 入口：int 227（IDT DPL=3）→ vec_demux → user_abi_cpp_enter()：本文件。
 * ABI：见 src/include/user/syscall.h 与
 *      Docs/SparrowOS_user_call/{direct_syscall_abi,mmap_munmap_exit_v0.0.0}_draft.md
 *
 * ── v0.0.0 的执行路径简化（临时，别当最终语义）──────────────────────────
 * int 227 从 TSS.rsp0 进入，IF=0。本版**不做 priv_stack 影子上下文切换**：
 *   · class 0/1：直接在 rsp0 上同步跑完（调用都有界：mmap/munmap 的分配
 *     与页表写入都在这里一次做完）；
 *   · class 2：exit 直接调调度器切走，永不返回；nanosleep（v0.0.0.1）
 *     把用户帧留在 uctx 里 blocked，醒来由 sched() 从 uctx iret 回 ring3。
 * 0.0.1 / 0.1 的 SHADOW 代再补 priv_stack + IF=1 可抢占语义；那时 dispatcher
 * 的「保存帧 → 切影子」骨架不变，只在这里多一步竖直切换。
 *
 * 因此本文件里所有「分配 / 页表写」都发生在 IF=0 的 rsp0 上：
 *   · 页表页分配（AddressSpace::enable_* 内部）走 FPA，自身有关中断保护；
 *   · ummu/proxy 池与 interval 的 new 走 kpoolmemmgr，均为短临界区；
 *   · v0.0.0 单用户线程，不存在与另一个用户线程并发改同一 vm 的情况。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user/syscall.h"

#include <stdint.h>

#include "log/printk.h"
#include "boot/panic_v2.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/cpuid_intel.h"          // read_gs_u64
#include "Scheduler/task.h"                   // task / u_ctx_t / task_lock
#include "Scheduler/kthread_abi.h"            // user_task_sleep_hres（class-2 睡眠）
#include "Scheduler/process.h"                // process PCB
#include "Scheduler/per_processor_scheduler.h" // next_task_with_routine
#include "memory/AddresSpace.h"               // AddressSpace + gKernelSpace
#include "ummu/ummu.h"                        // interval / proxy / bind
#include "ktime.h"                            // 睡眠日志时间戳（只读）

namespace {

constexpr uint64_t PAGE_SIZE_4K   = 0x1000ull;
constexpr uint64_t PAGE_MASK_4K   = PAGE_SIZE_4K - 1;
/* proxy.pages 的批量拷出大小：持 proxy.lock 只拷 POD，映射/页表写放到锁外。
 * 32 条 × sizeof(in_window_chunk)=32B ≈ 1 KiB 栈上缓冲，无堆分配。 */
constexpr uint32_t CHUNK_BATCH    = 32;

/* ── 用户页 TLB 失效（v0.0.0 单核 / 当前 CR3 就是本进程 AS）──
 * AddressSpace::disable_low_half_vm_interval 的 4KB 清理路径只改 PTE、不做
 * invlpg；draft §3.3 要求「撤 PTE + invlpg」。这里补上：不刷的话，munmap
 * 后同一 VA 若被下一次 mmap 复用，用户可能命中旧翻译（读到上一轮的页）。
 * 非 global 用户页，单核同步 invlpg 足够。 */
inline void user_tlb_invlpg(vaddr_t va)
{
    asm volatile("invlpg (%0)" : : "r"(va) : "memory");
}

/* PROT_* → pgaccess：用户页（is_kernel=0）、非 global、WB。
 * 注意 pgaccess 是位域结构体，逐字段赋值，不做 memset（宪法 §3.4）。 */
pgaccess prot_to_pgaccess(uint64_t prot)
{
    pgaccess a{};
    a.is_kernel      = 0;
    a.is_writeable   = (prot & USER_PROT_WRITE) ? 1 : 0;
    a.is_readable    = (prot & USER_PROT_READ)  ? 1 : 0;
    a.is_executable  = (prot & USER_PROT_EXEC)  ? 1 : 0;
    a.is_global      = 0;
    a.cache_strategy = WB;
    return a;
}

/* 从 proxy.pages 拷出 [start_idx, start_idx+max_count) 的 chunk（按 in_window_off
 * 升序；anon proxy 的 off = i*4K）。持 proxy.lock 只做 POD 拷贝，锁外再映射。
 *
 * 为什么可以释放锁后继续用拷贝：v0.0.0 的 proxy 刚在本次 syscall 里创建，
 * 只有本执行流持有它；pages 不会在两次批量之间变化。即使将来多线程，批量
 * 之间「索引可能错位」也只会导致本次 mmap 失败回滚，不会踩野指针。 */
uint32_t proxy_read_chunks(mem_access_proxy_t* proxy, uint64_t start_idx,
                           uint32_t max_count, in_window_chunk* out)
{
    if (proxy == nullptr || max_count == 0) return 0;

    uint32_t n = 0;
    uint64_t idx = 0;
    spinlock_interrupt_about_guard g(proxy->lock);
    for (auto it = proxy->pages.begin(); it != proxy->pages.end(); ++it) {
        if (idx++ < start_idx) continue;
        out[n++] = *it;
        if (n == max_count) break;
    }
    return n;
}

/* 逐页 enable 4KB 映射，返回成功映射的页数（<npages 即失败，调用方回滚）。 */
uint64_t map_anon_pages(AddressSpace* as, vaddr_t base,
                        mem_access_proxy_t* proxy, uint64_t npages,
                        pgaccess prot)
{
    uint64_t mapped = 0;
    while (mapped < npages) {
        uint64_t remain = npages - mapped;
        uint32_t want = (remain > (uint64_t)CHUNK_BATCH) ? CHUNK_BATCH
                                                         : (uint32_t)remain;
        in_window_chunk batch[CHUNK_BATCH];
        uint32_t n = proxy_read_chunks(proxy, mapped, want, batch);
        if (n == 0) return mapped;   // pages 树比 window_size 小 = 元数据损坏

        for (uint32_t i = 0; i < n; ++i) {
            /* v0.0.0 anon proxy pages are always RESIDENT; if a chunk is not,
             * roll back the pages already mapped instead of guessing paddr. */
            if (batch[i].state != UMMU_CHUNK_RESIDENT ||
                batch[i].real_address == 0) {
                pr_warn("[usys] mmap: non-resident chunk off=0x%llx\n",
                        (unsigned long long)batch[i].in_window_off);
                return mapped;
            }

            vm_interval mi{};
            mi.vpn    = (base + batch[i].in_window_off) >> 12;
            mi.ppn    = batch[i].real_address >> 12;
            mi.npages = 1;           // 逐页：不跨 PTE 页边界，也不受大页同余约束
            mi.access = prot;

            KURD_t k{};
            k = as->enable_low_half_vm_interval(mi);
            if (error_kurd(k)) {
                pr_warn("[usys] mmap: enable PTE failed va=%llx ppn=%llx\n",
                        (unsigned long long)(mi.vpn << 12),
                        (unsigned long long)(mi.ppn));
                return mapped;
            }
            ++mapped;
        }
    }
    return mapped;
}

/* 撤掉 [base, base+npages*4K) 的逐页 PTE（映射/回滚共用）。
 * 失败只告警、继续：回滚路径不能因为一页清表失败而把整个 interval 的
 * 元数据留在半拆状态（teardown 仍会释放物理页与 interval）。 */
void unmap_anon_pages(AddressSpace* as, vaddr_t base,
                      mem_access_proxy_t* proxy, uint64_t npages,
                      pgaccess prot)
{
    uint64_t done = 0;
    while (done < npages) {
        uint64_t remain = npages - done;
        uint32_t want = (remain > (uint64_t)CHUNK_BATCH) ? CHUNK_BATCH
                                                         : (uint32_t)remain;
        in_window_chunk batch[CHUNK_BATCH];
        uint32_t n = proxy_read_chunks(proxy, done, want, batch);
        if (n == 0) break;

        for (uint32_t i = 0; i < n; ++i) {
            vaddr_t va = base + batch[i].in_window_off;
            vm_interval mi{};
            mi.vpn    = va >> 12;
            mi.ppn    = batch[i].real_address >> 12;
            mi.npages = 1;
            mi.access = prot;

            KURD_t k{};
            k = as->disable_low_half_vm_interval(mi);
            if (error_kurd(k)) {
                pr_warn("[usys] munmap: disable PTE failed va=%llx ppn=%llx\n",
                        (unsigned long long)va,
                        (unsigned long long)(mi.ppn));
                continue;
            }
            user_tlb_invlpg(va);
        }
        done += n;
    }
}

/* 只摘 interval（已建立、未绑定 proxy 的阶段回滚）：先出 VMA 表，再销毁对象。 */
void drop_interval(process* p, ummu_interval_t* iv)
{
    if (iv == nullptr) return;
    {
        spinrwlock_interrupt_about_write_guard g(p->vm->lock);
        (void)p->vm->erase_interval(*iv);
    }
    KURD_t k{};
    (void)ummu_interval_destroy(iv, k);
}

/* mmap 的失败回滚序列（此时 proxy 可能已创建、可能已绑定）：
 *   1. 先撤已建立的 PTE（调用方已做过 unmap_anon_pages）；
 *   2. 从 VMA 表摘 interval；
 *   3. ummu_interval_teardown：unbind → destroy proxy（anon 页 exact free）→
 *      destroy interval。
 * 对「bind 还没成功」的场景，bindings 为空，teardown 只会销毁 interval，
 * 因此单独先销毁 proxy。 */
void destroy_mmap_interval(process* p, ummu_interval_t* iv)
{
    if (iv == nullptr) return;
    {
        spinrwlock_interrupt_about_write_guard g(p->vm->lock);
        (void)p->vm->erase_interval(*iv);
    }
    KURD_t k{};
    if (error_kurd(ummu_interval_teardown(iv, k))) {
        pr_err("[usys] mmap rollback: interval teardown failed\n");
    }
}

/* ════════════════════════════════════════════════════════════════════════
 * mmap — nr=9 / class=1
 *
 * v0.0.0 只支持 MAP_PRIVATE|MAP_ANONYMOUS, fd=-1, offset=0；
 * 立即分配 npages（4K 上取整）个物理页、全部映射，返回页对齐 vbase。
 *
 * 失败 = 全有或全无：
 *   · VA 先占住（vm 写锁内 alloc + insert），防并发重复分配；
 *   · proxy 建立/绑定/逐页映射任一步失败 → 撤 PTE、出表、teardown（还页）。
 *
 * 2026-12-08 拆分：参数校验 / VA 占位 / 安装三段独立，do_mmap 只做编排。
 * ════════════════════════════════════════════════════════════════════════ */

struct mmap_args {
    uint64_t addr, length, prot, flags, fd, offset;
};

struct mmap_plan {
    uint64_t npages = 0;
    uint64_t bytes  = 0;
    pgaccess prot{};
};

/* 参数校验（errno 表见 mmap_munmap_exit_v0.0.0_draft.md §2.3）。
 * 成功返回 0 并填 plan；失败返回负 errno。 */
int64_t mmap_check(const mmap_args& a, mmap_plan* plan)
{
    if (a.length == 0) {
        pr_warn("[usys] mmap: length==0 -> EINVAL\n");
        return -EINVAL_V;
    }
    if (a.length > UINT64_MAX - PAGE_MASK_4K) {
        pr_warn("[usys] mmap: length overflow -> ENOMEM\n");
        return -ENOMEM_V;
    }
    const uint64_t npages = (a.length + PAGE_MASK_4K) >> 12;
    if (npages == 0 || npages > (UINT64_MAX >> 12)) {
        pr_warn("[usys] mmap: page count overflow -> ENOMEM\n");
        return -ENOMEM_V;
    }
    const uint64_t bytes = npages << 12;

    if (a.prot & ~(USER_PROT_READ | USER_PROT_WRITE | USER_PROT_EXEC)) {
        pr_warn("[usys] mmap: bad prot=0x%llx -> EINVAL\n",
                (unsigned long long)a.prot);
        return -EINVAL_V;
    }
    const uint64_t known_flags = USER_MAP_SHARED | USER_MAP_PRIVATE |
                                 USER_MAP_FIXED  | USER_MAP_ANONYMOUS;
    if (a.flags & ~known_flags) {
        pr_warn("[usys] mmap: unknown flags=0x%llx -> EINVAL\n",
                (unsigned long long)a.flags);
        return -EINVAL_V;
    }
    if ((a.flags & USER_MAP_ANONYMOUS) == 0) {
        pr_warn("[usys] mmap: no MAP_ANONYMOUS -> EINVAL\n");
        return -EINVAL_V;
    }
    const bool want_private = (a.flags & USER_MAP_PRIVATE) != 0;
    const bool want_shared  = (a.flags & USER_MAP_SHARED)  != 0;
    if (want_private == want_shared) {   // 两者都有 / 都没有
        pr_warn("[usys] mmap: bad PRIVATE/SHARED flags=0x%llx -> EINVAL\n",
                (unsigned long long)a.flags);
        return -EINVAL_V;
    }
    if (want_shared) {
        pr_warn("[usys] mmap: MAP_SHARED unsupported in v0.0.0 -> EOPNOTSUPP\n");
        return -EOPNOTSUPP_V;
    }
    if (a.flags & USER_MAP_FIXED) {
        pr_warn("[usys] mmap: MAP_FIXED unsupported in v0.0.0 -> EOPNOTSUPP\n");
        return -EOPNOTSUPP_V;
    }
    if ((int64_t)a.fd != -1 || a.offset != 0) {
        pr_warn("[usys] mmap: fd=%lld offset=0x%llx -> EINVAL\n",
                (long long)(int64_t)a.fd, (unsigned long long)a.offset);
        return -EINVAL_V;
    }
    if (a.addr != 0) {
        if (a.addr & PAGE_MASK_4K) {
            pr_warn("[usys] mmap: unaligned hint addr=0x%llx -> EINVAL\n",
                    (unsigned long long)a.addr);
            return -EINVAL_V;
        }
        if (a.addr >= USER_VA_ARENA_TOP || bytes > USER_VA_ARENA_TOP - a.addr) {
            pr_warn("[usys] mmap: hint addr crosses user half -> ENOMEM\n");
            return -ENOMEM_V;
        }
    }

    plan->npages = npages;
    plan->bytes  = bytes;
    plan->prot   = prot_to_pgaccess(a.prot);
    return 0;
}

/* VA 先占住：alloc + 建 interval + 插入，同一个 vm 写临界区。
 * alloc_available_space 不自带锁，必须与 insert_interval 原子完成，
 * 否则两次 mmap 会拿到同一段空洞。 */
int64_t mmap_reserve_va(process* p, const mmap_plan& plan,
                        vaddr_t* vbase_out, ummu_interval_t** iv_out)
{
    vaddr_t vbase = 0;
    ummu_interval_t* iv = nullptr;
    {
        spinrwlock_interrupt_about_write_guard g(p->vm->lock);
        vbase = p->vm->alloc_available_space(plan.bytes, PAGE_SIZE_4K);
        if (vbase != 0) {
            KURD_t ck{};
            iv = ummu_interval_create(vbase, plan.npages, plan.prot, ck);
            if (iv != nullptr) {
                iv->owner_slot = p->vm;
                if (!p->vm->insert_interval(*iv)) {
                    (void)ummu_interval_destroy(iv, ck);
                    iv = nullptr;
                }
            }
        }
    }
    if (vbase == 0 || iv == nullptr) {
        pr_warn("[usys] mmap: no VA hole for %llu pages -> ENOMEM\n",
                (unsigned long long)plan.npages);
        return -ENOMEM_V;
    }
    *vbase_out = vbase;
    *iv_out = iv;
    return 0;
}

/* 物理页 + proxy + 绑定 + 逐页 PTE；任一步失败按全有或全无回滚。
 * 成功返回 vbase（>=0），失败返回负 errno。 */
int64_t mmap_install(process* p, ummu_interval_t* iv, vaddr_t vbase,
                     const mmap_plan& plan)
{
    KURD_t k{};
    if (error_kurd(ummu_init(k))) {
        pr_err("[usys] mmap: ummu_init failed -> ENOMEM\n");
        drop_interval(p, iv);
        return -ENOMEM_V;
    }
    mem_access_proxy_t* proxy = ummu_proxy_anon_create(plan.npages, k);
    if (proxy == nullptr) {
        pr_warn("[usys] mmap: anon proxy alloc failed (%llu pages) -> ENOMEM\n",
                (unsigned long long)plan.npages);
        drop_interval(p, iv);
        return -ENOMEM_V;
    }

    k = ummu_bind(iv, proxy, vbase, plan.bytes, k);
    if (error_kurd(k)) {
        pr_err("[usys] mmap: bind failed -> ENOMEM\n");
        drop_interval(p, iv);              // bind 失败 = 无绑定，单独销毁 proxy
        KURD_t dk{};
        (void)ummu_proxy_destroy(proxy, dk);
        return -ENOMEM_V;
    }

    const uint64_t mapped = map_anon_pages(p->as, vbase, proxy, plan.npages, plan.prot);
    if (mapped != plan.npages) {
        /* 部分映射：先撤已建立 PTE，再由 teardown 还页 + 销毁 interval/proxy。 */
        unmap_anon_pages(p->as, vbase, proxy, mapped, plan.prot);
        destroy_mmap_interval(p, iv);
        pr_warn("[usys] mmap: mapped %llu/%llu pages, rolled back -> ENOMEM\n",
                (unsigned long long)mapped, (unsigned long long)plan.npages);
        return -ENOMEM_V;
    }
    return (int64_t)vbase;
}

int64_t do_mmap(process* p, x64_standard_context_v2* frame)
{
    const mmap_args a{frame->rdi, frame->rsi, frame->rdx,
                      frame->rcx, frame->r8, frame->r9};

    mmap_plan plan;
    int64_t rc = mmap_check(a, &plan);
    if (rc < 0) return rc;

    if (p == nullptr || p->vm == nullptr || p->as == nullptr) {
        pr_err("[usys] mmap: process has no vm/as\n");
        return -ENOMEM_V;
    }

    vaddr_t vbase = 0;
    ummu_interval_t* iv = nullptr;
    rc = mmap_reserve_va(p, plan, &vbase, &iv);
    if (rc < 0) return rc;

    rc = mmap_install(p, iv, vbase, plan);
    if (rc < 0) return rc;

    pr_info("[usys] mmap len=%llu prot=0x%llx flags=0x%llx -> vbase=0x%llx pages=%llu\n",
            (unsigned long long)a.length, (unsigned long long)a.prot,
            (unsigned long long)a.flags, (unsigned long long)vbase,
            (unsigned long long)plan.npages);
    return rc;
}

/* ════════════════════════════════════════════════════════════════════════
 * munmap — nr=11 / class=1
 *
 * v0.0.0 只接受「一次 mmap 的完整范围」（addr == iv->vbase 且
 * length == iv->vend - vbase）；部分 unmap 是版本限制，返回 -EINVAL。
 * 顺序：出 VMA 表 → 撤 PTE + invlpg → teardown（unbind / 还 anon 页 / 销 interval）。
 * ════════════════════════════════════════════════════════════════════════ */
int64_t do_munmap(process* p, x64_standard_context_v2* frame)
{
    const uint64_t addr   = frame->rdi;
    const uint64_t length = frame->rsi;

    if (p == nullptr || p->vm == nullptr || p->as == nullptr) {
        pr_err("[usys] munmap: process has no vm/as\n");
        return -EINVAL_V;
    }
    if ((addr & PAGE_MASK_4K) || length == 0) {
        pr_warn("[usys] munmap: bad addr=0x%llx len=%llu -> EINVAL\n",
                (unsigned long long)addr, (unsigned long long)length);
        return -EINVAL_V;
    }
    if (addr >= USER_VA_ARENA_TOP || length > USER_VA_ARENA_TOP - addr) {
        pr_warn("[usys] munmap: range crosses user half -> EINVAL\n");
        return -EINVAL_V;
    }

    /* ── 1. 在 vm 写锁内定位并摘下 interval（整段校验）── */
    ummu_interval_t* iv = nullptr;
    {
        spinrwlock_interrupt_about_write_guard g(p->vm->lock);
        iv = p->vm->find_by_vaddr(addr);
        if (iv == nullptr || iv->vbase != addr ||
            length != iv->vend - iv->vbase) {
            iv = nullptr;
        } else if (!p->vm->erase_interval(*iv)) {
            iv = nullptr;
        }
    }
    if (iv == nullptr) {
        pr_warn("[usys] munmap addr=0x%llx len=%llu -> EINVAL (no exact VMA)\n",
                (unsigned long long)addr, (unsigned long long)length);
        return -EINVAL_V;
    }

    /* ── 2. 撤 PTE（按每个绑定的 anon proxy 的 chunk 走）──
     * v0.0.0 的 mmap interval 只有一个 anon proxy 绑定在 iv->vbase；
     * 仍按 node->vbase + chunk.in_window_off 计算 VA，兼容未来多绑定。 */
    for (auto it = iv->bindings.begin(); it != iv->bindings.end(); ++it) {
        mem_access_proxy_t* proxy = it->proxy;
        if (proxy == nullptr) continue;
        if ((proxy->flags & UMMU_PROXY_ANON) == 0) continue;   // 文件页暂不在本路径
        const uint64_t pages = proxy->window_size >> 12;
        unmap_anon_pages(p->as, (vaddr_t)it->vbase, proxy, pages, iv->prot);
    }

    /* ── 3. 拆元数据：unbind → destroy proxy（anon 页 exact free）→ destroy interval ── */
    KURD_t k{};
    if (error_kurd(ummu_interval_teardown(iv, k))) {
        pr_err("[usys] munmap: interval teardown failed\n");
        return -EINVAL_V;
    }

    pr_info("[usys] munmap addr=0x%llx len=%llu pages=%llu -> 0\n",
            (unsigned long long)addr, (unsigned long long)length,
            (unsigned long long)(length >> 12));
    return 0;
}

/* ════════════════════════════════════════════════════════════════════════
 * exit — nr=60 / class=2
 *
 * 不释放 AddressSpace / 页表 / 内核栈：CR3 还指着它们，释放=自杀；
 * 全部留给收尸者 release_user_process 在任务离核后处理。
 * 本函数永不返回：set_zombie 后交调度器；若调度器返回则是内核 bug → panic。
 * ════════════════════════════════════════════════════════════════════════ */
[[noreturn]] void do_exit(task* t, process* p, x64_standard_context_v2* frame,
                          uint64_t status)
{
    /* 退出码的单写点（process_pcb_draft.md §3.1）：
     * PCB 的正式记录 + 调度器/zombie_observe 读取的 priv_ctx.rdi +
     * 已保存的用户上下文副本，三处同步。 */
    p->exit_status        = status;
    p->termination.kind   = (uint8_t)termination_kind_t::exited;
    t->priv_ctx.rdi       = status;
    t->uctx->xtd_ctx.rdi  = status;

    bool ok = false;
    {
        spinlock_interrupt_about_guard g(t->task_lock);
        ok = t->set_zombie();
    }
    if (!ok) {
        panic_v2(frame, "user syscall exit: set_zombie() rejected state");
    }

    pr_info("[usys] exit tid=%llu pid=%llu status=%llu -> zombie\n",
            (unsigned long long)t->get_tid(), (unsigned long long)p->pid,
            (unsigned long long)status);

    get_self_scheduler()->next_task_with_routine();

    /* 走到这里说明调度器在当前栈上返回了（v0.0.0 不应发生：
     * 切走路径会换栈/换帧）。不能 iretq 回用户态继续跑一个 zombie。 */
    panic_v2(frame, "user syscall exit: scheduler returned to exit path");
}

/* ════════════════════════════════════════════════════════════════════════
 * nanosleep — nr=35 / class=2（v0.0.0.1）
 *
 * 参数：rdi = 相对纳秒（标量，不读用户内存；见 usercall_abi.h 头注）。
 * 返回：0 = 睡满醒来；> SPARROW_NANOSLEEP_MAX_NS → -EINVAL。
 *
 * 执行：dispatcher 已把用户帧存进 uctx 并置 choose=u_ctx；这里只把返回值
 * 写进 frame->rax，再由 user_task_sleep_hres 置 blocked + 挂 deadline 队列
 * 并切走。到点由时钟 ISR 唤醒，sched() 按 choose==u_ctx 从 uctx iret 回
 * 用户态 —— 那就是 int 227 的返回现场，rax 是这里写下的 0。
 *
 * 为什么不直接调 kthread_sleep_hres：那个入口从 context->rdi 取微秒，并把
 * 帧存进 priv_ctx；本路径必须存进 uctx（CS.RPL 分流在共享的
 * sleep_hres_commit -> kthread_common_save 内完成）。
 * ════════════════════════════════════════════════════════════════════════ */
int64_t do_nanosleep(task* t, x64_standard_context_v2* frame)
{
    const uint64_t ns = frame->rdi;
    if (ns > SPARROW_NANOSLEEP_MAX_NS) {
        pr_warn("[usys] nanosleep: ns=%llu over cap=%llu -> EINVAL\n",
                (unsigned long long)ns,
                (unsigned long long)SPARROW_NANOSLEEP_MAX_NS);
        return -EINVAL_V;
    }

    /* 向上取整：1..999 ns 也要睡到下一个 µs，不能退化成「不睡」。 */
    const uint64_t us = (ns + (SPARROW_NS_PER_US - 1)) / SPARROW_NS_PER_US;

    /* NOTICE 级：串口只放行 NOTICE 及以上，INFO 会停在环里。
     * now/deadline 是为了事后从日志核对「确实睡满」，不依赖用户态时钟。 */
    const uint64_t now_us = ktime::get_microsecond_stamp();
    pr_notice("[usys] nanosleep tid=%llu req_us=%llu now_us=%llu deadline_us=%llu -> block\n",
              (unsigned long long)t->get_tid(), (unsigned long long)us,
              (unsigned long long)now_us, (unsigned long long)(now_us + us));

    frame->rax = 0;                       // 醒来看到的是 uctx 里这一份
    user_task_sleep_hres(t, frame, us);   // 成功路径永不返回
    return 0;                             // 不可达：仅给编译器一个出口
}

} // namespace

/* ════════════════════════════════════════════════════════════════════════
 * dispatcher 入口
 *
 * 1. 先保存 *frame 到 t->uctx->xtd_ctx 并置 choose=u_ctx（resched / exit 的
 *    基础；本版不切 priv_stack）。
 * 2. 解析 rax[63:62]=class, rax[61:0]=nr。
 * 3. 已知 nr 的 class 不匹配 → -EINVAL；未知 nr → -ENOSYS（限流日志）。
 * 4. 结果写回 frame->rax。
 * ════════════════════════════════════════════════════════════════════════ */
extern "C" int64_t user_syscall_dispatch(x64_standard_context_v2* frame)
{
    const uint64_t entry_rax = frame->rax;
    const uint64_t nr        = sparrow_syscall_nr(entry_rax);
    const uint64_t cls       = sparrow_syscall_class(entry_rax);

    const uint64_t t_raw = read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);
    task* t = reinterpret_cast<task*>((uint64_t)t_raw);

    /* 防御：int 227 理论上只有 ring3 会发（DPL=3），但内核也能执行 int。
     * 没有 uctx/proc 就没有进程地址空间可操作，宁可返回错误也不追野指针。 */
    if (t == nullptr || t->uctx == nullptr || t->uctx->proc == nullptr) {
        pr_err("[usys] int227 without user context rax=0x%llx nr=%llu class=%llu\n",
               (unsigned long long)entry_rax, (unsigned long long)nr,
               (unsigned long long)cls);
        const int64_t bad = -EINVAL_V;
        frame->rax = (uint64_t)bad;
        return bad;
    }

    /* 保存用户现场：这是 v0.0.1 影子切换 / resched 回写的共同锚点。 */
    t->uctx->xtd_ctx = *frame;
    t->choose = task::ctx_choose::u_ctx;
    process* p = t->uctx->proc;

    int64_t ret = 0;

    switch (nr) {
    case SPARROW_NR_MMAP:
        if (cls != SPARROW_SC_SHADOW) {
            pr_warn("[usys] mmap wrong class=%llu (expect 1) -> EINVAL\n",
                    (unsigned long long)cls);
            ret = -EINVAL_V;
            break;
        }
        ret = do_mmap(p, frame);
        break;

    case SPARROW_NR_MUNMAP:
        if (cls != SPARROW_SC_SHADOW) {
            pr_warn("[usys] munmap wrong class=%llu (expect 1) -> EINVAL\n",
                    (unsigned long long)cls);
            ret = -EINVAL_V;
            break;
        }
        ret = do_munmap(p, frame);
        break;

    case SPARROW_NR_NANOSLEEP:
        if (cls != SPARROW_SC_BLOCK) {
            pr_warn("[usys] nanosleep wrong class=%llu (expect 2) -> EINVAL\n",
                    (unsigned long long)cls);
            ret = -EINVAL_V;
            break;
        }
        ret = do_nanosleep(t, frame);   // 成功 = 已切走，回不到这里
        break;

    case SPARROW_NR_EXIT:
        if (cls != SPARROW_SC_BLOCK) {            pr_warn("[usys] exit wrong class=%llu (expect 2) -> EINVAL\n",
                    (unsigned long long)cls);
            ret = -EINVAL_V;
            break;
        }
        do_exit(t, p, frame, frame->rdi);   // [[noreturn]]
        break;

    default:
        /* 未知 nr（含保留段与 class 3）→ -ENOSYS。
         * v0.0.0 无日志限流设施，直接一条告警；调用频率由用户程序控制。 */
        pr_warn("[usys] ENOSYS nr=%llu class=%llu\n",
                (unsigned long long)nr, (unsigned long long)cls);
        ret = -ENOSYS_V;
        break;
    }

    frame->rax = (uint64_t)ret;
    return ret;
}
