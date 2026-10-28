/**
 * leave_with_log_sink.cpp — init_leave_with_log_sink 的 W4 实现（挂载 + dentry 探针
 *                            + entity 生命周期探针）
 *
 * W1 起这里就是「探针」：把目标卷真的挂一遍，验证 SB/几何/位图/root inode
 * 全链路在真机上站得住。W3 追加一步**只读**探针：在 fresh 卷上查根目录
 * `/init.log`，期望 RC_ERR_NOT_FOUND——证明 XXH64 路由 + 根叶解析 + 名字比较
 * 在真机盘面上走得通。
 *
 * W4 追加**实体生命周期**探针（业务舞台）：用 ravenfs_entity_t 在同一个卷上
 * open("/init.log")（不存在则创建）→ close（inode 提交点）→ sync（位图→fr→SB→
 * flush），再构造**另一个 entity**（= 重挂载）open 同一路径，必须命中。命中即
 * 证明 entity 的 open/close/sync 不是内存里自说自话，dentry + inode 真的落了盘。
 *
 * 仍**故意返回 -1**：文件数据读写路径（W5/W6）未接线，载荷一个字节都没落盘；
 * 返回 0 会被上层当成“日志已持久化”，那是假的。W7 才允许返回 0。
 *
 * 挂载生命周期纪律：W3 的 rfs::mount 先 shutdown，W4 再用 entity 的全新挂载
 * 生命周期；两者不并存（同一卷不允许两个写者，位图窗口 / fr 内存态会互相打脸）。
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
    } else if (lookup_rc == RC_OK) {
        /* W4 起本 sink 会真的创建 /init.log 并落盘；同一测试卷重复跑时这里必然
         * 命中。W3 的“NOT_FOUND”断言只在 fresh 卷上成立——命中不是失败。 */
        rfs::platform_log("ravenfs sink: W3 dentry probe: /init.log 已存在"
                          "（前次 W4 运行残留，属预期）");
    } else {
        rfs::platform_log("ravenfs sink: W3 dentry probe FAILED rc=%d", lookup_rc);
    }

    mnt.shutdown();

    /* ══ W4 系统测试探针：entity 生命周期 ══
     * ① entity#1：open(create) → close → sync       （inode / fr / 位图落盘）
     * ② entity#2：重挂载 → open 命中 → close          （盘面状态真持久）
     * 两个 entity 顺序构造，挂载期不重叠。 */
    bool w4_ok = true;
    uint64_t w4_ino = living_file_t::invalid_ino;

    {
        int eres = RC_ERR_STATE;
        ravenfs_entity_t fs(target, &eres);
        if (eres != RC_OK) {
            rfs::platform_log("ravenfs sink: W4 entity mount#1 failed res=%d", eres);
            w4_ok = false;
        } else {
            living_file_t f = fs.open("/init.log");
            if (!f.valid()) {
                rfs::platform_log("ravenfs sink: W4 open(create) failed err=%d", f.err);
                w4_ok = false;
            } else {
                w4_ino = f.d_ino;
                /* close = 正常路径下 inode 的唯一提交点 */
                const int crc = fs.close(f);
                if (crc != 0) {
                    rfs::platform_log("ravenfs sink: W4 close failed rc=%d", crc);
                    w4_ok = false;
                }
            }
            const int src = fs.sync();
            if (src != 0) {
                rfs::platform_log("ravenfs sink: W4 sync failed rc=%d", src);
                w4_ok = false;
            }
        }
    }   /* ~ravenfs_entity_t：兜底提交（此时表已空）+ sync + 拆 mount */

    /* ② 重挂载（新 entity）：dentry 与 inode 必须已在盘上，且是同一个 inode */
    if (w4_ok) {
        int eres = RC_ERR_STATE;
        ravenfs_entity_t fs(target, &eres);
        if (eres != RC_OK) {
            rfs::platform_log("ravenfs sink: W4 entity mount#2 failed res=%d", eres);
            w4_ok = false;
        } else {
            living_file_t f = fs.open("/init.log");
            if (!f.valid() || f.d_ino != w4_ino) {
                rfs::platform_log("ravenfs sink: W4 remount open failed err=%d ino=%lu",
                                  f.err, (unsigned long)f.d_ino);
                w4_ok = false;
            } else if (fs.close(f) != 0) {
                rfs::platform_log("ravenfs sink: W4 remount close failed");
                w4_ok = false;
            }
        }
    }

    if (w4_ok) {
        rfs::platform_log("ravenfs sink: W4 entity probe ok (create+close+remount hit)");
    }

    /* W4：文件数据写路径未接线 —— 不谎报成功 */
    return -1;
}
