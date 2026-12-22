/* ════════════════════════════════════════════════════════════════════════
 * user/proc_report.cpp — 用户进程收尸证据 / stdio dump 公共 helper
 *
 * 从退役的 user/uexec.cpp 拆出（跳 3）：供 run/wait/procs/logs 命令共用；
 * 输出格式保持与旧 uexec 原实现逐字一致，仅标签可变。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user/proc_report.h"

#include <stdint.h>

#include "Scheduler/task.h"
#include "Scheduler/task_pool.h"
#include "log/exec_log_slice.h"
#include "log/vprintkv2.h"

#include "arch/x86_64/Interrupt_system/exc_stats.h"  // vector_name

#include "user/user_obs.h"                           // obs_feature_mask
#include "user/uproc.h"                              // uproc::errno_name

#include "vfs/open.h"
#include "vfs/file.h"
#include "abi/usercall_abi.h"                        // O_RDONLY

namespace {

const char* task_event_name(uint8_t e)
{
    switch (e) {
    case task::event_type_t::init:        return "init";
    case task::event_type_t::run_kthread: return "run_kthread";
    case task::event_type_t::run_uthread: return "run_uthread";
    case task::event_type_t::run_vCPU:    return "run_vCPU";
    case task::event_type_t::offline:     return "offline";
    case task::event_type_t::sleep:       return "sleep";
    case task::event_type_t::wait_io:     return "wait_io";
    case task::event_type_t::wait_other:  return "wait_other";
    case task::event_type_t::wait_mutex:  return "wait_mutex";
    default:                              return "?";
    }
}

const char* termination_kind_name(uint8_t kind)
{
    switch (kind) {
    case (uint8_t)termination_kind_t::running: return "running";
    case (uint8_t)termination_kind_t::exited:  return "exited";
    case (uint8_t)termination_kind_t::fault:   return "fault";
    case (uint8_t)termination_kind_t::killed:  return "killed";
    default:                                   return "?";
    }
}

const char* thread_state_name(uint8_t s)
{
    switch (s) {
    case task_state_t::init:    return "init";
    case task_state_t::ready:   return "ready";
    case task_state_t::running: return "running";
    case task_state_t::blocked: return "blocked";
    case task_state_t::zombie:  return "zombie";
    case task_state_t::dead:    return "dead";
    default:                    return "?";
    }
}

}  // namespace

/* ── D1：dump 标准输出文件 ──
 * 两个细节（沿用旧 uexec 原注释）：
 *   · 空文件不打印头（避免每次 spawn 都留一行空的 stdout header）；
 *   · 读循环直到 vfs_read 返回 0/负值，不假定「块短读 = EOF」；
 *   · 按完整行切记录，避免长行被切成两条日志记录。 */
void proc_report_dump_std_file(exec_log_slice& out, const char* tag,
                               vfs_view_t* view, const char* label,
                               const char* path)
{
    file_t* f = nullptr;
    const int oret = vfs_open(view, {nullptr, path}, {O_RDONLY, 0}, &f);
    if (oret != 0) {
        out.print(klog::level::WARNING, "[%s] dump %s: open %s failed rc=%d\n",
                  tag, label, path, oret);
        return;
    }

    char   buf[512];
    char   emit[512];
    uint32_t emit_len = 0;
    bool   header = false;
    auto flush_emit = [&]() {
        if (emit_len == 0) return;
        emit[emit_len] = '\0';
        out.print(klog::level::NOTICE, "%s", emit);
        emit_len = 0;
    };
    for (;;) {
        const int64_t n = vfs_read(f, buf, sizeof(buf) - 1);
        if (n <= 0) break;
        if (!header) {
            header = true;
            out.print(klog::level::NOTICE, "[%s] %s:\n", tag, label);
        }
        for (int64_t i = 0; i < n; ++i) {
            const char ch = buf[i];
            emit[emit_len++] = ch;
            if (ch == '\n' || emit_len == sizeof(emit) - 1)
                flush_emit();
        }
    }
    flush_emit();

    vfs_file_put(f);
}

void proc_report_termination(exec_log_slice& out, const char* tag,
                             uint64_t tid, const process* p)
{
    if (p == nullptr) return;
    const termination_record_t& r = p->termination;

    if (r.kind == (uint8_t)termination_kind_t::fault) {
        const char* ktag = (r.kill_tag != nullptr) ? r.kill_tag : "-";
        const char* kwhy_name = (r.kill_why != 0)
                                    ? uproc::errno_name((int)r.kill_why)
                                    : "-";
        out.print(klog::level::NOTICE,
                  "[%s] termination tid=%llu kind=fault vec=%u(%s) err=0x%x "
                  "addr=0x%llx rip=0x%llx status=%llu tag=%s why=%d(%s)\n",
                  tag,
                  static_cast<unsigned long long>(tid),
                  static_cast<unsigned>(r.vector),
                  excstats::vector_name(r.vector),
                  static_cast<unsigned>(r.errcode),
                  static_cast<unsigned long long>(r.address),
                  static_cast<unsigned long long>(r.rip),
                  static_cast<unsigned long long>(p->exit_status),
                  ktag, (int)r.kill_why, kwhy_name);
        return;
    }

    out.print(klog::level::NOTICE,
              "[%s] termination tid=%llu kind=%s status=%llu\n",
              tag,
              static_cast<unsigned long long>(tid),
              termination_kind_name(r.kind),
              static_cast<unsigned long long>(p->exit_status));
}

void proc_report_obs(exec_log_slice& out, const char* tag, uint64_t tid,
                     const process* p)
{
    int fk = 0;
    task* t = task_pool::get_by_tid(tid, fk);
    if (t == nullptr || fk < 0) {
        out.print(klog::level::WARNING,
                  "[%s] obs unavailable tid=%llu rc=%d\n",
                  tag,
                  static_cast<unsigned long long>(tid), fk);
        return;
    }

    const task_obs& o = t->obs;
    out.print(klog::level::NOTICE,
              "[%s] obs tid=%llu syscalls=%llu cycles=%llu pf=%llu/%llu/%llu sh=%llu\n",
              tag,
              static_cast<unsigned long long>(tid),
              static_cast<unsigned long long>(o.syscall_count),
              static_cast<unsigned long long>(o.syscall_cycles),
              static_cast<unsigned long long>(o.pf_count),
              static_cast<unsigned long long>(o.pf_resolved),
              static_cast<unsigned long long>(o.pf_killed),
              static_cast<unsigned long long>(o.shadow_count));
    out.print(klog::level::NOTICE,
              "[%s] obs nr0=0x%llx nr1=0x%llx feat=0x%llx\n",
              tag,
              static_cast<unsigned long long>(o.nr_bitmap_printed_0_127[0]),
              static_cast<unsigned long long>(o.nr_bitmap_printed_0_127[1]),
              static_cast<unsigned long long>(obs_feature_mask(o)));

    if (p != nullptr) {
        const mem_obs& m = p->mem;
        out.print(klog::level::NOTICE,
                  "[%s] obs anon cur=%llu peak=%llu total=%llu freed=%llu\n",
                  tag,
                  static_cast<unsigned long long>(m.anon_pages_cur),
                  static_cast<unsigned long long>(m.anon_pages_peak),
                  static_cast<unsigned long long>(m.anon_pages_total),
                  static_cast<unsigned long long>(m.anon_pages_freed));
    }
}

void proc_report_task_time_bank(exec_log_slice& out, const char* tag,
                                uint64_t tid)
{
    task_time_bank_t bank{};
    int bk = task_pool::time_bank(tid, &bank);
    if (bk < 0) {
        out.print(klog::level::WARNING,
                  "[%s] time_bank unavailable tid=%llu rc=%d\n",
                  tag,
                  static_cast<unsigned long long>(tid), bk);
        return;
    }

    char buf[256];
    uint32_t n = 0;
    buf[0] = '\0';
    for (uint32_t i = 0; i < (uint32_t)task::event_type_COUNT; ++i) {
        if (bank.time_us[i] == 0 && bank.counters[i] == 0) continue;
        if (n + 1 >= sizeof(buf)) break;
        n += klog::format_to(buf + n, (uint32_t)(sizeof(buf) - n),
                             " %s=%lluus/%llu",
                             task_event_name((uint8_t)i),
                             static_cast<unsigned long long>(bank.time_us[i]),
                             static_cast<unsigned long long>(bank.counters[i]));
    }

    out.print(klog::level::NOTICE,
              "[%s] time_bank tid=%llu%s cur=%s+%lluus\n",
              tag,
              static_cast<unsigned long long>(tid), buf,
              task_event_name(bank.current_event),
              static_cast<unsigned long long>(bank.current_elapsed_us));
}

void proc_report_threads(exec_log_slice& out, const char* tag, process* p)
{
    if (p == nullptr) return;
    constexpr uint32_t MAX_THREAD_SNAPSHOT = 32;

    struct snapshot { uint64_t tid; uint8_t state; uint64_t exit; };
    snapshot snaps[MAX_THREAD_SNAPSHOT];
    uint32_t n = 0;
    uint32_t total = 0;
    bool truncated = false;
    {
        spinlock_interrupt_about_guard g(p->threads_lock);
        for (task* t = p->threads; t != nullptr; t = t->next_thread) {
            ++total;
            if (n < MAX_THREAD_SNAPSHOT) {
                snaps[n].tid   = t->get_tid();
                snaps[n].state = static_cast<uint8_t>(t->get_state());
                snaps[n].exit  = t->exit_status;
                ++n;
            } else {
                truncated = true;
            }
        }
    }

    uint32_t zombie = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (snaps[i].state == static_cast<uint8_t>(task_state_t::zombie)) ++zombie;
        out.print(klog::level::NOTICE,
                  "[%s] thread tid=%llu state=%s exit=%llu\n",
                  tag,
                  static_cast<unsigned long long>(snaps[i].tid),
                  thread_state_name(snaps[i].state),
                  static_cast<unsigned long long>(snaps[i].exit));
    }
    out.print(klog::level::NOTICE,
              "[%s] threads total=%u zombie=%u%s\n",
              tag,
              static_cast<unsigned>(total), static_cast<unsigned>(zombie),
              truncated ? " (truncated)" : "");
}
