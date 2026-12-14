#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * fs/tmpfs/tmpfs_pages.h — tmpfs 页数据面（0.2.0，M2-2b）
 *
 * 本头只暴露「字节偏移 → inode.tree.pages」这一条数据面，**不依赖任何 OS
 * 设施**：帧分配 / 映射 / 时基通过 4 个 `extern "C"` 钩子注入，
 *   · kernel 实现：`src/fs/tmpfs/pages_kernel.cpp`
 *     （FreePagesAllocator + PHYACC_VA + ktime）；
 *   · 宿主单测：`src/tests/tmpfs_host_test.cpp` 提供 malloc 桩。
 * 这样 `pages.cpp` 可以被宿主测试直接链接，不需要伪造 FPA / 页表窗口。
 *
 * 语义（契约来源 §3.9 / §3.10 / §5.2）：
 *   · 洞 = 无 chunk：read 未命中填 0，不分配；write 未命中才分配零页；
 *   · 计费：新页 `nr_pages++`、释放 `nr_pages--`，都在 `sb->s_lock` 内；
 *   · pin 协议：读/写拿 `host.lock` 找到/建 chunk 后 `pin_count++`，放锁再
 *     memcpy，再拿锁 `pin_count--`；禁止持 `host.lock` 做长拷贝；
 *   · offset 一律是**文件内字节偏移**（不是页号）。
 *
 * 调用方纪律：`read` / `write` / `truncate` 由 VFS 层持 `i_rwsem` 调用
 * （read 共享、write/truncate 独占），本层**不取** `i_rwsem` / `s_vfs_lock`、
 * 不打印。`inode_ops::truncate` 直接指向 `tmpfs_truncate`。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

struct inode_t;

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

/* inode 销毁前释放全部 chunk（帧 + 记录 + nr_pages 计费）。 */
void tmpfs_pages_release_all(inode_t* ino);

/* ── H-2：inode_ops 读接口两回调（D6 / §5.6.3）──
 *   · tmpfs_readpage：Inode host 页缓存 miss 填充。tmpfs 内容全在
 *     ino->tree.pages；能走到 miss 只能是稀疏洞/truncate 后空洞，kva 已由
 *     调用方清零 → 直接返回 0，不碰树/不分配。
 *   · tmpfs_read_kernel：无副作用区间读（loader / private_file 播种源读）。
 *     逐页处理 [off, min(off+len, i_size))：RESIDENT 页 pin 后锁外拷出；
 *     命中非 RESIDENT（SWAPPED 等）暂返回错误（TODO H-6 swap-in）；洞直接
 *     填 0，不建页/不插树/不动 nr_pages；不改 atime/时间戳。返回实际读到
 *     的字节数（0..min(len, size-off)）或负 errno。 */
int     tmpfs_readpage(inode_t* ino, uint64_t page_off, void* kva);
int64_t tmpfs_read_kernel(inode_t* ino, uint64_t off, void* kbuf,
                          uint64_t len);

/* ── 4 个 OS 钩子 ──
 * kernel 实现见 pages_kernel.cpp；宿主单测提供桩。pages.cpp 只依赖这 4 个符号。 */
extern "C" uint64_t tmpfs_frame_alloc();               /* 返回 paddr；0 = 失败 */
extern "C" void     tmpfs_frame_free(uint64_t paddr);
extern "C" void*    tmpfs_frame_map(uint64_t paddr);   /* 可直接读写该帧的 VA */
extern "C" uint64_t tmpfs_time_us();                   /* 当前时间（微秒）；0 = 无时基 */
