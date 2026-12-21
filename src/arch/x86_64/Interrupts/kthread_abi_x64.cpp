/* ════════════════════════════════════════════════════════════════════════
 * arch/x86_64/Interrupts/kthread_abi_x64.cpp — kthread ABI 的 x86_64 绑定层
 *
 * 职责：
 *   · kthread_ctx_ops 的 x64 实现（持有中断帧指针，写 frame->rax / 调
 *     kthread_common_save / 调调度器切走）；
 *   · x64_kthread_* 解参 wrapper；
 *   · 用户 class-2 nanosleep 入口 user_task_sleep_hres（用户帧 → uctx）；
 *   · kthread_call_table 与 kthread_call_cpp_enter（槽位布局冻结不变）。
 *
 * 架构无关业务体在 src/scheduler/kthread_core.cpp。
 * ════════════════════════════════════════════════════════════════════════ */

#include "arch/x86_64/abi/kthread_abi_x64.h"
#include "Scheduler/kthread_core.h"
#include "Scheduler/per_processor_scheduler.h"
#include "Scheduler/task.h"
#include "Scheduler/wait_queue.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/cpuid_intel.h"
#include "boot/panic_v2.h"

// ── 架构无关访问器的 x86 实现 ────────────────────────────────────────────
task* kthread_current_task()
{
    return (task*)read_gs_u64(PROCESSOR_NOW_RUNNING_TASK_GS_INDEX);
}

uint32_t kthread_current_cpu()
{
    return fast_get_processor_id();
}

namespace {

// 当前调用的上下文句柄：只持有 x64 中断帧与可选显式当前任务（user
// nanosleep 传入的 t）。业务层通过接口调用，不感知帧布局。
class x64_kthread_ctx final : public kthread_ctx_ops {
public:
    explicit x64_kthread_ctx(x64_standard_context_v2* frame, task* self = nullptr)
        : frame_(frame), self_(self) {}

    void save_current(uint64_t default_ret) override
    {
        frame_->rax = default_ret;
        kthread_common_save(frame_, true, self_ != nullptr ? self_ : kthread_current_task());
    }

    void return_now(uint64_t ret) override
    {
        frame_->rax = ret;
    }

    void switch_out() override
    {
        get_self_scheduler()->next_task_with_routine();
    }

private:
    x64_standard_context_v2* frame_;
    task* self_;
};

void x64_kthread_exit(x64_standard_context_v2* frame)
{
    x64_kthread_ctx ctx(frame);
    kthread_exit_core(ctx);
}

void x64_kthread_yield(x64_standard_context_v2* frame)
{
    x64_kthread_ctx ctx(frame);
    kthread_yield_core(ctx);
}

void x64_kthread_block(x64_standard_context_v2* frame)
{
    x64_kthread_ctx ctx(frame);
    kthread_block_core(ctx);
}

void x64_kthread_block_if_equal(x64_standard_context_v2* frame)
{
    x64_kthread_ctx ctx(frame);
    block_if_equal_core((task_wait_queue*)frame->rdi,
                        (uint64_t*)frame->rsi,
                        frame->rdx,
                        (task::event_type_t)frame->rcx,
                        (uint8_t)sync_wait_kind_t::wait_generic,
                        ctx);
}

void x64_kthread_block_if_equal_tagged(x64_standard_context_v2* frame)
{
    const uint64_t kind = frame->r8;
    if (kind > (uint64_t)sync_wait_kind_t::wait_writer)
        panic_v2(frame, "block_if_equal_tagged: illegal wait_kind=%llu",
                 (unsigned long long)kind);
    x64_kthread_ctx ctx(frame);
    block_if_equal_core((task_wait_queue*)frame->rdi,
                        (uint64_t*)frame->rsi,
                        frame->rdx,
                        (task::event_type_t)frame->rcx,
                        (uint8_t)kind,
                        ctx);
}

void x64_kthread_block_if_equal_slot(x64_standard_context_v2* frame)
{
    x64_kthread_ctx ctx(frame);
    block_if_equal_slot_core((spinlock_cpp_t*)frame->rdi,
                             (task**)frame->rsi,
                             (uint64_t*)frame->rdx,
                             frame->rcx,
                             (task::event_type_t)frame->r8,
                             ctx);
}

void x64_kthread_sleep_hres(x64_standard_context_v2* frame)
{
    x64_kthread_ctx ctx(frame);
    // 内核帧保留调用时 rax（调用号为 10），与拆分前保存现场逐字节一致。
    sleep_hres_core(kthread_current_task(), frame->rdi, frame->rax, ctx);
}

void x64_kthread_wait_task_dead(x64_standard_context_v2* frame)
{
    x64_kthread_ctx ctx(frame);
    wait_task_dead_core((task*)frame->rdi, ctx);
}

} // namespace

// ── 用户 class-2 nanosleep（用户帧 → uctx 分流在 kthread_common_save）─────
// 返回契约：权威帧是传入的 rsp0 frame，整帧保存为 t->uctx->xtd_ctx；默认返回值
// 由调用方在调用前写进 frame->rax，保存后不再回写旧栈帧。永不返回。
[[noreturn]] void user_task_sleep_hres(task* t, x64_standard_context_v2* frame, uint64_t us)
{
    x64_kthread_ctx ctx(frame, t);
    const uint64_t default_ret = frame->rax;
    sleep_hres_core(t, us, default_ret, ctx);
}

// ── kthread 调用分发表（rodata 纯静态）──────────────────────────────────
// 调用号是冻结 ABI：表内容编译期写死、只读，不堆分配、不运行期构造。
// 空洞（1=sleep 退役 / 3=WAIT 未落地 / 5,6=句柄版退役）显式留 nullptr，
// 命中空洞与越界同样 panic，绝不静默返回（否则调用方会以为成功）。
namespace {

using kthread_call_fn = void (*)(x64_standard_context_v2*);

struct kthread_call_entry {
    kthread_call_fn fn;
    const char*     name;   // 仅 panic/日志用
};

// 按调用号顺序写死（GCC 的 C++ 前端不支持数组下标 designated initializer，
// 只能按序全量列出；空洞显式写 nullptr，并由下方 static_assert 兜住布局漂移）。
static constexpr kthread_call_entry kthread_call_table[] = {
    /* 0  exit                  */ { x64_kthread_exit,                  "exit" },
    /* 1  sleep (2026-12-07 退役，编号不复用) */ { nullptr, nullptr },
    /* 2  yield                 */ { x64_kthread_yield,                 "yield" },
    /* 3  WAIT (从未落地)      */ { nullptr, nullptr },
    /* 4  block                 */ { x64_kthread_block,                 "block" },
    /* 5  block_to_queue (句柄系统退役) */ { nullptr, nullptr },
    /* 6  block_to_queue_if_equal (句柄系统退役) */ { nullptr, nullptr },
    /* 7  block_if_equal        */ { x64_kthread_block_if_equal,        "block_if_equal" },
    /* 8  block_if_equal_tagged */ { x64_kthread_block_if_equal_tagged, "block_if_equal_tagged" },
    /* 9  block_if_equal_slot   */ { x64_kthread_block_if_equal_slot,   "block_if_equal_slot" },
    /* 10 sleep_hres            */ { x64_kthread_sleep_hres,            "sleep_hres" },
    /* 11 wait_task_dead        */ { x64_kthread_wait_task_dead,        "wait_task_dead" },
};

static_assert(sizeof(kthread_call_table) / sizeof(kthread_call_table[0]) ==
              kthread_call_num::wait_task_dead + 1,
              "kthread_call_table must end at the highest call number");
static_assert(kthread_call_table[kthread_call_num::exit].fn != nullptr &&
              kthread_call_table[kthread_call_num::yield].fn != nullptr &&
              kthread_call_table[kthread_call_num::sleep_hres].fn != nullptr &&
              kthread_call_table[kthread_call_num::wait_task_dead].fn != nullptr,
              "kthread_call_table layout drifted from kthread_call_num");
static_assert(kthread_call_table[1].fn == nullptr && kthread_call_table[3].fn == nullptr &&
              kthread_call_table[5].fn == nullptr && kthread_call_table[6].fn == nullptr,
              "retired kthread call slots must stay empty");

} // namespace

void kthread_call_cpp_enter(x64_standard_context_v2 *frame)
{
    const uint64_t nr = frame->rax;
    constexpr uint64_t count = sizeof(kthread_call_table) / sizeof(kthread_call_table[0]);
    if (nr >= count || kthread_call_table[nr].fn == nullptr) {
        // 坏/退役调用号以前静默 iret 返回，调用方会以为成功；ABI 扩展后必须显式炸。
        panic_v2(frame, "unknown kthread call number rax=0x%llx",
                 (unsigned long long)nr);
    }
    kthread_call_table[nr].fn(frame);
}
