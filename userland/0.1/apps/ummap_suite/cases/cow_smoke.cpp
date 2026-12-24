/* userland/0.1/apps/ummap_suite/cases/cow_smoke.cpp
 * — S3b：MAP_PRIVATE 写时 CoW（MP-03/04/05/06/11/08 + user_mem 写分派）冒烟
 *
 * 覆盖：
 *   1) MP-03 只读 MAP_PRIVATE 借用整页读，内容一致；
 *   2) MP-04 可写 MAP_PRIVATE 先读（只读借用罩）后写 CoW：映射见新值、
 *      pread 源文件保持旧值、同页再写内容仍正确；
 *   3) MP-05 直接写未映射的 partial 页（无 P=1 借用 PTE）触发 P=0 W=1
 *      CoW，源文件不变、尾零保持；
 *   4) MP-06 源页非驻留（稀疏洞）回退私有播种，写后源文件仍为零；
 *   5) MP-11 同一源 inode 两次 MAP_PRIVATE，一处 CoW 不影响另一映射/源；
 *   6) MP-08 已 CoW 页在源 truncate 到页下后仍可读可写（D4 宽松保留）；
 *   7) user_mem write_span 路径：getcwd 写入只读借用私有页触发 CoW 后成功，
 *      未映射私有页写也能补页成功；源文件不变；
 *   8) 全部 munmap/close/unlink，输出 UMMAP_COW_SMOKE_OK，exit(0)。
 */

#include "user_runtime.h"

namespace {

constexpr unsigned long kPage = 4096UL;

bool emit(const char* s, unsigned long n)
{
    return user_write(1, s, n) == (long)n;
}

[[noreturn]] void fail(const char* stage)
{
    (void)emit("UMMAP_FAIL ", 11);
    unsigned long n = 0;
    while (stage[n] != '\0') ++n;
    (void)emit(stage, n);
    (void)emit("\n", 1);
    user_exit(5);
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

unsigned char pat(unsigned long page, unsigned long off, unsigned seed)
{
    return static_cast<unsigned char>(
        ((page + 1UL) * 37UL + off * 11UL + (off >> 8) * 5UL + seed) & 0xffUL);
}

bool map_ok(long r)
{
    return r > 0 && (static_cast<unsigned long>(r) & (kPage - 1UL)) == 0;
}

static unsigned char g_buf[kPage];

void make_file(int fd, unsigned long pages, unsigned seed)
{
    for (unsigned long p = 0; p < pages; ++p) {
        for (unsigned long i = 0; i < kPage; ++i) g_buf[i] = pat(p, i, seed);
        if (write_exact(fd, g_buf, kPage) != (long)kPage) fail("write_page");
    }
}

}  // namespace

void ummap_suite_cow_smoke()
{
    /* ── 1. MP-03：只读 MAP_PRIVATE 借用读 ── */
    {
        const long fd = user_openat(AT_FDCWD, "/ks_cow_ro",
                                    O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd < 3) fail("ro_open");
        make_file((int)fd, 8, 0x11);
        const long map = user_mmap(nullptr, 8 * kPage, UABI_PROT_READ,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) fail("ro_mmap");
        const volatile unsigned char* mp =
            reinterpret_cast<const volatile unsigned char*>(map);
        for (unsigned long p = 0; p < 8; ++p) {
            for (unsigned long i = 0; i < kPage; ++i) {
                if (mp[p * kPage + i] != pat(p, i, 0x11))
                    fail("ro_content");
            }
        }
        if (user_munmap(reinterpret_cast<void*>(map), 8 * kPage) != 0)
            fail("ro_munmap");
        if (user_close((int)fd) != 0) fail("ro_close");
        if (user_unlink("/ks_cow_ro") != 0) fail("ro_unlink");
    }

    /* ── 2. MP-04：可写 MAP_PRIVATE 读借 → 写 CoW；源不变；再写正确 ── */
    {
        const long fd = user_openat(AT_FDCWD, "/ks_cow_a",
                                    O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd < 3) fail("c4_open");
        make_file((int)fd, 4, 0x21);
        const long map = user_mmap(nullptr, 4 * kPage,
                                   UABI_PROT_READ | UABI_PROT_WRITE,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) fail("c4_mmap");
        volatile unsigned char* mp =
            reinterpret_cast<volatile unsigned char*>(map);
        for (unsigned long p = 0; p < 4; ++p) {
            for (unsigned long i = 0; i < kPage; ++i) {
                if (mp[p * kPage + i] != pat(p, i, 0x21))
                    fail("c4_read");
            }
        }
        /* 写 page1：触发借用页 present 写 fault → CoW */
        for (unsigned long i = 0; i < 64; ++i)
            mp[kPage + i] = static_cast<unsigned char>(0xC0 ^ i);
        for (unsigned long i = 0; i < 64; ++i) {
            if (mp[kPage + i] != static_cast<unsigned char>(0xC0 ^ i))
                fail("c4_private_visible");
        }
        /* 源文件 page1 保持旧 pattern */
        if (pread_exact((int)fd, g_buf, 4096, (long)kPage) != 4096)
            fail("c4_pread");
        for (unsigned long i = 0; i < kPage; ++i) {
            if (g_buf[i] != pat(1, i, 0x21)) fail("c4_source_unchanged");
        }
        /* 再写同页：不再 CoW，内容仍正确 */
        for (unsigned long i = 0; i < 16; ++i)
            mp[kPage + 128 + i] = static_cast<unsigned char>(0x3A + i);
        for (unsigned long i = 0; i < 16; ++i) {
            if (mp[kPage + 128 + i] != static_cast<unsigned char>(0x3A + i))
                fail("c4_second_write");
        }
        for (unsigned long i = 0; i < 64; ++i) {
            if (mp[kPage + i] != static_cast<unsigned char>(0xC0 ^ i))
                fail("c4_second_write_clobber");
        }
        if (pread_exact((int)fd, g_buf, 4096, (long)kPage) != 4096)
            fail("c4_pread2");
        for (unsigned long i = 0; i < kPage; ++i) {
            if (g_buf[i] != pat(1, i, 0x21)) fail("c4_source_unchanged2");
        }
        if (user_munmap(reinterpret_cast<void*>(map), 4 * kPage) != 0)
            fail("c4_munmap");
        if (user_close((int)fd) != 0) fail("c4_close");
        if (user_unlink("/ks_cow_a") != 0) fail("c4_unlink");
    }

    /* ── 3. MP-05：直接写未映射 partial 页（P=0 W=1 直接 CoW）── */
    {
        const long fd = user_openat(AT_FDCWD, "/ks_cow_direct",
                                    O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd < 3) fail("c5_open");
        make_file((int)fd, 1, 0x31);
        /* page1 整页 + page2 partial 100 字节（前两整页会被提前借用；
         * page2 不满足整页条件，无 alias/PTE） */
        make_file((int)fd, 1, 0x32);
        for (unsigned long i = 0; i < 100; ++i)
            g_buf[i] = static_cast<unsigned char>((0x70u + i) & 0xffu);
        if (write_exact((int)fd, g_buf, 100) != 100) fail("c5_write_part");

        const long map = user_mmap(nullptr, 3 * kPage,
                                   UABI_PROT_READ | UABI_PROT_WRITE,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) fail("c5_mmap");
        volatile unsigned char* mp =
            reinterpret_cast<volatile unsigned char*>(map);
        /* 直接写第 3 页（partial，没 PTE）：走 P=0,W=1 私有播种 */
        for (unsigned long i = 0; i < 8; ++i)
            mp[2 * kPage + i] = static_cast<unsigned char>(0x90u + i);
        for (unsigned long i = 0; i < 8; ++i) {
            if (mp[2 * kPage + i] != static_cast<unsigned char>(0x90u + i))
                fail("c5_direct_visible");
        }
        if (mp[2 * kPage + 99] !=
            static_cast<unsigned char>((0x70u + 99u) & 0xffu))
            fail("c5_partial_head_preserved");
        if (mp[2 * kPage + 100] != 0) fail("c5_tail_zero_head");
        if (mp[2 * kPage + 200] != 0) fail("c5_tail_zero_mid");
        /* 源文件 100 字节不变 */
        if (pread_exact((int)fd, g_buf, 100, 2L * (long)kPage) != 100)
            fail("c5_pread");
        for (unsigned long i = 0; i < 100; ++i) {
            if (g_buf[i] != static_cast<unsigned char>((0x70u + i) & 0xffu))
                fail("c5_source_unchanged");
        }
        if (user_munmap(reinterpret_cast<void*>(map), 3 * kPage) != 0)
            fail("c5_munmap");
        if (user_close((int)fd) != 0) fail("c5_close");
        if (user_unlink("/ks_cow_direct") != 0) fail("c5_unlink");
    }

    /* ── 4. MP-06：非驻留源页回退私有播种，写后源仍为零 ── */
    {
        const long fd = user_openat(AT_FDCWD, "/ks_cow_sparse",
                                    O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd < 3) fail("c6_open");
        make_file((int)fd, 1, 0x41);
        if (user_ftruncate((int)fd, 2 * kPage) != 0) fail("c6_ftruncate");
        const long map = user_mmap(nullptr, 2 * kPage,
                                   UABI_PROT_READ | UABI_PROT_WRITE,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) fail("c6_mmap");
        volatile unsigned char* mp =
            reinterpret_cast<volatile unsigned char*>(map);
        /* page0 借用读；page1 源非驻留 → 读缺页回退私有零页播种 */
        for (unsigned long i = 0; i < kPage; ++i) {
            if (mp[i] != pat(0, i, 0x41)) fail("c6_page0");
        }
        if (mp[kPage] != 0 || mp[kPage + kPage - 1] != 0) fail("c6_page1_zero");
        for (unsigned long i = 0; i < 32; ++i)
            mp[kPage + i] = static_cast<unsigned char>(0xB0u + i);
        for (unsigned long i = 0; i < 32; ++i) {
            if (mp[kPage + i] != static_cast<unsigned char>(0xB0u + i))
                fail("c6_page1_visible");
        }
        if (pread_exact((int)fd, g_buf, 32, (long)kPage) != 32)
            fail("c6_pread");
        for (unsigned long i = 0; i < 32; ++i) {
            if (g_buf[i] != 0) fail("c6_source_still_zero");
        }
        if (user_munmap(reinterpret_cast<void*>(map), 2 * kPage) != 0)
            fail("c6_munmap");
        if (user_close((int)fd) != 0) fail("c6_close");
        if (user_unlink("/ks_cow_sparse") != 0) fail("c6_unlink");
    }

    /* ── 5. MP-11：多 VMA 同源 inode，互不影响 ── */
    {
        const long fd = user_openat(AT_FDCWD, "/ks_cow_multi",
                                    O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd < 3) fail("c11_open");
        make_file((int)fd, 1, 0x51);
        const long m1 = user_mmap(nullptr, kPage,
                                  UABI_PROT_READ | UABI_PROT_WRITE,
                                  UABI_MAP_PRIVATE, fd, 0);
        const long m2 = user_mmap(nullptr, kPage,
                                  UABI_PROT_READ | UABI_PROT_WRITE,
                                  UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(m1) || !map_ok(m2)) fail("c11_mmap");
        volatile unsigned char* p1 = reinterpret_cast<volatile unsigned char*>(m1);
        volatile unsigned char* p2 = reinterpret_cast<volatile unsigned char*>(m2);
        for (unsigned long i = 0; i < kPage; ++i) {
            if (p1[i] != pat(0, i, 0x51) || p2[i] != pat(0, i, 0x51))
                fail("c11_read_initial");
        }
        p1[0] = 0xAA;
        if (p1[0] != 0xAA || p2[0] != pat(0, 0, 0x51))
            fail("c11_isolated_vma");
        p2[4] = 0xBB;
        if (p1[4] != pat(0, 4, 0x51) || p2[4] != 0xBB)
            fail("c11_isolated_vma2");
        if (pread_exact((int)fd, g_buf, 8, 0) != 8) fail("c11_pread");
        for (unsigned long i = 0; i < 8; ++i) {
            if (g_buf[i] != pat(0, i, 0x51)) fail("c11_source_unchanged");
        }
        if (user_munmap(reinterpret_cast<void*>(m1), kPage) != 0) fail("c11_munmap1");
        if (user_munmap(reinterpret_cast<void*>(m2), kPage) != 0) fail("c11_munmap2");
        if (user_close((int)fd) != 0) fail("c11_close");
        if (user_unlink("/ks_cow_multi") != 0) fail("c11_unlink");
    }

    /* ── 6. MP-08：已 CoW 页源 truncate 到页下仍可读可写（D4）── */
    {
        const long fd = user_openat(AT_FDCWD, "/ks_cow_trunc",
                                    O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd < 3) fail("c8_open");
        make_file((int)fd, 2, 0x61);
        const long map = user_mmap(nullptr, 2 * kPage,
                                   UABI_PROT_READ | UABI_PROT_WRITE,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) fail("c8_mmap");
        volatile unsigned char* mp =
            reinterpret_cast<volatile unsigned char*>(map);
        /* page1 先读（借用）再写（CoW） */
        if (mp[kPage] != pat(1, 0, 0x61)) fail("c8_read_borrow");
        for (unsigned long i = 0; i < 16; ++i)
            mp[kPage + i] = static_cast<unsigned char>(0xD0u + i);
        for (unsigned long i = 0; i < 16; ++i) {
            if (mp[kPage + i] != static_cast<unsigned char>(0xD0u + i))
                fail("c8_cow_visible");
        }
        /* 源截断到 100 字节（page1 越新 EOF；已 CoW owned 页保留） */
        if (user_ftruncate((int)fd, 100) != 0) fail("c8_ftruncate");
        for (unsigned long i = 0; i < 16; ++i) {
            if (mp[kPage + i] != static_cast<unsigned char>(0xD0u + i))
                fail("c8_cow_preserved_read");
        }
        mp[kPage + 32] = 0x77;
        if (mp[kPage + 32] != 0x77) fail("c8_cow_preserved_write");
        if (user_munmap(reinterpret_cast<void*>(map), 2 * kPage) != 0)
            fail("c8_munmap");
        if (user_close((int)fd) != 0) fail("c8_close");
        if (user_unlink("/ks_cow_trunc") != 0) fail("c8_unlink");
    }

    /* ── 7. user_mem write_span 分派：getcwd 写借用页/未映射页 ── */
    {
        const long fd = user_openat(AT_FDCWD, "/ks_cow_um",
                                    O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd < 3) fail("cum_open");
        make_file((int)fd, 2, 0x71);
        const long map = user_mmap(nullptr, 2 * kPage,
                                   UABI_PROT_READ | UABI_PROT_WRITE,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) fail("cum_mmap");
        volatile unsigned char* mp =
            reinterpret_cast<volatile unsigned char*>(map);
        /* page0 首触读：借用 RO PTE 已由提前罩/读装入 */
        if (mp[0] != pat(0, 0, 0x71)) fail("cum_read_borrow");
        /* getcwd 的 write_span 写 page0：present 只读借用 PTE → CoW */
        const long n = user_getcwd(reinterpret_cast<char*>(map), kPage);
        if (n <= 0) fail("cum_getcwd_borrow");
        if (mp[0] != (unsigned char)'/') fail("cum_getcwd_written");
        /* 源文件不变 */
        if (pread_exact((int)fd, g_buf, 64, 0) != 64) fail("cum_pread");
        for (unsigned long i = 0; i < 64; ++i) {
            if (g_buf[i] != pat(0, i, 0x71)) fail("cum_source_unchanged");
        }
        /* page1 未触达无 PTE：write_span 直接补私有可写页再写 */
        const long map2 = user_mmap(nullptr, kPage,
                                    UABI_PROT_READ | UABI_PROT_WRITE,
                                    UABI_MAP_PRIVATE, fd, kPage);
        if (!map_ok(map2)) fail("cum2_mmap");
        const long n2 = user_getcwd(reinterpret_cast<char*>(map2), kPage);
        if (n2 <= 0) fail("cum2_getcwd_unmapped");
        if (reinterpret_cast<volatile unsigned char*>(map2)[0] != (unsigned char)'/')
            fail("cum2_written");
        if (pread_exact((int)fd, g_buf, 64, (long)kPage) != 64)
            fail("cum2_pread");
        for (unsigned long i = 0; i < 64; ++i) {
            if (g_buf[i] != pat(1, i, 0x71)) fail("cum2_source_unchanged");
        }
        if (user_munmap(reinterpret_cast<void*>(map), 2 * kPage) != 0)
            fail("cum_munmap");
        if (user_munmap(reinterpret_cast<void*>(map2), kPage) != 0)
            fail("cum2_munmap");
        if (user_close((int)fd) != 0) fail("cum_close");
        if (user_unlink("/ks_cow_um") != 0) fail("cum_unlink");
    }

    (void)emit("UMMAP_COW_SMOKE_OK\n", 20);
    user_exit(0);
}
