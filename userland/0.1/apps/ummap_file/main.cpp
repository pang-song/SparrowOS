/* ════════════════════════════════════════════════════════════════════════
 * userland/0.1/apps/ummap_file/main.cpp — 0.2.2 文件背衬验收
 *   MAP_PRIVATE（第 3 步）+ MAP_SHARED（第 4 步）
 *
 * 契约：Docs/SparrowOS_user_call/vfs_0.2.2_tmpfs_mmap.md §3/§4/§6 第 3/4 步。
 * 覆盖分组 A/B/C 中非 kill 项（被 kill 的负例在独立程序/Script 条目里）：
 *   T-MM-02/03 MAP_PRIVATE 只读/私有写语义
 *   T-MM-04  MAP_SHARED 只读：write(fd) 后映射可见、再写已映射页映射读到新值
 *   T-MM-05  MAP_SHARED 可写：映射写 → pread 与另一 shared 映射一致；不扩展 i_size
 *   T-MM-06  offset=4096 映射第二页内容正确（private + shared）
 *   T-MM-07  100 字节文件映射 4096：尾零逐字节为 0（private + shared）
 *   T-MM-09  空文件/offset>=i_size mmap 成功（越界页访问 kill 在专用程序里）
 *   T-MM-14  参数/边界/打开模式负例（精确 errno）
 *   T-MM-11  PUNCH_HOLE 后映射与 pread 读 0、size 不变、nr_pages 回落（private+shared）
 *   T-MM-12  整段/部分 munmap、同文件两 VA（private 独立 / shared 共享一致）
 *   T-MM-10① truncate 缩小后保留页/尾零正常（被截页 kill 在 ummap_trunc_kill）
 *   T-MM-13  close / unlink 后映射仍可读（private + shared）；statfs 无泄漏
 *   T-MM-15  mprotect 文件背衬（private + shared）：生效、失败不半改
 *
 * 只依赖既有 syscall shim；无 libc / STL。
 * 失败输出 "UMMAP_FAIL <stage>" 并 exit(5)；全过输出 "UMMAP_ALL_OK" exit(0)。
 * 注意：主程序在全部测量完成前不写 stdout，避免 /stdout.txt 的 tmpfs 页
 * 变化干扰 statfs f_bfree 对账。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user_runtime.h"

namespace {

bool emit(const char* s, unsigned long n)
{
    const long w = user_write(1, s, n);
    return w == (long)n;
}

[[noreturn]] void fail(const char* line, unsigned long n)
{
    (void)emit(line, n);
    user_exit(5);
}

#define FAIL_STAGE(stage) \
    fail("UMMAP_FAIL " stage "\n", sizeof("UMMAP_FAIL " stage "\n") - 1)

[[noreturn]] void fail_stage(const char* stage)
{
    (void)emit("UMMAP_FAIL ", 11);
    unsigned long n = 0;
    while (stage[n] != '\0') ++n;
    (void)emit(stage, n);
    (void)emit("\n", 1);
    user_exit(5);
}

constexpr unsigned long kPage = 4096;
constexpr unsigned long kMode = 0644;
constexpr unsigned long kCreat = O_CREAT | O_RDWR | O_TRUNC;

static unsigned char g_wr[3 * kPage];
static unsigned char g_buf[kPage];
static sparrow_stat g_st;
static sparrow_statfs g_fs0;
static sparrow_statfs g_fs1;
static sparrow_statfs g_fs2;

inline unsigned char file_byte(unsigned seed, unsigned long off)
{
    unsigned long v = off * 37ul + (unsigned long)seed * 11ul + (off >> 8) * 5ul;
    return static_cast<unsigned char>(v & 0xffu);
}

void fill_buf(unsigned char* dst, unsigned long len, unsigned seed,
              unsigned long base_off)
{
    for (unsigned long i = 0; i < len; ++i)
        dst[i] = file_byte(seed, base_off + i);
}

unsigned char peek8(const void* p, unsigned long off)
{
    return static_cast<const volatile unsigned char*>(p)[off];
}

void poke8(void* p, unsigned long off, unsigned char v)
{
    static_cast<volatile unsigned char*>(p)[off] = v;
}

bool same_buf(const void* a, const void* b, unsigned long n)
{
    const unsigned char* x = static_cast<const unsigned char*>(a);
    const unsigned char* y = static_cast<const unsigned char*>(b);
    for (unsigned long i = 0; i < n; ++i)
        if (x[i] != y[i]) return false;
    return true;
}

bool check_region(const void* map, unsigned long off, unsigned long len,
                  unsigned seed, unsigned long file_off)
{
    for (unsigned long i = 0; i < off + len; ++i) {
        if (i < off) continue;
        const unsigned char want = file_byte(seed, file_off + (i - off));
        if (peek8(map, i) != want) return false;
    }
    return true;
}

long write_exact(int fd, const void* buf, unsigned long n)
{
    const unsigned char* p = static_cast<const unsigned char*>(buf);
    unsigned long done = 0;
    while (done < n) {
        const long w = user_write(fd, p + done, n - done);
        if (w <= 0) return w;
        done += (unsigned long)w;
    }
    return (long)n;
}

long pread_exact(int fd, void* buf, unsigned long n, long off)
{
    unsigned char* p = static_cast<unsigned char*>(buf);
    unsigned long done = 0;
    while (done < n) {
        const long r = user_pread(fd, p + done, n - done, off + (long)done);
        if (r <= 0) return r == 0 ? (long)done : r;
        done += (unsigned long)r;
    }
    return (long)n;
}

long pwrite_exact(int fd, const void* buf, unsigned long n, long off)
{
    const unsigned char* p = static_cast<const unsigned char*>(buf);
    unsigned long done = 0;
    while (done < n) {
        const long w = user_pwrite(fd, p + done, n - done, off + (long)done);
        if (w <= 0) return w;
        done += (unsigned long)w;
    }
    return (long)n;
}

/* 建文件并写 pages 页（每页 seed 不同：base_seed + page）。返回 fd 或负。 */
long make_file(const char* path, unsigned long pages, unsigned base_seed)
{
    const long fd = user_openat(AT_FDCWD, path, kCreat, kMode);
    if (fd < 3) return fd;
    for (unsigned long p = 0; p < pages; ++p) {
        fill_buf(g_wr, kPage, base_seed + (unsigned)p, 0);
        if (write_exact((int)fd, g_wr, kPage) != (long)kPage) {
            (void)user_close((int)fd);
            return -1;
        }
    }
    return fd;
}

/* mmap 成功判据：正数、页对齐。 */
bool map_ok(long r)
{
    return r > 0 && (static_cast<unsigned long>(r) & (kPage - 1)) == 0;
}

void expect_err(long got, long want, const char* stage)
{
    if (got != want) fail_stage(stage);
}

}  // namespace

void user_main()
{
    if (user_statfs("/", &g_fs0) != 0) FAIL_STAGE("statfs_base");

    /* ── T-MM-02：只读 MAP_PRIVATE 读回源 payload ─────────────────── */
    {
        const long fd = make_file("/mm02", 1, 0x10);
        if (fd < 3) FAIL_STAGE("mm02_create");
        const long map = user_mmap(nullptr, kPage, UABI_PROT_READ,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) FAIL_STAGE("mm02_mmap");
        if (!check_region(reinterpret_cast<void*>(map), 0, 512, 0x10, 0))
            FAIL_STAGE("mm02_data");
        if (user_munmap(reinterpret_cast<void*>(map), kPage) != 0)
            FAIL_STAGE("mm02_munmap");
        if (user_close((int)fd) != 0) FAIL_STAGE("mm02_close");
        if (user_unlink("/mm02") != 0) FAIL_STAGE("mm02_unlink");
    }

    /* ── T-MM-03：可写 MAP_PRIVATE 私有语义 ────────────────────────── */
    {
        const long fd = make_file("/mm03", 1, 0x20);
        if (fd < 3) FAIL_STAGE("mm03_create");
        fill_buf(g_buf, kPage, 0x20, 0);
        const long map = user_mmap(nullptr, kPage,
                                   UABI_PROT_READ | UABI_PROT_WRITE,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) FAIL_STAGE("mm03_mmap");
        void* p = reinterpret_cast<void*>(map);
        /* 首次读触发懒播种 */
        if (peek8(p, 0) != g_buf[0] || peek8(p, 4095) != g_buf[4095])
            FAIL_STAGE("mm03_seed");
        /* 私改映射：映射立即可见 */
        for (unsigned long i = 0; i < 32; ++i) poke8(p, i, 0xC0 ^ (unsigned char)i);
        for (unsigned long i = 0; i < 32; ++i)
            if (peek8(p, i) != (unsigned char)(0xC0 ^ (unsigned char)i))
                FAIL_STAGE("mm03_private_visible");
        /* pread 源仍为原值 */
        if (pread_exact((int)fd, g_wr, 64, 0) != 64) FAIL_STAGE("mm03_pread_len");
        if (!same_buf(g_wr, g_buf, 64)) FAIL_STAGE("mm03_pread_original");
        /* 已播种私有页不随源写变化；源 pread 看到新值 */
        fill_buf(g_buf, 64, 0x99, 0);
        if (pwrite_exact((int)fd, g_buf, 64, 0) != 64) FAIL_STAGE("mm03_pwrite");
        for (unsigned long i = 0; i < 32; ++i)
            if (peek8(p, i) != (unsigned char)(0xC0 ^ (unsigned char)i))
                FAIL_STAGE("mm03_source_write_isolated");
        if (pread_exact((int)fd, g_wr, 64, 0) != 64) FAIL_STAGE("mm03_pread2_len");
        if (!same_buf(g_wr, g_buf, 64)) FAIL_STAGE("mm03_source_new");
        if (user_munmap(p, kPage) != 0) FAIL_STAGE("mm03_munmap");
        if (user_close((int)fd) != 0) FAIL_STAGE("mm03_close");
        if (user_unlink("/mm03") != 0) FAIL_STAGE("mm03_unlink");
    }

    /* ── T-MM-06：offset=4096 映射第二页 ───────────────────────────── */
    {
        const long fd = make_file("/mm06", 2, 0x30);
        if (fd < 3) FAIL_STAGE("mm06_create");
        const long map = user_mmap(nullptr, kPage, UABI_PROT_READ,
                                   UABI_MAP_PRIVATE, fd, kPage);
        if (!map_ok(map)) FAIL_STAGE("mm06_mmap");
        for (unsigned long i = 0; i < kPage; i += 17) {
            if (peek8(reinterpret_cast<void*>(map), i) !=
                file_byte(0x31, i))
                FAIL_STAGE("mm06_data");
        }
        if (peek8(reinterpret_cast<void*>(map), 0) == file_byte(0x30, 0))
            FAIL_STAGE("mm06_page_mix");
        if (user_munmap(reinterpret_cast<void*>(map), kPage) != 0)
            FAIL_STAGE("mm06_munmap");
        if (user_close((int)fd) != 0) FAIL_STAGE("mm06_close");
        if (user_unlink("/mm06") != 0) FAIL_STAGE("mm06_unlink");
    }

    /* ── T-MM-07：100 字节映射 4096，尾零；空/offset>=i_size 允许 mmap ── */
    {
        const long fd = user_openat(AT_FDCWD, "/mm07", kCreat, kMode);
        if (fd < 3) FAIL_STAGE("mm07_create");
        fill_buf(g_buf, 100, 0x40, 0);
        if (write_exact((int)fd, g_buf, 100) != 100) FAIL_STAGE("mm07_write");
        const long map = user_mmap(nullptr, kPage, UABI_PROT_READ,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) FAIL_STAGE("mm07_mmap");
        const void* p = reinterpret_cast<void*>(map);
        for (unsigned long i = 0; i < 100; ++i) {
            if (peek8(p, i) != file_byte(0x40, i)) FAIL_STAGE("mm07_head");
        }
        for (unsigned long i = 100; i < kPage; ++i) {
            if (peek8(p, i) != 0) FAIL_STAGE("mm07_tail_zero");
        }
        if (user_munmap(const_cast<void*>(p), kPage) != 0)
            FAIL_STAGE("mm07_munmap");
        if (user_close((int)fd) != 0) FAIL_STAGE("mm07_close");
        if (user_unlink("/mm07") != 0) FAIL_STAGE("mm07_unlink");
    }
    {
        /* 空文件 MAP_PRIVATE 映射（file_bytes=0）成功返回 VMA；不访问。 */
        const long fd = user_openat(AT_FDCWD, "/mm07e", kCreat, kMode);
        if (fd < 3) FAIL_STAGE("mm07e_create");
        const long map = user_mmap(nullptr, kPage, UABI_PROT_READ,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) FAIL_STAGE("mm07e_mmap");
        if (user_munmap(reinterpret_cast<void*>(map), kPage) != 0)
            FAIL_STAGE("mm07e_munmap");
        if (user_close((int)fd) != 0) FAIL_STAGE("mm07e_close");
        if (user_unlink("/mm07e") != 0) FAIL_STAGE("mm07e_unlink");
    }
    {
        /* offset >= i_size：允许建 VMA（file_bytes=0），不访问。 */
        const long fd = make_file("/mm07o", 1, 0x41);
        if (fd < 3) FAIL_STAGE("mm07o_create");
        const long map = user_mmap(nullptr, kPage, UABI_PROT_READ,
                                   UABI_MAP_PRIVATE, fd, kPage);
        if (!map_ok(map)) FAIL_STAGE("mm07o_mmap");
        if (user_munmap(reinterpret_cast<void*>(map), kPage) != 0)
            FAIL_STAGE("mm07o_munmap");
        if (user_close((int)fd) != 0) FAIL_STAGE("mm07o_close");
        if (user_unlink("/mm07o") != 0) FAIL_STAGE("mm07o_unlink");
    }

    /* ── T-MM-11：PUNCH_HOLE 后映射与 pread 读 0、size 不变、nr_pages 回落 ── */
    {
        const long fd = make_file("/mm11", 2, 0x50);
        if (fd < 3) FAIL_STAGE("mm11_create");
        if (user_statfs("/", &g_fs1) != 0) FAIL_STAGE("mm11_fs1");
        const long map = user_mmap(nullptr, 2 * kPage, UABI_PROT_READ,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) FAIL_STAGE("mm11_mmap");
        if (user_fallocate((int)fd,
                           FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                           0, kPage) != 0)
            FAIL_STAGE("mm11_punch");
        if (user_fstat((int)fd, &g_st) != 0) FAIL_STAGE("mm11_fstat");
        if (g_st.st_size != (long)(2 * kPage)) FAIL_STAGE("mm11_size");
        if (user_statfs("/", &g_fs2) != 0) FAIL_STAGE("mm11_fs2");
        if (g_fs2.f_bfree != g_fs1.f_bfree + 1)
            FAIL_STAGE("mm11_nr_pages_drop");
        for (unsigned long i = 0; i < kPage; ++i) g_buf[i] = 0;
        if (pread_exact((int)fd, g_wr, kPage, 0) != (long)kPage)
            FAIL_STAGE("mm11_pread_len");
        for (unsigned long i = 0; i < kPage; ++i)
            if (g_wr[i] != 0) FAIL_STAGE("mm11_pread_zero");
        /* 映射页 0（未 touch 过）首次访问读源洞 → 全 0；页 1 仍为原内容。 */
        const void* p = reinterpret_cast<void*>(map);
        for (unsigned long i = 0; i < kPage; ++i)
            if (peek8(p, i) != 0) FAIL_STAGE("mm11_map_zero");
        for (unsigned long i = 0; i < kPage; i += 29)
            if (peek8(p, kPage + i) != file_byte(0x51, i))
                FAIL_STAGE("mm11_map_page1");
        if (user_statfs("/", &g_fs1) != 0) FAIL_STAGE("mm11_fs3");
        if (g_fs1.f_bfree != g_fs2.f_bfree)
            FAIL_STAGE("mm11_private_touch_not_tmpfs");
        if (user_munmap(const_cast<void*>(p), 2 * kPage) != 0)
            FAIL_STAGE("mm11_munmap");
        if (user_close((int)fd) != 0) FAIL_STAGE("mm11_close");
        if (user_unlink("/mm11") != 0) FAIL_STAGE("mm11_unlink");
    }

    /* ── T-MM-12：部分 munmap 挖洞 + 同文件两 VA 独立私有 ─────────── */
    {
        const long fd = make_file("/mm12", 3, 0x60);
        if (fd < 3) FAIL_STAGE("mm12_create");
        const long map = user_mmap(nullptr, 3 * kPage,
                                   UABI_PROT_READ | UABI_PROT_WRITE,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) FAIL_STAGE("mm12_mmap");
        void* p = reinterpret_cast<void*>(map);
        /* 触达三页并验证内容，再私改中间页确认不回源。 */
        for (unsigned page = 0; page < 3; ++page) {
            for (unsigned long i = 0; i < kPage; i += 31) {
                if (peek8(p, page * kPage + i) !=
                    file_byte(0x60 + page, i))
                    FAIL_STAGE("mm12_seed");
            }
        }
        poke8(p, kPage, 0xA7);
        if (pread_exact((int)fd, g_wr, 1, (long)kPage) != 1)
            FAIL_STAGE("mm12_pread_mid");
        if (g_wr[0] != file_byte(0x61, 0)) FAIL_STAGE("mm12_source_intact");

        /* 中间页挖洞：保留段仍可读写，第三页 host_off 偏移正确。 */
        if (user_munmap(static_cast<unsigned char*>(p) + kPage, kPage) != 0)
            FAIL_STAGE("mm12_partial_munmap");
        for (unsigned long i = 0; i < kPage; i += 19) {
            if (peek8(p, i) != file_byte(0x60, i))
                FAIL_STAGE("mm12_keep_page0");
            if (peek8(p, 2 * kPage + i) != file_byte(0x62, i))
                FAIL_STAGE("mm12_keep_page2");
        }
        poke8(p, 2 * kPage + 3, 0x5C);
        if (peek8(p, 2 * kPage + 3) != 0x5C)
            FAIL_STAGE("mm12_keep_page2_write");
        if (user_munmap(p, 3 * kPage) != 0)
            FAIL_STAGE("mm12_cleanup_munmap");

        /* 同文件两 VA：各自独立私有语义；unmap A 不影响 B。 */
        const long ma = user_mmap(nullptr, 2 * kPage,
                                  UABI_PROT_READ | UABI_PROT_WRITE,
                                  UABI_MAP_PRIVATE, fd, 0);
        const long mb = user_mmap(nullptr, 2 * kPage,
                                  UABI_PROT_READ | UABI_PROT_WRITE,
                                  UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(ma) || !map_ok(mb)) FAIL_STAGE("mm12_two_va_mmap");
        void* pa = reinterpret_cast<void*>(ma);
        void* pb = reinterpret_cast<void*>(mb);
        if (peek8(pa, 0) != file_byte(0x60, 0) ||
            peek8(pb, 0) != file_byte(0x60, 0))
            FAIL_STAGE("mm12_two_va_seed");
        poke8(pa, 0, 0x11);
        if (peek8(pa, 0) != 0x11 || peek8(pb, 0) != file_byte(0x60, 0))
            FAIL_STAGE("mm12_two_va_isolated_a");
        poke8(pb, 0, 0x22);
        if (peek8(pa, 0) != 0x11 || peek8(pb, 0) != 0x22)
            FAIL_STAGE("mm12_two_va_isolated_b");
        if (pread_exact((int)fd, g_wr, 1, 0) != 1 ||
            g_wr[0] != file_byte(0x60, 0))
            FAIL_STAGE("mm12_two_va_source_intact");
        if (user_munmap(pa, 2 * kPage) != 0) FAIL_STAGE("mm12_unmap_a");
        if (peek8(pb, 0) != 0x22) FAIL_STAGE("mm12_b_alive_after_a");
        if (user_munmap(pb, 2 * kPage) != 0) FAIL_STAGE("mm12_unmap_b");
        if (user_close((int)fd) != 0) FAIL_STAGE("mm12_close");
        if (user_unlink("/mm12") != 0) FAIL_STAGE("mm12_unlink");
    }

    /* ── T-MM-10①：truncate 缩小后保留页/尾零正常 ──────────────────── */
    {
        const long fd = make_file("/mm10", 3, 0x70);
        if (fd < 3) FAIL_STAGE("mm10_create");
        const long map = user_mmap(nullptr, 3 * kPage,
                                   UABI_PROT_READ | UABI_PROT_WRITE,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) FAIL_STAGE("mm10_mmap");
        void* p = reinterpret_cast<void*>(map);
        /* 先触达第 3 页（映射可用），保留第 1 页未播种用于截断后读尾零。 */
        poke8(p, 2 * kPage, 0x7E);
        if (peek8(p, 2 * kPage) != 0x7E) FAIL_STAGE("mm10_touch_page2");
        if (user_ftruncate((int)fd, 100) != 0) FAIL_STAGE("mm10_truncate");
        if (user_fstat((int)fd, &g_st) != 0) FAIL_STAGE("mm10_fstat");
        if (g_st.st_size != 100) FAIL_STAGE("mm10_size");
        /* 未播种页 0 首次访问按新 i_size 播种：前 100 字节 + 尾零。 */
        for (unsigned long i = 0; i < 100; ++i) {
            if (peek8(p, i) != file_byte(0x70, i))
                FAIL_STAGE("mm10_keep_head");
        }
        for (unsigned long i = 100; i < kPage; ++i) {
            if (peek8(p, i) != 0) FAIL_STAGE("mm10_keep_tail_zero");
        }
        /* 已播种私有页（第 2 页旧私有内容）按 R-02 版本边界保留。 */
        if (peek8(p, 2 * kPage) != 0x7E) FAIL_STAGE("mm10_private_kept");
        if (user_munmap(p, 3 * kPage) != 0) FAIL_STAGE("mm10_munmap");
        if (user_close((int)fd) != 0) FAIL_STAGE("mm10_close");
        if (user_unlink("/mm10") != 0) FAIL_STAGE("mm10_unlink");
    }

    /* ── mprotect 文件背衬（D8/LF-14）+ 含洞失败不半改 ─────────────── */
    {
        const long fd = make_file("/mmprot", 3, 0x80);
        if (fd < 3) FAIL_STAGE("mmprot_create");
        const long map = user_mmap(nullptr, 3 * kPage,
                                   UABI_PROT_READ | UABI_PROT_WRITE,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) FAIL_STAGE("mmprot_mmap");
        void* p = reinterpret_cast<void*>(map);
        for (unsigned page = 0; page < 3; ++page) {
            for (unsigned long i = 0; i < kPage; i += 47)
                if (peek8(p, page * kPage + i) !=
                    file_byte(0x80 + page, i))
                    FAIL_STAGE("mmprot_seed");
        }
        poke8(p, kPage, 0x91);
        if (user_mprotect(static_cast<unsigned char*>(p) + kPage, kPage,
                          UABI_PROT_READ) != 0)
            FAIL_STAGE("mmprot_ro");
        if (peek8(p, kPage) != 0x91) FAIL_STAGE("mmprot_ro_read");
        if (user_mprotect(static_cast<unsigned char*>(p) + kPage, kPage,
                          UABI_PROT_READ | UABI_PROT_WRITE) != 0)
            FAIL_STAGE("mmprot_rw");
        poke8(p, kPage + 1, 0x92);
        if (peek8(p, kPage + 1) != 0x92) FAIL_STAGE("mmprot_rw_write");
        /* 含洞范围 mprotect：整笔 -ENOMEM 且原映射权限不变。 */
        {
            const long m2 = user_mmap(nullptr, 2 * kPage,
                                      UABI_PROT_READ | UABI_PROT_WRITE,
                                      UABI_MAP_PRIVATE, fd, 0);
            if (!map_ok(m2)) FAIL_STAGE("mmprot_hole_mmap");
            void* q = reinterpret_cast<void*>(m2);
            if (user_munmap(static_cast<unsigned char*>(q) + kPage,
                            kPage) != 0)
                FAIL_STAGE("mmprot_hole_munmap");
            const int pr = user_mprotect(q, 2 * kPage, UABI_PROT_READ);
            if (pr != -ENOMEM_V) FAIL_STAGE("mmprot_hole_errno");
            poke8(q, 2, 0x93);
            if (peek8(q, 2) != 0x93) FAIL_STAGE("mmprot_hole_no_half");
            if (user_munmap(q, 2 * kPage) != 0)
                FAIL_STAGE("mmprot_hole_cleanup");
        }
        if (user_munmap(p, 3 * kPage) != 0) FAIL_STAGE("mmprot_munmap");
        if (user_close((int)fd) != 0) FAIL_STAGE("mmprot_close");
        if (user_unlink("/mmprot") != 0) FAIL_STAGE("mmprot_unlink");
    }

    /* ════════════════════════════════════════════════════════════════
     * 第 4 步：MAP_SHARED（文件背衬直绑 inode 页缓存）
     * ════════════════════════════════════════════════════════════════ */

    /* ── T-MM-04：write(fd) 后 shared 只读映射可见；再写已映射页映射读到新值 ── */
    {
        const long fd = make_file("/sm04", 1, 0xB0);
        if (fd < 3) FAIL_STAGE("sm04_create");
        const long map = user_mmap(nullptr, kPage, UABI_PROT_READ,
                                   UABI_MAP_SHARED, fd, 0);
        if (!map_ok(map)) FAIL_STAGE("sm04_mmap");
        const void* p = reinterpret_cast<const void*>(map);
        if (peek8(p, 0) != file_byte(0xB0, 0) ||
            peek8(p, 4095) != file_byte(0xB0, 4095))
            FAIL_STAGE("sm04_initial");
        /* 已映射页再由 write(fd) 改：共享页缓存同一 chunk，映射可见新值。 */
        fill_buf(g_buf, 64, 0xB9, 0);
        if (pwrite_exact((int)fd, g_buf, 64, 0) != 64)
            FAIL_STAGE("sm04_pwrite");
        for (unsigned long i = 0; i < 64; ++i)
            if (peek8(p, i) != g_buf[i]) FAIL_STAGE("sm04_write_visible");
        if (user_munmap(const_cast<void*>(p), kPage) != 0)
            FAIL_STAGE("sm04_munmap");
        if (user_close((int)fd) != 0) FAIL_STAGE("sm04_close");
        if (user_unlink("/sm04") != 0) FAIL_STAGE("sm04_unlink");
    }

    /* ── T-MM-05：shared 写 → pread 与另一 shared 映射读回；不扩展 i_size ── */
    {
        const long fd = user_openat(AT_FDCWD, "/sm05", kCreat, kMode);
        if (fd < 3) FAIL_STAGE("sm05_create");
        fill_buf(g_buf, 100, 0xC0, 0);
        if (write_exact((int)fd, g_buf, 100) != 100) FAIL_STAGE("sm05_write");
        const long ma = user_mmap(nullptr, kPage,
                                  UABI_PROT_READ | UABI_PROT_WRITE,
                                  UABI_MAP_SHARED, fd, 0);
        if (!map_ok(ma)) FAIL_STAGE("sm05_mmap_a");
        const long mb = user_mmap(nullptr, kPage, UABI_PROT_READ,
                                  UABI_MAP_SHARED, fd, 0);
        if (!map_ok(mb)) FAIL_STAGE("sm05_mmap_b");
        unsigned char* pa = reinterpret_cast<unsigned char*>(ma);
        const void* pb = reinterpret_cast<const void*>(mb);
        if (peek8(pa, 0) != file_byte(0xC0, 0)) FAIL_STAGE("sm05_seed_a");
        for (unsigned long i = 0; i < 32; ++i)
            poke8(pa, i, static_cast<unsigned char>(0x40 + i));
        for (unsigned long i = 0; i < 32; ++i) {
            const unsigned char want = static_cast<unsigned char>(0x40 + i);
            if (peek8(pa, i) != want) FAIL_STAGE("sm05_map_write_visible");
            if (peek8(pb, i) != want) FAIL_STAGE("sm05_second_map_visible");
        }
        if (pread_exact((int)fd, g_wr, 32, 0) != 32)
            FAIL_STAGE("sm05_pread_len");
        for (unsigned long i = 0; i < 32; ++i)
            if (g_wr[i] != static_cast<unsigned char>(0x40 + i))
                FAIL_STAGE("sm05_pread_visible");
        /* 映射写不得扩展 i_size：写页内尾段（offset 200 >= i_size 100）后 size 仍 100。 */
        poke8(pa, 200, 0x77);
        if (user_fstat((int)fd, &g_st) != 0) FAIL_STAGE("sm05_fstat");
        if (g_st.st_size != 100) FAIL_STAGE("sm05_size_not_extended");
        if (peek8(pa, 200) != 0x77) FAIL_STAGE("sm05_tail_write_visible");
        if (user_munmap(pa, kPage) != 0) FAIL_STAGE("sm05_munmap_a");
        if (user_munmap(const_cast<void*>(pb), kPage) != 0)
            FAIL_STAGE("sm05_munmap_b");
        if (user_close((int)fd) != 0) FAIL_STAGE("sm05_close");
        if (user_unlink("/sm05") != 0) FAIL_STAGE("sm05_unlink");
    }

    /* ── T-MM-06(shared)：offset=4096 映射第二页 ───────────────────── */
    {
        const long fd = make_file("/sm06", 2, 0xD0);
        if (fd < 3) FAIL_STAGE("sm06_create");
        const long map = user_mmap(nullptr, kPage, UABI_PROT_READ,
                                   UABI_MAP_SHARED, fd, kPage);
        if (!map_ok(map)) FAIL_STAGE("sm06_mmap");
        const void* p = reinterpret_cast<const void*>(map);
        for (unsigned long i = 0; i < kPage; i += 23)
            if (peek8(p, i) != file_byte(0xD1, i))
                FAIL_STAGE("sm06_data");
        if (peek8(p, 0) == file_byte(0xD0, 0))
            FAIL_STAGE("sm06_page_mix");
        if (user_munmap(const_cast<void*>(p), kPage) != 0)
            FAIL_STAGE("sm06_munmap");
        if (user_close((int)fd) != 0) FAIL_STAGE("sm06_close");
        if (user_unlink("/sm06") != 0) FAIL_STAGE("sm06_unlink");
    }

    /* ── T-MM-07(shared)：100 字节文件尾零；空/offset>=i_size shared 允许 mmap ── */
    {
        const long fd = user_openat(AT_FDCWD, "/sm07", kCreat, kMode);
        if (fd < 3) FAIL_STAGE("sm07_create");
        fill_buf(g_buf, 100, 0xD8, 0);
        if (write_exact((int)fd, g_buf, 100) != 100) FAIL_STAGE("sm07_write");
        const long map = user_mmap(nullptr, kPage, UABI_PROT_READ,
                                   UABI_MAP_SHARED, fd, 0);
        if (!map_ok(map)) FAIL_STAGE("sm07_mmap");
        const void* p = reinterpret_cast<const void*>(map);
        for (unsigned long i = 0; i < 100; ++i)
            if (peek8(p, i) != g_buf[i]) FAIL_STAGE("sm07_head");
        for (unsigned long i = 100; i < kPage; ++i)
            if (peek8(p, i) != 0) FAIL_STAGE("sm07_tail_zero");
        if (peek8(p, 300) != 0) FAIL_STAGE("sm07_tail_zero2");
        if (user_munmap(const_cast<void*>(p), kPage) != 0)
            FAIL_STAGE("sm07_munmap");
        if (user_close((int)fd) != 0) FAIL_STAGE("sm07_close");
        if (user_unlink("/sm07") != 0) FAIL_STAGE("sm07_unlink");
    }
    {
        /* 空文件 shared mmap 成功，不访问（访问 kill 在 ummap_shared_*_kill）。 */
        const long fd = user_openat(AT_FDCWD, "/sm07e", kCreat, kMode);
        if (fd < 3) FAIL_STAGE("sm07e_create");
        const long map = user_mmap(nullptr, kPage, UABI_PROT_READ,
                                   UABI_MAP_SHARED, fd, 0);
        if (!map_ok(map)) FAIL_STAGE("sm07e_mmap");
        if (user_munmap(reinterpret_cast<void*>(map), kPage) != 0)
            FAIL_STAGE("sm07e_munmap");
        if (user_close((int)fd) != 0) FAIL_STAGE("sm07e_close");
        if (user_unlink("/sm07e") != 0) FAIL_STAGE("sm07e_unlink");
    }
    {
        /* offset >= i_size shared mmap 成功，不访问。 */
        const long fd = make_file("/sm07o", 1, 0xD9);
        if (fd < 3) FAIL_STAGE("sm07o_create");
        const long map = user_mmap(nullptr, kPage, UABI_PROT_READ,
                                   UABI_MAP_SHARED, fd, kPage);
        if (!map_ok(map)) FAIL_STAGE("sm07o_mmap");
        if (user_munmap(reinterpret_cast<void*>(map), kPage) != 0)
            FAIL_STAGE("sm07o_munmap");
        if (user_close((int)fd) != 0) FAIL_STAGE("sm07o_close");
        if (user_unlink("/sm07o") != 0) FAIL_STAGE("sm07o_unlink");
    }

    /* ── T-MM-11(shared)：PUNCH_HOLE 整页 + 边缘零化；映射/pread 读 0、size 不变 ── */
    {
        const long fd = make_file("/sm11", 3, 0xE0);
        if (fd < 3) FAIL_STAGE("sm11_create");
        const long map = user_mmap(nullptr, 3 * kPage,
                                   UABI_PROT_READ | UABI_PROT_WRITE,
                                   UABI_MAP_SHARED, fd, 0);
        if (!map_ok(map)) FAIL_STAGE("sm11_mmap");
        void* p = reinterpret_cast<void*>(map);
        for (unsigned page = 0; page < 3; ++page) {
            for (unsigned long i = 0; i < kPage; i += 41)
                if (peek8(p, page * kPage + i) != file_byte(0xE0 + page, i))
                    FAIL_STAGE("sm11_touch");
        }
        if (user_statfs("/", &g_fs1) != 0) FAIL_STAGE("sm11_fs1");
        /* punch [100, 8192+200)：释放整页 page1，零化 page0 [100,4096) 与
         * page2 [0,200)。len = (8192+200)-100 = 8292。 */
        if (user_fallocate((int)fd,
                           FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                           100, 8292) != 0)
            FAIL_STAGE("sm11_punch");
        if (user_fstat((int)fd, &g_st) != 0) FAIL_STAGE("sm11_fstat");
        if (g_st.st_size != (long)(3 * kPage)) FAIL_STAGE("sm11_size");
        if (user_statfs("/", &g_fs2) != 0) FAIL_STAGE("sm11_fs2");
        if (g_fs2.f_bfree != g_fs1.f_bfree + 1)
            FAIL_STAGE("sm11_nr_pages_drop");
        /* pread：page0 头保留、尾零；page1 全零；page2 头 200 零、其余保留。 */
        if (pread_exact((int)fd, g_wr, 4096, 0) != 4096)
            FAIL_STAGE("sm11_pread_p0");
        for (unsigned long i = 0; i < 100; ++i)
            if (g_wr[i] != file_byte(0xE0, i)) FAIL_STAGE("sm11_pread_head");
        for (unsigned long i = 100; i < kPage; ++i)
            if (g_wr[i] != 0) FAIL_STAGE("sm11_pread_edge0_zero");
        if (pread_exact((int)fd, g_wr, kPage, (long)kPage) != (long)kPage)
            FAIL_STAGE("sm11_pread_p1_len");
        for (unsigned long i = 0; i < kPage; ++i)
            if (g_wr[i] != 0) FAIL_STAGE("sm11_pread_p1_zero");
        if (pread_exact((int)fd, g_wr, 512, (long)(2 * kPage)) != 512)
            FAIL_STAGE("sm11_pread_p2_len");
        for (unsigned long i = 0; i < 200; ++i)
            if (g_wr[i] != 0) FAIL_STAGE("sm11_pread_edge2_zero");
        for (unsigned long i = 200; i < 512; ++i)
            if (g_wr[i] != file_byte(0xE2, i)) FAIL_STAGE("sm11_pread_edge2_keep");
        /* 映射：保留页内容/边缘零立即可见；page1 重新缺页懒分配零页。 */
        for (unsigned long i = 0; i < 100; i += 7)
            if (peek8(p, i) != file_byte(0xE0, i))
                FAIL_STAGE("sm11_map_head");
        for (unsigned long i = 100; i < kPage; i += 17)
            if (peek8(p, i) != 0) FAIL_STAGE("sm11_map_edge0_zero");
        for (unsigned long i = 0; i < 200; i += 13)
            if (peek8(p, 2 * kPage + i) != 0)
                FAIL_STAGE("sm11_map_edge2_zero");
        for (unsigned long i = 200; i < kPage; i += 37)
            if (peek8(p, 2 * kPage + i) != file_byte(0xE2, i))
                FAIL_STAGE("sm11_map_edge2_keep");
        for (unsigned long i = 0; i < kPage; i += 29)
            if (peek8(p, kPage + i) != 0)
                FAIL_STAGE("sm11_map_p1_zero_refault");
        if (user_munmap(p, 3 * kPage) != 0) FAIL_STAGE("sm11_munmap");
        if (user_close((int)fd) != 0) FAIL_STAGE("sm11_close");
        if (user_unlink("/sm11") != 0) FAIL_STAGE("sm11_unlink");
    }

    /* ── T-MM-12(shared)：整段/部分挖洞 + 同文件两 VA 共享一致 ─────── */
    {
        const long fd = make_file("/sm12", 3, 0xF0);
        if (fd < 3) FAIL_STAGE("sm12_create");
        const long ma = user_mmap(nullptr, 3 * kPage,
                                  UABI_PROT_READ | UABI_PROT_WRITE,
                                  UABI_MAP_SHARED, fd, 0);
        const long mb = user_mmap(nullptr, 2 * kPage,
                                  UABI_PROT_READ | UABI_PROT_WRITE,
                                  UABI_MAP_SHARED, fd, 0);
        if (!map_ok(ma) || !map_ok(mb)) FAIL_STAGE("sm12_two_va_mmap");
        unsigned char* pa = reinterpret_cast<unsigned char*>(ma);
        unsigned char* pb = reinterpret_cast<unsigned char*>(mb);
        if (peek8(pa, 0) != file_byte(0xF0, 0) ||
            peek8(pb, 0) != file_byte(0xF0, 0))
            FAIL_STAGE("sm12_two_va_seed");
        poke8(pa, 0, 0x11);
        poke8(pa, kPage, 0x22);
        if (peek8(pb, 0) != 0x11 || peek8(pb, kPage) != 0x22)
            FAIL_STAGE("sm12_shared_visible_b");
        if (pread_exact((int)fd, g_wr, 1, 0) != 1 || g_wr[0] != 0x11)
            FAIL_STAGE("sm12_pread_sees_a");
        if (user_munmap(pa, 3 * kPage) != 0) FAIL_STAGE("sm12_unmap_a");
        if (peek8(pb, 0) != 0x11 || peek8(pb, kPage) != 0x22)
            FAIL_STAGE("sm12_b_alive_after_a");
        poke8(pb, 0, 0x33);
        if (pread_exact((int)fd, g_wr, 1, 0) != 1 || g_wr[0] != 0x33)
            FAIL_STAGE("sm12_b_write_shared");
        if (user_munmap(pb, 2 * kPage) != 0) FAIL_STAGE("sm12_unmap_b");

        /* 部分 munmap 挖洞：3 页 shared 映射去掉中间页，左右保留且 host_off 正确。 */
        const long mc = user_mmap(nullptr, 3 * kPage,
                                  UABI_PROT_READ | UABI_PROT_WRITE,
                                  UABI_MAP_SHARED, fd, 0);
        if (!map_ok(mc)) FAIL_STAGE("sm12_c_mmap");
        unsigned char* pc = reinterpret_cast<unsigned char*>(mc);
        if (peek8(pc, 0) != 0x33 || peek8(pc, kPage) != 0x22 ||
            peek8(pc, 2 * kPage) != file_byte(0xF2, 0))
            FAIL_STAGE("sm12_c_seed");
        if (user_munmap(pc + kPage, kPage) != 0)
            FAIL_STAGE("sm12_partial_munmap");
        if (peek8(pc, 0) != 0x33 ||
            peek8(pc, 2 * kPage) != file_byte(0xF2, 0))
            FAIL_STAGE("sm12_keep_after_hole");
        poke8(pc, 2 * kPage + 5, 0x44);
        if (peek8(pc, 2 * kPage + 5) != 0x44)
            FAIL_STAGE("sm12_keep_write");
        if (pread_exact((int)fd, g_wr, 1, (long)(2 * kPage + 5)) != 1 ||
            g_wr[0] != 0x44)
            FAIL_STAGE("sm12_keep_pread");
        if (user_munmap(pc, 3 * kPage) != 0) FAIL_STAGE("sm12_unmap_c");
        if (user_close((int)fd) != 0) FAIL_STAGE("sm12_close");
        if (user_unlink("/sm12") != 0) FAIL_STAGE("sm12_unlink");
    }

    /* ── T-MM-13(shared)：close/unlink 后映射仍可读写；计数回基线无泄漏 ── */
    {
        if (user_statfs("/", &g_fs1) != 0) FAIL_STAGE("sm13_fs0");
        const unsigned long base_bfree = g_fs1.f_bfree;
        const unsigned long base_ffree = g_fs1.f_ffree;
        const long fd = make_file("/sm13", 2, 0x1A0);
        if (fd < 3) FAIL_STAGE("sm13_create");
        const long map = user_mmap(nullptr, 2 * kPage,
                                   UABI_PROT_READ | UABI_PROT_WRITE,
                                   UABI_MAP_SHARED, fd, 0);
        if (!map_ok(map)) FAIL_STAGE("sm13_mmap");
        unsigned char* p = reinterpret_cast<unsigned char*>(map);
        if (peek8(p, 0) != file_byte(0x1A0, 0) ||
            peek8(p, kPage) != file_byte(0x1A1, 0))
            FAIL_STAGE("sm13_read");
        if (user_close((int)fd) != 0) FAIL_STAGE("sm13_close");
        poke8(p, 1, 0x5E);
        if (peek8(p, 1) != 0x5E) FAIL_STAGE("sm13_write_after_close");
        if (user_unlink("/sm13") != 0) FAIL_STAGE("sm13_unlink");
        if (peek8(p, 0) != file_byte(0x1A0, 0) ||
            peek8(p, 1) != 0x5E ||
            peek8(p, kPage) != file_byte(0x1A1, 0))
            FAIL_STAGE("sm13_read_write_after_unlink");
        if (user_munmap(p, 2 * kPage) != 0) FAIL_STAGE("sm13_munmap");
        if (user_statfs("/", &g_fs1) != 0) FAIL_STAGE("sm13_fs2");
        if (g_fs1.f_bfree != base_bfree) FAIL_STAGE("sm13_pages_leaked");
        if (g_fs1.f_ffree != base_ffree) FAIL_STAGE("sm13_inode_leaked");
    }

    /* ── T-MM-15(shared)：mprotect 文件背衬（shared）生效、失败不半改 ── */
    {
        const long fd = make_file("/smprot", 3, 0x1B0);
        if (fd < 3) FAIL_STAGE("smprot_create");
        const long map = user_mmap(nullptr, 3 * kPage,
                                   UABI_PROT_READ | UABI_PROT_WRITE,
                                   UABI_MAP_SHARED, fd, 0);
        if (!map_ok(map)) FAIL_STAGE("smprot_mmap");
        void* p = reinterpret_cast<void*>(map);
        for (unsigned page = 0; page < 3; ++page)
            for (unsigned long i = 0; i < kPage; i += 53)
                if (peek8(p, page * kPage + i) != file_byte(0x1B0 + page, i))
                    FAIL_STAGE("smprot_seed");
        poke8(p, kPage + 1, 0x91);
        if (user_mprotect(static_cast<unsigned char*>(p) + kPage, kPage,
                          UABI_PROT_READ) != 0)
            FAIL_STAGE("smprot_ro");
        if (peek8(p, kPage + 1) != 0x91) FAIL_STAGE("smprot_ro_read");
        if (user_mprotect(static_cast<unsigned char*>(p) + kPage, kPage,
                          UABI_PROT_READ | UABI_PROT_WRITE) != 0)
            FAIL_STAGE("smprot_rw");
        poke8(p, kPage + 1, 0x92);
        if (peek8(p, kPage + 1) != 0x92) FAIL_STAGE("smprot_rw_write");
        /* 含洞范围 mprotect：整笔 -ENOMEM，第一页仍可写（元数据未半改）。 */
        {
            const long m2 = user_mmap(nullptr, 2 * kPage,
                                      UABI_PROT_READ | UABI_PROT_WRITE,
                                      UABI_MAP_SHARED, fd, 0);
            if (!map_ok(m2)) FAIL_STAGE("smprot_hole_mmap");
            void* q = reinterpret_cast<void*>(m2);
            if (user_munmap(static_cast<unsigned char*>(q) + kPage,
                            kPage) != 0)
                FAIL_STAGE("smprot_hole_munmap");
            const int pr = user_mprotect(q, 2 * kPage, UABI_PROT_READ);
            if (pr != -ENOMEM_V) FAIL_STAGE("smprot_hole_errno");
            poke8(q, 2, 0x93);
            if (peek8(q, 2) != 0x93) FAIL_STAGE("smprot_hole_no_half");
            if (user_munmap(q, 2 * kPage) != 0)
                FAIL_STAGE("smprot_hole_cleanup");
        }
        if (user_munmap(p, 3 * kPage) != 0) FAIL_STAGE("smprot_munmap");
        if (user_close((int)fd) != 0) FAIL_STAGE("smprot_close");
        if (user_unlink("/smprot") != 0) FAIL_STAGE("smprot_unlink");
    }

    /* ── T-MM-14：参数/边界/打开模式负例 ──────────────────────────── */
    {
        const long fd = make_file("/mm14", 1, 0x90);
        if (fd < 3) FAIL_STAGE("mm14_create");
        const unsigned long priv = UABI_MAP_PRIVATE;
        const unsigned long anon = priv | UABI_MAP_ANONYMOUS;

        expect_err(user_mmap(nullptr, 0, UABI_PROT_READ, priv, fd, 0),
                   -EINVAL_V, "mm14_len0");
        expect_err(user_mmap(nullptr, ~0ul, UABI_PROT_READ, priv, fd, 0),
                   -ENOMEM_V, "mm14_len_overflow");
        expect_err(user_mmap(nullptr, kPage, UABI_PROT_READ, priv, fd, 1),
                   -EINVAL_V, "mm14_off_unaligned");
        expect_err(user_mmap(nullptr, kPage, UABI_PROT_READ, priv, 424242, 0),
                   -EBADF_V, "mm14_bad_fd");
        expect_err(user_mmap(nullptr, kPage, UABI_PROT_READ, priv, -1, 0),
                   -EBADF_V, "mm14_fd_m1");
        expect_err(user_mmap(nullptr, kPage, 0x8, priv, fd, 0),
                   -EINVAL_V, "mm14_bad_prot");
        expect_err(user_mmap(nullptr, kPage, UABI_PROT_READ, anon | 0x100,
                             -1, 0),
                   -EINVAL_V, "mm14_unknown_flags");
        expect_err(user_mmap(nullptr, kPage, UABI_PROT_READ,
                             priv | 0x100, fd, 0),
                   -EINVAL_V, "mm14_unknown_flags_file");
        expect_err(user_mmap(nullptr, kPage, UABI_PROT_READ,
                             priv | UABI_MAP_FIXED, fd, 0),
                   -EOPNOTSUPP_V, "mm14_fixed_file");
        expect_err(user_mmap(nullptr, kPage, UABI_PROT_READ,
                             anon | UABI_MAP_FIXED, -1, 0),
                   -EOPNOTSUPP_V, "mm14_fixed_anon");
        expect_err(user_mmap(nullptr, kPage, UABI_PROT_READ,
                             UABI_MAP_SHARED | UABI_MAP_ANONYMOUS, -1, 0),
                   -EOPNOTSUPP_V, "mm14_shared_anon");
        expect_err(user_mmap(nullptr, kPage, UABI_PROT_READ,
                             UABI_MAP_SHARED, 424242, 0),
                   -EBADF_V, "mm14_shared_bad_fd");
        expect_err(user_mmap(nullptr, kPage, UABI_PROT_READ,
                             UABI_MAP_SHARED | UABI_MAP_FIXED, fd, 0),
                   -EOPNOTSUPP_V, "mm14_shared_fixed");
        expect_err(user_mmap(nullptr, kPage, UABI_PROT_READ,
                             UABI_MAP_SHARED | priv, -1, 0),
                   -EINVAL_V, "mm14_both_flags");
        expect_err(user_mmap(nullptr, kPage, UABI_PROT_READ, 0, fd, 0),
                   -EINVAL_V, "mm14_neither_flags");
        expect_err(user_mmap(nullptr, kPage, UABI_PROT_READ, anon, fd, 0),
                   -EINVAL_V, "mm14_anon_fd");
        expect_err(user_mmap(nullptr, kPage, UABI_PROT_READ, anon, -1, kPage),
                   -EINVAL_V, "mm14_anon_off");

        /* 目录 fd → -EINVAL */
        const long dfd = user_openat(AT_FDCWD, "/",
                                     O_RDONLY | O_DIRECTORY, 0);
        if (dfd < 3) FAIL_STAGE("mm14_open_dir");
        expect_err(user_mmap(nullptr, kPage, UABI_PROT_READ, priv, dfd, 0),
                   -EINVAL_V, "mm14_dir_fd");
        if (user_close((int)dfd) != 0) FAIL_STAGE("mm14_close_dir");

        /* hint addr 边界 */
        expect_err(user_mmap(reinterpret_cast<void*>(1), kPage,
                             UABI_PROT_READ, anon, -1, 0),
                   -EINVAL_V, "mm14_hint_unaligned");
        expect_err(user_mmap(reinterpret_cast<void*>(0x0000800000000000ull),
                             kPage, UABI_PROT_READ, anon, -1, 0),
                   -ENOMEM_V, "mm14_hint_cross");

        /* 打开模式：O_WRONLY + PROT_READ → EACCES；O_RDONLY + MAP_PRIVATE
         * PROT_WRITE 按 Linux 允许（写只进私有副本）。 */
        const long wfd = user_openat(AT_FDCWD, "/mm14", O_WRONLY, 0);
        if (wfd < 3) FAIL_STAGE("mm14_open_wronly");
        expect_err(user_mmap(nullptr, kPage, UABI_PROT_READ, priv, wfd, 0),
                   -EACCES_V, "mm14_wronly_read");
        expect_err(user_mmap(nullptr, kPage,
                             UABI_PROT_READ | UABI_PROT_WRITE,
                             UABI_MAP_SHARED, wfd, 0),
                   -EACCES_V, "mm14_shared_wronly_read");
        if (user_close((int)wfd) != 0) FAIL_STAGE("mm14_close_wronly");

        const long rfd = user_openat(AT_FDCWD, "/mm14", O_RDONLY, 0);
        if (rfd < 3) FAIL_STAGE("mm14_open_rdonly");
        expect_err(user_mmap(nullptr, kPage,
                             UABI_PROT_READ | UABI_PROT_WRITE,
                             UABI_MAP_SHARED, rfd, 0),
                   -EACCES_V, "mm14_shared_rdonly_write");
        {
            const long sm = user_mmap(nullptr, kPage, UABI_PROT_READ,
                                      UABI_MAP_SHARED, rfd, 0);
            if (!map_ok(sm)) FAIL_STAGE("mm14_shared_rdonly_read_mmap");
            if (peek8(reinterpret_cast<void*>(sm), 0) != file_byte(0x90, 0))
                FAIL_STAGE("mm14_shared_rdonly_read_data");
            if (user_munmap(reinterpret_cast<void*>(sm), kPage) != 0)
                FAIL_STAGE("mm14_shared_rdonly_read_munmap");
        }
        const long ro = user_mmap(nullptr, kPage, UABI_PROT_READ, priv, rfd, 0);
        if (!map_ok(ro)) FAIL_STAGE("mm14_rdonly_read_mmap");
        if (peek8(reinterpret_cast<void*>(ro), 0) != file_byte(0x90, 0))
            FAIL_STAGE("mm14_rdonly_read_data");
        if (user_munmap(reinterpret_cast<void*>(ro), kPage) != 0)
            FAIL_STAGE("mm14_rdonly_read_munmap");

        const long rw = user_mmap(nullptr, kPage,
                                  UABI_PROT_READ | UABI_PROT_WRITE,
                                  priv, rfd, 0);
        if (!map_ok(rw)) FAIL_STAGE("mm14_rdonly_private_write_mmap");
        void* rp = reinterpret_cast<void*>(rw);
        poke8(rp, 5, 0x5A);
        if (peek8(rp, 5) != 0x5A) FAIL_STAGE("mm14_rdonly_private_write");
        if (pread_exact((int)rfd, g_wr, 1, 5) != 1 ||
            g_wr[0] != file_byte(0x90, 5))
            FAIL_STAGE("mm14_rdonly_source_intact");
        if (user_munmap(rp, kPage) != 0)
            FAIL_STAGE("mm14_rdonly_write_munmap");
        if (user_close((int)rfd) != 0) FAIL_STAGE("mm14_close_rdonly");

        if (user_close((int)fd) != 0) FAIL_STAGE("mm14_close");
        if (user_unlink("/mm14") != 0) FAIL_STAGE("mm14_unlink");
    }

    /* ── T-MM-13：close/unlink 后映射仍可读；计数回到基线无泄漏 ────── */
    {
        if (user_statfs("/", &g_fs1) != 0) FAIL_STAGE("mm13_fs0");
        const unsigned long base_bfree = g_fs1.f_bfree;
        const unsigned long base_ffree = g_fs1.f_ffree;
        const long fd = make_file("/mm13", 2, 0xA0);
        if (fd < 3) FAIL_STAGE("mm13_create");
        if (user_statfs("/", &g_fs2) != 0) FAIL_STAGE("mm13_fs1");
        if (g_fs2.f_bfree + 2 != base_bfree)
            FAIL_STAGE("mm13_two_pages_counted");

        const long map = user_mmap(nullptr, 2 * kPage, UABI_PROT_READ,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) FAIL_STAGE("mm13_mmap");
        void* p = reinterpret_cast<void*>(map);
        if (peek8(p, 0) != file_byte(0xA0, 0)) FAIL_STAGE("mm13_read0");
        if (user_close((int)fd) != 0) FAIL_STAGE("mm13_close");
        if (peek8(p, kPage) != file_byte(0xA1, 0))
            FAIL_STAGE("mm13_read1_after_close");
        if (user_unlink("/mm13") != 0) FAIL_STAGE("mm13_unlink");
        if (peek8(p, 0) != file_byte(0xA0, 0) ||
            peek8(p, kPage) != file_byte(0xA1, 0))
            FAIL_STAGE("mm13_read_after_unlink");
        if (user_munmap(p, 2 * kPage) != 0) FAIL_STAGE("mm13_munmap");

        if (user_statfs("/", &g_fs1) != 0) FAIL_STAGE("mm13_fs2");
        if (g_fs1.f_bfree != base_bfree) FAIL_STAGE("mm13_pages_leaked");
        /* 源文件 inode 也应随 last put 销毁（fd 关 + unlink + munmap）。 */
        if (g_fs1.f_ffree != base_ffree) FAIL_STAGE("mm13_inode_leaked");
    }

    /* 全局收尾：所有测试文件都已 unlink，tmpfs 页/节点计数应回到基线。 */
    if (user_statfs("/", &g_fs1) != 0) FAIL_STAGE("statfs_final");
    if (g_fs1.f_bfree != g_fs0.f_bfree) FAIL_STAGE("final_pages_leaked");
    if (g_fs1.f_ffree != g_fs0.f_ffree) FAIL_STAGE("final_inodes_leaked");

    (void)emit("UMMAP_ALL_OK\n", sizeof("UMMAP_ALL_OK\n") - 1);
    user_exit(0);
}
