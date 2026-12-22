/* ════════════════════════════════════════════════════════════════════════
 * userland/0.1/apps/swap_islands/main.cpp — 0.2.3 阶段9 实机群岛式内存压力
 *
 * 一个进程 = 一个岛（island）；岛内多线程并行制造/校验页压力：
 *   · anon：MAP_PRIVATE|MAP_ANONYMOUS 大幅映射，逐页写入确定性 pattern；
 *   · cow ：tmpfs 源文件 + MAP_PRIVATE 写时复制私有页（file-backed dirty）；
 *   · shared：多个岛共同映射同一批 tmpfs 文件（MAP_SHARED），共享页换出后
 *     多岛并发读取触发并发换入（单 kOnDma latch + page_wait）；
 *   · churn（可选）：压测期间并发 mmap/mprotect/munmap + tmpfs create/write/
 *     truncate/unmap/unlink，与 kswapd 回收竞态。
 *
 * 子命令（参数来自 kshell `run` 的初始栈 argv，经 user_argc/user_argv）：
 *   setup <prefix> <shared_count> <shared_pages> <seed>
 *      建 shared 文件 prefix0..N-1（每文件 pages 页，确定性 pattern A）
 *      与同步文件 prefix_sync（4K，初始 0）。
 *   work <id> <anon_mb> <threads> <prefix> <shared_count> <shared_pages>
 *        <hold_ms> <seed> <mode> <barrier_expected> <cow_pages>
 *      mode: verify（校验后 munmap 退出）| exit（保留映射直接退出，压 teardown）
 *            | churn（hold 期间并发 churn 线程）| borrow（verify + 额外对共享
 *            文件0 建只读 MAP_PRIVATE 映射，制造 BORROWED alias，压源页最后回收）
 *            | verify_pread（诊断：绕过映射逐页 pread 读共享文件）
 *            | kill（供外部 kill 的牺牲岛，行为同 verify/hold）
 *      进程主线程协调：workers 填页 → 打印 ALLOC_DONE → hold → 跨岛文件
 *      barrier → workers 校验（触发真实换入）→ 打印校验和 → 清理退出。
 *      群岛实现：一个进程=一个岛；岛内多线程按 8 页切片并行填/校验 anon
 *      与 cow private 映射，并对共享 tmpfs 文件按线程切片校验；跨岛通过
 *      prefix_sync 共享页上的原子计数 barrier 同时进入校验。
 *
 * 判据 marker（stdout）：
 *   ISLAND_SETUP_OK ...
 *   ISLAND_ALLOC_DONE id=.. anon_pages=.. cow_pages=.. shared_files=.. shared_pages=.. fill_ck=0x..
 *   ISLAND_BARRIER id=.. arrived=.. expected=..
 *   ISLAND_VERIFY_START id=..
 *   ISLAND_ANON_OK id=.. pages=.. ck=0x..
 *   ISLAND_COW_OK id=.. pages=.. ck=0x..
 *   ISLAND_SHARED_OK id=.. files=.. pages=.. ck=0x..
 *   ISLAND_ALL_OK id=.. mode=...
 * 失败：ISLAND_FAIL <stage> ... + exit_group(非 0)。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user_runtime.h"
#include "user_thread.h"
#include "user_sync.h"
#include "user_printf.h"

namespace {

using u64 = unsigned long;

constexpr u64 kPage = 4096;
constexpr u64 kPageWords = kPage / sizeof(u64);
constexpr int kMaxThreads = 8;
constexpr int kMaxShared = 4;
constexpr u64 kChurnAnonBytes = 2ull * 1024ull * 1024ull;
constexpr u64 kChurnTmpPages = 16;
constexpr u64 kChurnMaxIters = 20000;
constexpr u64 kFnvOffset = 1469598103934665603ull;
constexpr u64 kFnvPrime = 1099511628211ull;

/* 非空 .bss：check_elf.sh 拒绝 memsz==0 的 RW PT_LOAD。 */
volatile unsigned long g_bss_anchor[16];

struct worker_arg {
    int k;
};

static u64 g_id;
static u64 g_seed;
static uint64_t g_threads_n;
static u64 g_anon_base;
static u64 g_anon_pages;
static u64 g_cow_base;
static u64 g_cow_pages;
static int g_sh_count;
static u64 g_sh_base[kMaxShared];
static u64 g_sh_pages[kMaxShared];
static int g_sh_fd[kMaxShared];
static u64 g_sync_base;
static int g_sync_fd = -1;
static u64 g_borrow_base;
static u64 g_borrow_pages;
static bool g_verify_shared_via_map = true;
static char g_prefix[192];

static u_thread g_threads[kMaxThreads];
static worker_arg g_args[kMaxThreads];
static volatile u64 g_fill_ck[kMaxThreads];
static volatile u64 g_ver_ck[kMaxThreads];
static volatile u64 g_sh_ck[kMaxThreads];
static volatile u64 g_borrow_ck[kMaxThreads];
static u_barrier g_fill_bar;
static u_barrier g_verify_bar;

static volatile u64 g_churn_stop;
static volatile u64 g_churn_iters;
static u_thread g_churn_thread;

static unsigned char g_io_page[kPage] __attribute__((aligned(4096)));
static unsigned char g_check_page[kPage] __attribute__((aligned(4096)));

/* ── 小工具 ─────────────────────────────────────────────────────── */
static bool str_eq(const char* a, const char* b)
{
    while (*a != '\0' && *b != '\0') {
        if (*a++ != *b++) return false;
    }
    return *a == '\0' && *b == '\0';
}

static bool parse_u64(const char* s, u64* out)
{
    if (s == nullptr || *s == '\0') return false;
    u64 v = 0;
    for (; *s != '\0'; ++s) {
        if (*s < '0' || *s > '9') return false;
        const u64 d = (u64)(*s - '0');
        if (v > (0xFFFFFFFFFFFFFFFFull - d) / 10ull) return false;
        v = v * 10ull + d;
    }
    *out = v;
    return true;
}

static void build_path(char* out, u64 cap, const char* prefix,
                       const char* suffix, u64 id, bool with_id)
{
    u64 n = 0;
    const char* p = prefix;
    while (*p != '\0' && n + 1 < cap) out[n++] = *p++;
    p = suffix;
    while (*p != '\0' && n + 1 < cap) out[n++] = *p++;
    if (with_id) {
        char tmp[24];
        int k = 0;
        if (id == 0) tmp[k++] = '0';
        while (id != 0) { tmp[k++] = (char)('0' + (id % 10ull)); id /= 10ull; }
        while (k > 0 && n + 1 < cap) out[n++] = tmp[--k];
    }
    out[n] = '\0';
}

static void pwrite_all_or_die(int fd, const void* buf, u64 n, u64 off)
{
    const unsigned char* p = static_cast<const unsigned char*>(buf);
    u64 done = 0;
    while (done < n) {
        const long w = user_pwrite(fd, p + done, n - done,
                                   (long)(off + done));
        if (w <= 0) user_exit_group(9);
        done += (u64)w;
    }
}

static void pread_all_or_die(int fd, void* buf, u64 n, u64 off)
{
    unsigned char* p = static_cast<unsigned char*>(buf);
    u64 done = 0;
    while (done < n) {
        const long r = user_pread(fd, p + done, n - done,
                                  (long)(off + done));
        if (r <= 0) user_exit_group(9);
        done += (u64)r;
    }
}

[[noreturn]] static void fail_stage(const char* stage, long rc)
{
    if (rc != 0)
        ueprintf("ISLAND_FAIL %s rc=%ld\n", stage, rc);
    else
        ueprintf("ISLAND_FAIL %s\n", stage);
    user_exit_group(7);
}

/* ── 确定性 pattern / 校验和（可宿主复算）────────────────────────── */
static inline u64 mix64(u64 x)
{
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

static inline u64 pat_word(unsigned tag, u64 page, u64 word)
{
    u64 x = g_seed ^ ((u64)tag * 0x9e3779b97f4a7c15ull) ^
            (page * 0xbf58476d1ce4e5b9ull) ^
            (word * 0x94d049bb133111ebull);
    return mix64(x);
}

static inline u64 fnv_mix(u64 ck, u64 v)
{
    return (ck ^ v) * kFnvPrime;
}

static void fill_buffer_pattern(unsigned char* buf, unsigned tag, u64 page)
{
    u64* w = reinterpret_cast<u64*>(buf);
    for (u64 j = 0; j < kPageWords; ++j) w[j] = pat_word(tag, page, j);
}

static void fill_pages(unsigned char* base, u64 pg_begin, u64 pg_end,
                       unsigned tag, u64* ck)
{
    for (u64 p = pg_begin; p < pg_end; ++p) {
        u64* w = reinterpret_cast<u64*>(base + p * kPage);
        for (u64 j = 0; j < kPageWords; ++j) {
            const u64 v = pat_word(tag, p, j);
            w[j] = v;
            *ck = fnv_mix(*ck, v);
        }
    }
}

static void verify_pages(const unsigned char* base, u64 pg_begin, u64 pg_end,
                         unsigned tag, u64* ck, const char* what)
{
    for (u64 p = pg_begin; p < pg_end; ++p) {
        const volatile u64* w = reinterpret_cast<const volatile u64*>(
            base + p * kPage);
        for (u64 j = 0; j < kPageWords; ++j) {
            const u64 want = pat_word(tag, p, j);
            const u64 got = w[j];
            if (got != want) {
                ueprintf("ISLAND_FAIL %s_mismatch id=%lu page=%lu word=%lu "
                         "got=0x%lx want=0x%lx\n",
                         what, g_id, p, j, got, want);
                user_exit_group(7);
            }
            *ck = fnv_mix(*ck, got);
        }
    }
}

static void slice_range(u64 total, int k, int n, u64* begin, u64* end)
{
    u64 per = (total + (u64)n - 1ull) / (u64)n;
    per = (per + 7ull) & ~7ull;   /* 8 页对齐 = 32K anon chunk 边界 */
    u64 b = (u64)k * per;
    if (b > total) b = total;
    u64 e = b + per;
    if (e > total) e = total;
    *begin = b;
    *end = e;
}

static u64 combine_ck(volatile u64* arr, int n)
{
    u64 out = kFnvOffset;
    for (int i = 0; i < n; ++i) {
        u64 v = __atomic_load_n(&arr[i], __ATOMIC_ACQUIRE);
        out = mix64(out ^ (v + ((u64)i * 0x9e3779b97f4a7c15ull)));
    }
    return out;
}

/* ── worker：fill → barrier → hold → barrier → verify ─────────────── */
static void worker_entry(void* p)
{
    const worker_arg* a = static_cast<const worker_arg*>(p);
    const int k = a->k;
    const int n = (int)g_threads_n;

    u64 ck = kFnvOffset;
    u64 b = 0, e = 0;
    slice_range(g_anon_pages, k, n, &b, &e);
    if (g_anon_base != 0 && e > b)
        fill_pages(reinterpret_cast<unsigned char*>(g_anon_base),
                   b, e, 0x40u + (unsigned)g_id, &ck);
    slice_range(g_cow_pages, k, n, &b, &e);
    if (g_cow_base != 0 && e > b)
        fill_pages(reinterpret_cast<unsigned char*>(g_cow_base),
                   b, e, 0x60u + (unsigned)g_id, &ck);
    __atomic_store_n(&g_fill_ck[k], ck, __ATOMIC_RELEASE);

    u_barrier_wait(&g_fill_bar);
    u_barrier_wait(&g_verify_bar);

    u64 vck = kFnvOffset;
    slice_range(g_anon_pages, k, n, &b, &e);
    if (g_anon_base != 0 && e > b)
        verify_pages(reinterpret_cast<const unsigned char*>(g_anon_base),
                     b, e, 0x40u + (unsigned)g_id, &vck, "anon");
    slice_range(g_cow_pages, k, n, &b, &e);
    if (g_cow_base != 0 && e > b)
        verify_pages(reinterpret_cast<const unsigned char*>(g_cow_base),
                     b, e, 0x60u + (unsigned)g_id, &vck, "cow");
    __atomic_store_n(&g_ver_ck[k], vck, __ATOMIC_RELEASE);

    u64 sck = kFnvOffset;
    if (g_verify_shared_via_map) {
        for (int f = 0; f < g_sh_count; ++f) {
            slice_range(g_sh_pages[f], k, n, &b, &e);
            if (g_sh_base[f] != 0 && e > b)
                verify_pages(
                    reinterpret_cast<const unsigned char*>(g_sh_base[f]),
                    b, e, 0xA0u + (unsigned)f, &sck, "shared");
        }
    }
    __atomic_store_n(&g_sh_ck[k], sck, __ATOMIC_RELEASE);

    u64 bck = kFnvOffset;
    if (g_borrow_base != 0) {
        slice_range(g_borrow_pages, k, n, &b, &e);
        if (e > b)
            verify_pages(reinterpret_cast<const unsigned char*>(g_borrow_base),
                         b, e, 0xA0u, &bck, "borrow");
    }
    __atomic_store_n(&g_borrow_ck[k], bck, __ATOMIC_RELEASE);
}

/* 跨岛同步：同一 tmpfs sync 页上的原子计数 + 有界轮询。 */
static bool cross_barrier(u64 expected)
{
    if (g_sync_base == 0 || expected == 0) return true;
    u64* sync_word = reinterpret_cast<u64*>(g_sync_base);
    (void)__atomic_add_fetch(sync_word, 1ull, __ATOMIC_ACQ_REL);
    for (int i = 0; i < 60000; ++i) {
        if (__atomic_load_n(sync_word, __ATOMIC_ACQUIRE) >= expected)
            return true;
        (void)user_nanosleep(500000ull);   /* 0.5 ms × 60000 = 30 s 上限 */
    }
    const u64 arrived = __atomic_load_n(sync_word, __ATOMIC_ACQUIRE);
    uprintf("ISLAND_BARRIER id=%lu arrived=%lu expected=%lu ok=0\n",
            g_id, arrived, expected);
    return false;
}

/* ── churn 线程：并发 mmap/mprotect/munmap + tmpfs 文件读写腾挪 ──── */
static void churn_entry(void* arg)
{
    (void)arg;
    char path[224];
    build_path(path, sizeof(path), g_prefix, "_churn", g_id, true);
    u64 iters = 0;
    while (!__atomic_load_n(&g_churn_stop, __ATOMIC_ACQUIRE) &&
           iters < kChurnMaxIters) {
        const long a = user_mmap(nullptr, (unsigned long)kChurnAnonBytes,
                                 UABI_PROT_READ | UABI_PROT_WRITE,
                                 UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS,
                                 -1, 0);
        if (a <= 0) {
            ueprintf("ISLAND_FAIL churn_mmap rc=%ld\n", a);
            user_exit_group(9);
        }
        volatile u64* w = reinterpret_cast<volatile u64*>((u64)a);
        for (u64 p = 0; p < kChurnAnonBytes / kPage; ++p)
            w[p * kPageWords] = 0x11110000ull + p + iters;
        (void)user_mprotect(reinterpret_cast<void*>((u64)a),
                            (unsigned long)kChurnAnonBytes, UABI_PROT_READ);
        (void)user_mprotect(reinterpret_cast<void*>((u64)a),
                            (unsigned long)kChurnAnonBytes,
                            UABI_PROT_READ | UABI_PROT_WRITE);
        const volatile u64 sink = w[0];
        (void)sink;
        (void)user_munmap(reinterpret_cast<void*>((u64)a),
                          (unsigned long)kChurnAnonBytes);

        const long fd = user_openat(AT_FDCWD, path,
                                    O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd >= 3) {
            (void)user_ftruncate((int)fd, (long)(kChurnTmpPages * kPage));
            const long m = user_mmap(nullptr,
                                     (unsigned long)(kChurnTmpPages * kPage),
                                     UABI_PROT_READ | UABI_PROT_WRITE,
                                     UABI_MAP_SHARED, (int)fd, 0);
            if (m > 0) {
                volatile u64* t = reinterpret_cast<volatile u64*>((u64)m);
                for (u64 p = 0; p < kChurnTmpPages; ++p)
                    t[p * kPageWords] = 0x22220000ull + p + iters;
                const volatile u64 sink2 = t[0];
                (void)sink2;
                (void)user_munmap(reinterpret_cast<void*>((u64)m),
                                  (unsigned long)(kChurnTmpPages * kPage));
            }
            (void)user_close((int)fd);
            (void)user_unlink(path);
        }
        ++iters;
        if ((iters & 7ull) == 0) (void)user_nanosleep(1000000ull);
    }
    __atomic_store_n(&g_churn_iters, iters, __ATOMIC_RELEASE);
}

/* ── setup ───────────────────────────────────────────────────────── */
[[noreturn]] static void do_setup()
{
    if (user_argc() != 6) fail_stage("usage_setup", 0);
    const char* prefix = user_argv(2);
    u64 count = 0, pages = 0, seed = 0;
    if (!parse_u64(user_argv(3), &count) ||
        !parse_u64(user_argv(4), &pages) ||
        !parse_u64(user_argv(5), &seed))
        fail_stage("setup_args", 0);
    if (count == 0 || count > (u64)kMaxShared || pages == 0 ||
        pages > 65536)
        fail_stage("setup_range", 0);
    g_seed = seed;

    for (u64 f = 0; f < count; ++f) {
        char path[224];
        build_path(path, sizeof(path), prefix, "", f, true);
        const long fd = user_openat(AT_FDCWD, path,
                                    O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd < 3) fail_stage("setup_open_shared", fd);
        const int trc = user_ftruncate((int)fd, (long)(pages * kPage));
        if (trc != 0) fail_stage("setup_truncate_shared", trc);
        const long m = user_mmap(nullptr, (unsigned long)(pages * kPage),
                                 UABI_PROT_READ | UABI_PROT_WRITE,
                                 UABI_MAP_SHARED, (int)fd, 0);
        if (m <= 0) fail_stage("setup_mmap_shared", m);
        u64 ck = kFnvOffset;
        fill_pages(reinterpret_cast<unsigned char*>((u64)m), 0, pages,
                   0xA0u + (unsigned)f, &ck);
        if (user_munmap(reinterpret_cast<void*>((u64)m),
                        (unsigned long)(pages * kPage)) != 0)
            fail_stage("setup_munmap_shared", 0);
        if (user_close((int)fd) != 0) fail_stage("setup_close_shared", 0);
    }

    char sync_path[224];
    build_path(sync_path, sizeof(sync_path), prefix, "_sync", 0, false);
    const long sfd = user_openat(AT_FDCWD, sync_path,
                                 O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (sfd < 3) fail_stage("setup_open_sync", sfd);
    if (user_ftruncate((int)sfd, (long)kPage) != 0)
        fail_stage("setup_ftruncate_sync", 0);
    const u64 zero = 0;
    pwrite_all_or_die((int)sfd, &zero, sizeof(zero), 0);
    if (user_close((int)sfd) != 0) fail_stage("setup_close_sync", 0);

    uprintf("ISLAND_SETUP_OK files=%lu pages=%lu seed=%lu\n",
            count, pages, seed);
    user_exit(0);
}

/* ── work ────────────────────────────────────────────────────────── */
[[noreturn]] static void do_work()
{
    if (user_argc() != 13) fail_stage("usage_work", 0);
    u64 id = 0, anon_mb = 0, threads = 0, shared_count = 0, shared_pages = 0;
    u64 hold_ms = 0, seed = 0, barrier_expected = 0, cow_pages = 0;
    const char* prefix = user_argv(5);
    const char* mode = user_argv(10);
    if (!parse_u64(user_argv(2), &id) ||
        !parse_u64(user_argv(3), &anon_mb) ||
        !parse_u64(user_argv(4), &threads) ||
        !parse_u64(user_argv(6), &shared_count) ||
        !parse_u64(user_argv(7), &shared_pages) ||
        !parse_u64(user_argv(8), &hold_ms) ||
        !parse_u64(user_argv(9), &seed) ||
        !parse_u64(user_argv(11), &barrier_expected) ||
        !parse_u64(user_argv(12), &cow_pages))
        fail_stage("work_args", 0);
    if (threads == 0 || threads > (u64)kMaxThreads ||
        shared_count > (u64)kMaxShared ||
        anon_mb > 65536 || cow_pages > 65536 || hold_ms > 3600000ull)
        fail_stage("work_range", 0);

    g_id = id;
    g_seed = seed;
    g_threads_n = threads;
    g_sh_count = (int)shared_count;
    g_anon_pages = anon_mb * (1024ull * 1024ull / kPage);
    g_cow_pages = cow_pages;
    g_verify_shared_via_map = !str_eq(mode, "verify_pread");

    u64 n = 0;
    while (prefix[n] != '\0' && n + 1 < sizeof(g_prefix)) {
        g_prefix[n] = prefix[n];
        ++n;
    }
    g_prefix[n] = '\0';

    /* 1) anon */
    if (g_anon_pages != 0) {
        const long a = user_mmap(nullptr,
                                 (unsigned long)(g_anon_pages * kPage),
                                 UABI_PROT_READ | UABI_PROT_WRITE,
                                 UABI_MAP_PRIVATE | UABI_MAP_ANONYMOUS,
                                 -1, 0);
        if (a <= 0) fail_stage("mmap_anon", a);
        g_anon_base = (u64)a;
    }

    /* 2) cow：tmpfs 源文件（住页）+ MAP_PRIVATE 写时复制 */
    int cow_fd = -1;
    char cow_path[224];
    if (g_cow_pages != 0) {
        build_path(cow_path, sizeof(cow_path), g_prefix, "_cow", g_id, true);
        const long fd = user_openat(AT_FDCWD, cow_path,
                                    O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd < 3) fail_stage("open_cow", fd);
        cow_fd = (int)fd;
        for (u64 p = 0; p < g_cow_pages; ++p) {
            fill_buffer_pattern(g_io_page, 0x20u + (unsigned)g_id, p);
            pwrite_all_or_die(cow_fd, g_io_page, kPage, p * kPage);
        }
        const long m = user_mmap(nullptr,
                                 (unsigned long)(g_cow_pages * kPage),
                                 UABI_PROT_READ | UABI_PROT_WRITE,
                                 UABI_MAP_PRIVATE, cow_fd, 0);
        if (m <= 0) fail_stage("mmap_cow", m);
        g_cow_base = (u64)m;
    }

    /* 3) shared tmpfs 文件（跨岛同一 inode）*/
    for (int f = 0; f < g_sh_count; ++f) {
        char path[224];
        build_path(path, sizeof(path), g_prefix, "", (u64)f, true);
        const long fd = user_openat(AT_FDCWD, path, O_RDWR, 0);
        if (fd < 3) fail_stage("open_shared", fd);
        g_sh_fd[f] = (int)fd;
        g_sh_pages[f] = shared_pages;
        const long m = user_mmap(nullptr,
                                 (unsigned long)(shared_pages * kPage),
                                 UABI_PROT_READ | UABI_PROT_WRITE,
                                 UABI_MAP_SHARED, (int)fd, 0);
        if (m <= 0) fail_stage("mmap_shared", m);
        g_sh_base[f] = (u64)m;
    }

    /* 4) 同步文件（跨岛 barrier）*/
    if (barrier_expected != 0) {
        char spath[224];
        build_path(spath, sizeof(spath), g_prefix, "_sync", 0, false);
        const long fd = user_openat(AT_FDCWD, spath, O_RDWR, 0);
        if (fd < 3) fail_stage("open_sync", fd);
        g_sync_fd = (int)fd;
        const long m = user_mmap(nullptr, (unsigned long)kPage,
                                 UABI_PROT_READ | UABI_PROT_WRITE,
                                 UABI_MAP_SHARED, (int)fd, 0);
        if (m <= 0) fail_stage("mmap_sync", m);
        g_sync_base = (u64)m;
    }

    /* 5) 暖共享映射 PTE（读首字节；resident 页不会触发 I/O）*/
    volatile u64 warm_sink = 0;
    for (int f = 0; f < g_sh_count; ++f) {
        const volatile unsigned char* base =
            reinterpret_cast<const volatile unsigned char*>(g_sh_base[f]);
        for (u64 p = 0; p < g_sh_pages[f]; ++p)
            warm_sink += base[p * kPage];
    }
    /* 5b) borrow 模式：共享文件0 的只读 MAP_PRIVATE 映射（BORROWED alias）。
     * 在压力 hold 前逐页读触 fault，形成 alias PTE；回收应最后处理源页。 */
    if (str_eq(mode, "borrow") && g_sh_count > 0) {
        const long bm = user_mmap(nullptr,
                                  (unsigned long)(g_sh_pages[0] * kPage),
                                  UABI_PROT_READ, UABI_MAP_PRIVATE,
                                  g_sh_fd[0], 0);
        if (bm <= 0) fail_stage("mmap_borrow", bm);
        g_borrow_base = (u64)bm;
        g_borrow_pages = g_sh_pages[0];
        const volatile unsigned char* bb =
            reinterpret_cast<const volatile unsigned char*>(g_borrow_base);
        for (u64 p = 0; p < g_borrow_pages; ++p) warm_sink += bb[p * kPage];
    }
    (void)warm_sink;

    /* 6) 起 worker + 可选 churn */
    u_barrier_init(&g_fill_bar, (unsigned)(threads + 1ull));
    u_barrier_init(&g_verify_bar, (unsigned)(threads + 1ull));
    for (u64 k = 0; k < threads; ++k) {
        g_args[k].k = (int)k;
        const long r = u_thread_create(&g_threads[k], worker_entry,
                                       &g_args[k], 128ull * 1024ull, 0, 0);
        if (r <= 0) fail_stage("thread_create", r);
    }
    const bool do_churn = str_eq(mode, "churn");
    if (do_churn) {
        __atomic_store_n(&g_churn_stop, 0ull, __ATOMIC_RELEASE);
        const long r = u_thread_create(&g_churn_thread, churn_entry, nullptr,
                                       128ull * 1024ull, 0, 0);
        if (r <= 0) fail_stage("churn_create", r);
    }

    /* 7) 等填页完成 */
    u_barrier_wait(&g_fill_bar);
    const u64 fill_ck = combine_ck(g_fill_ck, (int)threads);

    /* 8) 确认 COW 没有写穿回源文件（读源文件第 0 页对照；静态页缓冲避免
     * 占用仅 16 KiB 的主线程用户栈）*/
    if (cow_fd >= 3) {
        const long r = user_pread(cow_fd, g_check_page, kPage, 0);
        if (r != (long)kPage) fail_stage("pread_cow_src", r);
        fill_buffer_pattern(g_io_page, 0x20u + (unsigned)g_id, 0);
        for (u64 i = 0; i < kPage; ++i) {
            if (g_check_page[i] != g_io_page[i])
                fail_stage("cow_src_modified", 0);
        }
    }

    uprintf("ISLAND_ALLOC_DONE id=%lu anon_pages=%lu cow_pages=%lu "
            "shared_files=%d shared_pages=%lu threads=%lu hold_ms=%lu "
            "fill_ck=0x%lx mode=%s\n",
            g_id, g_anon_pages, g_cow_pages, g_sh_count, shared_pages,
            threads, hold_ms, fill_ck, mode);

    /* 9) 低压保持窗口：给 kswapd 追出页的时间 */
    if (hold_ms != 0) (void)user_nanosleep(hold_ms * 1000000ull);

    if (do_churn) {
        __atomic_store_n(&g_churn_stop, 1ull, __ATOMIC_RELEASE);
        if (u_thread_join(&g_churn_thread) != 0)
            fail_stage("churn_join", 0);
        uprintf("ISLAND_CHURN_OK id=%lu iters=%lu\n",
                g_id, __atomic_load_n(&g_churn_iters, __ATOMIC_ACQUIRE));
    }

    /* 10) 跨岛 barrier：多岛同时进入共享页校验 → 并发换入 */
    if (barrier_expected != 0) {
        if (!cross_barrier(barrier_expected))
            fail_stage("cross_barrier", 0);
        const u64 arrived = __atomic_load_n(
            reinterpret_cast<u64*>(g_sync_base), __ATOMIC_ACQUIRE);
        uprintf("ISLAND_BARRIER id=%lu arrived=%lu expected=%lu ok=1\n",
                g_id, arrived, barrier_expected);
    }
    uprintf("ISLAND_VERIFY_START id=%lu\n", g_id);

    /* 11) 放 worker 校验（触发真实被动换入）并 join */
    u_barrier_wait(&g_verify_bar);
    for (u64 k = 0; k < threads; ++k) {
        if (u_thread_join(&g_threads[k]) != 0)
            fail_stage("thread_join", 0);
    }
    const u64 verify_ck = combine_ck(g_ver_ck, (int)threads);
    const u64 shared_ck = combine_ck(g_sh_ck, (int)threads);
    const u64 borrow_ck = combine_ck(g_borrow_ck, (int)threads);
    if (verify_ck != fill_ck) fail_stage("checksum_changed", 0);

    uprintf("ISLAND_ANON_OK id=%lu pages=%lu ck=0x%lx\n",
            g_id, g_anon_pages, verify_ck);
    if (g_cow_pages != 0)
        uprintf("ISLAND_COW_OK id=%lu pages=%lu ck=0x%lx\n",
                g_id, g_cow_pages, verify_ck);
    if (g_sh_count != 0 && g_verify_shared_via_map)
        uprintf("ISLAND_SHARED_OK id=%lu files=%d pages=%lu ck=0x%lx\n",
                g_id, g_sh_count, shared_pages, shared_ck);
    if (g_borrow_base != 0)
        uprintf("ISLAND_BORROW_OK id=%lu pages=%lu ck=0x%lx\n",
                g_id, g_borrow_pages, borrow_ck);
    if (g_sh_count != 0 && !g_verify_shared_via_map) {
        /* 诊断模式：绕过用户映射 PTE/TLB，逐页 pread 经内核页缓存读回，
         * 用于区分「swap 槽数据错」与「旧 PTE/TLB 映射错」。 */
        u64 pck = kFnvOffset;
        for (int f = 0; f < g_sh_count; ++f) {
            for (u64 p = 0; p < g_sh_pages[f]; ++p) {
                pread_all_or_die(g_sh_fd[f], g_io_page, kPage, p * kPage);
                const u64* w =
                    reinterpret_cast<const u64*>(g_io_page);
                for (u64 j = 0; j < kPageWords; ++j) {
                    const u64 want = pat_word(0xA0u + (unsigned)f, p, j);
                    if (w[j] != want) {
                        ueprintf("ISLAND_FAIL shared_pread_mismatch id=%lu "
                                 "file=%d page=%lu word=%lu got=0x%lx "
                                 "want=0x%lx\n",
                                 g_id, f, p, j, w[j], want);
                        user_exit_group(7);
                    }
                    pck = fnv_mix(pck, w[j]);
                }
            }
        }
        uprintf("ISLAND_SHARED_PREAD_OK id=%lu files=%d pages=%lu ck=0x%lx\n",
                g_id, g_sh_count, shared_pages, pck);
    }

    /* 12) 清理：exit 模式故意保留映射，压进程 teardown 释放 SWAPPED 槽 */
    const bool keep_mappings = str_eq(mode, "exit");
    if (!keep_mappings) {
        if (g_sync_base != 0)
            (void)user_munmap(reinterpret_cast<void*>(g_sync_base), kPage);
        for (int f = 0; f < g_sh_count; ++f) {
            if (g_sh_base[f] != 0)
                (void)user_munmap(reinterpret_cast<void*>(g_sh_base[f]),
                                  (unsigned long)(g_sh_pages[f] * kPage));
        }
        if (g_borrow_base != 0)
            (void)user_munmap(reinterpret_cast<void*>(g_borrow_base),
                              (unsigned long)(g_borrow_pages * kPage));
        if (g_cow_base != 0)
            (void)user_munmap(reinterpret_cast<void*>(g_cow_base),
                              (unsigned long)(g_cow_pages * kPage));
        if (g_anon_base != 0)
            (void)user_munmap(reinterpret_cast<void*>(g_anon_base),
                              (unsigned long)(g_anon_pages * kPage));
    }
    for (int f = 0; f < g_sh_count; ++f)
        if (g_sh_fd[f] >= 3) (void)user_close(g_sh_fd[f]);
    if (cow_fd >= 3) {
        (void)user_close(cow_fd);
        (void)user_unlink(cow_path);
    }
    if (g_sync_fd >= 3) (void)user_close(g_sync_fd);

    uprintf("ISLAND_ALL_OK id=%lu mode=%s\n", g_id, mode);
    user_exit(0);
}

}  // namespace

void user_main()
{
    g_bss_anchor[0] = 1;
    if (user_argc() < 2) {
        ueprintf("ISLAND_FAIL usage_no_subcmd argc=%d\n", user_argc());
        user_exit_group(2);
    }
    const char* sub = user_argv(1);
    if (str_eq(sub, "setup")) do_setup();
    if (str_eq(sub, "work")) do_work();
    ueprintf("ISLAND_FAIL unknown_subcmd %s\n", sub);
    user_exit_group(2);
}
