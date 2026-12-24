/* ubdev_nosync_reader — 配对 ubdev_nosync_writer：跨进程重读缓存命中
 *
 * open O_RDONLY → pread 同一页，应看到 writer 留在 bdev 页缓存里的脏内容
 * （若未 msync 但盘上未同步，此页仍从同一全局 bdev inode 页缓存命中）。
 * 打印 UBDEV_NOSYNC_CACHE_HIT_OK 后 exit；进程收尸 close 最后引用触发 bdev
 * release 回写 + flush（脚本随后 bdevstat 应见 dirty_chunks=0 且
 * writeback_attempts>0）。
 */

#include "user_runtime.h"
#include "user_printf.h"
#include "bdev_test_cfg.h"

namespace {
constexpr uint64_t kPage = 4096;
constexpr uint64_t kOff = 16 * kPage;
[[noreturn]] void fail(const char* stage, long rc = 0)
{
    if (rc != 0) uprintf("UBDEV_NOSYNC_READER_FAIL %s rc=%ld\n", stage, rc);
    else uprintf("UBDEV_NOSYNC_READER_FAIL %s\n", stage);
    user_exit(5);
}
} // namespace

int main(int, char**)
{
    char dev[128];
    const int cr = bdev_test_cfg::load_device("bdev.test.device", dev, sizeof(dev));
    if (cr != 0) fail("cfg", cr);

    const long fd = user_openat(AT_FDCWD, dev, O_RDONLY, 0);
    if (fd < 0) fail("open", fd);
    unsigned char buf[kPage];
    if (user_pread(static_cast<int>(fd), buf, kPage,
                   static_cast<long>(kOff)) != static_cast<long>(kPage))
        fail("pread");
    for (uint64_t i = 0; i < kPage; ++i) {
        const unsigned char want =
            static_cast<unsigned char>(0x4eu ^ (unsigned char)((i * 13u) & 0xffu));
        if (buf[i] != want) fail("content_mismatch", static_cast<long>(i));
    }
    if (user_close(static_cast<int>(fd)) != 0) fail("close");
    uprintf("UBDEV_NOSYNC_CACHE_HIT_OK\n");
    user_exit(0);
}
