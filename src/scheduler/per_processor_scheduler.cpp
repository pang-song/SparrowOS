#include "arch/x86_64/Interrupt_system/loacl_processor.h"
#include "Scheduler/per_processor_scheduler.h"
#include "Scheduler/kthread_abi.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/abi/GS_complex.h"
#include "arch/x86_64/cpuid_intel.h"
#include "log/printk.h"
#include "panic.h"
#include "boot/panic_v2.h"
#include "debug/wraith_probe.h"   // WRAITH 首爆取证：自证指纹 / 面包屑 / 留证环
#include "Scheduler/sched_handoff.h" // [FIX-F3/F4/F5] 跨核 handoff 登记 / 调度门
#include "Scheduler/each_cpu_sched_cmplx.h" // 收归跳 1：每核调度域结构体 + 访问器
#include "Scheduler/fpu_switch.h"    // WP3：唯一换人点上的 xstate 切换
#include "Scheduler/tls_switch.h"    // 0.1 TLS：同一交接点上的 FS/GS base 切换
#include "arch/x86_64/mem_init.h"     // logical_processor_count
#include "init/init_fatal.h"          // sched_handoff_init 分配失败：boot 收尸
#include "memory/FreePagesAllocator.h"          // FPA 精确页分配（提交区 / 提交栈领地）
#include "memory/AddresSpace.h"                 // kspace_vm_table / enable_VMentry
#include "memory/main_phyaddr_access_window.h"  // PHYACC_VA（纯 RAM 走主窗口直映射）
#include "Scheduler/kill_waiter.h"             // 死亡唤醒：单等待者（terminate §7.4）
#include "user/group_terminate.h"               // 组终止 pending / resume 重定向

extern "C" void secure_hlt();
static void* secure_hlt_wrapper(void* unused) {
    (void)unused;
    secure_hlt();
    return nullptr;
}

namespace {
constexpr uint64_t kthread_yield_saved_stack_delta = 16 * sizeof(uint64_t);
constexpr uint32_t invalid_task_id = ~0u;

static inline KURD_t scheduler_default_kurd()
{
    return KURD_t(0, 0, module_code::SCHEDULER, Scheduler::SCHEDULER, 0, 0, err_domain::CORE_MODULE);
}

static inline KURD_t make_sched_set_state_fatal()
{
    KURD_t k = scheduler_default_kurd();
    k.event_code = Scheduler::SCHEDULER_EVENTS::EVENT_CODE_SET_STATE;
    k.reason = Scheduler::SCHEDULER_EVENTS::COMMON_FATAL_REASONS::STATE_TRANSITION_FAIL;
    return set_fatal_result_level(k);
}

// [方案 C] 预分配 ready_queue 节点失败：与 insert_ready_task 的入队失败同一 KURD 形状。
static inline KURD_t make_insert_ready_fail_kurd()
{
    KURD_t k = scheduler_default_kurd();
    k.event_code = Scheduler::SCHEDULER_EVENTS::EVENT_CODE_INSERT_READY_TASK;
    k.reason = Scheduler::SCHEDULER_EVENTS::COMMON_FAIL_REASONS::INSERT_FAIL;
    return set_result_fail_and_error_level(k);
}

static inline void panic_with_kurd(x64_standard_context_v2 *frame, KURD_t kurd)
{
    panic_v2(frame, "per_processor_scheduler: fatal scheduler error kurd=0x%llx",
             (unsigned long long)kurd_get_raw(kurd));
}

static inline void panic_with_kurd(KURD_t kurd)
{
    panic_v2(nullptr, "per_processor_scheduler: fatal scheduler error kurd=0x%llx",
             (unsigned long long)kurd_get_raw(kurd));
}

} // namespace


KURD_t per_processor_scheduler::default_kurd()
{
    return KURD_t(0,0,module_code::SCHEDULER,Scheduler::SCHEDULER,0,0,err_domain::CORE_MODULE);
}

KURD_t per_processor_scheduler::default_success()
{
    KURD_t kurd = default_kurd();
    kurd.result = result_code::SUCCESS;
    kurd.level = level_code::INFO;
    return kurd;
}

KURD_t per_processor_scheduler::default_fail()
{
    return set_result_fail_and_error_level(default_kurd());
}

KURD_t per_processor_scheduler::default_fatal()
{
    return set_fatal_result_level(default_kurd());
}
// ═══════════════════════════════════════════════════════════════════════════
// 每核调度域结构体（收归跳 1 + 跳 2）：溶解原 g_cpu_running[] / g_cpu_leaving[] /
// g_cpu_in_sched[] 三个 4096 项 .bss 数组、g_sched_commit[]、g_sched_ncpu，
// 以及原每核调度器数组（sched 成员，跳 2）。
// 结构体定义 / 访问器声明见 Scheduler/each_cpu_sched_cmplx.h。
// ═══════════════════════════════════════════════════════════════════════════
each_cpu_sched_cmplx* g_each_cpu_sched_cmplx = nullptr;
uint32_t g_each_cpu_sched_cmplx_ncpu = 0;

// ═══════════════════════════════════════════════════════════════════════════
// [FIX-H1] 交接提交区 —— 发布动作必须在「已经不在 prev 的栈上」之后执行
//
// 依据样本（TCG 默认档，各带 vmcore/寄存器上下文）：
//   fx003  #GP @ iretq：iret 帧槽被新属主的 kout 文本覆盖
//                      （"[NVMe] S26: size=0 zeros, sector_size=1\n" 直接落在 cs/rflags 槽）
//   fx004/005/007/008  #PF @ atomic_load_from `mov 0xf0(%rax)`：sched() 的局部 to_run
//                      在发布之后从旧栈重载，已被新属主覆盖成 0 / 0x5d2b271 / 0x1c81
//   → 只把 snap 搬出旧栈不够：发布之后 sched() 仍在【读】自己的旧栈帧、call 仍在【写】它。
//
// 本结构每核一份：帧放提交区，发布函数在独立提交栈上跑，最后从 frame iretq。
// 发布之后本核对旧栈零读写 ⇒ 新属主再怎么踩旧栈都踩不到交接数据。
//
// 分配方式（2026-12-06 设计方定稿）：
//   · 提交区本体是纯 RAM、内核生命周期、永不释放 → FPA 精确页分配
//     （BUDDY_ALLOC_EXACT），不登记独立 VM 区间，直接用主窗口 PHYACC_VA 访问。
//   · 每核提交栈不再各调一次 stack_alloc（那会产生 n 个互不相关的 2 页区间），
//     而是学 hdstacks：先在 kspace_vm_table 圈一块连续领地
//     "commit_stack_territory"（n × [4K guard + 4K 可用]），再在领地内逐核
//     只映射可用页；guard 页永久 not-present，栈溢出立即 #PF。
//     vminfo 因此只看到一块语义明确的领地，而不是 2n 个碎片区间。
// 结构体本体（sched_commit_area + each_cpu_sched_cmplx）已随收归挪进
// Scheduler/each_cpu_sched_cmplx.h：commit 是每核结构体的成员，必须对成员声明
// 可见。BSS 只留文件上方那一个指针 + 一个核数快照 —— 提交区按
// logical_processor_count 在首次调度前分配（见 sched_handoff_init），不再为
// MAX_PROCESSORS_COUNT 预留任何定长大数组。
// ═══════════════════════════════════════════════════════════════════════════

// 每核提交栈的可用页数（领地内每核另有 1 页 guard，见 sched_handoff_init）。
constexpr uint64_t k_commit_stack_pages = 1;

// asm（src/scheduler/yield.asm）：rsp 切到每核提交栈 → call sched_commit_publish →
// 从 &area->frame 恢复 GPR 并 iretq。不返回。
extern "C" [[noreturn]] void sched_commit_and_iret(sched_commit_area* a, uint8_t* stack_top);

// 在【每核 4 KiB 提交栈】上执行发布：此时本核已不在 prev 的栈上。
// 语义与旧交接点一致（task_lock 内换登记 + wake_pending 补投），只是发生时机后移。
//
// 本函数运行在 commit_stack_territory 内的 4 KiB 页上（栈底是不可访问的 guard
// page，踩穿即 #PF，不会静默改写 frame）：**禁止任何堆分配**（new / kalloc /
// FreePagesAllocator）。ready_queue 是侵入式链表——节点内嵌在 task 里，这里的
// 入队只做两次指针赋值，结构性地不需要分配，不再依赖「预先分配节点」的纪律。
extern "C" void sched_commit_publish(sched_commit_area* a)
{
    task* const prev = a->prev;
    task* const to_run = a->to_run;
    // 本核调度域结构体（GS 槽 6）：running / leaving / in_sched 的宿主，
    // 取代旧的 g_cpu_running[cpu] / g_cpu_leaving[cpu] / g_cpu_in_sched[cpu]。
    each_cpu_sched_cmplx& self = each_cpu_self();

    // ── FPU 切出（WP3）：必须发生在「本核宣告 prev 已离核」之前 ──────────
    // 收尸侧（user_process.cpp）在 sched_owner_cpu() < 0（running /
    // leaving 都不再指向 prev）之后才 process_release_resources →
    // delete uctx / free_task_area。若 XSAVES 晚于 leaving 清空，
    // 收尸可以先把 prev 的 uctx/xsave 区释放掉，而本核仍在 switch_out(prev)
    // 里往那块区写 → UAF。所以先把 prev 的状态存回它自己的区，再换登记。
    // 判据仍是 need_publish（== prev && prev != to_run）：只有真正换人才切 FPU。
    // 这里运行在提交栈上、尚未进任何锁区；switch_out 不分配、只碰 prev 的区与
    // CR0/XSAVE，安全。
    if (a->need_publish && prev != nullptr && prev != to_run)
        fpu::switch_out(prev);

    // ── TLS 切出（0.1）：与 FPU 同址、同样必须在 prev 宣告离核之前 ──────
    // 读 MSR 活值存回 prev->uctx：MSR 作为唯一事实来源，切出成本可忽略
    // （FSGSBASE 已关，规范路径下与 uctx 一致；留着也能兼容将来重开）。
    if (a->need_publish && prev != nullptr && prev != to_run)
        tls::switch_out(prev);

    if (a->need_publish) {
        bool enqueue = false;
        {
            spinlock_interrupt_about_guard gp(prev->task_lock);
            self.running = to_run;      // 本核登记换人（原 :319）
            if (prev->wake_pending) {
                prev->wake_pending = false;
                if (prev->get_state() == task_state_t::blocked) {
                    prev->priv_ctx.rax = prev->wake_pending_rax;
                    if (!prev->set_ready())
                        panic_with_kurd(make_sched_set_state_fatal());
                    enqueue = true;
                }
            }
            // 【丢唤醒修复 2026-11-30】清 leaving 必须也在这把 task_lock 内：
            // 唤醒侧（bq_flush_pending）在同一把锁内用 sched_owner_cpu() 判
            // 「是否还在本核栈上」。若 check wake_pending 之后、清 leaving 之前
            // 留窗口，唤醒侧会看到 leaving==prev，把 wake_pending 置位，
            // 而本次交接已经检查过它 → 永远没人补投，任务永久 blocked。
            // 实测形态：D2 消费者 waits-wakes==1、head-tail==1024、consumer 已空。
            self.leaving = nullptr;
            self.in_sched = 0;
        }
        if (enqueue) {
            // 与 insert_ready_task 的语义对齐：idle 不入 ready_queue（try_take 直接兜底）。
            // 其余前置条件已由上面 set_ready() 保证（非空、state==ready）。
            // [affinity] prev 刚在本核运行 ⇒ 本核必在它的允许集合内（创建期亲和不可变，
            // 偷取只挑允许的核），因此直接回本核队列；不需要 pick_cpu。
            if (!a->sched->is_the_idle_task(prev)) {
                spinlock_interrupt_about_guard gs2(a->sched->sched_lock);
                // 侵入式节点内嵌在 task 里：链接只是两次指针赋值，提交栈上零分配。
                // push_back 返回 false 只可能是「prev 已在某条链里」= 编排违约。
                if (!a->sched->ready_queue.push_back(*prev))
                    panic_with_kurd(make_insert_ready_fail_kurd());
            }
        }
    } else {
        // 到这里本核已在提交栈上、且（need_publish 时）登记/队列都已稳妥：
        // 现在才允许别的核把 prev 认领走、或让回收者释放 prev 的栈。
        self.leaving = nullptr;
        self.in_sched = 0;
    }

    // ── FPU 切入（WP3）：换人已全部登记完，to_run 已 set_running，不会被收尸 ──
    // 判据 = need_publish（== prev && prev != to_run）。
    //   · 直接落地路径（prev==to_run / prev==nullptr）在 sched() 里根本不进本函数
    //     （sched_commit_and_iret 只在 need_publish 时调用），它不改变当前执行
    //     上下文，因此不做 FPU 切换 —— 否则 prev==to_run 会变成自我 XSAVES→XRSTOR，
    //     既浪费又触发 switch_in 的「有区却 TS==0」断言；
    //   · prev==nullptr 同理：本核还没有「上一个任务」的寄存器状态可存。首个被
    //     调度任务若 area==nullptr，它自己的 switch_in 路径（下一次换人时）会把
    //     TS 置 1，首条 FPU 指令走 #NM 懒分配。
    // 后来者不要为了「补全」把它搬进 else 分支：那会造成重复恢复。
    if (a->need_publish && a->prev != a->to_run)
        fpu::switch_in(a->to_run);

    // ── TLS 切入（0.1）：换人已登记完，to_run 已 set_running ───────────
    // 无条件写 FS_BASE / KERNEL_GS_BASE；随后进入 ring3 的 asm 会用
    // swapgs 把 KERNEL_GS_BASE 换到 GS_BASE（见 yield.asm 的注释）。
    if (a->need_publish && a->prev != a->to_run)
        tls::switch_in(a->to_run);
}

void sched_handoff_init()
{
    uint32_t n = logical_processor_count;
    if (n == 0 || n > MAX_PROCESSORS_COUNT) n = MAX_PROCESSORS_COUNT;

    // [affinity] task::affinity 是 u64 掩码：CPU 数 > 64 时 1ull<<cpu 会越界，
    // 且高位无法表示。本跳不做位图扩容，直接 fail-fast，避免静默半支持。
    if (n > 64)
        init_fatal::halt(SRC_LOC());

    // ── 每核调度域结构体：纯 RAM + 内核生命周期，FPA 精确分配，主窗口直接访问 ──
    // 不登记独立 VM 区间：它不是设备/越界风险内存，没必要占用一块 VA 映射；
    // PHYACC_VA 是内核既有的「脚踏实地 RAM」访问方式（与 NVMe DMA 数组同源）。
    // 没有 free 路径：page_state_t::kernel_pinned 维持到 panic ——
    // 「明确不支持 CPU 热插拔」写死在结构体头注里，不是漏了释放。
    if (g_each_cpu_sched_cmplx != nullptr)
        return;

    const uint64_t bytes = (uint64_t)n * sizeof(each_cpu_sched_cmplx);
    const uint64_t pages = (bytes + 0xFFFull) >> 12;
    KURD_t alloc_kurd{};
    const phyaddr_t pbase = FreePagesAllocator::alloc(
        pages << 12,
        BUDDY_ALLOC_EXACT,
        page_state_t::kernel_pinned,
        alloc_kurd);
    if (pbase == FreePagesAllocator::INVALID_ALLOC_BASE || error_kurd(alloc_kurd))
        init_fatal::halt(SRC_LOC());
    g_each_cpu_sched_cmplx = reinterpret_cast<each_cpu_sched_cmplx*>(PHYACC_VA(pbase));
    // 先清字节区，再逐元素真构造 —— 「清零 ≠ 构造」（宪法 §3.4.1）：
    // sched（spinlock / idle task / list_doubly）与 commit 内含非平凡成员，
    // 只 memset 完就用不算已构造的对象。
    // 这里清的是【裸字节区】：FPA 分配回来的原始页（pages << 12 字节，页对齐），
    // 清完立刻逐元素 placement new，故按 §3.4.1 第 2/4 条走 void*（类型擦除 +
    // 注明字节区），不违反「结构体清零写 __builtin_memset(&obj, …)」那条。
    __builtin_memset(static_cast<void*>(g_each_cpu_sched_cmplx), 0, pages << 12);
    for (uint32_t i = 0; i < n; ++i) {
        new (&g_each_cpu_sched_cmplx[i]) each_cpu_sched_cmplx();
        // 收归跳 2：每核调度器的逐核构造 + placed_init（原 kinit.cpp 的
        // 「alloc 每核调度器数组 + 逐核 placement new」整段搬到这里，
        // 与结构体同一循环、同一 FPA 分配）。cx 用与旧 kinit 同法现算。
        gs_complex_t* cx = (gs_complex_t*)(conjucnt_GSs.vbase() + i * GS_COMPLEX_STRIDE);
        g_each_cpu_sched_cmplx[i].sched.placed_init(cx->stacks_ptr, i);
    }
    g_each_cpu_sched_cmplx_ncpu = n;

    // ── 提交栈领地：先圈地，再内部逐核映射（guard 页永久缺页）──
    // 布局（每核 stride = 1 guard + k_commit_stack_pages 可用）：
    //   [i*stride + 0] guard（不映射，#PF not-present）
    //   [i*stride + 1 .. i*stride + k] 可用栈，RSP 从栈顶向下长
    // VA 与 PA 偏移保持一致（与 hdstacks 领地同构），便于 vminfo/事后核对。
    const uint64_t pages_per_cpu = k_commit_stack_pages + 1;   // +1 guard
    const uint64_t territory_pages = (uint64_t)n * pages_per_cpu;
    KURD_t stack_kurd{};
    const phyaddr_t stack_pbase = FreePagesAllocator::alloc(
        territory_pages << 12,
        BUDDY_ALLOC_EXACT,
        page_state_t::kernel_pinned,
        stack_kurd);
    if (stack_pbase == FreePagesAllocator::INVALID_ALLOC_BASE || error_kurd(stack_kurd))
        init_fatal::halt(SRC_LOC());

    spinlock_interrupt_about_guard territory_guard(kspace_pagetable_modify_lock);

    const vaddr_t territory_vaddr = kspace_vm_table->alloc_available_space(
        territory_pages << 12, (uint32_t)(stack_pbase % 0x40000000));
    if (territory_vaddr == 0)
        init_fatal::halt(SRC_LOC());

    vm_interval territory = {
        .vpn    = territory_vaddr >> 12,
        .ppn    = stack_pbase >> 12,
        .npages = territory_pages,
        .access = KspacePageTable::PG_RW,
    };
    if (!kspace_vm_table->insert(true, true, territory, "commit_stack_territory"))
        init_fatal::halt(SRC_LOC());

    for (uint32_t i = 0; i < n; ++i) {
        const uint64_t off = ((uint64_t)i * pages_per_cpu + 1) << 12;
        vm_interval map = {
            .vpn    = (territory_vaddr + off) >> 12,
            .ppn    = (stack_pbase + off) >> 12,
            .npages = k_commit_stack_pages,
            .access = KspacePageTable::PG_RW,
        };
        KURD_t map_kurd = KspacePageTable::enable_VMentry(map);
        if (error_kurd(map_kurd))
            init_fatal::halt(SRC_LOC());

        sched_commit_area* const a = &g_each_cpu_sched_cmplx[i].commit;
        a->stack_base   = territory_vaddr + off;
        a->stack_top    = a->stack_base + (k_commit_stack_pages << 12);
        a->need_publish = 0;
    }
}

int sched_owner_cpu(const task* t)
{
    if (!t) return -1;
    // 未初始化（ncpu==0）时是空扫描：那时还没有任何任务被登记到任何核上，
    // 返回 -1 与事实一致；不再需要「退化为全界扫描」的兜底分支。
    const uint32_t n = g_each_cpu_sched_cmplx_ncpu;
    for (uint32_t i = 0; i < n; ++i) {
        const each_cpu_sched_cmplx& c = each_cpu_at(i);
        if ((const task*)c.running == t) return (int)i;
        if ((const task*)c.leaving == t) return (int)i;   // [FIX-H1] 仍在旧栈上
    }
    return -1;
}

bool sched_running_off_cpu(const task* t, uint32_t self_cpu)
{
    if (!t) return false;
    const uint32_t n = g_each_cpu_sched_cmplx_ncpu;
    for (uint32_t i = 0; i < n; ++i) {
        if (i == self_cpu) continue;
        const each_cpu_sched_cmplx& c = each_cpu_at(i);
        if ((const task*)c.running == t) return true;
        if ((const task*)c.leaving == t) return true;     // [FIX-H1] 还没离开旧栈
    }
    return false;
}

// ── [affinity] 创建期 CPU 亲和：u64 位图，0 = 无约束 ─────────────────────
// 字段在创建期写入、发布后只读（见 task.h），所以这里直接用普通读。
uint64_t scheduler_valid_cpu_mask()
{
    const uint32_t n = logical_processor_count;
    if (n == 0 || n >= 64) return ~0ull;
    return (1ull << n) - 1ull;
}

bool task_allows_cpu(const task* t, uint32_t cpu)
{
    if (t == nullptr) return false;
    const uint64_t aff = t->affinity;
    if (aff == 0) return true;               // 随波逐流：任核可跑、可偷
    if (cpu >= 64) return false;
    return (aff & (1ull << cpu)) != 0;
}

uint32_t task_pick_cpu(const task* t, uint32_t belonged, uint32_t fallback)
{
    const uint64_t aff = (t != nullptr) ? t->affinity : 0;
    if (aff == 0) return belonged;           // 无约束：沿用软亲和（上次核）
    const uint64_t m = aff & scheduler_valid_cpu_mask();
    if (m == 0) return fallback;             // 创建期已拒绝；防御字段被写坏
    if (belonged < 64 && (m & (1ull << belonged)) != 0) return belonged;
    return (uint32_t)__builtin_ctzll(m);
}

void per_processor_scheduler::sched()
{
    // ── [timer] 全程 IF=0（设计方 2026-12-06 决策）────────────────────────
    // 目的：定时器 ISR 不得落在「已选好 to_run」与「提交切换」之间 —— 否则
    // resched() 的「正在调度门」会把本次抢占请求连同 ISR 栈帧一起丢掉。
    // 真正切换的路径靠 iretq 用新任务帧的 RFLAGS 恢复 IF；只有「不换人」的
    // 落地路径会回到本函数末尾，届时按【进入时的真实 IF】还原（不能无条件 sti：
    // 本函数也可能是被中断里的 resched() 调进来的）。
    struct irq_off_scope {
        uint64_t flags;
        irq_off_scope() { asm volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory"); }
        ~irq_off_scope() { if (flags & (1ull << 9)) asm volatile("sti" ::: "memory"); }
    } irq_off;

    // ── WRAITH 首爆取证：入口指纹（连锁的「叶」；resched→next_task→sched）──
    WRAITH_TRACE("S0 sched pid=%u gs=%llx rsp=%llx tsk=%llx\n",
        (unsigned)fast_get_processor_id(),
        (unsigned long long)wraith::gs_now(),
        (unsigned long long)wraith::rsp_now(),
        (unsigned long long)wraith::now_running_task());
    const uint32_t self_cpu = fast_get_processor_id();
    // 即将切离本核的任务——本函数当前使用的内核栈正是它的栈。
    task* prev = (task*)read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);

    // [FIX-F4 / MS-1/2/4/5] 认领 to_run 时，跳过「仍登记在其它核 running」的任务：
    // 它可能已被唤醒并入队，但拥有核还没真正切离本栈——此刻绝不能立即恢复它。
    // 放回原队列尾延后，由拥有核在交接点换出登记后再认领（见下方交接段）。
    auto try_take = [&](per_processor_scheduler* s)->task* {
        spinlock_interrupt_about_guard g(s->sched_lock);
        size_t n = s->ready_queue.size();
        size_t examined = 0;
        while (examined < n) {
            task* popped = s->ready_queue.front();
            if (!popped) break;                 // 空链
            s->ready_queue.pop_front();         // 摘链（零分配、零释放）
            ++examined;
            if (sched_running_off_cpu(popped, self_cpu)) {
                s->ready_queue.push_back(*popped);   // 延后（重新链入）
                continue;
            }
            // [affinity] 硬约束：本核不在候选的允许集合内就绝不领走，放回原队列，
            // 由掩码内某个核在它自己的 sched() 里（扫描各队列时）领走。
            if (!task_allows_cpu(popped, self_cpu)) {
                s->ready_queue.push_back(*popped);   // 非法核延后
                continue;
            }
            return popped;
        }
        return nullptr;
    };
    // [FIX-F2 / MS-6 / FIX-H1] 在 to_run->task_lock 内把上下文写进【每核提交帧】
    // （不再是本函数栈上的 snap：那份帧在发布之后会被 prev 栈的新属主覆盖）。
    // 本核结构体经 GS 槽 6 取：不再有 cidx 索引，也就没有静默回绕分支。
    each_cpu_sched_cmplx& self_cplx = each_cpu_self();
    sched_commit_area* const area = &self_cplx.commit;
    task* to_run = nullptr;
    bool to_run_user = false;
    // ── kthread 斩杀检查点 B（draft §5.2）──────────────────────────────────
    // 选到候选之后、set_running() 之前自检 SIGNAL_KILL 位：命中则自裁并重选。
    //
    // 为什么检查必须在 try_take 之外：try_take 内部持 sched_lock，若在其中
    // 再取 candidate->task_lock 会形成 sched_lock → task_lock 逆序
    // （LockDiscipline 锁序：container_lock > qlock > task_lock > sched_lock）。
    // 这里 try_take 已返回、sched_lock 已释放，取 task_lock 合法。
    //
    // 为什么命中后必须 continue 重选：被裁候选已由 try_take 从 ready_queue
    // 弹出（ready 态不可能在等待/定时器队列上，无需再摘除）。若就地落地
    // （prev==to_run）会走 sched() 末尾的 atomic_load_from → iretq 进一个
    // 已 set_zombie 的任务；因此必须重选，让本轮 commit 区字段全部重算，
    // 绝不把被裁候选的脏 area->to_run / area->frame 提交出去。
    for (;;) {
        to_run = [&]()->task*{
            {
                task* c = try_take(this);
                if (c) return c;
            }
            for(uint64_t i=0;i<logical_processor_count;i++){
                per_processor_scheduler*other=get_other_scheduler(i);
                if(other==this)continue;
                task* c = try_take(other);
                if (c) return c;
            }
            return &this->idle;
        }();
        if (!to_run || (uint64_t)to_run < 0xFFFF800000000000ULL) {
            // 选出的任务是非内核指针（野 ready_queue 项 / 野 scheduler）—— 首爆即留证。
            WRAITH_LOG("S1 BAD-TO-RUN pid=%u to_run=%llx gs=%llx rsp=%llx\n",
                (unsigned)fast_get_processor_id(),
                (unsigned long long)(uint64_t)to_run,
                (unsigned long long)wraith::gs_now(),
                (unsigned long long)wraith::rsp_now());
            panic_with_kurd(default_fatal());
        }
        // 每轮重算提交区字段：上一轮可能是被裁掉的候选，脏值绝不能留给下一轮提交。
        area->prev = prev;
        area->to_run = to_run;
        area->sched = this;
        area->need_publish = (prev && prev != to_run) ? 1u : 0u;
        to_run_user = false;
        bool killed = false;
        {
        spinlock_interrupt_about_guard g1(to_run->task_lock);
        if (to_run->has_pending(SIGNAL_KILL)) {
            // 调度点自裁：绝不 set_running / 不写 GS / 不换帧 / 不计事件。
            // 该任务已由 try_take 从 ready_queue 弹出，且 ready 态不可能在
            // 等待/定时器队列上，故无需再摘除；zombie 的 prev 由 publish
            // 的 wake_pending&&blocked 门自然挡住，不会被塞回 ready。
            if (!to_run->set_zombie())
                panic_with_kurd(make_sched_set_state_fatal());
            to_run->wake_pending = false;   // 对齐下方清 pending，防 resurrect 带脏位
            killed = true;
        } else {
        // 组终止 resume 重定向（terminate 草案 §6.3）：pending 命中的用户任务
        // 不在提交区自裁（会递归换栈），改为落地到 priv_stack 的
        // group_terminate_main；set_running 后 to_run_user 由 choose=priv 自动变 false，
        // area->frame 取 priv_ctx（就是这里配好的重定向帧）。
        //
        // 安全点门：只有 choose==u_ctx（用户态现场 / 用户帧阻塞唤醒 / 尚未运行的
        // 新任务）才允许在这里转 shadow 自裁。若任务被抢占时正在内核 shadow
        // syscall（choose==priv，可能持 i_rwsem / kmutex / fd_lock / vm.lock），
        // 必须先恢复原内核路径把锁正常释放，等它返回 user_syscall_shadow_main
        // 的安全点由 user_deliver_pending 自裁——绝不在持锁中途把栈抽走，
        // 否则别的岛会永久自旋（草案 §7.1 锁纠缠边界）。
        if (to_run->task_class == task::task_class_t::user &&
            to_run->choose == task::ctx_choose::u_ctx &&
            (to_run->pending_signals & SIGNAL_TERMINATE) != 0) {
            user_prepare_group_terminate_redirect(to_run);
        }
        if (!to_run->set_running())
            panic_with_kurd(make_sched_set_state_fatal());
        to_run->belonged_processor_id=self_cpu;
        gs_u64_write(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX,(uint64_t)to_run);
        // [FIX-F4] 任务已被调度执行 → 任何先前被延后的唤醒意图已被“正在运行”满足，清除 pending
        // （状态已是 running，后续唤醒不会再置位，故此处无需额外锁）。
        to_run->wake_pending = false;
        // v0.0.0：用户上下文只加载 GPRs + iret；不碰 FPU / FS / GS。
        to_run_user = (to_run->choose == task::ctx_choose::u_ctx && to_run->uctx != nullptr);
        area->frame = to_run_user ? to_run->uctx->xtd_ctx : to_run->priv_ctx;
        switch(to_run->choose){
            case task::ctx_choose::priv :
            to_run->task_event_shift(task::event_type_t::run_kthread);
            break;
            case task::ctx_choose::u_ctx :
            to_run->task_event_shift(task::event_type_t::run_uthread   );
            break;
            case task::ctx_choose::vCPU :
            to_run->task_event_shift(task::event_type_t::run_vCPU);
            break;
            default:
            break;
        }
        }
        }
        if (killed) {
            /* 死亡统一出口：唤醒「杀了等它死」的等待者（已出 task_lock）。 */
            kill_waiter_on_death(to_run);
            continue;   // 重选
        }
        break;
    }
    // ── [timer] 时间片截止线 ────────────────────────────────────────────────
    // 无条件每 20 ms 续一次（含 idle —— 设计方决策：保留周期兜底 tick 换鲁棒性，
    // 丢唤醒/漏 IPI 最多 20 ms 必被本核自己捞回来）。
    // 只「记录 + 判更早」，真正的硬件写在 arm_if_needed 里按 5 µs 死区决定；
    // 位置必须在下面 need_publish 分支【之前】—— 那条分支里的
    // sched_commit_and_iret() 不返回，放到之后等于让所有换人路径漏掉续期。
    ktime::renew_slice(ktime::get_microsecond_stamp() + DEFALUT_TIMER_SPAN_MIUS);
    // ═══════════════════════════════════════════════════════════════════════
    // [FIX-H1] 交接：从这里开始，本核不得再读写 prev 的栈
    //
    // 旧实现把“登记换人 + prev 入队”放在 iretq 之前，而 iretq 的帧、sched() 的局部、
    // 后续 call 的返回地址全在 prev 的栈上 → 新属主一开跑就踩（样本 fx003..fx008）。
    //
    // 新顺序：
    //   ⓪ ready_queue 是侵入式链表：节点内嵌在 task 里，链接在 publish 里
    //      只做两次指针赋值，**不需要预分配**（旧方案 C 的 ready_spare 已删除）；
    //   ① 声明 leaving=prev（try_take / release_kthread 都会因此延后）；
    //   ② cli（保持到 iretq；帧里的 RFLAGS 再恢复 IF）；
    //   ③ 切到每核提交栈（asm 里 mov rsp）
    //   ④ 在提交栈上发布（登记换人 / 链接补投 / 清门）；
    //   ⑤ 从 frame iretq —— 旧栈从此零访问。
    //
    // prev==to_run / prev==nullptr 时没有“换栈”语义，仍走原来的就地落地路径：
    // 此时本核仍独占这片栈，没有任何别的核能认领它，旧栈无并发写者。
    //
    // [提交栈禁分配 · 历史] 旧 publish 在栈上就地 new 节点，会走 operator new →
    //   kalloc → alloc_heap → FreePagesAllocator::alloc → BCB DFS，这条深度随堆
    //   碎片增长的链（实测 ≥2112 B），最先踩到紧随栈底的 iret 帧，表现为 iretq
    //   #GP(cs=1)（rip=sched_commit_and_iret）。方案 C 用「切栈前预分配节点」
    //   绕过；侵入式改造后节点内嵌在 task 里，入队零分配，约束由结构保证。
    //   提交栈仍改为 commit_stack_territory 的 4 KiB 独立页，栈底自带未映射
    //   guard page —— 将来再踩穿是 #PF，而不是静默改写 frame。
    // ═══════════════════════════════════════════════════════════════════════
    if (area->need_publish) {
        self_cplx.leaving = prev;       // ①
        asm volatile("cli" ::: "memory");  // ②
        // v0.0.0：切到目标地址空间。用户任务 -> 其 AS；其余 -> gKernelSpace。
        // 内核高半区在所有 AS 共享，所以仍在 prev 栈上执行这段是安全的。
        if (to_run_user) {
            shift_addresSpace(to_run->uctx->as);
        } else if (gKernelSpace) {
            shift_addresSpace(gKernelSpace);
        }
        sched_commit_and_iret(
            area, reinterpret_cast<uint8_t*>(area->stack_top));  // ③④⑤（不返回）
    }
    if (self_cplx.running != to_run)
        self_cplx.running = to_run;
    // [FIX-F3 / MS-2/14] 提交切换：清本核“正在调度”门（此后本核不再回到本栈）。
    // （need_publish 路径的这道门在 sched_commit_publish() 里、提交栈上清；
    //   这里只覆盖 prev==to_run / prev==nullptr 的就地落地路径。）
    self_cplx.in_sched = 0;
    asm volatile("cli" ::: "memory");   // 就地落地同样先关中断；加载桩内亦有 cli 兜底
    to_run->atomic_load_from(&area->frame);   // [FIX-F2/H1] 提交帧落地
}
KURD_t per_processor_scheduler::insert_ready_task(task *task_ptr, bool front)
{
    namespace ev = Scheduler::SCHEDULER_EVENTS;
    KURD_t fail=default_fail();
    KURD_t success=default_success();
    fail.event_code=ev::EVENT_CODE_INSERT_READY_TASK;
    success.event_code=ev::EVENT_CODE_INSERT_READY_TASK;
    if(task_ptr==&idle){
        return success;
    }
    if(task_ptr==nullptr){
        fail.reason=ev::COMMON_FAIL_REASONS::NULL_TASK_PTR;
        return fail;
    }
    if(task_ptr->get_state()!=ready){
        fail.reason=ev::COMMON_FAIL_REASONS::BAD_TASK_TYPE;
        return fail;
    }
    if(front){
        if(!ready_queue.push_front(*task_ptr)){
            fail.reason=ev::COMMON_FAIL_REASONS::INSERT_FAIL;   // false = 已在某条链里（编排违约）
            return fail;
        }
    }else{
        if(!ready_queue.push_back(*task_ptr)){
            fail.reason=ev::COMMON_FAIL_REASONS::INSERT_FAIL;   // false = 已在某条链里（编排违约）
            return fail;
        }
    }
    return success;
}
void per_processor_scheduler::placed_init(per_processor_hardware_stack_t* stacks_ptr,
                                          uint32_t processor_id)
{
    task& t=this->idle;
    task::idle_specified_constructor(&t, processor_id);
    t.priv_ctx.core_ctx.idtctx.iret.rip=(uint64_t)&common_idle;
    t.priv_ctx.core_ctx.idtctx.iret.cs=K_cs_idx<<3;
    t.priv_ctx.core_ctx.idtctx.iret.ss=K_ds_ss_idx<<3;
    t.priv_stack_base=(vaddr_t)stacks_ptr->stack_idle_task;
    t.priv_stack_pages=sizeof(((per_processor_hardware_stack_t*)0)->stack_idle_task)>>12;
    t.priv_ctx.core_ctx.idtctx.iret.rsp=t.priv_stack_base+(t.priv_stack_pages<<12)-64;
    t.priv_ctx.core_ctx.idtctx.iret.rflags=INIT_DEFAULT_RFLAGS;
    t.choose=task::ctx_choose::priv;
    if (!t.set_ready())
        panic_with_kurd(make_sched_set_state_fatal());
}

// ═══════════════════════════════════════════════════════════════════════════
// [FIX-F3/F4/F5] 跨核 handoff 安全登记 + 每核调度门
//   依据样本：w13 `0x2C700` / wh02 双核同爆 / wl02 `this=0`
//   报告：Docs/Debug/WRAITH/WRAITH_multischedule_review.md §0/§4.1/§4.3；WRAITH_static_review.md §2.A
// ═══════════════════════════════════════════════════════════════════════════

per_processor_scheduler *get_self_scheduler()
{
    return (per_processor_scheduler*)read_gs_u64(PROCESSOR_SCHEDULER_GS_INDEX);
}

// ── 每核调度域结构体访问器（GS 槽 6）──────────────────────────────────────
// 本核热路径：直接解引用本核指针，无索引、无边界判断。
each_cpu_sched_cmplx& each_cpu_self()
{
    return *(each_cpu_sched_cmplx*)read_gs_u64(EACH_CPU_SCHED_CMPLX_GS_INDEX);
}

// 跨核扫描的唯一入口：上界 = g_each_cpu_sched_cmplx_ncpu。越界 0 容忍直接
// panic（设计方裁决 5，不兜底、不降级、不只记录）—— pid 可能来自被踩坏的
// task::belonged_processor_id，兜底只会把「索引被踩」变成野内存写；
// 宁可当场把它定性为真 bug。
each_cpu_sched_cmplx& each_cpu_at(uint32_t pid)
{
    if (pid >= g_each_cpu_sched_cmplx_ncpu)
        panic_with_kurd(set_fatal_result_level(scheduler_default_kurd()));
    return g_each_cpu_sched_cmplx[pid];
}


void per_processor_scheduler::next_task_with_routine()
{
    // ── WRAITH 首爆取证：this 自证（GS 真值 oracle）──
    // 调用者恒为「本核调度器」；this≠get_self_scheduler() 即帧/入参被踩。
    per_processor_scheduler* const self_sched = get_self_scheduler();
    if (this != self_sched) {
        WRAITH_LOG("N1 WILD-THIS pid=%u this=%llx self=%llx gs=%llx rsp=%llx\n",
            (unsigned)fast_get_processor_id(),
            (unsigned long long)(uint64_t)this,
            (unsigned long long)(uint64_t)self_sched,
            (unsigned long long)wraith::gs_now(),
            (unsigned long long)wraith::rsp_now());
        panic_with_kurd(default_fatal());
    }
    // [FIX-F3 / MS-2/14] 进入调度：置本核「正在调度」门。门在 sched() 提交切换前清除；
    // 期间 resched 见门即跳过（不嵌套）。
    each_cpu_self().in_sched = 1;
    // 调度
    sched();
}
// 收归跳 2：原每核调度器数组已溶解为 each_cpu_sched_cmplx::sched；
// 跨核取调度器统一走 each_cpu_at(pid)（上界 0 容忍 panic，见其访问器注释）。
per_processor_scheduler *get_other_scheduler(uint32_t pid)
{
    return &each_cpu_at(pid).sched;
}
bool per_processor_scheduler::is_the_idle_task(task *t)
{
    return t==(&this->idle);
}