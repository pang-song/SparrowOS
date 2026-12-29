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
 * 只读性（2026-11-07 修订）：**数据面只读，卷生命周期字段例外**。
 *   · mount::boot 现在会回写 Primary SB 的卷生命周期字段（挂载收据：latest_mount
 *     / system_mount_counter / 异常关机计数），见 rfs_mount.cpp；
 *   · dump 完成后 main 会调 panic_rfs::shutdown() 走卸载手续：entity 析构提交
 *     元数据（sync），mount::shutdown 写干净卸载收据（latest_umount、把 latest_syn
 *     对齐到同一时刻），然后把 FS 的 DMA scratch（1 MiB + 4K + 8K）与本次探测
 *     缓冲还给 panic_pmem。
 *   · 也就是说：panic 不再是"挂上到 halt 为止、一个字节都不写"的旧模型——只有
 *     dump 通道本身仍是"能写就写、失败只降级"，卸载手续不改变故障现场的其他内存。
 *
 * 内存：卷对象与 RBTree 节点走 panic 堆（128 MiB）；SB 探测缓冲与 FS 的 DMA
 * scratch 走 panic_pmem（物理连续页，mark = panic_property），用完即还。
 *
 * 失败一律降级：没配置 / 没盘 / 没有卷命中 / 挂载失败 —— 打日志返回 false，
 * 串口与屏幕出口不受影响。
 */
#include "abi/base_types.h"
#include "panic/panic_rfs.h"

#include "init/ravenfs/rfs_platform.h"        // platform_dma_alloc / platform_log
#include "init/ravenfs/rfs_volume.h"          // 整盘 → GPT 分区认卷（与 init.elf 同一份）
#include "init/trimmed_ravenfs_driver.hpp"    // ravenfs_entity_t（构造 = 挂载）
#include "panic/panic_boot_cfg.h"             // 从 /boot.cfg 文本解析目标卷 UUID
#include "panic/panic_nvme.h"                 // 裸 namespace 列表
#include "panic/panic_printk.h"               // panic_log::printk
#include "util/uuid.h"                        // 二进制 UUID ↔ 文本（日志）

#include <stddef.h>                           // size_t（placement new）

/* 本世界（panic.elf）的环境装配表：定义在 src/panic/rfs_platform_panic.cpp。 */
namespace rfs {
const rfs_env_t* env();
}

// placement new：必须在全局命名空间声明（定义在 backend_screen.cpp）。
void* operator new(size_t, void* p) noexcept;

namespace {

// 卷对象挂这里；单线程世界，无锁。
ravenfs_entity_t* g_entity = nullptr;
panic_rfs::report g_report = {};

constexpr u64 kProbeBytes = 65536; // SB + GPT 项数组的共享 scratch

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
    for (u32 i = 0; i < gpt::MAX_ENTRIES; ++i) {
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
    u8 target[16];
    if (!panic_boot_cfg_target_uuid(target)) {
        rfs::platform_log("off (panic.dump.target_volume_uuid unset)");
        return false;
    }
    g_report.uuid_configured = 1;

    char want_text[uuid::text_bytes + 1];
    uuid::format_text(target, want_text);

    const u32 ns_total = panic_nvme::namespace_count();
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

    for (u32 i = 0; i < ns_total; ++i) {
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
        ravenfs_entity_t* e = new ravenfs_entity_t(hit, &rc, rfs::env());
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
        /* 探测缓冲只服务"找卷"：挂载成功后不再需要，立即还给 ledger
         * （后续若卸载手续也走完，panic_property 页全部回笼）。 */
        rfs::platform_dma_free(buf);
        return true;
    }

    rfs::platform_dma_free(buf);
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
    // 卸载手续（dump 之后由 main 调用；也服务宿主自测/重复 probe）：
    //   entity 析构 = 未 close 句柄兜底提交 + sync（位图 → fr/SB → flush）；
    //   mount::shutdown 随后写「干净卸载收据」（latest_umount / system_mount 累计 /
    //   latest_syn 对齐），再拆分配器与 io —— 后者的 platform_dma_free 会把
    //   1 MiB scratch + 4K 页 + 8K 片还给 panic_pmem。
    // 幂等：g_entity 为空时什么都不做。
    if (g_entity != nullptr) {
        delete g_entity;
        g_entity = nullptr;
    }
    g_report = report{};
}

} // namespace panic_rfs
