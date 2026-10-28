/**
 * leave_with_log_sink.cpp — init_leave_with_log_sink 的 W3 实现（挂载 + dentry 探针）
 *
 * W1 起这里就是「探针」：把目标卷真的挂一遍，验证 SB/几何/位图/root inode
 * 全链路在真机上站得住。W3 追加一步**只读**探针：在 fresh 卷上查根目录
 * `/init.log`，期望 RC_ERR_NOT_FOUND——证明 XXH64 路由 + 根叶解析 + 名字比较
 * 在真机盘面上走得通（找不到才是 fresh 卷的正确结果）。
 *
 * 仍**故意返回 -1**：文件读写路径（W5/W7）未接线，载荷一个字节都没落盘；返回 0
 * 会被上层当成“日志已持久化”，那是假的。W7 才允许返回 0。
 *
 * 为什么直接 rfs::mount 而不经 ravenfs_entity_t：W3 的 dentry 是内部层，entity
 * 的 open/close/sync 属 W4 范围，本阶段不动它。
 *
 * 弱符号：将来 panic.elf / 完整写路径的同名强符号可覆盖本实现。
 */
#include "init/util/leave_with_log.h"
#include "init/trimmed_ravenfs_driver.hpp"
#include "init/ravenfs/rfs_internal.h"
#include "init/ravenfs/rfs_dentry.h"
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

    if (target == nullptr) {
        rfs::platform_log("ravenfs sink: 目标设备为空，无法挂载（uuid=%s）",
                          (target_uuid != nullptr) ? target_uuid : "");
        return -RC_ERR_STATE;
    }

    rfs::mount mnt;
    int res = RC_ERR_STATE;
    if (!mnt.boot(target, &res)) {
        rfs::platform_log("ravenfs sink: 挂载失败 res=%d（uuid=%s）", res,
                          (target_uuid != nullptr) ? target_uuid : "");
        return -res;
    }

    rfs::platform_log("ravenfs: mounted, payload=%lu bytes", (unsigned long)payload_bytes);

    /* ── W3 系统测试探针：fresh 卷上根目录不应有 /init.log ──
     * 固定标记行供串口断言；只读，不改盘。 */
    uint64_t ino = 0;
    const int lookup_rc = rfs::dentry_lookup(mnt, "/init.log", &ino);
    if (lookup_rc == RC_ERR_NOT_FOUND) {
        rfs::platform_log("ravenfs sink: W3 dentry probe ok (lookup NOT_FOUND)");
    } else {
        rfs::platform_log("ravenfs sink: W3 dentry probe FAILED rc=%d", lookup_rc);
    }

    mnt.shutdown();

    /* W3：文件写路径未接线 —— 不谎报成功 */
    return -1;
}
