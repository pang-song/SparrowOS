/**
 * ravenfs_trimmed_selftest.cpp — 裁剪版 RavenFS W1 的宿主自测
 *
 * 干什么：
 *   · fake blk::device（镜像文件 + pread/pwrite，LBS/对齐恒 4K）；
 *   · 宿主版 rfs::platform_dma_alloc/free/log（aligned_alloc，VA 当 PA）；
 *   · 跑两遍：① 公共 API 路径 ravenfs_entity_t 构造（= 挂载）—— 验契约面；
 *               ② 直接 rfs::mount 一遍 —— 打印几何（entity 不暴露内部态）。
 *
 * 编译（宿主）：
 *   g++ -std=c++23 -DUSER_MODE -g -O0 -I src/include -I /tmp/opencode/rfs-public \
 *       src/tests/ravenfs_trimmed_selftest.cpp \
 *       src/init/ravenfs/rfs_io.cpp src/init/ravenfs/rfs_mount.cpp \
 *       src/init/ravenfs/entity.cpp -o /tmp/opencode/rfs_selftest
 *
 * 期望：geom 断言全部从 SB 自洽推导（不写死卷尺寸），64MiB 与 32GiB 镜像都应
 *   res=0 geom=PASS；打印的 bitmap_mem.pages/bytes 用来确认位图走的是平台 DMA
 *   分配而不是 init 的 2MB 堆（32GiB 卷 = 256 页 / 1MiB）。
 */
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <fcntl.h>
#include <unistd.h>

#include "init/core_hardwares/block_device.h"
#include "init/trimmed_ravenfs_driver.hpp"
#include "init/ravenfs/rfs_internal.h"

namespace {

constexpr uint64_t host_lbs = 4096;

/* ── fake 块设备：镜像文件当裸盘 ── */
class fake_device : public blk::device {
public:
    explicit fake_device(const char* path)
    {
        /* 优先读写打开；只读镜像（例如真机 dump）退回 O_RDONLY。
         * W1 挂载路径只读，任何情况下都不会产生写命令。 */
        fd_ = ::open(path, O_RDWR);
        if (fd_ < 0) fd_ = ::open(path, O_RDONLY);
        if (fd_ < 0) return;
        const off_t end = ::lseek(fd_, 0, SEEK_END);
        if (end < 0) {
            ::close(fd_);
            fd_ = -1;
            return;
        }
        bytes_ = (uint64_t)end;
    }

    ~fake_device() override
    {
        if (fd_ >= 0) ::close(fd_);
    }

    bool valid() const { return fd_ >= 0; }

    const char* name() const override { return "rfs-selftest-img"; }
    uint32_t logical_block_size() const override { return (uint32_t)host_lbs; }
    uint64_t block_count() const override { return bytes_ / host_lbs; }
    uint32_t dma_alignment() const override { return (uint32_t)host_lbs; }
    uint64_t max_transfer_bytes() const override { return 1ull << 20; }
    bool flush_supported() const override { return true; }
    bool discard_supported() const override { return false; }

    blk::result read(uint64_t lba, uint64_t count, uint64_t pa) override
    {
        if (count == 0) return blk::result{};
        if (lba > block_count() || count > block_count() - lba) {
            return blk::result(blk::status::out_of_range);
        }
        const size_t bytes = (size_t)(count * host_lbs);
        const ssize_t got = ::pread(fd_, reinterpret_cast<void*>((uintptr_t)pa), bytes,
                                    (off_t)(lba * host_lbs));
        if (got != (ssize_t)bytes) return blk::result(blk::status::io_error);
        return blk::result{};
    }

    blk::result write(uint64_t lba, uint64_t count, uint64_t pa) override
    {
        if (count == 0) return blk::result{};
        if (lba > block_count() || count > block_count() - lba) {
            return blk::result(blk::status::out_of_range);
        }
        const size_t bytes = (size_t)(count * host_lbs);
        const ssize_t put = ::pwrite(fd_, reinterpret_cast<const void*>((uintptr_t)pa), bytes,
                                     (off_t)(lba * host_lbs));
        if (put != (ssize_t)bytes) return blk::result(blk::status::io_error);
        return blk::result{};
    }

    blk::result flush() override { return blk::result{}; }
    blk::result discard(uint64_t, uint64_t) override
    {
        return blk::result(blk::status::unsupported);
    }
    blk::result write_zeroes(uint64_t, uint64_t) override
    {
        return blk::result(blk::status::unsupported);
    }

private:
    int      fd_    = -1;
    uint64_t bytes_ = 0;
};

} // namespace

/* ── 宿主平台钩子：VA 当 PA（单地址空间，设备就是 pread/pwrite）── */
namespace rfs {

bool platform_dma_alloc(uint64_t bytes, uint32_t align, dma_mem* out)
{
    if (out == nullptr) return false;
    *out = dma_mem{};
    if (bytes == 0) return false;

    uint64_t a = (align != 0) ? align : 4096;
    if (a < 4096) a = 4096;
    const uint64_t rounded = (bytes + a - 1) / a * a;

    void* p = std::aligned_alloc((size_t)a, (size_t)rounded);
    if (p == nullptr) return false;
    memset(p, 0, (size_t)rounded);

    out->va    = p;
    out->pa    = (uint64_t)(uintptr_t)p;
    out->bytes = rounded;
    return true;
}

void platform_dma_free(dma_mem m)
{
    if (!m.valid()) return;
    std::free(m.va);
}

void platform_log(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("[rfs] ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

} // namespace rfs

int main(int argc, char** argv)
{
    if (argc < 2) {
        fprintf(stderr, "用法: %s <ravenfs 镜像>\n", argv[0]);
        return 2;
    }

    fake_device dev(argv[1]);
    if (!dev.valid()) {
        fprintf(stderr, "打开镜像失败: %s\n", argv[1]);
        return 2;
    }

    printf("== 镜像 %s: lbs=%u blocks=%lu (%lu MiB) ==\n", argv[1],
           (unsigned)dev.logical_block_size(),
           (unsigned long)dev.block_count(),
           (unsigned long)(dev.block_count() * host_lbs / (1024 * 1024)));

    /* ① 公共 API 路径：构造 = 挂载 */
    int res = -1;
    ravenfs_entity_t fs(&dev, &res);
    printf("res=%d%s\n", res, (res == RC_OK) ? " (RC_OK)" : " (失败)");

    /* ② 直接 mount 一份，把几何打出来（entity 不暴露内部态） */
    rfs::mount m;
    int mres = -1;
    if (!m.boot(&dev, &mres)) {
        printf("mount 失败: res=%d\n", mres);
        return 1;
    }
    printf("geom.total_blocks=%lu\n", (unsigned long)m.g.total_blocks);
    printf("geom.bitmap_start=%lu\n", (unsigned long)m.g.bitmap_start);
    printf("geom.bitmap_blocks=%lu\n", (unsigned long)m.g.bitmap_blocks);
    printf("geom.inode_plane_base=%lu\n", (unsigned long)m.g.inode_plane_base);
    printf("geom.inode_pieces=%lu\n", (unsigned long)m.g.inode_pieces);
    printf("geom.root_dentry=%lu\n", (unsigned long)m.g.root_dentry_blk);
    printf("geom.inode_count=%lu\n", (unsigned long)m.inode_count());
    printf("bitmap_mem.pages=%lu bytes=%lu (bitmap_bytes=%lu)\n",
           (unsigned long)(m.bitmap_mem.bytes >> 12),
           (unsigned long)m.bitmap_mem.bytes,
           (unsigned long)m.bitmap_bytes);
    printf("sb.world_base_lba=%lu sb.total_blocks=%lu sb.version=%u\n",
           (unsigned long)m.sb.world_base_lba,
           (unsigned long)m.sb.total_blocks,
           (unsigned)m.sb.version);

    /* root inode 细节（顺带验 inode_read 的 direct 定位） */
    raven_Inode_t root{};
    if (!rfs::inode_read(m, RFS_ROOT_INODE_IDX, &root)) {
        printf("root inode 读取失败\n");
        return 1;
    }
    printf("root.type=%u root.link_count=%u root.size=%lu root.data_root=%lu\n",
           (unsigned)RFS_INO1_GET_TYPE(root.word1),
           (unsigned)root.link_count,
           (unsigned long)root.size,
           (unsigned long)root.data_root);

    /* 几何断言一律从 SB 自洽推导：64MiB / 32GiB 都应 PASS（不写死卷尺寸） */
    const uint64_t exp_bitmap_blocks = (m.sb.total_blocks + 32767) / 32768;
    const uint64_t exp_bitmap_start  = m.sb.total_blocks - exp_bitmap_blocks;
    const uint64_t exp_inode_pieces  = RFS_IDP_PIECE_COUNT(m.sb.inode_data_plane_pieces_count);

    const bool geom_ok = (res == RC_OK) &&
                         (m.g.total_blocks == m.sb.total_blocks) &&
                         (m.g.bitmap_blocks == exp_bitmap_blocks) &&
                         (m.g.bitmap_start == exp_bitmap_start) &&
                         (m.g.inode_pieces == exp_inode_pieces) &&
                         (m.g.root_dentry_blk == root.data_root) &&
                         (m.bitmap_bytes == exp_bitmap_blocks * rfs::fs_block_bytes);

    m.shutdown();

    printf("== 结果: res=%d geom=%s ==\n", res, geom_ok ? "PASS" : "FAIL");
    return (res == RC_OK && geom_ok) ? 0 : 1;
}
