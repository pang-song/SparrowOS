/*
 * userland/0.1/apps/uthreads_avx512/main.cpp
 * —— M-7T：7 线程 AVX-512 矩阵乘法压测（LpVice / Tiger Lake 实机 + SpDB）
 *
 * 目标（设计方 2026-12-10）：
 *   0.1 世代第一个多线程用户程序。主线程（leader，逻辑 t=0）spawn 6 个
 *   worker（t=1..6），然后自己也跑同样的 GEMM 循环 —— 共 7 条执行流。
 *   每条流：
 *     · 自己的用户栈（worker 用 mmap 256 KiB；leader 复用进程初始用户栈，
 *       它本身就是独立映射，不和 worker 共享可写栈）；
 *     · 自己的 A/B/C 矩阵工作区（mmap 匿名 RW，绝不跨线程共享可写数据）；
 *     · 每秒（TSC 1 s 节拍）write(1) 一条进度，共 12 条，再写 "done"
 *       然后 exit(60)（**不用 exit_group**：本轮内核 exit 只退当前线程）。
 *
 * 并发边界：
 *   · 无 join / 无 futex / 无共享可写缓冲；
 *   · 每条日志先格式化进**本线程栈上**的小 buffer 再 write；
 *   · 多线程输出顺序由内核 per-process out_ring 自旋锁串行化，用户态不造锁。
 *
 * AVX-512 例外（显式，见 userland/0.1/CMakeLists.txt 的 ul01_app_avx512）：
 *   0.1 公共 flags 是 -mavx2 -mno-avx512f；
 *   本 target 单独用 -mavx512f -mavx512dq -mavx512vl -mprefer-vector-width=512。
 *   目标机是 LpVice 的 i5-1135G7（Tiger Lake，XCR0=0xE7，原生 AVX-512）。
 *   TCG / 老 KVM 的 XCR0 只有 0x7，执行第一条 zmm 指令会 #UD —— 这是预期，
 *   本程序不在 TCG 上验收（同 ufpu_stress）。
 *
 * 计时：
 *   用 nanosleep(20 ms × 3) 校准 TSC（invariant，用户态 rdtsc 合法），
 *   之后每秒是一段 **TSC 1 s 的连续 GEMM 忙循环** —— 这样 CPU 有持续负载，
 *   而不是睡满 1 秒只算几毫秒。校准失败（TSC 差为 0）时退化为
 *   「固定批量 GEMM + nanosleep(1 s)」，总时长仍以 12 次汇报为准。
 *
 * 日志格式（固定可解析，供宿主/SpDB 抓取）：
 *   [t=<id>] sec=<1..12> checksum=0x<8 hex>\n
 *   [t=<id>] done\n
 *
 * 退出码：
 *   60 = 正常完成（每条流独立 exit）；
 *    2 = 线程工作区 mmap 失败；
 *    3 = spawn 失败（写一行 [t=0] spawn_err idx=.. rc=.. 之后 leader 退出）。
 *   内核 thread_spawn 尚未落地时 spawn 返回 -ENOSYS → 走 3，属预期中间态。
 *
 * 纪律：freestanding、无 libc/STL/printf；只用 runtime 的
 * user_mmap / user_write / user_nanosleep / user_exit + 本世代的
 * user_thread_spawn（runtime/thread_spawn.cpp）。
 */

#include "user_thread.h"

namespace {

using u64 = unsigned long;
using u32 = unsigned int;

/* ── 矩阵规模 ────────────────────────────────────────────────────────
 * 128×128 fp64：每矩阵 128 KiB，每行 1024 B（8 的倍数）⇒ 每个 v8d
 * 内积的 B 行偏移都是 64 B 对齐，zmm 直接对齐读写。
 * 全在各自 mmap 工作区，互不共享。 */
constexpr int N  = 128;
constexpr int N2 = N * N;

using v8d = double __attribute__((vector_size(64), aligned(64)));

/* 非空 .bss：check_elf.sh 拒绝 p_memsz == 0 的 RW PT_LOAD。本程序的
 * 矩阵都在 mmap 工作区，静态可写数据只剩这一小块探针。 */
volatile unsigned long g_bss_probe[2];

/* worker 用户栈：256 KiB（满足建议值；leader 用进程初始栈）。 */
constexpr long kStackBytes = 256L * 1024L;

/* GEMM 工作区：A + B + C 三块，各 N2 个 double。 */
constexpr long kMatrixBytes = (long)N2 * (long)sizeof(double);
constexpr long kWorkspaceBytes = 3L * kMatrixBytes;

/* TSC 校准 / 节拍。 */
constexpr u64 kCalSleepNs = 20ull * 1000ull * 1000ull;  /* 20 ms */
constexpr u64 kNsPerSec   = 1000ull * 1000ull * 1000ull;
constexpr int kSeconds    = 12;
constexpr u64 kFallbackRoundsPerSec = 2000ull;  /* 无 TSC 时每秒的 GEMM 批量 */

/* ── TSC ──────────────────────────────────────────────────────────── */
inline u64 rdtsc()
{
    u32 lo, hi;
    /* lfence 把 rdtsc 之前的访存排空，避免乱序把起点量早。 */
    asm volatile("lfence\n\trdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((u64)hi << 32) | (u64)lo;
}

/* ── 格式化（栈上 buffer，不碰标准库）────────────────────────────── */
char* put_str(char* p, const char* s)
{
    while (*s != '\0')
        *p++ = *s++;
    return p;
}

char* put_u64(char* p, u64 v)
{
    char tmp[24];
    int n = 0;
    if (v == 0)
    {
        *p++ = '0';
        return p;
    }
    while (v != 0)
    {
        tmp[n++] = (char)('0' + (int)(v % 10ull));
        v /= 10ull;
    }
    while (n > 0)
        *p++ = tmp[--n];
    return p;
}

char* put_i64(char* p, long v)
{
    if (v < 0)
    {
        *p++ = '-';
        return put_u64(p, (u64)(-(v + 1)) + 1ull);  /* 避免 LONG_MIN 取负溢出 */
    }
    return put_u64(p, (u64)v);
}

char* put_hex32(char* p, u32 v)
{
    static const char kHex[] = "0123456789abcdef";
    for (int shift = 28; shift >= 0; shift -= 4)
        *p++ = kHex[(v >> shift) & 0xFu];
    return p;
}

/* short write 处理：out_ring 可能只接收一部分，循环补齐；负值直接放弃。 */
void write_all(const char* buf, long len)
{
    long off = 0;
    while (off < len)
    {
        const long n = user_write(1, buf + off, (u64)(len - off));
        if (n <= 0)
            return;
        off += n;
    }
}

/* ── 工作区 ───────────────────────────────────────────────────────── */
struct workspace
{
    double* a;
    double* b;
    double* c;
};

workspace alloc_workspace()
{
    constexpr u64 kAnon = UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS;
    const long base = user_mmap(nullptr, (u64)kWorkspaceBytes,
                                UABI_PROT_READ | UABI_PROT_WRITE,
                                kAnon, -1, 0);
    if (base < 0)
        return workspace{ nullptr, nullptr, nullptr };
    double* p = reinterpret_cast<double*>((u64)base);
    return workspace{ p, p + N2, p + 2 * N2 };
}

void init_matrices(double* a, double* b)
{
    for (int i = 0; i < N2; ++i)
    {
        a[i] = double((i % 17) - 8) * 0.5;
        b[i] = double((i % 13) - 6) * 0.25;
    }
}

/* ── 一次 128³ fp64 GEMM（显式 v8d，-mavx512f 下是 zmm）────────────── */
void matmul(const double* a, const double* b, double* c)
{
    for (int i = 0; i < N; ++i)
    {
        for (int j = 0; j < N; j += 8)
        {
            v8d acc = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
            for (int k = 0; k < N; ++k)
            {
                const double s = a[i * N + k];
                const v8d av = { s, s, s, s, s, s, s, s };
                const v8d bv = *reinterpret_cast<const v8d*>(&b[k * N + j]);
                acc += av * bv;
            }
            *reinterpret_cast<v8d*>(&c[i * N + j]) = acc;
        }
    }
}

/* 每轮折一个 C 元素进校验和；round 选元素，尽力覆盖整张 C。 */
u64 mix_checksum(const double* c, u64 ck, u64 round)
{
    const u32 idx = (u32)((round * 2654435761ull) & (u64)(N2 - 1));
    union
    {
        double d;
        u64 u;
    } cv;
    cv.d = c[idx];
    ck ^= cv.u + 0x9e3779b97f4a7c15ull + (ck << 6) + (ck >> 2);
    return ck;
}

/* ── TSC 校准：20 ms 睡三次，取最大 delta → ticks/s ───────────────── */
u64 calibrate_ticks_per_sec()
{
    u64 best = 0;
    for (int t = 0; t < 3; ++t)
    {
        const u64 t0 = rdtsc();
        const long r = user_nanosleep((u64)kCalSleepNs);
        const u64 t1 = rdtsc();
        if (r != 0)
            continue;
        const u64 d = t1 - t0;
        if (d > best)
            best = d;
    }
    if (best == 0)
        return 0;
    return best * 50ull;  /* 20 ms → 1 s */
}

/* ── 单条执行流的完整压测循环（永不返回）─────────────────────────── */
[[noreturn]] void gemm_stream_main(int tid)
{
    const workspace ws = alloc_workspace();
    if (ws.a == nullptr)
    {
        char line[64];
        char* p = line;
        p = put_str(p, "[t=");
        p = put_u64(p, (u64)tid);
        p = put_str(p, "] workspace mmap failed\n");
        write_all(line, (long)(p - line));
        user_exit(2);
    }

    init_matrices(ws.a, ws.b);

    u64 checksum = 0x9e3779b97f4a7c15ull ^ (u64)(tid * 0x100000001b3ull);

    const u64 ticks_per_sec = calibrate_ticks_per_sec();

    for (int sec = 1; sec <= kSeconds; ++sec)
    {
        u64 round = 0;
        if (ticks_per_sec != 0)
        {
            /* 连续 GEMM 忙到 TSC 满 1 秒：CPU 持续负载，节拍稳定。 */
            const u64 start = rdtsc();
            do
            {
                matmul(ws.a, ws.b, ws.c);
                checksum = mix_checksum(ws.c, checksum, round);
                /* 翻转一个输入元素：保证 matmul 每轮都必须重算，不可被
                 * 编译器按「输入不变」提到循环外。 */
                ws.a[(int)(round & (u64)(N2 - 1))] = -ws.a[(int)(round & (u64)(N2 - 1))];
                ++round;
            } while ((rdtsc() - start) < ticks_per_sec);
        }
        else
        {
            /* TSC 不可用：固定批量 GEMM + nanosleep(1 s) 节拍。 */
            for (round = 0; round < kFallbackRoundsPerSec; ++round)
            {
                matmul(ws.a, ws.b, ws.c);
                checksum = mix_checksum(ws.c, checksum, round);
                ws.a[(int)(round & (u64)(N2 - 1))] = -ws.a[(int)(round & (u64)(N2 - 1))];
            }
            user_nanosleep(kNsPerSec);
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

    /* exit(60) 只退本线程（T1 语义）；最后一个线程退出才让 process zombie。 */
    user_exit(60);
}

}  /* namespace */

/* ── 线程入口 trampoline ────────────────────────────────────────────
 * thread_ctx.rdi 携带逻辑线程号。内核只保证入口 rflags=0x202，不做参数
 * 约定，所以不能让 C++ 直接当入口：这里先把 rsp 对齐到 16（call 之后被调方
 * 看到 rsp % 16 == 8），再把 rdi 原样作为第一个实参 call 进 gemm_stream_main。 */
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

/* ── 进程入口（leader = 逻辑线程 0）──────────────────────────────── */
extern "C" void user_main()
{
    g_bss_probe[0] = 1;  /* 落一页真实可写数据，满足 RW PT_LOAD 非空判据 */

    constexpr u64 kStackAnon = UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS;
    constexpr u64 kStackProt = UABI_PROT_READ | UABI_PROT_WRITE;

    for (int i = 1; i <= 6; ++i)
    {
        const long stk = user_mmap(nullptr, (u64)kStackBytes, kStackProt,
                                   kStackAnon, -1, 0);
        if (stk < 0)
        {
            char line[64];
            char* p = line;
            p = put_str(p, "[t=0] stack mmap failed idx=");
            p = put_u64(p, (u64)i);
            *p++ = '\n';
            write_all(line, (long)(p - line));
            user_exit(3);
        }

        /* 栈顶 16 字节对齐；trampoline 会再 andq 一次，二者一致。 */
        const u64 stack_top = ((u64)stk + (u64)kStackBytes) & ~(u64)0xF;

        /* sparrow_thread_ctx 是平凡聚合体：ctx{} 值初始化把全部 GPR /
         * fs / gs / clear_child_tid / flags / reserved / cpu_mask 清零。 */
        sparrow_thread_ctx ctx{};
        ctx.rip = (u64)&thread_entry_trampoline;
        ctx.rsp = stack_top;
        ctx.rdi = (u64)i;  /* trampoline → thread_body(tid) */

        const long rc = user_thread_spawn(&ctx, 0);
        if (rc <= 0)
        {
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

    /* leader 自己作为第 7 条执行流，跑同样的 12 秒 GEMM。 */
    gemm_stream_main(0);
}
