/**
 * spdb_status.cpp — 一次性查询 daemon 状态
 *
 * 人类可读输出一行一项（tester 草案 §5.3）；`--json` 输出单个 JSON 对象，
 * 字段名与 daemon 的 `status` 消息同构，方便 CI 断言（§11.1.5 的取向）。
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
#include <time.h>
#include <unistd.h>

#include <cstdint>
#include <string>

#include "ipc/jsonl.hpp"

namespace {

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

int64_t now_ms()
{
    timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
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

}  // namespace

int main(int argc, char** argv)
{
    std::string sock = default_sock_path();
    bool as_json = false;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "-h" || a == "--help") {
            printf(
"spdb-status — 查询 spdbd 状态\n"
"\n"
"用法: spdb-status [--sock PATH] [--json]\n"
"\n"
"  --sock PATH   IPC 路径；默认 $SPDB_SOCKET → $XDG_RUNTIME_DIR/spdbd.sock\n"
"                → /run/spdbd.sock\n"
"  --json        输出单个 JSON 对象（字段与 daemon 的 status 消息同构）\n"
"\n"
"退出码: 0 成功 / 2 参数 / 3 连不上 daemon\n");
            return 0;
        } else if (a == "--sock") {
            if (i + 1 >= argc) {
                fprintf(stderr, "spdb-status: --sock needs a value\n");
                return 2;
            }
            sock = argv[++i];
        } else if (a.rfind("--sock=", 0) == 0) {
            sock = a.substr(7);
        } else if (a == "--json") {
            as_json = true;
        } else {
            fprintf(stderr, "spdb-status: unknown argument %s\n", a.c_str());
            return 2;
        }
    }

    (void)::signal(SIGPIPE, SIG_IGN);

    const int fd = connect_daemon(sock);
    if (fd < 0) {
        fprintf(stderr, "spdb-status: no daemon at %s: %s\n", sock.c_str(),
                strerror(errno));
        return 3;
    }

    if (!send_line(fd, jsonl::obj({{"t", jsonl::quote("hello")},
                                   {"proto", jsonl::number(1)}})) ||
        !send_line(fd, jsonl::obj({{"t", jsonl::quote("status")}}))) {
        fprintf(stderr, "spdb-status: send failed\n");
        ::close(fd);
        return 3;
    }

    const int64_t deadline = now_ms() + 5000;
    std::string buf;
    while (now_ms() < deadline) {
        // 先把已经到手的完整行处理掉，再去 poll；否则收到数据后的下一次
        // poll 会空转满超时（在缓冲区里明明已经有完整消息）。
        const size_t nl = buf.find('\n');
        if (nl == std::string::npos) {
            pollfd pfd {fd, static_cast<short>(POLLIN), 0};
            const int rc = ::poll(&pfd, 1, 200);
            if (rc < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            if (rc == 0)
                continue;
            char tmp[4096];
            const ssize_t n = ::recv(fd, tmp, sizeof tmp, 0);
            if (n <= 0) {
                if (n < 0 && (errno == EINTR || errno == EAGAIN))
                    continue;
                break;
            }
            buf.append(tmp, static_cast<size_t>(n));
            continue;
        }

        const std::string line = buf.substr(0, nl);
        buf.erase(0, nl + 1);

        jsonl::reader msg;
        if (!msg.parse(line))
            continue;
        const std::string t = msg.str("t");
        if (t == "error") {
            fprintf(stderr, "spdb-status: error=%s msg=%s\n",
                    msg.str("code").c_str(), msg.str("msg").c_str());
            ::close(fd);
            return msg.str("code") == "ipc_version" ? 2 : 3;
        }
        if (t != "status")
            continue;

        if (as_json) {
            fputs(line.c_str(), stdout);
            fputc('\n', stdout);
        } else {
            printf("link      %s mac=%s mtu=%lld carrier=%s\n",
                   msg.str("link").c_str(), msg.str("mac").c_str(),
                   static_cast<long long>(msg.i64("mtu", 0)),
                   msg.str("carrier").c_str());
            printf("session   %s epoch=%lld sut=%s idle_for_ms=%lld\n",
                   msg.str("state").c_str(),
                   static_cast<long long>(msg.i64("session_epoch", 0)),
                   msg.str("sut_mac").c_str(),
                   static_cast<long long>(msg.i64("idle_for_ms", 0)));
            printf("counters  rx=%lld tx=%lld bad=%lld wrong=%lld busy=%lld "
                   "gaps=%lld truncated=%lld\n",
                   static_cast<long long>(msg.i64("rx", 0)),
                   static_cast<long long>(msg.i64("tx", 0)),
                   static_cast<long long>(msg.i64("bad", 0)),
                   static_cast<long long>(msg.i64("wrong", 0)),
                   static_cast<long long>(msg.i64("busy", 0)),
                   static_cast<long long>(msg.i64("gaps", 0)),
                   static_cast<long long>(msg.i64("truncated", 0)));
            printf("queue     depth=%lld running=%s\n",
                   static_cast<long long>(msg.i64("queue_depth", 0)),
                   msg.str("running").c_str());
            printf("sock      %s\n", msg.str("sock").c_str());
        }
        ::close(fd);
        return 0;
    }

    fprintf(stderr, "spdb-status: timeout waiting for status\n");
    ::close(fd);
    return 3;
}
