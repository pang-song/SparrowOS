/* ════════════════════════════════════════════════════════════════════════
 * bdev_rw_smoke — 0.2.2.5 S5 真实测试盘 bdev 读写 mmap / msync / PTE D 专项
 *
 * 设备来源：/tests/audit.cfg.blob 的 bdev.test.device key（必需；与 audit.device
 * 分开，仅指向可丢弃 QEMU 隔离测试盘，绝不在实体机真实数据卷运行）。
 *
 * 覆盖：
 *   A. open O_RDWR + fstat S_IFBLK + ioctl(BLKSSZGET/BLKGETSIZE64)；
 *      O_TRUNC 拒绝 -EINVAL；ftruncate -EINVAL；fallocate -ENODEV；
 *   B. mmap(MAP_SHARED, PROT_READ|PROT_WRITE) → 写页 → msync(MS_SYNC) →
 *      pread / 另一只读映射 / 重开设备读回一致；
 *   C. pwrite + fsync → 映射 MS_SYNC|MS_INVALIDATE 驱逐后 pread 从盘重读一致；
 *   D. PTE D 扫描专项（D0-1 路径 B）：
 *        首次映射写 → msync 清脏+清 D+失效 TLB → 直接写映射地址（不再经
 *        syscall）→ pread 命中同一页缓存看到新值 → 下次 msync 必须靠 PTE D
 *        扫描抓到并回写 → MS_INVALIDATE 驱逐后 pread 从盘读到新值；
 *        若清 D 后 TLB 未失效或 D 扫描缺失，U 盘仍是旧值 → 明确失败。
 *   E. mprotect 只读→可写后的映射写 → msync → 驱逐重读一致。
 *
 * 成功打印 UBDEV_RW_SMOKE_OK 并 exit(0)；失败打印 UBDEV_RW_FAIL <stage>
 * 并 exit(5)。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user_runtime.h"
#include "user_printf.h"
#include "bdev_test_cfg.h"

namespace {

constexpr uint64_t kPage = 4096;
constexpr uint64_t kOffA = 16 * kPage;
constexpr uint64_t kOffB = 17 * kPage;
constexpr uint64_t kOffC = 18 * kPage;
constexpr uint64_t kOffD = 19 * kPage;

void fail(const char* stage, long rc = 0)
{
    if (rc != 0)
        uprintf("UBDEV_RW_FAIL %s rc=%ld\n", stage, rc);
    else
        uprintf("UBDEV_RW_FAIL %s\n", stage);
    user_exit(5);
}

bool eq_page(const unsigned char* a, const unsigned char* b)
{
    for (uint64_t i = 0; i < kPage; ++i)
        if (a[i] != b[i]) return false;
    return true;
}

void make_pat(unsigned char* dst, const unsigned char* base, unsigned char salt)
{
    for (uint64_t i = 0; i < kPage; ++i)
        dst[i] = static_cast<unsigned char>(base[i] ^ salt ^ (unsigned char)(i * 7u));
}

} // namespace

int main(int, char**)
{
    char dev[128];
    const int cr = bdev_test_cfg::load_device("bdev.test.device", dev, sizeof(dev));
    if (cr != 0) fail("cfg_bdev_test_device", cr);

    const long fd = user_openat(AT_FDCWD, dev, O_RDWR, 0);
    if (fd < 0) fail("open_rw", fd);

    sparrow_stat st{};
    if (user_fstat(static_cast<int>(fd), &st) != 0) fail("fstat");
    if (!SPARROW_S_ISBLK(st.st_mode)) fail("not_blk", static_cast<long>(st.st_mode));
    if (st.st_size < static_cast<long>(64 * kPage)) fail("size_too_small", st.st_size);
    const uint64_t dev_size = static_cast<uint64_t>(st.st_size);

    int lbs = 0;
    if (user_ioctl(static_cast<int>(fd), BLKSSZGET, reinterpret_cast<unsigned long>(&lbs)) != 0)
        fail("ioctl_sszget");
    if (lbs != 512 && lbs != 1024 && lbs != 2048 && lbs != 4096)
        fail("bad_lbs", lbs);
    if (lbs != static_cast<int>(st.st_blksize)) fail("lbs_vs_fstat", lbs);
    uint64_t cap = 0;
    if (user_ioctl(static_cast<int>(fd), BLKGETSIZE64, reinterpret_cast<unsigned long>(&cap)) != 0)
        fail("ioctl_getsize64");
    if (cap != dev_size) fail("cap_vs_fstat", static_cast<long>(cap));
    uprintf("UBDEV_RW_NODE dev=%s size=%llu lbs=%d\n", dev,
            static_cast<unsigned long long>(dev_size), lbs);

    /* A. 拒绝面：O_TRUNC / ftruncate / fallocate */
    const long ot = user_openat(AT_FDCWD, dev, O_RDWR | O_TRUNC, 0);
    if (ot != -EINVAL_V) fail("open_o_trunc_not_einval", ot);
    if (user_ftruncate(static_cast<int>(fd), 0) != -EINVAL_V)
        fail("ftruncate_not_einval");
    if (user_fallocate(static_cast<int>(fd), 0, 0, kPage) != -ENODEV_V)
        fail("fallocate_not_enodev");

    unsigned char orig[kPage], pat[kPage], buf[kPage];

    /* B. mmap MAP_SHARED RW → write → msync → pread / second map / reopen */
    if (user_pread(static_cast<int>(fd), orig, kPage,
                   static_cast<long>(kOffA)) != static_cast<long>(kPage))
        fail("pread_orig_A");
    const long w = user_mmap(nullptr, kPage, USER_PROT_READ | USER_PROT_WRITE,
                             USER_MAP_SHARED | USER_MAP_NORESERVE, static_cast<int>(fd),
                             kOffA);
    if (w < 0) fail("mmap_shared_rw_A", w);
    unsigned char* p = reinterpret_cast<unsigned char*>(static_cast<uintptr_t>(w));
    make_pat(pat, orig, 0x5a);
    for (uint64_t i = 0; i < kPage; ++i) p[i] = pat[i];
    if (user_pread(static_cast<int>(fd), buf, kPage,
                   static_cast<long>(kOffA)) != static_cast<long>(kPage) ||
        !eq_page(buf, pat))
        fail("pread_cache_A");
    if (user_msync(p, kPage, MS_SYNC) != 0) fail("msync_A");

    const long w2 = user_mmap(nullptr, kPage, USER_PROT_READ,
                              USER_MAP_SHARED | USER_MAP_NORESERVE, static_cast<int>(fd),
                              kOffA);
    if (w2 < 0) fail("mmap_shared_ro_A", w2);
    if (!eq_page(reinterpret_cast<const unsigned char*>(static_cast<uintptr_t>(w2)), pat))
        fail("second_map_A");
    if (user_munmap(reinterpret_cast<void*>(static_cast<uintptr_t>(w2)), kPage) != 0)
        fail("munmap_w2_A");

    const long fd2 = user_openat(AT_FDCWD, dev, O_RDONLY, 0);
    if (fd2 < 0) fail("reopen_A", fd2);
    if (user_pread(static_cast<int>(fd2), buf, kPage,
                   static_cast<long>(kOffA)) != static_cast<long>(kPage) ||
        !eq_page(buf, pat))
        fail("reopen_read_A");
    if (user_close(static_cast<int>(fd2)) != 0) fail("close_fd2_A");
    uprintf("UBDEV_RW_OK_A mmap_msync_readback\n");

    /* C. pwrite + fsync → MS_INVALIDATE 驱逐缓存后从盘重读 */
    make_pat(pat, orig, 0xa5);
    if (user_pwrite(static_cast<int>(fd), pat, kPage,
                    static_cast<long>(kOffB)) != static_cast<long>(kPage))
        fail("pwrite_B");
    if (user_pread(static_cast<int>(fd), buf, kPage,
                   static_cast<long>(kOffB)) != static_cast<long>(kPage) ||
        !eq_page(buf, pat))
        fail("pread_B");
    if (user_fsync(static_cast<int>(fd)) != 0) fail("fsync_B");
    const long mb = user_mmap(nullptr, kPage, USER_PROT_READ,
                              USER_MAP_SHARED | USER_MAP_NORESERVE, static_cast<int>(fd),
                              kOffB);
    if (mb < 0) fail("mmap_B", mb);
    if (user_msync(reinterpret_cast<void*>(static_cast<uintptr_t>(mb)), kPage,
                   MS_SYNC | MS_INVALIDATE) != 0)
        fail("msync_invalidate_B");
    if (user_munmap(reinterpret_cast<void*>(static_cast<uintptr_t>(mb)), kPage) != 0)
        fail("munmap_B");
    if (user_pread(static_cast<int>(fd), buf, kPage,
                   static_cast<long>(kOffB)) != static_cast<long>(kPage) ||
        !eq_page(buf, pat))
        fail("pread_after_invalidate_B");
    uprintf("UBDEV_RW_OK_B write_fsync_evict_reload\n");

    /* D. PTE D 扫描专项（清 D + TLB 失效后第二次直接写必须被下次 msync 抓到） */
    const long wc = user_mmap(nullptr, kPage, USER_PROT_READ | USER_PROT_WRITE,
                              USER_MAP_SHARED | USER_MAP_NORESERVE, static_cast<int>(fd),
                              kOffC);
    if (wc < 0) fail("mmap_C", wc);
    unsigned char* pc = reinterpret_cast<unsigned char*>(static_cast<uintptr_t>(wc));
    unsigned char val1[kPage], val2[kPage];
    for (uint64_t i = 0; i < kPage; ++i) {
        val1[i] = static_cast<unsigned char>(0x11u + (unsigned)(i & 0x0f));
        val2[i] = static_cast<unsigned char>(0x60u ^ (unsigned)(i & 0x1f));
    }
    /* 首次映射写（可能触发 page fault → note_writable_map 标脏） */
    for (uint64_t i = 0; i < kPage; ++i) pc[i] = val1[i];
    if (user_msync(pc, kPage, MS_SYNC) != 0) fail("msync_C1");
    /* 清 D + TLB 失效后，不 msync 直接写映射地址（不再经 syscall） */
    for (uint64_t i = 0; i < kPage; ++i) pc[i] = val2[i];
    if (user_pread(static_cast<int>(fd), buf, kPage,
                   static_cast<long>(kOffC)) != static_cast<long>(kPage) ||
        !eq_page(buf, val2))
        fail("pread_cache_C2");
    /* 若 TLB 未失效 / D 扫描缺失：chunk 保持 clean，写回不会发生；下面
     * MS_INVALIDATE 驱逐后 pread 会读到旧 val1 → fail。 */
    if (user_msync(pc, kPage, MS_SYNC) != 0) fail("msync_C2");
    if (user_msync(pc, kPage, MS_SYNC | MS_INVALIDATE) != 0) fail("msync_C2_inv");
    if (user_munmap(pc, kPage) != 0) fail("munmap_C");
    if (user_pread(static_cast<int>(fd), buf, kPage,
                   static_cast<long>(kOffC)) != static_cast<long>(kPage) ||
        !eq_page(buf, val2))
        fail("disk_C2_mismatch");
    uprintf("UBDEV_RW_OK_C pte_d_scan_second_write_caught\n");

    /* E. mprotect 只读→可写后的映射写（note_writable_map/range 标脏路径） */
    const long wd = user_mmap(nullptr, kPage, USER_PROT_READ,
                              USER_MAP_SHARED | USER_MAP_NORESERVE, static_cast<int>(fd),
                              kOffD);
    if (wd < 0) fail("mmap_D", wd);
    unsigned char* pd = reinterpret_cast<unsigned char*>(static_cast<uintptr_t>(wd));
    volatile unsigned char seed = pd[0];
    (void)seed;
    if (user_mprotect(pd, kPage, USER_PROT_READ | USER_PROT_WRITE) != 0)
        fail("mprotect_D_rw");
    unsigned char val3[kPage];
    for (uint64_t i = 0; i < kPage; ++i)
        val3[i] = static_cast<unsigned char>(0xccu ^ (unsigned)(i * 3u));
    for (uint64_t i = 0; i < kPage; ++i) pd[i] = val3[i];
    if (user_msync(pd, kPage, MS_SYNC) != 0) fail("msync_D");
    if (user_msync(pd, kPage, MS_SYNC | MS_INVALIDATE) != 0) fail("msync_D_inv");
    if (user_munmap(pd, kPage) != 0) fail("munmap_D");
    if (user_pread(static_cast<int>(fd), buf, kPage,
                   static_cast<long>(kOffD)) != static_cast<long>(kPage) ||
        !eq_page(buf, val3))
        fail("disk_D_mismatch");
    uprintf("UBDEV_RW_OK_D mprotect_writable_dirty\n");

    if (user_munmap(p, kPage) != 0) fail("munmap_w_A");
    if (user_close(static_cast<int>(fd)) != 0) fail("close_fd");

    uprintf("UBDEV_RW_SMOKE_OK\n");
    user_exit(0);
}
