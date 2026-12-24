/* userland/0.1/apps/ummap_suite/cases/shared_premap.cpp
 * — S1 / MP-01：写文件（源页全部 resident）→ mmap MAP_SHARED → 立即读一致
 *
 * 流程：
 *   1) 建文件写 128 页 pattern（tmpfs 页缓存 128 页全部 RESIDENT）；
 *   2) mmap MAP_SHARED PROT_READ|PROT_WRITE 128 页；
 *      S1 在 mmap 返回前应已把 128 个 RESIDENT chunk 提前装进 PTE；
 *   3) 逐页逐字节读映射，必须与写入 pattern 完全一致 → 输出
 *      UMMAP_SHARED_PREMAPPED_OK，exit(0)。
 *
 * 观测证据：配套 SCRIPT 先 `excstat reset`，程序退出后 `excstat` 打印
 * 每 CPU vec14 Page Fault 的 user 计数。128 页若未提前映射，读取阶段将
 * 至少新增 ~128 次用户 #PF；提前映射生效时增量应远小于 128（仅进程
 * 启动/代码/栈等少量缺页）。uexec 收尾也会打印 obs pf=a/b/c。
 * 字符串使用 /ks_premap* 独立路径，不影响现有 vfs_mmap_smoke.txt。
 */

#include "user_runtime.h"

namespace {

constexpr unsigned long kPage  = 4096UL;
constexpr unsigned long kPages = 128UL;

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

unsigned char pat(unsigned long page, unsigned long off)
{
    return static_cast<unsigned char>(
        ((page + 1UL) * 37UL + off * 11UL + (off >> 8) * 5UL) & 0xffUL);
}

static unsigned char g_page[kPage];

}  // namespace

void ummap_suite_shared_premap()
{
    const long fd = user_openat(AT_FDCWD, "/ks_premap",
                                O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 3) fail("open", 4);

    for (unsigned long p = 0; p < kPages; ++p) {
        for (unsigned long i = 0; i < kPage; ++i) g_page[i] = pat(p, i);
        long done = 0;
        while (done < (long)kPage) {
            const long w = user_write((int)fd, g_page + done,
                                      kPage - (unsigned long)done);
            if (w <= 0) fail("write", 5);
            done += w;
        }
    }

    const long map = user_mmap(nullptr, kPages * kPage,
                               UABI_PROT_READ | UABI_PROT_WRITE,
                               UABI_MAP_SHARED, fd, 0);
    if (map <= 0 || ((static_cast<unsigned long>(map) & (kPage - 1UL)) != 0))
        fail("mmap", 4);

    const volatile unsigned char* mp =
        reinterpret_cast<const volatile unsigned char*>(map);

    /* 立即读全部 128 页；S1 已驻留页提前映射，不应逐页进 #PF handler。 */
    for (unsigned long p = 0; p < kPages; ++p) {
        for (unsigned long i = 0; i < kPage; ++i) {
            if (mp[p * kPage + i] != pat(p, i)) fail("content", 7);
        }
    }

    if (user_munmap(reinterpret_cast<void*>(map), kPages * kPage) != 0)
        fail("munmap", 6);
    if (user_close((int)fd) != 0) fail("close", 5);
    if (user_unlink("/ks_premap") != 0) fail("unlink", 6);

    (void)emit("UMMAP_SHARED_PREMAPPED_OK\n", 26);
    user_exit(0);
}
