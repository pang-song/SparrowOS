/**
 * spdb_tester.cpp — SpDB 数据链路 tester / SUT（单线程，AF_PACKET）
 *
 * 为什么重写（设计方 2026-12-02）
 * --------------------------------
 * 旧实现是 Python 监听 + C 发送器两个进程（`real_mechain_test/tools/`），
 * 中间靠 subprocess 传参，收与发分在两处、时序不可控。本程序按
 * **单线程**重写：一个线程、一个 socket、一个事件循环 —— `recv` 只认
 * 实验开始帧（`rx_req`），认出就用 `sendmmsg` 批量回灌，灌完回到 `recv`。
 * 没有锁、没有线程间交接、没有丢唤醒的可能。
 *
 * 分层（设计方口径「可以用稍微包装一点的层」）
 * --------------------------------------------
 *   `packet_socket.hpp` —— 只包系统调用（socket/bind/ioctl/poll/recv/sendmmsg），
 *                         不认协议；
 *   `spdb_frame.hpp`    —— 只认协议字节，不碰系统调用；
 *   本文件              —— 状态机与参数，两个头文件都不认识的东西都在这里。
 *
 * 机器事实不进本文件
 * ------------------
 * 网卡名来自 `--iface`（必填、无默认值），MAC/MTU 运行时 ioctl 读。
 * 仓库里不出现任何具体网卡名或 MAC。
 *
 * 用法：
 *   tester  spdb-tester --iface IFACE [--timeout SEC] [--window-timeout SEC]
 *                       [--linger] [--windows N]
 *   sut     spdb-tester --role sut --iface IFACE [--len N] [--limit N]
 *                       [--timeout SEC] [--dst-mac MAC]
 *
 * 退出码：0 正常；2 参数/打开失败；1 运行中出错。
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <string>
#include <vector>

#include "packet_socket.hpp"
#include "spdb_frame.hpp"

namespace {

// ── 全局停止标志（SIGINT/SIGTERM）───────────────────────────────
// 单线程，所以一个 sig_atomic_t 就够；发帧循环每批检查一次。
volatile sig_atomic_t g_stop = 0;

void on_signal(int)
{
    g_stop = 1;
}

double now_s()
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) +
           static_cast<double>(ts.tv_nsec) / 1e9;
}

// ── 带墙钟时间戳的输出 ──────────────────────────────────────────
//
// 为什么每行都要打：实机 D1 前三轮 tester 与 SUT 的日志对不上 —— SUT 侧
// kshell 行首 `[ts]` 是内核单调微秒（起点本次开机），本程序这边是 Linux
// `CLOCK_MONOTONIC`，两个钟不同源、不可比，于是「tester 何时启动 / rx_req
// 何时到达」无法与 SUT 的窗口对表。第 3 轮就是因此没看出 tester 晚起，
// 把 1514 窗的 0/1000 误读成复现。
//
// 用 `CLOCK_REALTIME`（墙钟）而不是 MONOTONIC：要跨机对表就必须与另一台
// 机器的墙钟同量纲 —— SUT 的 `date` 命令给的 `epoch=` 正是 POSIX 秒。
// 格式取 `epoch.mmm`：整数部分与 SUT `epoch=` 直接做差，小数部分区分
// 同秒内的先后（本机事件间隔是秒级，毫秒足够）。
//
// 不加在 usage()/参数报错上：那些发生在实验开始之前，没有时序可对。
void ts_printf(const char* fmt, ...)
{
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    printf("[%lld.%03ld] ", static_cast<long long>(ts.tv_sec),
           ts.tv_nsec / 1000000L);
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}

/// 错误行同样带时间戳：stderr 无缓冲、stdout 块缓冲，两者交错时
/// 各自的时间戳仍能让每一行独立对表。
void ts_eprintf(const char* fmt, ...)
{
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    fprintf(stderr, "[%lld.%03ld] ", static_cast<long long>(ts.tv_sec),
            ts.tv_nsec / 1000000L);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

// ── 参数 ────────────────────────────────────────────────────────

struct options {
    const char* role          = "tester";   // tester | sut
    const char* iface         = nullptr;    // 必填，无默认
    double      timeout       = 0.0;        // 0 = 常驻
    double      window_timeout = 15.0;      // 单窗口发送预算（秒）
    bool        linger        = false;      // D2：发满后重复 seq 撑到窗口末
    uint32_t    windows       = 0;          // 0 = 不限（自测用）
    // sut 专用
    uint32_t    limit         = 1000;
    uint32_t    len           = 1514;
    uint8_t     dst_mac[6]    = {};
    bool        dst_mac_set   = false;
};

void usage(FILE* out)
{
    fprintf(out,
        "用法:\n"
        "  spdb-tester --iface IFACE [选项]                     # tester（默认角色）\n"
        "  spdb-tester --role sut --iface IFACE [选项]           # SUT（veth 自测用）\n"
        "\n"
        "通用:\n"
        "  --iface IFACE           绑定的网卡（必填，不给默认值）\n"
        "  --role tester|sut       角色（默认 tester）\n"
        "  --timeout SEC           总时长，0=常驻直到 Ctrl-C（默认 0）\n"
        "\n"
        "tester:\n"
        "  --window-timeout SEC    单个窗口的发送预算（默认 15）\n"
        "  --linger                D2：发满 limit 后重复 seq 撑到窗口末\n"
        "                          （D2 消费者无超时出口，停手会让作业永久 pending）\n"
        "  --windows N             处理 N 个窗口后退出，0=不限（默认 0）\n"
        "\n"
        "sut:\n"
        "  --len N                 数据帧长 L2（默认 1514）\n"
        "  --limit N               期望帧数（默认 1000）\n"
        "  --dst-mac MAC           rx_req 目的地址（默认协议常量 02:00:00:00:00:01）\n"
        "\n"
        "需要 CAP_NET_RAW（sudo，或 setcap cap_net_raw+ep）。\n");
}

bool parse_args(int argc, char** argv, options* o)
{
    auto need = [&](int i, const char* what) -> const char* {
        if (i + 1 >= argc) {
            fprintf(stderr, "[spdb] missing value for %s\n", what);
            return nullptr;
        }
        return argv[i + 1];
    };

    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            usage(stdout);
            exit(0);
        }
        if (strcmp(a, "--role") == 0) {
            const char* v = need(i, "--role");
            if (!v) return false;
            if (strcmp(v, "tester") != 0 && strcmp(v, "sut") != 0) {
                fprintf(stderr, "[spdb] bad --role '%s'\n", v);
                return false;
            }
            o->role = v;
            ++i;
        } else if (strcmp(a, "--iface") == 0) {
            const char* v = need(i, "--iface");
            if (!v) return false;
            o->iface = v;
            ++i;
        } else if (strcmp(a, "--timeout") == 0) {
            const char* v = need(i, "--timeout");
            if (!v) return false;
            o->timeout = strtod(v, nullptr);
            ++i;
        } else if (strcmp(a, "--window-timeout") == 0) {
            const char* v = need(i, "--window-timeout");
            if (!v) return false;
            o->window_timeout = strtod(v, nullptr);
            ++i;
        } else if (strcmp(a, "--linger") == 0) {
            o->linger = true;
        } else if (strcmp(a, "--windows") == 0) {
            const char* v = need(i, "--windows");
            if (!v) return false;
            o->windows = static_cast<uint32_t>(strtoul(v, nullptr, 0));
            ++i;
        } else if (strcmp(a, "--len") == 0) {
            const char* v = need(i, "--len");
            if (!v) return false;
            o->len = static_cast<uint32_t>(strtoul(v, nullptr, 0));
            ++i;
        } else if (strcmp(a, "--limit") == 0) {
            const char* v = need(i, "--limit");
            if (!v) return false;
            o->limit = static_cast<uint32_t>(strtoul(v, nullptr, 0));
            ++i;
        } else if (strcmp(a, "--dst-mac") == 0) {
            const char* v = need(i, "--dst-mac");
            if (!v) return false;
            if (!spdb::parse_mac(v, o->dst_mac)) {
                fprintf(stderr, "[spdb] bad --dst-mac '%s'\n", v);
                return false;
            }
            o->dst_mac_set = true;
            ++i;
        } else {
            fprintf(stderr, "[spdb] unknown option '%s'\n", a);
            return false;
        }
    }

    if (o->iface == nullptr) {
        fprintf(stderr, "[spdb] --iface is required (no default: "
                        "机器事实不写死在程序里)\n");
        return false;
    }
    if (o->linger && o->window_timeout <= 0.0) {
        fprintf(stderr, "[spdb] --linger 需要 --window-timeout > 0\n");
        return false;
    }
    if (strcmp(o->role, "sut") == 0) {
        if (o->len < spdb::kFrameMin) {
            fprintf(stderr, "[spdb] --len must be >= %zu\n", spdb::kFrameMin);
            return false;
        }
        if (o->limit == 0 || o->limit > spdb::kLimitMax) {
            fprintf(stderr, "[spdb] --limit must be 1..%u\n", spdb::kLimitMax);
            return false;
        }
        if (!o->dst_mac_set)
            memcpy(o->dst_mac, spdb::kTestDstMac, 6);
    }
    return true;
}

// ── 发送窗口 ────────────────────────────────────────────────────

struct window_result {
    uint64_t    unique    = 0;   // 真正发出去的不同 seq 数
    uint64_t    total     = 0;   // 含 linger 的总帧数
    uint64_t    lingered  = 0;
    double      elapsed_s = 0;
    const char* stop      = "count";
    bool        aborted   = false;   // 收到停止信号
};

/**
 * 一个窗口：背靠背回灌 `seq = 0..limit-1`，可选 linger。
 *
 * 批大小按帧长定：大帧每批少（别把发缓冲撑爆）、小帧每批多（摊薄陷入开销）。
 * 这是 `d1_stress_tx.c` 验证过的取值，不改。
 */
window_result send_window(spdb::packet_socket& sock, const spdb::rx_req& req,
                          const uint8_t src_mac[6], const options& o)
{
    window_result wr;
    const size_t len   = req.length;
    const size_t batch = (len > 4096) ? 64u : 1024u;

    std::vector<uint8_t> frames(batch * len);
    std::vector<iovec>   iov(batch);
    std::vector<mmsghdr> msgs(batch);

    sockaddr_ll sll{};
    sll.sll_family   = AF_PACKET;
    sll.sll_protocol = htons(ETH_P_ALL);
    sll.sll_ifindex  = sock.ifindex();

    for (size_t i = 0; i < batch; ++i) {
        iov[i].iov_base = frames.data() + i * len;
        iov[i].iov_len  = len;
        msgs[i] = mmsghdr{};
        msgs[i].msg_hdr.msg_iov     = &iov[i];
        msgs[i].msg_hdr.msg_iovlen  = 1;
        msgs[i].msg_hdr.msg_name    = &sll;
        msgs[i].msg_hdr.msg_namelen = sizeof sll;
    }

    const double t0       = now_s();
    const double deadline = (o.window_timeout > 0)
                                ? t0 + o.window_timeout : 1e300;
    // 进度行的节拍：**每秒一行**。这里必须是变量并且每次打完 `+= 1.0`——
    // 首版写成 `const double next_progress = t0 + 1.0` 且从不前进，于是第一秒
    // 之后**每个 batch 都打一行**（64B 档 batch=1024、609 kpps ⇒ 595 行/秒，
    // 一个 15 s 窗口 8300+ 行 + 每行一次 fflush），把串口/终端日志淹掉的同时
    // 也给发送路径平白加了一次 clock_gettime + write。
    double next_progress = t0 + 1.0;

    // ① 唯一 seq 阶段
    while (wr.unique < req.limit) {
        if (g_stop) { wr.stop = "signal"; wr.aborted = true; break; }
        if (now_s() >= deadline) { wr.stop = "window-timeout"; break; }

        size_t n = batch;
        if (static_cast<uint64_t>(n) > req.limit - wr.unique)
            n = static_cast<size_t>(req.limit - wr.unique);

        const uint32_t base = static_cast<uint32_t>(wr.unique);
        for (size_t i = 0; i < n; ++i)
            spdb::build_data_frame(frames.data() + i * len, len,
                                   req.guest_mac, src_mac, req.session,
                                   base + static_cast<uint32_t>(i));

        if (!sock.send_batch(msgs.data(), static_cast<unsigned int>(n)))
            return wr;                       // sock.error() 已带原因

        wr.unique += n;
        wr.total  += n;

        const double now = now_s();
        if (now >= next_progress) {
            ts_printf("[spdb] progress sent=%llu/%u pps=%.0f\n",
                   static_cast<unsigned long long>(wr.unique),
                   req.limit,
                   wr.unique / (now - t0));
            fflush(stdout);
            // 按节拍前进而不是 `now + 1.0`：即使某一秒被打断也不累积漂移。
            while (next_progress <= now)
                next_progress += 1.0;
        }
    }

    // ② linger 阶段：重复 seq 撑到窗口末。
    //
    // 为什么必须有：D2 消费者阻塞在槽环上、只有 ISR 能叫醒它。tester 一旦
    // 停手而 received 又没到 limit，作业就永远 pending。重复帧让 ISR 持续
    // 唤醒，消费者才能在软 deadline 到点时退出（重复 seq 只计 duplicate，
    // 不影响位图）。
    if (o.linger && !wr.aborted) {
        uint64_t linger_sent = 0;
        while (now_s() < deadline) {
            if (g_stop) { wr.stop = "signal"; wr.aborted = true; break; }
            for (size_t i = 0; i < batch; ++i) {
                const uint32_t seq =
                    static_cast<uint32_t>((linger_sent + i) % req.limit);
                spdb::build_data_frame(frames.data() + i * len, len,
                                       req.guest_mac, src_mac, req.session, seq);
            }
            if (!sock.send_batch(msgs.data(),
                                 static_cast<unsigned int>(batch)))
                return wr;
            linger_sent += batch;
            wr.total    += batch;
        }
        wr.lingered = linger_sent;
        if (!wr.aborted)
            wr.stop = "linger-timeout";
    }

    wr.elapsed_s = now_s() - t0;
    return wr;
}

// ── tester：单线程事件循环 ──────────────────────────────────────

int run_tester(const options& o)
{
    spdb::packet_socket sock;
    if (!sock.open(o.iface, /*promisc=*/true, /*ignore_outgoing=*/true)) {
        ts_eprintf( "[spdb] open: %s\n", sock.error());
        return 2;
    }

    uint8_t mac[6] = {};
    if (!sock.local_mac(mac)) {
        ts_eprintf( "[spdb] SIOCGIFHWADDR(%s) failed\n", o.iface);
        return 2;
    }
    const int mtu = sock.mtu();
    // 以太帧长上限 = MTU + 14 B 头（MTU 是 L3 载荷口径）。
    const size_t max_l2 = (mtu > 0) ? static_cast<size_t>(mtu) + spdb::kEthHdr
                                    : 65535u;

    char mac_str[24];
    spdb::format_mac(mac, mac_str, sizeof mac_str);
    ts_printf("[spdb] tester: iface=%s mac=%s mtu=%d max_l2=%zu "
           "timeout=%.1f window_timeout=%.1f linger=%d\n",
           o.iface, mac_str, mtu, max_l2, o.timeout, o.window_timeout,
           o.linger ? 1 : 0);
    fflush(stdout);

    std::vector<uint8_t> buf(65536);
    const double t_start   = now_s();
    const double deadline  = (o.timeout > 0) ? t_start + o.timeout : 1e300;

    uint64_t windows = 0;
    uint64_t ignored = 0;
    uint64_t frames  = 0;

    // 单线程：recv → 只认 rx_req → sendmmsg → 回到 recv。
    // 认不出的帧（背景流量、自己发的、别的协议）一律计数丢弃。
    while (!g_stop) {
        if (now_s() >= deadline) {
            ts_printf("[spdb] tester: total timeout (%.1fs)\n", o.timeout);
            break;
        }
        const int r = sock.wait(500);
        if (r < 0) {
            ts_eprintf( "[spdb] poll: %s\n", strerror(errno));
            return 1;
        }
        if (r == 0)
            continue;

        const ssize_t n = sock.recv(buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            ts_eprintf( "[spdb] recv: %s\n", strerror(errno));
            return 1;
        }

        spdb::rx_req req{};
        if (!spdb::parse_rx_req(buf.data(), static_cast<size_t>(n), &req)) {
            ++ignored;
            continue;
        }

        // 认出实验开始帧了 —— 这里才是「实验」的边界。
        if (req.limit == 0 || req.limit > spdb::kLimitMax) {
            ts_eprintf( "[spdb] skip rx_req: bad limit=%u\n", req.limit);
            ++ignored;
            continue;
        }
        if (req.length < spdb::kFrameMin ||
            static_cast<size_t>(req.length) > max_l2) {
            ts_eprintf(
                    "[spdb] skip rx_req: len=%u outside [%zu, %zu] "
                    "(mtu=%d)\n",
                    req.length, spdb::kFrameMin, max_l2, mtu);
            ++ignored;
            continue;
        }

        char guest[24];
        spdb::format_mac(req.guest_mac, guest, sizeof guest);
        ts_printf("[spdb] rx_req #%llu: guest=%s len=%u limit=%u session=0x%08x\n",
               static_cast<unsigned long long>(windows + 1), guest, req.length,
               req.limit, req.session);
        fflush(stdout);

        const window_result wr = send_window(sock, req, mac, o);
        if (!wr.aborted && wr.unique == 0 && wr.total == 0) {
            // send_window 内部失败（sendmmsg 报错）
            ts_eprintf( "[spdb] send failed: %s\n", sock.error());
            return 1;
        }

        ++windows;
        frames += wr.total;
        ts_printf("[spdb] window %llu: SENT=%llu UNIQUE=%llu LINGER=%llu "
               "ELAPSED_MS=%.0f PPS=%.0f STOP=%s\n",
               static_cast<unsigned long long>(windows),
               static_cast<unsigned long long>(wr.total),
               static_cast<unsigned long long>(wr.unique),
               static_cast<unsigned long long>(wr.lingered),
               wr.elapsed_s * 1000.0,
               wr.elapsed_s > 0 ? static_cast<double>(wr.total) / wr.elapsed_s
                                : 0.0,
               wr.stop);
        fflush(stdout);

        if (o.windows != 0 && windows >= o.windows)
            break;
    }

    ts_printf("[spdb] tester: exit windows=%llu frames=%llu ignored=%llu\n",
           static_cast<unsigned long long>(windows),
           static_cast<unsigned long long>(frames),
           static_cast<unsigned long long>(ignored));
    fflush(stdout);
    return 0;
}

// ── sut：veth 自测里的「假 SparrowOS」──────────────────────────

int run_sut(const options& o)
{
    spdb::packet_socket sock;
    // SUT 收的是发给自己真实 MAC 的数据帧，不需要 promisc；
    // ignore_outgoing 用来不把自己发的 rx_req 收回来。
    if (!sock.open(o.iface, /*promisc=*/false, /*ignore_outgoing=*/true)) {
        ts_eprintf( "[spdb] open: %s\n", sock.error());
        return 2;
    }

    uint8_t mac[6] = {};
    if (!sock.local_mac(mac)) {
        ts_eprintf( "[spdb] SIOCGIFHWADDR(%s) failed\n", o.iface);
        return 2;
    }
    const int mtu = sock.mtu();
    const size_t max_l2 = (mtu > 0) ? static_cast<size_t>(mtu) + spdb::kEthHdr
                                    : 65535u;
    if (static_cast<size_t>(o.len) > max_l2) {
        ts_eprintf( "[spdb] --len=%u > max_l2=%zu (mtu=%d)\n",
                o.len, max_l2, mtu);
        return 2;
    }

    // 会话号取单调时钟低 32 位：跨轮不重复，也不依赖墙上时钟。
    const uint32_t session =
        static_cast<uint32_t>(static_cast<uint64_t>(now_s() * 1e9) & 0xFFFFFFFFu);

    uint8_t req_frame[spdb::kFrameMin];
    const size_t req_len = spdb::build_rx_req(req_frame, o.dst_mac, mac,
                                              static_cast<uint16_t>(o.len),
                                              o.limit, session);

    sockaddr_ll sll{};
    sll.sll_family   = AF_PACKET;
    sll.sll_protocol = htons(ETH_P_ALL);
    sll.sll_ifindex  = sock.ifindex();
    if (::sendto(sock.fd(), req_frame, req_len, 0,
                 reinterpret_cast<sockaddr*>(&sll), sizeof sll) < 0) {
        ts_eprintf( "[spdb] sendto(rx_req): %s\n", strerror(errno));
        return 1;
    }

    char mac_s[24], dst_s[24];
    spdb::format_mac(mac, mac_s, sizeof mac_s);
    spdb::format_mac(o.dst_mac, dst_s, sizeof dst_s);
    ts_printf("[spdb] sut: iface=%s mac=%s rx_req -> %s len=%u limit=%u "
           "session=0x%08x\n",
           o.iface, mac_s, dst_s, o.len, o.limit, session);
    fflush(stdout);

    std::vector<uint8_t> bitmap((o.limit + 7u) / 8u, 0);
    std::vector<uint8_t> buf(65536);

    uint64_t received = 0, duplicate = 0, oor = 0, bad_len = 0, ignored = 0;
    int      empty = 0;
    bool     armed = false, disconnect = false;

    const double t_start  = now_s();
    const double deadline = (o.timeout > 0) ? t_start + o.timeout : 1e300;

    while (received < o.limit && !g_stop && now_s() < deadline) {
        const int r = sock.wait(100);
        if (r < 0) {
            ts_eprintf( "[spdb] poll: %s\n", strerror(errno));
            return 1;
        }
        if (r == 0) {
            // 首帧之后连续 5 次空轮询（500 ms）= 断联。
            if (armed && ++empty >= 5) {
                disconnect = true;
                break;
            }
            continue;
        }

        const ssize_t n = sock.recv(buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            ts_eprintf( "[spdb] recv: %s\n", strerror(errno));
            return 1;
        }

        spdb::data_frame df{};
        if (!spdb::parse_data(buf.data(), static_cast<size_t>(n), session, &df)) {
            ++ignored;
            continue;
        }
        if (df.length != o.len) {
            ++bad_len;
            continue;
        }
        if (df.seq >= o.limit) {
            ++oor;
            continue;
        }
        const uint32_t byte = df.seq >> 3;
        const uint8_t  mask = static_cast<uint8_t>(1u << (df.seq & 7u));
        if ((bitmap[byte] & mask) != 0) {
            ++duplicate;
        } else {
            bitmap[byte] |= mask;
            ++received;
        }
        armed = true;
        empty = 0;
    }

    const double elapsed = now_s() - t_start;
    const uint64_t missing = o.limit - received;
    ts_printf("[spdb] sut: done expected=%u received=%llu missing=%llu "
           "duplicate=%llu out_of_range=%llu bad_len=%llu disconnect=%d "
           "ignored=%llu elapsed_ms=%.0f\n",
           o.limit, static_cast<unsigned long long>(received),
           static_cast<unsigned long long>(missing),
           static_cast<unsigned long long>(duplicate),
           static_cast<unsigned long long>(oor),
           static_cast<unsigned long long>(bad_len),
           disconnect ? 1 : 0, static_cast<unsigned long long>(ignored),
           elapsed * 1000.0);
    fflush(stdout);

    const bool pass = (received == o.limit) && duplicate == 0 &&
                      bad_len == 0 && !disconnect && !g_stop;
    ts_printf("[spdb] sut: %s\n", pass ? "PASS" : "FAIL");
    fflush(stdout);
    return pass ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv)
{
    options o;
    if (!parse_args(argc, argv, &o)) {
        usage(stderr);
        return 2;
    }

    struct sigaction sa{};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    // 子进程（自测脚本）关掉后别让写操作变成 SIGPIPE。
    signal(SIGPIPE, SIG_IGN);

    if (strcmp(o.role, "sut") == 0)
        return run_sut(o);
    return run_tester(o);
}
