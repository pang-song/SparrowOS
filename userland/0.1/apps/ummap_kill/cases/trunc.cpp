/* userland/0.1/apps/ummap_kill/cases/trunc.cpp — T-MM-10② 截断后访问未播种页应被 kill
 *
 * 流程：建 3 页文件 → MAP_PRIVATE 3 页 → 触达第 3 页 → ftruncate 到 100 字节
 * → 访问第 2 页（未播种，页偏移 4096 >= align_up(100)）→ 缺页失败走
 * ummu_fault_kill_current（#PF vec=14，exit=142）。若未 kill 则打印
 * UMMAP_FAIL 并 exit(5)。独立 SCRIPT 条目验收 termination kind=fault vec=14。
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

void ummap_kill_trunc()
{
    const long fd = user_openat(AT_FDCWD, "/k_trunc",
                                O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 3) fail("open", 4);

    static unsigned char page[4096];
    for (unsigned long i = 0; i < sizeof page; ++i)
        page[i] = static_cast<unsigned char>(i & 0xffu);
    for (int p = 0; p < 3; ++p) {
        if (user_write((int)fd, page, sizeof page) != (long)sizeof page)
            fail("write", 5);
    }

    const long map = user_mmap(nullptr, 3 * 4096ul, UABI_PROT_READ,
                               UABI_MAP_PRIVATE, fd, 0);
    if (map <= 0) fail("mmap", 4);
    unsigned char* mp = reinterpret_cast<unsigned char*>(map);

    /* 触达第 3 页（已有 PTE，不影响下面第 2 页未播种）。 */
    volatile unsigned char v0 = mp[2 * 4096ul];
    (void)v0;

    if (user_ftruncate((int)fd, 100) != 0) fail("ftruncate", 9);

    (void)emit("UMMAP_KILL_TRUNC_ARMED\n", 23);

    /* 访问被截页（未播种，页偏移 4096）：期望 #PF 补页失败 → kill。 */
    volatile unsigned char v1 = mp[4096ul];
    (void)v1;
    fail("trunc_page_survived", 19);
}
