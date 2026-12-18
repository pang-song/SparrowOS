/**
 * gpt_volume_host_test.cpp — 512e / 4Kn 下的 GPT + partition_device + 认卷降级链
 *
 * 宿主单测（g++，不链内核）：
 *   · 合成 GPT（合法头 + 1 个分区）→ gpt::read_table 字段正确；
 *   · fake_device 按 NVMe 的 dma_alignment 契约拒绝未对齐长度 —— 专门盯
 *     512e（LBS=512, MPS=4096）下“只读 1 个 LBA”这类 4K 假设；
 *   · rfs_volume::find_in_device 先整盘后 GPT，命中的 partition_device
 *     透传相对 LBA 正确；
 *   · 项数组 CRC 翻一位 → bad_crc，不命中；
 *   · 分区越界读不碰父设备；分区套分区 bind 失败。
 *
 * 构建（与 m1_accept 的 readback 工具同风格）：
 *   g++ -std=c++23 -g -O0 -I src/include \
 *       tests/host/gpt_volume_host_test.cpp \
 *       src/init/core_hardwares/gpt.cpp \
 *       src/init/core_hardwares/partition_device.cpp \
 *       src/init/ravenfs/rfs_volume.cpp \
 *       src/utils/crc32.cpp src/utils/uuid.cpp \
 *       -o /tmp/opencode/gpt_volume_host_test
 */
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <cstdarg>
#include <vector>

#include "init/ravenfs/rfs_volume.h"
#include "util/crc32.h"
#include <ravenfs/disk_struct_v2.0.h>

// 测试桩：rfs_volume 只用到 platform_log；真实世界由 rfs_platform_*.cpp 提供。
namespace rfs {
void platform_log(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    std::fputc('\n', stderr);
    va_end(ap);
}
} // namespace rfs

namespace {

uint64_t g_checks = 0;
uint64_t g_failures = 0;

void check(bool ok, const char* what)
{
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL: %s\n", what);
    }
}

class fake_dev final : public blk::device {
public:
    fake_dev(uint32_t lbs, uint64_t blocks, uint32_t dma)
        : lbs_(lbs), blocks_(blocks), dma_(dma), data_(lbs * blocks, 0) {}

    const char* name() const override { return "fake0"; }
    uint32_t logical_block_size() const override { return lbs_; }
    uint64_t block_count() const override { return blocks_; }
    uint32_t dma_alignment() const override { return dma_; }
    uint64_t max_transfer_bytes() const override { return 1 << 20; }
    bool flush_supported() const override { return true; }
    bool discard_supported() const override { return true; }

    blk::result read(uint64_t lba, uint64_t count, uint64_t pa) override
    {
        ++reads;
        if (count == 0) return {};
        if (lba >= blocks_ || count > blocks_ - lba) {
            return blk::status::out_of_range;
        }
        if ((count * lbs_) % dma_ != 0) {
            ++bad_len;
            return blk::status::bad_param;
        }
        std::memcpy(reinterpret_cast<void*>(pa),
                    data_.data() + lba * lbs_, count * lbs_);
        return {};
    }

    blk::result write(uint64_t lba, uint64_t count, uint64_t pa) override
    {
        ++writes;
        if (count == 0) return {};
        if (lba >= blocks_ || count > blocks_ - lba) {
            return blk::status::out_of_range;
        }
        if ((count * lbs_) % dma_ != 0) {
            ++bad_len;
            return blk::status::bad_param;
        }
        std::memcpy(data_.data() + lba * lbs_,
                    reinterpret_cast<const void*>(pa), count * lbs_);
        return {};
    }

    blk::result flush() override { return {}; }
    blk::result discard(uint64_t, uint64_t) override { return {}; }
    blk::result write_zeroes(uint64_t, uint64_t) override { return {}; }

    std::vector<uint8_t> data_;
    int reads = 0;
    int writes = 0;
    int bad_len = 0;

private:
    uint32_t lbs_;
    uint64_t blocks_;
    uint32_t dma_;
};

void put16(uint8_t* p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
}

void put32(uint8_t* p, uint32_t v)
{
    for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}

void put64(uint8_t* p, uint64_t v)
{
    for (int i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}

void write_superblock(uint8_t* p, const uint8_t want[16],
                      uint64_t total_blocks, uint64_t world_base_lba)
{
    auto* sb = reinterpret_cast<RavenSuperblock*>(p);
    std::memset(sb, 0, sizeof(*sb));
    sb->magic[0] = RFS_SB_MAGIC_W0;
    sb->version = RAVENFS_VERSION;
    std::memcpy(sb->uuid, want, 16);
    sb->total_blocks = total_blocks;
    sb->world_base_lba = world_base_lba;
}

void build_gpt(fake_dev& d, uint64_t first_lba, uint64_t last_lba)
{
    const uint64_t lbs = d.logical_block_size();
    uint8_t* h = d.data_.data() + lbs * 1;
    std::memset(h, 0, 92);
    std::memcpy(h, "EFI PART", 8);
    put32(h + 8, 0x00010000u);      // revision 1.0
    put32(h + 12, 92);              // header_size
    put32(h + 16, 0);               // header_crc（稍后填）
    put64(h + 24, 1);               // my_lba
    put64(h + 32, 0);               // alternate_lba（本测试不校验）
    put64(h + 40, 34);              // first_usable
    put64(h + 48, d.block_count() - 34);
    put64(h + 56, 0x1122334455667788ull); // disk guid
    put64(h + 72, 2);               // partition_entry_lba
    put32(h + 80, 128);             // number_of_partition_entries
    put32(h + 84, 128);             // size_of_partition_entry
    put32(h + 88, 0);               // entry array crc（稍后填）

    uint8_t* arr = d.data_.data() + lbs * 2;
    std::memset(arr, 0, 128 * 128);
    uint8_t* e = arr + 4 * 128;     // GPT 项序号 5
    e[0] = 0xAA; e[15] = 0x55;      // type GUID
    e[16] = 0x11; e[31] = 0x22;     // part GUID
    put64(e + 32, first_lba);
    put64(e + 40, last_lba);
    const char* name = "rfs";
    for (int i = 0; name[i] != '\0'; ++i) put16(e + 56 + 2 * i,
                                                static_cast<uint8_t>(name[i]));

    put32(h + 88, crc32::compute(arr, 128 * 128));
    put32(h + 16, crc32::compute(h, 92));
}

struct fixture {
    explicit fixture(uint32_t lbs) : dev(lbs, 16384, 4096) {}

    fake_dev dev;
};

bool run_whole(uint32_t lbs)
{
    const uint8_t want[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    fixture f(lbs);
    write_superblock(f.dev.data_.data(), want, 1000, 4096 / lbs);

    void* raw = std::aligned_alloc(4096, 65536);
    const rfs_volume::scratch scratch{ raw, reinterpret_cast<uint64_t>(raw), 65536 };
    static blk::partition_device parts[gpt::MAX_ENTRIES];

    rfs_volume::match m{};
    blk::device* hit = rfs_volume::find_in_device(
        f.dev, want, scratch, parts, gpt::MAX_ENTRIES, &m);

    check(hit == &f.dev, "whole: hit is raw device");
    check(!m.via_gpt && m.part_index == 0, "whole: not via GPT");
    check(m.sb_block_size == lbs, "whole: lbs passthrough");
    check(m.sb_world_base_lba == 4096 / lbs, "whole: world_base_lba");
    check(f.dev.bad_len == 0, "whole: no unaligned read");

    std::free(raw);
    return hit == &f.dev;
}

bool run_gpt(uint32_t lbs)
{
    const uint8_t want[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    fixture f(lbs);
    build_gpt(f.dev, 2048, 4095);
    write_superblock(f.dev.data_.data() + 2048 * lbs, want, 1000, 4096 / lbs);

    void* raw = std::aligned_alloc(4096, 65536);
    const rfs_volume::scratch scratch{ raw, reinterpret_cast<uint64_t>(raw), 65536 };
    static blk::partition_device parts[gpt::MAX_ENTRIES];

    rfs_volume::match m{};
    blk::device* hit = rfs_volume::find_in_device(
        f.dev, want, scratch, parts, gpt::MAX_ENTRIES, &m);

    check(hit != nullptr, "gpt: hit");
    check(m.via_gpt, "gpt: via GPT");
    check(m.part_index == 5, "gpt: entry index 5");
    check(m.sb_block_size == lbs, "gpt: lbs passthrough");
    check(m.sb_world_base_lba == 4096 / lbs, "gpt: world_base_lba");
    check(f.dev.bad_len == 0, "gpt: no unaligned read");
    check(hit != nullptr && hit->kind() == blk::device_kind::partition,
          "gpt: hit is partition view");

    if (hit != nullptr) {
        blk::partition_device* p = static_cast<blk::partition_device*>(hit);
        check(p->first_lba() == 2048 && p->last_lba() == 4095,
              "gpt: partition geometry");
        check(p->block_count() == 2048, "gpt: partition block count");

        // 分区内 LBA0 = 父设备 LBA2048；读 8 个 512B 块 = 4096B（对齐）。
        std::vector<uint8_t> out(lbs * 8, 0);
        blk::result r = p->read(0, 8, reinterpret_cast<uint64_t>(out.data()));
        check(r.ok(), "gpt: partition read ok");
        check(out[0] == f.dev.data_[2048 * lbs] &&
              out[7] == f.dev.data_[2048 * lbs + 7],
              "gpt: partition read offset");

        // 越界必须先拒绝，父设备一次读都不许多。
        const int before_bad = f.dev.reads;
        r = p->read(2047, 2, reinterpret_cast<uint64_t>(out.data()));
        check(r.code == blk::status::out_of_range, "gpt: out of range");
        check(f.dev.reads == before_bad, "gpt: out of range touches no parent IO");

        // 分区套分区：bind 必须失败。
        blk::partition_device nested;
        check(!nested.bind(*p, 0, 7, "bad", nullptr, nullptr),
              "gpt: nested partition rejected");
    }

    std::free(raw);
    return hit != nullptr;
}

bool run_bad_crc(uint32_t lbs)
{
    const uint8_t want[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    fixture f(lbs);
    build_gpt(f.dev, 2048, 4095);
    write_superblock(f.dev.data_.data() + 2048 * lbs, want, 1000, 4096 / lbs);

    // 翻项数组的一位：头 CRC 仍合法，项数组 CRC 必须被抓到。
    f.dev.data_[lbs * 2 + 3] ^= 0xFF;

    void* raw = std::aligned_alloc(4096, 65536);
    const rfs_volume::scratch scratch{ raw, reinterpret_cast<uint64_t>(raw), 65536 };
    static blk::partition_device parts[gpt::MAX_ENTRIES];

    rfs_volume::match m{};
    blk::device* hit = rfs_volume::find_in_device(
        f.dev, want, scratch, parts, gpt::MAX_ENTRIES, &m);
    check(hit == nullptr, "bad_crc: no match");
    check(f.dev.bad_len == 0, "bad_crc: no unaligned read");

    std::free(raw);
    return hit == nullptr;
}

} // namespace

int main()
{
    for (uint32_t lbs : { 512u, 4096u }) {
        run_whole(lbs);
        run_gpt(lbs);
        run_bad_crc(lbs);
    }

    std::printf("%llu checks, %llu failures\n",
                (unsigned long long)g_checks,
                (unsigned long long)g_failures);
    std::printf(g_failures == 0 ? "PASS\n" : "FAIL\n");
    return g_failures == 0 ? 0 : 1;
}
