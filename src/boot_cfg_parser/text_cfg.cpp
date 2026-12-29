// ════════════════════════════════════════════════════════════════
// text_cfg.cpp — 纯文本键值配置解析（语法见 Docs/text_config_syntax_draft.md）
//
// 只做词法/行切分：把 "key = value  # 注释" 切成 (key,value) 切片。
// 类型解释、范围钳位、未知键策略全部留给消费端。
// 无依赖、无堆、无浮点、无输出 —— 摸黑阶段可直接调用。
// ════════════════════════════════════════════════════════════════
#include "abi/base_types.h"
#include "util/text_cfg.h"

namespace {

bool is_ws(char c)
{
    return c == ' ' || c == '\t' || c == '\r';
}

// key 字符集：A-Z a-z 0-9 . _ -
bool is_key_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
}

// value 只允许可打印 ASCII（0x20..0x7E）
bool is_printable(char c)
{
    const unsigned char u = (unsigned char)c;
    return u >= 0x20u && u <= 0x7Eu;
}

u32 cstr_len(const char* s)
{
    u32 n = 0;
    while (s[n] != '\0') ++n;
    return n;
}

}  // namespace

// 打包形态的排序口径：无符号逐字节比较，前缀短的在前。
// 构建器用它排序，text_cfg_find 的二分必须与它完全一致。
int text_cfg_key_cmp(const char* a, u16 an, const char* b, u16 bn)
{
    const u16 n = (an < bn) ? an : bn;
    for (u16 i = 0; i < n; ++i) {
        const unsigned char ca = (unsigned char)a[i];
        const unsigned char cb = (unsigned char)b[i];
        if (ca != cb) return (ca < cb) ? -1 : 1;
    }
    if (an == bn) return 0;
    return (an < bn) ? -1 : 1;
}

text_cfg_report text_cfg_parse(const char* buf, u32 size,
                               text_cfg_view* out, bool require_sorted)
{
    return text_cfg_parse_ex(buf, size, out, require_sorted,
                             TEXT_CFG_MAX_BYTES);
}

text_cfg_report text_cfg_parse_ex(const char* buf, u32 size,
                                  text_cfg_view* out, bool require_sorted,
                                  u32 max_bytes)
{
    text_cfg_report rep{ text_cfg_status::ok, 0 };
    if (out == nullptr) return { text_cfg_status::err_charset, 0 };

    out->buf    = buf;
    out->size   = size;
    out->count  = 0;
    out->sorted = true;

    if (buf == nullptr || size == 0) {
        rep.status = text_cfg_status::empty;
        return rep;
    }
    if (size > max_bytes) {
        return { text_cfg_status::err_too_large, 0 };
    }

    u32 pos  = 0;
    u32 line = 1;

    while (pos < size) {
        // ── 取一行（末行可以没有 '\n'）──
        const u32 ls = pos;
        while (pos < size && buf[pos] != '\n') ++pos;
        const u32 le = pos;
        if (pos < size) ++pos;      // 吃掉 '\n'

        // ── 剥首部空白；空行 / 整行注释跳过 ──
        u32 ks = ls;
        while (ks < le && is_ws(buf[ks])) ++ks;
        if (ks == le || buf[ks] == '#') {
            ++line;
            continue;
        }

        // ── 第一个 '=' 是分隔符；值里可以再有 '=' ──
        u32 eq = ks;
        while (eq < le && buf[eq] != '=') ++eq;
        if (eq == le) {
            return { text_cfg_status::err_no_equal, line };
        }

        // ── key：去尾部空白后校验 ──
        u32 ke = eq;
        while (ke > ks && is_ws(buf[ke - 1])) --ke;
        const u32 kn = ke - ks;
        if (kn == 0 || kn > TEXT_CFG_MAX_KEY) {
            return { text_cfg_status::err_key_len, line };
        }
        for (u32 i = 0; i < kn; ++i) {
            if (!is_key_char(buf[ks + i])) {
                return { text_cfg_status::err_charset, line };
            }
        }

        // ── value：去首部空白，'#' 起行尾注释，再去尾部空白 ──
        u32 vs = eq + 1;
        while (vs < le && is_ws(buf[vs])) ++vs;
        u32 ve = vs;
        while (ve < le && buf[ve] != '#') ++ve;
        while (ve > vs && is_ws(buf[ve - 1])) --ve;
        const u32 vn = ve - vs;
        if (vn > TEXT_CFG_MAX_VAL) {
            return { text_cfg_status::err_val_len, line };
        }
        for (u32 i = 0; i < vn; ++i) {
            if (!is_printable(buf[vs + i])) {
                return { text_cfg_status::err_charset, line };
            }
        }

        // ── 重复 key：与源形态是否有序无关，一律算错 ──
        for (u16 i = 0; i < out->count; ++i) {
            if (text_cfg_key_cmp(out->entries[i].key, out->entries[i].key_len,
                        buf + ks, (u16)kn) == 0) {
                return { text_cfg_status::err_dup, line };
            }
        }

        if (out->count >= TEXT_CFG_MAX_ENTRIES) {
            return { text_cfg_status::err_too_many, line };
        }

        text_cfg_entry& e = out->entries[out->count];
        e.key     = buf + ks;
        e.val     = buf + vs;
        e.key_len = (u16)kn;
        e.val_len = (u16)vn;
        e.line    = line;
        ++out->count;

        ++line;
    }

    // 实际有序性：无论是否强制，都判定一次，供 text_cfg_find 选择二分/线性。
    for (u16 i = 1; i < out->count; ++i) {
        const text_cfg_entry& a = out->entries[i - 1];
        const text_cfg_entry& b = out->entries[i];
        if (text_cfg_key_cmp(a.key, a.key_len, b.key, b.key_len) >= 0) {
            out->sorted = false;
            if (require_sorted) {
                return { text_cfg_status::err_unsorted, b.line };
            }
            break;
        }
    }

    if (out->count == 0) rep.status = text_cfg_status::empty;
    return rep;
}

const text_cfg_entry* text_cfg_find(const text_cfg_view* v,
                                    const char* key, u32 key_len)
{
    if (v == nullptr || key == nullptr || v->count == 0) return nullptr;
    if (key_len > TEXT_CFG_MAX_KEY) return nullptr;

    // 源文件（未排序视图）走线性兜底：64 条上限，代价可忽略，
    // 但绝不能因为"忘了排序"就让查找静默失真。
    if (!v->sorted) {
        for (u16 i = 0; i < v->count; ++i) {
            const text_cfg_entry& e = v->entries[i];
            if (text_cfg_key_cmp(e.key, e.key_len, key, (u16)key_len) == 0) return &e;
        }
        return nullptr;
    }

    u32 lo = 0;
    u32 hi = v->count;
    while (lo < hi) {
        const u32 mid = lo + (hi - lo) / 2;
        const text_cfg_entry& e = v->entries[mid];
        const int c = text_cfg_key_cmp(e.key, e.key_len, key, (u16)key_len);
        if (c == 0) return &e;
        if (c < 0) lo = mid + 1;
        else       hi = mid;
    }
    return nullptr;
}

bool text_cfg_key_is(const text_cfg_entry* e, const char* lit)
{
    if (e == nullptr || lit == nullptr) return false;
    const u32 n = cstr_len(lit);
    if (n != e->key_len) return false;
    for (u32 i = 0; i < n; ++i) {
        if (e->key[i] != lit[i]) return false;
    }
    return true;
}

bool text_cfg_u64(const text_cfg_entry* e, u64* out)
{
    if (e == nullptr || out == nullptr || e->val_len == 0) return false;
    u64 v = 0;
    for (u16 i = 0; i < e->val_len; ++i) {
        const char c = e->val[i];
        if (c < '0' || c > '9') return false;
        const u64 d = (u64)(c - '0');
        if (v > (0xFFFFFFFFFFFFFFFFull - d) / 10ull) return false;
        v = v * 10ull + d;
    }
    *out = v;
    return true;
}

bool text_cfg_bool01(const text_cfg_entry* e, bool* out)
{
    if (e == nullptr || out == nullptr || e->val_len != 1) return false;
    if (e->val[0] == '0') { *out = false; return true; }
    if (e->val[0] == '1') { *out = true;  return true; }
    return false;
}

const char* text_cfg_status_name(text_cfg_status s)
{
    switch (s) {
        case text_cfg_status::ok:            return "ok";
        case text_cfg_status::empty:         return "empty";
        case text_cfg_status::err_too_large: return "err_too_large";
        case text_cfg_status::err_too_many:  return "err_too_many";
        case text_cfg_status::err_key_len:   return "err_key_len";
        case text_cfg_status::err_val_len:   return "err_val_len";
        case text_cfg_status::err_charset:   return "err_charset";
        case text_cfg_status::err_no_equal:  return "err_no_equal";
        case text_cfg_status::err_dup:       return "err_dup";
        case text_cfg_status::err_unsorted:  return "err_unsorted";
    }
    return "err_unknown";
}
