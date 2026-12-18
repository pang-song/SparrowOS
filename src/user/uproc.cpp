/* ════════════════════════════════════════════════════════════════════════
 * user/uproc.cpp — user 模块内部 KURD 构造器实现（见 user/uproc.h）
 * ════════════════════════════════════════════════════════════════════════ */

#include "user/uproc.h"

#include "abi/usercall_abi.h"   // VFS errno 常量（errno_name 的案名表）

namespace uproc {

KURD_t mk(uint16_t result, uint16_t reason, uint8_t ev, uint8_t level)
{
    /* 7 参构造：result, reason, module_code, mod_loc, event, level, domain */
    return KURD_t(result, reason, module_code::USER_KERNEL_ABI, 0,
                  ev, level, err_domain::USER);
}

KURD_t fail(uint16_t reason, uint8_t ev)
{
    return mk(result_code::FAIL, reason, ev, level_code::ERROR);
}

KURD_t ok(uint8_t ev)
{
    return mk(result_code::SUCCESS, 0, ev, level_code::INFO);
}

const char* errno_name(uint16_t reason)
{
    switch (reason) {
    case EPERM_V:        return "EPERM";
    case ENOENT:         return "ENOENT";
    case EIO:            return "EIO";
    case ENOEXEC:        return "ENOEXEC";
    case ENOMEM:         return "ENOMEM";
    case EACCES_V:       return "EACCES";
    case EFAULT:         return "EFAULT";
    case EBUSY:          return "EBUSY";
    case EEXIST_V:       return "EEXIST";
    case ENODEV_V:       return "ENODEV";
    case ENOTDIR_V:      return "ENOTDIR";
    case EISDIR_V:       return "EISDIR";
    case EINVAL:         return "EINVAL";
    case EFBIG_V:        return "EFBIG";
    case ENOSPC_V:       return "ENOSPC";
    case EROFS_V:        return "EROFS";
    case ERANGE_V:       return "ERANGE";
    case ENAMETOOLONG_V: return "ENAMETOOLONG";
    case ENOTEMPTY_V:    return "ENOTEMPTY";
    case ELOOP_V:        return "ELOOP";
    case EOPNOTSUPP_V:   return "EOPNOTSUPP";
    default:             return "E?";
    }
}

}  // namespace uproc
