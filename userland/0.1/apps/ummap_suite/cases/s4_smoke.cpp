/* userland/0.1/apps/ummap_suite/cases/s4_smoke.cpp — S4 收口矩阵（MP-09/10/11/12 + partial）
 *
 * 覆盖：
 *   1) MP-10 mprotect 私有只读→读写：借 PTE 先撤（不原地可写源页），
 *      写触发 CoW、源文件不变；RO/RW 往返权限与内容正确；
 *   2) MP-09 punch_hole：借用页失效后读洞为零（i_size 内）；CoW 私有页
 *      保留私改值；源文件对应页变洞零、CoW 页源不变；
 *   3) MP-11 多 VMA 同源 inode：一处 CoW 不影响另一处；源 truncate 撤借用
 *      不影响任何 CoW 页（D4 宽松保留，仍可读写）；
 *   4) partial 100B：头内容正确、尾零、写私有不改源、mprotect 后尾仍零；
 *   5) MP-12 munmap/unlink+close/statfs 计数：映射在 unlink+close 后仍可用，
 *      全部 munmap 后 tmpfs 页/inode 计数回到基线（无泄漏）。
 * 全过输出 UMMAP_S4_SMOKE_OK exit=0；失败 UMMAP_FAIL <stage> exit=5。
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
static sparrow_statfs g_fs0;
static sparrow_statfs g_fs1;

void make_file(int fd, unsigned long pages, unsigned seed)
{
    for (unsigned long p = 0; p < pages; ++p) {
        for (unsigned long i = 0; i < kPage; ++i) g_buf[i] = pat(p, i, seed);
        if (write_exact(fd, g_buf, kPage) != (long)kPage) fail("write_page");
    }
}

}  // namespace

void ummap_suite_s4_smoke()
{
    if (user_statfs("/", &g_fs0) != 0) fail("statfs_base");

    /* ── 1. MP-10：mprotect 私有只读→读写，借用 PTE 先撤、写走 CoW ── */
    {
        const long fd = user_openat(AT_FDCWD, "/ks_s4_prot",
                                    O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd < 3) fail("prot_open");
        make_file((int)fd, 2, 0x11);
        const long map = user_mmap(nullptr, 2 * kPage,
                                   UABI_PROT_READ | UABI_PROT_WRITE,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) fail("prot_mmap");
        volatile unsigned char* mp =
            reinterpret_cast<volatile unsigned char*>(map);
        /* 读两页（借用罩/PTE RO） */
        if (mp[0] != pat(0, 0, 0x11) ||
            mp[kPage] != pat(1, 0, 0x11))
            fail("prot_read");
        /* mprotect 改可写：旧借用 PTE 必须撤掉而不是原地改 RW */
        if (user_mprotect(reinterpret_cast<void*>(map), 2 * kPage,
                          UABI_PROT_READ | UABI_PROT_WRITE) != 0)
            fail("prot_rw");
        mp[0] = 0xAA;
        if (mp[0] != 0xAA) fail("prot_write_visible");
        if (pread_exact((int)fd, g_buf, kPage, 0) != (long)kPage)
            fail("prot_pread");
        for (unsigned long i = 0; i < kPage; ++i) {
            if (g_buf[i] != pat(0, i, 0x11))
                fail("prot_source_unchanged");
        }
        /* RO→RW 往返 */
        if (user_mprotect(reinterpret_cast<void*>(map), 2 * kPage,
                          UABI_PROT_READ) != 0)
            fail("prot_ro");
        if (mp[0] != 0xAA || mp[kPage] != pat(1, 0, 0x11))
            fail("prot_ro_read");
        if (user_mprotect(reinterpret_cast<void*>(map), 2 * kPage,
                          UABI_PROT_READ | UABI_PROT_WRITE) != 0)
            fail("prot_rw2");
        mp[kPage] = 0xBB;
        if (mp[kPage] != 0xBB) fail("prot_write2");
        if (pread_exact((int)fd, g_buf, 64, (long)kPage) != 64)
            fail("prot_pread2");
        for (unsigned long i = 0; i < 64; ++i) {
            if (g_buf[i] != pat(1, i, 0x11))
                fail("prot_source_unchanged2");
        }
        if (user_munmap(reinterpret_cast<void*>(map), 2 * kPage) != 0)
            fail("prot_munmap");
        if (user_close((int)fd) != 0) fail("prot_close");
        if (user_unlink("/ks_s4_prot") != 0) fail("prot_unlink");
    }

    /* ── 2. MP-09：punch_hole -> borrow 页读洞零；CoW 页保留私改值 ── */
    {
        const long fd = user_openat(AT_FDCWD, "/ks_s4_punch",
                                    O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd < 3) fail("punch_open");
        make_file((int)fd, 2, 0x22);
        const long map = user_mmap(nullptr, 2 * kPage,
                                   UABI_PROT_READ | UABI_PROT_WRITE,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) fail("punch_mmap");
        volatile unsigned char* mp =
            reinterpret_cast<volatile unsigned char*>(map);
        /* page0 仅借用；page1 写触发 CoW */
        if (mp[0] != pat(0, 0, 0x22)) fail("punch_borrow_read");
        mp[kPage] = 0xCC;
        if (mp[kPage] != 0xCC) fail("punch_cow_write");
        if (user_fallocate((int)fd,
                           FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                           0, kPage) != 0)
            fail("punch_fallocate");
        /* 借 PTE 已撤；再次读 page0 走洞零私有播种 */
        for (unsigned long i = 0; i < kPage; ++i) {
            if (mp[i] != 0) fail("punch_hole_zero");
        }
        /* CoW page1 D4 保留私改值，并且仍可写 */
        if (mp[kPage] != 0xCC) fail("punch_cow_preserved");
        mp[kPage + 10] = 0xDD;
        if (mp[kPage + 10] != 0xDD) fail("punch_cow_rewrite");
        /* 源文件：page0 洞零，page1 保持原值（CoW 不回写） */
        if (pread_exact((int)fd, g_buf, kPage, 0) != (long)kPage)
            fail("punch_pread0");
        for (unsigned long i = 0; i < kPage; ++i)
            if (g_buf[i] != 0) fail("punch_src_hole_zero");
        if (pread_exact((int)fd, g_buf, kPage, (long)kPage) != (long)kPage)
            fail("punch_pread1");
        for (unsigned long i = 0; i < kPage; ++i)
            if (g_buf[i] != pat(1, i, 0x22))
                fail("punch_src_cow_isolated");
        if (user_munmap(reinterpret_cast<void*>(map), 2 * kPage) != 0)
            fail("punch_munmap");
        if (user_close((int)fd) != 0) fail("punch_close");
        if (user_unlink("/ks_s4_punch") != 0) fail("punch_unlink");
    }

    /* ── 3. MP-11：多 VMA 隔离 + truncate 撤借不影响任何 CoW 页 ── */
    {
        const long fd = user_openat(AT_FDCWD, "/ks_s4_multi",
                                    O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd < 3) fail("multi_open");
        make_file((int)fd, 2, 0x33);
        const long m1 = user_mmap(nullptr, 2 * kPage,
                                  UABI_PROT_READ | UABI_PROT_WRITE,
                                  UABI_MAP_PRIVATE, fd, 0);
        const long m2 = user_mmap(nullptr, 2 * kPage,
                                  UABI_PROT_READ | UABI_PROT_WRITE,
                                  UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(m1) || !map_ok(m2)) fail("multi_mmap");
        volatile unsigned char* p1 =
            reinterpret_cast<volatile unsigned char*>(m1);
        volatile unsigned char* p2 =
            reinterpret_cast<volatile unsigned char*>(m2);
        if (p1[0] != pat(0, 0, 0x33) || p2[0] != pat(0, 0, 0x33) ||
            p1[kPage] != pat(1, 0, 0x33) || p2[kPage] != pat(1, 0, 0x33))
            fail("multi_read");
        p1[0] = 0x55;
        if (p1[0] != 0x55 || p2[0] != pat(0, 0, 0x33))
            fail("multi_isolated");
        p1[kPage] = 0x66;
        if (p1[kPage] != 0x66 || p2[kPage] != pat(1, 0, 0x33))
            fail("multi_isolated2");
        if (pread_exact((int)fd, g_buf, 8, 0) != 8) fail("multi_pread");
        for (unsigned long i = 0; i < 8; ++i)
            if (g_buf[i] != pat(0, i, 0x33))
                fail("multi_source_intact");
        /* 源 truncate 到 100：m2 的 page1 借用被撤（不访问，访问会 kill）；
         * m1 的已 CoW 两页保留（即使 page1 越新 EOF）且可写。 */
        if (user_ftruncate((int)fd, 100) != 0) fail("multi_truncate");
        if (p1[0] != 0x55 || p1[kPage] != 0x66)
            fail("multi_cow_preserved");
        p1[kPage + 5] = 0x77;
        if (p1[kPage + 5] != 0x77) fail("multi_cow_rewrite");
        if (p2[50] != pat(0, 50, 0x33) || p2[200] != 0)
            fail("multi_borrow_keep_tail_zero");
        if (user_munmap(reinterpret_cast<void*>(m1), 2 * kPage) != 0)
            fail("multi_munmap1");
        if (user_munmap(reinterpret_cast<void*>(m2), 2 * kPage) != 0)
            fail("multi_munmap2");
        if (user_close((int)fd) != 0) fail("multi_close");
        if (user_unlink("/ks_s4_multi") != 0) fail("multi_unlink");
    }

    /* ── 4. partial 100B 尾零 + mprotect + 私有写不改源 ── */
    {
        const long fd = user_openat(AT_FDCWD, "/ks_s4_part",
                                    O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd < 3) fail("part_open");
        for (unsigned long i = 0; i < 100; ++i)
            g_buf[i] = static_cast<unsigned char>((0x80u + i * 3u) & 0xffu);
        if (write_exact((int)fd, g_buf, 100) != 100) fail("part_write");
        const long map = user_mmap(nullptr, kPage,
                                   UABI_PROT_READ | UABI_PROT_WRITE,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) fail("part_mmap");
        volatile unsigned char* mp =
            reinterpret_cast<volatile unsigned char*>(map);
        for (unsigned long i = 0; i < 100; ++i)
            if (mp[i] != g_buf[i]) fail("part_head");
        for (unsigned long i = 100; i < kPage; ++i)
            if (mp[i] != 0) fail("part_tail_zero");
        mp[0] = 0x5A;
        if (mp[0] != 0x5A) fail("part_private_write");
        if (pread_exact((int)fd, g_buf, 100, 0) != 100) fail("part_pread");
        for (unsigned long i = 0; i < 100; ++i)
            if (g_buf[i] != static_cast<unsigned char>((0x80u + i * 3u) & 0xffu))
                fail("part_source_unchanged");
        if (user_mprotect(reinterpret_cast<void*>(map), kPage,
                          UABI_PROT_READ) != 0)
            fail("part_ro");
        if (mp[0] != 0x5A || mp[99] != g_buf[99] || mp[100] != 0)
            fail("part_ro_tail");
        if (user_mprotect(reinterpret_cast<void*>(map), kPage,
                          UABI_PROT_READ | UABI_PROT_WRITE) != 0)
            fail("part_rw");
        mp[200] = 0x6B;
        if (mp[200] != 0x6B) fail("part_rw_write");
        if (user_munmap(reinterpret_cast<void*>(map), kPage) != 0)
            fail("part_munmap");
        if (user_close((int)fd) != 0) fail("part_close");
        if (user_unlink("/ks_s4_part") != 0) fail("part_unlink");
    }

    /* ── 5. MP-12：unlink+close 后映射仍可用；全部 munmap 后无泄漏 ── */
    {
        for (int r = 0; r < 3; ++r) {
            const long fd = user_openat(AT_FDCWD, "/ks_s4_life",
                                        O_CREAT | O_RDWR | O_TRUNC, 0644);
            if (fd < 3) fail("life_open");
            make_file((int)fd, 4, 0x44);
            const long map = user_mmap(nullptr, 4 * kPage,
                                       UABI_PROT_READ | UABI_PROT_WRITE,
                                       UABI_MAP_PRIVATE, fd, 0);
            if (!map_ok(map)) fail("life_mmap");
            volatile unsigned char* mp =
                reinterpret_cast<volatile unsigned char*>(map);
            if (mp[0] != pat(0, 0, 0x44) || mp[3 * kPage] != pat(3, 0, 0x44))
                fail("life_read");
            mp[kPage] = 0x99;   /* 一页 CoW */
            if (user_unlink("/ks_s4_life") != 0) fail("life_unlink");
            if (user_close((int)fd) != 0) fail("life_close");
            /* unlink+close 后映射仍存活可读写 */
            if (mp[0] != pat(0, 0, 0x44) || mp[kPage] != 0x99)
                fail("life_after_unlink");
            mp[2 * kPage] = 0xAA;
            if (mp[2 * kPage] != 0xAA) fail("life_write_after_unlink");
            if (user_munmap(reinterpret_cast<void*>(map), 4 * kPage) != 0)
                fail("life_munmap");
            if (user_statfs("/", &g_fs1) != 0) fail("life_statfs");
            if (g_fs1.f_bfree != g_fs0.f_bfree) fail("life_page_leak");
            if (g_fs1.f_ffree != g_fs0.f_ffree) fail("life_inode_leak");
        }
    }

    (void)emit("UMMAP_S4_SMOKE_OK\n", 18);
    user_exit(0);
}
