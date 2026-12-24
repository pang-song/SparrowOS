/* ubdev_nosync_writer — 无 msync 不回写观测（写脏后不留任何 bdev fd 退出）
 *
 * 步骤：open O_RDWR → mmap(MAP_SHARED, RW) 页 → close(fd)（此时映射尚未触页，
 * 页干净，close release 无写回）→ 关 fd 后直接写映射地址（#PF 触页后
 * note_writable_map 标 kDirty；无 msync/fsync/close）→ 打印 marker 后 exit。
 * 进程退出只 unmap（无任何 bdev fd 可触发 release），脏 chunk 留在全局 bdev
 * inode 页缓存里；随后 kshell `bdevstat` 应看到 dirty_chunks>0 且
 * writeback_attempts=0。由 scripts/kshell/bdev_nosync_observe.txt 配对
 * ubdev_nosync_reader 验证同页缓存跨进程可见与之后 release 回写。
 */

#include "user_runtime.h"
#include "user_printf.h"
#include "bdev_test_cfg.h"

namespace {
constexpr uint64_t kPage = 4096;
constexpr uint64_t kOff = 16 * kPage;
[[noreturn]] void fail(const char* stage, long rc = 0)
{
    if (rc != 0) uprintf("UBDEV_NOSYNC_WRITER_FAIL %s rc=%ld\n", stage, rc);
    else uprintf("UBDEV_NOSYNC_WRITER_FAIL %s\n", stage);
    user_exit(5);
}
} // namespace

int main(int, char**)
{
    char dev[128];
    const int cr = bdev_test_cfg::load_device("bdev.test.device", dev, sizeof(dev));
    if (cr != 0) fail("cfg", cr);

    const long fd = user_openat(AT_FDCWD, dev, O_RDWR, 0);
    if (fd < 0) fail("open", fd);
    sparrow_stat st{};
    if (user_fstat(static_cast<int>(fd), &st) != 0) fail("fstat");
    if (!SPARROW_S_ISBLK(st.st_mode) || st.st_size < static_cast<long>(kOff + kPage))
        fail("node");

    const long w = user_mmap(nullptr, kPage, USER_PROT_READ | USER_PROT_WRITE,
                             USER_MAP_SHARED | USER_MAP_NORESERVE, static_cast<int>(fd),
                             kOff);
    if (w < 0) fail("mmap", w);
    /* 关键：关 fd 时页尚未触、chunk 不存在/干净，release 不会写回任何东西。 */
    if (user_close(static_cast<int>(fd)) != 0) fail("close_clean");

    unsigned char* p = reinterpret_cast<unsigned char*>(static_cast<uintptr_t>(w));
    for (uint64_t i = 0; i < kPage; ++i)
        p[i] = static_cast<unsigned char>(0x4eu ^ (unsigned char)((i * 13u) & 0xffu));
    volatile unsigned char chk = p[0];
    (void)chk;

    uprintf("UBDEV_NOSYNC_WRITER_DIRTY offset=%llu\n",
            static_cast<unsigned long long>(kOff));
    user_exit(0);
}
