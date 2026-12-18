// ksym_producer.cpp — 符号表文件生产者（宿主工具）
//
// 直接解析 ELF64 的 .symtab，产出 src/include/abi/ksym_file.h 定义的
// `ksym` 文件。取代旧的「nm | sort → 定长 128B 记录」文本管线。
//
// 用法（两个参数都必填，不提供默认值）：
//   ksym_producer --input-file <elf> --output-file <ksym>
//
// 设计要点：
//   · 主表按 entry_vaddr 升序；同地址按名字、再按 size/type/vis 排，保证
//     同一份 ELF 多次生成的产物逐字节一致；
//   · 唯一名按字节字典序升序，name_id 即其下标，所以「name_id 顺序 ==
//     字符串顺序」，名字索引用整数比较即可；
//   · 名字索引 name_order 按 (name_id, entry_vaddr, 主表下标) 排序，
//     同名多条目连续，且完全确定；
//   · 符号大小只认 ELF st_size，不用相邻地址差（那只是"到下一个符号"的
//     距离，遇同地址别名 / 链接器 label / 段边界就错）；
//   · 丢弃 SHN_UNDEF（无地址）、STT_FILE / STT_SECTION（无名字语义）、
//     SHN_COMMON（st_value 是对齐量，不是地址）；
//   · 保留 STT_NOTYPE 的链接器符号（text_begin / text_end 之类），它们是
//     地址空间的观察锚点；
//   · build-id 从 ELF note 原样搬运（NT_GNU_BUILD_ID），把符号表绑定到具体
//     镜像；源 ELF 没有 build-id 时记 type=0/size=0，不伪造身份。
//
// 写完后自动回读校验（magic/尺寸/顺序/索引是排列），校验失败返回非 0。

#include <elf.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "abi/ksym_file.h"

namespace {

[[noreturn]] void fail(const std::string& what) {
    throw std::runtime_error(what);
}

std::vector<uint8_t> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) fail("无法打开输入文件: " + path);
    in.seekg(0, std::ios::end);
    const std::streamoff len = in.tellg();
    if (len < 0) fail("无法取得输入文件长度: " + path);
    in.seekg(0, std::ios::beg);
    std::vector<uint8_t> buf(static_cast<size_t>(len));
    if (len > 0 && !in.read(reinterpret_cast<char*>(buf.data()), len))
        fail("读取输入文件失败: " + path);
    return buf;
}

void write_file(const std::string& path, const std::vector<uint8_t>& buf) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) fail("无法创建输出文件: " + path);
    out.write(reinterpret_cast<const char*>(buf.data()),
              static_cast<std::streamsize>(buf.size()));
    out.flush();
    if (!out) fail("写入输出文件失败: " + path);
}

// 一条已筛选、待排序的符号记录。
struct sym_rec {
    std::string name;
    uint64_t vaddr;
    uint32_t size;
    uint8_t type;  // KSYM_TYPE_BIND(ELF type, ELF bind)
    uint8_t vis;   // ELF st_other & 0x3
};

struct parse_stat {
    uint64_t total = 0;      // symtab 里的条目数（含下标 0）
    uint64_t undef = 0;      // SHN_UNDEF
    uint64_t file_sec = 0;   // STT_FILE / STT_SECTION
    uint64_t common = 0;     // SHN_COMMON
    uint64_t noname = 0;     // 名字为空
    uint64_t size_clamped = 0;
    uint64_t kept = 0;
};

const char* symbol_source = ".symtab";

// 在 buf 内做带边界检查的取值，越界一律报错而不是读脏数据。
template <typename T>
const T* at(const std::vector<uint8_t>& buf, uint64_t off, uint64_t count = 1) {
    const uint64_t need = sizeof(T) * count;
    if (off > buf.size() || need > buf.size() - off)
        fail("ELF 结构越界（off=" + std::to_string(off) +
             ", need=" + std::to_string(need) +
             ", file=" + std::to_string(buf.size()) + "）");
    return reinterpret_cast<const T*>(buf.data() + off);
}

std::vector<sym_rec> parse_elf(const std::vector<uint8_t>& img, parse_stat& st) {
    if (img.size() < sizeof(Elf64_Ehdr)) fail("输入文件太小，不是 ELF64");
    const Elf64_Ehdr* eh = at<Elf64_Ehdr>(img, 0);
    if (std::memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0) fail("不是 ELF 文件");
    if (eh->e_ident[EI_CLASS] != ELFCLASS64) fail("只支持 ELF64");
    if (eh->e_ident[EI_DATA] != ELFDATA2LSB) fail("只支持小端 ELF");
    if (eh->e_type != ET_EXEC && eh->e_type != ET_DYN)
        fail("只支持 ET_EXEC / ET_DYN（输入不是已链接的可执行文件）");
    if (eh->e_shoff == 0) fail("ELF 没有 section header 表");
    if (eh->e_shentsize < sizeof(Elf64_Shdr))
        fail("e_shentsize 小于 Elf64_Shdr");

    const Elf64_Shdr* sh = at<Elf64_Shdr>(img, eh->e_shoff);
    // e_shnum == 0 时真实数量在 shdr[0].sh_size（扩展编号）。
    uint64_t shnum = eh->e_shnum;
    if (shnum == 0) shnum = sh[0].sh_size;
    at<Elf64_Shdr>(img, eh->e_shoff, shnum);  // 越界检查

    // 优先 .symtab，退而求其次 .dynsym。
    int64_t symtab_idx = -1;
    for (uint64_t i = 0; i < shnum; ++i) {
        if (sh[i].sh_type == SHT_SYMTAB) {
            symtab_idx = static_cast<int64_t>(i);
            break;
        }
        if (sh[i].sh_type == SHT_DYNSYM && symtab_idx < 0)
            symtab_idx = static_cast<int64_t>(i);
    }
    if (symtab_idx < 0) fail("ELF 里没有 .symtab / .dynsym");
    const Elf64_Shdr& sym_sh = sh[symtab_idx];
    if (sym_sh.sh_type != SHT_SYMTAB) symbol_source = ".dynsym";
    if (sym_sh.sh_entsize != sizeof(Elf64_Sym))
        fail("符号表条目大小不是 sizeof(Elf64_Sym)");
    if (sym_sh.sh_link >= shnum) fail("符号表的 sh_link 越界");
    const Elf64_Shdr& str_sh = sh[sym_sh.sh_link];
    if (str_sh.sh_type != SHT_STRTAB) fail("符号表的 sh_link 不指向字符串表");

    const char* strtab = reinterpret_cast<const char*>(
        at<uint8_t>(img, str_sh.sh_offset, str_sh.sh_size));
    const uint64_t sym_count = sym_sh.sh_size / sizeof(Elf64_Sym);
    const Elf64_Sym* syms = at<Elf64_Sym>(img, sym_sh.sh_offset, sym_count);

    std::vector<sym_rec> out;
    out.reserve(static_cast<size_t>(sym_count));
    st.total = sym_count;

    for (uint64_t i = 1; i < sym_count; ++i) {  // 跳过保留的空符号
        const Elf64_Sym& s = syms[i];
        if (s.st_shndx == SHN_UNDEF) {
            ++st.undef;
            continue;
        }
        const uint8_t st_type = ELF64_ST_TYPE(s.st_info);
        const uint8_t st_bind = ELF64_ST_BIND(s.st_info);
        if (st_type == STT_FILE || st_type == STT_SECTION) {
            ++st.file_sec;
            continue;
        }
        if (s.st_shndx == SHN_COMMON) {
            ++st.common;  // st_value 是对齐量，不是地址
            continue;
        }
        if (s.st_name >= str_sh.sh_size) fail("符号名偏移越界");
        const char* nm = strtab + s.st_name;
        if (std::memchr(nm, '\0', str_sh.sh_size - s.st_name) == nullptr)
            fail("符号名没有以 '\\0' 结尾");
        if (nm[0] == '\0') {
            ++st.noname;
            continue;
        }

        sym_rec r;
        r.name = nm;
        r.vaddr = s.st_value;
        if (s.st_size > 0xFFFFFFFFull) {
            r.size = 0xFFFFFFFFu;
            ++st.size_clamped;
        } else {
            r.size = static_cast<uint32_t>(s.st_size);
        }
        r.type = KSYM_TYPE_BIND(st_type, st_bind);
        r.vis = KSYM_VIS(s.st_other);
        out.push_back(std::move(r));
    }
    st.kept = out.size();
    return out;
}

// 从 SHT_NOTE 段里原样取出 NT_GNU_BUILD_ID 的 desc（链接器算出的字节）。
// 没有就返回空，绝不拿文件 sha 冒充。多个 note 段时取第一个命中的。
std::vector<uint8_t> extract_build_id(const std::vector<uint8_t>& img) {
    const Elf64_Ehdr* eh = at<Elf64_Ehdr>(img, 0);
    const Elf64_Shdr* sh = at<Elf64_Shdr>(img, eh->e_shoff);
    const uint64_t shnum = eh->e_shnum ? eh->e_shnum : sh[0].sh_size;
    at<Elf64_Shdr>(img, eh->e_shoff, shnum);

    for (uint64_t i = 0; i < shnum; ++i) {
        if (sh[i].sh_type != SHT_NOTE) continue;
        const uint8_t* base = at<uint8_t>(img, sh[i].sh_offset, sh[i].sh_size);
        uint64_t pos = 0;
        while (sh[i].sh_size - pos >= 12) {
            uint32_t namesz = 0, descsz = 0, ntype = 0;
            std::memcpy(&namesz, base + pos, 4);
            std::memcpy(&descsz, base + pos + 4, 4);
            std::memcpy(&ntype, base + pos + 8, 4);
            pos += 12;
            const uint64_t name_pad = (static_cast<uint64_t>(namesz) + 3) & ~3ull;
            const uint64_t desc_pad = (static_cast<uint64_t>(descsz) + 3) & ~3ull;
            if (name_pad > sh[i].sh_size - pos) break;
            const char* name = reinterpret_cast<const char*>(base + pos);
            pos += name_pad;
            if (desc_pad > sh[i].sh_size - pos) break;
            if (ntype == NT_GNU_BUILD_ID && namesz == 4 &&
                std::memcmp(name, "GNU", 4) == 0) {
                return std::vector<uint8_t>(base + pos, base + pos + descsz);
            }
            pos += desc_pad;
        }
    }
    return {};
}

// 主表顺序：地址升序；同地址用名字/大小/类型/可见性定序，保证可复现。
bool main_less(const sym_rec& a, const sym_rec& b) {
    if (a.vaddr != b.vaddr) return a.vaddr < b.vaddr;
    const int c = std::memcmp(a.name.data(), b.name.data(),
                              std::min(a.name.size(), b.name.size()));
    if (c != 0) return c < 0;
    if (a.name.size() != b.name.size()) return a.name.size() < b.name.size();
    if (a.size != b.size) return a.size < b.size;
    if (a.type != b.type) return a.type < b.type;
    return a.vis < b.vis;
}

uint64_t align_up8(uint64_t v) { return (v + KSYM_TABLE_ALIGN - 1) & ~(uint64_t)(KSYM_TABLE_ALIGN - 1); }

// 把已排序的记录编码成文件字节流。
std::vector<uint8_t> encode(std::vector<sym_rec>& recs, const std::vector<uint8_t>& build_id,
                           uint64_t& unique_count) {
    std::sort(recs.begin(), recs.end(), main_less);
    const uint64_t n = recs.size();

    // 唯一名（字节字典序）与 name_id。
    std::vector<const std::string*> sorted_names;
    sorted_names.reserve(n);
    for (const auto& r : recs) sorted_names.push_back(&r.name);
    std::sort(sorted_names.begin(), sorted_names.end(),
              [](const std::string* a, const std::string* b) { return *a < *b; });
    sorted_names.erase(std::unique(sorted_names.begin(), sorted_names.end(),
                                   [](const std::string* a, const std::string* b) {
                                       return *a == *b;
                                   }),
                       sorted_names.end());
    const uint64_t u = sorted_names.size();
    unique_count = u;

    auto name_id_of = [&](const std::string& s) -> uint64_t {
        auto it = std::lower_bound(sorted_names.begin(), sorted_names.end(), &s,
                                   [](const std::string* a, const std::string* b) {
                                       return *a < *b;
                                   });
        return static_cast<uint64_t>(it - sorted_names.begin());
    };
    std::vector<uint64_t> name_id(n);
    std::vector<uint64_t> name_off(u);
    std::vector<uint8_t> blob;
    blob.reserve(static_cast<size_t>(n) * 8 + 4096);
    for (uint64_t i = 0; i < u; ++i) {
        name_off[i] = blob.size();
        const std::string& s = *sorted_names[i];
        blob.insert(blob.end(), s.begin(), s.end());
        blob.push_back('\0');
    }
    for (uint64_t i = 0; i < n; ++i) name_id[i] = name_id_of(recs[i].name);

    // 名字索引：名字 -> 条目；同名按地址、再按主表下标。
    std::vector<uint64_t> order(n);
    for (uint64_t i = 0; i < n; ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](uint64_t a, uint64_t b) {
        if (name_id[a] != name_id[b]) return name_id[a] < name_id[b];
        if (recs[a].vaddr != recs[b].vaddr) return recs[a].vaddr < recs[b].vaddr;
        return a < b;
    });

    // 布局：header | 主表 | name_offsets | name_order | name_blob | build_id
    ksym_file_head_t h{};
    uint64_t off = KSYM_FILE_HEAD_BYTES;
    h.symbol_table_off = off;
    off = align_up8(off + n * KSYM_MAIN_ENTRY_BYTES);
    h.name_offsets_off = off;
    off = align_up8(off + u * sizeof(uint64_t));
    h.name_order_off = off;
    off = align_up8(off + n * sizeof(uint64_t));
    h.name_blob_off = off;
    off += blob.size();
    h.build_id_off = align_up8(off);
    off = h.build_id_off + build_id.size();
    h.file_size = align_up8(off);

    h.magic = KSYM_FILE_MAGIC;
    h.version = KSYM_FILE_VERSION;
    h.head_size = KSYM_FILE_HEAD_BYTES;
    h.symbol_count = n;
    h.unique_name_count = u;
    h.name_blob_size = blob.size();
    h.build_id_type = build_id.empty() ? KSYM_BUILD_ID_NONE : NT_GNU_BUILD_ID;
    h.build_id_size = build_id.size();

    std::vector<uint8_t> out(static_cast<size_t>(h.file_size), 0);
    std::memcpy(out.data(), &h, sizeof(h));

    auto* entries = reinterpret_cast<main_table_entry_t*>(out.data() + h.symbol_table_off);
    for (uint64_t i = 0; i < n; ++i) {
        main_table_entry_t e{};
        e.entry_vaddr = recs[i].vaddr;
        e.name_id = name_id[i];
        e.sym_size = recs[i].size;
        e.sym_type = recs[i].type;
        e.sym_visibility = recs[i].vis;
        // reserved 已是 0（整块 buffer 清零）
        entries[i] = e;
    }
    std::memcpy(out.data() + h.name_offsets_off, name_off.data(),
                name_off.size() * sizeof(uint64_t));
    std::memcpy(out.data() + h.name_order_off, order.data(),
                order.size() * sizeof(uint64_t));
    std::memcpy(out.data() + h.name_blob_off, blob.data(), blob.size());
    if (!build_id.empty())
        std::memcpy(out.data() + h.build_id_off, build_id.data(), build_id.size());
    return out;
}

// 回读校验：确认产物自洽，且消费方可以放心二分。
void verify(const std::string& path) {
    const std::vector<uint8_t> buf = read_file(path);
    if (buf.size() < KSYM_FILE_HEAD_BYTES) fail("校验: 文件小于文件头");
    const auto* h = reinterpret_cast<const ksym_file_head_t*>(buf.data());
    if (h->magic != KSYM_FILE_MAGIC) fail("校验: magic 不符");
    if (h->version != KSYM_FILE_VERSION) fail("校验: version 不符");
    if (h->head_size != KSYM_FILE_HEAD_BYTES) fail("校验: head_size 不符");
    if (h->file_size != buf.size()) fail("校验: file_size 与实际长度不符");
    const uint64_t n = h->symbol_count;
    const uint64_t u = h->unique_name_count;

    auto span_ok = [&](uint64_t off, uint64_t bytes) {
        return off % KSYM_TABLE_ALIGN == 0 && off <= buf.size() &&
               bytes <= buf.size() - off;
    };
    if (!span_ok(h->symbol_table_off, n * KSYM_MAIN_ENTRY_BYTES))
        fail("校验: 主表越界或未对齐");
    if (!span_ok(h->name_offsets_off, u * sizeof(uint64_t)))
        fail("校验: name_offsets 越界或未对齐");
    if (!span_ok(h->name_order_off, n * sizeof(uint64_t)))
        fail("校验: name_order 越界或未对齐");
    if (h->name_blob_off > buf.size() || h->name_blob_size > buf.size() - h->name_blob_off)
        fail("校验: name_blob 越界");
    if (h->build_id_size != 0) {
        if (h->build_id_type == KSYM_BUILD_ID_NONE) fail("校验: 有 build-id 但 type 为 0");
        if (h->build_id_off > buf.size() || h->build_id_size > buf.size() - h->build_id_off)
            fail("校验: build_id 越界");
        if (h->build_id_off < h->name_blob_off + h->name_blob_size)
            fail("校验: build_id 与 name_blob 重叠");
    } else if (h->build_id_type != KSYM_BUILD_ID_NONE) {
        fail("校验: build_id_size 为 0 但 type 非 0");
    }

    const auto* e = reinterpret_cast<const main_table_entry_t*>(buf.data() + h->symbol_table_off);
    const auto* noff = reinterpret_cast<const uint64_t*>(buf.data() + h->name_offsets_off);
    const auto* order = reinterpret_cast<const uint64_t*>(buf.data() + h->name_order_off);
    const char* blob = reinterpret_cast<const char*>(buf.data() + h->name_blob_off);

    for (uint64_t i = 1; i < n; ++i)
        if (e[i].entry_vaddr < e[i - 1].entry_vaddr) fail("校验: 主表地址非升序");
    for (uint64_t i = 0; i < n; ++i) {
        if (e[i].name_id >= u) fail("校验: name_id 越界");
        if (e[i].reserved[0] != 0 || e[i].reserved[1] != 0) fail("校验: reserved 非 0");
    }
    uint64_t prev_end = 0;
    for (uint64_t i = 0; i < u; ++i) {
        if (noff[i] >= h->name_blob_size) fail("校验: name_offsets 越界");
        if (i > 0 && noff[i] <= prev_end) fail("校验: name_offsets 非递增/名字为空");
        const char* s = blob + noff[i];
        const size_t cap = static_cast<size_t>(h->name_blob_size - noff[i]);
        const char* nul = static_cast<const char*>(std::memchr(s, '\0', cap));
        if (nul == nullptr) fail("校验: 名字未以 '\\0' 结尾");
        const size_t len = static_cast<size_t>(nul - s);
        if (i > 0) {
            const char* ps = blob + noff[i - 1];
            const int c = std::memcmp(ps, s, std::min(len, std::strlen(ps)));
            if (c > 0 || (c == 0 && std::strlen(ps) >= len))
                fail("校验: 唯一名未按字典序严格上升");
        }
        prev_end = noff[i] + len;
    }
    std::vector<uint8_t> seen(static_cast<size_t>(n), 0);
    for (uint64_t i = 0; i < n; ++i) {
        const uint64_t k = order[i];
        if (k >= n) fail("校验: name_order 下标越界");
        if (seen[static_cast<size_t>(k)]) fail("校验: name_order 不是排列");
        seen[static_cast<size_t>(k)] = 1;
        if (i > 0) {
            const uint64_t p = order[i - 1];
            if (e[p].name_id > e[k].name_id) fail("校验: name_order 名字序错乱");
            if (e[p].name_id == e[k].name_id) {
                if (e[p].entry_vaddr > e[k].entry_vaddr)
                    fail("校验: name_order 同名条目地址非升序");
                if (e[p].entry_vaddr == e[k].entry_vaddr && p > k)
                    fail("校验: name_order 同址条目未按主表下标升序");
            }
        }
    }
}

void usage(const char* argv0) {
    std::cerr << "用法: " << argv0 << " --input-file <elf> --output-file <ksym>\n"
              << "  --input-file   待提取符号的 ELF64 可执行文件（必有 .symtab 或 .dynsym）\n"
              << "  --output-file  输出的 ksym 文件（见 src/include/abi/ksym_file.h）\n";
}

}  // namespace

int main(int argc, char* argv[]) {
    std::string input;
    std::string output;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--input-file" || a == "--output-file") {
            if (i + 1 >= argc) {
                usage(argv[0]);
                return 2;
            }
            (a == "--input-file" ? input : output) = argv[++i];
        } else if (a == "-h" || a == "--help") {
            usage(argv[0]);
            return 0;
        } else {
            std::cerr << "未知参数: " << a << "\n";
            usage(argv[0]);
            return 2;
        }
    }
    if (input.empty() || output.empty()) {
        std::cerr << "--input-file 与 --output-file 都是必填项\n";
        usage(argv[0]);
        return 2;
    }

    try {
        parse_stat st;
        const std::vector<uint8_t> img = read_file(input);
        std::vector<sym_rec> recs = parse_elf(img, st);
        if (recs.empty()) fail("输入 ELF 没有可收录的符号");
        const std::vector<uint8_t> build_id = extract_build_id(img);

        uint64_t unique_count = 0;
        const std::vector<uint8_t> out = encode(recs, build_id, unique_count);
        write_file(output, out);
        verify(output);

        std::cout << "input        : " << input << "\n"
                  << "output       : " << output << "\n"
                  << "symbol table : " << symbol_source << "\n"
                  << "symtab 条目  : " << st.total << "\n"
                  << "  丢弃 SHN_UNDEF : " << st.undef << "\n"
                  << "  丢弃 FILE/SECTION: " << st.file_sec << "\n"
                  << "  丢弃 SHN_COMMON : " << st.common << "\n"
                  << "  丢弃 无名条目   : " << st.noname << "\n"
                  << "  收录            : " << st.kept << "\n"
                  << "唯一名       : " << unique_count << "\n"
                  << "build-id     : ";
        if (build_id.empty()) {
            std::cout << "(无；该 ELF 未链接 --build-id)\n";
        } else {
            for (uint8_t c : build_id) std::printf("%02x", c);
            std::cout << "（type=" << NT_GNU_BUILD_ID << "，" << build_id.size() << " B）\n";
        }
        std::cout << "文件大小     : " << out.size() << " B (" << (out.size() / 1024.0 / 1024.0)
                  << " MiB)，回读校验通过\n";
        if (st.size_clamped != 0)
            std::cout << "警告         : " << st.size_clamped
                      << " 条符号 st_size 超过 32 bit，已饱和到 0xFFFFFFFF\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "错误: " << ex.what() << "\n";
        return 1;
    }
}
