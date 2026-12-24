/* userland/0.1/apps/ummap_kill/cases/shared_offset.cpp — T-MM-09 offset>=i_size kill
 *
 * 流程：建 1 页文件 → MAP_SHARED offset=4096（>= i_size）映射 4096 字节
 * （允许建 VMA，不预建 PTE）→ 访问映射首页（页偏移 4096 >= i_size 4096）
 * → chunk_load_or_found 拒绝 → #PF vec=14 kill（exit=142）。若未 kill 则
 * 打印 UMMAP_FAIL 并 exit(5)。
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

void ummap_kill_shared_offset()
{
    const long fd = user_openat(AT_FDCWD, "/ks_off",
                                O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 3) fail("open", 4);

    static unsigned char page[4096];
    for (unsigned long i = 0; i < sizeof page; ++i)
        page[i] = static_cast<unsigned char>((i * 5u + 3u) & 0xffu);
    if (user_write((int)fd, page, sizeof page) != (long)sizeof page)
        fail("write", 5);

    const long map = user_mmap(nullptr, 4096ul, UABI_PROT_READ,
                               UABI_MAP_SHARED, fd, 4096ul);
    if (map <= 0) fail("mmap", 4);
    unsigned char* mp = reinterpret_cast<unsigned char*>(map);

    (void)emit("UMMAP_KILL_SHARED_OFF_ARMED\n", 28);

    /* offset >= i_size：首次访问缺页必须失败 kill。 */
    volatile unsigned char v = mp[0];
    (void)v;
    fail("off_page_survived", 17);
}
