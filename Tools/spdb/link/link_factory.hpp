/**
 * link_factory.hpp — `--link <spec>` 的解析与后端选择
 *
 * spec 语法（必须显式，**不做 auto** —— tester 草案 §9）：
 *   iface:<ifname>
 *   qemu:<host>:<port>            daemon 主动 connect QEMU 的 socket netdev
 *   qemu-listen:<host>:<port>     daemon 先 listen（E2E 用）
 *
 * iface 后端默认挂 `ether proto 0x88b5` 的经典 BPF；qemu 后端天然点对点，
 * 不挂过滤。两种后端在 daemon 里是同一个 `link` 接口。
 */

#pragma once

#include <cstdlib>
#include <cstring>
#include <string>

#include "link/af_packet.hpp"
#include "link/link.hpp"
#include "link/qemu_socket.hpp"

namespace spdblink {

namespace detail {

inline bool split_host_port(const std::string& s, std::string* host, int* port,
                            std::string* err)
{
    const size_t colon = s.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= s.size()) {
        *err = "expected <host>:<port>, got '" + s + "'";
        return false;
    }
    *host = s.substr(0, colon);
    const std::string p = s.substr(colon + 1);
    char* end = nullptr;
    const long v = std::strtol(p.c_str(), &end, 10);
    if (end == nullptr || *end != '\0' || v <= 0 || v > 65535) {
        *err = "bad port '" + p + "'";
        return false;
    }
    *port = static_cast<int>(v);
    return true;
}

}  // namespace detail

inline std::unique_ptr<link> make_link(const std::string& spec,
                                       const link_options& opt,
                                       std::string* err)
{
    if (spec.rfind("iface:", 0) == 0) {
        const std::string iface = spec.substr(6);
        if (iface.empty()) {
            *err = "iface: needs an interface name";
            return nullptr;
        }
        link_options o = opt;
        // 默认过滤 EtherType；daemon 会显式传 SpDB 的 0x88b5，这里只兜底。
        if (o.filter_ethertype == 0)
            o.filter_ethertype = 0x88B5;
        return std::make_unique<af_packet_link>(iface, o);
    }

    if (spec.rfind("qemu-listen:", 0) == 0) {
        std::string host;
        int port = 0;
        if (!detail::split_host_port(spec.substr(12), &host, &port, err))
            return nullptr;
        if (opt.src_mac == nullptr) {
            *err = "qemu-listen: backend requires --src-mac";
            return nullptr;
        }
        return std::make_unique<qemu_link>(host, port, /*listen=*/true, opt);
    }

    if (spec.rfind("qemu:", 0) == 0) {
        std::string host;
        int port = 0;
        if (!detail::split_host_port(spec.substr(5), &host, &port, err))
            return nullptr;
        if (opt.src_mac == nullptr) {
            *err = "qemu: backend requires --src-mac";
            return nullptr;
        }
        return std::make_unique<qemu_link>(host, port, /*listen=*/false, opt);
    }

    *err = "unknown link spec '" + spec +
           "' (want iface:<name> | qemu:<host>:<port> | qemu-listen:<host>:<port>)";
    return nullptr;
}

}  // namespace spdblink
