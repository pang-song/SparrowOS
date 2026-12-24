/* ubdev_eof_kill — 块设备映射越过容量末尾的页访问 → 预期 #PF kill
 *
 * open O_RDONLY + fstat S_IFBLK；mmap 2 页，offset = 最后一页起点，因此第 2 页
 * 落在 i_size 之外。mmap 允许建 VMA（range_page_ok 不按 i_size 截断），首触
 * 越界页由 bdev_host chunk_load_or_found 拒绝 → #PF(vec=14) kill，status=142，
 * 不 PANIC。脚本断言 reaped exit=142 / termination kind=fault vec=14。
 */

#include "user_runtime.h"
#include "user_printf.h"
#include "bdev_test_cfg.h"

namespace {
constexpr uint64_t kPage = 4096;
} // namespace

int main(int, char**)
{
    char dev[128];
    const int cr = bdev_test_cfg::load_device("bdev.test.device", dev, sizeof(dev));
    if (cr != 0) { uprintf("UBDEV_EOF_FAIL cfg rc=%d\n", cr); user_exit(5); }

    const long fd = user_openat(AT_FDCWD, dev, O_RDONLY, 0);
    if (fd < 0) { uprintf("UBDEV_EOF_FAIL open rc=%ld\n", fd); user_exit(5); }
    sparrow_stat st{};
    if (user_fstat(static_cast<int>(fd), &st) != 0 ||
        !SPARROW_S_ISBLK(st.st_mode) || st.st_size < static_cast<long>(2 * kPage)) {
        uprintf("UBDEV_EOF_FAIL node\n");
        user_exit(5);
    }
    const uint64_t sz = static_cast<uint64_t>(st.st_size);
    const uint64_t off = (sz - kPage) & ~(kPage - 1);
    const long m = user_mmap(nullptr, 2 * kPage, USER_PROT_READ,
                             USER_MAP_SHARED | USER_MAP_NORESERVE,
                             static_cast<int>(fd), off);
    if (m < 0) { uprintf("UBDEV_EOF_FAIL mmap rc=%ld\n", m); user_exit(5); }
    const volatile unsigned char* p =
        reinterpret_cast<const volatile unsigned char*>(static_cast<uintptr_t>(m));
    uprintf("UBDEV_EOF_ARMED off=%llu size=%llu\n",
            static_cast<unsigned long long>(off),
            static_cast<unsigned long long>(sz));
    /* 第 2 页 offset >= size → 预期 #PF kill（vec=14, status=142）。 */
    const volatile unsigned char x = p[kPage];
    (void)x;
    uprintf("UBDEV_EOF_FAIL not_killed\n");
    user_exit(5);
}
