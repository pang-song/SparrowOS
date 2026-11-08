#pragma once

// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本头只允许 kernel 专有层使用；共享核心 include 它会直接编译失败。
// 宿主单测可显式 -DR8169_KERNEL_LAYER=1 复用同一份纯函数。
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel-only header included outside kernel layer"
#endif
/**
 * r8169_l2_codec.h — L2 事件的纯解码（无内核依赖，宿主可测）
 *
 * 把“以太网头怎么读 / 怎么分类 / hash 怎么算 / 帧尾测试头怎么认”从
 * `r8169_kernel_l2.cpp` 里拆出来，理由只有一个：这三处错一位都不会当场炸，
 * 而是“分类错了 / hash 对不上”这种事后才发作的形态，值得一个宿主单测。
 *
 * 这里不碰锁、不碰时间、不碰调度；只吃字节、出结构。
 */
#include <stdint.h>

namespace r8169 {
namespace kernel {

/// 四个固定订阅类 + `other`（不写文件，只计数）。
enum class rx_l2_class : uint8_t {
    ipv4  = 0,
    ipv6  = 1,
    arp   = 2,
    spdb  = 3,
    other = 4,
};

constexpr uint32_t kL2ClassCount = 4;   ///< 四类固定过滤器

/// 帧尾测试头缺失时的标记（对端不带头 / magic 不匹配）。
constexpr uint16_t kL2NoTestTag = 0xFFFF;

constexpr uint16_t kEtherTypeIPv4 = 0x0800;
constexpr uint16_t kEtherTypeIPv6 = 0x86DD;
constexpr uint16_t kEtherTypeARP  = 0x0806;
constexpr uint16_t kEtherTypeSpDB = 0x88B5;
constexpr uint16_t kEtherTypeVlan = 0x8100;
constexpr uint16_t kEtherTypeQinQ = 0x88A8;

constexpr uint32_t kL2HeadBytes    = 64;    ///< 事件内帧头快照
constexpr uint32_t kL2CaptureBytes = 2048;  ///< 每类首帧 capture（超出标 trunc）

/// capture / event 的 flags。
constexpr uint16_t kL2FlagCaptureTrunc = 1u << 0;
constexpr uint16_t kL2FlagVlan         = 1u << 1;   ///< 帧里有 802.1Q/802.1ad 标签

inline uint16_t l2_read_be16(const uint8_t* p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

inline uint16_t l2_read_le16(const uint8_t* p)
{
    return (uint16_t)(((uint16_t)p[1] << 8) | (uint16_t)p[0]);
}

/// FNV-1a 32；输入是去掉 FCS 的整帧字节（含以太网头）。
inline uint32_t l2_fnv1a32(const uint8_t* p, uint32_t n)
{
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; ++i) {
        h ^= (uint32_t)p[i];
        h *= 16777619u;
    }
    return h;
}

inline rx_l2_class l2_classify_ethertype(uint16_t ethertype)
{
    switch (ethertype) {
    case kEtherTypeIPv4: return rx_l2_class::ipv4;
    case kEtherTypeIPv6: return rx_l2_class::ipv6;
    case kEtherTypeARP:  return rx_l2_class::arp;
    case kEtherTypeSpDB: return rx_l2_class::spdb;
    default:             return rx_l2_class::other;
    }
}

inline const char* l2_class_name(uint32_t idx)
{
    switch (idx) {
    case (uint32_t)rx_l2_class::ipv4:  return "ipv4";
    case (uint32_t)rx_l2_class::ipv6:  return "ipv6";
    case (uint32_t)rx_l2_class::arp:   return "arp";
    case (uint32_t)rx_l2_class::spdb:  return "spdb";
    case (uint32_t)rx_l2_class::other: return "other";
    default: return "?";
    }
}

struct l2_decode {
    uint16_t    ethertype = 0;   ///< 有效 EtherType（VLAN 取内层）
    uint16_t    vlan_tci  = 0;   ///< 线上 TCI（tagged 为 true 时有效）
    bool        tagged    = false;
    rx_l2_class cls       = rx_l2_class::other;
};

/**
 * Ethernet II + 一层 802.1Q / 802.1ad。
 *
 * `len` 是去掉 FCS 后的 L2 长度；调用方必须保证 `len >= 14`。
 * 标签保留在帧里（RxVlan=0），这里只把有效 EtherType 剥出来给订阅者过滤，
 * 不改帧字节。
 */
inline l2_decode l2_decode_frame(const uint8_t* p, uint32_t len)
{
    l2_decode d{};
    d.ethertype = l2_read_be16(p + 12);
    if ((d.ethertype == kEtherTypeVlan || d.ethertype == kEtherTypeQinQ) &&
        len >= 18) {
        d.vlan_tci  = l2_read_be16(p + 14);
        d.ethertype = l2_read_be16(p + 16);
        d.tagged    = true;
    }
    d.cls = l2_classify_ethertype(d.ethertype);
    return d;
}

struct l2_test_tag {
    uint16_t run     = kL2NoTestTag;
    uint16_t ordinal = kL2NoTestTag;
    bool     present = false;
};

/**
 * 帧尾 8 B 测试头：magic "RXT1" + u16 run_id + u16 ordinal（小端）。
 * 对端没有这个头时 present=false；不据此判失败。
 */
inline l2_test_tag l2_parse_test_tag(const uint8_t* p, uint32_t len)
{
    l2_test_tag t{};
    if (len < 22) return t;   // 14 B 头 + 8 B 尾，最短也放不下
    const uint8_t* q = p + (len - 8);
    if (q[0] != 'R' || q[1] != 'X' || q[2] != 'T' || q[3] != '1') return t;
    t.run     = l2_read_le16(q + 4);
    t.ordinal = l2_read_le16(q + 6);
    t.present = true;
    return t;
}

}  // namespace kernel
}  // namespace r8169
