#include "boot/info_pkg_link.h"

// v2 信息包 magic（与 info_fill.cpp 同一常量）
constexpr uint64_t INFO_PKG_V2_MAGIC = 0x494E494B524E4C48ULL; // "INIKRNLH"

// 偏移是否落在包内：[off, off+len) ⊆ [0, pkt_bytes)
static inline bool offset_in_pkt(uint64_t off, uint64_t len, uint64_t pkt_bytes) {
    return off <= pkt_bytes && len <= pkt_bytes - off;
}

// count * entry_size 是否会溢出 pkt_bytes 预算（同时避免乘法回绕）
static inline bool table_fits_pkt(uint64_t count, uint64_t entry_size,
                                  uint64_t pkt_bytes) {
    if (count == 0) return true;
    if (entry_size != 0 && count > pkt_bytes / entry_size) return false;
    return true;
}

bool info_pkg_validate(const init_to_kernel_header_v2* pkg, info_pkg_view* out) {
    if (!pkg || !out) return false;
    if (pkg->magic != INFO_PKG_V2_MAGIC) return false;

    // self_pages_count 必须非零，且乘法不溢出（8 页量级，上限给足即可）。
    if (pkg->self_pages_count == 0 || pkg->self_pages_count > (1ULL << 32))
        return false;

    const uint8_t* const base = reinterpret_cast<const uint8_t*>(pkg);
    const uint64_t pkt_bytes = pkg->self_pages_count * 4096;

    if (!table_fits_pkt(pkg->phymem_segment_count, sizeof(phymem_segment), pkt_bytes) ||
        !offset_in_pkt(pkg->phymem_segments,
                       pkg->phymem_segment_count * sizeof(phymem_segment), pkt_bytes))
        return false;

    if (!table_fits_pkt(pkg->free_segs_count, sizeof(free_seg_descriptor_t), pkt_bytes) ||
        !offset_in_pkt(pkg->free_segs_descriptors_table,
                       pkg->free_segs_count * sizeof(free_seg_descriptor_t), pkt_bytes))
        return false;

    if (!table_fits_pkt(pkg->properties_count, sizeof(asset_entry_t), pkt_bytes) ||
        !offset_in_pkt(pkg->properties_table,
                       pkg->properties_count * sizeof(asset_entry_t), pkt_bytes))
        return false;

    out->hdr   = pkg;
    out->base  = base;
    out->bytes = pkt_bytes;
    return true;
}

const phymem_segment* info_pkg_view::phymem_segments() const {
    return reinterpret_cast<const phymem_segment*>(base + hdr->phymem_segments);
}

const free_seg_descriptor_t* info_pkg_view::free_segs() const {
    return reinterpret_cast<const free_seg_descriptor_t*>(
        base + hdr->free_segs_descriptors_table);
}

const asset_entry_t* info_pkg_view::properties() const {
    return reinterpret_cast<const asset_entry_t*>(base + hdr->properties_table);
}
