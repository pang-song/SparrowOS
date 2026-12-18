/**
 * spdb_emu.cpp — 脚本化 SUT 侧对端（自测用，不是产品路径）
 *
 * 职责：在**没有真 SUT** 的情况下验证 daemon 的状态机：
 *   hello → 收 cmd → 回 run_begin → 发若干 log 帧 → run_end
 *
 * 与内核 SUT 共用同一份 `wire/spdb_wire.hpp` 编解码，保证字节级一致
 * （tester 草案 §5.4）。支持：
 *   --drop-frame N   故意不发第 N 个 log 帧（注入缺口，验 run_end 对账）
 *   --busy-once      第一次收 cmd 回 busy（验 daemon 原样转发、CLI 退出 5）
 *   --run-status N   run_end.status（验 CLI 退出码 1）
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
#include <time.h>
#include <unistd.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "link/link.hpp"
#include "wire/spdb_wire.hpp"

namespace {

volatile sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }

int64_t now_ms()
{
    timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

uint64_t now_us()
{
    timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000ull +
           static_cast<uint64_t>(ts.tv_nsec / 1000);
}

uint64_t wall_ms()
{
    timespec ts {};
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000ull +
           static_cast<uint64_t>(ts.tv_nsec / 1000000);
}

/// 等一帧 confirm_rsp（脚本化 SUT 在 confirm 期间是阻塞的）。
bool wait_confirm(spdblink::link* link, int timeout_ms, bool* yes)
{
    const int64_t deadline = now_ms() + timeout_ms;
    while (!g_stop && now_ms() < deadline) {
        pollfd pfd {link->fd(), static_cast<short>(POLLIN), 0};
        if (pfd.fd < 0) {
            ::usleep(10 * 1000);
            continue;
        }
        const int rc = ::poll(&pfd, 1, 100);
        if (rc <= 0)
            continue;
        uint8_t b[kSpdbMaxL2 + 64];
        const int n = link->recv_frame(b, sizeof b);
        if (n <= 0)
            continue;
        spdb_frame_view_t v {};
        if (!spdb_parse(b, static_cast<uint32_t>(n), &v))
            continue;
        if (v.subtype == 5) {
            *yes = v.subhead[4] != 0;
            return true;
        }
    }
    return false;
}

void usage()
{
    printf(
"spdb-emu — 脚本化 SUT 对端（无内核自测用）\n"
"\n"
"用法:\n"
"  spdb-emu --link qemu:<host>:<port> --peer-mac MAC [options]\n"
"  spdb-emu --link iface:<name>       --peer-mac MAC [options]\n"
"\n"
"选项:\n"
"  --mac MAC               本端 MAC（默认 52:54:00:12:34:56 = SUT）\n"
"  --peer-mac MAC          tester/daemon 的 MAC（hello 的目的地址，必填）\n"
"  --logs N                每轮日志条数（默认 5）\n"
"  --records-per-frame N   每帧打包多少条（默认 2）\n"
"  --drop-frame N          故意不发第 N 个 log 帧（默认 0 = 不丢）\n"
"  --busy-once             第一次收 cmd 回 busy\n"
"  --bye-on-cmd            收 cmd 后不发 run_begin/run_end，直接发 bye\n"
"                          （模拟 kshell 的 exit 内建：break 在 execute 之前）\n"
"  --bye-after-end         正常一轮（含 run_end）之后再发 bye\n"
"  --confirm NAME          run_begin 后发 confirm_req(name)，等 confirm_rsp\n"
"  --run-status N          run_end.status（默认 0）\n"
"  --levels LIST           level 循环，如 1,3,4（默认 1,1,1,3,1...）\n"
"  --timeout SEC           总超时（默认 60，0=无限）\n"
"  --loop                  服务多轮（默认也是多轮；--once 才跑一轮）\n"
"  --once                  跑完一轮就退出\n"
"  --no-hello              不主动发 hello（调试用）\n"
"  -h, --help\n");
}

struct options {
    std::string link;
    std::string mac = "52:54:00:12:34:56";
    std::string peer_mac;
    int logs = 5;
    int records_per_frame = 2;
    int drop_frame = 0;
    bool busy_once = false;
    bool bye_on_cmd = false;    // 收 cmd 后不发 run_begin/run_end，直接 bye
    bool bye_after_end = false; // 正常一轮后再发 bye（模拟 exit / 会话收摊）
    std::string confirm_name;   // 非空：run_begin 后发 confirm_req 并等回答
    int run_status = 0;
    std::vector<uint8_t> levels;
    int timeout_sec = 60;
    bool once = false;
    bool no_hello = false;
};

}  // namespace

int main(int argc, char** argv)
{
    options opt;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto need = [&](const char* what) -> std::string {
            if (i + 1 >= argc) {
                fprintf(stderr, "spdb-emu: %s needs a value\n", what);
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "-h" || a == "--help") {
            usage();
            return 0;
        } else if (a == "--link") {
            opt.link = need("--link");
        } else if (a == "--mac") {
            opt.mac = need("--mac");
        } else if (a == "--peer-mac") {
            opt.peer_mac = need("--peer-mac");
        } else if (a == "--logs") {
            opt.logs = std::atoi(need("--logs").c_str());
        } else if (a == "--records-per-frame") {
            opt.records_per_frame = std::atoi(need("--records-per-frame").c_str());
        } else if (a == "--drop-frame") {
            opt.drop_frame = std::atoi(need("--drop-frame").c_str());
        } else if (a == "--busy-once") {
            opt.busy_once = true;
        } else if (a == "--bye-on-cmd") {
            opt.bye_on_cmd = true;
        } else if (a == "--bye-after-end") {
            opt.bye_after_end = true;
        } else if (a == "--confirm") {
            opt.confirm_name = need("--confirm");
        } else if (a == "--run-status") {
            opt.run_status = std::atoi(need("--run-status").c_str());
        } else if (a == "--levels") {
            const std::string s = need("--levels");
            size_t p = 0;
            while (p < s.size()) {
                const size_t c = s.find(',', p);
                const std::string t = s.substr(p, c == std::string::npos ? std::string::npos : c - p);
                opt.levels.push_back(static_cast<uint8_t>(std::atoi(t.c_str())));
                if (c == std::string::npos)
                    break;
                p = c + 1;
            }
        } else if (a == "--timeout") {
            opt.timeout_sec = std::atoi(need("--timeout").c_str());
        } else if (a == "--loop") {
            opt.once = false;
        } else if (a == "--once") {
            opt.once = true;
        } else if (a == "--no-hello") {
            opt.no_hello = true;
        } else {
            fprintf(stderr, "spdb-emu: unknown argument %s\n", a.c_str());
            return 2;
        }
    }

    if (opt.link.empty() || opt.peer_mac.empty()) {
        fprintf(stderr, "spdb-emu: --link and --peer-mac are required\n");
        return 2;
    }
    uint8_t my_mac[6];
    uint8_t peer_mac[6];
    if (!spdbwire::parse_mac(opt.mac.c_str(), my_mac) ||
        !spdbwire::parse_mac(opt.peer_mac.c_str(), peer_mac)) {
        fprintf(stderr, "spdb-emu: bad MAC\n");
        return 2;
    }
    if (opt.records_per_frame < 1)
        opt.records_per_frame = 1;
    if (opt.logs < 0)
        opt.logs = 0;

    spdblink::link_options lo;
    lo.src_mac = my_mac;
    lo.filter_ethertype = kSpdbEtherType;

    std::string err;
    std::unique_ptr<spdblink::link> link = spdblink::make_link(opt.link, lo, &err);
    if (!link) {
        fprintf(stderr, "spdb-emu: link: %s\n", err.c_str());
        return 2;
    }
    if (!link->open(&err)) {
        fprintf(stderr, "spdb-emu: open: %s\n", err.c_str());
        return 3;
    }

    (void)::signal(SIGPIPE, SIG_IGN);
    struct sigaction sa {};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    (void)::sigaction(SIGINT, &sa, nullptr);
    (void)::sigaction(SIGTERM, &sa, nullptr);

    const uint64_t boot_us = now_us();
    const int64_t deadline = opt.timeout_sec > 0 ? now_ms() + opt.timeout_sec * 1000 : 0;

    const uint32_t nonce = static_cast<uint32_t>(now_us() & 0xFFFFFFFFu);
    if (!opt.no_hello) {
        const spdbwire::bytes hello = spdbwire::build_hello(peer_mac, my_mac, nonce);
        if (!link->send_frame(hello.data(), hello.size(), &err)) {
            fprintf(stderr, "spdb-emu: hello tx: %s\n", err.c_str());
            return 3;
        }
        fprintf(stderr, "[spdb-emu] hello nonce=0x%08x -> %s\n", nonce,
                spdbwire::mac_str(peer_mac).c_str());
    }

    uint8_t buf[kSpdbMaxL2 + 64];
    bool hello_seen = false;
    bool busy_sent = false;
    uint32_t run_seq = 0;
    uint32_t next_record_seq = 1;
    int served = 0;
    int64_t last_hello_ms = now_ms();

    while (!g_stop) {
        const int64_t now = now_ms();
        if (deadline != 0 && now >= deadline) {
            fprintf(stderr, "[spdb-emu] timeout\n");
            break;
        }
        if (!hello_seen && !opt.no_hello && now - last_hello_ms >= 1000) {
            const spdbwire::bytes hello = spdbwire::build_hello(peer_mac, my_mac, nonce);
            (void)link->send_frame(hello.data(), hello.size(), &err);
            last_hello_ms = now;
        }

        pollfd pfd {link->fd(), static_cast<short>(POLLIN | POLLHUP | POLLERR), 0};
        if (pfd.fd < 0) {
            ::usleep(10 * 1000);
            continue;
        }
        const int rc = ::poll(&pfd, 1, 50);
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "[spdb-emu] poll: %s\n", strerror(errno));
            break;
        }
        if (rc == 0)
            continue;

        const int n = link->recv_frame(buf, sizeof buf);
        if (n < 0) {
            fprintf(stderr, "[spdb-emu] link closed\n");
            break;
        }
        if (n == 0)
            continue;

        spdb_frame_view_t v {};
        if (!spdb_parse(buf, static_cast<uint32_t>(n), &v)) {
            fprintf(stderr, "[spdb-emu] bad frame (%d B)\n", n);
            continue;
        }

        if (v.subtype == 8) {
            if (!hello_seen) {
                spdbwire::hello_t h {};
                if (spdbwire::parse_hello(v, &h))
                    fprintf(stderr, "[spdb-emu] hello reply nonce=0x%08x %s\n",
                            h.nonce, h.nonce == nonce ? "MATCH" : "MISMATCH");
                hello_seen = true;
            }
            continue;
        }

        if (v.subtype == 7) {
            spdbwire::bye_t b {};
            if (spdbwire::parse_bye(v, &b))
                fprintf(stderr, "[spdb-emu] bye reason=%u\n", b.reason);
            break;
        }

        if (v.subtype == 5) {
            fprintf(stderr, "[spdb-emu] confirm_rsp yes=%u\n",
                    static_cast<unsigned>(v.subhead[4]));
            continue;
        }

        if (v.subtype != 1)
            continue;

        spdbwire::cmd_t cmd {};
        if (!spdbwire::parse_cmd(v, &cmd)) {
            fprintf(stderr, "[spdb-emu] bad cmd frame\n");
            continue;
        }
        fprintf(stderr, "[spdb-emu] cmd '%s'\n", cmd.text.c_str());

        if (opt.bye_on_cmd) {
            // 模拟 kshell 的 exit 内建：执行层根本没走到，所以既没有
            // run_begin 也没有 run_end，只有 on_end 的 bye。
            const spdbwire::bytes bye =
                spdbwire::build_bye(peer_mac, my_mac, 0, 0);
            (void)link->send_frame(bye.data(), bye.size(), &err);
            fprintf(stderr, "[spdb-emu] -> bye (reason=exit, no run_end)\n");
            break;
        }

        if (opt.busy_once && !busy_sent) {
            busy_sent = true;
            const spdbwire::bytes busy =
                spdbwire::build_busy(peer_mac, my_mac, 1, 0);
            (void)link->send_frame(busy.data(), busy.size(), &err);
            fprintf(stderr, "[spdb-emu] -> busy\n");
            continue;
        }

        served++;
        run_seq++;
        const uint64_t t0 = now_us();
        const spdbwire::bytes begin = spdbwire::build_run_begin(
            peer_mac, my_mac, run_seq, t0, wall_ms(), cmd.text);
        (void)link->send_frame(begin.data(), begin.size(), &err);

        if (!opt.confirm_name.empty()) {
            const spdbwire::bytes req =
                spdbwire::build_confirm_req(peer_mac, my_mac, opt.confirm_name);
            (void)link->send_frame(req.data(), req.size(), &err);
            bool yes = false;
            if (wait_confirm(link.get(), 10000, &yes))
                fprintf(stderr, "[spdb-emu] confirm_rsp yes=%d\n", yes ? 1 : 0);
            else
                fprintf(stderr, "[spdb-emu] confirm_rsp timeout\n");
        }

        // 记录条数 = opt.logs；按 records_per_frame 打包成多个 frame_seq。
        uint32_t frame_seq = 0;
        std::vector<spdbwire::out_record> batch;
        for (int i = 0; i < opt.logs; ++i) {
            spdbwire::out_record r;
            r.seq = next_record_seq++;
            r.ts_us = boot_us + (now_us() - boot_us);   // 单调时钟
            r.level = opt.levels.empty()
                          ? static_cast<uint8_t>(1)
                          : opt.levels[static_cast<size_t>(i) % opt.levels.size()];
            r.body = "emu: record " + std::to_string(i);
            batch.push_back(std::move(r));
            if (static_cast<int>(batch.size()) >= opt.records_per_frame ||
                i == opt.logs - 1) {
                frame_seq++;
                if (static_cast<int>(frame_seq) != opt.drop_frame) {
                    const spdbwire::bytes log =
                        spdbwire::build_log(peer_mac, my_mac, frame_seq, batch);
                    if (!link->send_frame(log.data(), log.size(), &err)) {
                        fprintf(stderr, "[spdb-emu] log tx: %s\n", err.c_str());
                        break;
                    }
                } else {
                    fprintf(stderr, "[spdb-emu] drop log frame %u\n", frame_seq);
                }
                batch.clear();
            }
        }

        const uint64_t t1 = now_us();
        const spdbwire::bytes end = spdbwire::build_run_end(
            peer_mac, my_mac, run_seq, t1, wall_ms(),
            static_cast<uint32_t>(opt.logs), frame_seq,
            static_cast<uint32_t>((t1 - t0) / 1000),
            static_cast<uint32_t>(opt.run_status));
        (void)link->send_frame(end.data(), end.size(), &err);
        fprintf(stderr, "[spdb-emu] run_seq=%u logs=%d frames=%u status=%d\n",
                run_seq, opt.logs, frame_seq, opt.run_status);

        if (opt.bye_after_end) {
            const spdbwire::bytes bye =
                spdbwire::build_bye(peer_mac, my_mac, 0,
                                    static_cast<uint16_t>(opt.run_status));
            (void)link->send_frame(bye.data(), bye.size(), &err);
            fprintf(stderr, "[spdb-emu] -> bye (after run_end)\n");
            break;
        }

        if (opt.once) {
            fprintf(stderr, "[spdb-emu] served=%d, exiting (--once)\n", served);
            break;
        }
    }

    fprintf(stderr, "[spdb-emu] done served=%d\n", served);
    return 0;
}
