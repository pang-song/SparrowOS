/* userland/0.1/apps/ummap_kill/cases/cow_trunc.cpp — S3b MP-07
 *
 * MAP_PRIVATE 只读借用的页被源 ftruncate 缩到页下：S3a/S3b 失效路径撤掉
 * 借 PTE 与 alias；再次访问该页走 #PF，因新 EOF 拒绝补页 → ummu_fault_kill
 * （termination kind=fault vec=14(PF) status=142，reaped exit=142）。
 * 若访问存活或读到旧数据则打印 UMMAP_FAIL 并 exit(5)。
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

void ummap_kill_cow_trunc()
{
    const long fd = user_openat(AT_FDCWD, "/ks_cow_tk",
                                O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 3) fail("open", 4);
    static unsigned char page[4096];
    for (unsigned long i = 0; i < sizeof page; ++i)
        page[i] = static_cast<unsigned char>((i * 7u + 3u) & 0xffu);
    for (int p = 0; p < 2; ++p) {
        if (user_write((int)fd, page, sizeof page) != (long)sizeof page)
            fail("write", 5);
    }

    const long map = user_mmap(nullptr, 2 * 4096ul, UABI_PROT_READ,
                               UABI_MAP_PRIVATE, fd, 0);
    if (map <= 0) fail("mmap", 4);
    volatile unsigned char* mp = reinterpret_cast<volatile unsigned char*>(map);

    /* 触达两页：建立借用 alias + 只读 PTE（premap 也会建；读确认） */
    volatile unsigned char v0 = mp[0];
    volatile unsigned char v1 = mp[4096ul];
    (void)v0;
    (void)v1;

    /* 源截断到 100 字节：page1 的借用 PTE/alias 应被撤掉 */
    if (user_ftruncate((int)fd, 100) != 0) fail("ftruncate", 9);

    (void)emit("UMMAP_COW_TRUNC_KILL_ARMED\n", 27);

    /* 再次访问 page1：新 EOF 下整页补页失败 → #PF kill（不读旧帧/UAF）。 */
    volatile unsigned char v2 = mp[4096ul];
    (void)v2;
    fail("trunc_page_survived", 19);
}
