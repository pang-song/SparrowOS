// wheels_host_test.cpp — wheels.asm 用户态验收
//
// 两个阶段，顺序固定：
//   1. correctness：先保证正确性。用独立的逐字节参考实现做差分测试，
//      所有函数都检查返回值、canary、DF=0；memmove 覆盖全部重叠方向，
//      另有一组 guard-page fork 用例专门抓越界读写。
//   2. bench：再测性能。对照组按设计方要求给全：
//        · wheels-asm          当前 src/arch/x86_64/wheels.asm
//        · primitive-asm       改动前的 asm 逐字节倒序实现（wheels_bench_primitive.asm）
//        · C -O0               C 逐字节原语，-O0 -fno-builtin
//        · C -O2(no-builtin)   C 逐字节原语，-O2 -fno-builtin（保留循环）
//        · C -O2(builtin)      C 逐字节原语，-O2（允许折叠成 mem* 调用；
//                              本 binary 内 mem* 符号由 wheels.asm 提供）
//        · glibc               dlsym(RTLD_NEXT) 找到的真实 libc 实现
//
// 构建入口：tests/host/Makefile 的 run_wheels_host_test 目标。

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <dlfcn.h>
#include <ctime>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

// ── 被测符号（wheels.asm，C 链接）────────────────────────────────────
extern "C" {
size_t strlen_in_kernel(const char* s);
int    strcmp_in_kernel(const char* a, const char* b, uint32_t max_strlen);
int    strncmp_in_kernel(const char* a, const char* b, size_t n);
void   ksetmem_8(void* p, uint8_t v, uint64_t n);
void   ksetmem_16(void* p, uint16_t v, uint64_t n);
void   ksetmem_32(void* p, uint32_t v, uint64_t n);
void   ksetmem_64(void* p, uint64_t v, uint64_t n);
void*  memset(void* p, int c, size_t n);
void*  memcpy(void* d, const void* s, size_t n);
void*  memmove(void* d, const void* s, size_t n);
int    memcmp(const void* a, const void* b, size_t n);
}

// ── 基准对照组（其余 TU）────────────────────────────────────────────
extern "C" {
void* bench_memmove_primitive_asm(void*, const void*, size_t);

void* bench_memcpy_o0(void*, const void*, size_t);
void* bench_memmove_o0(void*, const void*, size_t);
void* bench_memset_o0(void*, int, size_t);
int   bench_memcmp_o0(const void*, const void*, size_t);

void* bench_memcpy_o2(void*, const void*, size_t);
void* bench_memmove_o2(void*, const void*, size_t);
void* bench_memset_o2(void*, int, size_t);
int   bench_memcmp_o2(const void*, const void*, size_t);

void* bench_memcpy_o2b(void*, const void*, size_t);
void* bench_memmove_o2b(void*, const void*, size_t);
void* bench_memset_o2b(void*, int, size_t);
int   bench_memcmp_o2b(const void*, const void*, size_t);
}

// ════════════════════════════════════════════════════════════════════
// 工具
// ════════════════════════════════════════════════════════════════════

static int g_fail = 0;

static void fail(const char* what, const char* detail, size_t a = 0, size_t b = 0)
{
    if (g_fail < 40)
        std::printf("  FAIL %-38s %s (a=%zu b=%zu)\n", what, detail, a, b);
    ++g_fail;
}

static inline uint64_t read_rflags()
{
    uint64_t f;
    asm volatile("pushfq; pop %0" : "=r"(f));
    return f;
}

static inline bool df_clear() { return (read_rflags() & (1ull << 10)) == 0; }

static inline size_t u64min(size_t a, size_t b) { return a < b ? a : b; }

// xorshift64*：确定性随机，失败可复现
static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint64_t rnd64()
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return g_rng;
}
static size_t rnd_below(size_t n) { return n ? (size_t)(rnd64() % n) : 0; }

// ── 参考实现（独立逐字节循环，不复用被测代码）────────────────────────
static void ref_memset(void* p, int c, size_t n)
{
    unsigned char* d = (unsigned char*)p;
    for (size_t i = 0; i < n; ++i) d[i] = (unsigned char)c;
}

static void ref_memcpy(void* p, const void* s, size_t n)
{
    unsigned char* d = (unsigned char*)p;
    const unsigned char* sp = (const unsigned char*)s;
    for (size_t i = 0; i < n; ++i) d[i] = sp[i];
}

static void ref_memmove(void* p, const void* s, size_t n)
{
    unsigned char* d = (unsigned char*)p;
    const unsigned char* sp = (const unsigned char*)s;
    if (d <= sp) {
        for (size_t i = 0; i < n; ++i) d[i] = sp[i];
    } else {
        for (size_t i = n; i > 0; --i) d[i - 1] = sp[i - 1];
    }
}

static int ref_memcmp(const void* a, const void* b, size_t n)
{
    const unsigned char* x = (const unsigned char*)a;
    const unsigned char* y = (const unsigned char*)b;
    for (size_t i = 0; i < n; ++i)
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    return 0;
}

// 与 wheels strcmp_in_kernel 同语义：扫 str1 到 '\0'，cap 到 max_strlen，
// 然后逐字节比较（含 '\0'）。
static int ref_strcmp(const char* a, const char* b, uint32_t cap)
{
    size_t len1 = 0;
    while (a[len1]) ++len1;
    size_t n = u64min(len1 + 1, cap);
    for (size_t i = 0; i < n; ++i)
        if (a[i] != b[i]) return (int)(unsigned char)a[i] - (int)(unsigned char)b[i];
    return 0;
}

static int ref_strncmp(const char* a, const char* b, size_t cap)
{
    if (!cap) return 0;
    size_t len1 = 0;
    while (a[len1]) ++len1;
    size_t n = u64min(len1 + 1, cap);
    for (size_t i = 0; i < n; ++i)
        if (a[i] != b[i]) return (int)(unsigned char)a[i] - (int)(unsigned char)b[i];
    return 0;
}

static const unsigned char kPadByte = 0xA5;
static const size_t kPad = 128;

// 不借用被测 memcmp 的整块比较（保证断言本身独立）
static bool buf_equal(const void* a, const void* b, size_t n)
{
    const unsigned char* x = (const unsigned char*)a;
    const unsigned char* y = (const unsigned char*)b;
    for (size_t i = 0; i < n; ++i)
        if (x[i] != y[i]) return false;
    return true;
}

static bool pad_intact(const unsigned char* base, size_t n)
{
    for (size_t i = 0; i < kPad; ++i)
        if (base[i] != kPadByte) return false;
    for (size_t i = kPad + n; i < kPad + n + kPad; ++i)
        if (base[i] != kPadByte) return false;
    return true;
}

// ════════════════════════════════════════════════════════════════════
// 正确性
// ════════════════════════════════════════════════════════════════════

static void test_memset_and_ksetmem()
{
    static const size_t sizes[] = {0, 1, 2, 3, 7, 8, 9, 15, 16, 17, 31, 32,
                                   33, 63, 64, 65, 127, 128, 129, 255, 256, 257, 1000};
    static const int vals[] = {0x00, 0x55, 0xA5, 0xFF, 0x5A};
    unsigned char got[kPad + 1024 + kPad];
    unsigned char ref[kPad + 1024 + kPad];

    for (size_t n : sizes) {
        for (int v : vals) {
            // memset
            std::memset(got, kPadByte, sizeof(got));
            std::memset(ref, kPadByte, sizeof(ref));
            void* r = memset(got + kPad, v, n);
            ref_memset(ref + kPad, v, n);
            if (r != got + kPad) fail("memset return", "not s");
            if (!buf_equal(got, ref, sizeof(got))) fail("memset bytes", "", n, (size_t)v);
            if (!pad_intact(got, n)) fail("memset canary", "", n, (size_t)v);
            if (!df_clear()) fail("memset DF", "DF=1 after return", n);

            // ksetmem_8/16/32/64：size_in_byte，尾部按低字节/低 word 补齐
            const uint64_t v64 = (uint64_t)v * 0x0101010101010101ull;
            struct { const char* name; int width; } kinds[] = {
                {"ksetmem_8", 8}, {"ksetmem_16", 16},
                {"ksetmem_32", 32}, {"ksetmem_64", 64}};
            for (auto& k : kinds) {
                std::memset(got, kPadByte, sizeof(got));
                std::memset(ref, kPadByte, sizeof(ref));
                if (k.width == 8)       ksetmem_8(got + kPad, (uint8_t)v, n);
                else if (k.width == 16) ksetmem_16(got + kPad, (uint16_t)v64, n);
                else if (k.width == 32) ksetmem_32(got + kPad, (uint32_t)v64, n);
                else                    ksetmem_64(got + kPad, v64, n);
                for (size_t i = 0; i < n; ++i)
                    ref[kPad + i] = (unsigned char)(v64 >> (8 * (i % (k.width / 8))));
                if (!buf_equal(got, ref, sizeof(got)))
                    fail(k.name, "bytes", n, (size_t)v);
                if (!pad_intact(got, n)) fail(k.name, "canary", n);
            }
        }
    }
}

static void test_memcpy()
{
    const size_t span = 9000;
    unsigned char* got = (unsigned char*)std::malloc(span + 2 * kPad);
    unsigned char* ref = (unsigned char*)std::malloc(span + 2 * kPad);
    if (!got || !ref) { fail("alloc", "memcpy"); return; }

    static const size_t sizes[] = {0, 1, 2, 3, 4, 7, 8, 9, 15, 16, 17, 31, 32,
                                   33, 63, 64, 65, 127, 128, 129, 255, 256, 257,
                                   511, 512, 513, 1023, 1024, 1025, 4096, 8191};
    for (size_t n : sizes) {
        for (int trial = 0; trial < 8; ++trial) {
            size_t so = rnd_below(16), dofs = rnd_below(16);
            for (size_t i = 0; i < span + 2 * kPad; ++i) {
                unsigned char b = (unsigned char)rnd64();
                got[i] = b;
                ref[i] = b;
            }
            const unsigned char* s = got + kPad + dofs + 32;
            unsigned char* d = got + kPad + so;
            void* r = memcpy(d, s, n);
            ref_memcpy(ref + kPad + so, ref + kPad + dofs + 32, n);
            if (r != d) fail("memcpy return", "not dest", n);
            if (!buf_equal(got, ref, span + 2 * kPad)) fail("memcpy bytes", "", n);
            if (!df_clear()) fail("memcpy DF", "DF=1 after return", n);
        }
    }
    std::free(got);
    std::free(ref);
}

static void test_memmove()
{
    // spread 足够容纳 src/dst 的所有偏移，canary 在两端
    const size_t max_n = 65536;
    const size_t spread = 3 * max_n + 4096;
    unsigned char* got = (unsigned char*)std::malloc(spread + 2 * kPad);
    unsigned char* ref = (unsigned char*)std::malloc(spread + 2 * kPad);
    if (!got || !ref) { fail("alloc", "memmove"); return; }

    auto run_one = [&](size_t n, ptrdiff_t delta) {
        // src 固定在 base+n+256，dst = src + delta；delta ∈ [-n, n]
        unsigned char* base_g = got + kPad;
        unsigned char* base_r = ref + kPad;
        for (size_t i = 0; i < spread + 2 * kPad; ++i) {
            unsigned char b = (unsigned char)rnd64();
            got[i] = b;
            ref[i] = b;
        }
        const size_t src_off = n + 256;
        const size_t dst_off = (size_t)((ptrdiff_t)src_off + delta);
        void* r = memmove(base_g + dst_off, base_g + src_off, n);
        ref_memmove(base_r + dst_off, base_r + src_off, n);
        if (r != base_g + dst_off) fail("memmove return", "not dest", n);
        if (!buf_equal(got, ref, spread + 2 * kPad))
            fail("memmove bytes", delta < 0 ? "forward/backward" : "backward", n, (size_t)(delta + n));
        if (!df_clear()) fail("memmove DF", "DF=1 after return", n);
    };

    static const size_t sizes[] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31,
                                   32, 33, 63, 64, 65, 127, 128, 129, 255, 256,
                                   257, 511, 512, 513, 1023, 1024, 1025, 4095,
                                   4096, 4097, 16384, 65535, 65536};
    for (size_t n : sizes) {
        // 边界偏移：完全分离两侧、贴边重叠、半重叠、同一指针
        const ptrdiff_t d = (ptrdiff_t)n;
        ptrdiff_t deltas[] = {-d - 2, -d - 1, -d, -d + 1,
                              -(ptrdiff_t)n / 2, -8, -1, 0, 1, 8,
                              (ptrdiff_t)n / 2, d - 1, d, d + 1, d + 2};
        for (ptrdiff_t delta : deltas)
            if (delta >= -d && delta <= d) run_one(n, delta);

        // 随机重叠
        for (int t = 0; t < 40; ++t) {
            size_t n2 = rnd_below(4096);
            ptrdiff_t d2 = (ptrdiff_t)n2;
            ptrdiff_t delta = (ptrdiff_t)rnd_below((size_t)(2 * d2 + 1)) - d2;
            run_one(n2, delta);
        }
    }

    // n=0：允许空指针（不得解引用）
    if (memmove(nullptr, nullptr, 0) != nullptr) fail("memmove", "n=0 null return");
    if (memcpy(nullptr, nullptr, 0) != nullptr) fail("memcpy", "n=0 null return");
    if (memset(nullptr, 0x5A, 0) != nullptr) fail("memset", "n=0 null return");
    if (memcmp(nullptr, nullptr, 0) != 0) fail("memcmp", "n=0 null return");

    std::free(got);
    std::free(ref);
}

static void test_memcmp()
{
    unsigned char a[300], b[300];
    for (size_t n = 0; n <= 260; ++n) {
        for (int t = 0; t < 6; ++t) {
            for (size_t i = 0; i < sizeof(a); ++i) {
                a[i] = (unsigned char)rnd64();
                b[i] = a[i];
            }
            if (t == 1 && n) b[rnd_below(n)] ^= 0x01;              // 中段差异
            if (t == 2 && n) b[n - 1] ^= 0x80;                     // 末尾差异
            if (t == 3 && n) b[0] ^= 0xFF;                         // 首字节差异
            if (t == 4) { for (size_t i = 0; i < n; ++i) b[i] = 0; }
            if (t == 5) { for (size_t i = 0; i < n; ++i) { a[i] = 0; b[i] = 0; } }
            int r = memcmp(a, b, n);
            int e = ref_memcmp(a, b, n);
            if ((r > 0) != (e > 0) || (r < 0) != (e < 0))
                fail("memcmp sign", "", n);
            if (!df_clear()) fail("memcmp DF", "DF=1 after return", n);
        }
    }
}

static void test_strings()
{
    char a[128], b[128];
    // 填充成可读的尾部字节：strcmp 的 cap 语义可能读到 '\0' 之后
    auto fill = [](char* p, size_t len) {
        for (size_t i = 0; i < 128; ++i) p[i] = (char)(0x5A + (i & 7));
        for (size_t i = 0; i < len; ++i) p[i] = (char)('a' + (i * 7 + 3) % 26);
        p[len] = '\0';
    };

    for (size_t la = 0; la < 40; ++la) {
        for (size_t lb = 0; lb < 40; ++lb) {
            fill(a, la);
            fill(b, lb);
            if (la == lb) {
                for (size_t i = 0; i < la; ++i) b[i] = a[i];
            }
            if (strlen_in_kernel(a) != la) fail("strlen", "", la);
            if (!df_clear()) fail("strlen DF", "", la);

            for (uint32_t cap : {0u, 1u, 3u, 7u, 16u, 31u, 64u, 127u, 128u, 255u}) {
                int r = strcmp_in_kernel(a, b, cap);
                int e = ref_strcmp(a, b, cap);
                if ((r > 0) != (e > 0) || (r < 0) != (e < 0))
                    fail("strcmp_in_kernel sign", "", la, cap);
                if (!df_clear()) fail("strcmp DF", "", la);

                int rn = strncmp_in_kernel(a, b, cap);
                int en = ref_strncmp(a, b, cap);
                if ((rn > 0) != (en > 0) || (rn < 0) != (en < 0))
                    fail("strncmp_in_kernel sign", "", la, cap);
                if (!df_clear()) fail("strncmp DF", "", la);
            }
        }
    }
}

// ── guard-page 越界检查（fork，每例独立进程）────────────────────────
enum GuardKind { G_MEMMOVE, G_MEMCPY, G_MEMSET, G_MEMCMP };
enum GuardMode { M_SRC_END = 0, M_DST_END = 1, M_DST_LOW = 2, M_SRC_LOW = 3 };

static void guard_child(GuardKind kind, GuardMode mode, size_t n)
{
    const size_t page = 4096;
    // +1：M_DST_LOW/M_SRC_LOW 把指针放在 lo+1，需要多一个字节的合法空间
    size_t data_pages = (n + 1 + page - 1) / page;
    if (!data_pages) data_pages = 1;
    const size_t data = data_pages * page;
    unsigned char* base = (unsigned char*)mmap(nullptr, data + 2 * page,
                                               PROT_READ | PROT_WRITE,
                                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) _exit(90);
    if (mprotect(base, page, PROT_NONE) != 0) _exit(91);
    if (mprotect(base + page + data, page, PROT_NONE) != 0) _exit(92);
    unsigned char* lo = base + page;
    unsigned char* hi = lo + data;
    for (size_t i = 0; i < data; ++i) lo[i] = (unsigned char)(i * 31 + 7);

    unsigned char* s = lo;
    unsigned char* d = lo;
    switch (mode) {
    case M_SRC_END: s = hi - n; d = lo; break;
    case M_DST_END: s = lo; d = hi - n; break;
    case M_DST_LOW: s = lo; d = lo + 1; break;   // 后向重叠：dst > src
    case M_SRC_LOW: s = lo + 1; d = lo; break;   // 前向重叠
    }

    switch (kind) {
    case G_MEMMOVE: memmove(d, s, n); break;
    case G_MEMCPY:  memcpy(d, s, n); break;
    case G_MEMSET:  memset(d, 0x3C, n); break;
    case G_MEMCMP:  if (!memcmp(s, d, n) && memcmp(s, d, n) != 0) _exit(93); break;
    }
    _exit(df_clear() ? 0 : 94);
}

static void test_guards()
{
    static const size_t sizes[] = {0, 1, 2, 3, 7, 8, 9, 15, 16, 17, 31, 32, 33,
                                   63, 64, 65, 127, 128, 129, 255, 256, 511,
                                   512, 1023, 1024, 4095, 4096, 8191, 65536};
    struct Case { GuardKind k; GuardMode m; const char* name; };
    const Case cases[] = {
        {G_MEMMOVE, M_SRC_END, "memmove src over-read"},
        {G_MEMMOVE, M_DST_END, "memmove dst over-write"},
        {G_MEMMOVE, M_DST_LOW, "memmove backward under-write"},
        {G_MEMMOVE, M_SRC_LOW, "memmove forward under-read"},
        {G_MEMCPY,  M_SRC_END, "memcpy src over-read"},
        {G_MEMCPY,  M_DST_END, "memcpy dst over-write"},
        {G_MEMSET,  M_DST_END, "memset dst over-write"},
        {G_MEMSET,  M_DST_LOW, "memset dst under-write"},
        {G_MEMCMP,  M_SRC_END, "memcmp read"},
    };

    for (size_t n : sizes) {
        for (const Case& c : cases) {
            if (n == 0 && c.m == M_DST_LOW) continue;   // d=lo+1 仍合法，但 n=0 无意义
            pid_t pid = fork();
            if (pid == 0) guard_child(c.k, c.m, n);
            if (pid < 0) { fail("fork", c.name); continue; }
            int st = 0;
            waitpid(pid, &st, 0);
            if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
                fail(c.name, WIFSIGNALED(st) ? "signal (out of bounds)" : "child assert",
                     n, (size_t)st);
        }
    }
}

// ════════════════════════════════════════════════════════════════════
// 性能
// ════════════════════════════════════════════════════════════════════

using MemFn = void* (*)(void*, const void*, size_t);
using SetFn = void* (*)(void*, int, size_t);
using CmpFn = int (*)(const void*, const void*, size_t);

struct Impl {
    const char* name;
    MemFn memcpy_fn;
    MemFn memmove_fn;
    SetFn memset_fn;
    CmpFn memcmp_fn;
};

static double now_s()
{
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static const size_t kTargetBytes = 32u << 20;   // 每轮至少搬 32 MiB
static const int kRounds = 3;

// 每个操作单独写：函数指针放进 volatile，阻止编译器把间接调用定值化
static double bench_memcpy(MemFn fn, unsigned char* d, const unsigned char* s, size_t n)
{
    size_t reps = kTargetBytes / (n ? n : 1);
    if (reps < 1) reps = 1;
    if (n < 512 && reps > (16u << 20)) reps = 16u << 20;
    volatile MemFn vfn = fn;
    double best = 1e9;
    for (int r = 0; r < kRounds; ++r) {
        double t0 = now_s();
        for (size_t i = 0; i < reps; ++i) vfn(d, s, n);
        double t1 = now_s();
        double per = (t1 - t0) / (double)reps;
        if (per < best) best = per;
    }
    return best;
}

static double bench_memmove(MemFn fn, unsigned char* d, const unsigned char* s, size_t n)
{
    return bench_memcpy(fn, d, s, n);
}

static double bench_memset(SetFn fn, unsigned char* d, size_t n)
{
    size_t reps = kTargetBytes / (n ? n : 1);
    if (reps < 1) reps = 1;
    if (n < 512 && reps > (16u << 20)) reps = 16u << 20;
    volatile SetFn vfn = fn;
    double best = 1e9;
    for (int r = 0; r < kRounds; ++r) {
        double t0 = now_s();
        for (size_t i = 0; i < reps; ++i) vfn(d, 0x5A, n);
        double t1 = now_s();
        double per = (t1 - t0) / (double)reps;
        if (per < best) best = per;
    }
    return best;
}

static double bench_memcmp(CmpFn fn, const unsigned char* a, const unsigned char* b, size_t n)
{
    size_t reps = kTargetBytes / (n ? n : 1);
    if (reps < 1) reps = 1;
    if (n < 512 && reps > (16u << 20)) reps = 16u << 20;
    volatile CmpFn vfn = fn;
    double best = 1e9;
    for (int r = 0; r < kRounds; ++r) {
        double t0 = now_s();
        int acc = 0;
        for (size_t i = 0; i < reps; ++i) acc += vfn(a, b, n);
        double t1 = now_s();
        if (acc == 0x7fffffff) std::printf(" ");   // 防 DCE
        double per = (t1 - t0) / (double)reps;
        if (per < best) best = per;
    }
    return best;
}

// sec = 每次调用的秒数；内部换算成 ns 与 GiB/s
static void print_row(const char* impl, const char* op, size_t n, double sec)
{
    double ns = sec * 1e9;
    double gib = n ? ((double)n / (1024.0 * 1024.0 * 1024.0)) / sec : 0.0;
    std::printf("  %-22s %-16s %9zu  %10.3f  %8.2f\n", impl, op, n, ns, gib);
}

static void bench_all()
{
    Impl impls[6];
    int ni = 0;
    impls[ni++] = {"wheels-asm",        memcpy,        memmove,        memset,        memcmp};
    impls[ni++] = {"primitive-asm",     nullptr,       bench_memmove_primitive_asm, nullptr, nullptr};
    impls[ni++] = {"C -O0",             bench_memcpy_o0, bench_memmove_o0, bench_memset_o0, bench_memcmp_o0};
    impls[ni++] = {"C -O2(no-builtin)", bench_memcpy_o2, bench_memmove_o2, bench_memset_o2, bench_memcmp_o2};
    impls[ni++] = {"C -O2(builtin)",    bench_memcpy_o2b, bench_memmove_o2b, bench_memset_o2b, bench_memcmp_o2b};

    // glibc：RTLD_NEXT 跳过本可执行文件里由 wheels.asm 定义的符号
    Impl libc{"glibc", nullptr, nullptr, nullptr, nullptr};
    libc.memcpy_fn  = (MemFn)dlsym(RTLD_NEXT, "memcpy");
    libc.memmove_fn = (MemFn)dlsym(RTLD_NEXT, "memmove");
    libc.memset_fn  = (SetFn)dlsym(RTLD_NEXT, "memset");
    libc.memcmp_fn  = (CmpFn)dlsym(RTLD_NEXT, "memcmp");
    if (libc.memcpy_fn == memcpy || libc.memmove_fn == memmove ||
        libc.memset_fn == memset || libc.memcmp_fn == memcmp) {
        std::printf("  note: dlsym(RTLD_NEXT) 仍解析到 wheels 符号，跳过 glibc 行\n");
    } else {
        impls[ni++] = libc;
    }

    static const size_t sizes[] = {8, 16, 32, 64, 128, 256, 512, 1024, 4096,
                                   16384, 65536, 262144, 1048576, 4194304};
    const size_t max_n = sizes[sizeof(sizes) / sizeof(sizes[0]) - 1];
    // 重叠 benchmark 需要 dst = src+1 与 dst = src+n/2
    unsigned char* buf = (unsigned char*)std::aligned_alloc(64, max_n * 2 + 4096);
    unsigned char* src = buf + 64;
    unsigned char* dst = src + max_n + 256;
    unsigned char* dst_ov = src + 1;
    unsigned char* dst_ov2 = src + (max_n / 2 ? max_n / 2 : 1);
    unsigned char* cmp = (unsigned char*)std::aligned_alloc(64, max_n + 64);
    if (!buf || !cmp) { std::printf("bench alloc failed\n"); return; }
    std::memset(buf, 0x11, max_n * 2 + 4096);
    std::memset(cmp, 0x11, max_n + 64);

    std::printf("\n%-24s %-16s %9s  %10s  %8s\n",
                "impl", "op", "bytes", "ns/call", "GiB/s");
    for (size_t n : sizes) {
        for (Impl& im : impls) {
            if (im.memcpy_fn)
                print_row(im.name, "memcpy", n, bench_memcpy(im.memcpy_fn, dst, src, n));
            if (im.memmove_fn)
                print_row(im.name, "memmove bwd ov", n,
                          bench_memmove(im.memmove_fn, src + 1, src, n));
            if (im.memmove_fn)
                print_row(im.name, "memmove fwd ov", n,
                          bench_memmove(im.memmove_fn, src - 1, src, n));
            if (im.memset_fn)
                print_row(im.name, "memset", n, bench_memset(im.memset_fn, dst, n));
            if (im.memcmp_fn)
                print_row(im.name, "memcmp", n, bench_memcmp(im.memcmp_fn, src, cmp, n));
        }
        std::printf("\n");
    }

    std::free(buf);
    std::free(cmp);
}

// ════════════════════════════════════════════════════════════════════

int main(int argc, char** argv)
{
    bool do_corr = true, do_bench = true, only_corr = false, only_bench = false;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--correctness")) only_corr = true;
        else if (!std::strcmp(argv[i], "--bench")) only_bench = true;
    }
    if (only_corr) do_bench = false;
    if (only_bench) do_corr = false;

    if (do_corr) {
        std::printf("== correctness ==\n");
        test_memset_and_ksetmem();
        test_memcpy();
        test_memmove();
        test_memcmp();
        test_strings();
        test_guards();
        std::printf(g_fail ? "correctness: FAIL (%d)\n" : "correctness: PASS\n", g_fail);
    }

    if (do_bench) {
        std::printf("\n== bench (best of %d, >=32MiB per round) ==\n", kRounds);
        bench_all();
    }

    return g_fail ? 1 : 0;
}
