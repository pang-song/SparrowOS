// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel icmp must be compiled with R8169_KERNEL_LAYER"
#endif

/**
 * r8169_kernel_icmp.cpp — Ethernet + IPv4 + ICMP echo request 的纯构造
 *
 * 字节布局（不含 FCS）：
 *
 *   [0..5]   dst MAC        [6..11]  src MAC       [12..13] 0x0800
 *   [14]     0x45           [15]     tos=0
 *   [16..17] total len      [18..19] id            [20..21] flags/frag=0
 *   [22]     ttl=64         [23]     proto=1
 *   [24..25] header csum    [26..29] src ip        [30..33] dst ip
 *   [34]     type=8         [35]     code=0
 *   [36..37] icmp csum      [38..39] icmp id       [40..41] icmp seq
 *   [42..]   payload
 *   ...      pad 到 60 B
 *
 * 全部字段按网络字节序手工写入（不做 unaligned 结构体覆盖，避免 padding /
 * 对齐假设）。IP total length **不含**最后补到 60 B 的 pad。
 */

#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_kernel_icmp.h"

namespace r8169 {
namespace kernel {

namespace {

constexpr uint32_t kEthHeaderBytes = 14;
constexpr uint32_t kIpv4HeaderBytes = 20;
constexpr uint32_t kIcmpHeaderBytes = 8;
constexpr uint16_t kEtherTypeIPv4 = 0x0800;

inline void put_be16(uint8_t* p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v & 0xFFu);
}

inline void put_be32(uint8_t* p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v >> 24);
    p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);
    p[3] = static_cast<uint8_t>(v);
}

}  // namespace

uint16_t inet_checksum(const void* data, uint32_t len)
{
    const auto* p = static_cast<const uint8_t*>(data);
    uint32_t sum = 0;
    for (uint32_t i = 0; i + 1u < len; i += 2u)
        sum += (static_cast<uint32_t>(p[i]) << 8) | p[i + 1u];
    if ((len & 1u) != 0)
        sum += static_cast<uint32_t>(p[len - 1u]) << 8;   // 尾部补 0
    while ((sum >> 16) != 0)
        sum = (sum & 0xFFFFu) + (sum >> 16);
    return static_cast<uint16_t>(~sum);
}

uint32_t icmp_build_echo(uint8_t* frame, uint32_t cap,
                         const icmp_echo_params& p)
{
    if (frame == nullptr)
        return 0;
    if (p.payload_bytes > (kIcmpFrameCapacity - kEthHeaderBytes -
                           kIpv4HeaderBytes - kIcmpHeaderBytes))
        return 0;

    const uint32_t l3 = kIpv4HeaderBytes + kIcmpHeaderBytes + p.payload_bytes;
    uint32_t len = kEthHeaderBytes + l3;
    if (len > cap)
        return 0;
    if (l3 > 0xFFFFu)
        return 0;

    // L2
    for (uint32_t i = 0; i < 6; ++i) frame[i] = p.dst_mac[i];
    for (uint32_t i = 0; i < 6; ++i) frame[6u + i] = p.src_mac[i];
    put_be16(frame + 12, kEtherTypeIPv4);

    // L3
    uint8_t* ip = frame + kEthHeaderBytes;
    ip[0] = 0x45;                    // version 4, IHL 5 (20 B)
    ip[1] = 0;                       // DSCP/ECN
    put_be16(ip + 2, static_cast<uint16_t>(l3));
    put_be16(ip + 4, p.id);          // IP identification（与 ICMP id 不同层）
    put_be16(ip + 6, 0);             // flags/fragment offset
    ip[8] = 64;                      // TTL
    ip[9] = 1;                       // protocol = ICMP
    put_be16(ip + 10, 0);            // checksum 先清零
    put_be32(ip + 12, p.src_ip);
    put_be32(ip + 16, p.dst_ip);
    put_be16(ip + 10, inet_checksum(ip, kIpv4HeaderBytes));

    // ICMP echo request
    uint8_t* icmp = ip + kIpv4HeaderBytes;
    icmp[0] = 8;                     // type = echo request
    icmp[1] = 0;                     // code
    put_be16(icmp + 2, 0);           // checksum 先清零
    put_be16(icmp + 4, p.id);
    put_be16(icmp + 6, p.seq);
    for (uint32_t i = 0; i < p.payload_bytes; ++i)
        icmp[kIcmpHeaderBytes + i] = static_cast<uint8_t>((p.id + p.seq + i) & 0xFFu);
    put_be16(icmp + 2,
             inet_checksum(icmp, kIcmpHeaderBytes + p.payload_bytes));

    // 显式补到 60 B（以太网最小帧不含 FCS）；IP total length 不变。
    for (uint32_t i = len; i < kEthMinFrameBytes; ++i)
        frame[i] = 0;
    if (len < kEthMinFrameBytes)
        len = kEthMinFrameBytes;
    return len;
}

uint8_t* icmp_static_frame()
{
    // BSS 静态缓冲：内核镜像在直映射窗里（KImgvbase = 0xFFFF800000000000），
    // 所以 `kernel_va_to_phys_contiguous()` 对它免检直接给 PA。
    // 单帧在飞：kshell ping 是 submit → wait → 下一帧，不会同时占两块。
    static uint8_t g_frame[kIcmpFrameCapacity];
    return g_frame;
}

}  // namespace kernel
}  // namespace r8169
