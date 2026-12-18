/**
 * spdbd.cpp — SpDB 常驻链路守护进程
 *
 * 职责（tester 草案 §3.1）：独占链路、维护 SUT 会话、串行执行命令、
 * 把 SUT 的日志帧流式转成 IPC 消息、统计帧/记录缺口、仲裁 confirm。
 *
 * 为什么单线程 poll()（草案 §1.2）：协议本身严格串行（一条命令 =
 * cmd → run_begin → log* → run_end），没有阻塞点需要线程去救；与已验证的
 * `dev_tools/spdb-tester` 同构。daemon **不做日志落盘**（落盘归客户端 --save）。
 *
 * 会话 FSM：LISTEN → (hello) → READY → (run) → RUN_SUBMIT →
 *           (run_begin) → RUN_ACTIVE → (run_end) → READY
 *
 * 关键不变量：
 *   · run_begin 之前超时可以重发 cmd；**收到 run_begin 之后绝不重发**
 *     （SUT 草案 §2.8 的接受契约）。
 *   · hello 随时到达 = SUT 复位：当前轮以 sut_reboot 结束，不把旧轮日志
 *     记成新轮。
 *   · busy 原样转发给客户端，daemon 不自动重发（设计方 2026-12-02 拍板）。
 *   · daemon 永远不发 goodbye/bye 给 SUT；要停 SUT 就发 exit 命令。
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <deque>
#include <exception>
#include <memory>
#include <string>
#include <vector>

#include "ipc/jsonl.hpp"
#include "link/link.hpp"
#include "wire/render.hpp"
#include "wire/spdb_wire.hpp"

namespace {

volatile sig_atomic_t g_stop = 0;

void on_signal(int) { g_stop = 1; }

// 实机直连的目标 MTU（kSpdbMaxL2 = 9014 含 14 B 以太头）。
constexpr int kSpdbMinMtu = 9000;

// ── 时间 ────────────────────────────────────────────────────────
int64_t now_ms()
{
    timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

// ── 参数 ────────────────────────────────────────────────────────
struct options {
    std::string link_spec;
    std::string sock_path;
    std::string src_mac;
    bool  promisc = false;
    bool  check = false;
    bool  verbose = false;

    // socket 权限（实机关键）：daemon 常以 root/sudo 启动，默认 0600 会让
    // 普通用户的 spdb-run 连不上。`--sock-owner` 在 bind 之后 chown 成调用者
    // （sudo 场景给 `$SUDO_UID:$SUDO_GID`），失败必须报错退出、不静默。
    mode_t sock_mode = 0600;
    bool   sock_owner_set = false;
    uid_t  sock_uid = 0;
    bool   sock_gid_set = false;
    gid_t  sock_gid = 0;

    // 实机测试用：给了就要求 mtu >= N，否则启动失败。
    int   require_mtu = 0;

    int   queue_limit = 8;
    int   accept_timeout_ms = 2000;
    int   accept_retries = 3;
    int   run_timeout_ms = 0;
    int   confirm_timeout_ms = 60000;
    int   idle_warn_ms = 300000;
    int   open_timeout_ms = 10000;
};

void usage()
{
    printf(
"spdbd — SpDB 常驻链路守护进程\n"
"\n"
"用法:\n"
"  spdbd --link iface:<ifname>             [--sock PATH] [--src-mac MAC]\n"
"  spdbd --link qemu:<host>:<port>         [--sock PATH] --src-mac MAC\n"
"  spdbd --link qemu-listen:<host>:<port>  [--sock PATH] --src-mac MAC\n"
"  spdbd --link ... --check                # 只打印 link/mac/mtu 后退出\n"
"\n"
"链路后端必须显式给（不做 auto）：\n"
"  iface:         AF_PACKET，默认不开 promisc，默认挂 ether proto 0x88b5 的 BPF\n"
"  qemu:          QEMU -netdev socket，daemon 主动 connect\n"
"  qemu-listen:   daemon 先 bind+listen 并打印 LISTENING，等 QEMU connect\n"
"\n"
"选项:\n"
"  --src-mac MAC            qemu 后端必填；iface 后端默认 ioctl 读（给了则覆盖）\n"
"  --sock PATH              IPC 路径；默认 $SPDB_SOCKET → $XDG_RUNTIME_DIR/spdbd.sock\n"
"                           → /run/spdbd.sock\n"
"  --sock-mode MODE         socket 权限，八进制（默认 0600）\n"
"  --sock-owner UID[:GID]   bind 后 chown socket（sudo 启动时给调用者 UID）；\n"
"                           失败则报错退出，不静默\n"
"  --require-mtu N          要求链路 mtu >= N，否则启动失败退出（实机测试用）\n"
"  --queue N                执行队列深度（默认 8），满则 error=queue_full\n"
"  --accept-timeout-ms N    等 run_begin 的超时（默认 2000）\n"
"  --accept-retries N       等 run_begin 期间重发 cmd 的次数（默认 3）\n"
"  --run-timeout-ms N       等 run_end 的超时（0=关，默认 0）\n"
"  --confirm-timeout-ms N   等执行者答复 confirm 的超时（默认 60000）\n"
"  --idle-warn-ms N         空闲计数（只用于 spdb-status，不断链）\n"
"  --promisc                iface 后端加入混杂成员（调试用，默认关）\n"
"  --verbose                打印每一帧方向与 subtype\n"
"  --check                  打印链路信息后退出\n"
"  -h, --help\n"
"\n"
"退出码: 0 正常收摊 / 2 参数错误 / 3 链路或 socket 错误\n");
}

bool parse_int(const char* s, int* out)
{
    char* end = nullptr;
    const long v = std::strtol(s, &end, 10);
    if (end == nullptr || *end != '\0')
        return false;
    *out = static_cast<int>(v);
    return true;
}

// 八进制 mode（`--sock-mode 0640` / `--sock-mode 0660`）。
bool parse_mode(const char* s, mode_t* out, std::string* err)
{
    char* end = nullptr;
    errno = 0;
    const unsigned long v = std::strtoul(s, &end, 8);
    if (end == nullptr || *end != '\0' || errno != 0 || v > 07777ul) {
        *err = std::string("bad octal mode '") + s + "'";
        return false;
    }
    *out = static_cast<mode_t>(v);
    return true;
}

// 数字 UID[:GID]。只认数字：sudo 场景拿到的就是 `$SUDO_UID`/`$SUDO_GID`，
// 额外查 passwd 会引入「同名不同 UID」的歧义。
bool parse_owner(const char* s, options* opt, std::string* err)
{
    const std::string spec(s);
    const size_t colon = spec.find(':');
    const std::string uid_s = (colon == std::string::npos) ? spec : spec.substr(0, colon);
    const std::string gid_s = (colon == std::string::npos) ? std::string() : spec.substr(colon + 1);

    char* end = nullptr;
    errno = 0;
    const unsigned long uid = std::strtoul(uid_s.c_str(), &end, 10);
    if (uid_s.empty() || end == nullptr || *end != '\0' || errno != 0 || uid > 0xFFFFFFFFul) {
        *err = "--sock-owner UID must be numeric, got '" + uid_s + "'";
        return false;
    }
    opt->sock_uid = static_cast<uid_t>(uid);
    opt->sock_owner_set = true;

    if (colon != std::string::npos) {
        errno = 0;
        const unsigned long gid = std::strtoul(gid_s.c_str(), &end, 10);
        if (gid_s.empty() || end == nullptr || *end != '\0' || errno != 0 ||
            gid > 0xFFFFFFFFul) {
            *err = "--sock-owner GID must be numeric, got '" + gid_s + "'";
            return false;
        }
        opt->sock_gid = static_cast<gid_t>(gid);
        opt->sock_gid_set = true;
    }
    return true;
}

std::string default_sock_path()
{
    const char* env = std::getenv("SPDB_SOCKET");
    if (env != nullptr && *env != '\0')
        return std::string(env);
    const char* xdg = std::getenv("XDG_RUNTIME_DIR");
    if (xdg != nullptr && *xdg != '\0')
        return std::string(xdg) + "/spdbd.sock";
    return "/run/spdbd.sock";
}

// ── IPC 客户端 ──────────────────────────────────────────────────
struct client {
    int fd = -1;
    std::string inbuf;
    std::string outbuf;
    bool hello_done = false;
    bool truncated = false;
    bool dead = false;          // fd 已关，等本轮 poll 结束后从表里摘掉
    bool eof = false;           // 对端半关：先把手上的回包发完再关
    uint64_t dropped_bytes = 0;
};

enum class state_t { LISTEN, READY, RUN_SUBMIT, RUN_ACTIVE };

struct pending_run {
    uint64_t    id = 0;
    std::string argv;
    bool        confirm_yes = false;
    bool        follow = false;
    int         timeout_ms = 0;
    int         owner_fd = -1;
};

struct run_t {
    bool        active = false;
    bool        submitted = false;
    bool        begin_seen = false;
    uint64_t    id = 0;
    int         owner_fd = -1;
    std::string argv;
    bool        confirm_yes = false;
    int         timeout_ms = 0;

    uint32_t    run_seq = 0;
    uint64_t    begin_mono_us = 0;
    uint64_t    begin_epoch_ms = 0;

    uint32_t    last_frame_seq = 0;
    uint32_t    frames_got = 0;
    uint32_t    records_got = 0;

    int64_t     accept_deadline = 0;
    int         accept_retries_left = 0;
    int64_t     run_deadline = 0;

    // 缺口区间（闭区间），只用于报告，不用于重传。
    std::vector<std::pair<uint32_t, uint32_t>> gaps;
};

struct counters_t {
    uint64_t rx_frames = 0;
    uint64_t tx_frames = 0;
    uint64_t bad_frames = 0;
    uint64_t wrong_subtype = 0;
    uint64_t busy = 0;
    uint64_t gaps = 0;
    uint64_t truncated = 0;
};

class spdbd_t {
public:
    spdbd_t(options opt, std::unique_ptr<spdblink::link> link)
        : opt_(std::move(opt)), link_(std::move(link))
    {
        start_ms_ = now_ms();
        last_rx_ms_ = start_ms_;
    }

    ~spdbd_t() { close_clients(); }

    int run();

private:
    // ── 初始化 ──────────────────────────────────────────────────
    bool init_link(std::string* err);
    bool init_socket(std::string* err);
    void print_banner() const;

    // ── 主循环辅助 ──────────────────────────────────────────────
    void accept_clients();
    void read_client(client& c);
    void handle_line(client& c, const std::string& line);
    void close_client(int fd);
    void close_clients();
    void flush_client(client& c);
    void push(client& c, const std::string& line);
    void broadcast(const std::string& line, int except_fd = -1);
    void push_record(client& c, const std::string& line);

    // ── 链路帧 ──────────────────────────────────────────────────
    void poll_link();
    void handle_frame(const uint8_t* buf, int len);
    void on_hello(const spdb_frame_view_t& v);
    void on_run_begin(const spdb_frame_view_t& v);
    void on_log(const spdb_frame_view_t& v);
    void on_run_end(const spdb_frame_view_t& v);
    void on_confirm_req(const spdb_frame_view_t& v);
    void on_busy(const spdb_frame_view_t& v);
    void on_bye(const spdb_frame_view_t& v);

    // ── 会话 / 轮次 ─────────────────────────────────────────────
    void send_to_sut(const spdbwire::bytes& frame);
    void send_cmd();
    void start_run(const pending_run& p);
    void finish_run_ok(const spdbwire::run_end_t& re);
    void fail_run(const char* code, const std::string& msg);
    void reset_run();
    void maybe_start_next();
    void on_timers(int64_t now);
    void resolve_confirm(bool yes);
    void send_session(client& c);
    void send_session_all();
    void send_status(client& c);
    std::string status_json() const;
    std::string missing_frames_str(const spdbwire::run_end_t& re) const;

    options opt_;
    std::unique_ptr<spdblink::link> link_;
    int listen_fd_ = -1;
    int64_t start_ms_ = 0;
    int64_t last_rx_ms_ = 0;

    std::vector<std::unique_ptr<client>> clients_;

    state_t state_ = state_t::LISTEN;
    uint8_t my_mac_[6] = {};
    bool    have_mac_ = false;
    uint8_t sut_mac_[6] = {};
    bool    have_sut_ = false;
    uint64_t session_epoch_ = 0;

    std::deque<pending_run> queue_;
    run_t run_;
    counters_t counters_;

    bool    confirm_pending_ = false;
    int     confirm_owner_fd_ = -1;
    uint64_t confirm_id_ = 0;
    int64_t confirm_deadline_ = 0;
};

// ── 初始化 ──────────────────────────────────────────────────────
bool spdbd_t::init_link(std::string* err)
{
    spdblink::link_options lo;
    uint8_t mac[6] = {};
    bool have_src = false;
    if (!opt_.src_mac.empty()) {
        if (!spdbwire::parse_mac(opt_.src_mac.c_str(), mac)) {
            *err = "bad --src-mac '" + opt_.src_mac + "'";
            return false;
        }
        have_src = true;
    }
    lo.src_mac = have_src ? mac : nullptr;
    lo.promisc = opt_.promisc;
    lo.filter_ethertype = kSpdbEtherType;
    lo.open_timeout_ms = opt_.open_timeout_ms;

    link_ = spdblink::make_link(opt_.link_spec, lo, err);
    if (!link_)
        return false;

    // qemu-listen 的 `open()` 会在这里打印 LISTENING —— E2E 靠它同步。
    if (!link_->open(err))
        return false;

    // iface 后端优先 ioctl 读 MAC；失败才退回 --src-mac。
    if (!link_->local_mac(my_mac_)) {
        if (have_src) {
            memcpy(my_mac_, mac, 6);
            have_mac_ = true;
        } else {
            *err = "cannot read local MAC; give --src-mac";
            return false;
        }
    } else {
        have_mac_ = true;
    }
    return true;
}

bool spdbd_t::init_socket(std::string* err)
{
    const std::string path = opt_.sock_path;
    sockaddr_un addr {};
    if (path.size() >= sizeof addr.sun_path) {
        *err = "socket path too long: " + path;
        return false;
    }

    // 已有实例在监听时不许抢占：先试连一次。
    {
        const int probe = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (probe >= 0) {
            sockaddr_un pa {};
            pa.sun_family = AF_UNIX;
            strncpy(pa.sun_path, path.c_str(), sizeof pa.sun_path - 1);
            if (::connect(probe, reinterpret_cast<sockaddr*>(&pa), sizeof pa) == 0) {
                ::close(probe);
                *err = "another spdbd is already listening on " + path;
                return false;
            }
            ::close(probe);
        }
        (void)::unlink(path.c_str());
    }

    listen_fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
        *err = std::string("socket(AF_UNIX): ") + strerror(errno);
        return false;
    }
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path.c_str(), sizeof addr.sun_path - 1);

    const mode_t old = ::umask(0077);
    const int rc = ::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
    ::umask(old);
    if (rc != 0) {
        *err = "bind(" + path + "): " + strerror(errno);
        return false;
    }

    // 先按 --sock-mode 定权限（umask 只保证创建时不是 0777）。
    if (::chmod(path.c_str(), opt_.sock_mode) != 0) {
        *err = "chmod(" + path + ", 0" + std::to_string(static_cast<unsigned>(opt_.sock_mode)) +
               "): " + strerror(errno);
        (void)::unlink(path.c_str());
        return false;
    }

    // bind 后 chown：sudo 启动的 daemon 若不做这一步，普通用户连不上。
    // 失败**必须报错退出**——静默降级会让人以为权限已经交接好了。
    if (opt_.sock_owner_set) {
        const gid_t gid = opt_.sock_gid_set ? opt_.sock_gid
                                            : static_cast<gid_t>(-1);   // -1 = 不改组
        if (::chown(path.c_str(), opt_.sock_uid, gid) != 0) {
            *err = "chown(" + path + ", " + std::to_string(static_cast<unsigned long long>(opt_.sock_uid)) +
                   (opt_.sock_gid_set
                        ? ":" + std::to_string(static_cast<unsigned long long>(opt_.sock_gid))
                        : std::string()) +
                   "): " + strerror(errno) +
                   " (changing socket owner needs root)";
            (void)::unlink(path.c_str());
            return false;
        }
    }

    if (::listen(listen_fd_, 16) != 0) {
        *err = std::string("listen: ") + strerror(errno);
        return false;
    }
    const int flags = ::fcntl(listen_fd_, F_GETFL, 0);
    if (flags >= 0)
        (void)::fcntl(listen_fd_, F_SETFL, flags | O_NONBLOCK);
    return true;
}

void spdbd_t::print_banner() const
{
    char mac[18] = "-";
    if (have_mac_)
        spdbwire::mac_str(my_mac_).copy(mac, 17);
    const int mtu = link_->mtu();
    // 实机启动第一屏就是这一行（草案 §2.5）：iface / MAC / MTU / carrier。
    printf("[spdbd] link=%s mac=%s mtu=%d carrier=%s\n",
           link_->describe().c_str(), mac, mtu,
           link_->carrier() ? "up" : "down");
    printf("[spdbd] sock=%s mode=0%o queue=%d\n",
           opt_.sock_path.c_str(), static_cast<unsigned>(opt_.sock_mode),
           opt_.queue_limit);
    // 9000 是实机直连的目标 MTU（kSpdbMaxL2=9014 含 14 B 以太头）。
    // 不够不阻止启动（小命令照样能跑），但 >1514 B 的 log 帧会被驱动丢掉，
    // daemon 只会看到 run_end 的帧/记录缺口（§6.3 的缺口解释）。
    if (mtu > 0 && mtu < kSpdbMinMtu)
        printf("[spdbd] warn: mtu %d < %d，>1514 B 的 log 帧会在本机被丢；"
               "sudo ip link set dev <if> mtu 9000\n",
               mtu, kSpdbMinMtu);
    fflush(stdout);
}

// ── 客户端 I/O ──────────────────────────────────────────────────
void spdbd_t::accept_clients()
{
    for (;;) {
        const int fd = ::accept(listen_fd_, nullptr, nullptr);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0)
            (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);

        auto c = std::make_unique<client>();
        c->fd = fd;
        clients_.push_back(std::move(c));
    }
}

void spdbd_t::push(client& c, const std::string& line)
{
    c.outbuf += line;
    c.outbuf.push_back('\n');
}

void spdbd_t::push_record(client& c, const std::string& line)
{
    if (c.fd < 0)
        return;
    // 有界出队缓冲（4 MiB）：满了就明确截断，不阻塞链路、也不悄悄丢。
    if (c.truncated) {
        c.dropped_bytes += line.size() + 1;
        return;
    }
    if (c.outbuf.size() + line.size() + 1 > (4u << 20)) {
        c.truncated = true;
        c.dropped_bytes += line.size() + 1;
        counters_.truncated++;
        return;
    }
    push(c, line);
}

void spdbd_t::flush_client(client& c)
{
    size_t off = 0;
    while (off < c.outbuf.size()) {
        const ssize_t n = ::send(c.fd, c.outbuf.data() + off,
                                 c.outbuf.size() - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            break;
        close_client(c.fd);
        return;
    }
    c.outbuf.erase(0, off);
}

void spdbd_t::broadcast(const std::string& line, int except_fd)
{
    for (auto& c : clients_) {
        if (c->fd < 0 || c->fd == except_fd)
            continue;
        push(*c, line);
    }
}

// 注意：这里**不**从 vector 里摘除对象——handle_line/read_client 还拿着
// `client&`。只关 fd + 标 dead，poll 循环末尾统一清理，避免悬垂引用。
void spdbd_t::close_client(int fd)
{
    if (fd < 0)
        return;
    for (auto& c : clients_) {
        if (c->fd != fd)
            continue;
        ::close(fd);
        c->fd = -1;
        c->dead = true;
        break;
    }
    // 执行者断开：本轮后续 confirm 一律回 no，run 继续读到 run_end。
    if (run_.active && run_.owner_fd == fd)
        run_.owner_fd = -1;
    if (confirm_pending_ && confirm_owner_fd_ == fd)
        resolve_confirm(false);
}

void spdbd_t::close_clients()
{
    for (auto& c : clients_) {
        if (c->fd >= 0)
            ::close(c->fd);
    }
    clients_.clear();
}

void spdbd_t::read_client(client& c)
{
    char buf[4096];
    bool eof = false;
    for (;;) {
        const ssize_t n = ::recv(c.fd, buf, sizeof buf, 0);
        if (n > 0) {
            c.inbuf.append(buf, static_cast<size_t>(n));
            continue;
        }
        if (n == 0) {
            eof = true;   // 先处理已收完的整行，再关连接
            break;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            break;
        close_client(c.fd);
        return;
    }

    size_t pos = 0;
    while (pos < c.inbuf.size()) {
        const size_t nl = c.inbuf.find('\n', pos);
        if (nl == std::string::npos)
            break;
        std::string line = c.inbuf.substr(pos, nl - pos);
        pos = nl + 1;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (!line.empty())
            handle_line(c, line);
        if (c.fd < 0)   // handle_line 可能关掉连接
            return;
    }
    c.inbuf.erase(0, pos);

    // 对端已经 EOF（例如 `printf ... | socat - UNIX-CONNECT:...`）：不要
    // 立刻关，先把刚排队的回包写完；主循环在 outbuf 空了之后负责收尾。
    if (eof)
        c.eof = true;
}

// ── IPC 消息处理 ────────────────────────────────────────────────
void spdbd_t::handle_line(client& c, const std::string& line)
{
    jsonl::reader r;
    if (!r.parse(line)) {
        push(c, jsonl::obj({{"t", jsonl::quote("error")},
                            {"code", jsonl::quote("usage")},
                            {"msg", jsonl::quote("bad json line")}}));
        return;
    }
    const std::string t = r.str("t");

    if (t == "hello") {
        if (r.i64("proto", 0) != 1) {
            push(c, jsonl::obj({{"t", jsonl::quote("error")},
                                {"code", jsonl::quote("ipc_version")}}));
            close_client(c.fd);
            return;
        }
        c.hello_done = true;
        push(c, jsonl::obj({{"t", jsonl::quote("hello_ok")},
                            {"proto", jsonl::number(1)},
                            {"daemon", jsonl::quote("0.1.0")},
                            {"pid", jsonl::number(static_cast<long long>(::getpid()))}}));
        send_session(c);
        return;
    }

    if (!c.hello_done) {
        push(c, jsonl::obj({{"t", jsonl::quote("error")},
                            {"code", jsonl::quote("ipc_version")},
                            {"msg", jsonl::quote("hello first")}}));
        close_client(c.fd);
        return;
    }

    if (t == "status") {
        send_status(c);
        return;
    }

    if (t == "run") {
        pending_run p;
        p.id = static_cast<uint64_t>(r.i64("id", 0));
        p.argv = r.str("argv");
        p.confirm_yes = r.str("confirm", "ask") == "yes";
        p.follow = r.boolean("follow", false);
        p.timeout_ms = static_cast<int>(r.i64("timeout_ms", 0));
        p.owner_fd = c.fd;

        if (p.argv.empty()) {
            push(c, jsonl::obj({{"t", jsonl::quote("error")},
                                {"id", jsonl::number(static_cast<long long>(p.id))},
                                {"code", jsonl::quote("usage")},
                                {"msg", jsonl::quote("empty command")}}));
            return;
        }
        const bool busy = run_.active || !queue_.empty();
        if (busy && static_cast<int>(queue_.size()) >= opt_.queue_limit) {
            push(c, jsonl::obj({{"t", jsonl::quote("error")},
                                {"id", jsonl::number(static_cast<long long>(p.id))},
                                {"code", jsonl::quote("queue_full")}}));
            return;
        }
        queue_.push_back(std::move(p));
        maybe_start_next();
        return;
    }

    if (t == "confirm_reply") {
        const uint64_t id = static_cast<uint64_t>(r.i64("id", 0));
        if (confirm_pending_ && c.fd == confirm_owner_fd_ && id == confirm_id_)
            resolve_confirm(r.boolean("yes", false));
        else
            push(c, jsonl::obj({{"t", jsonl::quote("error")},
                                {"id", jsonl::number(static_cast<long long>(id))},
                                {"code", jsonl::quote("usage")},
                                {"msg", jsonl::quote("not the confirm owner")}}));
        return;
    }

    if (t == "subscribe")
        return;   // 观察者默认收全部输出（设计方 2026-12-02）

    if (t == "cancel")
        return;   // SUT 无取消帧：本地放弃，继续读到 run_end

    push(c, jsonl::obj({{"t", jsonl::quote("error")},
                        {"code", jsonl::quote("usage")},
                        {"msg", jsonl::quote("unknown message type")}}));
}

// ── 链路 → daemon ──────────────────────────────────────────────
void spdbd_t::poll_link()
{
    uint8_t buf[kSpdbMaxL2 + 64];
    for (;;) {
        const int n = link_->recv_frame(buf, sizeof buf);
        if (n < 0) {
            fprintf(stderr, "[spdbd] link closed\n");
            g_stop = 1;
            return;
        }
        if (n == 0)
            return;
        handle_frame(buf, n);
    }
}

void spdbd_t::handle_frame(const uint8_t* buf, int len)
{
    spdb_frame_view_t v {};
    if (!spdb_parse(buf, static_cast<uint32_t>(len), &v)) {
        counters_.bad_frames++;
        // 区分「公共头版本不一致」与普通坏帧：magic 对但 version 不对时
        // 显式报一行（草案 §4.3 要求 tester 对版本不一致直接报错，不降级解析）。
        const size_t common = kSpdbEthHeaderBytes;
        if (len >= static_cast<int>(common + sizeof(spdb_frame_common_head_t)) &&
            spdb_rd_le16(buf + common + 0) == kSpdbMagic) {
            const uint16_t ver = spdb_rd_le16(buf + common + 2);
            if (ver != kSpdbVersion) {
                fprintf(stderr, "[spdbd] bad_hello: version=%u want=%u\n",
                        static_cast<unsigned>(ver),
                        static_cast<unsigned>(kSpdbVersion));
                fflush(stderr);
            }
        }
        return;
    }
    counters_.rx_frames++;
    last_rx_ms_ = now_ms();

    if (opt_.verbose) {
        uint8_t src[6];
        spdbwire::eth_src(v, src);
        fprintf(stderr, "[spdbd] rx subtype=%u len=%u src=%s\n",
                static_cast<unsigned>(v.subtype), static_cast<unsigned>(len),
                spdbwire::mac_str(src).c_str());
    }

    switch (v.subtype) {
    case 8:  on_hello(v); break;
    case 11: on_run_begin(v); break;
    case 2:  on_log(v); break;
    case 3:  on_run_end(v); break;
    case 4:  on_confirm_req(v); break;
    case 10: on_busy(v); break;
    case 7:  on_bye(v); break;
    default: counters_.wrong_subtype++; break;
    }
}

void spdbd_t::send_to_sut(const spdbwire::bytes& frame)
{
    std::string err;
    if (!link_->send_frame(frame.data(), frame.size(), &err)) {
        fprintf(stderr, "[spdbd] tx failed: %s\n", err.c_str());
        return;
    }
    counters_.tx_frames++;
}

void spdbd_t::on_hello(const spdb_frame_view_t& v)
{
    spdbwire::hello_t h {};
    if (!spdbwire::parse_hello(v, &h)) {
        counters_.bad_frames++;
        return;
    }
    uint8_t src[6];
    spdbwire::eth_src(v, src);

    // SUT 复位：当前轮以 sut_reboot 结束。这里**不用 fail_run()**——它会
    // 立刻 pump 队列，把下一条 cmd 发到旧 MAC 上；要先把新 session 建好再
    // 由末尾的 maybe_start_next() 统一发。
    if (run_.active) {
        broadcast(jsonl::obj(
            {{"t", jsonl::quote("error")},
             {"id", jsonl::number(static_cast<long long>(run_.id))},
             {"code", jsonl::quote("sut_reboot")},
             {"msg", jsonl::quote("SUT sent hello during a run")}}));
        reset_run();
    }

    memcpy(sut_mac_, src, 6);
    have_sut_ = true;
    session_epoch_++;
    state_ = state_t::READY;

    // 回显 nonce 的同 subtype hello；dst = SUT 的 MAC（学到的）。
    send_to_sut(spdbwire::build_hello(sut_mac_, my_mac_, h.nonce));

    fprintf(stdout, "[spdbd] hello nonce=0x%08x src=%s epoch=%llu\n",
            h.nonce, spdbwire::mac_str(sut_mac_).c_str(),
            static_cast<unsigned long long>(session_epoch_));
    fflush(stdout);
    send_session_all();
    maybe_start_next();
}

void spdbd_t::send_cmd()
{
    if (!run_.active || !have_sut_)
        return;
    send_to_sut(spdbwire::build_cmd(sut_mac_, my_mac_, run_.argv));
    run_.accept_deadline = now_ms() + opt_.accept_timeout_ms;
}

void spdbd_t::start_run(const pending_run& p)
{
    run_ = run_t {};
    run_.active = true;
    run_.submitted = true;
    run_.id = p.id;
    run_.owner_fd = p.owner_fd;
    run_.argv = p.argv;
    run_.confirm_yes = p.confirm_yes;
    run_.timeout_ms = p.timeout_ms;
    run_.accept_retries_left = opt_.accept_retries;
    state_ = state_t::RUN_SUBMIT;

    send_cmd();

    const std::string msg = jsonl::obj(
        {{"t", jsonl::quote("run_accepted")},
         {"id", jsonl::number(static_cast<long long>(p.id))}});
    broadcast(msg);

    if (opt_.verbose)
        fprintf(stderr, "[spdbd] run id=%llu cmd='%s'\n",
                static_cast<unsigned long long>(p.id), p.argv.c_str());
}

void spdbd_t::on_run_begin(const spdb_frame_view_t& v)
{
    spdbwire::run_begin_t rb {};
    if (!spdbwire::parse_run_begin(v, &rb)) {
        counters_.bad_frames++;
        return;
    }
    if (!run_.active || run_.begin_seen) {
        counters_.wrong_subtype++;
        return;
    }

    run_.begin_seen = true;
    run_.run_seq = rb.seq;
    run_.begin_mono_us = rb.mono_us;
    run_.begin_epoch_ms = rb.epoch_ms;
    run_.last_frame_seq = 0;
    run_.frames_got = 0;
    run_.records_got = 0;
    run_.gaps.clear();
    state_ = state_t::RUN_ACTIVE;
    if (run_.timeout_ms > 0)
        run_.run_deadline = now_ms() + run_.timeout_ms;

    if (run_.argv != rb.echo && opt_.verbose)
        fprintf(stderr, "[spdbd] warn: cmd echo mismatch (sent '%s' got '%s')\n",
                run_.argv.c_str(), rb.echo.c_str());

    broadcast(jsonl::obj(
        {{"t", jsonl::quote("run_begin")},
         {"id", jsonl::number(static_cast<long long>(run_.id))},
         {"run_seq", jsonl::number(run_.run_seq)},
         {"sut_mono_us", jsonl::unumber(rb.mono_us)},
         {"sut_epoch_ms", jsonl::unumber(rb.epoch_ms)},
         {"cmd_echo", jsonl::quote(rb.echo)}}));
}

void spdbd_t::on_log(const spdb_frame_view_t& v)
{
    if (!run_.active || !run_.begin_seen) {
        counters_.wrong_subtype++;
        return;
    }

    uint32_t frame_seq = 0;
    std::vector<spdbwire::out_record> recs;
    if (!spdbwire::parse_log(v, &frame_seq, &recs)) {
        counters_.bad_frames++;
        return;
    }

    // 帧序缺口：记区间，不重传（SUT 草案 §5.9）。
    const uint32_t expected = run_.last_frame_seq + 1;
    if (frame_seq > expected) {
        run_.gaps.emplace_back(expected, frame_seq - 1);
        counters_.gaps++;
    } else if (frame_seq < expected) {
        counters_.wrong_subtype++;   // 重复 / 乱序
        return;
    }
    run_.last_frame_seq = frame_seq;
    run_.frames_got++;
    run_.records_got += static_cast<uint32_t>(recs.size());

    for (const auto& rec : recs) {
        uint64_t wall = 0;
        if (rec.ts_us != 0 && run_.begin_epoch_ms != 0) {
            const uint64_t base = run_.begin_epoch_ms * 1000ull;
            wall = (rec.ts_us >= run_.begin_mono_us)
                       ? base + (rec.ts_us - run_.begin_mono_us)
                       : base;
        }
        const std::string line = jsonl::obj(
            {{"t", jsonl::quote("record")},
             {"id", jsonl::number(static_cast<long long>(run_.id))},
             {"run_seq", jsonl::number(run_.run_seq)},
             {"seq", jsonl::number(rec.seq)},
             {"level", jsonl::number(rec.level)},
             {"ts_us", jsonl::unumber(rec.ts_us)},
             {"wall_us", jsonl::unumber(wall)},
             {"frame_seq", jsonl::number(frame_seq)},
             {"body", jsonl::quote(rec.body)}});
        for (auto& c : clients_)
            push_record(*c, line);
    }
}

std::string spdbd_t::missing_frames_str(const spdbwire::run_end_t& re) const
{
    std::vector<std::pair<uint32_t, uint32_t>> gaps = run_.gaps;
    if (run_.frames_got < re.frames) {
        const uint32_t from = run_.last_frame_seq + 1;
        if (from <= re.frames)
            gaps.emplace_back(from, re.frames);
    }
    std::string out;
    for (const auto& g : gaps) {
        if (!out.empty())
            out.push_back(',');
        if (g.first == g.second)
            out += std::to_string(g.first);
        else
            out += std::to_string(g.first) + "-" + std::to_string(g.second);
    }
    return out;
}

void spdbd_t::finish_run_ok(const spdbwire::run_end_t& re)
{
    const bool gap = (run_.frames_got != re.frames) ||
                     (run_.records_got != re.records);
    if (gap) {
        counters_.gaps++;
        broadcast(jsonl::obj(
            {{"t", jsonl::quote("gap")},
             {"id", jsonl::number(static_cast<long long>(run_.id))},
             {"run_seq", jsonl::number(run_.run_seq)},
             {"missing_frames", jsonl::quote(missing_frames_str(re))},
             {"frames_expect", jsonl::number(re.frames)},
             {"frames_got", jsonl::number(run_.frames_got)},
             {"records_expect", jsonl::number(re.records)},
             {"records_got", jsonl::number(run_.records_got)}}));
    }

    broadcast(jsonl::obj(
        {{"t", jsonl::quote("run_end")},
         {"id", jsonl::number(static_cast<long long>(run_.id))},
         {"run_seq", jsonl::number(run_.run_seq)},
         {"status", jsonl::number(re.status)},
         {"records", jsonl::number(re.records)},
         {"frames", jsonl::number(re.frames)},
         {"elapsed_ms", jsonl::number(re.elapsed_ms)},
         {"mono_us", jsonl::unumber(re.mono_us)},
         {"epoch_ms", jsonl::unumber(re.epoch_ms)},
         {"records_got", jsonl::number(run_.records_got)},
         {"frames_got", jsonl::number(run_.frames_got)}}));

    // 本轮被截断的客户端：本轮结束后发明确的 truncated，客户端据此退出 6。
    for (auto& c : clients_) {
        if (!c->truncated)
            continue;
        push(*c, jsonl::obj(
            {{"t", jsonl::quote("truncated")},
             {"id", jsonl::number(static_cast<long long>(run_.id))},
             {"dropped_bytes", jsonl::unumber(c->dropped_bytes)}}));
        c->truncated = false;
        c->dropped_bytes = 0;
    }

    state_ = state_t::READY;
    reset_run();
    maybe_start_next();
}

void spdbd_t::fail_run(const char* code, const std::string& msg)
{
    if (!run_.active)
        return;
    const uint64_t id = run_.id;
    broadcast(jsonl::obj(
        {{"t", jsonl::quote("error")},
         {"id", jsonl::number(static_cast<long long>(id))},
         {"code", jsonl::quote(code)},
         {"msg", jsonl::quote(msg)}}));
    state_ = state_t::READY;
    reset_run();
    maybe_start_next();
}

void spdbd_t::reset_run()
{
    run_ = run_t {};
    confirm_pending_ = false;
    confirm_owner_fd_ = -1;
}

void spdbd_t::maybe_start_next()
{
    if (run_.active || queue_.empty() || state_ != state_t::READY)
        return;
    pending_run p = std::move(queue_.front());
    queue_.pop_front();
    start_run(p);
}

void spdbd_t::resolve_confirm(bool yes)
{
    if (!confirm_pending_)
        return;
    confirm_pending_ = false;
    confirm_owner_fd_ = -1;

    // SUT 在等 confirm_rsp 时是阻塞的，所以只要本轮还在，就必须回一帧
    // （哪怕执行者已断开 —— 那时回 no）。
    if (have_sut_ && run_.active)
        send_to_sut(spdbwire::build_confirm_rsp(sut_mac_, my_mac_, yes));

    if (opt_.verbose)
        fprintf(stderr, "[spdbd] confirm id=%llu -> %s\n",
                static_cast<unsigned long long>(confirm_id_), yes ? "yes" : "no");
}

void spdbd_t::on_run_end(const spdb_frame_view_t& v)
{
    spdbwire::run_end_t re {};
    if (!spdbwire::parse_run_end(v, &re)) {
        counters_.bad_frames++;
        return;
    }
    if (!run_.active || !run_.begin_seen) {
        counters_.wrong_subtype++;
        return;
    }
    if (re.seq != run_.run_seq)
        counters_.wrong_subtype++;

    finish_run_ok(re);
}

void spdbd_t::on_confirm_req(const spdb_frame_view_t& v)
{
    spdbwire::confirm_req_t cr {};
    if (!spdbwire::parse_confirm_req(v, &cr)) {
        counters_.bad_frames++;
        return;
    }
    if (!run_.active) {
        // 会话里出现孤儿 confirm_req（本轮 run_end 之后才到）：SUT 侧此时
        // 可能正阻塞在确认上，**必须回一帧**把它放出来；不能静默丢弃，
        // 否则对方会卡到自己的确认超时（2026-12-03 实机踩到）。
        counters_.wrong_subtype++;
        if (have_sut_)
            send_to_sut(spdbwire::build_confirm_rsp(sut_mac_, my_mac_, false));
        if (opt_.verbose)
            fprintf(stderr, "[spdbd] orphan confirm_req -> no\n");
        return;
    }

    // --confirm=yes 是明确的人工预先授权：直接批准，不打扰 CLI。
    if (run_.confirm_yes) {
        if (have_sut_)
            send_to_sut(spdbwire::build_confirm_rsp(sut_mac_, my_mac_, true));
        return;
    }

    if (run_.owner_fd < 0) {
        // 客户端已断开：按拒绝处理（避免 SUT 永久阻塞）。
        if (have_sut_)
            send_to_sut(spdbwire::build_confirm_rsp(sut_mac_, my_mac_, false));
        return;
    }

    confirm_pending_ = true;
    confirm_owner_fd_ = run_.owner_fd;
    confirm_id_ = run_.id;
    confirm_deadline_ = now_ms() + opt_.confirm_timeout_ms;

    for (auto& c : clients_) {
        if (c->fd != run_.owner_fd)
            continue;
        push(*c, jsonl::obj(
            {{"t", jsonl::quote("confirm")},
             {"id", jsonl::number(static_cast<long long>(run_.id))},
             {"name", jsonl::quote(cr.name)}}));
        break;
    }
}

void spdbd_t::on_busy(const spdb_frame_view_t& v)
{
    spdbwire::busy_t b {};
    if (!spdbwire::parse_busy(v, &b)) {
        counters_.bad_frames++;
        return;
    }
    counters_.busy++;

    const uint64_t id = run_.active ? run_.id : 0;
    broadcast(jsonl::obj(
        {{"t", jsonl::quote("busy")},
         {"id", jsonl::number(static_cast<long long>(id))},
         {"dropped", jsonl::number(b.dropped)},
         {"last_status", jsonl::number(b.last_status)}}));

    // busy 只可能因 cmd 触发；还没收到 run_begin 说明这条命令没执行，
    // 可以安全地把控制权交回客户端（由它决定重发，daemon 不自作主张）。
    if (run_.active && !run_.begin_seen) {
        confirm_pending_ = false;
        state_ = state_t::READY;
        reset_run();
        maybe_start_next();
    }
}

void spdbd_t::on_bye(const spdb_frame_view_t& v)
{
    spdbwire::bye_t b {};
    if (!spdbwire::parse_bye(v, &b)) {
        counters_.bad_frames++;
        return;
    }
    // bye = SUT **正常收摊**（exit / reset / shutdown / offline），不是本轮
    // 错误。`kshell_v2` 的 exit 是主循环内建（break 在 execute 之前），SUT
    // 根本不会 emit_one_run → 不会有 run_end；此时也不能给客户端发
    // `error=sut_bye`，否则正常 exit 会被当成异常（草案 §6 要求退出 0）。
    //
    // 归属：bye 带当前轮 id（有 active run 时），CLI 用它把「这一轮以会话
    // 结束收尾」和普通的空闲 bye 区分开。之后不 pump 队列：SUT 已经走了。
    const bool had_run = run_.active;
    const uint64_t run_id = had_run ? run_.id : 0;
    if (had_run)
        reset_run();

    fprintf(stderr, "[spdbd] bye reason=%u last_status=%u%s\n",
            static_cast<unsigned>(b.reason),
            static_cast<unsigned>(b.last_status),
            had_run ? " (during run; normal shutdown, no run_end)" : "");
    fflush(stderr);

    state_ = state_t::LISTEN;
    broadcast(jsonl::obj(
        {{"t", jsonl::quote("bye")},
         {"id", jsonl::number(static_cast<long long>(run_id))},
         {"reason", jsonl::number(b.reason)},
         {"last_status", jsonl::number(b.last_status)}}));
    send_session_all();
}

// ── 定时器 ──────────────────────────────────────────────────────
void spdbd_t::on_timers(int64_t now)
{
    if (run_.active && !run_.begin_seen && run_.accept_deadline != 0 &&
        now >= run_.accept_deadline) {
        if (run_.accept_retries_left > 0) {
            run_.accept_retries_left--;
            send_cmd();
            if (opt_.verbose)
                fprintf(stderr, "[spdbd] resend cmd (retries left %d)\n",
                        run_.accept_retries_left);
        } else {
            fail_run("no_accept", "no run_begin after cmd retries");
        }
    }

    if (run_.active && run_.begin_seen && run_.run_deadline != 0 &&
        now >= run_.run_deadline) {
        fail_run("run_timeout", "no run_end before timeout");
    }

    if (confirm_pending_ && now >= confirm_deadline_)
        resolve_confirm(false);
}

// ── 会话 / 状态 ─────────────────────────────────────────────────
void spdbd_t::send_session(client& c)
{
    const char* st = (state_ == state_t::LISTEN) ? "listen" : "ready";
    std::string mac = "-";
    if (have_sut_)
        mac = spdbwire::mac_str(sut_mac_);
    push(c, jsonl::obj(
        {{"t", jsonl::quote("session")},
         {"state", jsonl::quote(st)},
         {"sut_mac", jsonl::quote(mac)},
         {"session_epoch", jsonl::number(static_cast<long long>(session_epoch_))},
         {"link", jsonl::quote(link_->describe())}}));
}

void spdbd_t::send_session_all()
{
    for (auto& c : clients_) {
        if (c->fd < 0)
            continue;
        send_session(*c);
    }
}

std::string spdbd_t::status_json() const
{
    const char* st = (state_ == state_t::LISTEN) ? "listen" : "ready";
    std::string mac = "-";
    if (have_sut_)
        mac = spdbwire::mac_str(sut_mac_);
    std::string running = "-";
    if (run_.active) {
        running = std::to_string(run_.id);
        if (run_.begin_seen)
            running += ":" + std::to_string(run_.run_seq);
    }
    return jsonl::obj(
        {{"t", jsonl::quote("status")},
         {"link", jsonl::quote(link_->describe())},
         {"mac", jsonl::quote(have_mac_ ? spdbwire::mac_str(my_mac_) : "-")},
         {"mtu", jsonl::number(link_->mtu())},
         {"carrier", jsonl::quote(link_->carrier() ? "up" : "down")},
         {"state", jsonl::quote(st)},
         {"sut_mac", jsonl::quote(mac)},
         {"session_epoch", jsonl::number(static_cast<long long>(session_epoch_))},
         {"idle_for_ms", jsonl::number(now_ms() - last_rx_ms_)},
         {"rx", jsonl::unumber(counters_.rx_frames)},
         {"tx", jsonl::unumber(counters_.tx_frames)},
         {"bad", jsonl::unumber(counters_.bad_frames)},
         {"wrong", jsonl::unumber(counters_.wrong_subtype)},
         {"busy", jsonl::unumber(counters_.busy)},
         {"gaps", jsonl::unumber(counters_.gaps)},
         {"truncated", jsonl::unumber(counters_.truncated)},
         {"queue_depth", jsonl::number(static_cast<long long>(queue_.size()))},
         {"running", jsonl::quote(running)},
         {"sock", jsonl::quote(opt_.sock_path)}});
}

void spdbd_t::send_status(client& c)
{
    push(c, status_json());
}

// ── 主循环 ──────────────────────────────────────────────────────
int spdbd_t::run()
{
    std::string err;
    if (!init_link(&err)) {
        fprintf(stderr, "[spdbd] link: %s\n", err.c_str());
        return 3;
    }
    if (!have_mac_) {
        fprintf(stderr, "[spdbd] cannot determine local MAC\n");
        return 3;
    }

    // 打印启动横幅（link=/mac=/mtu=/carrier=）是实机第一屏；--check 与
    // --require-mtu 都在这一行之后判定，方便人对着日志核对。
    print_banner();

    if (opt_.require_mtu > 0) {
        const int mtu = link_->mtu();
        if (mtu <= 0) {
            fprintf(stderr, "[spdbd] --require-mtu %d but mtu unknown\n",
                    opt_.require_mtu);
            return 3;
        }
        if (mtu < opt_.require_mtu) {
            fprintf(stderr, "[spdbd] --require-mtu %d but mtu=%d "
                            "(sudo ip link set dev <if> mtu %d)\n",
                    opt_.require_mtu, mtu, opt_.require_mtu);
            return 3;
        }
    }

    if (opt_.check)
        return 0;

    if (!init_socket(&err)) {
        fprintf(stderr, "[spdbd] ipc: %s\n", err.c_str());
        return 3;
    }

    struct sigaction sa {};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    (void)::sigaction(SIGINT, &sa, nullptr);
    (void)::sigaction(SIGTERM, &sa, nullptr);
    (void)::signal(SIGPIPE, SIG_IGN);

    while (!g_stop) {
        std::vector<pollfd> pfds;
        pfds.push_back({listen_fd_, static_cast<short>(POLLIN), 0});
        for (auto& c : clients_)
            if (c->fd >= 0)
                pfds.push_back({c->fd, static_cast<short>(POLLIN | POLLHUP | POLLERR), 0});
        const int link_index = static_cast<int>(pfds.size());
        pfds.push_back({link_->fd(), static_cast<short>(POLLIN | POLLHUP | POLLERR), 0});
        if (pfds.back().fd < 0) {
            pfds.back().events = 0;
            pfds.back().fd = -1;
        }

        int timeout = 100;
        const int64_t now = now_ms();
        if (run_.active && !run_.begin_seen && run_.accept_deadline != 0)
            timeout = static_cast<int>(std::max<int64_t>(0, run_.accept_deadline - now));
        if (run_.active && run_.begin_seen && run_.run_deadline != 0) {
            const int64_t t = std::max<int64_t>(0, run_.run_deadline - now);
            timeout = std::min(timeout, static_cast<int>(t));
        }
        if (confirm_pending_)
            timeout = std::min(timeout, static_cast<int>(std::max<int64_t>(0, confirm_deadline_ - now)));
        timeout = std::min(timeout, 200);

        const int rc = ::poll(pfds.data(), pfds.size(), timeout);
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "[spdbd] poll: %s\n", strerror(errno));
            break;
        }

        if (pfds[0].revents & POLLIN)
            accept_clients();

        // 先把客户端消息读完（可能包含新的 run），再处理链路帧。
        std::vector<int> fds;
        for (auto& c : clients_)
            if (c->fd >= 0)
                fds.push_back(c->fd);
        for (size_t i = 0; i < fds.size(); ++i) {
            const short rev = pfds[1 + i].revents;
            if (rev & (POLLIN | POLLHUP | POLLERR)) {
                for (auto& c : clients_) {
                    if (c->fd == fds[i]) {
                        read_client(*c);
                        break;
                    }
                }
            }
        }

        const short lrev = pfds[static_cast<size_t>(link_index)].revents;
        if (lrev & (POLLIN | POLLHUP | POLLERR))
            poll_link();

        on_timers(now_ms());

        for (auto& c : clients_)
            if (c->fd >= 0)
                flush_client(*c);

        // 半关的客户端：回包发完才关。
        for (auto& c : clients_)
            if (c->fd >= 0 && c->eof && c->outbuf.empty())
                close_client(c->fd);

        // 统一摘除已断开的客户端（见 close_client 的注释）。
        clients_.erase(
            std::remove_if(clients_.begin(), clients_.end(),
                           [](const std::unique_ptr<client>& c) { return c->dead; }),
            clients_.end());
    }

    for (auto& c : clients_)
        if (c->fd >= 0)
            flush_client(*c);
    close_clients();
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        (void)::unlink(opt_.sock_path.c_str());
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv)
{
    options opt;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto need = [&](const char* what) -> const char* {
            if (i + 1 >= argc) {
                fprintf(stderr, "spdbd: %s needs a value\n", what);
                std::exit(2);
            }
            return argv[++i];
        };

        if (a == "-h" || a == "--help") {
            usage();
            return 0;
        } else if (a == "--link") {
            opt.link_spec = need("--link");
        } else if (a == "--sock") {
            opt.sock_path = need("--sock");
        } else if (a == "--src-mac") {
            opt.src_mac = need("--src-mac");
        } else if (a == "--sock-mode") {
            std::string perr;
            if (!parse_mode(need("--sock-mode"), &opt.sock_mode, &perr)) {
                fprintf(stderr, "spdbd: %s\n", perr.c_str());
                return 2;
            }
        } else if (a == "--sock-owner") {
            std::string perr;
            if (!parse_owner(need("--sock-owner"), &opt, &perr)) {
                fprintf(stderr, "spdbd: %s\n", perr.c_str());
                return 2;
            }
        } else if (a == "--require-mtu") {
            if (!parse_int(need("--require-mtu"), &opt.require_mtu) ||
                opt.require_mtu < 1) {
                fprintf(stderr, "spdbd: bad --require-mtu\n");
                return 2;
            }
        } else if (a == "--queue") {
            if (!parse_int(need("--queue"), &opt.queue_limit) || opt.queue_limit < 1)
                { fprintf(stderr, "spdbd: bad --queue\n"); return 2; }
        } else if (a == "--accept-timeout-ms") {
            if (!parse_int(need("--accept-timeout-ms"), &opt.accept_timeout_ms))
                { fprintf(stderr, "spdbd: bad --accept-timeout-ms\n"); return 2; }
        } else if (a == "--accept-retries") {
            if (!parse_int(need("--accept-retries"), &opt.accept_retries))
                { fprintf(stderr, "spdbd: bad --accept-retries\n"); return 2; }
        } else if (a == "--run-timeout-ms") {
            if (!parse_int(need("--run-timeout-ms"), &opt.run_timeout_ms))
                { fprintf(stderr, "spdbd: bad --run-timeout-ms\n"); return 2; }
        } else if (a == "--confirm-timeout-ms") {
            if (!parse_int(need("--confirm-timeout-ms"), &opt.confirm_timeout_ms))
                { fprintf(stderr, "spdbd: bad --confirm-timeout-ms\n"); return 2; }
        } else if (a == "--idle-warn-ms") {
            if (!parse_int(need("--idle-warn-ms"), &opt.idle_warn_ms))
                { fprintf(stderr, "spdbd: bad --idle-warn-ms\n"); return 2; }
        } else if (a == "--promisc") {
            opt.promisc = true;
        } else if (a == "--verbose") {
            opt.verbose = true;
        } else if (a == "--check") {
            opt.check = true;
        } else {
            fprintf(stderr, "spdbd: unknown argument %s (try --help)\n", a.c_str());
            return 2;
        }
    }

    if (opt.link_spec.empty()) {
        fprintf(stderr, "spdbd: --link is required (iface: | qemu: | qemu-listen:)\n");
        return 2;
    }
    if (opt.sock_path.empty())
        opt.sock_path = default_sock_path();

    try {
        spdbd_t d(std::move(opt), nullptr);
        return d.run();
    } catch (const std::exception& e) {
        fprintf(stderr, "spdbd: %s\n", e.what());
        return 3;
    }
}
