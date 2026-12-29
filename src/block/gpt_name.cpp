/**
 * gpt_name.cpp — GPT 分区名 UTF-16LE → UTF-8（诊断专用）
 *
 * 名字只是日志字段：解码困难时用 U+FFFD 顶替，**绝不因此丢弃条目**。
 * 截断到 cap-1 字节并 NUL 结尾，保证 kshell 打印安全。
 */
#include "abi/base_types.h"
#include "gpt.h"

namespace kblk {
namespace gpt {
namespace detail {

namespace {

u16 rd16(const u8* p)
{
    return static_cast<u16>(p[0]) |
           (static_cast<u16>(p[1]) << 8);
}

} // namespace

void utf16le_to_utf8(const u8* raw, u32 raw_bytes,
                     char* out, u32 cap)
{
    if (out == nullptr || cap == 0) return;

    u32 o = 0;
    const u32 units = raw_bytes / 2u;

    auto put = [&](u32 cp) {
        u8 buf[4];
        u32 n = 0;
        if (cp <= 0x7Fu) {
            buf[n++] = static_cast<u8>(cp);
        } else if (cp <= 0x7FFu) {
            buf[n++] = static_cast<u8>(0xC0u | (cp >> 6));
            buf[n++] = static_cast<u8>(0x80u | (cp & 0x3Fu));
        } else if (cp <= 0xFFFFu) {
            buf[n++] = static_cast<u8>(0xE0u | (cp >> 12));
            buf[n++] = static_cast<u8>(0x80u | ((cp >> 6) & 0x3Fu));
            buf[n++] = static_cast<u8>(0x80u | (cp & 0x3Fu));
        } else {
            buf[n++] = static_cast<u8>(0xF0u | (cp >> 18));
            buf[n++] = static_cast<u8>(0x80u | ((cp >> 12) & 0x3Fu));
            buf[n++] = static_cast<u8>(0x80u | ((cp >> 6) & 0x3Fu));
            buf[n++] = static_cast<u8>(0x80u | (cp & 0x3Fu));
        }
        // 至少留 1 字节给 NUL；放不下就停（截断而非溢出）。
        if (o + n >= cap) return;
        for (u32 k = 0; k < n; ++k) out[o++] = static_cast<char>(buf[k]);
    };

    for (u32 i = 0; i < units; ++i) {
        u32 cp = rd16(raw + i * 2u);
        if (cp == 0) break;

        if (cp >= 0xD800u && cp <= 0xDBFFu) {          // 高位代理
            if (i + 1u < units) {
                const u32 lo = rd16(raw + (i + 1u) * 2u);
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
