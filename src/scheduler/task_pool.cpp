#include "Scheduler/task_pool.h"
#include "Scheduler/process.h"
#include "Scheduler/per_processor_scheduler.h"
#include "abi/os_error_definitions.h"
#include "ktime.h"

u64ka g_next_tid;

spinrwlock_cpp_t task_pool::lock;
Ktemplats::RBTree<task, task_tid_compare> task_pool::m_tree;

int task_pool::Init()
{
    new (&lock) spinrwlock_cpp_t();
    new (&m_tree) Ktemplats::RBTree<task, task_tid_compare>();
    new (&g_next_tid) u64ka();
    return OS_SUCCESS;
}

task* task_pool::get_by_tid(uint64_t tid, KURD_t& kurd)
{
    task tmp;
    tmp.tid = tid;
    task* found;
    {
        spinrwlock_interrupt_about_read_guard l(lock);
        found = m_tree.find(tmp);
    }
    if (found) return found;
    kurd = KURD_t(result_code::FAIL, 0, module_code::SCHEDULER,
                  Scheduler::TASK_POOL,
                  Scheduler::TASK_POOL_EVENTS::EVENT_CODE_GET_BY_TID,
                  level_code::ERROR, err_domain::CORE_MODULE);
    kurd.reason = Scheduler::TASK_POOL_EVENTS::COMMON_FAIL_REASONS::NOT_FOUND;
    return nullptr;
}

task* task_pool::spawn()
{
    spinrwlock_interrupt_about_write_guard l(lock);
    task tmp;
    tmp.tid = g_next_tid.add_ka(1);
    m_tree.insert(tmp);
    return m_tree.find(tmp);
}

task* task_pool::commit(task& src)
{
    spinrwlock_interrupt_about_write_guard l(lock);
    /* 「取号 + 插入」同一临界区：tid 在对象已经完整构造之后才分配，插入后
     * 才可能被 get_by_tid / ps 看见，消除「先可见、后构造」窗口。 */
    src.tid = g_next_tid.add_ka(1);
    src.current_event = task::event_type_t::init;
    src.current_event_start_stamp = ktime::get_microsecond_stamp();
    if (!m_tree.insert(src)) return nullptr;
    return m_tree.find(src);
}

KURD_t task_pool::release(uint64_t tid)
{
    spinrwlock_interrupt_about_write_guard l(lock);
    task tmp;
    tmp.tid = tid;
    task* found = m_tree.find(tmp);
    if (!found) {
        KURD_t k = KURD_t(result_code::FAIL, 0, module_code::SCHEDULER,
                          Scheduler::TASK_POOL,
                          Scheduler::TASK_POOL_EVENTS::EVENT_CODE_RELEASE,
                          level_code::ERROR, err_domain::CORE_MODULE);
        k.reason = Scheduler::TASK_POOL_EVENTS::COMMON_FAIL_REASONS::NOT_FOUND;
        return k;
    }
    m_tree.erase(tmp);
    return KURD_t(result_code::SUCCESS, 0, module_code::SCHEDULER,
                  Scheduler::TASK_POOL,
                  Scheduler::TASK_POOL_EVENTS::EVENT_CODE_RELEASE,
                  level_code::INFO, err_domain::CORE_MODULE);
}

extern "C" uint64_t zombie_observe(uint64_t tid, zombie_observe_results_t* result)
{
    KURD_t kurd;
    task* t = task_pool::get_by_tid(tid, kurd);
    if (error_kurd(kurd)) {
        *result = ZOMBIE_TID_NOT_FOUND;
        return INVALID_TID;
    }

    /* 0.1 多线程：用户进程的「整体死亡」判据是 thread_count 归零（process::zombie）。
     * 单个线程先退出不能让 wait/uexec 提前收尸——否则会把仍在别的核上跑的
     * sibling 的 AS/栈/uctx 一起释放。这里先看进程级标志（不嵌套 task_lock：
     * 先取 threads_lock 读标志、放锁，再取 task_lock 读任务状态）。 */
    process* p = (t->uctx != nullptr) ? t->uctx->proc : nullptr;
    uint64_t proc_status = 0;
    if (p != nullptr) {
        bool proc_zombie = false;
        {
            spinlock_interrupt_about_guard g(p->threads_lock);
            proc_zombie = p->zombie;
            proc_status = p->exit_status;
        }
        if (!proc_zombie) {
            *result = ZOMBIE_ALIVE;
            return INVALID_TID;
        }
    }

    {
        spinlock_interrupt_about_guard l(t->task_lock);
        if (t->get_state() != task_state_t::zombie) {
            *result = ZOMBIE_ALIVE;
            return INVALID_TID;
        } else {
            *result = ZOMBIE_DEAD;
            /* 多线程：wait/uexec 可见的退出码是**进程码**（p->exit_status），
             * 不是 leader 的 per-thread 码。组终止里 leader 只是被连坐兄弟
             * （码 128+65），若返回它的 priv_ctx.rdi 会把进程码报错。 */
            return (p != nullptr) ? proc_status : t->priv_ctx.rdi;
        }
    }
}

// ================================================================
// snapshot — 只读任务快照（kshell ps / 事后分析用）
//
// 持池读锁遍历 RBTree，只做字段拷贝：不分配、不打印、不调用可能睡眠的路径。
// 名字在快照内深拷贝，调用方出锁后仍可安全使用。
// ================================================================
// ================================================================
// time_bank — 单任务时间桶只读快照
// 持 task_lock 拷贝；current_elapsed_us 是「当前事件还没结算的那一段」，
// 只用于诊断，真正的结算仍由 task_event_shift 在事件切换点完成。
// ================================================================
KURD_t task_pool::time_bank(uint64_t tid, task_time_bank_t* out)
{    if (out == nullptr) {
        KURD_t k = KURD_t(result_code::FAIL, 0, module_code::SCHEDULER,
                          Scheduler::TASK_POOL,
                          Scheduler::TASK_POOL_EVENTS::EVENT_CODE_GET_BY_TID,
                          level_code::ERROR, err_domain::CORE_MODULE);
        k.reason = Scheduler::TASK_POOL_EVENTS::COMMON_FAIL_REASONS::BAD_TID;
        return k;
    }
    KURD_t kurd{};
    task* t = get_by_tid(tid, kurd);
    if (t == nullptr) return kurd;

    {
        spinlock_interrupt_about_guard l(t->task_lock);
        for (uint32_t i = 0; i < (uint32_t)task::event_type_COUNT; ++i) {
            out->time_us[i]  = t->accumulates_time_bank[i];
            out->counters[i] = t->accumulates_counters_bank[i];
        }
        out->current_event = (uint8_t)t->current_event;
        const uint64_t now = ktime::get_microsecond_stamp();
        out->current_elapsed_us =
            now >= t->current_event_start_stamp ? now - t->current_event_start_stamp : 0;
    }

    return KURD_t(result_code::SUCCESS, 0, module_code::SCHEDULER,
                  Scheduler::TASK_POOL,
                  Scheduler::TASK_POOL_EVENTS::EVENT_CODE_GET_BY_TID,
                  level_code::INFO, err_domain::CORE_MODULE);
}

uint32_t task_pool::snapshot(task_pool_snapshot_t* out, uint32_t cap)
{
    uint32_t n = 0;
    spinrwlock_interrupt_about_read_guard l(lock);
    for (auto it = m_tree.begin(); it != m_tree.end(); ++it) {
        if (out != nullptr && n < cap) {
            task& t = *it;
            task_pool_snapshot_t& s = out[n];
            s.tid   = t.get_tid();
            s.cpu   = t.belonged_processor_id;
            s.state = static_cast<uint8_t>(t.get_state());
            s.ctx   = static_cast<uint8_t>(t.choose);

            const char* nm = t.get_name();
            uint32_t i = 0;
            if (nm != nullptr) {
                while (nm[i] != '\0' && i + 1 < sizeof(s.name)) {
                    s.name[i] = nm[i];
                    ++i;
                }
            }
            s.name[i] = '\0';
        }
        ++n;
    }
    return n;
}
