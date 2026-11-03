/**
 * rfs_volume.cpp — 裸设备 → 整盘卷 / GPT 分区卷（init/panic 共用认卷入口）
 *
 * 这里只做“找”，不做挂载：命中返回 blk::device*（裸 NS 或 partition_device），
 * 挂载仍由各世界的 ravenfs_entity_t 完成。这样 panic 的只读取证与 init 的
 * 写日志走同一套定位规则，但挂载失败后的降级策略各自掌握。
 */
#include "init/ravenfs/rfs_volume.h"

#include "init/ravenfs/rfs_platform.h"
#include "util/uuid.h"

#include <ravenfs/disk_struct_v2.0.h>   // RavenSuperblock / RFS_SB_MAGIC_W0 / RAVENFS_VERSION

namespace rfs_volume {

namespace {

constexpr uint64_t kSuperblockBytes = 4096;   // RavenFS 的 4 KiB 语义头

bool probe_superblock(blk::device& dev, const scratch& buf,
                      const uint8_t want[16], match* out)
{
    const uint32_t lbs = dev.logical_block_size();
    if (lbs == 0) {
        rfs::platform_log("%s: invalid logical block size 0", dev.name());
        return false;
    }
    if (kSuperblockBytes % lbs != 0) {
        rfs::platform_log("%s: lbs=%u does not divide 4096", dev.name(),
                          (unsigned)lbs);
        return false;
    }

    const uint64_t count = kSuperblockBytes / lbs;
    const uint64_t bytes = count * lbs;
    if (buf.va == nullptr || bytes > buf.bytes) {
        rfs::platform_log("%s: sb probe needs %luB > scratch %luB", dev.name(),
                          (unsigned long)bytes, (unsigned long)buf.bytes);
        return false;
    }

    const blk::result r = dev.read(0, count, buf.pa);
    if (!r.ok()) {
        rfs::platform_log("%s: read LBA0 failed: %s detail=0x%x", dev.name(),
                          blk::status_name(r.code), (unsigned)r.detail);
        return false;
    }

    const auto* sb = static_cast<const RavenSuperblock*>(buf.va);
    const bool magic_ok   = (sb->magic[0] == RFS_SB_MAGIC_W0);
    const bool version_ok = (sb->version == RAVENFS_VERSION);
    const bool uuid_ok    = magic_ok && version_ok &&
                            uuid::equal(sb->uuid, want);

    rfs::platform_log("%s: bs=%u magic=%u version=%u uuid_match=%u",
                      dev.name(), (unsigned)lbs,
                      (unsigned)(magic_ok ? 1 : 0),
                      (unsigned)sb->version,
                      (unsigned)(uuid_ok ? 1 : 0));

    if (!uuid_ok) return false;

    if (out != nullptr) {
        out->device = &dev;
        out->sb_version = sb->version;
        out->sb_block_size = lbs;
        out->sb_total_blocks = sb->total_blocks;
        out->sb_world_base_lba = sb->world_base_lba;
    }
    return true;
}

/// "nvme0n1" + 'p' + GPT 项序号（1 基），截断到 cap-1。
void make_partition_name(char* out, uint32_t cap,
                         const char* base, uint32_t index)
{
    if (out == nullptr || cap == 0) return;

    uint32_t n = 0;
    if (base != nullptr) {
        while (base[n] != '\0' && (n + 1u) < cap) {
            out[n] = base[n];
            ++n;
        }
    }
    if ((n + 1u) < cap) out[n++] = 'p';

    char digits[10];
    uint32_t d = 0;
    if (index == 0) {
        digits[d++] = '0';
    } else {
        while (index != 0 && d < (uint32_t)sizeof(digits)) {
            digits[d++] = static_cast<char>('0' + (index % 10u));
            index /= 10u;
        }
    }
    while (d != 0 && (n + 1u) < cap) {
        out[n++] = digits[--d];
    }
    out[n] = '\0';
}

} // namespace

blk::device* find_in_device(blk::device& raw, const uint8_t want[16],
                            const scratch& buf,
                            blk::partition_device* parts, uint32_t part_count,
                            match* out)
{
    if (out != nullptr) *out = match{};
    if (want == nullptr) return nullptr;

    // ── ① 整盘就是卷（兼容整盘 RavenFS 的实验镜像）──
    match whole{};
    if (probe_superblock(raw, buf, want, &whole)) {
        whole.device = &raw;
        whole.raw = &raw;
        whole.part_index = 0;
        whole.via_gpt = false;
        if (out != nullptr) *out = whole;
        rfs::platform_log("%s: whole-device RavenFS volume matched", raw.name());
        return &raw;
    }

    // ── ② 降级 GPT：逐分区探测 ──
    gpt::table table{};
    const gpt::io_buffer io{ buf.va, buf.pa, buf.bytes };
    const blk::result gr = gpt::read_table(raw, io, &table);
    if (!gr.ok()) {
        if (gr.code == blk::status::not_found) {
            rfs::platform_log("%s: no GPT (LBA1 signature mismatch)", raw.name());
        } else {
            rfs::platform_log("%s: GPT parse failed: %s", raw.name(),
                              blk::status_name(gr.code));
        }
        return nullptr;
    }

    rfs::platform_log("%s: GPT entries=%u (declared=%u, skipped=%u) "
                      "entry_size=%u entry_lba=%lu",
                      raw.name(), (unsigned)table.count,
                      (unsigned)table.total_entries, (unsigned)table.skipped,
                      (unsigned)table.entry_size,
                      (unsigned long)table.entry_lba);

    for (uint32_t i = 0; i < table.count; ++i) {
        const gpt::entry& e = table.entries[i];
        const uint64_t sectors = e.last_lba - e.first_lba + 1u;
        rfs::platform_log("%s: gpt[%u] start=%lu end=%lu sectors=%lu name='%s'",
                          raw.name(), (unsigned)e.index,
                          (unsigned long)e.first_lba,
                          (unsigned long)e.last_lba,
                          (unsigned long)sectors,
                          e.name_utf8);
    }

    if (parts == nullptr || part_count == 0) {
        rfs::platform_log("%s: no partition storage, GPT fallback disabled",
                          raw.name());
        return nullptr;
    }

    const uint32_t n = (table.count < part_count) ? table.count : part_count;
    for (uint32_t i = 0; i < n; ++i) {
        const gpt::entry& e = table.entries[i];

        char name[blk::PARTITION_NAME_BYTES];
        make_partition_name(name, static_cast<uint32_t>(sizeof(name)),
                            raw.name(), e.index);

        if (!parts[i].bind(raw, e.first_lba, e.last_lba, name,
                           e.type_guid, e.part_guid)) {
            rfs::platform_log("%s: partition bind failed (start=%lu end=%lu)",
                              name, (unsigned long)e.first_lba,
                              (unsigned long)e.last_lba);
            continue;
        }

        match m{};
        if (!probe_superblock(parts[i], buf, want, &m)) continue;

        m.device = &parts[i];
        m.raw = &raw;
        m.part_index = e.index;
        m.via_gpt = true;
        if (out != nullptr) *out = m;

        rfs::platform_log("%s: partition RavenFS volume matched (gpt index=%u)",
                          name, (unsigned)e.index);
        return &parts[i];
    }

    return nullptr;
}

} // namespace rfs_volume
