/*
 * userland/0.1/runtime/printf.cpp —— 0.1 格式化输出轮子实现
 *
 * 设计依据：Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md §3。
 * 不分配、不链 libm/libc；全部状态在栈上。浮点转换采用精确十进制展开：
 *   IEEE-754 double = m * 2^e2
 *   e2 >= 0: N = m * 2^e2, scale = 0
 *   e2 <  0: N = m * 5^(-e2), scale = -e2（值 = N / 10^scale）
 * 用 base 1e9 大整数精确算出 N 的十进制数字，再按 C99 规则 round-half-to-even
 * 到目标有效位/小数位。这样 0.1/0.2 这类二进制近似值也能与 glibc 对齐。
 */

#include "user_printf.h"
#include "user_runtime.h"

namespace {

using u32 = unsigned int;
using u64 = unsigned long long;

/* ------------------------------------------------------------------ */
/* 1. 输出 sink：缓冲 / fd 分块 / 仅计数三态                            */
/* ------------------------------------------------------------------ */
struct Sink {
    char* dst;
    unsigned long cap;
    unsigned long written;
    int fd;
    bool fd_mode;
    bool discard;
    char tmp[256];
    unsigned int tlen;
    long err;
    unsigned long count;   /* 逻辑输出字节数（含被截断的部分） */
};

void flush_fd(Sink* s)
{
    if (!s->fd_mode || s->tlen == 0)
        return;
    if (s->err == 0) {
        const long r = uwrite_all(s->fd, s->tmp, s->tlen);
        if (r < 0)
            s->err = r;
        else if ((unsigned long)r != s->tlen)
            s->err = -EIO_V;
    }
    s->tlen = 0;
}

void sink_putc(Sink* s, char c)
{
    s->count++;
    if (s->discard)
        return;
    if (s->fd_mode) {
        if (s->tlen == sizeof(s->tmp))
            flush_fd(s);
        if (s->err == 0)
            s->tmp[s->tlen++] = c;
    } else if (s->dst != nullptr) {
        if (s->written + 1 < s->cap)
            s->dst[s->written++] = c;
    }
}

void sink_write(Sink* s, const char* p, unsigned long n)
{
    for (unsigned long i = 0; i < n; ++i)
        sink_putc(s, p[i]);
}

void sink_pad(Sink* s, char c, long long n)
{
    for (long long i = 0; i < n; ++i)
        sink_putc(s, c);
}

void sink_finish(Sink* s)
{
    if (s->discard)
        return;
    if (s->fd_mode) {
        flush_fd(s);
        s->written = s->count;
    } else if (s->dst != nullptr) {
        if (s->cap > 0)
            s->dst[s->written] = '\0';
    }
}

void sink_init_buf(Sink* s, char* buf, unsigned long cap)
{
    s->dst = buf;
    s->cap = cap;
    s->written = 0;
    s->fd = -1;
    s->fd_mode = false;
    s->discard = false;
    s->tlen = 0;
    s->err = 0;
    s->count = 0;
}

void sink_init_fd(Sink* s, int fd)
{
    s->dst = nullptr;
    s->cap = 0;
    s->written = 0;
    s->fd = fd;
    s->fd_mode = true;
    s->discard = false;
    s->tlen = 0;
    s->err = 0;
    s->count = 0;
}

void sink_init_discard(Sink* s)
{
    s->dst = nullptr;
    s->cap = 0;
    s->written = 0;
    s->fd = -1;
    s->fd_mode = false;
    s->discard = true;
    s->tlen = 0;
    s->err = 0;
    s->count = 0;
}

/* ------------------------------------------------------------------ */
/* 2. 轻量字符串辅助（printf 自身不依赖 W3 的 user_string.h）           */
/* ------------------------------------------------------------------ */
unsigned long local_strlen(const char* s)
{
    unsigned long n = 0;
    while (s[n] != '\0')
        ++n;
    return n;
}

unsigned long local_strnlen(const char* s, unsigned long max)
{
    unsigned long n = 0;
    while (n < max && s[n] != '\0')
        ++n;
    return n;
}

/* ------------------------------------------------------------------ */
/* 3. 整数格式化                                                       */
/* ------------------------------------------------------------------ */
enum LenMod {
    LEN_NONE = 0,
    LEN_HH,
    LEN_H,
    LEN_L,
    LEN_LL,
    LEN_Z,
    LEN_T,
    LEN_J,
    LEN_CAP_L,
};

void emit_integer(Sink* s, u64 val, bool neg, bool is_signed, int base,
                  bool upper, bool alt, bool plus, bool space,
                  bool left, bool zero_flag, int width, int prec,
                  bool has_prec, const char* forced_prefix)
{
    const char* hex = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    const bool val_is_zero = (val == 0);
    char rev[64];
    int rn = 0;

    if (val == 0) {
        if (!(has_prec && prec == 0))
            rev[rn++] = '0';
    } else {
        while (val != 0) {
            rev[rn++] = hex[val % (u64)base];
            val /= (u64)base;
        }
    }

    /* %#o：保证有前导 0（精度为 0 且值为 0 时也输出 "0"）。 */
    if (base == 8 && alt) {
        if (rn == 0 || rev[rn - 1] != '0') {
            if (rn < (int)sizeof(rev))
                rev[rn++] = '0';
        }
    }

    while (has_prec && rn < prec && rn < (int)sizeof(rev))
        rev[rn++] = '0';

    char prefix[4];
    int pn = 0;
    if (is_signed) {
        if (neg)
            prefix[pn++] = '-';
        else if (plus)
            prefix[pn++] = '+';
        else if (space)
            prefix[pn++] = ' ';
    }
    if (forced_prefix != nullptr) {
        for (int i = 0; forced_prefix[i] != '\0' && pn < (int)sizeof(prefix) - 1;
             ++i) {
            prefix[pn++] = forced_prefix[i];
        }
    } else if (alt && base == 16 && !val_is_zero) {
        prefix[pn++] = '0';
        prefix[pn++] = upper ? 'X' : 'x';
    }
    prefix[pn] = '\0';

    /* 把 reverse 数字倒成正序。 */
    char digs[64];
    for (int i = 0; i < rn; ++i)
        digs[i] = rev[rn - 1 - i];

    const int len = pn + rn;
    long long pad = (long long)width - (long long)len;
    if (pad < 0)
        pad = 0;

    const bool zero_pad = zero_flag && !left && !has_prec;
    if (left) {
        sink_write(s, prefix, (unsigned long)pn);
        sink_write(s, digs, (unsigned long)rn);
        sink_pad(s, ' ', pad);
    } else if (zero_pad) {
        sink_write(s, prefix, (unsigned long)pn);
        sink_pad(s, '0', pad);
        sink_write(s, digs, (unsigned long)rn);
    } else {
        sink_pad(s, ' ', pad);
        sink_write(s, prefix, (unsigned long)pn);
        sink_write(s, digs, (unsigned long)rn);
    }
}

/* ------------------------------------------------------------------ */
/* 4. 浮点精确十进制转换                                               */
/* ------------------------------------------------------------------ */
constexpr int kBigLimbs = 128;       /* base 1e9，可容 ~1152 位十进制 */
constexpr int kDecDigits = 1024;     /* double 最大 ~767 位十进制 */

struct Big {
    u32 limb[kBigLimbs];
    int n;
};

void big_init_u64(Big* b, u64 v)
{
    b->n = 0;
    while (v != 0) {
        if (b->n >= kBigLimbs)
            break;
        b->limb[b->n++] = (u32)(v % 1000000000ULL);
        v /= 1000000000ULL;
    }
    if (b->n == 0) {
        b->n = 1;
        b->limb[0] = 0;
    }
}

void big_mul_small(Big* b, u32 mul)
{
    u64 carry = 0;
    for (int i = 0; i < b->n; ++i) {
        const u64 v = (u64)b->limb[i] * (u64)mul + carry;
        b->limb[i] = (u32)(v % 1000000000ULL);
        carry = v / 1000000000ULL;
    }
    while (carry != 0 && b->n < kBigLimbs) {
        b->limb[b->n++] = (u32)(carry % 1000000000ULL);
        carry /= 1000000000ULL;
    }
}

struct Dec {
    char d[kDecDigits];   /* 十进制数字，msd 在前，无前导零 */
    int nd;
    int exp;              /* d[0] 的位权 = 10^exp；zero 时 exp = 0 */
    bool zero;
};

void dec_from_big(Dec* out, const Big* b, int scale)
{
    /* 去掉高位零 limb。 */
    int top = b->n - 1;
    while (top > 0 && b->limb[top] == 0)
        --top;
    if (top == 0 && b->limb[0] == 0) {
        out->zero = true;
        out->nd = 0;
        out->exp = 0;
        return;
    }

    char buf[kDecDigits];
    int n = 0;
    /* 最高 limb 不带前导零。 */
    u32 v = b->limb[top];
    char tmp[16];
    int tn = 0;
    do {
        tmp[tn++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v != 0);
    while (tn > 0 && n < kDecDigits)
        buf[n++] = tmp[--tn];

    for (int i = top - 1; i >= 0; --i) {
        u32 x = b->limb[i];
        char nine[9];
        for (int k = 8; k >= 0; --k) {
            nine[k] = (char)('0' + (x % 10u));
            x /= 10u;
        }
        for (int k = 0; k < 9 && n < kDecDigits; ++k)
            buf[n++] = nine[k];
    }

    out->nd = n;
    for (int i = 0; i < n; ++i)
        out->d[i] = buf[i];
    out->exp = n - 1 - scale;
    out->zero = false;
}

/* 判断 double 是否 finite；非 finite 时 out_nan/out_sign。 */
enum FloatClass { FC_FINITE, FC_INF, FC_NAN };

FloatClass double_class_and_dec(double dv, Dec* out, bool* sign)
{
    union {
        double d;
        u64 u;
    } u;
    u.d = dv;
    *sign = ((u.u >> 63) != 0);
    const int eb = (int)((u.u >> 52) & 0x7ffULL);
    const u64 frac = u.u & ((1ULL << 52) - 1ULL);
    if (eb == 0x7ff)
        return (frac != 0) ? FC_NAN : FC_INF;

    const u64 m = (eb == 0) ? frac : ((1ULL << 52) | frac);
    if (m == 0) {
        out->zero = true;
        out->nd = 0;
        out->exp = 0;
        return FC_FINITE;
    }
    const int e2 = (eb == 0) ? -1074 : (eb - 1023 - 52);

    Big b;
    big_init_u64(&b, m);
    int scale = 0;
    if (e2 >= 0) {
        for (int i = 0; i < e2; ++i)
            big_mul_small(&b, 2);
    } else {
        const int k = -e2;
        for (int i = 0; i < k; ++i)
            big_mul_small(&b, 5);
        scale = k;
    }
    dec_from_big(out, &b, scale);
    return FC_FINITE;
}

/* round-half-to-even 到 keep 个有效数字。keep 可 <= 0（%f 小数位很少时）。 */
void round_to_sig(Dec* x, int keep)
{
    if (x->zero)
        return;
    if (keep < 0) {
        x->zero = true;
        x->nd = 0;
        x->exp = 0;
        return;
    }
    if (keep == 0) {
        /* 值在 [10^exp, 10^(exp+1))；目标单位 10^(exp+1)。 */
        const char d0 = x->d[0];
        bool up = false;
        if (d0 > '5') {
            up = true;
        } else if (d0 == '5') {
            for (int i = 1; i < x->nd; ++i) {
                if (x->d[i] != '0') {
                    up = true; /* 严格大于一半 */
                    break;
                }
            }
            /* 恰好一半：保留位 0 为偶数，舍去。 */
        }
        if (up) {
            x->zero = false;
            x->nd = 1;
            x->d[0] = '1';
            x->exp = x->exp + 1;
        } else {
            x->zero = true;
            x->nd = 0;
            x->exp = 0;
        }
        return;
    }
    if (keep >= x->nd)
        return;

    const char first = x->d[keep];
    bool up = false;
    if (first > '5') {
        up = true;
    } else if (first == '5') {
        bool rest_nonzero = false;
        for (int i = keep + 1; i < x->nd; ++i) {
            if (x->d[i] != '0') {
                rest_nonzero = true;
                break;
            }
        }
        if (rest_nonzero)
            up = true;
        else
            up = (((x->d[keep - 1] - '0') & 1) != 0); /* tie -> even */
    }

    x->nd = keep;
    if (up) {
        int i = keep - 1;
        while (i >= 0 && x->d[i] == '9') {
            x->d[i] = '0';
            --i;
        }
        if (i >= 0) {
            x->d[i] = (char)(x->d[i] + 1);
        } else {
            /* 9.99.. -> 10.00..：首位 1，其余 keep-1 个 0，指数 +1。 */
            x->d[0] = '1';
            for (int j = 1; j < keep; ++j)
                x->d[j] = '0';
            x->nd = keep;
            x->exp = x->exp + 1;
        }
    }
}

char dec_digit_at(const Dec* x, int pos)
{
    if (x->zero)
        return '0';
    const int idx = x->exp - pos;
    if (idx < 0 || idx >= x->nd)
        return '0';
    return x->d[idx];
}

/* 渲染固定小数。strip=true 用于 %g 去尾零；alt=true 保留小数点与尾零。 */
void render_fixed(Sink* s, const Dec* x, int prec, bool alt, bool strip)
{
    if (x->zero) {
        sink_putc(s, '0');
    } else if (x->exp < 0) {
        sink_putc(s, '0');
    } else {
        for (int pos = x->exp; pos >= 0; --pos)
            sink_putc(s, dec_digit_at(x, pos));
    }

    int last_frac = prec;
    if (strip) {
        while (last_frac > 0 && dec_digit_at(x, -last_frac) == '0')
            --last_frac;
    }
    if (last_frac > 0 || alt) {
        sink_putc(s, '.');
        if (alt)
            last_frac = prec;
        for (int i = 1; i <= last_frac; ++i)
            sink_putc(s, dec_digit_at(x, -i));
    }
}

/* 渲染科学计数法；x 已按 prec+1 位有效数字舍入。 */
void render_sci(Sink* s, const Dec* x, int prec, bool upper, bool alt,
                bool strip)
{
    const char echar = upper ? 'E' : 'e';
    const int exp = x->zero ? 0 : x->exp;

    sink_putc(s, dec_digit_at(x, exp));

    int last_frac = prec;
    if (strip) {
        while (last_frac > 0 && dec_digit_at(x, exp - last_frac) == '0')
            --last_frac;
    }
    if (last_frac > 0 || alt) {
        sink_putc(s, '.');
        if (alt)
            last_frac = prec;
        for (int i = 1; i <= last_frac; ++i)
            sink_putc(s, dec_digit_at(x, exp - i));
    }

    sink_putc(s, echar);
    const int ae = (exp < 0) ? -exp : exp;
    sink_putc(s, (exp < 0) ? '-' : '+');
    if (ae < 10)
        sink_putc(s, '0');
    char ebuf[16];
    int en = 0;
    int v = ae;
    do {
        ebuf[en++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v != 0);
    while (en > 0)
        sink_putc(s, ebuf[--en]);
}

enum FloatStyle { FS_FIXED, FS_SCI, FS_GENERAL };

/* 输出符号 + 内容（不含宽度填充）。 */
void emit_float_core(Sink* s, const Dec& src, FloatStyle style, int prec,
                     bool upper, bool alt, bool plus, bool space, bool neg)
{
    char sign = 0;
    if (neg)
        sign = '-';
    else if (plus)
        sign = '+';
    else if (space)
        sign = ' ';
    if (sign != 0)
        sink_putc(s, sign);

    Dec x = src;
    if (style == FS_FIXED) {
        const int keep = prec + 1 + x.exp;
        round_to_sig(&x, keep);
        render_fixed(s, &x, prec, alt, false);
    } else if (style == FS_SCI) {
        round_to_sig(&x, prec + 1);
        render_sci(s, &x, prec, upper, alt, false);
    } else {
        const int p = (prec == 0) ? 1 : prec;
        round_to_sig(&x, p);
        const int X = x.zero ? 0 : x.exp;
        if (X < -4 || X >= p) {
            render_sci(s, &x, p - 1, upper, alt, !alt);
        } else {
            const int fprec = p - 1 - X;
            render_fixed(s, &x, fprec < 0 ? 0 : fprec, alt, !alt);
        }
    }
}

void emit_float(Sink* s, double dv, FloatStyle style, int prec, bool upper,
                bool alt, bool plus, bool space, bool left, bool zero_flag,
                int width)
{
    Dec dec;
    bool neg = false;
    const FloatClass fc = double_class_and_dec(dv, &dec, &neg);

    if (fc != FC_FINITE) {
        char sign = 0;
        if (neg)
            sign = '-';
        else if (plus)
            sign = '+';
        else if (space)
            sign = ' ';
        const char* text;
        if (fc == FC_NAN)
            text = upper ? "NAN" : "nan";
        else
            text = upper ? "INF" : "inf";
        const int len = (sign != 0 ? 1 : 0) + 3;
        long long pad = (long long)width - (long long)len;
        if (pad < 0)
            pad = 0;
        if (left) {
            if (sign != 0)
                sink_putc(s, sign);
            sink_write(s, text, 3);
            sink_pad(s, ' ', pad);
        } else {
            sink_pad(s, ' ', pad);
            if (sign != 0)
                sink_putc(s, sign);
            sink_write(s, text, 3);
        }
        return;
    }

    /* 先计数得到正文长度，再按 width/0/- 填充。 */
    Sink cnt;
    sink_init_discard(&cnt);
    emit_float_core(&cnt, dec, style, prec, upper, alt, plus, space, neg);
    const int len = (int)cnt.count;
    long long pad = (long long)width - (long long)len;
    if (pad < 0)
        pad = 0;

    if (left) {
        emit_float_core(s, dec, style, prec, upper, alt, plus, space, neg);
        sink_pad(s, ' ', pad);
    } else if (zero_flag) {
        /* 0 填充插在符号之后、数字之前。 */
        char sign = 0;
        if (neg)
            sign = '-';
        else if (plus)
            sign = '+';
        else if (space)
            sign = ' ';
        if (sign != 0)
            sink_putc(s, sign);
        sink_pad(s, '0', pad);
        emit_float_core(s, dec, style, prec, upper, alt, false, false, false);
    } else {
        sink_pad(s, ' ', pad);
        emit_float_core(s, dec, style, prec, upper, alt, plus, space, neg);
    }
}

/* ------------------------------------------------------------------ */
/* 5. 格式解析主循环                                                   */
/* ------------------------------------------------------------------ */
void format_core(Sink* s, const char* fmt, u_va_list ap)
{
    const char* p = fmt;
    while (*p != '\0') {
        if (*p != '%') {
            sink_putc(s, *p++);
            continue;
        }
        ++p;
        if (*p == '%') {
            sink_putc(s, '%');
            ++p;
            continue;
        }

        bool left = false, plus = false, space = false, alt = false;
        bool zero_flag = false;
        for (;;) {
            if (*p == '-')
                left = true;
            else if (*p == '+')
                plus = true;
            else if (*p == ' ')
                space = true;
            else if (*p == '#')
                alt = true;
            else if (*p == '0')
                zero_flag = true;
            else
                break;
            ++p;
        }

        int width = 0;
        if (*p == '*') {
            ++p;
            long long w = (long long)__builtin_va_arg(ap, int);
            if (w < 0) {
                left = true;
                w = -w;
            }
            width = (int)w;
        } else {
            while (*p >= '0' && *p <= '9') {
                width = width * 10 + (*p - '0');
                ++p;
            }
        }

        int prec = 6;
        bool has_prec = false;
        if (*p == '.') {
            ++p;
            has_prec = true;
            if (*p == '*') {
                ++p;
                const long long pr = (long long)__builtin_va_arg(ap, int);
                if (pr < 0) {
                    has_prec = false;
                    prec = 6;
                } else {
                    prec = (int)pr;
                }
            } else {
                prec = 0;
                while (*p >= '0' && *p <= '9') {
                    prec = prec * 10 + (*p - '0');
                    ++p;
                }
            }
        }

        LenMod len = LEN_NONE;
        if (*p == 'h') {
            ++p;
            if (*p == 'h') {
                ++p;
                len = LEN_HH;
            } else {
                len = LEN_H;
            }
        } else if (*p == 'l') {
            ++p;
            if (*p == 'l') {
                ++p;
                len = LEN_LL;
            } else {
                len = LEN_L;
            }
        } else if (*p == 'z') {
            ++p;
            len = LEN_Z;
        } else if (*p == 't') {
            ++p;
            len = LEN_T;
        } else if (*p == 'j') {
            ++p;
            len = LEN_J;
        } else if (*p == 'L') {
            ++p;
            len = LEN_CAP_L;
        }

        const char spec = *p;
        if (spec == '\0')
            break;
        ++p;

        switch (spec) {
        case 'd':
        case 'i': {
            long long sv = 0;
            if (len == LEN_LL || len == LEN_J)
                sv = __builtin_va_arg(ap, long long);
            else if (len == LEN_L || len == LEN_Z || len == LEN_T)
                sv = __builtin_va_arg(ap, long);
            else {
                const int iv = __builtin_va_arg(ap, int);
                if (len == LEN_HH)
                    sv = (signed char)iv;
                else if (len == LEN_H)
                    sv = (short)iv;
                else
                    sv = iv;
            }
            bool neg = sv < 0;
            u64 mag = neg ? ((u64)(-(sv + 1)) + 1ULL) : (u64)sv;
            emit_integer(s, mag, neg, true, 10, false, alt, plus, space,
                         left, zero_flag, width, prec, has_prec, nullptr);
            break;
        }
        case 'u':
        case 'o':
        case 'x':
        case 'X': {
            u64 uv = 0;
            if (len == LEN_LL || len == LEN_J)
                uv = __builtin_va_arg(ap, unsigned long long);
            else if (len == LEN_L || len == LEN_Z || len == LEN_T)
                uv = __builtin_va_arg(ap, unsigned long);
            else {
                const unsigned int iv = __builtin_va_arg(ap, unsigned int);
                if (len == LEN_HH)
                    uv = (unsigned char)iv;
                else if (len == LEN_H)
                    uv = (unsigned short)iv;
                else
                    uv = iv;
            }
            const int base = (spec == 'o') ? 8 : ((spec == 'x' || spec == 'X') ? 16 : 10);
            const bool upper = (spec == 'X');
            emit_integer(s, uv, false, false, base, upper, alt && spec != 'u',
                         plus, space, left, zero_flag, width, prec, has_prec,
                         nullptr);
            break;
        }
        case 'p': {
            const void* ptr = __builtin_va_arg(ap, void*);
            emit_integer(s, (u64)(unsigned long)ptr, false, false, 16, false,
                         false, false, false, left, zero_flag, width, prec,
                         has_prec, "0x");
            break;
        }
        case 'c': {
            const int cv = __builtin_va_arg(ap, int);
            const char c = (char)cv;
            long long pad = (long long)width - 1;
            if (pad < 0)
                pad = 0;
            if (left) {
                sink_putc(s, c);
                sink_pad(s, ' ', pad);
            } else {
                sink_pad(s, ' ', pad);
                sink_putc(s, c);
            }
            break;
        }
        case 's': {
            const char* str = __builtin_va_arg(ap, const char*);
            if (str == nullptr)
                str = "(null)";
            unsigned long slen = local_strlen(str);
            if (has_prec && (unsigned long)prec < slen)
                slen = (unsigned long)prec;
            (void)local_strnlen;
            long long pad = (long long)width - (long long)slen;
            if (pad < 0)
                pad = 0;
            if (left) {
                sink_write(s, str, slen);
                sink_pad(s, ' ', pad);
            } else {
                sink_pad(s, ' ', pad);
                sink_write(s, str, slen);
            }
            break;
        }
        case 'f':
        case 'F':
        case 'e':
        case 'E':
        case 'g':
        case 'G': {
            double dv;
            if (len == LEN_CAP_L) {
                const long double ld = __builtin_va_arg(ap, long double);
                dv = (double)ld;
            } else {
                dv = __builtin_va_arg(ap, double);
            }
            FloatStyle style = FS_FIXED;
            bool upper = false;
            if (spec == 'e' || spec == 'E') {
                style = FS_SCI;
                upper = (spec == 'E');
            } else if (spec == 'g' || spec == 'G') {
                style = FS_GENERAL;
                upper = (spec == 'G');
            } else {
                style = FS_FIXED;
                upper = (spec == 'F');
            }
            const int fp = has_prec ? prec : 6;
            emit_float(s, dv, style, fp, upper, alt, plus, space, left,
                       zero_flag, width);
            break;
        }
        case '%':
            sink_putc(s, '%');
            break;
        default:
            /* 未知转换：原样输出 %X，避免静默吞掉。 */
            sink_putc(s, '%');
            sink_putc(s, spec);
            break;
        }
    }
}

}  /* namespace */

/* ------------------------------------------------------------------ */
/* 6. 对外入口                                                         */
/* ------------------------------------------------------------------ */
extern "C" long uwrite_all(int fd, const void* buf, unsigned long n)
{
    const char* p = (const char*)buf;
    unsigned long done = 0;
    while (done < n) {
        const long w = user_write(fd, p + done, n - done);
        if (w < 0)
            return w;
        if (w == 0)
            break;
        done += (unsigned long)w;
    }
    return (long)done;
}

extern "C" int uvsnprintf(char* buf, unsigned long cap, const char* fmt,
                          u_va_list ap)
{
    Sink s;
    sink_init_buf(&s, buf, cap);
    format_core(&s, fmt, ap);
    sink_finish(&s);
    return (int)s.count;
}

extern "C" int usnprintf(char* buf, unsigned long cap, const char* fmt, ...)
{
    u_va_list ap;
    __builtin_va_start(ap, fmt);
    const int r = uvsnprintf(buf, cap, fmt, ap);
    __builtin_va_end(ap);
    return r;
}

extern "C" int uvfprintf(int fd, const char* fmt, u_va_list ap)
{
    Sink s;
    sink_init_fd(&s, fd);
    format_core(&s, fmt, ap);
    sink_finish(&s);
    if (s.err < 0)
        return (int)s.err;
    return (int)s.count;
}

extern "C" int ufprintf(int fd, const char* fmt, ...)
{
    u_va_list ap;
    __builtin_va_start(ap, fmt);
    const int r = uvfprintf(fd, fmt, ap);
    __builtin_va_end(ap);
    return r;
}

extern "C" int uprintf(const char* fmt, ...)
{
    u_va_list ap;
    __builtin_va_start(ap, fmt);
    const int r = uvfprintf(1, fmt, ap);
    __builtin_va_end(ap);
    return r;
}

extern "C" int ueprintf(const char* fmt, ...)
{
    u_va_list ap;
    __builtin_va_start(ap, fmt);
    const int r = uvfprintf(2, fmt, ap);
    __builtin_va_end(ap);
    return r;
}

extern "C" int ufputs(int fd, const char* s)
{
    const unsigned long n = local_strlen(s);
    const long r = uwrite_all(fd, s, n);
    if (r < 0)
        return (int)r;
    return (int)r;
}

extern "C" int uputs(const char* s)
{
    const unsigned long n = local_strlen(s);
    const long r = uwrite_all(1, s, n);
    if (r < 0)
        return (int)r;
    const long r2 = uwrite_all(1, "\n", 1);
    if (r2 < 0)
        return (int)r2;
    return (int)(r + r2);
}
