/*
 * dram_probe.c —— DRAM row buffer / 地址映射测量探针（阶段 1，Linux 用户态）
 *
 * 目的
 * ----
 * 行锤（row hammer）能否在本机落地，取决于一个前置问题：
 *   **我们能不能观察到 DRAM 的 row buffer 行为（row hit / row conflict）。**
 * 观察不到，后面反推 PA→{子通道, bank, row} 映射、乃至构造 aggressor 对，
 * 全部无从谈起。本探针不做任何 hammer，只做时延测量，属"无害实验"。
 *
 * 测量原理
 * --------
 * 1) 取一块 2 MB 大页（物理连续，THP）。
 * 2) 冷读基准：clflush 后读一个字节，得到"普通 DRAM 读"的时延基线。
 * 3) 对偶测量：clflush a、clflush b → 先读 a（把 a 所在 bank 的 row 打开）
 *    → 再读 b 并计时。此时 b 的时延取决于 a/b 的关系：
 *
 *      b 与 a 同 bank 同 row  → row hit      → 最快
 *      b 与 a 不同 bank       → 正常 miss    → 中等
 *      b 与 a 同 bank 不同 row → row conflict → 最慢（多付一次 tRP）
 *
 * 4) 扫 b 相对 a 的偏移，看时延曲线的周期性 → 直接读出 bank/row 位的落点。
 *
 * 理想模型的预测（可证伪）
 * ------------------------
 * 本机 DDR5-5600 1Rx8 16 GB x2，每子通道 4 颗 x8 16 Gb：
 *   每子通道逻辑 row = 4 KB（1024 列 x 4 B）
 *   每子通道 32 banks（8 bank group x 4 bank）
 * 于是在"无 hash、子通道交织粒度 >= 4 KB"的假设下，连续物理地址里：
 *   bit[11:2]  = 列
 *   bit[16:12] = bank group + bank
 *   bit[32:17] = row
 * 2 MB 恰好 = 32 bank x 32 row，所以：
 *   **offset 为 128 KB 整数倍 → 同 bank、不同 row → 冲突（尖峰）**
 *   **其他 offset → 不同 bank → 平坦**
 * 若实测周期不是 128 KB（比如 64 KB / 256 KB / 无周期），说明真实映射
 * 与理想模型不同 —— 那正是我们要挖的信息，也是本探针的价值所在。
 *
 * 构建与运行见同目录 README.md
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <immintrin.h>
#include <pthread.h>
#include <sys/mman.h>

/* ── 常量 ─────────────────────────────────────────────────────────── */

#define PAGE_SZ    (4096ULL)
#define HUGE_SZ    (2ULL * 1024 * 1024)
#define REGION_SZ  (8ULL * 1024 * 1024)   /* 4 个大页，够 2 MB 扫描 + 余量 */
#define MAX_REPS   (1000000)

/* ── 全局 ─────────────────────────────────────────────────────────── */

static uint64_t g_tsc_hz        = 0;    /* 校准得到的 TSC 频率 */
static int      g_pagemap_fd    = -1;   /* /proc/self/pagemap，拿 PFN 用 */
static volatile uint8_t *g_base = NULL; /* 2 MB 对齐的采样区起点 */
static uint64_t g_phys_base     = 0;    /* g_base 的物理地址，未取到时为 0 */
static int      g_csv           = 0;
static int      g_sec           = 2;
static int      g_threads       = 6;
static int      g_stride        = 0;

/* ── 计时原语 ─────────────────────────────────────────────────────── */

static inline uint64_t tsc_begin(void)
{
    uint32_t lo, hi;
    /* lfence：保证此前的 load（比如 prime）已经完成，rdtsc 才能读到干净时刻 */
    __asm__ __volatile__("lfence\n\trdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

static inline uint64_t tsc_end(void)
{
    uint32_t lo, hi;
    /* rdtscp 等待此前指令执行完；再补一条 lfence 防止后续指令前移 */
    __asm__ __volatile__("rdtscp\n\tlfence" : "=a"(lo), "=d"(hi) :: "rcx", "memory");
    return ((uint64_t)hi << 32) | lo;
}

/* 读一个字节，并保证读操作已经完成（lfence 挡住乱序与推测） */
static inline void load_u8(volatile uint8_t *p)
{
    __asm__ __volatile__("movb (%0), %%al\n\tlfence" :: "r"(p) : "rax", "memory");
}

/* ── 小工具 ───────────────────────────────────────────────────────── */

static void die(const char *msg)
{
    fprintf(stderr, "dram_probe: %s\n", msg);
    exit(1);
}

static void warn(const char *msg)
{
    fprintf(stderr, "dram_probe: [warn] %s\n", msg);
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static double cycles_to_ns(uint64_t cyc)
{
    if (!g_tsc_hz) return 0.0;
    return (double)cyc * 1e9 / (double)g_tsc_hz;
}

/* 读 /proc/self/pagemap 取物理页号；需要 CAP_SYS_ADMIN，否则返回 -1 */
static int pfn_of(const void *va, uint64_t *out_pfn)
{
    uint64_t entry = 0;
    off_t    off   = (off_t)(((uintptr_t)va / PAGE_SZ) * sizeof(entry));

    if (g_pagemap_fd < 0) return -1;
    if (pread(g_pagemap_fd, &entry, sizeof(entry), off) != (ssize_t)sizeof(entry))
        return -1;
    if (!(entry & (1ULL << 63)))  /* present */
        return -1;

    uint64_t pfn = entry & ((1ULL << 55) - 1);
    /* 无 CAP_SYS_ADMIN 时内核把 PFN 字段清零，但仍置 present 位；
     * 物理页 0 永远不会映射到用户空间，因此 pfn==0 等价于"取不到" */
    if (pfn == 0)
        return -1;

    *out_pfn = pfn;
    return 0;
}

/* 解析 "0-11" / "0,2,4-7" 里的第一个 CPU 号 */
static int first_cpu_of(const char *path)
{
    FILE *f = fopen(path, "r");
    int   n = -1;
    if (!f) return -1;
    if (fscanf(f, "%d", &n) != 1) n = -1;
    fclose(f);
    return n;
}

static int pin_to_cpu(int cpu)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return sched_setaffinity(0, sizeof(set), &set);
}

static uint64_t calibrate_tsc(void)
{
    struct timespec a, b, req = { 0, 50 * 1000 * 1000 };
    uint64_t t0, t1;

    clock_gettime(CLOCK_MONOTONIC, &a);
    t0 = tsc_begin();
    while (nanosleep(&req, &req) == -1 && errno == EINTR) { }
    t1 = tsc_end();
    clock_gettime(CLOCK_MONOTONIC, &b);

    double dt = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) * 1e-9;
    if (dt <= 0) return 0;
    return (uint64_t)((double)(t1 - t0) / dt);
}

/* ── 内存准备 ─────────────────────────────────────────────────────── */

/* 分配 REGION_SZ，2 MB 对齐，MADV_HUGEPAGE，并逐页 touch 触发大页 */
static void setup_region(void)
{
    size_t raw = REGION_SZ + HUGE_SZ;
    void  *p   = mmap(NULL, raw, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) die("mmap 失败");

    uintptr_t aligned = ((uintptr_t)p + HUGE_SZ - 1) & ~(uintptr_t)(HUGE_SZ - 1);
    g_base = (volatile uint8_t *)aligned;

    if (madvise((void *)g_base, REGION_SZ, MADV_HUGEPAGE) != 0)
        warn("madvise(MADV_HUGEPAGE) 失败，可能退化为 4 KB 页");

    /* 逐页写一遍：既触发大页，又让页不被 CoW 共享 */
    for (size_t i = 0; i < REGION_SZ; i += PAGE_SZ)
        g_base[i] = 0;
}

/* 检查每个 2 MB 块是否物理连续；返回连续块数 */
static int check_contiguity(void)
{
    int chunks = (int)(REGION_SZ / HUGE_SZ);
    int good   = 0;

    for (int c = 0; c < chunks; c++) {
        volatile uint8_t *chunk = g_base + (uint64_t)c * HUGE_SZ;
        uint64_t pfn0 = 0, pfn1 = 0;
        if (pfn_of((const void *)chunk, &pfn0) != 0) return -1;
        if (pfn_of((const void *)(chunk + PAGE_SZ), &pfn1) != 0) return -1;
        if (pfn1 == pfn0 + 1) good++;
    }
    return good;
}

/* ── 测量 ─────────────────────────────────────────────────────────── */

/* 单次冷读时延（cycles）：clflush → 读 → 计时 */
static inline uint64_t cold_read_lat(volatile uint8_t *p)
{
    _mm_clflush((void *)p);
    _mm_mfence();
    uint64_t t0 = tsc_begin();
    load_u8(p);
    return tsc_end() - t0;
}

/*
 * 对偶测量：prime a（打开 a 所在 bank 的 row），再计时读 b。
 * 结果 b 的时延 = f(a 与 b 的 bank/row 关系)。
 */
static inline uint64_t pair_lat(volatile uint8_t *a, volatile uint8_t *b)
{
    _mm_clflush((void *)a);
    _mm_clflush((void *)b);
    _mm_mfence();
    load_u8(a);                 /* prime：让 a 的 row 进入 row buffer */
    uint64_t t0 = tsc_begin();
    load_u8(b);                 /* 测量这一步 */
    return tsc_end() - t0;
}

typedef struct {
    uint64_t min_cyc;   /* 绝对最小值：对偶发的计时抖动极敏感，只作参考 */
    uint64_t p5_cyc;    /* 5% 分位：抗单点抖动，作为主判据 */
    uint64_t med_cyc;
    double   min_ns;
    double   p5_ns;
    double   med_ns;
} stats_t;

static void collect_cold(volatile uint8_t *p, uint64_t *buf, int reps)
{
    for (int i = 0; i < 128; i++) (void)cold_read_lat(p);   /* 预热 */
    for (int i = 0; i < reps; i++) buf[i] = cold_read_lat(p);
}

static void collect_pair(volatile uint8_t *a, volatile uint8_t *b, uint64_t *buf, int reps)
{
    for (int i = 0; i < 64; i++) (void)pair_lat(a, b);      /* 预热 */
    for (int i = 0; i < reps; i++) buf[i] = pair_lat(a, b);
}

static stats_t summarize(uint64_t *buf, int n)
{
    stats_t s;
    qsort(buf, (size_t)n, sizeof(uint64_t), cmp_u64);
    s.min_cyc = buf[0];
    s.p5_cyc  = buf[n / 20];
    s.med_cyc = buf[n / 2];
    s.min_ns  = cycles_to_ns(s.min_cyc);
    s.p5_ns   = cycles_to_ns(s.p5_cyc);
    s.med_ns  = cycles_to_ns(s.med_cyc);
    return s;
}

/* 读一个 sysfs 文件并打印；读不到（权限/不存在）就安静跳过 */
static void show_file(const char *path, const char *label)
{
    char buf[128] = { 0 };
    FILE *f = fopen(path, "r");
    if (!f) { printf("  %-18s: (不可读，通常需要 root)\n", label); return; }
    if (fgets(buf, sizeof(buf), f)) {
        char *nl = strchr(buf, '\n');
        if (nl) *nl = 0;
        printf("  %-18s: %s\n", label, buf);
    }
    fclose(f);
}

/* ── 模式 1：info ─────────────────────────────────────────────────── */

static void mode_info(void)
{
    int core_first = first_cpu_of("/sys/devices/cpu_core/cpus");
    int atom_first = first_cpu_of("/sys/devices/cpu_atom/cpus");

    printf("== 运行环境\n");
    printf("  TSC 频率          : %.3f GHz\n", (double)g_tsc_hz / 1e9);
    printf("  P-core 列表       : %s\n",
           core_first >= 0 ? "(见 /sys/devices/cpu_core/cpus)" : "未知（非混合架构？）");
    printf("  E-core 列表       : %s\n",
           atom_first >= 0 ? "(见 /sys/devices/cpu_atom/cpus)" : "未知");

    printf("\n== 采样区\n");
    printf("  虚拟地址          : %p\n", (void *)g_base);
    printf("  大小              : %" PRIu64 " MB\n", (uint64_t)(REGION_SZ >> 20));

    int chunks = (int)(REGION_SZ / HUGE_SZ);
    int good   = check_contiguity();
    if (good < 0) {
        printf("  物理连续性        : 不可知 —— /proc/self/pagemap 取不到 PFN\n");
        printf("                      （需要 root / CAP_SYS_ADMIN，本探针的扫描不依赖它，\n");
        printf("                        但无法确认大页，结论需打折）\n");
    } else {
        printf("  物理连续 2 MB 块  : %d / %d\n", good, chunks);
        if (good < chunks)
            warn("部分块不是大页，物理不一定连续；row-scan 结论需谨慎");
        uint64_t pfn = 0;
        if (pfn_of((const void *)g_base, &pfn) == 0) {
            g_phys_base = pfn * PAGE_SZ;
            printf("  g_base 物理地址   : 0x%012" PRIx64 "\n", g_phys_base);
        }
    }

    printf("\n== 大页开关\n");
    show_file("/sys/kernel/mm/transparent_hugepage/enabled", "THP");

    printf("\n== 频率 / 电源（测量质量的决定因素）\n");
    show_file("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", "cpufreq governor");
    show_file("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", "当前核心频率");
    show_file("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", "核心最大频率");
    show_file("/sys/devices/system/cpu/intel_pstate/status",   "pstate 驱动");
    show_file("/sys/devices/system/cpu/intel_pstate/no_turbo",  "no_turbo");
    {
        /* uncore 频率档位（客户端平台用于 ring/系统代理），读不到就跳过 */
        const char *u = "/sys/devices/system/cpu/intel_uncore_frequency/package_00_die_00";
        char path[256];
        const char *names[] = { "min_freq_khz", "max_freq_khz", "current_freq_khz" };
        const char *labels[] = { "uncore 最小", "uncore 最大", "uncore 当前" };
        for (int i = 0; i < 3; i++) {
            snprintf(path, sizeof(path), "%s/%s", u, names[i]);
            show_file(path, labels[i]);
        }
    }

    printf("\n!! 测量前提（不满足则 ratio 曲线大概率全平）\n");
    printf("   1. governor = performance      （否则核心在 1.7 GHz 附近跳）\n");
    printf("   2. C-state 限制到 C1           （C6/C10 进出会加几十 ns 抖动）\n");
    printf("   3. uncore 频率锁到最大         （客户端空载会掉到 400 MHz）\n");
    printf("   4. 用 sudo 跑，才能读 pagemap 确认大页\n");
    printf("   一键处理: sudo ./prep.sh\n");
}

/* ── 模式 2：baseline ─────────────────────────────────────────────── */

static void mode_baseline(int reps)
{
    uint64_t *buf = malloc(sizeof(uint64_t) * (size_t)reps);
    if (!buf) die("malloc 失败");

    /* 控制组 1：clflush 后同一地址再读 —— 应当命中 L1，几个 cycle */
    volatile uint8_t *a = g_base;
    {
        _mm_clflush((void *)a);
        _mm_mfence();
        load_u8(a);
        uint64_t t0 = tsc_begin();
        load_u8(a);
        uint64_t t1 = tsc_end();
        printf("== 控制组\n");
        printf("  clflush 后同址再读（L1 hit）  : %" PRIu64 " cyc (%.1f ns)\n",
               t1 - t0, cycles_to_ns(t1 - t0));
    }

    /* 控制组 2：单次冷读（真去 DRAM） */
    collect_cold(a, buf, reps);
    stats_t s = summarize(buf, reps);
    printf("  单次冷读 min / med            : %" PRIu64 " / %" PRIu64 " cyc  (%.1f / %.1f ns)\n",
           s.min_cyc, s.med_cyc, s.min_ns, s.med_ns);

    /* 控制组 3：offset 0 的对偶测量（b == a，应等价于 L1 hit） */
    collect_pair(a, a, buf, reps);
    s = summarize(buf, reps);
    printf("  对偶 offset=0（应近似 L1 hit） : %" PRIu64 " / %" PRIu64 " cyc  (%.1f / %.1f ns)\n",
           s.min_cyc, s.med_cyc, s.min_ns, s.med_ns);

    printf("\n判读：单次冷读的 min 应当稳定在 DRAM 时延量级（~70-100 ns）。\n");
    printf("      若 offset=0 明显更慢，说明 clflush 没生效或测量循环被污染。\n");
    free(buf);
}

/* ── 模式 3：pair-sweep ───────────────────────────────────────────── */

static void mode_pair_sweep(int reps)
{
    /*
     * 前一段是"同一 row 内、不同 cache line"（64 B ~ 3 KB）：
     *   若 MC 保持 row 打开，b 应当命中已打开的 row → 明显变快。
     *   这一段的落差是判断"到底有没有 row buffer 行为"的决定性证据。
     * 后一段才是跨 row / 跨 bank 的扫描。
     */
    static const uint64_t deltas[] = {
        64, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 3072,   /* 字节 */
        4096, 8192, 12288, 16384, 20480, 24576, 28672, 32768,       /* 4 KB 步进 */
        36864, 40960, 45056, 49152, 57344, 65536,
        81920, 98304, 131072, 196608, 262144, 393216, 458752, 524288
    };
    const int n = (int)(sizeof(deltas) / sizeof(deltas[0]));

    uint64_t *buf = malloc(sizeof(uint64_t) * (size_t)reps);
    if (!buf) die("malloc 失败");

    if (g_csv) printf("delta_bytes,min_ns,med_ns,min_cyc,med_cyc\n");
    else {
        printf("== pair-sweep（a 固定，b = a + delta）\n");
        printf("%12s %10s %10s %10s %8s  %s\n", "delta", "min_ns", "p5_ns", "med_ns", "vs_base", "备注");
    }

    /* 基线：单次冷读，用于算相对倍率 */
    uint64_t *tmp = malloc(sizeof(uint64_t) * (size_t)reps);
    collect_cold(g_base, tmp, reps);
    double base_ns = summarize(tmp, reps).p5_ns;
    free(tmp);

    for (int i = 0; i < n; i++) {
        uint64_t off = deltas[i];
        if (off >= HUGE_SZ) continue;
        collect_pair(g_base, g_base + off, buf, reps);
        stats_t s = summarize(buf, reps);
        if (g_csv)
            printf("%" PRIu64 ",%.2f,%.2f,%" PRIu64 ",%" PRIu64 "\n",
                   deltas[i], s.min_ns, s.med_ns, s.min_cyc, s.med_cyc);
        else {
            char unit[16], note[32] = "";
            if (off < 4096) snprintf(unit, sizeof(unit), "%" PRIu64 " B", off);
            else            snprintf(unit, sizeof(unit), "%" PRIu64 " KB", off / 1024);
            if (off < 4096)                       snprintf(note, sizeof(note), "同 row 内");
            else if ((off % 131072) == 0)         snprintf(note, sizeof(note), "128K 整数倍(预期冲突)");
            printf("%12s %10.2f %10.2f %10.2f %8.2fx  %s\n",
                   unit, s.min_ns, s.p5_ns, s.med_ns, s.p5_ns / base_ns, note);
        }
    }
    free(buf);
}

/* ── 模式 4：row-scan ─────────────────────────────────────────────── */

/*
 * 核心指标不是绝对时延，而是**同一个 b 的比值**：
 *
 *     ratio = min(pair_lat(a,b)) / min(cold_lat(b))
 *
 *   ratio < ~0.7  → prime a 让 b 变快了 ⇒ a、b 同 bank 同 row（row hit）
 *   ratio ≈ 1.0   → prime a 毫无影响     ⇒ 要么不同 bank，要么 MC 关页
 *   ratio > ~1.2  → prime a 让 b 变慢了 ⇒ a、b 同 bank 不同 row（conflict）
 *
 * 两种测量交替分块进行，块间取各自最小值，用来抵消频率/温度漂移。
 * 这样即使绝对时延抖 25%，比值仍然稳定 —— 这是判断平台能不能测的唯一入口。
 */
static void measure_cell(volatile uint8_t *a, volatile uint8_t *b, int reps,
                         double *out_cold_ns, double *out_pair_ns)
{
    uint64_t *buf = malloc(sizeof(uint64_t) * (size_t)reps);
    if (!buf) die("malloc 失败");

    int blocks = 8;
    int per    = reps / blocks;
    if (per < 64) { blocks = 1; per = reps; }

    double best_cold = 1e18, best_pair = 1e18;

    for (int k = 0; k < blocks; k++) {
        collect_cold(b, buf, per);
        stats_t c = summarize(buf, per);
        if (c.p5_ns < best_cold) best_cold = c.p5_ns;

        collect_pair(a, b, buf, per);
        stats_t p = summarize(buf, per);
        if (p.p5_ns < best_pair) best_pair = p.p5_ns;
    }

    *out_cold_ns = best_cold;
    *out_pair_ns = best_pair;
    free(buf);
}

static void mode_row_scan(int reps, const char *csv_path)
{
    const int n_off = (int)(HUGE_SZ / PAGE_SZ);   /* 2 MB 内 512 个 4 KB 页 */
    double *ratio  = calloc((size_t)n_off, sizeof(double));
    double *cold   = calloc((size_t)n_off, sizeof(double));
    double *pair   = calloc((size_t)n_off, sizeof(double));
    FILE   *csv    = NULL;

    if (!ratio || !cold || !pair) die("calloc 失败");

    if (csv_path) {
        csv = fopen(csv_path, "w");
        if (!csv) { perror("fopen csv"); exit(1); }
        fprintf(csv, "offset_kb,cold_ns,pair_ns,ratio\n");
    }

    for (int i = 1; i < n_off; i++) {
        uint64_t off = (uint64_t)i * PAGE_SZ;
        measure_cell(g_base, g_base + off, reps, &cold[i], &pair[i]);
        ratio[i] = pair[i] / cold[i];
        if (csv) fprintf(csv, "%d,%.2f,%.2f,%.4f\n", i * 4, cold[i], pair[i], ratio[i]);
    }
    if (csv) fclose(csv);

    /* ── 汇总 ── */
    printf("== row-scan：ratio = min(pair) / min(cold)，同一 b 地址对照\n");
    printf("   ratio < 0.80 = row hit    ratio 0.90~1.10 = 无关系    ratio > 1.20 = row conflict\n\n");

    int n_hit = 0, n_conf = 0;
    printf("   偏离 1.0 的 offset（最多列 40 个）:\n");
    int shown = 0;
    for (int i = 1; i < n_off; i++) {
        if (ratio[i] < 0.80) n_hit++;
        if (ratio[i] > 1.20) n_conf++;
        if ((ratio[i] < 0.90 || ratio[i] > 1.10) && shown < 40) {
            shown++;
            printf("     offset %5d KB  cold %7.2f  pair %7.2f  ratio %.3f  %s\n",
                   i * 4, cold[i], pair[i], ratio[i],
                   ratio[i] < 0.90 ? "<= 可疑 row hit" : "<= 可疑 conflict");
        }
    }
    printf("\n   row hit 候选     : %d / %d\n", n_hit, n_off - 1);
    printf("   row conflict 候选: %d / %d\n", n_conf, n_off - 1);

    /* ── ASCII 剖面：以 1.0 为中线的偏差 ── */
    printf("\n   ASCII 剖面（每列 8 个 4 KB 页；上 = conflict，下 = row hit，空格 = 无关系）\n");
    for (int i = 1; i < n_off; i += 8) {
        double mn = 1e9, mx = -1e9;
        for (int j = i; j < i + 8 && j < n_off; j++) {
            if (ratio[j] < mn) mn = ratio[j];
            if (ratio[j] > mx) mx = ratio[j];
        }
        char c = ' ';
        if (mx > 1.20) c = (mx > 1.60) ? '#' : '+';
        else if (mn < 0.80) c = (mn < 0.50) ? '@' : '-';
        putchar(c);
    }
    putchar('\n');

    printf("\n   判读\n");
    printf("   - 出现成片的 '-' → 平台保持 row 打开，DRAMA 式探测可行，继续反推映射。\n");
    printf("   - 出现成片的 '+' → 已经能看到 bank 冲突，直接进入 bank 位定位。\n");
    printf("   - 全平（只有空格）→ 两种可能：MC 关页策略，或测量被电源/频率抖动淹没。\n");
    printf("     先用 prep.sh 锁频锁 uncore 再跑；仍然全平则基本可判定是关页策略，\n");
    printf("     此时必须放弃时延法，改走激活速率（throughput）法。\n");

    free(ratio); free(cold); free(pair);
}

/* ── MCHBAR：只在 act-sweep 模式下用来读 PWM_ACT_COUNT ───────────── */

static volatile uint8_t *g_mchbar = NULL;
static int               g_memfd  = -1;
static int               g_mchbar_rw = 0;

#define MCHBAR_MASK  0x3FFFFE0000ULL
#define PWM_ACT_OFF  0xD8C0ULL

static int setup_mchbar(void)
{
    int cfg = open("/sys/bus/pci/devices/0000:00:00.0/config", O_RDONLY);
    if (cfg < 0) return -1;

    uint32_t lo = 0, hi = 0;
    if (pread(cfg, &lo, 4, 0x48) != 4 || pread(cfg, &hi, 4, 0x4c) != 4) {
        close(cfg);
        return -1;
    }
    close(cfg);

    uint64_t raw  = ((uint64_t)hi << 32) | lo;
    uint64_t base = raw & MCHBAR_MASK;
    if (!(raw & 1) || !base) return -1;

    g_memfd = open("/dev/mem", O_RDWR | O_SYNC);
    if (g_memfd >= 0) g_mchbar_rw = 1;
    else {
        g_memfd = open("/dev/mem", O_RDONLY | O_SYNC);
        if (g_memfd < 0) return -1;
    }

    void *m = mmap(NULL, 128 * 1024,
                   g_mchbar_rw ? (PROT_READ | PROT_WRITE) : PROT_READ,
                   MAP_SHARED, g_memfd, (off_t)base);
    if (m == MAP_FAILED) {
        close(g_memfd);
        g_memfd = -1;
        return -1;
    }
    g_mchbar = (volatile uint8_t *)m;
    return 0;
}

/*
 * ACT 计数必须把两个 MC 加起来。
 *
 *   MC0 shared: 0xD8C0
 *   MC1 shared: 0x1D8C0  （= MC0 + 0x10000，见手册 MC1 Shared 一节）
 *
 * 采样区被交织到两个控制器上，只读 MC0 会稳定地少一半 —— 这就是
 * 早先所有"ACT/访问"永远卡在 0.5 附近的原因。
 */
static uint64_t act_mc0(void) { return *(volatile uint64_t *)(g_mchbar + PWM_ACT_OFF); }
static uint64_t act_mc1(void) { return *(volatile uint64_t *)(g_mchbar + PWM_ACT_OFF + 0x10000ULL); }
static uint64_t act_count(void) { return act_mc0() + act_mc1(); }

/*
 * OS_TELEMETRY_CONTROL 是**每个 MC 一份**：
 *   MC0 @ 0xDA10      MC1 @ 0x1DA10
 * 只开 MC0 的话，MC1 的 PWM_ACT_COUNT 恒为 0，合计就稳定少一半。
 */
static int enable_telemetry_both(void)
{
    int on = 0;
    const uint64_t offs[2] = { 0xDA10, 0x1DA10 };
    for (int i = 0; i < 2; i++) {
        volatile uint32_t *r = (volatile uint32_t *)(g_mchbar + offs[i]);
        uint32_t v = *r;
        if (!(v & 1u)) *r = v | 1u;
        if (*r & 1u) on++;
    }
    return on;
}

/*
 * act-sweep —— 用硬件 ACT 计数器量"字节/激活"，完全绕开时延噪声
 *
 * 线性扫过一段连续物理地址，统计期间 MC 发出的 ACT 条数：
 *
 *   bytes_per_act ≈ 64 B   → 每读一个 cache line 就是一次激活
 *                            （关页策略，或 64 B 粒度全交织 → 无 row 复用）
 *   bytes_per_act ≈ 4 KB   → 一个 4 KB row 只激活一次（open page 生效）
 *   bytes_per_act ≈ 其他   → 那个数就是真实的 row 大小，直接读出拓扑
 *
 * 这个测量不依赖 row 是否保持打开、不受频率/温度影响，是判断
 * "平台到底能不能做 row buffer 复用"最干净的手段。
 */

/* 按给定步长扫 count 个位置，返回 ACT 增量的最小值（不做背景扣除） */
static double sweep_acts(uint64_t stride, uint64_t count, int reps)
{
    double best = 1e18;
    for (int r = 0; r < reps; r++) {
        _mm_mfence();
        uint64_t a0 = act_count();
        for (uint64_t i = 0; i < count; i++) {
            volatile uint8_t *p = g_base + i * stride;
            _mm_clflush((void *)p);
            load_u8(p);
        }
        uint64_t a1 = act_count();
        if ((double)(a1 - a0) < best) best = (double)(a1 - a0);
    }
    return best;
}

/* 测一段时间内的背景 ACT 速率（ACT/s） */
static double idle_act_rate(double seconds)
{
    struct timespec req = { (time_t)seconds, (long)((seconds - (double)(time_t)seconds) * 1e9) };
    uint64_t t0 = tsc_begin();
    uint64_t a0 = act_count();
    while (nanosleep(&req, &req) == -1 && errno == EINTR) { }
    uint64_t a1 = act_count();
    uint64_t t1 = tsc_end();
    double   dt = cycles_to_ns(t1 - t0) / 1e9;
    return dt > 0 ? (double)(a1 - a0) / dt : 0.0;
}

/*
 * act-sweep —— 用硬件 ACT 计数器量"字节/激活"
 *
 * 关键：本机背景 ACT 可达 5 M/s，短窗口扫描的自身激活量远小于背景，
 * 必须按实际耗时扣除背景，否则"激活/行"会算出 4.4 这种物理上不可能的值。
 *
 *   净 ACT / 行 ≈ 1.0   → 每个 cache line 都要激活一次（关页 / 全交织）
 *   净 ACT / 行 ≈ 1/64  → 一个 4 KB row 只激活一次（open page 生效）
 */
static void mode_act_sweep(int reps)
{
    if (!g_mchbar) {
        fprintf(stderr, "act-sweep 需要 root（要读 MCHBAR 的 PWM_ACT_COUNT）\n");
        return;
    }

    static const uint64_t sizes[] = {
        4096, 8192, 16384, 32768, 65536, 131072,
        262144, 524288, 1048576, 2097152
    };
    const int ns = (int)(sizeof(sizes) / sizeof(sizes[0]));

    double idle1 = idle_act_rate(0.15);
    printf("== 背景 ACT 速率（前）: %.1f ACT/s\n", idle1);
    if (idle1 > 2e6)
        printf("   !! 背景过高，建议关掉浏览器/编译等负载再测，否则小窗口仍会被淹没\n");
    printf("\n%9s %7s %9s %9s %10s %10s %11s\n",
           "窗口", "行数", "耗时us", "原始ACT", "背景ACT", "净ACT", "净ACT/行");

    for (int i = 0; i < ns; i++) {
        uint64_t size  = sizes[i];
        uint64_t lines = size / 64;
        double   best_net = 1e18, best_us = 0, best_raw = 0, best_bg = 0;

        for (int r = 0; r < reps; r++) {
            _mm_mfence();
            uint64_t t0 = tsc_begin();
            uint64_t a0 = act_count();
            for (uint64_t off = 0; off < size; off += 64) {
                _mm_clflush((void *)(g_base + off));
                load_u8(g_base + off);
            }
            uint64_t a1 = act_count();
            uint64_t t1 = tsc_end();

            double us  = cycles_to_ns(t1 - t0) / 1000.0;
            double raw = (double)(a1 - a0);
            double bg  = idle1 * (us * 1000.0 / 1e9);
            double net = raw - bg;
            if (net < best_net) {
                best_net = net; best_us = us; best_raw = raw; best_bg = bg;
            }
        }

        double per_line = lines ? best_net / (double)lines : 0.0;
        char verdict[64];
        if (best_net <= 0)                 snprintf(verdict, sizeof(verdict), "淹没");
        else if (per_line > 0.75)          snprintf(verdict, sizeof(verdict), "每行一激活");
        else if (per_line < 0.05)          snprintf(verdict, sizeof(verdict), "row 复用充分");
        else                               snprintf(verdict, sizeof(verdict), "部分复用");

        printf("%7" PRIu64 " KB %7" PRIu64 " %9.1f %9.0f %10.0f %10.0f %8.3f  %s\n",
               size / 1024, lines, best_us, best_raw, best_bg, best_net, per_line, verdict);
    }


    double idle2 = idle_act_rate(0.15);
    printf("\n== 背景 ACT 速率（后）: %.1f ACT/s\n", idle2);

    /*
     * 对照实验：相同访问次数，密集 vs 稀疏。
     *
     * 两次测量的访问次数相同、耗时相近 ⇒ 背景噪声自动抵消，不用做任何扣除。
     *   dense  (stride 64 B) ：N 次访问挤在 N*64 B 内
     *   sparse (stride 4 KB) ：N 次访问铺开在 N*4 KB 内，每次必然是新 row
     *
     *   ratio = dense / sparse
     *     ≈ 1      → 密集模式也每次换 row，说明完全没有 row 复用（关页/全交织）
     *     ≈ 1/64   → 密集模式每 64 次访问才换一次 row，即 4 KB row，open page 生效
     *   1/ratio 就是"每个 row 装了多少个 cache line"，也就是真实 row 大小。
     */
    const uint64_t N = 1024;
    printf("\n== 对照：相同访问次数 N=%" PRIu64 "，密集(64 B 步长) vs 稀疏(4 KB 步长)\n", N);

    double d = sweep_acts(64,   N, 5);
    double s = sweep_acts(4096, N, 5);

    printf("   密集 64 B 步长 : %8.0f ACT\n", d);
    printf("   稀疏 4 KB 步长: %8.0f ACT\n", s);
    if (s > 0) {
        printf("   ratio(dense/sparse) = %.4f\n", d / s);
        if (d / s > 0.7)
            printf("   → 密集模式没有省下任何激活：**row 复用不存在**\n");
        else if (d / s < 0.1)
            printf("   → 每 %.0f 个 cache line 一次激活 ≈ %.1f KB row，open page 生效\n",
                   1.0 / (d / s), 64.0 * (1.0 / (d / s)) / 1024.0);
        else
            printf("   → 部分复用，等效 row ≈ %.1f KB\n", 64.0 * s / d / 1024.0);
    }

    printf("\n判读：上面的'净ACT/行'看绝对复用率，这里的 ratio 只比相对值，不受背景影响。\n");
}

/* ── 模式 5：act-rate —— 秒级窗口 + 多线程，把背景压成可扣除的常数 ── */

#define MAX_THREADS 16

typedef struct {
    uint64_t stride;
    uint64_t span;      /* 本线程负责的字节数 */
    uint64_t base_off;  /* 在本线程切片里的起始偏移 */
    volatile uint64_t accesses;
} hammer_t;

static volatile int g_stop;

static void *hammer_main(void *arg)
{
    hammer_t *h = (hammer_t *)arg;
    uint64_t  n = 0;

    /* 向上取整，避免 span/stride 的整数除法少算最后一次迭代 */
    uint64_t iters = (h->stride && h->span)
                   ? (h->span + h->stride - 1) / h->stride : 0;

    while (!g_stop) {
        for (uint64_t off = 0; off < h->span; off += h->stride) {
            volatile uint8_t *p = g_base + h->base_off + off;
            _mm_clflush((void *)p);
            load_u8(p);
        }
        n += iters;
    }
    h->accesses = n;
    return NULL;
}

/*
 * 用固定步长在多线程下持续访问，测 ACT/访问次数。
 *
 *   窗口 1~2 秒 → 背景的泊松噪声只有 0.0x%，可当常数扣除
 *   多线程     → 信号 ACT/s 提升数倍，压过背景
 *
 * ACT/访问 ≈ 1.0   ⇒ 每次访问都激活一行（无 row 复用）
 * ACT/访问 ≈ 1/64  ⇒ 64 次访问才激活一次（4 KB row，open page 生效）
 */
static void mode_act_rate(int sec, int threads, int stridesel)
{
    if (!g_mchbar) {
        fprintf(stderr, "act-rate 需要 root（要读 MCHBAR 的 PWM_ACT_COUNT）\n");
        return;
    }
    if (threads < 1) threads = 1;
    if (threads > MAX_THREADS) threads = MAX_THREADS;

    /* 细扫：跳变点 = 交织粒度，比只看两三个粗档信息量大得多 */
    static const uint64_t strides[] = {
        64, 128, 192, 256, 384, 512, 768, 1024,
        1536, 2048, 3072, 4096, 8192, 16384, 32768, 65536,
        131072, 262144   /* 32 banks × 4 KB / 64 banks × 4 KB：保证每次都是新 row，用作标定基准 */
    };
    const int nstr = (int)(sizeof(strides) / sizeof(strides[0]));

    uint64_t slice = REGION_SZ / (uint64_t)threads;
    slice &= ~(uint64_t)63;

    if (g_mchbar_rw) {
        int on = enable_telemetry_both();
        printf("== OS Telemetry: %d/2 MC 已使能\n", on);
    } else {
        printf("== /dev/mem 只读，无法确认 telemetry 状态\n");
    }
    printf("== 计数器原始值: MC0=%" PRIu64 "  MC1=%" PRIu64 "\n", act_mc0(), act_mc1());
    if (act_mc1() == 0)
        printf("   !! MC1 计数为 0 —— 若它一直不动，合计仍会少一半\n");

    double idle = idle_act_rate(0.20);
    for (int k = 0; k < 4; k++) {
        double x = idle_act_rate(0.20);
        if (x < idle) idle = x;          /* 取最小，避免偶发后台突发把净值打成负数 */
    }
    printf("== 背景 ACT 速率: %.0f ACT/s\n", idle);
    printf("== 线程 %d，每线程切片 %" PRIu64 " KB，窗口 %d s\n\n",
           threads, slice / 1024, sec);
    printf("%10s %14s %14s %14s %12s %14s\n",
           "步长", "访问/秒", "总ACT/秒", "净ACT/秒", "ACT/访问", "字节/激活");

    for (int i = 0; i < nstr; i++) {
        if (stridesel > 0 && strides[i] != (uint64_t)stridesel) continue;

        hammer_t h[MAX_THREADS];
        pthread_t th[MAX_THREADS];
        g_stop = 0;

        for (int t = 0; t < threads; t++) {
            h[t].stride   = strides[i];
            h[t].span     = slice;
            h[t].base_off = (uint64_t)t * slice;
            h[t].accesses = 0;

            pthread_create(&th[t], NULL, hammer_main, &h[t]);
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET(t % threads, &set);
            pthread_setaffinity_np(th[t], sizeof(set), &set);
        }

        uint64_t t0 = tsc_begin();
        uint64_t a0 = act_count();
        {
            struct timespec req = { sec, 0 };
            while (nanosleep(&req, &req) == -1 && errno == EINTR) { }
        }
        uint64_t a1 = act_count();
        uint64_t t1 = tsc_end();

        g_stop = 1;
        uint64_t tot_acc = 0;
        for (int t = 0; t < threads; t++) {
            pthread_join(th[t], NULL);
            tot_acc += h[t].accesses;
        }

        double dt   = cycles_to_ns(t1 - t0) / 1e9;
        double rate = (double)(a1 - a0) / dt;
        double acc  = (double)tot_acc / dt;
        double net  = rate - idle;

        if (acc > 0) {
            double per = net / acc;
            printf("%8" PRIu64 " B %14.0f %14.0f %14.0f %12.4f %14.0f\n",
                   strides[i], acc, rate, net, per,
                   per > 0 ? (double)strides[i] / per : 0.0);
        }
        else
            printf("%8" PRIu64 " B %14.0f %14.0f %14.0f %12s %14s\n",
                   strides[i], acc, rate, net, "n/a", "n/a");
    }

    printf("\n注意：结束时 MC0=%" PRIu64 "  MC1=%" PRIu64 "（两者应同步增长）\n", act_mc0(), act_mc1());
    printf("注意：ACT 计数已把 MC0(0xD8C0) + MC1(0x1D8C0) 相加，\n");
    printf("      早期版本只读 MC0，会稳定少一半（那正是 0.5 的来源）。\n");
    printf("注意：128 KB / 256 KB 两档是标定基准 —— 它们保证每次访问必然换 row，\n");
    printf("      理想 ACT/访问 应为 1.0；实测偏离多少，就是计数器的标定系数。\n");
    printf("判读：ACT/访问 ≈1.0 → 每次访问都换 row（无复用）；\n");
    printf("      ≈0.016(1/64) → 4 KB row 只激活一次（open page 生效）；\n");
    printf("      若步长 64 B 与 4 KB 的 ACT/访问相近 → row 复用不存在。\n");
    printf("      步长 64 B 明显更低 → 存在 row 复用，低到多少就是 row 有多大。\n");
}

/* ── main ─────────────────────────────────────────────────────────── */

static void usage(void)
{
    printf(
        "用法: dram_probe <mode> [选项]\n"
        "\n"
        "mode:\n"
        "  info                打印运行环境 / 大页 / 物理连续性\n"
        "  baseline            控制组（L1 hit、冷读、offset=0）\n"
        "  pair-sweep          时延 vs a/b 偏移（64 B → 512 KB）\n"
        "  row-scan            对 2 MB 内每个 4 KB 页做对偶测量\n"
        "  act-sweep           用硬件 ACT 计数器量复用率（需 root）\n"
        "  act-rate            秒级窗口 + 多线程测 ACT/访问（需 root，抗背景）\n"
        "\n"
        "选项:\n"
        "  --reps N            每个测量点采样/重复次数\n"
        "  --cpu N             绑定到指定 CPU（默认取 cpu_core 列表的第一个 = P 核）\n"
        "  --csv               pair-sweep 输出 CSV 到 stdout\n"
        "  --csv-out FILE      row-scan 同时写 CSV 到文件\n"
        "  --sec N             act-rate 每档测量窗口秒数（默认 2）\n"
        "  --threads N         act-rate 线程数（默认 6）\n"
        "  --stride N          act-rate 只测某一档步长（默认全测）\n"
        "\n"
        "典型用法:\n"
        "  sudo ./dram_probe info\n"
        "  sudo ./dram_probe baseline\n"
        "  sudo ./dram_probe act-sweep\n");
}

int main(int argc, char **argv)
{
    const char *mode     = NULL;
    const char *csv_out  = NULL;
    int         reps     = 0;
    int         cpu      = -1;
    /* act-rate 参数 */
    g_sec = 2; g_threads = 6; g_stride = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--reps") && i + 1 < argc)      reps = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cpu") && i + 1 < argc)  cpu  = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--csv"))                  g_csv = 1;
        else if (!strcmp(argv[i], "--csv-out") && i + 1 < argc) csv_out = argv[++i];
        else if (!strcmp(argv[i], "--sec") && i + 1 < argc)     g_sec = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) g_threads = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--stride") && i + 1 < argc)  g_stride = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(); return 0; }
        else if (argv[i][0] != '-')                          mode = argv[i];
        else { usage(); return 1; }
    }
    if (!mode) { usage(); return 1; }

    /* 绑核：默认 P 核，避免 E 核污染时延 */
    if (cpu < 0) {
        cpu = first_cpu_of("/sys/devices/cpu_core/cpus");
        if (cpu < 0) cpu = 0;
    }
    if (pin_to_cpu(cpu) != 0)
        warn("sched_setaffinity 失败，测量结果可能被迁移/异构核污染");
    else
        fprintf(stderr, "dram_probe: 已绑定 CPU %d\n", cpu);

    g_tsc_hz = calibrate_tsc();
    if (!g_tsc_hz) die("TSC 校准失败");

    g_pagemap_fd = open("/proc/self/pagemap", O_RDONLY);

    setup_region();

    if (!strcmp(mode, "act-sweep")) {
        if (setup_mchbar() != 0) {
            fprintf(stderr, "act-sweep 需要 root：要读 /dev/mem 里的 MCHBAR\n");
            return 1;
        }
        mode_act_sweep(reps > 0 ? reps : 3);
    }
    else if (!strcmp(mode, "info"))       mode_info();
    else if (!strcmp(mode, "baseline"))   mode_baseline(reps > 0 ? reps : 2000);
    else if (!strcmp(mode, "pair-sweep")) mode_pair_sweep(reps > 0 ? reps : 2000);
    else if (!strcmp(mode, "row-scan"))   mode_row_scan(reps > 0 ? reps : 800, csv_out);
    else if (!strcmp(mode, "act-rate")) {
        if (setup_mchbar() != 0) {
            fprintf(stderr, "act-rate 需要 root：要读 /dev/mem 里的 MCHBAR\n");
            return 1;
        }
        mode_act_rate(g_sec, g_threads, g_stride);
    }
    else { usage(); return 1; }

    if (g_pagemap_fd >= 0) close(g_pagemap_fd);
    return 0;
}
