#pragma once

// initramfs image format v2 (header.version == 1) on-disk definitions.
//
// This header is intentionally local to user_utils/initramfs_builder_v2 (the
// producer builds as a standalone host tool). The kernel-side matching layout
// lives in src/include/initramfs/fs_format_v2.h; the legacy v0 header
// fs_format.h was retired in VFS 0.2.1 B6.
//
// Contract source: Docs/fs/initramfs_format/format_v2_draft.md

#include <cstddef>
#include <cstdint>

namespace initramfs_v2 {

constexpr uint64_t MAGIC          = 0x34a6346adb9e0fe2ULL;
constexpr uint64_t VERSION        = 1;
constexpr uint64_t HEADER_BYTES   = 128;
constexpr uint64_t INODE_BYTES    = 48;
constexpr uint64_t DENTRY_BYTES   = 16;
constexpr uint64_t SEG_ALIGN      = 8;

constexpr uint32_t S_IFMT         = 0170000u;
constexpr uint32_t S_IFDIR        = 0040000u;
constexpr uint32_t S_IFREG        = 0100000u;
constexpr uint32_t PERMISSION_MASK = 07777u;

constexpr uint64_t FNV1A64_OFFSET_BASIS = 0xCBF29CE484222325ULL;
constexpr uint64_t FNV1A64_PRIME        = 0x00000100000001B3ULL;

struct initramfs_header_v1 {
    uint64_t magic;             // 0x00
    uint64_t version;           // 0x08  == 1
    uint64_t flags;             // 0x10  == 0
    uint64_t header_bytes;      // 0x18  == 128
    uint64_t image_size;        // 0x20
    uint64_t checksum;          // 0x28  FNV-1a 64, field zeroed for hashing
    uint64_t inode_count;       // 0x30
    uint64_t inode_table_off;   // 0x38
    uint64_t inode_table_size;  // 0x40
    uint64_t dentry_count;      // 0x48
    uint64_t dentry_table_off;  // 0x50
    uint64_t dentry_table_size; // 0x58
    uint64_t name_seg_off;      // 0x60
    uint64_t name_seg_size;     // 0x68
    uint64_t data_seg_off;      // 0x70
    uint64_t data_seg_size;     // 0x78
};

struct initramfs_inode_v1 {
    uint32_t mode;              // 0x00  S_IFMT type | low-12 permission bits
    uint32_t uid;               // 0x04
    uint32_t gid;               // 0x08
    uint32_t reserved;          // 0x0C  == 0
    uint64_t size;              // 0x10  regular file byte size; dir == 0
    uint64_t data_off;          // 0x18  absolute offset from image base; dir == 0
    uint64_t child_first;       // 0x20  dir: first dentry index; file == 0
    uint64_t child_count;       // 0x28  dir: child dentry count; file == 0
};

struct initramfs_dentry_v1 {
    uint64_t name_off;          // 0x00  absolute offset from image base
    uint64_t inode_index;       // 0x08  inode table index
};

static_assert(sizeof(initramfs_header_v1) == HEADER_BYTES);
static_assert(sizeof(initramfs_inode_v1) == INODE_BYTES);
static_assert(sizeof(initramfs_dentry_v1) == DENTRY_BYTES);

static_assert(offsetof(initramfs_header_v1, magic)             == 0x00);
static_assert(offsetof(initramfs_header_v1, version)           == 0x08);
static_assert(offsetof(initramfs_header_v1, flags)             == 0x10);
static_assert(offsetof(initramfs_header_v1, header_bytes)      == 0x18);
static_assert(offsetof(initramfs_header_v1, image_size)        == 0x20);
static_assert(offsetof(initramfs_header_v1, checksum)          == 0x28);
static_assert(offsetof(initramfs_header_v1, inode_count)       == 0x30);
static_assert(offsetof(initramfs_header_v1, inode_table_off)   == 0x38);
static_assert(offsetof(initramfs_header_v1, inode_table_size)  == 0x40);
static_assert(offsetof(initramfs_header_v1, dentry_count)      == 0x48);
static_assert(offsetof(initramfs_header_v1, dentry_table_off)  == 0x50);
static_assert(offsetof(initramfs_header_v1, dentry_table_size) == 0x58);
static_assert(offsetof(initramfs_header_v1, name_seg_off)      == 0x60);
static_assert(offsetof(initramfs_header_v1, name_seg_size)     == 0x68);
static_assert(offsetof(initramfs_header_v1, data_seg_off)      == 0x70);
static_assert(offsetof(initramfs_header_v1, data_seg_size)     == 0x78);

static_assert(offsetof(initramfs_inode_v1, mode)        == 0x00);
static_assert(offsetof(initramfs_inode_v1, uid)         == 0x04);
static_assert(offsetof(initramfs_inode_v1, gid)         == 0x08);
static_assert(offsetof(initramfs_inode_v1, reserved)    == 0x0C);
static_assert(offsetof(initramfs_inode_v1, size)        == 0x10);
static_assert(offsetof(initramfs_inode_v1, data_off)    == 0x18);
static_assert(offsetof(initramfs_inode_v1, child_first) == 0x20);
static_assert(offsetof(initramfs_inode_v1, child_count) == 0x28);

static_assert(offsetof(initramfs_dentry_v1, name_off)    == 0x00);
static_assert(offsetof(initramfs_dentry_v1, inode_index) == 0x08);

}  // namespace initramfs_v2
