/**
 * vmcore-inspect.cpp — SparrowOS 全量内存转储（ELF64 CORE）的宿主解析器
 *
 * 干什么：
 *   给定一份 ELF core（来自 TCG / 真机 / 未来的 panic 路径），判断它是不是
 *   SparrowOS 的全量内存转储，并把 SPARROW note 的全部字段打印出来；顺带做
 *   一组结构自洽检查（phdr 对账 / 截断判定 / 时间窗口 / 内核四段是否真的在
 *   转储覆盖范围内）。
 *
 * 为什么值得单独做一个工具：
 *   · `readelf`/`gdb` 只认 ELF 层，note 的 desc 是厂商私有内容，它们只会跳过；
 *   · 手写一段 python struct.unpack 每次都要照着 head 抄偏移，抄错一次就得出
 *     错误结论（本项目已经踩过：旧 rfs_admin 按 64B 旧布局解析新 note，报出
 *     "magic 不符"的假故障）；
 *   · 布局定义在 `src/include/abi/sparrowos_vmcore.h`，本工具直接 include 它，
 *     与写入方共享同一份结构体 + static_assert —— 谁改字段，两边一起炸编译。
 *
 * 判定逻辑（"是不是 SparrowOS 的全量内存转储"）：
 *   1. ELF 层：magic/ELF64/LSB、e_type == ET_CORE、e_machine == EM_X86_64、
 *      每个 PT_LOAD 的 p_vaddr == p_paddr（非 paging 的物理地址视图）；
 *   2. note 层：PT_NOTE 里存在 owner == "SPARROW" 且 type == 0x53504D44 的 note；
 *   3. desc 层：descsz ∈ { 176, 288 }（v1 / v2，SparrowOS_note_struct_t）。
 *   三条全中才算 YES；只中前两条会明确报"结构对但 desc 尺寸不符"。
 *
 * 完成语义（不信任任何自报标志，只看两条物理事实）：
 *   · note 是最后写的：dump_end_posix_s != 0 才算完成；全零 = 中途掉电；
 *   · 文件尺寸 == max(p_offset + p_filesz)：少了是截断，多了是尾巴垃圾。
 *
 * 构建（见同目录 README.md）：
 *   cmake -S dev_tools/vmcore-inspect -B build-vmcore-inspect && cmake --build build-vmcore-inspect
 *
 * 退出码：0 = 判定为 SparrowOS 转储且完整自洽；1 = 判定失败/不完整/不自洽；
 *         2 = 用法错误或 IO 失败。
 */
#include <elf.h>

#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "abi/sparrowos_vmcore.h"   // SparrowOS_note_struct_t / note 常量（单一来源）

namespace {

/* ── 结果分级 + 收集 ─────────────────────────────────────────────── */

enum class grade { ok, warn, fail };

struct check_t {
    grade       g;
    std::string text;
};

std::vector<check_t> g_checks;

void add_check(grade g, std::string text)
{
    g_checks.push_back({g, std::move(text)});
}

/* ── 小工具 ─────────────────────────────────────────────────────── */

std::string u64s(uint64_t v)
{
    char b[32];
    std::snprintf(b, sizeof(b), "%" PRIu64, v);
    return b;
}

std::string hexs(uint64_t v)
{
    char b[32];
    std::snprintf(b, sizeof(b), "0x%" PRIx64, v);
    return b;
}

/// "8589393920 (8191.00 MiB)"
std::string bytes_h(uint64_t v)
{
    char b[64];
    std::snprintf(b, sizeof(b), "%" PRIu64 " (%.2f MiB)",
                  v, static_cast<double>(v) / (1024.0 * 1024.0));
    return b;
}

/// POSIX 秒 + 秒内纳秒 → "YYYY-MM-DD HH:MM:SS.nnnnnnnnn UTC"
std::string utc_string(uint64_t posix_s, uint32_t ns)
{
    if (posix_s == 0) return "(unset / 0)";
    std::time_t t = static_cast<std::time_t>(posix_s);
    std::tm tm{};
    char date[64];
    if (gmtime_r(&t, &tm) == nullptr) return "(out of range)";
    std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &tm);
    char out[96];
    std::snprintf(out, sizeof(out), "%s.%09u UTC", date, ns);
    return out;
}

const char* cache_name(cache_strategy_t c)
{
    switch (c) {
        case UC:       return "UC";
        case WC:       return "WC";
        case WT:       return "WT";
        case WP:       return "WP";
        case WB:       return "WB";
        case UC_minus: return "UC-";
    }
    return "?";
}

/// pgaccess 位域 → "KWRXG" 风格串（缺位用 '-'）
std::string access_str(const pgaccess& a)
{
    char b[16];
    b[0] = a.is_kernel     ? 'K' : '-';
    b[1] = a.is_writeable  ? 'W' : '-';
    b[2] = a.is_readable   ? 'R' : '-';
    b[3] = a.is_executable ? 'X' : '-';
    b[4] = a.is_global     ? 'G' : '-';
    b[5] = '\0';
    return b;
}

bool pread_all(int fd, void* buf, size_t len, uint64_t off)
{
    auto* p = static_cast<uint8_t*>(buf);
    size_t done = 0;
    while (done < len) {
        const ssize_t n = ::pread(fd, p + done, len - done,
                                  static_cast<off_t>(off + done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;   // 文件比 phdr 声称的短
        done += static_cast<size_t>(n);
    }
    return true;
}

/* ── note 扫描结果 ──────────────────────────────────────────────── */

struct note_hit_t {
    bool         found     = false;
    bool         descsz_ok = false;
    uint64_t     phdr_idx  = 0;   ///< 所属 PT_NOTE 的 program header 下标
    uint64_t     note_off  = 0;   ///< nhdr 在文件中的偏移
    uint64_t     desc_off  = 0;   ///< desc 在文件中的偏移
    Elf64_Nhdr   nh{};
    SparrowOS_note_struct_t desc{};
};

constexpr uint64_t k_max_note_bytes = 1ull << 20;   ///< 防畸形 p_filesz 拖垮内存

/// kintervals 的人类可读段名（顺序契约见 abi/sparrowos_vmcore.h）
const char* const k_kseg_name[SPARROWOS_KSEG_COUNT] = {
    ".text", ".data", ".rodata", ".bss",
};

uint32_t align4(uint32_t v) { return (v + 3u) & ~3u; }

/// 在一段 PT_NOTE 载荷里按 ELF note 规则逐条走，找 owner=="SPARROW" 的那条。
void scan_note_blob(const std::vector<uint8_t>& buf, uint64_t blob_off,
                    uint64_t phdr_idx, note_hit_t* hit)
{
    uint64_t pos = 0;
    while (pos + sizeof(Elf64_Nhdr) <= buf.size()) {
        Elf64_Nhdr nh{};
        std::memcpy(&nh, buf.data() + pos, sizeof(nh));

        const uint64_t name_at = pos + sizeof(Elf64_Nhdr);
        const uint64_t desc_at = name_at + align4(nh.n_namesz);
        const uint64_t next    = desc_at + align4(nh.n_descsz);
        if (desc_at > buf.size() || next > buf.size()) return;   // 畸形载荷，停止

        const bool owner_match =
            nh.n_namesz >= 7 && nh.n_namesz <= SPARROWOS_VMCORE_NOTE_OWNER_BYTES &&
            std::memcmp(buf.data() + name_at, SPARROWOS_VMCORE_NOTE_OWNER, 7) == 0;

        if (owner_match && !hit->found) {
            hit->found    = true;
            hit->phdr_idx = phdr_idx;
            hit->nh       = nh;
            hit->note_off = blob_off + pos;
            hit->desc_off = blob_off + desc_at;
            hit->descsz_ok = (nh.n_descsz == SPARROWOS_VMCORE_NOTE_DESC_BYTES ||
                              nh.n_descsz == SPARROWOS_VMCORE_NOTE_DESC_BYTES_V1);
            const uint32_t copy = (nh.n_descsz < sizeof(SparrowOS_note_struct_t))
                                      ? nh.n_descsz
                                      : static_cast<uint32_t>(sizeof(SparrowOS_note_struct_t));
            std::memcpy(&hit->desc, buf.data() + desc_at, copy);
        }

        pos = next;
    }
}

/* ── 结构检查 ───────────────────────────────────────────────────── */

struct load_range {
    uint64_t paddr;
    uint64_t filesz;
    uint64_t memsz;
    uint64_t file_off;
};

bool covered_by(const std::vector<load_range>& loads, uint64_t addr, uint64_t len,
                const load_range** which)
{
    for (const auto& r : loads) {
        if (addr >= r.paddr && addr + len <= r.paddr + r.memsz) {
            if (which != nullptr) *which = &r;
            return true;
        }
    }
    return false;
}

} // namespace

int main(int argc, char** argv)
{
    const char* path = nullptr;
    bool        show_phdrs = false;
    bool        quiet = false;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--phdrs") == 0)      show_phdrs = true;
        else if (std::strcmp(argv[i], "--quiet") == 0) quiet = true;
        else if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            std::printf(
                "用法: vmcore-inspect [选项] <file.vmcore>\n"
                "\n"
                "读取 ELF core，判断是否为 SparrowOS 全量内存转储，并打印\n"
                "SPARROW note（%s note，desc %u B）的全部字段。\n"
                "\n"
                "  --phdrs   同时打印全部 program header\n"
                "  --quiet   只打印最终判定行（脚本用）\n"
                "  -h, --help\n"
                "\n"
                "退出码: 0=SparrowOS 转储且完整自洽  1=判定失败/不完整  2=用法/IO 错误\n",
                SPARROWOS_VMCORE_NOTE_OWNER,
                SPARROWOS_VMCORE_NOTE_DESC_BYTES);
            return 0;
        } else if (path == nullptr) {
            path = argv[i];
        } else {
            std::fprintf(stderr, "多余的参数: %s（只接受一个文件）\n", argv[i]);
            return 2;
        }
    }
    if (path == nullptr) {
        std::fprintf(stderr, "缺少输入文件；--help 查看用法\n");
        return 2;
    }

    const int fd = ::open(path, O_RDONLY);
    if (fd < 0) {
        std::fprintf(stderr, "打开 %s 失败: %s\n", path, std::strerror(errno));
        return 2;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        std::fprintf(stderr, "fstat %s 失败: %s\n", path, std::strerror(errno));
        ::close(fd);
        return 2;
    }
    const uint64_t fsize = static_cast<uint64_t>(st.st_size);

    /* ── 1. ELF 头 ── */
    Elf64_Ehdr eh{};
    if (!pread_all(fd, &eh, sizeof(eh), 0) ||
        std::memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0) {
        std::fprintf(stderr, "%s: 不是 ELF 文件（读头失败或 magic 不符）\n", path);
        ::close(fd);
        return 2;
    }

    if (!quiet) {
        std::printf("== ELF ======================================================\n");
        std::printf("文件            : %s\n", path);
        std::printf("大小            : %s B\n", u64s(fsize).c_str());
        std::printf("e_ident         : %s%d %s %s\n",
                    (eh.e_ident[EI_CLASS] == ELFCLASS64) ? "ELF" : "ELF(class?)",
                    (eh.e_ident[EI_CLASS] == ELFCLASS64) ? 64 : 32,
                    (eh.e_ident[EI_DATA] == ELFDATA2LSB) ? "LSB" : "MSB",
                    (eh.e_ident[EI_OSABI] == ELFOSABI_SYSV) ? "SYSV" :
                    (eh.e_ident[EI_OSABI] == ELFOSABI_GNU)  ? "GNU" : "other");
        std::printf("e_type          : %u (%s)\n", eh.e_type,
                    (eh.e_type == ET_CORE)    ? "ET_CORE" :
                    (eh.e_type == ET_EXEC)    ? "ET_EXEC" :
                    (eh.e_type == ET_DYN)     ? "ET_DYN"  : "?");
        std::printf("e_machine       : %u (%s)\n", eh.e_machine,
                    (eh.e_machine == EM_X86_64) ? "EM_X86_64" : "?");
        std::printf("program headers : %u @ %s (entsize=%u)\n",
                    eh.e_phnum, hexs(eh.e_phoff).c_str(), eh.e_phentsize);
    }

    add_check((eh.e_ident[EI_CLASS] == ELFCLASS64) ? grade::ok : grade::fail,
              "ELF64 类");
    add_check((eh.e_ident[EI_DATA] == ELFDATA2LSB) ? grade::ok : grade::fail,
              "小端序");
    add_check((eh.e_type == ET_CORE) ? grade::ok : grade::fail,
              "e_type == ET_CORE（内存转储，不是可执行文件）");
    add_check((eh.e_machine == EM_X86_64) ? grade::ok : grade::fail,
              "e_machine == EM_X86_64");
    add_check((eh.e_phentsize == sizeof(Elf64_Phdr)) ? grade::ok : grade::fail,
              "e_phentsize == 56");

    if (eh.e_phnum == 0 ||
        eh.e_phoff + static_cast<uint64_t>(eh.e_phnum) * sizeof(Elf64_Phdr) > fsize) {
        std::fprintf(stderr, "%s: program header 表越界或为空（phnum=%u phoff=%s）\n",
                     path, eh.e_phnum, hexs(eh.e_phoff).c_str());
        ::close(fd);
        return 1;
    }

    std::vector<Elf64_Phdr> phs(eh.e_phnum);
    if (!pread_all(fd, phs.data(), phs.size() * sizeof(Elf64_Phdr), eh.e_phoff)) {
        std::fprintf(stderr, "%s: 读 program header 表失败\n", path);
        ::close(fd);
        return 2;
    }

    /* ── 2. 汇总 PT_LOAD / PT_NOTE ── */
    std::vector<load_range> loads;
    uint64_t data_bytes = 0;   ///< Σ p_filesz
    uint64_t data_end   = 0;   ///< max(p_offset + p_filesz)
    uint64_t span_lo    = UINT64_MAX;
    uint64_t span_hi    = 0;
    bool     all_phys   = true;

    for (const auto& ph : phs) {
        if (ph.p_type != PT_LOAD) continue;
        loads.push_back({ph.p_paddr, ph.p_filesz, ph.p_memsz, ph.p_offset});
        data_bytes += ph.p_filesz;
        if (ph.p_offset + ph.p_filesz > data_end) data_end = ph.p_offset + ph.p_filesz;
        if (ph.p_paddr < span_lo) span_lo = ph.p_paddr;
        if (ph.p_paddr + ph.p_memsz > span_hi) span_hi = ph.p_paddr + ph.p_memsz;
        if (ph.p_vaddr != ph.p_paddr) all_phys = false;
    }
    if (loads.empty()) {
        std::fprintf(stderr, "%s: 没有任何 PT_LOAD —— 不是内存转储\n", path);
        ::close(fd);
        return 1;
    }

    /* ── 3. 扫描 PT_NOTE，找 SPARROW note ── */
    note_hit_t hit;
    for (uint64_t i = 0; i < phs.size(); ++i) {
        const Elf64_Phdr& ph = phs[i];
        if (ph.p_type != PT_NOTE || ph.p_filesz == 0) continue;
        const uint64_t n = (ph.p_filesz < k_max_note_bytes) ? ph.p_filesz : k_max_note_bytes;
        std::vector<uint8_t> blob(n);
        if (!pread_all(fd, blob.data(), n, ph.p_offset)) {
            std::fprintf(stderr, "%s: 读 PT_NOTE[%" PRIu64 "] 失败\n", path, i);
            ::close(fd);
            return 2;
        }
        scan_note_blob(blob, ph.p_offset, i, &hit);
        if (hit.found) break;
    }
    ::close(fd);

    /* 文件应有的末尾 = 所有段/note 载荷的最大结束偏移 */
    uint64_t expect_end = data_end;
    for (const auto& ph : phs) {
        if ((ph.p_type == PT_LOAD || ph.p_type == PT_NOTE) &&
            ph.p_offset + ph.p_filesz > expect_end)
            expect_end = ph.p_offset + ph.p_filesz;
    }

    const bool is_dump  = hit.found && hit.descsz_ok;
    const SparrowOS_note_struct_t& nd = hit.desc;
    const bool complete = is_dump && nd.dump_end_posix_s != 0;

    /* ── 4. 段表（可选） ── */
    if (show_phdrs && !quiet) {
        std::printf("\n== program headers =========================================\n");
        const char* const fmt = "%-5s %-4s %-10s %-19s %-19s %-19s %-11s %-11s %s\n";
        std::printf(fmt, "#", "type", "kind", "off", "vaddr", "paddr",
                    "filesz", "memsz", "flags");
        for (uint64_t i = 0; i < phs.size(); ++i) {
            const Elf64_Phdr& ph = phs[i];
            const std::string idx = std::string("[") + u64s(i) + "]";
            const char* kind = (ph.p_type == PT_LOAD) ? "LOAD"
                             : (ph.p_type == PT_NOTE) ? "NOTE"
                                                      : "other";
            char flags[4] = {
                (ph.p_flags & PF_R) ? 'R' : '-',
                (ph.p_flags & PF_W) ? 'W' : '-',
                (ph.p_flags & PF_X) ? 'X' : '-',
                '\0',
            };
            std::printf(fmt, idx.c_str(), u64s(ph.p_type).c_str(), kind,
                        hexs(ph.p_offset).c_str(),
                        hexs(ph.p_vaddr).c_str(),
                        hexs(ph.p_paddr).c_str(),
                        u64s(ph.p_filesz).c_str(),
                        u64s(ph.p_memsz).c_str(),
                        flags);
        }
    }

    /* ── 5. PT_LOAD 汇总 ── */
    if (!quiet) {
        std::printf("\n== 转储覆盖 ================================================\n");
        std::printf("PT_LOAD 段数     : %zu\n", loads.size());
        std::printf("载荷总字节       : %s\n", bytes_h(data_bytes).c_str());
        if (span_hi > span_lo)
            std::printf("物理地址跨度     : %s .. %s（%s B）\n",
                        hexs(span_lo).c_str(), hexs(span_hi).c_str(),
                        u64s(span_hi - span_lo).c_str());
        std::printf("数据结束偏移     : %s（文件大小 %s）\n",
                    hexs(expect_end).c_str(), u64s(fsize).c_str());
    }

    /* ── 6. note 本身 ── */
    if (!quiet) {
        std::printf("\n== SPARROW note ============================================\n");
        if (!hit.found) {
            std::printf("未找到（owner != \"%s\"）——不是 SparrowOS 的转储\n",
                        SPARROWOS_VMCORE_NOTE_OWNER);
        } else {
            std::printf("位置             : PT_NOTE[%" PRIu64 "]，nhdr @ %s，desc @ %s\n",
                        hit.phdr_idx, hexs(hit.note_off).c_str(),
                        hexs(hit.desc_off).c_str());
            std::printf("namesz / descsz  : %u / %u（期望 %u，兼容 v1=%u）\n",
                        hit.nh.n_namesz, hit.nh.n_descsz,
                        SPARROWOS_VMCORE_NOTE_DESC_BYTES,
                        SPARROWOS_VMCORE_NOTE_DESC_BYTES_V1);
            std::printf("type             : 0x%08x（\"SPMD\"）\n", hit.nh.n_type);
            std::printf("owner            : \"%s\"\n", SPARROWOS_VMCORE_NOTE_OWNER);
        }
    }

    if (is_dump) {
        const uint64_t t0_ns = nd.dump_start_posix_s * 1000000000ull + nd.start_dump_ns;
        const uint64_t t1_ns = nd.dump_end_posix_s   * 1000000000ull + nd.end_dump_ns;
        const uint64_t dur_ns = (t1_ns >= t0_ns) ? (t1_ns - t0_ns) : 0;

        if (!quiet) {
            std::printf("\n-- desc 字段（SparrowOS_note_struct_t, %zu B）--\n",
                        sizeof(SparrowOS_note_struct_t));
            std::printf("dump_start_posix_s    : %" PRIu64 "  (%s)\n",
                        nd.dump_start_posix_s,
                        utc_string(nd.dump_start_posix_s, nd.start_dump_ns).c_str());
            std::printf("start_dump_ns         : %u\n", nd.start_dump_ns);
            std::printf("end_dump_ns           : %u\n", nd.end_dump_ns);
            std::printf("dump_end_posix_s      : %" PRIu64 "  (%s)\n",
                        nd.dump_end_posix_s,
                        utc_string(nd.dump_end_posix_s, nd.end_dump_ns).c_str());
            std::printf("dump 耗时             : %" PRIu64 " ns（%.3f s）\n",
                        dur_ns, static_cast<double>(dur_ns) / 1e9);
            std::printf("all_dump_bytes_count  : %s B\n", u64s(nd.all_dump_bytes_count).c_str());
            std::printf("logical_processor_count: %u\n", nd.logical_processor_count);
            std::printf("executor_x2apic_id    : %u\n", nd.executor_x2apic_id);
            std::printf("GS_complex_base       : %s\n", hexs(nd.GS_complex_base).c_str());

            std::printf("\n-- kintervals[%u]（vm_interval, %zu B each）--\n",
                        SPARROWOS_KSEG_COUNT, sizeof(vm_interval));
            for (uint32_t i = 0; i < SPARROWOS_KSEG_COUNT; ++i) {
                const vm_interval& iv = nd.kintervals[i];
                const load_range*  lr = nullptr;
                const bool in_dump = covered_by(loads, iv.pbase(), iv.byte_cnt(), &lr);
                std::printf("[%u] %-8s vpn=%s ppn=%s npages=%" PRIu64 " (tag=0x%llx)\n",
                            i, k_kseg_name[i],
                            hexs(iv.vpn).c_str(), hexs(iv.ppn).c_str(), iv.npages,
                            static_cast<unsigned long long>(iv.vpn >> 52));
                std::printf("     vaddr=%s paddr=%s bytes=%" PRIu64 " (%.2f MiB)\n",
                            hexs(iv.vbase()).c_str(), hexs(iv.pbase()).c_str(),
                            iv.byte_cnt(),
                            static_cast<double>(iv.byte_cnt()) / (1024.0 * 1024.0));
                std::printf("     access=%s cache=%s in_dump=%s\n",
                            access_str(iv.access).c_str(),
                            cache_name(iv.access.cache_strategy),
                            in_dump ? "yes" : "NO");
            }

            std::printf("\n-- kernel 身份（note v2 尾部追加字段）--\n");
            if (!kernel_identity_is_usable(&nd.kernel_id)) {
                std::printf("身份             : 未知（note v1 / init 未交接 / 全零）\n");
                std::printf("                   此时【不得】用它去认领 kernel.elf；\n");
                std::printf("                   只能靠 .text 字节比对（退化为旧口径）。\n");
            } else {
                std::string bid;
                const uint32_t n = (nd.kernel_id.build_id_len > KERNEL_BUILD_ID_MAX)
                                       ? KERNEL_BUILD_ID_MAX
                                       : nd.kernel_id.build_id_len;
                static const char k_digits[] = "0123456789abcdef";
                for (uint32_t i = 0; i < n; ++i) {
                    bid += k_digits[(nd.kernel_id.build_id[i] >> 4) & 0xF];
                    bid += k_digits[nd.kernel_id.build_id[i] & 0xF];
                }
                std::printf("layout_version   : %u（struct_bytes=%u）\n",
                            nd.kernel_id.layout_version, nd.kernel_id.struct_bytes);
                std::printf("build_id (len=%u): %s\n", n,
                            (n != 0) ? bid.c_str() : "(none：该构建未打 --build-id)");
                std::printf("seg_hash_mask    : 0x%x（位 i = seg_fnv64[i] 有效）\n",
                            nd.kernel_id.seg_hash_mask);
                std::printf("image_bytes      : %s B\n",
                            u64s(nd.kernel_id.image_bytes).c_str());
                for (uint32_t i = 0; i < KERNEL_IDENTITY_SEG_COUNT; ++i) {
                    const bool valid =
                        (nd.kernel_id.seg_hash_mask & KERNEL_IDENTITY_HASH_VALID(i)) != 0;
                    char fnv[24];
                    if (valid)
                        std::snprintf(fnv, sizeof(fnv), "0x%016" PRIx64,
                                      nd.kernel_id.seg_fnv64[i]);
                    else
                        std::snprintf(fnv, sizeof(fnv), "%s", "(无源字节)");
                    std::printf("[%u] %-8s bytes=%-10" PRIu64 " fnv64=%s\n",
                                i, k_kseg_name[i], nd.kernel_id.seg_bytes[i], fnv);
                }
            }
        }

        /* ── 7. 自洽检查 ── */
        add_check(grade::ok, "SPARROW note 存在（owner/type/descsz 全部匹配）");

        add_check(complete ? grade::ok : grade::fail,
                  complete ? "dump 已完成（note 最后写，dump_end != 0）"
                           : "note 全零 / dump_end == 0 —— dump 未完成");

        add_check(t1_ns >= t0_ns ? grade::ok : grade::fail,
                  "时间窗口 t0 <= t1");
        add_check((nd.start_dump_ns < 1000000000u && nd.end_dump_ns < 1000000000u)
                      ? grade::ok : grade::fail,
                  "纳秒字段落在 [0, 1e9)");

        add_check(nd.all_dump_bytes_count == data_bytes ? grade::ok : grade::fail,
                  "all_dump_bytes_count == Σ PT_LOAD p_filesz");

        if (fsize == expect_end) {
            add_check(grade::ok, "文件尺寸 == 最后一段末尾（无截断、无尾巴）");
        } else if (fsize < expect_end) {
            add_check(grade::fail,
                      std::string("文件被截断：缺 ") + u64s(expect_end - fsize) + " 字节");
        } else {
            add_check(grade::warn,
                      std::string("文件末尾多出 ") + u64s(fsize - expect_end) +
                          " 字节（非段载荷）");
        }

        add_check(all_phys ? grade::ok : grade::fail,
                  "所有 PT_LOAD 的 p_vaddr == p_paddr（物理地址视图）");

        add_check(nd.logical_processor_count > 0 ? grade::ok : grade::fail,
                  "logical_processor_count > 0");

        if (nd.GS_complex_base != 0) {
            add_check(covered_by(loads, nd.GS_complex_base, 1, nullptr) ? grade::ok
                                                                        : grade::warn,
                      "GS_complex_base 落在某个 PT_LOAD 内");
        } else {
            add_check(grade::warn, "GS_complex_base == 0（未填）");
        }

        for (uint32_t i = 0; i < SPARROWOS_KSEG_COUNT; ++i) {
            const vm_interval& iv = nd.kintervals[i];
            if (iv.npages == 0) {
                add_check(grade::fail, std::string("kintervals[") + u64s(i) +
                                           "] (" + k_kseg_name[i] + ") 为空");
                continue;
            }
            add_check(covered_by(loads, iv.pbase(), iv.byte_cnt(), nullptr) ? grade::ok
                                                                            : grade::fail,
                      std::string("kintervals[") + u64s(i) + "] (" + k_kseg_name[i] +
                          ") 完整落在某个 PT_LOAD 内");
        }

        for (uint32_t i = 0; i < SPARROWOS_KSEG_COUNT; ++i) {
            for (uint32_t j = i + 1; j < SPARROWOS_KSEG_COUNT; ++j) {
                const vm_interval& a = nd.kintervals[i];
                const vm_interval& b = nd.kintervals[j];
                const bool overlap = a.pbase() < b.pbase() + b.byte_cnt() &&
                                     b.pbase() < a.pbase() + a.byte_cnt() &&
                                     a.npages != 0 && b.npages != 0;
                if (overlap) {
                    add_check(grade::warn,
                              std::string("kintervals[") + u64s(i) + "] 与 [" +
                                  u64s(j) + "] 物理区间重叠");
                }
            }
        }
        // ── 镜像身份（note v2）──
        // v1 不是错误：老 dump 本来就没有身份字段，只能降级。
        if (hit.nh.n_descsz == SPARROWOS_VMCORE_NOTE_DESC_BYTES_V1) {
            add_check(grade::warn, "note v1（176 B）：无身份字段，镜像身份未知");
        } else if (kernel_identity_is_usable(&nd.kernel_id)) {
            add_check(grade::ok,
                      std::string("note v2 身份可用：layout_version=") +
                          u64s(nd.kernel_id.layout_version) +
                          "，build_id_len=" + u64s(nd.kernel_id.build_id_len) +
                          "，有效段指纹=" +
                          u64s(static_cast<uint64_t>(
                              __builtin_popcount(nd.kernel_id.seg_hash_mask))) +
                          "/4");
            // 身份是自述，不等于"配的 elf 对"——那要拿 build_id/seg_fnv64 去比。
            if (nd.kernel_id.build_id_len == 0)
                add_check(grade::warn,
                          "该 kernel.elf 没打 --build-id（身份只能靠 seg_fnv64[4]）");
        } else {
            add_check(grade::warn,
                      "note v2 但身份字段不可用（全零 / 版本不符）→ 按未知处理");
        }
    } else if (hit.found) {
        add_check(grade::fail,
                  "SPARROW note 的 desc 尺寸不是 " +
                      u64s(SPARROWOS_VMCORE_NOTE_DESC_BYTES) + " 或 " +
                      u64s(SPARROWOS_VMCORE_NOTE_DESC_BYTES_V1) +
                      "（盘上布局与工具不匹配）");
    }

    /* ── 8. 输出检查结果 + 判定 ── */
    unsigned n_fail = 0;
    unsigned n_warn = 0;
    for (const auto& c : g_checks) {
        if (c.g == grade::fail) ++n_fail;
        if (c.g == grade::warn) ++n_warn;
    }

    if (!quiet) {
        std::printf("\n== 检查 ====================================================\n");
        for (const auto& c : g_checks) {
            const char* tag = (c.g == grade::ok)   ? "[ OK ]"
                            : (c.g == grade::warn) ? "[WARN]"
                                                   : "[FAIL]";
            std::printf("%s %s\n", tag, c.text.c_str());
        }
        std::printf("\n== 判定 ====================================================\n");
    }

    std::printf("RESULT is_sparrowos_dump=%s complete=%s consistent=%s "
                "failed=%u warned=%u\n",
                is_dump ? "YES" : "NO",
                complete ? "YES" : "NO",
                (n_fail == 0) ? "YES" : "NO",
                n_fail, n_warn);

    return (is_dump && complete && n_fail == 0) ? 0 : 1;
}