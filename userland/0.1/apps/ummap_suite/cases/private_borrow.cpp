/* userland/0.1/apps/ummap_suite/cases/private_borrow.cpp
 * — S3a：MAP_PRIVATE 只读借用罩（BORROWED alias）用户态冒烟
 *
 * 流程：
 *   1) 写 64 页文件（源 tmpfs 页缓存 64 页全部 RESIDENT）；
 *      mmap(MAP_PRIVATE, PROT_READ) 后立即逐字节读 64 页，与 pattern 一致；
 *      S3a 只读提前罩应在 mmap 返回前建 BORROWED alias 并映射只读 PTE，
 *      读取阶段不需要逐页 #PF（配套脚本 excstat 观测）。
 *   2) partial 尾页回退：100+ 字节文件映射整页，头部内容一致、尾部为零。
 *   3) 写 VMA 回归：MAP_PRIVATE PROT_READ|PROT_WRITE 走旧私有复制路径，
 *      读一致、私改映射可见、pread 源文件保持旧值。
 *   4) 全部 munmap/close/unlink，输出 UMMAP_PRIVATE_BORROW_OK，exit(0)。
 */

#include "user_runtime.h"

namespace {

constexpr unsigned long kPage  = 4096UL;
constexpr unsigned long kPages = 64UL;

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

}  // namespace

void ummap_suite_private_borrow()
{
    /* ── 1. 64 页只读 MAP_PRIVATE：源全部 resident，应被借用罩 ── */
    {
        const long fd = user_openat(AT_FDCWD, "/ks_borrow_ro",
                                    O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd < 3) fail("ro_open");
        for (unsigned long p = 0; p < kPages; ++p) {
            for (unsigned long i = 0; i < kPage; ++i)
                g_buf[i] = pat(p, i, 0x21);
            if (write_exact((int)fd, g_buf, kPage) != (long)kPage)
                fail("ro_write");
        }
        const long map = user_mmap(nullptr, kPages * kPage, UABI_PROT_READ,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) fail("ro_mmap");
        const volatile unsigned char* mp =
            reinterpret_cast<const volatile unsigned char*>(map);
        for (unsigned long p = 0; p < kPages; ++p) {
            for (unsigned long i = 0; i < kPage; ++i) {
                if (mp[p * kPage + i] != pat(p, i, 0x21))
                    fail("ro_content");
            }
        }
        if (user_munmap(reinterpret_cast<void*>(map), kPages * kPage) != 0)
            fail("ro_munmap");
        if (user_close((int)fd) != 0) fail("ro_close");
        if (user_unlink("/ks_borrow_ro") != 0) fail("ro_unlink");
    }

    /* ── 2. partial 尾页：整页借用 + 尾页私有复制回退 ── */
    {
        const long fd = user_openat(AT_FDCWD, "/ks_borrow_part",
                                    O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd < 3) fail("part_open");
        for (unsigned long i = 0; i < kPage; ++i)
            g_buf[i] = pat(0, i, 0x42);
        if (write_exact((int)fd, g_buf, kPage) != (long)kPage)
            fail("part_write0");
        for (unsigned long i = 0; i < 100UL; ++i)
            g_buf[i] = pat(1, i, 0x42);
        if (write_exact((int)fd, g_buf, 100UL) != 100L)
            fail("part_write1");
        const long map = user_mmap(nullptr, 2 * kPage, UABI_PROT_READ,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) fail("part_mmap");
        const volatile unsigned char* mp =
            reinterpret_cast<const volatile unsigned char*>(map);
        for (unsigned long i = 0; i < kPage; ++i) {
            if (mp[i] != pat(0, i, 0x42)) fail("part_page0");
        }
        for (unsigned long i = 0; i < 100UL; ++i) {
            if (mp[kPage + i] != pat(1, i, 0x42)) fail("part_page1_head");
        }
        for (unsigned long i = 100UL; i < kPage; ++i) {
            if (mp[kPage + i] != 0) fail("part_page1_tail_zero");
        }
        if (user_munmap(reinterpret_cast<void*>(map), 2 * kPage) != 0)
            fail("part_munmap");
        if (user_close((int)fd) != 0) fail("part_close");
        if (user_unlink("/ks_borrow_part") != 0) fail("part_unlink");
    }

    /* ── 3. 写 VMA 回归：旧私有复制路径，不生成 BORROWED ── */
    {
        const long fd = user_openat(AT_FDCWD, "/ks_borrow_rw",
                                    O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd < 3) fail("rw_open");
        for (unsigned long p = 0; p < 2; ++p) {
            for (unsigned long i = 0; i < kPage; ++i)
                g_buf[i] = pat(p, i, 0x63);
            if (write_exact((int)fd, g_buf, kPage) != (long)kPage)
                fail("rw_write");
        }
        const long map = user_mmap(nullptr, 2 * kPage,
                                   UABI_PROT_READ | UABI_PROT_WRITE,
                                   UABI_MAP_PRIVATE, fd, 0);
        if (!map_ok(map)) fail("rw_mmap");
        volatile unsigned char* mp =
            reinterpret_cast<volatile unsigned char*>(map);
        for (unsigned long p = 0; p < 2; ++p) {
            for (unsigned long i = 0; i < kPage; ++i) {
                if (mp[p * kPage + i] != pat(p, i, 0x63))
                    fail("rw_read_content");
            }
        }
        for (unsigned long i = 0; i < 32; ++i)
            mp[i] = static_cast<unsigned char>(0xC0 ^ i);
        for (unsigned long i = 0; i < 32; ++i) {
            if (mp[i] != static_cast<unsigned char>(0xC0 ^ i))
                fail("rw_private_visible");
        }
        /* pread 源仍为原值（写只进私有帧）。 */
        if (pread_exact((int)fd, g_buf, 32, 0) != 32) fail("rw_pread");
        for (unsigned long i = 0; i < 32; ++i) {
            if (g_buf[i] != pat(0, i, 0x63)) fail("rw_source_unchanged");
        }
        if (user_munmap(reinterpret_cast<void*>(map), 2 * kPage) != 0)
            fail("rw_munmap");
        if (user_close((int)fd) != 0) fail("rw_close");
        if (user_unlink("/ks_borrow_rw") != 0) fail("rw_unlink");
    }

    (void)emit("UMMAP_PRIVATE_BORROW_OK\n", 24);
    user_exit(0);
}
