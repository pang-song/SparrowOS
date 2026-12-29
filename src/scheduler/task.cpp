#include "Scheduler/task.h"
#include "Scheduler/task_pool.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"
#include "arch/x86_64/cpuid_intel.h"
#include "util/OS_utils.h"          // strlen_in_kernel（线程名深拷贝）
#include "ktime.h"

extern u64ka g_next_tid;

extern "C" void idt_style_load(x64_standard_context_v2* context);
extern "C" void fred_uctx_load(x64_standard_context_v2* context);
extern "C" void fred_pctx_load(x64_standard_context_v2* context);

/* 逐字段默认初值（见 task.h 的 NSDMI），不再整对象 memset：
 * task 含 spinlock_cpp_t（用户提供构造函数），清零代替构造是 UB；
 * 而整对象 memset 又会把成员的构造结果一并覆盖。字段清单化后，
 * 「零值」语义不变，且新增成员忘了给初值时编译器会提示放宽的检查。 */
task::task() = default;

task::~task()
{
    // 线程名恒为堆副本（由 basic_constructor 深拷贝）；无条件释放即可。
    delete[] name;
}

bool task::usage_of_search_set_tid(uint64_t new_tid)
{
    if (this->current_event_start_stamp)
        return false;
    this->tid = new_tid;
    return true;
}

bool task::set_ready()
{
    if (task_state == task_state_t::init ||
        task_state == task_state_t::blocked ||
        task_state == task_state_t::running) {
        task_state = task_state_t::ready;
        return true;
    }
    return false;
}

bool task::set_blocked()
{
    if (task_state == task_state_t::running) {
        task_state = task_state_t::blocked;
        return true;
    }
    return false;
}

bool task::set_dead()
{
    if (task_state == task_state_t::zombie) {
        task_state = task_state_t::dead;
        return true;
    }
    return false;
}

bool task::set_zombie()
{
    if (task_state == task_state_t::running ||
        task_state == task_state_t::blocked ||
        task_state == task_state_t::ready) {
        task_state = task_state_t::zombie;
        return true;
    }
    return false;
}

bool task::set_running()
{
    if (task_state == task_state_t::ready) {
        this->task_state = running;
        return true;
    }
    return false;
}

void task::task_event_shift(event_type_t new_event)
{
    if (new_event == this->current_event) {
    } else {
        miusecond_time_stamp_t now_stamp = ktime::get_microsecond_stamp();
        uint64_t elapse = now_stamp - this->current_event_start_stamp;
        this->accumulates_time_bank[this->current_event] += elapse;
        this->accumulates_counters_bank[this->current_event]++;
        this->current_event_start_stamp = now_stamp;
        this->current_event = new_event;
    }
}

static char* task_name_dup(const char* name)
{
    if (name == nullptr) return nullptr;
    const uint64_t len = (uint64_t)strlen_in_kernel(name);
    char* copy = new char[len + 1];
    if (copy == nullptr) return nullptr;
    for (uint64_t i = 0; i <= len; ++i)
        copy[i] = name[i];
    return copy;
}

task* task::basic_constructor(const char* name)
{
    task* t = task_pool::spawn();
    t->name = task_name_dup(name);
    t->task_state = task_state_t::init;
    t->current_event = event_type_t::init;
    t->current_event_start_stamp = ktime::get_microsecond_stamp();
    return t;
}

char* task::name_deep_copy(const char* name)
{
    return task_name_dup(name);
}

void task::idle_specified_constructor(task* task_ptr, uint32_t processor_id)
{
    task_ptr->task_state = task_state_t::init;
    task_ptr->current_event = event_type_t::init;
    task_ptr->current_event_start_stamp = ktime::get_microsecond_stamp();
    task_ptr->tid = g_next_tid.add_ka(1);
    task_ptr->belonged_processor_id = processor_id;

    // 名字固定为 idle_<pid>：idle 不在 task_pool 里，若不显式命名，
    // ps / panic 事后分析只能看到 "(unnamed)"，且无法与池内任务区分。
    char buf[24];
    static constexpr char PREFIX[] = "idle_";
    uint64_t n = 0;
    while (PREFIX[n] != '\0' && n + 1 < sizeof(buf)) {
        buf[n] = PREFIX[n];
        ++n;
    }
    n += format_num_to_buffer(buf + n, processor_id,
                              num_format_t::u64_fmt, numer_system_select::DEC);
    buf[n] = '\0';
    task_ptr->name = task_name_dup(buf);
}

task_state_t task::get_state()
{
    return task_state;
}

void task::atomic_load()
{
    // [核弹雨修复] 进入切栈加载桩前必须 IF=0：idt_style_load/fred_* 会把 RSP
    // 直接指向 u_ctx_t/priv_ctx，切栈后到 iretq 之间的中断会踩相邻 slab 槽。
    // 加载桩自身也加 cli 兜底；正常 iret 从帧 RFLAGS 恢复 IF。
    switch (this->choose) {
    case ctx_choose::priv:
        asm volatile("cli" ::: "memory");
        if (gKernelSpace) shift_addresSpace(gKernelSpace);
        if (fred_support_catch_bit) {
            fred_pctx_load(&this->priv_ctx);
        } else {
            idt_style_load(&this->priv_ctx);
        }
    case ctx_choose::u_ctx: {
        // 0.1：用户上下文按 CPU 能力选择 IDT/FRED 入口帧（帧已在构建时扁平化）。
        if (this->uctx == nullptr) break;
        asm volatile("cli" ::: "memory");
        shift_addresSpace(this->uctx->as);
        if (fred_support_catch_bit) {
            fred_uctx_load(&this->uctx->xtd_ctx);
        } else {
            idt_style_load(&this->uctx->xtd_ctx);
        }
        break;
    };
    case ctx_choose::vCPU: {
    }
    }
}

// [FIX-F2 / MS-6] 用【调用方在 task_lock 内快照好的】上下文落地。
// sched() 在释放 to_run->task_lock 之后再调用本函数；期间另一核对同一 to_run 调
// kthread_common_save（priv_ctx = *frame 的整结构体赋值）也无法撕裂这份被快照的副本。
void task::atomic_load_from(x64_standard_context_v2* ctx)
{
    // [核弹雨修复] 与 atomic_load() 同：切栈前 IF=0，加载桩内部 cli 兜底。
    switch (this->choose) {
    case ctx_choose::priv:
        asm volatile("cli" ::: "memory");
        if (gKernelSpace) shift_addresSpace(gKernelSpace);
        if (fred_support_catch_bit) {
            fred_pctx_load(ctx);
        } else {
            idt_style_load(ctx);
        }
    case ctx_choose::u_ctx: {
        // 0.1：用户上下文按 CPU 能力选择 IDT/FRED 入口帧。
        if (this->uctx == nullptr) break;
        asm volatile("cli" ::: "memory");
        shift_addresSpace(this->uctx->as);
        if (fred_support_catch_bit) {
            fred_uctx_load(ctx);
        } else {
            idt_style_load(ctx);
        }
        break;
    };
    case ctx_choose::vCPU: {
    }
    }
}

bool task::resurrect()
{
    if (this->task_state != zombie) return false;
    task_event_shift(event_type_t::init);
    for (uint32_t i = 1; i < event_type_COUNT; ++i) {
        accumulates_time_bank[i] = 0;
        accumulates_counters_bank[i] = 0;
    }
    task_state = task_state_t::init;
    return true;
}

uint64_t task::get_tid() const
{
    return this->tid;
}
