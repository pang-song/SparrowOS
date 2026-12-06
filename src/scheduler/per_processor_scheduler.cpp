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
#include "arch/x86_64/mem_init.h"     // logical_processor_count
#include "init/init_fatal.h"          // sched_handoff_init 分配失败：boot 收尸
#include "memory/FreePagesAllocator.h"          // FPA 精确页分配（提交区 / 提交栈领地）
#include "memory/AddresSpace.h"                 // kspace_vm_table / enable_VMentry
#include "memory/main_phyaddr_access_window.h"  // PHYACC_VA（纯 RAM 走主窗口直映射）

extern "C" void secure_hlt();
static void* secure_hlt_wrapper(void* unused) {
    (void)unused;
    secure_hlt();
    return nullptr;
}

// ── sleep_queue_t::insert ──
KURD_t per_processor_scheduler::sleep_queue_t::insert(task* task_ptr)
{
    if (task_ptr == nullptr) return KURD_t();

    node* n = allocate_node(task_ptr);
    if (n == nullptr) return KURD_t();       /* 注入堆可失败 */

    if (!m_head) {
        m_head = m_tail = n;
        ++m_size;
        return KURD_t();
    }

    const miusecond_time_stamp_t new_stamp = task_ptr->min_wakeup_stamp;
    node* cur = m_head;
    while (cur) {
        task* cur_task = cur->value;
        if (cur_task && cur_task->min_wakeup_stamp > new_stamp) {
            break;
        }
        cur = cur->next;
    }

    if (!cur) {
        n->prev = m_tail;
        m_tail->next = n;
        m_tail = n;
        ++m_size;
        return KURD_t();
    }

    if (cur == m_head) {
        n->next = m_head;
        m_head->prev = n;
        m_head = n;
        ++m_size;
        return KURD_t();
    }

    n->next = cur;
    n->prev = cur->prev;
    cur->prev->next = n;
    cur->prev = n;
    ++m_size;
    return KURD_t();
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
void per_processor_scheduler::sleep_tasks_wake()
{
    // ── WRAITH 首爆取证探针（只读自证；不改任何时序）──
    // 报告 w13：本函数帧底保存槽 [rbp-0x268] 被「取时帧」覆盖 → 野 this=0x2C700。
    // 这里只增一个局部 oracle（GS 真值），用 this≠get_self_scheduler() 捕捉帧底被踩：
    //   · GS 真值不受任何栈槽污染影响，是最鲁棒的判定；
    //   · 刻意不加多余局部，尽量减少对帧布局的扰动（降低 Heisenbug 风险）。
    per_processor_scheduler* const self_sched = get_self_scheduler();
    WRAITH_TRACE("W0 sleep_wake pid=%u this=%llx self=%llx gs=%llx rsp=%llx\n",
        (unsigned)fast_get_processor_id(),
        (unsigned long long)(uint64_t)this,
        (unsigned long long)(uint64_t)self_sched,
        (unsigned long long)wraith::gs_now(),
        (unsigned long long)wraith::rsp_now());
    if (this != self_sched) {
        // 入口 this 即野（帧底保存槽在进入前已坏，或调用方传错）。
        WRAITH_LOG("W1 WILD-THIS-ENTRY pid=%u this=%llx self=%llx gs=%llx rsp=%llx\n",
            (unsigned)fast_get_processor_id(),
            (unsigned long long)(uint64_t)this,
            (unsigned long long)(uint64_t)self_sched,
            (unsigned long long)wraith::gs_now(),
            (unsigned long long)wraith::rsp_now());
        panic_with_kurd(default_fatal());
    }

    while (true) {
        constexpr uint8_t BATCH_MAX = 64;
        task* batch[BATCH_MAX];
        uint8_t batch_count = 0;
        KURD_t kurd;
        miusecond_time_stamp_t current_stamp = ktime::get_microsecond_stamp();

        {
            if (this != self_sched) {
                // 帧底 [rbp-0x268] 在同一次调用执行途中被覆盖（w13 崩点=line171）。
                // 用 GS 真值 self_sched 判定：不依赖任何栈槽。
                WRAITH_LOG("W2 SLOT-CLOBBER@1 pid=%u this=%llx self=%llx gs=%llx rsp=%llx\n",
                    (unsigned)fast_get_processor_id(),
                    (unsigned long long)(uint64_t)this,
                    (unsigned long long)(uint64_t)self_sched,
                    (unsigned long long)wraith::gs_now(),
                    (unsigned long long)wraith::rsp_now());
                panic_with_kurd(default_fatal());
            }
            spinlock_interrupt_about_guard g(this->sched_lock);
            while (batch_count < BATCH_MAX) {
                task** candidate = this->sleep_queue.front();
                if (!candidate) break;
                task* candidate_task = *candidate;
                if (candidate_task->min_wakeup_stamp > current_stamp) break;
                this->sleep_queue.pop_front();
                batch[batch_count++] = candidate_task;
            }
        }
        if (batch_count == 0) break;

        for (uint8_t i = 0; i < batch_count; i++) {
            spinlock_interrupt_about_guard g(batch[i]->task_lock);
            batch[i]->on_blockers_queue_bit = false;
            if (!batch[i]->set_ready())
                panic_with_kurd(make_sched_set_state_fatal());
        }

        {
            if (this != self_sched) {
                // ← 与 w13 崩溃点（第三条 g(this->sched_lock)）同址。
                WRAITH_LOG("W3 SLOT-CLOBBER@3 pid=%u this=%llx self=%llx gs=%llx rsp=%llx\n",
                    (unsigned)fast_get_processor_id(),
                    (unsigned long long)(uint64_t)this,
                    (unsigned long long)(uint64_t)self_sched,
                    (unsigned long long)wraith::gs_now(),
                    (unsigned long long)wraith::rsp_now());
                panic_with_kurd(default_fatal());
            }
        }
        // [affinity] 睡眠到期不一定回「正在跑定时器的那一核」：按掩码选落点。
        // 旧实现一律入 this 队列，对绑核睡眠者是错的落点（虽会被 try_take 挡住，
        // 但要多绕一圈才被允许的核领走）。affinity==0 时 pick 返回 belonged。
        for (uint8_t i = 0; i < batch_count; i++) {
            task* w = batch[i];
            const uint32_t target_cpu = task_pick_cpu(
                w, w->belonged_processor_id, fast_get_processor_id());
            per_processor_scheduler* target = get_other_scheduler(target_cpu);
            spinlock_interrupt_about_guard g(target->sched_lock);
            kurd = target->insert_ready_task(w);
            if (error_kurd(kurd)) {
                panic_with_kurd(kurd);
            }
        }
    }
}
task* volatile g_cpu_running[MAX_PROCESSORS_COUNT];
task* volatile g_cpu_leaving[MAX_PROCESSORS_COUNT];   // [FIX-H1] 正在离开本核栈的任务
volatile uint8_t g_cpu_in_sched[MAX_PROCESSORS_COUNT];
uint32_t g_sched_ncpu = 0;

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
// BSS 只留 g_sched_commit 指针。
// ═══════════════════════════════════════════════════════════════════════════
struct sched_commit_area {
    x64_standard_context_v2 frame;              // 必须是首字段：asm 直接用 &area 当帧指针
    // 发布专用栈：领地内每核 4 KiB 可用页；[stack_base-4K, stack_base) 是未映射的
    // guard page，栈向低处长、踩穿即 #PF（not-present），不会再静默改写 frame。
    // stack_top 是 asm 的 rsi（初始 rsp）。
    vaddr_t  stack_base;
    vaddr_t  stack_top;
    per_processor_scheduler* sched;             // 本核调度器（补投 prev 要拿 sched_lock）
    task*    prev;
    task*    to_run;
    uint32_t cpu;
    uint32_t need_publish;                      // prev && prev != to_run
    // [方案 C] 预先分配好的 ready_queue 节点：由 sched() 在 prev 的内核栈上、
    // 任何自旋锁之外、cli 之前准备好；publish 在 4 KiB 提交栈上只做链接，不再分配。
    // 未用掉时留作本核下一次的备用节点（提交栈上不 free：释放路径同样可能变深）。
    // 只由本核 sched()/publish 触碰。
    Ktemplats::list_doubly<task*>::node_handle* ready_spare;
};

// BSS 里只留数组指针：提交区按 logical_processor_count 在首次调度前堆分配
// （见 sched_handoff_init）。这样 .bss 不再为 MAX_PROCESSORS_COUNT 预留一份
// sched_commit_area 大数组。
static sched_commit_area* g_sched_commit = nullptr;

// 每核提交栈的可用页数（领地内每核另有 1 页 guard，见 sched_handoff_init）。
constexpr uint64_t k_commit_stack_pages = 1;

// asm（src/scheduler/yield.asm）：rsp 切到每核提交栈 → call sched_commit_publish →
// 从 &area->frame 恢复 GPR 并 iretq。不返回。
extern "C" [[noreturn]] void sched_commit_and_iret(sched_commit_area* a, uint8_t* stack_top);

// 在【每核 4 KiB 提交栈】上执行发布：此时本核已不在 prev 的栈上。
// 语义与旧交接点一致（task_lock 内换登记 + wake_pending 补投），只是发生时机后移。
//
// [方案 C] 本函数运行在 commit_stack_territory 内的 4 KiB 页上（栈底是不可访问的 guard
// page，踩穿即 #PF，不会静默改写 frame）：**禁止任何堆分配**（new / kalloc /
// FreePagesAllocator / list_doubly::allocate_node）。ready_queue 节点由 sched()
// 在切栈之前预先分配好（a->ready_spare），这里只做链接。
extern "C" void sched_commit_publish(sched_commit_area* a)
{
    const uint32_t cpu = a->cpu;
    task* const prev = a->prev;
    task* const to_run = a->to_run;

    if (a->need_publish && cpu < MAX_PROCESSORS_COUNT) {
        bool enqueue = false;
        {
            spinlock_interrupt_about_guard gp(prev->task_lock);
            g_cpu_running[cpu] = to_run;      // 本核登记换人（原 :319）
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
            // 留窗口，唤醒侧会看到 g_cpu_leaving==prev，把 wake_pending 置位，
            // 而本次交接已经检查过它 → 永远没人补投，任务永久 blocked。
            // 实测形态：D2 消费者 waits-wakes==1、head-tail==1024、consumer 已空。
            g_cpu_leaving[cpu] = nullptr;
            g_cpu_in_sched[cpu] = 0;
        }
        if (enqueue) {
            // 与 insert_ready_task 的语义对齐：idle 不入 ready_queue（try_take 直接兜底）。
            // 其余前置条件已由上面 set_ready() 保证（非空、state==ready）。
            // [affinity] prev 刚在本核运行 ⇒ 本核必在它的允许集合内（创建期亲和不可变，
            // 偷取只挑允许的核），因此直接回本核队列；不需要 pick_cpu。
            if (!a->sched->is_the_idle_task(prev)) {
                spinlock_interrupt_about_guard gs2(a->sched->sched_lock);
                if (!a->sched->ready_queue.link_prepared_back(a->ready_spare))
                    panic_with_kurd(make_insert_ready_fail_kurd());   // 节点缺失=编排违约
                a->ready_spare = nullptr;   // 句柄已归链表
            }
        }
        // 未入队（无 wake / 非 blocked / idle）时 ready_spare 原样留给下一次。
    } else if (cpu < MAX_PROCESSORS_COUNT) {
        // 到这里本核已在提交栈上、且（need_publish 时）登记/队列都已稳妥：
        // 现在才允许别的核把 prev 认领走、或让回收者释放 prev 的栈。
        g_cpu_leaving[cpu] = nullptr;
        g_cpu_in_sched[cpu] = 0;
    }
}

void sched_handoff_init()
{
    uint32_t n = logical_processor_count;
    if (n == 0 || n > MAX_PROCESSORS_COUNT) n = MAX_PROCESSORS_COUNT;
    g_sched_ncpu = n;

    // [affinity] task::affinity 是 u64 掩码：CPU 数 > 64 时 1ull<<cpu 会越界，
    // 且高位无法表示。本跳不做位图扩容，直接 fail-fast，避免静默半支持。
    if (n > 64)
        init_fatal::halt(SRC_LOC());

    // ── 提交区本体：纯 RAM + 内核生命周期，FPA 精确分配，主窗口直接访问 ──
    // 不登记独立 VM 区间：它不是设备/越界风险内存，没必要占用一块 VA 映射；
    // PHYACC_VA 是内核既有的「脚踏实地 RAM」访问方式（与 NVMe DMA 数组同源）。
    if (g_sched_commit != nullptr)
        return;

    const uint64_t commit_bytes = (uint64_t)n * sizeof(sched_commit_area);
    const uint64_t commit_pages = (commit_bytes + 0xFFFull) >> 12;
    KURD_t commit_kurd{};
    const phyaddr_t commit_pbase = FreePagesAllocator::alloc(
        commit_pages << 12,
        BUDDY_ALLOC_EXACT,
        page_state_t::kernel_pinned,
        commit_kurd);
    if (commit_pbase == FreePagesAllocator::INVALID_ALLOC_BASE || error_kurd(commit_kurd))
        init_fatal::halt(SRC_LOC());
    g_sched_commit = reinterpret_cast<sched_commit_area*>(PHYACC_VA(commit_pbase));
    __builtin_memset(g_sched_commit, 0, commit_pages << 12);

    for (uint32_t i = 0; i < MAX_PROCESSORS_COUNT; ++i) {
        g_cpu_running[i] = nullptr;
        g_cpu_leaving[i] = nullptr;
        g_cpu_in_sched[i] = 0;
    }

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

        sched_commit_area* const a = &g_sched_commit[i];
        a->stack_base   = territory_vaddr + off;
        a->stack_top    = a->stack_base + (k_commit_stack_pages << 12);
        a->cpu          = i;
        a->need_publish = 0;
        a->ready_spare  = nullptr;
    }
}

int sched_owner_cpu(const task* t)
{
    if (!t) return -1;
    // 未初始化时退化为全界扫描（保证正确性优先于性能）。
    const uint32_t n = g_sched_ncpu ? g_sched_ncpu : MAX_PROCESSORS_COUNT;
    for (uint32_t i = 0; i < n; ++i) {
        if ((const task*)g_cpu_running[i] == t) return (int)i;
        if ((const task*)g_cpu_leaving[i] == t) return (int)i;   // [FIX-H1] 仍在旧栈上
    }
    return -1;
}

bool sched_running_off_cpu(const task* t, uint32_t self_cpu)
{
    if (!t) return false;
    const uint32_t n = g_sched_ncpu ? g_sched_ncpu : MAX_PROCESSORS_COUNT;
    for (uint32_t i = 0; i < n; ++i) {
        if (i == self_cpu) continue;
        if ((const task*)g_cpu_running[i] == t) return true;
        if ((const task*)g_cpu_leaving[i] == t) return true;     // [FIX-H1] 还没离开旧栈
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

    // [FIX-F4 / MS-1/2/4/5] 认领 to_run 时，跳过「仍登记在其它核 g_cpu_running[]」的任务：
    // 它可能已被唤醒并入队，但拥有核还没真正切离本栈——此刻绝不能立即恢复它。
    // 放回原队列尾延后，由拥有核在交接点换出登记后再认领（见下方交接段）。
    auto try_take = [&](per_processor_scheduler* s)->task* {
        spinlock_interrupt_about_guard g(s->sched_lock);
        size_t n = s->ready_queue.size();
        size_t examined = 0;
        while (examined < n) {
            task** candidate = s->ready_queue.front();
            if (!candidate) { s->ready_queue.pop_front(); ++examined; continue; }
            task* popped = *candidate;
            s->ready_queue.pop_front();
            ++examined;
            if (popped && sched_running_off_cpu(popped, self_cpu)) {
                s->ready_queue.push_back(popped);   // 延后
                continue;
            }
            // [affinity] 硬约束：本核不在候选的允许集合内就绝不领走，放回原队列，
            // 由掩码内某个核在它自己的 sched() 里（扫描各队列时）领走。
            if (popped && !task_allows_cpu(popped, self_cpu)) {
                s->ready_queue.push_back(popped);   // 非法核延后
                continue;
            }
            return popped;
        }
        return nullptr;
    };
    task* to_run=[&]()->task*{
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
    // [FIX-F2 / MS-6 / FIX-H1] 在 to_run->task_lock 内把上下文写进【每核提交帧】
    // （不再是本函数栈上的 snap：那份帧在发布之后会被 prev 栈的新属主覆盖）。
    const uint32_t cidx = self_cpu < g_sched_ncpu ? self_cpu : 0;
    sched_commit_area* const area = &g_sched_commit[cidx];
    area->cpu = self_cpu;
    area->prev = prev;
    area->to_run = to_run;
    area->sched = this;
    area->need_publish = (prev && prev != to_run && self_cpu < MAX_PROCESSORS_COUNT) ? 1u : 0u;
    {
    spinlock_interrupt_about_guard g1(to_run->task_lock);
    if (!to_run->set_running())
        panic_with_kurd(make_sched_set_state_fatal());
    to_run->belonged_processor_id=self_cpu;
    gs_u64_write(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX,(uint64_t)to_run);
    // [FIX-F4] 任务已被调度执行 → 任何先前被延后的唤醒意图已被“正在运行”满足，清除 pending
    // （状态已是 running，后续唤醒不会再置位，故此处无需额外锁）。
    to_run->wake_pending = false;
    area->frame = to_run->priv_ctx;   // [FIX-F2/MS-6] 锁内快照（避免与并发 kthread_common_save 撕裂）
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
    //   ⓪ 在 prev 的 32 KB 内核栈上、所有自旋锁之外、cli 之前，把 ready_queue 节点
    //      预分配好（方案 C）；publish 在 4 KiB 提交栈上只链接，绝不分配；
    //   ① 声明 g_cpu_leaving[cpu]=prev（try_take / release_kthread 都会因此延后）；
    //   ② cli（保持到 iretq；帧里的 RFLAGS 再恢复 IF）；
    //   ③ 切到每核提交栈（asm 里 mov rsp）
    //   ④ 在提交栈上发布（登记换人 / 链接补投 / 清门）；
    //   ⑤ 从 frame iretq —— 旧栈从此零访问。
    //
    // prev==to_run / prev==nullptr 时没有“换栈”语义，仍走原来的就地落地路径：
    // 此时本核仍独占这片栈，没有任何别的核能认领它，旧栈无并发写者。
    //
    // [方案 C 根因] 旧提交栈只有 2 KB 且紧贴 frame。旧 publish 在栈上就地 new
    //   节点，会走 operator new → kalloc → alloc_heap → FreePagesAllocator::alloc
    //   → BCB DFS，这条深度随堆碎片增长的链（实测 ≥2112 B），最先踩到紧随栈底的
    //   iret 帧，表现为 iretq #GP(cs=1)（rip=sched_commit_and_iret）。
    //   现在：① 分配提到 ⓪；② 提交栈改为 commit_stack_territory 的 4 KiB 独立页，栈底自带
    //   未映射 guard page —— 将来再踩穿是 #PF，而不是静默改写 frame。
    // ═══════════════════════════════════════════════════════════════════════
    if (area->need_publish) {
        if (!area->ready_spare) {
            area->ready_spare = ready_queue.prepare_node(prev);
            if (!area->ready_spare) panic_with_kurd(make_insert_ready_fail_kurd());
        } else {
            // 备用节点来自上一次调度，其 value 可能是别的 task；链接前重设。
            ready_queue.prepared_set_value(area->ready_spare, prev);
        }
        g_cpu_leaving[self_cpu] = prev;    // ①
        asm volatile("cli" ::: "memory");  // ②
        sched_commit_and_iret(
            area, reinterpret_cast<uint8_t*>(area->stack_top));  // ③④⑤（不返回）
    }
    if (self_cpu < MAX_PROCESSORS_COUNT) {
        if ((const task*)g_cpu_running[self_cpu] != to_run)
            g_cpu_running[self_cpu] = to_run;
    }
    // [FIX-F3 / MS-2/14] 提交切换：清本核“正在调度”门（此后本核不再回到本栈）。
    // （need_publish 路径的这道门在 sched_commit_publish() 里、提交栈上清；
    //   这里只覆盖 prev==to_run / prev==nullptr 的就地落地路径。）
    if (self_cpu < MAX_PROCESSORS_COUNT) g_cpu_in_sched[self_cpu] = 0;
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
        if(!ready_queue.push_front(task_ptr)){
            fail.reason=ev::COMMON_FAIL_REASONS::INSERT_FAIL;
            return fail;
        }
    }else{
        if(!ready_queue.push_back(task_ptr)){
            fail.reason=ev::COMMON_FAIL_REASONS::INSERT_FAIL;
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
per_processor_scheduler* global_schedulers = nullptr;

// ═══════════════════════════════════════════════════════════════════════════
// [FIX-F3/F4/F5] 跨核 handoff 安全登记 + 每核调度门
//   依据样本：w13 `0x2C700` / wh02 双核同爆 / wl02 `this=0`
//   报告：Docs/Debug/WRAITH/WRAITH_multischedule_review.md §0/§4.1/§4.3；WRAITH_static_review.md §2.A
// ═══════════════════════════════════════════════════════════════════════════

per_processor_scheduler *get_self_scheduler()
{
    return (per_processor_scheduler*)read_gs_u64(PROCESSOR_SCHEDULER_GS_INDEX);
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
    {
        const uint32_t c = fast_get_processor_id();
        if (c < MAX_PROCESSORS_COUNT) g_cpu_in_sched[c] = 1;
    }
    // 睡眠队列超时唤醒
    sleep_tasks_wake();

    // 调度
    sched();
}
per_processor_scheduler *get_other_scheduler(uint32_t pid)
{
    return &global_schedulers[pid];
}
bool per_processor_scheduler::is_the_idle_task(task *t)
{
    return t==(&this->idle);
}