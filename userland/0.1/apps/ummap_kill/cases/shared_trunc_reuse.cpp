/* userland/0.1/apps/ummap_kill/cases/shared_trunc_reuse.cpp
 * — T-MM-10②③ / LF-07：shared truncate 后物理帧复用安全
 *
 * 流程：
 *   1) 建 3 页文件（pattern），MAP_SHARED RW 3 页，触达三页（resident+PTE）；
 *   2) ftruncate 到 100 字节（先撤被截页 PTE/TLB 再 free 帧）；
 *   3) 访问保留页 0：前 100 字节为原 pattern、尾零；
 *   4) 新建文件写 32 页全 0x5A（填新 pattern 迫使 FPA 复用刚释放的物理帧）；
 *   5) 访问旧 VA 第 2 页（页偏移 4096）：正确行为是先撤 PTE → 访问走 #PF
 *      → inode host off>=i_size 拒绝 → kill（vec=14, exit=142）。
 *      若仍读到 0x5A（物理帧复用泄漏）或任何内容（存活），打印 UMMAP_FAIL
 *      并 exit(5)。独立 SCRIPT 条目验收 termination kind=fault vec=14。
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

void ummap_kill_shared_trunc_reuse()
{
    const long fd = user_openat(AT_FDCWD, "/ks_trunc_s",
                                O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 3) fail("open", 4);

    static unsigned char page[4096];
    for (unsigned long i = 0; i < sizeof page; ++i)
        page[i] = static_cast<unsigned char>((i * 11u + 5u) & 0xffu);
    for (int p = 0; p < 3; ++p) {
        if (user_write((int)fd, page, sizeof page) != (long)sizeof page)
            fail("write", 5);
    }

    const long map = user_mmap(nullptr, 3 * 4096ul,
                               UABI_PROT_READ | UABI_PROT_WRITE,
                               UABI_MAP_SHARED, fd, 0);
    if (map <= 0) fail("mmap", 4);
    unsigned char* mp = reinterpret_cast<unsigned char*>(map);

    /* 触达三页：建立 PTE 并驻留（chunk 本身由 write 已驻留）。 */
    for (int p = 0; p < 3; ++p) {
        volatile unsigned char v = mp[(unsigned long)p * 4096ul];
        (void)v;
    }

    if (user_ftruncate((int)fd, 100) != 0) fail("ftruncate", 9);
    if (mp[0] != page[0] || mp[99] != page[99]) fail("keep_head", 9);
    for (unsigned long i = 100; i < 4096; i += 37)
        if (mp[i] != 0) fail("keep_tail_zero", 14);

    /* 迫使 FPA 复用被截释放的物理帧：写 32 页新 pattern。 */
    for (unsigned long i = 0; i < sizeof page; ++i) page[i] = 0x5Au;
    const long nfd = user_openat(AT_FDCWD, "/ks_reuse_new",
                                 O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (nfd < 3) fail("open_new", 8);
    for (int p = 0; p < 32; ++p) {
        if (user_write((int)nfd, page, sizeof page) != (long)sizeof page)
            fail("write_new", 9);
    }

    (void)emit("UMMAP_KILL_SHARED_TRUNC_REUSE_ARMED\n", 36);

    /* 旧 VA 页 1：必须已被撤 PTE → #PF kill；若读到复用帧 0x5A 则复用泄漏。 */
    const volatile unsigned char v = mp[4096ul];
    if (v == 0x5Au) fail("reuse_leak", 10);
    fail("trunc_page_survived", 19);
}
