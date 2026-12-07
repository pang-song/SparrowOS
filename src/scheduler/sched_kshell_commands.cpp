// ════════════════════════════════════════════════════════════════
// sched_kshell_commands.cpp —— kshell_v2 调度器诊断命令
//
// 当前只有 ps：列出每核正在执行的任务，以及 task_pool 里的
// (tid / 线程名 / 状态 / 所属核 / 上下文类型) 全量快照。
//
// 并发口径：
//   · 全量列表走 task_pool::snapshot()，只在池读锁内拷贝字段，
//     出锁后再格式化打印（不在 IF=0 临界区里做堆分配/输出）；
//   · 每核 g_cpu_running[] 是无锁只读登记：登记中的 task 不会被释放
//     （释放路径会等 sched_owner_cpu 清空），因此这里直接读字段安全；
//     读到 nullptr 表示该核尚无登记（启动早期或空闲）。
// ════════════════════════════════════════════════════════════════
#include "shell/kshell_v2.h"
#include "log/exec_log_slice.h"
#include "Scheduler/task_pool.h"
#include "Scheduler/sched_handoff.h"
#include "Scheduler/kthread_abi.h"        // creat_kthread / kthread_sleep_hres / zombie_observe
#include "arch/x86_64/cpuid_intel.h"      // fast_get_processor_id
#include "arch/x86_64/mem_init.h"         // logical_processor_count
#include "log/vprintkv2.h"                // klog::format_to（线程名）
#include "user/uexec.h"                   // user_uexec_run（WP4 加载器）

namespace {

const char* task_state_name(uint8_t s)
{
    switch (static_cast<task_state_t>(s)) {
    case task_state_t::init:    return "init";
    case task_state_t::ready:   return "ready";
    case task_state_t::running: return "running";
    case task_state_t::blocked: return "blocked";
    case task_state_t::zombie:  return "zombie";
    case task_state_t::dead:    return "dead";
    }
    return "?";
}

const char* ctx_name(uint8_t c)
{
    switch (static_cast<task::ctx_choose>(c)) {
    case task::ctx_choose::priv:  return "priv";
    case task::ctx_choose::u_ctx: return "u_ctx";
    case task::ctx_choose::vCPU:  return "vCPU";
    }
    return "?";
}

const char* task_name_or(const char* name)
{
    return (name != nullptr && name[0] != '\0') ? name : "(unnamed)";
}

} // namespace

KURD_t cmd_ps(const line_t* /*line*/, exec_log_slice& out)
{
    // ── 每核当前执行者 ──
    out.print(klog::level::INFO, "== running per cpu ==\n");
    const uint32_t ncpu = g_sched_ncpu;
    if (ncpu == 0) {
        out.print(klog::level::INFO, "  (sched_handoff not initialized)\n");
    } else {
        for (uint32_t c = 0; c < ncpu && c < MAX_PROCESSORS_COUNT; ++c) {
            task* t = g_cpu_running[c];
            if (t == nullptr) {
                out.print(klog::level::INFO, "  cpu%-2u  (no registration)\n", c);
            } else {
                out.print(klog::level::INFO, "  cpu%-2u  tid=%llu  %s\n", c,
                          (unsigned long long)t->get_tid(),
                          task_name_or(t->get_name()));
            }
        }
    }

    // ── task_pool 全量快照 ──
    const uint32_t total = task_pool::snapshot(nullptr, 0);
    out.print(klog::level::INFO, "\n== tasks (%u) ==\n", total);
    if (total == 0) {
        out.print(klog::level::INFO, "  (empty)\n");
        return KURD_t{};
    }

    task_pool_snapshot_t* rows = new task_pool_snapshot_t[total];
    if (rows == nullptr) {
        out.print(klog::level::ERROR, "[ERROR] no memory for %u task rows\n", total);
        return KURD_t(result_code::FAIL, 0, module_code::SCHEDULER,
                      Scheduler::TASK_POOL, 0,
                      level_code::ERROR, err_domain::CORE_MODULE);
    }

    const uint32_t got = task_pool::snapshot(rows, total);
    out.print(klog::level::INFO, "  tid    state    cpu  ctx    name\n");
    for (uint32_t i = 0; i < got; ++i) {
        const task_pool_snapshot_t& r = rows[i];
        out.print(klog::level::INFO, "  %5llu  %-7s  %3u  %-5s  %s\n",
                  (unsigned long long)r.tid,
                  task_state_name(r.state),
                  r.cpu,
                  ctx_name(r.ctx),
                  task_name_or(r.name));
    }
    if (got < total) {
        out.print(klog::level::WARNING,
                  "  ... %u more task(s) appeared during snapshot\n", total - got);
    }

    delete[] rows;
    return KURD_t{};
}

// ════════════════════════════════════════════════════════════════
// affinity_stress —— 自由任务 / 绑核任务混杂的调度器压测
//
// 目的：在真实调度器上验证「affinity 非 0 的任务绝不会被调度到掩码外的核」，
//       并给 WRAITH 那套跨核唤醒 / 偷取 / 交接路径持续灌混合负载。
//
// 外部可观测性（设计方 2026-12-06 明确要求）：
//   · 被实验线程【只写内存】，不打印、不睡眠、不持锁：
//     每线程一枚 aff_stress_rec，单写者；
//   · 记录用 seqlock（seq 奇数 = 写入中 / 偶数 = 稳定），观察侧做 seqlock 读，
//     保证拿到的是「某一轮迭代的完整快照」，不会读到撕裂的 cpu / viol / counter；
//   · 命令运行中每 ~500ms 落一次快照到 kshell 切片，收尾再逐线程 dump
//     「迭代数 / 违例数 / 访问过的 CPU 位图 / 迁移次数 / 最近 CPU 环」，
//     因此实验结束后仍能从日志复核中间过程（不依赖实验线程打印）；
//   · stop 用 __atomic release/acquire：worker 看到停止位后不再写坏快照。
//
// 用法：affinity_stress <budget_ms> [max_workers]
//   budget_ms   总预算（200..60000）；命令必须在该预算内结束（另有 join 宽限）
//   max_workers 可选，限制 worker 总数（默认按核数自动铺满，上限 32）
// ════════════════════════════════════════════════════════════════
namespace {

constexpr uint32_t AFF_STRESS_MAX_WORKERS = 32;
constexpr uint32_t AFF_STRESS_RING        = 16;

// 单写者一条；seqlock 保护除 seq 外的全部字段。
struct aff_stress_rec {
    uint64_t seq;            // seqlock：奇数 = 写入中，偶数 = 稳定
    uint64_t iterations;
    uint64_t violations;
    uint64_t cpu_seen;       // 位图：曾观察到的 CPU（<64）
    uint64_t transitions;    // CPU 变化次数
    uint32_t last_cpu;
    uint32_t ring[AFF_STRESS_RING];
    uint32_t ring_head;      // 总写入计数（取模得下标）
    uint32_t done;           // worker 已离开循环
};

struct aff_stress_worker {
    aff_stress_rec* rec;
    uint32_t*       stop;    // 指向 ctx->stop
    uint64_t        mask;    // 0 = 自由
    uint32_t        index;
};

struct aff_stress_ctx {
    uint32_t          stop;
    uint32_t          count;
    aff_stress_worker workers[AFF_STRESS_MAX_WORKERS];
    aff_stress_rec    recs[AFF_STRESS_MAX_WORKERS];
    uint64_t          tids[AFF_STRESS_MAX_WORKERS];
};

struct aff_stress_snap {
    uint64_t iterations;
    uint64_t violations;
    uint64_t cpu_seen;
    uint64_t transitions;
    uint32_t last_cpu;
    uint32_t ring[AFF_STRESS_RING];
    uint32_t ring_head;
    uint32_t done;
};

void* aff_stress_worker_entry(void* a0, void*, void*, void*, void*)
{
    aff_stress_worker* w = (aff_stress_worker*)a0;
    aff_stress_rec*    r = w->rec;
    uint32_t prev_cpu = 0xFFFFFFFFu;
    uint64_t it = 0;

    while (!__atomic_load_n(w->stop, __ATOMIC_ACQUIRE)) {
        const uint32_t cpu = fast_get_processor_id();
        const bool allowed = (w->mask == 0) ||
                             (cpu < 64 && (w->mask & (1ull << cpu)) != 0);

        const uint64_t s = __atomic_load_n(&r->seq, __ATOMIC_RELAXED);
        __atomic_store_n(&r->seq, s + 1, __ATOMIC_RELAXED);   // odd: 写入中
        __atomic_thread_fence(__ATOMIC_RELEASE);

        ++it;
        r->iterations = it;
        r->last_cpu   = cpu;
        if (!allowed) r->violations++;
        if (cpu < 64) r->cpu_seen |= (1ull << cpu);
        if (cpu != prev_cpu) {
            // 环里只记「迁移」，不记原地重复：这样 ring 读出来就是真实迁移路径，
            // 长跑的固定绑核任务自然得到空环（=(none) = 从未迁移），比刷屏有用。
            r->transitions++;
            prev_cpu = cpu;
            r->ring[r->ring_head % AFF_STRESS_RING] = cpu;
            r->ring_head++;
        }

        __atomic_store_n(&r->seq, s + 2, __ATOMIC_RELEASE);   // even: 稳定
        kthread_yield();                                      // 制造调度churn
    }

    const uint64_t s = __atomic_load_n(&r->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&r->seq, s + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    r->done = 1;
    __atomic_store_n(&r->seq, s + 2, __ATOMIC_RELEASE);
    return nullptr;
}

// seqlock 读：自旋到「读前读后 seq 相同且为偶」；返回 false = 观察窗口内一直忙。
bool aff_stress_read(aff_stress_rec* r, aff_stress_snap* out)
{
    for (uint32_t tries = 0; tries < 4096; ++tries) {
        const uint64_t s1 = __atomic_load_n(&r->seq, __ATOMIC_ACQUIRE);
        if (s1 & 1) { asm volatile("pause" ::: "memory"); continue; }

        out->iterations  = r->iterations;
        out->violations  = r->violations;
        out->cpu_seen    = r->cpu_seen;
        out->transitions = r->transitions;
        out->last_cpu    = r->last_cpu;
        out->ring_head   = r->ring_head;
        out->done        = r->done;
        for (uint32_t i = 0; i < AFF_STRESS_RING; ++i) out->ring[i] = r->ring[i];

        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const uint64_t s2 = __atomic_load_n(&r->seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) return true;
    }
    return false;
}

KURD_t aff_stress_fail()
{
    return KURD_t(result_code::FAIL, 0, module_code::SCHEDULER,
                  Scheduler::SCHEDULER, 0,
                  level_code::ERROR, err_domain::CORE_MODULE);
}

// 把一行压进栈缓冲再一次 print：exec_log_slice 每条 print 是一次堆分配 +
// 一条 IPC 记录；逐字段 print 会把 300+ 条记录灌给 SpDB/串口。一次一行更干净。
struct aff_stress_line {
    char     buf[klog::LOG_LINE_MAX];
    uint32_t len;

    void reset() { len = 0; if (sizeof(buf) > 0) buf[0] = '\0'; }

    void add(const char* fmt, ...) __attribute__((format(printf, 2, 3)))
    {
        if (len >= sizeof(buf) - 1) return;
        va_list ap;
        va_start(ap, fmt);
        const uint64_t rc = klog::vprintkv2(fmt, ap, buf + len,
                                            (uint32_t)(sizeof(buf) - len));
        va_end(ap);
        len += (uint32_t)(rc & 0xFFFFFFFFull);
        if (rc >> 63) len = (uint32_t)(sizeof(buf) - 1);   // 溢出：停在末尾
    }
};

} // namespace

KURD_t cmd_affinity_stress(const line_t* line, exec_log_slice& out)
{
    uint64_t budget_ms = 3000;
    uint64_t cap_workers = AFF_STRESS_MAX_WORKERS;

    if (line != nullptr && line->token_count >= 2) {
        uint64_t v = 0;
        if (!token_to_uint64(line->tokens[1], &v)) {
            out.print(klog::level::ERROR,
                      "usage: affinity_stress <budget_ms 200..60000> [max_workers]\n");
            return aff_stress_fail();
        }
        budget_ms = v;
    }
    if (budget_ms < 200)     budget_ms = 200;
    if (budget_ms > 60000)   budget_ms = 60000;

    if (line != nullptr && line->token_count >= 3) {
        uint64_t v = 0;
        if (token_to_uint64(line->tokens[2], &v) && v > 0) cap_workers = v;
    }
    if (cap_workers < 1) cap_workers = 1;
    if (cap_workers > AFF_STRESS_MAX_WORKERS) cap_workers = AFF_STRESS_MAX_WORKERS;

    const uint32_t ncpu = (logical_processor_count > 0) ? logical_processor_count : 1;
    if (ncpu > 64) {
        out.print(klog::level::ERROR,
                  "[aff] refuse: ncpu=%u > 64 (u64 affinity mask)\n", ncpu);
        return aff_stress_fail();
    }

    aff_stress_ctx* ctx = new aff_stress_ctx{};
    if (ctx == nullptr) {
        out.print(klog::level::ERROR, "[aff] no memory for stress context\n");
        return aff_stress_fail();
    }
    __atomic_store_n(&ctx->stop, 0, __ATOMIC_RELAXED);

    // ── 组队：绑核（每个核一个）+ 双核掩码 + 自由任务 ──
    uint32_t n = 0;
    auto add_worker = [&](uint64_t mask) {
        if (n >= cap_workers) return;
        aff_stress_worker& w = ctx->workers[n];
        w.rec   = &ctx->recs[n];
        w.stop  = &ctx->stop;
        w.mask  = mask;
        w.index = n;
        ++n;
    };

    const uint32_t pinned_n = (ncpu < 8) ? ncpu : 8;
    for (uint32_t c = 0; c < pinned_n; ++c) add_worker(1ull << c);

    if (ncpu >= 2) add_worker((1ull << 0) | (1ull << (ncpu - 1)));
    if (ncpu >= 4) add_worker((1ull << 1) | (1ull << (ncpu - 2)));

    for (uint32_t f = 0; f < 4; ++f) add_worker(0);

    ctx->count = n;
    out.print(klog::level::INFO,
              "[aff] start budget=%llums ncpu=%u workers=%u\n",
              (unsigned long long)budget_ms, ncpu, n);

    // ── 启动 ──
    uint32_t spawned = 0;
    uint64_t total_viol = 0;
    for (uint32_t i = 0; i < n; ++i) {
        aff_stress_worker& w = ctx->workers[i];
        kthread_creating_package pkg{};
        pkg.func_raw = (uint64_t)aff_stress_worker_entry;
        pkg.args[0]  = (uint64_t)&w;
        pkg.affinity = w.mask;
        pkg.launch_pid = (w.mask == 0)
                             ? fast_get_processor_id()
                             : (uint32_t)__builtin_ctzll(w.mask);
        char name[24];
        klog::format_to(name, sizeof(name), "aff_%s_%u",
                        (w.mask == 0) ? "free" : "pin", (unsigned)i);
        pkg.name = name;

        KURD_t kurd;
        const uint64_t tid = creat_kthread(&pkg, &kurd);
        if (tid == INVALID_TID || error_kurd(kurd)) {
            out.print(klog::level::ERROR,
                      "[aff] spawn w%u mask=0x%llx FAILED kurd=0x%llx\n",
                      i, (unsigned long long)w.mask,
                      (unsigned long long)kurd_get_raw(kurd));
            continue;
        }
        ctx->tids[i] = tid;
        ++spawned;
        out.print(klog::level::INFO,
                  "[aff] spawn w%u tid=%llu mask=0x%llx launch=%u\n",
                  i, (unsigned long long)tid, (unsigned long long)w.mask,
                  (unsigned)pkg.launch_pid);
    }

    if (spawned == 0) {
        out.print(klog::level::ERROR, "[aff] no worker spawned\n");
        delete ctx;
        return aff_stress_fail();
    }

    // ── 压测窗口：周期快照（中间过程先落 kshell 切片）──
    const uint64_t start     = ktime::get_microsecond_stamp();
    const uint64_t budget_us = budget_ms * 1000ull;
    uint64_t next_report = 0;
    while (true) {
        const uint64_t now = ktime::get_microsecond_stamp();
        if (now - start >= budget_us) break;
        kthread_sleep_hres(50 * 1000);                 // 50ms
        const uint64_t t = ktime::get_microsecond_stamp() - start;
        if (t < next_report) continue;
        next_report = t + 500 * 1000;             // 每 ~500ms 一次

        aff_stress_line line;
        line.reset();
        line.add("[aff] t=%llums", (unsigned long long)(t / 1000));
        for (uint32_t i = 0; i < n; ++i) {
            if (ctx->tids[i] == 0) continue;
            aff_stress_snap s{};
            if (!aff_stress_read(&ctx->recs[i], &s)) continue;
            line.add(" w%u:c%u/i%llu/v%llu", i, s.last_cpu,
                     (unsigned long long)s.iterations,
                     (unsigned long long)s.violations);
        }
        out.print(klog::level::INFO, "%s\n", line.buf);
    }

    // ── 收尾：停 → 等 zombie → 回收 ──
    __atomic_store_n(&ctx->stop, 1, __ATOMIC_RELEASE);

    uint32_t joined = 0, timed_out = 0;
    const uint64_t join_deadline = ktime::get_microsecond_stamp() + 5000ull * 1000ull;
    for (uint32_t i = 0; i < n; ++i) {
        if (ctx->tids[i] == 0) continue;
        bool dead = false;
        while (ktime::get_microsecond_stamp() < join_deadline) {
            zombie_observe_results_t z = ZOMBIE_ALIVE;
            (void)zombie_observe(ctx->tids[i], &z);
            if (z == ZOMBIE_DEAD || z == ZOMBIE_TID_NOT_FOUND) { dead = true; break; }
            kthread_sleep_hres(2 * 1000);
        }
        if (!dead) {
            ++timed_out;
            out.print(klog::level::WARNING,
                      "[aff] w%u tid=%llu join TIMEOUT\n",
                      i, (unsigned long long)ctx->tids[i]);
            continue;
        }
        ++joined;
        KURD_t rk = raw_analyze(release_kthread(ctx->tids[i]));
        if (error_kurd(rk)) {
            out.print(klog::level::WARNING,
                      "[aff] w%u release failed kurd=0x%llx\n",
                      i, (unsigned long long)kurd_get_raw(rk));
        }
    }

    // ── 收尾观测：逐线程 dump「中间过程」──
    for (uint32_t i = 0; i < n; ++i) {
        if (ctx->tids[i] == 0) continue;
        aff_stress_snap s{};
        const bool stable = aff_stress_read(&ctx->recs[i], &s);
        const uint64_t mask = ctx->workers[i].mask;
        const uint64_t out_of_mask = (mask != 0) ? (s.cpu_seen & ~mask) : 0;

        aff_stress_line line;
        line.reset();
        line.add("[aff] final w%u mask=0x%llx iters=%llu viol=%llu "
                 "seen=0x%llx trans=%llu oob=0x%llx ring=",
                 i, (unsigned long long)mask,
                 (unsigned long long)s.iterations,
                 (unsigned long long)s.violations,
                 (unsigned long long)s.cpu_seen,
                 (unsigned long long)s.transitions,
                 (unsigned long long)out_of_mask);

        const uint32_t head = s.ring_head;
        const uint32_t cnt  = (head < AFF_STRESS_RING) ? head : AFF_STRESS_RING;
        if (cnt == 0) {
            line.add("(none)");
        } else {
            const uint32_t first = head - cnt;
            for (uint32_t k = 0; k < cnt; ++k) {
                line.add("%u%s", s.ring[(first + k) % AFF_STRESS_RING],
                         (k + 1 == cnt) ? "" : ">");
            }
        }
        out.print(klog::level::INFO, "%s\n", line.buf);

        total_viol += s.violations + ((out_of_mask != 0) ? 1 : 0);
        if (!stable) {
            out.print(klog::level::WARNING,
                      "[aff] w%u snapshot unstable (writer never quiesced)\n", i);
        }
    }

    // join 未收齐时绝不能 delete ctx：仍有 worker 在写 ctx/recs（UAF）。
    if (timed_out != 0) {
        out.print(klog::level::ERROR,
                  "AFFINITY_STRESS FAIL workers=%u joined=%u timeout=%u "
                  "viol=%llu budget_ms=%llu (ctx leaked: workers still alive)\n",
                  n, joined, timed_out,
                  (unsigned long long)total_viol,
                  (unsigned long long)budget_ms);
        return aff_stress_fail();
    }

    // 只有「计划的 worker 全部启动、全部收尸、零违例」才算 PASS；
    // 部分启动成功 = 压测不完整，不能报绿。
    const bool pass = (total_viol == 0) && (joined == spawned) && (spawned == n);
    out.print(pass ? klog::level::INFO : klog::level::ERROR,
              "AFFINITY_STRESS %s workers=%u spawned=%u joined=%u timeout=%u "
              "violations=%llu budget_ms=%llu\n",
              pass ? "PASS" : "FAIL", n, spawned, joined, timed_out,
              (unsigned long long)total_viol,
              (unsigned long long)budget_ms);

    delete ctx;

    if (!pass) return aff_stress_fail();
    return KURD_t{};
}

// ── sleep_hres —— 高精度睡眠（10 号调用）的端到端时延 ──────────
//
// 目的：把「唤醒精度受不受 20 ms 时间片兜底限制」变成可测数字。
// 老 1 号 sleep（唤醒只看调度点，量级 ~20 ms）已于 2026-12-07 退役，现在
// 全仓库只剩这一条睡眠路径；历史对照数字留在
// Docs/Sched/per_cpu_timer_draft.md 与 commit message 里。
// 只做观测、不设硬门禁：TCG 是虚拟时钟，抖动量级不可控；KVM / 真机才看具体数字。
// 用法：sleep_hres [req_us=1000] [iters=20]
KURD_t cmd_sleep_hres(const line_t* line, exec_log_slice& out)
{
    uint64_t req_us = 1000;
    uint64_t iters  = 20;
    if (line != nullptr && line->token_count >= 2 &&
        !token_to_uint64(line->tokens[1], &req_us)) {
        out.print(klog::level::ERROR, "usage: sleep_hres [req_us 1..1000000] [iters 1..1000]\n");
        return aff_stress_fail();
    }
    if (line != nullptr && line->token_count >= 3 &&
        !token_to_uint64(line->tokens[2], &iters)) {
        out.print(klog::level::ERROR, "usage: sleep_hres [req_us] [iters]\n");
        return aff_stress_fail();
    }
    if (req_us == 0)      req_us = 1;
    if (req_us > 1000000) req_us = 1000000;
    if (iters == 0)       iters  = 1;
    if (iters > 1000)     iters  = 1000;

    uint64_t min_ov = ~0ull, max_ov = 0, sum_ov = 0;
    for (uint64_t i = 0; i < iters; ++i) {
        const uint64_t t0 = ktime::get_microsecond_stamp();
        kthread_sleep_hres(req_us);
        const uint64_t t1 = ktime::get_microsecond_stamp();
        const uint64_t el = (t1 >= t0) ? (t1 - t0) : 0;
        const uint64_t ov = (el >= req_us) ? (el - req_us) : 0;
        if (ov < min_ov) min_ov = ov;
        if (ov > max_ov) max_ov = ov;
        sum_ov += ov;
    }
    const uint64_t avg_ov = sum_ov / iters;
    /* 与 20 ms 兜底对比：avg 明显更小 = 唤醒确实来自 deadline 队列本身。 */
    const bool hres = (avg_ov < 5000);

    out.print(klog::level::INFO,
              "SLEEP_HRES req_us=%llu iters=%llu min_ov_us=%llu avg_ov_us=%llu "
              "max_ov_us=%llu hint=%s\n",
              (unsigned long long)req_us, (unsigned long long)iters,
              (unsigned long long)min_ov, (unsigned long long)avg_ov,
              (unsigned long long)max_ov, hres ? "hres" : "coarse");
    return KURD_t{};
}

// ── timer_selftest —— 通用定时事件（timer_register / timer_cancel_sync）──
//
// 判据（硬门禁，失败即命令失败）：
//   ① 4 个 generic 事件都在各自 deadline 之后触发，且触发顺序与 deadline 一致；
//   ② 「注册后立刻取消」的事件一次都不触发（cancelled）；
//   ③ 对已经到期的事件再 cancel → already_fired。
// 回调跑在时钟 ISR 里：只写内存、不打印、不取锁（契约见 ktime.h）。
namespace {

constexpr uint32_t TS_N = 4;

ktime::timer_node g_ts_node[TS_N];
uint64_t          g_ts_deadline[TS_N];
uint64_t          g_ts_fire[TS_N];
uint32_t          g_ts_fired;

ktime::timer_node g_ts_cancel_node;
uint32_t          g_ts_cancel_fired;

uint64_t ts_fire_cb(void* ctx)
{
    const uint32_t i = (uint32_t)(uintptr_t)ctx;
    if (i < TS_N) {
        g_ts_fire[i] = ktime::get_microsecond_stamp();
        __atomic_fetch_add(&g_ts_fired, 1, __ATOMIC_RELAXED);
    }
    return 0;
}

uint64_t ts_cancel_cb(void* /*ctx*/)
{
    __atomic_fetch_add(&g_ts_cancel_fired, 1, __ATOMIC_RELAXED);
    return 0;
}

} // namespace

KURD_t cmd_timer_selftest(const line_t* /*line*/, exec_log_slice& out)
{
    g_ts_fired        = 0;
    g_ts_cancel_fired = 0;
    for (uint32_t i = 0; i < TS_N; ++i) g_ts_fire[i] = 0;

    const uint64_t now = ktime::get_microsecond_stamp();

    for (uint32_t i = 0; i < TS_N; ++i) {
        g_ts_deadline[i] = now + 1000ull * (i + 1);
        if (!ktime::timer_register(g_ts_node[i], g_ts_deadline[i], ts_fire_cb,
                                   (void*)(uintptr_t)i)) {
            out.print(klog::level::ERROR, "TIMER_SELFTEST FAIL register i=%u\n", i);
            return aff_stress_fail();
        }
    }

    /* 注册后立刻取消：绝不能触发。 */
    if (!ktime::timer_register(g_ts_cancel_node, now + 1000000ull, ts_cancel_cb, nullptr)) {
        out.print(klog::level::ERROR, "TIMER_SELFTEST FAIL register cancel-node\n");
        return aff_stress_fail();
    }
    const ktime::cancel_result cr = ktime::timer_cancel_sync(g_ts_cancel_node);
    const bool cancel_ok = (cr == ktime::cancel_result::cancelled);

    /* 等所有 deadline 过去（最晚 +4 ms，留 20 ms 余量）。 */
    kthread_sleep_hres(20000);

    bool order_ok = true;
    for (uint32_t i = 0; i < TS_N; ++i) {
        if (g_ts_fire[i] < g_ts_deadline[i]) order_ok = false;
        if (i > 0 && g_ts_fire[i] < g_ts_fire[i - 1]) order_ok = false;
    }

    const ktime::cancel_result cr2 = ktime::timer_cancel_sync(g_ts_node[0]);
    const bool already_ok = (cr2 == ktime::cancel_result::already_fired);

    const bool pass = cancel_ok && (g_ts_cancel_fired == 0) &&
                      (g_ts_fired == TS_N) && order_ok && already_ok;

    out.print(pass ? klog::level::INFO : klog::level::ERROR,
              "TIMER_SELFTEST %s fired=%u/%u cancel=%s cancel_fired=%u order=%s already=%s\n",
              pass ? "PASS" : "FAIL",
              g_ts_fired, TS_N,
              cancel_ok ? "cancelled" : "WRONG",
              g_ts_cancel_fired,
              order_ok ? "ok" : "BAD",
              already_ok ? "already_fired" : "WRONG");

    if (!pass) return aff_stress_fail();
    return KURD_t{};
}

// ── uexec —— 加载并运行 initramfs 内的严格 ABI 用户 ELF ──────────
//
// 用法：uexec <initramfs_abs_path> <timeout_us>
//   · path 必须以 '/' 开头，长度 ≤ 255（复制到本地 NUL 缓冲防 token 非 NUL 结尾）；
//   · timeout_us 是观察窗口上限：每 2 ms 轮询 zombie_observe，进程提前退出
//     立刻收尸，超时才按 still alive 处理；日志里的 after_us 是实际等待时长；
//   · 失败 reason 为 errno（8=ENOEXEC 等），日志里同时打可读文本。
KURD_t cmd_uexec(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count < 3) {
        out.print(klog::level::ERROR,
                  "usage: uexec <initramfs_abs_path> <timeout_us>\n");
        return aff_stress_fail();
    }

    const token_t& pt = line->tokens[1];
    if (pt.str == nullptr || pt.len == 0 || pt.len > 255 || pt.str[0] != '/') {
        out.print(klog::level::ERROR,
                  "uexec: path must be absolute (/...) and length <= 255\n");
        return aff_stress_fail();
    }
    char path[256];
    for (size_t i = 0; i < pt.len; ++i) path[i] = pt.str[i];
    path[pt.len] = '\0';

    uint64_t timeout_us = 0;
    if (!token_to_uint64(line->tokens[2], &timeout_us)) {
        out.print(klog::level::ERROR, "uexec: bad timeout_us token\n");
        return aff_stress_fail();
    }

    return user_uexec_run(path, timeout_us, out);
}

// ── 注册 ──────────────────────────────────────────────────────
static const kshell_v2_cmd_t g_sched_v2_command_table[] = {
    {"ps", "List tasks: tid / state / cpu / ctx / name",
        cmd_ps, command_risk_level_t::SAFE, false},
    {"affinity_stress", "Mixed free/pinned scheduler stress: affinity_stress <budget_ms> [max_workers]",
        cmd_affinity_stress, command_risk_level_t::WARNING, false},
    {"sleep_hres", "High-res sleep latency probe: sleep_hres [req_us] [iters]",
        cmd_sleep_hres, command_risk_level_t::SAFE, false},
    {"timer_selftest", "Generic timer events: register / cancel_sync self-test",
        cmd_timer_selftest, command_risk_level_t::SAFE, false},
    {"uexec", "Run strict-ABI user ELF from initramfs: uexec <path> <timeout_us>",
        cmd_uexec, command_risk_level_t::WARNING, false},
};

static constexpr size_t SCHED_V2_CMD_COUNT =
    sizeof(g_sched_v2_command_table) / sizeof(g_sched_v2_command_table[0]);

void register_sched_kshell_v2_commands()
{
    kshell_v2::command_register_table(g_sched_v2_command_table, SCHED_V2_CMD_COUNT);
}
