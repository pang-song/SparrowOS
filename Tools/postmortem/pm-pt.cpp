/**
 * pm-pt.cpp —— stage 4 的全解端：把 PT 环里的包流解成 TSV + 摘要
 *
 * 契约：Docs/Postmortem/postmortem_automation_draft.md §3.5
 *   · 环是**环形**的：`tail_offset` 是硬件 OutputOffset（下一个写入点），
 *     不是"数据尾"。所以从 tail 处切两段拼接后再解 —— 直接从 0 解会把
 *     一半旧数据当新数据。
 *   · 无 PSB 的环先 `pt_pkt_sync_forward` 冷同步，不能直接判死。
 *   · 时间戳是粗粒度（MTC/TSC），换算 POSIX 要 CPUID 15H 比值 + note.t0 ——
 *     本工具只落原始 tick，不做换算（同 §3.5 第 4 条：只落原始值）。
 *   · **不做指令级重建**：那需要 x86 指令解码器（libipt 的 insn_decoder）。
 *     本工具给的是**包级**序列：TIP/TIP.PGE/TIP.PGD/FUP 的目标 IP、TNT、
 *     PIP(CR3)、TSC/MTC/CBR。够回答"panic 附近在哪些地址之间跳"，
 *     不够回答"从入口到 panic 走了哪条指令序列"。
 *
 * 输入的环来自 pm-dump 写的 facts.json —— 本工具不读 facts（宿主 C++ 没有
 * JSON 库），由 stage_4.py 拆好参数传进来：--ring <pa>:<bytes>:<tail>:<name>
 *
 * 用法：
 *   pm-pt <dump.vmcore> --out-dir <dir> [--elf kernel.elf]
 *         [--ring PA:SIZE:TAIL:NAME]... [--max-rows N] [--no-addr2line]
 *
 * 退出码：0 = 至少一个环出了解码结果（结论在 JSON/TSV 里）
 *         2 = 用法 / IO 失败
 */
#include <elf.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#ifdef HAVE_LIBIPT
#include <intel-pt.h>
#endif

namespace {

struct Load {
    uint64_t off, paddr, filesz;
};

struct RingSpec {
    uint64_t paddr = 0, bytes = 0;
    uint64_t tail = 0;
    std::string name;
};

bool pread_all(int fd, void* buf, size_t len, uint64_t off)
{
    uint8_t* p = static_cast<uint8_t*>(buf);
    while (len > 0) {
        const ssize_t n = ::pread(fd, p, len, static_cast<off_t>(off));
        if (n <= 0) return false;
        p += n;
        len -= static_cast<size_t>(n);
        off += static_cast<uint64_t>(n);
    }
    return true;
}

std::string jq(const std::string& v)
{
    std::string o = "\"";
    for (unsigned char c : v) {
        if (c == '"' || c == '\\') { o += '\\'; o += static_cast<char>(c); }
        else if (c == '\n') o += "\\n";
        else if (c < 0x20) { char b[8]; std::snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
        else o += static_cast<char>(c);
    }
    return o + "\"";
}

/**
 * IP 压缩还原（语义照抄 libipt 的 pt_last_ip：update_16/32/48 要和上一个 IP
 * 取或，sext_48 要符号扩展）。自己写而不是 include libipt 的 `pt_last_ip.h` ——
 * 那是它的私有头，装好之后拿不到；写错的代价用 ptdump --lastip 对账兜住。
 */
struct LastIp {
    bool valid = false;
    uint64_t ip = 0;
};

bool last_ip_update(LastIp& li, const struct pt_packet_ip& pip)
{
    switch (pip.ipc) {
    case pt_ipc_suppressed:
        li.valid = false;
        return true;
    case pt_ipc_update_16:
        if (!li.valid) { li.valid = true; li.ip = 0; }
        li.ip = (li.ip & ~0xFFFFull) | (pip.ip & 0xFFFFull);
        return true;
    case pt_ipc_update_32:
        if (!li.valid) { li.valid = true; li.ip = 0; }
        li.ip = (li.ip & ~0xFFFFFFFFull) | (pip.ip & 0xFFFFFFFFull);
        return true;
    case pt_ipc_update_48:
        if (!li.valid) { li.valid = true; li.ip = 0; }
        li.ip = (li.ip & ~0xFFFFFFFFFFFFull) | (pip.ip & 0xFFFFFFFFFFFFull);
        return true;
    case pt_ipc_sext_48: {
        const uint64_t raw = pip.ip & 0xFFFFFFFFFFFFull;
        li.ip = (raw & 0x800000000000ull) ? (raw | 0xFFFF000000000000ull) : raw;
        li.valid = true;
        return true;
    }
    case pt_ipc_full:
        li.ip = pip.ip;
        li.valid = true;
        return true;
    default:
        li.valid = false;
        return false;
    }
}

const char* pt_packet_name(enum pt_packet_type t)
{
    switch (t) {
    case ppt_psb: return "psb";
    case ppt_psbend: return "psbend";
    case ppt_pad: return "pad";
    case ppt_ovf: return "ovf";
    case ppt_stop: return "stop";
    case ppt_fup: return "fup";
    case ppt_tip: return "tip";
    case ppt_tip_pge: return "tip_pge";
    case ppt_tip_pgd: return "tip_pgd";
    case ppt_pip: return "pip";
    case ppt_tnt_8:
    case ppt_tnt_64: return "tnt";
    case ppt_mode: return "mode";
    case ppt_tsc: return "tsc";
    case ppt_cbr: return "cbr";
    case ppt_mtc: return "mtc";
    case ppt_cyc: return "cyc";
    case ppt_mnt: return "mnt";
    case ppt_ptw: return "ptw";
    case ppt_vmcs: return "vmcs";
    case ppt_unknown: return "unknown";
    case ppt_invalid: return "invalid";
    default: return "other";
    }
}

/* 用临时文件 + 一次性调用，避开 pipe 死锁 */
std::map<uint64_t, std::string> symbolize_file(const std::string& elf,
                                                const std::vector<uint64_t>& ips)
{
    std::map<uint64_t, std::string> out;
    if (elf.empty() || ips.empty()) return out;
    const std::string tmp = "/tmp/pm-pt-ips.txt";
    FILE* f = std::fopen(tmp.c_str(), "w");
    if (f == nullptr) return out;
    std::set<uint64_t> uniq(ips.begin(), ips.end());
    for (uint64_t ip : uniq) std::fprintf(f, "0x%016llx\n",
                                          static_cast<unsigned long long>(ip));
    std::fclose(f);

    const std::string cmd = "addr2line -f -e " + elf + " < " + tmp + " 2>/dev/null";
    FILE* p = popen(cmd.c_str(), "r");
    if (p == nullptr) return out;

    std::vector<uint64_t> order(uniq.begin(), uniq.end());
    char line[512];
    size_t i = 0;
    while (i < order.size() && std::fgets(line, sizeof(line), p) != nullptr) {
        std::string func(line);
        while (!func.empty() && (func.back() == '\n' || func.back() == '\r')) func.pop_back();
        if (std::fgets(line, sizeof(line), p) == nullptr) break;
        std::string loc(line);
        while (!loc.empty() && (loc.back() == '\n' || loc.back() == '\r')) loc.pop_back();
        out[order[i]] = func + " @ " + loc;
        ++i;
    }
    pclose(p);
    ::unlink(tmp.c_str());
    return out;
}

/* ── main ───────────────────────────────────────────────────────── */

} // namespace

int main(int argc, char** argv)
{
    const char* dump_path = nullptr;
    const char* elf_path = nullptr;
    const char* out_dir = nullptr;
    uint64_t max_rows = 200000;
    bool no_addr2line = false;
    std::vector<RingSpec> rings;

    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        auto need = [&](int n) -> bool {
            if (i + n >= argc) {
                std::fprintf(stderr, "pm-pt: %s 缺参数\n", a);
                return false;
            }
            return true;
        };
        if (std::strcmp(a, "--out-dir") == 0 && need(1)) out_dir = argv[++i];
        else if (std::strcmp(a, "--elf") == 0 && need(1)) elf_path = argv[++i];
        else if (std::strcmp(a, "--max-rows") == 0 && need(1))
            max_rows = std::strtoull(argv[++i], nullptr, 0);
        else if (std::strcmp(a, "--no-addr2line") == 0) no_addr2line = true;
        else if (std::strcmp(a, "--ring") == 0 && need(1)) {
            RingSpec r;
            char* s = argv[++i];
            r.paddr = std::strtoull(s, &s, 0);
            if (*s == ':') r.bytes = std::strtoull(s + 1, &s, 0);
            if (*s == ':') r.tail = std::strtoull(s + 1, &s, 0);
            if (*s == ':') r.name = s + 1;
            if (r.name.empty()) r.name = "ring" + std::to_string(rings.size());
            rings.push_back(r);
        } else if (a[0] != '-' && dump_path == nullptr) dump_path = a;
        else {
            std::fprintf(stderr, "pm-pt: 未知参数 %s\n", a);
            return 2;
        }
    }
    if (dump_path == nullptr || out_dir == nullptr || rings.empty()) {
        std::fprintf(stderr,
                     "用法: pm-pt <dump.vmcore> --out-dir DIR [--elf K] "
                     "[--ring PA:SIZE:TAIL:NAME]... [--max-rows N]\n");
        return 2;
    }
#ifndef HAVE_LIBIPT
    std::fprintf(stderr,
                 "pm-pt: 本二进制没接 libipt（构建时没找到 intel-pt.h / libipt）。\n"
                 "       配置时给 -DLIBIPT_ROOT=<libipt 源码/安装目录> 或环境变量 "
                 "LIBIPT_ROOT。\n");
    return 2;
#else
    const int fd = ::open(dump_path, O_RDONLY);
    if (fd < 0) {
        std::fprintf(stderr, "pm-pt: 打不开 %s\n", dump_path);
        return 2;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0) return 2;

    Elf64_Ehdr eh{};
    if (!pread_all(fd, &eh, sizeof(eh), 0) || std::memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0) {
        std::fprintf(stderr, "pm-pt: 不是 ELF\n");
        return 2;
    }
    std::vector<Elf64_Phdr> phs(eh.e_phnum);
    if (!pread_all(fd, phs.data(), phs.size() * sizeof(Elf64_Phdr), eh.e_phoff)) return 2;
    std::vector<Load> loads;
    for (const auto& ph : phs)
        if (ph.p_type == PT_LOAD) loads.push_back({ph.p_offset, ph.p_paddr, ph.p_filesz});

    auto read_pa = [&](uint64_t pa, void* buf, uint64_t len) {
        for (const auto& l : loads)
            if (pa >= l.paddr && pa + len <= l.paddr + l.filesz)
                return pread_all(fd, buf, len, l.off + (pa - l.paddr));
        return false;
    };

    // 目录
    std::string cmd = std::string("mkdir -p ") + out_dir + "/pt";
    if (std::system(cmd.c_str()) != 0) return 2;

    struct RingResult {
        std::string name;
        uint64_t pa = 0, bytes = 0, tail = 0;
        uint64_t packets = 0, ips = 0, psb = 0, ovf = 0, tsc = 0, mtc = 0, pip = 0;
        uint64_t rows = 0, truncated = 0;
        uint64_t tsc_first = 0, tsc_last = 0;
        std::string err;
    };
    std::vector<RingResult> results;
    std::vector<uint64_t> all_ips;

    for (const auto& r : rings) {
        RingResult rr;
        rr.name = r.name;
        rr.pa = r.paddr;
        rr.bytes = r.bytes;
        rr.tail = r.tail;
        results.push_back(rr);
        RingResult& out = results.back();

        if (r.bytes == 0 || r.bytes > (64ull << 20)) {
            out.err = "ring 大小不合理";
            continue;
        }
        std::vector<uint8_t> ring(r.bytes);
        if (!read_pa(r.paddr, ring.data(), r.bytes)) {
            out.err = "环不在 dump 的 PT_LOAD 里（PA 读不到）";
            continue;
        }
        // 环形拼接：tail 是下一个写入点，即最老数据的起点
        const uint64_t tail = r.tail % r.bytes;
        std::vector<uint8_t> buf;
        buf.reserve(r.bytes);
        buf.insert(buf.end(), ring.begin() + static_cast<ptrdiff_t>(tail), ring.end());
        buf.insert(buf.end(), ring.begin(), ring.begin() + static_cast<ptrdiff_t>(tail));

        struct pt_config cfg;
        std::memset(&cfg, 0, sizeof(cfg));
        pt_config_init(&cfg);
        cfg.begin = buf.data();
        cfg.end = buf.data() + buf.size();
        cfg.cpu.vendor = pcv_intel;

        struct pt_packet_decoder* dec = pt_pkt_alloc_decoder(&cfg);
        if (dec == nullptr) {
            out.err = "pt_pkt_alloc_decoder 失败";
            continue;
        }

        const std::string tsv = std::string(out_dir) + "/pt/" + out.name + ".tsv";
        FILE* fp = std::fopen(tsv.c_str(), "w");
        if (fp == nullptr) {
            pt_pkt_free_decoder(dec);
            out.err = "写不了 TSV";
            continue;
        }
        std::fprintf(fp, "# ring=%s pa=0x%llx bytes=%llu tail=%llu\n",
                     out.name.c_str(), static_cast<unsigned long long>(r.paddr),
                     static_cast<unsigned long long>(r.bytes),
                     static_cast<unsigned long long>(r.tail));
        std::fprintf(fp, "# 注意：tail 是硬件 OutputOffset（下一个写入点），"
                         "已按它切两段拼接后再解\n");
        std::fprintf(fp, "idx\toff\tkind\tip\ttsc\tmtc\tcr3\tcpu\n");

        // 冷同步到 PSB（无 PSB 的环不能直接判死，但会走到 -pte_eos）
        int err = pt_pkt_sync_forward(dec);
        if (err < 0 && err != -pte_eos) {
            out.err = "sync 失败: " + std::to_string(err);
            std::fclose(fp);
            pt_pkt_free_decoder(dec);
            continue;
        }
        uint64_t last_tsc = 0, last_mtc = 0, last_cr3 = 0;
        LastIp last_ip;
        for (;;) {
            struct pt_packet pkt;
            uint64_t off = 0;
            pt_pkt_get_offset(dec, &off);
            err = pt_pkt_next(dec, &pkt, sizeof(pkt));
            if (err == -pte_eos) break;
            if (err < 0) {
                out.err = "解包失败 @" + std::to_string(off) + " code=" +
                          std::to_string(err);
                break;
            }
            ++out.packets;
            const char* kind = pt_packet_name(pkt.type);
            uint64_t ip = 0;
            bool have_ip = false;
            switch (pkt.type) {
            case ppt_fup:
            case ppt_tip:
            case ppt_tip_pge:
            case ppt_tip_pgd:
                last_ip_update(last_ip, pkt.payload.ip);
                have_ip = last_ip.valid;
                ip = last_ip.ip;
                break;
            case ppt_tsc:
                last_tsc = pkt.payload.tsc.tsc;
                ++out.tsc;
                if (out.tsc_first == 0) out.tsc_first = last_tsc;
                out.tsc_last = last_tsc;
                break;
            case ppt_mtc:
                last_mtc = pkt.payload.mtc.ctc;
                ++out.mtc;
                break;
            case ppt_pip:
                last_cr3 = pkt.payload.pip.cr3;
                ++out.pip;
                break;
            case ppt_ovf: ++out.ovf; break;
            case ppt_psb: ++out.psb; break;
            default: break;
            }
            if (have_ip) {
                ++out.ips;
                all_ips.push_back(ip);
            }
            if (out.rows < max_rows) {
                if (have_ip)
                    std::fprintf(fp, "%llu\t%llu\t%s\t0x%016llx\t0x%llx\t%llu\t0x%llx\t%s\n",
                                 static_cast<unsigned long long>(out.rows),
                                 static_cast<unsigned long long>(off), kind,
                                 static_cast<unsigned long long>(ip),
                                 static_cast<unsigned long long>(last_tsc),
                                 static_cast<unsigned long long>(last_mtc),
                                 static_cast<unsigned long long>(last_cr3),
                                 out.name.c_str());
                else
                    std::fprintf(fp, "%llu\t%llu\t%s\t\t\t\t\t%s\n",
                                 static_cast<unsigned long long>(out.rows),
                                 static_cast<unsigned long long>(off), kind,
                                 out.name.c_str());
                ++out.rows;
            } else {
                ++out.truncated;
            }
        }
        std::fclose(fp);
        pt_pkt_free_decoder(dec);
    }

    // 符号化：一次 addr2line 批量（file:line + 函数名）
    std::map<uint64_t, std::string> syms;
    if (!no_addr2line && !elf_path) {
        // 没给 elf 就不做（不猜）
    }
    if (!no_addr2line && elf_path != nullptr) syms = symbolize_file(elf_path, all_ips);

    // 回填 sym 列：TSV 已经写完，这里把符号写进另一份索引，避免重写大文件
    if (!syms.empty()) {
        const std::string idx = std::string(out_dir) + "/pt/symbols.tsv";
        FILE* fp = std::fopen(idx.c_str(), "w");
        if (fp != nullptr) {
            std::fprintf(fp, "ip\tsymbol\n");
            for (const auto& kv : syms)
                std::fprintf(fp, "0x%016llx\t%s\n",
                             static_cast<unsigned long long>(kv.first), kv.second.c_str());
            std::fclose(fp);
        }
    }

    // 摘要
    const std::string sum = std::string(out_dir) + "/pt/summary.json";
    FILE* sf = std::fopen(sum.c_str(), "w");
    if (sf == nullptr) return 2;
    std::fprintf(sf, "{\n  \"tool\": \"pm-pt\", \"version\": \"0.1.0\",\n");
    std::fprintf(sf, "  \"libipt\": true,\n");
    std::fprintf(sf, "  \"scope\": \"packet-level（不做指令级重建）\",\n");
    std::fprintf(sf, "  \"symbols\": %s,\n", jq(syms.empty() ? "" : "pt/symbols.tsv").c_str());
    std::fprintf(sf, "  \"rings\": [\n");
    for (size_t i = 0; i < results.size(); ++i) {
        const auto& r = results[i];
        std::fprintf(sf,
                     "    {\"name\": %s, \"pa\": %llu, \"bytes\": %llu, \"tail\": %llu, "
                     "\"packets\": %llu, \"ips\": %llu, \"psb\": %llu, \"ovf\": %llu, "
                     "\"tsc\": %llu, \"mtc\": %llu, \"pip\": %llu, \"rows\": %llu, "
                     "\"truncated\": %llu, \"tsc_first\": %llu, \"tsc_last\": %llu, "
                     "\"err\": %s}%s\n",
                     jq(r.name).c_str(), static_cast<unsigned long long>(r.pa),
                     static_cast<unsigned long long>(r.bytes),
                     static_cast<unsigned long long>(r.tail),
                     static_cast<unsigned long long>(r.packets),
                     static_cast<unsigned long long>(r.ips),
                     static_cast<unsigned long long>(r.psb),
                     static_cast<unsigned long long>(r.ovf),
                     static_cast<unsigned long long>(r.tsc),
                     static_cast<unsigned long long>(r.mtc),
                     static_cast<unsigned long long>(r.pip),
                     static_cast<unsigned long long>(r.rows),
                     static_cast<unsigned long long>(r.truncated),
                     static_cast<unsigned long long>(r.tsc_first),
                     static_cast<unsigned long long>(r.tsc_last),
                     jq(r.err).c_str(), (i + 1 == results.size()) ? "" : ",");
    }
    std::fprintf(sf, "  ]\n}\n");
    std::fclose(sf);
    ::close(fd);

    bool any = false;
    for (const auto& r : results) {
        std::fprintf(stderr,
                     "pm-pt: %s packets=%llu ips=%llu psb=%llu rows=%llu%s%s\n",
                     r.name.c_str(), static_cast<unsigned long long>(r.packets),
                     static_cast<unsigned long long>(r.ips),
                     static_cast<unsigned long long>(r.psb),
                     static_cast<unsigned long long>(r.rows),
                     r.err.empty() ? "" : " err=", r.err.c_str());
        if (r.packets > 0) any = true;
    }
    return any ? 0 : 2;
#endif
}
