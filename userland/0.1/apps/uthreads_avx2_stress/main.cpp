/*
 * userland/0.1/apps/uthreads_avx2_stress/main.cpp
 * —— M3：8 条执行流 AVX2 GEMM + mmap/munmap churn 30s 烤机
 *
 * 结构照 uthreads_avx512 模板，但：
 *   · 8 条流（leader t=0 + 7 worker），不是 7；
 *   · AVX2（v4d = 32 B），-mavx2 -mno-avx512f；
 *   · 每条流每轮 matmul 后 munmap A/B/C 再 mmap 新块，压
 *     mem_access_proxy_t 的页表 RBTree；
 *   · 跑满 30 s TSC（校准失败退化为 nanosleep(20ms) 批量，总时长仍约 30 s）；
 *   · 每轮用标量点积核对一个 C 元素，不一致 exit(0x7FFFFF)。
 *
 * 无 libc/STL；只用 user_runtime.h / user_thread.h。
 */

#include "user_thread.h"

namespace {

using u64 = unsigned long;
using u32 = unsigned int;

constexpr int N  = 128;
constexpr int N2 = N * N;

using v4d = double __attribute__((vector_size(32), aligned(32)));

volatile unsigned long g_bss_probe[2];
volatile double g_sink;

constexpr long kStackBytes = 256L * 1024L;
constexpr long kMatrixBytes = (long)N2 * (long)sizeof(double);
constexpr long kWorkspaceBytes = 3L * kMatrixBytes;

constexpr u64 kCalSleepNs = 50ull * 1000ull * 1000ull;  /* 50 ms × 5，取最小值 */
constexpr u64 kNsPerSec   = 1000ull * 1000ull * 1000ull;
constexpr int kSeconds    = 30;
constexpr u64 kFallbackTickNs = 20ull * 1000ull * 1000ull;  // 20 ms

/* ── TSC ──────────────────────────────────────────────────────────── */
inline u64 rdtsc()
{
    u32 lo, hi;
    asm volatile("lfence\n\trdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((u64)hi << 32) | (u64)lo;
}

/* ── 栈上格式化 ───────────────────────────────────────────────────── */
char* put_str(char* p, const char* s)
{
    while (*s != '\0') *p++ = *s++;
    return p;
}
char* put_u64(char* p, u64 v)
{
    char tmp[24];
    int n = 0;
    if (v == 0) { *p++ = '0'; return p; }
    while (v != 0) { tmp[n++] = (char)('0' + (int)(v % 10ull)); v /= 10ull; }
    while (n > 0) *p++ = tmp[--n];
    return p;
}
char* put_i64(char* p, long v)
{
    if (v < 0) { *p++ = '-'; return put_u64(p, (u64)(-(v + 1)) + 1ull); }
    return put_u64(p, (u64)v);
}
char* put_hex32(char* p, u32 v)
{
    static const char kHex[] = "0123456789abcdef";
    for (int shift = 28; shift >= 0; shift -= 4) *p++ = kHex[(v >> shift) & 0xFu];
    return p;
}
void write_all(const char* buf, long len)
{
    long off = 0;
    while (off < len) {
        const long n = user_write(1, buf + off, (u64)(len - off));
        if (n <= 0) return;
        off += n;
    }
}

/* ── 工作区（每轮新建，随后 munmap）──────────────���───────────────── */
struct workspace { double* a; double* b; double* c; long base; };

workspace map_workspace()
{
    constexpr u64 kAnon = UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS;
    const long base = user_mmap(nullptr, (u64)kWorkspaceBytes,
                                UABI_PROT_READ | UABI_PROT_WRITE,
                                kAnon, -1, 0);
    if (base < 0) return workspace{ nullptr, nullptr, nullptr, -1 };
    double* p = reinterpret_cast<double*>((u64)base);
    return workspace{ p, p + N2, p + 2 * N2, base };
}

void unmap_workspace(const workspace& ws)
{
    if (ws.base >= 0) (void)user_munmap(reinterpret_cast<void*>((u64)ws.base),
                                        (u64)kWorkspaceBytes);
}

void init_matrices(double* a, double* b)
{
    for (int i = 0; i < N2; ++i) {
        a[i] = double((i % 17) - 8) * 0.5;
        b[i] = double((i % 13) - 6) * 0.25;
    }
}

/* ── 128³ fp64 GEMM（v4d）─────────────────────────────────────────── */
void matmul(const double* a, const double* b, double* c)
{
    for (int i = 0; i < N; ++i) {
        for (int j = 0; j < N; j += 4) {
            v4d acc = { 0.0, 0.0, 0.0, 0.0 };
            for (int k = 0; k < N; ++k) {
                const double s = a[i * N + k];
                const v4d av = { s, s, s, s };
                const v4d bv = *reinterpret_cast<const v4d*>(&b[k * N + j]);
                acc += av * bv;
            }
            *reinterpret_cast<v4d*>(&c[i * N + j]) = acc;
        }
    }
}

/* 用标量点积核对一个元素（固定输入 → 结果可复算）。 */
bool verify_element(const double* a, const double* b, const double* c, int idx)
{
    const int row = idx / N;
    const int col = idx % N;
    double ref = 0.0;
    for (int k = 0; k < N; ++k) ref += a[row * N + k] * b[k * N + col];
    double diff = c[idx] - ref;
    if (diff < 0.0) diff = -diff;
    return diff < 1e-6;
}

u64 mix_checksum(const double* c, u64 ck, u64 round)
{
    const u32 idx = (u32)((round * 2654435761ull) & (u64)(N2 - 1));
    union { double d; u64 u; } cv;
    cv.d = c[idx];
    g_sink = cv.d;
    ck ^= cv.u + 0x9e3779b97f4a7c15ull + (ck << 6) + (ck >> 2);
    return ck;
}

u64 calibrate_ticks_per_sec()
{
    // nanosleep 只会「睡过头」：取 5 次 delta 的最小值，避免 8 线程争用下
    // 把 ticks/s 估大（估大会让 30s 实际跑成 40s+）。
    u64 best = 0;
    for (int t = 0; t < 5; ++t) {
        const u64 t0 = rdtsc();
        const long r = user_nanosleep((u64)kCalSleepNs);
        const u64 t1 = rdtsc();
        if (r != 0) continue;
        const u64 d = t1 - t0;
        if (d != 0 && (best == 0 || d < best)) best = d;
    }
    return best == 0 ? 0 : best * 20ull;  // 50 ms -> 1 s
}

/* 一轮 churn：mmap -> init -> matmul -> verify -> munmap。 */
bool churn_round(u64 round, u64* checksum)
{
    workspace ws = map_workspace();
    if (ws.a == nullptr) return false;
    init_matrices(ws.a, ws.b);
    matmul(ws.a, ws.b, ws.c);
    if (!verify_element(ws.a, ws.b, ws.c,
                        (int)((round * 1315423911ull) & (u64)(N2 - 1)))) {
        unmap_workspace(ws);
        user_exit(0x7FFFFF);
    }
    *checksum = mix_checksum(ws.c, *checksum, round);
    unmap_workspace(ws);
    return true;
}

[[noreturn]] void gemm_stream_main(int tid)
{
    u64 checksum = 0x9e3779b97f4a7c15ull ^ (u64)(tid * 0x100000001b3ull);
    const u64 ticks_per_sec = calibrate_ticks_per_sec();

    for (int sec = 1; sec <= kSeconds; ++sec) {
        u64 round = 0;
        if (ticks_per_sec != 0) {
            const u64 start = rdtsc();
            do {
                if (!churn_round(round, &checksum)) user_exit(2);
                ++round;
            } while ((rdtsc() - start) < ticks_per_sec);
        } else {
            for (int it = 0; it < 50; ++it) {  // 50 × 20ms = 1 s
                if (!churn_round(round, &checksum)) user_exit(2);
                ++round;
                user_nanosleep(kFallbackTickNs);
            }
        }
        char line[80];
        char* p = line;
        p = put_str(p, "[t=");
        p = put_u64(p, (u64)tid);
        p = put_str(p, "] sec=");
        p = put_u64(p, (u64)sec);
        p = put_str(p, " checksum=0x");
        p = put_hex32(p, (u32)checksum);
        *p++ = '\n';
        write_all(line, (long)(p - line));
    }

    char done[48];
    char* p = done;
    p = put_str(p, "[t=");
    p = put_u64(p, (u64)tid);
    p = put_str(p, "] done\n");
    write_all(done, (long)(p - done));
    user_exit(60);
}

}  /* namespace */

extern "C" void thread_entry_trampoline();
extern "C" [[noreturn]] void thread_body(u64 tid);

asm(
    ".section .text.thread_entry,\"ax\",@progbits\n"
    ".globl thread_entry_trampoline\n"
    ".type  thread_entry_trampoline,@function\n"
    "thread_entry_trampoline:\n"
    "    andq $-16, %rsp\n"
    "    call thread_body\n"
    "    ud2\n"
    ".size thread_entry_trampoline, . - thread_entry_trampoline\n"
    ".text\n");

extern "C" [[noreturn]] void thread_body(u64 tid)
{
    gemm_stream_main((int)tid);
}

extern "C" void user_main()
{
    g_bss_probe[0] = 1;

    constexpr u64 kStackAnon = UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS;
    constexpr u64 kStackProt = UABI_PROT_READ | UABI_PROT_WRITE;

    for (int i = 1; i <= 7; ++i) {
        const long stk = user_mmap(nullptr, (u64)kStackBytes, kStackProt,
                                   kStackAnon, -1, 0);
        if (stk < 0) {
            char line[64];
            char* p = line;
            p = put_str(p, "[t=0] stack mmap failed idx=");
            p = put_u64(p, (u64)i);
            *p++ = '\n';
            write_all(line, (long)(p - line));
            user_exit(3);
        }

        const u64 stack_top = ((u64)stk + (u64)kStackBytes) & ~(u64)0xF;

        sparrow_thread_ctx ctx{};
        ctx.rip = (u64)&thread_entry_trampoline;
        ctx.rsp = stack_top;
        ctx.rdi = (u64)i;

        const long rc = user_thread_spawn(&ctx, 0);
        if (rc <= 0) {
            char line[80];
            char* p = line;
            p = put_str(p, "[t=0] spawn_err idx=");
            p = put_u64(p, (u64)i);
            p = put_str(p, " rc=");
            p = put_i64(p, (long)rc);
            *p++ = '\n';
            write_all(line, (long)(p - line));
            user_exit(3);
        }
    }

    gemm_stream_main(0);
}
