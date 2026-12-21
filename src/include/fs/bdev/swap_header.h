#pragma once

/*
 * fs/bdev/swap_header.h — Linux swap 分区头只读校验（VFS/inode 防呆与 kshell
 * `blk swap` 共用，避免两份解析漂移）。
 *
 * 归属（research R7.4）：
 *   · 分区首 4096B 的 Linux swap 头由外部 mkswap 生成；内核 swapon 回调只读
 *     校验、不写、不自动格式化；
 *   · 只接受 Linux 兼容 swap（magic "SWAPSPACE2" @4086 + version==1 @1024）；
 *     RavenFS v2.0（magic0 "RAVENFS\0" @0）/ ext（0xEF53 @1080）/ NTFS
 *     （"NTFS    " @3）/ btrfs（superblock @0x10040 不在首页，首页缺 Linux
 *     swap magic 同样被白名单拒绝）以及任意非 swap FS 全部显式拒绝；
 *   · 引擎 8B 固定头（slot 0 偏移 0..7）在 Linux bootbits 内，与本文件校验的
 *     1024/4086 字段不重叠（由 swap_storage_t::swapon 负责）。
 *
 * 本头只含纯内联常量/函数，不依赖内核状态，可被 bdev/kernel/kshell 共用。
 */

#include <stdint.h>

namespace swap_header {

inline constexpr uint32_t kPageBytes       = 4096;
inline constexpr uint32_t kVersionOffset   = 1024;
inline constexpr uint32_t kLastPageOffset  = 1028;
inline constexpr uint32_t kUuidOffset      = 1036;
inline constexpr uint32_t kUuidBytes       = 16;
inline constexpr uint32_t kMagicOffset     = 4086; /* 4096 - 10 */
inline constexpr uint32_t kMagicBytes      = 10;
inline constexpr uint32_t kLinuxVersion    = 1;

inline constexpr uint8_t kMagic[kMagicBytes] = {
    'S', 'W', 'A', 'P', 'S', 'P', 'A', 'C', 'E', '2'
};

inline uint32_t le32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

/* 已知非 swap 文件系统在首 4096B 内可见的签名（显式防御；btrfs superblock
 * 在 0x10040，不在首页，但缺少 Linux swap magic 已被白名单拒绝）。 */
inline bool has_known_non_swap_fs_signature(const uint8_t* p, uint64_t page_bytes)
{
    if (p == nullptr || page_bytes < kPageBytes) return false;
    /* RavenFS v2.0 superblock magic[0] @offset 0 = "RAVENFS\0"（小端 0x0053464E45564152） */
    static constexpr uint8_t kRavenFsMagic[8] = {
        'R', 'A', 'V', 'E', 'N', 'F', 'S', 0
    };
    bool raven = true;
    for (uint32_t i = 0; i < 8; ++i) {
        if (p[i] != kRavenFsMagic[i]) { raven = false; break; }
    }
    if (raven) return true;

    /* NTFS boot sector OEM ID "NTFS    " @offset 3 */
    static constexpr uint8_t kNtfsMagic[8] = {
        'N', 'T', 'F', 'S', ' ', ' ', ' ', ' '
    };
    bool ntfs = true;
    for (uint32_t i = 0; i < 8; ++i) {
        if (p[3 + i] != kNtfsMagic[i]) { ntfs = false; break; }
    }
    if (ntfs) return true;

    /* ext2/3/4 superblock magic 0xEF53 @offset 1024 + 56 = 1080 (LE) */
    if (p[1080] == 0x53u && p[1081] == 0xEFu) return true;

    return false;
}

inline bool is_linux_swap_signature(const uint8_t* page, uint64_t page_bytes)
{
    if (page == nullptr || page_bytes < kPageBytes) return false;
    if (has_known_non_swap_fs_signature(page, page_bytes)) return false;
    for (uint32_t i = 0; i < kMagicBytes; ++i) {
        if (page[kMagicOffset + i] != kMagic[i]) return false;
    }
    return le32(page + kVersionOffset) == kLinuxVersion;
}

/* 完整防呆校验：Linux swap 签名/版本 + 已知 FS 拒绝 + 容量几何。
 * capacity_bytes 为 bdev 窗口字节数，必须 4K 整除且 >= 2 页（slot0 头 + 至少
 * 1 个可用槽）；last_page（Linux: 最后一页索引）必须落在窗口内且非 0。
 * 成功返回 true 且 *out_pages = capacity_bytes / 4096（若指针非空）。 */
inline bool validate_linux_swap(const uint8_t* page, uint64_t page_bytes,
                                uint64_t capacity_bytes, uint64_t* out_pages)
{
    if (out_pages != nullptr) *out_pages = 0;
    if (!is_linux_swap_signature(page, page_bytes)) return false;
    if ((capacity_bytes & (kPageBytes - 1u)) != 0) return false;
    if (capacity_bytes < 2ull * kPageBytes) return false;
    const uint64_t pages = capacity_bytes / kPageBytes;
    const uint32_t last_page = le32(page + kLastPageOffset);
    if (last_page == 0 || static_cast<uint64_t>(last_page) >= pages) return false;
    if (out_pages != nullptr) *out_pages = pages;
    return true;
}

} // namespace swap_header
