/* userland/0.1/apps/ummap_kill/cases/shared_eof.cpp — T-MM-09 shared 越 EOF kill
 *
 * 流程：建 100 字节文件 → MAP_SHARED 映射 8192 字节 → 先验证最后部分页
 * [0,100) 内容与 [100,4096) 尾零合法 → 访问越过文件最后页的第 2 页
 * （页偏移 4096 >= i_size）→ chunk_load_or_found 拒绝 → #PF vec=14 kill
 * （exit=142）。若未 kill 则打印 UMMAP_FAIL 并 exit(5)。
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

void ummap_kill_shared_eof()
{
    const long fd = user_openat(AT_FDCWD, "/ks_eof",
                                O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 3) fail("open", 4);

    static unsigned char buf[100];
    for (unsigned long i = 0; i < sizeof buf; ++i)
        buf[i] = static_cast<unsigned char>((i * 7u + 1u) & 0xffu);
    if (user_write((int)fd, buf, sizeof buf) != (long)sizeof buf)
        fail("write", 5);

    const long map = user_mmap(nullptr, 2 * 4096ul, UABI_PROT_READ,
                               UABI_MAP_SHARED, fd, 0);
    if (map <= 0) fail("mmap", 4);
    unsigned char* mp = reinterpret_cast<unsigned char*>(map);

    /* 最后部分页合法：文件头 + 尾零。 */
    if (mp[0] != buf[0] || mp[99] != buf[99]) fail("head", 4);
    if (mp[100] != 0 || mp[4095] != 0) fail("tail_zero", 9);

    (void)emit("UMMAP_KILL_SHARED_EOF_ARMED\n", 28);

    /* 访问越过文件最后页的整页（页偏移 4096）：期望 #PF → kill。 */
    volatile unsigned char v = mp[4096ul];
    (void)v;
    fail("eof_page_survived", 17);
}
