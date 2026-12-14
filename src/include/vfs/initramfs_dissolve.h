#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * vfs/initramfs_dissolve.h — VFS 0.2.1 B3：initramfs v2 → tmpfs 根溶解器
 *
 * 契约来源：Docs/SparrowOS_user_call/vfs_0.2.1_dissolve_prepare.md §5 B3 /
 *           §6.4 / §7 / §8；镜像格式 Docs/fs/initramfs_format/format_v2_draft.md。
 *
 * 溶解语义：
 *   · 读 `initramfs movable` 资产（base_ppn / 真实 file_size），经唯一一次
 *     PHYACC_VA(base_ppn << 12) 得镜像 VA；
 *   · 必须重新调用 initramfs_validate(..., &view)，解析器只接受 V2（B6 起无 v0）；
 *   · 先做预算预检（inode 数 + 4K 数据页），不足不建任何节点；
 *   · 从 inode 0 遍历整棵树，按镜像 uid/gid/mode 在 view 的 tmpfs 根上
 *     建目录 / 普通文件并写入数据；空文件也建为空文件；
 *   · 硬编码不溶解名单恰为两项（见 kInitramfsNoDissolvePaths）：精确路径
 *     比较，命中者不建入 tmpfs、不占预算；其余路径（含 /kernel.elf、
 *     /panic.elf、/raw_hampper_reasearch.cfg）全部溶解。
 *
 * 调用时机：kernel_start 中 vfs_kshell_view_root_init() 之后、
 * vfs_kshell_view_stdio_init() 之前（BSP 单线程）。
 *
 * 返回 0 成功；负 -errno 失败（失败路径会打印具体原因，调用方 fail-closed
 * 直接 init_fatal::halt，不带着半棵树进入 kshell）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

struct vfs_view_t;

/* §6.4 不溶解名单：集中定义，禁止在实现里散落字符串魔法值。
 * 仅两项，精确路径比较（v2 树无 "." / ".."，路径由根遍历拼出）。 */
inline constexpr const char* kInitramfsNoDissolvePaths[] = {
    "/boot.cfg.blob",
    "/ksym_kernel.ksym",
};
inline constexpr uint32_t kInitramfsNoDissolvePathCount =
    sizeof(kInitramfsNoDissolvePaths) / sizeof(kInitramfsNoDissolvePaths[0]);

/* 精确路径比较（不用 libc strcmp；空指针返回 false）。 */
inline bool initramfs_path_is_no_dissolve(const char* path)
{
    if (path == nullptr) return false;
    for (uint32_t i = 0; i < kInitramfsNoDissolvePathCount; ++i) {
        const char* a = path;
        const char* b = kInitramfsNoDissolvePaths[i];
        while (*a != '\0' && *a == *b) {
            ++a;
            ++b;
        }
        if (*a == '\0' && *b == '\0') return true;
    }
    return false;
}

/* 把 initramfs movable 资产中的 v2 镜像溶解进 view 的 tmpfs 根。
 * view 由 vfs_kshell_view_borrow() 提供；root 必须已挂好且 limits 可读。
 * 成功 0（打印 `[vfs] initramfs dissolved: files=... dirs=... skipped=...
 * bytes=...`）；失败返回负 -errno 并打印原因。 */
int initramfs_dissolve(vfs_view_t* view);

/* B4：归还原始 initramfs 物理页（docs §5 B4）。
 * 必须在 initramfs_dissolve 成功后、且确认所有 boot 期消费者（ksym_private_init /
 * Phase 3a / Phase 4 / VFS max_pages 计算 / B3 溶解）已用完原始镜像后调用；
 * 释放范围按 Phase 2.5 登记口径：base_ppn<<12 起、align_up(file_size,4K) 页。
 * 释放前核对所有页状态 == kernel_file_property，经 FreePagesAllocator::free_range
 * 归还 BCB 并同步账本为 free；成功后打印 `[vfs] initramfs released: pa=...
 * pages=... bytes=... free_pages=before->after`。
 * 失败返回负 -errno 并打印具体原因（调用方 fail-closed halt）。
 * ⚠ 释放后 `initramfs movable` 资产静态条目 = boot-only / dangling after
 *   B4 release：任何运行期路径都不得再读该资产或原始镜像地址。 */
int initramfs_release();
