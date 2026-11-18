/**
 * rfs_nameplane.cpp — 目录名字数据面只读映射（W7.6）
 *
 * 逐项对照（只读参考，不复制类）：
 *   ravenfs/juvenile_god/name_data_plane.cpp
 *     · name_data_resolve（:55-90）：direct / tree 两态 → (物理块, 块内偏移)
 *     · name_data_read   （:227-250）：≤512B，跨至多 2 个 4K 块
 *     · name_data_map_append / grow：本层不实现（trimmed 只写内联名）
 *   盘结构真值：<ravenfs/disk_struct_v2.0.h>（raven_dir_Inode_t / RFS_ND_*）
 *              + <ravenfs/magics.h>（NAMEDATA_EXTENT_MAGIC1..4）
 *
 * 与 god 的显式差异：
 *   1. **只读**：不实现分配/写尾部/fr 树（理由见头文件）；
 *   2. **挂载期校验更严**：god 在 resolve 时按需校验，本层在 init 就把
 *      「稠密无洞 / 8K 对齐 / Σlength == pieces×2 / 物理不越数据区 / 两两不
 *      重叠」一次验完，任何不符 = RC_ERR_STATE（不猜、不静默修盘）。
 */
#include "init/ravenfs/rfs_internal.h"
#include "init/ravenfs/rfs_nameplane.h"
#include "init/ravenfs/rfs_extent.h"
#include "ravenfs/magics.h"

namespace rfs {

void name_plane::shutdown()
{
    rfs_heap_free(heap_, ext_);
    ext_     = nullptr;
    n_       = 0;
    cap_     = 0;
    pieces_  = 0;
    disk_direct_ = true;
}

bool name_plane::push(uint64_t lblk, uint64_t phys, uint64_t length)
{
    if (n_ == cap_) {
        const uint32_t nc = (cap_ == 0) ? 8 : (cap_ * 2);
        nd_extent* nv = static_cast<nd_extent*>(
            rfs_heap_alloc(heap_, (uint64_t)nc * sizeof(nd_extent)));
        if (nv == nullptr) return false;
        for (uint32_t i = 0; i < n_; ++i) nv[i] = ext_[i];
        rfs_heap_free(heap_, ext_);
        ext_ = nv;
        cap_ = nc;
    }
    ext_[n_].lblk   = lblk;
    ext_[n_].phys   = phys;
    ext_[n_].length = length;
    ++n_;
    return true;
}

int name_plane::init(mount& m)
{
    shutdown();

    heap_ = m.heap();

    raven_Inode_t raw{};
    if (!inode_read(m, RFS_ROOT_INODE_IDX, &raw)) return RC_ERR_IO;
    if (RFS_INO1_GET_TYPE(raw.word1) != INODE_TYPE_DIR) return RC_ERR_STATE;

    /* DIR 专用结构：前 80B 与 raven_Inode_t 同构，[80:112) 是名字数据面控制字。
     * 两者都是 256B（盘头 static_assert），按 god 同款 reinterpret 读取。 */
    const auto* d = reinterpret_cast<const raven_dir_Inode_t*>(&raw);

    const uint64_t ctl    = d->name_data_ctl;
    const uint64_t ptr    = RFS_ND_CTL_PTR(ctl);
    const uint64_t pieces = RFS_ND_PIECE_COUNT(d->name_data_piece_count);

    if (ptr == RFS_ND_CTL_PTR_INVALID) {
        /* 空态：整字全 1。片数必须同为 0，否则盘面自相矛盾。 */
        if (pieces != 0) return RC_ERR_STATE;
        return RC_OK;
    }
    if (pieces == 0 || pieces > (1ULL << 20)) return RC_ERR_STATE;   /* ≤8GiB 名字空间 */

    disk_direct_ = RFS_ND_CTL_IS_DIRECT(ctl) != 0;

    auto phys_ok = [&m](uint64_t phys, uint64_t len) -> bool {
        if (phys == 0 || (phys & 1ULL) != 0) return false;          /* 8K 片基必偶 */
        if (len == 0 || (len & 1ULL) != 0) return false;            /* 整片 = 2 块 */
        if (phys > m.g.bitmap_start || len > m.g.bitmap_start - phys) return false;
        return true;
    };

    if (disk_direct_) {
        if (!phys_ok(ptr, pieces * 2ULL)) return RC_ERR_STATE;
        if (!push(0, ptr, pieces * 2ULL)) return RC_ERR_STATE;
    } else {
        if ((ptr & 1ULL) != 0 || !phys_ok(ptr, extent_node_blocks)) return RC_ERR_STATE;

        extent_scan sc;
        int rc = sc.begin(m, ptr, 0, bptree_kind::name_data);
        if (rc != RC_OK) return rc;

        uint64_t expect = 0;
        for (;;) {
            extent_t e{};
            rc = sc.next(m, &e);
            if (rc < 0) return -rc;
            if (rc == 0) break;

            const uint64_t phys = RFS_PTR_ADDR(e.block_base);
            if (e.length == 0 || (e.length & 1ULL) != 0) return RC_ERR_STATE;
            if ((e.fblkbase & 1ULL) != 0) return RC_ERR_STATE;
            if (e.fblkbase != expect) return RC_ERR_STATE;          /* 洞 / 乱序 / 重叠 */
            if (e.fblkbase > ~0ULL - e.length) return RC_ERR_STATE;
            if (!phys_ok(phys, e.length)) return RC_ERR_STATE;
            if (n_ >= 4096) return RC_ERR_STATE;                    /* 规模防御（O(n²) 重叠校验） */
            if (!push(e.fblkbase, phys, e.length)) return RC_ERR_STATE;
            expect += e.length;
        }
        if (expect != pieces * 2ULL) return RC_ERR_STATE;           /* Σlength == pieces×2 */

        for (uint32_t i = 0; i < n_; ++i) {
            for (uint32_t j = i + 1; j < n_; ++j) {
                const uint64_t a0 = ext_[i].phys, a1 = a0 + ext_[i].length;
                const uint64_t b0 = ext_[j].phys, b1 = b0 + ext_[j].length;
                if (a0 < b1 && b0 < a1) return RC_ERR_STATE;
            }
        }
    }

    pieces_ = pieces;
    return RC_OK;
}

bool name_plane::contains(uint64_t off, uint64_t len) const
{
    if (n_ == 0) return false;
    const uint64_t cap = bytes();
    if (off > cap || len > cap - off) return false;
    return true;
}

bool name_plane::phys_of(uint64_t lblock, uint64_t* phys) const
{
    if (phys == nullptr || n_ == 0) return false;
    uint32_t lo = 0, hi = n_;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (ext_[mid].lblk + ext_[mid].length <= lblock) lo = mid + 1;
        else                                             hi = mid;
    }
    if (lo >= n_) return false;
    const nd_extent& e = ext_[lo];
    if (lblock < e.lblk || lblock >= e.lblk + e.length) return false;
    *phys = e.phys + (lblock - e.lblk);
    return true;
}

bool name_plane::read(mount& m, uint64_t off, uint32_t len, void* out) const
{
    if (len == 0) return true;
    if (out == nullptr) return false;
    if (!contains(off, len)) return false;

    auto* p = static_cast<uint8_t*>(out);
    while (len != 0) {
        const uint64_t lblock = off >> 12;
        const uint32_t boff   = static_cast<uint32_t>(off & 0xFFFu);
        uint32_t chunk = 4096u - boff;
        if (chunk > len) chunk = len;

        uint64_t phys = 0;
        if (!phys_of(lblock, &phys)) return false;
        uint8_t* blk = nullptr;             /* io 的 4K DMA 暂存页，用完即弃 */
        if (!m.io_.read_block_dma(phys, &blk)) return false;

        __builtin_memcpy(p, blk + boff, chunk);
        p   += chunk;
        off += chunk;
        len -= chunk;
    }
    return true;
}

} // namespace rfs
