/**
 * leave_with_log.cpp — 组包 + 调用外部 sink（RavenFS 写路径）
 *
 * 本文件不碰任何块设备寄存器、不做 PCIe 枚举、不解析 RavenFS：
 * 只负责把 ring_log 的活体快照封成 [header][payload]，然后交给
 * init_leave_with_log_sink()。这样 Phase 4 的交接路径不会被存储栈的
 * 初始化细节污染，sink 也可以独立做单测/替换后端。
 */
#include "init/util/leave_with_log.h"

#include "init/util/init_boot_cfg.h"
#include "init/util/ring_log.h"
#include "init/util/printk.h"
#include "init/core_hardwares/nvme_init_env.h"

bool init_leave_with_log(mmu_partition& mmio_partition)
{
    if (!g_init_boot_cfg.leave_with_log) {
        return false;
    }

    const char* uuid = g_init_boot_cfg.leave_with_log_target_uuid;
    if (uuid[0] == '\0') {
        init_printk("leave_with_log: 已启用但 target uuid 为空，跳过");
        return false;
    }

    const DmesgRingBuffer_soul* soul = ring_log.get_soul();
    if (soul == nullptr || soul->buff == nullptr || soul->buffSize == 0) {
        init_printk("leave_with_log: ring_log 未绑定，跳过");
        return false;
    }

    leave_with_log_header h{};
    h.magic          = LEAVE_WITH_LOG_MAGIC;
    h.version        = LEAVE_WITH_LOG_VERSION;
    h.header_bytes   = (uint16_t)sizeof(leave_with_log_header);
    h.payload_bytes  = soul->buffSize;
    h.total_bytes    = (uint64_t)sizeof(leave_with_log_header) + soul->buffSize;
    h.record_count   = soul->accumulate_record_count;
    h.mileage        = soul->accumulate_mileage;
    h.buff_size      = soul->buffSize;

    uint32_t n = 0;
    while (n < BOOT_CFG_UUID_STR_MAX && uuid[n] != '\0') {
        h.target_uuid[n] = uuid[n];
        ++n;
    }
    h.target_uuid[n] = '\0';

    init_printk("leave_with_log: target=%s payload=%lu bytes records=%lu",
                h.target_uuid,
                (unsigned long)h.payload_bytes,
                (unsigned long)h.record_count);

    // 真正的大显身手：关 DMAR → PCIe 找全部 NVMe → 初始化 → 逐 NS 首块比对
    // RavenFS v2.0 superblock + UUID。env 析构时关闭全部控制器。
    nvme::init_env env(mmio_partition);
    if (!env.startup()) {
        init_printk("leave_with_log: NVMe 启动失败，放弃落盘");
        env.shutdown();
        return false;
    }

    blk::device* target = env.find_ravenfs_uuid(h.target_uuid);
    if (target == nullptr) {
        init_printk("leave_with_log: 未找到 UUID=%s 的 RavenFS volume，放弃落盘",
                    h.target_uuid);
        env.shutdown();
        return false;
    }

    init_printk("leave_with_log: 命中 %s（uuid=%s）", target->name(), h.target_uuid);

    // 弱符号未链接 = RavenFS 写文件路径尚未接线。只报一条，不 halt。
    if (init_leave_with_log_sink == nullptr) {
        init_printk("leave_with_log: sink 未接线（RavenFS 写文件路径缺失），"
                    "日志仅保留在 ring_log");
        env.shutdown();
        return false;
    }

    const int rc = init_leave_with_log_sink(
        &h, soul->buff, soul->buffSize, h.target_uuid, target);
    init_printk("leave_with_log: sink rc=%d", rc);

    env.shutdown();   // 出函数必须关机所有 NVMe
    return rc == 0;
}
