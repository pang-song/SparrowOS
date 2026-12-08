/*
 * userland/0.1/apps/ufpu_stress/ufpu_stress.cpp
 * —— LpVice 专用 AVX-512 FPU 烤机（0.1.0 附加验收，不在 TCG/KVM 跑）
 *
 * 目的：
 *   1. 用 BSS 里的 fp64 矩阵做连续 10 秒矩阵乘法，压 AVX-512 吞吐；
 *   2. 这 10 秒里任务会被 20ms 时钟片反复打断，每次换人都要走
 *      XSAVES/XRSTOR 保存恢复完整 ZMM/opmask 状态 —— 压切换路径；
 *   3. 自己用 TSC 校准时间（不依赖内核暴露 tsc_hz），到点退出；
 *   4. 退出码 = 完成的矩阵乘法轮次。
 *
 * 为什么 LpVice 专用：
 *   - 编译用 -mavx512f -mavx512dq，TCG(-cpu max) 与 KVM(host 透传) 的
 *     XCR0 只有 0x7，执行第一条 zmm 指令就 #UD；只在 P3（0xE7）上跑。
 *   - 0.1 世代的公共 flags 仍是 AVX2；本 target 单独加 AVX-512。
 *
 * 时间校准：
 *   TSC 在项目设备矩阵上是 invariant（KVM 也强制 +invtsc）。用户态
 *   直接 rdtsc 合法（CR4.TSD=0）。启动时 nanosleep(20ms) 三次取最大
 *   delta，换算 ticks/s；再跑 10s。nanosleep 本身也顺带压一次切换。
 *
 * 退出码：
 *   >=1  ：完成的 matmul 轮次（>INT_MAX 时钳到 INT_MAX）
 *   0    ：校准失败（TSC 差为 0）
 *   0x7FFFFF ：结果矩阵与启动时的参考值不一致（状态被踩）
 *
 * 纪律：freestanding、无 libc/STL/printf；只用 runtime 的 user_exit /
 * user_nanosleep。不写任何输出，结果只看退出码。
 */

#include "user_runtime.h"

namespace {

/* ── 矩阵规模 ────────────────────────────────────────────────────────
 * 256×256 fp64 = 512 KiB/矩阵；A/B/C 共 1.5 MiB 全在 .bss。
 * N*8 = 2048 是 64 的倍数 ⇒ 每行 64B 对齐，v8d 直接对齐读写。 */
constexpr int N = 256;
constexpr int N2 = N * N;

using v8d = double __attribute__((vector_size(64), aligned(64)));

/* 非空 .bss：严格 ELF ABI 自检拒绝 p_memsz == 0 的 RW PT_LOAD。 */
volatile unsigned long g_bss_probe[2];

/* 三个矩阵：BSS 零初始化，user_main 里再填确定值。 */
alignas(64) double g_A[N2];
alignas(64) double g_B[N2];
alignas(64) double g_C[N2];

/* 参考结果（启动时算一次），用来在烤机结束后核对状态有没有被踩。 */
alignas(64) double g_ref[N2];

/* 防止编译器把 matmul 当死代码删掉。 */
volatile double g_sink;

/* ── TSC ───────────────────────────────────────────────────────────── */
inline uint64_t rdtsc()
{
    uint32_t lo, hi;
    /* lfence 把 rdtsc 之前的访存都排空，避免乱序把起点量早。 */
    asm volatile("lfence\n\trdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

/* ── 初始化：确定值，避免用随机数（无 libc）──────────────────────── */
void init_matrices()
{
    for (int i = 0; i < N2; ++i) {
        g_A[i] = double((i % 17) - 8) * 0.5;
        g_B[i] = double((i % 13) - 6) * 0.25;
    }
}

/* ── 一次 256×256×256 的 fp64 matmul（显式 v8d，-O3 下是 zmm）───── */
void matmul(const double* A, const double* B, double* C)
{
    for (int i = 0; i < N; ++i) {
        for (int j = 0; j < N; j += 8) {
            v8d acc = {0, 0, 0, 0, 0, 0, 0, 0};
            for (int k = 0; k < N; ++k) {
                const double a = A[i * N + k];
                const v8d av = {a, a, a, a, a, a, a, a};
                const v8d bv = *reinterpret_cast<const v8d*>(&B[k * N + j]);
                acc += av * bv;
            }
            *reinterpret_cast<v8d*>(&C[i * N + j]) = acc;
        }
    }
}

/* ── 用 TSC 校准 ticks/s：20ms 睡三次，取最大 delta ───────────────── */
uint64_t calibrate_ticks_per_sec()
{
    constexpr unsigned long kSleepNs = 20UL * 1000UL * 1000UL;  /* 20ms */
    uint64_t best = 0;
    for (int t = 0; t < 3; ++t) {
        const uint64_t t0 = rdtsc();
        const long r = user_nanosleep(kSleepNs);
        const uint64_t t1 = rdtsc();
        if (r != 0) continue;
        const uint64_t d = t1 - t0;
        if (d > best) best = d;
    }
    if (best == 0) return 0;
    return best * 50ull;   /* 20ms delta → 1s */
}

/* ── 结果核对：逐元素比较 C 与 ref（允许 1e-9 相对误差）──────────── */
bool matrix_matches()
{
    for (int i = 0; i < N2; ++i) {
        const double a = g_ref[i];
        const double b = g_C[i];
        const double diff = (a > b) ? (a - b) : (b - a);
        const double scale = (a > 0 ? a : -a) + 1.0;
        if (diff > 1e-9 * scale) return false;
    }
    return true;
}

}  /* namespace */

extern "C" void user_main()
{
    g_bss_probe[0] = 1;

    init_matrices();

    /* 先算一遍参考结果；这次不计时。 */
    matmul(g_A, g_B, g_ref);
    g_sink = g_ref[0];

    const uint64_t ticks_per_sec = calibrate_ticks_per_sec();
    if (ticks_per_sec == 0) user_exit(0);

    /* 10 秒目标：TSC 差值。TSC invariant，不受 AVX-512 降频影响。 */
    const uint64_t target = ticks_per_sec * 10ull;
    const uint64_t start = rdtsc();

    uint64_t rounds = 0;
    do {
        matmul(g_A, g_B, g_C);
        /* 读一个元素进 volatile，强制 C 真正落地，不被编译器删。 */
        g_sink = g_C[(rounds * 37u) & (N2 - 1)];
        ++rounds;
    } while ((rdtsc() - start) < target);

    /* 状态核对：如果换人保存/恢复把 zmm/内存踩了，这里会不一样。 */
    if (!matrix_matches()) user_exit(0x7FFFFF);

    /* 退出码 = 轮次；实际 10s 不可能到 INT_MAX。 */
    user_exit(rounds > 0x7FFFFFFFull ? 0x7FFFFFFF : (int)rounds);
}
