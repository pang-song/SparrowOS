/* ────────────────────────────────────────────────────────────────────────
 * vfs/inode_read.cpp — vfs_inode_read_kernel 包装（H-2 / D6 / §5.6.2）
 *
 * 只做参数/空指针/溢出校验后直通 inode_ops::read_kernel；不循环补读、
 * 不造 file_t、不推进 f_pos、不取任何锁、不改 atime。
 * 本文件**没有任何 klog 输出**。
 * ──────────────────────────────────────────────────────────────────────── */

#include "abi/base_types.h"
#include <cerrno>
#include "vfs/inode_read.h"

#include "vfs/inode.h"
#include "abi/usercall_abi.h"   /* EINVAL / EFBIG */

i64 vfs_inode_read_kernel(inode_t* ino, u64 off,
                              void* kbuf, u64 len)
{
    if (!ino || !ino->i_op || !ino->i_op->read_kernel) {
        return -static_cast<i64>(EINVAL);
    }
    if (len == 0) return 0;      /* kbuf 可空：0 字节读是合法空操作 */
    if (!kbuf) return -static_cast<i64>(EINVAL);
    if (off > ~0ull - len) return -static_cast<i64>(EFBIG);
    return ino->i_op->read_kernel(ino, off, kbuf, len);
}
