#pragma once
/* ════════════════════════════════════════════════════════════════════════
 * vfs/vfsmodule_err_definitions.h — VFS 模块错误树（KURD）定义（K6 编排）
 *
 * 树根：module_code::VFS（err_domain::FILE_SYSTEM）。
 * 纪律：Docs/ModuleErrorTree.md（五层模型、[0x00,0x100) 公共 /
 *       [0x100,0xFFF] 事件私有原因分区、UPPER_CASE 命名、reason 十六进制）。
 *
 * 本位只放 VFS 的稳定拓扑定义；KURD_t 构造在业务代码处按
 * 「模板/字段 → event_code → reason」进行，不在头文件里生成运行期对象。
 * ════════════════════════════════════════════════════════════════════════ */
#include <stdint.h>
#include "abi/os_error_definitions.h"

namespace VFSMODULE_LOCATIONS {

/* VFS 模块的 in_module_location：模块内稳定子系统标识，不绑定行号/函数
 * 地址/版本号。0 保留为 INVALID（全局约定，不使用）。 */
constexpr uint8_t LOCATION_CODE_KSHELL_VFS_CMD = 0x01;

/* 命令层（kshell 的 pwd/cd/ls/mkdir/rmdir/touch/rm/cat）：
 * 每条命令是一个事件；参数/用法错误、会话/视图不可用、堆耗尽以及
 * VFS 语义层返回的 errno（显式映射到符号原因码，不裸塞 errno 数值）
 * 均在 COMMON_FAIL_REASONS 下共享。
 *
 * reason 分区（本 location 下所有事件统一）：
 *   [0x00, 0x100)  COMMON_FAIL_REASONS  <location, FAIL>
 *   [0x100, 0xFFF] <event>_results::FAIL_REASONS  <location, event, FAIL>
 */
namespace KSHELL_VFS_CMD_EVENTS {

    /* ── 公共 FAIL 原因 [0x00, 0x100) ─────────────────────────────────
     * 跨 8 条 VFS 命令共享的原因码。 */
    namespace COMMON_FAIL_REASONS {
        /* 命令层参数 / 会话 / 资源（0x00..0x0F） */
        constexpr uint16_t REASON_WRONG_ARGUMENT_COUNT = 0x00; /* usage: token 数不符 */
        constexpr uint16_t REASON_EMPTY_PATH           = 0x01; /* 空路径 token */
        constexpr uint16_t REASON_PATH_TOO_LONG        = 0x02; /* 超过 VFS_PATH_MAX-1 或拷贝失败 */
        constexpr uint16_t REASON_NO_KSHELL_VIEW       = 0x03; /* kshell view 未就绪 */
        constexpr uint16_t REASON_NO_SESSION_CWD       = 0x04; /* 会话 cwd 不可用（相对路径拒绝） */
        constexpr uint16_t REASON_OUT_OF_MEMORY        = 0x05; /* 命令层堆缓冲分配失败 */
        constexpr uint16_t REASON_UNMAPPED_ERRNO       = 0x06; /* 未列入映射的 errno 兜底 */

        /* VFS 语义层 errno 的显式映射（0x10..0x3F）
         * 数值是 VFS 原因命名空间里独立分配的符号码（映射由显式 switch
         * 决定，不把 errno 数值经算术转换直接塞进 reason）；映射集中在
         * kshell_fs_commands.cpp 的 vfs_cmd_reason_from_errno()。
         * 覆盖 abi/usercall_abi.h 冻结的全部 VFS errno 常量 + 基础 errno。 */
        constexpr uint16_t REASON_ERRNO_PERM        = 0x10; /* EPERM */
        constexpr uint16_t REASON_ERRNO_NOENT       = 0x11; /* ENOENT */
        constexpr uint16_t REASON_ERRNO_INTR        = 0x12; /* EINTR */
        constexpr uint16_t REASON_ERRNO_IO          = 0x13; /* EIO */
        constexpr uint16_t REASON_ERRNO_NXIO        = 0x14; /* ENXIO */
        constexpr uint16_t REASON_ERRNO_NOEXEC      = 0x15; /* ENOEXEC */
        constexpr uint16_t REASON_ERRNO_ACCES       = 0x16; /* EACCES */
        constexpr uint16_t REASON_ERRNO_BUSY        = 0x17; /* EBUSY */
        constexpr uint16_t REASON_ERRNO_EXIST       = 0x18; /* EEXIST */
        constexpr uint16_t REASON_ERRNO_XDEV        = 0x19; /* EXDEV */
        constexpr uint16_t REASON_ERRNO_NODEV       = 0x1A; /* ENODEV */
        constexpr uint16_t REASON_ERRNO_NOTDIR      = 0x1B; /* ENOTDIR */
        constexpr uint16_t REASON_ERRNO_ISDIR       = 0x1C; /* EISDIR */
        constexpr uint16_t REASON_ERRNO_INVAL       = 0x1D; /* EINVAL */
        constexpr uint16_t REASON_ERRNO_NFILE       = 0x1E; /* ENFILE */
        constexpr uint16_t REASON_ERRNO_MFILE       = 0x1F; /* EMFILE */
        constexpr uint16_t REASON_ERRNO_NOSPC       = 0x20; /* ENOSPC */
        constexpr uint16_t REASON_ERRNO_ROFS        = 0x21; /* EROFS */
        constexpr uint16_t REASON_ERRNO_NAMETOOLONG = 0x22; /* ENAMETOOLONG */
        constexpr uint16_t REASON_ERRNO_NOTEMPTY    = 0x23; /* ENOTEMPTY */
        constexpr uint16_t REASON_ERRNO_LOOP        = 0x24; /* ELOOP */
        constexpr uint16_t REASON_ERRNO_BADF        = 0x25; /* EBADF */
        constexpr uint16_t REASON_ERRNO_AGAIN       = 0x26; /* EAGAIN */
        constexpr uint16_t REASON_ERRNO_NOMEM       = 0x27; /* ENOMEM */
        constexpr uint16_t REASON_ERRNO_FAULT       = 0x28; /* EFAULT */
        constexpr uint16_t REASON_ERRNO_FBIG        = 0x29; /* EFBIG */
        constexpr uint16_t REASON_ERRNO_NOTTY       = 0x2A; /* ENOTTY */
        constexpr uint16_t REASON_ERRNO_MLINK       = 0x2B; /* EMLINK */
        constexpr uint16_t REASON_ERRNO_PIPE        = 0x2C; /* EPIPE */
        constexpr uint16_t REASON_ERRNO_RANGE       = 0x2D; /* ERANGE */
        constexpr uint16_t REASON_ERRNO_OVERFLOW    = 0x2E; /* EOVERFLOW */
        constexpr uint16_t REASON_ERRNO_OPNOTSUPP   = 0x2F; /* EOPNOTSUPP */
        constexpr uint16_t REASON_ERRNO_NOSYS       = 0x30; /* ENOSYS */
        constexpr uint16_t REASON_ERRNO_TIMEDOUT    = 0x31; /* ETIMEDOUT */
    }

    /* ── 公共 FATAL 原因 [0x00, 0x100) ───────────────────────────────
     * 每 location 必须存在；当前命令层无内部状态损坏的 fatal 出口，
     * 保留 [0x00, 0x100) 扩展权。 */
    namespace COMMON_FATAL_REASONS { }

    /* ── 事件编码（<location, event>） ───────────────────────────────
     * 0 = 生命周期初始化、0xFF = 生命周期结束（全局约定，本层无对应
     * 生命周期事件）；8 条日常 VFS 命令各占一个操作语义事件。 */
    constexpr uint8_t EVENT_CODE_PWD   = 0x01;
    constexpr uint8_t EVENT_CODE_CD    = 0x02;
    constexpr uint8_t EVENT_CODE_LS    = 0x03;
    constexpr uint8_t EVENT_CODE_MKDIR = 0x04;
    constexpr uint8_t EVENT_CODE_RMDIR = 0x05;
    constexpr uint8_t EVENT_CODE_TOUCH = 0x06;
    constexpr uint8_t EVENT_CODE_RM    = 0x07;
    constexpr uint8_t EVENT_CODE_CAT   = 0x08;

    /* ── 事件私有原因 [0x100, 0xFFF] ───────────────────────────────── */

    namespace pwd_results {
        namespace FAIL_REASONS {
            /* 公共 FAIL 原因由 COMMON_FAIL_REASONS 提供 */
        }
    }

    namespace cd_results {
        namespace FAIL_REASONS {
            /* cd 无参时 HOME 未设置或为空（命令层语义，不是 VFS 路径不存在）。 */
            constexpr uint16_t REASON_HOME_NOT_SET = 0x100;
        }
    }

    namespace ls_results {
        namespace FAIL_REASONS {
            /* 公共 FAIL 原因由 COMMON_FAIL_REASONS 提供 */
        }
    }

    namespace mkdir_results {
        namespace FAIL_REASONS {
            /* 公共 FAIL 原因由 COMMON_FAIL_REASONS 提供 */
        }
    }

    namespace rmdir_results {
        namespace FAIL_REASONS {
            /* rmdir 会话 cwd 守卫拒绝删除当前工作目录（输出仍按 EBUSY）。 */
            constexpr uint16_t REASON_TARGET_IS_SESSION_CWD = 0x100;
        }
    }

    namespace touch_results {
        namespace FAIL_REASONS {
            /* 公共 FAIL 原因由 COMMON_FAIL_REASONS 提供 */
        }
    }

    namespace rm_results {
        namespace FAIL_REASONS {
            /* 公共 FAIL 原因由 COMMON_FAIL_REASONS 提供 */
        }
    }

    namespace cat_results {
        namespace FAIL_REASONS {
            /* 公共 FAIL 原因由 COMMON_FAIL_REASONS 提供 */
        }
    }

}  // namespace KSHELL_VFS_CMD_EVENTS

}  // namespace VFSMODULE_LOCATIONS
