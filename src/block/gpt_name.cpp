/**
 * gpt_name.cpp — GPT 分区名 UTF-16LE → UTF-8（诊断专用）
 *
 * 名字只是日志字段：解码困难时用 U+FFFD 顶替，**绝不因此丢弃条目**。
 * 截断到 cap-1 字节并 NUL 结尾，保证 kshell 打印安全。
 */
#include "gpt.h"

namespace kblk {
namespace gpt {
namespace detail {

namespace {

uint16_t rd16(const uint8_t* p)
{
    return static_cast<uint16_t>(p[0]) |
           (static_cast<uint16_t>(p[1]) << 8);
}

} // namespace

void utf16le_to_utf8(const uint8_t* raw, uint32_t raw_bytes,
                     char* out, uint32_t cap)
{
    if (out == nullptr || cap == 0) return;

    uint32_t o = 0;
    const uint32_t units = raw_bytes / 2u;

    auto put = [&](uint32_t cp) {
        uint8_t buf[4];
        uint32_t n = 0;
        if (cp <= 0x7Fu) {
            buf[n++] = static_cast<uint8_t>(cp);
        } else if (cp <= 0x7FFu) {
            buf[n++] = static_cast<uint8_t>(0xC0u | (cp >> 6));
            buf[n++] = static_cast<uint8_t>(0x80u | (cp & 0x3Fu));
        } else if (cp <= 0xFFFFu) {
            buf[n++] = static_cast<uint8_t>(0xE0u | (cp >> 12));
            buf[n++] = static_cast<uint8_t>(0x80u | ((cp >> 6) & 0x3Fu));
            buf[n++] = static_cast<uint8_t>(0x80u | (cp & 0x3Fu));
        } else {
            buf[n++] = static_cast<uint8_t>(0xF0u | (cp >> 18));
            buf[n++] = static_cast<uint8_t>(0x80u | ((cp >> 12) & 0x3Fu));
            buf[n++] = static_cast<uint8_t>(0x80u | ((cp >> 6) & 0x3Fu));
            buf[n++] = static_cast<uint8_t>(0x80u | (cp & 0x3Fu));
        }
        // 至少留 1 字节给 NUL；放不下就停（截断而非溢出）。
        if (o + n >= cap) return;
        for (uint32_t k = 0; k < n; ++k) out[o++] = static_cast<char>(buf[k]);
    };

    for (uint32_t i = 0; i < units; ++i) {
        uint32_t cp = rd16(raw + i * 2u);
        if (cp == 0) break;

        if (cp >= 0xD800u && cp <= 0xDBFFu) {          // 高位代理
            if (i + 1u < units) {
                const uint32_t lo = rd16(raw + (i + 1u) * 2u);
                if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                    cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                    ++i;
                } else {
                    cp = 0xFFFDu;
                }
            } else {
                cp = 0xFFFDu;
            }
        } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {   // 孤立低位代理
            cp = 0xFFFDu;
        }

        put(cp);
        if (o + 4u >= cap) break;
    }

    out[o] = '\0';
}

} // namespace detail
} // namespace gpt
} // namespace kblk
