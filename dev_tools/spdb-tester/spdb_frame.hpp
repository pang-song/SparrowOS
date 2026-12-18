/**
 * spdb_frame.hpp — SpDB 实验帧（EtherType 0x88B5）的构造与解析
 *
 * 字节布局与三处既有实现**逐字节一致**，改任何一处必须同步另外两处：
 *   · kernel 侧构造 rx_req：`r8169_kshell_job.cpp` 的 `build_rx_req()`；
 *   · kernel 侧校验数据帧：同文件 `rx_d1_body()` 的 `hdr_ok` 表达式；
 *   · Linux 侧旧实现：`real_mechain_test/tools/d1_link.py`、`d1_stress_tx.c`。
 *
 * 布局（14 B 以太头之后是 SpDB 头，多字节字段一律小端）：
 *
 *   偏移  长度  字段
 *   ─── 以太头 ───
 *   0     6    dst MAC
 *   6     6    src MAC
 *   12    2    EtherType = 0x88B5（**大端**，以太网惯例）
 *   ─── SpDB 头 ───
 *   14    1    magic   = 'S' (0x53)
 *   15    1    version = 1
 *   16    1    stream  = 5（test-local，不占正式流号）
 *   17    1    op      = 1(rx_req) / 2(data)
 *   18    2    flags      (le16，恒 0)
 *   20    2    hdr_bytes  (le16，rx_req=24 / data=16)
 *   22    4    session    (le32)
 *   ─── rx_req 独有（hdr_bytes=24，总长 38，补齐到 60）───
 *   26    2    length     (le16)  要求的数据帧长
 *   28    2    pad        (le16，恒 0)
 *   30    4    limit      (le32)  期望帧数
 *   34    4    session    (le32)  回显，与偏移 22 同值
 *   ─── data 独有（hdr_bytes=16）───
 *   26    4    seq        (le32)
 *
 * 最短帧 60 B：以太网最小帧（不含 FCS；FCS 由发送网卡补，接收侧由
 * 描述符长度字段带回 —— kernel 侧 `len_fcs - 4` 就是这个缘故）。
 *
 * 本头文件只有常量与纯函数，不碰任何系统调用。
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace spdb {

// ── 协议常量 ─────────────────────────────────────────────────────
inline constexpr uint16_t kEtherType = 0x88B5;
inline constexpr uint8_t  kMagic     = 'S';   // 0x53
inline constexpr uint8_t  kVersion   = 1;
inline constexpr uint8_t  kStream    = 5;     // test-local
inline constexpr uint8_t  kOpReq     = 1;
inline constexpr uint8_t  kOpData    = 2;
inline constexpr uint16_t kHdrReq    = 24;
inline constexpr uint16_t kHdrData   = 16;

inline constexpr size_t   kEthHdr    = 14;
inline constexpr size_t   kFrameMin  = 60;    // 以太最小帧（不含 FCS）

/// `limit` 上限，与 kernel 命令面一致（位图最多 8 MiB）。
inline constexpr uint32_t kLimitMax  = 64u * 1024u * 1024u;

/**
 * D1 协议指定的测试目的地址 —— **协议常量，不是任何一台机器的真值**。
 *
 * kernel 侧的 `rx_req` 固定发往它；tester 因此必须开 promisc 才收得到
 * （真实网卡的 MAC 过滤在硬件里，不进 promisc 就在网卡上被丢掉，
 * 根本到不了 AF_PACKET）。SUT 角色默认也用它，好让 veth 自测走同一条
 * promisc 路径；`--dst-mac` 可覆盖。
 */
inline constexpr uint8_t kTestDstMac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};

// ── 小端读写 ─────────────────────────────────────────────────────

inline void put_le16(uint8_t* p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
}

inline void put_le32(uint8_t* p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

inline uint16_t get_le16(const uint8_t* p)
{
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                 (static_cast<uint16_t>(p[1]) << 8));
}

inline uint32_t get_le32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline void put_mac(uint8_t* dst, const uint8_t src[6])
{
    for (int i = 0; i < 6; ++i)
        dst[i] = src[i];
}

// ── rx_req（SUT → tester 的实验开始帧）──────────────────────────

struct rx_req {
    uint8_t  guest_mac[6];   ///< 发起方（SUT）的 MAC，数据帧的目的地址
    uint16_t length;         ///< 数据帧长（L2，不含 FCS）
    uint32_t limit;          ///< 期望帧数
    uint32_t session;        ///< 本轮会话号，数据帧原样回填
};

/// 是不是一条合法 rx_req。只看协议字段，**不看目的地址**（tester 开了
/// promisc，目的地址可能是 `kTestDstMac` 而非本机 MAC）。
inline bool parse_rx_req(const uint8_t* f, size_t n, rx_req* out)
{
    if (f == nullptr || out == nullptr)
        return false;
    if (n < kEthHdr + kHdrReq)
        return false;
    if (f[12] != 0x88 || f[13] != 0xB5)
        return false;

    const uint8_t* h = f + kEthHdr;
    if (h[0] != kMagic || h[1] != kVersion || h[2] != kStream || h[3] != kOpReq)
        return false;
    if (get_le16(h + 6) != kHdrReq)
        return false;

    put_mac(out->guest_mac, f + 6);
    out->length  = get_le16(h + 12);
    out->limit   = get_le32(h + 16);
    out->session = get_le32(h + 20);
    return true;
}

/// 组一条 rx_req。返回帧长（恒为 `kFrameMin`）。
inline size_t build_rx_req(uint8_t* f, const uint8_t dst[6],
                           const uint8_t src[6], uint16_t length,
                           uint32_t limit, uint32_t session)
{
    for (size_t i = 0; i < kFrameMin; ++i)
        f[i] = 0;
    put_mac(f, dst);
    put_mac(f + 6, src);
    f[12] = 0x88;
    f[13] = 0xB5;

    uint8_t* h = f + kEthHdr;
    h[0] = kMagic;
    h[1] = kVersion;
    h[2] = kStream;
    h[3] = kOpReq;
    put_le16(h + 4, 0);
    put_le16(h + 6, kHdrReq);
    put_le32(h + 8, session);
    put_le16(h + 12, length);
    put_le16(h + 14, 0);
    put_le32(h + 16, limit);
    put_le32(h + 20, session);
    return kFrameMin;
}

// ── data（tester → SUT 的回灌帧）────────────────────────────────

struct data_frame {
    uint32_t seq;
    uint16_t length;          ///< 实际收到的 L2 帧长
};

/// 是不是一条发给 `session` 的合法数据帧。
inline bool parse_data(const uint8_t* f, size_t n, uint32_t session,
                       data_frame* out)
{
    if (f == nullptr || out == nullptr)
        return false;
    if (n < kEthHdr + kHdrData)
        return false;
    if (f[12] != 0x88 || f[13] != 0xB5)
        return false;

    const uint8_t* h = f + kEthHdr;
    if (h[0] != kMagic || h[1] != kVersion || h[2] != kStream || h[3] != kOpData)
        return false;
    if (get_le16(h + 6) != kHdrData)
        return false;
    if (get_le32(h + 8) != session)
        return false;

    out->seq    = get_le32(h + 12);
    out->length = static_cast<uint16_t>(n);
    return true;
}

/// 组一条数据帧。`len` 必须 ≥ `kFrameMin`（调用方已校验）。
inline void build_data_frame(uint8_t* f, size_t len, const uint8_t dst[6],
                             const uint8_t src[6], uint32_t session,
                             uint32_t seq)
{
    put_mac(f, dst);
    put_mac(f + 6, src);
    f[12] = 0x88;
    f[13] = 0xB5;

    uint8_t* h = f + kEthHdr;
    h[0] = kMagic;
    h[1] = kVersion;
    h[2] = kStream;
    h[3] = kOpData;
    put_le16(h + 4, 0);
    put_le16(h + 6, kHdrData);
    put_le32(h + 8, session);
    put_le32(h + 12, seq);

    // 载荷填确定性图案，方便对端做「内容没被篡改」的旁证（可选）。
    for (size_t i = kEthHdr + kHdrData; i < len; ++i)
        f[i] = static_cast<uint8_t>(0x40 + (i & 0x3F));
}

}  // namespace spdb
