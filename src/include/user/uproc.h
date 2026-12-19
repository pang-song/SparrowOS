#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * user/uproc.h — user 模块共享的 errno 符号名工具
 *
 * 成熟期错误语言只用标准 <cerrno> 的负 errno；本头不再定义任何自造 errno
 * 数值、事件树或历史错误构造器。
 * ════════════════════════════════════════════════════════════════════════ */

namespace uproc {

/* 把 errno 数值（接受正值或负的 rc）转成标准符号名，如 ENOENT / EINVAL。
 * 未知值返回 "E?"。纯只读、无副作用，可供 kshell / 日志打印失败原因。 */
const char* errno_name(int err);

}  // namespace uproc
