/**
 * kblk_status.cpp — status 枚举的名字表（kshell / 日志用）
 *
 * 契约见 block_device.hpp：实现放 .cpp，避免头文件里的大 switch。
 * 新增 status 枚举值时这里必须同步（编译器的 -Wswitch 会提醒）。
 */
#include "block_device.hpp"

namespace kblk {

const char* status_name(status s) {
    switch (s) {
        case status::ok:           return "ok";
        case status::bad_param:    return "bad_param";
        case status::out_of_range: return "out_of_range";
        case status::unsupported:  return "unsupported";
        case status::no_resource:  return "no_resource";
        case status::io_error:     return "io_error";
        case status::not_ready:    return "not_ready";
        case status::rejected:     return "rejected";
    }
    return "<unknown>";
}

} // namespace kblk
