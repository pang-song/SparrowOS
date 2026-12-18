#pragma once
#include "Scheduler/scheduler_types.h"
#include "Scheduler/pending_signal.h"   // pending_signals 位图（TERMINATE / KILL）
#include "arch/x86_64/abi/pt_regs.h"
#include "arch/x86_64/abi/base.h"
#include "util/lock.h"
#include "memory/AddresSpace.h"
#include "ummu/fault.h"          /* ummu_fault_ctx_t（在途 #PF 现场） */
#include "Scheduler/obs.h"       /* task_obs：syscall / #PF 观测账本 */
#include "lib/Ktemplats.h"       /* ListIntrusiveNode（ready_queue 侵入式钩子） */

class task_pool;
struct process;
struct futex_bucket;

// ── 调度链钩子（侵入式，零分配）────────────────────────────────────────────
// ready_queue 不再由容器分配节点，节点内嵌在 task 里。
//
// 为什么单独一个标准布局基类，而不是直接 members + offsetof(task, …)：
//   task 有 public / private 混合数据成员，**不是 standard-layout**，
//   offsetof(task, …) 会触发 -Winvalid-offsetof（-Wall 已开）。
//   把节点放在标准布局基类上，offsetof 落在基类（合法、零告警），
//   owner() 再 static_cast 下转回 task。
//
// 拷贝纪律：本结构随 task 被 memcpy 复制（task_pool::spawn / commit /
//   get_by_tid），`prev/next/linked` 会跟着复制。现有拷贝源都是默认构造、
//   未入链的临时量 ⇒ 副本也未入链，语义正确。若将来在「已入链」状态下拷贝，
//   必须对副本清 linked（同 task::timer_node 的拷贝纪律，见 ktime.h）。
struct task_sched_links {
    Ktemplats::ListIntrusiveNode ready_node{};
    // 等待队列节点：与 ready_node **互斥、不复用**（一个 task 同一时刻要么在
    // ready 链、要么在至多一条等待队列链上；共用节点会让「现在挂在哪」变成隐式
    // 状态，排障困难）。值初始化 = 未入链。
    Ktemplats::ListIntrusiveNode wait_node{};
};

struct u_ctx_t {
    x64_standard_context_v2 xtd_ctx;   // v0.0.0：唯一参与加载的用户上下文（GPRs + iret）
    AddressSpace* as;
    // 反指所属 PCB：只有用户执行流有 u_ctx；内核线程 uctx == nullptr。
    process* proc = nullptr;
    // ── 0.1 起按任务保存的用户态状态（只有这三项）──
    //   fs_base    : TLS 基址；arch_prctl(ARCH_SET_FS) 写它，任务切换时落 IA32_FS_BASE。
    //   gs_base    : 用户 GS base（0.1 TLS）；arch_prctl(ARCH_SET_GS) 写它，任务切换时
    //                落 IA32_KERNEL_GS_BASE —— 内核态 swapgs 之后那里才是「用户 base」。
    //   xsave_area : FPU 状态区，64 B 对齐、懒分配；nullptr = 该任务从未用过 FPU。
    //   xsave_size : 该区容量（由 boot 的全局 xstate 档位决定；将来 AMX 分层才逐任务不同）。
    //
    // 为什么这里没有 xcr0_mask / cr4_mask / drs（2026-12-08 剪枝）：
    //   · XCR0 与 CR4 是**每 CPU** 的控制寄存器，不是每任务状态：任务迁移到另一颗核，
    //     这两个寄存器不会跟着走，per-task 副本只会制造"看起来保存了"的假象。
    //     XCR0 由 boot 一次定全局（FPU 掩码，见 fpu_xstate_storage_draft.md），
    //     CR4 固定位在 boot 设好；SMAP 这类临时位用 stac/clac 在原处开关。
    //   · DR 在支持调试/断点之前无人写，drs[8] 是 64 B 的死重量。
    vaddr_t fs_base    = 0;
    vaddr_t gs_base    = 0;
    void*   xsave_area = nullptr;
    uint64_t xsave_size = 0;
    // 0.1 线程共享 AS：本线程当前是否持有 as 的引用（创建 = true，退出 put_ref
    // 后置 false）。收尸路径据此只为「还没释放过」的线程补一次 put_ref，
    // 避免正常退出线程被二次递减。
    bool as_ref_held = false;
};

class task : public task_sched_links {
public:
    enum event_type_t {
        init,
        run_kthread,
        run_uthread,
        run_vCPU,
        offline,
        sleep,
        wait_io,
        wait_other,
        wait_mutex,
        event_type_COUNT
    };

    // 执行实体身份：创建函数内部写死、终生只读。
    // 与 uctx 正交——用户实体可以借用内核执行上下文（uctx==nullptr），
    // 身份仍是 user；kill 策略只认本字段，绝不看 uctx。
    enum class task_class_t : uint8_t {
        unset  = 0,   // 未声明 → 不可杀 + 拒绝启动（fail-safe）
        kernel = 1,   // 内核执行实体（驱动线程、内核守护）
        user   = 2,   // 用户执行实体（哪怕当前用内核上下文跑）
    };

    bool on_blockers_queue_bit = false;
    // 等待队列标签（sync_wait_kind_t）：仅在 on_blockers_queue_bit==true 期间有效。
    // 由 block_if_equal_tagged 在 task_lock 内写入，bq_flush_pending 出队时清零；
    // 排队期间冻结，唤醒侧可在持有队列锁时只读它来决定醒几个。
    uint8_t wait_kind = 0;
    // [FIX-F4 / MS-1/4] 延迟唤醒位：唤醒者发现本任务「仍登记在某个核的 running 登记里」
    // （= 还没真正切离自己那片内核栈）时置位，绝不 set_ready/异核入队；
    // 由拥有核在 sched() 交接点补投（见 per_processor_scheduler::sched）。
    volatile bool wake_pending = false;
    // 延迟唤醒时随行携带的 priv_ctx.rax 编码（block_if_equal 的返回：1 = 已阻塞后被唤醒）。
    // bit1 曾是「超时唤醒」，随 5s 超时兜底一起删除（2026-11-06 第 4 跳）。
    volatile uint64_t wake_pending_rax = 0;
    uint32_t belonged_processor_id = 0;
    // ── [affinity] 创建期 CPU 亲和掩码（2026-12-06）────────────────────────
    // 有效位 = [0, logical_processor_count)，boot 期已断言该值 ≤ 64。
    //   0    → 无硬约束（"随波逐流"）：任意核可运行、可被偷取；唤醒仍按
    //          belonged_processor_id 做软亲和。
    //   非 0 → 硬约束：只允许在置位的 CPU 上运行。若落点核不在掩码内，
    //          它宁可留在别的核队列里等允许的核来领，也不会被非法核偷走。
    // 生命周期：创建期由 creat_kthread 写入，发布到 ready_queue 之后【只读】；
    //          本跳不提供运行期改亲和，因此调度器读侧不加锁、不加原子。
    // 拷贝纪律：task 在 task_pool::spawn() 里被拷贝进树节点、get_by_tid 里被
    //          栈上构造——这两处 affinity 必须为 0（默认值），否则裸字段会被
    //          复制成两份语义。分配/写入只允许发生在 spawn() 之后。
    uint64_t affinity = 0;
    // 身份（见 task_class_t）。拷贝纪律同 affinity：
    //   task_pool::spawn() 把 task 拷进树节点、get_by_tid() 在栈上构造，
    //   裸字段会被复制成两份语义。默认 unset；只在创建后、发布前写入。
    task_class_t task_class = task_class_t::unset;
    // 远程斩杀 / 组终止统一 pending 位图（Scheduler/pending_signal.h）。
    // 唯一写者是 killer / 组终止发起者（在 target->task_lock 内）；
    // 唯一读者是 victim 自己（拥有核）在调度点 / 私影落地 / syscall 入口自检。
    //   SIGNAL_TERMINATE：user 组终止（exit_group / fault 连坐）
    //   SIGNAL_KILL     ：kthread 内部斩杀（request_kill；kernel 杀 kernel）
    uint32_t pending_signals = 0;
    uint64_t pending_status  = 0;
    uint8_t  pending_kind    = 0;      // termination_kind_t 数值

    // exit_group 自发起：do_exit_group 在 int-227 栈上只登记这里，落 priv
    // shadow 后由 group_terminate_main 在 priv_stack（IF=1）上发起广播。
    // 与 pending_*（兄弟方向）分开，避免「自己 pending 自己」的语义混淆。
    uint64_t self_exit_status  = 0;
    bool     self_exit_pending = false;

    // 「杀了等它死」的单等待者（terminate 草案 §7.4）。victim 的 task_lock
    // 保护；on_death 出锁后才唤醒 waiter（两个 task_lock 不嵌套）。
    // waiting_on 是等待方自己的反指：on_death 撤销，防止目标释放后仍被指向。
    // 见 Scheduler/kill_waiter.h。
    task* kill_waiter = nullptr;
    task* waiting_on  = nullptr;

    // 位图查询（调用方必须已持有 task_lock，或确认无并发写者）。
    bool has_pending(uint32_t bit) const { return (pending_signals & bit) != 0; }
    // fault → 组终止的现场：异常入口填，priv 落地后 group_terminate_main 读。
    uint8_t  fault_vec       = 0;
    uint32_t fault_err       = 0;
    uint64_t fault_cr2       = 0;
    uint64_t fault_rip       = 0;
    bool     fault_cr2_valid = false;

    spinlock_cpp_t task_lock;
    // 高精度睡眠的定时器节点（每核 deadline 队列；节点内嵌，零分配零释放）。
    // 拷贝纪律：值初始化只保证「新构造」的这一份是零；task 被 task_pool::spawn()
    //          拷进树节点时 rb.queued 会跟着 memcpy 复制 ⇒ 若将来在「已入队」状态
    //          下拷贝 task，必须对副本调 ktime::timer_node_reset()。
    ktime::timer_node timer_node = {};
    x64_standard_context_v2 priv_ctx = {};
    vaddr_t priv_stack_base = 0;
    uint32_t priv_stack_pages = 0;
    // 线程名：独占堆字符串（char*），构造时注入、析构时无条件释放。
    // 公开可见：kshell / panic 事后分析（dev_tools/postmortem）把它当作
    // 「人机共同理解的锚点」，按 offsetof 直接读，不为此绕私有访问。
    char* name = nullptr;
    u_ctx_t* uctx = nullptr;

    // ── 0.1 线程（1 process : N task）──
    // 进程线程集合的侵入式链指针（process::threads）。只在 process::threads_lock
    // 内改链；task_pool 节点生命周期覆盖整条链。
    task* next_thread = nullptr;
    // 线程退出码（do_thread_exit 单写，收尸/诊断只读）。
    uint64_t exit_status = 0;
    // 线程 join 的用户地址（clear_child_tid）：退出时写 0，并 futex_wake(addr,1)。
    uint64_t clear_child_tid = 0;

    // ── futex 0.1（见 Scheduler/futex.h）────────────────────────────────
    // 键/状态放 task 本体（设计方 2026-12-10 拍板）。只在排队期间有效：
    //   futex_home 非空 ⇔ 正挂在 futex 桶里；killer/timeout 靠它找桶。
    //   一个 task 同一时刻最多等一个 futex；wait_node 与 ready_node 互斥。
    // 拷贝纪律：task_pool 拷贝 task 时这些字段会跟着 memcpy；拷贝源必须是
    //   默认构造、未入队的临时量（与 timer_node / wait_node 同款）。
    AddressSpace* futex_as     = nullptr;
    uint64_t      futex_uaddr  = 0;
    uint64_t      futex_expect = 0;
    futex_bucket* futex_home   = nullptr;
    uint8_t       futex_claim  = 0;   // 0=none 1=queued 2=wake 3=timeout 4=kill

    // 普通 exit（nr=60）带 clear_child_tid 时，需要落到 priv shadow（IF=1）
    // 才能安全 cancel join 等待者的 timer。与 self_exit_*（exit_group）分开。
    uint64_t self_thread_exit_status  = 0;
    bool     self_thread_exit_pending = false;

    /* 在途 #PF 现场：raw #PF body 填好 → priv shadow handler 只读使用。
     * 必须挂 task，不能放 RSP0 栈局部：handler 返回用户后时钟可立即抢占，
     * 下一个 ring3 陷入会复用本核 TSS.RSP0，把栈上的 ctx 踩掉。
     * 同一 task 同时只有一个在途 #PF，由 fault_depth 保证。 */
    ummu_fault_ctx_t pf_ctx = {};
    uint32_t fault_depth = 0;

    /* 观测账本（POD）：dispatcher / #PF / 收尸打印使用；不参与上下文切换。
     * 生命周期 = task；task_pool::spawn 的默认构造把它清零。 */
    task_obs obs = {};

    /* 懒 #PF 三振计数（per-task）。
     * 语义：只对「同 (pf_retry_vaddr, pf_retry_rip) 的连续缺页」累加；
     *       一旦故障键变了（换 vaddr 或换指令），计数归零并从 1 重新计。
     *       pf_retry > 3 → 判定 VMA 补不上（handler 反复 resume 后原指令
     *       仍缺页），走终止而不是无限重试。
     * 为什么挂 task 不放栈：resume 回用户后任务可能被抢占，栈上状态早没了；
     *       计数必须跨「raw #PF → priv shadow → 用户重试 → 再次 #PF」整圈存活。 */
    uint32_t pf_retry = 0;
    uint64_t pf_retry_vaddr = 0;
    uint64_t pf_retry_rip = 0;

    enum ctx_choose { priv, u_ctx, vCPU };
    ctx_choose choose = priv;

    task();
    ~task();
    bool usage_of_search_set_tid(uint64_t new_tid);
    uint64_t get_tid() const;
    // 线程名：堆上独立副本（char*），由构造时注入、析构时无条件释放。
    // 允许为 nullptr（未注入名字），delete[] nullptr 安全。
    const char* get_name() const { return name; }
    // name 由调用方提供（生命周期只需覆盖本次调用）；本体在堆上深拷贝。
    static task* basic_constructor(const char* name = nullptr);
    // 线程命名的堆深拷贝（nullptr 安全）。供 task_pool::commit 的两阶段路径使用：
    // 调用方先把拷贝挂到临时 task，commit 后所有权转给池节点。
    static char* name_deep_copy(const char* name);
    // 每核 idle 专用：从 g_next_tid 取号、绑定所属核、名字固定为 idle_<pid>。
    // 调用顺序要求：必须在 task_pool::Init() 之后（Init 会把发号器清零），
    // 这样 idle 先占 0..N-1，kthread spawn 从 N 接着发，不会重号。
    static void idle_specified_constructor(task* task_ptr, uint32_t processor_id);
    void atomic_load();
    // [FIX-F2 / MS-6] 与 atomic_load() 同 choose 分支，但用【调用方在锁内快照好的】上下文
    // 落地：避免在 task_lock 之外读 priv_ctx 与并发的 kthread_common_save 整结构体赋值竞态。
    void atomic_load_from(x64_standard_context_v2* ctx);
    bool set_ready();
    bool set_blocked();
    bool set_dead();
    bool set_zombie();
    bool set_running();
    bool resurrect();
    void task_event_shift(event_type_t new_event);
    task_state_t get_state();

private:
    event_type_t current_event = event_type_t::init;
    task_state_t task_state = task_state_t::init;
    uint64_t tid = 0;
    // 线程名不在这里：它是公开字段（见上），事后分析工具要按 offsetof 读。
    miusecond_time_stamp_t current_event_start_stamp = 0;
    miusecond_time_stamp_t accumulates_time_bank[event_type_COUNT] = {};
    uint64_t accumulates_counters_bank[event_type_COUNT] = {};

    friend class task_pool;
};

// ── ready_queue 侵入式 Hooks（必须在 task 完整定义之后）────────────────────
// node(task&) : 值 → 节点；owner(node&) : 节点 → 值（经标准布局基类反查）。
struct task_ready_hooks {
    static Ktemplats::ListIntrusiveNode& node(task& t) { return t.ready_node; }
    static task& owner(Ktemplats::ListIntrusiveNode& n) {
        task_sched_links* b = reinterpret_cast<task_sched_links*>(
            reinterpret_cast<char*>(&n) - offsetof(task_sched_links, ready_node));
        return static_cast<task&>(*b);
    }
};
using task_ready_list_t = Ktemplats::ListIntrusive<task, task_ready_hooks>;

// ── 等待队列侵入式 Hooks（block_if_equal 的 arg0 载体）────────────────────
// 与 task_ready_hooks 同一套「标准布局基类 + offsetof + 下转」手法，节点是
// task_sched_links::wait_node。两类链节点互斥、不复用。
struct task_wait_hooks {
    static Ktemplats::ListIntrusiveNode& node(task& t) { return t.wait_node; }
    static task& owner(Ktemplats::ListIntrusiveNode& n) {
        task_sched_links* b = reinterpret_cast<task_sched_links*>(
            reinterpret_cast<char*>(&n) - offsetof(task_sched_links, wait_node));
        return static_cast<task&>(*b);
    }
};
using task_wait_list_t = Ktemplats::ListIntrusive<task, task_wait_hooks>;
