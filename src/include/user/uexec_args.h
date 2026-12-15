#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * user/uexec_args.h — kshell `uexec` 参数语法纯逻辑（宿主可测）
 *
 * 语法：
 *   uexec <path> <timeout_us> [--mt_cpu_mask 0x<hex>]
 *   uexec [--mt_cpu_mask 0x<hex>] <path> <timeout_us>
 *
 * 规则（Docs/SparrowOS_user_call/thread_cpu_mask_getcpu_draft.md §3）：
 *   · 选项前后位置都接受；
 *   · 其余恰好两个位置参数（path 在前、timeout 在后）；
 *   · 重复 --mt_cpu_mask / 未知 `--*` 拒绝；
 *   · mask 必须 `0x` / `0X` 前缀，不允许裸串；前缀后 1..16 个 hex 数字；
 *     空串/超 64 位/非法字符拒绝；值 0 合法 = 不限制。
 *
 * 本头只做「token 结构 + 十六进制掩码」解析，不依赖 kshell 的 token_t；
 * 数值 timeout 仍由命令层用 token_to_uint64 解析（保持旧词法口径）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stddef.h>
#include <stdint.h>

namespace usys_uexec {

struct token_view {
    const char* str = nullptr;
    size_t      len = 0;
};

struct parsed_args {
    token_view path;
    token_view timeout;
    size_t     path_index    = 0;   /* args[] 下标（不含命令名） */
    size_t     timeout_index = 0;
    uint64_t   mt_cpu_mask   = 0;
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

/* 解析 tokens[1..]（不含命令名）。成功返回 true 并填 out；失败 false。 */
inline bool parse_args(const token_view* args, size_t nargs, parsed_args* out)
{
    if (args == nullptr || out == nullptr) return false;
    *out = parsed_args{};

    bool have_flag = false;
    bool have_path = false;
    bool have_timeout = false;

    for (size_t i = 0; i < nargs; ++i) {
        const token_view t = args[i];
        if (t.str == nullptr) return false;

        /* 任何以 `--` 开头的 token 都是选项；只认 --mt_cpu_mask。 */
        if (t.len >= 2 && t.str[0] == '-' && t.str[1] == '-') {
            if (!token_equals(t, "--mt_cpu_mask")) return false;
            if (have_flag) return false;
            if (i + 1 >= nargs) return false;
            const token_view mv = args[++i];
            uint64_t mask = 0;
            if (!parse_hex_mask(mv.str, mv.len, &mask)) return false;
            out->mt_cpu_mask = mask;
            have_flag = true;
            continue;
        }

        if (!have_path) {
            out->path = t;
            out->path_index = i;
            have_path = true;
        } else if (!have_timeout) {
            out->timeout = t;
            out->timeout_index = i;
            have_timeout = true;
        } else {
            return false;
        }
    }

    return have_path && have_timeout;
}

}  // namespace usys_uexec
