/**
 * qemu_socket.hpp — QEMU `-netdev socket` 链路后端
 *
 * QEMU 的 socket netdev 是裸 L2 流，每帧前缀 **4 字节大端长度**：
 *   +0 u32 be  payload_len
 *   +4 u8[len] 完整以太帧（含 14 B 头，不含 FCS）
 *
 * 两种方向（tester 草案 §2.3 / §8.4）：
 *   qemu:<host>:<port>         QEMU 是 server（`listen=`），daemon 主动 connect
 *   qemu-listen:<host>:<port>  daemon 先 bind+listen，打印 LISTENING，等 QEMU
 *                              `connect=`（E2E 用：必须先于 QEMU 就绪）
 *
 * 点对点、无 MAC 过滤；tester 的 `--src-mac` 只是让帧头合法，**不因为
 * 「反正没人过滤」就乱填**——实机与 VM 的行为必须一致。
 */

#pragma once

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

#include "link/link.hpp"

namespace spdblink {

class qemu_link : public link {
public:
    qemu_link(std::string host, int port, bool listen, const link_options& opt)
        : host_(std::move(host)), port_(port), listen_(listen), opt_(opt) {}

    ~qemu_link() override { close_all(); }

    bool open(std::string* err) override
    {
        if (listen_) {
            listen_fd_ = make_socket(err);
            if (listen_fd_ < 0)
                return false;
            sockaddr_in addr {};
            addr.sin_family = AF_INET;
            addr.sin_port   = htons(static_cast<uint16_t>(port_));
            if (::inet_pton(AF_INET, host_.c_str(), &addr.sin_addr) != 1) {
                *err = "bad listen host: " + host_;
                close_all();
                return false;
            }
            if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
                *err = "bind(" + host_ + ":" + std::to_string(port_) + "): " +
                       strerror(errno);
                close_all();
                return false;
            }
            if (::listen(listen_fd_, 1) != 0) {
                *err = std::string("listen: ") + strerror(errno);
                close_all();
                return false;
            }
            // E2E 脚本靠这一行判断「daemon 已就绪，可以起 QEMU」。
            printf("LISTENING %s:%d\n", host_.c_str(), port_);
            fflush(stdout);
            return true;
        }

        // 主动 connect：QEMU 可能比 daemon 晚起，重试到 open_timeout_ms。
        const int64_t deadline = now_ms() + opt_.open_timeout_ms;
        for (;;) {
            int fd = make_socket(err);
            if (fd < 0)
                return false;
            sockaddr_in addr {};
            addr.sin_family = AF_INET;
            addr.sin_port   = htons(static_cast<uint16_t>(port_));
            if (::inet_pton(AF_INET, host_.c_str(), &addr.sin_addr) != 1) {
                *err = "bad host: " + host_;
                ::close(fd);
                return false;
            }
            if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0) {
                if (!set_nonblock(fd, err)) {
                    ::close(fd);
                    return false;
                }
                conn_fd_ = fd;
                printf("CONNECTED %s:%d\n", host_.c_str(), port_);
                fflush(stdout);
                return true;
            }
            const int saved = errno;
            ::close(fd);
            if (now_ms() >= deadline) {
                *err = "connect(" + host_ + ":" + std::to_string(port_) + "): " +
                       strerror(saved);
                return false;
            }
            usleep(100 * 1000);
        }
    }

    int fd() const override { return conn_fd_ >= 0 ? conn_fd_ : listen_fd_; }

    int recv_frame(uint8_t* buf, size_t cap) override
    {
        if (conn_fd_ < 0) {
            if (listen_fd_ < 0)
                return -1;
            sockaddr_in peer {};
            socklen_t plen = sizeof peer;
            const int c = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&peer), &plen);
            if (c < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                    return 0;
                return -1;
            }
            std::string err;
            if (!set_nonblock(c, &err)) {
                ::close(c);
                return -1;
            }
            conn_fd_ = c;
            peer_eof_ = false;
            rx_.clear();
            printf("CONNECTED (accepted) %s:%d\n", host_.c_str(), port_);
            fflush(stdout);
            return 0;
        }

        // 尽量把可用字节读进 rx_；流式协议，一次 read 不保证一整帧。
        for (;;) {
            uint8_t tmp[65536];
            const ssize_t n = ::recv(conn_fd_, tmp, sizeof tmp, 0);
            if (n > 0) {
                rx_.insert(rx_.end(), tmp, tmp + n);
                continue;
            }
            if (n == 0) {
                // 对端关闭。**不要立刻清 rx_**：bye 等最后一帧可能刚好和
                // EOF 在同一次读里到达，先把它交出去，再按关闭处理。
                peer_eof_ = true;
                break;
            }
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            return -1;
        }

        // 先把 rx_ 里已有的完整帧交给上层（哪怕对端已经 EOF）。
        if (rx_.size() >= 4) {
            const uint32_t n =
                (static_cast<uint32_t>(rx_[0]) << 24) |
                (static_cast<uint32_t>(rx_[1]) << 16) |
                (static_cast<uint32_t>(rx_[2]) << 8) |
                static_cast<uint32_t>(rx_[3]);
            if (n == 0 || n > 65536) {
                // 流已失步：没有重新同步手段，只能报错让上层重开链路。
                rx_.clear();
                return -1;
            }
            if (rx_.size() >= 4 + n) {
                const size_t copy = (n <= cap) ? static_cast<size_t>(n) : cap;
                if (copy > 0)
                    memcpy(buf, rx_.data() + 4, copy);
                rx_.erase(rx_.begin(), rx_.begin() + static_cast<long>(4 + n));
                return static_cast<int>(n);
            }
        }

        // rx_ 里已没有完整帧，此时 EOF 才算真正的关闭。
        if (peer_eof_) {
            ::close(conn_fd_);
            conn_fd_ = -1;
            rx_.clear();
            peer_eof_ = false;
            if (listen_) {
                printf("PEER CLOSED, back to LISTEN\n");
                fflush(stdout);
                return 0;
            }
            return -1;
        }
        return 0;
    }

    bool send_frame(const uint8_t* buf, size_t len, std::string* err) override
    {
        if (conn_fd_ < 0) {
            *err = "qemu link not connected";
            return false;
        }
        uint8_t hdr[4] = {
            static_cast<uint8_t>((len >> 24) & 0xff),
            static_cast<uint8_t>((len >> 16) & 0xff),
            static_cast<uint8_t>((len >> 8) & 0xff),
            static_cast<uint8_t>(len & 0xff),
        };
        if (!send_all(hdr, 4, err))
            return false;
        return send_all(buf, len, err);
    }

    bool local_mac(uint8_t out[6]) override
    {
        if (opt_.src_mac == nullptr)
            return false;
        memcpy(out, opt_.src_mac, 6);
        return true;
    }

    // QEMU socket 是流，没有链路 MTU；返回协议硬上限，让 --check 输出有意义。
    int mtu() const override { return 9014; }

    bool carrier() const override { return conn_fd_ >= 0; }

    std::string describe() const override
    {
        return (listen_ ? "qemu-listen:" : "qemu:") + host_ + ":" +
               std::to_string(port_);
    }

private:
    static int64_t now_ms()
    {
        timespec ts {};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
    }

    int make_socket(std::string* err)
    {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            *err = std::string("socket(AF_INET): ") + strerror(errno);
            return -1;
        }
        int one = 1;
        (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        return fd;
    }

    static bool set_nonblock(int fd, std::string* err)
    {
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            *err = std::string("fcntl(O_NONBLOCK): ") + strerror(errno);
            return false;
        }
        return true;
    }

    bool send_all(const uint8_t* p, size_t n, std::string* err)
    {
        size_t done = 0;
        while (done < n) {
            const ssize_t w = ::send(conn_fd_, p + done, n - done, MSG_NOSIGNAL);
            if (w > 0) {
                done += static_cast<size_t>(w);
                continue;
            }
            if (w < 0 && errno == EINTR)
                continue;
            *err = std::string("send: ") + strerror(errno);
            return false;
        }
        return true;
    }

    void close_all()
    {
        if (conn_fd_ >= 0) {
            ::close(conn_fd_);
            conn_fd_ = -1;
        }
        if (listen_fd_ >= 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
    }

    std::string host_;
    int port_ = 0;
    bool listen_ = false;
    link_options opt_ {};
    int listen_fd_ = -1;
    int conn_fd_ = -1;
    bool peer_eof_ = false;   // 对端半关，但 rx_ 可能还有帧没交出去
    std::vector<uint8_t> rx_;
};

}  // namespace spdblink
