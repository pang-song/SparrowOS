#include "init/initramfs_lookup.h"

/**
 * initramfs parser — v0（旧线性文件表）与 v2（inode/dentry 目录树）双兼容。
 *
 * B0 兼容期：镜像产出仍是 v0；v2 校验/查找先落地供 B1 Phase 2.5 与 B3
 * 溶解器使用。所有解析都不分配堆、不依赖 libc，返回值与传入 hdr/img
 * 同一地址空间（指针算术）。错误原因存静态字面量，由
 * initramfs_last_error() 暴露（启动期单线程使用）。
 */

namespace {

const char* g_last_error = nullptr;

bool fail(const char* reason)
{
    g_last_error = reason;
    return false;
}

bool add_u64(uint64_t a, uint64_t b, uint64_t* out)
{
    if (b > ~static_cast<uint64_t>(0) - a)
        return false;
    *out = a + b;
    return true;
}

bool mul_u64(uint64_t a, uint64_t b, uint64_t* out)
{
    if (a != 0 && b > ~static_cast<uint64_t>(0) / a)
        return false;
    *out = a * b;
    return true;
}

uint64_t load_le64(const uint8_t* p)
{
    uint64_t v = 0;
    for (uint32_t i = 0; i < 8; i++)
        v |= static_cast<uint64_t>(p[i]) << (8u * i);
    return v;
}

// 名字合法性（format_v2_draft.md §7）：NUL 结尾在 name 段内，长度 1..255，
// 非 "." / ".."，不含 '/'。成功时可通过 out_len 拿到长度。
bool validate_name(const uint8_t* base, uint64_t name_off, uint64_t name_seg_end,
                   uint64_t* out_len)
{
    if (name_off >= name_seg_end) {
        fail("dentry name_off out of name segment");
        return false;
    }
    const uint8_t* np = base + name_off;
    const uint64_t avail = name_seg_end - name_off;
    uint64_t len = 0;
    while (len < avail && np[len] != '\0') {
        if (len == 255) {
            fail("dentry name exceeds 255 bytes");
            return false;
        }
        len++;
    }
    if (len == avail) {
        fail("dentry name missing NUL in name segment");
        return false;
    }
    if (len == 0) {
        fail("dentry name is empty");
        return false;
    }
    if ((len == 1 && np[0] == '.') ||
        (len == 2 && np[0] == '.' && np[1] == '.')) {
        fail("dentry name is '.' or '..'");
        return false;
    }
    for (uint64_t i = 0; i < len; i++) {
        if (np[i] == '/') {
            fail("dentry name contains '/'");
            return false;
        }
    }
    if (out_len)
        *out_len = len;
    return true;
}

// v0 结构校验（兼容到 B6）：保持旧镜像可通过，但把声明段边界与条目范围收紧。
bool validate_v0(const uint8_t* base, uint64_t loaded_bytes)
{
    if (!base) {
        fail("null image");
        return false;
    }
    if (loaded_bytes < sizeof(initramfs_header)) {
        fail("v0 image shorter than header");
        return false;
    }
    const initramfs_header* h = reinterpret_cast<const initramfs_header*>(base);
    if (h->magic != INITRAMFS_MAGIC) {
        fail("bad magic");
        return false;
    }
    if (h->version != 0) {
        fail("bad v0 version");
        return false;
    }
    if (h->flags != 0) {
        fail("v0 header flags != 0");
        return false;
    }

    if (h->metadata_seg_offset < sizeof(initramfs_header)) {
        fail("v0 metadata segment starts inside header");
        return false;
    }
    uint64_t meta_end = 0;
    if (!add_u64(h->metadata_seg_offset, h->metadata_seg_size, &meta_end) ||
        meta_end > loaded_bytes) {
        fail("v0 metadata segment out of bounds");
        return false;
    }
    uint64_t data_end = 0;
    if (!add_u64(h->data_seg_offset, h->data_seg_size, &data_end) ||
        data_end > loaded_bytes) {
        fail("v0 data segment out of bounds");
        return false;
    }
    if (h->metadata_seg_size != 0 && h->data_seg_size != 0 &&
        h->metadata_seg_offset < data_end &&
        h->data_seg_offset < meta_end) {
        fail("v0 metadata and data segments overlap");
        return false;
    }

    uint64_t entries_bytes = 0;
    if (!mul_u64(h->file_entry_count, sizeof(file_entry), &entries_bytes) ||
        entries_bytes > h->metadata_seg_size) {
        fail("v0 file entry table exceeds metadata segment");
        return false;
    }

    const uint8_t* meta_base = base + h->metadata_seg_offset;
    const file_entry* entries = reinterpret_cast<const file_entry*>(meta_base);
    for (uint64_t i = 0; i < h->file_entry_count; i++) {
        const uint64_t path_off = entries[i].file_path_in_metadata_offset;
        if (path_off >= h->metadata_seg_size) {
            fail("v0 file path offset out of metadata segment");
            return false;
        }
        const uint8_t* path = meta_base + path_off;
        const uint64_t avail = h->metadata_seg_size - path_off;
        uint64_t plen = 0;
        while (plen < avail && path[plen] != '\0')
            plen++;
        if (plen == avail) {
            fail("v0 file path missing NUL in metadata segment");
            return false;
        }
        const uint64_t file_off = entries[i].file_in_dataseg_offset;
        if (file_off > h->data_seg_size ||
            entries[i].file_size > h->data_seg_size - file_off) {
            fail("v0 file data range out of bounds");
            return false;
        }
    }
    return true;
}

// v2 全量校验，严格按 format_v2_draft.md §10 顺序。
bool validate_v2(const uint8_t* base, uint64_t loaded_bytes,
                 initramfs_v2_view* out_view)
{
    // 1. 文件长度
    if (!base) {
        fail("null image");
        return false;
    }
    if (loaded_bytes < INITRAMFS_V1_HEADER_BYTES) {
        fail("image shorter than 128-byte header");
        return false;
    }

    const initramfs_header_v1* h =
        reinterpret_cast<const initramfs_header_v1*>(base);

    // 2. header 基本合法性
    if (h->magic != INITRAMFS_MAGIC) {
        fail("bad magic");
        return false;
    }
    if (h->version != INITRAMFS_V1_VERSION) {
        fail("unsupported version (expected 1)");
        return false;
    }
    if (h->flags != 0) {
        fail("unsupported header flags");
        return false;
    }
    if (h->header_bytes != INITRAMFS_V1_HEADER_BYTES) {
        fail("header_bytes != 128");
        return false;
    }
    if (h->image_size != loaded_bytes) {
        fail("image_size != loaded_bytes");
        return false;
    }

    // 3. 全镜像 FNV-1a 64（checksum 字段按 0 代入，不修改原缓冲）
    const uint64_t ck_off = offsetof(initramfs_header_v1, checksum);
    uint64_t hash = INITRAMFS_V1_FNV1A64_OFFSET_BASIS;
    for (uint64_t i = 0; i < loaded_bytes; i++) {
        uint8_t b = base[i];
        if (i >= ck_off && i < ck_off + 8)
            b = 0;
        hash ^= static_cast<uint64_t>(b);
        hash *= INITRAMFS_V1_FNV1A64_PRIME;
    }
    if (hash != h->checksum) {
        fail("checksum mismatch");
        return false;
    }

    // 4. 段范围、表尺寸、对齐、不重叠、填充为 0
    uint64_t expect_inode_size = 0;
    uint64_t expect_dentry_size = 0;
    if (!mul_u64(h->inode_count, INITRAMFS_V1_INODE_BYTES, &expect_inode_size) ||
        h->inode_table_size != expect_inode_size) {
        fail("inode_table_size != inode_count * 48");
        return false;
    }
    if (!mul_u64(h->dentry_count, INITRAMFS_V1_DENTRY_BYTES, &expect_dentry_size) ||
        h->dentry_table_size != expect_dentry_size) {
        fail("dentry_table_size != dentry_count * 16");
        return false;
    }

    struct seg_desc {
        const char* name;
        uint64_t off;
        uint64_t size;
    };
    seg_desc segs[4] = {
        {"inode",  h->inode_table_off,  h->inode_table_size},
        {"dentry", h->dentry_table_off, h->dentry_table_size},
        {"name",   h->name_seg_off,     h->name_seg_size},
        {"data",   h->data_seg_off,     h->data_seg_size},
    };
    uint64_t seg_end[4] = {0, 0, 0, 0};
    for (uint32_t i = 0; i < 4; i++) {
        if (segs[i].off < INITRAMFS_V1_HEADER_BYTES) {
            fail("segment starts inside header");
            return false;
        }
        if ((segs[i].off & (INITRAMFS_V1_SEG_ALIGN - 1)) != 0) {
            fail("segment offset not 8-byte aligned");
            return false;
        }
        if (!add_u64(segs[i].off, segs[i].size, &seg_end[i]) ||
            seg_end[i] > loaded_bytes) {
            fail("segment exceeds image bounds");
            return false;
        }
    }
    for (uint32_t i = 0; i < 4; i++) {
        for (uint32_t j = i + 1; j < 4; j++) {
            if (segs[i].size != 0 && segs[j].size != 0 &&
                segs[i].off < seg_end[j] && segs[j].off < seg_end[i]) {
                fail("segments overlap");
                return false;
            }
        }
    }

    // 段外字节（header 之后）必须为 0x00 填充。按起点排序非空段后逐空隙检查。
    seg_desc nonempty[4];
    uint32_t nseg = 0;
    for (uint32_t i = 0; i < 4; i++) {
        if (segs[i].size == 0)
            continue;
        uint32_t pos = nseg;
        while (pos > 0 && nonempty[pos - 1].off > segs[i].off) {
            nonempty[pos] = nonempty[pos - 1];
            pos--;
        }
        nonempty[pos] = segs[i];
        nseg++;
    }
    uint64_t cursor = INITRAMFS_V1_HEADER_BYTES;
    for (uint32_t i = 0; i < nseg; i++) {
        const uint64_t end = nonempty[i].off + nonempty[i].size;
        for (uint64_t p = cursor; p < nonempty[i].off; p++) {
            if (base[p] != 0) {
                fail("non-zero padding byte between segments");
                return false;
            }
        }
        cursor = end;
    }
    for (uint64_t p = cursor; p < loaded_bytes; p++) {
        if (base[p] != 0) {
            fail("non-zero trailing bytes after segments");
            return false;
        }
    }

    // 5. inode 表
    if (h->inode_count < 1) {
        fail("inode_count < 1");
        return false;
    }
    const initramfs_inode_v1* inodes =
        reinterpret_cast<const initramfs_inode_v1*>(base + h->inode_table_off);
    const initramfs_dentry_v1* dentries =
        reinterpret_cast<const initramfs_dentry_v1*>(base + h->dentry_table_off);
    const uint64_t data_seg_end = h->data_seg_off + h->data_seg_size;

    for (uint64_t i = 0; i < h->inode_count; i++) {
        const initramfs_inode_v1& ino = inodes[i];
        if (ino.reserved != 0) {
            fail("inode reserved != 0");
            return false;
        }
        if ((ino.mode & ~(INITRAMFS_V1_S_IFMT | INITRAMFS_V1_PERM_MASK)) != 0) {
            fail("inode mode has undefined bits");
            return false;
        }
        const uint32_t type = ino.mode & INITRAMFS_V1_S_IFMT;
        if (type == INITRAMFS_V1_S_IFDIR) {
            if (ino.size != 0 || ino.data_off != 0) {
                fail("directory inode has non-zero size/data_off");
                return false;
            }
            if (ino.child_first > h->dentry_count ||
                ino.child_count > h->dentry_count - ino.child_first) {
                fail("directory child range out of bounds");
                return false;
            }
        } else if (type == INITRAMFS_V1_S_IFREG) {
            if (ino.child_first != 0 || ino.child_count != 0) {
                fail("file inode has children");
                return false;
            }
            if (ino.data_off < h->data_seg_off || ino.data_off > data_seg_end) {
                fail("file data_off out of data segment");
                return false;
            }
            if (ino.size > data_seg_end - ino.data_off) {
                fail("file data range out of data segment");
                return false;
            }
        } else {
            fail("inode type is not DIR or REG");
            return false;
        }
    }
    if ((inodes[0].mode & INITRAMFS_V1_S_IFMT) != INITRAMFS_V1_S_IFDIR) {
        fail("root inode 0 is not a directory");
        return false;
    }

    // 6. dentry 表与名字
    const uint64_t name_seg_end = h->name_seg_off + h->name_seg_size;
    for (uint64_t i = 0; i < h->dentry_count; i++) {
        const initramfs_dentry_v1& d = dentries[i];
        if (d.inode_index >= h->inode_count) {
            fail("dentry inode_index out of range");
            return false;
        }
        if (d.name_off < h->name_seg_off || d.name_off >= name_seg_end) {
            fail("dentry name_off out of name segment");
            return false;
        }
        if (!validate_name(base, d.name_off, name_seg_end, nullptr))
            return false;
    }

    // 目录 child 区间：不重叠且覆盖整张 dentry 表（各自已在表内）。
    uint64_t child_sum = 0;
    for (uint64_t i = 0; i < h->inode_count; i++) {
        const initramfs_inode_v1& ino = inodes[i];
        if ((ino.mode & INITRAMFS_V1_S_IFMT) != INITRAMFS_V1_S_IFDIR)
            continue;
        if (!add_u64(child_sum, ino.child_count, &child_sum) ||
            child_sum > h->dentry_count) {
            fail("directory child ranges do not cover dentry table");
            return false;
        }
        if (ino.child_count == 0)
            continue;
        const uint64_t a0 = ino.child_first;
        const uint64_t a1 = a0 + ino.child_count;
        for (uint64_t j = 0; j < i; j++) {
            const initramfs_inode_v1& prev = inodes[j];
            if ((prev.mode & INITRAMFS_V1_S_IFMT) != INITRAMFS_V1_S_IFDIR ||
                prev.child_count == 0)
                continue;
            const uint64_t b0 = prev.child_first;
            const uint64_t b1 = b0 + prev.child_count;
            if (a0 < b1 && b0 < a1) {
                fail("directory child ranges overlap");
                return false;
            }
        }
    }
    if (child_sum != h->dentry_count) {
        fail("directory child ranges do not cover dentry table");
        return false;
    }

    // 同父目录下名字不重复（按字节比较）。
    for (uint64_t i = 0; i < h->inode_count; i++) {
        const initramfs_inode_v1& ino = inodes[i];
        if ((ino.mode & INITRAMFS_V1_S_IFMT) != INITRAMFS_V1_S_IFDIR)
            continue;
        for (uint64_t k = 0; k < ino.child_count; k++) {
            const char* nk = reinterpret_cast<const char*>(
                base + dentries[ino.child_first + k].name_off);
            for (uint64_t j = 0; j < k; j++) {
                const char* nj = reinterpret_cast<const char*>(
                    base + dentries[ino.child_first + j].name_off);
                bool equal = true;
                for (uint64_t p = 0; ; p++) {
                    if (nk[p] != nj[p]) {
                        equal = false;
                        break;
                    }
                    if (nk[p] == '\0')
                        break;
                }
                if (equal) {
                    fail("duplicate name in directory");
                    return false;
                }
            }
        }
    }

    // 7. 树完整性：入度、可达性、无环；由于只有目录持子项且文件
    //    child_count==0，任一文件路径的所有前缀在树中必为目录。
    for (uint64_t i = 0; i < h->inode_count; i++) {
        uint64_t indeg = 0;
        for (uint64_t d = 0; d < h->dentry_count; d++) {
            if (dentries[d].inode_index == i)
                indeg++;
        }
        if (i == 0) {
            if (indeg != 0) {
                fail("root inode has incoming dentry");
                return false;
            }
        } else if (indeg != 1) {
            fail("non-root inode indegree != 1");
            return false;
        }
    }

    // 每个非根 inode 沿唯一的父 dentry 上溯，必须在 inode_count 步内到根；
    // 超过即环或不可达。无递归、无栈分配，坏数据不会死循环。
    for (uint64_t i = 1; i < h->inode_count; i++) {
        uint64_t cur = i;
        uint64_t steps = 0;
        while (cur != 0) {
            if (steps >= h->inode_count) {
                fail("cycle or unreachable inode in directory tree");
                return false;
            }
            uint64_t d_idx = 0;
            bool found_d = false;
            for (uint64_t d = 0; d < h->dentry_count; d++) {
                if (dentries[d].inode_index == cur) {
                    d_idx = d;
                    found_d = true;
                    break;
                }
            }
            if (!found_d) {
                fail("inode has no parent dentry");
                return false;
            }
            bool found_parent = false;
            for (uint64_t p = 0; p < h->inode_count; p++) {
                const initramfs_inode_v1& pi = inodes[p];
                if ((pi.mode & INITRAMFS_V1_S_IFMT) != INITRAMFS_V1_S_IFDIR ||
                    pi.child_count == 0)
                    continue;
                if (d_idx >= pi.child_first &&
                    d_idx < pi.child_first + pi.child_count) {
                    cur = p;
                    found_parent = true;
                    break;
                }
            }
            if (!found_parent) {
                fail("dentry is not owned by any directory");
                return false;
            }
            steps++;
        }
    }

    if (out_view) {
        out_view->header = h;
        out_view->inodes = inodes;
        out_view->dentries = dentries;
        out_view->image_base = base;
        out_view->loaded_bytes = loaded_bytes;
    }
    return true;
}

// v2 路径查找：从根 inode 0 按 '/' 拆段沿 dentry 匹配。
// 轻量结构边界检查（完整校验由 initramfs_validate 承担），无死循环。
uint64_t lookup_v2(const initramfs_header_v1* h, const char* path,
                   uint64_t* out_size)
{
    if (!h || !path)
        return 0;
    const uint8_t* base = reinterpret_cast<const uint8_t*>(h);
    if (h->magic != INITRAMFS_MAGIC ||
        h->version != INITRAMFS_V1_VERSION ||
        h->flags != 0 ||
        h->header_bytes != INITRAMFS_V1_HEADER_BYTES)
        return 0;
    const uint64_t image_size = h->image_size;
    if (image_size < INITRAMFS_V1_HEADER_BYTES || h->inode_count < 1)
        return 0;
    uint64_t inode_table_end = 0;
    uint64_t dentry_table_end = 0;
    uint64_t name_seg_end = 0;
    uint64_t data_seg_end = 0;
    if (!add_u64(h->inode_table_off, h->inode_table_size, &inode_table_end) ||
        !add_u64(h->dentry_table_off, h->dentry_table_size, &dentry_table_end) ||
        !add_u64(h->name_seg_off, h->name_seg_size, &name_seg_end) ||
        !add_u64(h->data_seg_off, h->data_seg_size, &data_seg_end))
        return 0;
    if (h->inode_table_off < INITRAMFS_V1_HEADER_BYTES || inode_table_end > image_size ||
        h->dentry_table_off < INITRAMFS_V1_HEADER_BYTES || dentry_table_end > image_size ||
        h->name_seg_off < INITRAMFS_V1_HEADER_BYTES || name_seg_end > image_size ||
        h->data_seg_off < INITRAMFS_V1_HEADER_BYTES || data_seg_end > image_size)
        return 0;
    uint64_t expect = 0;
    if (!mul_u64(h->inode_count, INITRAMFS_V1_INODE_BYTES, &expect) ||
        expect != h->inode_table_size)
        return 0;
    if (!mul_u64(h->dentry_count, INITRAMFS_V1_DENTRY_BYTES, &expect) ||
        expect != h->dentry_table_size)
        return 0;

    const initramfs_inode_v1* inodes =
        reinterpret_cast<const initramfs_inode_v1*>(base + h->inode_table_off);
    const initramfs_dentry_v1* dentries =
        reinterpret_cast<const initramfs_dentry_v1*>(base + h->dentry_table_off);

    if (path[0] != '/')
        return 0;
    const char* p = path;
    if (*p == '/')
        p++;
    if (*p == '\0')
        return 0;  // "/" 是目录，不是文件

    uint64_t cur_inode = 0;
    while (*p != '\0') {
        const char* seg = p;
        while (*p != '\0' && *p != '/')
            p++;
        const uint64_t seg_len = static_cast<uint64_t>(p - seg);
        if (seg_len == 0 || seg_len > 255)
            return 0;
        if (seg_len == 1 && seg[0] == '.')
            return 0;
        if (seg_len == 2 && seg[0] == '.' && seg[1] == '.')
            return 0;

        if (cur_inode >= h->inode_count)
            return 0;
        const initramfs_inode_v1& ci = inodes[cur_inode];
        if ((ci.mode & INITRAMFS_V1_S_IFMT) != INITRAMFS_V1_S_IFDIR)
            return 0;
        if (ci.child_first > h->dentry_count ||
            ci.child_count > h->dentry_count - ci.child_first)
            return 0;

        bool found = false;
        uint64_t next_inode = 0;
        for (uint64_t k = 0; k < ci.child_count; k++) {
            const initramfs_dentry_v1& d = dentries[ci.child_first + k];
            if (d.inode_index >= h->inode_count)
                return 0;
            if (d.name_off < h->name_seg_off || d.name_off >= name_seg_end)
                return 0;
            const uint8_t* np = base + d.name_off;
            const uint64_t avail = name_seg_end - d.name_off;
            bool equal = true;
            for (uint64_t j = 0; j < seg_len; j++) {
                if (j >= avail || np[j] == '\0' ||
                    np[j] != static_cast<uint8_t>(seg[j])) {
                    equal = false;
                    break;
                }
            }
            if (equal) {
                if (seg_len >= avail || np[seg_len] != '\0')
                    equal = false;
            }
            if (equal) {
                found = true;
                next_inode = d.inode_index;
                break;
            }
        }
        if (!found)
            return 0;
        cur_inode = next_inode;

        if (*p == '/') {
            p++;
            if (*p == '\0')
                return 0;  // 尾随 '/' 指向目录路径
        }
    }

    if (cur_inode >= h->inode_count)
        return 0;
    const initramfs_inode_v1& ino = inodes[cur_inode];
    if ((ino.mode & INITRAMFS_V1_S_IFMT) != INITRAMFS_V1_S_IFREG)
        return 0;
    if (ino.data_off < h->data_seg_off || ino.data_off > data_seg_end ||
        ino.size > data_seg_end - ino.data_off)
        return 0;
    if (out_size)
        *out_size = ino.size;
    return reinterpret_cast<uint64_t>(base + ino.data_off);
}

// v0 线性元数据查找（保持旧行为；用声明段大小收紧路径/数据边界）。
uint64_t lookup_v0(const initramfs_header* hdr, const char* path,
                   uint64_t* out_size)
{
    uint64_t entries_bytes = 0;
    if (!mul_u64(hdr->file_entry_count, sizeof(file_entry), &entries_bytes) ||
        entries_bytes > hdr->metadata_seg_size)
        return 0;

    const uint8_t* meta_base =
        reinterpret_cast<const uint8_t*>(hdr) + hdr->metadata_seg_offset;
    const uint8_t* data_base =
        reinterpret_cast<const uint8_t*>(hdr) + hdr->data_seg_offset;
    const file_entry* entries = reinterpret_cast<const file_entry*>(meta_base);

    for (uint64_t i = 0; i < hdr->file_entry_count; i++) {
        const uint64_t path_off = entries[i].file_path_in_metadata_offset;
        if (path_off >= hdr->metadata_seg_size)
            continue;
        const char* entry_path =
            reinterpret_cast<const char*>(meta_base + path_off);
        const uint64_t avail = hdr->metadata_seg_size - path_off;

        bool match = false;
        for (uint64_t j = 0; ; j++) {
            if (j >= avail) {
                match = false;
                break;
            }
            if (entry_path[j] != path[j]) {
                match = false;
                break;
            }
            if (entry_path[j] == '\0') {
                match = true;
                break;
            }
            if (path[j] == '\0') {
                match = false;
                break;
            }
        }

        if (match) {
            const uint64_t file_off = entries[i].file_in_dataseg_offset;
            if (file_off > hdr->data_seg_size ||
                entries[i].file_size > hdr->data_seg_size - file_off)
                return 0;
            if (out_size)
                *out_size = entries[i].file_size;
            return reinterpret_cast<uint64_t>(data_base + file_off);
        }
    }
    return 0;
}

}  // namespace

const char* initramfs_last_error()
{
    return g_last_error ? g_last_error : "";
}

bool initramfs_validate(const void* img, uint64_t loaded_bytes,
                        initramfs_format_t* out_fmt,
                        initramfs_v2_view* out_view)
{
    g_last_error = nullptr;
    if (!img) {
        fail("null image");
        return false;
    }
    const uint8_t* base = reinterpret_cast<const uint8_t*>(img);
    if (loaded_bytes < 8) {
        fail("image shorter than header");
        return false;
    }
    const uint64_t magic = load_le64(base);
    if (magic != INITRAMFS_MAGIC) {
        fail("bad magic");
        return false;
    }
    if (loaded_bytes < 16) {
        fail("image shorter than header");
        return false;
    }
    const uint64_t ver = load_le64(base + 8);
    if (ver == 0) {
        if (!validate_v0(base, loaded_bytes))
            return false;
        if (out_fmt)
            *out_fmt = INITRAMFS_FMT_V0;
        return true;
    }
    if (ver == INITRAMFS_V1_VERSION) {
        if (!validate_v2(base, loaded_bytes, out_view))
            return false;
        if (out_fmt)
            *out_fmt = INITRAMFS_FMT_V2;
        return true;
    }
    fail("unsupported version");
    return false;
}

uint64_t initramfs_lookup(const initramfs_header* hdr, const char* path,
                          uint64_t* out_size)
{
    g_last_error = nullptr;
    if (!hdr || !path) {
        fail("null argument");
        return 0;
    }
    if (hdr->magic != INITRAMFS_MAGIC) {
        fail("bad magic");
        return 0;
    }
    if (hdr->version == INITRAMFS_V1_VERSION) {
        const uint64_t r = lookup_v2(
            reinterpret_cast<const initramfs_header_v1*>(hdr), path, out_size);
        if (r == 0)
            fail("v2 lookup: not found or invalid image");
        return r;
    }
    if (hdr->version != 0) {
        fail("unsupported version");
        return 0;
    }
    const uint64_t r = lookup_v0(hdr, path, out_size);
    if (r == 0)
        fail("v0 lookup: not found");
    return r;
}
