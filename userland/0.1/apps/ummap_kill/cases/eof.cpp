/* userland/0.1/apps/ummap_kill/cases/eof.cpp — D7/R-02 越 EOF 页访问应被 kill
 *
 * 流程：建 100 字节文件 → MAP_PRIVATE 映射 8192 字节（最后部分页合法尾零，
 * 第 2 页整页越过文件有效页）→ 访问第 2 页（页偏移 4096 >= align_up(100)）
 * → 缺页失败走 ummu_fault_kill_current（#PF vec=14，exit=142）。若未 kill
 * 则打印 UMMAP_FAIL 并 exit(5)。独立 SCRIPT 条目验收 kill。
 */

#include "user_runtime.h"

namespace {
bool emit(const char* s, unsigned long n)
{
    return user_write(1, s, n) == (long)n;
}
[[noreturn]] void fail(const char* stage, unsigned long n)
{
    (void)emit("UMMAP_FAIL ", 11);
    (void)emit(stage, n);
    (void)emit("\n", 1);
    user_exit(5);
}
}  // namespace

void ummap_kill_eof()
{
    const long fd = user_openat(AT_FDCWD, "/k_eof",
                                O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 3) fail("open", 4);

    static unsigned char buf[100];
    for (unsigned long i = 0; i < sizeof buf; ++i)
        buf[i] = static_cast<unsigned char>((i * 7u) & 0xffu);
    if (user_write((int)fd, buf, sizeof buf) != (long)sizeof buf)
        fail("write", 5);

    const long map = user_mmap(nullptr, 2 * 4096ul, UABI_PROT_READ,
                               UABI_MAP_PRIVATE, fd, 0);
    if (map <= 0) fail("mmap", 4);
    unsigned char* mp = reinterpret_cast<unsigned char*>(map);

    /* 最后部分页可读（尾零阶段先不访问，避免任何前置误触发）。 */
    (void)emit("UMMAP_KILL_EOF_ARMED\n", 21);

    /* 访问越过文件最后页的整页（页偏移 4096）：期望 #PF → kill。 */
    volatile unsigned char v = mp[4096ul];
    (void)v;
    fail("eof_page_survived", 17);
}
