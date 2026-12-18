/**
 * pm-dump.cpp — 转储事实读取器（postmortem stage 0/2/3 的输入层）
 *
 * 契约：Docs/Postmortem/postmortem_automation_draft.md §2/§3/§4
 *   · 只产出**事实 + 指纹**，不下因果结论（结论区留给 stage_*.py 与人）；
 *   · 盘上布局只认 src/include/abi/ 下的头 —— 与写入方共用同一份结构体与
 *     static_assert，改字段两边一起编译期炸，不存在"工具忘了跟"。
 *   · 不解析 CPU 寄存器、不做符号化、不建虚拟视图：那是 stage 1/3 与 gdb 的活。
 *
 * 用法：
 *   pm-dump <dump.vmcore> [--elf kernel.elf] [--json facts.json] [--quiet]
 *
 *   --elf    给一份候选 kernel.elf。给了才做镜像身份对账（§4）：
 *            build_id（PT_NOTE 里的 NT_GNU_BUILD_ID）+ 四段源字节 FNV-1a，
 *            v1 老 dump（note 176 B）则退化为"用 dump 里的字节现算再比"。
 *   --json   输出路径；缺省写 stdout。
 *   --print-layout  不读输入，打印 each_cpu_sched_cmplx / task 的编译期布局
 *                   （size 与关键字段偏移）给宿主脚本用 —— 见 main 开头注释。
 *
 * 退出码：0 = facts 已写出（判定结论在 JSON 里，不在退出码里）；
 *         2 = 用法错误 / 打不开输入 / 连 ELF 头都读不出来。
 *
 * 为什么退出码不承担判定：stage 之间只通过 JSON 通信，一个阶段失败要能让
 * 其余阶段照跑（§1 硬约束 2）。"这不是 SparrowOS 转储"是**结论**，不是崩溃。
 */
#include <elf.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "abi/kernel_identity.h"
#include "abi/panic_v2.h"      // panic_bbs_t（stage 2：谁吹的哨）
#include "abi/sparrowos_vmcore.h"
#include "boot/panic_v2.h"     // panic_cpu_slot / PANIC_SLOT_*
#include "arch/x86_64/intel_processor_trace.h"  // pt_blackbox / pt_ctl 位域
#include "arch/x86_64/abi/GS_complex.h"         // gs_complex_t / 硬件栈布局
#include "Scheduler/task.h"                     // task（public 字段的布局）
// 每核 running 的宿主（收归跳 1 起）：g_each_cpu_sched_cmplx 是**运行期指针**，
// .bss 里只存 8 字节、值 = FPA 分配的数组基址 —— 与写入方同一份头，offsetof /
// sizeof 直接取编译期布局，不硬编码偏移（契约：盘上布局只认 src/include 下的头）。
#include "Scheduler/each_cpu_sched_cmplx.h"     // g_each_cpu_sched_cmplx / running 布局
#include "memory/AddresSpace.h"                 // kspace_vm_table / kernel_vm_desc
#include "memory/memory_base.h"                 // vm_interval

namespace {

/* ── 小工具 ─────────────────────────────────────────────────────── */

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

std::string hex(const uint8_t* p, size_t n)
{
    static const char k[] = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) {
        s.push_back(k[p[i] >> 4]);
        s.push_back(k[p[i] & 0xF]);
    }
    return s;
}

std::string u64s(uint64_t v) { return std::to_string(v); }

/* ── 极简 JSON 输出器（无第三方依赖） ──────────────────────────── */

std::string jq(const std::string& v)
{
    std::string o = "\"";
    for (unsigned char c : v) {
        switch (c) {
        case '"':  o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n";  break;
        case '\r': o += "\\r";  break;
        case '\t': o += "\\t";  break;
        default:
            if (c < 0x20) {
                char b[8];
                std::snprintf(b, sizeof(b), "\\u%04x", c);
                o += b;
            } else {
                o += static_cast<char>(c);
            }
        }
    }
    o += "\"";
    return o;
}

class JBuf {
public:
    std::string b;
    std::vector<char> first{1};

    void pre()
    {
        if (!first.back()) b += ',';
        first.back() = 0;
    }
    void kstr(const char* k, const std::string& v) { pre(); b += jq(k) + ":" + jq(v); }
    void kraw(const char* k, const std::string& v) { pre(); b += jq(k) + ":" + v; }
    void ku64(const char* k, uint64_t v) { pre(); b += jq(k) + ":" + std::to_string(v); }
    void ki64(const char* k, int64_t v) { pre(); b += jq(k) + ":" + std::to_string(v); }
    void kbool(const char* k, bool v) { pre(); b += jq(k) + ":" + (v ? "true" : "false"); }
    void knull(const char* k) { pre(); b += jq(k) + ":null"; }
    void kobj(const char* k) { pre(); b += jq(k) + ":{"; first.push_back(1); }
    void karr(const char* k) { pre(); b += jq(k) + ":["; first.push_back(1); }
    void close_obj() { b += '}'; first.pop_back(); }
    void close_arr() { b += ']'; first.pop_back(); }
    void elem(const std::string& v) { pre(); b += v; }
    void elem_str(const std::string& v) { pre(); b += jq(v); }
    /// 数组元素是个对象：先 pre()（父容器记逗号），再开新一层。
    void elem_obj() { pre(); b += '{'; first.push_back(1); }
};

/* ── 转储侧 ─────────────────────────────────────────────────────── */

struct Load {
    uint64_t off, vaddr, paddr, filesz, memsz;
};

struct Dump {
    int fd = -1;
    uint64_t size = 0;
    std::vector<Load> loads;
    std::vector<std::pair<uint64_t, uint64_t>> note_ranges; ///< PT_NOTE: (off, filesz)

    /// 物理地址区间 → 文件偏移。PA 视图是 dump 的唯一视角（p_vaddr == p_paddr）。
    bool pa_to_off(uint64_t pa, uint64_t len, uint64_t* off) const
    {
        for (const auto& l : loads) {
            if (pa >= l.paddr && pa + len <= l.paddr + l.filesz) {
                *off = l.off + (pa - l.paddr);
                return true;
            }
        }
        return false;
    }
    bool read_pa(uint64_t pa, void* dst, uint64_t len) const
    {
        uint64_t off = 0;
        if (!pa_to_off(pa, len, &off)) return false;
        return pread_all(fd, dst, len, off);
    }
    /// 虚拟地址 → PA：只能靠 note 的四段（kintervals）贴图，不做页表行走。
    bool va_to_pa(const SparrowOS_note_struct_t& n, uint64_t va, uint64_t* pa) const
    {
        for (uint32_t i = 0; i < SPARROWOS_KSEG_COUNT; ++i) {
            const uint64_t vb = n.kintervals[i].vbase();
            const uint64_t bytes = n.kintervals[i].byte_cnt();
            if (bytes != 0 && va >= vb && va < vb + bytes) {
                *pa = n.kintervals[i].pbase() + (va - vb);
                return true;
            }
        }
        return false;
    }
    /// 读内核 VA（要求整段落在同一个 kinterval 里 —— 跨段读一律当"不可读"）。
    bool read_kva(const SparrowOS_note_struct_t& n, uint64_t va, void* dst, uint64_t len) const
    {
        for (uint32_t i = 0; i < SPARROWOS_KSEG_COUNT; ++i) {
            const uint64_t vb = n.kintervals[i].vbase();
            const uint64_t bytes = n.kintervals[i].byte_cnt();
            if (bytes != 0 && va >= vb && va + len <= vb + bytes) {
                return read_pa(n.kintervals[i].pbase() + (va - vb), dst, len);
            }
        }
        return false;
    }
    /// 单页翻译：根 = kspace_up_half（扁平 PDPTE，17 位索引，1 GiB 粒度）。
    bool walk_page(uint64_t pdpt_pa, uint64_t va, uint64_t* pa) const
    {
        if (pdpt_pa == 0 || va < 0xFFFF800000000000ULL) return false;
        const uint64_t idx = (va - 0xFFFF800000000000ULL) >> 30;
        if (idx >= (256ull * 512)) return false;
        uint64_t e = 0;
        if (!read_pa(pdpt_pa + idx * 8, &e, 8) || (e & 1) == 0) return false;
        if (e & 0x80) { // 1 GiB
            *pa = (e & 0x000fffffc0000000ULL) | (va & 0x3FFFFFFFULL);
            return true;
        }
        const uint64_t pd = e & 0x000ffffffffff000ULL;
        const uint64_t di = (va >> 21) & 0x1FF;
        if (!read_pa(pd + di * 8, &e, 8) || (e & 1) == 0) return false;
        if (e & 0x80) { // 2 MiB
            const uint64_t large = (e & 0x000fffffffe00000ULL) | (va & 0x1FFFFFULL);
            // 2 MiB 页的 PA 是 2 MiB 对齐的，dump 的段也按 2 MiB 对齐 → 直接读。
            *pa = large;
            return true;
        }
        const uint64_t pt = e & 0x000ffffffffff000ULL;
        const uint64_t ti = (va >> 12) & 0x1FF;
        if (!read_pa(pt + ti * 8, &e, 8) || (e & 1) == 0) return false;
        *pa = (e & 0x000ffffffffff000ULL) | (va & 0xFFFULL);
        return true;
    }
    /// 读任意内核 VA：先查四段（快），再走页表（堆 / 栈 / 槽位都在这里）。
    /// 走表失败就如实返回 false —— 不猜、不跨段拼。
    bool read_va(const SparrowOS_note_struct_t& n, uint64_t pdpt_pa, uint64_t va,
                 void* dst, uint64_t len) const
    {
        if (len == 0) return true;
        if (read_kva(n, va, dst, len)) return true;
        if (pdpt_pa == 0) return false;
        // 逐页：一页的 PA 可能是任意物理帧，不能假设连续。
        uint8_t* out = static_cast<uint8_t*>(dst);
        uint64_t done = 0;
        while (done < len) {
            uint64_t pa = 0;
            if (!walk_page(pdpt_pa, va + done, &pa)) return false;
            const uint64_t in_page = 4096 - ((va + done) & 0xFFF);
            const uint64_t chunk = std::min<uint64_t>(in_page, len - done);
            if (!read_pa(pa, out + done, chunk)) return false;
            done += chunk;
        }
        return true;
    }
};

struct Check {
    std::string id;
    std::string grade; ///< ok / warn / fail
    std::string text;
};

void add_check(std::vector<Check>& v, const char* id, bool ok, std::string text,
               bool warn_only = false)
{
    v.push_back({id, ok ? "ok" : (warn_only ? "warn" : "fail"), std::move(text)});
}

/* ── note ───────────────────────────────────────────────────────── */

struct NoteHit {
    bool found = false;
    bool descsz_ok = false;
    uint64_t note_off = 0;
    uint64_t desc_off = 0;
    Elf64_Nhdr nh{};
    SparrowOS_note_struct_t desc{};
};

uint32_t align4(uint32_t v) { return (v + 3u) & ~3u; }

void scan_note_blob(const std::vector<uint8_t>& buf, uint64_t blob_off, NoteHit* hit)
{
    uint64_t pos = 0;
    while (pos + sizeof(Elf64_Nhdr) <= buf.size()) {
        Elf64_Nhdr nh{};
        std::memcpy(&nh, buf.data() + pos, sizeof(nh));
        const uint64_t name_at = pos + sizeof(Elf64_Nhdr);
        const uint64_t desc_at = name_at + align4(nh.n_namesz);
        const uint64_t next = desc_at + align4(nh.n_descsz);
        if (desc_at > buf.size() || next > buf.size()) return;

        const bool owner_match =
            nh.n_namesz >= 7 && nh.n_namesz <= SPARROWOS_VMCORE_NOTE_OWNER_BYTES &&
            std::memcmp(buf.data() + name_at, SPARROWOS_VMCORE_NOTE_OWNER, 7) == 0;

        if (owner_match && !hit->found) {
            hit->found = true;
            hit->nh = nh;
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

/* ── 候选 kernel.elf ────────────────────────────────────────────── */

struct ElfSec {
    std::string name;
    uint32_t type = 0;
    uint64_t addr = 0, off = 0, size = 0;
};

struct ElfInfo {
    bool ok = false;
    std::string why;
    uint64_t size = 0;
    uint8_t build_id[KERNEL_BUILD_ID_MAX]{};
    uint32_t build_id_len = 0;
    std::map<std::string, ElfSec> secs;
    std::map<std::string, uint64_t> syms;   ///< 名字 → st_value（VA）
    uint64_t seg_fnv64[KERNEL_IDENTITY_SEG_COUNT]{};
    uint64_t seg_bytes[KERNEL_IDENTITY_SEG_COUNT]{};
    uint32_t seg_hash_mask = 0;
};

/// note 的 descsz 就是版本号；v1 没有身份字段。
bool note_identity_usable(const NoteHit& hit)
{
    return hit.found && hit.descsz_ok &&
           kernel_identity_is_usable(&hit.desc.kernel_id) &&
           hit.desc.kernel_id.build_id_len != 0;
}

/* ── 四段源字节 FNV（与 init phase_3a 同一算法、同一取段规则） ──── */

struct KSegSpec {
    const char* name;
    bool prefix;
    uint32_t kseg;
};

constexpr KSegSpec k_kseg_spec[SPARROWOS_KSEG_COUNT] = {
    {".text", true, SPARROWOS_KSEG_TEXT},
    {".data", false, SPARROWOS_KSEG_DATA},
    {".rodata", false, SPARROWOS_KSEG_RODATA},
    {".bss", false, SPARROWOS_KSEG_BSS},
};

uint64_t fnv_update(uint64_t h, const uint8_t* p, size_t n)
{
    constexpr uint64_t kPrime = 0x100000001b3ULL;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= kPrime;
    }
    return h;
}

constexpr uint64_t k_fnv_offset = 0xcbf29ce484222325ULL;

uint64_t fnv_file_range(int fd, uint64_t off, uint64_t len)
{
    static uint8_t buf[1 << 20];
    uint64_t h = k_fnv_offset;
    while (len > 0) {
        const size_t n = static_cast<size_t>(len > sizeof(buf) ? sizeof(buf) : len);
        if (!pread_all(fd, buf, n, off)) return 0;
        h = fnv_update(h, buf, n);
        off += n;
        len -= n;
    }
    return h;
}

/**
 * 段匹配规则必须与 init phase_3a 的门闩一致：`.text` 前缀（兼容 .text_main），
 * 其余精确命中。这里额外偏向"精确名优先"，避免将来出现 .text.foo 时选错。
 */
const ElfSec* find_kseg(const ElfInfo& e, const KSegSpec& s)
{
    auto exact = e.secs.find(s.name);
    if (exact != e.secs.end()) return &exact->second;
    if (!s.prefix) return nullptr;
    for (const auto& kv : e.secs) {
        if (kv.first.rfind(s.name, 0) == 0) return &kv.second;
    }
    return nullptr;
}

bool load_elf(const char* path, ElfInfo* out)
{
    const int fd = ::open(path, O_RDONLY);
    if (fd < 0) {
        out->why = "打不开";
        return false;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        ::close(fd);
        out->why = "fstat 失败";
        return false;
    }
    out->size = static_cast<uint64_t>(st.st_size);
    std::vector<uint8_t> f(out->size);
    if (!pread_all(fd, f.data(), f.size(), 0)) {
        ::close(fd);
        out->why = "读取失败";
        return false;
    }
    ::close(fd);

    if (f.size() < sizeof(Elf64_Ehdr) || std::memcmp(f.data(), ELFMAG, SELFMAG) != 0) {
        out->why = "不是 ELF";
        return false;
    }
    Elf64_Ehdr eh{};
    std::memcpy(&eh, f.data(), sizeof(eh));
    if (eh.e_shnum == 0 || eh.e_shstrndx >= eh.e_shnum ||
        eh.e_shoff + static_cast<uint64_t>(eh.e_shnum) * sizeof(Elf64_Shdr) > f.size()) {
        out->why = "没有可用的节表";
        return false;
    }

    std::vector<Elf64_Shdr> shs(eh.e_shnum);
    std::memcpy(shs.data(), f.data() + eh.e_shoff, shs.size() * sizeof(Elf64_Shdr));
    const Elf64_Shdr& shstr = shs[eh.e_shstrndx];
    if (shstr.sh_offset + shstr.sh_size > f.size()) {
        out->why = "节名表越界";
        return false;
    }
    const char* names = reinterpret_cast<const char*>(f.data() + shstr.sh_offset);

    for (uint32_t i = 0; i < eh.e_shnum; ++i) {
        const uint64_t noff = shs[i].sh_name;
        if (noff >= shstr.sh_size) continue;
        ElfSec s;
        s.name = names + noff;
        s.type = shs[i].sh_type;
        s.addr = shs[i].sh_addr;
        s.off = shs[i].sh_offset;
        s.size = shs[i].sh_size;
        if (s.off + s.size > f.size() && s.type != SHT_NOBITS) continue; // 截断的候选
        out->secs.emplace(s.name, s);
    }

    /* 四段源字节 FNV：取段规则与 phase_3a 一致（.text 前缀 / 其余精确） */
    for (uint32_t i = 0; i < SPARROWOS_KSEG_COUNT; ++i) {
        const ElfSec* s = find_kseg(*out, k_kseg_spec[i]);
        if (s == nullptr) continue;
        out->seg_bytes[i] = s->size;
        if (s->type == SHT_NOBITS) continue; // .bss：文件里没有源字节
        out->seg_fnv64[i] =
            fnv_update(k_fnv_offset, f.data() + s->off, static_cast<size_t>(s->size));
        out->seg_hash_mask |= KERNEL_IDENTITY_HASH_VALID(i);
    }

    /* 符号表：stage 2/3 要按名字取全局地址（槽位 / owner / 线程表）。 */
    for (uint32_t i = 0; i < eh.e_shnum; ++i) {
        if (shs[i].sh_type != SHT_SYMTAB) continue;
        if (shs[i].sh_link >= eh.e_shnum) break;
        const Elf64_Shdr& strh = shs[shs[i].sh_link];
        if (strh.sh_offset + strh.sh_size > f.size()) break;
        const uint64_t cnt = shs[i].sh_size / sizeof(Elf64_Sym);
        if (shs[i].sh_offset + cnt * sizeof(Elf64_Sym) > f.size()) break;
        const char* strs = reinterpret_cast<const char*>(f.data() + strh.sh_offset);
        for (uint64_t k = 0; k < cnt; ++k) {
            Elf64_Sym sy{};
            std::memcpy(&sy, f.data() + shs[i].sh_offset + k * sizeof(Elf64_Sym),
                        sizeof(sy));
            if (sy.st_shndx == SHN_UNDEF || sy.st_name == 0 || sy.st_name >= strh.sh_size)
                continue;
            const char* nm = strs + sy.st_name;
            if (nm[0] == '\0') continue;
            auto it = out->syms.find(nm);
            if (it == out->syms.end() || (ELF64_ST_BIND(sy.st_info) == STB_GLOBAL &&
                                          sy.st_value != 0))
                out->syms[nm] = sy.st_value;
        }
        break; // 一份 symtab 足够
    }

    /* build-id：PT_NOTE 里的 NT_GNU_BUILD_ID */
    if (eh.e_phoff + static_cast<uint64_t>(eh.e_phnum) * sizeof(Elf64_Phdr) <= f.size()) {
        std::vector<Elf64_Phdr> phs(eh.e_phnum);
        std::memcpy(phs.data(), f.data() + eh.e_phoff, phs.size() * sizeof(Elf64_Phdr));
        for (const auto& ph : phs) {
            if (ph.p_type != PT_NOTE) continue;
            if (ph.p_offset + ph.p_filesz > f.size()) continue;
            uint64_t pos = 0;
            const uint8_t* base = f.data() + ph.p_offset;
            while (pos + sizeof(Elf64_Nhdr) <= ph.p_filesz) {
                Elf64_Nhdr nh{};
                std::memcpy(&nh, base + pos, sizeof(nh));
                const uint64_t name_at = pos + sizeof(Elf64_Nhdr);
                const uint64_t desc_at = name_at + align4(nh.n_namesz);
                const uint64_t next = desc_at + align4(nh.n_descsz);
                if (desc_at > ph.p_filesz || next > ph.p_filesz) break;
                if (nh.n_type == NT_GNU_BUILD_ID && nh.n_namesz == 4 &&
                    std::memcmp(base + name_at, "GNU", 4) == 0 &&
                    nh.n_descsz <= KERNEL_BUILD_ID_MAX) {
                    out->build_id_len = nh.n_descsz;
                    std::memcpy(out->build_id, base + desc_at, nh.n_descsz);
                }
                pos = next;
            }
        }
    }

    out->ok = true;
    return true;
}

/* ── stage 2：bbs（谁吹的哨） ───────────────────────────────────── */

struct BbsHit {
    bool found = false;
    uint64_t pa = 0;
    uint64_t off = 0;
    uint32_t candidates = 0; ///< magic 命中且能读成整页的候选数（诊断用）
    panic_bbs_t b{};
};

/**
 * bbs 是 init 分配的一整页（page_allocator_v2，4K 对齐），首个字段就是 magic。
 * 于是扫描可以只落在**页对齐**的 PA 上：.text 里那些 `mov rax, PANICBBS` 的
 * 立即数永远不会被误判（它们不在页首），比全量搜 8 字节快两个数量级且更稳。
 */
bool bbs_plausible(const panic_bbs_t& b)
{
    if (b.magic != PANIC_BBS_MAGIC) return false;
    if (b.version < 1 || b.version > PANIC_BBS_VERSION) return false;
    if (b.logical_processor_count == 0 || b.logical_processor_count > 1024) return false;
    if (b.dram_top == 0) return false;
    const uint64_t wv = b.panic_img_paddr_access_window.vbase();
    const uint64_t wb = b.panic_img_paddr_access_window.byte_cnt();
    if (wv == 0 || wb < b.dram_top) return false;
    if (b.GS_complex_base >= b.dram_top) return false;
    return true;
}

BbsHit scan_bbs(const Dump& d)
{
    BbsHit hit;
    constexpr uint64_t kPage = 4096;
    constexpr uint64_t kChunk = 4u << 20;
    std::vector<uint8_t> buf(kChunk);
    for (const auto& l : d.loads) {
        if (l.filesz < sizeof(panic_bbs_t)) continue;
        const uint64_t seg_end = l.off + l.filesz;
        for (uint64_t cs = l.off; cs < seg_end; cs += kChunk) {
            const uint64_t n = std::min<uint64_t>(kChunk, seg_end - cs);
            if (!pread_all(d.fd, buf.data(), n, cs)) break;
            const uint64_t pa_at = cs - l.off + l.paddr;
            for (uint64_t i = (kPage - (pa_at % kPage)) % kPage; i + 8 <= n; i += kPage) {
                uint64_t magic = 0;
                std::memcpy(&magic, buf.data() + i, 8);
                if (magic != PANIC_BBS_MAGIC) continue;
                panic_bbs_t b{};
                const uint64_t fo = cs + i;
                if (i + sizeof(panic_bbs_t) <= n) {
                    std::memcpy(&b, buf.data() + i, sizeof(b));
                } else if (!pread_all(d.fd, &b, sizeof(b), fo)) {
                    continue;
                }
                ++hit.candidates;
                if (bbs_plausible(b)) {
                    hit.found = true;
                    hit.pa = pa_at + i;
                    hit.off = fo;
                    hit.b = b;
                    return hit;
                }
            }
        }
    }
    return hit;
}

struct SlotFacts {
    uint32_t index = 0;
    uint8_t flags = 0;
    std::string will;
    uint64_t call_pc = 0, call_rsp = 0;
    uint64_t rip = 0, rsp = 0, cs = 0, cr2 = 0, cr3 = 0;
    bool read_ok = false;
};

struct PanicFacts {
    bool available = false;
    std::string why;
    uint32_t ncpu = 0;
    uint32_t owner_raw = 0;
    uint64_t slots_va = 0;
    std::vector<SlotFacts> slots;
};

std::string cstr(const char* p, size_t cap)
{
    size_t n = 0;
    while (n < cap && p[n] != '\0') ++n;
    return std::string(p, n);
}

PanicFacts read_panic(const Dump& d, const SparrowOS_note_struct_t& nd,
                      const ElfInfo& elf, uint64_t pdpt_pa)
{
    PanicFacts pf;
    auto get = [&](const char* name) -> uint64_t {
        auto it = elf.syms.find(name);
        return it == elf.syms.end() ? 0 : it->second;
    };
    const uint64_t s_owner = get("g_panic_owner");
    const uint64_t s_ncpu = get("g_panic_ncpu");
    const uint64_t s_slots = get("g_panic_slots");
    if (s_owner == 0 || s_ncpu == 0 || s_slots == 0) {
        pf.why = "候选 elf 里找不到 g_panic_owner / g_panic_ncpu / g_panic_slots";
        return pf;
    }
    if (!d.read_va(nd, pdpt_pa, s_owner, &pf.owner_raw, sizeof(pf.owner_raw)) ||
        !d.read_va(nd, pdpt_pa, s_ncpu, &pf.ncpu, sizeof(pf.ncpu)) ||
        !d.read_va(nd, pdpt_pa, s_slots, &pf.slots_va, sizeof(pf.slots_va))) {
        pf.why = "符号地址读不出来 —— 段布局与候选 elf 不一致，或页表里没有映射";
        return pf;
    }
    if (pf.ncpu == 0 || pf.ncpu > 1024) {
        pf.why = "g_panic_ncpu 不合理（" + u64s(pf.ncpu) + "）—— 符号地址对不上";
        return pf;
    }
    if (pf.slots_va == 0) {
        pf.available = true; // 早期 panic：槽数组未分配，退化为单源（bbs.will）
        pf.why = "g_panic_slots == nullptr（早期 panic，槽未就绪）";
        return pf;
    }
    pf.slots.reserve(pf.ncpu);
    for (uint32_t i = 0; i < pf.ncpu; ++i) {
        SlotFacts s;
        s.index = i;
        panic_cpu_slot slot{};
        const uint64_t va = pf.slots_va + static_cast<uint64_t>(i) * sizeof(panic_cpu_slot);
        if (!d.read_va(nd, pdpt_pa, va, &slot, sizeof(slot))) {
            pf.why = "槽数组读越界（slots 指针或 ncpu 与镜像不符）";
            return pf;
        }
        s.flags = slot.flags;
        s.will = cstr(slot.will, sizeof(slot.will));
        s.call_pc = slot.call_pc;
        s.call_rsp = slot.call_rsp;
        s.rip = slot.ctx.rip;
        s.rsp = slot.ctx.rsp;
        s.cs = slot.ctx.cs;
        s.cr2 = slot.ctx.cr2;
        s.cr3 = slot.ctx.cr3;
        s.read_ok = true;
        pf.slots.push_back(std::move(s));
    }
    pf.available = true;
    return pf;
}

/* ── stage 4：PT（triage —— 先回答"这次开机到底开没开"） ────── */

struct PtBoxFacts {
    uint32_t index = 0;
    uint64_t ring_pbase = 0, ring_bytes = 0;
    uint64_t ctl = 0;
    uint32_t tail_offset = 0;
    uint8_t verify_status = 0;
    uint8_t state = 0;
};

struct PtFacts {
    bool available = false;
    std::string why;
    uint8_t capable = 0;
    uint32_t count = 0;
    uint64_t boxes_va = 0;
    std::vector<PtBoxFacts> boxes;
};

PtFacts read_pt(const Dump& d, const SparrowOS_note_struct_t& nd, const ElfInfo& elf,
                uint64_t pdpt_pa)
{
    PtFacts pf;
    auto get = [&](const char* name) -> uint64_t {
        auto it = elf.syms.find(name);
        return it == elf.syms.end() ? 0 : it->second;
    };
    const uint64_t s_cap = get("g_pt_capable");
    const uint64_t s_boxes = get("global_pt_blackboxes");
    const uint64_t s_count = get("g_pt_blackbox_count");
    if (s_cap == 0 || s_boxes == 0 || s_count == 0) {
        pf.why = "候选 elf 里找不到 g_pt_capable / global_pt_blackboxes / g_pt_blackbox_count";
        return pf;
    }
    if (!d.read_va(nd, pdpt_pa, s_cap, &pf.capable, 1) ||
        !d.read_va(nd, pdpt_pa, s_count, &pf.count, sizeof(pf.count)) ||
        !d.read_va(nd, pdpt_pa, s_boxes, &pf.boxes_va, sizeof(pf.boxes_va))) {
        pf.why = "PT 全局量读不出来（符号地址与镜像不符，或页表无映射）";
        return pf;
    }
    if (pf.count > 4096) {
        pf.why = "g_pt_blackbox_count 不合理（" + u64s(pf.count) + "）";
        return pf;
    }
    if (pf.capable && pf.boxes_va == 0) {
        pf.available = true; // 有能力但没分配：triage 结论就是"没开"
        pf.count = 0;
        return pf;
    }
    pf.boxes.reserve(pf.count);
    for (uint32_t i = 0; i < pf.count; ++i) {
        pt_blackbox box{};
        const uint64_t va = pf.boxes_va + static_cast<uint64_t>(i) * sizeof(pt_blackbox);
        if (!d.read_va(nd, pdpt_pa, va, &box, sizeof(box))) {
            pf.why = "blackbox 数组读越界";
            return pf;
        }
        PtBoxFacts f;
        f.index = i;
        f.ring_pbase = box.ring_interval.pbase();
        f.ring_bytes = box.ring_interval.byte_cnt();
        f.ctl = box.ctl;
        f.tail_offset = box.tail_offset;
        f.verify_status = box.verify_status;
        f.state = static_cast<uint8_t>(box.state);
        pf.boxes.push_back(f);
    }
    pf.available = true;
    return pf;
}

/* ── stage 3：线程与栈 ─────────────────────────────────────────── */

constexpr uint64_t TASK_RIP_OFF =
    offsetof(x64_standard_context_v2, core_ctx) + offsetof(idt_core_ctx, iret) +
    offsetof(iret_complex_context, rip);
constexpr uint64_t TASK_RSP_OFF =
    offsetof(x64_standard_context_v2, core_ctx) + offsetof(idt_core_ctx, iret) +
    offsetof(iret_complex_context, rsp);
constexpr uint64_t TASK_CS_OFF =
    offsetof(x64_standard_context_v2, core_ctx) + offsetof(idt_core_ctx, iret) +
    offsetof(iret_complex_context, cs);

bool is_canonical(uint64_t v)
{
    const uint64_t top = v >> 47;
    return top == 0 || top == 0x1FFFF;
}

/// 读内核 VA 上的 C 字符串（上限 cap 字节，含 NUL）。
/// 只接受可见 ASCII；读不出 / 非 NUL 结尾 / 出现不可打印字节 → false。
bool read_kstring(const Dump& d, const SparrowOS_note_struct_t& nd,
                  uint64_t pdpt_pa, uint64_t va, std::string* out,
                  uint32_t cap = 96)
{
    if (va == 0 || !is_canonical(va) || cap == 0) return false;
    std::string s;
    uint32_t done = 0;
    while (done < cap) {
        // read_va 要求整段可读；名字可能恰好贴在页尾，故按页内剩余长度切块，
        // 绝不跨页请求（跨到未映射页会让整段读失败、把短名字也一起判死）。
        const uint32_t in_page = 4096u - static_cast<uint32_t>((va + done) & 0xFFFu);
        const uint32_t chunk = std::min<uint32_t>(cap - done, in_page);
        std::vector<char> buf(chunk, 0);
        if (!d.read_va(nd, pdpt_pa, va + done, buf.data(), buf.size())) return false;
        for (uint32_t i = 0; i < chunk; ++i) {
            const unsigned char c = static_cast<unsigned char>(buf[i]);
            if (c == 0) {
                *out = s;
                return true;
            }
            if (c < 0x20 || c >= 0x7f) return false;
            s.push_back(static_cast<char>(c));
        }
        done += chunk;
    }
    return false;   // 没有 NUL：不猜长度
}

struct CoreThread {
    uint32_t pid = 0;
    bool has_task = false;
    uint64_t task_va = 0;
    bool task_read = false;
    std::string name;          ///< task::name 指向的堆字符串（人机共同锚点）
    bool name_read = false;
    uint32_t belonged_pid = 0;
    uint32_t choose = 0;
    uint64_t stack_base = 0;
    uint32_t stack_pages = 0;
    uint64_t rip = 0, rsp = 0, cs = 0;
    bool rsp_in_stack = false;
    bool rsp_below_base = false;
    uint32_t noncanon_in_stack = 0;
    bool stack_scan_ok = false;
    uint64_t hw_stacks_va = 0;
    bool hw_stacks_read = false;
};

struct ThreadsFacts {
    bool available = false;
    std::string why;
    uint32_t ncpu = 0;
    bool aps_launched = false;
    std::vector<CoreThread> cores;
};

ThreadsFacts read_threads(const Dump& d, const SparrowOS_note_struct_t& nd,
                          const ElfInfo& elf, uint64_t pdpt_pa)
{
    ThreadsFacts tf;
    auto get = [&](const char* name) -> uint64_t {
        auto it = elf.syms.find(name);
        return it == elf.syms.end() ? 0 : it->second;
    };
    // 每核 running 的宿主是结构体数组，符号 g_each_cpu_sched_cmplx 只是**指针**：
    // 先解引用它拿到数组基址，再按编译期布局（offsetof / sizeof）逐核求字段地址。
    // 老的 g_cpu_running[] 是 .bss 数组（链接期地址即元素 0），符号名换代后不能
    // 当字符串改一改了事 —— 直接读符号地址会读到指针本身而不是 running[0]。
    const uint64_t s_cplx = get("g_each_cpu_sched_cmplx");
    const uint64_t s_ncpu = get("g_panic_ncpu");
    const uint64_t s_aps = get("g_panic_aps_launched");
    if (s_cplx == 0 || s_ncpu == 0) {
        tf.why = "候选 elf 里找不到 g_each_cpu_sched_cmplx / g_panic_ncpu";
        return tf;
    }
    if (!d.read_va(nd, pdpt_pa, s_ncpu, &tf.ncpu, sizeof(tf.ncpu))) {
        tf.why = "g_panic_ncpu 读不出来";
        return tf;
    }
    if (tf.ncpu == 0 || tf.ncpu > 1024) {
        tf.why = "g_panic_ncpu 不合理（" + u64s(tf.ncpu) + "）";
        return tf;
    }
    if (s_aps != 0) d.read_va(nd, pdpt_pa, s_aps, &tf.aps_launched, 1);

    uint64_t cplx_base = 0;
    if (!d.read_va(nd, pdpt_pa, s_cplx, &cplx_base, sizeof(cplx_base)) ||
        cplx_base == 0) {
        tf.why = "g_each_cpu_sched_cmplx 指针读不出来（数组未分配 / 页表无映射）";
        return tf;
    }
    const uint64_t cplx_stride = sizeof(each_cpu_sched_cmplx);
    const uint64_t off_running = offsetof(each_cpu_sched_cmplx, running);

    const uint64_t gs_base = nd.GS_complex_base;
    for (uint32_t i = 0; i < tf.ncpu; ++i) {
        CoreThread c;
        c.pid = i;
        uint64_t tva = 0;
        const uint64_t running_va =
            cplx_base + (uint64_t)i * cplx_stride + off_running;
        if (d.read_va(nd, pdpt_pa, running_va, &tva, 8) && tva != 0) {
            c.has_task = true;
            c.task_va = tva;
            // 不构造 task 对象（构造/析构在内核里，宿主链接不到）：
            // 直接按 offsetof 从原始字节里取 public 字段。
            std::vector<uint8_t> tbuf(sizeof(task), 0);
            if (d.read_va(nd, pdpt_pa, tva, tbuf.data(), tbuf.size())) {
                c.task_read = true;
                auto trd32 = [&](uint64_t off) {
                    uint32_t v = 0;
                    std::memcpy(&v, tbuf.data() + off, 4);
                    return v;
                };
                auto trd64 = [&](uint64_t off) {
                    uint64_t v = 0;
                    std::memcpy(&v, tbuf.data() + off, 8);
                    return v;
                };
                const uint64_t ctx = offsetof(task, priv_ctx);
                c.belonged_pid = trd32(offsetof(task, belonged_processor_id));
                c.choose = trd32(offsetof(task, choose));
                c.stack_base = trd64(offsetof(task, priv_stack_base));
                c.stack_pages = trd32(offsetof(task, priv_stack_pages));
                uint64_t name_va = 0;
                if (d.read_va(nd, pdpt_pa, tva + offsetof(task, name),
                              &name_va, sizeof(name_va))) {
                    c.name_read = read_kstring(d, nd, pdpt_pa, name_va, &c.name);
                }
                c.rip = trd64(ctx + TASK_RIP_OFF);
                c.rsp = trd64(ctx + TASK_RSP_OFF);
                c.cs = trd64(ctx + TASK_CS_OFF) & 0xFFFF;
                const uint64_t top = c.stack_base + (uint64_t)c.stack_pages * 4096;
                c.rsp_in_stack = c.stack_base != 0 && c.rsp >= c.stack_base && c.rsp < top;
                c.rsp_below_base = c.stack_base != 0 && c.rsp < c.stack_base;
                // 栈体检：只扫 rsp 之上 256 B（过滤，不全扫；§3.3）
                if (c.rsp != 0 && is_canonical(c.rsp)) {
                    uint64_t words[32]{};
                    if (d.read_va(nd, pdpt_pa, c.rsp, words, sizeof(words))) {
                        c.stack_scan_ok = true;
                        for (uint64_t w : words)
                            if (w != 0 && !is_canonical(w)) ++c.noncanon_in_stack;
                    }
                }
            }
        }
        // 每核硬件栈（GS 复合体里）——C 路入口，不依赖调度器是否健康
        if (gs_base != 0) {
            const uint64_t cx_pa = gs_base + (uint64_t)i * GS_COMPLEX_STRIDE;
            per_processor_hardware_stack_t* sp = nullptr;
            if (d.read_pa(cx_pa + offsetof(gs_complex_t, stacks_ptr), &sp, sizeof(sp)) &&
                sp != nullptr) {
                c.hw_stacks_va = reinterpret_cast<uint64_t>(sp);
                c.hw_stacks_read = true;
            }
        }
        tf.cores.push_back(c);
    }
    tf.available = true;
    return tf;
}

/* ── kspace_vm_table：区间名锚点（不拿它翻译，只给物理/虚拟区间贴名字） ──
 *
 * 树节点在堆里：必须走页表（read_va 会）。这里只读 RBTree 的 root 指针和
 * Node{left,right,data} 的既有布局；Node 的成员全部公开，root 是 protected，
 * 故用一个同源派生类只为了拿 root 在本对象里的字节偏移。
 * 该偏移对 kspace_vm_table_t 同样成立：RBTree 是唯一基类、位于对象起始。
 */
struct VmTreeProbe : Ktemplats::RBTree<kernel_vm_desc, VM_desc_cmp> {
    static uint64_t root_offset()
    {
        VmTreeProbe probe;
        return static_cast<uint64_t>(reinterpret_cast<const char*>(&probe.root) -
                                     reinterpret_cast<const char*>(&probe));
    }
};

struct VmIntervalFact {
    uint64_t vaddr = 0;
    uint64_t paddr = 0;
    uint64_t bytes = 0;
    bool is_pinterval_alloced = false;
    bool committed_full = false;
    uint64_t name_va = 0;
    bool name_read = false;
    std::string name;
};

struct VmFacts {
    bool available = false;
    std::string why;
    uint64_t table_va = 0;
    uint64_t root_va = 0;
    uint32_t node_count = 0;
    bool truncated = false;
    std::vector<VmIntervalFact> intervals;
};

VmFacts read_vm_intervals(const Dump& d, const SparrowOS_note_struct_t& nd,
                          const ElfInfo& elf, uint64_t pdpt_pa)
{
    VmFacts vf;
    auto it = elf.syms.find("kspace_vm_table");
    if (it == elf.syms.end()) {
        vf.why = "候选 elf 里找不到 kspace_vm_table";
        return vf;
    }
    uint64_t table_va = 0;
    if (!d.read_va(nd, pdpt_pa, it->second, &table_va, sizeof(table_va)) ||
        table_va == 0) {
        vf.why = "kspace_vm_table 指针为空 / 读不出来";
        return vf;
    }
    vf.table_va = table_va;

    uint64_t root_va = 0;
    if (!d.read_va(nd, pdpt_pa, table_va + VmTreeProbe::root_offset(),
                   &root_va, sizeof(root_va))) {
        vf.why = "kspace_vm_table.root 读不出来";
        return vf;
    }
    vf.root_va = root_va;

    using VmNode = kspace_vm_table_t::Node;
    constexpr uint32_t kMaxNodes = 8192;   // 防御：堆坏时的环 / 无界树

    std::vector<uint64_t> todo;
    if (root_va != 0) todo.push_back(root_va);
    while (!todo.empty()) {
        if (vf.node_count >= kMaxNodes) {
            vf.truncated = true;
            break;
        }
        const uint64_t node_va = todo.back();
        todo.pop_back();
        if (node_va == 0) continue;
        ++vf.node_count;

        uint64_t left = 0, right = 0;
        d.read_va(nd, pdpt_pa, node_va + offsetof(VmNode, left), &left, sizeof(left));
        d.read_va(nd, pdpt_pa, node_va + offsetof(VmNode, right), &right, sizeof(right));

        kernel_vm_desc desc{};
        if (d.read_va(nd, pdpt_pa, node_va + offsetof(VmNode, data),
                      &desc, sizeof(desc))) {
            VmIntervalFact f;
            f.vaddr = desc.core_map.vbase();
            f.paddr = desc.core_map.pbase();
            f.bytes = desc.core_map.byte_cnt();
            f.is_pinterval_alloced = desc.is_pinterval_alloced;
            f.committed_full = desc.committed_full;
            f.name_va = reinterpret_cast<uint64_t>(desc.interval_name);
            f.name_read = read_kstring(d, nd, pdpt_pa, f.name_va, &f.name, 128);
            vf.intervals.push_back(f);
        }
        if (left != 0) todo.push_back(left);
        if (right != 0) todo.push_back(right);
    }

    std::sort(vf.intervals.begin(), vf.intervals.end(),
              [](const VmIntervalFact& a, const VmIntervalFact& b) {
                  return a.vaddr < b.vaddr;
              });
    vf.available = true;
    return vf;
}

} // namespace

/* ── main ───────────────────────────────────────────────────────── */

int main(int argc, char** argv)
{
    // 宿主脚本（selftest.py 等）取编译期布局的入口：唯一真源是
    // src/include 下的头 —— 不读 dump、不查符号，直接打 JSON。
    // Python 侧拿不到 offsetof，硬编码偏移会与结构体漂移（task 布局就漂过一次，
    // 2026-12-08 剪 u_ctx_t 字段之后 selftest 的常量全错位）；问这里要就不会。
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--print-layout") == 0) {
            std::printf(
                "{\"each_cpu_sched_cmplx\":{\"size\":%zu,\"running\":%zu},"
                "\"task\":{\"size\":%zu,\"belonged_processor_id\":%zu,"
                "\"choose\":%zu,\"priv_stack_base\":%zu,\"priv_stack_pages\":%zu,"
                "\"name\":%zu,\"iret_rip\":%zu,\"iret_cs\":%zu,\"iret_rsp\":%zu}}\n",
                sizeof(each_cpu_sched_cmplx),
                offsetof(each_cpu_sched_cmplx, running),
                sizeof(task), offsetof(task, belonged_processor_id),
                offsetof(task, choose), offsetof(task, priv_stack_base),
                offsetof(task, priv_stack_pages), offsetof(task, name),
                offsetof(task, priv_ctx) + TASK_RIP_OFF,
                offsetof(task, priv_ctx) + TASK_CS_OFF,
                offsetof(task, priv_ctx) + TASK_RSP_OFF);
            return 0;
        }
    }

    const char* dump_path = nullptr;
    const char* elf_path = nullptr;
    const char* json_path = nullptr;
    bool quiet = false;
    bool allow_mismatch = false;

    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (std::strcmp(a, "--elf") == 0 && i + 1 < argc) {
            elf_path = argv[++i];
        } else if (std::strcmp(a, "--json") == 0 && i + 1 < argc) {
            json_path = argv[++i];
        } else if (std::strcmp(a, "--quiet") == 0) {
            quiet = true;
        } else if (std::strcmp(a, "--allow-mismatch") == 0) {
            allow_mismatch = true;
        } else if (std::strcmp(a, "-h") == 0 || std::strcmp(a, "--help") == 0) {
            std::printf(
                "用法: pm-dump <dump.vmcore> [--elf kernel.elf] [--json facts.json]\n"
                "               [--allow-mismatch] [--quiet]\n"
                "\n"
                "  读出 stage 0 的事实（note / 镜像身份对账 / 自洽检查），写成 facts.json。\n"
                "  结论不在这里下 —— 由 stage_*.py 消费 facts.json 判定。\n"
                "\n"
                "退出码: 0=facts 已写出  2=用法/IO 失败\n");
            return 0;
        } else if (a[0] != '-' && dump_path == nullptr) {
            dump_path = a;
        } else {
            std::fprintf(stderr, "多余的参数: %s（--help 查看用法）\n", a);
            return 2;
        }
    }
    if (dump_path == nullptr) {
        std::fprintf(stderr, "缺少输入文件；--help 查看用法\n");
        return 2;
    }

    Dump d;
    d.fd = ::open(dump_path, O_RDONLY);
    if (d.fd < 0) {
        std::fprintf(stderr, "打开 %s 失败: %s\n", dump_path, std::strerror(errno));
        return 2;
    }
    struct stat st{};
    if (::fstat(d.fd, &st) != 0) {
        std::fprintf(stderr, "fstat %s 失败\n", dump_path);
        ::close(d.fd);
        return 2;
    }
    d.size = static_cast<uint64_t>(st.st_size);

    std::vector<Check> checks;
    JBuf j;
    j.b = "{";
    j.first[0] = 1;
    j.ku64("schema_version", 1);
    j.kobj("tool");
    j.kstr("name", "pm-dump");
    j.kstr("version", "0.1.0");
    j.close_obj();
    j.kobj("input");
    j.kstr("path", dump_path);
    j.ku64("bytes", d.size);
    j.close_obj();

    /* ── 1. ELF 头 + phdr ── */
    Elf64_Ehdr eh{};
    const bool ehdr_ok = d.size >= sizeof(eh) && pread_all(d.fd, &eh, sizeof(eh), 0) &&
                         std::memcmp(eh.e_ident, ELFMAG, SELFMAG) == 0;
    if (!ehdr_ok) {
        std::fprintf(stderr, "%s: 不是 ELF 文件\n", dump_path);
        ::close(d.fd);
        return 2;
    }

    add_check(checks, "elf.class64", eh.e_ident[EI_CLASS] == ELFCLASS64, "ELF64 类");
    add_check(checks, "elf.lsb", eh.e_ident[EI_DATA] == ELFDATA2LSB, "小端序");
    add_check(checks, "elf.type_core", eh.e_type == ET_CORE,
              "e_type == ET_CORE（内存转储，不是可执行文件）");
    add_check(checks, "elf.machine", eh.e_machine == EM_X86_64, "e_machine == EM_X86_64");
    add_check(checks, "elf.phentsize", eh.e_phentsize == sizeof(Elf64_Phdr),
              "e_phentsize == 56");

    bool phdr_ok = eh.e_phnum != 0 &&
                   eh.e_phoff + static_cast<uint64_t>(eh.e_phnum) * sizeof(Elf64_Phdr) <=
                       d.size;
    if (phdr_ok) {
        std::vector<Elf64_Phdr> phs(eh.e_phnum);
        phdr_ok = pread_all(d.fd, phs.data(), phs.size() * sizeof(Elf64_Phdr), eh.e_phoff);
        if (phdr_ok) {
            for (const auto& ph : phs) {
                if (ph.p_type == PT_LOAD) {
                    d.loads.push_back({ph.p_offset, ph.p_vaddr, ph.p_paddr, ph.p_filesz,
                                       ph.p_memsz});
                } else if (ph.p_type == PT_NOTE) {
                    d.note_ranges.emplace_back(ph.p_offset, ph.p_filesz);
                }
            }
        }
    }
    add_check(checks, "elf.phdrs", phdr_ok, "program header 表可读");

    /* ── 2. note ── */
    NoteHit note;
    if (phdr_ok) {
        for (const auto& r : d.note_ranges) {
            if (r.second == 0 || r.second > (1u << 20) || r.first + r.second > d.size) continue;
            std::vector<uint8_t> blob(r.second);
            if (!pread_all(d.fd, blob.data(), blob.size(), r.first)) continue;
            scan_note_blob(blob, r.first, &note);
        }
    }
    add_check(checks, "note.present", note.found, "SPARROW note 存在（owner/type 匹配）");
    if (note.found) {
        add_check(checks, "note.descsz", note.descsz_ok,
                  "descsz ∈ {176, 288}（" + u64s(note.nh.n_descsz) + " B）");
        add_check(checks, "note.type", note.nh.n_type == SPARROWOS_VMCORE_NOTE_TYPE,
                  "note type == 0x53504D44");
    }

    const SparrowOS_note_struct_t& nd = note.desc;
    const bool is_ours = note.found && note.descsz_ok &&
                         note.nh.n_type == SPARROWOS_VMCORE_NOTE_TYPE &&
                         note.nh.n_namesz == SPARROWOS_VMCORE_NOTE_OWNER_BYTES;
    add_check(checks, "dump.is_sparrowos", is_ours,
              is_ours ? "判定为 SparrowOS 全量内存转储" : "不是 SparrowOS 转储");

    if (is_ours) {
        add_check(checks, "note.complete", nd.dump_end_posix_s != 0,
                  "dump 已完成（note 最后写，dump_end != 0）");
        add_check(checks, "note.time_order",
                  nd.dump_start_posix_s <= nd.dump_end_posix_s, "时间窗口 t0 <= t1");
        add_check(checks, "note.ns_range",
                  nd.start_dump_ns < 1000000000u && nd.end_dump_ns < 1000000000u,
                  "纳秒字段落在 [0, 1e9)");
        uint64_t sum = 0;
        bool phys = true, load_nonempty = true;
        for (const auto& l : d.loads) {
            sum += l.filesz;
            if (l.vaddr != l.paddr) phys = false;
            if (l.filesz == 0) load_nonempty = false;
        }
        add_check(checks, "note.bytes_sum", sum == nd.all_dump_bytes_count,
                  "all_dump_bytes_count == Σ PT_LOAD p_filesz");
        add_check(checks, "loads.phys", phys, "所有 PT_LOAD 的 p_vaddr == p_paddr（物理视图）");
        if (!load_nonempty) add_check(checks, "loads.nonempty", false, "存在 p_filesz=0 的 PT_LOAD");

        uint64_t data_end = 0;
        for (const auto& l : d.loads) data_end = std::max(data_end, l.off + l.filesz);
        add_check(checks, "file.size", data_end == d.size,
                  "文件尺寸 == 最后一段末尾（无截断、无尾巴）");
        add_check(checks, "note.lpc", nd.logical_processor_count > 0 &&
                                          nd.logical_processor_count <= 1024,
                  "logical_processor_count 合理");

        auto covered = [&](uint64_t pa, uint64_t len) {
            for (const auto& l : d.loads) {
                if (pa >= l.paddr && pa + len <= l.paddr + l.filesz) return true;
            }
            return false;
        };
        add_check(checks, "note.gs_in_dump", covered(nd.GS_complex_base, 8),
                  "GS_complex_base 落在某个 PT_LOAD 内");
        for (uint32_t i = 0; i < SPARROWOS_KSEG_COUNT; ++i) {
            const uint64_t pa = nd.kintervals[i].pbase();
            const uint64_t bytes = nd.kintervals[i].byte_cnt();
            add_check(checks, ("note.kseg_in_dump[" + std::to_string(i) + "]").c_str(),
                      bytes != 0 && covered(pa, bytes),
                      std::string("kintervals[") + std::to_string(i) + "] (" +
                          k_kseg_spec[i].name + ") 完整落在某个 PT_LOAD 内");
        }
    }

    /* ── 3. 候选 elf + 身份对账（§4） ── */
    ElfInfo elf;
    const bool have_elf = elf_path != nullptr && load_elf(elf_path, &elf);
    if (elf_path != nullptr && !have_elf) {
        add_check(checks, "elf.candidate", false, "候选 kernel.elf 不可用：" + elf.why);
    }

    uint64_t elf_seg_fnv64[SPARROWOS_KSEG_COUNT]{};
    uint64_t elf_seg_bytes[SPARROWOS_KSEG_COUNT]{};
    uint32_t elf_seg_mask = 0;
    if (have_elf) {
        for (uint32_t i = 0; i < SPARROWOS_KSEG_COUNT; ++i) {
            elf_seg_fnv64[i] = elf.seg_fnv64[i];
            elf_seg_bytes[i] = elf.seg_bytes[i];
        }
        elf_seg_mask = elf.seg_hash_mask;
    }
    const bool note_id = is_ours && note_identity_usable(note);
    const kernel_identity_t& nid = nd.kernel_id;

    // v1 兜底：用 dump 里的字节现算四段 FNV，再与候选 elf 对账（§4.1 的"旧口径"）。
    uint64_t dump_seg_fnv64[SPARROWOS_KSEG_COUNT]{};
    uint32_t dump_seg_mask = 0;
    if (is_ours && have_elf) {
        for (uint32_t i = 0; i < SPARROWOS_KSEG_COUNT; ++i) {
            const ElfSec* s = find_kseg(elf, k_kseg_spec[i]);
            if (s == nullptr || s->type == SHT_NOBITS || s->size == 0) continue;
            uint64_t off = 0;
            if (!d.pa_to_off(nd.kintervals[i].pbase(), s->size, &off)) continue;
            dump_seg_fnv64[i] = fnv_file_range(d.fd, off, s->size);
            dump_seg_mask |= KERNEL_IDENTITY_HASH_VALID(i);
        }
    }

    std::string verdict = "unknown";
    std::string verdict_src = "none";
    std::string verdict_detail;
    if (have_elf && note_id) {
        verdict_src = "note";
        const bool bid_match = nid.build_id_len == elf.build_id_len &&
                               std::memcmp(nid.build_id, elf.build_id, elf.build_id_len) == 0;
        bool seg_match = (nid.seg_hash_mask & elf_seg_mask) != 0;
        for (uint32_t i = 0; i < SPARROWOS_KSEG_COUNT; ++i) {
            const uint32_t bit = KERNEL_IDENTITY_HASH_VALID(i);
            if ((nid.seg_hash_mask & bit) == 0 || (elf_seg_mask & bit) == 0) continue;
            if (nid.seg_fnv64[i] != elf_seg_fnv64[i] || nid.seg_bytes[i] != elf_seg_bytes[i])
                seg_match = false;
        }
        if (bid_match && seg_match) {
            verdict = "same_file";
            verdict_detail = "build_id 与四段源字节 FNV 全部一致";
        } else if (!bid_match && seg_match) {
            verdict = "same_code";
            verdict_detail = "build_id 不同、四段源字节一致（同代码、不同构建产物）";
        } else if (bid_match && !seg_match) {
            verdict = "tampered";
            verdict_detail = "build_id 一致但段字节不同（同一文件、内存内容被改）";
        } else {
            verdict = "different";
            verdict_detail = "build_id 与段字节都不同";
        }
    } else if (have_elf && is_ours) {
        verdict_src = "content";
        bool any = false, all = true;
        for (uint32_t i = 0; i < SPARROWOS_KSEG_COUNT; ++i) {
            const uint32_t bit = KERNEL_IDENTITY_HASH_VALID(i);
            if ((dump_seg_mask & bit) == 0 || (elf_seg_mask & bit) == 0) continue;
            any = true;
            if (dump_seg_fnv64[i] != elf_seg_fnv64[i]) all = false;
        }
        if (any && all) {
            verdict = "same_code";
            verdict_detail = "note 无身份（v1）：dump 内四段字节与候选 elf 一致";
        } else if (any) {
            verdict = "different";
            verdict_detail = "note 无身份（v1）：dump 内四段字节与候选 elf 不一致";
        } else {
            verdict = "unknown";
            verdict_detail = "note 无身份且段字节不可比（候选 elf 段不可达）";
        }
    } else if (!have_elf) {
        verdict_detail = "未提供候选 kernel.elf，身份无从对账";
    }

    /* ── 3b. stage 2：bbs（谁吹的哨）+ 逐核槽位 ── */
    BbsHit bbs;
    if (is_ours) bbs = scan_bbs(d);

    const bool image_trusted = (verdict == "same_file" || verdict == "same_code");

    // 符号化闸：镜像验明才默认读；--allow-mismatch 与 gate B 的口径一致
    // （stage 1 已经在跑水印路径，stage 3/4 不能偷偷更严格）。
    const bool symbol_ok = image_trusted || allow_mismatch;

    // 页表根：kspace_up_half 在 .bss，靠四段就能定位（不需要再走一次页表）。
    uint64_t pdpt_pa = 0;
    if (have_elf && symbol_ok && is_ours) {
        auto it = elf.syms.find("kspace_up_half");
        if (it != elf.syms.end()) {
            uint64_t pa = 0;
            if (d.va_to_pa(nd, it->second, &pa)) pdpt_pa = pa;
        }
    }

    PanicFacts panic;
    if (!have_elf) {
        panic.why = "未提供候选 kernel.elf：槽位/owner 需要符号地址（stage 2 可降级为只看 bbs）";
    } else if (!is_ours) {
        panic.why = "不是 SparrowOS 转储";
    } else if (!symbol_ok) {
        panic.why = "镜像未验明（" + verdict +
                    "）：按错 elf 的符号地址读槽位，只会得到像模像样的错结论";
    } else {
        panic = read_panic(d, nd, elf, pdpt_pa);
    }

    ThreadsFacts threads;
    if (!have_elf) {
        threads.why = "未提供候选 kernel.elf：线程表要符号地址";
    } else if (!is_ours) {
        threads.why = "不是 SparrowOS 转储";
    } else if (!symbol_ok) {
        threads.why = "镜像未验明（" + verdict + "）：按错 elf 的符号读 task 结构只会得到错现场";
    } else {
        threads = read_threads(d, nd, elf, pdpt_pa);
    }

    VmFacts vms;
    if (!have_elf) {
        vms.why = "未提供候选 kernel.elf：VM 区间树要符号地址";
    } else if (!is_ours) {
        vms.why = "不是 SparrowOS 转储";
    } else if (!symbol_ok) {
        vms.why = "镜像未验明（" + verdict +
                  "）：按错 elf 的符号读 kspace_vm_table 只会得到错布局";
    } else {
        vms = read_vm_intervals(d, nd, elf, pdpt_pa);
    }

    PtFacts pt;
    if (!have_elf) {
        pt.why = "未提供候选 kernel.elf：PT 黑匣子要符号地址";
    } else if (!is_ours) {
        pt.why = "不是 SparrowOS 转储";
    } else if (!symbol_ok) {
        pt.why = "镜像未验明：" + verdict + "（读 PT 状态也等于读错地址）";
    } else {
        pt = read_pt(d, nd, elf, pdpt_pa);
    }

    /* ── 4. 写 facts.json ── */

    if (note.found) {
        j.kobj("note");
        j.ku64("descsz", note.nh.n_descsz);
        j.kstr("version", note.nh.n_descsz == SPARROWOS_VMCORE_NOTE_DESC_BYTES ? "v2" : "v1");
        j.ku64("note_off", note.note_off);
        j.ku64("desc_off", note.desc_off);
        j.ku64("t0", nd.dump_start_posix_s);
        j.ku64("t0_ns", nd.start_dump_ns);
        j.ku64("t1_ns", nd.end_dump_ns);
        j.ku64("t1", nd.dump_end_posix_s);
        j.ku64("all_dump_bytes", nd.all_dump_bytes_count);
        j.ku64("logical_processor_count", nd.logical_processor_count);
        j.ku64("executor_x2apic_id", nd.executor_x2apic_id);
        j.ku64("gs_complex_base", nd.GS_complex_base);
        j.karr("kintervals");
        for (uint32_t i = 0; i < SPARROWOS_KSEG_COUNT; ++i) {
            j.elem_obj();
            j.kstr("name", k_kseg_spec[i].name);
            j.ku64("vbase", nd.kintervals[i].vbase());
            j.ku64("pbase", nd.kintervals[i].pbase());
            j.ku64("bytes", nd.kintervals[i].byte_cnt());
            uint16_t acc_bits = 0;
            static_assert(sizeof(nd.kintervals[i].access) == 2, "pgaccess 位域 2B");
            std::memcpy(&acc_bits, &nd.kintervals[i].access, 2);
            j.ku64("access", acc_bits);
            j.close_obj();
        }
        j.close_arr();
        j.close_obj();
    } else {
        j.knull("note");
    }

    if (elf_path != nullptr) {
        j.kobj("elf");
        j.kstr("path", elf_path);
        j.kbool("ok", have_elf);
        if (!have_elf) j.kstr("why", elf.why);
        j.ku64("bytes", elf.size);
        j.kstr("build_id", have_elf ? hex(elf.build_id, elf.build_id_len) : "");
        j.ku64("seg_hash_mask", elf_seg_mask);
        j.karr("seg_fnv64");
        for (uint32_t i = 0; i < SPARROWOS_KSEG_COUNT; ++i) j.elem(u64s(elf_seg_fnv64[i]));
        j.close_arr();
        j.karr("seg_bytes");
        for (uint32_t i = 0; i < SPARROWOS_KSEG_COUNT; ++i) j.elem(u64s(elf_seg_bytes[i]));
        j.close_arr();
        j.close_obj();
    } else {
        j.knull("elf");
    }

    j.kobj("identity");
    j.kbool("note_usable", note_id);
    j.kstr("note_build_id", note_id ? hex(nid.build_id, nid.build_id_len) : "");
    j.ku64("note_image_bytes", note_id ? nid.image_bytes : 0);
    j.ku64("note_seg_hash_mask", note_id ? nid.seg_hash_mask : 0);
    j.karr("note_seg_fnv64");
    for (uint32_t i = 0; i < SPARROWOS_KSEG_COUNT; ++i)
        j.elem(u64s(note_id ? nid.seg_fnv64[i] : 0));
    j.close_arr();
    j.karr("note_seg_bytes");
    for (uint32_t i = 0; i < SPARROWOS_KSEG_COUNT; ++i)
        j.elem(u64s(note_id ? nid.seg_bytes[i] : 0));
    j.close_arr();
    j.ku64("dump_seg_hash_mask", dump_seg_mask);
    j.karr("dump_seg_fnv64");
    for (uint32_t i = 0; i < SPARROWOS_KSEG_COUNT; ++i) j.elem(u64s(dump_seg_fnv64[i]));
    j.close_arr();
    j.kstr("verdict", verdict);
    j.kstr("verdict_source", verdict_src);
    j.kstr("detail", verdict_detail);
    j.close_obj();

    if (bbs.found) {
        j.kobj("bbs");
        j.kbool("found", true);
        j.ku64("pa", bbs.pa);
        j.ku64("file_off", bbs.off);
        j.ku64("candidates", bbs.candidates);
        j.ku64("version", bbs.b.version);
        j.kbool("version_supported", bbs.b.version <= PANIC_BBS_VERSION);
        j.ku64("logical_processor_count", bbs.b.logical_processor_count);
        j.ku64("whistle_x2apic_id", bbs.b.whistle_blowser_x2apic_id);
        j.kstr("will", cstr(bbs.b.will, sizeof(bbs.b.will)));
        j.ku64("will_bytes", cstr(bbs.b.will, sizeof(bbs.b.will)).size());
        j.ku64("dram_top", bbs.b.dram_top);
        j.ku64("gs_complex_base", bbs.b.GS_complex_base);
        j.ku64("mem_view_flags", bbs.b.mem_view_flags);
        j.ku64("pages_arr_entries", bbs.b.pages_arr_entries);
        j.ku64("panic_table_root", bbs.b.panic_table_root);
        j.ku64("panic_entry", bbs.b.panic_img_entry_addr);
        j.ku64("panic_stack_top", bbs.b.panic_stack_top);
        j.kobj("window");
        j.ku64("vbase", bbs.b.panic_img_paddr_access_window.vbase());
        j.ku64("bytes", bbs.b.panic_img_paddr_access_window.byte_cnt());
        j.close_obj();
        j.close_obj();
    } else {
        j.kobj("bbs");
        j.kbool("found", false);
        j.ku64("candidates", bbs.candidates);
        j.close_obj();
    }

    j.kobj("panic");
    j.kbool("available", panic.available);
    if (!panic.available) {
        j.kstr("why", panic.why);
    } else {
        j.ku64("ncpu", panic.ncpu);
        j.ku64("owner_raw", panic.owner_raw);
        j.ku64("owner_pid", panic.owner_raw != 0 ? panic.owner_raw - 1 : 0);
        j.ku64("slots_va", panic.slots_va);
        if (!panic.why.empty()) j.kstr("note", panic.why);
        j.karr("slots");
        for (const auto& s : panic.slots) {
            j.elem_obj();
            j.ku64("index", s.index);
            j.ku64("flags", s.flags);
            j.kstr("will", s.will);
            j.ku64("call_pc", s.call_pc);
            j.ku64("call_rsp", s.call_rsp);
            j.ku64("rip", s.rip);
            j.ku64("rsp", s.rsp);
            j.ku64("cs", s.cs);
            j.ku64("cr2", s.cr2);
            j.ku64("cr3", s.cr3);
            j.close_obj();
        }
        j.close_arr();
    }
    j.close_obj();

    j.kobj("threads");
    j.kbool("available", threads.available);
    if (!threads.available) {
        j.kstr("why", threads.why);
    } else {
        j.ku64("ncpu", threads.ncpu);
        j.kbool("aps_launched", threads.aps_launched);
        j.karr("cores");
        for (const auto& c : threads.cores) {
            j.elem_obj();
            j.ku64("pid", c.pid);
            j.kbool("has_task", c.has_task);
            j.ku64("task_va", c.task_va);
            j.kbool("task_read", c.task_read);
            j.kbool("name_read", c.name_read);
            if (c.name_read) j.kstr("name", c.name);
            j.ku64("belonged_pid", c.belonged_pid);
            j.ku64("choose", c.choose);
            j.ku64("stack_base", c.stack_base);
            j.ku64("stack_pages", c.stack_pages);
            j.ku64("rip", c.rip);
            j.ku64("rsp", c.rsp);
            j.ku64("cs", c.cs);
            j.kbool("rsp_in_stack", c.rsp_in_stack);
            j.kbool("rsp_below_base", c.rsp_below_base);
            j.kbool("stack_scan_ok", c.stack_scan_ok);
            j.ku64("noncanon_in_stack", c.noncanon_in_stack);
            j.ku64("hw_stacks_va", c.hw_stacks_va);
            j.kbool("hw_stacks_read", c.hw_stacks_read);
            j.close_obj();
        }
        j.close_arr();
    }
    j.close_obj();

    j.kobj("vm_intervals");
    j.kbool("available", vms.available);
    if (!vms.available) {
        j.kstr("why", vms.why);
    } else {
        j.ku64("table_va", vms.table_va);
        j.ku64("root_va", vms.root_va);
        j.ku64("node_count", vms.node_count);
        j.kbool("truncated", vms.truncated);
        j.karr("intervals");
        for (const auto& v : vms.intervals) {
            j.elem_obj();
            j.ku64("vaddr", v.vaddr);
            j.ku64("paddr", v.paddr);
            j.ku64("bytes", v.bytes);
            j.kbool("is_pinterval_alloced", v.is_pinterval_alloced);
            j.kbool("committed_full", v.committed_full);
            j.ku64("name_va", v.name_va);
            j.kbool("name_read", v.name_read);
            if (v.name_read) j.kstr("name", v.name);
            j.close_obj();
        }
        j.close_arr();
    }
    j.close_obj();

    j.kobj("pt");
    j.kbool("available", pt.available);
    if (!pt.available) {
        j.kstr("why", pt.why);
    } else {
        j.ku64("capable", pt.capable);
        j.ku64("count", pt.count);
        j.ku64("boxes_va", pt.boxes_va);
        j.karr("boxes");
        for (const auto& b : pt.boxes) {
            j.elem_obj();
            j.ku64("index", b.index);
            j.ku64("state", b.state);
            j.kbool("trace_en", (b.ctl & pt_ctl::TraceEn) != 0);
            j.kbool("os", (b.ctl & pt_ctl::OS) != 0);
            j.kbool("cr3_filter", (b.ctl & pt_ctl::CR3Filter) != 0);
            j.kbool("mtc", (b.ctl & pt_ctl::MTCEn) != 0);
            j.kbool("tsc", (b.ctl & pt_ctl::TSCEn) != 0);
            j.ku64("ctl", b.ctl);
            j.ku64("ring_pbase", b.ring_pbase);
            j.ku64("ring_bytes", b.ring_bytes);
            j.ku64("tail_offset", b.tail_offset);
            j.ku64("verify_status", b.verify_status);
            j.close_obj();
        }
        j.close_arr();
    }
    j.close_obj();

    j.kbool("symbols_trusted", image_trusted);
    j.karr("checks");
    for (const auto& c : checks) {
        j.elem_obj();
        j.kstr("id", c.id);
        j.kstr("grade", c.grade);
        j.kstr("text", c.text);
        j.close_obj();
    }
    j.close_arr();

    j.karr("loads");
    for (const auto& l : d.loads) {
        j.elem_obj();
        j.ku64("paddr", l.paddr);
        j.ku64("filesz", l.filesz);
        j.ku64("memsz", l.memsz);
        j.ku64("off", l.off);
        j.close_obj();
    }
    j.close_arr();
    j.b += "}\n";

    ::close(d.fd);

    bool wrote = false;
    if (json_path != nullptr) {
        FILE* fp = std::fopen(json_path, "w");
        if (fp == nullptr) {
            std::fprintf(stderr, "写 %s 失败: %s\n", json_path, std::strerror(errno));
            return 2;
        }
        wrote = std::fwrite(j.b.data(), 1, j.b.size(), fp) == j.b.size();
        std::fclose(fp);
        if (!wrote) return 2;
    } else {
        std::fwrite(j.b.data(), 1, j.b.size(), stdout);
    }

    if (!quiet) {
        const char* v = verdict.c_str();
        std::fprintf(stderr,
                     "pm-dump: is_sparrowos=%d complete=%d identity=%s(source=%s)\n",
                     is_ours ? 1 : 0,
                     (is_ours && nd.dump_end_posix_s != 0) ? 1 : 0, v,
                     verdict_src.c_str());
        int fail = 0, warn = 0;
        for (const auto& c : checks) {
            if (c.grade == "fail") ++fail;
            if (c.grade == "warn") ++warn;
        }
        std::fprintf(stderr, "pm-dump: checks fail=%d warn=%d\n", fail, warn);
    }
    return 0;
}
