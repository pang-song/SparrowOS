/* ════════════════════════════════════════════════════════════════════════
 * userland/0.1/apps/umt_aff_getcpu/main.cpp — 线程 CPU 掩码 + 取当前核验收
 *
 * 依据：Docs/SparrowOS_user_call/thread_cpu_mask_getcpu_draft.md §5.2。
 * 预期运行方式（8 核 KVM / --smp 8）：
 *   uexec /tests/umt_aff_getcpu 5000000 --mt_cpu_mask 0x3f
 *
 * 覆盖：
 *   1. user_cpu_id() 基本校验：非 (unsigned)-1、< 64（逻辑核上限），
 *      且主线程在 uexec --mt_cpu_mask 0x3f 指定掩码内（cpu < 6）；
 *   2. 8 个 worker，每个 ctx.cpu_mask = 1ull << k（k=0..7），各自多次读
 *      user_cpu_id()（夹 nanosleep / 忙循环制造抢占与调度点），每次必须 == k；
 *      clear_child_tid + futex join 收尾；
 *   3. cpu_mask=0 worker 可运行（不绑定，但仍返回合法 CPU 号）；
 *   4. 负例：cpu_mask = 1ull << 63 → -EINVAL；未知 flags → -EINVAL；
 *   5. 若 CPUID 同时暴露 RDPID/RDTSCP，直接比对两条指令读到的 TSC_AUX 一致。
 *
 * 输出（stdout）：
 *   MT_AFF_START
 *   MT_AFF_FEAT rdpid=.. rdtscp=.. [both_match=1]
 *   MT_AFF_MAIN cpu=<n> mask=0x3f
 *   MT_AFF_NEG badmask=<rc> badflags=<rc> badflags_arg=<rc>
 *   MT_AFF_WORKER k=<k> cpu=<c> checks=<n>
 *   MT_AFF_ANY cpu=<c> checks=<n>
 *   MT_AFF_ALL_OK                  ← 全过
 *   失败：MT_AFF_FAIL <stage> + exit_group(5)
 * ════════════════════════════════════════════════════════════════════════ */

#include "user_runtime.h"
#include "user_thread.h"
#include "user_cpu.h"
#include "user_futex.h"

namespace {

using u64 = unsigned long;
using u32 = unsigned int;

constexpr u64 kStackBytes = 64ull * 1024ull;
constexpr int kWorkers = 8;
constexpr int kChecks = 8;
constexpr u64 kMainMask = 0x3full;      /* 与脚本 --mt_cpu_mask 0x3f 对齐 */
constexpr u64 kBadMask = 1ull << 63;
constexpr u64 kBadCpuSentinel = 0xFFFFFFFFFFFFFFFFull;

/* 非空 .bss：check_elf.sh 拒绝 memsz==0 的 RW PT_LOAD。 */
volatile unsigned long g_bss[32];

/* ── 极简输出：一 write 一行，不引 libc ─────────────────────────── */
struct Out {
    char b[320];
    unsigned long n;     /* BSS 零初始化；每次使用前 reset() */

    void reset() { n = 0; }
    void ch(char c) { if (n < sizeof(b)) b[n++] = c; }
    void str(const char* s) { while (*s != '\0') ch(*s++); }
    void udec(u64 v)
    {
        char t[24];
        int k = 0;
        if (v == 0) { ch('0'); return; }
        while (v != 0) { t[k++] = (char)('0' + (v % 10)); v /= 10; }
        while (k > 0) ch(t[--k]);
    }
    void sdec(long v)
    {
        if (v < 0) { ch('-'); udec((u64)(-(v + 1)) + 1ull); return; }
        udec((u64)v);
    }
    void hex(u64 v)
    {
        char t[16];
        int k = 0;
        if (v == 0) { ch('0'); return; }
        while (v != 0) { t[k++] = "0123456789abcdef"[v & 0xfull]; v >>= 4; }
        while (k > 0) ch(t[--k]);
    }
    void end() { ch('\n'); (void)user_write(1, b, n); reset(); }
};

Out g_out;

void wline(const char* s)
{
    g_out.reset();
    g_out.str(s);
    g_out.end();
}

[[noreturn]] void app_fail(const char* stage)
{
    g_out.reset();
    g_out.str("MT_AFF_FAIL ");
    g_out.str(stage);
    g_out.end();
    user_exit_group(5);
    for (;;) { }
}

/* ── 共享状态（全部 8 字节对齐；futex 字必须是 alignas(8) u64）──── */
struct worker_slot {
    alignas(8) u64 child_tid;
    u64 spawn_tid;
    u64 checks;
    u64 first_cpu;
    u64 bad_cpu;
};

static worker_slot g_slots[kWorkers];
alignas(8) static u64 g_any_child_tid;
static u64 g_any_spawn_tid;
static u64 g_any_checks;
static u64 g_any_first_cpu;
static u64 g_any_bad;
alignas(8) static u64 g_neg_child_tid_a;
alignas(8) static u64 g_neg_child_tid_b;
alignas(8) static u64 g_neg_child_tid_c;

/* clear_child_tid join：等 *c 变 0；成功 true。 */
bool join_child(volatile u64* c)
{
    for (int tries = 0; tries < 60; ++tries) {     /* 最多 ~6 s */
        u64 v = __atomic_load_n(c, __ATOMIC_ACQUIRE);
        if (v == 0) return true;
        long r = user_futex_wait((u64)c, v, 100000);   /* 100 ms/轮 */
        if (r == 0 || r == -EAGAIN_V) continue;
        if (r == -ETIMEDOUT_V) {
            if (__atomic_load_n(c, __ATOMIC_ACQUIRE) == 0) return true;
            continue;
        }
        return false;
    }
    return false;
}

/* 通用 spawn：独立 64 KiB 用户栈；失败返回负 errno（mmap 失败直接终止）。 */
long spawn_thread(void (*entry)(), u64 cpu_mask, u64* clear_tid,
                  u32 ctx_flags, u64 arg_flags)
{
    long base = user_mmap(nullptr, kStackBytes,
                          UABI_PROT_READ | UABI_PROT_WRITE,
                          UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS, -1, 0);
    if (base < 0) app_fail("mmap");

    sparrow_thread_ctx ctx{};
    ctx.rip             = (u64)entry;
    ctx.rsp             = (u64)base + kStackBytes - 16;   /* 16 字节对齐 */
    ctx.clear_child_tid = clear_tid ? (u64)clear_tid : 0;
    ctx.flags           = ctx_flags;
    ctx.reserved        = 0;
    ctx.cpu_mask        = cpu_mask;

    long tid = user_thread_spawn(&ctx, arg_flags);
    if (tid <= 0) {
        (void)user_munmap((void*)base, kStackBytes);
        return tid;
    }
    return tid;
}

/* ── pinned worker ──────────────────────────────────────────────── */
void worker_body(u64 k)
{
    worker_slot* s = &g_slots[k];
    u64 checks = 0;
    u64 first = 0;
    u64 bad = kBadCpuSentinel;

    for (int i = 0; i < kChecks; ++i) {
        const unsigned c = user_cpu_id();
        if (i == 0) first = (u64)c;
        if (c != (unsigned)k) {
            bad = (u64)c;
            break;
        }
        ++checks;
        if ((i & 1) == 0) {
            /* 忙循环制造抢占点（时钟 tick 可把我换下再换回，仍必须同核）。 */
            for (u64 spin = 0; spin < 40000ull; ++spin)
                asm volatile("" ::: "memory");
        } else {
            /* 睡眠后由调度器重新唤醒：pin 约束必须保持。 */
            (void)user_nanosleep(1000000ull);   /* 1 ms */
        }
    }

    s->checks = checks;
    s->first_cpu = first;
    s->bad_cpu = bad;
    user_exit(0);
}

void w0_entry() { worker_body(0); }
void w1_entry() { worker_body(1); }
void w2_entry() { worker_body(2); }
void w3_entry() { worker_body(3); }
void w4_entry() { worker_body(4); }
void w5_entry() { worker_body(5); }
void w6_entry() { worker_body(6); }
void w7_entry() { worker_body(7); }

void (*const kWorkerEntries[kWorkers])() = {
    w0_entry, w1_entry, w2_entry, w3_entry,
    w4_entry, w5_entry, w6_entry, w7_entry,
};

/* ── mask=0 worker（不绑定）────────────────────────────────────── */
void any_worker_entry()
{
    u64 checks = 0;
    u64 first = 0;
    u64 bad = 0;
    for (int i = 0; i < 6; ++i) {
        const unsigned c = user_cpu_id();
        if (i == 0) first = (u64)c;
        if (c == (unsigned)-1 || c >= 64) {
            bad = 1;
            break;
        }
        ++checks;
        (void)user_nanosleep(1000000ull);
    }
    g_any_checks = checks;
    g_any_first_cpu = first;
    g_any_bad = bad;
    user_exit(0);
}

/* ── 用户态 CPUID（只用于报告能力 / 两路径比对，不参与 user_cpu_id）── */
void cpuid_raw(u32 leaf, u32 sub, u32* a, u32* b, u32* c, u32* d)
{
    u32 eax = leaf, ebx = 0, ecx = sub, edx = 0;
    asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    *a = eax; *b = ebx; *c = ecx; *d = edx;
}

static inline u32 raw_tsc_aux_rdtscp()
{
    u32 lo, hi, aux;
    asm volatile("rdtscp" : "=a"(lo), "=d"(hi), "=c"(aux) :: "memory");
    (void)lo; (void)hi;
    return aux;
}

static inline u32 raw_tsc_aux_rdpid()
{
    u64 v = 0;
    asm volatile("rdpid %0" : "=r"(v));
    return (u32)v;
}

}  // namespace

int main(int, char**)
{
    g_bss[0] = 1;
    wline("MT_AFF_START");

    /* ── 1. CPUID 能力探测（仅报告）────────────────────────────── */
    u32 a, b, c, d;
    cpuid_raw(0, 0, &a, &b, &c, &d);
    const u32 max_basic = a;
    bool has_rdpid = false;
    if (max_basic >= 7) {
        cpuid_raw(7, 0, &a, &b, &c, &d);
        has_rdpid = (c & (1u << 22)) != 0;
    }
    cpuid_raw(0x80000000u, 0, &a, &b, &c, &d);
    const u32 max_ext = a;
    bool has_rdtscp = false;
    if (max_ext >= 0x80000001u) {
        cpuid_raw(0x80000001u, 0, &a, &b, &c, &d);
        has_rdtscp = (d & (1u << 27)) != 0;
    }

    {
        g_out.reset();
        g_out.str("MT_AFF_FEAT rdpid=");
        g_out.udec(has_rdpid ? 1u : 0u);
        g_out.str(" rdtscp=");
        g_out.udec(has_rdtscp ? 1u : 0u);
        g_out.end();
    }

    /* ── 2. user_cpu_id 基本校验 + 主线程掩码归属 ────────────────── */
    const unsigned main_cpu = user_cpu_id();
    if (main_cpu == (unsigned)-1) app_fail("cpu_id_unsupported");
    if (main_cpu >= 64)           app_fail("cpu_id_range");
    if ((kMainMask & (1ull << main_cpu)) == 0) app_fail("main_not_in_mask");
    {
        g_out.reset();
        g_out.str("MT_AFF_MAIN cpu=");
        g_out.udec((u64)main_cpu);
        g_out.str(" mask=");
        g_out.hex(kMainMask);
        g_out.end();
    }

    /* 可选：两条指令路径一致性（都在时直接比对 TSC_AUX 值）。 */
    if (has_rdpid && has_rdtscp) {
        const u32 p = raw_tsc_aux_rdpid();
        const u32 t = raw_tsc_aux_rdtscp();
        if (p != t) app_fail("rdpid_rdtscp_mismatch");
        wline("MT_AFF_FEAT_BOTH_MATCH");
    }

    /* ── 3. 负例：高位掩码 / 未知 flags → -EINVAL ────────────────── */
    const long badmask_rc =
        spawn_thread(w0_entry, kBadMask, &g_neg_child_tid_a, 0, 0);
    if (badmask_rc != -EINVAL_V) app_fail("bad_mask_rc");

    const long badflags_rc =
        spawn_thread(w0_entry, 0, &g_neg_child_tid_b, 0x4u, 0);
    if (badflags_rc != -EINVAL_V) app_fail("bad_ctx_flags_rc");

    const long badflags_arg_rc =
        spawn_thread(w0_entry, 0, &g_neg_child_tid_c, 0, 0x4ull);
    if (badflags_arg_rc != -EINVAL_V) app_fail("bad_arg_flags_rc");

    {
        g_out.reset();
        g_out.str("MT_AFF_NEG badmask=");
        g_out.sdec(badmask_rc);
        g_out.str(" badflags=");
        g_out.sdec(badflags_rc);
        g_out.str(" badflags_arg=");
        g_out.sdec(badflags_arg_rc);
        g_out.end();
    }

    /* ── 4. 8 个 pin worker + 1 个 mask=0 worker ─────────────────── */
    for (int k = 0; k < kWorkers; ++k) {
        g_slots[k].child_tid = 1;
        g_slots[k].checks = 0;
        g_slots[k].first_cpu = 0;
        g_slots[k].bad_cpu = kBadCpuSentinel;
        long tid = spawn_thread(kWorkerEntries[k], 1ull << k,
                                &g_slots[k].child_tid, 0,
                                SPARROW_SPAWN_IMMEDIATE);
        if (tid <= 0) app_fail("worker_spawn");
        g_slots[k].spawn_tid = (u64)tid;
    }

    g_any_child_tid = 1;
    g_any_checks = 0;
    g_any_first_cpu = 0;
    g_any_bad = 0;
    long any_tid = spawn_thread(any_worker_entry, 0, &g_any_child_tid, 0,
                                SPARROW_SPAWN_IMMEDIATE);
    if (any_tid <= 0) app_fail("any_spawn");
    g_any_spawn_tid = (u64)any_tid;

    for (int k = 0; k < kWorkers; ++k) {
        if (!join_child(&g_slots[k].child_tid)) app_fail("worker_join");
    }
    if (!join_child(&g_any_child_tid)) app_fail("any_join");

    /* ── 5. 校验 worker 观测 ─────────────────────────────────────── */
    for (int k = 0; k < kWorkers; ++k) {
        {
            g_out.reset();
            g_out.str("MT_AFF_WORKER k=");
            g_out.udec((u64)k);
            g_out.str(" cpu=");
            g_out.udec(g_slots[k].first_cpu);
            g_out.str(" checks=");
            g_out.udec(g_slots[k].checks);
            g_out.end();
        }
        if (g_slots[k].bad_cpu != kBadCpuSentinel) app_fail("worker_pin");
        if (g_slots[k].checks != (u64)kChecks) app_fail("worker_checks");
        if (g_slots[k].first_cpu != (u64)k) app_fail("worker_first_cpu");
    }

    if (g_any_bad != 0) app_fail("any_cpu_id");
    if (g_any_checks != 6) app_fail("any_checks");
    {
        g_out.reset();
        g_out.str("MT_AFF_ANY cpu=");
        g_out.udec(g_any_first_cpu);
        g_out.str(" checks=");
        g_out.udec(g_any_checks);
        g_out.end();
    }

    wline("MT_AFF_ALL_OK");
    user_exit_group(0);
}
