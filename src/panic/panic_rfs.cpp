/**
 * panic_rfs.cpp — panic.elf 的 RavenFS 卷定位 + 只读挂载
 *
 * 流程（与 init.elf 的 find_ravenfs_uuid 同口径，只是不经过 env）：
 *   ① 目标 UUID 来自 /boot.cfg 文本（v10）；panic 自己用共享 core 解析，
 *      未配置 / 解析失败 = 降级。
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
#include "init/ravenfs/rfs_volume.h"          // 整盘 → GPT 分区认卷（与 init.elf 同一份）
#include "init/trimmed_ravenfs_driver.hpp"    // ravenfs_entity_t（构造 = 挂载）
#include "panic/panic_boot_cfg.h"             // 从 /boot.cfg 文本解析目标卷 UUID
#include "panic/panic_nvme.h"                 // 裸 namespace 列表
#include "panic/panic_printk.h"               // panic_log::printk
#include "util/uuid.h"                        // 二进制 UUID ↔ 文本（日志）

#include <stddef.h>                           // size_t（placement new）

// placement new：必须在全局命名空间声明（定义在 backend_screen.cpp）。
void* operator new(size_t, void* p) noexcept;

namespace {

// 卷对象挂这里；单线程世界，无锁。
ravenfs_entity_t* g_entity = nullptr;
panic_rfs::report g_report = {};

constexpr uint64_t kProbeBytes = 65536; // SB + GPT 项数组的共享 scratch

/*
 * 分区视图的静态存储：panic 世界禁止全局 C++ 构造（vptr 未定义），
 * 所以只放裸字节，首次 probe 时用 placement new 显式构造。
 * 16 个视图 ≈ 2 KiB BSS，不占 16 KiB 小栈。
 */
alignas(blk::partition_device)
unsigned char g_part_storage[sizeof(blk::partition_device) * gpt::MAX_ENTRIES];
bool g_parts_ready = false;

blk::partition_device* partitions()
{
    return reinterpret_cast<blk::partition_device*>(g_part_storage);
}

void ensure_partitions()
{
    if (g_parts_ready) return;
    for (uint32_t i = 0; i < gpt::MAX_ENTRIES; ++i) {
        new (&partitions()[i]) blk::partition_device();
    }
    g_parts_ready = true;
}

} // namespace

namespace panic_rfs {

bool probe()
{
    if (g_entity != nullptr) return true;

    shutdown();          // 幂等：空的时候什么都不做
    g_report = report{};

    // 目标 UUID 来自 /boot.cfg 文本（panic 自己解析，不再读 bbs 的二进制字段）。
    uint8_t target[16];
    if (!panic_boot_cfg_target_uuid(target)) {
        rfs::platform_log("off (panic.dump.target_volume_uuid unset)");
        return false;
    }
    g_report.uuid_configured = 1;

    char want_text[uuid::text_bytes + 1];
    uuid::format_text(target, want_text);

    const uint32_t ns_total = panic_nvme::namespace_count();
    if (ns_total == 0) {
        rfs::platform_log("off (no raw namespace; target=%s)", want_text);
        return false;
    }
    rfs::platform_log("finding %s among %lu raw namespace(s)", want_text,
                      (unsigned long)ns_total);

    // 探测缓冲只分配一次：SB 与 GPT 项数组都复用这一块，逐盘重分配纯属浪费页框。
    rfs::dma_mem buf{};
    if (!rfs::platform_dma_alloc(kProbeBytes, 4096, &buf)) {
        rfs::platform_log("off (probe dma_alloc failed, %luB)",
                          (unsigned long)kProbeBytes);
        return false;
    }

    ensure_partitions();

    const rfs_volume::scratch scratch{ buf.va, buf.pa, buf.bytes };

    for (uint32_t i = 0; i < ns_total; ++i) {
        blk::device* raw = panic_nvme::namespace_at(i);
        if (raw == nullptr) continue;

        rfs_volume::match m{};
        blk::device* hit = rfs_volume::find_in_device(
            *raw, target, scratch,
            partitions(), gpt::MAX_ENTRIES, &m);
        if (hit == nullptr) continue;

        g_report.matched          = 1;
        g_report.ns_index         = i;
        g_report.sb_version       = m.sb_version;
        g_report.sb_block_size    = m.sb_block_size;
        g_report.sb_total_blocks  = m.sb_total_blocks;
        g_report.sb_world_base_lba = m.sb_world_base_lba;

        // 构造 = 挂载：SB 三连验 → 几何 → 位图自检 → inode 数据面 → root inode。
        // 失败时对象处于未挂载态（析构不做 I/O），直接丢弃继续下一个候选。
        int rc = RC_ERR_STATE;
        ravenfs_entity_t* e = new ravenfs_entity_t(hit, &rc);
        g_report.mount_rc = rc;
        if (rc != RC_OK) {
            rfs::platform_log("mount %s failed rc=%d, trying next", hit->name(),
                              rc);
            delete e;
            continue;
        }

        g_entity = e;
        g_report.mounted = 1;
        rfs::platform_log("mounted %s (raw=%s gpt=%u index=%u uuid=%s "
                          "blocks=%lu world_base_lba=%lu)",
                          hit->name(), raw->name(),
                          (unsigned)(m.via_gpt ? 1u : 0u),
                          (unsigned)m.part_index, want_text,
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
