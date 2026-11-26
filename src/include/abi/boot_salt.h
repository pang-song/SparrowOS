#pragma once
#include <stdint.h>

// ════════════════════════════════════════════════════════════════
// boot_salt.h — 本次启动的「冻结盐」（init 生成 → 三世界共用）
//
// 定位：一次 boot 的身份串，用作日志/转储文件名的区分符。
//   · 生产者：init.elf（Phase 1a，SMBIOS 解析完成后立即冻结，写入 .bss）；
//   · 消费者：
//       kernel.elf → kshell_log_<salt>.txt / kglog_<salt>.txt
//                    （直接使用；设计方 2026-11-26 拍板：kernel 日志可多次
//                     写入，放弃撞名探测，撞名即覆盖 —— 比加逻辑划算）
//       init.elf   → init_log_<salt>.txt（撞名 +1）
//       panic.elf  → Panic_<salt>.vmcore（撞名 +1）
//
// 格式：Crockford Base32（剔除 I/L/O/U，大小写不敏感），固定 20 字符 = 100 bit。
//   为什么 20：rfs_trimmed 只支持 ≤40B 内联名，四个消费者里最紧的是
//   `kshell_log_`(11) + salt + `.txt`(4) = 35B；取 20 留 5B 余量，100 bit
//   远超「每 boot 一个文件名」的碰撞需求。panic 名从
//   `sparrowOS_full_mem_<hex>.vmcore` 改成 `Panic_<salt>.vmcore`
//   （5 + 1 + 20 + 7 = 33B），一眼区别于 Linux 的 vmcore，也给盐让路。
//
// 为什么 hash：把 SMBIOS 的机器身份（UUID/序列号/型号）洗成不可逆字节，
//   既区分机器又不把原始机器数据泄进文件名（宪法 §7.8）。盐本身公开、无
//   对抗，不需要密码学强度 → 复用栈内 xxh64，不引入 SHA-256。
//   种子 = RTC 秒 + 秒内纳秒 + TSC + HPET 微秒 + SMBIOS 身份字段。
//
// 交接：init 登记为资产 `boot_salt blob 0x30`（kernel 认领）+ 写进
//   panic_bbs_t::boot_salt（panic 认领）。**权威值是 text**，三端零重编码。
// ════════════════════════════════════════════════════════════════

inline constexpr uint32_t BOOT_SALT_CHARS          = 20;   // 20 字符 Base32 = 100 bit
inline constexpr uint32_t BOOT_SALT_TEXT_CAP        = 24;   // 20 + NUL + 对齐余量
inline constexpr uint32_t BOOT_SALT_DIGEST_BYTES    = 16;
inline constexpr uint32_t BOOT_SALT_LAYOUT_VERSION  = 1;

/// Crockford Base32：数字 + 去掉 I/L/O/U 的大写字母，共 32 个（大小写不敏感）。
inline constexpr char BOOT_SALT_B32_ALPHABET[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

struct boot_salt_t {
    uint32_t struct_bytes;                     ///< = sizeof(boot_salt_t)，自描述
    uint32_t layout_version;                   ///< BOOT_SALT_LAYOUT_VERSION
    char     text[BOOT_SALT_TEXT_CAP];         ///< 权威串（20 字符 + NUL）
    uint8_t  digest[BOOT_SALT_DIGEST_BYTES];   ///< 原始 hash（重编码/审计用）
};
static_assert(sizeof(boot_salt_t) == 0x30,
              "boot_salt_t 必须 0x30 字节（资产名写死 blob 0x30）");

inline bool boot_salt_is_usable(const boot_salt_t* s)
{
    if (s == nullptr) return false;
    if (s->struct_bytes != sizeof(boot_salt_t)) return false;
    if (s->layout_version != BOOT_SALT_LAYOUT_VERSION) return false;
    if (s->text[BOOT_SALT_CHARS] != '\0') return false;
    for (uint32_t i = 0; i < BOOT_SALT_CHARS; ++i) {
        bool ok = false;
        for (uint32_t k = 0; k < 32; ++k)
            if (BOOT_SALT_B32_ALPHABET[k] == s->text[i]) { ok = true; break; }
        if (!ok) return false;
    }
    return true;
}

inline uint32_t boot_salt_b32_value(char c)
{
    for (uint32_t i = 0; i < 32; ++i)
        if (BOOT_SALT_B32_ALPHABET[i] == c) return i;
    return 0;   // 非法字符按 0（编码器只产合法串，兜底不放大伤害）
}

inline uint8_t boot_salt_digest_bit(const uint8_t* d, uint32_t bit)
{
    return (uint8_t)((d[bit >> 3] >> (7u - (bit & 7u))) & 1u);
}

/// digest 的前 100 bit（MSB-first）→ 20 字符 Base32 + NUL。
inline void boot_salt_encode(const uint8_t digest[BOOT_SALT_DIGEST_BYTES],
                             char out[BOOT_SALT_TEXT_CAP])
{
    for (uint32_t i = 0; i < BOOT_SALT_CHARS; ++i) {
        uint32_t v = 0;
        for (uint32_t b = 0; b < 5; ++b)
            v = (v << 1) | boot_salt_digest_bit(digest, i * 5u + b);
        out[i] = BOOT_SALT_B32_ALPHABET[v];
    }
    out[BOOT_SALT_CHARS] = '\0';
}

/// 20 字符 Base32 串 + delta（撞名兜底：attempt = 0,1,2...）。
/// 大端进位（末位是个位）；溢出回绕（attempt 很小，实际不会发生）。
inline void boot_salt_b32_plus(const char* base, uint32_t delta,
                               char out[BOOT_SALT_TEXT_CAP])
{
    uint8_t d[BOOT_SALT_CHARS];
    for (uint32_t i = 0; i < BOOT_SALT_CHARS; ++i)
        d[i] = (uint8_t)boot_salt_b32_value(base[i]);

    uint32_t carry = delta;
    for (int32_t i = (int32_t)BOOT_SALT_CHARS - 1; i >= 0 && carry != 0; --i) {
        uint32_t v = (uint32_t)d[i] + carry;
        d[i]  = (uint8_t)(v & 31u);
        carry = v >> 5;
    }
    for (uint32_t i = 0; i < BOOT_SALT_CHARS; ++i)
        out[i] = BOOT_SALT_B32_ALPHABET[d[i]];
    out[BOOT_SALT_CHARS] = '\0';
}
