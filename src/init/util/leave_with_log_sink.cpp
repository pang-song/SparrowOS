/**
 * leave_with_log_sink.cpp — init_leave_with_log_sink 的 W1 实现（挂载探针）
 *
 * W1 只做「探针」：把目标卷真的挂一遍，验证 SB/几何/位图/root inode 全链路
 * 在真机上站得住；文件读写路径（W5/W7）未接线，所以**故意返回 -1**，让
 * leave_with_log.cpp 记一条失败日志（"sink rc=-1"），启动流程照常继续。
 *
 * 为什么必须返回非 0：返回 0 会被上层当成“日志已持久化”，那是假的——载荷
 * 一个字节都没落盘。宁可留一条失败记录。
 *
 * 弱符号：将来 panic.elf / 完整写路径的同名强符号可覆盖本实现。
 */
#include "init/util/leave_with_log.h"
#include "init/trimmed_ravenfs_driver.hpp"
#include "init/ravenfs/rfs_platform.h"
#include "init/util/printk.h"

extern "C" __attribute__((weak))
int init_leave_with_log_sink(const leave_with_log_header* hdr,
                             const void* payload,
                             uint64_t payload_bytes,
                             const char* target_uuid,
                             blk::device* target)
{
    (void)hdr;
    (void)payload;
    (void)target_uuid;

    if (target == nullptr) {
        rfs::platform_log("ravenfs sink: 目标设备为空，无法挂载（uuid=%s）",
                          (target_uuid != nullptr) ? target_uuid : "");
        return -RC_ERR_STATE;
    }

    int res = RC_ERR_STATE;
    ravenfs_entity_t fs(target, &res);
    if (res != RC_OK) {
        rfs::platform_log("ravenfs sink: 挂载失败 res=%d（uuid=%s）", res,
                          (target_uuid != nullptr) ? target_uuid : "");
        return -res;
    }

    rfs::platform_log("ravenfs: mounted, payload=%lu bytes", (unsigned long)payload_bytes);

    /* W1：文件写路径未接线 —— 不谎报成功 */
    return -1;
}
