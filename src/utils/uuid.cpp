/**
 * uuid.cpp — RavenFS volume UUID 的文本解析 / 格式化 / 比较
 *
 * 契约与语义见 util/uuid.h。本 TU 只依赖 <stdint.h>，可被 init.elf、
 * panic.elf 与宿主侧同时链接；不用 libc（strlen/strtoul 一律不碰），
 * 也不引入异常/RTTI。
 *
 * 解析口径与拆分前 nvme_init_env.cpp 的静态实现逐字一致（长度必须 36、
 * 分隔符必须在 8/13/18/23 位、十六进制大小写皆可），因此 init.elf 找盘
 * 的行为不因这次抽取改变。
 */
#include "util/uuid.h"

namespace uuid {

namespace {

int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

} // namespace

bool parse_text(const char* text, uint8_t out[raw_bytes])
{
    if (text == nullptr) return false;

    // 严格 36 字符 + 4 个 '-' 的位置；其余必须成对是 hex。
    uint32_t len = 0;
    while (text[len] != '\0') ++len;
    if (len != text_bytes) return false;
    if (text[8] != '-' || text[13] != '-' || text[18] != '-' || text[23] != '-')
        return false;

    uint32_t oi = 0;
    for (uint32_t i = 0; i < text_bytes; ) {
        if (text[i] == '-') { ++i; continue; }
        const int hi = hex_nibble(text[i]);
        const int lo = (i + 1 < text_bytes) ? hex_nibble(text[i + 1]) : -1;
        if (hi < 0 || lo < 0 || oi >= raw_bytes) return false;
        out[oi++] = static_cast<uint8_t>((hi << 4) | lo);
        i += 2;
    }
    return oi == raw_bytes;
}

void format_text(const uint8_t raw[raw_bytes], char out[text_bytes + 1])
{
    if (out == nullptr) return;
    if (raw == nullptr) { out[0] = '\0'; return; }

    static const char hex[] = "0123456789abcdef";
    uint32_t oi = 0;
    for (uint32_t i = 0; i < raw_bytes; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[oi++] = '-';
        out[oi++] = hex[(raw[i] >> 4) & 0xF];
        out[oi++] = hex[raw[i] & 0xF];
    }
    out[oi] = '\0';
}

bool is_zero(const uint8_t raw[raw_bytes])
{
    if (raw == nullptr) return true;
    for (uint32_t i = 0; i < raw_bytes; ++i) {
        if (raw[i] != 0) return false;
    }
    return true;
}

bool equal(const uint8_t a[raw_bytes], const uint8_t b[raw_bytes])
{
    if (a == nullptr || b == nullptr) return false;
    for (uint32_t i = 0; i < raw_bytes; ++i) {
        if (a[i] != b[i]) return false;
    }
    return true;
}

} // namespace uuid
