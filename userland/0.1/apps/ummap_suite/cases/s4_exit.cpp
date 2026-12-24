/* userland/0.1/apps/ummap_suite/cases/s4_exit.cpp — MP-12 进程退出收尸（故意不 munmap）
 *
 * 创建 4 页文件 → unlink 后仍持有 fd → MAP_PRIVATE 4 页并读借/CoW 混合 →
 * 不 munmap、不 close，直接 user_exit(0)。进程 teardown 必须释放所有 private
 * 页/源 inode 引用且无 PANIC；配套 SCRIPT 观察 uexec reaped 的 fpa_pages
 * delta 与日志（无 PANIC / 无 UMMAP_FAIL）。
 */

#include "user_runtime.h"

namespace {
constexpr unsigned long kPage = 4096UL;
bool emit(const char* s, unsigned long n) { return user_write(1, s, n) == (long)n; }
[[noreturn]] void fail(const char* stage)
{
    (void)emit("UMMAP_FAIL ", 11);
    unsigned long n = 0;
    while (stage[n] != '\0') ++n;
    (void)emit(stage, n);
    (void)emit("\n", 1);
    user_exit(5);
}
} // namespace

void ummap_suite_s4_exit()
{
    static unsigned char buf[kPage];
    for (unsigned long i = 0; i < kPage; ++i)
        buf[i] = static_cast<unsigned char>((i * 7u + 9u) & 0xffu);
    const long fd = user_openat(AT_FDCWD, "/ks_s4_exit",
                                O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 3) fail("open");
    for (int p = 0; p < 4; ++p) {
        if (user_write((int)fd, buf, kPage) != (long)kPage) fail("write");
    }
    const long map = user_mmap(nullptr, 4 * kPage,
                               UABI_PROT_READ | UABI_PROT_WRITE,
                               UABI_MAP_PRIVATE, fd, 0);
    if (map <= 0) fail("mmap");
    volatile unsigned char* mp = reinterpret_cast<volatile unsigned char*>(map);
    /* 借用读 + 一页 CoW + 一页直写私有，保留映射直接退出 */
    if (mp[0] != buf[0] || mp[kPage] != buf[0] || mp[2 * kPage] != buf[0])
        fail("read");
    mp[kPage] = 0xA5;
    mp[3 * kPage + 7] = 0x5A;
    if (mp[kPage] != 0xA5 || mp[3 * kPage + 7] != 0x5A) fail("write");
    if (user_unlink("/ks_s4_exit") != 0) fail("unlink");
    (void)emit("UMMAP_S4_EXIT_ARMED\n", 20);
    user_exit(0);
}
