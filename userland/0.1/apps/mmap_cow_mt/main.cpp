/* ════════════════════════════════════════════════════════════════════════
 * userland/0.1/apps/mmap_cow_mt/main.cpp — 单进程多线程 mmap CoW + ELF
 *   加载改革压测（panic hunt 主程序）
 *
 * 背景：
 *   · master 合入 mmap 预映射 / MAP_PRIVATE BORROWED 只读罩 + 写时 CoW
 *     （S1–S4），并把 ELF PT_LOAD 文件部分统一改为 private_file_t +
 *     装载期只读借用预映射；
 *   · 这些新路径的并发窗口集中在：多核对同一 alias 的 present 写 CoW、
 *     多 private_file 同源 inode 的 borrow_count / 反指链、mprotect 私有
 *     改可写先撤 BORROWED、punch/truncate 失效与延迟退休、以及 ELF 可写
 *     段借用页首次写 CoW。
 *
 * 拓扑（复用 mmap_mt_test.h 与既有 boot_cfg_blob 管线）：
 *   · 单进程 6 worker（T0..T5 pin 到 worker_base+k，默认核 0..5）；
 *     主线程由 uexec --mt_cpu_mask 0x3f 限制，核 6/7 不运行本 AS；
 *   · 配置 /tests/mmap_cow_mt.cfg.blob（configs/mmap_cow_mt.cfg，
 *     boot_cfg_blob_builder 生成），键前缀 test.mmap_cow_mt.*；
 *   · 源码文件：
 *       /cw_a  —— 主 CoW 源（稳定 pattern A，不 truncate/punch）
 *       /cw_sh —— punch 失效源（每轮原地 PUNCH_HOLE + pwrite 恢复）
 *       /cw_tr —— truncate 粘缩/回增长源（0 → 原大 + pwrite 恢复）
 *       /cw_reuse —— 失效后写满迫使 FPA 复用旧帧
 *       /cw_exit  —— 进程退出前保留混合借用/CoW 映射（teardown 压测）
 *
 * 每轮 phase：
 *   0) ELF 可写段首次写 CoW（仅 round 0）：所有 worker 并发写大 .data
 *      数组（8 页 + partial 尾页文件背衬），竞争 ELF private_file 借用页
 *      CoW；随后核对全部 slot。
 *   A) 每 worker 并发 mmap 新 MAP_PRIVATE RW → 读借用罩 → mprotect R
 *      → mprotect RW（撤 BORROWED PTE）→ 写全页触发 CoW → 校验 → munmap；
 *      k==0 经 pread 核对源文件未变。
 *   B) 共享同一 MAP_PRIVATE RW VA：6 核同时对同一 alias 写 CoW（同 private
 *      file 竞争 winner）→ 校验 6 slot → mutator mprotect R 跨核读暖 TLB
 *      → mprotect RW → 再写第二 slot → 校验 → munmap。
 *   C) 每 worker 各自映射 /cw_sh；mutator 连续 punch_hole + 写 reuse 迫使
 *      帧复用 + pwrite 恢复，其余 worker 并发读（反复 pin 借用 alias）；
 *      屏障后每页必须是恢复后的 pattern 或合法私有零页（source hole 回退），
 *      旧 TLB/复用帧/半页撕裂会暴露。
 *   D) 每 worker 映射 /cw_tr 三次（18 个 private_file 同源 inode，跨越
 *      反指链 16 项批次）：map0 偶数页写 CoW、奇数页保持借用，map1/2 全部
 *      借用；mutator truncate 0 → write reuse → 恢复大小 + pwrite；屏障后
 *      校验 map0 偶数页 D4 保留私改值、奇数页与 map1/2 重新读到 pattern。
 *   末轮后主线程保留 `/cw_exit` 混合映射直接 exit，覆盖进程 teardown。
 *
 * 输出：
 *   MMAP_COW_MT_START rounds=.. seed=.. pages=.. main_mask=0x.. worker_base=..
 *   MMAP_COW_MT_ROUND n（每 8 轮由 mutator 打印）
 *   MMAP_COW_MT_ALL_OK（exit 0）
 *   失败：MMAP_COW_MT_FAIL <stage> ... + exit_group(5)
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

/* 大型非零 .data：ELF PT_LOAD 文件部分被装载为 private_file_t 并预先
 * 只读借用罩。首次写每页触发 CoW（8 个整页 + 1 字节 partial 尾页）。 */
#define E16 "AAAAAAAAAAAAAAAA"
#define E64 E16 E16 E16 E16
#define E256 E64 E64 E64 E64
#define E1024 E256 E256 E256 E256
#define E4096 E1024 E1024 E1024 E1024
volatile char g_elf_data[8 * 4096 + 1] = {
    E4096 E4096 E4096 E4096 E4096 E4096 E4096 E4096
};
#undef E4096
#undef E1024
#undef E256
#undef E64
#undef E16

constexpr int kElfPages = 8;

struct cfg_t {
    u64 rounds;
    u64 seed;
    u64 pages;
    u64 main_mask;
    u64 worker_base;
};

static cfg_t g_cfg;
alignas(8) static unsigned char g_cfg_raw[BOOT_CFG_BLOB_MAX_BYTES];
static unsigned char g_scratch[kPage];

struct wslot {
    u64 child_tid;
    u64 stack_base;
    u64 spawn_tid;
};
static wslot g_slots[kWorkers];

/* 压测专用 spin sense barrier：不经过 futex 阻塞路径，避免把 group-terminate
 * 与 futex_wake_killed 的边界混进 CoW 压测判据；同时保持 6 核真正并发起跑。 */
struct spin_barrier {
    alignas(8) u64 arrived;
    alignas(8) u64 gen;
};
static spin_barrier g_bar;

static long g_fd_a;
static long g_fd_p;
static long g_fd_t;
static long g_fd_reuse;
static volatile u64 g_common;

/* ── 失败输出 ────────────────────────────────────────────────────── */
[[noreturn]] static void fail_stage(const char* stage)
{
    Out o;
    o.reset();
    o.str("MMAP_COW_MT_FAIL ");
    o.str(stage);
    o.end();
    user_exit_group(5);
}

[[noreturn]] static void fail_cfg(const char* stage, const char* key, long rc)
{
    Out o;
    o.reset();
    o.str("MMAP_COW_MT_FAIL ");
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
    o.str("MMAP_COW_MT_FAIL cfg_parse rc=");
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
    o.str("MMAP_COW_MT_FAIL ");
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

[[noreturn]] static void fail_byte(const char* stage, u64 round, int k,
                                   u64 off, unsigned got, unsigned want)
{
    Out o;
    o.reset();
    o.str("MMAP_COW_MT_FAIL ");
    o.str(stage);
    o.str(" round=");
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

[[noreturn]] static void fail_pin(u64 round, int k, u64 got, u64 want)
{
    Out o;
    o.reset();
    o.str("MMAP_COW_MT_FAIL pin round=");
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

/* ── 配置解析（复用 userland/0.1 自有副本 blob_parser，与 mmap_mt 同源） ── */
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
    const long fd = user_openat(AT_FDCWD, "/tests/mmap_cow_mt.cfg.blob",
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
    if (hp->file_bytes != want) fail_cfg("cfg_size", nullptr, (long)hp->file_bytes);

    int rc = 0;
    blob_parser pr(hp, &rc);
    if (rc != static_cast<int>(blob_parser::parse_status::ok)) fail_parse(rc);

    need_cfg_u64(pr, "test.mmap_cow_mt.rounds", false, &g_cfg.rounds);
    need_cfg_u64(pr, "test.mmap_cow_mt.seed", false, &g_cfg.seed);
    need_cfg_u64(pr, "test.mmap_cow_mt.pages", false, &g_cfg.pages);
    need_cfg_u64(pr, "test.mmap_cow_mt.main_cpu_mask", true, &g_cfg.main_mask);
    need_cfg_u64(pr, "test.mmap_cow_mt.worker_cpu_base", false,
                 &g_cfg.worker_base);

    if (g_cfg.rounds == 0 || g_cfg.rounds > 100000)
        fail_cfg("cfg_range", "test.mmap_cow_mt.rounds", 0);
    if (g_cfg.pages < 4 || g_cfg.pages > 64)
        fail_cfg("cfg_range", "test.mmap_cow_mt.pages", 0);
    if (g_cfg.main_mask == 0)
        fail_cfg("cfg_range", "test.mmap_cow_mt.main_cpu_mask", 0);
    if (g_cfg.worker_base > 58)
        fail_cfg("cfg_range", "test.mmap_cow_mt.worker_cpu_base", 0);
    for (u64 k = 0; k < (u64)kWorkers; ++k) {
        const u64 bit = 1ull << (g_cfg.worker_base + k);
        if ((g_cfg.main_mask & bit) == 0)
            fail_cfg("cfg_range", "test.mmap_cow_mt.main_cpu_mask", 0);
    }
}

/* ── 每轮确定性值 ────────────────────────────────────────────────── */
static inline unsigned char own_val(u64 round, int k, u64 pg, u64 i)
{
    return static_cast<unsigned char>(
        ((round * 31ull + (u64)k * 17ull + pg * 13ull + i * 5ull + 0x21ull) &
         0xffull));
}

static inline unsigned char cow_val(u64 round, int k, u64 pg, u64 i)
{
    return static_cast<unsigned char>(
        ((round * 19ull + (u64)k * 43ull + pg * 7ull + i * 3ull + 0x48ull) &
         0xffull));
}

static inline unsigned char cow2_val(u64 round, int k, u64 pg, u64 i)
{
    return static_cast<unsigned char>(
        ((round * 23ull + (u64)k * 53ull + pg * 11ull + i * 9ull + 0x91ull) &
         0xffull));
}

static inline unsigned char tr_val(u64 round, int k, u64 pg, u64 i)
{
    return static_cast<unsigned char>(
        ((round * 29ull + (u64)k * 61ull + pg * 5ull + i * 7ull + 0xB5ull) &
         0xffull));
}

static inline unsigned char elf_val(int k, u64 pg, u64 i)
{
    return static_cast<unsigned char>(
        (((u64)k * 37ull + pg * 23ull + i * 3ull + 0x5Du) & 0xffull));
}

/* ── 通用校验/映射辅助 ───────────────────────────────────────────── */
static void bwait(u64 round, int k)
{
    const u64 gen = __atomic_load_n(&g_bar.gen, __ATOMIC_ACQUIRE);
    const u64 arrived =
        __atomic_add_fetch(&g_bar.arrived, 1, __ATOMIC_ACQ_REL);
    if (arrived == (u64)kWorkers) {
        __atomic_store_n(&g_bar.arrived, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_bar.gen, gen + 1, __ATOMIC_RELEASE);
        return;
    }
    while (__atomic_load_n(&g_bar.gen, __ATOMIC_ACQUIRE) == gen)
        asm volatile("pause" ::: "memory");
    (void)round;
    (void)k;
}

static u64 map_private_or_fail(long fd, u64 len, u64 round, int k,
                               const char* stage)
{
    const long r = user_mmap(nullptr, len, UABI_PROT_READ | UABI_PROT_WRITE,
                             UABI_MAP_PRIVATE, fd, 0);
    if (r <= 0 || ((u64)r & (kPage - 1ull)) != 0)
        fail_op(stage, round, k, r);
    return (u64)r;
}

static void verify_pattern(u64 va, u64 len, const char* stage, u64 round, int k)
{
    const volatile unsigned char* p =
        reinterpret_cast<const volatile unsigned char*>(va);
    for (u64 off = 0; off < len; ++off) {
        const unsigned got = p[off];
        const unsigned want = pat_a(g_cfg.seed, off);
        if (got != want) fail_byte(stage, round, k, off, got, want);
    }
}

/* phase C 专用：punch_hole 窗口内并发读缺页可能合法回退为「私有零页」
 * （source hole → private copy 0），其余页读回恢复后的 pattern。因此逐页
 * 要求整页全 pattern 或整页全零；出现复用帧 / 半页撕裂仍判失败。 */
static void verify_pattern_or_zero(u64 va, u64 len, const char* stage,
                                   u64 round, int k)
{
    const volatile unsigned char* p =
        reinterpret_cast<const volatile unsigned char*>(va);
    for (u64 pg = 0; pg * kPage < len; ++pg) {
        const u64 page_off = pg * kPage;
        const u64 n = (len - page_off > kPage) ? kPage : (len - page_off);
        bool all_pat = true;
        bool all_zero = true;
        for (u64 i = 0; i < n; ++i) {
            const unsigned got = p[page_off + i];
            if (got != 0) all_zero = false;
            if (got != pat_a(g_cfg.seed, page_off + i)) all_pat = false;
            if (!all_pat && !all_zero) {
                const unsigned want = pat_a(g_cfg.seed, page_off + i);
                fail_byte(stage, round, k, page_off + i, got, want);
            }
        }
    }
}

static void verify_source_file(long fd, u64 len, const char* stage,
                               u64 round, int k)
{
    for (u64 pg = 0; pg * kPage < len; ++pg) {
        const u64 off = pg * kPage;
        const u64 n = (len - off > kPage) ? kPage : (len - off);
        if (pread_exact((int)fd, g_scratch, n, (long)off) != (long)n)
            fail_op(stage, round, k, -1);
        for (u64 i = 0; i < n; ++i) {
            const unsigned got = g_scratch[i];
            const unsigned want = pat_a(g_cfg.seed, off + i);
            if (got != want)
                fail_byte(stage, round, k, off + i, got, want);
        }
    }
}

static void restore_source_file(long fd, u64 len, u64 round, int k,
                                const char* stage)
{
    for (u64 pg = 0; pg * kPage < len; ++pg) {
        const u64 off = pg * kPage;
        const u64 n = (len - off > kPage) ? kPage : (len - off);
        for (u64 i = 0; i < n; ++i)
            g_scratch[i] = pat_a(g_cfg.seed, off + i);
        if (pwrite_exact((int)fd, g_scratch, n, (long)off) != (long)n)
            fail_op(stage, round, k, -1);
    }
}

/* ── 0) ELF .data 首次写 CoW 压测（所有 worker 并发） ───────────── */
static void elf_data_cow_phase(int k)
{
    bwait(0, k);
    volatile unsigned char* d = reinterpret_cast<volatile unsigned char*>(
        const_cast<char*>(&g_elf_data[0]));
    for (int pg = 0; pg < kElfPages; ++pg) {
        const u64 base = (u64)pg * kPage + (u64)k * 32ull;
        for (u64 i = 0; i < 32; ++i) d[base + i] = elf_val(k, (u64)pg, i);
        asm volatile("" ::: "memory");
    }
    bwait(0, k);
    for (int pg = 0; pg < kElfPages; ++pg) {
        const u64 page_base = (u64)pg * kPage;
        for (int kk = 0; kk < kWorkers; ++kk) {
            for (u64 i = 0; i < 32; ++i) {
                const unsigned want = elf_val(kk, (u64)pg, i);
                const unsigned got = d[page_base + (u64)kk * 32ull + i];
                if (got != want)
                    fail_byte("elf_cow", 0, k, page_base + (u64)kk * 32ull + i,
                              got, want);
            }
        }
        /* slot 区之外的 .data 初始 'A' 必须仍完整（CoW 复制整页）。 */
        for (u64 off = 512; off < 640; ++off) {
            const unsigned got = d[page_base + off];
            if (got != (unsigned)'A')
                fail_byte("elf_tail", 0, k, page_base + off, got, (unsigned)'A');
        }
    }
    bwait(0, k);
}

/* ── A) 每 worker 独立 private map：mmap/mprotect 撤借用 + CoW ──── */
static void phase_a(u64 r, int k, u64 len)
{
    const u64 m = map_private_or_fail(g_fd_a, len, r, k, "a_mmap");
    verify_pattern(m, len, "a_read", r, k);

    if (user_mprotect(reinterpret_cast<void*>(m), len, UABI_PROT_READ) != 0)
        fail_op("a_mprotect_ro", r, k, -1);
    verify_pattern(m, len, "a_read_ro", r, k);
    if (user_mprotect(reinterpret_cast<void*>(m), len,
                      UABI_PROT_READ | UABI_PROT_WRITE) != 0)
        fail_op("a_mprotect_rw", r, k, -1);

    volatile unsigned char* p =
        reinterpret_cast<volatile unsigned char*>(m);
    for (u64 pg = 0; pg < g_cfg.pages; ++pg) {
        const u64 base = pg * kPage + (u64)k * 32ull;
        for (u64 i = 0; i < 32; ++i)
            p[base + i] = own_val(r, k, pg, i);
        asm volatile("" ::: "memory");
    }
    for (u64 pg = 0; pg < g_cfg.pages; ++pg) {
        const u64 base = pg * kPage + (u64)k * 32ull;
        for (u64 i = 0; i < 32; ++i) {
            const unsigned want = own_val(r, k, pg, i);
            const unsigned got = p[base + i];
            if (got != want) fail_byte("a_own", r, k, base + i, got, want);
        }
        const unsigned got_orig = p[pg * kPage + 512];
        const unsigned want_orig = pat_a(g_cfg.seed, pg * kPage + 512);
        if (got_orig != want_orig)
            fail_byte("a_copy_tail", r, k, pg * kPage + 512, got_orig,
                      want_orig);
    }
    if (user_munmap(reinterpret_cast<void*>(m), len) != 0)
        fail_op("a_munmap", r, k, -1);
    bwait(r, k);
    if (k == 0) verify_source_file(g_fd_a, len, "a_source", r, k);
    bwait(r, k);
}

/* ── B) 共享同一 private VA：6 核同 alias CoW 竞争 + mprotect 往返 ── */
static void phase_b(u64 r, int k, u64 len)
{
    const int mut = (int)(r % (u64)kWorkers);
    if (k == mut) {
        const u64 m = map_private_or_fail(g_fd_a, len, r, k, "b_mmap");
        __atomic_store_n(&g_common, m, __ATOMIC_RELEASE);
    }
    bwait(r, k);
    const u64 m = __atomic_load_n(&g_common, __ATOMIC_ACQUIRE);
    volatile unsigned char* p =
        reinterpret_cast<volatile unsigned char*>(m);

    verify_pattern(m, len, "b_read_pre", r, k);
    bwait(r, k);

    /* 6 核同时对同一页写不同 slot → 同一 borrowed alias 并发 CoW。 */
    for (u64 pg = 0; pg < g_cfg.pages; ++pg) {
        const u64 base = pg * kPage + (u64)k * 32ull;
        for (u64 i = 0; i < 32; ++i) p[base + i] = cow_val(r, k, pg, i);
        asm volatile("" ::: "memory");
    }
    bwait(r, k);
    for (u64 pg = 0; pg < g_cfg.pages; ++pg) {
        const u64 page_base = pg * kPage;
        for (int kk = 0; kk < kWorkers; ++kk) {
            const u64 base = page_base + (u64)kk * 32ull;
            for (u64 i = 0; i < 32; ++i) {
                const unsigned want = cow_val(r, kk, pg, i);
                const unsigned got = p[base + i];
                if (got != want)
                    fail_byte("b_cow", r, k, base + i, got, want);
            }
        }
        {
            const unsigned got = p[page_base + 512];
            const unsigned want = pat_a(g_cfg.seed, page_base + 512);
            if (got != want)
                fail_byte("b_cow_tail", r, k, page_base + 512, got, want);
        }
    }
    bwait(r, k);

    if (k == mut) {
        if (user_mprotect(reinterpret_cast<void*>(m), len,
                          UABI_PROT_READ) != 0)
            fail_op("b_mprotect_ro", r, k, -1);
    }
    bwait(r, k);

    for (u64 pg = 0; pg < g_cfg.pages; ++pg) {
        const u64 page_base = pg * kPage;
        for (int kk = 0; kk < kWorkers; ++kk) {
            const u64 base = page_base + (u64)kk * 32ull;
            for (u64 i = 0; i < 32; ++i) {
                const unsigned want = cow_val(r, kk, pg, i);
                const unsigned got = p[base + i];
                if (got != want)
                    fail_byte("b_read_ro", r, k, base + i, got, want);
            }
        }
    }
    bwait(r, k);

    if (k == mut) {
        if (user_mprotect(reinterpret_cast<void*>(m), len,
                          UABI_PROT_READ | UABI_PROT_WRITE) != 0)
            fail_op("b_mprotect_rw", r, k, -1);
    }
    bwait(r, k);

    for (u64 pg = 0; pg < g_cfg.pages; ++pg) {
        const u64 base = pg * kPage + 256ull + (u64)k * 32ull;
        for (u64 i = 0; i < 32; ++i) p[base + i] = cow2_val(r, k, pg, i);
        asm volatile("" ::: "memory");
    }
    bwait(r, k);
    for (u64 pg = 0; pg < g_cfg.pages; ++pg) {
        const u64 page_base = pg * kPage;
        for (int kk = 0; kk < kWorkers; ++kk) {
            const u64 base = page_base + 256ull + (u64)kk * 32ull;
            for (u64 i = 0; i < 32; ++i) {
                const unsigned want = cow2_val(r, kk, pg, i);
                const unsigned got = p[base + i];
                if (got != want)
                    fail_byte("b_rw_write", r, k, base + i, got, want);
            }
        }
    }
    bwait(r, k);

    if (k == mut) {
        if (user_munmap(reinterpret_cast<void*>(m), len) != 0)
            fail_op("b_munmap", r, k, -1);
    }
    bwait(r, k);
}

/* ── C) punch_hole 失效 vs 多核并发读 pin/借用重建 ──────────────── */
static void phase_c(u64 r, int k, u64 len)
{
    const int mut = (int)((r + 1ull) % (u64)kWorkers);
    const u64 m = map_private_or_fail(g_fd_p, len, r, k, "c_mmap");
    verify_pattern(m, len, "c_read_pre", r, k);
    bwait(r, k);

    if (k == mut) {
        const u64 nq = g_cfg.pages - 1ull;  /* >= 3 */
        for (u64 it = 0; it < 4; ++it) {
            const u64 V = 1ull + ((r + it) % nq);
            if (user_fallocate(
                    (int)g_fd_p,
                    FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                    (long)(V * kPage), kPage) != 0)
                fail_op("c_punch", r, k, -1);
            /* 写 8 页 reuse 文件，迫使刚好释放的帧被复用。 */
            for (u64 i = 0; i < kPage; ++i)
                g_scratch[i] = static_cast<unsigned char>(0xC3u ^ (i & 0xffu));
            for (u64 pg = 0; pg < 8; ++pg) {
                if (pwrite_exact((int)g_fd_reuse, g_scratch, kPage,
                                 (long)(pg * kPage)) != (long)kPage)
                    fail_op("c_reuse", r, k, -1);
            }
            for (u64 i = 0; i < kPage; ++i)
                g_scratch[i] = pat_a(g_cfg.seed, V * kPage + i);
            if (pwrite_exact((int)g_fd_p, g_scratch, kPage,
                             (long)(V * kPage)) != (long)kPage)
                fail_op("c_restore", r, k, -1);
        }
    } else {
        const volatile unsigned char* p =
            reinterpret_cast<const volatile unsigned char*>(m);
        volatile u32 sink = 0;
        for (u64 pass = 0; pass < 32; ++pass) {
            for (u64 pg = 0; pg < g_cfg.pages; ++pg) {
                const u64 off = (pass * 257ull + (u64)k * 17ull) & (kPage - 1);
                sink += p[pg * kPage + off];
                asm volatile("" ::: "memory");
            }
        }
        (void)sink;
    }
    bwait(r, k);
    verify_pattern_or_zero(m, len, "c_read_post", r, k);
    bwait(r, k);
    if (user_munmap(reinterpret_cast<void*>(m), len) != 0)
        fail_op("c_munmap", r, k, -1);
    bwait(r, k);
}

/* ── D) truncate 0→regrow：18 个 private_file 借用撤除 + D4 保留 ── */
static void phase_d(u64 r, int k, u64 len)
{
    const int mut = (int)((r + 2ull) % (u64)kWorkers);
    u64 maps[3];
    for (int i = 0; i < 3; ++i) {
        maps[i] = map_private_or_fail(g_fd_t, len, r, k, "d_mmap");
        verify_pattern(maps[i], len, "d_read_pre", r, k);
    }
    /* map0 偶数页写 CoW，奇数页保持借用；map1/map2 全借用。 */
    {
        volatile unsigned char* p0 =
            reinterpret_cast<volatile unsigned char*>(maps[0]);
        for (u64 pg = 0; pg < g_cfg.pages; pg += 2) {
            const u64 base = pg * kPage + (u64)k * 32ull;
            for (u64 i = 0; i < 32; ++i) p0[base + i] = tr_val(r, k, pg, i);
            asm volatile("" ::: "memory");
        }
        for (u64 pg = 0; pg < g_cfg.pages; pg += 2) {
            const u64 base = pg * kPage + (u64)k * 32ull;
            for (u64 i = 0; i < 32; ++i) {
                const unsigned want = tr_val(r, k, pg, i);
                const unsigned got = p0[base + i];
                if (got != want) fail_byte("d_cow", r, k, base + i, got, want);
            }
        }
    }
    bwait(r, k);

    if (k == mut) {
        if (user_ftruncate((int)g_fd_t, 0) != 0)
            fail_op("d_trunc0", r, k, -1);
        for (u64 i = 0; i < kPage; ++i)
            g_scratch[i] = static_cast<unsigned char>(0xC5u ^ (i & 0xffu));
        for (u64 pg = 0; pg < 16; ++pg) {
            if (pwrite_exact((int)g_fd_reuse, g_scratch, kPage,
                             (long)(pg * kPage)) != (long)kPage)
                fail_op("d_reuse", r, k, -1);
        }
        if (user_ftruncate((int)g_fd_t, len) != 0)
            fail_op("d_regrow", r, k, -1);
        restore_source_file(g_fd_t, len, r, k, "d_restore");
    }
    bwait(r, k);

    {
        volatile unsigned char* p0 =
            reinterpret_cast<volatile unsigned char*>(maps[0]);
        for (u64 pg = 0; pg < g_cfg.pages; ++pg) {
            const u64 page_base = pg * kPage;
            if ((pg & 1ull) == 0) {
                const u64 base = page_base + (u64)k * 32ull;
                for (u64 i = 0; i < 32; ++i) {
                    const unsigned want = tr_val(r, k, pg, i);
                    const unsigned got = p0[base + i];
                    if (got != want)
                        fail_byte("d_d4_own", r, k, base + i, got, want);
                }
                const unsigned got_orig = p0[page_base + 512];
                const unsigned want_orig =
                    pat_a(g_cfg.seed, page_base + 512);
                if (got_orig != want_orig)
                    fail_byte("d_d4_tail", r, k, page_base + 512, got_orig,
                              want_orig);
            } else {
                for (u64 i = 0; i < kPage; ++i) {
                    const unsigned want = pat_a(g_cfg.seed, page_base + i);
                    const unsigned got = p0[page_base + i];
                    if (got != want)
                        fail_byte("d_borrow_re", r, k, page_base + i, got,
                                  want);
                }
            }
        }
    }
    for (int i = 1; i < 3; ++i)
        verify_pattern(maps[i], len, "d_borrow_map", r, k);
    bwait(r, k);
    for (int i = 0; i < 3; ++i) {
        if (user_munmap(reinterpret_cast<void*>(maps[i]), len) != 0)
            fail_op("d_munmap", r, k, -1);
    }
    bwait(r, k);
}

/* ── worker ─────────────────────────────────────────────────────── */
static void worker_body(int k)
{
    const u64 exp_cpu = g_cfg.worker_base + (u64)k;
    const unsigned start_cpu = user_cpu_id();
    if (start_cpu == (unsigned)-1 || (u64)start_cpu != exp_cpu)
        fail_pin(0, k, (u64)start_cpu, exp_cpu);

    const u64 len = g_cfg.pages * kPage;

    elf_data_cow_phase(k);

    for (u64 r = 0; r < g_cfg.rounds; ++r) {
        const unsigned cpu = user_cpu_id();
        if (cpu == (unsigned)-1 || (u64)cpu != exp_cpu)
            fail_pin(r, k, (u64)cpu, exp_cpu);

        phase_a(r, k, len);
        phase_b(r, k, len);
        phase_c(r, k, len);
        phase_d(r, k, len);

        if (k == (int)(r % (u64)kWorkers) && (r % 8ull) == 7ull) {
            Out o;
            o.reset();
            o.str("MMAP_COW_MT_ROUND ");
            o.udec(r);
            o.end();
        }
    }

    user_exit(0);
}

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

static void setup_files()
{
    for (u64 i = 0; i < kPage; ++i)
        g_scratch[i] = static_cast<unsigned char>(0x3Cu + (i & 0x3fu));

    g_fd_a = user_openat(AT_FDCWD, "/cw_a", O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (g_fd_a < 3) fail_cfg("open_a", "/cw_a", g_fd_a);
    restore_source_file(g_fd_a, g_cfg.pages * kPage, 0, -1, "init_a");

    g_fd_p = user_openat(AT_FDCWD, "/cw_sh", O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (g_fd_p < 3) fail_cfg("open_p", "/cw_sh", g_fd_p);
    restore_source_file(g_fd_p, g_cfg.pages * kPage, 0, -1, "init_p");

    g_fd_t = user_openat(AT_FDCWD, "/cw_tr", O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (g_fd_t < 3) fail_cfg("open_t", "/cw_tr", g_fd_t);
    restore_source_file(g_fd_t, g_cfg.pages * kPage, 0, -1, "init_t");

    g_fd_reuse = user_openat(AT_FDCWD, "/cw_reuse",
                             O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (g_fd_reuse < 3) fail_cfg("open_reuse", "/cw_reuse", g_fd_reuse);
}

/* 退出前保留一个混合借用/CoW 映射（不 munmap / unlink 后退出），
 * 覆盖 private_file_t 进程 teardown 的 borrowed 退休与反指摘链。 */
static void leave_teardown_mapping()
{
    const long fd = user_openat(AT_FDCWD, "/cw_exit",
                                O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 3) fail_cfg("open_exit", "/cw_exit", fd);
    const u64 len = 4 * kPage;
    for (u64 off = 0; off < len; off += kPage) {
        for (u64 i = 0; i < kPage; ++i)
            g_scratch[i] = pat_a(g_cfg.seed, off + i);
        if (pwrite_exact((int)fd, g_scratch, kPage, (long)off) != (long)kPage)
            fail_cfg("write_exit", "/cw_exit", -1);
    }
    const long m = user_mmap(nullptr, len,
                             UABI_PROT_READ | UABI_PROT_WRITE,
                             UABI_MAP_PRIVATE, fd, 0);
    if (m <= 0) fail_cfg("mmap_exit", nullptr, m);
    volatile unsigned char* p = reinterpret_cast<volatile unsigned char*>(m);
    for (u64 off = 0; off < len; ++off) {
        if (p[off] != pat_a(g_cfg.seed, off))
            fail_cfg("read_exit", nullptr, off);
    }
    p[kPage + 7] = 0x5A;   /* 页 1 CoW */
    p[3 * kPage + 11] = 0xA5; /* 页 3 CoW；页 0/2 保持借用 */
    if (user_unlink("/cw_exit") != 0) fail_cfg("unlink_exit", nullptr, 0);
    (void)user_close((int)fd);
}

}  // namespace

int main(int, char**)
{
    g_bss[0] = 1;
    load_config();

    const unsigned main_cpu = user_cpu_id();
    if (main_cpu == (unsigned)-1)
        fail_stage("cpu_id_unsupported");
    if (main_cpu >= 64 || (g_cfg.main_mask & (1ull << main_cpu)) == 0)
        fail_pin(0, -1, (u64)main_cpu, g_cfg.main_mask);

    {
        Out o;
        o.reset();
        o.str("MMAP_COW_MT_START rounds=");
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

    setup_files();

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
        while (__atomic_load_n(&g_slots[k].child_tid, __ATOMIC_ACQUIRE) != 0)
            asm volatile("pause" ::: "memory");
    }

    const u64 len = g_cfg.pages * kPage;
    for (int k = 0; k < kWorkers; ++k) {
        if (user_munmap(reinterpret_cast<void*>(g_slots[k].stack_base),
                        kStackBytes) != 0)
            fail_cfg("munmap_stack", nullptr, k);
    }
    if (user_close((int)g_fd_a) != 0) fail_cfg("close_a", nullptr, g_fd_a);
    if (user_unlink("/cw_a") != 0) fail_cfg("unlink_a", nullptr, 0);
    if (user_close((int)g_fd_p) != 0) fail_cfg("close_p", nullptr, g_fd_p);
    if (user_unlink("/cw_sh") != 0) fail_cfg("unlink_p", nullptr, 1);
    if (user_close((int)g_fd_t) != 0) fail_cfg("close_t", nullptr, g_fd_t);
    if (user_unlink("/cw_tr") != 0) fail_cfg("unlink_t", nullptr, 2);
    if (user_close((int)g_fd_reuse) != 0)
        fail_cfg("close_reuse", nullptr, g_fd_reuse);
    if (user_unlink("/cw_reuse") != 0)
        fail_cfg("unlink_reuse", nullptr, 3);

    (void)len;
    leave_teardown_mapping();

    {
        Out o;
        o.reset();
        o.str("MMAP_COW_MT_ALL_OK");
        o.end();
    }
    user_exit(0);
}
