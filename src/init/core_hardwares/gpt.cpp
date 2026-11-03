/**
 * gpt.cpp — GPT 只读解析（头 + 项数组，流式 CRC）
 *
 * 盘上布局（UEFI 2.x）：
 *   LBA0       保护 MBR（本解析器不看）
 *   LBA1       GPT 头（92B 起，header_size 给出实际长度）
 *   entry_lba  项数组（number_of_partition_entries × size_of_partition_entry）
 *
 * 为什么流式：
 *   常见布局是 128 项 × 128B = 16KiB，塞得进 64KiB 临时缓冲；但规范允许更大的
 *   项数组。与其“缓冲不够就放弃”，不如按逻辑块读、边读边算 CRC，并只把前
 *   MAX_ENTRIES 个非空项留在 table 里。缓冲最小只需要一个逻辑块。
 *
 * 端序：
 *   GPT 全部小端。x86_64 原生小端，但这里仍按字节显式拼接，避免以后把代码
 *   搬到宿主大端测试环境时静默出错，也避免对未对齐指针做 u64 解引用。
 */
#include "init/core_hardwares/gpt.h"

#include "util/crc32.h"

namespace gpt {

namespace {

constexpr uint8_t  SIGNATURE[8] = { 'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T' };
constexpr uint32_t REVISION_1_0 = 0x00010000u;

uint16_t rd16(const uint8_t* p)
{
    return static_cast<uint16_t>(p[0]) |
           (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t rd32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t rd64(const uint8_t* p)
{
    return static_cast<uint64_t>(rd32(p)) |
           (static_cast<uint64_t>(rd32(p + 4)) << 32);
}

bool all_zero(const uint8_t* p, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i) {
        if (p[i] != 0) return false;
    }
    return true;
}

void copy_bytes(uint8_t* dst, const uint8_t* src, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i) dst[i] = src[i];
}

/**
 * UTF-16LE → UTF-8，截断到 cap-1 字节并 NUL 结尾。
 *
 * 只用于日志。孤立代理项用 U+FFFD 替换，不因为名字坏掉就丢弃整个分区。
 */
void utf16le_to_utf8(const uint8_t* raw, uint32_t raw_bytes,
                     char* out, uint32_t cap)
{
    if (out == nullptr || cap == 0) return;

    uint32_t o = 0;
    const uint32_t units = raw_bytes / 2u;

    auto put = [&](uint32_t cp) {
        uint8_t buf[4];
        uint32_t n = 0;
        if (cp <= 0x7Fu) {
            buf[n++] = static_cast<uint8_t>(cp);
        } else if (cp <= 0x7FFu) {
            buf[n++] = static_cast<uint8_t>(0xC0u | (cp >> 6));
            buf[n++] = static_cast<uint8_t>(0x80u | (cp & 0x3Fu));
        } else if (cp <= 0xFFFFu) {
            buf[n++] = static_cast<uint8_t>(0xE0u | (cp >> 12));
            buf[n++] = static_cast<uint8_t>(0x80u | ((cp >> 6) & 0x3Fu));
            buf[n++] = static_cast<uint8_t>(0x80u | (cp & 0x3Fu));
        } else {
            buf[n++] = static_cast<uint8_t>(0xF0u | (cp >> 18));
            buf[n++] = static_cast<uint8_t>(0x80u | ((cp >> 12) & 0x3Fu));
            buf[n++] = static_cast<uint8_t>(0x80u | ((cp >> 6) & 0x3Fu));
            buf[n++] = static_cast<uint8_t>(0x80u | (cp & 0x3Fu));
        }

        // 至少留 1 字节给 NUL；放不下就停止（截断而不是写溢出）。
        if (o + n >= cap) return;
        for (uint32_t k = 0; k < n; ++k) out[o++] = static_cast<char>(buf[k]);
    };

    for (uint32_t i = 0; i < units; ++i) {
        uint32_t cp = rd16(raw + i * 2u);
        if (cp == 0) break;

        // UTF-16 代理对
        if (cp >= 0xD800u && cp <= 0xDBFFu) {
            if (i + 1u < units) {
                const uint32_t lo = rd16(raw + (i + 1u) * 2u);
                if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                    cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                    ++i;
                } else {
                    cp = 0xFFFDu;
                }
            } else {
                cp = 0xFFFDu;
            }
        } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
            cp = 0xFFFDu;
        }

        put(cp);
        if (o + 4u >= cap) break;   // 已接近满，提前停，避免继续白跑
    }

    out[o] = '\0';
}

/**
 * 解析一项。空项 / 几何越界返回 false。
 * @param p          指向一个完整 entry_size 的条目
 * @param e          输出（调用方已清零）
 * @param index      1 基序号
 * @param dev_blocks 设备总逻辑块数
 */
bool parse_entry(const uint8_t* p, entry* e, uint32_t index, uint64_t dev_blocks)
{
    // 空项：type GUID 全零。UEFI 规定未使用项全零。
    if (all_zero(p, 16)) return false;

    const uint64_t first = rd64(p + 32);
    const uint64_t last  = rd64(p + 40);

    if (first > last) return false;
    if (last >= dev_blocks) return false;

    copy_bytes(e->type_guid, p, 16);
    copy_bytes(e->part_guid, p + 16, 16);
    e->first_lba = first;
    e->last_lba = last;
    e->attributes = rd64(p + 48);
    e->index = index;
    utf16le_to_utf8(p + 56, 72, e->name_utf8, NAME_BYTES);
    return true;
}

} // namespace

blk::result read_table(blk::device& dev, const io_buffer& buf, table* out)
{
    if (out == nullptr) return blk::result(blk::status::bad_param);
    *out = table{};

    if (buf.va == nullptr) return blk::result(blk::status::bad_param);

    const uint32_t lbs = dev.logical_block_size();
    const uint64_t dev_blocks = dev.block_count();
    if (lbs < 512u || buf.bytes < lbs) return blk::result(blk::status::bad_param);
    if (dev_blocks < 3u) return blk::result(blk::status::out_of_range);

    /*
     * 低层契约（block_device.h）：一次 read 的字节数必须是 dma_alignment 的
     * 整数倍。512e NVMe 的 LBS=512、MPS=4096 —— 只读 1 个 LBA（512B）会被
     * 驱动判成 bad_param。所以 GPT 头与项数组都要按“对齐后的块数”读，
     * 实际只对前 take 字节做 CRC。
     */
    const uint32_t dma = dev.dma_alignment();
    if (dma == 0u || (dma % lbs) != 0u) {
        return blk::result(blk::status::bad_param);
    }
    const uint32_t align_blocks = dma / lbs;
    const uint32_t max_blocks_raw = static_cast<uint32_t>(buf.bytes / lbs);
    if (align_blocks == 0u || max_blocks_raw < align_blocks) {
        return blk::result(blk::status::bad_param);
    }
    const uint32_t max_blocks =
        max_blocks_raw - (max_blocks_raw % align_blocks);

    // 头结构 512B，但一次设备读必须凑到 dma_alignment 的整数倍。
    uint32_t header_blocks = (512u + lbs - 1u) / lbs;
    header_blocks += (align_blocks - (header_blocks % align_blocks)) % align_blocks;
    if (header_blocks > max_blocks) return blk::result(blk::status::bad_param);
    if (1u + header_blocks > dev_blocks) {
        return blk::result(blk::status::out_of_range);
    }

    // ── ① GPT 头（设备 LBA1）──
    blk::result r = dev.read(1, header_blocks, buf.pa);
    if (!r.ok()) return r;

    auto* raw = static_cast<uint8_t*>(buf.va);
    if (all_zero(raw, 8) || !(raw[0] == SIGNATURE[0] && raw[1] == SIGNATURE[1] &&
                              raw[2] == SIGNATURE[2] && raw[3] == SIGNATURE[3] &&
                              raw[4] == SIGNATURE[4] && raw[5] == SIGNATURE[5] &&
                              raw[6] == SIGNATURE[6] && raw[7] == SIGNATURE[7])) {
        return blk::result(blk::status::not_found);
    }

    const uint32_t revision = rd32(raw + 8);
    const uint32_t header_size = rd32(raw + 12);
    const uint32_t header_crc = rd32(raw + 16);

    if (revision != REVISION_1_0) return blk::result(blk::status::bad_crc);
    if (header_size < HEADER_MIN_BYTES || header_size > 512u ||
        header_size > lbs) {
        return blk::result(blk::status::bad_crc);
    }

    // CRC 计算时 CRC 字段本身按 0 处理：分三段更新（前 16B + 4 个零 + 余下），
    // 不改写 DMA 缓冲。注意不能直接跳过那 4 字节 —— CRC 流里少喂 4 个零
    // 得到的是另一个值。
    const uint8_t zero_crc[4] = { 0, 0, 0, 0 };
    uint32_t state = crc32::begin();
    state = crc32::update(state, raw, 16);
    state = crc32::update(state, zero_crc, 4);
    state = crc32::update(state, raw + 20, header_size - 20);
    if (crc32::finish(state) != header_crc) {
        return blk::result(blk::status::bad_crc);
    }

    const uint64_t my_lba = rd64(raw + 24);
    const uint64_t first_usable = rd64(raw + 40);
    const uint64_t last_usable = rd64(raw + 48);
    const uint64_t entry_lba = rd64(raw + 72);
    const uint32_t total_entries = rd32(raw + 80);
    const uint32_t entry_size = rd32(raw + 84);
    const uint32_t array_crc = rd32(raw + 88);

    if (my_lba != 1u) return blk::result(blk::status::bad_crc);
    if (entry_lba < 2u) return blk::result(blk::status::bad_crc);
    if (total_entries == 0u) return blk::result(blk::status::bad_crc);
    if (entry_size < 128u || entry_size > ENTRY_MAX_BYTES ||
        (entry_size % 128u) != 0u) {
        return blk::result(blk::status::bad_crc);
    }
    if (first_usable > last_usable) return blk::result(blk::status::bad_crc);
    if (last_usable >= dev_blocks) return blk::result(blk::status::bad_crc);

    const uint64_t array_bytes =
        static_cast<uint64_t>(total_entries) * entry_size;
    uint64_t array_blocks = (array_bytes + lbs - 1u) / lbs;
    // 读设备时按 dma_alignment 补齐；这里把“补齐后”也纳入越界检查。
    array_blocks +=
        (align_blocks - (array_blocks % align_blocks)) % align_blocks;

    if (entry_lba >= dev_blocks) return blk::result(blk::status::out_of_range);
    if (array_blocks > dev_blocks - entry_lba) {
        return blk::result(blk::status::out_of_range);
    }

    out->total_entries = total_entries;
    out->entry_size = entry_size;
    out->entry_lba = entry_lba;

    // ── ② 项数组：按逻辑块流式读，边读边算 CRC，边收集前 MAX_ENTRIES 项 ──
    uint8_t carry[ENTRY_MAX_BYTES];
    uint32_t carry_len = 0;
    uint32_t entry_index = 0;
    uint32_t skipped = 0;

    uint64_t remaining = array_bytes;
    uint64_t lba = entry_lba;
    state = crc32::begin();

    while (remaining != 0u) {
        uint64_t blocks = (remaining + lbs - 1u) / lbs;
        blocks += (align_blocks - (blocks % align_blocks)) % align_blocks;
        if (blocks > max_blocks) blocks = max_blocks;

        r = dev.read(lba, blocks, buf.pa);
        if (!r.ok()) return r;

        uint64_t take = blocks * lbs;
        if (take > remaining) take = remaining;

        state = crc32::update(state, raw, take);

        uint64_t off = 0;
        while (off < take) {
            while (carry_len < entry_size && off < take) {
                carry[carry_len++] = raw[off++];
            }
            if (carry_len < entry_size) break;   // 半个条目留到下一块

            ++entry_index;
            if (entry_index <= total_entries) {
                entry e{};
                if (parse_entry(carry, &e, entry_index, dev_blocks)) {
                    if (out->count < MAX_ENTRIES) {
                        out->entries[out->count++] = e;
                    }
                } else {
                    // 空项不算 skipped；只有“有 type GUID 但几何非法”才算损坏。
                    if (!all_zero(carry, 16)) ++skipped;
                }
            }
            carry_len = 0;
        }

        remaining -= take;
        lba += blocks;
    }

    out->skipped = skipped;

    if (crc32::finish(state) != array_crc) {
        return blk::result(blk::status::bad_crc);
    }

    return blk::result{};
}

} // namespace gpt
