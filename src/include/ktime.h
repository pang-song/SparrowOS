#pragma once
#include <stdint.h>
#include <stddef.h>
#include "abi/os_error_definitions.h"
#include "abi/arch_code.h"
#include "exec_env_detect.h"
#include "lib/Ktemplats.h"   // RBTreeIntrusive：每核时钟事件队列的轮子
#include "util/ns_timer.h"   // timing::raw_time_counter / ns_timer / tsc_counter

typedef  uint64_t miusecond_time_stamp_t;

constexpr uint64_t fs_per_ns   = 1000000ull;      // femtoseconds per nanosecond
constexpr uint64_t FS_per_mius = 1000000000ull;    // femtoseconds per microsecond

/**
 * @brief 内核宏观时间结构（通用日历/时间，不依赖 UEFI 方言）
 */
struct macro_tm {
    uint16_t year;          // 完整年份，如 2026
    uint8_t  month;         // 1-12
    uint8_t  day;           // 1-31
    uint8_t  hour;          // 0-23
    uint8_t  minute;        // 0-59
    uint8_t  second;        // 0-59
    uint16_t millisecond;   // 0-999
    int16_t  utc_offset;    // UTC 偏移（分钟），0x7FFF = 未指定
};

extern uint32_t tsc_fs_per_cycle;       // TSC 每 tick 的 femtoseconds（0 = 不可用）
extern bool     is_tsc_ddline_avaliabe;
extern bool     is_tsc_reliable;

namespace ktime
{
    macro_tm GetTime_in_os();
    int modify_time(macro_tm time);

    /*
     * 时间戳接口：
     *
     *   ┌──────────┬──────────────────────────────┬────────────────┐
     *   │ g_env    │ get_microsecond_stamp()       │ 时钟源         │
     *   ├──────────┼──────────────────────────────┼────────────────┤
     *   │ TCG      │ HPET（QEMU_CLOCK_VIRTUAL）    │ HPET MMIO      │
     *   │ KVM      │ TSC → ns 换算                │ pvclock/KVM    │
     *   │ BARE     │ TSC → ns 换算                │ CPUID 0x15     │
     *   └──────────┴──────────────────────────────┴────────────────┘
     *
     * get_microsecond_stamp() 是通用入口，里面按 g_env 分派。
     * get_nanosecond_stamp()  只在下层 tsc_fs_per_cycle!=0 时有效。
     */
    uint64_t get_microsecond_stamp();
    uint64_t get_nanosecond_stamp();    // 依赖 tsc_fs_per_cycle（TCG 下不可用）

    void microsecond_polling(uint64_t microseconds);

    /*
     * ── 每核时钟事件队列 ─────────────────────────────────────────────────
     *
     * 详设、不变量与竞态推演：Docs/Sched/per_cpu_timer_draft.md（草案）。
     * 参考实现：linux-7.3.5 kernel/time/hrtimer.c、include/linux/timerqueue.h。
     *
     * 三句话：
     *   · 节点**内嵌在属主里**（task / 本结构的时间片槽 / 通用注册者），
     *     队列零分配、零释放；
     *   · 排序键 (ddline_us, seq)：ddline 是绝对微秒，seq 让同刻到期按插入先后 FIFO；
     *   · 「在不在树里」由 rb.queued 哨兵位判定（Ktemplats::RBTreeIntrusive），
     *     对不在树里的节点 erase 必须安全返回 false —— ISR 与 sched() 出口会
     *     先后操作同一个时间片节点。
     */
    enum class node_kind : uint8_t
    {
        wake_task = 1,   // 到点唤醒任务；ctx = task*
        timeslice = 2,   // 时间片槽位（常驻节点，ctx = nullptr）
        generic   = 3,   // 通用回调（注册者自备节点）
    };

    struct timer_node
    {
        Ktemplats::RBIntrusiveNode rb;          // 树钩子（嵌入在属主里）
        uint64_t      ddline_us;                // 绝对 µs（主键；0 保留给「未武装」）
        uint64_t      seq;                      // 同 ddline 的稳定序（次键）
        uint64_t    (*func)(void*);             // 到点动作；nullptr = 只作占位
        void*         ctx;                      // token（wake_task 时为 task*）
        node_kind     kind;
        uint8_t       owner_cpu;                // 注册时所在核（跨核取消用）
        timer_node*   next_due;                 // 仅「已离树、尚未归还属主」期间有效
    };

    /* 归零一个节点：只清链字段与业务字段，**不触碰属主**。
     * 纪律：timer_node 内嵌进 task 这类可被拷贝的结构后，拷贝出来的那份必须再调
     * 本函数 —— rb.queued 会跟着 memcpy 复制，不清就会被 insert 当成「已在树中」拒掉。 */
    inline void timer_node_reset(timer_node& n)
    {
        __builtin_memset(&n, 0, sizeof n);
    }

    struct timer_hooks
    {
        static Ktemplats::RBIntrusiveNode& node(timer_node& n) { return n.rb; }
        static timer_node& owner(Ktemplats::RBIntrusiveNode& n)
        {
            return *reinterpret_cast<timer_node*>(
                reinterpret_cast<char*>(&n) - offsetof(timer_node, rb));
        }
    };

    /* 定义在 src/arch/x86_64/time.cpp（模板非类型参数要求外部链接）。 */
    int timer_cmp(const timer_node& a, const timer_node& b);

    class deadline_queue
        : private Ktemplats::RBTreeIntrusive<timer_node, timer_hooks, timer_cmp>
    {
        using base_t = Ktemplats::RBTreeIntrusive<timer_node, timer_hooks, timer_cmp>;
    public:
        using base_t::empty;
        using base_t::size;

        /* false = 同一节点重复插入（逻辑违约，调用方按 panic 处理）。 */
        bool insert(timer_node& n)        { return base_t::insert(n); }
        /* false = 该节点本来就不在树里（幂等）。 */
        bool erase_node(timer_node& n)    { return base_t::erase_node(n.rb); }
        /* 该节点当前是否在队列里（哨兵位）；接受元素而不是树节点。 */
        bool is_queued(const timer_node& n) const { return base_t::is_queued(n.rb); }
        /* 原地改键判据：probe 带新键；true 时调用方直接改键即可。 */
        bool key_fits_in_place(const timer_node& n, const timer_node& probe) const
        { return base_t::key_fits_in_place(n, probe); }

        timer_node* earliest()            { return base_t::first(); }   // O(1)
        timer_node* latest()              { return base_t::last(); }
        timer_node* next(timer_node& n)   { return base_t::next(n); }
        bool        check() const         { return base_t::check(); }
    };

    struct per_cpu_timer_base
    {
        deadline_queue q;
        timer_node     slice;      // 时间片槽位：常驻节点；未武装时不在 q 里
        uint64_t       armed_us;   // 软件镜像（TSC-deadline MSR 架构上不可回读）
        uint64_t       seq_next;   // 单调发放的次键
        uint32_t       nr_retries; // ISR 内「连续还有到期项」的累计次数（取证）
        uint32_t       max_hang_us;// 观测到的最大单次 ISR 拖延（取证）

        per_cpu_timer_base()
            : armed_us(0), seq_next(1), nr_retries(0), max_hang_us(0)
        {
            timer_node_reset(slice);
        }

        uint64_t next_seq() { return seq_next++; }

        bool insert(timer_node& n)     { return q.insert(n); }
        bool erase(timer_node& n)      { return q.erase_node(n); }

        /* 时间片：覆盖写（0 = 解除武装）。
         * 第二版（F 笔）：已入队时先试**原地改键**（hrtimer_can_update_in_place 的
         * 对应物），位置仍然合法就不动树结构；否则退回 erase + insert。 */
        bool renew_timeslice(uint64_t ddline_us)
        {
            if (ddline_us == 0) {
                if (q.is_queued(slice)) q.erase_node(slice);
                return true;
            }
            if (q.is_queued(slice)) {
                timer_node probe = slice;      /* 只带新键，用于判据 */
                probe.ddline_us  = ddline_us;
                if (q.key_fits_in_place(slice, probe)) {   /* 原地改键，不动树结构 */
                    slice.ddline_us = ddline_us;
                    return true;
                }
                q.erase_node(slice);
            }
            slice.ddline_us = ddline_us;
            slice.seq  = next_seq();
            slice.func = nullptr;
            slice.ctx  = nullptr;
            slice.kind = node_kind::timeslice;
            return q.insert(slice);
        }

        /* 下一次硬件该武装到哪一刻（绝对 µs）；0 = 队列空，无需武装。
         * 时间片也在这条队列里，所以就是「队首」。 */
        uint64_t next_deadline()
        {
            timer_node* h = q.earliest();
            return h ? h->ddline_us : 0;
        }

        /* 把 ddline_us <= now 的节点按序摘下、串到 next_due 链上并返回链头。
         * 摘完即离树；节点仍归属主，回调走完由属主自己复用（**本函数不释放**）。
         * 保留 FIFO 顺序（同刻到期按 seq 先后）。 */
        timer_node* detach_due(uint64_t now)
        {
            timer_node* head = nullptr;
            timer_node* tail = nullptr;
            while (timer_node* n = q.earliest())
            {
                if (n->ddline_us > now) break;
                q.erase_node(*n);
                n->next_due = nullptr;
                if (tail) tail->next_due = n;
                else      head = n;
                tail = n;
            }
            return head;
        }

        /* 按当前队首决定是否写硬件（定义在 time.cpp：要用 heart_beat_alarm）。
         * 语义：更晚不动硬件（吃一次提前到达的中断更便宜）、5 µs 内不动、
         * 10 µs 下限、队列空则解除武装。 */
        void arm_if_needed(uint64_t now_us);
    };

    /* 每核实例：FPA 精确页 + placement new（boot 期一次，见 time.cpp）。
     * timer_base_init 必须在任何 sched() 之前调用；失败返回 false。 */
    bool timer_base_init(uint32_t ncpu);
    bool timer_base_ready();
    per_cpu_timer_base& timer_base();

    /* 时钟中断点火：摘到期项 → 跑回调 → 重新武装。返回
     * TOKEN_FLAG_MASK_TOKEN_SCHEDULE 表示请求切换（0 = 不用切）。
     * 由 lapic 的定时器向量入口调用（IF=0、同核上下文）。 */
    uint64_t timer_tick();

    /* sched() 出口调用：续时间片 + 按队首武装。未 init 时安全空转。 */
    void renew_slice(uint64_t ddline_us);

    /* ── 通用定时事件（节点由调用方提供并保证生命周期）──────────────
     *
     * 回调上下文 = 本核时钟 ISR（IF=0，不持任何时钟队列锁）。契约（违反即
     * 视为该 commit 未完成）：O(1)、不睡眠、不分配、不取会被任务跨调度持有的锁、
     * 不调用 resched()/sched()。返回值 TOKEN_FLAG_MASK_TOKEN_SCHEDULE = 请求切换。
     *
     * timer_register：把 n 挂进**当前核**的队列，ddline_us 是绝对微秒（禁止 0，
     *   0 在队列里表示「未武装」）。false = ddline 非法 / 节点已在队列 / fn 为空 /
     *   时钟队列未初始化。
     *
     * timer_cancel_sync：跨核也安全（属主核通过 returnable IPI 执行摘除，
     *   期间回调若正在跑则等它跑完）。**只能在任务上下文调用**（IF=1）。
     *   返回 cancelled   = 已摘除，回调此后不会再执行，节点可立即复用/释放；
     *        already_fired = 它已经到期过（回调可能已执行），节点同样可复用；
     *        failed        = 无法确认（IPI 超时/忙），节点必须原样保留，稍后再试。
     */
    enum class cancel_result : uint8_t
    {
        cancelled     = 0,
        already_fired = 1,
        failed        = 2,
    };
    bool timer_register(timer_node& n, uint64_t ddline_us,
                        uint64_t (*fn)(void*), void* ctx);
    cancel_result timer_cancel_sync(timer_node& n);

    namespace heart_beat_alarm
    {
        /*
         * 时钟中断模式：
         *   TCG          → lapic_timer_one_shot（HPET/虚拟时钟驱动）
         *   KVM/BARE     → lapic_timer_tsc_ddline（硬件 TSC deadline）
         *
         * processor_regist() 必须在 tsc_regist() 之后调用。
         */
        void processor_regist();
        void set_clock_by_stamp(miusecond_time_stamp_t stamp);
        void set_clock_by_offset(miusecond_time_stamp_t offset);
        void cancel_clock();
        bool is_alarm_set();
    }
}
/*
 * 微观事件计时器（策略模式）已下沉到 util/ns_timer.h —— 它是 init.elf /
 * kernel.elf / panic.elf 三端通用的设计，不该挂在 kernel 专属的 ktime.h 里。
 * 这里只做转出，保持本头文件的既有包含点照常可见。
 *
 *   用法（kernel 侧）：
 *       timing::tsc_counter c(tsc_fs_per_cycle);   // fs_per_tick = 0 → 不可用
 *       timing::ns_timer    t(&c);
 *       t.start(); ... t.count(); ... t.halt();
 *
 * 语义要点：halt() 冻结终值；未启动/标定不可用 → count() 返回 invalid。
 * 定序与跨核迁移约束写在 ns_timer.h 头注释里，用之前先读。
 */
