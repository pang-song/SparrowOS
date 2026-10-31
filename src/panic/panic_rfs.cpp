/**
 * panic_rfs.cpp — panic.elf 的 RavenFS 卷定位 + 只读挂载
 *
 * 流程（与 init.elf 的 find_ravenfs_uuid 同口径，只是不经过 env）：
 *   ① 目标 UUID 来自 bbs->panic_dump_volume_uuid（v9）；全零 = 未配置 → 降级。
 *   ② 遍历 panic_nvme 收集到的**裸 namespace**（NVMe_controller 直接吐出来的
 *      blk::device，无分区表）：读首块 4 KiB 当 RavenSuperblock。
 *   ③ 三连判 magic[0] / version / uuid[16]；命中即挂载（ravenfs_entity_t 构造），
 *      挂不上继续下一个候选。
 *
 * 为什么"挂载成功"才是判据而不是只看 uuid：SB 通过 magic/uuid 只说明"这块盘
 * 自称是那个卷"，几何/位图/inode 数据面/root inode 都要靠 mount 逐项验；能挂上
 * 才说明后面 dump 写路径有可用的盘上结构。
 *
 * 只读性：mount::boot 全程只读（SB → 几何 → 位图流式自检 → inode 数据面 →
 * root inode），不写盘。真正会写盘的是 entity 析构里的 sync() —— panic 世界
 * 不析构（走到 halt 为止），shutdown() 只留给宿主自测；这一点在
 * panic_rfs::shutdown() 的注释里明说。
 *
 * 内存：卷对象与 RBTree 节点走 panic 堆（16 MiB）；SB 探测缓冲与 FS 的 DMA
 * scratch 走 panic_pmem（物理连续页，mark = panic_property，终态不回收）。
 *
 * 失败一律降级：没配置 / 没盘 / 没有卷命中 / 挂载失败 —— 打日志返回 false，
 * 串口与屏幕出口不受影响。
 */
#include "panic/panic_rfs.h"

#include "init/ravenfs/rfs_platform.h"        // platform_dma_alloc / platform_log
#include "init/trimmed_ravenfs_driver.hpp"    // ravenfs_entity_t（构造 = 挂载）
#include "panic/panic_nvme.h"                 // 裸 namespace 列表
#include "panic/panic_printk.h"               // panic_log::printk
#include "util/uuid.h"                        // bbs 的二进制 UUID ↔ 文本（日志）

#include <ravenfs/disk_struct_v2.0.h>         // RavenSuperblock / RFS_SB_MAGIC_W0

namespace {

// 卷对象挂这里；单线程世界，无锁。
ravenfs_entity_t* g_entity = nullptr;
panic_rfs::report g_report = {};

constexpr uint64_t kSbBytes  = 4096;    // FS_block / superblock 的 4K 语义头
constexpr uint64_t kProbeBytes = 65536; // 覆盖 512B..64KiB 逻辑块，只分配一次

/**
 * 读 namespace 首块（LBA0 起 4 KiB 语义），返回 DMA 缓冲里的 superblock 视图。
 *
 * 设备 LBS < 4K（512e）→ 读 4096/lbs 个块；LBS ≥ 4K（4Kn）→ 读 1 个块，
 * 前 4 KiB 就是 superblock。缓冲是平台 DMA 页（PA 交给驱动，VA 用来解引用）。
 *
 * 为什么返回指针而不是拷进调用方的 `RavenSuperblock`：那是 4096B 的结构体，
 * 放在 panic 栈上等于一帧多吃 4 KiB —— 而调用方（probe）只读几个头部字段，
 * 用完就丢。指针的有效期到下一次 read_superblock() 为止，这一点由调用点保证。
 */
const RavenSuperblock* read_superblock(blk::device* dev, const rfs::dma_mem& buf)
{
    const uint32_t bs = dev->logical_block_size();
    if (bs == 0 || (uint64_t)bs > kProbeBytes) {
        rfs::platform_log("%s: bad logical block size %u", dev->name(),
                          (unsigned)bs);
        return nullptr;
    }

    uint64_t count = 1;
    uint64_t bytes = bs;
    if (bs < kSbBytes) {
        if ((kSbBytes % bs) != 0) {
            rfs::platform_log("%s: lbs=%u not a divisor of 4096", dev->name(),
                              (unsigned)bs);
            return nullptr;
        }
        count = kSbBytes / bs;
        bytes = kSbBytes;
    }
    if (bytes > buf.bytes) {
        rfs::platform_log("%s: sb probe needs %luB > buffer %luB",
                          dev->name(), (unsigned long)bytes,
                          (unsigned long)buf.bytes);
        return nullptr;
    }

    const blk::result r = dev->read(0, count, buf.pa);
    if (!r.ok()) {
        rfs::platform_log("%s: read LBA0 failed: %s detail=0x%x", dev->name(),
                          blk::status_name(r.code), (unsigned)r.detail);
        return nullptr;
    }

    return reinterpret_cast<const RavenSuperblock*>(buf.va);
}

} // namespace

namespace panic_rfs {

bool probe(const panic_bbs_t* bbs)
{
    if (g_entity != nullptr) return true;

    shutdown();          // 幂等：空的时候什么都不做
    g_report = report{};

    if (bbs == nullptr) {
        rfs::platform_log("off (no bbs)");
        return false;
    }
    if (uuid::is_zero(bbs->panic_dump_volume_uuid)) {
        rfs::platform_log("off (panic.dump.target_volume_uuid unset)");
        return false;
    }
    g_report.uuid_configured = 1;

    char want_text[uuid::text_bytes + 1];
    uuid::format_text(bbs->panic_dump_volume_uuid, want_text);

    const uint32_t ns_total = panic_nvme::namespace_count();
    if (ns_total == 0) {
        rfs::platform_log("off (no raw namespace; target=%s)", want_text);
        return false;
    }
    rfs::platform_log("finding %s among %lu raw namespace(s)", want_text,
                      (unsigned long)ns_total);

    // 探测缓冲只分配一次：命中与否都要读首块，逐盘重分配纯属浪费页框。
    rfs::dma_mem buf{};
    if (!rfs::platform_dma_alloc(kProbeBytes, 4096, &buf)) {
        rfs::platform_log("off (sb probe dma_alloc failed, %luB)",
                          (unsigned long)kProbeBytes);
        return false;
    }

    for (uint32_t i = 0; i < ns_total; ++i) {
        blk::device* dev = panic_nvme::namespace_at(i);
        if (dev == nullptr) continue;

        // 只拿指针、不拷结构体：这一帧在 panic 栈上，4 KiB 的拷贝没有收益。
        const RavenSuperblock* sb = read_superblock(dev, buf);
        if (sb == nullptr) continue;

        const bool magic_ok   = (sb->magic[0] == RFS_SB_MAGIC_W0);
        const bool version_ok = (sb->version == RAVENFS_VERSION);
        const bool uuid_ok    = magic_ok && version_ok &&
                                uuid::equal(sb->uuid, bbs->panic_dump_volume_uuid);

        rfs::platform_log("%s: bs=%u magic=%u version=%u uuid_match=%u",
                          dev->name(), (unsigned)dev->logical_block_size(),
                          (unsigned)(magic_ok ? 1 : 0), (unsigned)sb->version,
                          (unsigned)(uuid_ok ? 1 : 0));

        if (!uuid_ok) continue;

        g_report.matched          = 1;
        g_report.ns_index         = i;
        g_report.sb_version       = sb->version;
        g_report.sb_block_size    = dev->logical_block_size();
        g_report.sb_total_blocks  = sb->total_blocks;
        g_report.sb_world_base_lba = sb->world_base_lba;

        // 构造 = 挂载：SB 三连验 → 几何 → 位图自检 → inode 数据面 → root inode。
        // 失败时对象处于未挂载态（析构不做 I/O），直接丢弃继续下一个候选。
        int rc = RC_ERR_STATE;
        ravenfs_entity_t* e = new ravenfs_entity_t(dev, &rc);
        g_report.mount_rc = rc;
        if (rc != RC_OK) {
            rfs::platform_log("mount %s failed rc=%d, trying next", dev->name(),
                              rc);
            delete e;
            continue;
        }

        g_entity = e;
        g_report.mounted = 1;
        rfs::platform_log("mounted %s (uuid=%s blocks=%lu world_base_lba=%lu)",
                          dev->name(), want_text,
                          (unsigned long)g_report.sb_total_blocks,
                          (unsigned long)g_report.sb_world_base_lba);
        return true;
    }

    rfs::platform_log("off (no volume matched target=%s)", want_text);
    return false;
}

ravenfs_entity_t* entity()
{
    return g_entity;
}

const report* get()
{
    return &g_report;
}

void shutdown()
{
    // 注意：entity 析构 = 卸载，内部会 sync（写位图/fr/SB）并 flush 设备。
    // panic 世界刻意不走到这里（挂上之后一直用到 halt）：取证路径不该在
    // 崩溃后的盘上留下新写入。本函数只服务宿主自测/后续复用。
    if (g_entity != nullptr) {
        delete g_entity;
        g_entity = nullptr;
    }
    g_report = report{};
}

} // namespace panic_rfs
