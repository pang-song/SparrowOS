#pragma once

// initramfs 镜像格式 v2（header.version == 1）的磁盘布局定义。
//
// 契约来源：Docs/fs/initramfs_format/format_v2_draft.md
// 所有多字节整数均为小端；结构体自然对齐，无 packed。
// 本头文件只定义字节布局与常量，不做任何 I/O 或运行时分配。
// 旧 v0 布局（initramfs/fs_format.h）已随 B6 退役，解析器只接受 v2。

#include <stdint.h>
#include <stddef.h>

// 旧 v0 头文件的 magic 沿用过来（常量值不变，格式判定靠 version == 1）。
constexpr uint64_t INITRAMFS_MAGIC            = 0x34a6346adb9e0fe2ULL;
constexpr uint64_t INITRAMFS_V1_VERSION       = 1;
constexpr uint64_t INITRAMFS_V1_HEADER_BYTES  = 128;
constexpr uint64_t INITRAMFS_V1_INODE_BYTES   = 48;
constexpr uint64_t INITRAMFS_V1_DENTRY_BYTES  = 16;
constexpr uint64_t INITRAMFS_V1_SEG_ALIGN     = 8;

// Linux st_mode 口径（见 format_v2_draft.md §5.1）。
constexpr uint32_t INITRAMFS_V1_S_IFMT        = 0170000u;
constexpr uint32_t INITRAMFS_V1_S_IFDIR       = 0040000u;
constexpr uint32_t INITRAMFS_V1_S_IFREG       = 0100000u;
constexpr uint32_t INITRAMFS_V1_PERM_MASK     = 07777u;

// 全镜像 FNV-1a 64（见 format_v2_draft.md §8）。
constexpr uint64_t INITRAMFS_V1_FNV1A64_OFFSET_BASIS = 0xCBF29CE484222325ULL;
constexpr uint64_t INITRAMFS_V1_FNV1A64_PRIME        = 0x00000100000001B3ULL;

struct initramfs_header_v1 {
    uint64_t magic;             // 0x00  沿用 INITRAMFS_MAGIC
    uint64_t version;           // 0x08  == 1
    uint64_t flags;             // 0x10  == 0（保留）
    uint64_t header_bytes;      // 0x18  == 128
    uint64_t image_size;        // 0x20  整个镜像字节数
    uint64_t checksum;          // 0x28  FNV-1a 64，字段自身按 0 代入
    uint64_t inode_count;       // 0x30
    uint64_t inode_table_off;   // 0x38  相对镜像 base
    uint64_t inode_table_size;  // 0x40  inode_count * 48
    uint64_t dentry_count;      // 0x48
    uint64_t dentry_table_off;  // 0x50  相对镜像 base
    uint64_t dentry_table_size; // 0x58  dentry_count * 16
    uint64_t name_seg_off;      // 0x60  相对镜像 base
    uint64_t name_seg_size;     // 0x68
    uint64_t data_seg_off;      // 0x70  相对镜像 base
    uint64_t data_seg_size;     // 0x78
};

struct initramfs_inode_v1 {
    uint32_t mode;        // 0x00  S_IFMT 类型位 | 低 12 位权限
    uint32_t uid;         // 0x04
    uint32_t gid;         // 0x08
    uint32_t reserved;    // 0x0C  == 0
    uint64_t size;        // 0x10  普通文件字节数；目录为 0
    uint64_t data_off;    // 0x18  相对镜像 base；目录为 0
    uint64_t child_first; // 0x20  目录：dentry 表起始下标；文件为 0
    uint64_t child_count; // 0x28  目录：子 dentry 数；文件为 0
};

struct initramfs_dentry_v1 {
    uint64_t name_off;    // 0x00  相对镜像 base 的名字起始偏移
    uint64_t inode_index; // 0x08  inode 表下标
};

static_assert(sizeof(initramfs_header_v1) == INITRAMFS_V1_HEADER_BYTES);
static_assert(sizeof(initramfs_inode_v1) == INITRAMFS_V1_INODE_BYTES);
static_assert(sizeof(initramfs_dentry_v1) == INITRAMFS_V1_DENTRY_BYTES);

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
