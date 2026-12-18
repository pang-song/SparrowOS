/**
 * af_packet.hpp — AF_PACKET 链路后端（真网卡 / tap）
 *
 * 从 `dev_tools/spdb-tester/packet_socket.hpp` 迁移并演进，只补三处
 * （tester 草案 §2.2）：
 *   1. **默认不开 promisc**：SpDB 的 hello 单播到 tester MAC，正常 MAC
 *      过滤就收得到；调试用 `--promisc` 显式打开。
 *   2. **默认挂经典 BPF `ether proto 0x88b5`**：实机上这张卡还跑 SSH 等
 *      流量，过滤在**内核**做，不影响协议，也让 poll 不抖。
 *   3. **保留 `PACKET_IGNORE_OUTGOING`**：避免把自己 TX 的帧再收上来；
 *      老内核不支持时降级（协议层自己按方向丢弃并计数）。
 *
 * 本层只包系统调用，不认 SpDB 协议。
 */

#pragma once

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/filter.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdint>
#include <string>

#include "link/link.hpp"

namespace spdblink {

#ifndef PACKET_IGNORE_OUTGOING
#define PACKET_IGNORE_OUTGOING 23
#endif

class af_packet_link : public link {
public:
    af_packet_link(std::string iface, const link_options& opt)
        : iface_(std::move(iface)), opt_(opt) {}

    ~af_packet_link() override { close(); }

    bool open(std::string* err) override
    {
        ifindex_ = static_cast<int>(if_nametoindex(iface_.c_str()));
        if (ifindex_ == 0) {
            *err = "if_nametoindex(" + iface_ + "): " + strerror(errno);
            return false;
        }

        fd_ = ::socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
        if (fd_ < 0) {
            *err = std::string("socket(AF_PACKET): ") + strerror(errno);
            return false;
        }

        sockaddr_ll sll {};
        sll.sll_family   = AF_PACKET;
        sll.sll_protocol = htons(ETH_P_ALL);
        sll.sll_ifindex  = ifindex_;
        if (::bind(fd_, reinterpret_cast<sockaddr*>(&sll), sizeof sll) != 0) {
            *err = "bind(" + iface_ + "): " + strerror(errno);
            close();
            return false;
        }

        // **必须非阻塞**：daemon 的 `poll_link()` 会一直 recv 到「没有帧」为止，
        // `recv_frame()` 用 EAGAIN → 0 表达这一状态。阻塞 fd 会让 daemon 在
        // 收完 hello 后永久卡在 recv 里，`accept`/IPC 全部停摆。
        // QEMU 的 socket 后端本来就设了 O_NONBLOCK，所以 E2E 没暴露；
        // 实机 iface: 路径必现（2026-12-03 实机首次点火）。
        const int fl = ::fcntl(fd_, F_GETFL, 0);
        if (fl < 0 || ::fcntl(fd_, F_SETFL, fl | O_NONBLOCK) < 0) {
            *err = std::string("fcntl(O_NONBLOCK): ") + strerror(errno);
            close();
            return false;
        }

        // 9K 帧会顶穿默认 rcvbuf；不放大就会把「用户态来不及收」误判成丢帧。
        int buf = 8 << 20;
        (void)::setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
        (void)::setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &buf, sizeof buf);

        int one = 1;
        if (::setsockopt(fd_, SOL_PACKET, PACKET_IGNORE_OUTGOING,
                         &one, sizeof one) != 0) {
            // 老内核没有该选项：不是致命错误，协议层按方向丢弃。
            fprintf(stderr, "[spdbd] warn: PACKET_IGNORE_OUTGOING unsupported (%s)\n",
                    strerror(errno));
        }

        if (opt_.promisc) {
            std::string perr;
            set_promisc(&perr);   // 失败不阻止启动：只是收不到非本机 MAC 的帧
            if (!perr.empty())
                fprintf(stderr, "[spdbd] warn: %s\n", perr.c_str());
        }

        if (opt_.filter_ethertype != 0) {
            std::string ferr;
            if (!attach_ethertype_filter(opt_.filter_ethertype, &ferr))
                fprintf(stderr, "[spdbd] warn: BPF filter: %s\n", ferr.c_str());
        }

        return true;
    }

    void close()
    {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    int fd() const override { return fd_; }

    int recv_frame(uint8_t* buf, size_t cap) override
    {
        for (;;) {
            const ssize_t n = ::recv(fd_, buf, cap, 0);
            if (n < 0) {
                if (errno == EINTR)
                    return 0;
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    return 0;
                return -1;
            }
            if (n == 0)
                return 0;
            // AF_PACKET 读到的是完整以太帧（不含 FCS）；短帧仍可能带 pad。
            return static_cast<int>(n);
        }
    }

    bool send_frame(const uint8_t* buf, size_t len, std::string* err) override
    {
        for (;;) {
            const ssize_t n = ::send(fd_, buf, len, 0);
            if (n == static_cast<ssize_t>(len))
                return true;
            if (n < 0 && (errno == EINTR))
                continue;
            if (n < 0 && (errno == EAGAIN || errno == ENOBUFS)) {
                usleep(50);
                continue;
            }
            *err = std::string("send: ") + strerror(errno);
            return false;
        }
    }

    bool local_mac(uint8_t out[6]) override
    {
        // 走 ioctl 而不是 sysfs：`unshare -rn` 新建 netns 时 /sys 可能仍指向
        // 宿主，ioctl 只看当前 netns。
        int s = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (s < 0)
            return false;
        ifreq ifr {};
        snprintf(ifr.ifr_name, IFNAMSIZ, "%s", iface_.c_str());
        const int rc = ::ioctl(s, SIOCGIFHWADDR, &ifr);
        ::close(s);
        if (rc != 0)
            return false;
        for (int i = 0; i < 6; ++i)
            out[i] = static_cast<uint8_t>(ifr.ifr_hwaddr.sa_data[i]);
        return true;
    }

    int mtu() const override
    {
        int s = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (s < 0)
            return 0;
        ifreq ifr {};
        snprintf(ifr.ifr_name, IFNAMSIZ, "%s", iface_.c_str());
        const int rc = ::ioctl(s, SIOCGIFMTU, &ifr);
        ::close(s);
        return rc == 0 ? ifr.ifr_mtu : 0;
    }

    bool carrier() const override
    {
        int s = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (s < 0)
            return false;
        ifreq ifr {};
        snprintf(ifr.ifr_name, IFNAMSIZ, "%s", iface_.c_str());
        const int rc = ::ioctl(s, SIOCGIFFLAGS, &ifr);
        ::close(s);
        if (rc != 0)
            return false;
        return (ifr.ifr_flags & IFF_RUNNING) != 0;
    }

    std::string describe() const override { return "iface:" + iface_; }

private:
    // 经典 BPF（tcpdump `ether proto N` 的等价物）：
    //   ldh [12]        ; 以太类型
    //   jeq N, 0, 1     ; 不等就跳过下一条 ret
    //   ret #0xffffffff ; 收全帧
    //   ret #0          ; 丢
    // 过滤在**内核**做：不影响协议，只是让用户态不被无关流量醒。
    bool attach_ethertype_filter(uint16_t ethertype, std::string* err)
    {
        sock_filter code[] = {
            { BPF_LD | BPF_H | BPF_ABS, 0, 0, 12 },
            { BPF_JMP | BPF_JEQ | BPF_K, 0, 1, ethertype },
            { BPF_RET | BPF_K, 0, 0, 0xFFFFFFFFu },
            { BPF_RET | BPF_K, 0, 0, 0 },
        };
        sock_fprog prog {};
        prog.len = static_cast<unsigned short>(sizeof code / sizeof code[0]);
        prog.filter = code;
        if (::setsockopt(fd_, SOL_SOCKET, SO_ATTACH_FILTER,
                         &prog, sizeof prog) != 0) {
            *err = std::string("SO_ATTACH_FILTER: ") + strerror(errno);
            return false;
        }
        return true;
    }

    void set_promisc(std::string* err)
    {
        packet_mreq mreq {};
        mreq.mr_ifindex = ifindex_;
        mreq.mr_type    = PACKET_MR_PROMISC;
        if (::setsockopt(fd_, SOL_PACKET, PACKET_ADD_MEMBERSHIP,
                         &mreq, sizeof mreq) != 0)
            *err = "PACKET_ADD_MEMBERSHIP(promisc): " + std::string(strerror(errno));
    }

    std::string iface_;
    link_options opt_ {};
    int fd_      = -1;
    int ifindex_ = 0;
};

}  // namespace spdblink
