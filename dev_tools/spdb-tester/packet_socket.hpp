/**
 * packet_socket.hpp — AF_PACKET 链路层原始 socket 的薄封装
 *
 * 分层边界（设计方 2026-12-02 口径：「可以用稍微包装一点的层」）
 * ----------------------------------------------------------------
 *   **本层只包系统调用，不认协议。** 它负责：
 *     · 开 `AF_PACKET/SOCK_RAW/ETH_P_ALL`、bind 到指定 ifindex；
 *     · 收发缓冲、`PACKET_IGNORE_OUTGOING`、混杂成员三项套选项；
 *     · `ioctl(SIOCGIFHWADDR / SIOCGIFMTU)` 取本机 MAC 与 MTU；
 *     · `poll` + `recv` 收帧、`sendmmsg` 批量发帧。
 *   它**不**知道 SpDB、不知道 rx_req、不知道 seq —— 那些在
 *   `spdb_frame.hpp` 与 `spdb_tester.cpp` 里。
 *
 * 为什么不直接用 `syscall()` 裸调：libc 的 `socket/bind/setsockopt/
 * ioctl/poll/recv/sendmmsg` 本身就是系统调用的 1:1 包装，多包一层只会
 * 多一份出错处理的抄写。真正要手写的是**参数的语义**（ sockaddr_ll 怎么填、
 * 为什么要 promisc、为什么 ignore_outgoing），这些都写在注释里。
 *
 * 机器事实不进本文件：网卡名由调用方从命令行传入，MAC/MTU 运行时 ioctl 读。
 */

#pragma once

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <arpa/inet.h>          // htons —— EtherType / sll_protocol 要网络字节序
#include <errno.h>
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

namespace spdb {

/// `PACKET_IGNORE_OUTGOING` 是 Linux 4.20 才有的；老内核上退化成
/// 「把自己发的帧也收上来」——由上层的 `parse_rx_req`/`parse_data`
/// 按协议字段滤掉，不影响正确性，只是多几次无用 recv。
#ifndef PACKET_IGNORE_OUTGOING
#define PACKET_IGNORE_OUTGOING 23
#endif

class packet_socket {
public:
    packet_socket() = default;
    ~packet_socket() { close(); }

    packet_socket(const packet_socket&) = delete;
    packet_socket& operator=(const packet_socket&) = delete;

    /**
     * 开 socket 并 bind 到 `iface`。
     *
     * `promisc`：本 socket 加入混杂成员。**tester 必须开** —— `rx_req` 的
     * 目的地址是协议常量 `02:00:00:00:00:01`，不等于本机 MAC，真实网卡的
     * MAC 过滤在硬件里，不开混杂帧根本到不了驱动。用
     * `PACKET_ADD_MEMBERSHIP` 而不是 `ioctl(SIOCSIFFLAGS)`：只让**本 socket**
     * 混杂，不改网卡全局状态、不改 MAC，也不影响同机其它进程。
     *
     * `ignore_outgoing`：不把自己发出去的帧再收上来。
     */
    bool open(const char* iface, bool promisc, bool ignore_outgoing)
    {
        ifindex_ = static_cast<int>(if_nametoindex(iface));
        if (ifindex_ == 0) {
            snprintf(err_, sizeof err_, "if_nametoindex(%s): %s",
                     iface, strerror(errno));
            return false;
        }
        snprintf(ifname_, sizeof ifname_, "%s", iface);

        fd_ = ::socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
        if (fd_ < 0) {
            snprintf(err_, sizeof err_, "socket(AF_PACKET): %s", strerror(errno));
            return false;
        }

        sockaddr_ll sll{};
        sll.sll_family   = AF_PACKET;
        sll.sll_protocol = htons(ETH_P_ALL);
        sll.sll_ifindex  = ifindex_;
        if (::bind(fd_, reinterpret_cast<sockaddr*>(&sll), sizeof sll) != 0) {
            snprintf(err_, sizeof err_, "bind(%s): %s", iface, strerror(errno));
            close();
            return false;
        }

        // 9K × 批量回灌会顶穿默认 rcvbuf；不放大就会把「用户态来不及收」
        // 误判成链路丢帧。8 MiB 是 d1_link.py 的同款取值。
        int buf = 8 << 20;
        (void)::setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
        (void)::setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &buf, sizeof buf);

        if (ignore_outgoing) {
            int one = 1;
            if (::setsockopt(fd_, SOL_PACKET, PACKET_IGNORE_OUTGOING,
                             &one, sizeof one) != 0) {
                // 老内核没有该选项：不是致命错误，降级继续（见文件头注）。
                fprintf(stderr,
                        "[spdb] warn: PACKET_IGNORE_OUTGOING unsupported "
                        "(%s); own frames will be filtered by protocol\n",
                        strerror(errno));
            }
        }

        if (promisc) {
            packet_mreq mreq{};
            mreq.mr_ifindex = ifindex_;
            mreq.mr_type    = PACKET_MR_PROMISC;
            if (::setsockopt(fd_, SOL_PACKET, PACKET_ADD_MEMBERSHIP,
                             &mreq, sizeof mreq) != 0) {
                snprintf(err_, sizeof err_,
                         "PACKET_ADD_MEMBERSHIP(promisc, %s): %s — "
                         "收不到目的地址非本机 MAC 的 rx_req",
                         iface, strerror(errno));
                close();
                return false;
            }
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

    int fd() const { return fd_; }
    int ifindex() const { return ifindex_; }
    const char* ifname() const { return ifname_; }
    const char* error() const { return err_; }

    /// 本机 MAC（运行时 ioctl 读，不写死）。失败返回 false。
    bool local_mac(uint8_t out[6]) const
    {
        // 走 ioctl 而不是 sysfs：`unshare -rn` 新建 netns 时 /sys 仍可能
        // 指向宿主，`/sys/class/net` 看不到新建的 veth。ioctl 只看当前 netns。
        int s = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (s < 0)
            return false;
        ifreq ifr{};
        snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ifname_);
        const int rc = ::ioctl(s, SIOCGIFHWADDR, &ifr);
        ::close(s);
        if (rc != 0)
            return false;
        for (int i = 0; i < 6; ++i)
            out[i] = static_cast<uint8_t>(ifr.ifr_hwaddr.sa_data[i]);
        return true;
    }

    /// 本机 MTU（运行时 ioctl 读）。失败返回 0。
    int mtu() const
    {
        int s = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (s < 0)
            return 0;
        ifreq ifr{};
        snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ifname_);
        const int rc = ::ioctl(s, SIOCGIFMTU, &ifr);
        ::close(s);
        return rc == 0 ? ifr.ifr_mtu : 0;
    }

    /// 等一个可读事件。返回 1=可读，0=超时，-1=出错（EINTR 不算错，返回 0）。
    int wait(int timeout_ms)
    {
        pollfd pfd{};
        pfd.fd = fd_;
        pfd.events = POLLIN;
        for (;;) {
            const int r = ::poll(&pfd, 1, timeout_ms);
            if (r < 0 && errno == EINTR)
                return 0;              // 被信号打断：当成一次空轮询
            return r;
        }
    }

    /// 收一帧进 `buf`，返回帧长；-1 = 出错（EAGAIN/EINTR 也返回 -1，调用方看 errno）。
    ssize_t recv(uint8_t* buf, size_t cap)
    {
        return ::recv(fd_, buf, cap, 0);
    }

    /**
     * 批量发 `n` 条已填好的 `mmsghdr`，发完为止。
     *
     * 为什么要 `sendmmsg` 而不是循环 `send`：64 B 线速是 1.42 Mpps，
     * 每帧一次系统调用会被 syscall 开销卡在几十万 pps；`sendmmsg` 一次陷入
     * 内核提交一整批。批大小由调用方按帧长定（大帧少、小帧多）。
     *
     * `EAGAIN/ENOBUFS` = 发缓冲满，退 50 µs 重试（对端跟不上时背压）。
     * `EINTR` = 被信号打断，重试。
     */
    bool send_batch(mmsghdr* msgs, unsigned int n)
    {
        unsigned int done = 0;
        while (done < n) {
            const int got = ::sendmmsg(fd_, msgs + done, n - done, 0);
            if (got < 0) {
                if (errno == EINTR)
                    continue;
                if (errno == EAGAIN || errno == ENOBUFS) {
                    usleep(50);
                    continue;
                }
                snprintf(err_, sizeof err_, "sendmmsg: %s", strerror(errno));
                return false;
            }
            done += static_cast<unsigned int>(got);
        }
        return true;
    }

private:
    int     fd_      = -1;
    int     ifindex_ = 0;
    char    ifname_[IFNAMSIZ] = {};
    char    err_[256] = {};
};

/// `xx:xx:xx:xx:xx:xx` → 6 字节。失败返回 false。
inline bool parse_mac(const char* s, uint8_t out[6])
{
    if (s == nullptr || strlen(s) != 17)
        return false;
    for (int i = 0; i < 6; ++i) {
        unsigned int b = 0;
        char tail = (i == 5) ? '\0' : ':';
        // %2x 吃掉两位，再校验分隔符 —— 顺带挡掉 18 字符以上的内容。
        if (sscanf(s + i * 3, "%2x%c", &b, &tail) != 2)
            return false;
        if (i < 5 && tail != ':')
            return false;
        if (i == 5 && tail != '\0')
            return false;
        out[i] = static_cast<uint8_t>(b);
    }
    return true;
}

inline void format_mac(const uint8_t mac[6], char* dst, size_t cap)
{
    snprintf(dst, cap, "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

}  // namespace spdb
