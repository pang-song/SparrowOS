/**
 * spdb_wire.hpp — SpDB 帧的宿主侧构造 / 解析辅助
 *
 * 唯一真值 = 内核头 `net/spdb/spdb_frame_common.h`：
 *   · 本文件 **#include 它**，不复制任何偏移、常量或结构体；
 *   · `spdb_parse()` / `spdb_frame_view_t` 是接收路径的唯一入口；
 *   · 这里只补「内核没有、但 tester/emu 需要」的**构造**函数，以及把
 *     view 里的载荷读成宿主结构的小解析函数。
 *
 * 纪律（与内核头一致）：
 *   · 全部小端；按偏移用 put/rd 读写，不整结构体强转（帧起点不一定对齐）；
 *   · 子头固定以 `{u16 version; u16 bytes;}` 开头，载荷起点 =
 *     frame + 14 + subhead_off + bytes；
 *   · 帧不足 60 B 补 0（以太最小帧），接收端按长度字段截取、忽略填充；
 *   · 帧里所有可变长字段都带自己的长度，解析必须先验长度再读。
 *
 * 本文件不碰系统调用、不碰 IPC——纯字节层。
 */

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "net/spdb/spdb_frame_common.h"

namespace spdbwire {

using bytes = std::vector<uint8_t>;

// ── 帧内偏移（全部相对以太头起点；写在这里是为了可读，不是第二套常量）──
inline constexpr size_t kEth        = kSpdbEthHeaderBytes;              // 14
inline constexpr size_t kCommon     = kEth + sizeof(spdb_frame_common_head_t);  // 22
inline constexpr uint16_t kSubVersion = 1;   // 子协议版本（当前恒 1）

// ── 小端写 ───────────────────────────────────────────────────────
inline void put16(bytes& b, size_t off, uint16_t v)
{
    b[off + 0] = static_cast<uint8_t>(v & 0xff);
    b[off + 1] = static_cast<uint8_t>((v >> 8) & 0xff);
}

inline void put32(bytes& b, size_t off, uint32_t v)
{
    for (int i = 0; i < 4; ++i)
        b[off + static_cast<size_t>(i)] = static_cast<uint8_t>((v >> (8 * i)) & 0xff);
}

inline void put64(bytes& b, size_t off, uint64_t v)
{
    for (int i = 0; i < 8; ++i)
        b[off + static_cast<size_t>(i)] = static_cast<uint8_t>((v >> (8 * i)) & 0xff);
}

// ── 组帧 ────────────────────────────────────────────────────────
//
// `subhead_bytes` 含 4 B 子头公共段；`extra` 是子头之后的可变载荷（正文等）。
inline bytes make_frame(const uint8_t dst[6], const uint8_t src[6],
                        uint16_t subtype, uint16_t subhead_bytes,
                        size_t extra = 0)
{
    bytes f(kCommon + static_cast<size_t>(subhead_bytes) + extra, 0);
    // 逐字节赋值而不是 memcpy/std::copy_n：GCC 16 在 -O2 对 vector 迭代器的
    // `-Warray-bounds` 有已知假阳性（误报 offset [0,5] 越界），逐字节没有
    // 这个内建展开路径。
    for (size_t i = 0; i < 6; ++i) {
        f[i]     = dst[i];
        f[6 + i] = src[i];
    }
    f[12] = static_cast<uint8_t>((kSpdbEtherType >> 8) & 0xff);
    f[13] = static_cast<uint8_t>(kSpdbEtherType & 0xff);

    put16(f, kEth + 0, kSpdbMagic);
    put16(f, kEth + 2, kSpdbVersion);
    put16(f, kEth + 4, static_cast<uint16_t>(sizeof(spdb_frame_common_head_t)));
    put16(f, kEth + 6, subtype);

    put16(f, kCommon + 0, kSubVersion);      // 子协议版本
    put16(f, kCommon + 2, subhead_bytes);    // 子头总长
    return f;
}

/// 补到以太最小帧（不含 FCS）。接收端按长度字段截取，填充字节不算内容。
inline bytes pad_min(bytes f)
{
    if (f.size() < kSpdbFrameMin)
        f.resize(kSpdbFrameMin, 0);
    return f;
}

// ── 构造：tester→SUT ────────────────────────────────────────────

/// hello（subtype 8）：SUT 发起、tester 原样回显 nonce。tester 只用于应答。
inline bytes build_hello(const uint8_t dst[6], const uint8_t src[6], uint32_t nonce)
{
    bytes f = make_frame(dst, src, 8, 8);
    put32(f, kCommon + 4, nonce);
    return pad_min(f);
}

/// cmd（subtype 1）：一条命令 = 一个帧，纯文本，无引号/转义。
inline bytes build_cmd(const uint8_t dst[6], const uint8_t src[6],
                       const std::string& text)
{
    bytes f = make_frame(dst, src, 1, 8, text.size());
    put16(f, kCommon + 4, static_cast<uint16_t>(text.size()));
    put16(f, kCommon + 6, 0);
    std::memcpy(f.data() + kCommon + 8, text.data(), text.size());
    return pad_min(f);
}

/// confirm_rsp（subtype 5）：yes=1/0；一次命令只回一次。
inline bytes build_confirm_rsp(const uint8_t dst[6], const uint8_t src[6], bool yes)
{
    bytes f = make_frame(dst, src, 5, 8);
    f[kCommon + 4] = yes ? 1 : 0;
    f[kCommon + 5] = 0;
    put16(f, kCommon + 6, 0);
    return pad_min(f);
}

// ── 构造：SUT→tester（spdb-emu 用；内核侧自己组帧）──────────────

inline bytes build_run_begin(const uint8_t dst[6], const uint8_t src[6],
                             uint32_t seq, uint64_t mono_us, uint64_t epoch_ms,
                             const std::string& echo)
{
    bytes f = make_frame(dst, src, 11, 28, echo.size());
    put32(f, kCommon + 4, seq);
    put64(f, kCommon + 8, mono_us);
    put64(f, kCommon + 16, epoch_ms);
    put16(f, kCommon + 24, static_cast<uint16_t>(echo.size()));
    put16(f, kCommon + 26, 0);
    std::memcpy(f.data() + kCommon + 28, echo.data(), echo.size());
    return pad_min(f);
}

/// log 条目的宿主表示（与内核 exec_log_record 对齐的字段子集）。
struct out_record {
    uint32_t    seq    = 0;
    uint64_t    ts_us  = 0;
    uint8_t     level  = 0;
    uint8_t     flags  = 0;
    std::string body;
};

/// log（subtype 2）：一个帧装尽可能多的**完整**记录，绝不跨帧切记录。
inline bytes build_log(const uint8_t dst[6], const uint8_t src[6],
                       uint32_t frame_seq, const std::vector<out_record>& recs)
{
    size_t extra = 0;
    for (const auto& r : recs)
        extra += 16 + r.body.size();

    bytes f = make_frame(dst, src, 2, 12, extra);
    put32(f, kCommon + 4, frame_seq);
    put16(f, kCommon + 8, static_cast<uint16_t>(recs.size()));
    put16(f, kCommon + 10, 0);

    size_t off = kCommon + 12;
    for (const auto& r : recs) {
        put32(f, off + 0, r.seq);
        put64(f, off + 4, r.ts_us);
        put16(f, off + 12, static_cast<uint16_t>(r.body.size()));
        f[off + 14] = r.level;
        f[off + 15] = r.flags;
        if (!r.body.empty())
            std::memcpy(f.data() + off + 16, r.body.data(), r.body.size());
        off += 16 + r.body.size();
    }
    return pad_min(f);
}

inline bytes build_run_end(const uint8_t dst[6], const uint8_t src[6],
                           uint32_t seq, uint64_t mono_us, uint64_t epoch_ms,
                           uint32_t records, uint32_t frames,
                           uint32_t elapsed_ms, uint32_t status)
{
    bytes f = make_frame(dst, src, 3, 40);
    put32(f, kCommon + 4, seq);
    put64(f, kCommon + 8, mono_us);
    put64(f, kCommon + 16, epoch_ms);
    put32(f, kCommon + 24, records);
    put32(f, kCommon + 28, frames);
    put32(f, kCommon + 32, elapsed_ms);
    put32(f, kCommon + 36, status);
    return pad_min(f);
}

inline bytes build_confirm_req(const uint8_t dst[6], const uint8_t src[6],
                               const std::string& name)
{
    bytes f = make_frame(dst, src, 4, 8, name.size());
    put16(f, kCommon + 4, static_cast<uint16_t>(name.size()));
    put16(f, kCommon + 6, 0);
    std::memcpy(f.data() + kCommon + 8, name.data(), name.size());
    return pad_min(f);
}

inline bytes build_hello_frame(const uint8_t dst[6], const uint8_t src[6],
                               uint32_t nonce)
{
    return build_hello(dst, src, nonce);
}

struct out_busy { uint16_t dropped; uint16_t last_status; };

inline bytes build_busy(const uint8_t dst[6], const uint8_t src[6],
                        uint16_t dropped, uint16_t last_status)
{
    bytes f = make_frame(dst, src, 10, 8);
    put16(f, kCommon + 4, dropped);
    put16(f, kCommon + 6, last_status);
    return pad_min(f);
}

inline bytes build_bye(const uint8_t dst[6], const uint8_t src[6],
                       uint16_t reason, uint16_t last_status)
{
    bytes f = make_frame(dst, src, 7, 8);
    put16(f, kCommon + 4, reason);
    put16(f, kCommon + 6, last_status);
    return pad_min(f);
}

// ── 解析：全部基于 spdb_frame_view_t，不自己算 subhead_off ──────
//
// 关键提醒：**固定字段在子头内部**（`subhead+4` 起），不在 payload 里；
// `payload` 从 `subhead + bytes` 起，只覆盖可变载荷。所以边界检查统一用
// `tail = bytes + payload_len`（子头起点到帧尾的字节数），不要只看
// payload_len —— 否则 hello/run_end 这类「字段全在子头里」的帧会误判。

inline void eth_src(const spdb_frame_view_t& v, uint8_t out[6])
{
    std::memcpy(out, v.frame + 6, 6);
}

inline void eth_dst(const spdb_frame_view_t& v, uint8_t out[6])
{
    std::memcpy(out, v.frame + 0, 6);
}

inline size_t sub_tail(const spdb_frame_view_t& v)
{
    return static_cast<size_t>(spdb_rd_le16(v.subhead + 2)) + v.payload_len;
}

struct hello_t { uint32_t nonce = 0; };

inline bool parse_hello(const spdb_frame_view_t& v, hello_t* out)
{
    if (sub_tail(v) < 8)
        return false;
    out->nonce = spdb_rd_le32(v.subhead + 4);
    return true;
}

struct cmd_t { std::string text; };

inline bool parse_cmd(const spdb_frame_view_t& v, cmd_t* out)
{
    const size_t tail = sub_tail(v);
    if (tail < 8)
        return false;
    const uint16_t text_len = spdb_rd_le16(v.subhead + 4);
    if (text_len > tail - 8)
        return false;
    out->text.assign(reinterpret_cast<const char*>(v.subhead + 8), text_len);
    return true;
}

struct run_begin_t {
    uint32_t    seq       = 0;
    uint64_t    mono_us   = 0;
    uint64_t    epoch_ms  = 0;
    std::string echo;
};

inline bool parse_run_begin(const spdb_frame_view_t& v, run_begin_t* out)
{
    const size_t tail = sub_tail(v);
    if (tail < 28)
        return false;
    out->seq      = spdb_rd_le32(v.subhead + 4);
    out->mono_us  = static_cast<uint64_t>(spdb_rd_le32(v.subhead + 8)) |
                    (static_cast<uint64_t>(spdb_rd_le32(v.subhead + 12)) << 32);
    out->epoch_ms = static_cast<uint64_t>(spdb_rd_le32(v.subhead + 16)) |
                    (static_cast<uint64_t>(spdb_rd_le32(v.subhead + 20)) << 32);
    const uint16_t text_len = spdb_rd_le16(v.subhead + 24);
    if (text_len > tail - 28)
        return false;
    out->echo.assign(reinterpret_cast<const char*>(v.subhead + 28), text_len);
    return true;
}

struct run_end_t {
    uint32_t seq        = 0;
    uint64_t mono_us    = 0;
    uint64_t epoch_ms   = 0;
    uint32_t records    = 0;
    uint32_t frames     = 0;
    uint32_t elapsed_ms = 0;
    uint32_t status     = 0;
};

inline bool parse_run_end(const spdb_frame_view_t& v, run_end_t* out)
{
    if (sub_tail(v) < 40)
        return false;
    out->seq        = spdb_rd_le32(v.subhead + 4);
    out->mono_us    = static_cast<uint64_t>(spdb_rd_le32(v.subhead + 8)) |
                      (static_cast<uint64_t>(spdb_rd_le32(v.subhead + 12)) << 32);
    out->epoch_ms   = static_cast<uint64_t>(spdb_rd_le32(v.subhead + 16)) |
                      (static_cast<uint64_t>(spdb_rd_le32(v.subhead + 20)) << 32);
    out->records    = spdb_rd_le32(v.subhead + 24);
    out->frames     = spdb_rd_le32(v.subhead + 28);
    out->elapsed_ms = spdb_rd_le32(v.subhead + 32);
    out->status     = spdb_rd_le32(v.subhead + 36);
    return true;
}

struct confirm_req_t { std::string name; };

inline bool parse_confirm_req(const spdb_frame_view_t& v, confirm_req_t* out)
{
    const size_t tail = sub_tail(v);
    if (tail < 8)
        return false;
    const uint16_t name_len = spdb_rd_le16(v.subhead + 4);
    if (name_len > tail - 8)
        return false;
    out->name.assign(reinterpret_cast<const char*>(v.subhead + 8), name_len);
    return true;
}

struct busy_t { uint16_t dropped = 0; uint16_t last_status = 0; };

inline bool parse_busy(const spdb_frame_view_t& v, busy_t* out)
{
    if (sub_tail(v) < 8)
        return false;
    out->dropped     = spdb_rd_le16(v.subhead + 4);
    out->last_status = spdb_rd_le16(v.subhead + 6);
    return true;
}

struct bye_t { uint16_t reason = 0; uint16_t last_status = 0; };

inline bool parse_bye(const spdb_frame_view_t& v, bye_t* out)
{
    if (sub_tail(v) < 8)
        return false;
    out->reason      = spdb_rd_le16(v.subhead + 4);
    out->last_status = spdb_rd_le16(v.subhead + 6);
    return true;
}

/// 解析一个 log 帧的全部记录。任一条越界 → 整帧坏（返回 false，out 清空）。
inline bool parse_log(const spdb_frame_view_t& v, uint32_t* frame_seq,
                      std::vector<out_record>* out)
{
    const size_t tail = sub_tail(v);
    if (tail < 12)
        return false;

    const uint32_t fs  = spdb_rd_le32(v.subhead + 4);
    const uint16_t cnt = spdb_rd_le16(v.subhead + 8);

    std::vector<out_record> recs;
    recs.reserve(cnt);

    const uint8_t* p    = v.subhead + 12;
    size_t         left = tail - 12;
    for (uint16_t i = 0; i < cnt; ++i) {
        if (left < 16)
            return false;
        out_record r;
        r.seq    = spdb_rd_le32(p + 0);
        r.ts_us  = static_cast<uint64_t>(spdb_rd_le32(p + 4)) |
                   (static_cast<uint64_t>(spdb_rd_le32(p + 8)) << 32);
        const uint16_t body_len = spdb_rd_le16(p + 12);
        r.level  = p[14];
        r.flags  = p[15];
        if (static_cast<size_t>(body_len) > left - 16)
            return false;
        r.body.assign(reinterpret_cast<const char*>(p + 16), body_len);
        recs.push_back(std::move(r));
        const size_t adv = 16 + static_cast<size_t>(body_len);
        p    += adv;
        left -= adv;
    }

    *frame_seq = fs;
    *out = std::move(recs);
    return true;
}

// ── 以太 MAC 文本 ───────────────────────────────────────────────
inline std::string mac_str(const uint8_t mac[6])
{
    char buf[18];
    std::snprintf(buf, sizeof buf, "%02x:%02x:%02x:%02x:%02x:%02x",
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return std::string(buf);
}

/// `xx:xx:xx:xx:xx:xx` → 6 字节。严格 17 字符，挡掉笔误。
/// 手写十六进制而不是 `%2x%c`：sscanf 在最后一个字节处没有字符可读，
/// `%c` 不产生转换，会返回 1 并把合法 MAC 判成非法。
inline bool parse_mac(const char* s, uint8_t out[6])
{
    if (s == nullptr || std::strlen(s) != 17)
        return false;
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (int i = 0; i < 6; ++i) {
        const int hi = hex(s[i * 3 + 0]);
        const int lo = hex(s[i * 3 + 1]);
        if (hi < 0 || lo < 0)
            return false;
        if (i < 5 && s[i * 3 + 2] != ':')
            return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

}  // namespace spdbwire
