/* ════════════════════════════════════════════════════════════════════════
 * user/uproc.cpp — user 模块 errno 符号名工具（见 user/uproc.h）
 * ════════════════════════════════════════════════════════════════════════ */

#include "user/uproc.h"

#include <cerrno>

namespace uproc {

const char* errno_name(int err)
{
    if (err < 0) err = -err;
    switch (err) {
    case EPERM:        return "EPERM";
    case ENOENT:       return "ENOENT";
    case ESRCH:        return "ESRCH";
    case EINTR:        return "EINTR";
    case EIO:          return "EIO";
    case EBADF:        return "EBADF";
    case EAGAIN:       return "EAGAIN";
    case ENOMEM:       return "ENOMEM";
    case EACCES:       return "EACCES";
    case EFAULT:       return "EFAULT";
    case EBUSY:        return "EBUSY";
    case EEXIST:       return "EEXIST";
    case ENODEV:       return "ENODEV";
    case ENOTDIR:      return "ENOTDIR";
    case EISDIR:       return "EISDIR";
    case EINVAL:       return "EINVAL";
    case ENFILE:       return "ENFILE";
    case EMFILE:       return "EMFILE";
    case EFBIG:        return "EFBIG";
    case ENOSPC:       return "ENOSPC";
    case EROFS:        return "EROFS";
    case ERANGE:       return "ERANGE";
    case ENAMETOOLONG: return "ENAMETOOLONG";
    case ENOSYS:       return "ENOSYS";
    case ENOTEMPTY:    return "ENOTEMPTY";
    case ELOOP:        return "ELOOP";
    case EOPNOTSUPP:   return "EOPNOTSUPP";
    case ETIMEDOUT:    return "ETIMEDOUT";
    default:           return "E?";
    }
}

}  // namespace uproc
