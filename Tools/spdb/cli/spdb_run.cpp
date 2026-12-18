/**
 * spdb_run.cpp — 函数式 IPC 客户端：一次调用 = 一条命令 = 一轮
 *
 * stdout 严格四列 Tab 分隔：`LEVEL \t SEQ \t WALL \t BODY`（草案 §6.1）。
 * stderr 只放客户端/daemon 的诊断与摘要（§6.3）。退出码按 §6.4。
 *
 * argv 拼接：默认把命令参数用**单个空格**连接。kshell 的分词只认空格和
 * Tab（`src/kshell_v2/kshell_v2.cpp::parse_line`），**没有引号/转义**——参数里
 * 不能含空格；需要含空格的内容只能由命令自己定义编码方式。这里不假装
 * 支持 shell 引号。
 *
 * `--raw <cmd...> EOL`：`--raw` 之后到独立字面量 `EOL` 之前的参数原样
 * 收集、空格连接；`EOL` 之后继续解析本客户端选项（`--eol TOKEN` 可改
 * 终止符），这样命令参数和客户端选项可以共存。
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
#include <cstring>
#include <string>
#include <vector>

#include "ipc/jsonl.hpp"
#include "wire/render.hpp"

namespace {

int64_t now_ms()
{
    timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

void usage()
{
    printf(
"spdb-run — 执行一条 SpDB kshell 命令（daemon 里持有会话，本进程无状态）\n"
"\n"
"用法:\n"
"  spdb-run [options] -- <kshell_cmd> [args...]\n"
"  spdb-run [options] \"<kshell_cmd> [args...]\"\n"
"  spdb-run [options] --raw <kshell_cmd> <kshell_args...> EOL [options]\n"
"\n"
"kshell 分词规则（重要）:\n"
"  kshell 只按空格和 Tab 分词，**没有引号、没有转义**。本客户端把命令参数\n"
"  用单个空格连接后原样发送；因此参数里不能含空格，需要含空格的内容只能\n"
"  由命令自己定义编码方式。\n"
"\n"
"选项:\n"
"  --sock PATH           IPC 路径；默认 $SPDB_SOCKET → $XDG_RUNTIME_DIR/spdbd.sock\n"
"                        → /run/spdbd.sock\n"
"  --connect-timeout MS  等 daemon/会话就绪（含等 SUT hello）的上限；0=一直等\n"
"                        （默认 30000）\n"
"  --timeout MS          本轮等 run_end 的上限；0=关（默认 0）\n"
"  --confirm ask|yes     ask = 危险命令要求用户重敲命令名（sudo 式）；\n"
"                        yes = 人工预先授权；非 tty + ask = 拒绝\n"
"  --format plain|json   plain = 四列 Tab；json = 一行一个 IPC record 对象\n"
"  --tz local|utc        墙钟显示时区（默认 local）\n"
"  --color auto|always|never  默认 never（管道必须无 ANSI）\n"
"  --save FILE           把收到的 IPC 原始 JSON 行追加到文件\n"
"  --strict              出现日志缺口 / 截断也以非 0 退出（6）\n"
"  --quiet               不打印 stderr 摘要\n"
"  --raw                 从下一个参数起原样收集，直到独立字面量 EOL\n"
"  --eol TOKEN           改 --raw 的终止符（默认 EOL）\n"
"  --retry-busy N        收到 busy 后由 CLI 重发 N 次（默认 0，间隔 200ms）\n"
"  -h, --help\n"
"\n"
"退出码: 0 ok / 1 run_end.status!=0 / 2 参数或 IPC / 3 链路或握手 /\n"
"        4 超时 / 5 忙或队列满 / 6 缺口或截断(--strict) / 7 SUT 复位或 bye\n");
}

struct options {
    std::string sock;
    int connect_timeout_ms = 30000;
    int run_timeout_ms = 0;
    bool confirm_yes = false;
    bool json = false;
    bool utc = false;
    std::string color = "never";
    std::string save_path;
    bool strict = false;
    bool quiet = false;
    int retry_busy = 0;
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

int exit_code_for(const std::string& code)
{
    if (code == "usage" || code == "ipc_version")
        return 2;
    if (code == "no_daemon" || code == "link_down" || code == "bad_hello")
        return 3;
    if (code == "no_accept" || code == "run_timeout")
        return 4;
    if (code == "busy" || code == "queue_full")
        return 5;
    if (code == "sut_reboot" || code == "sut_bye")
        return 7;
    if (code == "confirm_denied")
        return 1;
    if (code == "slow_consumer")
        return 6;
    return 2;
}

bool read_confirm_answer(const std::string& name)
{
    if (!::isatty(STDIN_FILENO)) {
        fprintf(stderr,
                "spdb-run: confirm '%s' requires a tty, or pass --confirm=yes\n",
                name.c_str());
        return false;
    }
    fprintf(stderr,
            "spdb-run: dangerous command '%s'\n"
            "spdb-run: retype the command name to confirm: ",
            name.c_str());
    fflush(stderr);
    std::string line;
    int c = 0;
    while ((c = ::getchar()) != '\n' && c != EOF)
        line.push_back(static_cast<char>(c));
    const size_t b = line.find_first_not_of(" \t");
    const size_t e = line.find_last_not_of(" \t");
    const std::string trimmed =
        (b == std::string::npos) ? std::string() : line.substr(b, e - b + 1);
    return trimmed == name;
}

}  // namespace

int main(int argc, char** argv)
{
    options opt;
    opt.sock = default_sock_path();

    std::string eol = "EOL";
    bool raw = false;
    std::vector<std::string> cmd;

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
                fprintf(stderr, "spdb-run: %s needs a value\n", what);
                std::exit(2);
            }
            return argv[++i];
        };

        if (raw) {
            if (!has_inline && a == eol) {
                raw = false;
                continue;
            }
            cmd.push_back(argv[i]);
            continue;
        }

        if (a == "-h" || a == "--help") {
            usage();
            return 0;
        } else if (a == "--") {
            for (++i; i < argc; ++i)
                cmd.push_back(argv[i]);
            break;
        } else if (a == "--sock") {
            opt.sock = need("--sock");
        } else if (a == "--connect-timeout") {
            opt.connect_timeout_ms = std::atoi(need("--connect-timeout").c_str());
        } else if (a == "--timeout") {
            opt.run_timeout_ms = std::atoi(need("--timeout").c_str());
        } else if (a == "--confirm") {
            const std::string v = need("--confirm");
            if (v != "ask" && v != "yes") {
                fprintf(stderr, "spdb-run: --confirm must be ask|yes\n");
                return 2;
            }
            opt.confirm_yes = (v == "yes");
        } else if (a == "--format") {
            const std::string v = need("--format");
            if (v != "plain" && v != "json") {
                fprintf(stderr, "spdb-run: --format must be plain|json\n");
                return 2;
            }
            opt.json = (v == "json");
        } else if (a == "--tz") {
            const std::string v = need("--tz");
            if (v != "local" && v != "utc") {
                fprintf(stderr, "spdb-run: --tz must be local|utc\n");
                return 2;
            }
            opt.utc = (v == "utc");
        } else if (a == "--color") {
            const std::string v = need("--color");
            if (v != "auto" && v != "always" && v != "never") {
                fprintf(stderr, "spdb-run: --color must be auto|always|never\n");
                return 2;
            }
            opt.color = v;
        } else if (a == "--save") {
            opt.save_path = need("--save");
        } else if (a == "--strict") {
            opt.strict = true;
        } else if (a == "--quiet") {
            opt.quiet = true;
        } else if (a == "--raw") {
            raw = true;
        } else if (a == "--eol") {
            eol = need("--eol");
        } else if (a == "--retry-busy") {
            opt.retry_busy = std::atoi(need("--retry-busy").c_str());
        } else if (a.rfind("--", 0) == 0) {
            fprintf(stderr, "spdb-run: unknown option %s (try --help)\n", a.c_str());
            return 2;
        } else {
            cmd.push_back(argv[i]);
            for (++i; i < argc; ++i)
                cmd.push_back(argv[i]);
            break;
        }
    }

    if (raw) {
        fprintf(stderr, "spdb-run: --raw needs a literal '%s' terminator\n", eol.c_str());
        return 2;
    }

    std::string command;
    for (const auto& w : cmd) {
        if (!command.empty())
            command.push_back(' ');
        command += w;
    }
    if (command.empty()) {
        fprintf(stderr, "spdb-run: empty command\n");
        return 2;
    }

    (void)::signal(SIGPIPE, SIG_IGN);

    const int fd = connect_daemon(opt.sock);
    if (fd < 0) {
        fprintf(stderr, "spdb-run: no daemon at %s: %s\n",
                opt.sock.c_str(), strerror(errno));
        return 3;
    }

    FILE* save = nullptr;
    if (!opt.save_path.empty()) {
        save = std::fopen(opt.save_path.c_str(), "a");
        if (save == nullptr) {
            fprintf(stderr, "spdb-run: cannot open --save %s: %s\n",
                    opt.save_path.c_str(), strerror(errno));
            ::close(fd);
            return 2;
        }
    }

    send_line(fd, jsonl::obj({{"t", jsonl::quote("hello")},
                              {"proto", jsonl::number(1)}}));

    uint64_t next_id = 1;
    auto submit = [&](uint64_t id) {
        return send_line(fd, jsonl::obj(
            {{"t", jsonl::quote("run")},
             {"id", jsonl::number(static_cast<long long>(id))},
             {"argv", jsonl::quote(command)},
             {"confirm", jsonl::quote(opt.confirm_yes ? "yes" : "ask")},
             {"timeout_ms", jsonl::number(opt.run_timeout_ms)},
             {"follow", jsonl::boolean(false)}}));
    };
    uint64_t my_id = next_id++;
    if (!submit(my_id)) {
        fprintf(stderr, "spdb-run: send failed\n");
        ::close(fd);
        if (save) std::fclose(save);
        return 3;
    }

    bool hello_ok = false;
    bool begin = false;
    bool done = false;
    bool gap = false;
    bool truncated = false;
    bool denied = false;
    int  busy_retries = 0;
    int  code = 0;

    uint64_t records_expect = 0, records_got = 0;
    uint64_t frames_expect = 0, frames_got = 0;
    uint64_t elapsed_ms = 0;
    uint64_t run_seq = 0;
    uint32_t sut_status = 0;

    const int64_t deadline_connect =
        opt.connect_timeout_ms > 0 ? now_ms() + opt.connect_timeout_ms : 0;
    int64_t deadline_begin = 0;

    std::string buf;
    while (!done) {
        const int64_t now = now_ms();
        if (deadline_connect != 0 && !begin && now >= deadline_connect) {
            fprintf(stderr, "spdb-run: timeout waiting for daemon/session (%lldms)\n",
                    static_cast<long long>(opt.connect_timeout_ms));
            code = 4;
            break;
        }
        if (begin && deadline_begin != 0 && now >= deadline_begin) {
            fprintf(stderr, "spdb-run: timeout waiting for run_end (%dms)\n",
                    opt.run_timeout_ms);
            code = 4;
            break;
        }

        // 缓冲里已有完整行时不要先进 poll：一次 recv 可能带回多条消息
        // （record + run_end 常在同一批），否则会空转 100ms 再错过它们。
        if (buf.find('\n') == std::string::npos) {
            pollfd pfd {fd, static_cast<short>(POLLIN), 0};
            const int rc = ::poll(&pfd, 1, 100);
            if (rc < 0) {
                if (errno == EINTR)
                    continue;
                code = 3;
                break;
            }
            if (rc == 0)
                continue;
        }

        std::string line;
        const int r = fd_read_line(fd, &line, &buf);
        if (r == 0) {
            if (!done) {
                fprintf(stderr, "spdb-run: daemon closed the connection\n");
                code = 3;
            }
            break;
        }
        if (r == -1) {
            fprintf(stderr, "spdb-run: recv: %s\n", strerror(errno));
            code = 3;
            break;
        }
        if (r == -2)
            continue;

        if (save != nullptr) {
            std::fputs(line.c_str(), save);
            std::fputc('\n', save);
        }

        jsonl::reader msg;
        if (!msg.parse(line)) {
            fprintf(stderr, "spdb-run: bad IPC line from daemon\n");
            code = 2;
            break;
        }
        const std::string t = msg.str("t");
        const uint64_t id = static_cast<uint64_t>(msg.i64("id", -1));

        if (t == "hello_ok") {
            hello_ok = true;
            continue;
        }
        if (t == "session")
            continue;
        if (t == "run_accepted") {
            continue;
        }
        if (t == "run_begin" && id == my_id) {
            begin = true;
            run_seq = static_cast<uint64_t>(msg.i64("run_seq", 0));
            if (opt.run_timeout_ms > 0)
                deadline_begin = now_ms() + opt.run_timeout_ms;
            continue;
        }
        if (t == "record") {
            if (id != my_id)
                continue;
            if (opt.json) {
                std::fputs(line.c_str(), stdout);
                std::fputc('\n', stdout);
            } else {
                const uint64_t rseq = static_cast<uint64_t>(msg.i64("seq", 0));
                const uint64_t wall = static_cast<uint64_t>(msg.i64("wall_us", 0));
                const uint32_t level = static_cast<uint32_t>(msg.i64("level", 0));
                const std::string body =
                    spdbrender::escape_body(msg.str("body"));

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
                        color, spdbrender::level_name_str(level).c_str(), reset,
                        static_cast<unsigned long long>(rseq),
                        spdbrender::wall_str(wall, opt.utc).c_str(),
                        body.c_str());
            }
            ::fflush(stdout);
            continue;
        }
        if (t == "confirm" && id == my_id) {
            const std::string name = msg.str("name");
            bool yes = opt.confirm_yes;
            if (!yes)
                yes = read_confirm_answer(name);
            send_line(fd, jsonl::obj(
                {{"t", jsonl::quote("confirm_reply")},
                 {"id", jsonl::number(static_cast<long long>(my_id))},
                 {"yes", jsonl::boolean(yes)}}));
            if (!yes) {
                if (!opt.quiet)
                    fprintf(stderr, "spdb-run: confirm denied for '%s'\n", name.c_str());
                denied = true;
                code = 1;
            }
            continue;
        }
        if (t == "gap" && id == my_id) {
            gap = true;
            frames_expect = static_cast<uint64_t>(msg.i64("frames_expect", 0));
            frames_got = static_cast<uint64_t>(msg.i64("frames_got", 0));
            records_expect = static_cast<uint64_t>(msg.i64("records_expect", 0));
            records_got = static_cast<uint64_t>(msg.i64("records_got", 0));
            if (!opt.quiet)
                fprintf(stderr,
                        "spdb-run: gap: run_seq=%llu missing_frames=%s "
                        "frames=%llu/%llu records=%llu/%llu\n",
                        static_cast<unsigned long long>(
                            static_cast<uint64_t>(msg.i64("run_seq", 0))),
                        msg.str("missing_frames").c_str(),
                        static_cast<unsigned long long>(frames_got),
                        static_cast<unsigned long long>(frames_expect),
                        static_cast<unsigned long long>(records_got),
                        static_cast<unsigned long long>(records_expect));
            continue;
        }
        if (t == "truncated" && id == my_id) {
            truncated = true;
            code = 6;
            if (!opt.quiet)
                fprintf(stderr, "spdb-run: truncated dropped_bytes=%llu\n",
                        static_cast<unsigned long long>(msg.i64("dropped_bytes", 0)));
            continue;
        }
        if (t == "run_end" && id == my_id) {
            run_seq = static_cast<uint64_t>(msg.i64("run_seq", 0));
            sut_status = static_cast<uint32_t>(msg.i64("status", 0));
            records_expect = static_cast<uint64_t>(msg.i64("records", 0));
            frames_expect = static_cast<uint64_t>(msg.i64("frames", 0));
            records_got = static_cast<uint64_t>(msg.i64("records_got", records_expect));
            frames_got = static_cast<uint64_t>(msg.i64("frames_got", frames_expect));
            elapsed_ms = static_cast<uint64_t>(msg.i64("elapsed_ms", 0));
            done = true;
            if (!gap && !truncated && !denied) {
                if (sut_status != 0)
                    code = 1;
                else if (opt.strict && (frames_got != frames_expect ||
                                        records_got != records_expect))
                    code = 6;
                else
                    code = 0;
            }
            if (!opt.quiet)
                fprintf(stderr,
                        "spdb-run: run_seq=%llu status=%s records=%llu/%llu "
                        "frames=%llu/%llu elapsed=%llums\n",
                        static_cast<unsigned long long>(run_seq),
                        spdbrender::run_status_name(sut_status),
                        static_cast<unsigned long long>(records_got),
                        static_cast<unsigned long long>(records_expect),
                        static_cast<unsigned long long>(frames_got),
                        static_cast<unsigned long long>(frames_expect),
                        static_cast<unsigned long long>(elapsed_ms));
            if (gap && opt.strict && code == 0)
                code = 6;
            continue;
        }
        if (t == "busy") {
            if (id != my_id && id != 0)
                continue;
            if (busy_retries < opt.retry_busy) {
                busy_retries++;
                ::usleep(200 * 1000);
                my_id = next_id++;
                begin = false;
                deadline_begin = 0;
                if (!submit(my_id)) {
                    code = 5;
                    done = true;
                    break;
                }
                continue;
            }
            if (!opt.quiet)
                fprintf(stderr, "spdb-run: busy (dropped=%lld), not retried\n",
                        static_cast<long long>(msg.i64("dropped", 0)));
            code = 5;
            done = true;
            continue;
        }
        if (t == "error") {
            if (id != my_id && id != 0)
                continue;
            const std::string err_code = msg.str("code");
            fprintf(stderr, "spdb-run: error=%s msg=%s\n",
                    err_code.c_str(), msg.str("msg").c_str());
            code = exit_code_for(err_code);
            done = true;
            continue;
        }
        if (t == "bye") {
            const long long id_raw = msg.i64("id", -1);
            const uint16_t reason =
                static_cast<uint16_t>(msg.i64("reason", 0));
            const uint16_t last_status =
                static_cast<uint16_t>(msg.i64("last_status", 0));
            const bool mine = (id_raw >= 0 &&
                               static_cast<uint64_t>(id_raw) == my_id);
            if (!opt.quiet) {
                fprintf(stderr,
                        "spdb-run: bye reason=%s(%u) last_status=%u\n",
                        spdbrender::bye_reason_name(reason),
                        static_cast<unsigned>(reason),
                        static_cast<unsigned>(last_status));
                if (mine && last_status != 0)
                    fprintf(stderr,
                            "spdb-run: note: last_status=%u (SUT 收摊前的最后"
                            "一条命令状态；bye 仍按正常收摊处理)\n",
                            static_cast<unsigned>(last_status));
            }
            if (mine) {
                // 草案 §6：bye 是正常收摊 → 退出 0（不吞 last_status）。
                if (!denied)
                    code = 0;
                done = true;
            }
            continue;
        }
    }

    if (gap && opt.strict)
        code = 6;
    if (denied)
        code = 1;

    (void)hello_ok;
    if (save != nullptr)
        std::fclose(save);
    ::close(fd);
    return code;
}
