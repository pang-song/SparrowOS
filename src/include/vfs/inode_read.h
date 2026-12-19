#pragma once

#include <cerrno>

/* ────────────────────────────────────────────────────────────────────────
 * vfs/inode_read.h — 无页缓存副作用的内核区间读包装（D6 / §5.6.2）
 *
 * 供 loader（elf_image 读 ELF header/phdr）与 private_file_t 播种源读共用：
 * 直通 inode_ops::read_kernel；不伪造 file_t、不碰 f_pos / atime / s_vfs_lock /
 * i_rwsem、不分配源页、不回填源页缓存（C9，D13）。
 * 不做循环补读（长读由调用方按短读循环）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>

struct inode_t;

/* 校验 ino / i_op / read_kernel 非空；len==0 返回 0（kbuf 可空）；
 * kbuf 空且 len>0 → -EINVAL；off+len 溢出 → -EFBIG；
 * 其余直通 i_op->read_kernel。失败返回负 errno，成功返回读到的字节数
 * （可能短读到 EOF）。 */
int64_t vfs_inode_read_kernel(inode_t* ino, uint64_t off,
                              void* kbuf, uint64_t len);
