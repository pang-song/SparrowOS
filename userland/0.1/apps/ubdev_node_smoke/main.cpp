/* userland/0.1/apps/ubdev_node_smoke/main.cpp — 0.2.2.5 S4 /dev 块设备节点冒烟
 *
 * 由 kthread_ymir 的 bdev_create_dev_nodes() 静态生成 /dev/nvmexny[pz]。
 * 本程序不写死盘序号/大小：枚举 /dev 目录找 nvme* 节点，核对：
 *   · 节点 stat S_IFBLK / st_rdev / st_size / st_blksize；
 *   · open + fstat 字段一致；ioctl BLKSSZGET（512..4096 且 4096%lbs==0）、
 *     BLKGETSIZE64 == st_size；未知 ioctl(BLKGETSIZE=0x1260) -> -ENOTTY；
 *   · pread 整页；可选分区节点存在时同样 fstat/ioctl/只读页；
 *   · 写回安全测试：选最后一个完整 4K 页，保存原 4K → 写图案 → 缓存读回 →
 *     fsync → close/reopen 读回 → 写回原 4K + fsync 恢复（QEMU run-script
 *     使用 efi 盘隔离副本；仍恢复原字节，不破坏测试盘关键数据）。
 * 全过打印 UBDEV_NODE_SMOKE_OK 并 exit(0)；失败打印 UBDEV_NODE_FAIL <stage>
 * 并 exit(5)。
 */

#include "user_runtime.h"
#include "user_printf.h"

namespace {

constexpr uint64_t kPage = 4096;
constexpr uint32_t kBlkGetSize = 0x1260u;

[[noreturn]] void fail(const char* stage)
{
    uprintf("UBDEV_NODE_FAIL %s\n", stage);
    user_exit(5);
}

bool starts_with(const char* s, const char* p)
{
    while (*p) {
        if (*s++ != *p++) return false;
    }
    return true;
}

bool contains_p(const char* s)
{
    while (*s) {
        if (*s++ == 'p') return true;
    }
    return false;
}

bool is_nvme(const char* s)
{
    return starts_with(s, "nvme");
}

struct found_node {
    char name[96];
    bool present;
    bool partition;
};

found_node g_whole{};
found_node g_part{};

void scan_dev()
{
    g_whole.present = false;
    g_part.present = false;
    const long dfd = user_openat(AT_FDCWD, "/dev", O_RDONLY | O_DIRECTORY, 0);
    if (dfd < 3) fail("open_dev_dir");

    char buf[1024];
    constexpr unsigned long kHdr =
        __builtin_offsetof(sparrow_linux_dirent64, d_name);
    for (;;) {
        const long n = user_getdents64((int)dfd, buf, sizeof(buf));
        if (n < 0) fail("getdents_dev");
        if (n == 0) break;
        unsigned long off = 0;
        while (off + kHdr <= (unsigned long)n) {
            const sparrow_linux_dirent64* de =
                reinterpret_cast<const sparrow_linux_dirent64*>(buf + off);
            const unsigned long reclen = de->d_reclen;
            if (reclen < kHdr || off + reclen > (unsigned long)n)
                fail("dirent_layout");
            const char* nm = buf + off + kHdr;
            if (is_nvme(nm)) {
                if (contains_p(nm) && !g_part.present) {
                    unsigned long i = 0;
                    while (nm[i] && i + 1 < sizeof(g_part.name)) {
                        g_part.name[i] = nm[i];
                        ++i;
                    }
                    g_part.name[i] = '\0';
                    g_part.present = true;
                    g_part.partition = true;
                } else if (!contains_p(nm) && !g_whole.present) {
                    unsigned long i = 0;
                    while (nm[i] && i + 1 < sizeof(g_whole.name)) {
                        g_whole.name[i] = nm[i];
                        ++i;
                    }
                    g_whole.name[i] = '\0';
                    g_whole.present = true;
                    g_whole.partition = false;
                }
            }
            off += reclen;
        }
        if (off != (unsigned long)n) fail("dirent_layout_end");
    }
    if (user_close((int)dfd) != 0) fail("close_dev_dir");
    if (!g_whole.present && !g_part.present) fail("no_nvme_node");
    if (!g_whole.present) {
        g_whole = g_part;
        g_part.present = false;
    }
}

void check_block_node(const found_node& node, bool do_write)
{
    char path[128];
    usnprintf(path, sizeof(path), "/dev/%s", node.name);

    sparrow_stat st{};
    if (user_newfstatat(AT_FDCWD, path, &st, 0) != 0)
        fail("stat_node");
    if (!SPARROW_S_ISBLK(st.st_mode)) fail("stat_not_blk");

    const long fd = user_openat(AT_FDCWD, path, O_RDWR, 0);
    if (fd < 3) fail("open_node");

    // 节点 inode 只看 type/rdev；打开的 file 指向共享 bdev inode，fstat 才有
    // size = 设备容量字节数 / blksize = LBS（draft §2.1）。
    sparrow_stat fst{};
    if (user_fstat((int)fd, &fst) != 0) fail("fstat_fd");
    if (!SPARROW_S_ISBLK(fst.st_mode)) fail("fstat_not_blk");
    if (fst.st_rdev != st.st_rdev) fail("fstat_rdev");
    if (fst.st_size <= 0 || fst.st_size < (long)kPage)
        fail("fstat_bad_size");
    if (fst.st_blksize != 512 && fst.st_blksize != 1024 &&
        fst.st_blksize != 2048 && fst.st_blksize != 4096)
        fail("fstat_bad_blksize");

    int lbs = 0;
    if (user_ioctl((int)fd, BLKSSZGET, (unsigned long)&lbs) != 0)
        fail("ioctl_sszget");
    if (lbs <= 0 || lbs > 4096 || (4096 % lbs) != 0)
        fail("ioctl_bad_lbs");
    if (lbs != (int)fst.st_blksize) fail("ioctl_lbs_mismatch");

    uint64_t cap = 0;
    if (user_ioctl((int)fd, BLKGETSIZE64, (unsigned long)&cap) != 0)
        fail("ioctl_getsize64");
    if (cap != (uint64_t)fst.st_size) fail("ioctl_cap_mismatch");
    const sparrow_stat st2 = fst;

    if (user_ioctl((int)fd, kBlkGetSize, (unsigned long)&cap) != -ENOTTY_V)
        fail("ioctl_unknown_not_enotty");

    unsigned char page[kPage];
    const long pr = user_pread((int)fd, page, kPage, 0);
    if (pr != (long)kPage) fail("pread_page0");

    uprintf("UBDEV_NODE_NODE name=%s part=%d size=%llu lbs=%d rdev=%llu\n",
            node.name, node.partition ? 1 : 0,
            (unsigned long long)st2.st_size, lbs,
            (unsigned long long)st2.st_rdev);

    if (do_write) {
        uint64_t off = ((uint64_t)st2.st_size - kPage) & ~(kPage - 1);
        unsigned char orig[kPage];
        if (user_pread((int)fd, orig, kPage, (long)off) != (long)kPage)
            fail("pread_save");
        unsigned char pat[kPage];
        for (uint64_t i = 0; i < kPage; ++i)
            pat[i] = (unsigned char)(orig[i] ^ 0xa5u ^ (unsigned char)i);
        if (user_pwrite((int)fd, pat, kPage, (long)off) != (long)kPage)
            fail("pwrite_pattern");
        unsigned char rb[kPage];
        if (user_pread((int)fd, rb, kPage, (long)off) != (long)kPage)
            fail("pread_cache_back");
        for (uint64_t i = 0; i < kPage; ++i)
            if (rb[i] != pat[i]) fail("cache_back_mismatch");
        if (user_fsync((int)fd) != 0) fail("fsync_pattern");
        if (user_close((int)fd) != 0) fail("close_after_write");

        const long fd2 = user_openat(AT_FDCWD, path, O_RDWR, 0);
        if (fd2 < 3) fail("reopen_node");
        if (user_pread((int)fd2, rb, kPage, (long)off) != (long)kPage)
            fail("pread_after_reopen");
        for (uint64_t i = 0; i < kPage; ++i)
            if (rb[i] != pat[i]) fail("reopen_mismatch");
        if (user_pwrite((int)fd2, orig, kPage, (long)off) != (long)kPage)
            fail("pwrite_restore");
        if (user_fsync((int)fd2) != 0) fail("fsync_restore");
        if (user_pread((int)fd2, rb, kPage, (long)off) != (long)kPage)
            fail("pread_restore_check");
        for (uint64_t i = 0; i < kPage; ++i)
            if (rb[i] != orig[i]) fail("restore_mismatch");
        if (user_close((int)fd2) != 0) fail("close_after_restore");
    } else {
        if (user_close((int)fd) != 0) fail("close_node");
    }
}

} // namespace

int main(int, char**)
{
    scan_dev();
    uprintf("UBDEV_NODE_SCAN whole=%s part=%s\n",
            g_whole.present ? g_whole.name : "-",
            g_part.present ? g_part.name : "-");
    check_block_node(g_whole, /*do_write=*/true);
    if (g_part.present) check_block_node(g_part, /*do_write=*/false);
    uprintf("UBDEV_NODE_SMOKE_OK\n");
    user_exit(0);
}
