/**
 * spdb_tail.cpp — 只读观察者：跟随 daemon 的全部输出（tester 草案 §5.2）
 *
 * 默认**呈现全部输出**（设计方 2026-12-02）：所有轮次、所有级别。
 * `--run-seq` / `--min-level` 只是可选过滤，不是默认行为。
 *
 * 观察者语义：
 *   · 不占执行位：永不发 `run`，也就不参与执行队列；
 *   · 不参与 confirm：daemon 只把 `confirm` 发给该轮的执行者，观察者无权批准；
 *   · Ctrl-C 退出 0，不断链、不影响 daemon 和正在跑的轮次。
 *
 * stdout 与 `spdb-run` **完全同格式**（四列 Tab：`LEVEL SEQ WALL BODY`），
 * 这样 `spdb-tail | awk -F'\t' ...` 与 `spdb-run ... | awk` 可以共用一套下游。
 * 会话 / 轮次 / 缺口等诊断走 stderr，不污染记录流。
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cctype>
#include <cstdint>
#include <string>

#include "ipc/jsonl.hpp"
#include "wire/render.hpp"

namespace {

volatile sig_atomic_t g_stop = 0;

void on_signal(int) { g_stop = 1; }

void usage()
{
    printf(
"spdb-tail — 只读跟随 SpDB 会话输出（观察者，不占执行位）\n"
"\n"
"用法:\n"
"  spdb-tail [--sock PATH] [--run-seq N] [--min-level LEVEL]\n"
"            [--format plain|json] [--tz local|utc] [--color auto|always|never]\n"
"\n"
"默认呈现**全部轮次、全部级别**；下面的过滤是可选项：\n"
"\n"
"  --sock PATH           IPC 路径；默认 $SPDB_SOCKET → $XDG_RUNTIME_DIR/spdbd.sock\n"
"                        → /run/spdbd.sock\n"
"  --run-seq N           只看 SUT run_seq == N 的记录（默认全部轮次）\n"
"  --min-level LEVEL     只看 >= LEVEL 的记录；LEVEL = INFO|NOTICE|WARNING|ERROR|\n"
"                        FATAL|INVALID 或 0-5（默认全部级别）\n"
"  --format plain|json   plain = 四列 Tab（与 spdb-run 一致）；json = 原始 IPC 行\n"
"  --tz local|utc        墙钟显示时区（默认 local）\n"
"  --color auto|always|never  默认 never（管道必须无 ANSI）\n"
"  -h, --help\n"
"\n"
"观察者不发命令、不参与 confirm；Ctrl-C 退出 0，不影响 daemon 与正在跑的轮次。\n"
"退出码: 0 正常退出（含 Ctrl-C）/ 2 参数或 IPC / 3 连不上 daemon\n");
}

struct options {
    std::string sock;
    uint64_t run_seq = 0;      // 0 = 不过滤
    int min_level = -1;        // -1 = 不过滤（INVALID=0 也要能显示）
    bool json = false;
    bool utc = false;
    std::string color = "never";
};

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

int connect_daemon(const std::string& path)
{
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    sockaddr_un addr {};
    if (path.size() >= sizeof addr.sun_path) {
        ::close(fd);
        errno = ENAMETOOLONG;
        return -1;
    }
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path.c_str(), sizeof addr.sun_path - 1);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool send_line(int fd, const std::string& line)
{
    const std::string data = line + "\n";
    size_t off = 0;
    while (off < data.size()) {
        const ssize_t n = ::send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        return false;
    }
    return true;
}

int fd_read_line(int fd, std::string* out, std::string* buf)
{
    for (;;) {
        const size_t nl = buf->find('\n');
        if (nl != std::string::npos) {
            *out = buf->substr(0, nl);
            buf->erase(0, nl + 1);
            if (!out->empty() && out->back() == '\r')
                out->pop_back();
            return 1;
        }
        char tmp[4096];
        const ssize_t n = ::recv(fd, tmp, sizeof tmp, 0);
        if (n > 0) {
            buf->append(tmp, static_cast<size_t>(n));
            continue;
        }
        if (n == 0)
            return 0;
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return -2;
        return -1;
    }
}

// 级别名（与 spdbrender/内核 klog::level_t 同口径）或裸数字。
bool parse_level(const std::string& s, int* out)
{
    std::string up;
    up.reserve(s.size());
    for (char c : s)
        up.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));

    if (up == "INVALID") { *out = 0; return true; }
    if (up == "INFO")    { *out = 1; return true; }
    if (up == "NOTICE")  { *out = 2; return true; }
    if (up == "WARNING" || up == "WARN") { *out = 3; return true; }
    if (up == "ERROR")   { *out = 4; return true; }
    if (up == "FATAL")   { *out = 5; return true; }

    if (!s.empty()) {
        char* end = nullptr;
        const long v = std::strtol(s.c_str(), &end, 10);
        if (end != nullptr && *end == '\0' && v >= 0 && v <= 5) {
            *out = static_cast<int>(v);
            return true;
        }
    }
    return false;
}

void print_record(const jsonl::reader& msg, const options& opt)
{
    const uint64_t rseq = static_cast<uint64_t>(msg.i64("seq", 0));
    const uint64_t wall = static_cast<uint64_t>(msg.i64("wall_us", 0));
    const uint32_t level = static_cast<uint32_t>(msg.i64("level", 0));
    const std::string body = spdbrender::escape_body(msg.str("body"));

    const bool use_color =
        opt.color == "always" ||
        (opt.color == "auto" && ::isatty(STDOUT_FILENO));
    const char* color = "";
    const char* reset = "";
    if (use_color) {
        switch (level) {
        case 3: color = "\033[33m"; break;
        case 4: color = "\033[31m"; break;
        case 5: color = "\033[1;31m"; break;
        default: break;
        }
        if (*color != '\0')
            reset = "\033[0m";
    }
    fprintf(stdout, "%s%s%s\t%llu\t%s\t%s\n",
            color, spdbrender::level_name_str(static_cast<uint8_t>(level)).c_str(), reset,
            static_cast<unsigned long long>(rseq),
            spdbrender::wall_str(wall, opt.utc).c_str(),
            body.c_str());
}

}  // namespace

int main(int argc, char** argv)
{
    options opt;
    opt.sock = default_sock_path();

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        std::string inline_val;
        bool has_inline = false;
        if (a.rfind("--", 0) == 0) {
            const size_t eq = a.find('=');
            if (eq != std::string::npos) {
                inline_val = a.substr(eq + 1);
                a = a.substr(0, eq);
                has_inline = true;
            }
        }
        auto need = [&](const char* what) -> std::string {
            if (has_inline) {
                has_inline = false;
                return inline_val;
            }
            if (i + 1 >= argc) {
                fprintf(stderr, "spdb-tail: %s needs a value\n", what);
                std::exit(2);
            }
            return argv[++i];
        };

        if (a == "-h" || a == "--help") {
            usage();
            return 0;
        } else if (a == "--sock") {
            opt.sock = need("--sock");
        } else if (a == "--run-seq") {
            const std::string v = need("--run-seq");
            char* end = nullptr;
            const unsigned long long n = std::strtoull(v.c_str(), &end, 10);
            if (v.empty() || end == nullptr || *end != '\0' || n == 0) {
                fprintf(stderr, "spdb-tail: --run-seq must be a positive integer\n");
                return 2;
            }
            opt.run_seq = static_cast<uint64_t>(n);
        } else if (a == "--min-level") {
            if (!parse_level(need("--min-level"), &opt.min_level)) {
                fprintf(stderr, "spdb-tail: --min-level must be INVALID|INFO|NOTICE|"
                                "WARNING|ERROR|FATAL or 0-5\n");
                return 2;
            }
        } else if (a == "--format") {
            const std::string v = need("--format");
            if (v != "plain" && v != "json") {
                fprintf(stderr, "spdb-tail: --format must be plain|json\n");
                return 2;
            }
            opt.json = (v == "json");
        } else if (a == "--tz") {
            const std::string v = need("--tz");
            if (v != "local" && v != "utc") {
                fprintf(stderr, "spdb-tail: --tz must be local|utc\n");
                return 2;
            }
            opt.utc = (v == "utc");
        } else if (a == "--color") {
            const std::string v = need("--color");
            if (v != "auto" && v != "always" && v != "never") {
                fprintf(stderr, "spdb-tail: --color must be auto|always|never\n");
                return 2;
            }
            opt.color = v;
        } else {
            fprintf(stderr, "spdb-tail: unknown argument %s (try --help)\n", a.c_str());
            return 2;
        }
    }

    (void)::signal(SIGPIPE, SIG_IGN);

    struct sigaction sa {};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    (void)::sigaction(SIGINT, &sa, nullptr);
    (void)::sigaction(SIGTERM, &sa, nullptr);

    const int fd = connect_daemon(opt.sock);
    if (fd < 0) {
        fprintf(stderr, "spdb-tail: no daemon at %s: %s\n",
                opt.sock.c_str(), strerror(errno));
        return 3;
    }

    if (!send_line(fd, jsonl::obj({{"t", jsonl::quote("hello")},
                                   {"proto", jsonl::number(1)}}))) {
        fprintf(stderr, "spdb-tail: send failed\n");
        ::close(fd);
        return 3;
    }

    // 观察者不是执行者：不发 run。subscribe 只是把过滤条件告诉 daemon
    // （当前 daemon 默认广播全部，消息保留给将来服务端过滤）。
    if (opt.run_seq != 0 || opt.min_level >= 0) {
        std::string sub = jsonl::obj({{"t", jsonl::quote("subscribe")}});
        // subscribe 是预留消息，daemon 直接忽略；过滤在本进程做，保证
        // 即使 daemon 省略该消息，行为也一致。
        (void)sub;
    }

    fprintf(stderr, "spdb-tail: following %s (run_seq=%s min_level=%s)\n",
            opt.sock.c_str(),
            opt.run_seq == 0 ? "all" : std::to_string(opt.run_seq).c_str(),
            opt.min_level < 0 ? "all"
                              : spdbrender::level_name_str(
                                    static_cast<uint8_t>(opt.min_level)).c_str());
    fflush(stderr);

    std::string buf;
    int rc = 0;
    while (!g_stop) {
        // 缓冲里已有完整行时不要先进 poll（一次 recv 常带回多条消息）。
        if (buf.find('\n') == std::string::npos) {
            pollfd pfd {fd, static_cast<short>(POLLIN | POLLHUP | POLLERR), 0};
            const int pr = ::poll(&pfd, 1, 200);
            if (pr < 0) {
                if (errno == EINTR)
                    continue;
                fprintf(stderr, "spdb-tail: poll: %s\n", strerror(errno));
                rc = 3;
                break;
            }
            if (pr == 0)
                continue;
        }

        std::string line;
        const int r = fd_read_line(fd, &line, &buf);
        if (r == 0) {
            fprintf(stderr, "spdb-tail: daemon closed the connection\n");
            break;
        }
        if (r == -1) {
            fprintf(stderr, "spdb-tail: recv: %s\n", strerror(errno));
            rc = 3;
            break;
        }
        if (r == -2)
            continue;

        jsonl::reader msg;
        if (!msg.parse(line)) {
            fprintf(stderr, "spdb-tail: bad IPC line from daemon\n");
            continue;
        }
        const std::string t = msg.str("t");
        const uint64_t run_seq = static_cast<uint64_t>(msg.i64("run_seq", 0));

        if (t == "record") {
            if (opt.run_seq != 0 && run_seq != opt.run_seq)
                continue;
            if (opt.min_level >= 0 &&
                static_cast<int>(msg.i64("level", 0)) < opt.min_level)
                continue;
            if (opt.json) {
                std::fputs(line.c_str(), stdout);
                std::fputc('\n', stdout);
            } else {
                print_record(msg, opt);
            }
            ::fflush(stdout);
            continue;
        }

        if (t == "session") {
            fprintf(stderr, "spdb-tail: session state=%s sut=%s epoch=%lld link=%s\n",
                    msg.str("state").c_str(), msg.str("sut_mac").c_str(),
                    static_cast<long long>(msg.i64("session_epoch", 0)),
                    msg.str("link").c_str());
            continue;
        }
        if (t == "run_begin") {
            fprintf(stderr, "spdb-tail: run_seq=%llu begin cmd='%s'\n",
                    static_cast<unsigned long long>(run_seq),
                    msg.str("cmd_echo").c_str());
            continue;
        }
        if (t == "gap") {
            fprintf(stderr,
                    "spdb-tail: gap: run_seq=%llu missing_frames=%s "
                    "frames=%lld/%lld records=%lld/%lld\n",
                    static_cast<unsigned long long>(run_seq),
                    msg.str("missing_frames").c_str(),
                    static_cast<long long>(msg.i64("frames_got", 0)),
                    static_cast<long long>(msg.i64("frames_expect", 0)),
                    static_cast<long long>(msg.i64("records_got", 0)),
                    static_cast<long long>(msg.i64("records_expect", 0)));
            continue;
        }
        if (t == "run_end") {
            fprintf(stderr,
                    "spdb-tail: run_seq=%llu end status=%s records=%lld/%lld "
                    "frames=%lld/%lld elapsed=%lldms\n",
                    static_cast<unsigned long long>(run_seq),
                    spdbrender::run_status_name(
                        static_cast<uint32_t>(msg.i64("status", 0))),
                    static_cast<long long>(msg.i64("records_got", 0)),
                    static_cast<long long>(msg.i64("records", 0)),
                    static_cast<long long>(msg.i64("frames_got", 0)),
                    static_cast<long long>(msg.i64("frames", 0)),
                    static_cast<long long>(msg.i64("elapsed_ms", 0)));
            continue;
        }
        if (t == "busy") {
            fprintf(stderr, "spdb-tail: busy dropped=%lld last_status=%lld\n",
                    static_cast<long long>(msg.i64("dropped", 0)),
                    static_cast<long long>(msg.i64("last_status", 0)));
            continue;
        }
        if (t == "bye") {
            fprintf(stderr, "spdb-tail: bye reason=%s(%lld) last_status=%lld\n",
                    spdbrender::bye_reason_name(
                        static_cast<uint16_t>(msg.i64("reason", 0))),
                    static_cast<long long>(msg.i64("reason", 0)),
                    static_cast<long long>(msg.i64("last_status", 0)));
            continue;
        }
        if (t == "truncated") {
            fprintf(stderr, "spdb-tail: truncated dropped_bytes=%lld\n",
                    static_cast<long long>(msg.i64("dropped_bytes", 0)));
            continue;
        }
        if (t == "confirm") {
            // 观察者无权答复；daemon 也不该把 confirm 发给非执行者。
            fprintf(stderr, "spdb-tail: note: confirm request '%s' not addressed "
                            "to an observer (ignored)\n", msg.str("name").c_str());
            continue;
        }
        if (t == "error") {
            fprintf(stderr, "spdb-tail: error=%s msg=%s\n",
                    msg.str("code").c_str(), msg.str("msg").c_str());
            continue;
        }
        // hello_ok / run_accepted 等对其余消息不产生输出。
    }

    ::close(fd);
    fprintf(stderr, "spdb-tail: stopped\n");
    return rc;
}
