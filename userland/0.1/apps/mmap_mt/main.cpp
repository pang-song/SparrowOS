/* ════════════════════════════════════════════════════════════════════════
 * userland/0.1/apps/mmap_mt/main.cpp — 单进程多线程 file-backed mmap +
 *   跨核 TLB shootdown 非致命验收主程序
 *
 * 依据：Docs/SparrowOS_user_call/mmap_mt_smp_tlb_shootdown_test_draft.md
 *       §2/§4.2/§4.3（v3，设计方拍板复用 boot_cfg_blob 管线）。
 *
 * 拓扑：
 *   · 一个文件 /mt_mmap（i_size = pages*4096，默认 4 页 = 16KiB）确定性
 *     pattern A；同一 fd 同一 [0, len) 映射到 6 个互不重叠 VA：
 *       P0..P2 = MAP_PRIVATE ×3；S0..S2 = MAP_SHARED ×3；
 *   · 6 个 worker T0..T5，ctx.cpu_mask = 1ull << (worker_cpu_base + k)
 *     （默认 pin 到核 0..5）；主线程由 uexec --mt_cpu_mask 0x3f 限制；
 *     主线程也校验 user_cpu_id() 非 -1 且落在配置 main_cpu_mask 内；
 *   · 配置从 /tests/mmap_mt.cfg.blob 读入，直接用现有 blob_parser
 *     （userland/0.1 自有副本 runtime/boot_blob_parser.cpp，内容与内核
 *     src/boot_cfg_parser/boot_blob_parser.cpp 保持字节一致）；
 *     缺失/损坏/缺键明确失败，不静默回退默认值。
 *
 * 每轮（round r，V = 1 + r%3，轮值 mutator = r%6）：
 *   A. 跨核 PUNCH_HOLE stale 判据（非致命）：
 *      pwrite 恢复页 V pattern A → 6 线程经 S0/S1/S2 暖 TLB → 屏障 →
 *      mutator ftruncate(/mt_reuse,0) + fallocate(PUNCH|KEEP, V*4096, 4096)
 *      + 向 /mt_reuse 写 32 页 pattern B 迫使 FPA 复用 → 屏障 →
 *      6 线程读 S0/S1/S2 页 V 应全 0；非 0 打印 MMAP_MT_FAIL punch_stale
 *      并 exit_group(5) → 屏障后 mutator pwrite 恢复页 V pattern A。
 *   B. 跨核 mprotect R→RW 权限 stale 判据：
 *      SM = S[r%3] 整段 mprotect PROT_READ → 6 线程读 SM 页 0 暖 R TLB →
 *      屏障 → mutator 恢复 PROT_READ|PROT_WRITE → 屏障 → 6 线程在 SM
 *      页 0 各自独占字节写值并读回；旧 R TLB 会触发 present=1 #PF 整组
 *      终止（错误内核红判据），正确内核写成功。
 *   C. 数据语义 / 私有隔离 / shared 共享验证：
 *      T0..T2 写各自 Pk 独占 32B slot；6 线程经 S0 写共享 32B slot；
 *      屏障后 6 线程校验 private 各 P 互不可见、写不回源；shared 经
 *      S0/S1/S2 与 pread 互相可见；fstat 确认写页内不扩展 i_size；
 *      每轮 user_cpu_id() 自证仍落在 base+k。
 *
 * 输出：
 *   MMAP_MT_START rounds=.. seed=.. pages=.. main_mask=0x.. worker_base=..
 *   MMAP_MT_ROUND n            （轮值 mutator 每轮打印）
 *   MMAP_MT_ALL_OK             （全过，join 后清理映射/文件，exit 0）
 *   失败：MMAP_MT_FAIL <stage> ... + exit_group(5)
 * ════════════════════════════════════════════════════════════════════════ */

#include "user_runtime.h"
#include "user_thread.h"
#include "user_cpu.h"
#include "user_futex.h"
#include "mmap_mt_test.h"

#include "boot_blob_parser.hpp"
#include "abi/boot_cfg_blob.h"

namespace {

using namespace mt_test;

/* 非空 .bss：check_elf.sh 拒绝 memsz==0 的 RW PT_LOAD。 */
volatile unsigned long g_bss[16];

struct cfg_t {
    u64 rounds;
    u64 seed;
    u64 pages;
    u64 main_mask;
    u64 worker_base;
};

static cfg_t g_cfg;
alignas(8) static unsigned char g_cfg_raw[BOOT_CFG_BLOB_MAX_BYTES];
static unsigned char g_io_page[kPage];
static unsigned char g_b_page[kPage];

struct wslot {
    u64 child_tid;
    u64 stack_base;
    u64 spawn_tid;
};
static wslot g_slots[kWorkers];
static Barrier g_bar;
static long g_fd;
static long g_reuse_fd;
static u64 g_map[6];   /* 0..2 = P0..P2, 3..5 = S0..S2 */
static volatile u64 g_error_count;
/* A3 重读串行化票号：避免 6 核同时 #PF 抓同一 inode 页造成与 TLB 判据无关
 * 的并发缺页竞态；每核仍必须用自己的 TLB/PTE 判断 stale，判据不变。 */
static u64 g_a3_turn;

/* ── 失败输出 ────────────────────────────────────────────────────── */
[[noreturn]] static void fail_stage(const char* stage)
{
    Out o;
    o.reset();
    o.str("MMAP_MT_FAIL ");
    o.str(stage);
    o.end();
    user_exit_group(5);
}

[[noreturn]] static void fail_cfg(const char* stage, const char* key, long rc)
{
    Out o;
    o.reset();
    o.str("MMAP_MT_FAIL ");
    o.str(stage);
    if (key != nullptr) { o.str(" key="); o.str(key); }
    if (rc != 0) { o.str(" rc="); o.sdec(rc); }
    o.end();
    user_exit_group(5);
}

[[noreturn]] static void fail_parse(int rc)
{
    Out o;
    o.reset();
    o.str("MMAP_MT_FAIL cfg_parse rc=");
    o.sdec(rc);
    o.str(" status=");
    o.str(blob_parser::status_name(rc));
    o.end();
    user_exit_group(5);
}

[[noreturn]] static void fail_op(const char* stage, u64 round, int k, long rc)
{
    Out o;
    o.reset();
    o.str("MMAP_MT_FAIL ");
    o.str(stage);
    o.str(" round=");
    o.udec(round);
    o.str(" k=");
    o.sdec(k);
    o.str(" rc=");
    o.sdec(rc);
    o.end();
    user_exit_group(5);
}

[[noreturn]] static void fail_pin(u64 round, int k, u64 got, u64 want)
{
    Out o;
    o.reset();
    o.str("MMAP_MT_FAIL pin round=");
    o.udec(round);
    o.str(" k=");
    o.sdec(k);
    o.str(" cpu=");
    o.sdec((long)got);
    o.str(" want=");
    o.udec(want);
    o.end();
    user_exit_group(5);
}

[[noreturn]] static void fail_punch(u64 round, int k, int via, u64 off,
                                    unsigned got)
{
    Out o;
    o.reset();
    o.str("MMAP_MT_FAIL punch_stale round=");
    o.udec(round);
    o.str(" k=");
    o.sdec(k);
    o.str(" via=S");
    o.sdec(via);
    o.str(" off=");
    o.udec(off);
    o.str(" got=");
    o.udec(got);
    o.str(" want=0");
    o.end();
    user_exit_group(5);
}

[[noreturn]] static void fail_shared(u64 round, int k, int via, u64 off,
                                     unsigned got, unsigned want)
{
    Out o;
    o.reset();
    o.str("MMAP_MT_FAIL shared_visibility round=");
    o.udec(round);
    o.str(" k=");
    o.sdec(k);
    o.str(" via=S");
    o.sdec(via);
    o.str(" off=");
    o.udec(off);
    o.str(" got=");
    o.udec(got);
    o.str(" want=");
    o.udec(want);
    o.end();
    user_exit_group(5);
}

[[noreturn]] static void fail_private(u64 round, int k, const char* what,
                                      int map_i, u64 off, unsigned got,
                                      unsigned want)
{
    Out o;
    o.reset();
    o.str("MMAP_MT_FAIL ");
    o.str(what);
    o.str(" round=");
    o.udec(round);
    o.str(" k=");
    o.sdec(k);
    o.str(" map=P");
    o.sdec(map_i);
    o.str(" off=");
    o.udec(off);
    o.str(" got=");
    o.udec(got);
    o.str(" want=");
    o.udec(want);
    o.end();
    user_exit_group(5);
}

[[noreturn]] static void fail_size(u64 round, u64 got, u64 want)
{
    Out o;
    o.reset();
    o.str("MMAP_MT_FAIL size_extended round=");
    o.udec(round);
    o.str(" size=");
    o.udec(got);
    o.str(" want=");
    o.udec(want);
    o.end();
    user_exit_group(5);
}

[[noreturn]] static void fail_worker_rw(u64 round, int k, u64 off,
                                        unsigned got, unsigned want)
{
    Out o;
    o.reset();
    o.str("MMAP_MT_FAIL mprotect_rw round=");
    o.udec(round);
    o.str(" k=");
    o.sdec(k);
    o.str(" off=");
    o.udec(off);
    o.str(" got=");
    o.udec(got);
    o.str(" want=");
    o.udec(want);
    o.end();
    user_exit_group(5);
}

[[noreturn]] static void fail_barrier(u64 round, int k)
{
    fail_op("barrier", round, k, -EFAULT_V);
}

/* ── 配置解析（复用 blob_parser；仅对 value 切片做类型解释） ────── */
enum cfg_rc_t { CFG_OK = 0, CFG_MISSING = 1, CFG_BAD = 2 };

static cfg_rc_t parse_u64_dec(const char* s, uint32_t n, u64* out)
{
    if (s == nullptr || out == nullptr || n == 0) return CFG_BAD;
    u64 v = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const char c = s[i];
        if (c < '0' || c > '9') return CFG_BAD;
        const u64 d = (u64)(c - '0');
        if (v > (0xFFFFFFFFFFFFFFFFull - d) / 10ull) return CFG_BAD;
        v = v * 10ull + d;
    }
    *out = v;
    return CFG_OK;
}

static cfg_rc_t parse_u64_hex(const char* s, uint32_t n, u64* out)
{
    if (s == nullptr || out == nullptr || n < 3) return CFG_BAD;
    if (s[0] != '0' || (s[1] != 'x' && s[1] != 'X')) return CFG_BAD;
    if (n - 2 > 16) return CFG_BAD;
    u64 v = 0;
    for (uint32_t i = 2; i < n; ++i) {
        const char c = s[i];
        unsigned d = 0;
        if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (unsigned)(c - 'A' + 10);
        else return CFG_BAD;
        v = (v << 4) | (u64)d;
    }
    *out = v;
    return CFG_OK;
}

static cfg_rc_t get_cfg_u64(const blob_parser& pr, const char* key, bool hex,
                            u64* out)
{
    const char* v = nullptr;
    uint32_t vl = 0;
    if (!pr.find(key, &v, &vl)) return CFG_MISSING;
    return hex ? parse_u64_hex(v, vl, out) : parse_u64_dec(v, vl, out);
}

static void need_cfg_u64(const blob_parser& pr, const char* key, bool hex,
                         u64* out)
{
    const cfg_rc_t rc = get_cfg_u64(pr, key, hex, out);
    if (rc == CFG_MISSING) fail_cfg("cfg_key", key, 0);
    if (rc != CFG_OK) fail_cfg("cfg_value", key, 0);
}

static void load_config()
{
    const long fd = user_openat(AT_FDCWD, "/tests/mmap_mt.cfg.blob",
                                O_RDONLY, 0);
    if (fd < 3) fail_cfg("cfg_open", nullptr, fd);

    sparrow_stat st{};
    if (user_fstat((int)fd, &st) != 0) {
        (void)user_close((int)fd);
        fail_cfg("cfg_stat", nullptr, 0);
    }
    if (st.st_size < (long)sizeof(boot_cfg_blob_header) ||
        st.st_size > (long)BOOT_CFG_BLOB_MAX_BYTES) {
        (void)user_close((int)fd);
        fail_cfg("cfg_size", nullptr, (long)st.st_size);
    }

    const u64 want = (u64)st.st_size;
    u64 got = 0;
    while (got < want) {
        const long r = user_read((int)fd, g_cfg_raw + got, want - got);
        if (r <= 0) {
            (void)user_close((int)fd);
            fail_cfg("cfg_read", nullptr, r);
        }
        got += (u64)r;
    }
    (void)user_close((int)fd);

    const boot_cfg_blob_header* hp =
        reinterpret_cast<const boot_cfg_blob_header*>(g_cfg_raw);
    /* 必须先核对 file_bytes 与实际读入长度一致，parser 校验才在静态缓冲内。 */
    if (hp->file_bytes != want) fail_cfg("cfg_size", nullptr, (long)hp->file_bytes);

    int rc = 0;
    blob_parser pr(hp, &rc);
    if (rc != static_cast<int>(blob_parser::parse_status::ok)) fail_parse(rc);

    need_cfg_u64(pr, "test.mmap_mt.rounds", false, &g_cfg.rounds);
    need_cfg_u64(pr, "test.mmap_mt.seed", false, &g_cfg.seed);
    need_cfg_u64(pr, "test.mmap_mt.pages", false, &g_cfg.pages);
    need_cfg_u64(pr, "test.mmap_mt.main_cpu_mask", true, &g_cfg.main_mask);
    need_cfg_u64(pr, "test.mmap_mt.worker_cpu_base", false,
                 &g_cfg.worker_base);

    if (g_cfg.rounds == 0 || g_cfg.rounds > 100000)
        fail_cfg("cfg_range", "test.mmap_mt.rounds", 0);
    if (g_cfg.pages < 4 || g_cfg.pages > 256)
        fail_cfg("cfg_range", "test.mmap_mt.pages", 0);
    if (g_cfg.main_mask == 0)
        fail_cfg("cfg_range", "test.mmap_mt.main_cpu_mask", 0);
    if (g_cfg.worker_base > 58)
        fail_cfg("cfg_range", "test.mmap_mt.worker_cpu_base", 0);
    for (u64 k = 0; k < (u64)kWorkers; ++k) {
        const u64 bit = 1ull << (g_cfg.worker_base + k);
        if ((g_cfg.main_mask & bit) == 0)
            fail_cfg("cfg_range", "test.mmap_mt.main_cpu_mask", 0);
    }
}

/* ── 每轮 pattern 值 ────────────────────────────────────────────── */
static inline unsigned char priv_val(u64 round, int k, u64 i)
{
    return static_cast<unsigned char>(
        ((round * 31ull + (u64)k * 17ull + i * 5ull + 0x80ull) & 0xffull));
}

static inline unsigned char shared_val(u64 round, int k, u64 i)
{
    return static_cast<unsigned char>(
        ((round * 17ull + (u64)k * 29ull + i * 7ull + 0x40ull) & 0xffull));
}

/* ── worker ─────────────────────────────────────────────────────── */
static void wait_barrier(u64 round, int k)
{
    if (!barrier_wait(&g_bar, kWorkers)) fail_barrier(round, k);
}

static void worker_body(int k)
{
    const u64 exp_cpu = g_cfg.worker_base + (u64)k;
    const u64 map_len = g_cfg.pages * kPage;

    const unsigned start_cpu = user_cpu_id();
    if (start_cpu == (unsigned)-1 || (u64)start_cpu != exp_cpu)
        fail_pin(0, k, (u64)start_cpu, exp_cpu);

    for (u64 r = 0; r < g_cfg.rounds; ++r) {
        const int mut = (int)(r % (u64)kWorkers);
        const u64 V = 1ull + (r % 3ull);
        const u64 v_off = V * kPage;
        const int sm_idx = 3 + (int)(r % 3ull);

        /* ── A0：mutator 清 reuse 文件 + 恢复页 V pattern A ── */
        if (k == mut) {
            if (user_ftruncate((int)g_reuse_fd, 0) != 0)
                fail_op("reuse_trunc", r, k, -1);
            fill_page_pat_a(g_io_page, g_cfg.seed, v_off);
            if (pwrite_exact((int)g_fd, g_io_page, kPage, (long)v_off) !=
                (long)kPage)
                fail_op("restore_a", r, k, -1);
        }
        wait_barrier(r, k);

        /* ── A1：全员经 S0/S1/S2 暖页 V TLB ── */
        for (int via = 0; via < 3; ++via)
            warm_page(reinterpret_cast<void*>(g_map[3 + via] + v_off));
        wait_barrier(r, k);

        /* ── A2：mutator punch 页 V + 写 32 页 B 迫使 FPA 复用 ── */
        if (k == mut) {
            if (user_fallocate((int)g_fd,
                               FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                               (long)v_off, kPage) != 0)
                fail_op("punch_op", r, k, -1);
            for (u64 p = 0; p < 32; ++p) {
                if (pwrite_exact((int)g_reuse_fd, g_b_page, kPage,
                                 (long)(p * kPage)) != (long)kPage)
                    fail_op("reuse_write", r, k, -1);
            }
            __atomic_store_n(&g_a3_turn, 0, __ATOMIC_RELEASE);
        }
        wait_barrier(r, k);

        /* ── A3：全员重读 S0/S1/S2 页 V，应全 0（按票号串行访问） ── */
        while (__atomic_load_n(&g_a3_turn, __ATOMIC_ACQUIRE) != (u64)k)
            asm volatile("pause" ::: "memory");
        for (int via = 0; via < 3; ++via) {
            const volatile unsigned char* p =
                reinterpret_cast<const volatile unsigned char*>(
                    g_map[3 + via] + v_off);
            for (u64 off = 0; off < kPage; ++off) {
                const unsigned char v = p[off];
                if (v != 0) fail_punch(r, k, via, off, (unsigned)v);
            }
            asm volatile("" ::: "memory");
        }
        __atomic_store_n(&g_a3_turn, (u64)k + 1ull, __ATOMIC_RELEASE);
        wait_barrier(r, k);

        /* ── A4：mutator 恢复页 V pattern A ── */
        if (k == mut) {
            fill_page_pat_a(g_io_page, g_cfg.seed, v_off);
            if (pwrite_exact((int)g_fd, g_io_page, kPage, (long)v_off) !=
                (long)kPage)
                fail_op("restore_a", r, k, -1);
        }
        wait_barrier(r, k);

        /* ── B0：mutator 把 SM 整段设 PROT_READ ── */
        if (k == mut) {
            if (user_mprotect(reinterpret_cast<void*>(g_map[sm_idx]), map_len,
                              UABI_PROT_READ) != 0)
                fail_op("mprotect_ro", r, k, -1);
        }
        wait_barrier(r, k);

        /* ── B1：全员读 SM 页 0 暖 R TLB ── */
        warm_page(reinterpret_cast<void*>(g_map[sm_idx]));
        wait_barrier(r, k);

        /* ── B2：mutator 恢复 SM PROT_READ|PROT_WRITE ── */
        if (k == mut) {
            if (user_mprotect(reinterpret_cast<void*>(g_map[sm_idx]), map_len,
                              UABI_PROT_READ | UABI_PROT_WRITE) != 0)
                fail_op("mprotect_rw", r, k, -1);
        }
        wait_barrier(r, k);

        /* ── B3：全员写 SM 页 0 各自独占字节并读回 ── */
        {
            volatile unsigned char* p =
                reinterpret_cast<volatile unsigned char*>(g_map[sm_idx]);
            const u64 off = 64ull + (u64)k;
            const unsigned char want =
                static_cast<unsigned char>(((r * 7ull + (u64)k * 13ull +
                                             0x31ull) | 1ull) & 0xffull);
            p[off] = want;
            asm volatile("" ::: "memory");
            const unsigned char got = p[off];
            if (got != want) fail_worker_rw(r, k, off, got, want);
        }
        wait_barrier(r, k);

        /* ── C1：T0..T2 写各自私有映射独占 slot ── */
        if (k < 3) {
            volatile unsigned char* p =
                reinterpret_cast<volatile unsigned char*>(g_map[k]);
            const u64 base = 1024ull + (u64)k * 32ull;
            for (u64 i = 0; i < 32; ++i) p[base + i] = priv_val(r, k, i);
            asm volatile("" ::: "memory");
        }
        wait_barrier(r, k);

        /* ── C2：全员通过 S0 写共享独占 slot ── */
        {
            volatile unsigned char* p =
                reinterpret_cast<volatile unsigned char*>(g_map[3]);
            const u64 base = 256ull + (u64)k * 32ull;
            for (u64 i = 0; i < 32; ++i) p[base + i] = shared_val(r, k, i);
            asm volatile("" ::: "memory");
        }
        wait_barrier(r, k);

        /* ── C3：数据语义 / 私有隔离 / shared 共享 / size / pin ── */
        {
            const unsigned cpu = user_cpu_id();
            if (cpu == (unsigned)-1 || (u64)cpu != exp_cpu)
                fail_pin(r, k, (u64)cpu, exp_cpu);

            /* shared：S0/S1/S2 三 VA 都须看到 6 个 slot 的本轮值 */
            for (int via = 0; via < 3; ++via) {
                const volatile unsigned char* p =
                    reinterpret_cast<const volatile unsigned char*>(
                        g_map[3 + via]);
                for (int kk = 0; kk < kWorkers; ++kk) {
                    const u64 base = 256ull + (u64)kk * 32ull;
                    for (u64 i = 0; i < 32; ++i) {
                        const unsigned want = shared_val(r, kk, i);
                        const unsigned got = p[base + i];
                        if (got != want)
                            fail_shared(r, k, via, base + i, got, want);
                    }
                }
            }
            /* 共享 slot 经 pread 源文件一致 */
            {
                unsigned char buf[192];
                if (pread_exact((int)g_fd, buf, sizeof buf, 256) !=
                    (long)sizeof buf)
                    fail_op("pread_shared", r, k, -1);
                for (int kk = 0; kk < kWorkers; ++kk) {
                    for (u64 i = 0; i < 32; ++i) {
                        const unsigned want = shared_val(r, kk, i);
                        const unsigned got = buf[(u64)kk * 32ull + i];
                        if (got != want)
                            fail_shared(r, k, -1, 256ull + (u64)kk * 32ull + i,
                                        got, want);
                    }
                }
            }

            /* private：P_o 自己的 slot 可见；其它 P_j 仍为初始 pattern；
             * 源 pread 也不被私有写污染。 */
            for (int owner = 0; owner < 3; ++owner) {
                const u64 base = 1024ull + (u64)owner * 32ull;
                for (u64 i = 0; i < 32; ++i) {
                    const unsigned want_own = priv_val(r, owner, i);
                    const unsigned got_own =
                        reinterpret_cast<const volatile unsigned char*>(
                            g_map[owner])[base + i];
                    if (got_own != want_own)
                        fail_private(r, k, "private_isolation", owner,
                                     base + i, got_own, want_own);
                    const unsigned want_init = pat_a(g_cfg.seed, base + i);
                    for (int j = 0; j < 3; ++j) {
                        if (j == owner) continue;
                        const unsigned got_other =
                            reinterpret_cast<const volatile unsigned char*>(
                                g_map[j])[base + i];
                        if (got_other != want_init)
                            fail_private(r, k, "private_isolation", j,
                                         base + i, got_other, want_init);
                    }
                }
            }
            {
                unsigned char pbuf[96];
                if (pread_exact((int)g_fd, pbuf, sizeof pbuf, 1024) !=
                    (long)sizeof pbuf)
                    fail_op("pread_private", r, k, -1);
                for (u64 i = 0; i < 96; ++i) {
                    const unsigned want = pat_a(g_cfg.seed, 1024ull + i);
                    if (pbuf[i] != want)
                        fail_private(r, k, "private_source", 0, 1024ull + i,
                                     pbuf[i], want);
                }
            }

            /* fstat：映射写页内不扩展 i_size（每轮由 k==0 核对一次） */
            if (k == 0) {
                sparrow_stat st{};
                if (user_fstat((int)g_fd, &st) != 0)
                    fail_op("fstat", r, k, -1);
                if (st.st_size != (long)map_len)
                    fail_size(r, (u64)st.st_size, map_len);
            }
        }
        wait_barrier(r, k);

        if (k == mut) {
            Out o;
            o.reset();
            o.str("MMAP_MT_ROUND ");
            o.udec(r);
            o.end();
        }
    }

    user_exit(0);
}

/* 内核入口 rsp 16 对齐；强制 prologue 重对齐以符合 SysV 局部栈假设。 */
#define WORKER_ENTRY(k) \
    __attribute__((force_align_arg_pointer)) void w##k##_entry() { worker_body(k); }
WORKER_ENTRY(0)
WORKER_ENTRY(1)
WORKER_ENTRY(2)
WORKER_ENTRY(3)
WORKER_ENTRY(4)
WORKER_ENTRY(5)
#undef WORKER_ENTRY

void (*const kEntries[kWorkers])() = {
    w0_entry, w1_entry, w2_entry, w3_entry, w4_entry, w5_entry,
};

static bool ranges_overlap(u64 a, u64 alen, u64 b, u64 blen)
{
    return (a < b + blen) && (b < a + alen);
}

static void setup()
{
    g_fd = user_openat(AT_FDCWD, "/mt_mmap",
                       O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (g_fd < 3) fail_cfg("file_open", "/mt_mmap", g_fd);

    for (u64 p = 0; p < g_cfg.pages; ++p) {
        fill_page_pat_a(g_io_page, g_cfg.seed, p * kPage);
        if (pwrite_exact((int)g_fd, g_io_page, kPage, (long)(p * kPage)) !=
            (long)kPage)
            fail_cfg("file_init", "/mt_mmap", -1);
    }

    g_reuse_fd = user_openat(AT_FDCWD, "/mt_reuse",
                             O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (g_reuse_fd < 3) fail_cfg("file_open", "/mt_reuse", g_reuse_fd);
    fill_page_const(g_b_page, 0x5A);

    const u64 len = g_cfg.pages * kPage;
    for (int i = 0; i < 3; ++i) {
        const long r = user_mmap(nullptr, len,
                                 UABI_PROT_READ | UABI_PROT_WRITE,
                                 UABI_MAP_PRIVATE, g_fd, 0);
        if (r <= 0 || ((u64)r & (kPage - 1)) != 0)
            fail_cfg("mmap_private", nullptr, r);
        g_map[i] = (u64)r;
    }
    for (int i = 0; i < 3; ++i) {
        const long r = user_mmap(nullptr, len,
                                 UABI_PROT_READ | UABI_PROT_WRITE,
                                 UABI_MAP_SHARED, g_fd, 0);
        if (r <= 0 || ((u64)r & (kPage - 1)) != 0)
            fail_cfg("mmap_shared", nullptr, r);
        g_map[3 + i] = (u64)r;
    }
    for (int i = 0; i < 6; ++i) {
        if ((g_map[i] & (kPage - 1)) != 0)
            fail_cfg("map_align", nullptr, (long)g_map[i]);
        for (int j = i + 1; j < 6; ++j) {
            if (ranges_overlap(g_map[i], len, g_map[j], len))
                fail_cfg("map_overlap", nullptr, (long)g_map[j]);
        }
    }

    /* 私有映射先全部播种并核对初始 pattern（此后源文件变化不退写私有页）。 */
    for (int i = 0; i < 3; ++i) {
        const volatile unsigned char* p =
            reinterpret_cast<const volatile unsigned char*>(g_map[i]);
        for (u64 pg = 0; pg < g_cfg.pages; ++pg) {
            for (u64 off = 0; off < kPage; off += 257) {
                const unsigned got = p[pg * kPage + off];
                const unsigned want = pat_a(g_cfg.seed, pg * kPage + off);
                if (got != want)
                    fail_private(0, -1, "private_seed", i, pg * kPage + off,
                                 got, want);
            }
            const unsigned got_last = p[pg * kPage + kPage - 1];
            const unsigned want_last =
                pat_a(g_cfg.seed, pg * kPage + kPage - 1);
            if (got_last != want_last)
                fail_private(0, -1, "private_seed", i,
                             pg * kPage + kPage - 1, got_last, want_last);
        }
        /* 页 0 全字节核对（供后续 private isolation 基准） */
        for (u64 off = 0; off < kPage; ++off) {
            const unsigned got = p[off];
            const unsigned want = pat_a(g_cfg.seed, off);
            if (got != want)
                fail_private(0, -1, "private_seed", i, off, got, want);
        }
    }

    /* 共享映射也在主线程先触达各页，安装好 PTE/驻留页；后续 6 线程并发
     * 暖 TLB/写 slot 时不再并发触发首次缺页（聚焦跨核 TLB 判据）。 */
    for (int i = 3; i < 6; ++i) {
        const volatile unsigned char* p =
            reinterpret_cast<const volatile unsigned char*>(g_map[i]);
        for (u64 pg = 0; pg < g_cfg.pages; ++pg) {
            const unsigned got = p[pg * kPage];
            const unsigned want = pat_a(g_cfg.seed, pg * kPage);
            if (got != want)
                fail_private(0, -1, "shared_seed", i, pg * kPage, got, want);
            const unsigned got_last = p[pg * kPage + kPage - 1];
            const unsigned want_last =
                pat_a(g_cfg.seed, pg * kPage + kPage - 1);
            if (got_last != want_last)
                fail_private(0, -1, "shared_seed", i,
                             pg * kPage + kPage - 1, got_last, want_last);
        }
    }
}

}  // namespace

int main(int, char**)
{
    g_bss[0] = 1;
    load_config();

    const unsigned main_cpu = user_cpu_id();
    if (main_cpu == (unsigned)-1)
        fail_stage("cpu_id_unsupported");
    if (main_cpu >= 64 ||
        (g_cfg.main_mask & (1ull << main_cpu)) == 0)
        fail_pin(0, -1, (u64)main_cpu, g_cfg.main_mask);

    {
        Out o;
        o.reset();
        o.str("MMAP_MT_START rounds=");
        o.udec(g_cfg.rounds);
        o.str(" seed=");
        o.udec(g_cfg.seed);
        o.str(" pages=");
        o.udec(g_cfg.pages);
        o.str(" main_mask=0x");
        o.hex(g_cfg.main_mask);
        o.str(" worker_base=");
        o.udec(g_cfg.worker_base);
        o.str(" main_cpu=");
        o.udec((u64)main_cpu);
        o.end();
    }

    setup();

    for (int k = 0; k < kWorkers; ++k) {
        g_slots[k].child_tid = 1;
        g_slots[k].stack_base = 0;
        g_slots[k].spawn_tid = 0;
        const u64 mask = 1ull << (g_cfg.worker_base + (u64)k);
        const long tid = spawn_thread(kEntries[k], mask,
                                      &g_slots[k].child_tid,
                                      &g_slots[k].stack_base);
        if (tid <= 0) fail_cfg("worker_spawn", nullptr, tid);
        g_slots[k].spawn_tid = (u64)tid;
    }

    for (int k = 0; k < kWorkers; ++k) {
        if (!join_child(&g_slots[k].child_tid))
            fail_cfg("worker_join", nullptr, k);
    }
    if (__atomic_load_n(&g_error_count, __ATOMIC_ACQUIRE) != 0)
        fail_stage("error_count");

    const u64 len = g_cfg.pages * kPage;
    for (int i = 0; i < 6; ++i) {
        if (user_munmap(reinterpret_cast<void*>(g_map[i]), len) != 0)
            fail_cfg("munmap", nullptr, i);
    }
    for (int k = 0; k < kWorkers; ++k) {
        if (user_munmap(reinterpret_cast<void*>(g_slots[k].stack_base),
                        kStackBytes) != 0)
            fail_cfg("munmap_stack", nullptr, k);
    }
    if (user_close((int)g_fd) != 0) fail_cfg("close", nullptr, g_fd);
    if (user_unlink("/mt_mmap") != 0) fail_cfg("unlink", nullptr, 0);
    if (user_close((int)g_reuse_fd) != 0)
        fail_cfg("close", nullptr, g_reuse_fd);
    if (user_unlink("/mt_reuse") != 0) fail_cfg("unlink", nullptr, 1);

    {
        Out o;
        o.reset();
        o.str("MMAP_MT_ALL_OK");
        o.end();
    }
    user_exit(0);
}
