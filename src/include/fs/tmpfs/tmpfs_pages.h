#pragma once

#include <cerrno>

/* ────────────────────────────────────────────────────────────────────────
 * fs/tmpfs/tmpfs_pages.h — tmpfs 页数据面（0.2.0，M2-2b）
 *
 * 本头只暴露「字节偏移 → inode.tree.pages」这一条数据面，**不依赖任何 OS
 * 设施**：帧分配 / 映射 / 时基通过 4 个 `extern "C"` 钩子注入，
 *   · kernel 实现：`src/fs/tmpfs/pages_kernel.cpp`
 *     （FreePagesAllocator + PHYACC_VA + ktime）；
 *   · 宿主单测：`tests/host/tmpfs_host_test.cpp` 提供 malloc 桩。
 * 这样 `pages.cpp` 可以被宿主测试直接链接，不需要伪造 FPA / 页表窗口。
 *
 * 语义（契约来源 §3.9 / §3.10 / §5.2；H-3 / D11）：
 *   · 洞 = 无 chunk：read/read_kernel 未命中填 0，不分配；write / fallocate /
 *     inode host #PF 懒分配（create=true）未命中才分配零页；
 *   · 计费：`nr_pages` = 本 sb 所有普通文件 content_tree 的**逻辑 4K 页**
 *     总量（D11：驻留 + 已换出）；新建逻辑 chunk 时在 `sb->s_lock` 下预占
 *     `+1`（失败回滚），摘除逻辑 chunk 时 `-1`；swap-out/in 不动计数（H-6）；
 *   · pin 协议：读/写拿 `host.lock` 找到/建 chunk 后 `pin_count++`，放锁再
 *     memcpy，再拿锁 `pin_count--`；禁止持 `host.lock` 做长拷贝；
 *   · 所有树查/建/回收收敛到 pages.cpp 内部公共 chunk helper；非驻留 chunk
 *     （SWAPPED/FAULTING/SWAP_IN）在 H-6 前统一返回错误，不当物理帧用；
 *   · offset 一律是**文件内字节偏移**（不是页号）。
 *
 * 调用方纪律：`read` / `write` / `truncate` 由 VFS 层持 `i_rwsem` 调用
 * （read 共享、write/truncate 独占），本层**不取** `i_rwsem` / `s_vfs_lock`、
 * 不打印。`inode_ops::truncate` 直接指向 `tmpfs_truncate`。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

struct inode_t;
struct chunk;

/* 返回实际读到的字节数（≤ len）；EOF / len==0 → 0；失败 → -errno。 */
int64_t tmpfs_pages_read(inode_t* ino, uint64_t off, void* kbuf, uint64_t len);

/* 返回写入的字节数（== len）；失败 → -errno（-EISDIR / -ENOSPC / -ENOMEM /
 * -EFBIG / -EINVAL）。ENOSPC 在写任何字节之前判定（预算预扫）。 */
int64_t tmpfs_pages_write(inode_t* ino, uint64_t off, const void* kbuf,
                          uint64_t len);

/* 0 / -errno（-EISDIR）。缩小释放整页并零化尾页（I9）；扩大只改 i_size。 */
int tmpfs_truncate(inode_t* ino, uint64_t new_size);

/* M6-1：预分配 / 打洞（§5.2）。
 *   · mode == 0            → 补齐 [off, off+len) 的缺失页（清零），已有页不动，
 *                            成功后 i_size = max(i_size, off+len)；
 *   · FALLOC_FL_KEEP_SIZE  → 同上但不改 i_size；
 *   · PUNCH_HOLE|KEEP_SIZE → 释放区间内整页、零化首尾页子区间，i_size 不变；
 *   · 其余 mode / PUNCH 不带 KEEP_SIZE → -EOPNOTSUPP。
 * len == 0 → -EINVAL；off+len 溢出 → -EFBIG；目录 → -EISDIR。
 * ENOSPC 在分配任何页之前按「缺失页数 vs max_pages - nr_pages」一次判定。 */
int tmpfs_fallocate(inode_t* ino, uint32_t mode, uint64_t off, uint64_t len);

/* inode 销毁前释放全部 chunk（帧 + 记录 + nr_pages 计费）并收口页树。
 * 统一收口入口（2026-12-22 inode 销毁公共不变量，vfs_types.h）：
 *   · 先关借闸并撤全范围 BORROWED alias，再按 state 回收：RESIDENT 帧归还
 *     FPA、SWAPPED 槽经统一释放分派归还 storage、BORROWED alias 已退休；
 *     在途 kOnDma/FAULTING 线程态 IF=1 等 page_wait 落地后重试；
 *   · 成功：tree.pages 为空，无 pin/borrow/busy 残留，nr_pages 已回落，
 *     返回 0（*out_remaining = 0）。
 *   · fail-closed：SWAPPED 还槽失败时记录保留/放回 tree.pages（不删记录、
 *     不扣容量），返回负 errno；IF=0 无法等待在途 busy 返回 -EAGAIN；
 *     pin/borrow/busy 残留未清返回 -EBUSY；*out_remaining（非空）写入残留
 *     条目数。调用方不得持 host.lock/i_lock/sb->s_lock；线程态应 IF=1。
 *   · 销毁路径（tmpfs_destroy_inode）据返回与残留校验 fail-fast（panic_v2）。 */
int tmpfs_pages_release_all(inode_t* ino, uint64_t* out_remaining = nullptr);

/* ── H-2：inode_ops 读接口回调（D6 / §5.6.3）──
 *   · tmpfs_read_kernel：无副作用区间读（loader / private_file 播种源读）。
 *     逐页处理 [off, min(off+len, i_size))：RESIDENT 页 pin 后锁外拷出；
 *     命中非 RESIDENT（SWAPPED 等）暂返回错误（TODO H-6 swap-in）；洞直接
 *     填 0，不建页/不插树/不动 nr_pages；不改 atime/时间戳。返回实际读到
 *     的字节数（0..min(len, size-off)）或负 errno。 */
int64_t tmpfs_read_kernel(inode_t* ino, uint64_t off, void* kbuf,
                          uint64_t len);

/* ── H-3：inode_ops::page_miss_alloc 回调（D11 / §5.4 / §7.3）──
 * Inode host 页缓存 miss 时调用：与 write / fallocate 共用公共 chunk helper，
 * 统一完成「逻辑容量检查/预占 + 帧分配清零 + 插树 + pin + 失败回滚」，并在
 * 插入前复核 `page_off < i_size`（与 truncate 缩小收敛）。
 * 成功返回已 pin 的 RESIDENT chunk（*out_errno = 0）；失败返回 nullptr 并写
 * 负 errno（-ENOSPC / -ENOMEM / -EIO / -ERANGE / -EINVAL / -EISDIR）。 */
chunk* tmpfs_page_miss_alloc(inode_t* ino, uint64_t page_off, int* out_errno);

/* ── 4 个 OS 钩子 ──
 * kernel 实现见 pages_kernel.cpp；宿主单测提供桩。pages.cpp 只依赖这 4 个符号。 */
extern "C" uint64_t tmpfs_frame_alloc();               /* 返回 paddr；0 = 失败 */
extern "C" void     tmpfs_frame_free(uint64_t paddr);
extern "C" void*    tmpfs_frame_map(uint64_t paddr);   /* 可直接读写该帧的 VA */
extern "C" uint64_t tmpfs_time_us();                   /* 当前时间（微秒）；0 = 无时基 */
