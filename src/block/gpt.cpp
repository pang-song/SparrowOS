/**
 * gpt.cpp — kblk 世界的 GPT 只读解析（头 + 项数组，流式 CRC）
 *
 * 与 init 侧 gpt.cpp 同一套盘上语义（见 gpt.h 文件头），差异只在世界方言：
 *   · 设备入口是 kblk::block_device（同步 read），不接 blk::device；
 *   · 临时缓冲自己向 FreePagesAllocator 要（16 KiB / 整页对齐，天然满足
 *     limits.dma_alignment），地址经 PHYACC_VA 主窗口直映射访问；
 *   · 每次 read 都检查 kblk::status，失败立刻上抛。
 *
 * 项数组一定流式读：16 KiB 只是常见布局（128×128B），规范允许更大；
 * 缓冲大小恒为 16 KiB，按「逻辑块数」切片推进，最大项数组也不会读爆。
 */
#include "abi/base_types.h"
#include "gpt.h"

#include "util/crc32.h"
#include "memory/FreePagesAllocator.h"
#include "memory/phyaddr_accessor.h"
#include "memory/main_phyaddr_access_window.h"   // PHYACC_VA

namespace kblk {
namespace gpt {

namespace {

constexpr u64 kScratchBytes = 0x4000;   ///< 16 KiB 临时缓冲（流式窗口）
constexpr u8  kSignature[8] = { 'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T' };
constexpr u32 kRevision10   = 0x00010000u;

u32 rd32(const u8* p)
{
    return static_cast<u32>(p[0]) |
           (static_cast<u32>(p[1]) << 8) |
           (static_cast<u32>(p[2]) << 16) |
           (static_cast<u32>(p[3]) << 24);
}

u64 rd64(const u8* p)
{
    return static_cast<u64>(rd32(p)) |
           (static_cast<u64>(rd32(p + 4)) << 32);
}

bool all_zero(const u8* p, u32 n)
{
    for (u32 i = 0; i < n; ++i) {
        if (p[i] != 0) return false;
    }
    return true;
}

/// 解析一项；空项或几何越界返回 false（空项不算错误）。
bool fill_entry(const u8* p, entry& e, u32 index, u64 dev_lbas)
{
    if (all_zero(p, 16)) return false;

    const u64 first = rd64(p + 32);
    const u64 last  = rd64(p + 40);
    if (first > last || last >= dev_lbas) return false;

    for (u32 i = 0; i < 16; ++i) {
        e.type_guid[i] = p[i];
        e.part_guid[i] = p[16 + i];
    }
    e.first_lba = first;
    e.last_lba  = last;
    e.index     = index;
    detail::utf16le_to_utf8(p + 56, 72, e.name, NAME_BYTES);
    return true;
}

} // namespace

bool parse(block_device& dev, table& out, status& st)
{
    out = table{};
    st = status::ok;

    auto fail = [&](status s, const char* why) {
        out.why = why;
        st = s;
        return false;
    };

    // GPT 只在整盘坐标系里有意义：分区窗口（start != 0）直接拒绝。
    if (!dev.bound() || dev.start_lba() != 0) {
        return fail(status::bad_param, "window is not a whole disk");
    }
    gendisk* d = dev.disk();
    const limits& lim = d->get_limits();
    const u32 lbs = lim.logical_block_size;
    const u64 dev_lbas = d->capacity_lbas();
    if (lbs == 0 || dev_lbas == 0) return fail(status::not_ready, "gendisk not ready");
    if (lbs > kScratchBytes) return fail(status::bad_param, "logical block > scratch");
    if (dev_lbas < 3) return fail(status::bad_param, "disk too small for GPT");

    phyaddr_t pa = 0;
    int alloc_rc = FreePagesAllocator::alloc(kScratchBytes, BUDDY_ALLOC_DEFAULT_FLAG, page_state_t::kernel_pinned, &pa);
    if (pa == 0 || alloc_rc < 0) {
        return fail(status::no_resource, "scratch page alloc failed");
    }
    struct scratch_guard {
        phyaddr_t pa;
        ~scratch_guard() { (void)FreePagesAllocator::free(pa, kScratchBytes); }
    } guard{pa};

    u8* buf = reinterpret_cast<u8*>(PHYACC_VA(pa));

    // ── ① GPT 头：设备 LBA1，读 1 个逻辑块（4Kn 盘自然拿到 4096B）────────
    status rs = dev.read(1, 1, pbuf_t{pa, lbs});
    if (rs != status::ok) return fail(rs, "read GPT header failed");

    for (u32 i = 0; i < 8; ++i) {
        if (buf[i] != kSignature[i]) return fail(status::io_error, "no GPT signature at LBA1");
    }
    const u32 header_size = rd32(buf + 12);
    if (rd32(buf + 8) != kRevision10 ||
        header_size < HEADER_MIN_BYTES || header_size > lbs) {
        return fail(status::bad_param, "bad GPT revision/header_size");
    }

    // CRC 字段按 0 喂：分三段更新（前 16B + 4 个零 + 余下），不改写 DMA 缓冲。
    static const u8 kZeroCrc[4] = { 0, 0, 0, 0 };
    u32 state = crc32::begin();
    state = crc32::update(state, buf, 16);
    state = crc32::update(state, kZeroCrc, 4);
    state = crc32::update(state, buf + 20, header_size - 20);
    if (crc32::finish(state) != rd32(buf + 16)) {
        return fail(status::io_error, "GPT header CRC32 mismatch");
    }

    const u64 entry_lba = rd64(buf + 72);
    const u32 total     = rd32(buf + 80);
    const u32 esz       = rd32(buf + 84);
    const u32 array_crc = rd32(buf + 88);

    if (total == 0 || total > ENTRY_MAX_COUNT) {
        return fail(status::bad_param, "num_partition_entries out of range");
    }
    if (esz < 128 || esz > ENTRY_MAX_BYTES || (esz % 128) != 0) {
        return fail(status::bad_param, "size_of_partition_entry invalid");
    }
    const u64 array_bytes = static_cast<u64>(total) * esz;
    u64 array_blocks = (array_bytes + lbs - 1) / lbs;
    if (entry_lba < 2 || entry_lba >= dev_lbas ||
        array_blocks > dev_lbas - entry_lba) {
        return fail(status::bad_param, "partition array LBA out of range");
    }

    out.total = total;

    // ── ② 项数组：按逻辑块流式读，边读边算 CRC、边收集前 MAX_ENTRIES 项 ──
    const u64 max_blocks = kScratchBytes / lbs;
    u8 carry[ENTRY_MAX_BYTES];
    u32 carry_len = 0;
    u32 index = 0;
    u64 remaining = array_bytes;
    u64 lba = entry_lba;
    state = crc32::begin();

    while (remaining != 0) {
        u64 blocks = (remaining + lbs - 1) / lbs;
        if (blocks > max_blocks) blocks = max_blocks;

        rs = dev.read(lba, blocks, pbuf_t{pa, blocks * lbs});
        if (rs != status::ok) return fail(rs, "read partition array failed");

        u64 take = blocks * lbs;
        if (take > remaining) take = remaining;
        state = crc32::update(state, buf, take);

        u64 off = 0;
        while (off < take) {
            while (carry_len < esz && off < take) carry[carry_len++] = buf[off++];
            if (carry_len < esz) break;          // 半个条目留到下一块

            ++index;
            entry e{};
            if (fill_entry(carry, e, index, dev_lbas) && out.count < MAX_ENTRIES) {
                out.entries[out.count++] = e;
            }
            carry_len = 0;
        }

        remaining -= take;
        lba += blocks;
    }

    if (crc32::finish(state) != array_crc) {
        return fail(status::io_error, "partition array CRC32 mismatch");
    }
    return true;
}

} // namespace gpt
} // namespace kblk
