#pragma once

// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本头只允许 kernel 专有层使用；共享核心 include 它会直接编译失败。
#if !defined(R8169_KERNEL_LAYER)
#  error "r8169 kernel-only header included outside kernel layer"
#endif
/**
 * r8169_kernel_icmp.h — M2a 的第一个 TX 载荷：ICMP echo request
 *
 * 为什么先做 ICMP：它是最小的"看得见往返"的 L3 载荷。发出去，对端
 * （PSLaptop 的 stock Linux）自动回 echo reply；reply 由 RX 中断送进
 * IPv4 订阅者。于是同一轮实验同时验证：
 *   · TX：提交 → 门铃 → ISR 收完成（cookie 翻 done）；
 *   · RX：中断 → worker → L2 → ipv4 订阅者（对端回包）。
 *
 * 本模块只做**纯字节构造**（无 I/O、无锁、无内核对象），所以可以单独
 * 在宿主上验算校验和。帧缓冲由调用方给；`icmp_static_frame()` 只是给
 * kshell 的 ping 命令提供一个"一帧在飞"的静态缓冲（BSS，直映射窗内，
 * 满足零拷贝的物理连续前提）。
 *
 * 校验和是**软件**算的：设计方裁定（§0.1）TX 校验和 offload 不做，
 * `opts2` 恒 0。
 */
#include <stdint.h>

namespace r8169 {
namespace kernel {

/// 以太网最小帧（不含 FCS）。发送侧显式补到 60 B，不依赖 MAC 自动 pad。
constexpr uint32_t kEthMinFrameBytes = 60;
/// kshell ping 单帧缓冲容量（1514 常规帧；巨帧不走这条命令）。
constexpr uint32_t kIcmpFrameCapacity = 1514;

struct icmp_echo_params {
    uint8_t  dst_mac[6] = {};
    uint8_t  src_mac[6] = {};
    uint32_t src_ip = 0;        ///< 主机字节序
    uint32_t dst_ip = 0;        ///< 主机字节序
    uint16_t id = 0;
    uint16_t seq = 0;
    uint32_t payload_bytes = 32;
};

/**
 * 构造一帧 Ethernet + IPv4 + ICMP echo request，并把帧补齐到 60 B。
 *
 * @return 实际帧长（不含 FCS）；0 = 参数非法/容量不足。
 */
uint32_t icmp_build_echo(uint8_t* frame, uint32_t cap,
                         const icmp_echo_params& p);

/// 互联网校验和（RFC 1071）。`len` 为字节数，奇数长度按尾部补 0 处理。
uint16_t inet_checksum(const void* data, uint32_t len);

/// 单帧静态缓冲（BSS）。调用方必须保证上一帧完成后再复用。
uint8_t* icmp_static_frame();
constexpr uint32_t icmp_static_capacity() { return kIcmpFrameCapacity; }

}  // namespace kernel
}  // namespace r8169
