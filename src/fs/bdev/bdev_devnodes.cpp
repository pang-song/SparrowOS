/* ────────────────────────────────────────────────────────────────────────
 * fs/bdev/bdev_devnodes.cpp — 0.2.2.5 S4 启动期 /dev 块设备节点夹具
 *
 * 契约：Docs/SparrowOS_user_call/vfs_0.2.2.5_bdev_inode_draft.md §5.1 / §7 S4
 *   · kthread_ymir NORMAL 路径、nvme_parallel_init_all() 之后调用一次；
 *   · 从 NVMe live_ctrls 侵入链快照已就绪控制器（READY），每 NS 整盘
 *     bdev_register（pin/unpin 回调接 NVMe_Controller::try_pin_fs/unpin_fs）；
 *   · 用 kblk::gpt 读分区项，按 GPT 项序号（entry.index，1 基，与 blk gpt
 *     一致）建 open_window 分区窗口并 bdev_register_window 独立 entry；
 *   · VFS 根 view 建 /dev 目录与 S_IFBLK|0660 节点：
 *       整盘 /dev/nvmexny（gendisk name 即 nvme<ctrl>n<nsid>）
 *       分区 /dev/nvmexnypz（z = GPT 项序号）
 *   · 不导出 GPT GUID/PARTUUID/Type GUID/Disk GUID，不做热插拔/动态重扫；
 *     已有 /dev 或同名节点按幂等跳过（EEXIST 记日志），其他错误只打日志、
 *     回滚该条 bdev 注册，绝不 PANIC。
 * ──────────────────────────────────────────────────────────────────────── */

#include "bdev_internal.h"

#include <stdint.h>

#include "abi/usercall_abi.h"                 /* S_IFBLK / EEXIST_V */
#include "arch/x86_64/core_hardwares/NVMe/NVMe_surface.h"
#include "block_device.hpp"
#include "fs/bdev/bdev_nodes.h"
#include "gpt.h"
#include "log/printk.h"
#include "vfs/kshell_view.h"
#include "vfs/open.h"
#include "vfs/view.h"

namespace {

bool nvme_bdev_pin(void* ctx)
{
    NVMe_Controller* c = static_cast<NVMe_Controller*>(ctx);
    return c != nullptr && c->try_pin_fs();
}

void nvme_bdev_unpin(void* ctx)
{
    NVMe_Controller* c = static_cast<NVMe_Controller*>(ctx);
    if (c != nullptr) c->unpin_fs();
}

int create_blk_node(vfs_view_t* view, const char* dev_name, uint32_t rdev)
{
    char path[BDEV_NAME_MAX + 8];
    if (bdev_devnode_path(dev_name, path, sizeof(path)) != 0) {
        pr_err("[bdev] node fixture: bad device name\n");
        return -1;
    }
    const int rc = vfs_mknod(view, nullptr, path,
                             static_cast<uint32_t>(S_IFBLK) | 0660u, rdev);
    if (rc == 0) {
        pr_info("[bdev] /dev/%s -> rdev=0x%x\n", dev_name, (unsigned)rdev);
        return 0;
    }
    if (rc == -static_cast<int>(EEXIST_V)) {
        pr_info("[bdev] /dev/%s already exists, skip (idempotent)\n", dev_name);
        return 0;
    }
    pr_err("[bdev] mknod /dev/%s failed rc=%d\n", dev_name, rc);
    return -1;
}

void setup_one_disk(vfs_view_t* view, kblk::gendisk* disk,
                    const bdev_pin_ops& pin_ops)
{
    if (disk == nullptr) return;
    const kblk::limits& lim = disk->get_limits();
    const uint64_t cap = disk->capacity_lbas();
    if (lim.logical_block_size == 0 || lim.logical_block_size > 4096u ||
        (4096u % lim.logical_block_size) != 0u || cap == 0) {
        pr_warn("[bdev] skip %s: not ready (lbs=%u cap=%llu)\n",
                disk->name(), (unsigned)lim.logical_block_size,
                (unsigned long long)cap);
        return;
    }

    const char* base_name = disk->name();
    if (base_name == nullptr || base_name[0] == '\0') {
        pr_warn("[bdev] skip gendisk with empty name\n");
        return;
    }

    uint32_t whole_rdev = 0;
    const KURD_t wk = bdev_register(disk, base_name, &pin_ops, &whole_rdev);
    if (error_kurd(wk)) {
        pr_warn("[bdev] register %s failed reason=%u, skip disk\n",
                base_name, (unsigned)wk.reason);
        return;
    }
    if (create_blk_node(view, base_name, whole_rdev) != 0) {
        (void)bdev_unregister(whole_rdev);
        return;
    }

    kblk::block_device whole = disk->whole();
    kblk::gpt::table tbl{};
    kblk::status gst = kblk::status::ok;
    if (!kblk::gpt::parse(whole, tbl, gst)) {
        /* 无 GPT（裸盘/ESP 镜像/坏签名）是正常情况：只记录不报错。 */
        pr_info("[bdev] %s: no usable GPT (%s: %s)\n", base_name,
                kblk::status_name(gst),
                tbl.why != nullptr ? tbl.why : "-");
        return;
    }

    uint32_t made = 0;
    for (uint32_t i = 0; i < tbl.count; ++i) {
        const kblk::gpt::entry& ge = tbl.entries[i];
        bdev_part_span_t span{};
        if (!bdev_gpt_partition_span(cap, ge.first_lba, ge.last_lba,
                                     ge.index, &span)) {
            pr_warn("[bdev] %s: skip malformed GPT entry index=%u "
                    "first=%llu last=%llu\n", base_name, (unsigned)ge.index,
                    (unsigned long long)ge.first_lba,
                    (unsigned long long)ge.last_lba);
            continue;
        }
        char part_name[BDEV_NAME_MAX];
        if (bdev_partition_name(base_name, span.index, part_name,
                                sizeof(part_name)) != 0) {
            pr_warn("[bdev] %s: partition name overflow index=%u\n",
                    base_name, (unsigned)span.index);
            continue;
        }
        uint32_t part_rdev = 0;
        const KURD_t pk = bdev_register_window(
            disk, span.start_lba, span.nr_lbas, part_name, &pin_ops,
            &part_rdev);
        if (error_kurd(pk)) {
            pr_warn("[bdev] register %s failed reason=%u\n", part_name,
                    (unsigned)pk.reason);
            continue;
        }
        if (create_blk_node(view, part_name, part_rdev) != 0) {
            (void)bdev_unregister(part_rdev);
            continue;
        }
        ++made;
    }
    pr_info("[bdev] %s: %u partition node(s) created\n", base_name,
            (unsigned)made);
}

} // namespace

void bdev_create_dev_nodes()
{
    const uint32_t n = nvme_live_ctrl_count();
    if (n == 0) {
        pr_info("[bdev] no live NVMe controller; /dev fixture no-op\n");
        return;
    }

    NVMe_Controller** ctrls = new NVMe_Controller*[n];
    if (ctrls == nullptr) {
        pr_err("[bdev] node fixture: controller snapshot alloc failed\n");
        return;
    }
    const uint32_t got = nvme_live_ctrl_snapshot(ctrls, n);
    if (got == 0) {
        delete[] ctrls;
        pr_info("[bdev] no live NVMe controller; /dev fixture no-op\n");
        return;
    }

    vfs_view_t* view = vfs_kshell_view_acquire();
    if (view == nullptr) {
        pr_err("[bdev] node fixture: root view unavailable\n");
        delete[] ctrls;
        return;
    }

    const int mrc = vfs_mkdir(view, nullptr, "/dev", 0755u);
    if (mrc != 0 && mrc != -static_cast<int>(EEXIST_V)) {
        pr_err("[bdev] mkdir /dev failed rc=%d; fixture skipped\n", mrc);
        vfs_view_put(view);
        delete[] ctrls;
        return;
    }

    bdev_pin_ops pin_ops{};
    pin_ops.pin = nvme_bdev_pin;
    pin_ops.unpin = nvme_bdev_unpin;

    uint32_t ns_seen = 0;
    for (uint32_t i = 0; i < got; ++i) {
        NVMe_Controller* ctrl = ctrls[i];
        if (ctrl == nullptr) continue;
        if (ctrl->get_state() != NVMe::CTRL_READY) {
            pr_warn("[bdev] skip controller state=%u (not READY)\n",
                    (unsigned)ctrl->get_state());
            continue;
        }
        pin_ops.ctx = ctrl;
        const uint32_t ns_count = ctrl->get_ns_count();
        for (uint32_t j = 0; j < ns_count; ++j) {
            kblk::gendisk* d = ctrl->get_gendisk(j);
            if (d == nullptr) continue;
            ++ns_seen;
            setup_one_disk(view, d, pin_ops);
        }
    }
    pr_info("[bdev] /dev fixture done: %u namespace(s) scanned\n",
            (unsigned)ns_seen);

    vfs_view_put(view);
    delete[] ctrls;
}
