#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * user/cmd_arg_util.h — kshell 命令参数语法纯逻辑（宿主可测）
 *
 * 来源：原 user/uexec_args.h 的 token 视图与十六进制掩码解析；uexec 退役后
 *   被 `run --mt_cpu_mask` 等命令继续复用，只保留仍在用的通用解析器。
 *
 * 规则（Docs/SparrowOS_user_call/thread_cpu_mask_getcpu_draft.md §3）：
 *   · mask 必须 `0x` / `0X` 前缀，不允许裸串；前缀后 1..16 个 hex 数字；
 *     空串/超 64 位/非法字符拒绝；值 0 合法 = 不限制。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stddef.h>
#include <stdint.h>

namespace usys_cmd {

struct token_view {
    const char* str = nullptr;
    size_t      len = 0;
};

inline int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* 严格 0x/0X 前缀 + 1..16 个十六进制数字。 */
inline bool parse_hex_mask(const char* s, size_t len, uint64_t* out)
{
    if (s == nullptr || out == nullptr) return false;
    if (len < 3) return false;                    /* "0x" + >=1 digit */
    if (s[0] != '0' || (s[1] != 'x' && s[1] != 'X')) return false;
    const size_t digits = len - 2;
    if (digits == 0 || digits > 16) return false;

    uint64_t v = 0;
    for (size_t i = 2; i < len; ++i) {
        const int d = hex_digit(s[i]);
        if (d < 0) return false;
        v = (v << 4) | (uint64_t)d;
    }
    *out = v;
    return true;
}

inline bool token_equals(token_view t, const char* lit)
{
    if (t.str == nullptr || lit == nullptr) return false;
    size_t i = 0;
    for (; i < t.len; ++i) {
        if (lit[i] == '\0' || t.str[i] != lit[i]) return false;
    }
    return lit[i] == '\0';
}

}  // namespace usys_cmd
