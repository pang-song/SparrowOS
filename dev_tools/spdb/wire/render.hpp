/**
 * render.hpp — 记录 → 文本（级别名 / 墙钟 / 转义）
 *
 * 渲染全部归 tester（SUT 只送二进制，见 SUT 草案 §2.2）。本文件只做
 * 三件纯函数式的事，不碰 I/O、不碰状态：
 *   · level 数值 → 级别名（口径 = 内核 `klog::level_t`）；
 *   · `wall_us`（UTC 微秒）→ `YYYY-MM-DDTHH:MM:SS.ffffff`，可切本地/UTC；
 *   · 正文转义：`\` / 换行 / Tab / NUL / CR，保证一条记录一行。
 */

#pragma once

#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>

namespace spdbrender {

/// 内核 `klog::level_t`：INVALID=0 < INFO=1 < NOTICE=2 < WARNING=3 <
/// ERROR=4 < FATAL=5。未知名保持数字形态，避免前台把未来级别显示成空。
inline const char* level_name(uint8_t level)
{
    switch (level) {
    case 0: return "INVALID";
    case 1: return "INFO";
    case 2: return "NOTICE";
    case 3: return "WARNING";
    case 4: return "ERROR";
    case 5: return "FATAL";
    default: return nullptr;
    }
}

inline std::string level_name_str(uint8_t level)
{
    const char* n = level_name(level);
    if (n != nullptr)
        return std::string(n);
    char buf[16];
    std::snprintf(buf, sizeof buf, "LEVEL%u", static_cast<unsigned>(level));
    return std::string(buf);
}

/// run_end.status → 摘要里的短名（0=ok 是 E2E 的判据字符串）。
inline const char* run_status_name(uint32_t status)
{
    switch (status) {
    case 0: return "ok";
    case 1: return "unknown_cmd";
    case 2: return "parse_error";
    case 3: return "too_long";
    case 4: return "internal";
    default: return "status_unknown";
    }
}

/// SUT bye.reason → 短名。
inline const char* bye_reason_name(uint16_t reason)
{
    switch (reason) {
    case 0: return "exit";
    case 1: return "reset";
    case 2: return "shutdown";
    case 3: return "offline";
    case 4: return "panic";
    default: return "unknown";
    }
}

/// `wall_us` → `YYYY-MM-DDTHH:MM:SS.ffffff`（UTC 微秒 → 显示时区）。
/// wall_us == 0 表示「无时基」→ `-`（不要用 0 冒充 1970 年）。
inline std::string wall_str(uint64_t wall_us, bool utc)
{
    if (wall_us == 0)
        return "-";

    const time_t sec = static_cast<time_t>(wall_us / 1000000ull);
    const unsigned usec = static_cast<unsigned>(wall_us % 1000000ull);

    struct tm tm_buf {};
    struct tm* tm = utc ? ::gmtime_r(&sec, &tm_buf) : ::localtime_r(&sec, &tm_buf);
    if (tm == nullptr)
        return "-";

    char date[32];
    std::strftime(date, sizeof date, "%Y-%m-%dT%H:%M:%S", tm);

    char out[48];
    std::snprintf(out, sizeof out, "%s.%06u", date, usec);
    return std::string(out);
}

/// 正文转义：反斜杠先转（否则 `\n` 会和真实换行的转义歧义），
/// 再换行/Tab/NUL/CR。其它字节（含 UTF-8）原样保留。
///
/// 结尾行终止符例外（2026-12-03 实机反馈「每行尾巴挂着 `\n`」）：
/// SUT 的每条记录 body 都以一个换行结尾 —— kshell 的输出前端就是按
/// 「记录不成行则补行」假设写的（`src/kshell_v2/kshell_v2_screen.cpp::
/// emit_visit`），命令格式串（如 `"=== APIC Status ===\n"`）也自带
/// `\n`。CLI 输出每列记录时自己已经补了行终止符；再把 body 结尾那个
/// 换行转义成字面量 `\n`，终端上就会看到它。
///
/// 所以这里先剥掉**一个**结尾换行序列（`\n` 或 `\r\n`）再转义：
/// 记录 = 一行，正文的内部换行/Tab 仍按契约转义，保证四列一行不被破坏。
inline std::string escape_body(const std::string& body)
{
    size_t end = body.size();
    if (end > 0 && body[end - 1] == '\n') {
        --end;
        if (end > 0 && body[end - 1] == '\r')
            --end;
    }

    std::string out;
    out.reserve(end + 8);
    for (size_t i = 0; i < end; ++i) {
        const unsigned char c = static_cast<unsigned char>(body[i]);
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\t': out += "\\t"; break;
        case '\r': out += "\\r"; break;
        case '\0': out += "\\0"; break;
        default:   out.push_back(static_cast<char>(c)); break;
        }
    }
    return out;
}

}  // namespace spdbrender
