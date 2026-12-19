/**
 * rfs_trimmed_dump.cpp — `rfs_trimmed dump`：整机物理 DRAM → RavenFS 独立线程
 *
 * 分工（照 r8169 dump mem 的骨架，见 r8169_kernel_dump.cpp 头注）：
 *   · 命令层只做「空间闸门 → 取租约 → 置 busy → spawn」，随后立即返回；
 *   · 引擎 fullmemdump 在独立 kthread 里跑，平台日志/进度/停止三个出口
 *     全部由本文件接管（info.log_line / progress / stop）；
 *   · 线程日志进 128B × 512 私有文本环（64KiB，FPA exact 按需分配、用完释放），
 *     不碰 klog 也不碰日志卷；
 *     `dump log` 在命令上下文吐进 kshell 切片（这时才随日志卷落盘）；
 *   · `dump stats` 读原子进度 + 该卷控制器每 SQ/CQ 累计计数；
 *   · `dump stop` 置停止旗标，≤2s 内 zombie_observe + release_kthread；
 *   · 每个 dump 子命令开头都尝试收尸（死线程 + 卷租约 + busy 一起清）。
 *
 * 为什么必须整卷独占：fullmemdump 走的是 ravenfs_entity_t，它的契约是
 * **单线程**。dump 线程持卷期间，kshell 对同一卷的任何 open/read/write/sync
 * 都可能撕裂句柄表/分配器账本，所以 state 层额外提供 dump_busy_letter()
 * 门禁，而不是只靠 volume_hold（那个只挡 umount）。
 */

#include "rfs_trimmed_dump.h"

#include "rfs_log_backend.h"
#include "rfs_trimmed_state.h"

#include "KImage_Introspection.h"                 // running_* / g_kernel_identity
#include "abi/sparrowos_vmcore.h"                 // SPARROWOS_KSEG_*
#include "arch/x86_64/core_hardwares/NVMe/NVMe_surface.h"
#include "arch/x86_64/core_hardwares/serial_port.h"   // polling_puts（boot test 串口）
#include "arch/x86_64/cpuid_intel.h"              // fast_get_processor_id / x2apic
#include "arch/x86_64/mem_init.h"                 // phymem_segments / conjucnt_GSs
#include "boot/memdump_boot.h"
#include "init/ravenfs/rfs_platform.h"            // rfs::platform_time_now
#include "log/printk.h"
#include "log/vprintkv2.h"
#include "memory/FreePagesAllocator.h"            // 环存储按需分配（exact）
#include "memory/main_phyaddr_access_window.h"    // main_window_vbase / PHYACC_VA
#include "memory/memory_base.h"
#include "util/OS_utils.h"                        // strcmp_in_kernel
#include "util/fullmemdump.h"
#include "util/uuid.h"

#include "Scheduler/kthread_abi.h"
#include "abi/os_error_definitions.h"
#include "ktime.h"

#include <stdarg.h>

namespace rfs_trimmed {
namespace {

/* ── 私有日志环（r8169 同款；转储行比其逐秒 TX 行少，512 行足够）──
 *
 * 存储不在 BSS 常驻：64KiB 只在 dump 作业期间需要，改为 FPA exact 分配
 * （按需分配、交付完 `dump log` 且没有活跃 dump 时释放）。
 * 分配失败不算致命：ring_push 丢弃该行并计数，`dump log` 返回空。 */
constexpr uint32_t kLogLineBytes = 128;
constexpr uint32_t kLogRingLines = 512;
constexpr uint64_t kLogRingBytes = (uint64_t)kLogRingLines * (uint64_t)kLogLineBytes;

char* g_log_ring = nullptr;         ///< PHYACC_VA(g_log_ring_pa)；nullptr = 未分配
phyaddr_t g_log_ring_pa = 0;        ///< FPA 返回的物理基址（exact 释放要它）
volatile uint64_t g_log_head = 0;   ///< 已写入行数（单调）
uint64_t g_log_read = 0;            ///< `dump log` 的读游标（命令上下文）
volatile uint32_t g_log_dropped = 0;///< 环不可用时丢弃的行数（诊断用，gdb 可读）

/// 确保环已分配（幂等；失败返回 false，调用方决定降级方式）。
bool log_ring_ensure()
{
    if (g_log_ring != nullptr) return true;

    buddy_alloc_params p = BUDDY_ALLOC_DEFAULT_FLAG;
    p.exact_alloc = 1;                 // 必须配 free(pa, bytes, true)
    KURD_t k{};
    const phyaddr_t pa = FreePagesAllocator::alloc(
        kLogRingBytes, p, page_state_t::kernel_pinned, k);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE) return false;

    g_log_ring_pa = pa;
    g_log_ring = reinterpret_cast<char*>(static_cast<uintptr_t>(PHYACC_VA(pa)));
    __builtin_memset(g_log_ring, 0, kLogRingBytes);
    return true;
}

/// 释放环（只允许在没有活跃 dump 写者时调用；先摘指针再 free）。
void log_ring_release()
{
    if (g_log_ring == nullptr) return;
    const phyaddr_t pa = g_log_ring_pa;

    g_log_ring    = nullptr;
    g_log_ring_pa = 0;
    __atomic_store_n(&g_log_head, 0ull, __ATOMIC_RELEASE);
    g_log_read    = 0;
    __atomic_store_n(&g_log_dropped, 0u, __ATOMIC_RELAXED);

    if (pa != 0 && pa != FreePagesAllocator::INVALID_ALLOC_BASE)
        (void)FreePagesAllocator::free(pa, kLogRingBytes, true);
}

/* ── 线程生命周期 / 进度（原子，不锁）── */
uint64_t g_tid = 0;
char     g_letter = 0;
ravenfs_entity_t* g_fs = nullptr;
NVMe_Controller*  g_ctrl = nullptr;

volatile uint64_t g_phase = (uint64_t)dump_phase::idle;
volatile uint64_t g_done_bytes = 0;
volatile uint64_t g_total_bytes = 0;
volatile uint64_t g_start_us = 0;
volatile uint64_t g_last_us = 0;
uint64_t g_stop = 0;                 ///< 非 volatile：读写一律走 __atomic
volatile int      g_rc = 0;
volatile uint64_t g_segs = 0;
volatile uint64_t g_free_before = 0;
volatile uint64_t g_free_after = 0;
char g_name[48] = {};

uint64_t g_nvme_submit_base = 0;
uint64_t g_nvme_processed_base = 0;
uint64_t g_nvme_irq_base = 0;

constexpr uint64_t kReapBudgetUs = 2000ULL * 1000ULL;
constexpr uint64_t kReapPollUs   = 1000ULL;

uint64_t now_us() { return ktime::get_microsecond_stamp(); }

void fmt(char* dst, uint32_t cap, const char* f, ...)
{
    if (dst == nullptr || cap == 0) return;
    va_list ap;
    va_start(ap, f);
    const uint64_t packed = klog::vprintkv2(f, ap, dst, cap);
    va_end(ap);
    uint32_t n = (uint32_t)(packed & 0xFFFFFFFFull);
    if (n >= cap) n = cap - 1;
    dst[n] = '\0';
}

void ring_push(const char* s, uint32_t n)
{
    if (s == nullptr) return;
    /* 环未分配（分配失败 / 已释放）：丢弃该行并计数，绝不空指针写。 */
    if (g_log_ring == nullptr) {
        (void)__atomic_add_fetch(&g_log_dropped, 1u, __ATOMIC_RELAXED);
        return;
    }
    if (n >= kLogLineBytes) n = kLogLineBytes - 1u;
    const uint64_t head = __atomic_load_n(&g_log_head, __ATOMIC_RELAXED);
    char* dst = g_log_ring + (head % kLogRingLines) * kLogLineBytes;
    for (uint32_t i = 0; i < n; ++i) dst[i] = s[i];
    dst[n] = '\0';
    __atomic_store_n(&g_log_head, head + 1ull, __ATOMIC_RELEASE);
}

void ring_printf(const char* f, ...)
{
    char line[kLogLineBytes];
    va_list ap;
    va_start(ap, f);
    const uint64_t packed = klog::vprintkv2(f, ap, line, sizeof(line));
    va_end(ap);
    uint32_t n = (uint32_t)(packed & 0xFFFFFFFFull);
    if (n >= sizeof(line)) n = (uint32_t)sizeof(line) - 1;
    line[n] = '\0';
    ring_push(line, n);
}

void log_line_cb(void*, const char* line)
{
    if (line == nullptr) return;
    uint32_t n = 0;
    while (line[n] != '\0') ++n;
    ring_push(line, n);
    __atomic_store_n(&g_last_us, now_us(), __ATOMIC_RELAXED);
}

void progress_cb(void*, uint64_t done, uint64_t total)
{
    __atomic_store_n(&g_done_bytes, done, __ATOMIC_RELAXED);
    __atomic_store_n(&g_total_bytes, total, __ATOMIC_RELAXED);
    __atomic_store_n(&g_last_us, now_us(), __ATOMIC_RELAXED);
}

void copy_name(const char* src)
{
    if (src == nullptr) { g_name[0] = '\0'; return; }
    uint32_t i = 0;
    for (; i + 1 < sizeof(g_name) && src[i] != '\0'; ++i) g_name[i] = src[i];
    g_name[i] = '\0';
}

/// fullmemdump 的整个文件字节数（无调用方 notes；与执行体布局同式）。
uint64_t dump_file_bytes(const fullmemdump_measure_t& m)
{
    const uint64_t phnum    = (uint64_t)m.segs + 1;
    const uint64_t note_raw = 12 + 8 + (uint64_t)sizeof(SparrowOS_note_struct_t);
    const uint64_t data_off = 64 + phnum * 56 + note_raw;
    return data_off + m.data_bytes;
}

bool same_uuid_text(const char* text16, const uint8_t raw[16])
{
    uint8_t a[16];
    if (text16 == nullptr || !uuid::parse_text(text16, a)) return false;
    return uuid::equal(a, raw);
}

bool is_log_volume(const volume_slot* vs)
{
    uint8_t log[16];
    if (!rfs_log::target_uuid(log)) return false;   // 未配置 = 不冲突
    return (vs != nullptr) && same_uuid_text(vs->uuid, log);
}

NVMe_Controller::io_counters_t nvme_counters()
{
    if (g_ctrl == nullptr) return NVMe_Controller::io_counters_t{};
    return g_ctrl->get_io_counters();
}

/// 线程入口：唯一一处调用 fullmemdump 的地方。
void* dump_thread(void*)
{
    __atomic_store_n(&g_phase, (uint64_t)dump_phase::running, __ATOMIC_RELAXED);
    __atomic_store_n(&g_last_us, now_us(), __ATOMIC_RELAXED);

    SparrowOS_note_struct_t note{};
    note.logical_processor_count = logical_processor_count;
    note.executor_x2apic_id      = fast_get_x2apic_id();
    note.GS_complex_base         = conjucnt_GSs.pbase();
    note.kintervals[SPARROWOS_KSEG_TEXT]   = running_code;
    note.kintervals[SPARROWOS_KSEG_DATA]   = running_data;
    note.kintervals[SPARROWOS_KSEG_RODATA] = running_rodata;
    note.kintervals[SPARROWOS_KSEG_BSS]    = running_bss;
    note.kernel_id                         = g_kernel_identity;

    fullmemdump_info_t pkt{};
    pkt.pure_view   = phymem_segments;
    pkt.segs_count  = phymem_segments_count;
    pkt.dir_path    = "/";                    // trimmed：卷根
    pkt.name        = nullptr;                // 自动名：runtime_dump_<salt>.core
    pkt.name_prefix = "runtime_dump";
    pkt.name_suffix = ".core";
    pkt.phyaddr_access_window_base = main_window_vbase;
    pkt.fs          = g_fs;
    pkt.notes       = nullptr;
    pkt.notes_bytes = 0;
    pkt.time_fn     = &rfs::platform_time_now;
    pkt.os_note     = &note;
    pkt.log_line    = &log_line_cb;
    pkt.log_ctx     = nullptr;
    pkt.progress    = &progress_cb;
    pkt.progress_ctx = nullptr;
    pkt.stop        = &g_stop;

    const int rc = fullmemdump(&pkt);
    copy_name(pkt.name);

    /* 完成/失败后补空间账：此时文件已 close+sync，账是权威的。 */
    uint64_t free_after = 0;
    if (g_fs != nullptr) {
        ravenfs_entity_t::space_info_t sp{};
        if (g_fs->space_info(&sp) == 0) free_after = sp.free_blocks;
    }
    __atomic_store_n(&g_free_after, free_after, __ATOMIC_RELAXED);

    const uint64_t t_end = now_us();
    const uint64_t elapsed = (t_end > g_start_us) ? (t_end - g_start_us) : 0;
    const uint64_t bytes = __atomic_load_n(&g_done_bytes, __ATOMIC_RELAXED);
    const NVMe_Controller::io_counters_t c = nvme_counters();

    if (rc == 0) {
        ring_printf("dump: done name=%s bytes=%luMiB secs=%lu.%03lu "
                    "speed=%lu.%02luMiB/s segs=%lu free=%lu->%luMiB",
                    g_name,
                    (unsigned long)(bytes >> 20),
                    (unsigned long)(elapsed / 1000000ull),
                    (unsigned long)((elapsed / 1000ull) % 1000ull),
                    (unsigned long)((elapsed != 0)
                                        ? ((bytes >> 20) * 1000000ull / elapsed)
                                        : 0ull),
                    (unsigned long)((elapsed != 0)
                                        ? (((bytes >> 20) * 1000000ull / elapsed) % 100ull)
                                        : 0ull),
                    (unsigned long)g_segs,
                    (unsigned long)(g_free_before >> 8),
                    (unsigned long)(free_after >> 8));
    } else {
        ring_printf("dump: %s rc=%d bytes=%luMiB segs=%lu "
                    "（note 未写=不算完成；文件保留）",
                    (__atomic_load_n(&g_stop, __ATOMIC_RELAXED) != 0) ? "stopped" : "failed", rc,
                    (unsigned long)(bytes >> 20), (unsigned long)g_segs);
    }
    ring_printf("dump: nvme submit=%lu processed=%lu irq=%lu "
                "(delta sub=%lu proc=%lu irq=%lu)",
                (unsigned long)c.submit, (unsigned long)c.processed,
                (unsigned long)c.irq,
                (unsigned long)(c.submit - g_nvme_submit_base),
                (unsigned long)(c.processed - g_nvme_processed_base),
                (unsigned long)(c.irq - g_nvme_irq_base));

    __atomic_store_n(&g_rc, rc, __ATOMIC_RELAXED);
    const dump_phase final_phase = (__atomic_load_n(&g_stop, __ATOMIC_RELAXED) != 0)
                                       ? dump_phase::stopped
                                       : ((rc == 0) ? dump_phase::done
                                                    : dump_phase::failed);
    /* 先写 name/rc/free_after，再发布 phase：读侧 acquire 后才读这些字段。 */
    __atomic_store_n(&g_phase, (uint64_t)final_phase, __ATOMIC_RELEASE);
    return nullptr;
}

/// 收尸成功后的统一收尾：释放租约、清 busy、清 tid。
void finish_reap()
{
    if (g_letter != 0) {
        (void)volume_release(g_letter, hold_owner::kshell_dump);
        dump_busy_clear();
    }
    g_tid = 0;
}

} // namespace

const char* dump_phase_name(dump_phase p)
{
    switch (p) {
    case dump_phase::idle:    return "idle";
    case dump_phase::spawned: return "spawned";
    case dump_phase::running: return "running";
    case dump_phase::done:    return "done";
    case dump_phase::failed:  return "failed";
    case dump_phase::stopped: return "stopped";
    }
    return "?";
}

bool dump_active() { return g_tid != 0; }

char dump_letter() { return g_letter; }

void dump_log_reset()
{
    /* 新一轮开始：环必须先就位（幂等）；失败则保持 nullptr，写侧丢弃。 */
    (void)log_ring_ensure();
    __atomic_store_n(&g_log_head, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_log_dropped, 0u, __ATOMIC_RELAXED);
    g_log_read = 0;
}

void dump_stats(dump_stats_view* out)
{
    if (out == nullptr) return;
    *out = dump_stats_view{};
    out->active   = (g_tid != 0);
    out->tid      = g_tid;
    out->phase    = (dump_phase)__atomic_load_n(&g_phase, __ATOMIC_ACQUIRE);
    out->rc       = __atomic_load_n(&g_rc, __ATOMIC_RELAXED);
    out->done_bytes  = __atomic_load_n(&g_done_bytes, __ATOMIC_RELAXED);
    out->total_bytes = __atomic_load_n(&g_total_bytes, __ATOMIC_RELAXED);
    out->segs     = __atomic_load_n(&g_segs, __ATOMIC_RELAXED);
    out->letter   = g_letter;
    out->free_before = __atomic_load_n(&g_free_before, __ATOMIC_RELAXED);
    out->free_after  = __atomic_load_n(&g_free_after, __ATOMIC_RELAXED);

    const uint64_t last = __atomic_load_n(&g_last_us, __ATOMIC_RELAXED);
    const uint64_t now  = now_us();
    out->age_ms = (now > last) ? ((now - last) / 1000ull) : 0;

    /* phase 为 done/failed/stopped 之后 name 才可见（release/acquire 配对）。 */
    if (out->phase == dump_phase::done || out->phase == dump_phase::failed ||
        out->phase == dump_phase::stopped) {
        uint32_t i = 0;
        for (; i + 1 < sizeof(out->name) && g_name[i] != '\0'; ++i)
            out->name[i] = g_name[i];
        out->name[i] = '\0';
    }

    const NVMe_Controller::io_counters_t c = nvme_counters();
    out->nvme_submit    = c.submit;
    out->nvme_processed = c.processed;
    out->nvme_irq       = c.irq;
    out->nvme_submit_base    = g_nvme_submit_base;
    out->nvme_processed_base = g_nvme_processed_base;
    out->nvme_irq_base       = g_nvme_irq_base;
}

uint32_t dump_log_drain(void (*fn)(void* ctx, const char* line), void* ctx,
                        uint32_t* skipped)
{
    if (skipped != nullptr) *skipped = 0;
    if (fn == nullptr) return 0;
    if (g_log_ring == nullptr) return 0;   // 未分配 / 已释放：无内容可交付

    const uint64_t head = __atomic_load_n(&g_log_head, __ATOMIC_ACQUIRE);
    uint64_t from = g_log_read;
    const uint64_t oldest = (head > kLogRingLines) ? (head - kLogRingLines) : 0;
    if (from > head) from = head;          // 环被 reset 过
    if (from < oldest) {
        if (skipped != nullptr)
            *skipped = (uint32_t)(oldest - from);
        from = oldest;
    }
    for (uint64_t i = from; i < head; ++i)
        fn(ctx, g_log_ring + (i % kLogRingLines) * kLogLineBytes);
    g_log_read = head;

    /* 内容已交付，且没有活跃 dump 会再写（tid 已收尸 + 终局 phase）：
     * 释放 64KiB。之后迟到的 ring_printf（如 reaped 行）由 null 判空丢弃。 */
    const uint64_t phase = __atomic_load_n(&g_phase, __ATOMIC_ACQUIRE);
    if (g_tid == 0 && (phase == (uint64_t)dump_phase::done ||
                       phase == (uint64_t)dump_phase::failed ||
                       phase == (uint64_t)dump_phase::stopped)) {
        log_ring_release();
    }
    return (uint32_t)(head - from);
}

bool dump_reap_if_finished()
{
    if (g_tid == 0) return false;

    zombie_observe_results_t zr = ZOMBIE_ALIVE;
    (void)zombie_observe(g_tid, &zr);
    if (zr != ZOMBIE_DEAD && zr != ZOMBIE_TID_NOT_FOUND) return false;

    (void)release_kthread(g_tid);
    ring_printf("dump: tid=%lu reaped (phase=%s)", (unsigned long)g_tid,
                dump_phase_name((dump_phase)__atomic_load_n(&g_phase,
                                                            __ATOMIC_RELAXED)));
    finish_reap();
    return true;
}

bool dump_stop(char* reason, uint32_t cap)
{
    if (reason != nullptr && cap != 0) reason[0] = '\0';
    if (g_tid == 0) return true;

    __atomic_store_n(&g_stop, 1ull, __ATOMIC_RELEASE);
    ring_printf("dump: stop requested tid=%lu", (unsigned long)g_tid);

    const uint64_t deadline = now_us() + kReapBudgetUs;
    for (;;) {
        zombie_observe_results_t zr = ZOMBIE_ALIVE;
        (void)zombie_observe(g_tid, &zr);
        if (zr == ZOMBIE_DEAD || zr == ZOMBIE_TID_NOT_FOUND) break;
        if (now_us() > deadline) {
            fmt(reason, cap, "still running tid=%lu > %lu us (保留现场)",
                (unsigned long)g_tid, (unsigned long)kReapBudgetUs);
            return false;
        }
        kthread_sleep_hres(kReapPollUs);
    }

    (void)release_kthread(g_tid);
    ring_printf("dump: tid=%lu reaped (stop)", (unsigned long)g_tid);
    finish_reap();
    return true;
}

bool dump_start(char letter, dump_start_result* out)
{
    dump_start_result dummy{};
    if (out == nullptr) out = &dummy;
    *out = dump_start_result{};

    /* 上一轮可能已结束但没人收尸：先收，再判活跃。 */
    (void)dump_reap_if_finished();
    if (g_tid != 0) {
        fmt(out->reason, sizeof(out->reason), "dump_active tid=%lu",
            (unsigned long)g_tid);
        return false;
    }

    /* 私有日志环（64KiB）在 hold 之前就位：拿不到内存直接拒绝启动，
     * 比 spawn 之后才发现无日志可看要好收拾。 */
    if (!log_ring_ensure()) {
        fmt(out->reason, sizeof(out->reason), "log_ring_alloc");
        return false;
    }

    volume_slot* vs = nullptr;
    if (!volume_by_letter(letter, &vs) || vs == nullptr) {
        fmt(out->reason, sizeof(out->reason), "volume_gone");
        return false;
    }
    if (!volume_check_alive(vs)) {
        fmt(out->reason, sizeof(out->reason), "dead_volume");
        return false;
    }
    if (vs->fs == nullptr) {
        fmt(out->reason, sizeof(out->reason), "volume_gone (no entity)");
        return false;
    }
    if (vs->hold != hold_owner::none && vs->hold != hold_owner::kshell_dump) {
        fmt(out->reason, sizeof(out->reason), "volume_held owner=%s",
            hold_owner_name(vs->hold));
        return false;
    }
    if (is_log_volume(vs)) {
        fmt(out->reason, sizeof(out->reason),
            "log_volume (uuid=%s) — 转储卷必须与日志卷分开", vs->uuid);
        return false;
    }

    /* ── 空间闸门（在 open 之前）：文件按 4K FS_block 取整 + 元数据余量 ── */
    fullmemdump_measure_t m{};
    fullmemdump_measure(phymem_segments, phymem_segments_count, &m);
    if (m.segs == 0) {
        fmt(out->reason, sizeof(out->reason), "no_ram");
        return false;
    }
    uint64_t need_blocks = (dump_file_bytes(m) + 4095ull) / 4096ull;
    need_blocks += need_blocks / 64ull + 128ull;   // extent 树 + inode 面 + 收尾余量
    out->need_blocks = need_blocks;
    out->segs = m.segs;

    ravenfs_entity_t::space_info_t sp{};
    const int src = vs->fs->space_info(&sp);
    if (src != 0) {
        fmt(out->reason, sizeof(out->reason), "space_io rc=%d", src);
        return false;
    }
    out->free_blocks = sp.free_blocks;
    if (sp.free_blocks < need_blocks) {
        fmt(out->reason, sizeof(out->reason),
            "no_space free=%luMiB need=%luMiB",
            (unsigned long)(sp.free_blocks >> 8),
            (unsigned long)(need_blocks >> 8));
        return false;
    }

    hold_result hr = volume_hold(letter, hold_owner::kshell_dump);
    if (!hr.ok) {
        if (hr.detail[0] != '\0')
            fmt(out->reason, sizeof(out->reason), "%s (%s)", hr.reason, hr.detail);
        else
            fmt(out->reason, sizeof(out->reason), "%s", hr.reason);
        return false;
    }

    /* ── 参数落静态槽位，再 spawn（线程参数只有 8 字节）── */
    g_letter      = letter;
    g_fs          = vs->fs;
    g_ctrl        = vs->ctrl;
    g_done_bytes  = 0;
    g_total_bytes = m.data_bytes;
    g_segs        = m.segs;
    g_free_before = sp.free_blocks;
    g_free_after  = 0;
    __atomic_store_n(&g_stop, 0ull, __ATOMIC_RELAXED);
    g_rc          = 0;
    g_start_us    = now_us();
    g_last_us     = g_start_us;
    g_name[0]     = '\0';
    g_phase       = (uint64_t)dump_phase::spawned;

    const NVMe_Controller::io_counters_t base = nvme_counters();
    g_nvme_submit_base    = base.submit;
    g_nvme_processed_base = base.processed;
    g_nvme_irq_base       = base.irq;

    dump_log_reset();   // 新一轮从干净环开始
    dump_busy_set(letter);

    int spawn_rc = 0;
    kthread_creating_package pkg{};
    pkg.func_raw  = (uint64_t)(uintptr_t)&dump_thread;
    pkg.launch_pid = fast_get_processor_id();
    pkg.name      = "rfs_trimmed_dump";

    const uint64_t tid = creat_kthread(&pkg, &spawn_rc);
    if (tid == INVALID_TID || spawn_rc < 0) {
        dump_busy_clear();
        (void)volume_release(letter, hold_owner::kshell_dump);
        g_letter = 0;
        g_fs = nullptr;
        g_ctrl = nullptr;
        g_phase = (uint64_t)dump_phase::failed;
        fmt(out->reason, sizeof(out->reason), "spawn_failed");
        return false;
    }

    g_tid = tid;
    ring_printf("dump: spawned tid=%lu letter=%c free=%luMiB need=%luMiB segs=%lu",
                (unsigned long)tid, letter,
                (unsigned long)(sp.free_blocks >> 8),
                (unsigned long)(need_blocks >> 8), (unsigned long)m.segs);

    if (out != nullptr) {
        out->ok = true;
        out->tid = tid;
    }
    return true;
}

/* ════════════════════════════════════════════════════════════════
 * TCG boot test 钩子（ymir.mode = TEST_MEMDUMP）
 * 目的：不依赖 kshell 前端 / magic_port，开机直接把整卷转储跑一遍；
 * 目标卷 = boot.cfg 的 panic.dump.target_volume_uuid（与日志卷硬隔离）。
 * ════════════════════════════════════════════════════════════════ */
namespace {

void boot_print(const char* f, ...)
{
    char line[192];
    va_list ap;
    va_start(ap, f);
    const uint64_t packed = klog::vprintkv2(f, ap, line, sizeof(line));
    va_end(ap);
    uint32_t n = (uint32_t)(packed & 0xFFFFFFFFull);
    if (n >= sizeof(line)) n = (uint32_t)sizeof(line) - 1;
    line[n] = '\0';

    klog::printk(klog::level::INFO, "%s", line);
#ifdef KERNEL_MODE
    polling_puts(line, n);
    polling_puts("\r\n", 2);
#endif
}

void boot_serial_line(void*, const char* line)
{
    if (line == nullptr) return;
    uint32_t n = 0;
    while (line[n] != '\0') ++n;
    boot_print("dump| %s", line);
}

} // namespace

void dump_boot_test()
{
    boot_print("memdump_boot: begin (target = panic.dump.target_volume_uuid)");

    uint8_t panic[16];
    if (!rfs_log::panic_target_uuid(panic)) {
        boot_print("memdump_boot: abort: panic.dump.target_volume_uuid absent/invalid");
        return;
    }
    uint8_t log[16];
    if (rfs_log::target_uuid(log) && uuid::equal(panic, log)) {
        boot_print("memdump_boot: abort: target == kshell log volume");
        return;
    }

    char uuid_text[37];
    uuid::format_text(panic, uuid_text);
    boot_print("memdump_boot: mount uuid=%s", uuid_text);

    const mount_result mr = mount_volume_by_uuid(uuid_text, 0);
    if (!mr.ok) {
        boot_print("memdump_boot: mount failed: %s%s%s", mr.reason,
                   mr.detail[0] ? " (" : "", mr.detail[0] ? mr.detail : "");
        return;
    }
    {
        const volume_slot* vs = slot_for_letter(mr.letter);
        boot_print("memdump_boot: mounted letter=%c win=%s label=%s",
                   mr.letter, (vs != nullptr) ? vs->win_name : "?",
                   (vs != nullptr) ? vs->label : "?");
    }

    dump_start_result sr{};
    if (!dump_start(mr.letter, &sr)) {
        boot_print("memdump_boot: dump_start failed: %s", sr.reason);
        (void)umount_letter(mr.letter, false);
        return;
    }
    boot_print("memdump_boot: started tid=%lu free=%luMiB need=%luMiB segs=%u",
               (unsigned long)sr.tid,
               (unsigned long)(sr.free_blocks >> 8),
               (unsigned long)(sr.need_blocks >> 8), (unsigned)sr.segs);

    uint64_t last_stall_report = 0;
    for (;;) {
        uint32_t skipped = 0;
        (void)dump_log_drain(&boot_serial_line, nullptr, &skipped);
        if (skipped != 0)
            boot_print("memdump_boot: log ring overwrote %u lines", (unsigned)skipped);

        dump_stats_view sv{};
        dump_stats(&sv);
        const bool finished = (sv.phase == dump_phase::done ||
                               sv.phase == dump_phase::failed ||
                               sv.phase == dump_phase::stopped);
        if (finished) {
            boot_print("memdump_boot: finished phase=%s rc=%d name=%s "
                       "done=%lu/%luMiB age=%lums",
                       dump_phase_name(sv.phase), sv.rc, sv.name,
                       (unsigned long)(sv.done_bytes >> 20),
                       (unsigned long)(sv.total_bytes >> 20),
                       (unsigned long)sv.age_ms);
            boot_print("memdump_boot: nvme submit=%lu processed=%lu irq=%lu",
                       (unsigned long)sv.nvme_submit,
                       (unsigned long)sv.nvme_processed,
                       (unsigned long)sv.nvme_irq);
            break;
        }

        if (sv.age_ms > 5000) {
            const uint64_t now = now_us();
            if (now - last_stall_report > 5ull * 1000ull * 1000ull) {
                last_stall_report = now;
                boot_print("memdump_boot: STALL age=%lums done=%lu/%luMiB "
                           "nvme sub=%lu proc=%lu irq=%lu (phase=%s)",
                           (unsigned long)sv.age_ms,
                           (unsigned long)(sv.done_bytes >> 20),
                           (unsigned long)(sv.total_bytes >> 20),
                           (unsigned long)sv.nvme_submit,
                           (unsigned long)sv.nvme_processed,
                           (unsigned long)sv.nvme_irq,
                           dump_phase_name(sv.phase));
            }
        } else {
            boot_print("memdump_boot: running %lu/%luMiB age=%lums",
                       (unsigned long)(sv.done_bytes >> 20),
                       (unsigned long)(sv.total_bytes >> 20),
                       (unsigned long)sv.age_ms);
        }
        kthread_sleep_hres(500ULL * 1000ULL);
    }

    /* 收尾：把剩余日志吐到串口，然后收尸（释放租约 + busy）。 */
    uint32_t skipped = 0;
    (void)dump_log_drain(&boot_serial_line, nullptr, &skipped);
    (void)dump_reap_if_finished();

    dump_stats_view sv{};
    dump_stats(&sv);
    boot_print("memdump_boot: reaped=%u free_after=%luMiB phase=%s",
               dump_active() ? 0u : 1u,
               (unsigned long)(sv.free_after >> 8),
               dump_phase_name(sv.phase));

    /* 干净卸载：让卷上的 lifecycle 收据/SB 落盘，下一次挂载不背 abnormal_shutdown。 */
    {
        const umount_result ur = umount_letter(mr.letter, false);
        boot_print("memdump_boot: umount letter=%c %s%s%s", mr.letter,
                   ur.ok ? "ok" : ur.reason,
                   (!ur.ok && ur.detail[0]) ? " (" : "",
                   (!ur.ok && ur.detail[0]) ? ur.detail : "");
    }
    boot_print("##MEMDUMP_TEST_DONE##");
}

} // namespace rfs_trimmed

void memdump_boot_test()
{
    rfs_trimmed::dump_boot_test();
}
