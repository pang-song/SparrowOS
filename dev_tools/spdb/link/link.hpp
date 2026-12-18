/**
 * link.hpp — 链路层抽象（daemon 唯一碰硬件的面）
 *
 * 三种部署形态共用同一个接口，FSM 与协议层零差别（tester 草案 §2.1）：
 *   iface:<name>              AF_PACKET（真网卡 / tap）
 *   qemu:<host>:<port>        QEMU `-netdev socket`，daemon 主动 connect
 *   qemu-listen:<host>:<port> QEMU `-netdev socket`，daemon 先 listen（E2E 用）
 *
 * 约定：
 *   · `fd()` 返回当前该 poll 的 fd（qemu-listen 在 accept 前是监听 fd，
 *     accept 后是连接 fd）；返回 -1 表示暂时无 fd（不应发生）。
 *   · `recv_frame()` 返回 >0 = 帧长，0 = 本轮没有完整帧（或刚 accept），
 *     -1 = 链路错误/对端关闭。
 *   · `send_frame()` 同步发一帧；失败返回 false 并填 err。
 *   · `local_mac()`：iface 走 ioctl，qemu 走构造时给的 `--src-mac`。
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace spdblink {

class link {
public:
    virtual ~link() = default;

    virtual bool open(std::string* err) = 0;
    virtual int  fd() const = 0;

    virtual int  recv_frame(uint8_t* buf, size_t cap) = 0;
    virtual bool send_frame(const uint8_t* buf, size_t len, std::string* err) = 0;

    virtual bool local_mac(uint8_t out[6]) = 0;
    virtual int  mtu() const = 0;
    virtual bool carrier() const = 0;

    /// 人类可读的链路描述（用于横幅 / spdb-status）。
    virtual std::string describe() const = 0;
};

struct link_options {
    const uint8_t* src_mac = nullptr;   ///< qemu 后端必填；iface 后端可空
    bool  promisc = false;              ///< iface 后端：默认关
    // iface 后端的内核 BPF 过滤目标 EtherType；0 = 不挂过滤。
    // 本层不认协议：具体值由 daemon（知道 SpDB）传进来，默认 0x88b5 由 factory
    // 的调用方设置，避免链路层 include 协议头。
    uint16_t filter_ethertype = 0;
    int   open_timeout_ms = 10000;      ///< qemu: 主动 connect 的重试上限
};

}  // namespace spdblink

#include "link/link_factory.hpp"
