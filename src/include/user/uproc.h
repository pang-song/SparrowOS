#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * user/uproc.h — user 模块内部共享的 KURD 构造器（draft，非契约）
 *
 * 只在 src/user/ 下的实现文件与 process 创建/装载相关代码里使用；不对外暴露。
 * 拓扑：module_code = USER_KERNEL_ABI，err_domain = USER；
 *       event = LOOKUP/IMAGE/ELF/PROCESS/VMA/STACK/LAUNCH；
 *       reason = errno（2/5/8/12/16/22）。
 * 正式编排由设计方拍板，此处先把散落的 7 参构造收成一处。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

#include "abi/os_error_definitions.h"   // KURD_t

namespace uproc {

/* errno（asm-generic/errno*.h） */
constexpr uint16_t ENOENT  = 2;
constexpr uint16_t EIO     = 5;
constexpr uint16_t ENOEXEC = 8;
constexpr uint16_t ENOMEM  = 12;
constexpr uint16_t EBUSY   = 16;
constexpr uint16_t EINVAL  = 22;
constexpr uint16_t EFAULT  = 14;

/* 本模块自用事件码（与 reason 组成可检索的 KURD） */
namespace ev {
constexpr uint8_t LOOKUP  = 1;
constexpr uint8_t IMAGE   = 2;
constexpr uint8_t ELF     = 3;
constexpr uint8_t PROCESS = 4;
constexpr uint8_t VMA     = 5;
constexpr uint8_t STACK   = 6;
constexpr uint8_t LAUNCH  = 7;
constexpr uint8_t COPY    = 8;   // user_mem：安全读写用户内存
}  // namespace ev

KURD_t mk(uint16_t result, uint16_t reason, uint8_t ev, uint8_t level);
KURD_t fail(uint16_t reason, uint8_t ev);
KURD_t ok(uint8_t ev);

const char* errno_name(uint16_t reason);

}  // namespace uproc
