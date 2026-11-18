/**
 * rfs_io.cpp — 裁剪版 RavenFS 的同步块 I/O（无缓存 / 无重试）
 *
 * 数据地址契约（见 rfs_internal.h）：blk::device 只认物理地址，所以本层
 * 永远只把**一块 DMA scratch 的 PA**交给设备；调用方给的是普通 CPU
 * VA，读到的数据从 scratch 的 VA 再 memcpy 出去，写则反向先 memcpy 进来。
 * 这样调用方的缓冲区不需要物理连续、不需要设备对齐。
 *
 * scratch 目标 1 MiB（rfs_internal.h），拿不到物理连续大块时按 512K/256K/64K
 * 阶梯回退；启动日志打印实际值。scratch 越大，单条 NVMe 命令越大，小命令
 * 延迟摊得越薄（真盘实测：64K 单条 ~0.4ms，1 MiB 单条 ~0.37ms ≈ 2.9GB/s）。
 *
 * 分片规则：count 以**设备逻辑块**为单位，单片上限 = scratch 字节 / lbs；
 * 长度正好是 scratch 的整数块倍数，天然满足设备“长度按 dma_alignment 整倍”
 * 的硬契约。不做地址合法性校验（与 blk::device 同约定：越界由设备报错）。
 */
#include "init/ravenfs/rfs_internal.h"

namespace rfs {

io::~io()
{
    shutdown();
}

bool io::init(mount& m, blk::device* dev, uint32_t lbs)
{
    if (dev == nullptr) return false;

    /* 幂等：重复 init 先放掉上一份 scratch，避免泄漏（用**旧的** env 归还）。 */
    shutdown();

    dev_ = dev;
    lbs_ = (lbs != 0) ? lbs : 4096;
    world_base_lba_ = 1;   /* 挂载读 SB 后由 set_world_base_lba 覆盖 */
    env_ = m.env;          /* 三块缓冲的归属世界（nullptr = 旧平台自由函数） */

    uint32_t align = dev->dma_alignment();
    if (align < 4096) align = 4096;

    /* 阶梯分配：1 MiB → 512K → 256K → 64K。free_ram_explore 要求物理连续，
     * 启动早期不一定拿得到 1 MiB；拿不到就退，绝不因此挂载失败。 */
    uint64_t want = scratch_bytes;
    while (!rfs_dma_alloc(env_, want, align, &scratch_)) {
        if (want <= scratch_min_bytes) {
            dev_ = nullptr;
            return false;
        }
        want >>= 1;
    }

    /* 暂存页 / inode 片：同样必须物理连续（DMA 可见），与卷同生命周期。
     * 一次挂载各分配一次，失败就整体回滚（调用方按 RC_ERR_IO 处理）。 */
    if (!rfs_dma_alloc(env_, fs_block_bytes, align, &page_)) {
        shutdown();
        return false;
    }
    if (!rfs_dma_alloc(env_, piece_bytes, align, &piece_)) {
        shutdown();
        return false;
    }

    rfs_log(env_, LOG_LEVEL_INFO,
            "rfs_io: dma scratch = %lu KiB (target %lu KiB)",
            (unsigned long)(want >> 10),
            (unsigned long)(scratch_bytes >> 10));
    return true;
}

void io::shutdown()
{
    if (page_.valid()) {
        rfs_dma_free(env_, page_);
    }
    if (piece_.valid()) {
        rfs_dma_free(env_, piece_);
    }
    if (scratch_.valid()) {
        rfs_dma_free(env_, scratch_);
    }
    page_ = dma_mem{};
    piece_ = dma_mem{};
    scratch_ = dma_mem{};
    dev_ = nullptr;
    env_ = nullptr;
}

bool io::read_sb(void* dst)
{
    if (lbs_ == 0) return false;
    const uint64_t count = fs_block_bytes / lbs_;
    if (count == 0) return false;      /* lbs > 4K：本裁剪版不支持 */
    return read_lba(0, count, dst);
}

bool io::read_lba(uint64_t lba, uint64_t count, void* dst)
{
    if (dev_ == nullptr || !scratch_.valid() || dst == nullptr) return false;
    if (lbs_ == 0) return false;
    if (count == 0) return true;       /* 空操作 */

    const uint64_t per_chunk = scratch_.bytes / lbs_;
    if (per_chunk == 0) return false;

    auto* out = static_cast<uint8_t*>(dst);
    uint64_t done = 0;
    while (done < count) {
        uint64_t chunk = count - done;
        if (chunk > per_chunk) chunk = per_chunk;

        if (!dev_->read(lba + done, chunk, scratch_.pa).ok()) {
            return false;
        }
        __builtin_memcpy(out + done * lbs_, scratch_.va, chunk * lbs_);
        done += chunk;
    }
    return true;
}

bool io::write_lba(uint64_t lba, uint64_t count, const void* src)
{
    if (dev_ == nullptr || !scratch_.valid() || src == nullptr) return false;
    if (lbs_ == 0) return false;
    if (count == 0) return true;

    const uint64_t per_chunk = scratch_.bytes / lbs_;
    if (per_chunk == 0) return false;

    const auto* in = static_cast<const uint8_t*>(src);
    uint64_t done = 0;
    while (done < count) {
        uint64_t chunk = count - done;
        if (chunk > per_chunk) chunk = per_chunk;

        __builtin_memcpy(scratch_.va, in + done * lbs_, chunk * lbs_);
        if (!dev_->write(lba + done, chunk, scratch_.pa).ok()) {
            return false;
        }
        done += chunk;
    }
    return true;
}

bool io::read_block(uint64_t blk, void* dst)
{
    const uint64_t per_block = fs_block_bytes / lbs_;
    if (per_block == 0) return false;
    return read_lba(world_base_lba_ + blk * per_block, per_block, dst);
}

bool io::write_block(uint64_t blk, const void* src)
{
    const uint64_t per_block = fs_block_bytes / lbs_;
    if (per_block == 0) return false;
    return write_lba(world_base_lba_ + blk * per_block, per_block, src);
}

bool io::read_piece(uint64_t blk, void* dst)
{
    if ((blk & 1ULL) != 0) return false;   /* 8K 片起点必须 2 块对齐 */
    const uint64_t per_block = fs_block_bytes / lbs_;
    if (per_block == 0) return false;
    return read_lba(world_base_lba_ + blk * per_block, 2 * per_block, dst);
}

bool io::write_piece(uint64_t blk, const void* src)
{
    if ((blk & 1ULL) != 0) return false;
    const uint64_t per_block = fs_block_bytes / lbs_;
    if (per_block == 0) return false;
    return write_lba(world_base_lba_ + blk * per_block, 2 * per_block, src);
}

bool io::read_blocks(uint64_t blk, uint64_t n, void* dst)
{
    if (dst == nullptr) return false;
    if (n == 0) return true;

    const uint64_t per_block = fs_block_bytes / lbs_;
    if (per_block == 0) return false;

    /* 一次最多搬 scratch 能装的块数；read_lba 内部还会再按它分片，两层同尺 */
    const uint64_t blocks_per_chunk = scratch_.bytes / fs_block_bytes;
    if (blocks_per_chunk == 0) return false;

    auto* out = static_cast<uint8_t*>(dst);
    uint64_t done = 0;
    while (done < n) {
        uint64_t chunk = n - done;
        if (chunk > blocks_per_chunk) chunk = blocks_per_chunk;

        const uint64_t lba = world_base_lba_ + (blk + done) * per_block;
        if (!read_lba(lba, chunk * per_block, out + done * fs_block_bytes)) {
            return false;
        }
        done += chunk;
    }
    return true;
}

bool io::write_blocks(uint64_t blk, uint64_t n, const void* src)
{
    if (src == nullptr) return false;
    if (n == 0) return true;

    const uint64_t per_block = fs_block_bytes / lbs_;
    if (per_block == 0) return false;

    const uint64_t blocks_per_chunk = scratch_.bytes / fs_block_bytes;
    if (blocks_per_chunk == 0) return false;

    const auto* in = static_cast<const uint8_t*>(src);
    uint64_t done = 0;
    while (done < n) {
        uint64_t chunk = n - done;
        if (chunk > blocks_per_chunk) chunk = blocks_per_chunk;

        const uint64_t lba = world_base_lba_ + (blk + done) * per_block;
        if (!write_lba(lba, chunk * per_block, in + done * fs_block_bytes)) {
            return false;
        }
        done += chunk;
    }
    return true;
}

bool io::flush()
{
    if (dev_ == nullptr) return false;
    return dev_->flush().ok();
}

/* ── DMA 直通暂存（page_ 4K / piece_ 8K）──────────────────────────
 * 这两条路径把 page_/piece_ 的**物理地址**直接交给设备：不经过 scratch_，
 * 也不做 CPU 侧 memcpy。调用方拿到的是 page_/piece_ 的 CPU 地址，用完即弃。
 * 单线程 + 每卷一份，调用方不得跨调用持有（见 io 类注释）。
 */
bool io::read_block_dma(uint64_t blk, uint8_t** out)
{
    if (out != nullptr) *out = nullptr;
    if (dev_ == nullptr || !page_.valid() || out == nullptr) return false;
    const uint64_t per_block = fs_block_bytes / lbs_;
    if (per_block == 0) return false;

    if (!dev_->read(world_base_lba_ + blk * per_block, per_block, page_.pa).ok()) {
        return false;
    }
    *out = static_cast<uint8_t*>(page_.va);
    return true;
}

bool io::read_piece_dma(uint64_t blk)
{
    if (dev_ == nullptr || !piece_.valid()) return false;
    if ((blk & 1ULL) != 0) return false;   /* 8K 片起点必须 2 块对齐 */
    const uint64_t per_block = fs_block_bytes / lbs_;
    if (per_block == 0) return false;
    return dev_->read(world_base_lba_ + blk * per_block, 2 * per_block,
                      piece_.pa).ok();
}

bool io::write_piece_dma(uint64_t blk)
{
    if (dev_ == nullptr || !piece_.valid()) return false;
    if ((blk & 1ULL) != 0) return false;
    const uint64_t per_block = fs_block_bytes / lbs_;
    if (per_block == 0) return false;
    return dev_->write(world_base_lba_ + blk * per_block, 2 * per_block,
                       piece_.pa).ok();
}

} // namespace rfs
