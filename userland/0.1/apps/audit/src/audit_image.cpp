/* ═══════════════════════════════════════════════════════════════════════════
 * audit_image.cpp — guest 移植版坐标层（open + SB + 五道 fail-fast 硬门 + mmap）
 *
 * 来源：../ravenfs/audit/audit_image.cpp（逻辑/门判据逐项保留）。
 * guest 形态改造（draft §5.1 / S5）：
 *   · 目标 = /dev/... 块设备节点，openat(O_RDONLY)；fstat 判 S_ISBLK；
 *   · LBS 优先 ioctl(BLKSSZGET)，失败回退 st_blksize（两者均需 2 的幂）；
 *   · dev_bytes 优先 lseek(SEEK_END)，失败回退 ioctl(BLKGETSIZE64) / st_size；
 *   · 整盘 mmap 用 PROT_READ, MAP_SHARED | MAP_NORESERVE（bdev 页缓存路径；
 *     绝不用 MAP_PRIVATE 绕开 CONTENT_BLOCK host）；
 *   · 只读语义：不写设备、不产生 dirty/writeback；
 *   · 输出/错误走 audit_fprintf / a_string（0.1 轮子，无 libc/STL）。
 * ═══════════════════════════════════════════════════════════════════════════ */

#include "audit_image.hpp"

namespace rfs_audit {

namespace {

constexpr uint64_t BITS_PER_BLK = 32768;

uint32_t crc32_compute(const void *data, size_t len)
{
    static uint32_t tbl[256];
    static bool ready = false;
    if (!ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t crc = i;
            for (int j = 0; j < 8; j++)
                crc = (crc >> 1) ^ (crc & 1u ? 0xEDB88320u : 0u);
            tbl[i] = crc;
        }
        ready = true;
    }
    uint32_t crc = 0xFFFFFFFFu;
    const uint8_t *b = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < len; i++)
        crc = tbl[(crc ^ b[i]) & 0xFFu] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

void set_err(a_string &err, const char *fmt, long a = 0, unsigned long long b = 0,
             unsigned long long c = 0, unsigned long long d = 0)
{
    char buf[240];
    usnprintf(buf, sizeof(buf), fmt, a, b, c, d);
    err = buf;
}

/* 2 的幂判定 + log2（LBS 有效值 512..4096）。 */
bool pow2_log2(uint64_t v, uint8_t *out)
{
    if (v == 0 || (v & (v - 1)) != 0) return false;
    const unsigned shift = __builtin_ctzll(v);
    if (shift > 20) return false;
    *out = static_cast<uint8_t>(shift);
    return true;
}

} /* namespace */

const char *gate_str(gate_t g)
{
    switch (g) {
    case gate_t::OK:              return "OK";
    case gate_t::IO:              return "IO";
    case gate_t::NOT_V2:          return "F0_NOT_V2";
    case gate_t::WORLD_BASE:      return "F1_WORLD_BASE";
    case gate_t::GEOM_DEGENERATE: return "F2_GEOM_DEGENERATE";
    case gate_t::NOT_BACKED:      return "F3_NOT_BACKED";
    case gate_t::INODE_PLANE:     return "F4_INODE_PLANE";
    }
    return "?";
}

audit_image::~audit_image() { close_all(); }

void audit_image::close_all()
{
    if (map_ != nullptr) {
        (void)user_munmap(const_cast<uint8_t *>(map_),
                          static_cast<unsigned long>(map_len_));
        map_ = nullptr;
        map_len_ = 0;
    }
    if (fd_ >= 0) {
        (void)user_close(fd_);
        fd_ = -1;
    }
}

gate_t audit_image::open_bootstrap(const char *path, a_string &err)
{
    /* ── 1. open(O_RDONLY)：审计永不写 ── */
    const long ofd = user_openat(AT_FDCWD, path, O_RDONLY, 0);
    if (ofd < 0) {
        set_err(err, "open(O_RDONLY) failed: rc=%ld", ofd);
        rep_.gate = gate_t::IO;
        return rep_.gate;
    }
    fd_ = static_cast<int>(ofd);

    /* ── 2. fstat 判 S_IFBLK；LBS 优先 ioctl(BLKSSZGET)，回退 st_blksize ── */
    sparrow_stat st{};
    if (user_fstat(fd_, &st) != 0) {
        set_err(err, "fstat failed: rc=%ld", 1);
        rep_.gate = gate_t::IO;
        return rep_.gate;
    }
    if (!SPARROW_S_ISBLK(st.st_mode)) {
        set_err(err, "not a block device (S_ISBLK required; mode=%#lo)",
                (long)st.st_mode);
        rep_.gate = gate_t::IO;
        return rep_.gate;
    }

    int lbs = 0;
    const long ior = user_ioctl(fd_, BLKSSZGET, (unsigned long)&lbs);
    uint8_t l2 = 12;
    if (ior == 0 && lbs > 0 && pow2_log2(static_cast<uint64_t>(lbs), &l2)) {
        rep_.lba_log2 = l2;
    } else if (pow2_log2(static_cast<uint64_t>(st.st_blksize), &l2)) {
        rep_.lba_log2 = l2;
    } else {
        char b[160];
        usnprintf(b, sizeof(b),
                  "invalid logical block size (ioctl=%ld lbs=%llu st_blksize=%llu)",
                  ior, (unsigned long long)lbs,
                  (unsigned long long)st.st_blksize);
        err = b;
        rep_.gate = gate_t::IO;
        return rep_.gate;
    }

    /* dev_bytes：lseek(SEEK_END) → ioctl(BLKGETSIZE64) → st_size */
    long sz = user_lseek(fd_, 0, SEEK_END);
    if (sz > 0) {
        dev_bytes_ = static_cast<uint64_t>(sz);
    } else {
        uint64_t cap = 0;
        const long gr = user_ioctl(fd_, BLKGETSIZE64, (unsigned long)&cap);
        if (gr == 0 && cap > 0)
            dev_bytes_ = cap;
        else if (st.st_size > 0)
            dev_bytes_ = static_cast<uint64_t>(st.st_size);
        else
            dev_bytes_ = 0;
    }

    /* ── 3. 读 Primary SB（设备 byte[0,4096)）── */
    if (dev_bytes_ < AUDIT_BLOCK) {
        err = "byte source smaller than one SB block (<4096B)";
        rep_.gate = gate_t::NOT_BACKED;
        return rep_.gate;
    }
    alignas(4096) uint8_t raw[4096];
    const long pr = user_pread(fd_, raw, 4096, 0);
    if (pr != 4096) {
        set_err(err, "pread(Primary SB) failed: rc=%ld", pr);
        rep_.gate = gate_t::IO;
        return rep_.gate;
    }
    memcpy(&sb_, raw, sizeof(RavenSuperblock));

    /* ══ F0 身份门：magic[0] 前缀 + version ══ */
    rep_.magic_ok   = (sb_.magic[0] == RFS_SB_MAGIC_W0);
    rep_.version_ok = (sb_.version == RAVENFS_VERSION);
    if (!rep_.magic_ok || !rep_.version_ok) {
        char b[160];
        usnprintf(b, sizeof b,
                  "not a v2.0 image: magic0=%#llx (want %#llx) version=%u (want %u)",
                  (unsigned long long)sb_.magic[0], (unsigned long long)RFS_SB_MAGIC_W0,
                  sb_.version, (unsigned)RAVENFS_VERSION);
        err = b;
        rep_.gate = gate_t::NOT_V2;
        return rep_.gate;
    }
    {
        RavenSuperblock c = sb_;
        c.crc32 = 0;
        rep_.crc_ok = (sb_.crc32 == crc32_compute(&c, sizeof(c)));
    }

    /* ══ F1 原点门：blk0_off = world_base_lba × lba 必须 == 4096 ══ */
    {
        const uint64_t lba = 1ULL << rep_.lba_log2;
        const uint64_t wbl = sb_.world_base_lba;
        uint64_t off = wbl * lba;
        const bool of = (wbl != 0 && off / wbl != lba);
        rep_.world_base_ok = (!of && off == AUDIT_BLK0);
        if (!rep_.world_base_ok) {
            char b[160];
            usnprintf(b, sizeof b,
                      "world_base_lba=%llu × lba=%llu != %llu (coordinate origin broken)",
                      (unsigned long long)wbl, (unsigned long long)lba,
                      (unsigned long long)AUDIT_BLK0);
            err = b;
            rep_.gate = gate_t::WORLD_BASE;
            return rep_.gate;
        }
    }

    /* ══ F2 退化/溢出门 ══ */
    if (sb_.total_blocks == 0) {
        err = "total_blocks == 0 (degenerate geometry)";
        rep_.gate = gate_t::GEOM_DEGENERATE;
        return rep_.gate;
    }
    if (sb_.total_blocks > (UINT64_MAX - AUDIT_BLK0) / AUDIT_BLOCK) {
        err = "total_blocks×4096 overflows u64 (degenerate geometry)";
        rep_.gate = gate_t::GEOM_DEGENERATE;
        return rep_.gate;
    }
    geo_.total_blocks  = sb_.total_blocks;
    geo_.fs_byte_end   = AUDIT_BLK0 + sb_.total_blocks * AUDIT_BLOCK;
    geo_.bitmap_blocks = (sb_.total_blocks + BITS_PER_BLK - 1) / BITS_PER_BLK;
    geo_.bitmap_start  = sb_.total_blocks - geo_.bitmap_blocks;
    if (geo_.bitmap_start <= 2) {
        char b[160];
        usnprintf(b, sizeof b, "bitmap_start=%llu <= 2 (metadata underflow)",
                  (unsigned long long)geo_.bitmap_start);
        err = b;
        rep_.gate = gate_t::GEOM_DEGENERATE;
        return rep_.gate;
    }

    /* ══ F3 落底门 ══ */
    if (dev_bytes_ < geo_.fs_byte_end) {
        char b[200];
        usnprintf(b, sizeof b,
                  "byte source %lluB < required %lluB (total_blocks=%llu not fully backed)",
                  (unsigned long long)dev_bytes_, (unsigned long long)geo_.fs_byte_end,
                  (unsigned long long)sb_.total_blocks);
        err = b;
        rep_.gate = gate_t::NOT_BACKED;
        return rep_.gate;
    }
    geo_.device_bigger = (dev_bytes_ > geo_.fs_byte_end);

    /* ══ F4 inode 面根门 ══ */
    geo_.inode_pieces = RFS_IDP_PIECE_COUNT(sb_.inode_data_plane_pieces_count);
    if (geo_.inode_pieces == 0) {
        err = "inode_data_plane_pieces_count == 0 (no inode space, no root)";
        rep_.gate = gate_t::INODE_PLANE;
        return rep_.gate;
    }
    geo_.inode_count = geo_.inode_pieces * RFS_IDP_INODES_PER_PIECE;
    {
        const uint64_t ctl = sb_.inode_data_ctl;
        const uint64_t ptr = RFS_IDP_CTL_PTR(ctl);
        const bool direct  = RFS_IDP_CTL_IS_DIRECT(ctl) != 0;
        const bool ptr_bad = (ptr == RFS_IDP_CTL_PTR_INVALID) || (ptr >= sb_.total_blocks) ||
                             ((ptr & 1) != 0);
        if (ptr_bad) {
            char b[200];
            usnprintf(b, sizeof b,
                      "inode_data_ctl ptr=%llu direct=%d unaddressable (no DFS start)",
                      (unsigned long long)ptr, (int)direct);
            err = b;
            rep_.gate = gate_t::INODE_PLANE;
            return rep_.gate;
        }
        if (direct) {
            if (ptr + geo_.inode_pieces * 2ULL > sb_.total_blocks) {
                char b[200];
                usnprintf(b, sizeof b,
                          "direct inode plane [%llu,+%llu) exceeds total_blocks=%llu",
                          (unsigned long long)ptr,
                          (unsigned long long)(geo_.inode_pieces * 2ULL),
                          (unsigned long long)sb_.total_blocks);
                err = b;
                rep_.gate = gate_t::INODE_PLANE;
                return rep_.gate;
            }
        }
    }

    /* ── 4. 五道门全过 → 整盘 mmap（PROT_READ + MAP_SHARED | MAP_NORESERVE）──
     * MAP_SHARED 绑定 bdev inode host（CONTENT_BLOCK 页缓存）：缺页 → kblk
     * readpage → 页缓存；只读映射不产生 dirty/writeback。绝不使用 MAP_PRIVATE
     * （private_file_t 源读绕过 bdev 页缓存，见 draft §5.1/B-R6）。 */
    const long m = user_mmap(nullptr, static_cast<unsigned long>(dev_bytes_),
                             USER_PROT_READ,
                             USER_MAP_SHARED | USER_MAP_NORESERVE, fd_, 0);
    if (m < 0) {
        char b[200];
        usnprintf(b, sizeof(b),
                  "mmap(MAP_SHARED|PROT_READ) failed: rc=%ld bytes=%llu",
                  m, (unsigned long long)dev_bytes_);
        err = b;
        rep_.gate = gate_t::IO;
        return rep_.gate;
    }
    map_     = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(m));
    map_len_ = dev_bytes_;
    blk0_off_ = AUDIT_BLK0;

    /* ── 5. 非门 BAD 观察：位图自述段 [bitmap_start,total_blocks) 须全 1 ── */
    {
        const uint8_t *bm = fsblk(geo_.bitmap_start);
        rep_.bitmap_tail_ok = true;
        for (uint64_t i = geo_.bitmap_start; i < geo_.total_blocks; i++) {
            if (!((bm[i >> 3] >> (i & 7)) & 1u)) { rep_.bitmap_tail_ok = false; break; }
        }
    }

    rep_.gate = gate_t::OK;
    return rep_.gate;
}

bool audit_image::block_allocated(uint64_t blk) const
{
    if (!map_ || blk >= sb_.total_blocks) return false;
    const uint8_t *bm = fsblk(geo_.bitmap_start);
    return ((bm[blk >> 3] >> (blk & 7)) & 1u) != 0;
}

void audit_image::dump(int out_fd) const
{
    const geometry_t &g = geo_;
    audit_fprintf(out_fd, "[AUDIT][BOOT] gate=%s\n", gate_str(rep_.gate));
    audit_fprintf(out_fd, "[AUDIT][SB] magic=%s version=%s crc=%s world_base=%s\n",
                  rep_.magic_ok ? "ok" : "BAD",
                  rep_.version_ok ? "ok" : "BAD",
                  rep_.crc_ok ? "ok" : "BAD",
                  rep_.world_base_ok ? "ok" : "BAD");
    audit_fprintf(out_fd,
                  "[AUDIT][GEO] total_blocks=%llu bitmap_start=%llu bitmap_blocks=%llu "
                  "fs_byte_end=%llu dev_bytes=%llu device_bigger=%d\n",
                  (unsigned long long)g.total_blocks, (unsigned long long)g.bitmap_start,
                  (unsigned long long)g.bitmap_blocks, (unsigned long long)g.fs_byte_end,
                  (unsigned long long)dev_bytes_, (int)g.device_bigger);
    audit_fprintf(out_fd,
                  "[AUDIT][IDP] pieces=%llu inode_count=%llu ctl=%#llx ctl_ptr=%llu direct=%d\n",
                  (unsigned long long)g.inode_pieces, (unsigned long long)g.inode_count,
                  (unsigned long long)sb_.inode_data_ctl,
                  (unsigned long long)RFS_IDP_CTL_PTR(sb_.inode_data_ctl),
                  (int)(RFS_IDP_CTL_IS_DIRECT(sb_.inode_data_ctl) != 0));
    audit_fprintf(out_fd, "[AUDIT][BM] bitmap_tail_ok=%d (自述段须全 1；0=BAD)\n",
                 (int)rep_.bitmap_tail_ok);
    audit_fprintf(out_fd, "[AUDIT][SBINFO] uuid=%02x%02x%02x%02x world_base_lba=%llu\n",
                 sb_.uuid[0], sb_.uuid[1], sb_.uuid[2], sb_.uuid[3],
                 (unsigned long long)sb_.world_base_lba);
}

} /* namespace rfs_audit */
