// initramfs_parser_test.cpp — initramfs v2 解析器宿主验收（VFS 0.2.1 B6）
//
// 被测：../init/initramfs_lookup.cpp（与 init.elf / kernel.elf 同一份源）。
//   · 合法最小 v2 镜像：validate 通过、view 指针正确、普通文件/嵌套路径命中、
//     缺失路径与目录路径返回 0；
//   · 逐类坏镜像拒绝：magic/version(v0 不再兼容/未知)/flags/header_bytes/
//     image_size/checksum/截断/段越界/未对齐/重叠/表尺寸/非零填充/尾随非零/
//     inode 类型与字段/dentry 越界/名字非法/重复名/child 覆盖/树入度与环；
//   · 失败原因经 initramfs_last_error() 返回非空字符串。
//
// 纯宿主测试：解析器不依赖内核堆/打印/页表，不需要任何内核桩。

#include "init/initramfs_lookup.h"
#include "initramfs/fs_format_v2.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::printf("  [FAIL] %s:%d: ", __FILE__, __LINE__);               \
            std::printf(__VA_ARGS__);                                          \
            std::printf("\n");                                                 \
            ++g_failures;                                                      \
        }                                                                      \
    } while (0)

uint64_t fnv1a64_with_zero_checksum(const std::vector<uint8_t>& img)
{
    const uint64_t ck_off = offsetof(initramfs_header_v1, checksum);
    uint64_t hash = INITRAMFS_V1_FNV1A64_OFFSET_BASIS;
    for (uint64_t i = 0; i < img.size(); ++i) {
        uint8_t b = img[i];
        if (i >= ck_off && i < ck_off + 8) b = 0;
        hash ^= static_cast<uint64_t>(b);
        hash *= INITRAMFS_V1_FNV1A64_PRIME;
    }
    return hash;
}

void refresh_checksum(std::vector<uint8_t>& img)
{
    auto* h = reinterpret_cast<initramfs_header_v1*>(img.data());
    h->image_size = img.size();
    h->checksum = 0;
    h->checksum = fnv1a64_with_zero_checksum(img);
}

struct fixture_layout {
    static constexpr uint64_t kHeader = 128;
    static constexpr uint64_t kInodeOff = kHeader;       // 4 inodes * 48 = 192
    static constexpr uint64_t kDentryOff = 320;          // 3 dentries * 16 = 48
    static constexpr uint64_t kNameOff = 368;            // "dir\0f\0hello\0" = 12
    static constexpr uint64_t kDataOff = 384;            // 8-byte aligned
    static constexpr uint64_t kNestedOff = kDataOff;     // "nested" (6)
    static constexpr uint64_t kHelloOff = kDataOff + 6;  // "abc" (3)
    static constexpr uint64_t kImageBytes = kHelloOff + 3;
};

// 最小合法 v2 镜像：
//   /dir/f  -> "nested"
//   /hello  -> "abc"
std::vector<uint8_t> make_valid_image()
{
    std::vector<uint8_t> img(fixture_layout::kImageBytes, 0);
    auto* h = reinterpret_cast<initramfs_header_v1*>(img.data());
    h->magic             = INITRAMFS_MAGIC;
    h->version           = INITRAMFS_V1_VERSION;
    h->flags             = 0;
    h->header_bytes      = INITRAMFS_V1_HEADER_BYTES;
    h->image_size        = img.size();
    h->checksum          = 0;
    h->inode_count       = 4;
    h->inode_table_off   = fixture_layout::kInodeOff;
    h->inode_table_size  = 4 * INITRAMFS_V1_INODE_BYTES;
    h->dentry_count      = 3;
    h->dentry_table_off  = fixture_layout::kDentryOff;
    h->dentry_table_size = 3 * INITRAMFS_V1_DENTRY_BYTES;
    h->name_seg_off      = fixture_layout::kNameOff;
    h->name_seg_size     = 12;
    h->data_seg_off      = fixture_layout::kDataOff;
    h->data_seg_size     = 9;

    auto* inodes = reinterpret_cast<initramfs_inode_v1*>(
        img.data() + fixture_layout::kInodeOff);
    // inode 0：根目录，子项 dentry[0..2)
    inodes[0].mode        = INITRAMFS_V1_S_IFDIR | 0755;
    inodes[0].child_first = 0;
    inodes[0].child_count = 2;
    // inode 1：/dir，子项 dentry[2..3)
    inodes[1].mode        = INITRAMFS_V1_S_IFDIR | 0755;
    inodes[1].child_first = 2;
    inodes[1].child_count = 1;
    // inode 2：/dir/f
    inodes[2].mode     = INITRAMFS_V1_S_IFREG | 0644;
    inodes[2].size     = 6;
    inodes[2].data_off = fixture_layout::kNestedOff;
    // inode 3：/hello
    inodes[3].mode     = INITRAMFS_V1_S_IFREG | 0644;
    inodes[3].size     = 3;
    inodes[3].data_off = fixture_layout::kHelloOff;

    auto* dentries = reinterpret_cast<initramfs_dentry_v1*>(
        img.data() + fixture_layout::kDentryOff);
    // 根目录子项 dentry[0..2) = {"dir", "hello"}；/dir 子项 dentry[2..3) = {"f"}。
    dentries[0].name_off    = fixture_layout::kNameOff + 0;   // "dir"
    dentries[0].inode_index = 1;
    dentries[1].name_off    = fixture_layout::kNameOff + 6;   // "hello"
    dentries[1].inode_index = 3;
    dentries[2].name_off    = fixture_layout::kNameOff + 4;   // "f"
    dentries[2].inode_index = 2;

    const char names[] = "dir\0f\0hello\0";
    std::memcpy(img.data() + fixture_layout::kNameOff, names, sizeof(names) - 1);
    std::memcpy(img.data() + fixture_layout::kNestedOff, "nested", 6);
    std::memcpy(img.data() + fixture_layout::kHelloOff, "abc", 3);

    refresh_checksum(img);
    return img;
}

void expect_bad(const char* label, const std::vector<uint8_t>& img,
                uint64_t loaded_bytes = ~uint64_t(0))
{
    const uint64_t n = (loaded_bytes == ~uint64_t(0))
                           ? img.size() : loaded_bytes;
    const bool ok = initramfs_validate(img.data(), n);
    const char* err = initramfs_last_error();
    if (ok) {
        std::printf("  [FAIL] %s: expected rejection, got accept\n", label);
        ++g_failures;
        return;
    }
    if (!err || err[0] == '\0') {
        std::printf("  [FAIL] %s: rejected but error string is empty\n", label);
        ++g_failures;
        return;
    }
    std::printf("  [ok] %-32s -> %s\n", label, err);
}

void test_valid()
{
    std::printf("[valid image]\n");
    std::vector<uint8_t> img = make_valid_image();
    CHECK(img.size() == fixture_layout::kImageBytes, "fixture size");

    initramfs_v2_view view{};
    CHECK(initramfs_validate(img.data(), img.size(), &view),
          "validate failed: %s", initramfs_last_error());
    CHECK(initramfs_last_error()[0] == '\0', "success leaves empty error");
    CHECK(view.header != nullptr && view.header->inode_count == 4, "view header");
    CHECK(view.inodes != nullptr && view.dentries != nullptr, "view tables");
    CHECK(view.image_base == img.data(), "view image_base");
    CHECK(view.loaded_bytes == img.size(), "view loaded_bytes");

    const auto* hdr = reinterpret_cast<const initramfs_header_v1*>(img.data());
    uint64_t size = 0;

    uint64_t va = initramfs_lookup(hdr, "/hello", &size);
    CHECK(va == reinterpret_cast<uint64_t>(img.data() + fixture_layout::kHelloOff),
          "lookup /hello address");
    CHECK(size == 3, "lookup /hello size=%llu", (unsigned long long)size);
    if (va != 0) CHECK(std::memcmp(reinterpret_cast<const void*>(va), "abc", 3) == 0,
                       "lookup /hello content");

    size = 0;
    va = initramfs_lookup(hdr, "/dir/f", &size);
    CHECK(va == reinterpret_cast<uint64_t>(img.data() + fixture_layout::kNestedOff),
          "lookup /dir/f address");
    CHECK(size == 6, "lookup /dir/f size=%llu", (unsigned long long)size);
    if (va != 0) CHECK(std::memcmp(reinterpret_cast<const void*>(va), "nested", 6) == 0,
                       "lookup /dir/f content");

    // 目录路径 / 缺失路径 / 非规范路径一律返回 0，错误串非空。
    const char* misses[] = {"/dir", "/", "/missing", "/dir/", "/hello/x", "hello", "/hello/"};
    for (const char* p : misses) {
        size = 12345;
        va = initramfs_lookup(hdr, p, &size);
        CHECK(va == 0, "lookup %s should miss", p);
        CHECK(initramfs_last_error()[0] != '\0', "lookup %s error non-empty", p);
    }
    CHECK(initramfs_lookup(nullptr, "/hello", &size) == 0, "null hdr");
    CHECK(initramfs_last_error()[0] != '\0', "null hdr error non-empty");

    // v0 version 在 lookup 入口也被直接拒绝。
    std::vector<uint8_t> v0 = make_valid_image();
    reinterpret_cast<initramfs_header_v1*>(v0.data())->version = 0;
    CHECK(initramfs_lookup(reinterpret_cast<const initramfs_header_v1*>(v0.data()),
                           "/hello", &size) == 0,
          "lookup rejects version 0");
    CHECK(initramfs_last_error()[0] != '\0', "v0 lookup error non-empty");
}

void test_bad_images()
{
    std::printf("[bad images]\n");
    const std::vector<uint8_t> base = make_valid_image();

    {
        auto img = base;
        reinterpret_cast<initramfs_header_v1*>(img.data())->magic ^= 1;
        expect_bad("bad magic", img);
    }
    {
        auto img = base;
        reinterpret_cast<initramfs_header_v1*>(img.data())->version = 0;
        refresh_checksum(img);
        expect_bad("version == 0 (v0 retired)", img);
    }
    {
        auto img = base;
        reinterpret_cast<initramfs_header_v1*>(img.data())->version = 2;
        refresh_checksum(img);
        expect_bad("unknown version", img);
    }
    {
        auto img = base;
        reinterpret_cast<initramfs_header_v1*>(img.data())->flags = 1;
        refresh_checksum(img);
        expect_bad("flags != 0", img);
    }
    {
        auto img = base;
        reinterpret_cast<initramfs_header_v1*>(img.data())->header_bytes = 64;
        refresh_checksum(img);
        expect_bad("header_bytes != 128", img);
    }
    {
        auto img = base;
        reinterpret_cast<initramfs_header_v1*>(img.data())->image_size += 1;
        expect_bad("image_size != loaded_bytes", img);
    }
    {
        auto img = base;
        img.back() ^= 0x01;
        expect_bad("checksum mismatch", img);
    }
    {
        expect_bad("truncated header", base, 64);
        expect_bad("zero length", base, 0);
    }
    {
        auto img = base;
        reinterpret_cast<initramfs_header_v1*>(img.data())->name_seg_off += 1;
        refresh_checksum(img);
        expect_bad("segment misaligned", img);
    }
    {
        auto img = base;
        auto* h = reinterpret_cast<initramfs_header_v1*>(img.data());
        h->data_seg_size = img.size();
        refresh_checksum(img);
        expect_bad("segment exceeds bounds", img);
    }
    {
        auto img = base;
        auto* h = reinterpret_cast<initramfs_header_v1*>(img.data());
        h->dentry_table_off = h->inode_table_off;
        refresh_checksum(img);
        expect_bad("segments overlap", img);
    }
    {
        auto img = base;
        auto* h = reinterpret_cast<initramfs_header_v1*>(img.data());
        h->inode_table_size -= INITRAMFS_V1_INODE_BYTES;
        refresh_checksum(img);
        expect_bad("inode_table_size mismatch", img);
    }
    {
        auto img = base;
        auto* h = reinterpret_cast<initramfs_header_v1*>(img.data());
        h->dentry_table_size -= INITRAMFS_V1_DENTRY_BYTES;
        refresh_checksum(img);
        expect_bad("dentry_table_size mismatch", img);
    }
    {
        auto img = base;
        img[fixture_layout::kNameOff + 12] = 0xAA;  // name 段尾到 data 段的填充
        refresh_checksum(img);
        expect_bad("non-zero inter-segment padding", img);
    }
    {
        auto img = base;
        img.push_back(0x01);  // 镜像尾部多一个非零字节
        refresh_checksum(img);
        expect_bad("non-zero trailing byte", img);
    }
    {
        auto img = base;
        auto* inodes = reinterpret_cast<initramfs_inode_v1*>(
            img.data() + fixture_layout::kInodeOff);
        inodes[0].reserved = 1;
        refresh_checksum(img);
        expect_bad("inode reserved != 0", img);
    }
    {
        auto img = base;
        auto* inodes = reinterpret_cast<initramfs_inode_v1*>(
            img.data() + fixture_layout::kInodeOff);
        inodes[1].mode = INITRAMFS_V1_S_IFDIR | 0755 | 0x10000u;
        refresh_checksum(img);
        expect_bad("inode mode undefined bits", img);
    }
    {
        auto img = base;
        auto* inodes = reinterpret_cast<initramfs_inode_v1*>(
            img.data() + fixture_layout::kInodeOff);
        inodes[2].mode = 0120000u | 0777u;  // symlink 不是 DIR/REG
        refresh_checksum(img);
        expect_bad("inode invalid type", img);
    }
    {
        auto img = base;
        auto* inodes = reinterpret_cast<initramfs_inode_v1*>(
            img.data() + fixture_layout::kInodeOff);
        inodes[1].size = 1;
        refresh_checksum(img);
        expect_bad("directory size != 0", img);
    }
    {
        auto img = base;
        auto* inodes = reinterpret_cast<initramfs_inode_v1*>(
            img.data() + fixture_layout::kInodeOff);
        inodes[3].data_off = fixture_layout::kDataOff + 9;
        refresh_checksum(img);
        expect_bad("file data out of data segment", img);
    }
    {
        auto img = base;
        auto* inodes = reinterpret_cast<initramfs_inode_v1*>(
            img.data() + fixture_layout::kInodeOff);
        inodes[1].child_first = 0;
        inodes[1].child_count = 0;
        refresh_checksum(img);
        expect_bad("dir child ranges miss dentries", img);
    }
    {
        auto img = base;
        auto* dentries = reinterpret_cast<initramfs_dentry_v1*>(
            img.data() + fixture_layout::kDentryOff);
        dentries[2].inode_index = 99;
        refresh_checksum(img);
        expect_bad("dentry inode_index out of range", img);
    }
    {
        auto img = base;
        // name 段内所有字节都非 NUL（段本身大小不变，不触发填充/越界检查）
        for (uint64_t i = 0; i < 12; ++i)
            img[fixture_layout::kNameOff + i] = 'a';
        refresh_checksum(img);
        expect_bad("dentry name missing NUL", img);
    }
    {
        auto img = base;
        img[fixture_layout::kNameOff + 0] = '.';
        img[fixture_layout::kNameOff + 1] = '\0';
        refresh_checksum(img);
        expect_bad("dentry name '.'", img);
    }
    {
        auto img = base;
        auto* dentries = reinterpret_cast<initramfs_dentry_v1*>(
            img.data() + fixture_layout::kDentryOff);
        dentries[1].name_off = dentries[0].name_off;  // 根下两个 "dir"
        refresh_checksum(img);
        expect_bad("duplicate name in directory", img);
    }
    {
        auto img = base;
        auto* dentries = reinterpret_cast<initramfs_dentry_v1*>(
            img.data() + fixture_layout::kDentryOff);
        dentries[2].inode_index = 0;  // 根 inode 出现入边
        refresh_checksum(img);
        expect_bad("root inode has incoming dentry", img);
    }
    {
        auto img = base;
        auto* dentries = reinterpret_cast<initramfs_dentry_v1*>(
            img.data() + fixture_layout::kDentryOff);
        dentries[2].inode_index = 1;  // 目录自指：入度 2 / 孤儿 / 环
        refresh_checksum(img);
        expect_bad("inode indegree/cycle", img);
    }
}

}  // namespace

int main()
{
    test_valid();
    test_bad_images();
    if (g_failures != 0) {
        std::printf("initramfs_parser_test: FAIL (%d failures)\n", g_failures);
        return 1;
    }
    std::printf("initramfs_parser_test: OK\n");
    return 0;
}
