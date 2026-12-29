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
#include "abi/base_types.h"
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

bool name_plane::push(u64 lblk, u64 phys, u64 length)
{
    if (n_ == cap_) {
        const u32 nc = (cap_ == 0) ? 8 : (cap_ * 2);
        nd_extent* nv = static_cast<nd_extent*>(
            rfs_heap_alloc(heap_, (u64)nc * sizeof(nd_extent)));
        if (nv == nullptr) return false;
        for (u32 i = 0; i < n_; ++i) nv[i] = ext_[i];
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

    const u64 ctl    = d->name_data_ctl;
    const u64 ptr    = RFS_ND_CTL_PTR(ctl);
    const u64 pieces = RFS_ND_PIECE_COUNT(d->name_data_piece_count);

    if (ptr == RFS_ND_CTL_PTR_INVALID) {
        /* 空态：整字全 1。片数必须同为 0，否则盘面自相矛盾。 */
        if (pieces != 0) return RC_ERR_STATE;
        return RC_OK;
    }
    if (pieces == 0 || pieces > (1ULL << 20)) return RC_ERR_STATE;   /* ≤8GiB 名字空间 */

    disk_direct_ = RFS_ND_CTL_IS_DIRECT(ctl) != 0;

    auto phys_ok = [&m](u64 phys, u64 len) -> bool {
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

        u64 expect = 0;
        for (;;) {
            extent_t e{};
            rc = sc.next(m, &e);
            if (rc < 0) return -rc;
            if (rc == 0) break;

            const u64 phys = RFS_PTR_ADDR(e.block_base);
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

        for (u32 i = 0; i < n_; ++i) {
            for (u32 j = i + 1; j < n_; ++j) {
                const u64 a0 = ext_[i].phys, a1 = a0 + ext_[i].length;
                const u64 b0 = ext_[j].phys, b1 = b0 + ext_[j].length;
                if (a0 < b1 && b0 < a1) return RC_ERR_STATE;
            }
        }
    }

    pieces_ = pieces;
    return RC_OK;
}

bool name_plane::contains(u64 off, u64 len) const
{
    if (n_ == 0) return false;
    const u64 cap = bytes();
    if (off > cap || len > cap - off) return false;
    return true;
}

bool name_plane::phys_of(u64 lblock, u64* phys) const
{
    if (phys == nullptr || n_ == 0) return false;
    u32 lo = 0, hi = n_;
    while (lo < hi) {
        const u32 mid = lo + (hi - lo) / 2;
        if (ext_[mid].lblk + ext_[mid].length <= lblock) lo = mid + 1;
        else                                             hi = mid;
    }
    if (lo >= n_) return false;
    const nd_extent& e = ext_[lo];
    if (lblock < e.lblk || lblock >= e.lblk + e.length) return false;
    *phys = e.phys + (lblock - e.lblk);
    return true;
}

bool name_plane::read(mount& m, u64 off, u32 len, void* out) const
{
    if (len == 0) return true;
    if (out == nullptr) return false;
    if (!contains(off, len)) return false;

    auto* p = static_cast<u8*>(out);
    while (len != 0) {
        const u64 lblock = off >> 12;
        const u32 boff   = static_cast<u32>(off & 0xFFFu);
        u32 chunk = 4096u - boff;
        if (chunk > len) chunk = len;

        u64 phys = 0;
        if (!phys_of(lblock, &phys)) return false;
        u8* blk = nullptr;             /* io 的 4K DMA 暂存页，用完即弃 */
        if (!m.io_.read_block_dma(phys, &blk)) return false;

        __builtin_memcpy(p, blk + boff, chunk);
        p   += chunk;
        off += chunk;
        len -= chunk;
    }
    return true;
}

} // namespace rfs
